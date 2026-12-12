/*
 * guest_heap.c - the HLE guest heap: O(1) alloc and free with coalescing.
 *
 * Layout.  Every block starts with a 16-byte header and the payload follows:
 *
 *     +0   uint32_t size;       payload, bit 0 set while the block is free
 *     +4   uint32_t prev_size;  payload of the physically previous block (0
 *                               for the first block of the arena)
 *     +8   uint32_t next;       next free block in the same bin
 *     +12  uint32_t prev;       previous free block in the same bin
 *
 * All sizes are multiples of 8, so bit 0 of `size` is free for the free flag
 * and prev_size needs no alignment fallback.  prev_size makes the left
 * neighbour reachable without a scan: left = header - 16 - prev_size.  That is
 * what lets free() coalesce both neighbours in constant time; the previous
 * sorted-list allocator had to walk the free list on every alloc and every
 * free, which turned both into O(live blocks).
 *
 * Free blocks live in 64 bins.  Bins 0..31 hold exact payload sizes
 * 8, 16, ..., 256; bins 32..63 hold logarithmic classes above 256.  A 64-bit
 * mask marks the non-empty bins, so a fitting class is found with one
 * `~0ull << class` and one ctz, and the search never depends on the heap size.
 *
 * Concurrency.  The guest allocates from real worker threads (Storm's
 * read-ahead and the engine's own), so the module owns one mutex around the
 * whole allocator.  No lock is held across a guest call: every caller here
 * only touches guest memory.
 */
#include "guest_heap.h"

#include <pthread.h>
#include <stdint.h>

#include "guest_host.h"

#define GH_HDR_SIZE      16u
#define GH_FREE          1u
#define GH_MIN_PAYLOAD   8u
#define GH_MIN_SPLIT     32u   /* smallest payload worth splitting off */
#define GH_BINS          64u
#define GH_SMALL_MAX     256u

typedef struct { uint32_t size, prev_size, next, prev; } GhHdr;

static uint32_t g_base, g_end;
static int      g_ready;
static int    (*g_ok)(uint32_t addr, uint32_t size);

static uint32_t g_bins[GH_BINS];
static uint64_t g_bin_mask;
static uint32_t g_used, g_peak, g_free_bytes;
static unsigned g_free_count;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

#if WC3_DEBUG && WC3_DEBUG_MEMORY
static unsigned long long g_hp_alloc, g_hp_free;
static unsigned long long g_hp_alloc_steps, g_hp_free_steps;
#endif

static GhHdr *gh_at(uint32_t addr)
{
    return (GhHdr *)(uintptr_t)guest_host_ptr(addr);
}

static uint32_t gh_payload(const GhHdr *b) { return b->size & ~GH_FREE; }

/* Bin for a payload size: exact for 8..256, then one bin per power of two. */
static unsigned gh_bin_class(uint32_t size)
{
    if (size <= GH_SMALL_MAX) return (unsigned)(size >> 3) - 1u;
    return 32u + (31u - (unsigned)__builtin_clz(size - 1u)) - 8u;
}

static void gh_link_free(uint32_t addr)
{
    GhHdr *b = gh_at(addr);
    const uint32_t size = gh_payload(b);
    const unsigned bin = gh_bin_class(size);

    b->size = size | GH_FREE;
    b->prev = 0;
    b->next = g_bins[bin];
    if (b->next) gh_at(b->next)->prev = addr;
    g_bins[bin] = addr;
    g_bin_mask |= 1ull << bin;
    g_free_bytes += size;
    g_free_count++;
}

static void gh_unlink(uint32_t addr)
{
    GhHdr *b = gh_at(addr);
    const uint32_t size = gh_payload(b);
    const unsigned bin = gh_bin_class(size);

    if (b->prev) gh_at(b->prev)->next = b->next;
    else g_bins[bin] = b->next;
    if (b->next) gh_at(b->next)->prev = b->prev;
    if (!g_bins[bin]) g_bin_mask &= ~(1ull << bin);

    b->size = size;
    b->next = 0;
    b->prev = 0;
    g_free_bytes -= size;
    g_free_count--;
}

int wc3_guest_heap_init(uint32_t base, uint32_t size,
                        const Wc3GuestHeapPort *port)
{
    if (g_ready) return -1;
    if (!port || !port->ok) return -1;
    if ((size & 7u) || size < GH_HDR_SIZE + GH_MIN_SPLIT) return -1;
    if (base > 0xFFFFFFFFu - size) return -1;

    g_base = base;
    g_end = base + size;
    g_ok = port->ok;
    for (unsigned i = 0; i < GH_BINS; i++) g_bins[i] = 0;
    g_bin_mask = 0;
    g_used = g_peak = g_free_bytes = 0;
    g_free_count = 0;

    GhHdr *b = gh_at(base);
    b->size = size - GH_HDR_SIZE;
    b->prev_size = 0;
    b->next = 0;
    b->prev = 0;
    gh_link_free(base);

    g_ready = 1;
    return 0;
}

uint32_t wc3_guest_heap_alloc(uint32_t size)
{
    if (!g_ready) return 0;
    if (size == 0) size = 1;
    size = (size + 7u) & ~7u;
    if (size > g_end - g_base - GH_HDR_SIZE) return 0;

    pthread_mutex_lock(&g_lock);
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    g_hp_alloc++;
#endif

    uint32_t addr = 0;
    uint64_t mask = g_bin_mask & (~0ull << gh_bin_class(size));
    while (mask) {
        const unsigned bin = (unsigned)__builtin_ctzll(mask);
        for (uint32_t cur = g_bins[bin]; cur; cur = gh_at(cur)->next) {
#if WC3_DEBUG && WC3_DEBUG_MEMORY
            g_hp_alloc_steps++;
#endif
            if (gh_payload(gh_at(cur)) >= size) { addr = cur; break; }
        }
        if (addr) break;
        mask &= mask - 1ull;
    }

    if (!addr) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    uint32_t bsz = gh_payload(gh_at(addr));
    gh_unlink(addr);

    if (bsz >= size + GH_HDR_SIZE + GH_MIN_SPLIT) {
        const uint32_t rem = addr + GH_HDR_SIZE + size;
        const uint32_t rsz = bsz - size - GH_HDR_SIZE;
        GhHdr *r = gh_at(rem);
        r->size = rsz;
        r->prev_size = size;
        const uint32_t after = rem + GH_HDR_SIZE + rsz;
        if (after < g_end) gh_at(after)->prev_size = rsz;
        gh_link_free(rem);
        bsz = size;
    }

    gh_at(addr)->size = bsz;
    g_used += bsz;
    if (g_used > g_peak) g_peak = g_used;

    pthread_mutex_unlock(&g_lock);
    return addr + GH_HDR_SIZE;
}

void wc3_guest_heap_free(uint32_t addr)
{
    if (!addr || !g_ready) return;
    if (addr < g_base + GH_HDR_SIZE || addr >= g_end) return;
    const uint32_t hdr = addr - GH_HDR_SIZE;
    if (!g_ok(hdr, GH_HDR_SIZE)) return;

    pthread_mutex_lock(&g_lock);
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    g_hp_free++;
#endif
    GhHdr *b = gh_at(hdr);
    const uint32_t own = b->size;
    if (own & GH_FREE) { pthread_mutex_unlock(&g_lock); return; }  /* double free */

    uint32_t bsz = own;
    if (bsz < GH_MIN_PAYLOAD || (bsz & 7u) ||
        bsz > g_end - g_base - GH_HDR_SIZE) {
        pthread_mutex_unlock(&g_lock);
        return;
    }

    uint32_t cur = hdr;
    uint32_t csz = bsz;

    /* Left neighbour: valid only when prev_size points inside the arena and
     * the block it describes is free.  The guest can pass any pointer, so
     * every computed address is range-checked before it is read. */
    const uint32_t psz = b->prev_size;
    if (cur != g_base && psz >= GH_MIN_PAYLOAD &&
        psz + GH_HDR_SIZE <= cur - g_base) {
        const uint32_t lh = cur - GH_HDR_SIZE - psz;
        GhHdr *l = gh_at(lh);
        if ((l->size & GH_FREE) && gh_payload(l) == psz) {
            gh_unlink(lh);
            cur = lh;
            csz += GH_HDR_SIZE + psz;   /* left payload + the header between */
        }
    }

    /* Right neighbour: its position follows from the (possibly merged) size. */
    const uint32_t right = cur + GH_HDR_SIZE + csz;
    if (right < g_end && right + GH_HDR_SIZE <= g_end) {
        GhHdr *r = gh_at(right);
        const uint32_t rsz = gh_payload(r);
        if ((r->size & GH_FREE) && rsz >= GH_MIN_PAYLOAD && (rsz & 7u) == 0 &&
            rsz <= g_end - g_base - GH_HDR_SIZE) {
            gh_unlink(right);
            csz += GH_HDR_SIZE + rsz;
        }
    }

    GhHdr *m = gh_at(cur);
    m->size = csz;
    gh_link_free(cur);
    /* The freed pointer's own header may now be interior memory of a merged
     * block.  Zero its size so a stale pointer cannot look like a live block
     * (HeapSize/realloc after free must return 0, not the old size). */
    if (hdr != cur) gh_at(hdr)->size = 0;
    const uint32_t after = cur + GH_HDR_SIZE + csz;
    if (after < g_end) gh_at(after)->prev_size = csz;

    g_used -= bsz;
    pthread_mutex_unlock(&g_lock);
}

uint32_t wc3_guest_heap_size(uint32_t addr)
{
    if (!g_ready || !addr) return 0;
    if (addr < g_base + GH_HDR_SIZE || addr >= g_end) return 0;
    const uint32_t hdr = addr - GH_HDR_SIZE;
    if (!g_ok(hdr, GH_HDR_SIZE)) return 0;

    pthread_mutex_lock(&g_lock);
    const uint32_t size = gh_at(hdr)->size;
    const uint32_t limit = g_end - g_base - GH_HDR_SIZE;
    const int live = !(size & GH_FREE) && size >= GH_MIN_PAYLOAD &&
                     (size & 7u) == 0 && size <= limit;
    pthread_mutex_unlock(&g_lock);
    return live ? size : 0;
}

uint32_t wc3_guest_heap_live(void) { return g_used; }
uint32_t wc3_guest_heap_peak(void) { return g_peak; }
unsigned wc3_guest_heap_depth(void) { return g_free_count; }
uint32_t wc3_guest_heap_free_bytes(void) { return g_free_bytes; }

uint32_t wc3_guest_heap_largest_free(void)
{
    uint32_t best = 0;
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < GH_BINS; i++) {
        for (uint32_t cur = g_bins[i]; cur; cur = gh_at(cur)->next) {
            const uint32_t s = gh_payload(gh_at(cur));
            if (s > best) best = s;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return best;
}

#if WC3_DEBUG && WC3_DEBUG_MEMORY
/* Linear walk of the arena plus a per-bin walk: every block must be reachable,
 * every prev_size must match its physical predecessor, and the bins must hold
 * exactly the free blocks.  Cost is proportional to the block count, so it is
 * only run from the 256-frame probe and from tests. */
int wc3_guest_heap_check(void)
{
    if (!g_ready) return 0;
    pthread_mutex_lock(&g_lock);

    int ok = 1;
    uint32_t cur = g_base, prev = 0;
    uint32_t sum_alloc = 0, sum_free = 0;
    unsigned nfree = 0;
    const uint32_t limit = g_end - g_base - GH_HDR_SIZE;

    while (ok && cur < g_end) {
        GhHdr *b = gh_at(cur);
        const uint32_t size = gh_payload(b);
        if (size < GH_MIN_PAYLOAD || (size & 7u) || size > limit ||
            b->prev_size != prev) { ok = 0; break; }
        const uint32_t next = cur + GH_HDR_SIZE + size;
        if (next <= cur || next > g_end) { ok = 0; break; }
        if (b->size & GH_FREE) { sum_free += size; nfree++; }
        else sum_alloc += size;
        prev = size;
        cur = next;
    }
    if (ok && (cur != g_end || sum_alloc != g_used ||
               nfree != g_free_count || sum_free != g_free_bytes))
        ok = 0;

    if (ok) {
        unsigned total = 0;
        uint64_t mask = 0;
        for (unsigned i = 0; i < GH_BINS && ok; i++) {
            uint32_t a = g_bins[i], prev_a = 0;
            if (a) mask |= 1ull << i;
            while (a) {
                GhHdr *b = gh_at(a);
                const uint32_t size = gh_payload(b);
                if (!(b->size & GH_FREE) || gh_bin_class(size) != i ||
                    b->prev != prev_a || ++total > g_free_count) { ok = 0; break; }
                prev_a = a;
                a = b->next;
            }
        }
        if (ok && (total != g_free_count || mask != g_bin_mask)) ok = 0;
    }

    pthread_mutex_unlock(&g_lock);
    return ok;
}

unsigned long long wc3_guest_heap_alloc_calls(void) { return g_hp_alloc; }
unsigned long long wc3_guest_heap_free_calls(void) { return g_hp_free; }
unsigned long long wc3_guest_heap_alloc_steps(void) { return g_hp_alloc_steps; }
unsigned long long wc3_guest_heap_free_steps(void) { return g_hp_free_steps; }
#endif

/*
 * guest_heap_test.c - T0 test for the HLE guest heap (runtime/hle/android/
 * guest_heap.c).
 *
 * The test drives the real allocator over a synthetic guest arena and checks
 * three things the device cannot check cheaply:
 *
 *   1. safety - no overlapping live blocks, patterns survive, free() rejects
 *      junk and double free, the allocator's own arena/bins walk is exact;
 *   2. complexity - steps per alloc/free do not grow with the live set, which
 *      is the whole point of the boundary-tag + bin rewrite;
 *   3. parity - the same trace through a copy of the previous first-fit
 *      allocator shows how many list steps the rewrite removed.
 *
 * The negative control at the end proves the invariant checker is sensitive:
 * an intentionally broken header must be reported.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest_heap.h"
#include "guest_host.h"

#define ARENA_SIZE   (8u * 1024u * 1024u)
#define BASE         0x20000000u
#define REF_BASE     0x30000000u
#define MAX_LIVE     20000u
#define TRACE_OPS    120000u
#define SMALL_TRACE  20000u

static uint8_t *g_arena;

static int test_ok(uint32_t addr, uint32_t size)
{
    if (addr < BASE) return 0;
    uint32_t off = addr - BASE;
    return off <= ARENA_SIZE && size <= ARENA_SIZE - off;
}

static uint64_t rnd(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static uint32_t pick_size(uint64_t *s)
{
    const uint32_t r = (uint32_t)(rnd(s) % 100u);
    if (r < 80u) return 1u + (uint32_t)(rnd(s) % 128u);
    if (r < 95u) return 129u + (uint32_t)(rnd(s) % (4096u - 129u));
    return 4096u + (uint32_t)(rnd(s) % (256u * 1024u));
}

static uint32_t pick_small(uint64_t *s)
{
    const uint32_t r = (uint32_t)(rnd(s) % 100u);
    if (r < 90u) return 1u + (uint32_t)(rnd(s) % 128u);
    return 129u + (uint32_t)(rnd(s) % (512u - 129u));
}

static uint8_t tag_byte(uint32_t tag) { return (uint8_t)(tag * 31u + 7u); }

static void fill_block(uint8_t *p, uint32_t size, uint32_t tag)
{
    const uint32_t head = size < 256u ? size : 256u;
    memset(p, tag_byte(tag), head);
    if (size >= 16u) memset(p + size - 8u, tag_byte(tag), 8u);
}

static int check_block(const uint8_t *p, uint32_t size, uint32_t tag)
{
    const uint8_t v = tag_byte(tag);
    const uint32_t head = size < 256u ? size : 256u;
    for (uint32_t i = 0; i < head; i++)
        if (p[i] != v) return 0;
    if (size >= 16u)
        for (uint32_t i = size - 8u; i < size; i++)
            if (p[i] != v) return 0;
    return 1;
}

static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }

/* ------------------------------------------------------------------ */
/* reference: the as-built first-fit allocator over an 8-byte header    */
/* ------------------------------------------------------------------ */

#if WC3_DEBUG && WC3_DEBUG_MEMORY
#define REF_NIL 0xFFFFFFFFu

typedef struct { uint32_t size, next; } RefBlk;

static uint8_t *g_ref;
static uint32_t g_ref_free;
static unsigned long long g_ref_steps;
static unsigned g_ref_live;

static void ref_init(void)
{
    RefBlk *b = (RefBlk *)g_ref;
    b->size = ARENA_SIZE - sizeof(RefBlk);
    b->next = REF_NIL;
    g_ref_free = 0;   /* offset of the head block */
}

static void ref_free_block(void *p)
{
    const uint32_t hdr = (uint32_t)((uint8_t *)p - g_ref) - 8u;
    RefBlk *b = (RefBlk *)(g_ref + hdr);
    uint32_t prev = REF_NIL, cur = g_ref_free;
    while (cur != REF_NIL && cur < hdr) {
        g_ref_steps++;
        prev = cur;
        cur = ((RefBlk *)(g_ref + cur))->next;
    }
    b->next = cur;
    if (prev != REF_NIL) ((RefBlk *)(g_ref + prev))->next = hdr;
    else g_ref_free = hdr;
    if (cur != REF_NIL && hdr + 8u + b->size == cur)
        b->size += 8u + ((RefBlk *)(g_ref + cur))->size, b->next = ((RefBlk *)(g_ref + cur))->next;
    if (prev != REF_NIL) {
        RefBlk *pb = (RefBlk *)(g_ref + prev);
        if (prev + 8u + pb->size == hdr) pb->size += 8u + b->size, pb->next = b->next;
    }
    g_ref_live--;
}

static void *ref_alloc(uint32_t size)
{
    if (!size) size = 1;
    size = align8(size);
    uint32_t prev = REF_NIL;
    for (uint32_t cur = g_ref_free; cur != REF_NIL;) {
        g_ref_steps++;
        RefBlk *b = (RefBlk *)(g_ref + cur);
        if (b->size >= size) {
            const uint32_t rest = b->size - size;
            if (rest >= 8u + 32u) {
                RefBlk *nb = (RefBlk *)(g_ref + cur + 8u + size);
                nb->size = rest - 8u;
                nb->next = b->next;
                b->size = size;
                if (prev != REF_NIL) ((RefBlk *)(g_ref + prev))->next = cur + 8u + size;
                else g_ref_free = cur + 8u + size;
            } else {
                if (prev != REF_NIL) ((RefBlk *)(g_ref + prev))->next = b->next;
                else g_ref_free = b->next;
            }
            g_ref_live++;
            return g_ref + cur + 8u;
        }
        prev = cur;
        cur = b->next;
    }
    return 0;
}

/* Bounded, deterministic A/B: fill the heap with 4 KiB blocks, free every
 * other one, then measure what it costs to satisfy an 8 KiB request.  The
 * first-fit list has to walk every 4 KiB hole; the bins start at the 8 KiB
 * class and never look at them.  This is the fragmentation the rewrite
 * targets, without a random trace whose cost depends on the seed. */
static double ref_bench(unsigned n)
{
    static void *p[1000];
    if (n > 1000u) n = 1000u;
    ref_init();
    g_ref_steps = 0;
    for (unsigned i = 0; i < n; i++) p[i] = ref_alloc(4096u);
    for (unsigned i = 0; i < n; i += 2u) ref_free_block(p[i]);
    const unsigned long long s0 = g_ref_steps;
    unsigned made = 0;
    for (unsigned i = 0; i < 200u; i++) {
        void *q = ref_alloc(8192u);
        if (q) { made++; ref_free_block(q); }
    }
    return made ? (double)(g_ref_steps - s0) / (double)made : 0.0;
}
#endif /* WC3_DEBUG && WC3_DEBUG_MEMORY */

/* ------------------------------------------------------------------ */
/* traces                                                              */
/* ------------------------------------------------------------------ */

static uint32_t g_live_addr[MAX_LIVE];
static uint32_t g_live_size[MAX_LIVE];
static uint32_t g_live_tag[MAX_LIVE];
static unsigned g_live_n;

static int trace_new(uint64_t seed, unsigned ops, unsigned alloc_pct,
                     int small_only)
{
    for (unsigned i = 0; i < ops; i++) {
        if (g_live_n == 0 || (rnd(&seed) % 100u) < alloc_pct) {
            if (g_live_n >= MAX_LIVE) continue;
            const uint32_t size = small_only ? pick_small(&seed)
                                             : pick_size(&seed);
            const uint32_t addr = wc3_guest_heap_alloc(size);
            if (!addr) continue;
            const uint32_t got = wc3_guest_heap_size(addr);
            /* The allocator may hand back a slightly larger block when the
             * remainder is too small to split (same contract as the previous
             * first-fit: HeapSize reports the usable payload). */
            if (got < align8(size) || got >= align8(size) + 48u) {
                printf("FAIL size: asked %u got %u\n", size, got);
                return 1;
            }
            if (addr % 8u || !test_ok(addr, size)) {
                printf("FAIL alignment/range: %08X size=%u\n", addr, size);
                return 1;
            }
            const uint32_t tag = (uint32_t)(i + 1u);
            fill_block((uint8_t *)(uintptr_t)guest_host_ptr(addr), size, tag);
            g_live_addr[g_live_n] = addr;
            g_live_size[g_live_n] = size;
            g_live_tag[g_live_n] = tag;
            g_live_n++;
#if defined(GH_STRESS_CHECK)
            if (!wc3_guest_heap_check()) {
                printf("INVARIANT VIOLATED at alloc op %u\n", i);
                return 1;
            }
#endif
            continue;
        }
        const unsigned k = (unsigned)(rnd(&seed) % g_live_n);
        const uint32_t addr = g_live_addr[k];
        const uint32_t size = g_live_size[k];
        if (!check_block((const uint8_t *)(uintptr_t)guest_host_ptr(addr), size,
                         g_live_tag[k])) {
            printf("FAIL pattern: overlap at %08X size=%u op=%u\n", addr, size, i);
            return 1;
        }
        wc3_guest_heap_free(addr);
        if (wc3_guest_heap_size(addr) != 0u) {
            printf("FAIL freed block still has a size at %08X\n", addr);
            return 1;
        }
        g_live_n--;
        g_live_addr[k] = g_live_addr[g_live_n];
        g_live_size[k] = g_live_size[g_live_n];
        g_live_tag[k] = g_live_tag[g_live_n];
#if defined(GH_STRESS_CHECK)
        if (!wc3_guest_heap_check()) {
            printf("INVARIANT VIOLATED at op %u\n", i);
            return 1;
        }
#endif
    }
    return 0;
}


static int drain_and_verify(const char *what)
{
    for (unsigned i = 0; i < g_live_n; i++)
        wc3_guest_heap_free(g_live_addr[i]);
    g_live_n = 0;
    if (wc3_guest_heap_live() != 0u || wc3_guest_heap_depth() != 1u) {
        printf("FAIL %s: live=%u depth=%u after drain\n", what,
               wc3_guest_heap_live(), wc3_guest_heap_depth());
        return 1;
    }
    if (wc3_guest_heap_free_bytes() != ARENA_SIZE - 16u ||
        wc3_guest_heap_largest_free() != ARENA_SIZE - 16u) {
        printf("FAIL %s: free=%u largest=%u after drain\n", what,
               wc3_guest_heap_free_bytes(), wc3_guest_heap_largest_free());
        return 1;
    }
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    if (!wc3_guest_heap_check()) {
        printf("FAIL %s: invariant check after drain\n", what);
        return 1;
    }
#endif
    return 0;
}

#if WC3_DEBUG && WC3_DEBUG_MEMORY
static int negative_control(void)
{
    const uint32_t addr = wc3_guest_heap_alloc(64u);
    if (!addr) { printf("FAIL negative control: alloc\n"); return 1; }
    uint32_t *hdr = (uint32_t *)(uintptr_t)guest_host_ptr(addr - 16u);
    const uint32_t saved = hdr[0];
    hdr[0] = 3u;                       /* unaligned payload: impossible */
    const int broken = wc3_guest_heap_check();
    hdr[0] = saved;
    const int fixed = wc3_guest_heap_check();
    wc3_guest_heap_free(addr);
    if (broken != 0 || fixed != 1) {
        printf("FAIL negative control: broken=%d fixed=%d\n", broken, fixed);
        return 1;
    }
    return 0;
}
#endif

/* ------------------------------------------------------------------ */
/* threads                                                             */
/* ------------------------------------------------------------------ */

static void *worker(void *arg)
{
    uint64_t seed = (uint64_t)(uintptr_t)arg * 7919u + 13u;
    uint32_t live[64];
    uint32_t size[64];
    unsigned n = 0;
    for (unsigned i = 0; i < 8000; i++) {
        if (n == 0 || (rnd(&seed) % 100u) < 55u) {
            if (n >= 64u) continue;
            const uint32_t sz = 8u + (uint32_t)(rnd(&seed) % 512u);
            const uint32_t p = wc3_guest_heap_alloc(sz);
            if (p) { memset((void *)(uintptr_t)guest_host_ptr(p), 0x5A, sz); live[n] = p; size[n] = sz; n++; }
            continue;
        }
        unsigned k = (unsigned)(rnd(&seed) % n);
        memset((void *)(uintptr_t)guest_host_ptr(live[k]), 0x33, size[k]);
        wc3_guest_heap_free(live[k]);
        live[k] = live[--n];
        size[k] = size[n];
    }
    while (n) wc3_guest_heap_free(live[--n]);
    return NULL;
}

int main(void)
{
    g_arena = (uint8_t *)malloc(ARENA_SIZE);
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    g_ref = (uint8_t *)malloc(ARENA_SIZE);
#endif
    if (!g_arena) { printf("SKIP: cannot allocate test arenas\n"); return 2; }
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    if (!g_ref) { printf("SKIP: cannot allocate test arenas\n"); return 2; }
    memset(g_ref, 0, ARENA_SIZE);
#endif
    memset(g_arena, 0, ARENA_SIZE);

    /* Identity translation for the synthetic guest base. */
    g_guest_host_base = (uintptr_t)g_arena - BASE;

    static const Wc3GuestHeapPort port = { test_ok };
    if (wc3_guest_heap_init(BASE, ARENA_SIZE, &port) != 0) {
        printf("FAIL init\n");
        return 1;
    }
    if (wc3_guest_heap_init(BASE, ARENA_SIZE, &port) == 0) {
        printf("FAIL second init accepted\n");
        return 1;
    }

    /* 1. Safety over a long mixed trace. */
    if (trace_new(0x1234567890ABCDEFull, TRACE_OPS, 58u, 0)) return 1;
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    if (!wc3_guest_heap_check()) { printf("FAIL invariant after trace\n"); return 1; }
#endif
    if (drain_and_verify("trace")) return 1;

    /* 2. Complexity: the same shape with a tiny live set must cost the same
     *    number of steps. */
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    unsigned long long a0 = wc3_guest_heap_alloc_steps();
    unsigned long long n0 = wc3_guest_heap_alloc_calls();
    if (trace_new(0x0BADF00Dull, SMALL_TRACE, 35u, 0)) return 1;
    printf("live blocks: mixed=%u\n", g_live_n);
    if (drain_and_verify("small")) return 1;
    const double small = wc3_guest_heap_alloc_calls() > n0
        ? (double)(wc3_guest_heap_alloc_steps() - a0) /
          (double)(wc3_guest_heap_alloc_calls() - n0) : 0.0;

    a0 = wc3_guest_heap_alloc_steps();
    n0 = wc3_guest_heap_alloc_calls();
    if (trace_new(0x0BADF00Dull, SMALL_TRACE, 70u, 1)) return 1;
    printf("live blocks: crowded=%u\n", g_live_n);
    if (drain_and_verify("large")) return 1;
    const double large = wc3_guest_heap_alloc_calls() > n0
        ? (double)(wc3_guest_heap_alloc_steps() - a0) /
          (double)(wc3_guest_heap_alloc_calls() - n0) : 0.0;

    printf("steps/alloc: small-live=%.3f large-live=%.3f\n", small, large);
    if (large > small + 0.5 || large > 4.0) {
        printf("FAIL steps grow with the live set (%.3f -> %.3f)\n", small, large);
        return 1;
    }
#endif

    /* 3. Parity: the same fragmentation pattern through both allocators. */
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    {
        enum { PARITY_N = 1000 };
        static uint32_t p[PARITY_N];
        unsigned live_made = 0;
        for (unsigned i = 0; i < PARITY_N; i++) {
            p[i] = wc3_guest_heap_alloc(4096u);
            if (p[i]) live_made++;
        }
        if (live_made != PARITY_N) {
            printf("FAIL parity setup: only %u of %u blocks\n", live_made, PARITY_N);
            return 1;
        }
        for (unsigned i = 0; i < PARITY_N; i += 2u) wc3_guest_heap_free(p[i]);

        const unsigned long long s0 = wc3_guest_heap_alloc_steps();
        unsigned made = 0;
        for (unsigned i = 0; i < 200u; i++) {
            const uint32_t q = wc3_guest_heap_alloc(8192u);
            if (q) { made++; wc3_guest_heap_free(q); }
        }
        const double heap_steps = made
            ? (double)(wc3_guest_heap_alloc_steps() - s0) / (double)made : 0.0;
        for (unsigned i = 1; i < PARITY_N; i += 2u) wc3_guest_heap_free(p[i]);

        const double ref_steps = ref_bench(PARITY_N);
        printf("parity: bins=%.2f steps/alloc, first-fit=%.2f steps/alloc\n",
               heap_steps, ref_steps);
        if (made != 200u || heap_steps > 4.0 || ref_steps <= heap_steps) {
            printf("FAIL parity: the bin index did not skip the smaller holes\n");
            return 1;
        }
    }
    if (drain_and_verify("parity")) return 1;
#endif

    /* 4. Junk and double free are ignored, not fatal. */
    const uint32_t keep = wc3_guest_heap_alloc(100u);
    wc3_guest_heap_free(0u);
    wc3_guest_heap_free(0xDEADBEEFu);
    wc3_guest_heap_free(BASE);
    wc3_guest_heap_free(keep);
    wc3_guest_heap_free(keep);
    if (drain_and_verify("junk")) return 1;

    /* 5. Two worker threads share the allocator through its own lock. */
    pthread_t th[2];
    for (unsigned i = 0; i < 2; i++)
        if (pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1u)) != 0) {
            printf("FAIL pthread_create\n");
            return 1;
        }
    for (unsigned i = 0; i < 2; i++) pthread_join(th[i], NULL);
    if (drain_and_verify("threads")) return 1;

#if WC3_DEBUG && WC3_DEBUG_MEMORY
    if (negative_control()) return 1;
#endif

    printf("guest heap: ok\n");
    return 0;
}

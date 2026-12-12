/* Fixed low-address guest mappings. See host.h. */
#include "host.h"
#include "guest_window.h"
#include "wc3_debug.h"
#include <stdio.h>
#include <string.h>

/* Ranges committed after startup.  guest_ok() (runtime/android/hle_android.c)
 * validates a guest pointer against a static table of the *layout*, and the
 * D3D9 staging arena is deliberately placed in a gap outside every entry of
 * that table.  The consequence was that cr_memcpy()
 * refused every copy into a locked vertex/index buffer or surface and returned
 * success anyway: the guest filled nothing, and the picture was built from
 * stale bytes.  Recording committed ranges here makes the validator exact -
 * these ranges are RW and mapped, so accepting them is not a loosening.
 *
 * The direct D3D9 path registers each buffer DXVK placed below 4 GB, so the
 * table also holds one entry per distinct dynamic buffer and texture level.
 * Ranges coalesce when adjacent; 4096 entries leave room for a map-load burst
 * without falling back to the shadow copy, and the page index keeps validation
 * independent of the table size. */
#define GUEST_EXTRA_MAX 4096
#define GUEST_PAGE_SHIFT 12u
#define GUEST_PAGE_SIZE (1u << GUEST_PAGE_SHIFT)
#define GUEST_PAGE_COUNT (1u << (32u - GUEST_PAGE_SHIFT))
/* A large probe is cheaper as one exact-range compare than as a page walk;
 * this keeps a 64 MiB guest copy from touching 16 K index bytes. */
#define GUEST_PAGE_FAST_MAX (1u << 20)

static struct { uint32_t lo, hi; } g_extra[GUEST_EXTRA_MAX];
static int g_extra_n;   /* claimed slots; may run ahead of the filled ones */

/* One byte per 4 KiB page for observed ranges.  A set byte means the union of
 * ranges passed to guest_range_add() covers that page completely, so every
 * byte inside the page is mapped.  The exact range table stays authoritative
 * for pointers that touch a partial page or extend beyond one page; this index
 * only removes the linear 4096-entry scan from the common case.  Full-surface
 * texture locks add many distinct DXVK mappings, and they are page aligned, so
 * the page path matters there too. */
static uint8_t g_extra_page[GUEST_PAGE_COUNT];

/* Publish the page-index bytes for [first, last). */
static void guest_pages_mark(uint64_t first, uint64_t last)
{
    for (uint64_t p = first; p < last; p++)
        __atomic_store_n(&g_extra_page[p], 1, __ATOMIC_RELEASE);
}

/* Mark the pages a range has just made fully covered by growing from
 * [old_lo, old_hi) to [new_lo, new_hi) (the old interval is contained in the
 * new one: a range only ever widens).  Pages fully inside the old interval are
 * already indexed, so a lock that extends the staging arena by one page-run
 * touches one index byte instead of re-walking the whole arena.  A page is
 * marked only when the new interval contains it completely; the exact table
 * stays authoritative for a partial page. */
static void guest_pages_mark_grown(uint32_t old_lo, uint32_t old_hi,
                                   uint32_t new_lo, uint32_t new_hi)
{
    uint64_t first =
        ((uint64_t)new_lo + GUEST_PAGE_SIZE - 1u) >> GUEST_PAGE_SHIFT;
    uint64_t last = (uint64_t)new_hi >> GUEST_PAGE_SHIFT;
    if (last <= first) return;              /* no page is fully covered */
    uint64_t old_first =
        ((uint64_t)old_lo + GUEST_PAGE_SIZE - 1u) >> GUEST_PAGE_SHIFT;
    uint64_t old_last = (uint64_t)old_hi >> GUEST_PAGE_SHIFT;
    if (old_last <= old_first) {            /* old covered no whole page */
        guest_pages_mark(first, last);
        return;
    }
    if (first < old_first)
        guest_pages_mark(first, old_first < last ? old_first : last);
    if (last > old_last)
        guest_pages_mark(old_last > first ? old_last : first, last);
}

static int guest_page_marked(uint32_t page)
{
    return __atomic_load_n(&g_extra_page[page], __ATOMIC_ACQUIRE) != 0;
}

/* The direct D3D9 path appends entries from a guest (render) thread while
 * cr_memcpy() reads the table on other guest threads, and a lazy guest arena
 * can be committed from another thread at the same time.  Two rules keep the
 * lock-free append exact:
 *
 *   - a slot is claimed with one atomic fetch_add, so two writers never fill
 *     the same slot with different bounds;
 *   - a reader treats lo == 0 or hi == 0 as "not filled yet" and skips it.
 *     guest_range_add() rejects such bounds, so a real entry never has them.
 *     That also covers the compiler publishing the claimed slot before the two
 *     field stores: the reader sees a zero, not a half-range.
 *
 * Coalescing only widens an existing entry, and two ranges that both overlap
 * the same entry are connected through it; any intermediate pair of old/new
 * bounds is a subset of their contiguous union.  A torn coalesced pair can
 * therefore only cause a false reject, never validate unmapped memory. */
static int guest_extra_count(void)
{
    int n = __atomic_load_n(&g_extra_n, __ATOMIC_RELAXED);
    return n < GUEST_EXTRA_MAX ? n : GUEST_EXTRA_MAX;
}

/* Debug-only: the raw claimed-slot count, which may run past GUEST_EXTRA_MAX
 * before the drop path marks pages only.  The thin bridge prints it next to
 * its register counter so a long run can show whether the table is filling
 * (TLO-04) instead of inferring it from a missing warning. */
#if WC3_DEBUG && WC3_DEBUG_PERF
int guest_range_dbg_count(void)
{
    return __atomic_load_n(&g_extra_n, __ATOMIC_RELAXED);
}
#endif

void guest_range_add(uint32_t base, uint32_t size)
{
    if (!base || !size) return;
    uint32_t hi = base + size;
    if (hi < base) return;                    /* wrapped: not a range */
    int n = guest_extra_count();
#if WC3_DEBUG && WC3_DEBUG_PERF
    if (n >= GUEST_EXTRA_MAX - 64) {
        static int near_warned;
        if (!near_warned) {
            near_warned = 1;
            fprintf(stderr,
                    "[mem] range table near full: %d/%d slots\n",
                    n, GUEST_EXTRA_MAX);
        }
    }
#endif
    /* Coalesce with an adjacent or overlapping entry: the staging arena is
     * committed one page-run at a time as locks come in, so consecutive calls
     * extend the previous range rather than adding a new one.  Check the most
     * recently claimed slot first; the full scan stays the exact fallback. */
    if (n > 0) {
        int i = n - 1;
        uint32_t old_lo = g_extra[i].lo, old_hi = g_extra[i].hi;
        if (old_lo && old_hi && hi >= old_lo && base <= old_hi) {
            if (base >= old_lo && hi <= old_hi) return;   /* already covered */
            uint32_t new_lo = base < old_lo ? base : old_lo;
            uint32_t new_hi = hi > old_hi ? hi : old_hi;
            g_extra[i].lo = new_lo;
            g_extra[i].hi = new_hi;
            guest_pages_mark_grown(old_lo, old_hi, new_lo, new_hi);
            return;
        }
    }
    for (int i = 0; i < n; i++) {
        uint32_t old_lo = g_extra[i].lo, old_hi = g_extra[i].hi;
        if (!old_lo || !old_hi) continue;
        if (hi >= old_lo && base <= old_hi) {
            if (base >= old_lo && hi <= old_hi) return;   /* already covered */
            uint32_t new_lo = base < old_lo ? base : old_lo;
            uint32_t new_hi = hi > old_hi ? hi : old_hi;
            g_extra[i].lo = new_lo;
            g_extra[i].hi = new_hi;
            guest_pages_mark_grown(old_lo, old_hi, new_lo, new_hi);
            return;
        }
    }
    int slot = __atomic_fetch_add(&g_extra_n, 1, __ATOMIC_RELAXED);
    if (slot < GUEST_EXTRA_MAX) {
        g_extra[slot].lo = base;
        g_extra[slot].hi = hi;
        guest_pages_mark_grown(base, base, base, hi);
    } else {
        /* Dropping a range here makes guest_ok() refuse real, mapped memory,
         * and the caller is told the copy succeeded - the exact failure mode
         * that made the staging arena unusable in the first place.  Mark the
         * pages anyway so a small access fully inside one covered page still
         * passes; the exact table remains authoritative for larger or partial
         * queries, which then take the shadow/fallback path. */
        guest_pages_mark_grown(base, base, base, hi);
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[mem] range table full (%d): %08X+%X not recorded; "
                            "page index only\n",
                    GUEST_EXTRA_MAX, base, size);
        }
    }
}

int guest_range_ok(uint32_t base, uint32_t size)
{
    uint64_t lo = base, hi = (uint64_t)base + size;
    if (hi > 0x100000000ull) return 0;

    /* Common case: a small access inside one fully covered page.  The fast
     * path only accepts bytes inside that single page, and a marked page is
     * mapped end to end, so a hit is safe.  A zero-size query keeps the exact
     * table path because it may start in a partial page that the index
     * deliberately does not mark. */
    if (size && size <= GUEST_PAGE_SIZE &&
        (base & (GUEST_PAGE_SIZE - 1u)) + size <= GUEST_PAGE_SIZE) {
        uint32_t page = base >> GUEST_PAGE_SHIFT;
        if (page < GUEST_PAGE_COUNT && guest_page_marked(page)) return 1;
    }

    int n = guest_extra_count();
    for (int i = 0; i < n; i++) {
        uint32_t elo = g_extra[i].lo, ehi = g_extra[i].hi;
        if (!elo || !ehi) continue;
        if (lo >= elo && hi <= ehi) return 1;
    }
    return 0;
}

/* Register a range that is already mapped RW by a host allocator: the thin
 * D3D9 bridge hands the guest DXVK device memory directly when the driver
 * placed it below 4 GB.  Unlike guest_commit() this must not mprotect - the
 * pages belong to the Vulkan driver's mapping, and the mapping already has
 * the access the guest needs.  The return value says whether the validator
 * accepted the range, so a full table falls back to the shadow copy instead
 * of silently letting guest writes be dropped. */
int guest_range_register(uint32_t base, uint32_t size)
{
    if (!base || !size) return 0;
    if ((uint64_t)base + size > 0x100000000ull) return 0;
    guest_range_add(base, size);
    return guest_range_ok(base, size);
}

/* How much of [base, base+n) the validator can vouch for.  Same contract as
 * the layout-table clamp in hle_android.c. */
uint32_t guest_range_clamp(uint32_t base, uint32_t n)
{
    if (!n) return 0;

    /* Extend across fully covered pages first, but stop at the requested end:
     * a small access inside a large mapped arena must not walk every page in
     * that arena.  The exact table may describe a longer run; under-reporting
     * is safe. */
    uint32_t page = base >> GUEST_PAGE_SHIFT;
    if (n <= GUEST_PAGE_FAST_MAX &&
        page < GUEST_PAGE_COUNT && guest_page_marked(page)) {
        uint64_t want = (uint64_t)base + n;
        uint64_t end = ((uint64_t)page + 1u) << GUEST_PAGE_SHIFT;
        uint32_t p = page + 1u;
        while (end < want && p < GUEST_PAGE_COUNT && guest_page_marked(p)) {
            end += GUEST_PAGE_SIZE;
            p++;
        }
        uint64_t avail = end - base;
        return (uint32_t)(avail < n ? avail : n);
    }

    int count = guest_extra_count();
    for (int i = 0; i < count; i++) {
        uint32_t lo = g_extra[i].lo, hi = g_extra[i].hi;
        if (!lo || !hi) continue;
        if (base < lo || base >= hi) continue;
        uint32_t avail = hi - base;
        return n < avail ? n : avail;
    }
    return 0;
}

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void *guest_map(uint32_t base, uint32_t size) {
    void *p = VirtualAlloc((void *)(uintptr_t)base, size,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fprintf(stderr, "[mem] VirtualAlloc(%08X, %X) failed: %lu\n",
                    base, size, (unsigned long)GetLastError());
    return p;
}
void guest_unmap(uint32_t base, uint32_t size) {
    (void)size;
    if (base) VirtualFree((void *)(uintptr_t)base, 0, MEM_RELEASE);
}
int guest_commit(uint32_t base, uint32_t size) {
    if (!VirtualAlloc((void *)(uintptr_t)base, size, MEM_COMMIT, PAGE_READWRITE))
        return 0;
    guest_range_add(base, size);
    return 1;
}
#else
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>

#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4
#endif

/* Which existing mapping is in the way.  A bare EEXIST from
 * MAP_FIXED_NOREPLACE says nothing, and the answer differs between a shell
 * process (where the whole low address space is empty) and an app process
 * (where the runtime has already placed something there), which is exactly the
 * difference that made the guest fail to start inside the APK. */
void guest_describe_conflict(uint32_t base, uint32_t size) {
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    uint64_t lo = base, hi = (uint64_t)base + size;
    while (fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        if (sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
        if (b <= lo || a >= hi) continue;
        fprintf(stderr, "[mem]   occupied: %s", line);
    }
    fclose(f);
#else
    (void)base;
    (void)size;
#endif
}

/* VirtualAlloc makes every fresh MEM_COMMIT visible as zero-filled memory.
 * The guest window is one long-lived anonymous mapping, so mapping a range
 * only changes its protection: pages that were used and released earlier still
 * hold their old bytes.  The Warden unpacker relies on the zero fill - its
 * terminal 2-byte span at RVA 0x3078 would otherwise inherit the next two
 * stale bytes and turn the export RVA 0x2532 into 0x00082532.
 *
 * MADV_DONTNEED keeps the zero fill lazy for the large Storm buffers.  It is
 * only used for page-aligned requests so it cannot clear a neighbouring range;
 * the memset fallback covers everything else. */
static void guest_zero_fresh(uint32_t base, uint32_t size)
{
    if (!size) return;
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = ps > 0 ? (size_t)ps : 4096u;
    uint64_t mask = (uint64_t)page - 1u;
    if (((uint64_t)base & mask) == 0 && ((uint64_t)size & mask) == 0) {
        if (madvise(guest_host_ptr(base), size, MADV_DONTNEED) == 0)
            return;
    }
    memset(guest_host_ptr(base), 0, size);
}

void *guest_map(uint32_t base, uint32_t size) {
    if (wc3_guest_window_init() != 0) {
        fprintf(stderr, "[mem] guest window init failed; map %08X+%X refused\n",
                base, size);
        return NULL;
    }
    if (wc3_guest_window_active()) {
        if (wc3_guest_window_map(base, size) != 0) {
            fprintf(stderr, "[mem] guest window map %08X+%X failed\n",
                    base, size);
            return NULL;
        }
        guest_zero_fresh(base, size);
        return guest_host_ptr(base);
    }

    void *want = (void *)(uintptr_t)base;
    void *p = mmap(want, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[mem] mmap(%08X, %X) failed: %s\n", base, size, strerror(errno));
        guest_describe_conflict(base, size);
        return NULL;
    }
    if (p != want) {
        fprintf(stderr, "[mem] mmap(%08X) landed at %p\n", base, p);
        munmap(p, size);
        return NULL;
    }
    return p;
}
void guest_unmap(uint32_t base, uint32_t size) {
    if (!base) return;
    if (wc3_guest_window_active()) {
        (void)wc3_guest_window_release(base, size);
        return;
    }
    munmap((void *)(uintptr_t)base, size);
}
/* Commit a reserved range: Windows spells this MEM_COMMIT, POSIX spells it
 * mprotect.  It is not a no-op even though guest_map() maps RW, because the
 * D3D9 bridge reserves its 32-bit staging arena with PROT_NONE and commits it
 * a page at a time as locks come in - a no-op here left every lock pointing at
 * an inaccessible page and the guest died on the first LockRect. */
int guest_commit(uint32_t base, uint32_t size) {
    if (!base || !size) return 0;
    if (wc3_guest_window_active()) {
        if (wc3_guest_window_commit(base, size) != 0) return 0;
        guest_range_add(base, size);
        return 1;
    }
    if (mprotect((void *)(uintptr_t)base, size, PROT_READ | PROT_WRITE) != 0)
        return 0;
    guest_range_add(base, size);
    return 1;
}
#endif

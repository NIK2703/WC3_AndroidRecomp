/*
 * guest_memory.c - fixed 32-bit guest mappings and range validation.
 *
 * This is the Android replacement for runtime/host/guest_mem.c.  It uses the
 * platform memory table, not POSIX directly, and it lives in runtime/guest, so
 * it deliberately has no mutex: the range table is an atomic log with explicit
 * slot removal, and every reader still bounds-checks what it reads.
 */
#define _GNU_SOURCE 1

/* BV-5.3: WC3_DEBUG and its tags come from the registry, never from a local
 * #define.  guest_memory.h reaches the registry through wc3_perf_counters.h;
 * the direct include keeps that dependency visible and fixes the order before
 * any tag is evaluated. */
#include "wc3_debug.h"
#include "guest_memory.h"
#include "guest_layout.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Same capacity the as-built HLE table used.  A map load and the direct D3D9
 * path can each publish thousands of distinct staging ranges; a smaller table
 * would silently drop live ranges and force the shadow copy. */
#define GUEST_RANGE_MAX 4096u
/* The page geometry is published in guest_memory.h because W2's inline fast
 * path reads the same page map.  One definition, two readers. */
#define GUEST_PAGE_SHIFT WC3_GUEST_PAGE_SHIFT
#define GUEST_PAGE_SIZE (1u << GUEST_PAGE_SHIFT)
#define GUEST_PAGE_COUNT WC3_GUEST_PAGE_COUNT
#define GUEST_PAGE_OVERLAP WC3_GUEST_PAGE_OVERLAP
/* A large clamp is cheaper as one exact-range compare than as a page walk;
 * this keeps a 64 MiB guest copy from touching 16 K index bytes. */
#define GUEST_DYN_CLAMP_FAST_MAX (1u << 20)

static const Wc3Platform *g_platform;

/* Ranges the guest may touch.  This is the same boundary as the old
 * hle_android.c table, expressed from the canonical layout macros. */
const Wc3GuestArena wc3_guest_arenas[] = {
    /* Kept byte-for-byte equivalent to the as-built table in
     * runtime/hle/android/hle_android.c: the WAR3 upper bound is absolute, not
     * GUEST_IMAGE_WAR3 + 0x01000000.  O-07 must not widen the accepted set. */
    {GUEST_IMAGE_WAR3, 0x01000000u},
    {GUEST_HEAP_BASE, GUEST_HEAP_BASE + GUEST_HEAP_SIZE},
    {GUEST_HLE_HEAP_BASE, GUEST_HLE_HEAP_BASE + GUEST_HLE_HEAP_SIZE},
    {GUEST_VA_BASE, GUEST_VA_BASE + GUEST_VA_SIZE},
    {GUEST_IMAGE_STORM, GUEST_IMAGE_STORM + 0x00100000u},
    {GUEST_IMAGE_MSS, GUEST_IMAGE_MSS + 0x00100000u},
    {GUEST_IMAGE_MSSFAST, GUEST_IMAGE_MSSFAST + 0x00020000u},
    {GUEST_IMAGE_MP3DEC, GUEST_IMAGE_MP3DEC + 0x00040000u},
    {GUEST_IMAGE_VER, GUEST_IMAGE_VER + 0x00010000u},
    {GUEST_STACK_BASE, GUEST_STACK_BASE + GUEST_STACK_SIZE},
    {GUEST_THREAD_STACK_BASE,
     GUEST_THREAD_STACK_BASE + GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE},
    {GUEST_VA2_BASE, GUEST_VA2_BASE + GUEST_VA2_SIZE},
    {GUEST_VA3_BASE, GUEST_VA3_BASE + GUEST_VA3_SIZE},
    {GUEST_VA4_BASE, GUEST_VA4_BASE + GUEST_VA4_SIZE},
    {GUEST_VA5_BASE, GUEST_VA5_BASE + GUEST_VA5_SIZE},
    {GUEST_VA6_BASE, GUEST_VA6_BASE + GUEST_VA6_SIZE},
    {GUEST_VA7_BASE, GUEST_VA7_BASE + GUEST_VA7_SIZE},
    {GUEST_IMAGE_IJL, GUEST_IMAGE_IJL + 0x00100000u},
    {GUEST_IMAGE_GAME, GUEST_IMAGE_GAME + 0x01000000u},
    {GUEST_TEB_BASE, GUEST_TEB_BASE + 0x00010000u},
    {GUEST_HLE_BASE, GUEST_HLE_BASE + 0x00100000u},
};

/* One byte per 4 KiB guest page.  A value in 1..arena_count identifies the
 * single arena that owns the page; zero means "not a static arena"; 0xFF means
 * two static arenas overlap on this page (GUEST_HLE_BASE sits inside VA4), so
 * the range must take the exact linear path.  The map is written once before
 * guest startup and read-only afterwards.  W2 publishes it (and the arena
 * table above) through guest_memory.h so the inline fast path reads the same
 * objects instead of keeping a second copy. */
uint8_t wc3_guest_page_map[GUEST_PAGE_COUNT];
const unsigned wc3_guest_arena_count =
    (unsigned)(sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]);
int wc3_guest_page_map_ready;
_Static_assert(sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0] < GUEST_PAGE_OVERLAP,
               "arena id must fit the page map");

/* One hint per 4 KiB page for the dynamic range table.  Zero means "no fully
 * covered dynamic page"; 1..65534 is a range slot plus one; 0xFFFF means two
 * ranges overlap on this page, so the exact linear scan below remains the
 * fallback.  The id must address every slot of a full table: with a one-byte
 * hint, slots 254..511 were never marked and every validation of those ranges
 * fell back to the 512-entry scan, which is exactly the "FPS degrades over a
 * session" path (D3D9 never removes a range).  Only pages wholly inside a
 * range are marked: a partially covered page must not become a positive hint.
 * The table is a hint, not the authority; the selected range is still
 * bounds-checked against the complete [base, hi) request. */
#define GUEST_DYN_PAGE_MAX_ID 0xFFFEu
#define GUEST_DYN_PAGE_OVERFLOW 0xFFFFu
_Static_assert(GUEST_RANGE_MAX <= GUEST_DYN_PAGE_MAX_ID,
               "range slot id must fit the page hint");
static _Atomic uint16_t g_dyn_page_id[GUEST_PAGE_COUNT];

/* Publish `id` for the pages [first, last). */
static void dyn_page_mark_pages(uint64_t first, uint64_t last, uint32_t id)
{
    for (uint64_t p = first; p < last; p++) {
        uint16_t cur = atomic_load_explicit(&g_dyn_page_id[p],
                                            memory_order_acquire);
        for (;;) {
            if (cur == (uint16_t)id) break;
            uint16_t want = cur == 0u ? (uint16_t)id : GUEST_DYN_PAGE_OVERFLOW;
            if (atomic_compare_exchange_weak_explicit(
                    &g_dyn_page_id[p], &cur, want, memory_order_acq_rel,
                    memory_order_acquire))
                break;
        }
    }
}

/* Mark the page hints for a range that grew from [old_lo, old_hi) into
 * [new_lo, new_hi), where the old interval is contained in the new one (an
 * addition never narrows a range).  Only pages the old interval did not cover
 * end to end are touched, so extending a large range by one allocation costs
 * one or two index bytes instead of a walk over the whole merged range.
 * A page is marked only when [new_lo, new_hi) contains it completely; the hint
 * must name a range that owns the page end to end. */
static void dyn_page_mark_grown(uint32_t old_lo, uint64_t old_hi,
                                uint32_t new_lo, uint64_t new_hi, uint32_t id)
{
    if (id == 0u || id > GUEST_DYN_PAGE_MAX_ID) return;
    uint64_t first =
        ((uint64_t)new_lo + GUEST_PAGE_SIZE - 1u) >> GUEST_PAGE_SHIFT;
    uint64_t last = new_hi >> GUEST_PAGE_SHIFT;
    if (last <= first) return;              /* no page is fully covered */
    uint64_t old_first =
        ((uint64_t)old_lo + GUEST_PAGE_SIZE - 1u) >> GUEST_PAGE_SHIFT;
    uint64_t old_last = (uint64_t)old_hi >> GUEST_PAGE_SHIFT;
    if (old_last <= old_first) {            /* old covered no whole page */
        dyn_page_mark_pages(first, last, id);
        return;
    }
    if (first < old_first)
        dyn_page_mark_pages(first, old_first < last ? old_first : last, id);
    if (last > old_last)
        dyn_page_mark_pages(old_last > first ? old_last : first, last, id);
}

static void dyn_page_unmark(uint32_t base, uint32_t size, uint32_t id)
{
    if (size == 0u || id == 0u || id > GUEST_DYN_PAGE_MAX_ID) return;
    uint64_t first =
        ((uint64_t)base + GUEST_PAGE_SIZE - 1u) >> GUEST_PAGE_SHIFT;
    uint64_t last = ((uint64_t)base + size) >> GUEST_PAGE_SHIFT;
    for (uint64_t p = first; p < last; p++) {
        uint16_t cur = atomic_load_explicit(&g_dyn_page_id[p],
                                            memory_order_acquire);
        while (cur == (uint16_t)id) {
            if (atomic_compare_exchange_weak_explicit(
                    &g_dyn_page_id[p], &cur, 0u, memory_order_acq_rel,
                    memory_order_acquire))
                break;
        }
    }
}

/* The core mappings are made once, before guest startup. */
static const struct {
    uint32_t base;
    uint32_t size;
} g_core[] = {
    {GUEST_STACK_BASE, GUEST_STACK_SIZE},
    {GUEST_HEAP_BASE, GUEST_HEAP_SIZE},
    {GUEST_HLE_HEAP_BASE, GUEST_HLE_HEAP_SIZE},
    {GUEST_TEB_BASE, 0x00001000u},
    {GUEST_THREAD_STACK_BASE, GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE},
    {GUEST_THREAD_TEB_BASE, GUEST_THREAD_MAX * 0x00001000u},
};

/* value = lo | ((uint64_t)size << 32); zero is an empty slot. */
static _Atomic uint64_t g_ranges[GUEST_RANGE_MAX];
static _Atomic uint32_t g_range_count;
static _Atomic uint32_t g_range_overflow;

/* Bumped by every change that can narrow or move a range: a removal, or a
 * split.  Additions only widen ranges, so a reader's cached (narrower) range
 * stays a subset of a mapped range and does not need invalidation.  A reader
 * that validates at an epoch reuses its per-thread last range only while the
 * epoch is unchanged. */
static _Atomic uint64_t g_range_epoch;

/* Recent dynamic ranges accepted by this thread.  Zero is never a valid range
 * encoding (base and size are both non-zero), so zero means "empty".  The
 * table can hold thousands of disjoint ranges, while the guest usually walks
 * a handful at a time; four MRU entries keep those lookups O(1) when the page
 * hint does not cover the first page (partial or unaligned starts). */
#define GUEST_RANGE_CACHE_WAYS 4u
/* One TLS object per thread: under global-dynamic TLS each distinct symbol
 * costs its own TLSDESC resolver call.  Grouping the MRU cache, its epoch
 * and the add hint lets a validator resolve the TLS block once and reach
 * every field through a constant offset. */
typedef struct GuestRangeTls {
    uint64_t cached_ranges[GUEST_RANGE_CACHE_WAYS];
    uint64_t cached_epoch;
    /* Slot this thread folded a commit into last, plus one; zero means none.
     * The D3D9 staging arena is committed one page-run at a time, so the next
     * commit almost always borders the previous one.  Probing this slot first
     * keeps the common commit O(1); the ordered scan stays the exact fallback.
     * Thread-local so committing threads do not write one shared cache line. */
    uint32_t range_hint;
} GuestRangeTls;

static _Thread_local GuestRangeTls g_range_tls;

static void range_cache_sync_epoch(GuestRangeTls *tls, uint64_t epoch)
{
    if (tls->cached_epoch == epoch) return;
    for (uint32_t i = 0; i < GUEST_RANGE_CACHE_WAYS; i++)
        tls->cached_ranges[i] = 0u;
    tls->cached_epoch = epoch;
}

static void range_cache_store(GuestRangeTls *tls, uint64_t value)
{
    if (!value || tls->cached_ranges[0] == value) return;
    for (uint32_t i = GUEST_RANGE_CACHE_WAYS - 1u; i > 0u; i--)
        tls->cached_ranges[i] = tls->cached_ranges[i - 1u];
    tls->cached_ranges[0] = value;
}

static void range_epoch_bump(void)
{
    atomic_fetch_add_explicit(&g_range_epoch, 1u, memory_order_release);
}

static uint64_t range_encode(uint32_t base, uint32_t size)
{
    return (uint64_t)base | ((uint64_t)size << 32);
}

static void range_decode(uint64_t value, uint32_t *base, uint32_t *size)
{
    *base = (uint32_t)value;
    *size = (uint32_t)(value >> 32);
}

static uint32_t range_count(void)
{
    uint32_t n = atomic_load_explicit(&g_range_count, memory_order_acquire);
    return n > GUEST_RANGE_MAX ? GUEST_RANGE_MAX : n;
}

/* Debug-only: raw claimed-slot count, including slots lost to a full table.
 * The thin bridge prints it next to its register counter; it is evidence for
 * registry pressure, never a product path. */
#if WC3_DEBUG && WC3_DEBUG_PERF
int wc3_guest_range_dbg_count(void)
{
    return (int)atomic_load_explicit(&g_range_count, memory_order_relaxed);
}
#endif

/* Claim a slot a removal has cleared.  The high-water count never shrinks, so
 * without reuse a long alloc/free session would run out of slots and start
 * dropping live ranges.  A cleared slot is safe to republish: range_remove
 * clears the page hints of the range it drops before zeroing the slot, and a
 * hint that still names the old range only costs a fallback to the exact scan.
 * Returns GUEST_RANGE_MAX when every slot is still occupied. */
static uint32_t range_slot_claim(uint32_t base, uint32_t size)
{
    uint64_t value = range_encode(base, size);
    for (uint32_t i = 0; i < GUEST_RANGE_MAX; i++) {
        uint64_t expect = 0u;
        if (atomic_compare_exchange_strong_explicit(
                &g_ranges[i], &expect, value, memory_order_acq_rel,
                memory_order_acquire))
            return i;
    }
    return GUEST_RANGE_MAX;
}

/* Fold [base, end) into slot `i` when the two overlap or are adjacent.
 * Returns 1 when the request is covered afterwards, 0 when the slot is
 * unrelated, and -1 when the CAS lost to another writer and the same slot
 * must be retried with the value that writer published. */
static int range_try_merge(GuestRangeTls *tls, uint32_t i, uint32_t base,
                           uint64_t end)
{
    uint64_t old = atomic_load_explicit(&g_ranges[i], memory_order_acquire);
    if (old == 0u) return 0;
    uint32_t lo, len;
    range_decode(old, &lo, &len);
    uint64_t hi = (uint64_t)lo + len;
    if (end < lo || base > hi) return 0;
    if (base >= lo && end <= hi)
        return 1;                       /* already mapped: nothing to change */
    uint32_t merged_lo = base < lo ? base : lo;
    uint64_t merged_hi = end > hi ? end : hi;
    uint64_t merged =
        range_encode(merged_lo, (uint32_t)(merged_hi - merged_lo));
    if (!atomic_compare_exchange_strong_explicit(
            &g_ranges[i], &old, merged, memory_order_acq_rel,
            memory_order_acquire))
        return -1;
    /* Only the pages the old bounds did not cover are new; the rest keep the
     * hint they got when that part of the range grew. */
    dyn_page_mark_grown(lo, hi, merged_lo, merged_hi, i + 1u);
    tls->range_hint = i + 1u;
    return 1;
}

void wc3_guest_range_add(uint32_t base, uint32_t size)
{
    if (base == 0u || size == 0u) return;
    uint64_t end = (uint64_t)base + size;
    if (end > 0x100000000ull) return;

    GuestRangeTls *tls = &g_range_tls;

    /* Probe the slot this thread merged into last.  A stale hint only costs
     * the scan below: the slot is still bounds-checked against the request. */
    uint32_t hint = tls->range_hint;
    if (hint != 0u) {
        for (;;) {
            int rc = range_try_merge(tls, hint - 1u, base, end);
            if (rc > 0) return;
            if (rc == 0) break;
        }
    }

    /* Coalesce with an existing overlapping/adjacent range when possible.  A
     * stale reader still sees the old, narrower range, which is safe. */
    uint32_t n = range_count();
    for (uint32_t i = 0; i < n; i++) {
        for (;;) {
            int rc = range_try_merge(tls, i, base, end);
            if (rc > 0) return;
            if (rc == 0) break;
            /* Lost the race: retry this slot with the new value. */
        }
    }

    uint32_t slot = atomic_fetch_add_explicit(&g_range_count, 1u,
                                              memory_order_acq_rel);
    if (slot >= GUEST_RANGE_MAX) {
        /* The count is a high-water mark, so reuse a slot a removal cleared
         * before declaring the table exhausted. */
        slot = range_slot_claim(base, size);
        if (slot >= GUEST_RANGE_MAX) {
            atomic_fetch_add_explicit(&g_range_overflow, 1u,
                                      memory_order_relaxed);
            return;
        }
        dyn_page_mark_grown(base, base, base, end, slot + 1u);
        tls->range_hint = slot + 1u;
        return;
    }
    atomic_store_explicit(&g_ranges[slot], range_encode(base, size),
                          memory_order_release);
    dyn_page_mark_grown(base, base, base, end, slot + 1u);
    tls->range_hint = slot + 1u;
}

static int range_remove(uint32_t base, uint32_t size)
{
    if (base == 0u || size == 0u) return 0;
    uint64_t end = (uint64_t)base + size;
    if (end > 0x100000000ull) return 0;

    uint32_t n = range_count();
    int removed = 0;
    for (uint32_t i = 0; i < n; i++) {
        for (;;) {
            uint64_t old =
                atomic_load_explicit(&g_ranges[i], memory_order_acquire);
            if (old == 0u) break;

            uint32_t lo, len;
            range_decode(old, &lo, &len);
            uint64_t hi = (uint64_t)lo + len;
            if (end <= lo || base >= hi) break;

            int has_left = lo < base;
            int has_right = end < hi;
            uint64_t replacement = 0u;
            if (has_left && has_right) {
                /* Keep the left remainder in this slot and append the right
                 * remainder.  The removed gap keeps them from coalescing. */
                replacement = range_encode(lo, (uint32_t)(base - lo));
                if (!atomic_compare_exchange_strong_explicit(
                        &g_ranges[i], &old, replacement, memory_order_acq_rel,
                        memory_order_acquire))
                    continue;
                dyn_page_unmark(base, (uint32_t)(end - base), i + 1u);
                /* The right remainder is appended under a new slot; clear the
                 * old hint so the add can publish the new slot id cleanly. */
                dyn_page_unmark((uint32_t)end, (uint32_t)(hi - end), i + 1u);
                range_epoch_bump();
                wc3_guest_range_add((uint32_t)end, (uint32_t)(hi - end));
                removed = 1;
                break;
            }
            if (has_left)
                replacement = range_encode(lo, (uint32_t)(base - lo));
            else if (has_right)
                replacement =
                    range_encode((uint32_t)end, (uint32_t)(hi - end));

            if (atomic_compare_exchange_strong_explicit(
                    &g_ranges[i], &old, replacement, memory_order_acq_rel,
                    memory_order_acquire)) {
                dyn_page_unmark(base, (uint32_t)(end - base), i + 1u);
                range_epoch_bump();
                removed = 1;
                break;
            }
        }
    }
    return removed;
}

/* Cold: the 1 MiB page-map fill used to be inlined into every validator
 * (wc3_guest_ok, wc3_guest_range_ok, wc3_guest_static_overlap).  That
 * pushed the fill's register pressure onto the hot path: the product
 * frame of wc3_guest_ok saved x19..x22 and a frame pointer before the
 * first guest-call validation, on 185 M calls in the boot/menu profile.
 * Keeping the fill out of line leaves the validators leaf-shaped; the
 * first validation pays one call, every later one pays a load and a
 * branch.  The function still runs at most once per process. */
#define GUEST_STATIC_ARENA_COUNT \
    (sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0])

/* Sorted coalescent union of wc3_guest_arenas, built once by
 * static_page_map_init() before the ready release store.  The exact static
 * validator runs on seams and overlap pages, where the single-arena page-map
 * fast path defers; a binary search of the union answers the same connected
 * coverage test without walking the unsorted arena table on every fallback.
 * Adjacent intervals merge (static_range_ok advances across a touching seam),
 * and gaps remain separate. */
static Wc3GuestArena g_static_union[GUEST_STATIC_ARENA_COUNT];
static unsigned g_static_union_count;

static void static_union_build(void)
{
    const unsigned n = (unsigned)GUEST_STATIC_ARENA_COUNT;
    unsigned count = 0u;
    for (unsigned i = 0u; i < n; i++) {
        const Wc3GuestArena a = wc3_guest_arenas[i];
        if (a.lo >= a.hi) continue;
        unsigned j = count;
        while (j > 0u && g_static_union[j - 1u].lo > a.lo) {
            g_static_union[j] = g_static_union[j - 1u];
            j--;
        }
        g_static_union[j] = a;
        count++;
    }
    unsigned out = 0u;
    for (unsigned i = 0u; i < count; i++) {
        if (out == 0u || g_static_union[i].lo > g_static_union[out - 1u].hi) {
            g_static_union[out++] = g_static_union[i];
        } else if (g_static_union[i].hi > g_static_union[out - 1u].hi) {
            g_static_union[out - 1u].hi = g_static_union[i].hi;
        }
    }
    g_static_union_count = out;
}

/* Exact static coverage for a call that ran before the map was published.
 * The hot fallback (ready == 1) uses the sorted union instead. */
static int static_range_ok_walk(uint32_t base, uint64_t hi)
{
    uint64_t cur = base;
    for (;;) {
        int advanced = 0;
        for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
            if (cur < wc3_guest_arenas[i].lo || cur >= wc3_guest_arenas[i].hi) continue;
            cur = wc3_guest_arenas[i].hi;
            advanced = 1;
            if (cur >= hi) return 1;
        }
        if (!advanced) return 0;
    }
}

static __attribute__((noinline)) void static_page_map_init(void)
{
    memset(wc3_guest_page_map, 0, sizeof wc3_guest_page_map);
    for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
        uint32_t lo = wc3_guest_arenas[i].lo;
        uint32_t hi = wc3_guest_arenas[i].hi;
        if (lo >= hi) continue;
        uint32_t first = lo >> GUEST_PAGE_SHIFT;
        uint32_t last = (hi - 1u) >> GUEST_PAGE_SHIFT;
        uint8_t id = (uint8_t)(i + 1u);
        for (uint32_t p = first; p <= last; p++) {
            if (wc3_guest_page_map[p] == 0u)
                wc3_guest_page_map[p] = id;
            else if (wc3_guest_page_map[p] != id)
                wc3_guest_page_map[p] = GUEST_PAGE_OVERLAP;
        }
    }
    static_union_build();
    /* Publish the arena union after the fill: W2's inline reader and the
     * union reader load ready with acquire, so they either take the canonical
     * function (which builds both tables) or see complete tables.  The fills
     * are idempotent and run before guest threads start (wc3_guest_static_init
     * / wc3_guest_memory_init, and the legacy boot path), so there is one
     * builder and no lock is needed; a second *concurrent* builder is not
     * supported -- it would re-enter the leading memset -- and is not
     * reachable from either init path. */
    __atomic_store_n(&wc3_guest_page_map_ready, 1, __ATOMIC_RELEASE);
}

/* The O(1) static-arena accept rule lives in guest_memory.h as
 * wc3_guest_ok_static(), because W2's inline fast path must use exactly the
 * same condition.  A page shared by two arenas is not decided there, so the
 * caller falls back to the exact linear form below; this cannot widen the
 * accepted set. */

/* Exact static check.  A range may cross a seam between two arenas that are
 * both mapped and touch (the heap and the HLE heap, the stack and the worker
 * stacks, two adjacent images), so the exact form uses the union instead of
 * requiring one table entry to contain the whole range.  The as-built table
 * coalesced those seams when it seeded its range log; keeping the union here
 * avoids narrowing the accepted set while the page map stays a single-arena
 * fast path.  Gaps remain separate, so this cannot accept unmapped holes.
 * On the published path the union is already sorted and coalesced, so a
 * binary search replaces the unsorted arena walk; pre-publication callers
 * keep that exact walk.  An empty request keeps its inclusive upper-bound
 * contract and uses the published union's closed point coverage. */
static int static_range_ok(uint32_t base, uint32_t size)
{
    uint64_t hi = (uint64_t)base + size;
    if (hi > 0x100000000ull) return 0;
    const int published =
        __atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE) != 0;
    if (size == 0u) {
        if (!published) {
            for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
                if (base >= wc3_guest_arenas[i].lo && base <= wc3_guest_arenas[i].hi) return 1;
            }
            return 0;
        }
        /* Every static arena is non-empty (lo < hi), so the historical
         * inclusive upper-bound contract for an empty request matches the
         * closed point coverage of the coalesced union. */
        const unsigned n = g_static_union_count;
        unsigned first = 0u, last = n;
        while (first < last) {
            const unsigned mid = first + ((last - first) >> 1);
            if (g_static_union[mid].lo <= base)
                first = mid + 1u;
            else
                last = mid;
        }
        if (first != 0u)
            return base <= g_static_union[first - 1u].hi;
        return 0;
    }

    if (!published)
        return static_range_ok_walk(base, hi);

    const unsigned n = g_static_union_count;
    unsigned first = 0u, last = n;
    while (first < last) {
        const unsigned mid = first + ((last - first) >> 1);
        if (g_static_union[mid].lo <= base)
            first = mid + 1u;
        else
            last = mid;
    }
    if (first != 0u) {
        const Wc3GuestArena *a = &g_static_union[first - 1u];
        if (hi <= a->hi) return 1;
    }
    return 0;
}

/* Static-layout overlap used by the runtime image allocator.  Unlike the
 * validator, a zero-size or wrapping range is invalid here: the allocator
 * would otherwise treat the whole address space as free.  Worker TEBs and the
 * guard page above the worker stacks are part of the layout even though they
 * are not guest-visible ranges. */
int wc3_guest_static_overlap(uint32_t base, uint32_t size)
{
    uint64_t lo = base, hi = (uint64_t)base + size;
    if (base == 0u || !size || hi > 0x100000000ull) return 1;
    for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
        if (lo < wc3_guest_arenas[i].hi && wc3_guest_arenas[i].lo < hi) return 1;
    }
    static const struct { uint32_t lo, hi; } extra[] = {
        {GUEST_THREAD_TEB_BASE,
         GUEST_THREAD_TEB_BASE + GUEST_THREAD_MAX * 0x00001000u},
        {GUEST_THREAD_STACK_BASE +
             GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE,
         GUEST_THREAD_STACK_BASE +
             GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE + 0x00001000u},
    };
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) {
        if (lo < extra[i].hi && extra[i].lo < hi) return 1;
    }
    return 0;
}

int wc3_guest_range_ok(uint32_t base, uint32_t size)
{
    uint64_t hi = (uint64_t)base + size;
    if (hi > 0x100000000ull) return 0;

    GuestRangeTls *tls = &g_range_tls;
    const uint64_t epoch =
        atomic_load_explicit(&g_range_epoch, memory_order_acquire);
    range_cache_sync_epoch(tls, epoch);
    for (uint32_t i = 0; i < GUEST_RANGE_CACHE_WAYS; i++) {
        const uint64_t cached = tls->cached_ranges[i];
        if (cached == 0u) continue;
        uint32_t lo, len;
        range_decode(cached, &lo, &len);
        if (base >= lo && hi <= (uint64_t)lo + len) return 1;
    }

    uint32_t n = range_count();

    /* O-07: the page hint names one range that fully covers the page.  It is
     * only a candidate: the whole request is still checked against that
     * range's exact bounds, so a stale hint can cause a fallback but never a
     * wider accepted set.  A page shared by two ranges is 0xFFFF and falls
     * back to the exact scan. */
    const uint16_t dyn =
        atomic_load_explicit(&g_dyn_page_id[base >> GUEST_PAGE_SHIFT],
                             memory_order_acquire);
    if (dyn != 0u && dyn != GUEST_DYN_PAGE_OVERFLOW) {
        uint32_t slot = (uint32_t)dyn - 1u;
        if (slot < n) {
            uint64_t value = atomic_load_explicit(&g_ranges[slot],
                                                  memory_order_acquire);
            if (value != 0u) {
                uint32_t lo, len;
                range_decode(value, &lo, &len);
                if (base >= lo && hi <= (uint64_t)lo + len) {
                    range_cache_store(tls, value);
                    return 1;
                }
            }
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        uint64_t value = atomic_load_explicit(&g_ranges[i],
                                              memory_order_acquire);
        if (value == 0u) continue;
        uint32_t lo, len;
        range_decode(value, &lo, &len);
        if (base >= lo && hi <= (uint64_t)lo + len) {
            range_cache_store(tls, value);
            return 1;
        }
    }
    return 0;
}

uint32_t wc3_guest_range_clamp(uint32_t base, uint32_t size)
{
    if (!size) return 0;

    /* A cached range is a mapped range that is still valid at this epoch:
     * removals invalidate the cache, additions only widen ranges.  If it
     * covers the whole request, clamping cannot change the size. */
    GuestRangeTls *tls = &g_range_tls;
    const uint64_t epoch =
        atomic_load_explicit(&g_range_epoch, memory_order_acquire);
    range_cache_sync_epoch(tls, epoch);
    for (uint32_t i = 0; i < GUEST_RANGE_CACHE_WAYS; i++) {
        const uint64_t cached = tls->cached_ranges[i];
        if (cached == 0u) continue;
        uint32_t lo, len;
        range_decode(cached, &lo, &len);
        const uint64_t hi = (uint64_t)lo + len;
        if (base >= lo && (uint64_t)base < hi &&
            size <= (uint64_t)(hi - base))
            return size;
    }

    uint32_t n = range_count();

    /* The as-built clamp had this page fast path.  Keep it while the table
     * moves to the target owner: the hint names one range that fully covers
     * the page, and the exact bounds below still decide how much is safe.
     * A stale hint only costs the scan. */
    if (size <= GUEST_DYN_CLAMP_FAST_MAX) {
        uint16_t dyn = atomic_load_explicit(&g_dyn_page_id[base >> GUEST_PAGE_SHIFT],
                                            memory_order_acquire);
        if (dyn != 0u && dyn != GUEST_DYN_PAGE_OVERFLOW) {
            uint32_t slot = (uint32_t)dyn - 1u;
            if (slot < n) {
                uint64_t value = atomic_load_explicit(&g_ranges[slot],
                                                      memory_order_acquire);
                if (value != 0u) {
                    uint32_t lo, len;
                    range_decode(value, &lo, &len);
                    uint64_t hi = (uint64_t)lo + len;
                    if (base >= lo && (uint64_t)base < hi) {
                        uint64_t avail = hi - base;
                        return size < avail ? size : (uint32_t)avail;
                    }
                }
            }
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        uint64_t value = atomic_load_explicit(&g_ranges[i],
                                              memory_order_acquire);
        if (value == 0u) continue;
        uint32_t lo, len;
        range_decode(value, &lo, &len);
        uint64_t hi = (uint64_t)lo + len;
        if (base < lo || (uint64_t)base >= hi) continue;
        uint64_t avail = hi - base;
        return size < avail ? size : (uint32_t)avail;
    }
    return 0;
}

int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    /* Empty ranges keep the historical static_range_ok contract, which treats
     * addr == arena.hi as inside; the page map marks only pages touched by
     * [lo, hi), so it cannot express that boundary. */
    if (size == 0u) {
        const int sr = static_range_ok(addr, 0u);
        if (sr) {
            WC3_PC(WC3_PC_GUEST_OK_SCAN);
            return 1;
        }
        const int rr = wc3_guest_range_ok(addr, 0u);
        WC3_PC(rr ? WC3_PC_GUEST_OK_RANGE : WC3_PC_GUEST_OK_MISS);
        return rr;
    }

    /* The legacy boot path owns the mappings and never calls
     * wc3_guest_memory_init(), but the static arena table is immutable.  Build
     * its page map on first use so the shim can take the O(1) path without a
     * second owner for [0, 4 GiB).  Callers that already reached the O(1) test
     * have built the map as well; the load is one acquire and the init is
     * idempotent. */
    if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE))
        static_page_map_init();

    const uint8_t id = wc3_guest_page_map[addr >> GUEST_PAGE_SHIFT];

    /* id == 0 means no static arena overlaps this page, so no arena can
     * contain a range starting here: skip the static scan. */
    if (id == 0u) {
        const int rr = wc3_guest_range_ok(addr, size);
        WC3_PC(rr ? WC3_PC_GUEST_OK_RANGE : WC3_PC_GUEST_OK_MISS);
        return rr;
    }
    /* A single non-overlap id only says that one arena owns the first page;
     * the request may still cross a mapped seam into the next arena, and an
     * overlapping page has no single owner at all.  Both need the exact
     * static-union check before the dynamic table is consulted. */
    {
        const int sr = static_range_ok(addr, size);
        if (sr) {
            WC3_PC(WC3_PC_GUEST_OK_SCAN);
            return 1;
        }
        const int rr = wc3_guest_range_ok(addr, size);
        WC3_PC(rr ? WC3_PC_GUEST_OK_RANGE : WC3_PC_GUEST_OK_MISS);
        return rr;
    }
}

int wc3_guest_ok(uint32_t addr, uint32_t size)
{
    WC3_PC(WC3_PC_GUEST_OK_CALLS);
    /* W2: the accept rule and the fast path are one function.  A positive
     * answer is final; everything else continues in wc3_guest_ok_scan(), which
     * is this function minus the test just made -- the inline caller that saw
     * wc3_guest_ok_static() decline lands in exactly the same place. */
    if (size != 0u) {
        if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE))
            static_page_map_init();
        if (wc3_guest_ok_static(addr, size) > 0) {
            WC3_PC(WC3_PC_GUEST_OK_STATIC);
            return 1;
        }
    }
    return wc3_guest_ok_scan(addr, size);
}

uint32_t wc3_guest_clamp(uint32_t addr, uint32_t size)
{
    /* The page map is built once and read-only afterwards, same as the
     * wc3_guest_ok path.  A single non-overlap id means exactly one static
     * arena owns this page, so it is also the first containing arena the
     * linear scan below would select.  Zero, overlap, an invalid id, or an
     * address outside the named arena falls through to that exact scan. */
    if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE))
        static_page_map_init();
    uint8_t id = wc3_guest_page_map[addr >> GUEST_PAGE_SHIFT];
    if (id != 0u && id != GUEST_PAGE_OVERLAP) {
        size_t i = (size_t)id - 1u;
        if (i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0] &&
            addr >= wc3_guest_arenas[i].lo && addr < wc3_guest_arenas[i].hi) {
            uint32_t avail = wc3_guest_arenas[i].hi - addr;
            return size < avail ? size : avail;
        }
    }

    for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
        if (addr < wc3_guest_arenas[i].lo || addr >= wc3_guest_arenas[i].hi) continue;
        uint32_t avail = wc3_guest_arenas[i].hi - addr;
        return size < avail ? size : avail;
    }
    return wc3_guest_range_clamp(addr, size);
}

int wc3_guest_reserve(uint32_t base, uint32_t size)
{
    if (!g_platform || !g_platform->mem.reserve) return -1;
    if (base == 0u || size == 0u) return -1;
    return g_platform->mem.reserve(g_platform->mem.ctx, base, size);
}

int wc3_guest_commit(uint32_t base, uint32_t size)
{
    if (!g_platform || !g_platform->mem.commit) return -1;
    if (base == 0u || size == 0u) return -1;
    if (g_platform->mem.commit(g_platform->mem.ctx, base, size) != 0) return -1;
    wc3_guest_range_add(base, size);
    return 0;
}

int wc3_guest_map(uint32_t base, uint32_t size)
{
    if (wc3_guest_reserve(base, size) != 0) return -1;
    if (wc3_guest_commit(base, size) != 0) {
        if (g_platform->mem.release)
            g_platform->mem.release(g_platform->mem.ctx, base, size);
        return -1;
    }
    return 0;
}

int wc3_guest_decommit(uint32_t base, uint32_t size)
{
    if (!g_platform || !g_platform->mem.decommit) return -1;
    if (base == 0u || size == 0u) return -1;
    int rc = g_platform->mem.decommit(g_platform->mem.ctx, base, size);
    if (rc == 0) (void)range_remove(base, size);
    return rc;
}

int wc3_guest_protect(uint32_t base, uint32_t size, uint32_t prot)
{
    if (!g_platform || !g_platform->mem.protect) return -1;
    return g_platform->mem.protect(g_platform->mem.ctx, base, size, prot);
}

int wc3_guest_unmap(uint32_t base, uint32_t size)
{
    if (!g_platform || !g_platform->mem.release) return -1;
    if (base == 0u || size == 0u) return -1;
    int rc = g_platform->mem.release(g_platform->mem.ctx, base, size);
    if (rc == 0) (void)range_remove(base, size);
    return rc;
}

void wc3_guest_static_init(void)
{
    if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE))
        static_page_map_init();
}

int wc3_guest_memory_init(const Wc3Platform *platform)
{
    if (!platform || !platform->mem.reserve || !platform->mem.commit ||
        !platform->mem.release)
        return -1;
    if (g_platform) return -1;
    g_platform = platform;
    wc3_guest_static_init();

    for (size_t i = 0; i < sizeof g_core / sizeof g_core[0]; i++) {
        if (wc3_guest_map(g_core[i].base, g_core[i].size) != 0) {
            /* Roll back everything mapped by this init. */
            for (size_t k = 0; k < i; k++)
                (void)wc3_guest_unmap(g_core[k].base, g_core[k].size);
            g_platform = NULL;
            return -1;
        }
    }
    return 0;
}

/* E6.3: volatile orders the access but is not an aliasing contract.  The
 * accessors are used on guest memory that the compiler otherwise sees through
 * unrelated types, so each width gets a may_alias type.  The qualifier is on
 * the pointee, next to volatile: the load/store stays ordered and cannot be
 * merged or elided, while the compiler no longer assumes it cannot alias the
 * surrounding state. */
#if defined(__GNUC__) || defined(__clang__)
#define WC3_MAY_ALIAS __attribute__((may_alias))
#else
#define WC3_MAY_ALIAS
#endif

typedef uint8_t wc3_guest_u8 WC3_MAY_ALIAS;
typedef uint16_t wc3_guest_u16 WC3_MAY_ALIAS;
typedef uint32_t wc3_guest_u32 WC3_MAY_ALIAS;

uint8_t wc3_rd8g(uint32_t addr)
{
    return *(volatile wc3_guest_u8 *)guest_host_ptr(addr);
}

uint16_t wc3_rd16g(uint32_t addr)
{
    return *(volatile wc3_guest_u16 *)guest_host_ptr(addr);
}

uint32_t wc3_rd32g(uint32_t addr)
{
    return *(volatile wc3_guest_u32 *)guest_host_ptr(addr);
}

void wc3_wr8g(uint32_t addr, uint8_t value)
{
    *(volatile wc3_guest_u8 *)guest_host_ptr(addr) = value;
}

void wc3_wr16g(uint32_t addr, uint16_t value)
{
    *(volatile wc3_guest_u16 *)guest_host_ptr(addr) = value;
}

void wc3_wr32g(uint32_t addr, uint32_t value)
{
    *(volatile wc3_guest_u32 *)guest_host_ptr(addr) = value;
}

uint32_t wc3_arg32(const CPU *cpu, unsigned n)
{
    return wc3_rd32g(cpu->esp + 4u + n * 4u);
}

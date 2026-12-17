/*
 * T0: the dynamic guest-range page hint must stay a hint.
 *
 * This is a white-box test: it includes the implementation so it can observe
 * the internal 16-bit page hint directly.  The public range check is still
 * exercised for every acceptance and rejection; the page table is only an
 * additional assertion about the fast path's bookkeeping.
 */
#include "../runtime/guest/guest_memory.c"

#include <stdint.h>
#include <stdio.h>

static int failures;

static void fail_u16(const char *what, uint32_t addr, uint16_t want,
                     uint16_t got)
{
    fprintf(stderr, "FAIL %s at 0x%08X: want 0x%04X, got 0x%04X\n", what, addr,
            want, got);
    failures++;
}

static void expect_page(uint32_t addr, uint16_t want)
{
    uint16_t got = atomic_load_explicit(&g_dyn_page_id[addr >> GUEST_PAGE_SHIFT],
                                        memory_order_relaxed);
    if (got != want) fail_u16("page hint", addr, want, got);
}

static void expect_ok(uint32_t base, uint32_t size, int want)
{
    int got = wc3_guest_range_ok(base, size);
    if (got != want) {
        fprintf(stderr, "FAIL range_ok(0x%08X, 0x%X): want %d, got %d\n", base,
                size, want, got);
        failures++;
    }
}

static void expect_guest(uint32_t base, uint32_t size, int want)
{
    int got = wc3_guest_ok(base, size);
    if (got != want) {
        fprintf(stderr, "FAIL guest_ok(0x%08X, 0x%X): want %d, got %d\n", base,
                size, want, got);
        failures++;
    }
}

static void reset_range_cache(void)
{
    for (uint32_t i = 0; i < GUEST_RANGE_CACHE_WAYS; i++)
        g_range_tls.cached_ranges[i] = 0u;
    g_range_tls.cached_epoch = 0u;
}

static void reset_ranges(void)
{
    for (uint32_t i = 0; i < GUEST_RANGE_MAX; i++)
        atomic_store_explicit(&g_ranges[i], 0u, memory_order_relaxed);
    atomic_store_explicit(&g_range_count, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_range_overflow, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_range_epoch, 0u, memory_order_relaxed);
    for (uint32_t i = 0; i < GUEST_PAGE_COUNT; i++)
        atomic_store_explicit(&g_dyn_page_id[i], 0u, memory_order_relaxed);
    reset_range_cache();
    g_range_tls.range_hint = 0u;
}

/* The HLE validator used to seed the static layout into its own coalescing
 * range log.  With one target registry, the static page map and exact union
 * path must still accept the same layout, including the ver-IX86-3 image and
 * a range that crosses a seam between two adjacent arenas. */
static void test_static_layout_and_seams(void)
{
    reset_ranges();
    expect_guest(GUEST_IMAGE_VER, 0x1000u, 1);
    expect_guest(GUEST_HEAP_BASE + GUEST_HEAP_SIZE - 0x1000u, 0x2000u, 1);
    expect_guest(GUEST_HEAP_BASE + GUEST_HEAP_SIZE, 0u, 1);
    expect_guest(0x20000000u, 0x1000u, 0);

    if (!wc3_guest_static_overlap(GUEST_IMAGE_VER, 0x1000u)) {
        fprintf(stderr, "FAIL static overlap missed ver-IX86-3\n");
        failures++;
    }
    if (wc3_guest_static_overlap(0x20000000u, 0x1000u)) {
        fprintf(stderr, "FAIL static overlap accepted a free gap\n");
        failures++;
    }
    if (!wc3_guest_static_overlap(0u, 1u)) {
        fprintf(stderr, "FAIL static overlap accepted a null range\n");
        failures++;
    }
}

static void test_aligned_merge_and_split(void)
{
    reset_ranges();

    /* A page-aligned range marks exactly its fully covered pages. */
    wc3_guest_range_add(0x20001000u, 0x3000u);
    expect_page(0x20000000u, 0u);
    expect_page(0x20001000u, 1u);
    expect_page(0x20002000u, 1u);
    expect_page(0x20003000u, 1u);
    expect_page(0x20004000u, 0u);
    expect_ok(0x20001000u, 0x3000u, 1);
    expect_ok(0x20002000u, 0x2000u, 1);
    expect_ok(0x20000FFFu, 0x3001u, 0);

    /* Re-adding the same range must not turn its own page id into overlap. */
    wc3_guest_range_add(0x20001000u, 0x3000u);
    expect_page(0x20001000u, 1u);
    expect_page(0x20002000u, 1u);
    expect_page(0x20003000u, 1u);

    /* Adjacent ranges coalesce into the same slot and keep the same id. */
    wc3_guest_range_add(0x20004000u, 0x1000u);
    expect_page(0x20004000u, 1u);
    expect_ok(0x20001000u, 0x4000u, 1);

    /* Removing the first page clears only that page's hint. */
    if (!range_remove(0x20001000u, 0x1000u)) {
        fprintf(stderr, "FAIL range_remove first page\n");
        failures++;
    }
    expect_page(0x20001000u, 0u);
    expect_page(0x20002000u, 1u);
    expect_page(0x20003000u, 1u);
    expect_page(0x20004000u, 1u);
    expect_ok(0x20001000u, 0x1000u, 0);
    expect_ok(0x20002000u, 0x3000u, 1);
}

static void test_split_remainders(void)
{
    reset_ranges();

    /* Two coalesced pages in slot 0. */
    wc3_guest_range_add(0x20010000u, 0x1000u);
    wc3_guest_range_add(0x20011000u, 0x1000u);
    expect_page(0x20010000u, 1u);
    expect_page(0x20011000u, 1u);

    /* A range in slot 1, then punch a hole in its middle.  The left remainder
     * keeps slot 1, the right remainder is appended in slot 2. */
    wc3_guest_range_add(0x20020000u, 0x4000u);
    expect_page(0x20020000u, 2u);
    expect_page(0x20021000u, 2u);
    expect_page(0x20022000u, 2u);
    expect_page(0x20023000u, 2u);
    if (!range_remove(0x20021000u, 0x1000u)) {
        fprintf(stderr, "FAIL range_remove middle page\n");
        failures++;
    }
    expect_page(0x20020000u, 2u);
    expect_page(0x20021000u, 0u);
    expect_page(0x20022000u, 3u);
    expect_page(0x20023000u, 3u);
    expect_ok(0x20020000u, 0x1000u, 1);
    expect_ok(0x20021000u, 0x1000u, 0);
    expect_ok(0x20022000u, 0x2000u, 1);
    expect_ok(0x20020000u, 0x3000u, 0);

    /* Removing the remainders clears their pages, including the split slots. */
    range_remove(0x20020000u, 0x1000u);
    expect_page(0x20020000u, 0u);
    range_remove(0x20022000u, 0x2000u);
    expect_page(0x20022000u, 0u);
    expect_page(0x20023000u, 0u);
    expect_ok(0x20022000u, 0x2000u, 0);
}

static void test_partial_pages(void)
{
    reset_ranges();

    /* No page is wholly covered, so no hint may be published. */
    wc3_guest_range_add(0x30000001u, 0x2u);
    expect_page(0x30000000u, 0u);
    expect_ok(0x30000001u, 0x2u, 1);

    /* A later aligned range on the next page is independent. */
    wc3_guest_range_add(0x30001000u, 0x1000u);
    expect_page(0x30001000u, 2u);
    expect_ok(0x30001000u, 0x1000u, 1);
    expect_ok(0x30000001u, 0x2u, 1);

    range_remove(0x30000001u, 0x2u);
    expect_page(0x30000000u, 0u);
    expect_page(0x30001000u, 2u);
    range_remove(0x30001000u, 0x1000u);
    expect_page(0x30001000u, 0u);
}

static void test_incremental_growth(void)
{
    reset_ranges();

    /* A page-aligned range, then a growth into the previous page that does not
     * complete it: the boundary page must stay unmarked. */
    wc3_guest_range_add(0x20002000u, 0x1000u);
    expect_page(0x20002000u, 1u);
    wc3_guest_range_add(0x20001800u, 0xA00u);
    expect_page(0x20001000u, 0u);
    expect_page(0x20002000u, 1u);
    expect_ok(0x20001800u, 0x1800u, 1);

    /* Completing the page indexes it through the same slot. */
    wc3_guest_range_add(0x20001000u, 0x800u);
    expect_page(0x20001000u, 1u);
    expect_page(0x20002000u, 1u);
    expect_ok(0x20001000u, 0x2000u, 1);

    /* An addition only widens a range, so it must not touch a page that was
     * already covered before it: the page keeps a foreign hint instead of
     * being re-published (as a whole-range re-mark would). */
    atomic_store_explicit(&g_dyn_page_id[0x20001000u >> GUEST_PAGE_SHIFT], 7u,
                          memory_order_relaxed);
    wc3_guest_range_add(0x20003000u, 0x1000u);
    expect_page(0x20001000u, 7u);
    expect_page(0x20003000u, 1u);
    expect_ok(0x20001000u, 0x1000u, 1);   /* stale hint falls back to the scan */
    expect_ok(0x20001000u, 0x3000u, 1);

    /* Adding never invalidates a reader's cached range: only a removal can
     * narrow one. */
    const uint64_t epoch =
        atomic_load_explicit(&g_range_epoch, memory_order_relaxed);
    wc3_guest_range_add(0x20001000u, 0x1000u);    /* contained: no-op */
    wc3_guest_range_add(0x20005000u, 0x1000u);    /* new slot */
    if (atomic_load_explicit(&g_range_epoch, memory_order_relaxed) != epoch) {
        fprintf(stderr, "FAIL epoch bumped by an addition\n");
        failures++;
    }
    expect_page(0x20001000u, 7u);
}

static void test_stale_hint_cannot_widen(void)
{
    reset_ranges();

    /* A hint naming an empty slot must fall back to the exact scan. */
    atomic_store_explicit(&g_dyn_page_id[0x40000000u >> GUEST_PAGE_SHIFT], 1u,
                          memory_order_relaxed);
    expect_ok(0x40000000u, 0x1000u, 0);

    /* A hint naming a real slot with different bounds must also fall back. */
    wc3_guest_range_add(0x40001000u, 0x1000u);
    atomic_store_explicit(&g_dyn_page_id[0x40000000u >> GUEST_PAGE_SHIFT], 1u,
                          memory_order_relaxed);
    expect_ok(0x40000000u, 0x1000u, 0);
    expect_ok(0x40001000u, 0x1000u, 1);

    /* An overlap marker always uses the exact scan, even when the range is
     * genuinely present. */
    atomic_store_explicit(&g_dyn_page_id[0x40001000u >> GUEST_PAGE_SHIFT],
                          GUEST_DYN_PAGE_OVERFLOW, memory_order_relaxed);
    reset_range_cache();
    expect_ok(0x40001000u, 0x1000u, 1);

    range_remove(0x40001000u, 0x1000u);
    expect_page(0x40001000u, GUEST_DYN_PAGE_OVERFLOW);
    expect_ok(0x40001000u, 0x1000u, 0);
}

static void test_slot_reuse_after_removal(void)
{
    reset_ranges();

    /* Fill every slot with a range that cannot coalesce with its neighbours. */
    for (uint32_t i = 0; i < GUEST_RANGE_MAX; i++)
        wc3_guest_range_add(0x10000000u + i * 0x10000u, 0x1000u);
    if (atomic_load_explicit(&g_range_overflow, memory_order_relaxed) != 0u) {
        fprintf(stderr, "FAIL overflow before the table was full\n");
        failures++;
    }

    /* The page hint must address every slot, including the top of the
     * 4096-entry table. */
    expect_page(0x10000000u + 255u * 0x10000u, 256u);
    expect_page(0x10000000u + 300u * 0x10000u, 301u);

    /* A full table is a genuine drop and must be counted. */
    reset_range_cache();
    wc3_guest_range_add(0x30000000u, 0x1000u);
    expect_ok(0x30000000u, 0x1000u, 0);
    if (atomic_load_explicit(&g_range_overflow, memory_order_relaxed) != 1u) {
        fprintf(stderr, "FAIL a full table did not count the drop\n");
        failures++;
    }

    /* Removing one range frees a slot; the next add must reuse it instead of
     * widening the overflow count. */
    if (!range_remove(0x10000000u, 0x1000u)) {
        fprintf(stderr, "FAIL removal of a live range failed\n");
        failures++;
    }
    wc3_guest_range_add(0x30000000u, 0x1000u);
    reset_range_cache();
    expect_ok(0x30000000u, 0x1000u, 1);
    if (atomic_load_explicit(&g_range_overflow, memory_order_relaxed) != 1u) {
        fprintf(stderr, "FAIL a reused slot counted as overflow\n");
        failures++;
    }
    /* The ranges that kept their slots still resolve.  The fill strides by
     * 0x10000, so the second range starts at 0x10010000, not 0x10001000. */
    reset_range_cache();
    expect_ok(0x10010000u, 0x1000u, 1);
}

static void test_hint_covers_full_table(void)
{
    reset_ranges();

    /* A full table must stay addressable from the page hint.  The stride keeps
     * every range disjoint from its neighbours, so the fill cannot coalesce. */
    for (uint32_t i = 0; i < GUEST_RANGE_MAX; i++) {
        uint32_t base = 0x20000000u + i * 0x20000u;
        wc3_guest_range_add(base, 0x1000u);
        reset_range_cache();
        expect_ok(base, 0x1000u, 1);
        expect_page(base, (uint16_t)(i + 1u));
    }
    if (atomic_load_explicit(&g_range_overflow, memory_order_relaxed) != 0u) {
        fprintf(stderr, "FAIL the hint fill overflowed the table\n");
        failures++;
    }
    /* The last add published its slot as this thread's commit hint, and a
     * repeat of the same commit is served by that slot alone. */
    if (g_range_tls.range_hint != GUEST_RANGE_MAX) {
        fprintf(stderr, "FAIL commit hint %u, want %u\n",
                g_range_tls.range_hint, GUEST_RANGE_MAX);
        failures++;
    }
    uint32_t before =
        atomic_load_explicit(&g_range_count, memory_order_relaxed);
    wc3_guest_range_add(0x20000000u + (GUEST_RANGE_MAX - 1u) * 0x20000u,
                        0x1000u);
    if (atomic_load_explicit(&g_range_count, memory_order_relaxed) != before) {
        fprintf(stderr, "FAIL a repeat commit grew the table\n");
        failures++;
    }
}

/* W2: the inline static-arena fast path must answer exactly what the
 * canonical validator answers, on every shape the validator distinguishes:
 * arena interiors, exact ends, seams, the overlap page, dynamic-only ranges,
 * zero size, unmapped holes and wrap-around.  A disagreement here is a
 * fail-open/fail-closed bug, not a performance question. */
static void expect_fast_matches(uint32_t base, uint32_t size)
{
    const int canonical = wc3_guest_ok(base, size);
    const int fast = wc3_guest_ok_fast(base, size);
    if (canonical != fast) {
        fprintf(stderr,
                "FAIL fast path(0x%08X, 0x%X): canonical %d, fast %d\n", base,
                size, canonical, fast);
        failures++;
    }
    /* The fast path defers to wc3_guest_ok_scan() with the static test already
     * made, so that entry point must be indistinguishable from the canonical
     * one whenever the static test declines. */
    if (wc3_guest_ok_static(base, size) != 1) {
        const int scan = wc3_guest_ok_scan(base, size);
        if (scan != canonical) {
            fprintf(stderr,
                    "FAIL scan path(0x%08X, 0x%X): canonical %d, scan %d\n",
                    base, size, canonical, scan);
            failures++;
        }
    }
}

static void test_static_fast_path_equivalence(void)
{
    reset_ranges();
    /* One dynamic-only range, plus one that touches a static arena seam. */
    wc3_guest_range_add(0x24000000u, 0x2000u);

    /* Cold: the page map is not published, so every fast call must defer to the
     * canonical function.  This is the boot ordering (the first guest access
     * builds the map). */
    __atomic_store_n(&wc3_guest_page_map_ready, 0, __ATOMIC_RELEASE);
    /* The decision helper itself must not build the map: only the canonical
     * function may.  Otherwise a cold call could observe a half-built map. */
    if (wc3_guest_ok_static(GUEST_IMAGE_GAME, 0x1000u) != -1) {
        fprintf(stderr, "FAIL the cold fast path did not defer\n");
        failures++;
    }
    if (__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "FAIL the cold fast path built the map by itself\n");
        failures++;
    }
    if (wc3_guest_ok_fast(GUEST_IMAGE_GAME, 0x1000u) != 1) {
        fprintf(stderr, "FAIL the cold fast path did not fall back to 1\n");
        failures++;
    }
    if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "FAIL the fast path did not build the page map\n");
        failures++;
    }
    expect_fast_matches(GUEST_IMAGE_GAME + 0x01000000u, 0x0u);

    /* Warm: every arena, its last byte, the byte past its end, and the
     * historical size == 0 contract at that boundary. */
    for (unsigned i = 0; i < wc3_guest_arena_count; i++) {
        const uint32_t lo = wc3_guest_arenas[i].lo;
        const uint64_t hi = wc3_guest_arenas[i].hi;
        if (lo == 0u || hi <= lo || hi > UINT64_C(0xFFFFFFFF)) continue;
        expect_fast_matches(lo, (uint32_t)(hi - lo));
        expect_fast_matches(lo, 1u);
        expect_fast_matches((uint32_t)hi - 1u, 1u);
        expect_fast_matches((uint32_t)hi, 1u);
        expect_fast_matches((uint32_t)hi, 0u);
    }

    static const struct {
        uint32_t base;
        uint32_t size;
    } cases[] = {
        {GUEST_IMAGE_GAME, 0x1000u},                       /* static hit */
        {GUEST_IMAGE_GAME, 0x01000000u},                   /* whole image */
        {GUEST_IMAGE_GAME + 0x00FFF000u, 0x2000u},         /* over the end */
        {GUEST_HLE_BASE, 0x1000u},                         /* overlap page */
        {GUEST_HEAP_BASE + GUEST_HEAP_SIZE - 0x1000u, 0x2000u}, /* seam */
        {GUEST_HEAP_BASE + GUEST_HEAP_SIZE, 0x0u},         /* hi contract */
        {GUEST_STACK_BASE, 0x1000u},
        {GUEST_TEB_BASE, 0x1000u},
        {GUEST_THREAD_TEB_BASE, 0x1000u},
        {GUEST_IMAGE_VER, 1u},
        {GUEST_IMAGE_MSSFAST, 0x00020000u},                /* exact arena */
        {GUEST_IMAGE_MSSFAST, 0x00020001u},                /* one byte over */
        {0x24000000u, 0x1000u},                            /* dynamic only */
        {0x24000000u, 0x2000u},                            /* dynamic whole */
        {0x24000000u, 0x2001u},                            /* dynamic over */
        {0x20000000u, 0x1000u},                            /* unmapped hole */
        {0xFFFFFFF0u, 0x20u},                              /* wraps */
        {0u, 0u},
        {0u, 1u},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        expect_fast_matches(cases[i].base, cases[i].size);

    /* The fast path must actually decide the common cases itself; otherwise the
     * equivalence above would hold trivially by always falling back. */
    if (wc3_guest_ok_static(GUEST_IMAGE_GAME, 0x1000u) != 1) {
        fprintf(stderr, "FAIL the game image is not served by the fast path\n");
        failures++;
    }
    if (wc3_guest_ok_static(GUEST_HLE_BASE, 0x1000u) != -1) {
        fprintf(stderr, "FAIL the overlap page must defer to the validator\n");
        failures++;
    }
    if (wc3_guest_ok_static(GUEST_IMAGE_GAME + 0x00FFF000u, 0x2000u) != -1) {
        fprintf(stderr, "FAIL a range over an arena end must defer\n");
        failures++;
    }
    if (wc3_guest_ok_static(GUEST_IMAGE_GAME, 0u) != -1) {
        fprintf(stderr, "FAIL size == 0 must defer to the validator\n");
        failures++;
    }
}

/* Reference copy of the pre-union exact walk.  The published union is a
 * derived cache: on every endpoint shape (interiors, seams, overlaps, gaps,
 * wrap-around and size zero) static_range_ok() must match this walk. */
static int reference_static_range_ok(uint32_t base, uint32_t size)
{
    uint64_t hi = (uint64_t)base + size;
    if (hi > 0x100000000ull) return 0;
    if (size == 0u) {
        for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
            if (base >= wc3_guest_arenas[i].lo &&
                base <= wc3_guest_arenas[i].hi)
                return 1;
        }
        return 0;
    }
    uint64_t cur = base;
    for (;;) {
        int advanced = 0;
        for (size_t i = 0; i < sizeof wc3_guest_arenas / sizeof wc3_guest_arenas[0]; i++) {
            if (cur < wc3_guest_arenas[i].lo ||
                cur >= wc3_guest_arenas[i].hi)
                continue;
            cur = wc3_guest_arenas[i].hi;
            advanced = 1;
            if (cur >= hi) return 1;
        }
        if (!advanced) return 0;
    }
}

static void test_static_union_equivalence(void)
{
    wc3_guest_static_init();
    if (g_static_union_count == 0u) {
        fprintf(stderr, "FAIL static union was not built\n");
        failures++;
        return;
    }
    for (unsigned i = 1u; i < g_static_union_count; i++) {
        if (g_static_union[i - 1u].hi >= g_static_union[i].lo) {
            fprintf(stderr,
                    "FAIL static union intervals %u and %u overlap or touch\n",
                    i - 1u, i);
            failures++;
        }
    }

    uint32_t pts[GUEST_STATIC_ARENA_COUNT * 6u + 8u];
    unsigned n = 0u;
    pts[n++] = 0u;
    pts[n++] = 1u;
    pts[n++] = 0xFFFFFFFEu;
    pts[n++] = 0xFFFFFFFFu;
    for (unsigned i = 0u; i < wc3_guest_arena_count; i++) {
        const uint32_t lo = wc3_guest_arenas[i].lo;
        const uint32_t hi = wc3_guest_arenas[i].hi;
        pts[n++] = lo;
        pts[n++] = lo + 1u;
        pts[n++] = lo ? lo - 1u : 0u;
        pts[n++] = hi;
        pts[n++] = hi ? hi - 1u : 0u;
        pts[n++] = hi != UINT32_MAX ? hi + 1u : hi;
        (void)hi;
    }
    for (unsigned i = 0u; i < n; i++) {
        const uint32_t base = pts[i];
        static const uint32_t sizes[] = {
            0u, 1u, 2u, 0x1000u, 0x01000000u, 0xFFFFFFFFu
        };
        for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
            if (static_range_ok(base, sizes[k]) !=
                reference_static_range_ok(base, sizes[k])) {
                fprintf(stderr,
                        "FAIL static union(0x%08X, 0x%X): %d vs reference %d\n",
                        base, sizes[k], static_range_ok(base, sizes[k]),
                        reference_static_range_ok(base, sizes[k]));
                failures++;
            }
        }
        for (unsigned j = 0u; j < n; j++) {
            if (pts[j] <= base) continue;
            const uint32_t size = pts[j] - base;
            if (static_range_ok(base, size) !=
                reference_static_range_ok(base, size)) {
                fprintf(stderr,
                        "FAIL static union span(0x%08X, 0x%X): %d vs reference %d\n",
                        base, size, static_range_ok(base, size),
                        reference_static_range_ok(base, size));
                failures++;
            }
        }
    }

    /* Before publication the derived union must not decide: the linear fallback
     * has to answer a seam request, including the size == 0 boundary contract,
     * exactly as the canonical path will. */
    __atomic_store_n(&wc3_guest_page_map_ready, 0, __ATOMIC_RELEASE);
    if (static_range_ok(GUEST_HEAP_BASE + GUEST_HEAP_SIZE - 0x1000u,
                        0x2000u) != 1) {
        fprintf(stderr, "FAIL pre-publication static seam walk\n");
        failures++;
    }
    if (static_range_ok(GUEST_VA_BASE + GUEST_VA_SIZE, 0u) != 1 ||
        static_range_ok(GUEST_VA_BASE + GUEST_VA_SIZE + 1u, 0u) != 0) {
        fprintf(stderr, "FAIL pre-publication static size==0 walk\n");
        failures++;
    }
    wc3_guest_static_init();
}

/* The validator can hold thousands of disjoint dynamic ranges.  A thread that
 * alternates among a few of them must not fall back to the linear scan when
 * the page hint is absent (partial or unaligned starts); removals must still
 * invalidate every cached way through the epoch. */
static void test_range_cache_multiple(void)
{
    reset_ranges();

    static const uint32_t bases[5] = {
        0x50000001u, 0x50010001u, 0x50020001u, 0x50030001u, 0x50040001u
    };
    const uint32_t size = 0x800u;
    for (unsigned i = 0; i < 4u; i++) {
        wc3_guest_range_add(bases[i], size);
        expect_page(bases[i], 0u); /* partial page: no dynamic page hint */
    }

    for (unsigned i = 0; i < 4u; i++) {
        expect_ok(bases[i], size, 1);
        expect_ok(bases[i] + 0x100u, size - 0x100u, 1);
    }

    unsigned cached = 0u;
    for (uint32_t i = 0; i < GUEST_RANGE_CACHE_WAYS; i++)
        if (g_range_tls.cached_ranges[i] != 0u) cached++;
    if (cached != GUEST_RANGE_CACHE_WAYS) {
        fprintf(stderr, "FAIL range cache holds %u ways, want %u\n",
                cached, GUEST_RANGE_CACHE_WAYS);
        failures++;
    }

    /* A fifth range evicts one way; every range must still resolve. */
    wc3_guest_range_add(bases[4], size);
    for (unsigned i = 0; i < 5u; i++)
        expect_ok(bases[i], size, 1);

    /* Clamp answers a fully covered request immediately; a partial request
     * returns the containing range's remaining span. */
    for (unsigned i = 0; i < 5u; i++) {
        if (wc3_guest_range_clamp(bases[i] + 0x100u, 0x100u) != 0x100u) {
            fprintf(stderr, "FAIL clamp full range at 0x%08X\n",
                    bases[i] + 0x100u);
            failures++;
        }
    }
    if (wc3_guest_range_clamp(bases[0] + 0x100u, 0x1000u) != size - 0x100u) {
        fprintf(stderr, "FAIL clamp partial range\n");
        failures++;
    }

    /* Removal bumps the epoch and must drop every cached way, not just the
     * most recent one. */
    expect_ok(bases[3] + 0x100u, 0x100u, 1);
    if (!range_remove(bases[3], size)) {
        fprintf(stderr, "FAIL range_remove for cache invalidation\n");
        failures++;
    }
    expect_ok(bases[3] + 0x100u, 0x100u, 0);
    if (wc3_guest_range_clamp(bases[3] + 0x100u, 0x100u) != 0u) {
        fprintf(stderr, "FAIL clamp accepted a removed range\n");
        failures++;
    }
    for (unsigned i = 0; i < 3u; i++)
        expect_ok(bases[i] + 0x100u, 0x100u, 1);
}

int main(void)
{
    test_aligned_merge_and_split();
    test_split_remainders();
    test_partial_pages();
    test_incremental_growth();
    test_stale_hint_cannot_widen();
    test_slot_reuse_after_removal();
    test_hint_covers_full_table();
    test_range_cache_multiple();
    test_static_layout_and_seams();
    test_static_fast_path_equivalence();
    test_static_union_equivalence();

    if (failures != 0) {
        fprintf(stderr, "guest memory: %d failure(s)\n", failures);
        return 1;
    }
    printf("guest memory: ok\n");
    return 0;
}

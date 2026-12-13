/*
 * guest_memory.h - fixed 32-bit guest address space for the Android target.
 *
 * The lifted corpus keeps guest virtual addresses in uint32_t and dereferences
 * them as host pointers.  This module owns the mappings that make that legal:
 * the fixed arenas from guest_layout.h, the per-image ranges, and the dynamic
 * ranges a guest VirtualAlloc commits later.
 *
 * The range table is lock-free and supports explicit slot removal.
 * runtime/guest must not take a host lock (AGENTS.md), and the common path is
 * bootstrap or one guest thread reserving an arena slot.  Readers use
 * acquire/release on the entry count and still bounds-check the entry.
 */
#ifndef WC3_GUEST_MEMORY_H
#define WC3_GUEST_MEMORY_H

#include <stdint.h>

#include "cpu.h"
#include "platform.h"
#include "wc3_perf_counters.h"   /* W0: no-ops outside a PERF debug build */

#ifdef __cplusplus
extern "C" {
#endif

/* Build the immutable static-arena page map without owning any mapping.  The
 * legacy boot path calls this before guest threads start; the new path gets
 * it from wc3_guest_memory_init(). */
void wc3_guest_static_init(void);

/* Static-layout overlap used by the runtime image allocator.  Returns 1 for an
 * overlap or an invalid range, 0 when the range is outside the fixed layout. */
int wc3_guest_static_overlap(uint32_t base, uint32_t size);

/* Map the core arenas required before any guest code runs.  Returns 0 on
 * success, -1 on a missing platform or an address conflict. */
int wc3_guest_memory_init(const Wc3Platform *platform);

/* Reserve [base, base+size) without making it accessible.  The caller commits
 * it later with wc3_guest_commit(). */
int wc3_guest_reserve(uint32_t base, uint32_t size);

/* Reserve and commit in one step.  Used for fixed arenas and image mappings. */
int wc3_guest_map(uint32_t base, uint32_t size);

int wc3_guest_commit(uint32_t base, uint32_t size);
int wc3_guest_decommit(uint32_t base, uint32_t size);
int wc3_guest_protect(uint32_t base, uint32_t size, uint32_t prot);
int wc3_guest_unmap(uint32_t base, uint32_t size);

/* Register a range that was mapped outside wc3_guest_map(), for example the
 * D3D9 staging arena.  The range is accepted by wc3_guest_ok() immediately. */
void wc3_guest_range_add(uint32_t base, uint32_t size);

/* All-or-nothing and clamp checks, matching the old HLE contract. */
int wc3_guest_ok(uint32_t addr, uint32_t size);
/* wc3_guest_ok() without the O(1) single-arena test: for callers that already
 * ran wc3_guest_ok_static() and saw it decline.  Same accept set. */
int wc3_guest_ok_scan(uint32_t addr, uint32_t size);
uint32_t wc3_guest_clamp(uint32_t addr, uint32_t size);

/* W2: static-arena fast path (docs/research/CP0_PROFILE_PERF_2026-12-13.md
 * §11.4 W2).
 *
 * wc3_guest_ok() cost 2.66 % self in the boot/menu profile: it is called once
 * per legacy memory helper and once per thin-bridge pointer, and the caller
 * pays a real host call even though the O(1) static page map answers the
 * common case.  The inline form below decides only that case -- "the whole
 * range lies inside one immutable static arena" -- and returns -1 for
 * everything else, which sends the caller to the canonical function.
 *
 * It cannot widen the accepted set: the accept condition is the single copy
 * that wc3_guest_ok() itself uses (static_page_ok was folded into it), on the
 * same arena table and the same page map.  size == 0 (whose historical
 * contract accepts base == arena.hi), seams between touching arenas, the
 * dynamic range table, overflow and the lazy map build all stay in the
 * out-of-line function.
 *
 * A miss continues in wc3_guest_ok_scan(), which is wc3_guest_ok() minus the
 * static accept test this inline form has already run.  That keeps one copy
 * of the accept rule and removes the second page-map probe a miss used to
 * issue; the miss path no longer pays a host call plus a repeated O(1) test.
 *
 * Publication is one-way: the fill completes, then the ready flag is stored
 * with release and read here with acquire.  The table and the map are
 * immutable after that, so the fast path cannot observe a half-built map. */
#define WC3_GUEST_PAGE_SHIFT 12u
#define WC3_GUEST_PAGE_COUNT (1u << (32u - WC3_GUEST_PAGE_SHIFT))
#define WC3_GUEST_PAGE_OVERLAP 0xFFu

typedef struct Wc3GuestArena {
    uint32_t lo;
    uint32_t hi;
} Wc3GuestArena;

/* One byte per 4 KiB guest page: 0 = no static arena, 1..count = arena id,
 * WC3_GUEST_PAGE_OVERLAP = two arenas share the page.  Owned by
 * runtime/guest/guest_memory.c; read-only here. */
extern const Wc3GuestArena wc3_guest_arenas[];
extern const unsigned wc3_guest_arena_count;
extern uint8_t wc3_guest_page_map[WC3_GUEST_PAGE_COUNT];
extern int wc3_guest_page_map_ready;

/* 1: the whole range is inside one static arena.  -1: not decided here, use
 * wc3_guest_ok().  Never 0: a rejection needs the dynamic table and the exact
 * static union, so the fast path always defers it. */
static inline int wc3_guest_ok_static(uint32_t addr, uint32_t size)
{
    if (size == 0u) return -1;
    if (!__atomic_load_n(&wc3_guest_page_map_ready, __ATOMIC_ACQUIRE))
        return -1;
    const uint64_t hi = (uint64_t)addr + (uint64_t)size;
    if (hi > UINT64_C(0x100000000)) return -1;
    const uint8_t id = wc3_guest_page_map[addr >> WC3_GUEST_PAGE_SHIFT];
    if (id == 0u || id == WC3_GUEST_PAGE_OVERLAP) return -1;
    const unsigned i = (unsigned)id - 1u;
    if (i >= wc3_guest_arena_count) return -1;
    const Wc3GuestArena *a = &wc3_guest_arenas[i];
    if (addr < a->lo || hi > a->hi) return -1;
    return 1;
}

static inline int wc3_guest_ok_fast(uint32_t addr, uint32_t size)
{
    WC3_PC(WC3_PC_GUEST_FAST_CALLS);
    const int r = wc3_guest_ok_static(addr, size);
    if (r > 0) {
        WC3_PC(WC3_PC_GUEST_FAST_HIT);
        return 1;
    }
    return wc3_guest_ok_scan(addr, size);
}

/* Exposed for tests and for callers that need the dynamic-range subset. */
int wc3_guest_range_ok(uint32_t base, uint32_t size);
uint32_t wc3_guest_range_clamp(uint32_t base, uint32_t size);

/* Guest accessors used by the HLE layer.  They are volatile loads/stores so a
 * bad address faults at the caller, not inside a library helper. */
uint8_t wc3_rd8g(uint32_t addr);
uint16_t wc3_rd16g(uint32_t addr);
uint32_t wc3_rd32g(uint32_t addr);
void wc3_wr8g(uint32_t addr, uint8_t value);
void wc3_wr16g(uint32_t addr, uint16_t value);
void wc3_wr32g(uint32_t addr, uint32_t value);

/* Argument n of a cdecl guest call: [esp+4+n*4]. */
uint32_t wc3_arg32(const CPU *cpu, unsigned n);

#ifdef __cplusplus
}
#endif

#endif /* WC3_GUEST_MEMORY_H */

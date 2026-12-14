/*
 * wc3_perf_counters.h - W0 measurement counters.
 *
 * Normative owner: docs/research/CP0_PROFILE_PERF_2026-12-13.md, §11.4 (W0).
 *
 * The CP-0 sampler gives sample shares but not the quantities that decide
 * whether a candidate is worth its risk: how dispatch entries resolve, how
 * often the range validator is answered by the O(1) page map, how many
 * elements h_qsort moves.  These counters answer exactly those questions and
 * exist only in an ad-hoc debug build with the PERF tag
 * (config/debug_tags.txt: "PERF (Perfetto/counters)"); a product build turns
 * every bump into `((void)0)` and carries neither the counter array nor the
 * dump function.
 *
 * Rules for a bump site:
 *   - the counters are diagnostic, so a bump must never change control flow,
 *     ordering, or the value a function returns;
 *   - `WC3_PC_ADD` does not evaluate its second argument in release, so it
 *     must be side-effect free;
 *   - counters are `_Atomic` because guest threads dispatch concurrently
 *     (GUEST_THREAD_MAX); relaxed order is enough, the numbers are a sample.
 *
 * T0: tests/perf_counters_test.c, registered as `perf_counters`.
 */
#ifndef WC3_DIAG_WC3_PERF_COUNTERS_H
#define WC3_DIAG_WC3_PERF_COUNTERS_H

#include "wc3_debug.h"

/* One row per measured quantity.  The order is the dump order; both are
 * owned by this header and runtime/diag/wc3_perf_counters.c. */
enum {
    /* Dispatcher: how a call target resolved, and how deep the tail chain
     * went.  `CHAIN0` is a dispatch that ran exactly one body, `CHAIN3P`
     * folds four or more. */
    WC3_PC_DISP_HLE = 0,
    WC3_PC_DISP_LIFTED,
    WC3_PC_DISP_DYN,
    WC3_PC_DISP_PENDING,     /* dispatch_jmp deferred into an open depth */
    WC3_PC_DISP_CHAIN0,
    WC3_PC_DISP_CHAIN1,
    WC3_PC_DISP_CHAIN2,
    WC3_PC_DISP_CHAIN3P,
    /* Range validator: which rule answered wc3_guest_ok(). */
    WC3_PC_GUEST_OK_CALLS,
    WC3_PC_GUEST_OK_STATIC,      /* O(1) page-map hit, same page as one arena */
    WC3_PC_GUEST_OK_SCAN,        /* exact static-union scan (seam/overlap) */
    WC3_PC_GUEST_OK_RANGE,       /* committed dynamic range table */
    WC3_PC_GUEST_OK_MISS,
    WC3_PC_GUEST_FAST_CALLS,     /* wc3_guest_ok_fast() entries */
    WC3_PC_GUEST_FAST_HIT,       /* answered by the inline page-map test */
    /* h_qsort: elements per call and comparisons, the two numbers that decide
     * whether the ordering-preserving path is already cheap enough (W1b).
     * The last two split the total by path: W1b's merge only runs for the one
     * comparator (and width) whose tie behaviour was established, so a build
     * that never enters it would show `merge=0` and an A/B against the
     * insertion path would measure nothing.  Without this split that failure
     * is silent: the totals move by ~0 and the reader cannot tell "the gate
     * never fired" from "the gate fired and the merge is not faster". */
    WC3_PC_QSORT_CALLS,
    WC3_PC_QSORT_ELEMS,
    WC3_PC_QSORT_CMPS,
    WC3_PC_QSORT_MERGE,          /* calls that took the gated merge path */
    WC3_PC_QSORT_MERGE_ELEMS,    /* elements those calls sorted */
    WC3_PC_MAX
};

#if WC3_DEBUG && WC3_DEBUG_PERF
#ifdef __cplusplus
extern "C" {
#endif
void wc3_pc_bump(unsigned which, unsigned long long n);
unsigned long long wc3_pc_get(unsigned which);
/* Print the whole table to stderr.  `why` names the trigger in the line. */
void wc3_pc_dump(const char *why);
#ifdef __cplusplus
}
#endif
#define WC3_PC(which)        wc3_pc_bump((which), 1ull)
#define WC3_PC_ADD(which, n) wc3_pc_bump((which), (n))
#else
#define WC3_PC(which)        ((void)0)
#define WC3_PC_ADD(which, n) ((void)0)
#endif

#endif /* WC3_DIAG_WC3_PERF_COUNTERS_H */

/*
 * wc3_perf_counters.c - W0 measurement counters (see wc3_perf_counters.h).
 *
 * Every consumer links this file, but only a `-DWC3_DEBUG_TAGS=PERF` debug
 * build gives it any content: in any other configuration the translation unit
 * is empty and the header's bump macros are `((void)0)`.
 *
 * The dump is triggered from the bump path rather than from a render frame so
 * the counters also work when no D3D9 device exists (headless DUT, a stalled
 * menu).  Printing every 2^26 bumps keeps a 30 s window at a handful of
 * lines: dispatch alone runs in the hundreds of millions.
 */
#include "wc3_perf_counters.h"

#if WC3_DEBUG && WC3_DEBUG_PERF

#include <stdatomic.h>
#include <stdio.h>

static _Atomic unsigned long long g_pc[WC3_PC_MAX];
static _Atomic unsigned long long g_bumps;

#define WC3_PC_DUMP_EVERY (1ull << 26)

void wc3_pc_bump(unsigned which, unsigned long long n)
{
    if (which >= (unsigned)WC3_PC_MAX || n == 0ull) return;
    atomic_fetch_add_explicit(&g_pc[which], n, memory_order_relaxed);
    /* `new` is 1 on the first bump, so the first dump lands after a full
     * window rather than on the very first counter read. */
    const unsigned long long seen =
        atomic_fetch_add_explicit(&g_bumps, 1ull, memory_order_relaxed) + 1ull;
    if ((seen & (WC3_PC_DUMP_EVERY - 1ull)) == 0ull)
        wc3_pc_dump("periodic");
}

unsigned long long wc3_pc_get(unsigned which)
{
    if (which >= (unsigned)WC3_PC_MAX) return 0ull;
    return atomic_load_explicit(&g_pc[which], memory_order_relaxed);
}

static unsigned long long pc(unsigned which)
{
    return atomic_load_explicit(&g_pc[which], memory_order_relaxed);
}

void wc3_pc_dump(const char *why)
{
    /* One block, one write.  stderr is unbuffered, so a single fwrite of a
     * block shorter than PIPE_BUF reaches a logcat pipe in one piece; four
     * separate fprintf calls could be interleaved by a second guest thread
     * that dumps at the same time (this runs from the bump path of any
     * thread), and the reader would then mix two windows.  The format is
     * unchanged: tools/analysis/summarize_perf_log.py parses it. */
    char buf[1024];
    const int n = snprintf(
        buf, sizeof buf,
        "[perf] %s\n"
        "[perf] disp hle=%llu lifted=%llu dyn=%llu pending=%llu "
        "chain=%llu/%llu/%llu/%llu\n"
        "[perf] guest_ok calls=%llu static=%llu scan=%llu range=%llu "
        "miss=%llu fast=%llu/%llu\n"
        "[perf] qsort calls=%llu elems=%llu cmps=%llu "
        "merge=%llu merge_elems=%llu\n",
        why ? why : "dump",
        pc(WC3_PC_DISP_HLE), pc(WC3_PC_DISP_LIFTED),
        pc(WC3_PC_DISP_DYN), pc(WC3_PC_DISP_PENDING),
        pc(WC3_PC_DISP_CHAIN0), pc(WC3_PC_DISP_CHAIN1),
        pc(WC3_PC_DISP_CHAIN2), pc(WC3_PC_DISP_CHAIN3P),
        pc(WC3_PC_GUEST_OK_CALLS), pc(WC3_PC_GUEST_OK_STATIC),
        pc(WC3_PC_GUEST_OK_SCAN), pc(WC3_PC_GUEST_OK_RANGE),
        pc(WC3_PC_GUEST_OK_MISS), pc(WC3_PC_GUEST_FAST_HIT),
        pc(WC3_PC_GUEST_FAST_CALLS),
        pc(WC3_PC_QSORT_CALLS), pc(WC3_PC_QSORT_ELEMS),
        pc(WC3_PC_QSORT_CMPS), pc(WC3_PC_QSORT_MERGE),
        pc(WC3_PC_QSORT_MERGE_ELEMS));
    if (n <= 0) return;
    /* A truncated block would print a line the reader calls unknown, which is
     * the honest outcome; it can only happen if a counter row is added
     * without growing the buffer. */
    const size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1u;
    fwrite(buf, 1, len, stderr);
    fflush(stderr);
}

#endif /* WC3_DEBUG && WC3_DEBUG_PERF */

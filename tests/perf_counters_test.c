/*
 * perf_counters_test.c - T0 for the W0 measurement counters.
 *
 * Two builds, same source (tools/run_tests.py, `perf_counters`):
 *   -DWC3_DEBUG=1 -DWC3_DEBUG_PERF=1  counters exist; arithmetic, bounds and
 *                                     the dump text are checked;
 *   -DWC3_DEBUG=0 -DWC3_DEBUG_PERF=0  the module is NOT linked.  The build
 *                                     and link succeed only if WC3_PC /
 *                                     WC3_PC_ADD expand to nothing, which is
 *                                     the release-cost claim BV-10 makes.
 *
 * The owner of the counter set is runtime/diag/wc3_perf_counters.h; this test
 * pins the observable contract, not the intents behind each row.
 */
#include "wc3_perf_counters.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            g_fail = 1;                                                      \
        }                                                                    \
    } while (0)

#if WC3_DEBUG && WC3_DEBUG_PERF

static int dump_contains(const char *path, const char *needle)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1u, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

/* Length of one dump block: from the trigger line to the newline after the
 * qsort line.  The block is written with a single fwrite, so it has to stay
 * under PIPE_BUF (4096) for an unbuffered write to a pipe to be atomic; that
 * is what keeps two guest threads from interleaving their lines. */
static size_t dump_block_length(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1u, f);
    fclose(f);
    buf[n] = '\0';
    const char *start = strstr(buf, "[perf] t0-case");
    if (!start) return 0;
    const char *end = strstr(start, "[perf] qsort");
    if (!end) return 0;
    end = strchr(end, '\n');
    return end ? (size_t)(end - start) + 1u : 0;
}

#endif

int main(int argc, char **argv)
{
#if WC3_DEBUG && WC3_DEBUG_PERF
    /* Adds are per row and do not leak into a neighbour. */
    const unsigned long long cmps = wc3_pc_get(WC3_PC_QSORT_CMPS);
    WC3_PC(WC3_PC_QSORT_CMPS);
    WC3_PC_ADD(WC3_PC_QSORT_CMPS, 41ull);
    CHECK(wc3_pc_get(WC3_PC_QSORT_CMPS) == cmps + 42ull);

    const unsigned long long elems = wc3_pc_get(WC3_PC_QSORT_ELEMS);
    WC3_PC_ADD(WC3_PC_QSORT_ELEMS, 7ull);
    CHECK(wc3_pc_get(WC3_PC_QSORT_ELEMS) == elems + 7ull);
    CHECK(wc3_pc_get(WC3_PC_QSORT_CMPS) == cmps + 42ull);

    /* Every row is independently addressable. */
    for (unsigned i = 0; i < (unsigned)WC3_PC_MAX; i++)
        CHECK(wc3_pc_get(i) < (1ull << 62));

    /* A zero add and an out-of-range index are no-ops, not memory unsafety. */
    const unsigned long long calls = wc3_pc_get(WC3_PC_QSORT_CALLS);
    wc3_pc_bump((unsigned)WC3_PC_QSORT_CALLS, 0ull);
    CHECK(wc3_pc_get(WC3_PC_QSORT_CALLS) == calls);
    const unsigned long long last = wc3_pc_get((unsigned)WC3_PC_MAX - 1u);
    wc3_pc_bump((unsigned)WC3_PC_MAX, 1ull);
    wc3_pc_bump((unsigned)WC3_PC_MAX + 99u, 1ull);
    CHECK(wc3_pc_get((unsigned)WC3_PC_MAX) == 0ull);
    CHECK(wc3_pc_get((unsigned)WC3_PC_MAX - 1u) == last);

    /* The dump is one line per group plus the trigger, and it is the only
     * shape a device log reader has to parse.  With an argument the file is
     * kept so the T0 gate can feed the emitter's own text to the summariser:
     * a renamed field on either side must fail there, not produce an empty
     * device summary. */
    const char *path = argc > 1 ? argv[1] : "perf_counters_test.out";
    WC3_PC(WC3_PC_QSORT_CALLS);
    fflush(stderr);
    const int saved = dup(fileno(stderr));
    CHECK(saved >= 0);
    CHECK(freopen(path, "w", stderr) != NULL);
    wc3_pc_dump("t0-case");
    fflush(stderr);
    if (saved >= 0) {
        dup2(saved, fileno(stderr));
        close(saved);
    }
    CHECK(dump_contains(path, "[perf] t0-case"));
    CHECK(dump_contains(path, "disp hle="));
    CHECK(dump_contains(path, "chain="));
    CHECK(dump_contains(path, "guest_ok calls="));
    CHECK(dump_contains(path, "qsort calls="));
    /* W1b split: a flat A/B is unreadable without the merge share, because
     * the gate is per comparator and width. */
    CHECK(dump_contains(path, "merge="));
    CHECK(dump_contains(path, "merge_elems="));
    /* One block per dump, short enough for a single atomic pipe write. */
    {
        const size_t block = dump_block_length(path);
        CHECK(block > 0u && block < 4096u);
    }
    if (argc <= 1) remove(path);
#else
    /* Release shape: nothing to call.  If a macro ever expands to a function,
     * this object fails to link (the counter module is not on the link line). */
    (void)argc;
    (void)argv;
    WC3_PC(WC3_PC_QSORT_CMPS);
    WC3_PC_ADD(WC3_PC_QSORT_ELEMS, 1ull);
    CHECK(1);
#endif
    if (g_fail) return 1;
    printf("perf counters: ok (%s)\n",
           (WC3_DEBUG && WC3_DEBUG_PERF) ? "counting" : "no-op");
    return 0;
}

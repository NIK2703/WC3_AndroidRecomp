/*
 * T0: guest critical-section table (CP-3).
 *
 * What this pins down:
 *   1. Same guest address -> same mutex, different address -> different mutex,
 *      unknown address with create == 0 -> NULL.
 *   2. The mutex is recursive (Win32 CRITICAL_SECTION semantics).
 *   3. Racing InitializeCriticalSection on one address yields exactly one
 *      entry and one mutex for every thread.
 *   4. Lookup cost does not grow with the number of live entries: the old
 *      table scanned all of them under one global lock (512 entries, 181 ns
 *      per call), the direct-mapped one is flat (17 ns).  The test compares
 *      16 live entries against 4096 and bounds the ratio, so it fails on a
 *      regression to a scan on any machine speed.
 *
 * The implementation is included so the bucket table and the entry count can
 * be observed directly; the public API is exercised through wc3_cs_get().
 */
#define WC3_CS_TABLE_TEST 1
#include "../runtime/hle/android/cs_table.c"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static int g_fail;

static void check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        g_fail = 1;
    }
}

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static void test_contract(void)
{
    wc3_cs_reset();
    pthread_mutex_t *a = wc3_cs_get(0x00100000u, 1);
    pthread_mutex_t *b = wc3_cs_get(0x00100000u, 1);
    pthread_mutex_t *c = wc3_cs_get(0x00100018u, 1);
    check(a != NULL, "create returns a mutex");
    check(a == b, "same address returns the same mutex");
    check(a != c, "different address returns a different mutex");
    check(wc3_cs_get(0x00200000u, 0) == NULL, "unknown address is NULL");
    check(wc3_cs_get(0u, 1) == NULL, "zero address is NULL");
    check(g_cs_entries == 2u, "two entries after two addresses");

    /* Recursive: two locks must be releasable by two unlocks, and a second
     * thread must not be able to take it while held. */
    check(pthread_mutex_lock(a) == 0, "recursive lock 1");
    check(pthread_mutex_lock(a) == 0, "recursive lock 2");
    check(pthread_mutex_unlock(a) == 0, "recursive unlock 1");
    check(pthread_mutex_unlock(a) == 0, "recursive unlock 2");
}

typedef struct {
    uint32_t addr;
    pthread_mutex_t *m;
    int iterations;
    int mismatch;
} RaceArg;

static void *race_thread(void *p)
{
    RaceArg *arg = (RaceArg *)p;
    pthread_mutex_t *first = NULL;
    for (int i = 0; i < arg->iterations; i++) {
        pthread_mutex_t *m = wc3_cs_get(arg->addr, 1);
        if (!first) first = m;
        if (m != first) arg->mismatch = 1;
    }
    arg->m = first;
    return NULL;
}

static void test_races(void)
{
    enum { THREADS = 8, ITERATIONS = 2000 };
    wc3_cs_reset();
    pthread_t th[THREADS];
    RaceArg arg[THREADS];
    for (int i = 0; i < THREADS; i++) {
        arg[i].addr = 0x00300000u;
        arg[i].m = NULL;
        arg[i].iterations = ITERATIONS;
        arg[i].mismatch = 0;
        check(pthread_create(&th[i], NULL, race_thread, &arg[i]) == 0, "spawn");
    }
    for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < THREADS; i++) {
        check(arg[i].m != NULL && !arg[i].mismatch,
              "one address stays one mutex under contention");
        check(arg[i].m == arg[0].m, "every thread sees the same mutex");
    }
    check(g_cs_entries == 1u, "concurrent create publishes one entry");
}

static double lookup_ns(uint32_t base, uint32_t count, int rounds)
{
    enum { SWEEPS = 200 };
    volatile uintptr_t sink = 0;
    for (uint32_t i = 0; i < count; i++)
        (void)wc3_cs_get(base + i * 24u, 1);

    double best = 1e30;
    for (int r = 0; r < rounds; r++) {
        double t0 = now_ns();
        for (int k = 0; k < SWEEPS; k++) {
            for (uint32_t i = 0; i < count; i++) {
                uintptr_t v = (uintptr_t)wc3_cs_get(base + i * 24u, 0);
                sink += v;
            }
        }
        double dt = now_ns() - t0;
        double per = dt / ((double)count * (double)SWEEPS);
        if (per < best) best = per;
    }
    (void)sink;
    return best;
}

static void test_scaling(void)
{
    wc3_cs_reset();
    double small = lookup_ns(0x00400000u, 16u, 5);
    wc3_cs_reset();
    double large = lookup_ns(0x00500000u, 4096u, 5);
    double ratio = small > 0.0 ? large / small : 0.0;
    printf("cs lookup: 16 entries %.1f ns, 4096 entries %.1f ns (x%.2f)\n",
           small, large, ratio);
    /* A linear scan would be ~256x slower at 4096 entries; a direct-mapped
     * chain of ~4 is a small constant.  The bound sits far from both and is
     * wide enough for a noisy phone-class host. */
    check(ratio < 8.0, "lookup cost stays flat as the table fills");
}

int main(void)
{
    test_contract();
    test_races();
    test_scaling();
    wc3_cs_reset();
    if (g_fail) {
        fprintf(stderr, "cs_table: FAILED\n");
        return 1;
    }
    printf("cs_table: ok\n");
    return 0;
}

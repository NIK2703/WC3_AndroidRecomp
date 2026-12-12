/*
 * thread_affinity.h - CPU affinity policy for the Android product.
 *
 * Normative design: docs/research/THREAD_CORE_PARTITION_2026-12-12.md.
 *
 * The guest main thread owns one selected core (MAIN = {m}).  Every other
 * thread must stay off it; the pure helpers below define the mask algebra and
 * are usable from a host T0 test without any Android header.  The Linux
 * implementation (syscalls, /proc scan, supervisor) lives in
 * thread_affinity.c.
 */
#ifndef WC3_PLATFORM_ANDROID_THREAD_AFFINITY_H
#define WC3_PLATFORM_ANDROID_THREAD_AFFINITY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline unsigned wc3_affinity_count(unsigned long long mask)
{
    unsigned n = 0;
    while (mask) {
        mask &= mask - 1ull;
        ++n;
    }
    return n;
}

static inline int wc3_affinity_has(unsigned long long mask, int cpu)
{
    return cpu >= 0 && cpu < 64 && (mask & (1ull << (unsigned)cpu)) != 0ull;
}

/* All CPUs except the main one; 0 when the policy is not applicable.
 * min_cores keeps the two-core case out: compressing every child into the
 * single remaining core costs more than the occasional main-core hit. */
static inline unsigned long long
wc3_affinity_child_mask(unsigned long long cpus, int main_cpu,
                        unsigned min_cores)
{
    if (!wc3_affinity_has(cpus, main_cpu)) return 0ull;
    if (wc3_affinity_count(cpus) < min_cores) return 0ull;
    return cpus & ~(1ull << (unsigned)main_cpu);
}

/* Fast (big) cluster: capacity within 70% of the fastest non-main core.
 * Unknown capacities mean "do not guess": return all non-main cores, so the
 * policy degrades to a single class instead of separating on a guess. */
static inline unsigned long long
wc3_affinity_fast_mask(unsigned long long cpus, int main_cpu,
                       const int *caps, unsigned ncaps)
{
    int max_cap = 0;
    unsigned known = 0, total = 0;

    if (!wc3_affinity_has(cpus, main_cpu)) return 0ull;
    for (unsigned cpu = 0; cpu < ncaps && cpu < 64u; ++cpu) {
        if (!wc3_affinity_has(cpus, (int)cpu) || (int)cpu == main_cpu)
            continue;
        ++total;
        if (caps[cpu] > 0) {
            ++known;
            if (caps[cpu] > max_cap) max_cap = caps[cpu];
        }
    }
    if (total == 0 || known != total || max_cap <= 0)
        return wc3_affinity_child_mask(cpus, main_cpu, 3);

    unsigned long long fast = 0ull;
    for (unsigned cpu = 0; cpu < ncaps && cpu < 64u; ++cpu) {
        if (!wc3_affinity_has(cpus, (int)cpu) || (int)cpu == main_cpu)
            continue;
        if ((long long)caps[cpu] * 10 >= (long long)max_cap * 7)
            fast |= 1ull << cpu;
    }
    return fast;
}

/* Startup, before the first pthread_create.  cpus is the captured process
 * cpuset and main_cpu is WC3_MAIN_CPU (-1 when unset).  The published masks
 * are atomic: refresh() may recompute them later. */
void wc3_affinity_init(unsigned long long cpus, int main_cpu);

/* boot_thread, after pin_game_main_thread(): Android may still have been on
 * its narrow starting cpuset when android_main called init().  Re-read the
 * live process cpuset and recompute the masks if the startup snapshot was
 * too narrow.  Keeps the registered main tid; call before the supervisor. */
void wc3_affinity_refresh(int main_cpu);

int wc3_affinity_enabled(void);              /* policy is active */
unsigned long long wc3_affinity_child(void); /* FAST; 0 = keep inherited */
unsigned long long wc3_affinity_fast(void);  /* FAST class; 0 = none */
unsigned long long wc3_affinity_slow(void);  /* SLOW class; 0 = none */

/* boot_thread: register its tid, then start the invariant supervisor. */
void wc3_affinity_set_main_tid(int tid);
void wc3_affinity_start_supervisor(void);

/* Apply a mask to the calling thread; 0 = ok.  One syscall path for the
 * pthread trampoline and for host threads (cache/tap/supervisor). */
int wc3_affinity_apply_current(unsigned long long mask);

#ifdef __cplusplus
}
#endif

#endif /* WC3_PLATFORM_ANDROID_THREAD_AFFINITY_H */

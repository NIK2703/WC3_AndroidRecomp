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
#include <string.h>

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

/* Parse a Linux cpulist ("0-2,4-7").  Malformed tokens are ignored; ids are
 * restricted to the 64-bit product mask.  Returns 0 for an empty/invalid
 * list.  Shared by the cpuset, online and /proc status readers. */
static inline unsigned long long
wc3_affinity_parse_cpu_list(const char *text)
{
    unsigned long long mask = 0;
    const char *p = text;

    if (!p) return 0;
    while (*p) {
        unsigned long first = 0, last = 0;
        int digits = 0, bad = 0, range = 0;

        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
               *p == ',')
            ++p;
        if (!*p) break;

        while (*p >= '0' && *p <= '9') {
            if (first <= 1000u) first = first * 10u + (unsigned)(*p - '0');
            ++digits;
            ++p;
        }
        if (!digits) bad = 1;
        last = first;
        if (!bad && *p == '-') {
            range = 1;
            ++p;
            digits = 0;
            last = 0;
            while (*p >= '0' && *p <= '9') {
                if (last <= 1000u)
                    last = last * 10u + (unsigned)(*p - '0');
                ++digits;
                ++p;
            }
            if (!digits) bad = 1;
        }
        if (!bad && *p && *p != ',' && *p != ' ' && *p != '\t' &&
            *p != '\r' && *p != '\n')
            bad = 1;
        if (!bad) {
            unsigned low, high;
            if (!range) last = first;
            low = first < last ? first : last;
            high = first < last ? last : first;
            if (high >= 64u) high = 63u;
            if (low <= high) {
                for (unsigned cpu = low; cpu <= high; ++cpu)
                    mask |= 1ull << cpu;
            }
        }
        while (*p && *p != ',') ++p;
    }
    return mask;
}

#define WC3_AFFINITY_CGROUP_NONE 0
#define WC3_AFFINITY_CGROUP_V1   1
#define WC3_AFFINITY_CGROUP_V2   2

/* Extract the process cpuset path from /proc/self/cgroup.  A v1 hierarchy
 * with the cpuset controller wins over the v2 unified line when both are
 * present.  Returns 1 and fills version/path when a usable line exists. */
static inline int
wc3_affinity_parse_cgroup(const char *text, int *version,
                          char *path, size_t path_cap)
{
    const char *v1 = NULL, *v2 = NULL;
    size_t v1_len = 0, v2_len = 0;
    const char *line;

    if (version) *version = WC3_AFFINITY_CGROUP_NONE;
    if (path && path_cap) path[0] = '\0';
    if (!text || !version || !path || path_cap < 2) return 0;

    line = text;
    while (line && *line) {
        const char *end = strchr(line, '\n');
        const char *c1, *c2, *p;
        size_t len;

        if (!end) end = line + strlen(line);
        len = (size_t)(end - line);
        if (len && line[len - 1] == '\r') --len;
        c1 = memchr(line, ':', len);
        if (c1) {
            size_t after1 = (size_t)(end - (c1 + 1));
            c2 = memchr(c1 + 1, ':', after1);
        } else {
            c2 = NULL;
        }
        if (c1 && c2 && c2 > c1) {
            const char *ctrl = c1 + 1;
            size_t ctrl_len = (size_t)(c2 - ctrl);
            const char *cpath = c2 + 1;
            size_t path_len = (size_t)((line + len) - cpath);

            if (path_len > 0 && cpath[0] == '/') {
                if (ctrl_len == 0) {
                    if (!v2 && line[0] == '0' && line + 1 == c1) {
                        v2 = cpath;
                        v2_len = path_len;
                    }
                } else {
                    int has_cpuset = 0;
                    p = ctrl;
                    while (p < ctrl + ctrl_len) {
                        const char *tok = p;
                        const char *tok_end = p;
                        while (tok_end < ctrl + ctrl_len &&
                               *tok_end != ',')
                            ++tok_end;
                        if (tok_end - tok == 6 &&
                            memcmp(tok, "cpuset", 6) == 0) {
                            has_cpuset = 1;
                            break;
                        }
                        p = tok_end < ctrl + ctrl_len ? tok_end + 1
                                                       : tok_end;
                    }
                    if (has_cpuset && !v1) {
                        v1 = cpath;
                        v1_len = path_len;
                    }
                }
            }
        }
        if (!*end) break;
        line = end + 1;
    }

    if (v1) {
        if (v1_len + 1 > path_cap) return 0;
        memcpy(path, v1, v1_len);
        path[v1_len] = '\0';
        *version = WC3_AFFINITY_CGROUP_V1;
        return 1;
    }
    if (v2) {
        if (v2_len + 1 > path_cap) return 0;
        memcpy(path, v2, v2_len);
        path[v2_len] = '\0';
        *version = WC3_AFFINITY_CGROUP_V2;
        return 1;
    }
    return 0;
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

/* Read the process cpuset, never a per-thread leader affinity mask.  Order:
 * cgroup cpuset files from /proc/self/cgroup, union of the process thread
 * masks, leader/calling mask, online CPUs.  The union is what keeps a vendor
 * boost window on the leader and RenderThread from replacing the process
 * cpuset with its transient subset. */
int wc3_affinity_process_cpuset(unsigned long long *out);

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

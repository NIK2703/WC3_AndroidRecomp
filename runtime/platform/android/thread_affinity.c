/*
 * thread_affinity.c - Android CPU affinity policy implementation.
 *
 * Normative design: docs/research/THREAD_CORE_PARTITION_2026-12-12.md.
 *
 * Invariant I1: no thread except the guest main thread may have a mask equal
 * to {m}.  A {m} mask can only mean the thread was created while its creator
 * was pinned (AAudio, the Vulkan driver, any shared .so that our
 * __wrap_pthread_create cannot reach), so the supervisor moves such threads
 * to the FAST mask.  The scan is independent of names and creation sites.
 * Names are used only for the P2 class split (DXVK, AudioTrack).
 *
 * The supervisor is the only periodic work here.  It sleeps almost all the
 * time and runs off the hot path: Present, dispatch, HLE and the thin bridge
 * are not touched.
 */
#define _GNU_SOURCE 1

#include "thread_affinity.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "wc3_debug.h"

#if WC3_DEBUG && WC3_DEBUG_CPU
#include <android/log.h>
#define AFF_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3aff", __VA_ARGS__)
#define AFF_LOGE(...) \
    __android_log_print(ANDROID_LOG_ERROR, "wc3aff", __VA_ARGS__)
#else
#define AFF_LOG(...) ((void)0)
#define AFF_LOGE(...) ((void)0)
#endif

static unsigned long long g_cpus;
static unsigned long long g_fast;
static unsigned long long g_slow;
static unsigned long long g_child;
static int g_main_cpu = -1;
static int g_main_tid;
static int g_enabled;
static int g_child_enabled;
static int g_scan_enabled;
static int g_slow_enabled = 1;

static int read_int_file(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) return 0;
    long value = 0;
    int ok = fscanf(file, "%ld", &value) == 1;
    fclose(file);
    if (!ok || value <= 0 || value > INT_MAX) return 0;
    return (int)value;
}

/* Same metric and order as CpuTopology.kt: cpu_capacity first, then the
 * per-cluster topology value.  Missing values return 0, never a guess. */
static int read_cpu_capacity(unsigned cpu)
{
    char path[96];
    int value;

    snprintf(path, sizeof path,
             "/sys/devices/system/cpu/cpu%u/cpu_capacity", cpu);
    value = read_int_file(path);
    if (value > 0) return value;

    snprintf(path, sizeof path,
             "/sys/devices/system/cpu/cpu%u/topology/core_capacity", cpu);
    return read_int_file(path);
}

static int read_mask_for(pid_t pid, unsigned long long *out)
{
    cpu_set_t set;
    unsigned long long mask = 0;

    CPU_ZERO(&set);
    if (sched_getaffinity(pid, sizeof set, &set) != 0) return 0;
    for (int cpu = 0; cpu < 64; ++cpu) {
        if (CPU_ISSET(cpu, &set)) mask |= 1ull << (unsigned)cpu;
    }
    if (!mask) return 0;
    *out = mask;
    return 1;
}

static int apply_mask_to_tid(pid_t tid, unsigned long long mask)
{
    cpu_set_t set;
    int rc;

    CPU_ZERO(&set);
    for (int cpu = 0; cpu < 64; ++cpu) {
        if (mask & (1ull << (unsigned)cpu)) CPU_SET(cpu, &set);
    }
    rc = sched_setaffinity(tid, sizeof set, &set);
    if (rc != 0) {
        AFF_LOGE("tid %d mask 0x%llx failed: %s", (int)tid, mask,
                 strerror(errno));
        return -1;
    }
    return 0;
}

int wc3_affinity_apply_current(unsigned long long mask)
{
    unsigned long long allowed = 0;

    if (!mask) return 0;
    /* The process cpuset can shrink (screen off, thermal policy).  Intersect
     * with the fresh leader mask so a stale class mask cannot fail with
     * EINVAL or move a thread outside the cpuset. */
    if (read_mask_for(getpid(), &allowed)) mask &= allowed;
    if (!mask) return 0;
    return apply_mask_to_tid(0, mask);
}

void wc3_affinity_init(unsigned long long cpus, int main_cpu)
{
    int caps[64];
    unsigned cores;
    unsigned long long b, f;

    g_cpus = cpus;
    g_main_cpu = -1;
    g_fast = 0;
    g_slow = 0;
    g_child = 0;
    g_main_tid = 0;
    g_enabled = 0;
    g_child_enabled = 0;
    g_scan_enabled = 0;
    g_slow_enabled = 1;

    if (!wc3_affinity_has(cpus, main_cpu)) return;
    cores = wc3_affinity_count(cpus);
    if (cores < 2) return;

    g_main_cpu = main_cpu;
    g_enabled = 1;

    memset(caps, 0, sizeof caps);
    for (unsigned cpu = 0; cpu < 64u; ++cpu) {
        if (cpus & (1ull << cpu)) caps[cpu] = read_cpu_capacity(cpu);
    }

    b = wc3_affinity_child_mask(cpus, main_cpu, 2);
    f = wc3_affinity_fast_mask(cpus, main_cpu, caps, 64);
    g_fast = f ? f : b;         /* I1 and P2 always have somewhere to go */
    g_slow = f ? (b & ~f) : 0ull; /* L = B \ F; empty means P2 degrades */

    if (cores >= 3) {
        /* Child mask: F only when it has at least two cores; otherwise B.
         * Two cores with main inside never compress every child into one. */
        g_child = (f && wc3_affinity_count(f) >= 2)
                ? f
                : wc3_affinity_child_mask(cpus, main_cpu, 3);
    }
    g_child_enabled = (g_child != 0);
    g_scan_enabled = 1;

#if WC3_DEBUG && WC3_DEBUG_CPU
    {
        const char *policy = getenv("WC3_AFFINITY_POLICY");
        const char *slow = getenv("WC3_AFFINITY_SLOW");

        if (policy && policy[0]) {
            if (strcmp(policy, "off") == 0) {
                g_child = 0;
                g_child_enabled = 0;
                g_scan_enabled = 0;
            } else if (strcmp(policy, "child") == 0) {
                g_scan_enabled = 0;
            } else if (strcmp(policy, "scan") == 0) {
                g_child = 0;
                g_child_enabled = 0;
            } else if (strcmp(policy, "bg") == 0) {
                g_child = wc3_affinity_child_mask(cpus, main_cpu, 3);
                g_child_enabled = (g_child != 0);
            } else if (strcmp(policy, "both") != 0) {
                AFF_LOGE("WC3_AFFINITY_POLICY='%s' ignored", policy);
            }
        }
        if (slow && strcmp(slow, "0") == 0) g_slow_enabled = 0;

        AFF_LOG("cpus=0x%llx main=%d fast=0x%llx slow=0x%llx child=0x%llx "
                "child_on=%d scan=%d slow_on=%d",
                g_cpus, g_main_cpu, g_fast, g_slow, g_child,
                g_child_enabled, g_scan_enabled, g_slow_enabled);
    }
#endif

    if (!g_child_enabled && !g_scan_enabled) g_enabled = 0;
}

int wc3_affinity_enabled(void)
{
    return g_enabled;
}

unsigned long long wc3_affinity_child(void)
{
    return g_child_enabled ? g_child : 0ull;
}

unsigned long long wc3_affinity_fast(void)
{
    return g_fast;
}

/* P2 is part of the supervisor phase: with the scan off there is no one to
 * fix a {m} thread, so moving our own threads to SLOW would not be A/B
 * comparable to the `child`/`scan` variants. */
unsigned long long wc3_affinity_slow(void)
{
    if (!g_scan_enabled || !g_slow_enabled) return 0ull;
    return g_slow;
}

void wc3_affinity_set_main_tid(int tid)
{
    if (tid > 0) g_main_tid = tid;
}

static int starts_with(const char *text, const char *prefix)
{
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

/* P2 name table.  DXVK names are vendor-owned and present in release; our
 * wc3-* names are debug-only and never used here.  Version note: 1.10.3
 * names dxvk-shader* and dxvk-writer; 3.1.1 adds dxvk-cache, dxvk-frame,
 * dxvk-descriptor and per-pipeline dxvk-shader-<suffix>.  Keep this table in
 * sync with third_party/dxvk when the backend moves. */
static unsigned long long class_mask_for_name(const char *comm)
{
    if (!comm || !comm[0]) return 0ull;

    if (g_slow_enabled && g_slow) {
        if (starts_with(comm, "dxvk-shader") ||
            strcmp(comm, "dxvk-writer") == 0 ||
            strcmp(comm, "dxvk-cache") == 0)
            return g_slow;
    }

    if (strcmp(comm, "dxvk-cs") == 0 ||
        strcmp(comm, "dxvk-submit") == 0 ||
        strcmp(comm, "dxvk-queue") == 0 ||
        strcmp(comm, "dxvk-frame") == 0 ||
        strcmp(comm, "dxvk-descriptor") == 0 ||
        starts_with(comm, "dxvk-adapter-") ||
        starts_with(comm, "AudioTrack") ||
        starts_with(comm, "AAudio"))
        return g_fast ? g_fast : g_child;

    return 0ull;
}

static int parse_tid(const char *name)
{
    char *end = NULL;
    long value;

    if (!name || !name[0]) return -1;
    value = strtol(name, &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > INT_MAX) return -1;
    return (int)value;
}

static int read_comm(int tid, char *out, size_t cap)
{
    char path[64];
    FILE *file;
    int n;

    n = snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    if (n <= 0 || (size_t)n >= sizeof path) return 0;
    file = fopen(path, "r");
    if (!file) return 0;
    if (!fgets(out, (int)cap, file)) {
        fclose(file);
        return 0;
    }
    fclose(file);
    out[strcspn(out, "\n")] = '\0';
    return 1;
}

static void affinity_scan_once(int self, int leader)
{
    unsigned long long allowed = g_cpus;
    DIR *dir;
    struct dirent *entry;

    if (!g_enabled || !g_scan_enabled || g_main_tid <= 0 || g_main_cpu < 0)
        return;
    /* Read the leader's cpuset on every scan: it is the live process cpuset,
     * not the value captured at startup, and it can shrink or grow. */
    (void)read_mask_for((pid_t)leader, &allowed);

    dir = opendir("/proc/self/task");
    if (!dir) {
        AFF_LOGE("cannot open /proc/self/task: %s", strerror(errno));
        return;
    }

    while ((entry = readdir(dir)) != NULL) {
        char comm[32];
        cpu_set_t set;
        unsigned long long cur = 0ull;
        unsigned long long want = 0ull;
        unsigned bits = 0;
        int only_main = 1;
        int have_comm;
        int tid = parse_tid(entry->d_name);

        if (tid <= 0 || tid == g_main_tid || tid == leader || tid == self)
            continue;

        CPU_ZERO(&set);
        if (sched_getaffinity(tid, sizeof set, &set) != 0) continue;
        for (int cpu = 0; cpu < 64; ++cpu) {
            if (!CPU_ISSET(cpu, &set)) continue;
            cur |= 1ull << (unsigned)cpu;
            ++bits;
            if (cpu != g_main_cpu) only_main = 0;
        }

        have_comm = read_comm(tid, comm, sizeof comm);
        if (have_comm) want = class_mask_for_name(comm);
        if (!want && bits == 1 && only_main)
            want = g_fast ? g_fast : g_child;
        if (!want) continue;

        want &= allowed;
        if (!want || want == cur) continue;
        if (apply_mask_to_tid(tid, want) == 0) {
            AFF_LOG("tid %d %s: 0x%llx -> 0x%llx", tid,
                    have_comm ? comm : "?", cur, want);
        }
    }

    closedir(dir);
}

static void *affinity_supervisor(void *arg)
{
    const int self = (int)syscall(__NR_gettid);
    const int leader = (int)getpid();

    (void)arg;
    /* Below every game thread; the scan is cheap but must never compete for
     * a runqueue with the frame loop.  Failure is not fatal. */
    (void)setpriority(PRIO_PROCESS, 0, 10);
#if WC3_DEBUG && WC3_DEBUG_CPU
    (void)prctl(PR_SET_NAME, "wc3-affinity", 0, 0, 0);
#endif

    affinity_scan_once(self, leader);
    for (unsigned tick = 0;; ++tick) {
        /* First minute: two scans per second catch AAudio and driver threads
         * created around device setup.  Then a slow 4.5 s scan is enough for
         * long-lived invariants. */
        struct timespec ts = tick < 120u
                ? (struct timespec){0, 500000000L}
                : (struct timespec){4, 500000000L};
        struct timespec rem;

        while (nanosleep(&ts, &rem) != 0 && errno == EINTR) ts = rem;
        affinity_scan_once(self, leader);
    }
    return NULL;
}

void wc3_affinity_start_supervisor(void)
{
    pthread_t thread;

    if (!g_enabled || !g_scan_enabled || g_main_tid <= 0) return;
    if (pthread_create(&thread, NULL, affinity_supervisor, NULL) != 0) {
        AFF_LOGE("supervisor start failed");
        return;
    }
    (void)pthread_detach(thread);
}

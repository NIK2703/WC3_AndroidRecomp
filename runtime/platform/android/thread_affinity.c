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
 * The startup cpuset is not final on Android.  android_main can run while the
 * process is still in the narrow starting cpuset (for example 0-2), and the
 * foreground promotion happens around the first surface.  init() therefore
 * publishes an initial decision, and boot_thread calls refresh() with the live
 * cpuset once the app is resumed.  All published values are atomic: the
 * trampoline may create threads while refresh() runs.  The values are
 * independent masks, so a reader that observes a mix still sees a valid mask.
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
#include <stdatomic.h>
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

#define AFF_LOAD_ULL(var) \
    atomic_load_explicit(&(var), memory_order_acquire)
#define AFF_LOAD_INT(var) \
    atomic_load_explicit(&(var), memory_order_acquire)
#define AFF_STORE_ULL(var, value) \
    atomic_store_explicit(&(var), (value), memory_order_release)
#define AFF_STORE_INT(var, value) \
    atomic_store_explicit(&(var), (value), memory_order_release)

static _Atomic unsigned long long g_cpus;
static _Atomic unsigned long long g_fast;
static _Atomic unsigned long long g_slow;
static _Atomic unsigned long long g_child;
static _Atomic int g_main_cpu = -1;
static _Atomic int g_want_main_cpu = -1;
static _Atomic int g_main_tid;
static _Atomic int g_supervisor_started;
static _Atomic int g_enabled;
static _Atomic int g_child_enabled;
static _Atomic int g_scan_enabled;
static _Atomic int g_slow_enabled = 1;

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

static int parse_tid(const char *name)
{
    char *end = NULL;
    long value;

    if (!name || !name[0]) return -1;
    value = strtol(name, &end, 10);
    if (!end || *end != '\0' || value <= 0 || value > INT_MAX) return -1;
    return (int)value;
}

static int read_text_file(const char *path, char *out, size_t cap)
{
    FILE *file;
    size_t got;

    if (!out || cap < 2) return 0;
    file = fopen(path, "r");
    if (!file) return 0;
    got = fread(out, 1, cap - 1, file);
    fclose(file);
    out[got] = '\0';
    return got > 0;
}

static int read_mask_file(const char *path, unsigned long long *out)
{
    char text[512];
    unsigned long long mask;

    if (!read_text_file(path, text, sizeof text)) return 0;
    mask = wc3_affinity_parse_cpu_list(text);
    if (!mask) return 0;
    *out = mask;
    return 1;
}

static int read_online_cpus(unsigned long long *out)
{
    return read_mask_file("/sys/devices/system/cpu/online", out);
}

/* Read the cpuset cgroup itself.  Android uses cgroup v1 for cpuset on
 * current devices (mounted at /dev/cpuset) or the v2 unified hierarchy;
 * both layouts are tried before falling back to per-thread masks. */
static int read_cgroup_cpuset(unsigned long long *out)
{
    char cgroup[4096];
    char path[512];
    char candidate[1024];
    int version = WC3_AFFINITY_CGROUP_NONE;
    int count = 0;
    const char *paths[4];

    if (!read_text_file("/proc/self/cgroup", cgroup, sizeof cgroup))
        return 0;
    if (!wc3_affinity_parse_cgroup(cgroup, &version, path, sizeof path))
        return 0;

    if (version == WC3_AFFINITY_CGROUP_V1) {
        paths[count++] = "/dev/cpuset%s/cpuset.effective_cpus";
        paths[count++] = "/dev/cpuset%s/cpus";
        paths[count++] = "/sys/fs/cgroup/cpuset%s/cpuset.effective_cpus";
        paths[count++] = "/sys/fs/cgroup/cpuset%s/cpus";
    } else if (version == WC3_AFFINITY_CGROUP_V2) {
        paths[count++] = "/sys/fs/cgroup%s/cpuset.cpus.effective";
        paths[count++] = "/sys/fs/cgroup%s/cpuset.cpus";
    }
    for (int i = 0; i < count; ++i) {
        unsigned long long mask = 0;
        int n = snprintf(candidate, sizeof candidate, paths[i], path);

        if (n <= 0 || (size_t)n >= sizeof candidate) continue;
        if (read_mask_file(candidate, &mask) && mask) {
            *out = mask;
            return 1;
        }
    }
    return 0;
}

/* Fallback when cgroupfs is hidden: the union of all thread masks.  Every
 * thread mask is already intersected by the kernel with the process cpuset,
 * while one vendor-pinned leader/RenderThread contributes only its subset;
 * the other process threads still contribute the rest of the cpuset. */
static int read_union_thread_masks(unsigned long long *out)
{
    DIR *dir = opendir("/proc/self/task");
    struct dirent *entry;
    unsigned long long union_mask = 0;

    if (!dir) return 0;
    while ((entry = readdir(dir)) != NULL) {
        unsigned long long mask = 0;
        int tid = parse_tid(entry->d_name);

        if (tid <= 0) continue;
        if (read_mask_for((pid_t)tid, &mask)) union_mask |= mask;
    }
    closedir(dir);
    if (!union_mask) return 0;
    *out = union_mask;
    return 1;
}

int wc3_affinity_process_cpuset(unsigned long long *out)
{
    unsigned long long online = 0;
    unsigned long long mask = 0;
    int have_online;

    if (!out) return 0;
    have_online = read_online_cpus(&online);

    if (read_cgroup_cpuset(&mask) && mask) {
        if (have_online) mask &= online;
        if (mask) {
            *out = mask;
            return 1;
        }
    }
    mask = 0;
    if (read_union_thread_masks(&mask) && mask) {
        if (have_online) mask &= online;
        if (mask) {
            *out = mask;
            return 1;
        }
    }
    if (read_mask_for(getpid(), &mask) && mask) {
        if (have_online) mask &= online;
        if (mask) {
            *out = mask;
            return 1;
        }
    }
    mask = 0;
    if (read_mask_for(0, &mask) && mask) {
        if (have_online) mask &= online;
        if (mask) {
            *out = mask;
            return 1;
        }
    }
    if (have_online && online) {
        *out = online;
        return 1;
    }
    return 0;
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
     * with the authoritative process cpuset, not the leader's per-thread
     * mask, so a transient vendor boost of one thread cannot poison the
     * applied policy mask. */
    if (wc3_affinity_process_cpuset(&allowed)) mask &= allowed;
    if (!mask) return 0;
    return apply_mask_to_tid(0, mask);
}

/* Recompute every published value from one cpuset snapshot.  init() resets
 * main_tid; refresh() preserves it because boot_thread registers its tid
 * right after the call. */
static void affinity_configure(unsigned long long cpus, int main_cpu,
                               int preserve_main_tid, const char *why)
{
    int caps[64];
    unsigned cores = wc3_affinity_count(cpus);
    unsigned long long b = 0ull, f = 0ull;
    unsigned long long fast = 0ull, slow = 0ull, child = 0ull;
    int main_ok = -1;
    int enabled = 0;
    int child_enabled = 0;
    int scan_enabled = 0;
    int slow_enabled = 1;

    (void)why;

    memset(caps, 0, sizeof caps);
    if (wc3_affinity_has(cpus, main_cpu) && cores >= 2) {
        main_ok = main_cpu;
        enabled = 1;
        for (unsigned cpu = 0; cpu < 64u; ++cpu) {
            if (cpus & (1ull << cpu)) caps[cpu] = read_cpu_capacity(cpu);
        }

        b = wc3_affinity_child_mask(cpus, main_cpu, 2);
        f = wc3_affinity_fast_mask(cpus, main_cpu, caps, 64);
        fast = f ? f : b;         /* I1 and P2 always have somewhere to go */
        slow = f ? (b & ~f) : 0ull; /* L = B \ F; empty means P2 degrades */

        if (cores >= 3) {
            /* Child mask: F only when it has at least two cores; otherwise B.
             * Two cores with main inside never compress every child into one. */
            child = (f && wc3_affinity_count(f) >= 2)
                    ? f
                    : wc3_affinity_child_mask(cpus, main_cpu, 3);
        }
        child_enabled = (child != 0);
        scan_enabled = 1;
    }

#if WC3_DEBUG && WC3_DEBUG_CPU
    if (main_ok >= 0) {
        const char *policy = getenv("WC3_AFFINITY_POLICY");
        const char *slow_env = getenv("WC3_AFFINITY_SLOW");

        if (policy && policy[0]) {
            if (strcmp(policy, "off") == 0) {
                child = 0;
                child_enabled = 0;
                scan_enabled = 0;
            } else if (strcmp(policy, "child") == 0) {
                scan_enabled = 0;
            } else if (strcmp(policy, "scan") == 0) {
                child = 0;
                child_enabled = 0;
            } else if (strcmp(policy, "bg") == 0) {
                child = wc3_affinity_child_mask(cpus, main_cpu, 3);
                child_enabled = (child != 0);
            } else if (strcmp(policy, "both") != 0) {
                AFF_LOGE("WC3_AFFINITY_POLICY='%s' ignored", policy);
            }
        }
        if (slow_env && strcmp(slow_env, "0") == 0) slow_enabled = 0;
    }
#endif

    if (!child_enabled && !scan_enabled) enabled = 0;

    /* Publish masks before their enable flags: a reader that observes a flag
     * set also observes the values it guards. */
    AFF_STORE_ULL(g_cpus, cpus);
    AFF_STORE_INT(g_main_cpu, main_ok);
    AFF_STORE_ULL(g_fast, fast);
    AFF_STORE_ULL(g_slow, slow);
    AFF_STORE_ULL(g_child, child);
    if (!preserve_main_tid) AFF_STORE_INT(g_main_tid, 0);
    AFF_STORE_INT(g_slow_enabled, slow_enabled);
    AFF_STORE_INT(g_child_enabled, child_enabled);
    AFF_STORE_INT(g_scan_enabled, scan_enabled);
    AFF_STORE_INT(g_enabled, enabled);

#if WC3_DEBUG && WC3_DEBUG_CPU
    if (main_ok < 0) {
        AFF_LOG("%s off: cpus=0x%llx main=%d cores=%u", why, cpus,
                main_cpu, cores);
    } else {
        AFF_LOG("%s cpus=0x%llx main=%d fast=0x%llx slow=0x%llx "
                "child=0x%llx child_on=%d scan=%d slow_on=%d",
                why, cpus, main_ok, fast, slow, child, child_enabled,
                scan_enabled, slow_enabled);
    }
#endif
}

void wc3_affinity_init(unsigned long long cpus, int main_cpu)
{
    if (main_cpu >= 0 && main_cpu < 64)
        AFF_STORE_INT(g_want_main_cpu, main_cpu);
    affinity_configure(cpus, main_cpu, 0, "init");
}

/* boot_thread, after pin_game_main_thread(): the process is now in its
 * foreground cpuset.  If the startup snapshot was too narrow (main_cpu was
 * not in it, or it had fewer cores), recompute and publish the real masks.
 * The call happens before the guest main starts, so DXVK, guest and audio
 * threads created after it see the refreshed policy. */
void wc3_affinity_refresh(int main_cpu)
{
    unsigned long long live = 0ull;
    unsigned long long cur_cpus;
    int cur_main;
    int cur_enabled;

    if (main_cpu < 0 || main_cpu >= 64) return;
    AFF_STORE_INT(g_want_main_cpu, main_cpu);
    if (!wc3_affinity_process_cpuset(&live)) return;

    /* Still on the narrow starting cpuset: keep the startup decision rather
     * than disabling an already valid policy.  The supervisor retries the
     * pin and refresh when the foreground cpuset widens. */
    if (!wc3_affinity_has(live, main_cpu) ||
        wc3_affinity_count(live) < 2) {
        AFF_LOG("refresh skipped: live=0x%llx main=%d", live, main_cpu);
        return;
    }

    cur_cpus = AFF_LOAD_ULL(g_cpus);
    cur_main = AFF_LOAD_INT(g_main_cpu);
    cur_enabled = AFF_LOAD_INT(g_enabled);
    if (cur_enabled && cur_main == main_cpu && cur_cpus == live) return;

    affinity_configure(live, main_cpu, 1, "refresh");
}

int wc3_affinity_enabled(void)
{
    return AFF_LOAD_INT(g_enabled);
}

unsigned long long wc3_affinity_child(void)
{
    return AFF_LOAD_INT(g_child_enabled) ? AFF_LOAD_ULL(g_child) : 0ull;
}

unsigned long long wc3_affinity_fast(void)
{
    return AFF_LOAD_ULL(g_fast);
}

/* P2 is part of the supervisor phase: with the scan off there is no one to
 * fix a {m} thread, so moving our own threads to SLOW would not be A/B
 * comparable to the `child`/`scan` variants. */
unsigned long long wc3_affinity_slow(void)
{
    if (!AFF_LOAD_INT(g_scan_enabled) || !AFF_LOAD_INT(g_slow_enabled))
        return 0ull;
    return AFF_LOAD_ULL(g_slow);
}

void wc3_affinity_set_main_tid(int tid)
{
    if (tid > 0) AFF_STORE_INT(g_main_tid, tid);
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
    unsigned long long fast;
    unsigned long long child;

    if (!comm || !comm[0]) return 0ull;

    if (AFF_LOAD_INT(g_slow_enabled)) {
        unsigned long long slow = AFF_LOAD_ULL(g_slow);

        if (slow) {
            if (starts_with(comm, "dxvk-shader") ||
                strcmp(comm, "dxvk-writer") == 0 ||
                strcmp(comm, "dxvk-cache") == 0)
                return slow;
        }
    }

    fast = AFF_LOAD_ULL(g_fast);
    child = AFF_LOAD_ULL(g_child);
    if (strcmp(comm, "dxvk-cs") == 0 ||
        strcmp(comm, "dxvk-submit") == 0 ||
        strcmp(comm, "dxvk-queue") == 0 ||
        strcmp(comm, "dxvk-frame") == 0 ||
        strcmp(comm, "dxvk-descriptor") == 0 ||
        starts_with(comm, "dxvk-adapter-") ||
        starts_with(comm, "AudioTrack") ||
        starts_with(comm, "AAudio"))
        return fast ? fast : child;

    return 0ull;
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
    unsigned long long allowed;
    unsigned long long fast;
    unsigned long long child;
    int main_tid;
    int main_cpu;
    int enabled;
    int scan_enabled;
    DIR *dir;
    struct dirent *entry;

    enabled = AFF_LOAD_INT(g_enabled);
    scan_enabled = AFF_LOAD_INT(g_scan_enabled);
    main_tid = AFF_LOAD_INT(g_main_tid);
    main_cpu = AFF_LOAD_INT(g_main_cpu);
    if (!enabled || !scan_enabled || main_tid <= 0 || main_cpu < 0)
        return;
    allowed = AFF_LOAD_ULL(g_cpus);
    fast = AFF_LOAD_ULL(g_fast);
    child = AFF_LOAD_ULL(g_child);

    /* Read the process cpuset on every scan: it is the live cpuset, not the
     * value captured at startup, and it can shrink or grow.  Never use the
     * leader's mask here: a vendor scheduler can pin the leader and
     * RenderThread to a subset for a short boost window. */
    {
        unsigned long long live = 0;
        if (wc3_affinity_process_cpuset(&live) && live) allowed = live;
    }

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

        if (tid <= 0 || tid == main_tid || tid == leader || tid == self)
            continue;

        CPU_ZERO(&set);
        if (sched_getaffinity(tid, sizeof set, &set) != 0) continue;
        for (int cpu = 0; cpu < 64; ++cpu) {
            if (!CPU_ISSET(cpu, &set)) continue;
            cur |= 1ull << (unsigned)cpu;
            ++bits;
            if (cpu != main_cpu) only_main = 0;
        }

        have_comm = read_comm(tid, comm, sizeof comm);
        if (have_comm) want = class_mask_for_name(comm);
        if (!want && bits == 1 && only_main)
            want = fast ? fast : child;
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

/* Follow the live process cpuset while the game runs.  If the desktop/task
 * manager temporarily narrows it below the selected main core, keep the
 * supervisor alive; once the cpuset widens again, recompute the published
 * masks and pin the guest main thread to the selected core.  This also
 * recovers a boot that happened before foreground promotion. */
static void affinity_sync_live_cpuset(void)
{
    unsigned long long live = 0;
    unsigned long long target;
    int want = AFF_LOAD_INT(g_want_main_cpu);
    int main_tid = AFF_LOAD_INT(g_main_tid);

    if (want < 0 || want >= 64) return;
    if (!wc3_affinity_process_cpuset(&live) || !live) return;
    if (!wc3_affinity_has(live, want) || wc3_affinity_count(live) < 2)
        return;

    if (AFF_LOAD_INT(g_main_cpu) != want || AFF_LOAD_ULL(g_cpus) != live)
        affinity_configure(live, want, 1, "live");

    if (main_tid > 0) {
        unsigned long long current = 0;

        target = 1ull << (unsigned)want;
        if (!read_mask_for((pid_t)main_tid, &current) ||
            current != target) {
            if (apply_mask_to_tid((pid_t)main_tid, target) == 0)
                AFF_LOG("main tid %d pinned to cpu %d", main_tid, want);
        }
    }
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

    affinity_sync_live_cpuset();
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
        affinity_sync_live_cpuset();
        affinity_scan_once(self, leader);
    }
    return NULL;
}

void wc3_affinity_start_supervisor(void)
{
    pthread_t thread;

    /* Start whenever a main core was requested, even if init saw a narrow
     * cpuset and left the policy disabled: the supervisor is what retries
     * the pin/refresh after foreground promotion.  For WC3_AFFINITY_POLICY=off
     * it still runs only the main-core sync; the scan remains disabled. */
    if (AFF_LOAD_INT(g_main_tid) <= 0 ||
        AFF_LOAD_INT(g_want_main_cpu) < 0)
        return;
    if (atomic_exchange_explicit(&g_supervisor_started, 1,
                                 memory_order_acq_rel))
        return;
    if (pthread_create(&thread, NULL, affinity_supervisor, NULL) != 0) {
        atomic_store_explicit(&g_supervisor_started, 0,
                              memory_order_release);
        AFF_LOGE("supervisor start failed");
        return;
    }
    (void)pthread_detach(thread);
}

/* Worker affinity, wait and wake helpers for parallel_raycast.c.
 * Moved verbatim out of parallel_raycast.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_PARALLEL_RAYCAST_WORKERS_H
#define WC3_HLE_ANDROID_PARALLEL_RAYCAST_WORKERS_H

static void apply_worker_affinity(RayCtx *ctx)
{
    unsigned long long set = 0;

    if (ctx->assigned_cpu >= 0) {
        set = 1ull << (unsigned)ctx->assigned_cpu;
    } else {
        unsigned mask = tune_uint(&g_tune.worker_cpu_mask);
        if (mask) {
            for (unsigned cpu = 0; cpu < 32u; cpu++) {
                if (mask & (1u << cpu)) set |= 1ull << cpu;
            }
        } else if (!read_allowed_cpu_mask(&set)) {
            /* Fallback for kernels without sched_getaffinity: the old
             * online-CPU mask is still better than leaving the worker
             * unbound. */
            long online = sysconf(_SC_NPROCESSORS_ONLN);
            if (online < 1) online = 1;
            if (online > 64) online = 64;
            for (long cpu = 0; cpu < online; cpu++) set |= 1ull << cpu;
        }
    }

    if (set == ctx->applied_cpu_mask) return;
    ctx->applied_cpu_mask = set;

#if defined(__NR_sched_setaffinity)
    /* The product list only covers CPU ids 0..63, but the kernel cpumask can
     * be larger.  Pass CPU_SETSIZE bytes; a short buffer is EINVAL on kernels
     * whose NR_CPUS is above 64. */
    unsigned char kernel_mask[128];
    memset(kernel_mask, 0, sizeof kernel_mask);
    for (unsigned cpu = 0; cpu < 64u; cpu++) {
        if (set & (1ull << cpu))
            kernel_mask[cpu >> 3] |= (unsigned char)(1u << (cpu & 7u));
    }
    long rc = syscall(__NR_sched_setaffinity, 0, sizeof kernel_mask,
                      kernel_mask);
#if WC3_PAR_LAYOUT_DEBUG
    if (rc != 0) {
        fprintf(stderr,
                "[raycast] worker %d: affinity mask 0x%llX failed: %s\n",
                ctx->index, (unsigned long long)set, strerror(errno));
    }
#else
    (void)rc;
#endif
#else
    (void)set;
#if WC3_PAR_LAYOUT_DEBUG
    fprintf(stderr,
            "[raycast] worker %d: affinity unavailable, mask 0x%llX ignored\n",
            ctx->index, (unsigned long long)set);
#endif
#endif
}

/* Inactive workers sleep on their own semaphore.  The drain loop removes a
 * token that was posted while a spin or an already-published job caught the
 * worker, so the next sleep cannot consume a wakeup that belongs to the past. */
static int worker_wait_sem(RayCtx *ctx, uint64_t seen)
{
    while (sem_trywait(&ctx->wake) == 0) {
    }
    if (atomic_load_explicit(&g_job_seq, memory_order_acquire) != seen)
        return 1;
    if (atomic_load_explicit(&g_shutdown, memory_order_acquire))
        return 0;

    while (sem_wait(&ctx->wake) != 0) {
        if (errno != EINTR) return 0;
    }
    if (atomic_load_explicit(&g_shutdown, memory_order_acquire))
        return 0;
    return 1;
}

/* Workers that ran the preceding job park on one shared futex.  A single
 * FUTEX_WAKE releases all of them; the caller no longer pays one syscall per
 * active chunk for the common same-size or shrinking batch. */
static int worker_wait_shared(RayCtx *ctx, uint64_t seen)
{
#if defined(__NR_futex)
    for (;;) {
        if (atomic_load_explicit(&g_shutdown, memory_order_acquire))
            return 0;
        if (atomic_load_explicit(&g_job_seq, memory_order_acquire) != seen)
            return 1;

        unsigned gen = atomic_load_explicit(&g_wake_gen,
                                            memory_order_acquire);
        /* The second sequence check closes the race with a dispatch that
         * increments the generation between the first check and the wait. */
        if (atomic_load_explicit(&g_job_seq, memory_order_acquire) != seen)
            return 1;

        long rc = syscall(__NR_futex, (int *)(uintptr_t)&g_wake_gen,
                          WC3_FUTEX_WAIT_PRIVATE, (int)gen, NULL, NULL, 0);
        if (rc == 0 || errno == EAGAIN || errno == EINTR)
            continue;

        /* A rejected futex wait must not strand a worker.  Polling the job
         * sequence with a short sleep is the safe fallback. */
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 50000L;
        (void)nanosleep(&ts, NULL);
    }
#else
    return worker_wait_sem(ctx, seen);
#endif
}

/* Wait for a new job.  `wait_shared` says whether this worker ran the
 * preceding job; only those workers may park on the shared futex.  Workers
 * outside that set stay asleep until a growing batch posts their semaphore. */
static int worker_wait_for_job(RayCtx *ctx)
{
    uint64_t seen = ctx->seen_seq;
    unsigned spin_us = tune_uint(&g_tune.spin_us);
    int spin_allowed = ctx->wait_shared;

    if (atomic_load_explicit(&g_shutdown, memory_order_acquire))
        return 0;
    if (atomic_load_explicit(&g_job_seq, memory_order_acquire) != seen)
        return 1;

    if (spin_us && spin_allowed) {
        uint64_t deadline = now_ns() + (uint64_t)spin_us * 1000ull;
        unsigned loops = 0;
        while (atomic_load_explicit(&g_job_seq, memory_order_acquire) == seen) {
            if ((++loops & 0x7Fu) == 0 && now_ns() >= deadline) break;
            cpu_relax();
        }
    }

    if (atomic_load_explicit(&g_shutdown, memory_order_acquire))
        return 0;
    if (atomic_load_explicit(&g_job_seq, memory_order_acquire) != seen)
        return 1;

    if (g_shared_wake && spin_allowed)
        return worker_wait_shared(ctx, seen);
    return worker_wait_sem(ctx, seen);
}

static void *worker_main(void *arg)
{
    RayCtx *ctx = (RayCtx *)arg;
    char name[16];
    snprintf(name, sizeof name, "wc3-ray-%d", ctx->index);
    (void)pthread_setname_np(pthread_self(), name);
    /* Pin before the first wait so an idle worker is already on its selected
     * core; the call after the wait still picks up a diagnostic mask edit. */
    apply_worker_affinity(ctx);

    for (;;) {
        if (!worker_wait_for_job(ctx)) break;
        apply_worker_affinity(ctx);

        uint64_t seq = atomic_load_explicit(&g_job_seq, memory_order_acquire);
        if (seq == ctx->seen_seq) continue;

        uint64_t active_seq = atomic_load_explicit(&g_active_seq,
                                                   memory_order_acquire);
        if ((uint32_t)(active_seq >> 32) != (uint32_t)seq) {
            /* The tagged active set belongs to a different job, typically a
             * newer dispatch whose sequence store is not visible yet.  Never
             * combine it with the older sequence or read that job's stack
             * storage; retry after the publication completes. */
            cpu_relax();
            continue;
        }
        ctx->seen_seq = seq;

        unsigned idx = (unsigned)ctx->index;
        unsigned active = (unsigned)active_seq;
        if (idx >= active) {
            /* This worker is outside the active set.  It must not read the
             * stack RayJob: the caller only waits for the active chunks and
             * may return while this worker is still running.  It also parks
             * on its private semaphore for the next batch. */
            ctx->wait_shared = 0;
            continue;
        }
        /* This worker runs a chunk, so the next wait may use the shared
         * futex.  Set it before touching the job so a concurrent dispatch
         * cannot observe a half-updated queue choice. */
        ctx->wait_shared = 1;

        RayJob *job = (RayJob *)(uintptr_t)atomic_load_explicit(
            &g_job_addr, memory_order_acquire);
        if (!job) {
            /* A published sequence always has a job.  Report anyway so a
             * caller waiting for an active worker cannot hang on a transient
             * null pointer. */
            atomic_store_explicit(&ctx->done_seq, seq, memory_order_release);
            continue;
        }

        job_chunk_range(ctx, job, idx);
        RUN_JOB_CHUNK(ctx, job, 0);
        /* Only workers in the published active set report.  The caller waits
         * for exactly those chunks, so no inactive worker can read the stack
         * RayJob after the dispatch returns. */
        atomic_store_explicit(&ctx->done_seq, seq, memory_order_release);
    }
    return NULL;
}

static void prewarm_one(uint32_t target, uint32_t sentinel)
{
    wc3_lifted_fn fn = wc3_dispatch_resolve(target);
    if (!fn) {
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr, "[raycast] prewarm: no lifted function at %08X\n",
                target);
#endif
        return;
    }

    /* Prewarm before the worker threads start, using the first worker's
     * private context.  Release builds therefore do not need a separate
     * verification context. */
    RayCtx *ctx = &g_worker[0];
    prepare_base(ctx, NULL, 0);
    push_arg(&ctx->cpu, sentinel);
    WC3_DIRECT_CALL_CLEAN(fn, &ctx->cpu);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (ctx->cpu.esp != ctx->stack_top) {
        fprintf(stderr,
                "[raycast] prewarm %08X left esp=%08X, expected %08X\n",
                target, ctx->cpu.esp, ctx->stack_top);
    }
#endif
}

static void init_once(void)
{
    /* One product switch disables every parallel guest path.  The old
     * WC3_PARALLEL_RAYCAST kill switch stays independent so a diagnostic run
     * can compare the raycast path without also disabling the vertex loops. */
    if (env_off("WC3_PARALLEL_GAMEPLAY")) {
        g_raycast_enabled = 0;
        g_vertex_enabled = 0;
        g_triangle_enabled = 0;
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr, "[parallel] disabled by WC3_PARALLEL_GAMEPLAY\n");
#endif
        atomic_store_explicit(&g_init_ok, 1, memory_order_release);
        return;
    }
    /* The master switch above gates the subsystem as a whole.  The three
     * per-path variables are kill switches, not opt-ins: an unset variable
     * keeps the path active, matching the launch contract (two or more
     * selected cores enable the parallel paths) and the documented
     * WC3_PARALLEL_RAYCAST=0 / WC3_VERTEX=0 / WC3_TRIANGLE=0 diagnostics.
     * This applies to the debug phase build too; otherwise the default
     * launch silently ran every path sequentially. */
    g_raycast_enabled = !env_off("WC3_PARALLEL_RAYCAST");
    g_vertex_enabled = !env_off("WC3_VERTEX");
    g_triangle_enabled = !env_off("WC3_TRIANGLE");
    if (!g_raycast_enabled && !g_vertex_enabled && !g_triangle_enabled) {
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr, "[parallel] all guest paths disabled\n");
#endif
        /* The debug phase build still needs the worker pool for the SPMD
         * phase; only a build without the phase can stop here. */
#if !(WC3_DEBUG && WC3_DEBUG_PARALLEL)
        atomic_store_explicit(&g_init_ok, 1, memory_order_release);
        return;
#endif
    }

#if WC3_PAR_LAYOUT_DEBUG
    par_gate_set_u(&g_vertex_threshold,
                   env_u("WC3_VERTEX_THRESHOLD",
                         VERTEX_DEFAULT_THRESHOLD, VERTEX_MAX_COUNT));
    par_gate_set_u(&g_vertex_chunks, env_u("WC3_VERTEX_CHUNKS", 0, UINT_MAX));
    par_gate_set_u(&g_vertex_min_chunk,
                   env_u("WC3_VERTEX_MIN_CHUNK",
                         VERTEX_DEFAULT_MIN_CHUNK, VERTEX_MAX_COUNT));
    par_gate_set_u(&g_triangle_threshold,
                   env_u("WC3_TRIANGLE_THRESHOLD",
                         TRIANGLE_DEFAULT_THRESHOLD, TRIANGLE_MAX_COUNT));
    par_gate_set_u(&g_triangle_chunks,
                   env_u("WC3_TRIANGLE_CHUNKS", 0, UINT_MAX));
    par_gate_set_u(&g_triangle_min_chunk,
                   env_u("WC3_TRIANGLE_MIN_CHUNK", TRIANGLE_MIN_CHUNK,
                         TRIANGLE_MAX_COUNT));
#endif
    if (par_gate_u(&g_vertex_min_chunk) && par_gate_u(&g_vertex_min_chunk) < 4u)
        par_gate_set_u(&g_vertex_min_chunk, 4u);
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    g_triangle_ab_enabled = !env_off("WC3_TRIANGLE_AB");
#endif

    /* The product core table is authoritative: a non-empty list sets both
     * the pool size and a one-core affinity per worker.  An empty list keeps
     * the diagnostic thread-count/auto behaviour. */
    const char *worker_cpu_env = getenv("WC3_PARALLEL_WORKER_CPUS");
    if (worker_cpu_env && *worker_cpu_env) {
        unsigned parsed = parse_worker_cpu_list(
            worker_cpu_env, g_worker_cpu, WC3_PARALLEL_MAX_WORKERS);
        g_worker_cpu_count = parsed;
        if (g_worker_cpu_count) {
            g_workers = g_worker_cpu_count;
#if WC3_PAR_LAYOUT_DEBUG
            /* A/B only: the product list is fastest-to-slowest.  Reversing it
             * restores the old slowest-first active prefix without changing
             * the selected set or the merge order. */
            if (env_on("WC3_WORKER_ORDER_REVERSE")) {
                g_worker_order_reverse = 1;
                for (unsigned i = 0; i < g_worker_cpu_count / 2u; i++) {
                    int tmp = g_worker_cpu[i];
                    g_worker_cpu[i] =
                        g_worker_cpu[g_worker_cpu_count - 1u - i];
                    g_worker_cpu[g_worker_cpu_count - 1u - i] = tmp;
                }
            }
#endif
            reserve_main_cpu_last();
        }
#if WC3_PAR_LAYOUT_DEBUG
        if (parsed == 0) {
            fprintf(stderr,
                    "[parallel] worker core list '%s' is empty; using auto\n",
                    worker_cpu_env);
        }
        if (g_worker_cpu_count) {
            fprintf(stderr, "[parallel] worker cores:");
            for (unsigned i = 0; i < g_worker_cpu_count; i++)
                fprintf(stderr, " %d", g_worker_cpu[i]);
            fprintf(stderr, " (%u worker(s), order_reverse=%d)\n", g_workers,
                    g_worker_order_reverse);
        } else {
            fprintf(stderr,
                    "[parallel] worker core list is empty; using auto\n");
        }
#endif
    }
#if WC3_PAR_LAYOUT_DEBUG
    if (!g_workers)
        g_workers = env_u("WC3_PARALLEL_RAYCAST_THREADS", 0, UINT_MAX);
#endif
    if (!g_workers) g_workers = auto_worker_count();
    if (g_workers < 1u) g_workers = 1u;
    /* RayJob stores one start/length pair per chunk in a fixed array.  The
     * product list parser and auto count cannot exceed this bound, but the
     * debug WC3_PARALLEL_RAYCAST_THREADS override can; cap it here before any
     * allocation or chunk split. */
    if (g_workers > WC3_PARALLEL_MAX_WORKERS) {
        g_workers = WC3_PARALLEL_MAX_WORKERS;
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr, "[parallel] worker count capped at %u\n",
                WC3_PARALLEL_MAX_WORKERS);
#endif
    }
    /* A pool with one slot cannot split a batch: every caller requires at
     * least two chunks.  Treat it exactly like the product single-core path
     * and return before allocating contexts, probing futexes, reading tuning
     * files or creating the idle worker thread.  This is also the safety net
     * for a stale environment that still says WC3_PARALLEL_GAMEPLAY=1 while
     * the selected core table has one entry. */
    if (g_workers < 2u) {
        g_raycast_enabled = 0;
        g_vertex_enabled = 0;
        g_triangle_enabled = 0;
        g_parallel_ok = 0;
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr,
                "[parallel] one pool slot; all guest paths stay sequential\n");
#endif
        atomic_store_explicit(&g_init_ok, 1, memory_order_release);
        return;
    }
    if (par_gate_u(&g_vertex_chunks) == 0 ||
        par_gate_u(&g_vertex_chunks) > g_workers)
        par_gate_set_u(&g_vertex_chunks, g_workers);
    if (par_gate_u(&g_triangle_chunks) == 0 ||
        par_gate_u(&g_triangle_chunks) > g_workers)
        par_gate_set_u(&g_triangle_chunks, g_workers);

    set_tuning_defaults();
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    const char *vertex_verify = getenv("WC3_VERTEX_VERIFY");
    g_vertex_verify = vertex_verify && *vertex_verify &&
                      !env_off("WC3_VERTEX_VERIFY");
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    g_triangle_verify = WC3_TRIANGLE_VERIFY_DEFAULT;
    const char *triangle_verify = getenv("WC3_TRIANGLE_VERIFY");
    if (triangle_verify && *triangle_verify)
        g_triangle_verify = !env_off("WC3_TRIANGLE_VERIFY");
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (!g_tune_path_ready) init_tune_path();
    load_tuning_file(0);
#endif

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Debug default: the SPMD phase is the parallel guest path; WC3_PHASE=0
     * opts out.  The old chunked paths above are opt-in in this build.
     * `parallel.cfg` can change every field below at runtime; the tuner writes
     * the atomics and phase_sync_config() copies them at the next empty
     * window. */
    int phase_en = !env_off("WC3_PHASE");
    int phase_sh = env_on("WC3_PHASE_SHADOW");
    int phase_main_last = !env_off("WC3_PHASE_MAIN_LAST");
    int phase_weighted = !env_off("WC3_PHASE_WEIGHTED");
    unsigned phase_chunks = env_u("WC3_PHASE_CHUNKS", 4u,
                                  WC3_PARALLEL_MAX_WORKERS);
    if (phase_chunks == 1u) phase_chunks = 2u;
    unsigned phase_max = env_u("WC3_PHASE_MAX", 64u,
                               WC3_PHASE_MAX_REQUESTS);
    if (phase_max < 2u) phase_max = 2u;
    unsigned phase_threshold = env_u("WC3_PHASE_THRESHOLD", 2u,
                                     WC3_PHASE_MAX_REQUESTS);
    if (phase_threshold < 2u) phase_threshold = 2u;
    unsigned phase_stack = env_u("WC3_PHASE_STACK_ZERO", RAY_STACK_ZERO,
                                 RAY_STACK_ZERO_MAX);
    if (phase_stack < RAY_STACK_ZERO_MIN) phase_stack = RAY_STACK_ZERO_MIN;
    unsigned phase_spin = env_u("WC3_PHASE_MAIN_SPIN_US", 5000u, 1000000u);

    atomic_store_explicit(&g_phase_cfg.enabled, phase_en,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.shadow, phase_sh,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.main_last, phase_main_last,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.weighted, phase_weighted,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.chunks, phase_chunks,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.max_requests, phase_max,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.threshold, phase_threshold,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.stack_zero, phase_stack,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.spin_us, phase_spin,
                          memory_order_relaxed);
    atomic_store_explicit(&g_phase_cfg.dirty, 0, memory_order_release);

    g_phase.enabled = phase_en;
    g_phase.shadow_enabled = phase_sh && !phase_en;
    g_phase.main_last = phase_main_last;
    g_phase.weighted = phase_weighted;
    g_phase.max_requests = phase_max;
    g_phase.threshold = phase_threshold;
    g_phase.chunks = phase_chunks;
    g_phase.stack_zero = phase_stack;
    g_phase.spin_us = phase_spin;
    g_phase.ran = 0;
    fprintf(stderr,
            "[phase] enabled=%d shadow_cfg=%d shadow=%d main_last=%d "
            "weighted=%d chunks=%u%s shadow_max=%u threshold=%u "
            "stack_zero=%u spin_us=%u\n",
            g_phase.enabled, phase_sh, g_phase.shadow_enabled,
            g_phase.main_last, g_phase.weighted, g_phase.chunks,
            g_phase.chunks ? "" : "(auto)", g_phase.max_requests,
            g_phase.threshold, g_phase.stack_zero, g_phase.spin_us);
#endif

    g_shared_wake = futex_probe();
    g_prev_active = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[raycast] shared futex wake %s\n",
            g_shared_wake ? "enabled" : "unavailable; using semaphores");
#endif

    g_worker = calloc((size_t)g_workers, sizeof *g_worker);
    if (!g_worker) {
#if WC3_PAR_LAYOUT_DEBUG
        fprintf(stderr, "[raycast] cannot allocate %u worker context(s)\n",
                g_workers);
#endif
        atomic_store_explicit(&g_init_ok, 1, memory_order_release);
        return;
    }

#if WC3_PAR_LAYOUT_DEBUG
    if (!alloc_ctx(&g_verify_ctx, g_workers)) {
        fprintf(stderr, "[raycast] cannot allocate verification context\n");
        free(g_worker);
        g_worker = NULL;
        atomic_store_explicit(&g_init_ok, 1, memory_order_release);
        return;
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* The sequential oracle is also the shadow replay context and the
     * fallback for a live-enabled phase.  Allocate it unconditionally so a
     * `phase=1` or `phase_shadow=1` write to parallel.cfg can take effect
     * without a relaunch. */
    if (alloc_ctx(&g_phase_seq_ctx, g_workers)) {
        g_phase_seq_ctx_ready = 1;
        uint32_t bytes =
            WC3_PHASE_MAX_REQUESTS * WC3_PHASE_SLOT_STRIDE;
        g_phase_container_base = hle_guest_alloc(bytes);
        if (g_phase_container_base &&
            hle_android_guest_ok(g_phase_container_base, bytes)) {
            memset(guest_host_ptr(g_phase_container_base), 0, bytes);
            g_phase_container_ready = 1;
        } else {
            fprintf(stderr,
                    "[phase] container snapshot allocation failed\n");
            g_phase.enabled = 0;
            g_phase.shadow_enabled = 0;
            atomic_store_explicit(&g_phase_cfg.enabled, 0,
                                  memory_order_relaxed);
            atomic_store_explicit(&g_phase_cfg.shadow, 0,
                                  memory_order_relaxed);
            atomic_store_explicit(&g_phase_cfg.dirty, 0,
                                  memory_order_release);
        }
    } else {
        fprintf(stderr, "[phase] sequential context allocation failed\n");
        g_phase.enabled = 0;
        g_phase.shadow_enabled = 0;
        atomic_store_explicit(&g_phase_cfg.enabled, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&g_phase_cfg.shadow, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&g_phase_cfg.dirty, 0, memory_order_release);
    }
    /* Apply parallel.cfg before the phase pool becomes visible.  This is
     * the first point where the sequential oracle and container snapshot
     * are ready; doing it here closes the window before the first collect. */
    par_tuner_load_initial();
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (g_triangle_ab_enabled && g_triangle_enabled) {
        if (alloc_ctx(&g_triangle_ab_ctx, g_workers)) {
            g_triangle_ab_ctx_ready = 1;
        } else {
            fprintf(stderr, "[triangle] ab context allocation failed\n");
        }
    }
#endif

    for (unsigned i = 0; i < g_workers; i++) {
        if (!alloc_ctx(&g_worker[i], i)) {
#if WC3_PAR_LAYOUT_DEBUG
            fprintf(stderr, "[raycast] cannot allocate worker %u context\n", i);
#endif
            goto fail;
        }
    }

    /* The two lazily allocated engine singletons are reached from the same
     * object-render call site.  L_6F78E790 has already run once before the
     * wrapper is entered, but prewarming both here keeps the rule explicit
     * and makes the worker path independent of which caller arrived first.
     * Worker 0 is not running yet, so its context can be used as a scratch
     * context without adding a release-only allocation. */
    g_pool_init_active = 1;
    prewarm_one(0x6F78E790u, 0x6F78D9EBu);
    prewarm_one(0x6F78E810u, 0x6F78D9F7u);
    g_pool_init_active = 0;

    /* The main-last layout never publishes the last context in the active
     * set: the caller uses it for the last chunk.  Its worker thread is
     * therefore pure overhead.  Keep the context (the caller needs the CPU,
     * stack and TEB) but skip the pthread.  The debug all-worker A/B layout
     * still creates every thread because chunks may equal g_workers there. */
    unsigned thread_count = g_workers;
    if (parallel_main_last() && g_workers >= 2u)
        thread_count = g_workers - 1u;
#if WC3_PAR_LAYOUT_DEBUG
    if (thread_count != g_workers) {
        fprintf(stderr,
                "[parallel] last pool slot is caller-only; created %u of %u "
                "worker threads\n", thread_count, g_workers);
    }
#endif

    for (unsigned i = 0; i < g_workers; i++) {
        g_worker[i].index = (int)i;
        if (i < g_worker_cpu_count)
            g_worker[i].assigned_cpu = g_worker_cpu[i];
    }
    for (unsigned i = 0; i < thread_count; i++) {
        if (pthread_create(&g_worker[i].thread, NULL, worker_main,
                           &g_worker[i]) != 0) {
#if WC3_PAR_LAYOUT_DEBUG
            fprintf(stderr, "[raycast] cannot create worker %u\n", i);
#endif
            goto fail;
        }
        g_worker[i].thread_started = 1;
    }

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Dedicated phase pool: the phase communicates only through its own
     * mailbox and does not use the generic job path.  It is allocated
     * unconditionally so a live phase=0 -> phase=1 tune change does not
     * need a relaunch. */
    g_phase_ctx = calloc((size_t)g_workers, sizeof *g_phase_ctx);
    g_phase_thread = calloc((size_t)g_workers, sizeof *g_phase_thread);
    if (!g_phase_ctx || !g_phase_thread) {
        fprintf(stderr, "[phase] worker pool allocation failed\n");
        goto fail;
    }
    for (unsigned i = 0; i < g_workers; i++) {
        if (!alloc_ctx(&g_phase_ctx[i], i)) {
            fprintf(stderr,
                    "[phase] cannot allocate worker %u context\n", i);
            goto fail;
        }
        g_phase_ctx[i].assigned_cpu = g_worker[i].assigned_cpu;
    }
    for (unsigned i = 0; i < g_workers; i++) {
        if (pthread_create(&g_phase_thread[i], NULL, phase_worker_main,
                           &g_phase_ctx[i]) != 0) {
            fprintf(stderr, "[phase] cannot create worker %u\n", i);
            goto fail;
        }
    }
    g_phase_thread_count = g_workers;
    g_phase_pool_ready = 1;
    fprintf(stderr, "[phase] mailbox pool: %u worker(s)\n",
            g_phase_thread_count);
#endif

    g_parallel_ok = 1;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Start the live tuner before publishing init_ok.  The initial config
     * was already applied before the phase pool became visible. */
    par_tuner_start();
#endif
    atomic_store_explicit(&g_init_ok, 1, memory_order_release);
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    fprintf(stderr, "[triangle] sequential oracle %s\n",
            g_triangle_verify ? "on" : "off (set WC3_TRIANGLE_VERIFY=1)");
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (g_triangle_ab_ctx_ready && g_workers >= 2u) {
        fprintf(stderr,
                "[triangle] ab probe armed: main A/B %u samples, nested "
                "sequential sample, %u-triangle chunks\n",
                TRIANGLE_AB_SAMPLES, TRIANGLE_AB_MIN_CHUNK);
    } else if (g_triangle_ab_ctx_ready) {
        fprintf(stderr,
                "[triangle] ab probe unavailable (need at least 2 workers)\n");
    } else if (!g_triangle_ab_enabled) {
        fprintf(stderr, "[triangle] ab probe off (WC3_TRIANGLE_AB=0)\n");
    } else if (!g_triangle_enabled) {
        fprintf(stderr,
                "[triangle] ab probe off (triangle path disabled)\n");
    } else {
        fprintf(stderr, "[triangle] ab probe unavailable\n");
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE && \
    WC3_PARALLEL_TRIANGLE_VALIDATE
    fprintf(stderr, "[parallel] verify vertex=%u triangle=%u raycast=%u\n",
            g_vertex_verify ? 1u : 0u, g_triangle_verify ? 1u : 0u,
            tune_int(&g_tune.verify) ? 1u : 0u);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr,
            "[parallel] pool: %u context(s), %u thread(s), "
            "%u selected core(s), %ld online CPU(s), "
            "ray threshold %u, ray min_chunk %u, vertex threshold %u, "
            "vertex chunks %u, vertex min_chunk %u, triangle threshold %u, "
            "triangle chunks %u, triangle min_chunk %u, verify %s\n",
            g_workers, thread_count, g_worker_cpu_count,
            sysconf(_SC_NPROCESSORS_ONLN),
            tune_uint(&g_tune.threshold), tune_uint(&g_tune.min_chunk),
            par_gate_u(&g_vertex_threshold),
            par_gate_u(&g_vertex_chunks), par_gate_u(&g_vertex_min_chunk),
            par_gate_u(&g_triangle_threshold),
            par_gate_u(&g_triangle_chunks), par_gate_u(&g_triangle_min_chunk),
            tune_int(&g_tune.verify) ? "on" : "off");
    fprintf(stderr, "[raycast] tune file: %s (%s)\n", g_tune_path,
            g_tune_file_enabled
                ? "enabled by WC3_RAY_TUNE"
                : "ignored; set WC3_RAY_TUNE=1 to load");
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    fprintf(stderr, "[vertex] bit-exact verification %s\n",
            g_vertex_verify ? "on" : "off (set WC3_VERTEX_VERIFY=1)");
#endif
    log_tuning("init");
#endif
    return;

fail:
    atomic_store_explicit(&g_shutdown, 1, memory_order_release);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    atomic_store_explicit(&g_phase_shutdown, 1, memory_order_release);
    if (g_phase_thread_count) {
        wake_phase_workers();
        for (unsigned i = 0; i < g_phase_thread_count; i++)
            pthread_join(g_phase_thread[i], NULL);
    }
    if (g_phase_ctx) {
        for (unsigned i = 0; i < g_phase_thread_count; i++) {
            if (g_phase_ctx[i].wake_init) {
                sem_destroy(&g_phase_ctx[i].wake);
                g_phase_ctx[i].wake_init = 0;
            }
        }
    }
    free(g_phase_ctx);
    free(g_phase_thread);
    g_phase_ctx = NULL;
    g_phase_thread = NULL;
    g_phase_thread_count = 0;
    g_phase_pool_ready = 0;
#endif
    for (unsigned i = 0; i < g_workers; i++) {
        if (g_worker[i].thread_started)
            sem_post(&g_worker[i].wake);
    }
    for (unsigned i = 0; i < g_workers; i++) {
        if (g_worker[i].thread_started)
            pthread_join(g_worker[i].thread, NULL);
    }
    for (unsigned i = 0; i < g_workers; i++) {
        if (g_worker[i].wake_init) {
            sem_destroy(&g_worker[i].wake);
            g_worker[i].wake_init = 0;
        }
    }
#if WC3_PAR_LAYOUT_DEBUG
    if (g_verify_ctx.wake_init) {
        sem_destroy(&g_verify_ctx.wake);
        g_verify_ctx.wake_init = 0;
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (g_phase_seq_ctx.wake_init) {
        sem_destroy(&g_phase_seq_ctx.wake);
        g_phase_seq_ctx.wake_init = 0;
    }
    g_phase_seq_ctx_ready = 0;
    g_phase_container_ready = 0;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (g_triangle_ab_ctx.wake_init) {
        sem_destroy(&g_triangle_ab_ctx.wake);
        g_triangle_ab_ctx.wake_init = 0;
    }
#endif
    free(g_worker);
    g_worker = NULL;
    g_parallel_ok = 0;
    atomic_store_explicit(&g_init_ok, 1, memory_order_release);
}

static inline int ready(void)
{
    if (atomic_load_explicit(&g_init_ok, memory_order_acquire))
        return g_parallel_ok;
    pthread_once(&g_once, init_once);
    return g_parallel_ok;
}

/* Exact float comparison through the stored bits.  The generated code uses
 * ordinary float compares, so a host float load here is the same operation;
 * memcpy avoids the aliasing rule and keeps the bit pattern unchanged. */
static float bits_float(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static void merge_results(RayCtx *out, const RayJob *job, unsigned n)
{
    unsigned i;
    out->hit = 0;
    out->dist_bits = 0;
    out->pos[0] = out->pos[1] = out->pos[2] = 0;

    for (i = 0; i < n; i++) {
        if (!job->chunk_len[i]) continue;
        RayCtx *r = &g_worker[i];
        if (!r->hit) continue;
        if (!out->hit) {
            out->hit = 1;
            out->dist_bits = r->dist_bits;
            out->pos[0] = r->pos[0];
            out->pos[1] = r->pos[1];
            out->pos[2] = r->pos[2];
            continue;
        }
        if (bits_float(r->dist_bits) < bits_float(out->dist_bits)) {
            out->dist_bits = r->dist_bits;
            out->pos[0] = r->pos[0];
            out->pos[1] = r->pos[1];
            out->pos[2] = r->pos[2];
        }
    }
}

/* Run the original function once on its own CPU and private stack.  The
 * caller's container and arrays are used directly, so this is exactly the
 * sequential call. */
#if WC3_PAR_LAYOUT_DEBUG
static void run_verify(CPU *caller, wc3_lifted_fn fn, uint32_t container,
                       uint32_t in1, uint32_t in2, uint32_t out_pos,
                       uint32_t out_dist, uint32_t user_ctx, RayCtx *out)
{
    RayCtx *ctx = &g_verify_ctx;
    out->hit = 0;
    out->dist_bits = 0;
    out->pos[0] = out->pos[1] = out->pos[2] = 0;

    memset(guest_host_ptr(ctx->out_pos), 0, 12);
    memset(guest_host_ptr(ctx->out_dist), 0, 4);
    memset(guest_host_ptr(ctx->stack_top - RAY_STACK_ZERO_MAX), 0,
           RAY_STACK_ZERO_MAX);

    prepare_base(ctx, caller, 1);
    ctx->cpu.ecx = container;
    push_arg(&ctx->cpu, user_ctx);
    push_arg(&ctx->cpu, ctx->out_dist);
    push_arg(&ctx->cpu, ctx->out_pos);
    push_arg(&ctx->cpu, in2);
    push_arg(&ctx->cpu, in1);
    push_arg(&ctx->cpu, RAY_SENTINEL);

    WC3_DIRECT_CALL_CLEAN(fn, &ctx->cpu);

    out->hit = (ctx->cpu.eax != 0) ? 1u : 0u;
    if (out->hit) {
        out->dist_bits = rd32(ctx->out_dist);
        out->pos[0] = rd32(ctx->out_pos + 0u);
        out->pos[1] = rd32(ctx->out_pos + 4u);
        out->pos[2] = rd32(ctx->out_pos + 8u);
    }
}

static void log_mismatch(CPU *c, uint32_t container, uint32_t total,
                         const RayCtx *par, const RayCtx *seq)
{
    fprintf(stderr,
            "[raycast] VERIFY MISMATCH total=%u call=%llu hit par=%u seq=%u "
            "dist par=%08X seq=%08X pos par=%08X,%08X,%08X "
            "seq=%08X,%08X,%08X ret=%08X cont=%08X\n",
            total, g_calls, par->hit, seq->hit,
            par->dist_bits, seq->dist_bits,
            par->pos[0], par->pos[1], par->pos[2],
            seq->pos[0], seq->pos[1], seq->pos[2],
            c->esp, container);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF
static void maybe_print_stats(void)
{
    if (!tune_int(&g_tune.stats)) return;
    unsigned every = tune_uint(&g_tune.stats_every);
    if (!every) every = RAY_STATS_DEFAULT;
    if (g_calls - g_stats_last_calls < every) return;

    unsigned long long d_calls = g_calls - g_stats_last_calls;
    unsigned long long d_parallel = g_parallel_calls - g_stats_last_parallel;
    unsigned long long d_fallback = g_fallback_calls - g_stats_last_fallback;
    unsigned long long d_parallel_ns =
        g_parallel_ns - g_stats_last_parallel_ns;
    unsigned long long d_fallback_ns =
        g_fallback_ns - g_stats_last_fallback_ns;

    char par_avg[32];
    char fb_avg[32];
    if (tune_int(&g_tune.timing) && d_parallel)
        snprintf(par_avg, sizeof par_avg, "%.1fus",
                 (double)d_parallel_ns / (double)d_parallel / 1000.0);
    else
        snprintf(par_avg, sizeof par_avg, "n/a");
    if (tune_int(&g_tune.timing) && d_fallback)
        snprintf(fb_avg, sizeof fb_avg, "%.1fus",
                 (double)d_fallback_ns / (double)d_fallback / 1000.0);
    else
        snprintf(fb_avg, sizeof fb_avg, "n/a");

    unsigned long long total_avg =
        g_ray_total_samples ? g_ray_total_sum / g_ray_total_samples : 0;

    fprintf(stderr,
            "[raycast] stats +%llu calls: parallel=%llu (+%llu) "
            "fallback=%llu (+%llu) par_avg=%s fb_avg=%s "
            "last_total=%u last_chunks=%u threshold=%u min_chunk=%u "
            "chunks=%u stack_zero=%u copy=%u spin_us=%u main_spin_us=%u "
            "cpu_mask=0x%X total_n=%llu total_avg=%llu total_max=%u "
            "total_hist=[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]\n",
            d_calls,
            g_parallel_calls, d_parallel,
            g_fallback_calls, d_fallback,
            par_avg, fb_avg,
            g_last_total, g_last_chunks,
            tune_uint(&g_tune.threshold),
            tune_uint(&g_tune.min_chunk),
            tune_uint(&g_tune.chunk_limit),
            tune_uint(&g_tune.stack_zero),
            tune_uint(&g_tune.container_copy),
            tune_uint(&g_tune.spin_us),
            tune_uint(&g_tune.main_spin_us),
            tune_uint(&g_tune.worker_cpu_mask),
            g_ray_total_samples, total_avg, g_ray_total_max,
            g_ray_total_hist[0], g_ray_total_hist[1],
            g_ray_total_hist[2], g_ray_total_hist[3],
            g_ray_total_hist[4], g_ray_total_hist[5],
            g_ray_total_hist[6], g_ray_total_hist[7],
            g_ray_total_hist[8], g_ray_total_hist[9],
            g_ray_total_hist[10], g_ray_total_hist[11]);

    g_stats_last_calls = g_calls;
    g_stats_last_parallel = g_parallel_calls;
    g_stats_last_fallback = g_fallback_calls;
    g_stats_last_parallel_ns = g_parallel_ns;
    g_stats_last_fallback_ns = g_fallback_ns;
}
#endif

#define RAY_WAIT_SLEEP_NS 100000L

static int workers_done(unsigned workers, uint64_t seq)
{
    for (unsigned i = 0; i < workers; i++) {
        if (atomic_load_explicit(&g_worker[i].done_seq,
                                 memory_order_acquire) != seq)
            return 0;
    }
    return 1;
}

/* The old path blocked in sem_wait and paid a kernel wakeup on every ray.  A
 * short arrival poll covers the normal case; the sleep loop is only a safety
 * net for a worker that was descheduled or is waiting on an unrelated lock. */
static int wait_for_workers(unsigned workers, uint64_t seq,
                            unsigned main_spin_us)
{
    if (!workers) return 0;

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    uint64_t t0 = now_ns();
#endif

    if (main_spin_us) {
        uint64_t deadline = now_ns() + (uint64_t)main_spin_us * 1000ull;
        unsigned loops = 0;
        while (!workers_done(workers, seq)) {
            if ((++loops & 0x7Fu) == 0 && now_ns() >= deadline) break;
            cpu_relax();
        }
        if (workers_done(workers, seq)) {
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
            par_note_wait(now_ns() - t0);
#endif
            return 0;
        }
    }

    while (!workers_done(workers, seq)) {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = RAY_WAIT_SLEEP_NS;
        (void)nanosleep(&ts, NULL);
    }
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    par_note_wait(now_ns() - t0);
#endif
    return 1;
}

/* Debug-only adaptive main-spin budget.  A wait that finished inside the
 * spin did not need the whole budget; a wait that fell back to sleeping paid
 * a wakeup and should try a little longer next time.  This is a measured
 * control loop, not a per-scene prediction. */
#if WC3_PAR_LAYOUT_DEBUG
static void note_main_wait(unsigned workers, int slept)
{
    if (!workers || !atomic_load_explicit(&g_main_spin_adaptive,
                                          memory_order_relaxed)) return;
    unsigned cur = tune_uint(&g_tune.main_spin_us);
    if (slept) {
        if (cur < 2000u) cur *= 2u;
    } else {
        if (cur > 50u) cur = cur * 3u / 4u;
    }
    tune_set_uint(&g_tune.main_spin_us, cur);
}
#else
static void note_main_wait(unsigned workers, int slept)
{
    (void)workers;
    (void)slept;
}
#endif

/* Release exactly the workers that need to see the published job.  Common
 * repeated batches have the same active count: one shared futex wake covers
 * every one of them.  Growth additionally posts the semaphores of the newly
 * active workers, which were parked outside the previous active set. */
static void wake_workers(unsigned limit)
{
    if (!g_shared_wake) {
        for (unsigned i = 0; i < limit; i++)
            sem_post(&g_worker[i].wake);
        g_prev_active = limit;
        return;
    }

    unsigned prev = g_prev_active;
    if (prev)
        wake_shared_workers();
    if (limit > prev) {
        for (unsigned i = prev; i < limit; i++)
            sem_post(&g_worker[i].wake);
    }
    g_prev_active = limit;
}

/* Publish a fully initialized stack job.  The address and tagged active set
 * are visible before the sequence release store, so any worker that acquires
 * sequence N can trust the matching active set and can then read job N.  Only
 * the submit-lock holder writes g_job_seq, so load+store is a valid increment
 * while allowing the sequence store to remain the last publication. */
static uint64_t publish_job(uintptr_t addr, unsigned active)
{
    uint64_t seq = atomic_load_explicit(&g_job_seq, memory_order_relaxed) + 1u;
    atomic_store_explicit(&g_job_addr, addr, memory_order_release);
    atomic_store_explicit(&g_active_seq,
                          ((uint64_t)(uint32_t)seq << 32) | active,
                          memory_order_release);
    atomic_store_explicit(&g_job_seq, seq, memory_order_release);
    return seq;
}

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* ------------------------------------------------------------------ */
/* Phase execution.                                                    */
/*                                                                    */
/* The phase is one fork-join: publish the request array and split,    */
/* wake the active workers, run the last slice on the caller, wait for */
/* done_seq, then let the caller apply the scratch results.  Workers   */
/* never write guest memory; they only fill r->hit/dist/pos.           */
/* ------------------------------------------------------------------ */

static void phase_set_split(Wc3PhaseJob *pj, unsigned chunks)
{
    uint32_t total = pj->total;
    if (chunks < 1u) chunks = 1u;
    if (chunks > total) chunks = total;
    if (chunks < 1u) chunks = 1u;
    pj->chunks = chunks;

    uint32_t base = total / chunks;
    uint32_t rem = total % chunks;
    uint32_t start = 0;
    for (unsigned i = 0; i < chunks; i++) {
        uint32_t len = base + (i < rem ? 1u : 0u);
        pj->chunk_start[i] = start;
        pj->chunk_len[i] = len;
        start += len;
    }
}

#if WC3_PAR_LAYOUT_DEBUG
/* Measured weighted split for T>2.  The existing RayJob split is reused so
 * the phase and the per-call pool share one allocation policy.  The caller
 * must have already clamped chunks to the worker/thread limit. */
static void phase_set_weighted_split(Wc3PhaseJob *pj, unsigned chunks)
{
    uint64_t weights[WC3_PARALLEL_MAX_WORKERS];
    RayJob j;

    parallel_chunk_weights(weights, chunks);
    memset(&j, 0, sizeof j);
    job_set_weighted_split(&j, pj->total, chunks, weights);
    memcpy(pj->chunk_start, j.chunk_start, chunks * sizeof j.chunk_start[0]);
    memcpy(pj->chunk_len, j.chunk_len, chunks * sizeof j.chunk_len[0]);
    pj->chunks = chunks;
}
#else
static void phase_set_weighted_split(Wc3PhaseJob *pj, unsigned chunks)
{
    phase_set_split(pj, chunks);
}
#endif

static unsigned phase_active_chunks(const Wc3PhaseJob *pj)
{
    unsigned chunks = pj->chunks;
    unsigned active = pj->main_last ? chunks - 1u : chunks;
    while (active > 0u && pj->chunk_len[active - 1u] == 0u)
        active--;
    return active;
}

/* The main-last pool layout creates one thread fewer than g_workers.  A phase
 * that opts out of main participation must not publish a chunk for that
 * caller-only context. */
static unsigned phase_worker_threads(void)
{
    unsigned n = g_workers;
    if (parallel_main_last() && n >= 2u) n--;
    return n;
}

/* Prepare one request on a private context.  The request already owns a
 * private guest container snapshot, so execution reads it directly and never
 * touches the live container.  The hit path writes every output word before
 * returning; a miss leaves the outputs unread, so no pre-clear is needed.
 * The full CPU copy is deliberate: the shadow must reproduce the sequential
 * call exactly, and a product phase can later replace it with a reset of only
 * the fields the lifted chain is audited to dirty. */
static int phase_prepare_request(RayCtx *ctx, const Wc3PhaseJob *pj,
                                 uint32_t i)
{
    const Wc3PhaseRequest *r = &pj->req[i];
    const CPU *src = pj->req_cpu ? &pj->req_cpu[i] : pj->cpu;

    if (!src) return 0;

    if (pj->stack_zero) {
        if (ctx->stack_top <= ctx->stack_base + pj->stack_zero) return 0;
        memset(guest_host_ptr(ctx->stack_top - pj->stack_zero), 0,
               pj->stack_zero);
    }

    prepare_base(ctx, src, 1);
    ctx->cpu.ecx = r->container;
    push_arg(&ctx->cpu, r->user_ctx);
    push_arg(&ctx->cpu, ctx->out_dist);
    push_arg(&ctx->cpu, ctx->out_pos);
    push_arg(&ctx->cpu, r->in2);
    push_arg(&ctx->cpu, r->in1);
    push_arg(&ctx->cpu, RAY_SENTINEL);
    return 1;
}

static int phase_run_request(RayCtx *ctx, const Wc3PhaseJob *pj, uint32_t i)
{
    if (!phase_prepare_request(ctx, pj, i)) return 0;

    WC3_DIRECT_CALL_CLEAN(pj->fn, &ctx->cpu);

    Wc3PhaseRequest *r = &pj->req[i];
    r->hit = (ctx->cpu.eax != 0) ? 1u : 0u;
    if (r->hit) {
        r->dist_bits = rd32(ctx->out_dist);
        r->pos[0] = rd32(ctx->out_pos + 0u);
        r->pos[1] = rd32(ctx->out_pos + 4u);
        r->pos[2] = rd32(ctx->out_pos + 8u);
    }
    return 1;
}

static void run_phase_slice(RayCtx *ctx, const Wc3PhaseJob *pj, unsigned idx,
                            int main_chunk)
{
    uint32_t start = pj->chunk_start[idx];
    uint32_t end = start + pj->chunk_len[idx];
    int saved_active = t_ray_active;

    (void)main_chunk;
    ctx->phase_failed = 0;
    ctx->phase_slice_ns = 0;
    ctx->phase_count = end - start;
    t_ray_active = 1;

    uint64_t t0 = now_ns();
    for (uint32_t i = start; i < end; i++) {
        if (!phase_run_request(ctx, pj, i)) {
            ctx->phase_failed = 1;
            break;
        }
    }
    ctx->phase_slice_ns = now_ns() - t0;
    t_ray_active = saved_active;
}

/* Wait for a new mailbox sequence.  The futex word is the low 32 bits of
 * the mailbox (the sequence), so every publish changes the word the kernel
 * compares.  A done bit in the high half does not need to wake this thread;
 * a spurious wake is still safe because the loop re-checks the sequence. */
static void phase_worker_wait(RayCtx *ctx, uint64_t word)
{
    (void)ctx;
    uint64_t deadline = now_ns() + 100000ull;
    while (atomic_load_explicit(&g_phase_mailbox,
                                memory_order_acquire) == word) {
        if (atomic_load_explicit(&g_phase_shutdown, memory_order_acquire))
            return;
        if (now_ns() >= deadline) break;
        cpu_relax();
    }
    if (atomic_load_explicit(&g_phase_mailbox, memory_order_acquire) != word)
        return;
#if defined(__NR_futex)
    if (g_shared_wake) {
        (void)syscall(__NR_futex, (int *)(uintptr_t)&g_phase_mailbox,
                      WC3_FUTEX_WAIT_PRIVATE, (int)(uint32_t)word,
                      NULL, NULL, 0);
        return;
    }
#endif
    while (atomic_load_explicit(&g_phase_mailbox,
                                memory_order_acquire) == word) {
        if (atomic_load_explicit(&g_phase_shutdown, memory_order_acquire))
            return;
        cpu_relax();
    }
}

static void wake_phase_workers(void)
{
#if defined(__NR_futex)
    if (g_shared_wake)
        (void)syscall(__NR_futex, (int *)(uintptr_t)&g_phase_mailbox,
                      WC3_FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#else
    (void)g_shared_wake;
#endif
}

static void *phase_worker_main(void *arg)
{
    RayCtx *ctx = (RayCtx *)arg;
    char name[16];
    snprintf(name, sizeof name, "wc3-phase-%d", ctx->index);
    (void)pthread_setname_np(pthread_self(), name);
    apply_worker_affinity(ctx);

    for (;;) {
        if (atomic_load_explicit(&g_phase_shutdown, memory_order_acquire))
            break;
        uint64_t word = atomic_load_explicit(&g_phase_mailbox,
                                             memory_order_acquire);
        uint32_t seq = (uint32_t)word;
        if (seq == ctx->phase_seen) {
            phase_worker_wait(ctx, word);
            continue;
        }
        ctx->phase_seen = seq;
        const Wc3PhaseJob *pj = g_phase_job;
        uint32_t active = pj->active;
        if ((unsigned)ctx->index >= active) {
            atomic_store_explicit(&ctx->phase_ack, seq, memory_order_release);
            continue;
        }
        run_phase_slice(ctx, pj, (unsigned)ctx->index, 0);
        uint32_t bit = 1u << ctx->index;
        if (active == 1u) {
            atomic_store_explicit(&g_phase_mailbox,
                                  (uint64_t)seq | ((uint64_t)bit << 32),
                                  memory_order_release);
        } else {
            atomic_fetch_or_explicit(&g_phase_mailbox,
                                     (uint64_t)bit << 32,
                                     memory_order_release);
        }
        atomic_store_explicit(&ctx->phase_ack, seq, memory_order_release);
    }
    return NULL;
}

static int phase_run_job(Wc3PhaseJob *pj)
{
    if (!ready()) return 0;
    if (!g_phase.enabled && !g_phase.shadow_busy) return 0;
    if (!g_phase_pool_ready) return 0;
    if (pj->total < 2u) return 0;

    uint64_t run_t0 = now_ns();
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_phase_busy, &expected, 1,
            memory_order_acq_rel, memory_order_acquire))
        return 0;

    unsigned chunks = g_phase.chunks;
    if (!chunks) {
        chunks = pj->total < g_workers ? pj->total : g_workers;
        if (chunks > WC3_PHASE_AUTO_CHUNKS) chunks = WC3_PHASE_AUTO_CHUNKS;
    }
    if (chunks < 2u) chunks = 2u;
    unsigned max_chunks = pj->main_last ? g_workers : phase_worker_threads();
    if (max_chunks < 2u) {
        atomic_store_explicit(&g_phase_busy, 0, memory_order_release);
        return 0;
    }
    if (chunks > max_chunks) chunks = max_chunks;
    if (g_phase.weighted)
        phase_set_weighted_split(pj, chunks);
    else
        phase_set_split(pj, chunks);

    unsigned active = phase_active_chunks(pj);
    if (!active || active > WC3_PHASE_MAILBOX_MAX_WORKERS) {
        atomic_store_explicit(&g_phase_busy, 0, memory_order_release);
        return 0;
    }

    pj->active = active;
    pj->failed = 0;

    int saved_active = t_ray_active;
    t_ray_active = 1;

    /* One publish: publish the job pointer, then release-store the mailbox
     * sequence.  The job lives on the caller's frame until this function
     * returns, and the caller waits for every active worker before returning,
     * so the pointer is valid for the whole slice.  The sequence is the
     * low 32 bits and the futex word; the done mask is the high 32 bits. */
    g_phase_job = pj;
    uint32_t seq = ++g_phase_seq;
    atomic_store_explicit(&g_phase_mailbox, (uint64_t)seq,
                          memory_order_release);

    uint64_t t1 = now_ns();
    wake_phase_workers();
    uint64_t t2 = now_ns();

    if (pj->main_last) {
        RayCtx *main_ctx = &g_worker[chunks - 1u];
        run_phase_slice(main_ctx, pj, chunks - 1u, 1);
    }

    uint32_t mask = active >= 32u ? 0xFFFFFFFFu : ((1u << active) - 1u);
    uint64_t deadline = now_ns() + (uint64_t)g_phase.spin_us * 1000ull;
    unsigned loops = 0;
    for (;;) {
        uint64_t w = atomic_load_explicit(&g_phase_mailbox,
                                          memory_order_acquire);
        if ((uint32_t)w == seq && (uint32_t)(w >> 32) == mask)
            break;
        if (g_phase.spin_us &&
            ((++loops & 0x7Fu) != 0u || now_ns() < deadline)) {
            cpu_relax();
            continue;
        }
        break;
    }
    while (1) {
        uint64_t w = atomic_load_explicit(&g_phase_mailbox,
                                          memory_order_acquire);
        if ((uint32_t)w == seq && (uint32_t)(w >> 32) == mask)
            break;
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = RAY_WAIT_SLEEP_NS;
        (void)nanosleep(&ts, NULL);
    }

    /* The done mask covers only active workers.  An inactive worker still has
     * to read the published job pointer to learn that it is inactive, and the
     * publisher does not wait for it in the mask loop above.  Wait for every
     * worker to acknowledge the sequence before the caller's job frame can go
     * away; otherwise a descheduled inactive worker can dereference a stale
     * pointer after the frame has been reused. */
    for (;;) {
        int all = 1;
        for (unsigned i = 0; i < g_phase_thread_count; i++) {
            if (atomic_load_explicit(&g_phase_ctx[i].phase_ack,
                                     memory_order_acquire) != seq) {
                all = 0;
                break;
            }
        }
        if (all)
            break;
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = RAY_WAIT_SLEEP_NS;
        (void)nanosleep(&ts, NULL);
    }
    g_phase_job = NULL;
    uint64_t t3 = now_ns();

    int failed = 0;
    for (unsigned i = 0; i < active; i++) {
        if (!pj->chunk_len[i]) continue;
        if (g_phase_ctx[i].phase_failed) {
            failed = 1;
            break;
        }
    }
    if (!failed && pj->main_last && chunks) {
        if (g_worker[chunks - 1u].phase_failed)
            failed = 1;
    }
    pj->failed = failed;

    g_phase.last_wake_ns = t2 - t1;
    g_phase.last_join_ns = t3 - t2;
    g_phase.last_run_ns = t3 - run_t0;
    g_phase.last_max_slice_ns = 0;
    for (unsigned i = 0; i < active; i++) {
        if (g_phase_ctx[i].phase_slice_ns > g_phase.last_max_slice_ns)
            g_phase.last_max_slice_ns = g_phase_ctx[i].phase_slice_ns;
    }
    if (pj->main_last && chunks) {
        uint64_t main_ns = g_worker[chunks - 1u].phase_slice_ns;
        if (main_ns > g_phase.last_max_slice_ns)
            g_phase.last_max_slice_ns = main_ns;
    }

    atomic_store_explicit(&g_phase_busy, 0, memory_order_release);
    t_ray_active = saved_active;
    return !failed;
}

/* Product-facing debug API.  A future LiftPass collect/apply pair calls
 * wc3_phase_reserve() before the stateful prefix and wc3_phase_commit()
 * after it.  Reserving first keeps the failure path safe: when no slot is
 * available the collect half runs the original lifted function instead of
 * running the prefix and only then discovering that the phase cannot take
 * the request.  The shadow below uses the same storage but does not go
 * through this API. */
int wc3_phase_reserve(void)
{
    phase_sync_config();
    if (!g_phase.enabled) return 0;
    if (!atomic_load_explicit(&g_phase_cfg.enabled, memory_order_relaxed))
        return 0;
    if (t_ray_active) return 0;
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return 0;
    if (atomic_load_explicit(&g_job_addr, memory_order_acquire)) return 0;
    if (g_phase.count + g_phase.reserved >= WC3_PHASE_MAX_REQUESTS)
        return 0;
    g_phase.reserved++;
    return 1;
}

static void phase_commit_fail(const char *why)
{
    fprintf(stderr, "[phase] commit failed: %s\n", why);
    abort();
}

void wc3_phase_commit(CPU *c, wc3_lifted_fn fn, uint32_t container,
                      uint32_t array, uint32_t count, uint32_t in1,
                      uint32_t in2, uint32_t out_pos, uint32_t out_dist,
                      uint32_t user_ctx, uint32_t frame_va, uint32_t frame_len)
{
    Wc3PhaseRequest *r;
    uint32_t index;
    uint64_t bytes;

    if (!g_phase.reserved) phase_commit_fail("no reserved slot");
    if (!g_phase_container_ready)
        phase_commit_fail("container snapshot unavailable");
    index = g_phase.count + g_phase.reserved - 1u;
    if (index >= WC3_PHASE_MAX_REQUESTS) phase_commit_fail("slot out of range");
    if (!c || !fn || !container || count == 0u || count > 0x100000u)
        phase_commit_fail("bad request");
    if (!hle_android_guest_ok(container, WC3_PHASE_CONTAINER_SNAP))
        phase_commit_fail("bad container range");

    bytes = (uint64_t)count * 4u;
    if (!array || bytes > 0xFFFFFFFFu ||
        !hle_android_guest_ok(array, (uint32_t)bytes))
        phase_commit_fail("bad array range");
    if (!out_pos || !out_dist) phase_commit_fail("missing outputs");
    if (!hle_android_guest_ok(out_pos, 12u) ||
        !hle_android_guest_ok(out_dist, 4u))
        phase_commit_fail("bad output range");
    if (frame_len > WC3_PHASE_FRAME_MAX) phase_commit_fail("frame too large");
    if (frame_len && (!frame_va ||
                      !hle_android_guest_ok(frame_va, frame_len)))
        phase_commit_fail("bad frame range");

    r = &g_phase.req[index];
    r->index = index;
    r->array = array;
    r->count = count;
    r->out_pos = out_pos;
    r->out_dist = out_dist;
    r->in1 = in1;
    r->in2 = in2;
    r->user_ctx = user_ctx;
    r->frame_va = frame_va;
    r->frame_len = frame_len;
    if (frame_len)
        memcpy(r->frame, guest_host_ptr(frame_va), frame_len);

    /* One copy at collect time replaces the per-run copy into a worker
     * scratch.  The slot is private to this request and is read-only while
     * the phase runs. */
    uint32_t slot = phase_container_slot(index);
    memcpy(guest_host_ptr(slot), guest_host_ptr(container),
           WC3_PHASE_CONTAINER_SNAP);
    wr32(slot + 0x110u, count);
    wr32(slot + 0x114u, array);
    r->container = slot;

    g_phase_cpu[index] = *c;
    g_phase_level_count[index] = 0;
    g_phase.fn = fn;
    g_phase.reserved--;
    g_phase.count++;
    g_phase.captures++;
    g_phase.ran = 0;
}

int wc3_phase_run(void)
{
    Wc3PhaseJob pj;

    if (!g_phase.enabled || g_phase.count < g_phase.threshold) return 0;
    if (g_phase.reserved) return 0;
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return 0;

    memset(&pj, 0, sizeof pj);
    pj.req = g_phase.req;
    pj.cpu = NULL;
    pj.req_cpu = g_phase_cpu;
    pj.total = g_phase.count;
    pj.fn = g_phase.fn;
    pj.stack_zero = g_phase.stack_zero;
    pj.main_last = g_phase.main_last;

    int ok = phase_run_job(&pj);
    g_phase.ran = ok;
    if (ok) {
        par_note_phase_par(pj.chunks, g_phase.last_run_ns,
                           g_phase.last_wake_ns, g_phase.last_join_ns,
                           g_phase.last_max_slice_ns);
    }
    return ok;
}

const Wc3PhaseRequest *wc3_phase_result(unsigned index)
{
    if (!g_phase.ran || index >= g_phase.count) return NULL;
    return &g_phase.req[index];
}

const CPU *wc3_phase_request_cpu(unsigned index)
{
    if (!g_phase.ran || index >= g_phase.count) return NULL;
    return &g_phase_cpu[index];
}

void wc3_phase_restore_frame(unsigned index)
{
    const Wc3PhaseRequest *r;

    if (!g_phase.ran || index >= g_phase.count) return;
    r = &g_phase.req[index];
    if (r->frame_len && r->frame_len <= WC3_PHASE_FRAME_MAX &&
        r->frame_va && hle_android_guest_ok(r->frame_va, r->frame_len))
        memcpy(guest_host_ptr(r->frame_va), r->frame, r->frame_len);
}

void wc3_phase_commit_level(CPU *c, unsigned level, uint32_t frame_va,
                            uint32_t frame_len)
{
    Wc3PhaseLevel *lv;
    uint32_t index;

    if (!g_phase.enabled) phase_commit_fail("level commit with phase off");
    if (!g_phase.count) phase_commit_fail("level commit without request");
    if (level == 0u || level >= WC3_PHASE_MAX_LEVELS)
        phase_commit_fail("bad level");
    index = g_phase.count - 1u;
    if (index >= WC3_PHASE_MAX_REQUESTS)
        phase_commit_fail("level slot out of range");
    if (!c) phase_commit_fail("null level cpu");
    if (frame_len > WC3_PHASE_FRAME_MAX)
        phase_commit_fail("level frame too large");
    if (frame_len && (!frame_va || !hle_android_guest_ok(frame_va, frame_len)))
        phase_commit_fail("bad level frame range");

    lv = &g_phase_level[index][level];
    lv->cpu = *c;
    lv->frame_va = frame_va;
    lv->frame_len = frame_len;
    if (frame_len)
        memcpy(lv->frame, guest_host_ptr(frame_va), frame_len);
    if (g_phase_level_count[index] <= level)
        g_phase_level_count[index] = (uint8_t)(level + 1u);
}

const CPU *wc3_phase_request_cpu_level(unsigned index, unsigned level)
{
    if (!g_phase.ran || index >= g_phase.count) return NULL;
    if (level == 0u) return &g_phase_cpu[index];
    if (level >= WC3_PHASE_MAX_LEVELS) return NULL;
    if (level >= g_phase_level_count[index]) return NULL;
    return &g_phase_level[index][level].cpu;
}

void wc3_phase_restore_frame_level(unsigned index, unsigned level)
{
    const Wc3PhaseLevel *lv;

    if (!g_phase.ran || index >= g_phase.count) return;
    if (level == 0u) {
        wc3_phase_restore_frame(index);
        return;
    }
    if (level >= WC3_PHASE_MAX_LEVELS) return;
    if (level >= g_phase_level_count[index]) return;
    lv = &g_phase_level[index][level];
    if (lv->frame_len && lv->frame_len <= WC3_PHASE_FRAME_MAX &&
        lv->frame_va && hle_android_guest_ok(lv->frame_va, lv->frame_len))
        memcpy(guest_host_ptr(lv->frame_va), lv->frame, lv->frame_len);
}

unsigned wc3_phase_count(void)
{
    return g_phase.enabled ? g_phase.count : 0u;
}

unsigned wc3_phase_apply_index(void)
{
    return t_phase_apply_index;
}

int wc3_phase_window_full(void)
{
    if (!g_phase.enabled) return 0;
    return g_phase.count + g_phase.reserved >= WC3_PHASE_MAX_REQUESTS;
}

int wc3_phase_enabled(void)
{
    return g_phase.enabled ? 1 : 0;
}

int wc3_phase_arm(int on)
{
    int prev = t_phase_armed;
    t_phase_armed = (on && g_phase.enabled) ? 1 : 0;
    return prev;
}

int wc3_phase_armed(void)
{
    return t_phase_armed;
}

int wc3_phase_run_or_seq(void)
{
    Wc3PhaseJob pj;

    if (!g_phase.enabled || !g_phase.count) return 0;
    if (wc3_phase_run()) return 1;
    if (!g_phase_seq_ctx_ready || !g_phase_container_ready) return 0;

    memset(&pj, 0, sizeof pj);
    pj.req = g_phase.req;
    pj.cpu = NULL;
    pj.req_cpu = g_phase_cpu;
    pj.total = g_phase.count;
    pj.fn = g_phase.fn;
    pj.stack_zero = g_phase.stack_zero;
    pj.main_last = g_phase.main_last;

    uint64_t seq_t0 = now_ns();
    for (uint32_t i = 0; i < pj.total; i++) {
        if (!phase_run_request(&g_phase_seq_ctx, &pj, i))
            return 0;
    }
    par_note_phase_seq(now_ns() - seq_t0);
    g_phase.ran = 1;
    return 1;
}

int wc3_phase_apply_all(CPU *c, Wc3PhaseApplyFn apply)
{
    CPU loop;
    uint32_t n;
    uint32_t applied;
    uint32_t i;

    if (!g_phase.enabled || !g_phase.count) return 0;
    if (!c || !apply) phase_commit_fail("bad apply all");
    if (t_phase_apply_active) return 0;

    uint64_t apply_t0 = now_ns();
    t_phase_apply_active = 1;
    n = g_phase.count;
    loop = *c;
    applied = 0;
    for (;;) {
        if (n <= applied) break;
        if (!wc3_phase_run_or_seq())
            phase_commit_fail("phase run failed");
        for (i = applied; i < n; i++) {
            uint32_t before = g_phase.count;
            t_phase_apply_index = i + 1u;
            apply(c, i);
            c->disp_depth = loop.disp_depth;
            c->disp_draining = loop.disp_draining;
            WC3_CLEAN_DRAIN(c);
            c->disp_depth = loop.disp_depth;
            c->disp_draining = loop.disp_draining;
            if (g_phase.count != before) {
                /* The apply postfix re-entered the object loop and appended
                 * requests.  Extend the slice and rerun before applying the
                 * rest, so g_phase.ran covers every request. */
                n = g_phase.count;
                if (!wc3_phase_run_or_seq())
                    phase_commit_fail("phase run failed");
            }
        }
        applied = n;
        if (g_phase.count > n) n = g_phase.count;
    }
    par_note_phase_apply((unsigned long long)applied,
                         now_ns() - apply_t0);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    g_phase.applies++;
    if (g_phase.applies == 1u || (g_phase.applies & 0xFFu) == 0u) {
        unsigned long long par_runs =
            atomic_load_explicit(&g_eff.phase_par_runs, memory_order_relaxed);
        unsigned long long seq_runs =
            atomic_load_explicit(&g_eff.phase_seq_runs, memory_order_relaxed);
        fprintf(stderr,
                "[phase] applies=%llu captures=%llu count=%u ran=%d "
                "par=%llu seq=%llu wake_us=%llu join_us=%llu "
                "max_slice_us=%llu\n",
                g_phase.applies, g_phase.captures, g_phase.count,
                g_phase.ran, par_runs, seq_runs,
                (unsigned long long)(g_phase.last_wake_ns / 1000u),
                (unsigned long long)(g_phase.last_join_ns / 1000u),
                (unsigned long long)(g_phase.last_max_slice_ns / 1000u));
    }
#endif
    *c = loop;
    wc3_phase_reset();
    t_phase_apply_index = 0;
    t_phase_apply_active = 0;
    return 1;
}

void wc3_phase_reset(void)
{
    g_phase.count = 0;
    g_phase.reserved = 0;
    g_phase.ran = 0;
    phase_sync_config();
}

/* Replay the captured batch sequentially and through the phase pool, then
 * compare every hit/dist/pos bit.  This is the mandatory first step before
 * any product integration: it changes no guest state and no caller register.
 * The sequential result is the definition of correct. */
static void phase_shadow_flush(void)
{
    uint32_t n = g_phase.count;
    if (!n) return;

    g_phase.shadow_busy = 1;
    if (!g_phase_seq_ctx_ready || !g_phase_container_ready) {
        g_phase.count = 0;
        g_phase.reserved = 0;
        g_phase.shadow_busy = 0;
        phase_sync_config();
        return;
    }

    Wc3PhaseJob pj;
    memset(&pj, 0, sizeof pj);
    pj.req = g_phase.req;
    pj.cpu = NULL;
    pj.req_cpu = g_phase_cpu;
    pj.total = n;
    pj.fn = g_phase.fn;
    pj.stack_zero = g_phase.stack_zero;
    pj.main_last = g_phase.main_last;

    uint64_t seq_t0 = now_ns();
    int seq_ok = 1;
    for (uint32_t i = 0; i < n; i++) {
        if (!phase_run_request(&g_phase_seq_ctx, &pj, i)) {
            seq_ok = 0;
            break;
        }
        g_phase.seq_result[i].hit = g_phase.req[i].hit;
        g_phase.seq_result[i].dist_bits = g_phase.req[i].dist_bits;
        g_phase.seq_result[i].pos[0] = g_phase.req[i].pos[0];
        g_phase.seq_result[i].pos[1] = g_phase.req[i].pos[1];
        g_phase.seq_result[i].pos[2] = g_phase.req[i].pos[2];
    }
    uint64_t seq_ns = now_ns() - seq_t0;

    uint64_t par_t0 = now_ns();
    int par_ok = phase_run_job(&pj);
    uint64_t par_ns = now_ns() - par_t0;

    unsigned long long mismatch = 0;
    int equal = par_ok && seq_ok;
    if (par_ok && seq_ok) {
        for (uint32_t i = 0; i < n; i++) {
            const Wc3PhaseRequest *p = &g_phase.req[i];
            const Wc3PhaseResult *s = &g_phase.seq_result[i];
            /* A miss has no defined dist/pos.  Compare those words only on
             * a hit; otherwise a stale value from an earlier request in the
             * same chunk would look like a mismatch even though apply never
             * reads it. */
            if (p->hit != s->hit ||
                (p->hit &&
                 (p->dist_bits != s->dist_bits ||
                  p->pos[0] != s->pos[0] ||
                  p->pos[1] != s->pos[1] ||
                  p->pos[2] != s->pos[2]))) {
                equal = 0;
                mismatch++;
            }
        }
    }

    g_phase.flushes++;
    g_phase.mismatches += mismatch;
    g_phase.seq_ns_sum += seq_ns;
    g_phase.par_ns_sum += par_ns;
    g_phase.last_seq_ns = seq_ns;
    g_phase.last_par_ns = par_ns;
    par_note_phase_shadow(mismatch, seq_ns, par_ns);

    unsigned long long speedup =
        par_ns ? (seq_ns * 100ull) / par_ns : 0ull;
    fprintf(stderr,
            "[phase-shadow] n=%u chunks=%u seq_ok=%d par_ok=%d equal=%d "
            "mismatch=%llu seq_ns=%llu par_ns=%llu speedup_x100=%llu "
            "wake_ns=%llu join_ns=%llu max_slice_ns=%llu "
            "captures=%llu flushes=%llu\n",
            n, pj.chunks, seq_ok, par_ok, equal, mismatch,
            (unsigned long long)seq_ns, (unsigned long long)par_ns, speedup,
            (unsigned long long)g_phase.last_wake_ns,
            (unsigned long long)g_phase.last_join_ns,
            (unsigned long long)g_phase.last_max_slice_ns,
            g_phase.captures, g_phase.flushes);

    g_phase.count = 0;
    g_phase.reserved = 0;
    g_phase.shadow_busy = 0;
    phase_sync_config();
}

static void phase_shadow_capture(CPU *c, wc3_lifted_fn fn, uint32_t container,
                                 uint32_t total)
{
    phase_sync_config();
    if (!g_phase_seq_ctx_ready || !g_phase_container_ready) return;
    if (g_phase.enabled) return;
    if (g_phase.shadow_busy) return;

    int cfg_enabled =
        atomic_load_explicit(&g_phase_cfg.enabled, memory_order_relaxed);
    int cfg_shadow =
        atomic_load_explicit(&g_phase_cfg.shadow, memory_order_relaxed);
    if (!cfg_shadow || cfg_enabled) {
        /* The tuner changed the mode while a shadow window was pending.
         * Finish that window first; phase_sync_config() applies the new mode
         * after the window is empty. */
        if (g_phase.count)
            phase_shadow_flush();
        return;
    }
    if (!g_phase.shadow_enabled) return;

    if (t_ray_active) return;
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return;
    if (atomic_load_explicit(&g_job_addr, memory_order_acquire)) return;
    if (!container || total == 0u || total > 0x100000u) return;
    if (!hle_android_guest_ok(container, WC3_PHASE_CONTAINER_SNAP)) return;

    uint32_t sp = c->esp;
    if (!hle_android_guest_ok(sp, 24u)) return;

    uint32_t array = rd32(container + 0x114u);
    uint64_t bytes = (uint64_t)total * 4u;
    if (!array || bytes > 0xFFFFFFFFu ||
        !hle_android_guest_ok(array, (uint32_t)bytes))
        return;

    if (g_phase.count >= g_phase.max_requests)
        phase_shadow_flush();
    if (g_phase.count >= WC3_PHASE_MAX_REQUESTS) return;

    uint32_t index = g_phase.count;
    uint32_t slot = phase_container_slot(index);
    Wc3PhaseRequest *r = &g_phase.req[index];
    r->index = index;
    r->array = array;
    r->count = total;
    r->out_pos = rd32(sp + 12u);
    r->out_dist = rd32(sp + 16u);
    r->in1 = rd32(sp + 4u);
    r->in2 = rd32(sp + 8u);
    r->user_ctx = rd32(sp + 20u);
    r->frame_va = 0;
    r->frame_len = 0;
    memcpy(guest_host_ptr(slot), guest_host_ptr(container),
           WC3_PHASE_CONTAINER_SNAP);
    wr32(slot + 0x110u, total);
    wr32(slot + 0x114u, array);
    r->container = slot;
    g_phase_cpu[index] = *c;
    g_phase.fn = fn;
    g_phase.count++;
    g_phase.captures++;

    if (g_phase.count >= g_phase.max_requests)
        phase_shadow_flush();
}
#endif

/* Dispatch a vertex batch.  All source and output ranges were validated by
 * the caller.  Returns 0 only when the pool could not be used; on 1 the
 * caller's frame and the real globals already match the sequential epilogue. */

#endif /* WC3_HLE_ANDROID_PARALLEL_RAYCAST_WORKERS_H */

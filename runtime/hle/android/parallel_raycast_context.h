/* Ray context allocation, stack setup and chunk runners for parallel_raycast.c.
 * Moved verbatim out of parallel_raycast.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_PARALLEL_RAYCAST_CONTEXT_H
#define WC3_HLE_ANDROID_PARALLEL_RAYCAST_CONTEXT_H

static void set_tuning_defaults(void)
{
    unsigned workers = g_workers ? g_workers : auto_worker_count();
    uint64_t auto_threshold = (uint64_t)workers * RAY_AUTO_THRESHOLD_CHUNK;
    uint64_t auto_floor = (uint64_t)RAY_MIN_CHUNK * 2u;
    if (auto_threshold < auto_floor) auto_threshold = auto_floor;

    /* The live tune file is a diagnostic tool, not a product input.  Require
     * an explicit opt-in so a stale file cannot pin worker count or affinity. */
#if WC3_DEBUG && WC3_DEBUG_HLE
    g_tune_file_enabled = env_on("WC3_RAY_TUNE");
#endif
    if (auto_threshold > RAY_MAX_THRESHOLD) auto_threshold = RAY_MAX_THRESHOLD;

    unsigned threshold = (unsigned)auto_threshold;
#if WC3_DEBUG && WC3_DEBUG_HLE
    int threshold_auto = 1;
#endif
#if WC3_PAR_LAYOUT_DEBUG
    const char *s = getenv("WC3_PARALLEL_RAYCAST_THRESHOLD");
    if (s && *s) {
        unsigned u;
        if (parse_uint(s, &u) && u <= RAY_MAX_THRESHOLD) {
            threshold = u;
#if WC3_DEBUG && WC3_DEBUG_HLE
            threshold_auto = 0;
#endif
        }
    }
#endif

    tune_set_int(&g_tune.enabled, 1);
    tune_set_uint(&g_tune.threshold, threshold);
    tune_set_uint(&g_tune.chunk_limit, 0);
    tune_set_uint(&g_tune.min_chunk, RAY_MIN_CHUNK);
    tune_set_uint(&g_tune.stack_zero, RAY_STACK_ZERO);
    tune_set_uint(&g_tune.container_copy, RAY_CONTAINER_DEFAULT);
#if WC3_PAR_LAYOUT_DEBUG
    tune_set_int(&g_tune.verify, env_on("WC3_RAY_VERIFY"));
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    {
        const char *stats = getenv("WC3_RAY_STATS");
        /* A PERF build is already a diagnostic build.  Default the counters
         * on; an explicit WC3_RAY_STATS=0 still turns them off. */
        tune_set_int(&g_tune.stats,
                     stats && *stats ? env_on("WC3_RAY_STATS") : 1);
    }
    /* A PERF build needs the fallback/parallel split in its periodic line;
     * release has no counters at all.  The two clock reads per call are noise
     * next to the guest candidate loop on the loaded map. */
    tune_set_int(&g_tune.timing, 1);
    tune_set_uint(&g_tune.stats_every, RAY_STATS_DEFAULT);
#endif
    tune_set_uint(&g_tune.spin_us, 0u);
    tune_set_uint(&g_tune.main_spin_us, 1000u);
    tune_set_uint(&g_tune.worker_cpu_mask, 0u);
#if WC3_PAR_LAYOUT_DEBUG
    tune_set_uint(&g_tune.spin_us,
                  env_u("WC3_RAY_SPIN_US", 0u, 10000u));
    tune_set_uint(&g_tune.main_spin_us,
                  env_u("WC3_RAY_MAIN_SPIN_US", 1000u, 1000000u));
    tune_set_uint(&g_tune.worker_cpu_mask,
                  env_u("WC3_RAY_WORKER_CPU_MASK", 0u, UINT_MAX));
    g_main_last = !env_off("WC3_MAIN_LAST");
    g_ray_split_ceil = env_on("WC3_RAY_SPLIT_CEIL");
    g_vertex_split_ceil = env_on("WC3_VERTEX_SPLIT_CEIL");
    g_triangle_split_ceil = env_on("WC3_TRIANGLE_SPLIT_CEIL");
    g_weighted_split = env_on("WC3_WEIGHTED_SPLIT");
    g_reject_slow = env_on("WC3_REJECT_SLOW");
    g_main_spin_adaptive = env_on("WC3_MAIN_SPIN_ADAPTIVE");
    fprintf(stderr,
            "[parallel] main_last=%d ray_ceil=%d vertex_ceil=%d "
            "triangle_ceil=%d weighted=%d reject_slow=%d spin_adaptive=%d\n",
            g_main_last, g_ray_split_ceil, g_vertex_split_ceil,
            g_triangle_split_ceil, g_weighted_split, g_reject_slow,
            g_main_spin_adaptive);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    g_threshold_auto = threshold_auto;
#endif
}

static void teb_init_local(uint32_t teb, uint32_t stack_base,
                           uint32_t stack_size, uint32_t tid)
{
    memset(guest_host_ptr(teb), 0, RAY_TEB_SIZE);
    wr32(teb + 0x00u, 0xFFFFFFFFu);          /* empty SEH chain */
    wr32(teb + 0x04u, stack_base + stack_size); /* StackBase */
    wr32(teb + 0x08u, stack_base);           /* StackLimit */
    wr32(teb + 0x18u, teb);                  /* Self */
    wr32(teb + 0x20u, 0x00010000u);          /* process id, synthetic */
    wr32(teb + 0x24u, tid);                  /* thread id, synthetic */
}

static int alloc_ctx(RayCtx *ctx, unsigned index)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->index = (int)index;
    ctx->assigned_cpu = -1;

    if (sem_init(&ctx->wake, 0, 0) != 0) return 0;
    ctx->wake_init = 1;

    ctx->stack_base = hle_guest_alloc(RAY_STACK_SIZE);
    ctx->teb = hle_guest_alloc(RAY_TEB_SIZE);
    ctx->scratch = hle_guest_alloc(RAY_SCRATCH_SIZE);
    ctx->vertex_globals = hle_guest_alloc(VERTEX_GLOBALS_SIZE);
    if (!ctx->stack_base || !ctx->teb || !ctx->scratch ||
        !ctx->vertex_globals)
        goto fail;
    if (!hle_android_guest_ok(ctx->stack_base, RAY_STACK_SIZE) ||
        !hle_android_guest_ok(ctx->teb, RAY_TEB_SIZE) ||
        !hle_android_guest_ok(ctx->scratch, RAY_SCRATCH_SIZE) ||
        !hle_android_guest_ok(ctx->vertex_globals, VERTEX_GLOBALS_SIZE))
        goto fail;

    memset(guest_host_ptr(ctx->stack_base), 0, RAY_STACK_SIZE);
    memset(guest_host_ptr(ctx->scratch), 0, RAY_SCRATCH_SIZE);
    memset(guest_host_ptr(ctx->vertex_globals), 0, VERTEX_GLOBALS_SIZE);
    teb_init_local(ctx->teb, ctx->stack_base, RAY_STACK_SIZE,
                   0x100u + (uint32_t)index);

    ctx->container = ctx->scratch;
    ctx->out_pos = ctx->scratch + 0x200u;
    ctx->out_dist = ctx->scratch + 0x210u;
    ctx->stack_top = (ctx->stack_base + RAY_STACK_SIZE -
                      RAY_STACK_TOP_RESERVE) & ~15u;
    if (ctx->stack_top <= ctx->stack_base + RAY_STACK_ZERO_MAX) goto fail;
    return 1;

fail:
    sem_destroy(&ctx->wake);
    ctx->wake_init = 0;
    return 0;
}

/* Copy the live caller CPU, then replace only the things that belong to the
 * worker: stack, TEB, dispatch state and the register arguments.  XMM/x87,
 * TLS slots, timestamps and flags are intentionally inherited. */
static void prepare_base(RayCtx *ctx, const CPU *src, int copy_src)
{
    CPU *w = &ctx->cpu;
    if (copy_src) {
        *w = *src;
    } else {
        memset(w, 0, sizeof *w);
        cpu_x87_init_thread(w);
    }

    w->eax = 0;
    w->ebx = 0;
    w->ecx = 0;
    w->edx = 0;
    w->esi = 0;
    w->edi = 0;
    w->ebp = 0;
    w->eip = 0;
    w->esp = ctx->stack_top;
    w->disp_depth = 0;
    w->disp_pending_valid = 0;
    w->disp_pending_kind = WC3_DISP_PENDING_VA;
    w->disp_pending_target = 0;
    w->disp_draining = 0;
    w->fs_base = ctx->teb;
    w->fs = 0x53u;
    w->es = 0x2Bu;
    w->ds = 0x2Bu;
    w->ss = 0x2Bu;
    w->cs = 0x23u;
    w->gs = 0;
    /* The candidate chain does not use the SEH chain, but a nested HLE call
     * may.  Start it empty on every entry; the TEB itself is persistent. */
    wr32(ctx->teb + 0x00u, 0xFFFFFFFFu);
}

static void push_arg(CPU *w, uint32_t v)
{
    push32(w, v);
}

/* Run one contiguous chunk.  The worker never touches the caller's stack or
 * the caller's output words. */
static void run_chunk(RayCtx *ctx, const RayJob *job)
{
    CPU *w = &ctx->cpu;
    uint32_t count = ctx->count;

    ctx->hit = 0;
    ctx->dist_bits = 0;
    ctx->pos[0] = ctx->pos[1] = ctx->pos[2] = 0;
#if WC3_PAR_LAYOUT_DEBUG
    ctx->call_ns = 0;
#endif
    if (count == 0) return;

    /* A private copy is required: the hit path reads container+0x14c and the
     * count/array words are overridden per chunk.  Copy before the call and
     * never write through the original.  container_copy is a tunable, but
     * the parser never lets it drop below +0x14c. */
    memcpy(guest_host_ptr(ctx->container),
           guest_host_ptr(job->container), job->container_copy);
    wr32(ctx->container + 0x110u, count);
    wr32(ctx->container + 0x114u, job->array + ctx->start * 4u);

    memset(guest_host_ptr(ctx->out_pos), 0, 12);
    memset(guest_host_ptr(ctx->out_dist), 0, 4);

    /* A zeroed window makes a worker's stack independent of the previous job
     * as well as of the main thread.  The lifted chain only touches a small
     * part of this window, but the reserve keeps nested calls deterministic.
     * stack_zero is tunable for experiments; verify=1 is the safety net. */
    if (job->stack_zero)
        memset(guest_host_ptr(ctx->stack_top - job->stack_zero), 0,
               job->stack_zero);

    prepare_base(ctx, job->cpu, 1);
    w->ecx = ctx->container;
    push_arg(w, job->user_ctx);
    push_arg(w, ctx->out_dist);
    push_arg(w, ctx->out_pos);
    push_arg(w, job->in2);
    push_arg(w, job->in1);
    push_arg(w, RAY_SENTINEL);

#if WC3_PAR_LAYOUT_DEBUG
    uint64_t call_t0 = parallel_weighted_split() ? now_ns() : 0;
#endif
    WC3_DIRECT_CALL_CLEAN(job->fn, w);
#if WC3_PAR_LAYOUT_DEBUG
    if (call_t0) ctx->call_ns = now_ns() - call_t0;
#endif

    ctx->hit = (w->eax != 0) ? 1u : 0u;
    if (ctx->hit) {
        ctx->dist_bits = rd32(ctx->out_dist);
        ctx->pos[0] = rd32(ctx->out_pos + 0u);
        ctx->pos[1] = rd32(ctx->out_pos + 4u);
        ctx->pos[2] = rd32(ctx->out_pos + 8u);
    }
}

/* ---- vertex chunks -------------------------------------------------------
 *
 * The two lifted loops are called as tail jumps from their setup blocks, so
 * their frame is the caller's frame: [ebp-0x30..ebp+0x10] holds locals, the
 * saved edi/esi/ebx and the destination delta.  A chunk copies that window
 * verbatim to its private stack, runs the original loop with a short count
 * and a private 13-dword global block, then lets the original epilogue pop the
 * saved registers.  The caller executes the last chunk and merges the private
 * state into the real globals once all chunks are complete.
 */

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
static int vertex_span_ok(uint32_t ptr, uint32_t stride, uint32_t count,
                          uint32_t element_size)
{
    if (!ptr || !count) return 0;
    uint64_t last = (uint64_t)ptr + (uint64_t)(count - 1u) * stride;
    if (last + element_size > 0x100000000ull) return 0;
    if (!hle_android_guest_ok(ptr, element_size)) return 0;
    return hle_android_guest_ok((uint32_t)last, element_size);
}

static int vertex_frame_ok(const CPU *c)
{
    if (c->ebp < VERTEX_FRAME_BELOW) return 0;
    if (c->ebp > 0xFFFFFFFFu - VERTEX_FRAME_ABOVE) return 0;
    uint32_t lo = c->ebp - VERTEX_FRAME_BELOW;
    if (!hle_android_guest_ok(lo, VERTEX_FRAME_COPY)) return 0;
    if (c->esp < lo || c->esp > c->ebp + VERTEX_FRAME_ABOVE) return 0;
    return 1;
}
#endif

static uint32_t vertex_relocate_frame_ptr(uint32_t ptr, uint32_t lo,
                                          uint32_t dst_lo, uint32_t hi)
{
    if (ptr >= lo && ptr < hi)
        return dst_lo + (ptr - lo);
    return ptr;
}

static int prepare_vertex_ctx(RayCtx *ctx, const RayJob *job)
{
    const CPU *src = job->cpu;
    CPU *w = &ctx->cpu;
    uint32_t lo = src->ebp - VERTEX_FRAME_BELOW;
    uint32_t dst_lo = ctx->stack_top - VERTEX_FRAME_COPY;
    uint32_t hi = lo + VERTEX_FRAME_COPY;

    if (dst_lo < ctx->stack_base) return 0;
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    if (!hle_android_guest_ok(dst_lo, VERTEX_FRAME_COPY)) return 0;
#endif
    memcpy(guest_host_ptr(dst_lo), guest_host_ptr(lo),
           VERTEX_FRAME_COPY);

    *w = *src;
    w->ebp = dst_lo + VERTEX_FRAME_BELOW;
    w->esp = dst_lo + (src->esp - lo);
    /* Zero-stride optional outputs point at an in-frame dummy word.  The
     * copied pointer still names the caller's frame; retarget every in-frame
     * output pointer at the worker's private copy so workers never write the
     * shared dummy (one worker would otherwise corrupt the next worker's
     * EDX pointer before it enters the loop). */
    w->ebx = vertex_relocate_frame_ptr(w->ebx, lo, dst_lo, hi);
    w->esi = vertex_relocate_frame_ptr(w->esi, lo, dst_lo, hi);
    w->edi = vertex_relocate_frame_ptr(w->edi, lo, dst_lo, hi);
    w->edx = vertex_relocate_frame_ptr(w->edx, lo, dst_lo, hi);
    wr32(w->ebp - 8u,
         vertex_relocate_frame_ptr(rd32(w->ebp - 8u), lo, dst_lo, hi));
    w->eip = 0;
    w->disp_depth = 0;
    w->disp_pending_valid = 0;
    w->disp_pending_kind = WC3_DISP_PENDING_VA;
    w->disp_pending_target = 0;
    w->disp_draining = 0;
    w->fs_base = ctx->teb;
    w->fs = 0x53u;
    w->es = 0x2Bu;
    w->ds = 0x2Bu;
    w->ss = 0x2Bu;
    w->cs = 0x23u;
    w->gs = 0;
    w->parallel_vertex_delta = ctx->vertex_globals - WC3_VERTEX_GLOBAL_FIRST;
    wr32(ctx->teb + 0x00u, 0xFFFFFFFFu);
    return 1;
}

/* The private block has the same layout as the real one:
 *   0 count, 1 p0, 2 s0, 3 p1, 4 s1, 5 p2, 6 s2,
 *   7 pm, 8 sm, 9 p3, 10 p4, 11 s3, 12 s4. */
static void run_vertex_chunk(RayCtx *ctx, const RayJob *job)
{
    const uint32_t *vg = job->vertex_globals;
    uint32_t start = ctx->start;
    uint32_t count = ctx->count;
    uint32_t base = ctx->vertex_globals;
    CPU *w = &ctx->cpu;

    ctx->vertex_failed = 0;
#if WC3_PAR_LAYOUT_DEBUG
    ctx->call_ns = 0;
#endif
    if (!count) return;

    for (unsigned i = 0; i < WC3_VERTEX_GLOBAL_WORDS; i++)
        wr32(base + i * 4u, vg[i]);
    wr32(base + 0x00u, count);
    wr32(base + 0x04u, vg[1] + start * vg[2]);
    wr32(base + 0x0Cu, vg[3] + start * vg[4]);
    wr32(base + 0x14u, vg[5] + start * vg[6]);
    if (job->vertex_kind == WC3_VERTEX_TRANSFORM)
        wr32(base + 0x1Cu, vg[7] + start * vg[8]);
    wr32(base + 0x24u, vg[9] + start * vg[11]);
    wr32(base + 0x28u, vg[10] + start * vg[12]);

    if (!prepare_vertex_ctx(ctx, job)) {
        ctx->vertex_failed = 1;
        return;
    }

    if (start) {
        uint32_t adv_ebx = start * rd32(w->ebp - 0x1Cu);
        uint32_t adv_esi = start * rd32(w->ebp - 0x0Cu);
        uint32_t adv_edi = start * rd32(w->ebp - 0x14u);
        uint32_t adv_edx = start * rd32(w->ebp - 0x10u);
        w->ebx += adv_ebx;
        w->esi += adv_esi;
        w->edi += adv_edi;
        wr32(w->ebp - 8u, rd32(w->ebp - 8u) + adv_edx);
        /* L_6F1419D4 subtracts the current EBX from [ebp+8] on entry.  The
         * worker's EBX is already advanced, so put the same amount back. */
        if (job->vertex_kind == WC3_VERTEX_COPY)
            wr32(w->ebp + 8u, rd32(w->ebp + 8u) + adv_ebx);
    }

    /* L_6F1417F0 receives its matrix pointer in ECX from the setup block;
     * L_6F1419D4 loads the same field itself.  Both get the private copy. */
    w->ecx = rd32(base + 0x04u);

#if WC3_PAR_LAYOUT_DEBUG
    uint64_t call_t0 = parallel_weighted_split() ? now_ns() : 0;
#endif
    WC3_DIRECT_CALL_CLEAN(job->fn, w);
#if WC3_PAR_LAYOUT_DEBUG
    if (call_t0) ctx->call_ns = now_ns() - call_t0;
#endif
    ctx->vertex_xmm0 = w->xmm[0];
    ctx->vertex_xmm1 = w->xmm[1];
}

/* ---- triangle chunks -----------------------------------------------------
 *
 * L_6F125924 is the stride-3 fast path of the ray/triangle test.  It runs in
 * L_6F125810's frame and reads the ray through [ebp-8]/[ebp-4], the vertex
 * base through [ebp+0xC] and the index cursor through [ebp+0x18].  [ebp+0x14]
 * starts as the index count and is converted to a triangle count in place.
 * The loop writes only the best distance through ESI and the hit index through
 * [ebp+0x20], always with a strict "best > new" comparison.
 *
 * A chunk copies the caller's frame, points ESI and [ebp+0x20] at two private
 * words above the argument area, and sets [ebp+0x14] to count*3 and
 * [ebp+0x18] to indices + start*6.  The function converts the index count back
 * to `count` triangles and lets its own epilogue pop the copied frame.  The
 * caller merges the private best/index pairs in increasing chunk order, so an
 * equal distance keeps the lowest triangle index.
 */

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
static int triangle_frame_ok(const CPU *c)
{
    if (c->ebp < TRIANGLE_FRAME_BELOW) return 0;
    if (c->ebp > 0xFFFFFFFFu - TRIANGLE_FRAME_ABOVE) return 0;
    uint32_t lo = c->ebp - TRIANGLE_FRAME_BELOW;
    if (!hle_android_guest_ok(lo, TRIANGLE_FRAME_COPY)) return 0;
    if (c->esp < lo || c->esp > c->ebp + TRIANGLE_FRAME_ABOVE) return 0;
    return 1;
}

static int triangle_index_span_ok(uint32_t ptr, uint32_t tri_count)
{
    uint64_t bytes = (uint64_t)tri_count * TRIANGLE_INDEX_STRIDE;
    if (!ptr || !tri_count || bytes > 0xFFFFFFFFu) return 0;
    return hle_android_guest_ok(ptr, (uint32_t)bytes);
}

/* The loop reads exactly three vertices per triangle, but not necessarily
 * contiguous indices.  Check the full span between the smallest and largest
 * index so every vertex the chunk can touch lies in mapped guest memory. */
static int triangle_vertex_span_ok(uint32_t vertex, uint32_t indices,
                                   uint32_t tri_count)
{
    if (!vertex || !indices || !tri_count) return 0;
    uint32_t n = tri_count * 3u;
    uint32_t min_index = 0xFFFFFFFFu;
    uint32_t max_index = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = rd16(indices + i * 2u);
        if (idx < min_index) min_index = idx;
        if (idx > max_index) max_index = idx;
    }
    uint64_t lo = (uint64_t)vertex + (uint64_t)min_index * 12u;
    uint64_t hi = (uint64_t)vertex + (uint64_t)max_index * 12u + 12u;
    if (hi > 0x100000000ull || hi <= lo) return 0;
    return hle_android_guest_ok((uint32_t)lo, (uint32_t)(hi - lo));
}

/* Validation shared by the normal slow path and the debug A/B probe.  The
 * probe must not read a frame or index span that the real path would reject. */
static int triangle_args_ok(const CPU *c, uint32_t tri_count, uint32_t indices,
                            uint32_t vertex, uint32_t best_ptr,
                            uint32_t index_ptr)
{
    if (!best_ptr || !index_ptr) return 0;
    if (!hle_android_guest_ok(best_ptr, 4u) ||
        !hle_android_guest_ok(index_ptr, 4u))
        return 0;
    if (!triangle_frame_ok(c)) return 0;
    if (!triangle_index_span_ok(indices, tri_count)) return 0;
    if (!triangle_vertex_span_ok(vertex, indices, tri_count)) return 0;

    /* The workers write private words in their copied frames and the main
     * thread writes these two words only after the batch, so an output inside
     * the copied frame would be overwritten or alias caller state. */
    uint32_t frame_lo = c->ebp - TRIANGLE_FRAME_BELOW;
    uint32_t frame_hi = frame_lo + TRIANGLE_FRAME_COPY;
    if (best_ptr >= frame_lo && best_ptr + 4u <= frame_hi) return 0;
    if (index_ptr >= frame_lo && index_ptr + 4u <= frame_hi) return 0;
    return 1;
}
#endif

static int prepare_triangle_ctx(RayCtx *ctx, const RayJob *job,
                                int private_output)
{
    const CPU *src = job->cpu;
    CPU *w = &ctx->cpu;
    uint32_t lo;
    uint32_t dst_lo;

    if (src->ebp < TRIANGLE_FRAME_BELOW) return 0;
    if (src->ebp > 0xFFFFFFFFu - TRIANGLE_FRAME_ABOVE) return 0;
    lo = src->ebp - TRIANGLE_FRAME_BELOW;
    if (src->esp < lo || src->esp > src->ebp + TRIANGLE_FRAME_ABOVE)
        return 0;
    dst_lo = ctx->stack_top - TRIANGLE_FRAME_COPY;
    if (dst_lo < ctx->stack_base) return 0;
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (!hle_android_guest_ok(dst_lo, TRIANGLE_FRAME_COPY)) return 0;
#endif
    memcpy(guest_host_ptr(dst_lo), guest_host_ptr(lo),
           TRIANGLE_FRAME_COPY);

    *w = *src;
    w->ebp = dst_lo + TRIANGLE_FRAME_BELOW;
    w->esp = dst_lo + (src->esp - lo);
    w->eip = 0;
    w->disp_depth = 0;
    w->disp_pending_valid = 0;
    w->disp_pending_kind = WC3_DISP_PENDING_VA;
    w->disp_pending_target = 0;
    w->disp_draining = 0;
    w->fs_base = ctx->teb;
    w->fs = 0x53u;
    w->es = 0x2Bu;
    w->ds = 0x2Bu;
    w->ss = 0x2Bu;
    w->cs = 0x23u;
    w->gs = 0;
    w->parallel_vertex_delta = 0;
    w->parallel_triangle_bypass = 1;
    wr32(ctx->teb + 0x00u, 0xFFFFFFFFu);

    if (private_output) {
        ctx->triangle_best_addr = w->ebp + TRIANGLE_PRIVATE_BEST_OFF;
        ctx->triangle_index_addr = w->ebp + TRIANGLE_PRIVATE_IND_OFF;
        wr32(ctx->triangle_best_addr, job->triangle_orig_best);
        wr32(ctx->triangle_index_addr, 0);
        w->esi = ctx->triangle_best_addr;
        wr32(w->ebp + 0x20u, ctx->triangle_index_addr);
    } else {
        /* Sequential oracle: write the real output words so the caller can
         * compare its merged result against the definition of correct. */
        w->esi = job->triangle_best_ptr;
        wr32(w->ebp + 0x20u, job->triangle_index_ptr);
    }

    /* The function converts [ebp+0x14] from an index count to a triangle
     * count.  A chunk of `count` triangles therefore receives count*3. */
    wr32(w->ebp + 0x14u, ctx->count * 3u);
    wr32(w->ebp + 0x18u,
         job->triangle_indices + ctx->start * TRIANGLE_INDEX_STRIDE);
    return 1;
}

static void run_triangle_chunk(RayCtx *ctx, const RayJob *job)
{
    ctx->triangle_failed = 0;
    ctx->triangle_best = job->triangle_orig_best;
    ctx->triangle_index = 0;
#if WC3_PAR_LAYOUT_DEBUG
    ctx->call_ns = 0;
#endif
    if (!ctx->count) return;
    if (!prepare_triangle_ctx(ctx, job, 1)) {
        ctx->triangle_failed = 1;
        return;
    }
#if WC3_PAR_LAYOUT_DEBUG
    uint64_t call_t0 = parallel_weighted_split() ? now_ns() : 0;
#endif
    WC3_DIRECT_CALL_CLEAN(job->fn, &ctx->cpu);
#if WC3_PAR_LAYOUT_DEBUG
    if (call_t0) ctx->call_ns = now_ns() - call_t0;
#endif
    ctx->triangle_best = rd32(ctx->triangle_best_addr);
    ctx->triangle_index = rd32(ctx->triangle_index_addr);
}

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
static void run_phase_slice(RayCtx *ctx, const Wc3PhaseJob *pj, unsigned idx,
                            int main_chunk);
static void *phase_worker_main(void *arg);
static void wake_phase_workers(void);
static int phase_run_job(Wc3PhaseJob *pj);
#endif

/* The caller executes the last chunk in that chunk's private context.  That
 * context is kept outside the published active set, so it never runs a chunk
 * concurrently with the caller; the context's CPU, stack, TEB, private frame
 * and output words are therefore safe to borrow.  Keeping the caller on the
 * last chunk also leaves the final chunk state in the context the vertex and
 * triangle epilogues already use. */
static inline void job_chunk_range(RayCtx *ctx, const RayJob *job,
                                   unsigned idx)
{
    ctx->start = job->chunk_start[idx];
    ctx->count = job->chunk_len[idx];
}

/* The measured weighted split can zero a rejected chunk.  Worker index still
 * equals chunk index, so a zero chunk in the middle runs and returns at once;
 * a trailing run of zero chunks is outside the active prefix and must not be
 * woken or waited for.  Merge loops skip every zero-length chunk so a skipped
 * context cannot contribute a stale result. */
static unsigned job_active_chunks(const RayJob *job, unsigned chunks,
                                  int main_last)
{
    unsigned active = main_last ? chunks - 1u : chunks;
    while (active > 0u && job->chunk_len[active - 1u] == 0u)
        active--;
    return active;
}

static inline void run_job_chunk(RayCtx *ctx, const RayJob *job)
{
    if (job->kind == RAY_JOB_VERTEX)
        run_vertex_chunk(ctx, job);
    else if (job->kind == RAY_JOB_TRIANGLE)
        run_triangle_chunk(ctx, job);
    else
        run_chunk(ctx, job);
}

#if WC3_PAR_LAYOUT_DEBUG
/* Per-chunk clocks exist only for the measured weighted split and for the
 * PARALLEL worker-utilization counters.  A debug HLE/PERF build with the
 * product equal split reads no clock per chunk; PARALLEL reads two per worker
 * chunk.  Release does not compile this function at all. */
static inline void run_job_chunk_timed(RayCtx *ctx, const RayJob *job,
                                       int main_chunk)
{
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    uint64_t busy_t0 = now_ns();
#endif
    if (parallel_weighted_split()) {
        uint64_t t0 = now_ns();
        run_job_chunk(ctx, job);
        if (main_chunk)
            record_main_timing(ctx, t0);
        else
            record_chunk_timing(ctx, t0);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
        if (!main_chunk) par_note_busy(now_ns() - busy_t0);
#endif
        return;
    }
    run_job_chunk(ctx, job);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (!main_chunk) par_note_busy(now_ns() - busy_t0);
#endif
}
#define RUN_JOB_CHUNK(ctx, job, main_chunk) \
    run_job_chunk_timed((ctx), (job), (main_chunk))
#else
#define RUN_JOB_CHUNK(ctx, job, main_chunk) run_job_chunk((ctx), (job))
#endif

static unsigned triangle_chunk_limit(void)
{
    unsigned limit = par_gate_u(&g_triangle_chunks);
    if (limit == 0 || limit > g_workers) limit = g_workers;
    return limit;
}

/* Vertex work has its own split.  It is not derived from the raycast
 * `chunks` value: an old raycast experiment must not cap the vertex path.
 * The default is all pool workers, one per allowed CPU; a product core list
 * creates exactly one worker per selected core. */
static unsigned vertex_chunk_limit(void)
{
    unsigned limit = par_gate_u(&g_vertex_chunks);
    if (limit == 0 || limit > g_workers) limit = g_workers;
    return limit;
}

/* Apply the worker affinity only when it changes.  A product core list pins
 * worker i to the i-th selected CPU (one core per worker).  Without a list,
 * the diagnostic worker_cpu_mask still applies to every worker; mask 0 keeps
 * all allowed CPUs.  The common case is one relaxed load per job. */

#endif /* WC3_HLE_ANDROID_PARALLEL_RAYCAST_CONTEXT_H */

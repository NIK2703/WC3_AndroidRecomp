/*
 * parallel_raycast.c - deterministic chunked L_6F749F90 dispatcher.
 *
 * The object-render loop in L_6F78D9B0 calls L_6F749F90 once per ray.  That
 * function owns two pieces of mutable state: its own guest stack frame and
 * the five output words passed by the caller.  Everything else in the
 * candidate loop - the container, the candidate objects, the candidate
 * arrays and the ray context - is only read.
 *
 * The wrapper therefore keeps the original lifted function as the single
 * source of truth and runs it on private CPU contexts over disjoint contiguous
 * ranges of top-level candidates.  Each range gets its own container copy
 * (the object loop itself is untouched), its own guest stack and TEB, and its
 * own output words.  The caller executes the last range in that range's private
 * context and the pool workers execute the preceding ranges.  The caller
 * remains inside this wrapper for the whole batch, so the shared reads cannot
 * race with a game-state writer.
 *
 * Merge rules are the original ones: ranges are visited in increasing order,
 * a hit is taken when it is the first hit, and a later distance only replaces
 * it when it is strictly smaller.  That keeps the first candidate winning a
 * distance tie.
 *
 * Workers that ran the preceding job park on one shared futex, so a batch with
 * the same or fewer chunks needs one wakeup instead of one sem_post per
 * worker.  A growing batch sem_posts only the newly active workers.  Workers
 * outside the active set never read the stack RayJob.  The context used by the
 * caller for its last chunk is always outside that active set.
 *
 * In a debug HLE/PERF build the layout and split can be measured without
 * changing the product: `WC3_MAIN_LAST=0` restores the all-worker layout,
 * `WC3_RAY_SPLIT_CEIL`, `WC3_VERTEX_SPLIT_CEIL` and
 * `WC3_TRIANGLE_SPLIT_CEIL` enable ceil split per path,
 * `WC3_WEIGHTED_SPLIT=1` uses measured per-core chunk timing for contiguous
 * weighted ranges, `WC3_REJECT_SLOW=1` drops a core measured over four times
 * slower than the best, and `WC3_MAIN_SPIN_ADAPTIVE=1` adjusts the caller's
 * completion-spin budget.  `WC3_WORKER_ORDER_REVERSE=1` reverses the product
 * fastest-to-slowest list to reproduce the old slowest-first active prefix.
 * A rejected trailing chunk leaves the active set, so
 * it is not woken or waited for; merge skips every zero-length chunk.
 * `WC3_PERF_NOTES=0` removes the per-call PERF counters from an A/B run.
 * Release always runs the main-last layout, equal floor split and fixed spin
 * budget; the last caller-only context does not create a worker thread.
 *
 * The dispatcher has an optional diagnostic text file:
 *
 *   <WC3_DATA_DIR>/raycast.cfg        (Android: app-private files directory)
 *   ./raycast.cfg                     (when WC3_DATA_DIR is unset)
 *
 * The file is opt-in: set WC3_RAY_TUNE=1 to load it.  Without that variable
 * the built-in automatic layout is used.  This matters because an old
 * diagnostic file must not silently pin `chunks` or `worker_cpu_mask` after
 * the code switches back to one worker per allowed CPU.  The product core
 * table is a separate input: WC3_PARALLEL_WORKER_CPUS sets both the pool size
 * and a one-core affinity per worker.
 *
 * Format: one or more `key=value` pairs separated by whitespace.  `#` starts
 * a comment.  Values can be changed by editing the file through `run-as` or
 * by pushing a new file; the next reload applies them without restarting the
 * process.  The file is checked every RAY_TUNE_CHECK_MASK+1 raycast calls.
 *
 * Keys:
 *   enabled=0|1             soft disable; keeps the pool alive
 *   threshold=auto|N        minimum top-level candidates for the pool;
 *                           `auto` is max(2*min_chunk, chunks*2)
 *   chunks=auto|N           chunk count for a batch (1..pool size); the
 *                           caller runs the last chunk, so the pool wakes
 *                           chunks-1 workers.  `auto` uses min(pool size,
 *                           candidate count)
 *   min_chunk=N             minimum candidate count per split chunk
 *   stack_zero=N            bytes of worker stack cleared per chunk
 *                           (default 256; 4096 remains the diagnostic ceiling)
 *   container_copy=N        bytes copied from the caller's container
 *                           (default 336, the analyzed +0x14C maximum)
 *   verify=0|1              run the sequential reference and compare bits
 *   stats=0|1               print counters periodically
 *   timing=0|1              measure parallel and fallback wall time
 *   spin_us=N               workers busy-wait this long for the next job
 *   main_spin_us=N          caller polls this long for worker completion
 *                           before falling back to short sleeps
 *   worker_cpu_mask=0xNN    optional CPU affinity for pool workers; 0 = all
 *   stats_every=N           raycast calls between stats lines
 *
 * The environment variables keep their old meaning.  They seed the initial
 * values; a key present in the config file overrides that value.  The hard
 * kill switch WC3_PARALLEL_RAYCAST=0 is still read only at pool startup.
 *
 * This file is compiled into wc3_hle_android.  It deliberately contains no
 * symbol reference to L_6F749F90: the generated call site passes the lifted
 * function pointer in, so the runtime library never has to know which
 * translation unit the lift tool put the function in.
 */
#include "parallel_raycast.h"
#include "parallel_vertex.h"
#include "parallel_triangle.h"
#include "parallel_phase.h"

#include "hle_android.h"
#include "guest_memory.h"
#include "wc3_debug.h"
#include "guest_host.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "parallel_raycast_tuning.h"
#include "parallel_raycast_metrics.h"
#include "parallel_raycast_context.h"
#include "parallel_raycast_workers.h"
static int run_vertex_batch(CPU *c, wc3_lifted_fn fn, unsigned kind,
                            uint32_t total, unsigned chunks,
                            const uint32_t *vg)
{
    if (chunks < 2u || chunks > g_workers) return 0;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return 0;
    /* A phase apply runs the deferred L_6F376730 postfix on the guest
     * thread.  That postfix can call a sequential raycast; it must not
     * publish a per-call job while the window is still being applied. */
    if (t_phase_apply_active) return 0;
#endif
    if (pthread_mutex_trylock(&g_submit_lock) != 0) return 0;
    if (t_ray_active || c->parallel_vertex_bypass) {
        pthread_mutex_unlock(&g_submit_lock);
        return 0;
    }
    t_ray_active = 1;

    RayJob job;
    job.kind = RAY_JOB_VERTEX;
    job.vertex_kind = kind;
    job.fn = fn;
    job.cpu = c;
    parallel_apply_split(&job, total, chunks);
    memcpy(job.vertex_globals, vg, sizeof job.vertex_globals);

    unsigned active = job_active_chunks(&job, chunks,
                                        parallel_main_last());
    uint64_t seq = publish_job((uintptr_t)&job, active);
    /* In the product layout the caller runs the last chunk in
     * g_worker[chunks-1] and that worker stays outside the active set.  The
     * debug A/B mode can restore the old all-worker layout for measurement. */
    wake_workers(active);

    if (parallel_main_last()) {
        RayCtx *main_ctx = &g_worker[chunks - 1u];
        job_chunk_range(main_ctx, &job, chunks - 1u);
        RUN_JOB_CHUNK(main_ctx, &job, 1);
    }

    note_main_wait(active, wait_for_workers(active, seq,
                                            tune_uint(&g_tune.main_spin_us)));
    atomic_store_explicit(&g_job_addr, 0, memory_order_release);

    int failed = 0;
    for (unsigned i = 0; i < chunks; i++) {
        if (!job.chunk_len[i]) continue;
        if (g_worker[i].vertex_failed) {
            failed = 1;
            break;
        }
    }

    if (failed) {
        /* A chunk context could not copy its private frame after all.  The
         * real globals and the caller's frame are still untouched; run the
         * original function once on the caller.  The entry guard is told to
         * stay out of this recovery call. */
        uint32_t saved_bypass = c->parallel_vertex_bypass;
        c->parallel_vertex_bypass = 1;
        WC3_DIRECT_CALL_CLEAN(fn, c);
        c->parallel_vertex_bypass = saved_bypass;
        t_ray_active = 0;
        pthread_mutex_unlock(&g_submit_lock);
        return 1;
    }

    /* The original loops advance p0..p4 (and pm on the transform path) once
     * per vertex.  Apply the same 32-bit additions to the real block. */
    uint32_t p0 = vg[1] + total * vg[2];
    wr32(GVA(0x6FD5393Cu), p0);
    wr32(GVA(0x6FD53944u), vg[3] + total * vg[4]);
    wr32(GVA(0x6FD5394Cu), vg[5] + total * vg[6]);
    if (kind == WC3_VERTEX_TRANSFORM)
        wr32(GVA(0x6FD53954u), vg[7] + total * vg[8]);
    wr32(GVA(0x6FD5395Cu), vg[9] + total * vg[11]);
    wr32(GVA(0x6FD53960u), vg[10] + total * vg[12]);

    /* The last chunk ran in this context: the caller in the product layout,
     * or worker chunks-1 in the debug all-worker A/B layout. */
    RayCtx *last = &g_worker[chunks - 1u];
    c->xmm[0] = last->vertex_xmm0;
    c->xmm[1] = last->vertex_xmm1;

    /* Observable exit state differs slightly between the two bodies:
     *
     *   copy       eax = advanced p0, ecx = count, [ebp-8] unchanged,
     *              [ebp+8] = original delta - original EBX;
     *   transform  eax = count, ecx = advanced p0, [ebp-8] = EDX.
     *
     * Both leave [ebp-0x18] = count, EDX = advanced optional pointer and
     * flags from the final count comparison. */
    uint32_t edx_final = rd32(c->ebp - 8u) +
                         total * rd32(c->ebp - 0x10u);
    wr32(c->ebp - 0x18u, total);
    if (kind == WC3_VERTEX_TRANSFORM) {
        wr32(c->ebp - 8u, edx_final);
        c->eax = total;
        c->ecx = p0;
    } else {
        /* The copy body performs this subtraction itself after the guard.
         * Its loop starts from edx=[ebp-8], but never stores the advanced EDX
         * back into the local. */
        wr32(c->ebp + 8u, sub32(rd32(c->ebp + 8u), c->ebx, 4));
        c->eax = p0;
        c->ecx = total;
    }
    c->edx = edx_final;

    c->edi = (uint32_t)pop32(c);
    c->esi = (uint32_t)pop32(c);
    c->ebx = (uint32_t)pop32(c);
    c->esp = c->ebp;
    c->ebp = (uint32_t)pop32(c);
    c->esp += 8;

    flags_sub(c, total, total, 4);

    t_ray_active = 0;
    pthread_mutex_unlock(&g_submit_lock);
    return 1;
}

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
typedef struct VertexRange {
    uint64_t lo;
    uint64_t hi;
    uint32_t stride;
    uint32_t size;
    int used;
} VertexRange;

/* Two interleaved streams can share a bounding box while writing disjoint
 * fields of the same vertex record.  Compare the repeated intervals when the
 * strides match; keep the conservative bounding check otherwise. */
static int circle_overlap(uint32_t a_off, uint32_t a_size,
                          uint32_t b_off, uint32_t b_size,
                          uint32_t stride)
{
    for (int k = -1; k <= 1; k++) {
        int64_t bs = (int64_t)b_off + (int64_t)k * stride;
        int64_t be = bs + b_size;
        if ((int64_t)a_off < be && bs < (int64_t)a_off + a_size)
            return 1;
    }
    return 0;
}

static int ranges_overlap(const VertexRange *a, const VertexRange *b)
{
    if (!a->used || !b->used) return 0;
    if (a->stride && a->stride == b->stride &&
        a->size <= a->stride && b->size <= b->stride) {
        uint32_t a_off = (uint32_t)(a->lo % a->stride);
        uint32_t b_off = (uint32_t)(b->lo % b->stride);
        return circle_overlap(a_off, a->size, b_off, b->size, a->stride);
    }
    return a->lo < b->hi && b->lo < a->hi;
}
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
typedef struct VertexFrameSkip {
    uint32_t off;
    uint32_t size;
} VertexFrameSkip;

typedef struct VertexOracle {
    VertexRange out[4];
    uint32_t count;
    uint8_t *snapshot[4];
    /* Zero-stride optional outputs use an in-frame dummy.  Workers write a
     * private copy, so the caller's dummy differs from the sequential run and
     * is not part of the observable frame. */
    VertexFrameSkip frame_skip[4];
    unsigned frame_skip_count;
} VertexOracle;

static void vertex_oracle_init(VertexOracle *o, const VertexRange *out,
                               uint32_t count, const VertexFrameSkip *skip,
                               unsigned skip_count)
{
    memcpy(o->out, out, sizeof o->out);
    o->count = count;
    memset(o->snapshot, 0, sizeof o->snapshot);
    o->frame_skip_count = skip_count < 4u ? skip_count : 4u;
    memcpy(o->frame_skip, skip, o->frame_skip_count * sizeof *skip);
}

static void vertex_oracle_free(VertexOracle *o)
{
    for (unsigned i = 0; i < 4u; i++) {
        free(o->snapshot[i]);
        o->snapshot[i] = NULL;
    }
}

/* Copy the bytes the loop is allowed to write, in increasing vertex order.
 * The gaps between strided records are not part of the contract.  An exact
 * snapshot avoids relying on a hash collision not to hide a divergence. */
static int vertex_oracle_snapshot(VertexOracle *o)
{
    for (unsigned i = 0; i < 4u; i++) {
        if (!o->out[i].used) continue;
        size_t bytes = (size_t)o->count * o->out[i].size;
        if (!bytes) continue;
        uint8_t *buf = malloc(bytes);
        if (!buf) {
            vertex_oracle_free(o);
            return 0;
        }
        o->snapshot[i] = buf;
        uint32_t p = (uint32_t)o->out[i].lo;
        for (uint32_t j = 0; j < o->count; j++) {
            memcpy(buf + (size_t)j * o->out[i].size,
                   guest_host_ptr(p), o->out[i].size);
            p += o->out[i].stride;
        }
    }
    return 1;
}

static int vertex_oracle_compare(VertexOracle *o)
{
    int ok = 1;
    for (unsigned i = 0; i < 4u; i++) {
        if (!o->out[i].used || !o->snapshot[i]) continue;
        uint32_t p = (uint32_t)o->out[i].lo;
        for (uint32_t j = 0; j < o->count; j++) {
            if (memcmp(o->snapshot[i] + (size_t)j * o->out[i].size,
                       guest_host_ptr(p), o->out[i].size) != 0) {
                ok = 0;
                break;
            }
            p += o->out[i].stride;
        }
    }
    vertex_oracle_free(o);
    return ok;
}

static int vertex_compare_cpu(const CPU *want, const CPU *got)
{
    if (want->eax != got->eax || want->ecx != got->ecx ||
        want->edx != got->edx || want->ebx != got->ebx ||
        want->esp != got->esp || want->ebp != got->ebp ||
        want->esi != got->esi || want->edi != got->edi ||
        want->eip != got->eip ||
        want->cf != got->cf || want->zf != got->zf ||
        want->sf != got->sf || want->of != got->of ||
        want->pf != got->pf || want->af != got->af)
        return 0;
    return memcmp(&want->xmm[0], &got->xmm[0], sizeof(XMM)) == 0 &&
           memcmp(&want->xmm[1], &got->xmm[1], sizeof(XMM)) == 0;
}

static int vertex_frame_equal(const uint8_t *par, const uint8_t *seq,
                              const VertexOracle *o)
{
    for (uint32_t i = 0; i < VERTEX_FRAME_COPY; i++) {
        int skipped = 0;
        for (unsigned j = 0; j < o->frame_skip_count; j++) {
            if (i >= o->frame_skip[j].off &&
                i < o->frame_skip[j].off + o->frame_skip[j].size) {
                skipped = 1;
                break;
            }
        }
        if (!skipped && par[i] != seq[i]) return 0;
    }
    return 1;
}

/* Re-run the full original loop on the caller after a pooled batch and compare
 * every observable result.  The sequential run becomes the final state; a
 * mismatch disables the vertex path instead of leaving a divergent frame. */
static int vertex_verify_after(CPU *c, wc3_lifted_fn fn, unsigned kind,
                               uint32_t count, const uint32_t *vg,
                               const CPU *before, const uint8_t *frame_before,
                               VertexOracle *oracle)
{
    uint32_t par_globals[WC3_VERTEX_GLOBAL_WORDS];
    CPU par_cpu = *c;
    for (unsigned i = 0; i < WC3_VERTEX_GLOBAL_WORDS; i++)
        par_globals[i] = rd32(GVA(WC3_VERTEX_GLOBAL_FIRST + i * 4u));

    uint8_t par_frame[VERTEX_FRAME_COPY];
    memcpy(par_frame,
           guest_host_ptr(before->ebp - VERTEX_FRAME_BELOW),
           sizeof par_frame);
    if (!vertex_oracle_snapshot(oracle)) {
        static unsigned alloc_reports;
        if (alloc_reports < 4u) {
            alloc_reports++;
            fprintf(stderr,
                    "[vertex] VERIFY skipped: cannot snapshot %u output(s)\n",
                    count);
        }
        return 1;
    }

#if WC3_DEBUG && WC3_DEBUG_PERF
    unsigned vk = kind & 1u;
    g_vertex_verify_calls[vk]++;
    if (g_vertex_verify_calls[vk] == 1u ||
        (g_vertex_verify_calls[vk] % 8192u) == 0u) {
        fprintf(stderr,
                "[vertex] verify kind=%s calls=%llu failures=%llu\n",
                kind == WC3_VERTEX_TRANSFORM ? "transform" : "copy",
                g_vertex_verify_calls[vk], g_vertex_verify_failures[vk]);
    }
#endif

    /* The successful parallel merge has already rewritten the caller frame
     * to its post-loop state.  Restore the pre-batch frame so the sequential
     * oracle starts from the same inputs as the workers. */
    memcpy(guest_host_ptr(before->ebp - VERTEX_FRAME_BELOW),
           frame_before, VERTEX_FRAME_COPY);
    *c = *before;
    for (unsigned i = 0; i < WC3_VERTEX_GLOBAL_WORDS; i++)
        wr32(GVA(WC3_VERTEX_GLOBAL_FIRST + i * 4u), vg[i]);
    c->parallel_vertex_bypass = 1;
    WC3_DIRECT_CALL_CLEAN(fn, c);
    c->parallel_vertex_bypass = before->parallel_vertex_bypass;

    int out_ok = vertex_oracle_compare(oracle);
    int frame_ok = vertex_frame_equal(
        par_frame,
        guest_host_ptr(before->ebp - VERTEX_FRAME_BELOW),
        oracle);
    int cpu_ok = vertex_compare_cpu(&par_cpu, c);
    int globals_ok = 1;
    for (unsigned i = 0; i < WC3_VERTEX_GLOBAL_WORDS; i++) {
        if (par_globals[i] !=
            rd32(GVA(WC3_VERTEX_GLOBAL_FIRST + i * 4u))) {
            globals_ok = 0;
            break;
        }
    }
    int ok = out_ok && frame_ok && cpu_ok && globals_ok;

    if (!ok) {
        static unsigned reports;
#if WC3_DEBUG && WC3_DEBUG_PERF
        g_vertex_verify_failures[vk]++;
#endif
        if (reports < 8u) {
            reports++;
            fprintf(stderr,
                    "[vertex] VERIFY MISMATCH kind=%s count=%u out=%d frame=%d "
                    "cpu=%d globals=%d\n",
                    kind == WC3_VERTEX_TRANSFORM ? "transform" : "copy",
                    count, out_ok, frame_ok, cpu_ok, globals_ok);
        }
        g_vertex_enabled = 0;
    }
    return ok;
}
#endif

static __attribute__((noinline)) int vertex_try_slow(CPU *c,
                                                     wc3_lifted_fn fn,
                                                     unsigned kind,
                                                     uint32_t count);

int wc3_parallel_vertex_try_impl(CPU *c, wc3_lifted_fn fn, unsigned kind)
{
    /* Hot early-out.  The inline wrapper has already rejected NULL and a
     * worker's private frame.  Keep this function small: the validation and
     * dispatch body lives in vertex_try_slow so a small batch does not pay a
     * large stack frame, register save or TLS lookup. */
    if (c->parallel_vertex_bypass) WC3_VERTEX_GUARD_FAIL(VG_BYPASS);
    if (!g_vertex_enabled) WC3_VERTEX_GUARD_FAIL(VG_DISABLED);
    if (kind > WC3_VERTEX_TRANSFORM) WC3_VERTEX_GUARD_FAIL(VG_BAD_KIND);
    if (g_pool_init_active) WC3_VERTEX_GUARD_FAIL(VG_INIT_ACTIVE);

    uint32_t count = rd32(GVA(WC3_VERTEX_GLOBAL_FIRST));
    if (count < par_gate_u(&g_vertex_threshold))
        WC3_VERTEX_GUARD_FAIL(VG_LOW);
    if (count > VERTEX_MAX_COUNT) WC3_VERTEX_GUARD_FAIL(VG_HIGH);
    return vertex_try_slow(c, fn, kind, count);
}

static __attribute__((noinline)) int vertex_try_slow(CPU *c,
                                                     wc3_lifted_fn fn,
                                                     unsigned kind,
                                                     uint32_t count)
{
#if WC3_DEBUG && WC3_DEBUG_PERF
    {
        static unsigned seen;
        unsigned bit = 1u << (kind & 1u);
        if (!(seen & bit)) {
            seen |= bit;
            fprintf(stderr, "[vertex] first slow kind=%s count=%u\n",
                    kind == WC3_VERTEX_TRANSFORM ? "transform" : "copy",
                    count);
        }
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    VertexOracle oracle;
    CPU oracle_before;
    uint8_t oracle_frame[VERTEX_FRAME_COPY];
    int oracle_ready = 0;
#endif

    /* ready() applies the environment kill switches and sets the final
     * thresholds.  Recheck the values it may have changed before validating. */
    if (!ready()) WC3_VERTEX_GUARD_FAIL(VG_READY);
    if (!g_vertex_enabled) WC3_VERTEX_GUARD_FAIL(VG_SLOW_DISABLED);
    if (count < par_gate_u(&g_vertex_threshold))
        WC3_VERTEX_GUARD_FAIL(VG_LOW);
    if (count > VERTEX_MAX_COUNT) WC3_VERTEX_GUARD_FAIL(VG_HIGH);

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    if (!vertex_frame_ok(c)) WC3_VERTEX_GUARD_FAIL(VG_FRAME);

    /* The setup block leaves the object pointer in [ebp-4] and the loop kind
     * in [ctx+0x224].  Check it so a future call-site change fails closed. */
    uint32_t obj = rd32(c->ebp - 4u);
    if (!obj || !wc3_guest_ok_fast(obj, 0x228u))
        WC3_VERTEX_GUARD_FAIL(VG_OBJ);
    uint32_t mode = rd32(obj + 0x224u);
    if ((kind == WC3_VERTEX_COPY && mode != 0u) ||
        (kind == WC3_VERTEX_TRANSFORM && mode != 1u))
        WC3_VERTEX_GUARD_FAIL(VG_MODE);
    if (kind == WC3_VERTEX_TRANSFORM && rd32(c->ebp - 0x18u) != 0u)
        WC3_VERTEX_GUARD_FAIL(VG_SLOT);
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 64u) {
            fprintf(stderr,
                    "[vertex] try kind=%u count=%u threshold=%u ebp=%08X esp=%08X\n",
                    kind, count, par_gate_u(&g_vertex_threshold),
                    c->ebp, c->esp);
            trace++;
        }
    }
#endif

    uint32_t vg[WC3_VERTEX_GLOBAL_WORDS];
    for (unsigned i = 0; i < WC3_VERTEX_GLOBAL_WORDS; i++)
        vg[i] = rd32(GVA(WC3_VERTEX_GLOBAL_FIRST + i * 4u));

#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 64u) {
            fprintf(stderr,
                    "[vertex] regs kind=%u count=%u ebx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X\n",
                    kind, count, c->ebx, c->esi, c->edi, c->ebp, c->esp);
            fprintf(stderr,
                    "[vertex] vg p0=%08X s0=%u p1=%08X s1=%u p2=%08X s2=%u p3=%08X s3=%u p4=%08X s4=%u pm=%08X sm=%u\n",
                    vg[1], vg[2], vg[3], vg[4], vg[5], vg[6],
                    vg[9], vg[11], vg[10], vg[12], vg[7], vg[8]);
            fprintf(stderr,
                    "[vertex] out ptr=[%08X,%08X,%08X,%08X] stride=[%u,%u,%u,%u]\n",
                    c->ebx, c->esi, c->edi, rd32(c->ebp - 8u),
                    rd32(c->ebp - 0x1Cu), rd32(c->ebp - 0x0Cu),
                    rd32(c->ebp - 0x14u), rd32(c->ebp - 0x10u));
            trace++;
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    /* Source streams: p0 and p1 are 12-byte vectors, p2 is 4 bytes, p3/p4
     * are 8 bytes.  Transform also reads one byte from the matrix-index array
     * pm per vertex. */
    VertexRange src[5];
    memset(src, 0, sizeof src);
    src[0].lo = vg[1];
    src[0].hi = (uint64_t)vg[1] +
                (uint64_t)(count - 1u) * vg[2] + 12u;
    src[0].stride = vg[2];
    src[0].size = 12u;
    src[0].used = 1;
    uint32_t src_ptr[4] = { vg[3], vg[5], vg[9], vg[10] };
    uint32_t src_stride[4] = { vg[4], vg[6], vg[11], vg[12] };
    static const uint32_t src_size[4] = { 12u, 4u, 8u, 8u };
    for (unsigned i = 0; i < 4; i++) {
        uint32_t size = src_size[i];
        if (!vertex_span_ok(src_ptr[i], src_stride[i], count, size))
            WC3_VERTEX_GUARD_FAIL((unsigned)VG_SRC1 + i);
        src[i + 1].lo = src_ptr[i];
        src[i + 1].hi = (uint64_t)src_ptr[i] +
                        (uint64_t)(count - 1u) * src_stride[i] + size;
        src[i + 1].stride = src_stride[i];
        src[i + 1].size = size;
        src[i + 1].used = 1;
    }
    if (!vertex_span_ok(vg[1], vg[2], count, 12u))
        WC3_VERTEX_GUARD_FAIL(VG_SRC0);
    if (kind == WC3_VERTEX_TRANSFORM) {
        if (!vertex_span_ok(vg[7], vg[8], count, 1u))
            WC3_VERTEX_GUARD_FAIL(VG_PM);
        src[4].lo = vg[7];
        src[4].hi = (uint64_t)vg[7] +
                    (uint64_t)(count - 1u) * vg[8] + 1u;
        src[4].stride = vg[8];
        src[4].size = 1u;
        src[4].used = 1;
    }

    uint32_t out_ptr[4] = {
        c->ebx, c->esi, c->edi, rd32(c->ebp - 8u)
    };
    uint32_t out_stride[4] = {
        rd32(c->ebp - 0x1Cu), rd32(c->ebp - 0x0Cu),
        rd32(c->ebp - 0x14u), rd32(c->ebp - 0x10u)
    };
    /* Position (EBX) writes p0 (12 bytes) then p1 (12 bytes) at +0xC.  ESI
     * and EDI write 8 bytes each (p3/p4), and the optional EDX stream writes
     * p2 (4 bytes).  Keeping p1 inside out[0] makes the oracle and the alias
     * check see every byte the loop actually writes. */
    uint32_t out_size[4] = { 24u, 8u, 8u, 4u };
    uint32_t frame_lo = c->ebp - VERTEX_FRAME_BELOW;
    uint32_t frame_hi = frame_lo + VERTEX_FRAME_COPY;
    VertexRange out[4];
    VertexFrameSkip skip[4];
    unsigned skip_count = 0;
    memset(out, 0, sizeof out);
    for (unsigned i = 0; i < 4; i++) {
        if (out_stride[i] == 0u) {
            /* The setup block uses an in-frame dummy word for an optional
             * attribute.  Every worker has its own copied dummy, so a
             * zero-stride stream is safe when it stays inside the frame. */
            uint64_t dummy_lo = out_ptr[i];
            uint64_t dummy_hi = dummy_lo + out_size[i];
            if (dummy_lo < frame_lo || dummy_hi > (uint64_t)frame_hi)
                WC3_VERTEX_GUARD_FAIL(VG_DUMMY_FRAME);
            if (skip_count >= 4u) WC3_VERTEX_GUARD_FAIL(VG_DUMMY_ALIAS);
            /* The setup block can point the optional EDX output at [ebp-8]
             * itself.  That is a self-pointer dummy: prepare_vertex_ctx
             * retargets it at the worker's private frame, and
             * run_vertex_batch takes the caller's EDX exit value from the
             * pre-dispatch [ebp-8].  The dummy word is skipped in the frame
             * comparison.  Allow exactly that word; every other overlap with
             * merge state still rejects the batch. */
            int self_dummy = dummy_lo == (uint64_t)c->ebp - 8u &&
                             out_size[i] == 4u;
            if (dummy_lo < (uint64_t)c->ebp - 0x18u + 4u &&
                (uint64_t)c->ebp - 0x18u < dummy_hi)
                WC3_VERTEX_GUARD_FAIL(VG_DUMMY_ALIAS);
            if (!self_dummy &&
                dummy_lo < (uint64_t)c->ebp - 8u + 4u &&
                (uint64_t)c->ebp - 8u < dummy_hi)
                WC3_VERTEX_GUARD_FAIL(VG_DUMMY_ALIAS);
            if (dummy_lo < (uint64_t)c->ebp + 8u + 4u &&
                (uint64_t)c->ebp + 8u < dummy_hi)
                WC3_VERTEX_GUARD_FAIL(VG_DUMMY_ALIAS);
            for (unsigned j = 0; j < 5u; j++) {
                if (src[j].used && dummy_lo < src[j].hi &&
                    src[j].lo < dummy_hi)
                    WC3_VERTEX_GUARD_FAIL(VG_DUMMY_ALIAS);
            }
            skip[skip_count].off = (uint32_t)(dummy_lo - frame_lo);
            skip[skip_count].size = out_size[i];
            skip_count++;
            continue;
        }
        if (!vertex_span_ok(out_ptr[i], out_stride[i], count, out_size[i]))
            WC3_VERTEX_GUARD_FAIL(VG_OUT_SPAN);
        out[i].lo = out_ptr[i];
        out[i].hi = (uint64_t)out_ptr[i] +
                    (uint64_t)(count - 1u) * out_stride[i] + out_size[i];
        out[i].stride = out_stride[i];
        out[i].size = out_size[i];
        out[i].used = 1;
        if ((uint64_t)frame_lo < out[i].hi &&
            out[i].lo < (uint64_t)frame_hi)
            WC3_VERTEX_GUARD_FAIL(VG_OUT_FRAME);
    }
    for (unsigned i = 0; i < 4; i++) {
        if (!out[i].used) continue;
        for (unsigned j = i + 1u; j < 4; j++) {
            if (ranges_overlap(&out[i], &out[j]))
                WC3_VERTEX_GUARD_FAIL(VG_OVERLAP);
        }
        for (unsigned j = 0; j < 5; j++) {
            if (ranges_overlap(&out[i], &src[j]))
                WC3_VERTEX_GUARD_FAIL(VG_OVERLAP);
        }
    }

    vertex_oracle_init(&oracle, out, count, skip, skip_count);
    oracle_ready = 1;
#endif

    unsigned chunks = vertex_chunk_limit();
    if (!chunks) WC3_VERTEX_GUARD_FAIL(VG_CHUNKS);
    if (chunks > count) chunks = count;
    if (par_gate_u(&g_vertex_min_chunk)) {
        unsigned by_count = chunk_count_by_min(count,
                                              par_gate_u(&g_vertex_min_chunk),
                                               parallel_vertex_split_ceil());
        if (chunks > by_count) chunks = by_count;
    }
    if (chunks < 2u) WC3_VERTEX_GUARD_FAIL(VG_CHUNKS_ONE);
    WC3_VERTEX_GUARD_NOTE(VG_RUN);

#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 16u) {
            fprintf(stderr, "[vertex] batch kind=%u count=%u chunks=%u\n",
                    kind, count, chunks);
            trace++;
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    int oracle_run = oracle_ready && g_vertex_verify;
    if (oracle_run) {
        oracle_before = *c;
        memcpy(oracle_frame,
               guest_host_ptr(c->ebp - VERTEX_FRAME_BELOW),
               sizeof oracle_frame);
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    uint64_t perf_t0 = tune_int(&g_tune.timing) ? now_ns() : 0;
#endif
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    uint64_t par_t0 = now_ns();
#endif
    int pooled = run_vertex_batch(c, fn, kind, count, chunks, vg);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (pooled) par_note_par(count, now_ns() - par_t0, chunks);
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    perf_note_kind(KIND_PERF_VERTEX, count, chunks, pooled,
                   perf_t0 ? now_ns() - perf_t0 : 0);
    if (pooled) {
        static unsigned seen;
        unsigned bit = 1u << (kind & 1u);
        if (!(seen & bit)) {
            seen |= bit;
            fprintf(stderr, "[vertex] first pooled kind=%s count=%u "
                    "chunks=%u\n",
                    kind == WC3_VERTEX_TRANSFORM ? "transform" : "copy",
                    count, chunks);
        }
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
    if (pooled && oracle_run && pthread_mutex_trylock(&g_submit_lock) == 0) {
        /* Keep the pool idle while the oracle replays the sequential loop on
         * the caller.  A concurrent wrapper that loses this trylock remains
         * sequential, and t_ray_active blocks nested pool use here. */
        int saved_active = t_ray_active;
        t_ray_active = 1;
        (void)vertex_verify_after(c, fn, kind, count, vg, &oracle_before,
                                  oracle_frame, &oracle);
        t_ray_active = saved_active;
        pthread_mutex_unlock(&g_submit_lock);
    }
#endif
    return pooled;
}

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
typedef struct TriangleState {
    uint32_t best;
    uint32_t index;
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    XMM xmm[8];
    uint32_t cf, zf, sf, of, pf, af;
} TriangleState;

static void triangle_capture_cpu(const CPU *c, TriangleState *s)
{
    s->eax = c->eax;
    s->ecx = c->ecx;
    s->edx = c->edx;
    memcpy(s->xmm, c->xmm, sizeof s->xmm);
    s->cf = c->cf;
    s->zf = c->zf;
    s->sf = c->sf;
    s->of = c->of;
    s->pf = c->pf;
    s->af = c->af;
}

static void log_triangle_mismatch(const char *where, uint32_t total,
                                  unsigned chunks, const TriangleState *want,
                                  const TriangleState *got)
{
    static unsigned reports;
    if (reports >= 8u) return;
    reports++;

    fprintf(stderr,
            "[triangle] VERIFY MISMATCH %s total=%u chunks=%u "
            "best want=%08X got=%08X index want=%u got=%u "
            "eax want=%08X got=%08X ecx want=%08X got=%08X "
            "edx want=%08X got=%08X flags want=%u%u%u%u%u%u "
            "got=%u%u%u%u%u%u\n",
            where, total, chunks, want->best, got->best,
            want->index, got->index, want->eax, got->eax,
            want->ecx, got->ecx, want->edx, got->edx,
            want->cf, want->zf, want->sf, want->of, want->pf, want->af,
            got->cf, got->zf, got->sf, got->of, got->pf, got->af);

    for (unsigned i = 0; i < 8u; i++) {
        if (want->xmm[i].u64[0] == got->xmm[i].u64[0] &&
            want->xmm[i].u64[1] == got->xmm[i].u64[1])
            continue;
        fprintf(stderr,
                "[triangle]   xmm%u want=%016llX%016llX got=%016llX%016llX\n",
                i,
                (unsigned long long)want->xmm[i].u64[1],
                (unsigned long long)want->xmm[i].u64[0],
                (unsigned long long)got->xmm[i].u64[1],
                (unsigned long long)got->xmm[i].u64[0]);
    }
}
#endif

/* Dispatch a triangle batch.  All ranges were validated by the caller.  The
 * caller's frame, best word and index word are untouched until the merge
 * succeeds; a chunk failure or a validation mismatch simply returns 0 so the
 * generated function runs the original loop on the caller.  On 1 the frame has
 * already been advanced exactly like the sequential epilogue.  `allow_verify`
 * lets the debug A/B probe skip the shared g_verify_ctx oracle without
 * changing the process-wide WC3_TRIANGLE_VERIFY setting. */
static int run_triangle_batch(CPU *c, wc3_lifted_fn fn, uint32_t total,
                              unsigned chunks, uint32_t indices,
                              uint32_t best_ptr, uint32_t index_ptr,
                              uint32_t orig_best WC3_TRIANGLE_VERIFY_PARAM)
{
    if (chunks < 2u || chunks > g_workers) return 0;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return 0;
    if (t_phase_apply_active) return 0;
#endif
    if (pthread_mutex_trylock(&g_submit_lock) != 0) return 0;
    if (t_ray_active || c->parallel_vertex_bypass) {
        pthread_mutex_unlock(&g_submit_lock);
        return 0;
    }
    t_ray_active = 1;

    RayJob job;
    job.kind = RAY_JOB_TRIANGLE;
    job.fn = fn;
    job.cpu = c;
    parallel_apply_split(&job, total, chunks);
    job.triangle_indices = indices;
    job.triangle_best_ptr = best_ptr;
    job.triangle_index_ptr = index_ptr;
    job.triangle_orig_best = orig_best;

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    /* The oracle writes the real best/index words, so snapshot them first.
     * The caller's frame is not touched: prepare_triangle_ctx copies it.
     * Range checks in triangle_try_slow are always on in a validation build;
     * only this full sequential replay is opt-in. */
    TriangleState expect;
    int verify = allow_verify && g_triangle_verify;
    memset(&expect, 0, sizeof expect);
    if (verify) {
        RayCtx *v = &g_verify_ctx;
        v->start = 0;
        v->count = total;
        if (!prepare_triangle_ctx(v, &job, 0)) {
            t_ray_active = 0;
            pthread_mutex_unlock(&g_submit_lock);
            return 0;
        }
        WC3_DIRECT_CALL_CLEAN(fn, &v->cpu);
        expect.best = rd32(best_ptr);
        expect.index = rd32(index_ptr);
        triangle_capture_cpu(&v->cpu, &expect);
        wr32(best_ptr, orig_best);
        wr32(index_ptr, 0);
    }
#endif

    unsigned active = job_active_chunks(&job, chunks,
                                        parallel_main_last());
    uint64_t seq = publish_job((uintptr_t)&job, active);
    wake_workers(active);

    if (parallel_main_last()) {
        RayCtx *main_ctx = &g_worker[chunks - 1u];
        job_chunk_range(main_ctx, &job, chunks - 1u);
        RUN_JOB_CHUNK(main_ctx, &job, 1);
    }

    note_main_wait(active, wait_for_workers(active, seq,
                                            tune_uint(&g_tune.main_spin_us)));
    atomic_store_explicit(&g_job_addr, 0, memory_order_release);

    for (unsigned i = 0; i < chunks; i++) {
        if (!job.chunk_len[i]) continue;
        if (g_worker[i].triangle_failed) {
            /* Every chunk context wrote only its private frame words, and the
             * oracle restored the real outputs.  The caller can run the
             * original loop from the guard with no repair. */
            t_ray_active = 0;
            pthread_mutex_unlock(&g_submit_lock);
            return 0;
        }
    }

    /* Chunks are contiguous and merged in increasing order.  The guest update
     * is `if (best > distance)`, so a strict float compare keeps the lowest
     * triangle index on a tie and leaves NaN untouched exactly like the
     * generated `comiss`/`jbe` sequence. */
    uint32_t merged_best = orig_best;
    uint32_t merged_index = 0;
    for (unsigned i = 0; i < chunks; i++) {
        if (!job.chunk_len[i]) continue;
        uint32_t chunk_best = g_worker[i].triangle_best;
        if (bits_float(chunk_best) < bits_float(merged_best)) {
            merged_best = chunk_best;
            merged_index = job.chunk_start[i] + g_worker[i].triangle_index;
        }
    }

    /* The last chunk ran in this context: the caller in the product layout,
     * or worker chunks-1 in the debug all-worker A/B layout. */
    RayCtx *last = &g_worker[chunks - 1u];

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    /* Compare everything the chunks produce before the epilogue pops the
     * caller's frame.  XMM0 in a chunk context is its own chunk's best, so
     * only XMM1..7 and ECX/EDX are comparable here. */
    if (verify) {
        int ok = merged_best == expect.best && merged_index == expect.index &&
                 last->cpu.ecx == expect.ecx &&
                 last->cpu.edx == expect.edx;
        for (unsigned i = 1; ok && i < 8u; i++) {
            if (memcmp(&last->cpu.xmm[i], &expect.xmm[i], sizeof(XMM)) != 0)
                ok = 0;
        }
        if (!ok) {
            TriangleState got;
            memset(&got, 0, sizeof got);
            got.best = merged_best;
            got.index = merged_index;
            got.eax = 0;
            got.ecx = last->cpu.ecx;
            got.edx = last->cpu.edx;
            memcpy(got.xmm, last->cpu.xmm, sizeof got.xmm);
            log_triangle_mismatch("chunks", total, chunks, &expect, &got);
#if WC3_DEBUG && WC3_DEBUG_PERF
            g_triangle_verify_failures++;
#endif
            g_triangle_enabled = 0;
            t_ray_active = 0;
            pthread_mutex_unlock(&g_submit_lock);
            return 0;
        }
    }
#endif

    /* Publish the merged words, then reproduce the original epilogue on the
     * caller.  [ebp+0x14] = 0 makes the loop skip and enter L_6F125999
     * directly: load the best distance, compare it with +inf, pop the saved
     * registers and return through `ret 0x1c`. */
    wr32(best_ptr, merged_best);
    wr32(index_ptr, merged_index);
    wr32(c->ebp + 0x14u, 0);
    uint32_t saved_bypass = c->parallel_triangle_bypass;
    c->parallel_triangle_bypass = 1;
    WC3_DIRECT_CALL_CLEAN(fn, c);
    c->parallel_triangle_bypass = saved_bypass;

    /* The epilogue reads XMM0 from the merged best but leaves XMM1..7, ECX and
     * EDX from before the call.  The sequential loop leaves the last chunk's
     * final iteration there, so copy it from the caller's last-chunk context. */
    for (unsigned i = 1; i < 8u; i++) c->xmm[i] = last->cpu.xmm[i];
    c->ecx = last->cpu.ecx;
    c->edx = last->cpu.edx;

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (verify) {
        TriangleState got;
        memset(&got, 0, sizeof got);
        got.best = rd32(best_ptr);
        got.index = rd32(index_ptr);
        triangle_capture_cpu(c, &got);
        if (got.best != expect.best || got.index != expect.index ||
            got.eax != expect.eax || got.ecx != expect.ecx ||
            got.edx != expect.edx ||
            memcmp(got.xmm, expect.xmm, sizeof got.xmm) != 0 ||
            got.cf != expect.cf || got.zf != expect.zf ||
            got.sf != expect.sf || got.of != expect.of ||
            got.pf != expect.pf || got.af != expect.af) {
            log_triangle_mismatch("epilogue", total, chunks, &expect, &got);
#if WC3_DEBUG && WC3_DEBUG_PERF
            g_triangle_verify_failures++;
#endif
            /* The frame is gone, so repair the words the epilogue owns.  The
             * merged best/index and the copied chunk state are already the
             * sequential values; only the flag test could differ. */
            c->eax = expect.eax;
            c->xmm[0] = expect.xmm[0];
            c->cf = expect.cf;
            c->zf = expect.zf;
            c->sf = expect.sf;
            c->of = expect.of;
            c->pf = expect.pf;
            c->af = expect.af;
            g_triangle_enabled = 0;
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (verify) {
        g_triangle_verify_calls++;
        if (g_triangle_verify_calls == 1u ||
            (g_triangle_verify_calls % 4096u) == 0u) {
            fprintf(stderr,
                    "[triangle] verify calls=%llu failures=%llu "
                    "total=%u chunks=%u\n",
                    g_triangle_verify_calls, g_triangle_verify_failures,
                    total, chunks);
        }
    }
#endif

    t_ray_active = 0;
    pthread_mutex_unlock(&g_submit_lock);
    return 1;
}

static __attribute__((noinline)) int triangle_try_slow(CPU *c,
                                                       wc3_lifted_fn fn,
                                                       uint32_t raw_count,
                                                       uint32_t tri_count);

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
/* A 32-triangle call from a raycast worker cannot use the pool: the outer job
 * already owns it, and the pool is not re-entrant.  Still sample the sequential
 * cost once, on a private frame, and say why the parallel half is unavailable.
 * This is the case the loaded map actually hits, so silence here would make the
 * main-thread A/B look armed but never produce a line. */
static __attribute__((noinline)) void triangle_ab_nested_probe(
    CPU *c, wc3_lifted_fn fn, uint32_t raw_count, uint32_t tri_count)
{
    if (!g_triangle_ab_enabled || !g_triangle_ab_ctx_ready) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_triangle_ab_nested_state, &expected, 1,
            memory_order_acq_rel, memory_order_relaxed))
        return;
    int busy = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_triangle_ab_ctx_busy, &busy, 1,
            memory_order_acq_rel, memory_order_relaxed)) {
        atomic_store_explicit(&g_triangle_ab_nested_state, 0,
                              memory_order_release);
        return;
    }

    const char *reason = triangle_ab_cpu_is_worker(c) ? "worker" :
                         t_ray_active ? "nested" :
                         atomic_load_explicit(&g_job_addr,
                                              memory_order_acquire) ?
                             "pool-active" : "unknown";
    unsigned pool_busy = atomic_load_explicit(&g_job_addr,
                                              memory_order_acquire) != 0;

    uint32_t indices = rd32(c->ebp + 0x18u);
    uint32_t vertex = rd32(c->ebp + 0x0Cu);
    uint32_t best_ptr = c->esi;
    uint32_t index_ptr = rd32(c->ebp + 0x20u);
    if (!triangle_args_ok(c, tri_count, indices, vertex, best_ptr, index_ptr))
        goto abort;

    unsigned chunks = tri_count / TRIANGLE_AB_MIN_CHUNK;
    if (chunks > g_workers) chunks = g_workers;
    if (par_gate_u(&g_triangle_chunks) &&
        chunks > par_gate_u(&g_triangle_chunks))
        chunks = par_gate_u(&g_triangle_chunks);
    if (chunks < 2u) goto abort;

    RayJob job;
    memset(&job, 0, sizeof job);
    job.kind = RAY_JOB_TRIANGLE;
    job.fn = fn;
    job.cpu = c;
    job_set_chunk_split(&job, tri_count, chunks);
    job.triangle_indices = indices;
    job.triangle_best_ptr = best_ptr;
    job.triangle_index_ptr = index_ptr;
    job.triangle_orig_best = rd32(best_ptr);

    RayCtx *v = &g_triangle_ab_ctx;
    v->start = 0;
    v->count = tri_count;
    if (!prepare_triangle_ctx(v, &job, 1)) goto abort;

    int saved_active = t_ray_active;
    t_ray_active = 1;
    uint64_t t0 = now_ns();
    WC3_DIRECT_CALL_CLEAN(fn, &v->cpu);
    uint64_t t1 = now_ns();
    t_ray_active = saved_active;
    uint64_t seq_ns = t1 >= t0 ? t1 - t0 : 0;
    uint32_t seq_best = rd32(v->triangle_best_addr);
    uint32_t seq_index = rd32(v->triangle_index_addr);

    fprintf(stderr,
            "[triangle] ab nested raw=%u tris=%u chunks=%u minc=%u "
            "samples=1 seq_ns=%llu par=unavailable reason=%s pool_busy=%u "
            "best=%08X idx=%u\n",
            raw_count, tri_count, chunks, TRIANGLE_AB_MIN_CHUNK,
            (unsigned long long)seq_ns, reason, pool_busy,
            seq_best, seq_index);
    atomic_store_explicit(&g_triangle_ab_nested_state, 2,
                          memory_order_release);
    atomic_store_explicit(&g_triangle_ab_ctx_busy, 0, memory_order_release);
    return;

abort:
    atomic_store_explicit(&g_triangle_ab_nested_state, 0,
                          memory_order_release);
    atomic_store_explicit(&g_triangle_ab_ctx_busy, 0, memory_order_release);
}

/* Measure the small batch before the normal threshold returns.  Both trials
 * use g_triangle_ab_ctx: the sequential one runs the generated function on a
 * private frame, the parallel one hands the same private frame to
 * run_triangle_batch.  Private best/index words at +0x28/+0x2C keep the real
 * caller's output untouched, so the normal sequential path can still run after
 * this probe.  The first valid sample stays one-shot for the process. */
static __attribute__((noinline)) void triangle_ab_probe(CPU *c,
                                                        wc3_lifted_fn fn,
                                                        uint32_t raw_count,
                                                        uint32_t tri_count)
{
    if (!g_triangle_ab_enabled || !g_triangle_ab_ctx_ready) return;
    if (atomic_load_explicit(&g_triangle_ab_state, memory_order_relaxed) == 2 &&
        atomic_load_explicit(&g_triangle_ab_nested_state,
                             memory_order_relaxed) == 2)
        return;
    /* A raycast/vertex worker also reaches the triangle wrapper.  Its call is
     * inside an active outer job, so the pool cannot be re-entered; log the
     * nested sequential cost instead of waiting for a main-thread call that
     * may never happen.  The pool-active check comes first because it is the
     * common worker case and avoids scanning the worker CPU table on every
     * small batch after the one-shot nested sample is done. */
    int nested = t_ray_active ||
                 atomic_load_explicit(&g_job_addr, memory_order_acquire) != 0;
    if (!nested) nested = triangle_ab_cpu_is_worker(c);
    if (nested) {
        if (atomic_load_explicit(&g_triangle_ab_nested_state,
                                 memory_order_relaxed) == 2)
            return;
        triangle_ab_nested_probe(c, fn, raw_count, tri_count);
        return;
    }
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_triangle_ab_state, &expected, 1,
            memory_order_acq_rel, memory_order_relaxed))
        return;
    int busy = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_triangle_ab_ctx_busy, &busy, 1,
            memory_order_acq_rel, memory_order_relaxed)) {
        atomic_store_explicit(&g_triangle_ab_state, 0, memory_order_release);
        return;
    }
    uint32_t indices = rd32(c->ebp + 0x18u);
    uint32_t vertex = rd32(c->ebp + 0x0Cu);
    uint32_t best_ptr = c->esi;
    uint32_t index_ptr = rd32(c->ebp + 0x20u);
    if (!triangle_args_ok(c, tri_count, indices, vertex, best_ptr, index_ptr))
        goto abort;

    unsigned chunks = tri_count / TRIANGLE_AB_MIN_CHUNK;
    if (chunks > g_workers) chunks = g_workers;
    if (par_gate_u(&g_triangle_chunks) &&
        chunks > par_gate_u(&g_triangle_chunks))
        chunks = par_gate_u(&g_triangle_chunks);
    if (chunks < 2u) goto abort;

    uint32_t orig_best = rd32(best_ptr);
    RayJob job;
    memset(&job, 0, sizeof job);
    job.kind = RAY_JOB_TRIANGLE;
    job.fn = fn;
    job.cpu = c;
    job_set_chunk_split(&job, tri_count, chunks);
    job.triangle_indices = indices;
    job.triangle_best_ptr = best_ptr;
    job.triangle_index_ptr = index_ptr;
    job.triangle_orig_best = orig_best;

    RayCtx *v = &g_triangle_ab_ctx;
    uint64_t seq_min = ~(uint64_t)0;
    uint64_t par_min = ~(uint64_t)0;
    uint64_t seq_sum = 0;
    uint64_t par_sum = 0;
    uint32_t seq_best = 0, seq_index = 0;
    uint32_t par_best = 0, par_index = 0;
    int equal = 1;

    for (unsigned sample = 0; sample < TRIANGLE_AB_SAMPLES; sample++) {
        v->start = 0;
        v->count = tri_count;
        if (!prepare_triangle_ctx(v, &job, 1)) goto abort;

        int saved_active = t_ray_active;
        t_ray_active = 1;
        uint64_t seq_t0 = now_ns();
        WC3_DIRECT_CALL_CLEAN(fn, &v->cpu);
        uint64_t seq_t1 = now_ns();
        t_ray_active = saved_active;
        uint64_t seq_dt = seq_t1 >= seq_t0 ? seq_t1 - seq_t0 : 0;
        seq_best = rd32(v->triangle_best_addr);
        seq_index = rd32(v->triangle_index_addr);

        v->start = 0;
        v->count = tri_count;
        if (!prepare_triangle_ctx(v, &job, 1)) goto abort;
        uint32_t best_addr = v->triangle_best_addr;
        uint32_t index_addr = v->triangle_index_addr;

        uint64_t par_t0 = now_ns();
        int pooled = run_triangle_batch(&v->cpu, fn, tri_count, chunks,
                                        indices, best_addr, index_addr,
                                        orig_best WC3_TRIANGLE_VERIFY_ARG(0));
        uint64_t par_t1 = now_ns();
        if (!pooled) goto abort;
        uint64_t par_dt = par_t1 >= par_t0 ? par_t1 - par_t0 : 0;

        par_best = rd32(best_addr);
        par_index = rd32(index_addr);
        if (seq_best != par_best || seq_index != par_index) equal = 0;
        if (seq_dt < seq_min) seq_min = seq_dt;
        if (par_dt < par_min) par_min = par_dt;
        seq_sum += seq_dt;
        par_sum += par_dt;
    }

    {
        unsigned long long seq_avg = seq_sum / TRIANGLE_AB_SAMPLES;
        unsigned long long par_avg = par_sum / TRIANGLE_AB_SAMPLES;
        unsigned long long speedup =
            par_avg ? (seq_avg * 100ull) / par_avg : 0;
        long long gain = (long long)seq_avg - (long long)par_avg;
        fprintf(stderr,
                "[triangle] ab raw=%u tris=%u chunks=%u minc=%u samples=%u "
                "seq_min_ns=%llu seq_avg_ns=%llu par_min_ns=%llu "
                "par_avg_ns=%llu gain_avg_ns=%lld speedup_x100=%llu "
                "equal=%d seq_best=%08X seq_idx=%u par_best=%08X par_idx=%u\n",
                raw_count, tri_count, chunks, TRIANGLE_AB_MIN_CHUNK,
                TRIANGLE_AB_SAMPLES,
                (unsigned long long)seq_min, seq_avg,
                (unsigned long long)par_min, par_avg, gain, speedup,
                equal, seq_best, seq_index, par_best, par_index);
    }
    atomic_store_explicit(&g_triangle_ab_state, 2, memory_order_release);
    atomic_store_explicit(&g_triangle_ab_ctx_busy, 0, memory_order_release);
    return;

abort:
    atomic_store_explicit(&g_triangle_ab_state, 0, memory_order_release);
    atomic_store_explicit(&g_triangle_ab_ctx_busy, 0, memory_order_release);
}
#endif

/* Cold half of the triangle wrapper: run pthread_once and retry.  Keeping it
 * out of line leaves the initialized hot path free of a stack frame. */
static __attribute__((noinline)) int triangle_init_cold(CPU *c,
                                                        wc3_lifted_fn fn)
{
    if (!ready()) return 0;
    return wc3_parallel_triangle_try_impl(c, fn);
}

int wc3_parallel_triangle_try_impl(CPU *c, wc3_lifted_fn fn)
{
    /* Hot early-out.  Keep the validation and dispatch body in a separate
     * noinline function so a small triangle batch pays only this check. */
    if (c->parallel_vertex_bypass) return 0;
    if (g_pool_init_active) return 0;
    if (!atomic_load_explicit(&g_init_ok, memory_order_acquire))
        return triangle_init_cold(c, fn);
    if (!g_parallel_ok || !g_triangle_enabled) return 0;

    uint32_t raw_count = rd32(c->ebp + 0x14u);
#if WC3_DEBUG && WC3_DEBUG_PERF
    {
        static unsigned trace;
        if (trace < 4u) {
            uint32_t trace_tri =
                raw_count ? (raw_count - 1u) / 3u + 1u : 0u;
            const char *ctx =
                triangle_ab_cpu_is_worker(c) ? "worker" : "main";
            /* `pool` is the process-wide job address; `active` is the local
             * submission guard.  A worker inside an outer job therefore logs
             * ctx=worker pool=1 active=0. */
            fprintf(stderr,
                    "[triangle] dispatch raw=%u tris=%u threshold=%u minc=%u "
                    "ctx=%s pool=%u active=%u\n",
                    raw_count, trace_tri, par_gate_u(&g_triangle_threshold),
                    par_gate_u(&g_triangle_min_chunk), ctx,
                    (unsigned)(atomic_load_explicit(&g_job_addr,
                                                    memory_order_acquire) != 0),
                    (unsigned)(t_ray_active != 0));
            trace++;
        }
    }
#endif
    if (!raw_count || raw_count > TRIANGLE_MAX_COUNT * 3u) return 0;

    /* L_6F125924 converts an index count to a triangle count with
     * ceil((count-1)/3).  Use the same formula so a chunk boundary always
     * lands on a triangle the original loop would have visited. */
    uint32_t tri_count = (raw_count - 1u) / 3u + 1u;
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    /* The production gate keeps this batch sequential.  Sample it once in a
     * debug build so the log can say whether a 16-triangle split would win;
     * the probe itself never changes the path or the caller's outputs. */
    if (tri_count >= 32u && tri_count < par_gate_u(&g_triangle_threshold))
        triangle_ab_probe(c, fn, raw_count, tri_count);
#endif
    if (tri_count < par_gate_u(&g_triangle_threshold) ||
        tri_count > TRIANGLE_MAX_COUNT)
        return 0;
    return triangle_try_slow(c, fn, raw_count, tri_count);
}

static __attribute__((noinline)) int triangle_try_slow(CPU *c,
                                                       wc3_lifted_fn fn,
                                                       uint32_t raw_count,
                                                       uint32_t tri_count)
{
    uint32_t indices = rd32(c->ebp + 0x18u);
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    uint32_t vertex = rd32(c->ebp + 0x0Cu);
#endif
    uint32_t best_ptr = c->esi;
    uint32_t index_ptr = rd32(c->ebp + 0x20u);
    if (!best_ptr || !index_ptr) return 0;

#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
    if (!triangle_args_ok(c, tri_count, indices, vertex, best_ptr, index_ptr))
        return 0;
#endif

    unsigned chunks = triangle_chunk_limit();
    if (!chunks) return 0;
    if (chunks > tri_count) chunks = tri_count;
    if (par_gate_u(&g_triangle_min_chunk)) {
        unsigned by_count = chunk_count_by_min(tri_count,
                                              par_gate_u(&g_triangle_min_chunk),
                                              parallel_triangle_split_ceil());
        if (chunks > by_count) chunks = by_count;
    }
    if (chunks < 2u) return 0;

#if WC3_DEBUG && WC3_DEBUG_PERF
    {
        static unsigned trace;
        if (trace < 4u) {
            fprintf(stderr,
                    "[triangle] run raw=%u tris=%u chunks=%u threshold=%u "
                    "minc=%u\n",
                    raw_count, tri_count, chunks,
                    par_gate_u(&g_triangle_threshold),
                    par_gate_u(&g_triangle_min_chunk));
            trace++;
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 16u) {
            fprintf(stderr,
                    "[triangle] batch indices=%u tris=%u chunks=%u "
                    "threshold=%u best=%08X\n",
                    raw_count, tri_count, chunks,
                    par_gate_u(&g_triangle_threshold),
                    rd32(best_ptr));
            trace++;
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF
    uint64_t perf_t0 = tune_int(&g_tune.timing) ? now_ns() : 0;
#endif
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    uint64_t par_t0 = now_ns();
#endif
    int pooled = run_triangle_batch(c, fn, tri_count, chunks, indices,
                                    best_ptr, index_ptr,
                                    rd32(best_ptr) WC3_TRIANGLE_VERIFY_ARG(1));
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (pooled) par_note_par(tri_count, now_ns() - par_t0, chunks);
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    uint64_t perf_dt = perf_t0 ? now_ns() - perf_t0 : 0;
    perf_note_kind(KIND_PERF_TRIANGLE, tri_count, chunks, pooled, perf_dt);
    if (pooled && perf_t0) {
        static unsigned seen;
        if (!seen) {
            seen = 1;
            fprintf(stderr,
                    "[triangle] first pooled tris=%u chunks=%u wall_us=%llu\n",
                    tri_count, chunks,
                    (unsigned long long)(perf_dt / 1000u));
        }
    }
#endif
    return pooled;
}

/* Dispatch one job and merge the results.  Returns 0 only when the pool could
 * not be used.  On success the merged output is in `merged`. */
/* Small raycast batches lose more in wakeups and frame copies than they gain
 * from splitting.  The as-built floor is eight candidates per chunk
 * (RAY_MIN_CHUNK), with the auto threshold at
 * max(2*min_chunk, 2*workers) = 16 for eight workers; the split is also
 * capped by the batch size. */
static unsigned raycast_chunk_count(uint32_t total)
{
    unsigned limit = tune_uint(&g_tune.chunk_limit);
    if (limit == 0 || limit > g_workers) limit = g_workers;
    if (limit > total) limit = total;
    unsigned min_chunk = tune_uint(&g_tune.min_chunk);
    if (min_chunk) {
        unsigned by_count = chunk_count_by_min(total, min_chunk,
                                               parallel_ray_split_ceil());
        if (limit > by_count) limit = by_count;
    }
    return limit;
}

static int run_batch(CPU *c, wc3_lifted_fn fn, uint32_t container,
                     uint32_t total, unsigned limit, uint32_t array,
                     uint32_t in1, uint32_t in2, uint32_t out_pos,
                     uint32_t out_dist, uint32_t user_ctx, RayCtx *merged)
{
    if (limit < 2u || limit > g_workers) return 0;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    if (atomic_load_explicit(&g_phase_busy, memory_order_acquire)) return 0;
    if (t_phase_apply_active) return 0;
#endif
    if (pthread_mutex_trylock(&g_submit_lock) != 0) return 0;
    if (t_ray_active) {
        pthread_mutex_unlock(&g_submit_lock);
        return 0;
    }
    t_ray_active = 1;

#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 16u) {
            fprintf(stderr,
                    "[raycast] batch total=%u chunks=%u main=%d ceil=%d\n",
                    total, limit, parallel_main_last(),
                    parallel_ray_split_ceil());
            trace++;
        }
    }
#endif

    RayJob job;
    job.kind = RAY_JOB_RAYCAST;
    job.fn = fn;
    job.cpu = c;
    job.container = container;
    job.array = array;
    job.in1 = in1;
    job.in2 = in2;
    job.user_ctx = user_ctx;
    parallel_apply_split(&job, total, limit);
    job.stack_zero = tune_uint(&g_tune.stack_zero);
    job.container_copy = tune_uint(&g_tune.container_copy);

    unsigned active = job_active_chunks(&job, limit,
                                        parallel_main_last());
    uint64_t seq = publish_job((uintptr_t)&job, active);
    /* Product layout: the caller runs the last chunk in g_worker[limit-1],
     * which stays outside the active set.  Debug A/B can use all workers. */
    wake_workers(active);

    if (parallel_main_last()) {
        RayCtx *main_ctx = &g_worker[limit - 1u];
        job_chunk_range(main_ctx, &job, limit - 1u);
        RUN_JOB_CHUNK(main_ctx, &job, 1);
    }

    note_main_wait(active, wait_for_workers(active, seq,
                                            tune_uint(&g_tune.main_spin_us)));
    atomic_store_explicit(&g_job_addr, 0, memory_order_release);

#if WC3_DEBUG && WC3_DEBUG_PERF
    g_last_chunks = limit;
    g_last_total = total;
#endif
    merge_results(merged, &job, limit);

#if WC3_PAR_LAYOUT_DEBUG
    if (tune_int(&g_tune.verify)) {
        RayCtx seq;
        run_verify(c, fn, container, in1, in2, out_pos, out_dist, user_ctx,
                   &seq);
        g_verify_calls++;
        if (g_verify_calls == 1u || (g_verify_calls % 65536u) == 0u) {
            fprintf(stderr,
                    "[raycast] verify calls=%llu failures=%llu total=%u "
                    "chunks=%u\n",
                    g_verify_calls, g_verify_failures, total, limit);
        }
        if (seq.hit != merged->hit || seq.dist_bits != merged->dist_bits ||
            (seq.hit &&
             (seq.pos[0] != merged->pos[0] ||
              seq.pos[1] != merged->pos[1] ||
              seq.pos[2] != merged->pos[2]))) {
            g_verify_failures++;
            log_mismatch(c, container, total, merged, &seq);
            /* The sequential result is the definition of correct.  Stop using
             * the pool for the rest of the process rather than risk another
             * divergence. */
            g_parallel_ok = 0;
            *merged = seq;
        }
    }
#endif

    t_ray_active = 0;
    pthread_mutex_unlock(&g_submit_lock);
    return 1;
}

/* Keep the fallback out of line.  In a release build this function is tiny
 * enough that the compiler otherwise inlines the whole register-save/call
 * sequence into wc3_parallel_raycast, giving the hot wrapper a stack frame and
 * three callee-saved spills on every small raycast.  A tail call keeps the
 * wrapper frameless; the direct call pays its own prologue only when it runs. */
static __attribute__((noinline)) void call_direct(CPU *c, wc3_lifted_fn fn)
{
#if WC3_DEBUG && WC3_DEBUG_PERF
    if (tune_int(&g_tune.timing)) {
        uint64_t t0 = now_ns();
        WC3_DIRECT_CALL_CLEAN(fn, c);
        g_fallback_ns += now_ns() - t0;
    } else
#endif
    {
        WC3_DIRECT_CALL_CLEAN(fn, c);
    }
#if WC3_DEBUG && WC3_DEBUG_PERF
    g_fallback_calls++;
    maybe_print_stats();
#endif
}

static __attribute__((noinline)) void raycast_try_slow(CPU *c,
                                                       wc3_lifted_fn fn,
                                                       uint32_t container,
                                                       uint32_t total)
{
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    uint64_t par_t0 = now_ns();
#endif
    unsigned ray_chunks = raycast_chunk_count(total);
    if (ray_chunks < 2u) {
        call_direct(c, fn);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
        par_note_seq(total, now_ns() - par_t0);
#endif
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_PERF
    uint64_t t0 = tune_int(&g_tune.timing) ? now_ns() : 0;
#endif

    /* The call site pushes the five arguments before L_6F78E790 and leaves
     * them in place for this call; [esp] is the artificial return address. */
    uint32_t sp = c->esp;
    uint32_t in1 = rd32(sp + 4u);
    uint32_t in2 = rd32(sp + 8u);
    uint32_t out_pos = rd32(sp + 12u);
    uint32_t out_dist = rd32(sp + 16u);
    uint32_t user_ctx = rd32(sp + 20u);
    uint32_t array = rd32(container + 0x114u);
    uint64_t array_bytes = (uint64_t)total * 4u;
#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned trace;
        if (trace < 64u) {
            fprintf(stderr,
                    "[raycast] try total=%u chunks=%u array=%08X container=%08X\n",
                    total, ray_chunks, array, container);
            trace++;
        }
    }
#endif
    if (array == 0 || array_bytes > 0xFFFFFFFFu ||
        !wc3_guest_ok_fast(container, RAY_CONTAINER_COPY) ||
        !wc3_guest_ok_fast(array, (uint32_t)array_bytes)) {
        call_direct(c, fn);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
        par_note_seq(total, now_ns() - par_t0);
#endif
        return;
    }

    RayCtx merged;
    if (!run_batch(c, fn, container, total, ray_chunks, array, in1, in2,
                   out_pos, out_dist, user_ctx, &merged)) {
        call_direct(c, fn);
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
        par_note_seq(total, now_ns() - par_t0);
#endif
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    par_note_par_ray(total, now_ns() - par_t0, ray_chunks);
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    if (t0) g_parallel_ns += now_ns() - t0;
    g_parallel_calls++;
#endif

    /* A no-hit call must not write either output buffer.  The sequential
     * function leaves the caller's 0x7F800000 / zero initialization intact;
     * only a hit writes a distance and a position. */
    if (merged.hit) {
        if (out_dist) wr32(out_dist, merged.dist_bits);
        if (out_pos) {
            wr32(out_pos + 0u, merged.pos[0]);
            wr32(out_pos + 4u, merged.pos[1]);
            wr32(out_pos + 8u, merged.pos[2]);
        }
    }

    c->eax = merged.hit ? 1u : 0u;
    /* Emulate the callee's `ret 0x14`: pop the artificial return address and
     * its five arguments.  The caller's registers are otherwise untouched. */
    c->esp = sp + 24u;

#if WC3_DEBUG && WC3_DEBUG_PERF
    maybe_print_stats();
#endif
}

/* Cold half of the raycast wrapper: run pthread_once and retry.  A separate
 * noinline function keeps the initialized hot path frameless. */
static __attribute__((noinline)) void raycast_init_cold(CPU *c,
                                                        wc3_lifted_fn fn)
{
    if (g_pool_init_active) {
        call_direct(c, fn);
        return;
    }
    if (ready())
        wc3_parallel_raycast(c, fn);
    else
        call_direct(c, fn);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
/* Tuning reload is rare (once per 1024 calls) and may touch the filesystem.
 * Run it out of line, then retry with the hot path. */
static __attribute__((noinline)) void raycast_reload_cold(CPU *c,
                                                          wc3_lifted_fn fn)
{
    maybe_reload_tuning();
    wc3_parallel_raycast(c, fn);
}
#endif

void wc3_parallel_raycast(CPU *c, wc3_lifted_fn fn)
{
    if (!c || !fn) return;

#if WC3_PAR_LAYOUT_DEBUG
    g_calls++;
#endif

    if (!atomic_load_explicit(&g_init_ok, memory_order_acquire)) {
        raycast_init_cold(c, fn);
        return;
    }
    if (!g_parallel_ok) {
        call_direct(c, fn);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_HLE
    if ((g_calls & RAY_TUNE_CHECK_MASK) == 0) {
        raycast_reload_cold(c, fn);
        return;
    }
#endif

    /* Read the container only after the sequential early-outs.  The disabled
     * product path must not touch the guest CPU beyond the call itself. */
    uint32_t container = c->ecx;
    if (!g_raycast_enabled || !tune_int(&g_tune.enabled) || container == 0) {
        call_direct(c, fn);
        return;
    }

    /* The count threshold is the hot early-out.  Do not touch the five stack
     * arguments, validate ranges or build a job until this call is actually
     * going to use the pool. */
    uint32_t total = rd32(container + 0x110u);
#if WC3_DEBUG && WC3_DEBUG_PERF
    ray_note_total(total);
#endif
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Shadow capture runs before the real call so the snapshot sees the
     * caller state and container as they are at the call site.  It is
     * debug-only and does not change the normal path.  Sync first so a live
     * `phase_shadow=1` write can take effect without a relaunch. */
    phase_sync_config();
    if (g_phase.shadow_enabled && !g_phase.shadow_busy)
        phase_shadow_capture(c, fn, container, total);
#endif
    unsigned threshold = tune_uint(&g_tune.threshold);
    if (total < threshold) {
        call_direct(c, fn);
        return;
    }

    raycast_try_slow(c, fn, container, total);
}

/* Tuning switches, environment parsing and CPU reservation for parallel_raycast.c.
 * Moved verbatim out of parallel_raycast.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_PARALLEL_RAYCAST_TUNING_H
#define WC3_HLE_ANDROID_PARALLEL_RAYCAST_TUNING_H

/* The measured layout (main-last, weighted split, per-chunk timing, spin
 * budget) is one debug facility.  PARALLEL is a superset of HLE/PERF for it:
 * the live tuner needs the same switches even in a build without those tags,
 * and release still compiles none of it. */
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_PERF || WC3_DEBUG_PARALLEL)
# define WC3_PAR_LAYOUT_DEBUG 1
#else
# define WC3_PAR_LAYOUT_DEBUG 0
#endif

#define RAY_CONTAINER_COPY       0x200u
#define RAY_CONTAINER_MIN_COPY   0x150u
#define RAY_CONTAINER_DEFAULT    RAY_CONTAINER_MIN_COPY
#define RAY_SCRATCH_SIZE         0x240u
#define RAY_STACK_SIZE           0x00040000u
/* The lifted chain only needs a small uninitialised-stack window zeroed:
 * nested calls write their frames before reading them, and the old tuned
 * configuration used 0x100 bytes.  Keep 4 KiB as the diagnostic ceiling for
 * verify/prewarm, not as the cost paid on every parallel chunk. */
#define RAY_STACK_ZERO           0x00000100u
#define RAY_STACK_ZERO_MAX       0x00001000u
#define RAY_STACK_ZERO_MIN       0x00000040u
#define RAY_STACK_TOP_RESERVE    0x00000100u
#define RAY_TEB_SIZE             0x00001000u
/* Each worker pays a fixed cost before it touches a candidate: a CPU copy,
 * a 336-byte container copy, a 256-byte stack clear and a wakeup.  The fixed
 * bytes are about 1.3 KiB; the candidate chain is much larger.  The loaded
 * path measured on 2026-11-20 had 2048 samples in the 32..63 bucket
 * (avg 45, max 48), so it runs three chunks of 11..16 candidates.  A
 * 16-candidate batch would be two chunks of eight; the 16..31 bucket was not
 * present in that sample, so its break-even is still unproven.  Keep the
 * eight-candidate floor and the auto threshold
 * max(2*min_chunk, 2*workers) = 16 for eight workers.  The older 24/64 notes
 * and the 64/256 numbers in docs/research/PARALLEL_CPU_LAYOUT_2026-11-17.md
 * came from a different shadow candidate cost and are not the as-built
 * default.  The 453 us batch average for 44 candidates/3 chunks is about
 * 30 us per candidate, so even an eight-candidate chunk has roughly 240 us
 * of candidate work; a 50 us wake would still leave it ahead of the two
 * sequential chunks.  That is a model, not an A/B: the 16..31 bucket was not
 * observed and must still be measured before changing the floor. */
#define RAY_MIN_CHUNK            24u
#define RAY_AUTO_THRESHOLD_CHUNK 8u
#define RAY_MAX_THRESHOLD        1000000u
#define RAY_SENTINEL             0x6F78D9F2u
#define RAY_TUNE_PATH_MAX        1024u
#define RAY_TUNE_CHECK_MASK      0x3FFu
#define RAY_STATS_DEFAULT        8192u
#define RAY_STATS_EVERY_MAX      1000000000u
/* The product CPU table and the kernel affinity syscall both use a 64-bit
 * mask.  Keep the worker list in the same range. */
#define WC3_PARALLEL_MAX_WORKERS 64u

/* Linux/Android futex opcodes.  Keeping the numbers local avoids a libc
 * header dependency in this HLE translation unit. */
#define WC3_FUTEX_WAIT_PRIVATE   128
#define WC3_FUTEX_WAKE_PRIVATE   129

/* Vertex chunks reuse the same worker contexts, guest stacks and TEBs.  A
 * batch uses one chunk per pool worker at most, and the pool itself has one
 * worker per allowed CPU or per selected product core.  The default split
 * requires enough vertices per worker to amortize a wakeup and a private
 * frame copy; tiny batches stay on the caller.  WC3_VERTEX_CHUNKS and
 * WC3_VERTEX_MIN_CHUNK can tune that for diagnostics. */
#define VERTEX_GLOBALS_SIZE      0x40u
#define VERTEX_FRAME_BELOW       0x100u
#define VERTEX_FRAME_ABOVE       0x40u
#define VERTEX_FRAME_COPY        (VERTEX_FRAME_BELOW + VERTEX_FRAME_ABOVE)
#define VERTEX_DEFAULT_THRESHOLD 256u
#define VERTEX_DEFAULT_MIN_CHUNK 128u
#define VERTEX_MAX_COUNT         1000000u

/* Triangle chunks reuse the same pool.  The loop is the stride-3 fast path of
 * the triangle intersection helper, so its work unit is one triangle and each
 * worker needs its own 6-byte-strided index cursor plus a private best/index
 * pair.  The observed game call site passes 96 indices (32 triangles).  That
 * batch is below the profitable split: a 16-triangle chunk is almost all
 * frame-copy and wakeup cost, and the outer raycast batch already parallelizes
 * the candidates that contain these triangles.  Keep the 128/32 defaults so
 * the small batch stays sequential.  Lowering the gate would not engage the
 * pool for this call: the outer raycast job holds g_submit_lock, so
 * run_triangle_batch fails the trylock and returns to the sequential loop.
 *
 * The caller executes the last chunk in that chunk's private context, so
 * a split wakes only chunks-1 workers.  A two-chunk split still pays one wake
 * and one copied frame: caller participation removes the second worker, not
 * the wake the remaining worker still pays.  The copies are about 1 KiB; they
 * cannot by themselves explain a 32-triangle loss, but the split still has a
 * wake that the sequential path does not.  A debug-only
 * one-shot probe (`[triangle] ab`) measures this exact batch sequentially and
 * over the pool with 16-triangle chunks, so the gate can be checked on device
 * before it is changed.  The probe does not alter the normal path.  The only
 * lever that removes the wake inside a split is keeping workers hot with
 * WC3_RAY_SPIN_US, which trades idle CPU and needs an on-device A/B.
 * WC3_TRIANGLE_THRESHOLD and WC3_TRIANGLE_MIN_CHUNK can still lower the gates
 * for a measured diagnostic experiment; do not treat 32/16 as a production
 * default. */
#define TRIANGLE_FRAME_BELOW      0x100u
#define TRIANGLE_FRAME_ABOVE      0x40u
#define TRIANGLE_FRAME_COPY       (TRIANGLE_FRAME_BELOW + TRIANGLE_FRAME_ABOVE)
#define TRIANGLE_INDEX_STRIDE     6u
#define TRIANGLE_PRIVATE_BEST_OFF 0x28u
#define TRIANGLE_PRIVATE_IND_OFF  0x2Cu
#define TRIANGLE_DEFAULT_THRESHOLD 128u
#define TRIANGLE_MIN_CHUNK        32u
#define TRIANGLE_MAX_COUNT        1000000u

/* The triangle oracle replays the whole sequential loop before every pooled
 * batch.  Keep it available in debug builds but off by default: an always-on
 * oracle turns every "parallel" measurement into parallel + sequential work.
 * A verification build can set WC3_TRIANGLE_VERIFY_DEFAULT=1 at compile time. */
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
# ifndef WC3_TRIANGLE_VERIFY_DEFAULT
#  define WC3_TRIANGLE_VERIFY_DEFAULT 0
# endif
/* The A/B probe suppresses the shared oracle for its nested call.  The
 * parameter exists only in a validation build, so release has no debug-only
 * argument in the dispatcher signature. */
# define WC3_TRIANGLE_VERIFY_PARAM , int allow_verify
# define WC3_TRIANGLE_VERIFY_ARG(v) , (v)
#else
# define WC3_TRIANGLE_VERIFY_PARAM
# define WC3_TRIANGLE_VERIFY_ARG(v)
#endif

/* The candidate loop reads at most [container+0x14C].  The copy covers the
 * count/array words at +0x110/+0x114 and every field observed in the whole
 * candidate chain with comfortable headroom. */
typedef char ray_container_copy_is_large_enough[
    (RAY_CONTAINER_COPY >= 0x200u) ? 1 : -1];

typedef struct RayTuning {
    _Atomic int enabled;
    _Atomic unsigned threshold;
    _Atomic unsigned chunk_limit;   /* 0 = all workers */
    _Atomic unsigned min_chunk;
    _Atomic unsigned stack_zero;
    _Atomic unsigned container_copy;
#if WC3_PAR_LAYOUT_DEBUG
    _Atomic int verify;
    _Atomic int stats;
    _Atomic int timing;
    _Atomic unsigned stats_every;
#endif
    _Atomic unsigned spin_us;
    _Atomic unsigned main_spin_us;
    _Atomic unsigned worker_cpu_mask;
} RayTuning;

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* ------------------------------------------------------------------ */
/* Debug-only SPMD phase runtime.                                      */
/*                                                                    */
/* A phase is one fork-join over a captured batch of independent       */
/* L_6F749F90 requests.  The product path is not enabled by default:   */
/* the shadow collector below captures real requests, replays them    */
/* sequentially and through the pool, and compares the bits.  Release  */
/* compiles none of this.                                              */
/*                                                                    */
/* Each request owns a private guest container slot holding the bytes the */
/* function reads.  The collect half fills it once; both the parallel and */
/* sequential replays read it, so later game writes cannot change a     */
/* captured request.                                                    */
/* ------------------------------------------------------------------ */

typedef struct Wc3PhaseJob {
    Wc3PhaseRequest *req;
    const CPU *cpu;              /* common base when req_cpu is NULL */
    const CPU *req_cpu;          /* optional per-request base snapshot */
    uint32_t total;
    uint32_t chunks;
    uint32_t chunk_start[WC3_PARALLEL_MAX_WORKERS];
    uint32_t chunk_len[WC3_PARALLEL_MAX_WORKERS];
    unsigned active;
    int main_last;
    wc3_lifted_fn fn;
    unsigned stack_zero;
    int failed;
} Wc3PhaseJob;

typedef struct Wc3PhaseState {
    Wc3PhaseRequest req[WC3_PHASE_MAX_REQUESTS];
    Wc3PhaseResult seq_result[WC3_PHASE_MAX_REQUESTS];
    uint32_t count;
    uint32_t reserved;
    int enabled;
    int shadow_enabled;
    int shadow_busy;
    int main_last;
    int weighted;
    int ran;
    wc3_lifted_fn fn;
    unsigned max_requests;
    unsigned chunks;
    unsigned stack_zero;
    unsigned spin_us;
    unsigned threshold;
    unsigned long long captures;
    unsigned long long applies;
    unsigned long long flushes;
    unsigned long long mismatches;
    unsigned long long seq_ns_sum;
    unsigned long long par_ns_sum;
    uint64_t last_seq_ns;
    uint64_t last_par_ns;
    uint64_t last_wake_ns;
    uint64_t last_join_ns;
    uint64_t last_run_ns;
    uint64_t last_reset_ns;
    uint64_t last_max_slice_ns;
} Wc3PhaseState;

/* Caller continuation snapshot.  Level 0 is the innermost raycast and lives in
 * g_phase_cpu; levels 1..3 are the caller frames saved by the collect chain.
 * The frame is the live guest range [esp, ebp + 8) at the callee's post-call
 * point: saved registers, locals, saved ebp and the return address.  The
 * caller's own arguments live above ebp + 8 in the next outer frame, which is
 * restored by that frame's level before this postfix runs. */
typedef struct Wc3PhaseLevel {
    CPU cpu;
    uint32_t frame_va;
    uint32_t frame_len;
    uint8_t frame[WC3_PHASE_FRAME_MAX];
} Wc3PhaseLevel;

static Wc3PhaseState g_phase;
static CPU g_phase_cpu[WC3_PHASE_MAX_REQUESTS];
static Wc3PhaseLevel g_phase_level[WC3_PHASE_MAX_REQUESTS]
                                 [WC3_PHASE_MAX_LEVELS];
static uint8_t g_phase_level_count[WC3_PHASE_MAX_REQUESTS];
/* Minimal phase mailbox: one 64-bit word with a 32-bit sequence and a
 * 32-bit done mask.  The main publishes a new sequence with a release
 * store; each active worker sets its bit with a release RMW.  The job
 * parameters live in a static slot that the worker reads after the
 * acquire load, so the publish itself is one store. */
#define WC3_PHASE_MAILBOX_MAX_WORKERS 32u
static _Atomic uint64_t g_phase_mailbox;
static const Wc3PhaseJob *g_phase_job;
static uint32_t g_phase_seq;
static int g_phase_pool_ready;
static _Thread_local int t_phase_armed;
/* Set while wc3_phase_apply_all() is running on this thread.  A loop boundary
 * reached from an apply postfix must not run a nested apply: the outer drain
 * owns the window and the nested boundary would reset it under the outer
 * loop.  The nested boundary becomes a no-op and the new requests are drained
 * by the outer apply_all after the postfix returns. */
static _Thread_local int t_phase_apply_active;
/* 1-based index of the request being applied by wc3_phase_apply_all() on this
 * thread, 0 outside an apply.  Debug HP-bar trace only. */
static _Thread_local unsigned t_phase_apply_index;
#endif

typedef enum RayJobKind {
    RAY_JOB_RAYCAST = 0,
    RAY_JOB_VERTEX = 1,
    RAY_JOB_TRIANGLE = 2
} RayJobKind;

/* Each dispatch initializes only the common fields and the fields for its
 * kind.  Workers branch on kind before reading a payload, so the other fields
 * and any padding never need a full-structure clear. */
typedef struct RayJob {
    wc3_lifted_fn fn;
    const CPU *cpu;
    uint32_t container;
    uint32_t array;
    uint32_t in1;
    uint32_t in2;
    uint32_t user_ctx;
    /* Split total into contiguous chunks without a division in each worker.
     * The equal split uses chunk_base/chunk_rem; the measured weighted split
     * fills chunk_start/chunk_len directly.  Both representations keep the
     * ranges contiguous and ordered. */
    uint32_t chunk_base;
    uint32_t chunk_rem;
    uint32_t chunk_start[WC3_PARALLEL_MAX_WORKERS];
    uint32_t chunk_len[WC3_PARALLEL_MAX_WORKERS];
    unsigned stack_zero;
    unsigned container_copy;

    /* RAY_JOB_VERTEX uses fn, cpu, the chunk split and these fields instead
     * of the raycast arguments above.  vertex_globals is the snapshot of the
     * real 13-dword block taken before any worker is woken. */
    unsigned kind;
    unsigned vertex_kind;
    uint32_t vertex_globals[WC3_VERTEX_GLOBAL_WORDS];

    /* RAY_JOB_TRIANGLE uses fn, cpu, the chunk split and these fields.  The
     * triangle loop is entered in L_6F125810's frame; each worker copies that
     * frame and gets a private best/index pair. */
    uint32_t triangle_indices;
    uint32_t triangle_best_ptr;
    uint32_t triangle_index_ptr;
    uint32_t triangle_orig_best;
} RayJob;

/* One division per job instead of two per worker.  The split is contiguous and
 * balanced: the first chunk_rem chunks carry one extra item.  The pool is
 * ordered fastest-to-slowest with the caller's core last, so the extra item
 * lands on a faster core and the slowest active core gets the base size. */
static inline void job_set_chunk_split(RayJob *job, uint32_t total,
                                       unsigned chunks)
{
    job->chunk_base = total / chunks;
    job->chunk_rem = total % chunks;
    for (unsigned i = 0; i < chunks; i++) {
        uint32_t extra = i < job->chunk_rem ? i : job->chunk_rem;
        job->chunk_start[i] = i * job->chunk_base + extra;
        job->chunk_len[i] = job->chunk_base + (i < job->chunk_rem ? 1u : 0u);
    }
}

/* Measured weighted split.  Weights are relative speed units: the fastest
 * selected core gets the largest share.  Largest-remainder allocation keeps
 * the sizes integral and contiguous.  This is diagnostic-only; release keeps
 * the equal split. */
#if WC3_PAR_LAYOUT_DEBUG
static void job_set_weighted_split(RayJob *job, uint32_t total,
                                   unsigned chunks, const uint64_t *weights)
{
    uint64_t sum = 0;
    uint64_t assigned = 0;
    uint64_t frac[WC3_PARALLEL_MAX_WORKERS];

    for (unsigned i = 0; i < chunks; i++) {
        sum += weights[i];
    }
    if (!sum) {
        /* All weights were rejected or unmeasured: fall back to equal. */
        for (unsigned i = 0; i < chunks; i++) {
            job->chunk_len[i] = (uint32_t)(total / chunks);
            assigned += job->chunk_len[i];
        }
        for (unsigned j = 0; j < total % chunks; j++) {
            job->chunk_len[j]++;
            assigned++;
        }
    } else {
        for (unsigned i = 0; i < chunks; i++) {
            uint64_t w = weights[i];
            if (!w) {
                job->chunk_len[i] = 0;
                frac[i] = 0;
                continue;
            }
            uint64_t raw = (uint64_t)total * w / sum;
            if (raw > total) raw = total;
            job->chunk_len[i] = (uint32_t)raw;
            assigned += raw;
            frac[i] = (uint64_t)total * w % sum;
        }
        /* Distribute the rounding remainder by largest fractional part among
         * chunks that are allowed to receive work. */
        while (assigned < total) {
            unsigned best = 0;
            int have = 0;
            for (unsigned i = 0; i < chunks; i++) {
                if (!weights[i]) continue;
                if (!have || frac[i] > frac[best]) {
                    best = i;
                    have = 1;
                }
            }
            if (!have || frac[best] == 0) {
                for (unsigned i = 0; i < chunks && assigned < total; i++) {
                    if (!weights[i]) continue;
                    job->chunk_len[i]++;
                    assigned++;
                }
                break;
            }
            job->chunk_len[best]++;
            assigned++;
            frac[best] = 0;
        }
    }

    /* The last chunk owns the vertex/triangle caller-frame epilogue.  It must
     * execute at least one item whenever the batch is non-empty, otherwise
     * its XMM state would be stale.  Move one item from an earlier chunk; a
     * rejected slow core is never allowed to starve the epilogue chunk. */
    if (total && job->chunk_len[chunks - 1u] == 0) {
        for (unsigned i = chunks - 1u; i-- > 0;) {
            if (job->chunk_len[i] > 1u) {
                job->chunk_len[i]--;
                job->chunk_len[chunks - 1u]++;
                break;
            }
        }
        if (job->chunk_len[chunks - 1u] == 0) {
            for (unsigned i = 0; i + 1u < chunks; i++) {
                if (job->chunk_len[i]) {
                    job->chunk_len[i]--;
                    job->chunk_len[chunks - 1u]++;
                    break;
                }
            }
        }
    }

    uint32_t start = 0;
    for (unsigned i = 0; i < chunks; i++) {
        job->chunk_start[i] = start;
        start += job->chunk_len[i];
    }
    /* Keep the equal-split fields consistent for callers that still use them
     * in diagnostics or merge fallbacks. */
    job->chunk_base = total / chunks;
    job->chunk_rem = total % chunks;
}
#endif

typedef struct RayCtx {
    CPU cpu;

    uint32_t stack_base;
    uint32_t stack_top;
    uint32_t teb;
    uint32_t scratch;
    uint32_t container;
    uint32_t out_pos;
    uint32_t out_dist;

    uint32_t start;
    uint32_t count;
    uint32_t hit;
    uint32_t dist_bits;
    uint32_t pos[3];

    /* Vertex jobs use a private guest block for the rewritten globals and
     * keep the last chunk's observable XMM state for the caller merge. */
    uint32_t vertex_globals;
    XMM vertex_xmm0;
    XMM vertex_xmm1;
    int vertex_failed;

    /* Triangle jobs keep the chunk context's private best bits and local
     * triangle index.  The private words live in the copied frame at the
     * offsets above so the guest loop can write them through ordinary
     * pointers. */
    uint32_t triangle_best;
    uint32_t triangle_index;
    uint32_t triangle_best_addr;
    uint32_t triangle_index_addr;
    int triangle_failed;

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Phase slice state.  phase_failed is published with done_seq; the main
     * thread reads it only after the worker's completion store. */
    int phase_failed;
    uint64_t phase_slice_ns;
    uint32_t phase_count;
    /* Acknowledgement of the mailbox sequence.  The worker stores it only
     * after it has consumed the published job pointer (or decided it is
     * inactive), so the publisher can prove that no worker still needs the
     * job frame before it returns. */
    _Atomic uint32_t phase_ack;
#endif

    int index;
    /* Set after this worker runs an active chunk.  The next wait then uses
     * the shared futex; workers outside the active set stay on their own
     * semaphore.  This is per-worker state so a caller publishing the next
     * active count cannot race the queue choice. */
    int wait_shared;
    int thread_started;
    /* Product core selection: >=0 pins this worker to that CPU.  -1 keeps
     * the diagnostic worker_cpu_mask path. */
    int assigned_cpu;
    unsigned long long applied_cpu_mask;
#if WC3_PAR_LAYOUT_DEBUG
    /* Measured chunk timing.  The worker writes its own context after the
     * chunk; the caller reads it only after done_seq publishes the result.
     * These fields feed the debug weighted-split policy, never the product
     * equal split. */
    uint64_t chunk_ns;
    uint32_t chunk_count;
    uint64_t ns_per_item;
    /* Time spent inside the lifted call only.  The weighted split uses this
     * instead of the whole-chunk time so the per-chunk CPU copy, container
     * copy and stack clear do not look like candidate work. */
    uint64_t call_ns;
#endif
    uint64_t seen_seq;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
    /* Minimal phase mailbox: last sequence this worker consumed. */
    uint32_t phase_seen;
#endif
    /* Published by the worker after it finishes the job sequence.  The caller
     * scans only the active workers; no shared locked counter is needed. */
    _Atomic uint64_t done_seq;
    pthread_t thread;
    sem_t wake;
    int wake_init;
} RayCtx;

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* Sequential fallback context for the phase window.  RayCtx is defined below
 * the early phase state block, so these two live here. */
static RayCtx g_phase_seq_ctx;
static int g_phase_seq_ctx_ready;
/* Dedicated phase worker pool.  The phase communicates only through
 * g_phase_mailbox; it does not use the generic g_job_seq/g_job_addr path. */
static RayCtx *g_phase_ctx;
static pthread_t *g_phase_thread;
static unsigned g_phase_thread_count;
static _Atomic int g_phase_shutdown;
/* One private guest container per request slot.  The collect half copies the
 * live container into its slot once; workers and the sequential oracle read
 * that slot directly.  This removes the per-run 0x150-byte copy into a
 * worker scratch while keeping the original container untouched. */
#define WC3_PHASE_SLOT_STRIDE  WC3_PHASE_CONTAINER_SNAP
static uint32_t g_phase_container_base;
static int g_phase_container_ready;

static inline uint32_t phase_container_slot(uint32_t index)
{
    return g_phase_container_base + index * WC3_PHASE_SLOT_STRIDE;
}
#endif

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
/* Fast-path copy of the one-time init result.  The wrappers are hot; after the
 * first successful init they must not call pthread_once for every ray/vertex. */
static _Atomic int g_init_ok;
static int g_parallel_ok;
/* Set while init_once prewarms guest functions on the caller thread.  A vertex
 * loop reached from that prewarm must run sequentially instead of recursively
 * entering pthread_once on the same thread. */
static int g_pool_init_active;
static int g_raycast_enabled = 1;
static int g_vertex_enabled = 1;
static int g_triangle_enabled = 1;
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
/* Run the original full vertex loop after a pooled batch and compare its
 * observable bytes/CPU state with the parallel result.  Debug-only and
 * opt-in through WC3_VERTEX_VERIFY=1. */
static int g_vertex_verify;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_VERTEX_VALIDATE
/* Per-kind oracle accounting.  The aggregate perf line cannot prove that
 * both entry points (copy and transform) were checked. */
static unsigned long long g_vertex_verify_calls[2];
static unsigned long long g_vertex_verify_failures[2];
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
/* Debug-only opt-in for the triangle sequential oracle.  Range checks stay
 * enabled; only the expensive whole-batch replay is gated. */
static int g_triangle_verify;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF && WC3_PARALLEL_TRIANGLE_VALIDATE
static unsigned long long g_triangle_verify_calls;
static unsigned long long g_triangle_verify_failures;

/* One-shot A/B probe for a small triangle batch.  It compares the generated
 * sequential loop with the same loop split over the pool, without touching the
 * caller's CPU, frame or output words.  The normal path stays sequential; this
 * only supplies the numbers needed to decide whether the 128/32 gate is still
 * right.  Three samples make a single short run comparable instead of relying
 * on one noisy first-batch measurement. */
#define TRIANGLE_AB_MIN_CHUNK 16u
#define TRIANGLE_AB_SAMPLES   3u
static RayCtx g_triangle_ab_ctx;
static int g_triangle_ab_ctx_ready;
static int g_triangle_ab_enabled = 1;
static _Atomic int g_triangle_ab_state;        /* main A/B: 0 idle, 1 running, 2 done */
static _Atomic int g_triangle_ab_nested_state; /* nested:  0 idle, 1 running, 2 done */
static _Atomic int g_triangle_ab_ctx_busy;
#endif
/* Live-tunable path gates.  The debug tuner rewrites them while the hot path
 * reads a relaxed value; release keeps the constants and never sees a store. */
static _Atomic unsigned g_vertex_threshold = VERTEX_DEFAULT_THRESHOLD;
static _Atomic unsigned g_vertex_chunks;      /* 0 = one chunk per worker */
static _Atomic unsigned g_vertex_min_chunk = VERTEX_DEFAULT_MIN_CHUNK;
static _Atomic unsigned g_triangle_threshold = TRIANGLE_DEFAULT_THRESHOLD;
static _Atomic unsigned g_triangle_chunks;    /* 0 = one chunk per worker */
static _Atomic unsigned g_triangle_min_chunk = TRIANGLE_MIN_CHUNK;
static inline unsigned par_gate_u(const _Atomic unsigned *p)
{
    return atomic_load_explicit(p, memory_order_relaxed);
}
static inline void par_gate_set_u(_Atomic unsigned *p, unsigned v)
{
    atomic_store_explicit(p, v, memory_order_relaxed);
}
static unsigned g_workers;
static RayCtx *g_worker;

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* Live phase configuration.  The tuner thread only writes these atomics; the
 * guest thread copies them into the plain g_phase fields at a safe boundary
 * (empty window).  A split is therefore never changed while a phase job is in
 * flight, and the hot path has no cross-thread plain-data race. */
#define WC3_PHASE_AUTO_CHUNKS 4u

typedef struct Wc3PhaseConfig {
    _Atomic int enabled;
    _Atomic int shadow;
    _Atomic int main_last;
    _Atomic int weighted;
    _Atomic unsigned chunks;       /* 0 = auto: min(workers, 4) */
    _Atomic unsigned max_requests; /* shadow capture window */
    _Atomic unsigned threshold;    /* minimum requests for a fork-join */
    _Atomic unsigned stack_zero;
    _Atomic unsigned spin_us;
    _Atomic int dirty;
} Wc3PhaseConfig;

static Wc3PhaseConfig g_phase_cfg;

static unsigned phase_clamp_u(unsigned v, unsigned lo, unsigned hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void phase_live_touch(void)
{
    atomic_store_explicit(&g_phase_cfg.dirty, 1, memory_order_release);
}

static void phase_live_set_enabled(int on)
{
    atomic_store_explicit(&g_phase_cfg.enabled, on ? 1 : 0,
                          memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_shadow(int on)
{
    atomic_store_explicit(&g_phase_cfg.shadow, on ? 1 : 0,
                          memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_main_last(int on)
{
    atomic_store_explicit(&g_phase_cfg.main_last, on ? 1 : 0,
                          memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_weighted(int on)
{
    atomic_store_explicit(&g_phase_cfg.weighted, on ? 1 : 0,
                          memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_chunks(unsigned v)
{
    atomic_store_explicit(&g_phase_cfg.chunks, v, memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_max(unsigned v)
{
    atomic_store_explicit(&g_phase_cfg.max_requests, v, memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_threshold(unsigned v)
{
    atomic_store_explicit(&g_phase_cfg.threshold, v, memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_stack_zero(unsigned v)
{
    atomic_store_explicit(&g_phase_cfg.stack_zero, v, memory_order_relaxed);
    phase_live_touch();
}

static void phase_live_set_spin_us(unsigned v)
{
    atomic_store_explicit(&g_phase_cfg.spin_us, v, memory_order_relaxed);
    phase_live_touch();
}

static void phase_log_config(const char *why)
{
    unsigned chunks = g_phase.chunks;
    fprintf(stderr,
            "[phase-tune] %s: enabled=%d shadow_cfg=%d shadow=%d "
            "main_last=%d weighted=%d chunks=%u%s max=%u threshold=%u "
            "stack_zero=%u spin_us=%u\n",
            why, g_phase.enabled,
            atomic_load_explicit(&g_phase_cfg.shadow, memory_order_relaxed),
            g_phase.shadow_enabled, g_phase.main_last, g_phase.weighted,
            chunks, chunks ? "" : "(auto)", g_phase.max_requests,
            g_phase.threshold, g_phase.stack_zero, g_phase.spin_us);
}

static void phase_sync_config(void)
{
    if (!atomic_load_explicit(&g_phase_cfg.dirty, memory_order_acquire))
        return;
    if (g_phase.count || g_phase.reserved || g_phase.shadow_busy)
        return;

    int en = atomic_load_explicit(&g_phase_cfg.enabled, memory_order_relaxed);
    int sh = atomic_load_explicit(&g_phase_cfg.shadow, memory_order_relaxed);
    if (!g_phase_seq_ctx_ready || !g_phase_container_ready) {
        en = 0;
        sh = 0;
    }

    unsigned chunks = atomic_load_explicit(&g_phase_cfg.chunks,
                                           memory_order_relaxed);
    if (chunks == 1u) chunks = 2u;
    if (g_workers && chunks > g_workers) chunks = g_workers;

    g_phase.enabled = en ? 1 : 0;
    g_phase.shadow_enabled = (sh && !en) ? 1 : 0;
    g_phase.main_last = atomic_load_explicit(&g_phase_cfg.main_last,
                                             memory_order_relaxed) ? 1 : 0;
    g_phase.weighted = atomic_load_explicit(&g_phase_cfg.weighted,
                                            memory_order_relaxed) ? 1 : 0;
    g_phase.chunks = chunks;
    g_phase.max_requests = phase_clamp_u(
        atomic_load_explicit(&g_phase_cfg.max_requests, memory_order_relaxed),
        2u, WC3_PHASE_MAX_REQUESTS);
    g_phase.threshold = phase_clamp_u(
        atomic_load_explicit(&g_phase_cfg.threshold, memory_order_relaxed),
        2u, WC3_PHASE_MAX_REQUESTS);
    g_phase.stack_zero = phase_clamp_u(
        atomic_load_explicit(&g_phase_cfg.stack_zero, memory_order_relaxed),
        RAY_STACK_ZERO_MIN, RAY_STACK_ZERO_MAX);
    g_phase.spin_us = phase_clamp_u(
        atomic_load_explicit(&g_phase_cfg.spin_us, memory_order_relaxed),
        0u, 1000000u);

    atomic_store_explicit(&g_phase_cfg.dirty, 0, memory_order_release);
    phase_log_config("reload");
}
#endif

static inline int parallel_main_last(void);
#if WC3_PAR_LAYOUT_DEBUG
static inline int parallel_weighted_split(void);
static inline int parallel_reject_slow(void);
#endif

#if WC3_PAR_LAYOUT_DEBUG
/* The caller executes the last chunk on the main core.  Its cost is measured
 * separately from the context it borrows: the same context may be a worker in
 * another split and then carries that core's timing. */
static uint64_t g_main_ns_per_item;

/* Build relative speed weights from the measured per-item cost of each
 * execution slot.  A missing sample gets a conservative mid weight instead of
 * being treated as fast as the best measured core; the first weighted job then
 * falls back to an equal split and later jobs use real samples.  A sample
 * slower than four times the best can be rejected by the debug policy.  The
 * weights are only a ratio, not a predicted absolute time. */
static uint64_t chunk_ns_per_item(unsigned i, unsigned chunks)
{
    if (parallel_main_last() && i + 1u == chunks)
        return g_main_ns_per_item;
    return g_worker[i].ns_per_item;
}

static void parallel_chunk_weights(uint64_t *weights, unsigned chunks)
{
    uint64_t best = 0;
    int have_best = 0;

    for (unsigned i = 0; i < chunks; i++) {
        uint64_t est = chunk_ns_per_item(i, chunks);
        if (est && (!have_best || est < best)) {
            best = est;
            have_best = 1;
        }
    }

    for (unsigned i = 0; i < chunks; i++) {
        uint64_t est = chunk_ns_per_item(i, chunks);
        if (!have_best || !est) {
            weights[i] = 50;
            continue;
        }
        if (parallel_reject_slow() && i + 1u != chunks &&
            est > best * 4u) {
            weights[i] = 0;
            continue;
        }
        uint64_t w = best * 100u / est;
        if (w > 100u) w = 100u;
        if (w < 10u) w = 10u;
        weights[i] = w;
    }
}

static void parallel_apply_split(RayJob *job, uint32_t total,
                                 unsigned chunks)
{
    if (!parallel_weighted_split()) {
        job_set_chunk_split(job, total, chunks);
        return;
    }
    uint64_t weights[WC3_PARALLEL_MAX_WORKERS];
    parallel_chunk_weights(weights, chunks);
    job_set_weighted_split(job, total, chunks, weights);

    static unsigned logged;
    if (logged < 8u) {
        fprintf(stderr, "[parallel] weighted split total=%u chunks=%u len=",
                total, chunks);
        for (unsigned i = 0; i < chunks; i++)
            fprintf(stderr, "%s%u", i ? "," : "", job->chunk_len[i]);
        fprintf(stderr, " weight=");
        for (unsigned i = 0; i < chunks; i++)
            fprintf(stderr, "%s%llu", i ? "," : "",
                    (unsigned long long)weights[i]);
        fprintf(stderr, "\n");
        logged++;
    }
}
#else
static void parallel_apply_split(RayJob *job, uint32_t total,
                                 unsigned chunks)
{
    job_set_chunk_split(job, total, chunks);
}
#endif

/* Chunk count from a minimum-chunk budget.  The debug ceil policy may use one
 * extra chunk when the floor would leave selected cores idle; release keeps
 * the floor.  The overflow-safe form avoids total + min_chunk wrapping. */
static unsigned chunk_count_by_min(uint32_t total, unsigned min_chunk,
                                   int use_ceil)
{
    if (!min_chunk) return total;
    unsigned by_count = total / min_chunk;
    if (use_ceil && (uint64_t)by_count * min_chunk < total)
        by_count++;
    if (by_count == 0u && total != 0u) by_count = 1u;
    return by_count;
}
#if WC3_DEBUG && WC3_DEBUG_PERF
/* The triangle wrapper is also entered from a raycast/vertex worker.  Pointer
 * identity is enough here; the pool owns these CPU objects for the process. */
static int triangle_ab_cpu_is_worker(const CPU *c)
{
    if (!g_worker) return 0;
    for (unsigned i = 0; i < g_workers; i++) {
        if (c == &g_worker[i].cpu) return 1;
    }
    return 0;
}
#endif
/* Product list from WC3_PARALLEL_WORKER_CPUS.  Empty means the automatic
 * one-worker-per-allowed-CPU layout; a non-empty list sets both the pool size
 * and a one-core affinity for each worker. */
static int g_worker_cpu[WC3_PARALLEL_MAX_WORKERS];
static unsigned g_worker_cpu_count;
#if WC3_PAR_LAYOUT_DEBUG
static RayCtx g_verify_ctx;
#endif

static RayTuning g_tune;
#if WC3_PAR_LAYOUT_DEBUG
/* A/B switches for the parallel layout.  They are diagnostic only: release
 * always runs the main-last layout, the equal floor split and the fixed
 * main-spin budget.  The four live-tunable ones are atomics: the debug tuner
 * thread rewrites them while the hot path reads a relaxed value. */
static int g_worker_order_reverse;
static int g_ray_split_ceil;
static int g_vertex_split_ceil;
static int g_triangle_split_ceil;
static _Atomic int g_main_last = 1;
static _Atomic int g_weighted_split;
static _Atomic int g_reject_slow;
static _Atomic int g_main_spin_adaptive;
#endif

static inline int parallel_main_last(void)
{
#if WC3_PAR_LAYOUT_DEBUG
    return atomic_load_explicit(&g_main_last, memory_order_relaxed);
#else
    return 1;
#endif
}

static inline int parallel_ray_split_ceil(void)
{
#if WC3_PAR_LAYOUT_DEBUG
    return g_ray_split_ceil;
#else
    return 0;
#endif
}

static inline int parallel_vertex_split_ceil(void)
{
#if WC3_PAR_LAYOUT_DEBUG
    return g_vertex_split_ceil;
#else
    return 0;
#endif
}

static inline int parallel_triangle_split_ceil(void)
{
#if WC3_PAR_LAYOUT_DEBUG
    return g_triangle_split_ceil;
#else
    return 0;
#endif
}

#if WC3_PAR_LAYOUT_DEBUG
static inline int parallel_weighted_split(void)
{
    return atomic_load_explicit(&g_weighted_split, memory_order_relaxed);
}

static inline int parallel_reject_slow(void)
{
    return atomic_load_explicit(&g_reject_slow, memory_order_relaxed);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
static int g_threshold_auto;
static int g_tune_file_enabled;
static char g_tune_path[RAY_TUNE_PATH_MAX];
static int g_tune_path_ready;
static uint32_t g_tune_hash;
static int g_tune_missing_logged;
#endif

/* One job at a time.  run_batch fills a stack RayJob, publishes its address,
 * then publishes the active set tagged with the job sequence, and finally
 * publishes the sequence itself.  Workers acquire the sequence first and then
 * the tagged active set, so a worker that sees sequence N also sees the active
 * set and job address that belong to N.  The RayJob itself lives on
 * run_batch's stack until every active worker reports completion.  Inactive
 * workers are neither woken nor allowed to read the stack job, so the caller
 * only waits for the chunks that actually run. */
static _Atomic(uintptr_t) g_job_addr;
#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* Set while a debug phase owns the pool.  The existing batch dispatchers
 * check it before publishing so a shadow phase and a per-call job cannot
 * share g_job_seq.  Release never sees this flag. */
static _Atomic int g_phase_busy;
#endif
/* First published value is 1: done_seq starts at zero, so a bare increment
 * result would look like an already-finished first job.  Only the submit-lock
 * holder writes this counter. */
static _Atomic uint64_t g_job_seq;
/* High 32 bits: sequence tag; low 32 bits: number of active workers.  The
 * caller executes the last chunk itself and is not part of this set.  Tagging
 * the active set prevents a delayed worker from combining a new active count
 * with an old stack job. */
static _Atomic uint64_t g_active_seq;
static _Atomic int g_shutdown;
/* Workers that were active in the previous job wait on one shared futex.  A
 * same-size or shrinking batch then costs one futex wake instead of one
 * sem_post per worker.  Workers outside the previous active set stay on their
 * per-worker semaphore; a growing batch posts only those newly active
 * semaphores.  If futex is unavailable, every active worker uses its
 * semaphore, exactly like the previous implementation. */
static _Atomic unsigned g_wake_gen;
static unsigned g_prev_active;       /* caller-only, protected by g_submit_lock */
static int g_shared_wake;
/* Completion is polled by the caller.  A semaphore wake for every ray was a
 * large fixed cost: the worker finished but the main thread still had to be
 * rescheduled before it could merge.  Each active worker publishes its own
 * done sequence and the caller scans only those workers, avoiding a locked
 * counter on one cache line. */

/* Non-blocking submit lock: a nested or concurrent raycast falls back to the
 * sequential function instead of waiting for the pool.  This is what makes
 * the wrapper safe if a worker's candidate chain ever re-enters it. */
static pthread_mutex_t g_submit_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int t_ray_active;

#if WC3_PAR_LAYOUT_DEBUG
static unsigned long long g_calls;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
static unsigned long long g_parallel_calls;
static unsigned long long g_fallback_calls;
static unsigned long long g_parallel_ns;
static unsigned long long g_fallback_ns;
static unsigned long long g_stats_last_calls;
static unsigned long long g_stats_last_parallel;
static unsigned long long g_stats_last_fallback;
static unsigned long long g_stats_last_parallel_ns;
static unsigned long long g_stats_last_fallback_ns;
static unsigned g_last_chunks;
static unsigned g_last_total;

/* Candidate-count distribution.  Raycast batches on a loaded map can be far
 * smaller than the vertex batches, so a single auto threshold hides whether
 * the pool is missing work or the candidate lists are genuinely tiny.  Sample
 * the wrapper to keep the hot fallback path cheap even in a PERF build. */
enum { RAY_TOTAL_HIST_BUCKETS = 12 };
static unsigned long long g_ray_total_samples;
static unsigned long long g_ray_total_sum;
static unsigned g_ray_total_max;
static unsigned g_ray_total_hist[RAY_TOTAL_HIST_BUCKETS];

/* Vertex and triangle have their own counters so a perf run can separate
 * batch-shape effects from raycast tuning.  All writes happen on the caller
 * thread; workers never touch these values. */
enum {
    KIND_PERF_VERTEX = 0,
    KIND_PERF_TRIANGLE = 1,
    KIND_PERF_COUNT = 2
};
typedef struct KindPerf {
    unsigned long long calls;
    unsigned long long parallel;
    unsigned long long fallback;
    unsigned long long parallel_ns;
    unsigned long long total_sum;
    unsigned long long chunks_sum;
    unsigned hist_batch[6];
    unsigned hist_chunks[9];
    unsigned long long last_calls;
    unsigned long long last_parallel;
    unsigned long long last_fallback;
    unsigned long long last_parallel_ns;
} KindPerf;
static KindPerf g_kind_perf[KIND_PERF_COUNT];
#endif
#if WC3_PAR_LAYOUT_DEBUG
static unsigned long long g_verify_calls;
static unsigned long long g_verify_failures;
#endif

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if WC3_PAR_LAYOUT_DEBUG
/* Record the measured per-item cost of one chunk.  The caller supplies the
 * start timestamp; the context's count is the number of candidates that this
 * chunk actually processed.  `call_ns` excludes the fixed preparation cost,
 * so a small chunk does not look artificially slow.  A smoothed value keeps
 * one noisy chunk from dominating the weighted split. */
static void record_chunk_timing(RayCtx *ctx, uint64_t t0)
{
    uint64_t ns = now_ns() - t0;
    uint64_t work = ctx->call_ns ? ctx->call_ns : ns;
    ctx->chunk_ns = ns;
    ctx->chunk_count = ctx->count;
    if (ctx->count) {
        uint64_t per = work / ctx->count;
        if (!ctx->ns_per_item)
            ctx->ns_per_item = per;
        else
            ctx->ns_per_item = (ctx->ns_per_item * 3u + per) / 4u;
    }
}

/* The caller's chunk is measured on the main core, not on the borrowed
 * context's assigned core.  Keep it separate so a context that later returns
 * to the worker set still has its worker-core estimate. */
static void record_main_timing(RayCtx *ctx, uint64_t t0)
{
    uint64_t ns = now_ns() - t0;
    uint64_t work = ctx->call_ns ? ctx->call_ns : ns;
    ctx->chunk_ns = ns;
    ctx->chunk_count = ctx->count;
    if (ctx->count) {
        uint64_t per = work / ctx->count;
        if (!g_main_ns_per_item)
            g_main_ns_per_item = per;
        else
            g_main_ns_per_item = (g_main_ns_per_item * 3u + per) / 4u;
    }
}
#endif

static inline void cpu_relax(void)
{
#if defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}

#if defined(__NR_futex)
static int futex_probe(void)
{
    unsigned word = 0;
    errno = 0;
    long rc = syscall(__NR_futex, (int *)(uintptr_t)&word,
                      WC3_FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0);
    return rc == -1 && errno == EAGAIN;
}

static void wake_shared_workers(void)
{
    atomic_fetch_add_explicit(&g_wake_gen, 1u, memory_order_release);
    (void)syscall(__NR_futex, (int *)(uintptr_t)&g_wake_gen,
                  WC3_FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}
#else
static int futex_probe(void)
{
    return 0;
}

static void wake_shared_workers(void)
{
}
#endif

static int tune_int(const _Atomic int *p)
{
    return atomic_load_explicit(p, memory_order_relaxed);
}

static unsigned tune_uint(const _Atomic unsigned *p)
{
    return atomic_load_explicit(p, memory_order_relaxed);
}

static void tune_set_int(_Atomic int *p, int v)
{
    atomic_store_explicit(p, v, memory_order_relaxed);
}

static void tune_set_uint(_Atomic unsigned *p, unsigned v)
{
    atomic_store_explicit(p, v, memory_order_relaxed);
}

#if WC3_PAR_LAYOUT_DEBUG
static unsigned env_u(const char *name, unsigned fallback, unsigned maximum)
{
    const char *s = getenv(name);
    if (!s || !*s) return fallback;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || v > maximum) return fallback;
    return (unsigned)v;
}
#endif

static int env_off(const char *name)
{
    const char *s = getenv(name);
    if (!s || !*s) return 0;
    if (!strcmp(s, "0") || !strcmp(s, "off") || !strcmp(s, "false") ||
        !strcmp(s, "OFF") || !strcmp(s, "FALSE"))
        return 1;
    return 0;
}

#if WC3_PAR_LAYOUT_DEBUG
static int env_on(const char *name)
{
    const char *s = getenv(name);
    if (!s || !*s) return 0;
    return !env_off(name);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF
/* Per-call diagnostic counters read guest memory and add a branch to every
 * vertex/triangle batch.  They are useful for coverage, but they also perturb
 * an A/B run.  WC3_PERF_NOTES=0 removes them without changing the parallel
 * path; the default stays on so an existing PERF run keeps its coverage
 * lines. */
static int g_perf_notes = 1;
static int g_perf_notes_env_ready;
static int perf_notes_enabled(void)
{
    if (!g_perf_notes_env_ready) {
        g_perf_notes_env_ready = 1;
        g_perf_notes = !env_off("WC3_PERF_NOTES");
    }
    return g_perf_notes;
}
#endif

/* Read the CPUs this process may actually run on.  _SC_NPROCESSORS_ONLN
 * counts online CPUs for the whole device, not the cpuset attached to the app;
 * using it can create more workers than the scheduler will ever run.
 *
 * Query the thread-group leader (getpid()), not the calling thread (pid 0):
 * the game main thread is pinned to one selected core, and filtering the
 * worker list through that one-core mask would collapse a multi-core
 * selection to a single worker.  The leader is not pinned by the game. */
static int read_allowed_cpu_mask(unsigned long long *out)
{
#if defined(__NR_sched_getaffinity)
    unsigned char mask[128];
    memset(mask, 0, sizeof mask);
    if (syscall(__NR_sched_getaffinity, getpid(), sizeof mask, mask) == 0) {
        unsigned long long set = 0;
        for (unsigned i = 0; i < 64u; i++) {
            if (mask[i >> 3] & (1u << (i & 7u)))
                set |= 1ull << i;
        }
        if (set) {
            *out = set;
            return 1;
        }
    }
#else
    (void)out;
#endif
    return 0;
}

static unsigned allowed_cpu_count(void)
{
    unsigned long long set = 0;
    if (read_allowed_cpu_mask(&set)) {
        unsigned n = 0;
        for (unsigned i = 0; i < 64u; i++)
            n += (unsigned)((set >> i) & 1u);
        if (n) return n;
    }

    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) return 1;
    if ((unsigned long)n > UINT_MAX) return UINT_MAX;
    return (unsigned)n;
}

static unsigned auto_worker_count(void)
{
    /* One worker per CPU the process is allowed to use.  The caller blocks
     * inside run_batch while the batch runs, so the workers are the only
     * raycast consumers during it. */
    return allowed_cpu_count();
}

/* Parse the product core list ("0,2,4").  Invalid entries and duplicates are
 * ignored; the caller filters the result against the live cpuset. */
static unsigned parse_worker_cpu_list(const char *text, int *out, unsigned max)
{
    unsigned count = 0;
    const char *p = text;

    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        if (*p < '0' || *p > '9') {
            while (*p && *p != ',') p++;
            continue;
        }

        unsigned value = 0;
        while (*p >= '0' && *p <= '9') {
            if (value <= WC3_PARALLEL_MAX_WORKERS)
                value = value * 10u + (unsigned)(*p - '0');
            p++;
        }
        if (value < WC3_PARALLEL_MAX_WORKERS) {
            int duplicate = 0;
            for (unsigned i = 0; i < count; i++) {
                if (out[i] == (int)value) {
                    duplicate = 1;
                    break;
                }
            }
            if (!duplicate && count < max) out[count++] = (int)value;
        }
        while (*p && *p != ',') p++;
    }
    return count;
}

/* The active set is a prefix of the pool, so the product list must be ordered
 * fastest-to-slowest: the fastest selected cores run the worker chunks and the
 * slowest active core, not the slowest selected core, owns the critical path.
 * The caller's core is last and outside the active set.  If an external list
 * did not put WC3_MAIN_CPU last, move it there without disturbing the relative
 * order of the remaining cores.  A main CPU outside the worker list needs no
 * change because no worker is pinned to it. */

#endif /* WC3_HLE_ANDROID_PARALLEL_RAYCAST_TUNING_H */

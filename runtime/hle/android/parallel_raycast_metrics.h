/* Debug metrics formatting and phase statistics for parallel_raycast.c.
 * Moved verbatim out of parallel_raycast.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_PARALLEL_RAYCAST_METRICS_H
#define WC3_HLE_ANDROID_PARALLEL_RAYCAST_METRICS_H

static void reserve_main_cpu_last(void)
{
    if (g_worker_cpu_count < 2u) return;
    const char *value = getenv("WC3_MAIN_CPU");
    if (!value || !*value) return;

    char *end = NULL;
    long cpu = strtol(value, &end, 10);
    if (!end || end == value || *end != '\0' || cpu < 0 || cpu >= 64)
        return;

    unsigned pos = g_worker_cpu_count;
    for (unsigned i = 0; i < g_worker_cpu_count; i++) {
        if (g_worker_cpu[i] == (int)cpu) {
            pos = i;
            break;
        }
    }
    if (pos >= g_worker_cpu_count || pos == g_worker_cpu_count - 1u)
        return;

    int main_cpu = g_worker_cpu[pos];
    for (unsigned i = pos; i + 1u < g_worker_cpu_count; i++)
        g_worker_cpu[i] = g_worker_cpu[i + 1u];
    g_worker_cpu[g_worker_cpu_count - 1u] = main_cpu;
#if WC3_PAR_LAYOUT_DEBUG
    fprintf(stderr,
            "[parallel] main cpu %ld moved to the last pool slot; "
            "the last pool slot is never in the active set\n", cpu);
#endif
}

#if WC3_DEBUG && WC3_DEBUG_PERF
static unsigned perf_batch_bucket(uint32_t total)
{
    if (total < 64u) return 0;
    if (total < 128u) return 1;
    if (total < 256u) return 2;
    if (total < 512u) return 3;
    if (total < 1024u) return 4;
    return 5;
}

static unsigned ray_total_bucket(uint32_t total)
{
    if (total == 0u) return 0;
    if (total == 1u) return 1;
    if (total < 4u) return 2;
    if (total < 8u) return 3;
    if (total < 16u) return 4;
    if (total < 32u) return 5;
    if (total < 64u) return 6;
    if (total < 128u) return 7;
    if (total < 256u) return 8;
    if (total < 512u) return 9;
    if (total < 1024u) return 10;
    return 11;
}

static void ray_note_total(uint32_t total)
{
    if (!perf_notes_enabled()) return;
    /* One in four calls is enough for a stable shape and keeps the sampled
     * overhead below the normal stats cadence. */
    if ((g_calls & 3u) != 0u) return;
    g_ray_total_samples++;
    g_ray_total_sum += total;
    if (total > g_ray_total_max) g_ray_total_max = total;
    g_ray_total_hist[ray_total_bucket(total)]++;
}

static unsigned perf_chunk_bucket(unsigned chunks)
{
    return chunks < 9u ? chunks : 8u;
}

static void maybe_print_kind_stats(unsigned kind)
{
    KindPerf *p = &g_kind_perf[kind];
    if (!tune_int(&g_tune.stats)) return;

    unsigned every = tune_uint(&g_tune.stats_every);
    if (!every) every = RAY_STATS_DEFAULT;
    if (p->calls - p->last_calls < every) return;

    unsigned long long calls = p->calls - p->last_calls;
    unsigned long long parallel = p->parallel - p->last_parallel;
    unsigned long long fallback = p->fallback - p->last_fallback;
    unsigned long long parallel_ns = p->parallel_ns - p->last_parallel_ns;
    unsigned long long avg_us =
        parallel ? parallel_ns / parallel / 1000ull : 0;
    unsigned long long avg_total = calls ? p->total_sum / p->calls : 0;
    unsigned long long avg_chunks = calls ? p->chunks_sum / p->calls : 0;
    const char *name = kind == KIND_PERF_VERTEX ? "vertex" : "triangle";

    fprintf(stderr,
            "[perf] %s +%llu calls: parallel=%llu fallback=%llu "
            "avg=%lluus avg_total=%llu avg_chunks=%llu "
            "batch=[%u,%u,%u,%u,%u,%u] chunks=[%u,%u,%u,%u,%u,%u,%u,%u,%u]\n",
            name, calls, parallel, fallback, avg_us, avg_total, avg_chunks,
            p->hist_batch[0], p->hist_batch[1], p->hist_batch[2],
            p->hist_batch[3], p->hist_batch[4], p->hist_batch[5],
            p->hist_chunks[0], p->hist_chunks[1], p->hist_chunks[2],
            p->hist_chunks[3], p->hist_chunks[4], p->hist_chunks[5],
            p->hist_chunks[6], p->hist_chunks[7], p->hist_chunks[8]);

    p->last_calls = p->calls;
    p->last_parallel = p->parallel;
    p->last_fallback = p->fallback;
    p->last_parallel_ns = p->parallel_ns;
}

static void perf_note_kind(unsigned kind, uint32_t total, unsigned chunks,
                           int pooled, uint64_t elapsed_ns)
{
    if (!perf_notes_enabled()) return;
    KindPerf *p = &g_kind_perf[kind];
    p->calls++;
    if (pooled) {
        p->parallel++;
        p->parallel_ns += elapsed_ns;
    } else {
        p->fallback++;
    }
    p->total_sum += total;
    p->chunks_sum += chunks;
    p->hist_batch[perf_batch_bucket(total)]++;
    p->hist_chunks[perf_chunk_bucket(chunks)]++;
    maybe_print_kind_stats(kind);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF
/* Guard-reason counter for the generic vertex path.
 *
 * L_6F141680 sends every flags==0 batch through the stream setup to
 * L_6F1419D4 (mode 0) or L_6F1417F0 (mode 1).  Both entries call
 * wc3_parallel_vertex_try(); with many candidate batches in a real match and
 * a 1024-call perf print cadence, a missing [perf] vertex line means no
 * meaningful number of them reached perf_note_kind, not that the loops were
 * never reached.
 * This counter names the rejecting check without changing CPU state, guest
 * memory or the validation policy.  It is compiled only into a PERF build;
 * release has no counter and no call. */
enum {
    VG_LOW = 0,
    VG_HIGH,
    VG_BYPASS,
    VG_DISABLED,
    VG_BAD_KIND,
    VG_INIT_ACTIVE,
    VG_READY,
    VG_SLOW_DISABLED,
    VG_FRAME,
    VG_OBJ,
    VG_MODE,
    VG_SLOT,
    VG_SRC0,
    VG_SRC1,
    VG_SRC2,
    VG_SRC3,
    VG_SRC4,
    VG_PM,
    VG_DUMMY_FRAME,
    VG_DUMMY_ALIAS,
    VG_OUT_SPAN,
    VG_OUT_FRAME,
    VG_OVERLAP,
    VG_CHUNKS,
    VG_CHUNKS_ONE,
    VG_RUN,
    VG_COUNT
};
static unsigned long long g_vertex_guard[VG_COUNT];
static unsigned long long g_vertex_guard_calls;
static unsigned long long g_vertex_guard_last_print;
static unsigned g_vertex_guard_every = 65536u;
static int g_vertex_guard_print = 1;
static int g_vertex_guard_env_ready;

static void vertex_guard_note(unsigned reason)
{
    if (!perf_notes_enabled()) return;
    if (!g_vertex_guard_env_ready) {
        g_vertex_guard_env_ready = 1;
        const char *s = getenv("WC3_VERTEX_STATS");
        g_vertex_guard_print = (s && *s) ? env_on("WC3_VERTEX_STATS") : 1;
        g_vertex_guard_every =
            env_u("WC3_VERTEX_STATS_EVERY", 65536u, UINT_MAX);
        if (!g_vertex_guard_every) g_vertex_guard_every = 65536u;
    }
    if (reason >= VG_COUNT) return;
    g_vertex_guard_calls++;
    g_vertex_guard[reason]++;
    if (!g_vertex_guard_print) return;
    if (g_vertex_guard_calls - g_vertex_guard_last_print <
        g_vertex_guard_every)
        return;
    g_vertex_guard_last_print = g_vertex_guard_calls;
    fprintf(stderr,
            "[vertex-guard] calls=%llu thr=%u minc=%u low=%llu high=%llu "
            "bypass=%llu disabled=%llu kind=%llu init=%llu ready=%llu "
            "slow_disabled=%llu frame=%llu obj=%llu mode=%llu slot=%llu "
            "src0=%llu src1=%llu src2=%llu src3=%llu src4=%llu pm=%llu "
            "dummy=%llu alias=%llu span=%llu out_frame=%llu overlap=%llu "
            "chunks=%llu chunks_one=%llu run=%llu\n",
            g_vertex_guard_calls,
            par_gate_u(&g_vertex_threshold), par_gate_u(&g_vertex_min_chunk),
            g_vertex_guard[VG_LOW], g_vertex_guard[VG_HIGH],
            g_vertex_guard[VG_BYPASS], g_vertex_guard[VG_DISABLED],
            g_vertex_guard[VG_BAD_KIND], g_vertex_guard[VG_INIT_ACTIVE],
            g_vertex_guard[VG_READY], g_vertex_guard[VG_SLOW_DISABLED],
            g_vertex_guard[VG_FRAME], g_vertex_guard[VG_OBJ],
            g_vertex_guard[VG_MODE], g_vertex_guard[VG_SLOT],
            g_vertex_guard[VG_SRC0], g_vertex_guard[VG_SRC1],
            g_vertex_guard[VG_SRC2], g_vertex_guard[VG_SRC3],
            g_vertex_guard[VG_SRC4], g_vertex_guard[VG_PM],
            g_vertex_guard[VG_DUMMY_FRAME], g_vertex_guard[VG_DUMMY_ALIAS],
            g_vertex_guard[VG_OUT_SPAN], g_vertex_guard[VG_OUT_FRAME],
            g_vertex_guard[VG_OVERLAP], g_vertex_guard[VG_CHUNKS],
            g_vertex_guard[VG_CHUNKS_ONE], g_vertex_guard[VG_RUN]);
}
static int vertex_guard_fail(unsigned reason)
{
    vertex_guard_note(reason);
    return 0;
}
# define WC3_VERTEX_GUARD_FAIL(reason) \
    do { return vertex_guard_fail(reason); } while (0)
# define WC3_VERTEX_GUARD_NOTE(reason) vertex_guard_note(reason)
#else
# define WC3_VERTEX_GUARD_FAIL(reason) do { return 0; } while (0)
# define WC3_VERTEX_GUARD_NOTE(reason) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_PERF
/* Dispatch-decision counter for L_6F141680, the vertex batch setup.
 *
 * The post-lift pass inserts one call after `this` and `dest` are loaded and
 * before the first format test.  The counter only reads the incoming object
 * and the vertex block; it does not change the CPU or guest memory.  The
 * reason order matches the generated branch order exactly, so the reason
 * buckets sum to the number of setup calls.
 *
 * WC3_VERTEX_STATS=0 disables the periodic line; WC3_VERTEX_STATS_EVERY sets
 * the cadence.  A PERF build defaults the line on: the counter exists to
 * answer whether the format-2 fast loops run in an active match, and asking
 * for a profiled build and then forgetting the env is not useful.
 *
 * The per-branch count histograms answer the threshold question directly:
 * a CF0/BD0/AD0 branch that is selected only for tiny batches cannot pay for
 * a chunk split.  All state is caller-thread-only, like the raycast and kind
 * counters above. */
enum {
    VERTEX_DISPATCH_CF0 = 0,
    VERTEX_DISPATCH_BD0,
    VERTEX_DISPATCH_AD0,
    VERTEX_DISPATCH_GEN_FLAGS,
    VERTEX_DISPATCH_GEN_STREAM,
    VERTEX_DISPATCH_GEN_STRIDES,
    VERTEX_DISPATCH_GEN_ALIGN,
    VERTEX_DISPATCH_GEN_MODE,
    VERTEX_DISPATCH_GEN_MODE1,
    VERTEX_DISPATCH_REASON_COUNT
};

static unsigned long long g_dispatch_calls;
static unsigned long long g_dispatch_reason[VERTEX_DISPATCH_REASON_COUNT];
static unsigned long long g_dispatch_mode[3];
static unsigned long long g_dispatch_bit2;
static unsigned long long g_dispatch_stream2;
static unsigned long long g_dispatch_strides_ok;
static unsigned long long g_dispatch_align_ok;
static unsigned long long g_dispatch_index1;
/* Four work-kind rows: CF0, BD0, AD0, generic.  The eight columns are the
 * count buckets below. */
static unsigned long long g_dispatch_branch_count[4][8];
static unsigned long long g_dispatch_last_print;
static int g_dispatch_env_ready;
static int g_dispatch_print;
static unsigned g_dispatch_every = RAY_STATS_DEFAULT;

static unsigned dispatch_count_bucket(uint32_t n)
{
    if (n == 0u) return 0;
    if (n < 4u) return 1;
    if (n < 16u) return 2;
    if (n < 64u) return 3;
    if (n < 256u) return 4;
    if (n < 512u) return 5;
    if (n < 1024u) return 6;
    return 7;
}

static void dispatch_load_env(void)
{
    if (g_dispatch_env_ready) return;
    g_dispatch_env_ready = 1;
    const char *s = getenv("WC3_VERTEX_STATS");
    g_dispatch_print = (s && *s) ? env_on("WC3_VERTEX_STATS") : 1;
    unsigned every = env_u("WC3_VERTEX_STATS_EVERY", RAY_STATS_DEFAULT,
                           RAY_STATS_EVERY_MAX);
    if (!every) every = RAY_STATS_DEFAULT;
    g_dispatch_every = every;
}

void wc3_vertex_dispatch_note(const CPU *c)
{
    unsigned reason;
    uint32_t obj, flags, mode, stream, count, dest;
    uint32_t stride0, stride1, stride3, index_stride;
    unsigned bucket;

    if (!perf_notes_enabled()) return;
    if (!c) return;
    dispatch_load_env();

    if (!hle_android_guest_ok(c->ebp - 4u, 4u)) return;
    obj = rd32(c->ebp - 4u);
    if (!obj || !hle_android_guest_ok(obj, 0x22Cu)) return;

    flags = rd32(obj + 0x90u);
    mode = rd32(obj + 0x224u);
    stream = rd32(obj + 0x228u);
    dest = c->ebx;
    count = rd32(GVA(WC3_VERTEX_GLOBAL_FIRST));
    stride0 = rd32(GVA(0x6FD53940u));
    stride1 = rd32(GVA(0x6FD53948u));
    stride3 = rd32(GVA(0x6FD53964u));
    index_stride = rd32(GVA(0x6FD53958u));

    if (!(flags & 6u)) reason = VERTEX_DISPATCH_GEN_FLAGS;
    else if (stream != 2u) reason = VERTEX_DISPATCH_GEN_STREAM;
    else if (stride0 != 12u || stride1 != 12u || stride3 != 8u)
        reason = VERTEX_DISPATCH_GEN_STRIDES;
    else if (dest & 0xFu) reason = VERTEX_DISPATCH_GEN_ALIGN;
    else if (mode == 0u)
        reason = (flags & 4u) ? VERTEX_DISPATCH_BD0 : VERTEX_DISPATCH_AD0;
    else if (mode == 1u)
        reason = (flags & 4u) ? VERTEX_DISPATCH_CF0
                              : VERTEX_DISPATCH_GEN_MODE1;
    else
        reason = VERTEX_DISPATCH_GEN_MODE;

    bucket = dispatch_count_bucket(count);
    g_dispatch_calls++;
    g_dispatch_reason[reason]++;
    g_dispatch_mode[mode < 2u ? mode : 2u]++;
    g_dispatch_bit2 += (flags & 4u) != 0u;
    g_dispatch_stream2 += stream == 2u;
    g_dispatch_strides_ok += stride0 == 12u && stride1 == 12u &&
                             stride3 == 8u;
    g_dispatch_align_ok += (dest & 0xFu) == 0u;
    g_dispatch_index1 += index_stride == 1u;
    g_dispatch_branch_count[reason <= VERTEX_DISPATCH_AD0 ? reason : 3u]
                           [bucket]++;

    if (!g_dispatch_print) return;
    if (g_dispatch_calls - g_dispatch_last_print < g_dispatch_every) return;
    g_dispatch_last_print = g_dispatch_calls;
    fprintf(stderr,
            "[vertex-dispatch] total=%llu cf0=%llu bd0=%llu ad0=%llu "
            "gen_flags=%llu gen_stream=%llu gen_strides=%llu "
            "gen_align=%llu gen_mode=%llu gen_mode1=%llu "
            "mode0=%llu mode1=%llu modeX=%llu bit2=%llu stream2=%llu "
            "strides_ok=%llu align_ok=%llu index1=%llu "
            "cf0_n=[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu] "
            "bd0_n=[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu] "
            "ad0_n=[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu] "
            "gen_n=[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu]\n",
            g_dispatch_calls,
            g_dispatch_reason[VERTEX_DISPATCH_CF0],
            g_dispatch_reason[VERTEX_DISPATCH_BD0],
            g_dispatch_reason[VERTEX_DISPATCH_AD0],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_FLAGS],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_STREAM],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_STRIDES],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_ALIGN],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_MODE],
            g_dispatch_reason[VERTEX_DISPATCH_GEN_MODE1],
            g_dispatch_mode[0], g_dispatch_mode[1], g_dispatch_mode[2],
            g_dispatch_bit2, g_dispatch_stream2,
            g_dispatch_strides_ok, g_dispatch_align_ok, g_dispatch_index1,
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][0],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][1],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][2],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][3],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][4],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][5],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][6],
            g_dispatch_branch_count[VERTEX_DISPATCH_CF0][7],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][0],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][1],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][2],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][3],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][4],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][5],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][6],
            g_dispatch_branch_count[VERTEX_DISPATCH_BD0][7],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][0],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][1],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][2],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][3],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][4],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][5],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][6],
            g_dispatch_branch_count[VERTEX_DISPATCH_AD0][7],
            g_dispatch_branch_count[3][0], g_dispatch_branch_count[3][1],
            g_dispatch_branch_count[3][2], g_dispatch_branch_count[3][3],
            g_dispatch_branch_count[3][4], g_dispatch_branch_count[3][5],
            g_dispatch_branch_count[3][6], g_dispatch_branch_count[3][7]);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
static int parse_bool(const char *s, int *out)
{
    if (!s) return 0;
    if (!strcmp(s, "1") || !strcmp(s, "on") || !strcmp(s, "true") ||
        !strcmp(s, "ON") || !strcmp(s, "TRUE")) {
        *out = 1;
        return 1;
    }
    if (!strcmp(s, "0") || !strcmp(s, "off") || !strcmp(s, "false") ||
        !strcmp(s, "OFF") || !strcmp(s, "FALSE")) {
        *out = 0;
        return 1;
    }
    return 0;
}
#endif

#if WC3_PAR_LAYOUT_DEBUG
static int parse_uint(const char *s, unsigned *out)
{
    if (!s || !*s) return 0;
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || *end != '\0' || errno == ERANGE || v > UINT_MAX)
        return 0;
    *out = (unsigned)v;
    return 1;
}
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
static unsigned clamp_uint(unsigned v, unsigned lo, unsigned hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void recompute_auto_threshold(void)
{
    if (!g_threshold_auto) return;
    unsigned chunks = tune_uint(&g_tune.chunk_limit);
    if (chunks == 0) chunks = g_workers ? g_workers : auto_worker_count();
    uint64_t threshold = (uint64_t)chunks * RAY_AUTO_THRESHOLD_CHUNK;
    uint64_t floor = (uint64_t)tune_uint(&g_tune.min_chunk) * 2u;
    if (threshold < floor) threshold = floor;
    if (threshold > RAY_MAX_THRESHOLD) threshold = RAY_MAX_THRESHOLD;
    tune_set_uint(&g_tune.threshold, (unsigned)threshold);
}

static void init_tune_path(void)
{
    const char *dir = getenv("WC3_DATA_DIR");
    if (dir && *dir)
        snprintf(g_tune_path, sizeof g_tune_path, "%s/raycast.cfg", dir);
    else
        snprintf(g_tune_path, sizeof g_tune_path, "raycast.cfg");
    g_tune_path_ready = 1;
}

static void log_tuning(const char *why)
{
    unsigned chunks = tune_uint(&g_tune.chunk_limit);
    fprintf(stderr,
            "[raycast] tune %s: enabled=%d threshold=%u%s chunks=%u%s "
            "min_chunk=%u stack_zero=%u copy=%u verify=%d stats=%d "
            "timing=%d spin_us=%u main_spin_us=%u cpu_mask=0x%X "
            "stats_every=%u workers=%u\n",
            why,
            tune_int(&g_tune.enabled),
            tune_uint(&g_tune.threshold),
            g_threshold_auto ? "(auto)" : "",
            chunks,
            chunks ? "" : "(auto)",
            tune_uint(&g_tune.min_chunk),
            tune_uint(&g_tune.stack_zero),
            tune_uint(&g_tune.container_copy),
            tune_int(&g_tune.verify),
            tune_int(&g_tune.stats),
            tune_int(&g_tune.timing),
            tune_uint(&g_tune.spin_us),
            tune_uint(&g_tune.main_spin_us),
            tune_uint(&g_tune.worker_cpu_mask),
            tune_uint(&g_tune.stats_every),
            g_workers);
}

static void apply_tuning_key(const char *key, const char *value)
{
    unsigned u;
    int b;

    if (!strcmp(key, "enabled")) {
        if (parse_bool(value, &b)) tune_set_int(&g_tune.enabled, b);
        return;
    }
    if (!strcmp(key, "threshold")) {
        if (!strcmp(value, "auto")) {
            g_threshold_auto = 1;
        } else if (parse_uint(value, &u) && u <= RAY_MAX_THRESHOLD) {
            g_threshold_auto = 0;
            tune_set_uint(&g_tune.threshold, u);
        }
        return;
    }
    if (!strcmp(key, "chunks")) {
        if (!strcmp(value, "auto")) {
            tune_set_uint(&g_tune.chunk_limit, 0);
        } else if (parse_uint(value, &u)) {
            if (u == 0) {
                tune_set_uint(&g_tune.chunk_limit, 0);
            } else {
                if (g_workers && u > g_workers) u = g_workers;
                tune_set_uint(&g_tune.chunk_limit, u);
            }
        }
        return;
    }
    if (!strcmp(key, "min_chunk")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.min_chunk, clamp_uint(u, 1u, 4096u));
        return;
    }
    if (!strcmp(key, "stack_zero")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.stack_zero,
                          clamp_uint(u, RAY_STACK_ZERO_MIN,
                                     RAY_STACK_ZERO_MAX));
        return;
    }
    if (!strcmp(key, "container_copy")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.container_copy,
                          clamp_uint(u, RAY_CONTAINER_MIN_COPY,
                                     RAY_CONTAINER_COPY));
        return;
    }
    if (!strcmp(key, "verify")) {
        if (parse_bool(value, &b)) tune_set_int(&g_tune.verify, b);
        return;
    }
    if (!strcmp(key, "stats")) {
        if (parse_bool(value, &b)) tune_set_int(&g_tune.stats, b);
        return;
    }
    if (!strcmp(key, "timing")) {
        if (parse_bool(value, &b)) tune_set_int(&g_tune.timing, b);
        return;
    }
    if (!strcmp(key, "spin_us")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.spin_us, clamp_uint(u, 0u, 10000u));
        return;
    }
    if (!strcmp(key, "main_spin_us")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.main_spin_us,
                          clamp_uint(u, 0u, 1000000u));
        return;
    }
    if (!strcmp(key, "worker_cpu_mask")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.worker_cpu_mask, u);
        return;
    }
    if (!strcmp(key, "stats_every")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.stats_every,
                          clamp_uint(u, 1u, RAY_STATS_EVERY_MAX));
        return;
    }
    fprintf(stderr, "[raycast] tune: unknown key '%s'\n", key);
}

static void parse_tuning_text(const char *text)
{
    const char *p = text;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        if (*p == '#' || *p == ';') {
            while (*p && *p != '\n') p++;
            continue;
        }

        char key[64];
        size_t kn = 0;
        while (*p && *p != '=' && *p != ' ' && *p != '\t' &&
               *p != '\r' && *p != '\n') {
            if (kn + 1u < sizeof key) key[kn++] = *p;
            p++;
        }
        key[kn] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') {
            while (*p && *p != '\n') p++;
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') p++;

        char value[64];
        size_t vn = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            if (vn + 1u < sizeof value) value[vn++] = *p;
            p++;
        }
        value[vn] = '\0';
        if (kn)
            apply_tuning_key(key, value);
    }
    recompute_auto_threshold();
}

static uint32_t hash_tuning_text(const char *text)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

static int load_tuning_file(int log)
{
    if (!g_tune_file_enabled) return 0;
    if (!g_tune_path_ready) init_tune_path();

    FILE *f = fopen(g_tune_path, "r");
    if (!f) {
        if (log && !g_tune_missing_logged) {
            fprintf(stderr, "[raycast] tune: no %s (create it to tune live)\n",
                    g_tune_path);
            g_tune_missing_logged = 1;
        }
        return 0;
    }

    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1u, f);
    fclose(f);
    buf[n] = '\0';

    uint32_t hash = hash_tuning_text(buf);
    if (hash == g_tune_hash) return 0;
    g_tune_hash = hash;
    g_tune_missing_logged = 0;
    parse_tuning_text(buf);
    if (log) log_tuning("reload");
    return 1;
}

static void maybe_reload_tuning(void)
{
    load_tuning_file(1);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_PARALLEL
/* ------------------------------------------------------------------ */
/* Live parallel tuner (debug-only).                                   */
/*                                                                     */
/* A detached thread polls <dir>/parallel.cfg, applies key=value pairs  */
/* to the atomic layout gates, and writes <dir>/parallel.metrics with   */
/* the efficiency snapshot.  It never takes g_submit_lock and never     */
/* touches a guest CPU, so the lock invariant is unchanged.  Release    */
/* compiles none of this.                                               */
/* ------------------------------------------------------------------ */

#define PAR_TUNE_PATH_MAX RAY_TUNE_PATH_MAX
#define PAR_REPORT_POLLS 10u   /* stderr [parallel-eff] cadence at 200 ms */

typedef struct ParEff {
    _Atomic unsigned long long main_wait_ns;
    _Atomic unsigned long long worker_busy_ns;
    _Atomic unsigned long long par_calls;
    _Atomic unsigned long long par_items;
    _Atomic unsigned long long par_ns;
    _Atomic unsigned long long seq_calls;
    _Atomic unsigned long long seq_items;
    _Atomic unsigned long long seq_ns;
    _Atomic unsigned long long ray_par_calls;
    _Atomic unsigned long long ray_par_items;
    _Atomic unsigned long long ray_par_ns;
    _Atomic unsigned long long chunks_sum;
    _Atomic unsigned long long phase_applies;
    _Atomic unsigned long long phase_items;
    _Atomic unsigned long long phase_par_runs;
    _Atomic unsigned long long phase_seq_runs;
    _Atomic unsigned long long phase_seq_ns;
    _Atomic unsigned long long phase_apply_ns;
    _Atomic unsigned long long phase_run_ns;
    _Atomic unsigned long long phase_wake_ns;
    _Atomic unsigned long long phase_join_ns;
    _Atomic unsigned long long phase_slice_ns;
    _Atomic unsigned long long phase_chunks_sum;
    _Atomic unsigned long long phase_shadow_flushes;
    _Atomic unsigned long long phase_shadow_mismatches;
    _Atomic unsigned long long phase_shadow_seq_ns;
    _Atomic unsigned long long phase_shadow_par_ns;
} ParEff;

static ParEff g_eff;

static _Atomic int g_par_report = 1;
static _Atomic int g_par_dump;
static _Atomic unsigned g_par_poll_ms = 200;
static _Atomic int g_par_ab;
static _Atomic unsigned g_par_ab_frames = 10;

static char g_par_cfg_path[PAR_TUNE_PATH_MAX];
static char g_par_alt_path[PAR_TUNE_PATH_MAX];
static char g_par_metrics_path[PAR_TUNE_PATH_MAX];
static int g_par_paths_ready;
static uint32_t g_par_cfg_hash;
static uint32_t g_par_alt_hash;
static int g_par_tuner_started;

/* Plain snapshot for the A/B baselines. */
typedef struct ParEffSnap {
    unsigned long long main_wait_ns;
    unsigned long long worker_busy_ns;
    unsigned long long par_calls;
    unsigned long long par_items;
    unsigned long long par_ns;
    unsigned long long seq_calls;
    unsigned long long seq_items;
    unsigned long long seq_ns;
    unsigned long long ray_par_calls;
    unsigned long long ray_par_items;
    unsigned long long ray_par_ns;
    unsigned long long chunks_sum;
    unsigned long long phase_applies;
    unsigned long long phase_items;
    unsigned long long phase_par_runs;
    unsigned long long phase_seq_runs;
    unsigned long long phase_seq_ns;
    unsigned long long phase_apply_ns;
    unsigned long long phase_run_ns;
    unsigned long long phase_wake_ns;
    unsigned long long phase_join_ns;
    unsigned long long phase_slice_ns;
    unsigned long long phase_chunks_sum;
    unsigned long long phase_shadow_flushes;
    unsigned long long phase_shadow_mismatches;
    unsigned long long phase_shadow_seq_ns;
    unsigned long long phase_shadow_par_ns;
} ParEffSnap;

static void par_eff_snapshot(ParEffSnap *o)
{
    o->main_wait_ns =
        atomic_load_explicit(&g_eff.main_wait_ns, memory_order_relaxed);
    o->worker_busy_ns =
        atomic_load_explicit(&g_eff.worker_busy_ns, memory_order_relaxed);
    o->par_calls =
        atomic_load_explicit(&g_eff.par_calls, memory_order_relaxed);
    o->par_items =
        atomic_load_explicit(&g_eff.par_items, memory_order_relaxed);
    o->par_ns = atomic_load_explicit(&g_eff.par_ns, memory_order_relaxed);
    o->seq_calls =
        atomic_load_explicit(&g_eff.seq_calls, memory_order_relaxed);
    o->seq_items =
        atomic_load_explicit(&g_eff.seq_items, memory_order_relaxed);
    o->seq_ns = atomic_load_explicit(&g_eff.seq_ns, memory_order_relaxed);
    o->ray_par_calls =
        atomic_load_explicit(&g_eff.ray_par_calls, memory_order_relaxed);
    o->ray_par_items =
        atomic_load_explicit(&g_eff.ray_par_items, memory_order_relaxed);
    o->ray_par_ns =
        atomic_load_explicit(&g_eff.ray_par_ns, memory_order_relaxed);
    o->chunks_sum =
        atomic_load_explicit(&g_eff.chunks_sum, memory_order_relaxed);
    o->phase_applies =
        atomic_load_explicit(&g_eff.phase_applies, memory_order_relaxed);
    o->phase_items =
        atomic_load_explicit(&g_eff.phase_items, memory_order_relaxed);
    o->phase_par_runs =
        atomic_load_explicit(&g_eff.phase_par_runs, memory_order_relaxed);
    o->phase_seq_runs =
        atomic_load_explicit(&g_eff.phase_seq_runs, memory_order_relaxed);
    o->phase_seq_ns =
        atomic_load_explicit(&g_eff.phase_seq_ns, memory_order_relaxed);
    o->phase_apply_ns =
        atomic_load_explicit(&g_eff.phase_apply_ns, memory_order_relaxed);
    o->phase_run_ns =
        atomic_load_explicit(&g_eff.phase_run_ns, memory_order_relaxed);
    o->phase_wake_ns =
        atomic_load_explicit(&g_eff.phase_wake_ns, memory_order_relaxed);
    o->phase_join_ns =
        atomic_load_explicit(&g_eff.phase_join_ns, memory_order_relaxed);
    o->phase_slice_ns =
        atomic_load_explicit(&g_eff.phase_slice_ns, memory_order_relaxed);
    o->phase_chunks_sum =
        atomic_load_explicit(&g_eff.phase_chunks_sum, memory_order_relaxed);
    o->phase_shadow_flushes =
        atomic_load_explicit(&g_eff.phase_shadow_flushes,
                             memory_order_relaxed);
    o->phase_shadow_mismatches =
        atomic_load_explicit(&g_eff.phase_shadow_mismatches,
                             memory_order_relaxed);
    o->phase_shadow_seq_ns =
        atomic_load_explicit(&g_eff.phase_shadow_seq_ns,
                             memory_order_relaxed);
    o->phase_shadow_par_ns =
        atomic_load_explicit(&g_eff.phase_shadow_par_ns,
                             memory_order_relaxed);
}

static void par_note_wait(unsigned long long ns)
{
    atomic_fetch_add_explicit(&g_eff.main_wait_ns, ns, memory_order_relaxed);
}

static void par_note_busy(unsigned long long ns)
{
    atomic_fetch_add_explicit(&g_eff.worker_busy_ns, ns, memory_order_relaxed);
}

static void par_note_par(unsigned long long items, unsigned long long ns,
                         unsigned chunks)
{
    atomic_fetch_add_explicit(&g_eff.par_items, items, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.par_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.par_calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.chunks_sum, chunks, memory_order_relaxed);
}

/* Raycast-only parallel counters: the sequential baseline is measured only
 * on the raycast fallback, so the speedup must not mix in vertex/triangle. */
static void par_note_par_ray(unsigned long long items, unsigned long long ns,
                             unsigned chunks)
{
    par_note_par(items, ns, chunks);
    atomic_fetch_add_explicit(&g_eff.ray_par_items, items,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.ray_par_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.ray_par_calls, 1, memory_order_relaxed);
}

static void par_note_seq(unsigned long long items, unsigned long long ns)
{
    atomic_fetch_add_explicit(&g_eff.seq_items, items, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.seq_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.seq_calls, 1, memory_order_relaxed);
}

static void par_note_phase_apply(unsigned long long items,
                                 unsigned long long ns)
{
    atomic_fetch_add_explicit(&g_eff.phase_items, items,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_apply_ns, ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_applies, 1,
                              memory_order_relaxed);
}

static void par_note_phase_par(unsigned chunks, unsigned long long run_ns,
                               unsigned long long wake_ns,
                               unsigned long long join_ns,
                               unsigned long long slice_ns)
{
    atomic_fetch_add_explicit(&g_eff.phase_par_runs, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_chunks_sum, chunks,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_run_ns, run_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_wake_ns, wake_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_join_ns, join_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_slice_ns, slice_ns,
                              memory_order_relaxed);
}

static void par_note_phase_seq(unsigned long long ns)
{
    atomic_fetch_add_explicit(&g_eff.phase_seq_runs, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_seq_ns, ns,
                              memory_order_relaxed);
}

static void par_note_phase_shadow(unsigned long long mismatches,
                                  unsigned long long seq_ns,
                                  unsigned long long par_ns)
{
    atomic_fetch_add_explicit(&g_eff.phase_shadow_flushes, 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_shadow_mismatches, mismatches,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_shadow_seq_ns, seq_ns,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_eff.phase_shadow_par_ns, par_ns,
                              memory_order_relaxed);
}

static unsigned par_clamp_u(unsigned v, unsigned lo, unsigned hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int par_parse_bool(const char *s, int *out)
{
    if (!s) return 0;
    if (!strcmp(s, "1") || !strcmp(s, "on") || !strcmp(s, "true") ||
        !strcmp(s, "ON") || !strcmp(s, "TRUE")) {
        *out = 1;
        return 1;
    }
    if (!strcmp(s, "0") || !strcmp(s, "off") || !strcmp(s, "false") ||
        !strcmp(s, "OFF") || !strcmp(s, "FALSE")) {
        *out = 0;
        return 1;
    }
    return 0;
}

static uint32_t par_hash_text(const char *text)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

/* Apply one live key.  Unknown keys are reported once per reload. */
static void par_apply_key(const char *key, const char *value)
{
    unsigned u;
    int b;

    if (!strcmp(key, "ray_threshold")) {
        if (!strcmp(value, "auto")) {
#if WC3_DEBUG && WC3_DEBUG_HLE
            g_threshold_auto = 1;
            recompute_auto_threshold();
#endif
            return;
        }
        if (parse_uint(value, &u) && u <= RAY_MAX_THRESHOLD) {
            tune_set_uint(&g_tune.threshold, u);
#if WC3_DEBUG && WC3_DEBUG_HLE
            g_threshold_auto = 0;
#endif
        }
        return;
    }
    if (!strcmp(key, "ray_chunks")) {
        if (parse_uint(value, &u)) {
            if (u == 0) {
                tune_set_uint(&g_tune.chunk_limit, 0);
            } else if (g_workers && u > g_workers) {
                tune_set_uint(&g_tune.chunk_limit, g_workers);
            } else {
                tune_set_uint(&g_tune.chunk_limit, u);
            }
        }
        return;
    }
    if (!strcmp(key, "min_chunk")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.min_chunk, par_clamp_u(u, 1u, 4096u));
        return;
    }
    if (!strcmp(key, "stack_zero")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.stack_zero,
                          par_clamp_u(u, RAY_STACK_ZERO_MIN,
                                      RAY_STACK_ZERO_MAX));
        return;
    }
    if (!strcmp(key, "container_copy")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.container_copy,
                          par_clamp_u(u, RAY_CONTAINER_MIN_COPY,
                                      RAY_CONTAINER_COPY));
        return;
    }
    if (!strcmp(key, "vertex_threshold")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_vertex_threshold,
                           par_clamp_u(u, 1u, VERTEX_MAX_COUNT));
        return;
    }
    if (!strcmp(key, "vertex_chunks")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_vertex_chunks,
                           g_workers ? par_clamp_u(u, 0u, g_workers) : u);
        return;
    }
    if (!strcmp(key, "vertex_min_chunk")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_vertex_min_chunk,
                           par_clamp_u(u, 0u, VERTEX_MAX_COUNT));
        return;
    }
    if (!strcmp(key, "triangle_threshold")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_triangle_threshold,
                           par_clamp_u(u, 1u, TRIANGLE_MAX_COUNT));
        return;
    }
    if (!strcmp(key, "triangle_chunks")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_triangle_chunks,
                           g_workers ? par_clamp_u(u, 0u, g_workers) : u);
        return;
    }
    if (!strcmp(key, "triangle_min_chunk")) {
        if (parse_uint(value, &u))
            par_gate_set_u(&g_triangle_min_chunk,
                           par_clamp_u(u, 0u, TRIANGLE_MAX_COUNT));
        return;
    }
    if (!strcmp(key, "main_last")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_main_last, b, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "weighted_split")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_weighted_split, b, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "reject_slow")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_reject_slow, b, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "adaptive")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_main_spin_adaptive, b,
                                  memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "main_spin_us")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.main_spin_us, par_clamp_u(u, 0u, 1000000u));
        return;
    }
    if (!strcmp(key, "worker_spin_us")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.spin_us, par_clamp_u(u, 0u, 10000u));
        return;
    }
    if (!strcmp(key, "worker_cpu_mask")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.worker_cpu_mask, u);
        return;
    }
    if (!strcmp(key, "stats_every")) {
        if (parse_uint(value, &u))
            tune_set_uint(&g_tune.stats_every,
                          par_clamp_u(u, 1u, RAY_STATS_EVERY_MAX));
        return;
    }
    if (!strcmp(key, "phase")) {
        if (par_parse_bool(value, &b))
            phase_live_set_enabled(b);
        return;
    }
    if (!strcmp(key, "phase_shadow")) {
        if (par_parse_bool(value, &b))
            phase_live_set_shadow(b);
        return;
    }
    if (!strcmp(key, "phase_chunks")) {
        if (!strcmp(value, "auto")) {
            phase_live_set_chunks(0u);
        } else if (parse_uint(value, &u)) {
            phase_live_set_chunks(u);
        }
        return;
    }
    if (!strcmp(key, "phase_max")) {
        if (parse_uint(value, &u))
            phase_live_set_max(par_clamp_u(u, 2u, WC3_PHASE_MAX_REQUESTS));
        return;
    }
    if (!strcmp(key, "phase_threshold")) {
        if (parse_uint(value, &u))
            phase_live_set_threshold(
                par_clamp_u(u, 2u, WC3_PHASE_MAX_REQUESTS));
        return;
    }
    if (!strcmp(key, "phase_main_last")) {
        if (par_parse_bool(value, &b))
            phase_live_set_main_last(b);
        return;
    }
    if (!strcmp(key, "phase_weighted")) {
        if (par_parse_bool(value, &b))
            phase_live_set_weighted(b);
        return;
    }
    if (!strcmp(key, "phase_stack_zero")) {
        if (parse_uint(value, &u))
            phase_live_set_stack_zero(
                par_clamp_u(u, RAY_STACK_ZERO_MIN, RAY_STACK_ZERO_MAX));
        return;
    }
    if (!strcmp(key, "phase_spin_us")) {
        if (parse_uint(value, &u))
            phase_live_set_spin_us(par_clamp_u(u, 0u, 1000000u));
        return;
    }
    if (!strcmp(key, "report")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_par_report, b, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "dump")) {
        /* Any non-zero value requests one snapshot.  Incrementing the value
         * (dump=1, dump=2, ...) changes the file hash and requests another. */
        if (parse_uint(value, &u))
            atomic_store_explicit(&g_par_dump, u != 0u, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "tune_poll_ms")) {
        if (parse_uint(value, &u))
            atomic_store_explicit(&g_par_poll_ms,
                                  par_clamp_u(u, 1u, 5000u),
                                  memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "ab")) {
        if (par_parse_bool(value, &b))
            atomic_store_explicit(&g_par_ab, b, memory_order_relaxed);
        return;
    }
    if (!strcmp(key, "ab_frames")) {
        if (parse_uint(value, &u))
            atomic_store_explicit(&g_par_ab_frames,
                                  par_clamp_u(u, 1u, 100000u),
                                  memory_order_relaxed);
        return;
    }
    fprintf(stderr, "[parallel-tune] unknown key '%s'\n", key);
}

static void par_parse_text(const char *text)
{
    const char *p = text;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        if (*p == '#' || *p == ';') {
            while (*p && *p != '\n') p++;
            continue;
        }

        char key[64];
        size_t kn = 0;
        while (*p && *p != '=' && *p != ' ' && *p != '\t' &&
               *p != '\r' && *p != '\n') {
            if (kn + 1u < sizeof key) key[kn++] = *p;
            p++;
        }
        key[kn] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') {
            while (*p && *p != '\n') p++;
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') p++;

        char value[64];
        size_t vn = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            if (vn + 1u < sizeof value) value[vn++] = *p;
            p++;
        }
        value[vn] = '\0';
        if (kn)
            par_apply_key(key, value);
    }
#if WC3_DEBUG && WC3_DEBUG_HLE
    /* The HLE tune file owns the `auto` threshold.  Keep it consistent if a
     * live min_chunk/chunks change arrived through the PARALLEL file. */
    recompute_auto_threshold();
#endif
}

static int par_read_file(const char *path, char *buf, size_t cap,
                         uint32_t *hash)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, cap - 1u, f);
    fclose(f);
    buf[n] = '\0';
    uint32_t h = par_hash_text(buf);
    if (hash && *hash == h) return 0;
    if (hash) *hash = h;
    return 1;
}

static void par_tuner_init_paths(void)
{
    const char *dir = getenv("WC3_DATA_DIR");
    if (dir && *dir) {
        snprintf(g_par_cfg_path, sizeof g_par_cfg_path, "%s/parallel.cfg", dir);
        snprintf(g_par_alt_path, sizeof g_par_alt_path,
                 "%s/parallel_alt.cfg", dir);
        snprintf(g_par_metrics_path, sizeof g_par_metrics_path,
                 "%s/parallel.metrics", dir);
    } else {
        snprintf(g_par_cfg_path, sizeof g_par_cfg_path, "parallel.cfg");
        snprintf(g_par_alt_path, sizeof g_par_alt_path, "parallel_alt.cfg");
        snprintf(g_par_metrics_path, sizeof g_par_metrics_path,
                 "parallel.metrics");
    }
    g_par_paths_ready = 1;
}

static void par_format_metrics(char *buf, size_t cap,
                               const ParEffSnap *cur,
                               const ParEffSnap *base,
                               unsigned long long interval_ns, int side)
{
    unsigned long long d_wait = cur->main_wait_ns - base->main_wait_ns;
    unsigned long long d_busy = cur->worker_busy_ns - base->worker_busy_ns;
    unsigned long long d_par_calls = cur->par_calls - base->par_calls;
    unsigned long long d_par_items = cur->par_items - base->par_items;
    unsigned long long d_par_ns = cur->par_ns - base->par_ns;
    unsigned long long d_seq_calls = cur->seq_calls - base->seq_calls;
    unsigned long long d_seq_items = cur->seq_items - base->seq_items;
    unsigned long long d_seq_ns = cur->seq_ns - base->seq_ns;
    unsigned long long d_ray_calls = cur->ray_par_calls - base->ray_par_calls;
    unsigned long long d_ray_items = cur->ray_par_items - base->ray_par_items;
    unsigned long long d_ray_ns = cur->ray_par_ns - base->ray_par_ns;
    unsigned long long d_chunks = cur->chunks_sum - base->chunks_sum;

    double wait_pct = interval_ns
        ? (double)d_wait * 100.0 / (double)interval_ns : 0.0;
    unsigned workers = g_workers ? g_workers : 1u;
    double util_pct = interval_ns
        ? (double)d_busy * 100.0 / ((double)workers * (double)interval_ns)
        : 0.0;
    unsigned long long par_per_item =
        d_par_items ? d_par_ns / d_par_items : 0ull;
    unsigned long long ray_par_per_item =
        d_ray_items ? d_ray_ns / d_ray_items : 0ull;
    unsigned long long seq_per_item =
        d_seq_items ? d_seq_ns / d_seq_items : 0ull;
    unsigned long long speedup_x100 =
        (ray_par_per_item && seq_per_item)
        ? seq_per_item * 100ull / ray_par_per_item : 0ull;
    double par_avg_us = d_par_calls ? (double)d_par_ns / (double)d_par_calls /
                                      1000.0 : 0.0;
    double ray_avg_us = d_ray_calls ? (double)d_ray_ns / (double)d_ray_calls /
                                      1000.0 : 0.0;
    double seq_avg_us = d_seq_calls ? (double)d_seq_ns / (double)d_seq_calls /
                                      1000.0 : 0.0;
    double chunks_avg = d_par_calls ? (double)d_chunks / (double)d_par_calls
        : 0.0;

    snprintf(buf, cap,
             "side=%c interval_ms=%llu "
             "main_wait_pct=%.1f worker_util_pct=%.1f "
             "par_calls=%llu par_items=%llu par_avg_us=%.1f "
             "par_ns_per_item=%llu chunks_avg=%.2f "
             "ray_par_calls=%llu ray_par_items=%llu ray_par_avg_us=%.1f "
             "ray_par_ns_per_item=%llu "
             "ray_seq_calls=%llu ray_seq_items=%llu ray_seq_avg_us=%.1f "
             "ray_seq_ns_per_item=%llu ray_speedup_x100=%llu",
             side ? 'B' : 'A', interval_ns / 1000000ull,
             wait_pct, util_pct,
             d_par_calls, d_par_items, par_avg_us, par_per_item, chunks_avg,
             d_ray_calls, d_ray_items, ray_avg_us, ray_par_per_item,
             d_seq_calls, d_seq_items, seq_avg_us, seq_per_item,
             speedup_x100);
}

static void par_format_phase_metrics(char *buf, size_t cap,
                                     const ParEffSnap *cur,
                                     const ParEffSnap *base,
                                     unsigned long long interval_ns, int side)
{
    unsigned long long d_applies =
        cur->phase_applies - base->phase_applies;
    unsigned long long d_items = cur->phase_items - base->phase_items;
    unsigned long long d_par_runs =
        cur->phase_par_runs - base->phase_par_runs;
    unsigned long long d_seq_runs =
        cur->phase_seq_runs - base->phase_seq_runs;
    unsigned long long d_apply_ns =
        cur->phase_apply_ns - base->phase_apply_ns;
    unsigned long long d_run_ns = cur->phase_run_ns - base->phase_run_ns;
    unsigned long long d_wake_ns = cur->phase_wake_ns - base->phase_wake_ns;
    unsigned long long d_join_ns = cur->phase_join_ns - base->phase_join_ns;
    unsigned long long d_slice_ns =
        cur->phase_slice_ns - base->phase_slice_ns;
    unsigned long long d_chunks =
        cur->phase_chunks_sum - base->phase_chunks_sum;
    unsigned long long d_seq_ns = cur->phase_seq_ns - base->phase_seq_ns;
    unsigned long long d_shadow_flushes =
        cur->phase_shadow_flushes - base->phase_shadow_flushes;
    unsigned long long d_shadow_mismatches =
        cur->phase_shadow_mismatches - base->phase_shadow_mismatches;
    unsigned long long d_shadow_seq_ns =
        cur->phase_shadow_seq_ns - base->phase_shadow_seq_ns;
    unsigned long long d_shadow_par_ns =
        cur->phase_shadow_par_ns - base->phase_shadow_par_ns;

    double avg_count = d_applies
        ? (double)d_items / (double)d_applies : 0.0;
    double chunks_avg = d_par_runs
        ? (double)d_chunks / (double)d_par_runs : 0.0;
    double apply_avg_us = d_applies
        ? (double)d_apply_ns / (double)d_applies / 1000.0 : 0.0;
    double run_avg_us = d_par_runs
        ? (double)d_run_ns / (double)d_par_runs / 1000.0 : 0.0;
    double wake_avg_us = d_par_runs
        ? (double)d_wake_ns / (double)d_par_runs / 1000.0 : 0.0;
    double join_avg_us = d_par_runs
        ? (double)d_join_ns / (double)d_par_runs / 1000.0 : 0.0;
    double slice_avg_us = d_par_runs
        ? (double)d_slice_ns / (double)d_par_runs / 1000.0 : 0.0;
    double seq_avg_us = d_seq_runs
        ? (double)d_seq_ns / (double)d_seq_runs / 1000.0 : 0.0;
    double shadow_seq_avg_us = d_shadow_flushes
        ? (double)d_shadow_seq_ns / (double)d_shadow_flushes / 1000.0 : 0.0;
    double shadow_par_avg_us = d_shadow_flushes
        ? (double)d_shadow_par_ns / (double)d_shadow_flushes / 1000.0 : 0.0;
    unsigned long long shadow_speedup_x100 =
        d_shadow_par_ns ? d_shadow_seq_ns * 100ull / d_shadow_par_ns : 0ull;

    snprintf(buf, cap,
             "side=%c interval_ms=%llu phase_applies=%llu phase_items=%llu "
             "phase_avg_count=%.1f phase_par_runs=%llu phase_seq_runs=%llu "
             "phase_chunks_avg=%.2f phase_apply_avg_us=%.1f "
             "phase_run_avg_us=%.1f phase_wake_avg_us=%.1f "
             "phase_join_avg_us=%.1f phase_slice_avg_us=%.1f "
             "phase_seq_avg_us=%.1f phase_shadow_flushes=%llu "
             "phase_shadow_mismatches=%llu "
             "phase_shadow_seq_avg_us=%.1f phase_shadow_par_avg_us=%.1f "
             "phase_shadow_speedup_x100=%llu",
             side ? 'B' : 'A', interval_ns / 1000000ull,
             d_applies, d_items, avg_count, d_par_runs, d_seq_runs,
             chunks_avg, apply_avg_us, run_avg_us, wake_avg_us,
             join_avg_us, slice_avg_us, seq_avg_us,
             d_shadow_flushes, d_shadow_mismatches,
             shadow_seq_avg_us, shadow_par_avg_us, shadow_speedup_x100);
}

static void par_emit_metrics(const ParEffSnap *cur, const ParEffSnap *base,
                             unsigned long long interval_ns, int side)
{
    char line[512];
    char phase_line[768];
    par_format_metrics(line, sizeof line, cur, base, interval_ns, side);
    par_format_phase_metrics(phase_line, sizeof phase_line, cur, base,
                             interval_ns, side);

    FILE *f = fopen(g_par_metrics_path, "w");
    if (f) {
        fprintf(f, "%s\n%s\n", line, phase_line);
        fclose(f);
    }
    if (atomic_load_explicit(&g_par_report, memory_order_relaxed)) {
        fprintf(stderr, "[parallel-eff] %s\n", line);
        fprintf(stderr, "[phase-eff] %s\n", phase_line);
    }
}

static void *par_tuner_main(void *arg)
{
    (void)arg;
    char buf[4096];
    unsigned polls = 0;
    int side = 0;
    ParEffSnap report_base, cur;
    unsigned long long report_t0;

    par_tuner_init_paths();
    par_eff_snapshot(&report_base);
    report_t0 = now_ns();

    for (;;) {
        unsigned ms = atomic_load_explicit(&g_par_poll_ms,
                                           memory_order_relaxed);
        if (ms < 1u) ms = 1u;
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = (long)ms * 1000000L;
        (void)nanosleep(&ts, NULL);
        polls++;

        int ab = atomic_load_explicit(&g_par_ab, memory_order_relaxed);
        unsigned long long now = now_ns();
        int old_side = side;
        int side_changed = 0;
        if (ab) {
            unsigned frames = atomic_load_explicit(&g_par_ab_frames,
                                                   memory_order_relaxed);
            if (frames < 1u) frames = 1u;
            if ((polls % frames) == 0u) {
                side ^= 1;
                side_changed = 1;
            }
        } else if (side != 0) {
            side = 0;
            side_changed = 1;
        }
        if (side_changed) {
            /* Close the window of the side that just ended, then start the
             * new side from the current counter values. */
            par_eff_snapshot(&cur);
            par_emit_metrics(&cur, &report_base, now - report_t0, old_side);
            par_eff_snapshot(&report_base);
            report_t0 = now;
        }

        int active_side = ab ? side : 0;
        const char *path = active_side ? g_par_alt_path : g_par_cfg_path;
        uint32_t *hash = active_side ? &g_par_alt_hash : &g_par_cfg_hash;
        if (par_read_file(path, buf, sizeof buf, hash)) {
            par_parse_text(buf);
            fprintf(stderr, "[parallel-tune] applied %s\n", path);
        }

        int dump = atomic_load_explicit(&g_par_dump, memory_order_relaxed);
        int periodic = (polls % PAR_REPORT_POLLS) == 0u &&
                       now - report_t0 >= 1000000000ull;
        if (dump || periodic) {
            if (dump)
                atomic_store_explicit(&g_par_dump, 0, memory_order_relaxed);
            par_eff_snapshot(&cur);
            par_emit_metrics(&cur, &report_base, now - report_t0,
                             active_side);
            report_base = cur;
            report_t0 = now;
        }
    }
    return NULL;
}

static void par_tuner_load_initial(void)
{
    char buf[4096];
    if (!g_par_paths_ready) par_tuner_init_paths();
    if (!par_read_file(g_par_cfg_path, buf, sizeof buf, &g_par_cfg_hash))
        return;
    par_parse_text(buf);
    fprintf(stderr, "[parallel-tune] initial %s\n", g_par_cfg_path);
    /* Apply the phase gates before the guest can enter a collect half.
     * Without this the debug defaults are live until the first 200 ms poll,
     * so a phase=0 file could still let the first raycast window through. */
    phase_sync_config();
}

static void par_tuner_start(void)
{
    if (g_par_tuner_started) return;
    if (!g_par_paths_ready) par_tuner_init_paths();
    pthread_t th;
    if (pthread_create(&th, NULL, par_tuner_main, NULL) != 0) {
        fprintf(stderr, "[parallel-tune] cannot start tuner thread\n");
        return;
    }
    pthread_detach(th);
    g_par_tuner_started = 1;
    fprintf(stderr,
            "[parallel-tune] live tuner started: cfg=%s alt=%s metrics=%s "
            "poll_ms=%u\n",
            g_par_cfg_path, g_par_alt_path, g_par_metrics_path,
            atomic_load_explicit(&g_par_poll_ms, memory_order_relaxed));
}
#endif


#endif /* WC3_HLE_ANDROID_PARALLEL_RAYCAST_METRICS_H */

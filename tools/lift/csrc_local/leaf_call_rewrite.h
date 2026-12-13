/* Rewrite engine, depth graph and self-test helpers for leaf_call.c.
 * Moved verbatim out of the pass to keep its source under R4; include it
 * where the block used to sit, after the classification helpers. */
#ifndef WC3_LIFT_LEAF_CALL_REWRITE_H
#define WC3_LIFT_LEAF_CALL_REWRITE_H

static void rewrite_calls(const char *text, const char *masked,
                          size_t begin, size_t end, int pending_safe,
                          int single_tail, int all_tails_bare,
                          int all_tails_depth_safe,
                          const VaVec *leafs, const VaVec *bare_leafs,
                          const VaVec *ret_leafs, const VaVec *depths,
                          const VaVec *depth_safe,
                          const VaVec *known, const GuardVec *guards,
                          const VaVec *clean_helpers, Buf *out,
                          size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                          size_t *depth_rw, size_t *clean_rw,
                          size_t *tails, size_t *tail_leaf_rw,
                          size_t *tail_bare_rw, size_t *tail_depth_candidates,
                          size_t *tail_depth_safe_candidates,
                          size_t *tail_depth_rw, size_t *gs_rw,
                          size_t *clean_helper_rw, size_t *clean_generic_rw)
{
    size_t scan = begin;
    size_t last = begin;
    while (scan + DIRECT_PREFIX_LEN <= end) {
        const char *hit = strstr(masked + scan, DIRECT_PREFIX);
        size_t pos;
        uint32_t va;
        const char *repl = NULL;
        const Guard *guard = NULL;
        size_t call_end;
        char guard_call[96];
        char helper_call[96];
        if (!hit) break;
        pos = (size_t)(hit - masked);
        if (pos + DIRECT_PREFIX_LEN > end) break;

        if (!strncmp(hit, TAIL_MACRO, TAIL_MACRO_LEN)) {
            if (pos + TAIL_MACRO_LEN > end) break;
            if (hit[TAIL_MACRO_LEN] == '_') {
                /* Already _LEAF: make a rerun idempotent. */
                scan = pos + TAIL_MACRO_LEN;
                continue;
            }
            if (tail_target(masked, end, pos, &va)) {
                (*tails)++;
                if (pending_safe && single_tail && va_contains(ret_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, TAIL_LEAF);
                    last = pos + TAIL_MACRO_LEN;
                    scan = last;
                    (*tail_leaf_rw)++;
                    continue;
                }
                if (pending_safe && all_tails_bare &&
                    va_contains(bare_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, TAIL_BARE);
                    last = pos + TAIL_MACRO_LEN;
                    scan = last;
                    (*tail_bare_rw)++;
                    continue;
                }
                /* D4e-mixed: all exact tails in this body target tail-free,
                 * depth-safe functions.  A bare member still uses TAIL_BARE;
                 * a non-bare member is emitted as TAIL_DEPTH only when the
                 * pilot is enabled. */
                if (pending_safe && !single_tail && all_tails_depth_safe &&
                    tail_followed_by_return(masked, end, pos)) {
                    if (va_contains(bare_leafs, va)) {
                        buf_add(out, text + last, pos - last);
                        buf_str(out, TAIL_BARE);
                        last = pos + TAIL_MACRO_LEN;
                        scan = last;
                        (*tail_bare_rw)++;
                        continue;
                    }
                    if (va_contains(depth_safe, va)) {
                        (*tail_depth_candidates)++;
                        (*tail_depth_safe_candidates)++;
                        if (g_tail_depth) {
                            buf_add(out, text + last, pos - last);
                            buf_str(out, TAIL_DEPTH);
                            last = pos + TAIL_MACRO_LEN;
                            scan = last;
                            (*tail_depth_rw)++;
                            continue;
                        }
                    }
                }
                /* Report-only pilot for C.2: a tail-free non-leaf target is
                 * the next candidate for a direct sibling call.  The subset
                 * whose transitive closure is depth-safe is counted
                 * separately; emission waits for the A/B gate. */
                if (pending_safe && single_tail && va_contains(depths, va) &&
                    !va_contains(bare_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    (*tail_depth_candidates)++;
                    if (va_contains(depth_safe, va)) {
                        (*tail_depth_safe_candidates)++;
                        if (g_tail_depth) {
                            buf_add(out, text + last, pos - last);
                            buf_str(out, TAIL_DEPTH);
                            last = pos + TAIL_MACRO_LEN;
                            scan = last;
                            (*tail_depth_rw)++;
                            continue;
                        }
                    }
                }
            }
            scan = pos + TAIL_MACRO_LEN;
            continue;
        }

        /* The leaf_call pass has already produced the clean form on a normal
         * rerun.  Rewrite a guard call from either the raw or the clean form;
         * keep the exact body/push32 proof for both. */
        if (!strncmp(hit, CALL_CLEAN, CALL_CLEAN_LEN)) {
            if (pending_safe && clean_call_target(masked, end, pos, &va)) {
                if ((guard = guard_find(guards, va)) != NULL &&
                    call_has_push32(masked, pos) &&
                    (call_end = call_invocation_end(masked, end, pos,
                                                    CALL_CLEAN_LEN)) !=
                        SIZE_MAX) {
                    snprintf(guard_call, sizeof guard_call,
                             "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
                             (unsigned)guard->cookie, (unsigned)guard->fail);
                    buf_add(out, text + last, pos - last);
                    buf_str(out, guard_call);
                    last = call_end;
                    scan = call_end;
                    (*gs_rw)++;
                    continue;
                }
                if (guard != NULL) {
                    /* A guard call with a form this pass cannot prove is left
                     * alone; downgrading it to CLEAN/HELPER would drop the
                     * /GS cookie check. */
                    scan = pos + CALL_CLEAN_LEN;
                    continue;
                }
                if (va_contains(clean_helpers, va) &&
                    (call_end = call_invocation_end(masked, end, pos,
                                                    CALL_CLEAN_LEN)) !=
                        SIZE_MAX) {
                    snprintf(helper_call, sizeof helper_call,
                             "WC3_CLEAN_CALL_HELPER(L_%08X, c)",
                             (unsigned)va);
                    buf_add(out, text + last, pos - last);
                    buf_str(out, helper_call);
                    last = call_end;
                    scan = call_end;
                    (*clean_helper_rw)++;
                    continue;
                }
                if (g_clean_helper_generic && guard == NULL &&
                    (call_end = call_invocation_end(masked, end, pos,
                                                    CALL_CLEAN_LEN)) !=
                        SIZE_MAX) {
                    snprintf(helper_call, sizeof helper_call,
                             "WC3_CLEAN_CALL_GENERIC(L_%08X, c)",
                             (unsigned)va);
                    buf_add(out, text + last, pos - last);
                    buf_str(out, helper_call);
                    last = call_end;
                    scan = call_end;
                    (*clean_generic_rw)++;
                    continue;
                }
            }
            scan = pos + CALL_CLEAN_LEN;
            continue;
        }

        /* A rerun sees the old depth-only leaf form.  Upgrade it when the
         * target is now proven bare; the two macros have identical arguments. */
        if (!strncmp(hit, CALL_LEAF, CALL_LEAF_LEN)) {
            if (call_target_from(masked, end, pos, CALL_LEAF_LEN, 0, &va) &&
                va_contains(bare_leafs, va)) {
                buf_add(out, text + last, pos - last);
                buf_str(out, CALL_BARE);
                last = pos + CALL_LEAF_LEN;
                scan = last;
                (*bare_rw)++;
                continue;
            }
            scan = pos + CALL_LEAF_LEN;
            continue;
        }

        if (!strncmp(hit, CALL_MACRO, CALL_MACRO_LEN)) {
            if (pos + CALL_MACRO_LEN > end) break;
            if (hit[CALL_MACRO_LEN] == '_') {
                scan = pos + CALL_MACRO_LEN;
                continue;
            }
            if (call_target(masked, end, pos, &va)) {
                (*calls)++;
                if (pending_safe && (guard = guard_find(guards, va)) != NULL &&
                    call_has_push32(masked, pos) &&
                    (call_end = call_invocation_end(masked, end, pos,
                                                    CALL_MACRO_LEN)) !=
                        SIZE_MAX) {
                    snprintf(guard_call, sizeof guard_call,
                             "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
                             (unsigned)guard->cookie, (unsigned)guard->fail);
                    buf_add(out, text + last, pos - last);
                    buf_str(out, guard_call);
                    last = call_end;
                    scan = call_end;
                    (*gs_rw)++;
                    continue;
                }
                if (guard != NULL) {
                    scan = pos + CALL_MACRO_LEN;
                    continue;
                }
                if (va_contains(bare_leafs, va)) {
                    repl = CALL_BARE;
                    (*bare_rw)++;
                } else if (va_contains(leafs, va)) {
                    repl = CALL_LEAF;
                    (*leaf_rw)++;
                } else if (va_contains(depths, va)) {
                    repl = CALL_DEPTH;
                    (*depth_rw)++;
                } else if (pending_safe && va_contains(known, va)) {
                    if (va_contains(clean_helpers, va) &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        CALL_MACRO_LEN)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "WC3_CLEAN_CALL_HELPER(L_%08X, c)",
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        (*clean_helper_rw)++;
                        continue;
                    }
                    if (g_clean_helper_generic && guard == NULL &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        CALL_MACRO_LEN)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "WC3_CLEAN_CALL_GENERIC(L_%08X, c)",
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        (*clean_generic_rw)++;
                        continue;
                    }
                    repl = CALL_CLEAN;
                    (*clean_rw)++;
                }
                if (repl) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, repl);
                    last = pos + CALL_MACRO_LEN;
                    scan = last;
                    continue;
                }
            }
            scan = pos + CALL_MACRO_LEN;
            continue;
        }

        /* A future WC3_DIRECT_* macro: leave it alone. */
        scan = pos + DIRECT_PREFIX_LEN;
    }
    buf_add(out, text + last, end - last);
}

static void buf_insert_after_line(Buf *out, const char *needle, const char *text,
                                  size_t text_len)
{
    const char *hit;
    size_t at;
    if (!out->p || !text_len) return;
    hit = strstr(out->p, needle);
    if (!hit) return;
    at = (size_t)(hit - out->p) + strlen(needle);
    while (at < out->n && out->p[at] != '\n') at++;
    if (at < out->n) at++;
    buf_reserve(out, text_len);
    memmove(out->p + at + text_len, out->p + at, out->n - at + 1u);
    memcpy(out->p + at, text, text_len);
    out->n += text_len;
}

/* Add the guard declaration only to a translation unit that actually received
 * a guard rewrite.  The helper itself is one external function in wc3_guest,
 * but an unused include would still add a needless source dependency. */
static void buf_insert_gs_include(Buf *out, const char *header)
{
    const char *direct;
    char line[96];
    int written;
    if (!out->p) return;
    if (strstr(out->p, "#include \"gs_cookie_call.h\"") ||
        strstr(out->p, "#include \"gs_cookie_call_static.h\""))
        return;
    direct = strstr(out->p, "#include \"direct_call.h\"");
    if (!direct) return;
    written = snprintf(line, sizeof line, "#include \"%s\"\n", header);
    if (written <= 0 || (size_t)written >= sizeof line) return;
    buf_insert_after_line(out, "#include \"direct_call.h\"", line,
                          (size_t)written);
}

/* The helper passes the fail function directly, so a caller TU needs the fail
 * symbol declared.  Insert only the guards this TU actually calls; the other
 * two guard definitions may live in a different module.  Duplicate compatible
 * declarations are legal; this also keeps a rerun idempotent. */
static void buf_insert_guard_decls(Buf *out, const GuardVec *guards,
                                   const char *header)
{
    char decls[768];
    char needle[96];
    size_t len = 0;
    size_t i;
    if (!out->p || !guards->n) return;
    if (snprintf(needle, sizeof needle, "#include \"%s\"", header) <= 0) return;
    for (i = 0; i < guards->n; i++) {
        char call[96];
        char line[64];
        int call_written;
        int written;
        call_written = snprintf(
            call, sizeof call, "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
            (unsigned)guards->p[i].cookie, (unsigned)guards->p[i].fail);
        if (call_written <= 0 || (size_t)call_written >= sizeof call) return;
        if (!strstr(out->p, call)) continue;
        written = snprintf(line, sizeof line, "void L_%08X(CPU *c);\n",
                           (unsigned)guards->p[i].fail);
        if (written <= 0 || (size_t)written >= sizeof line) return;
        if (strstr(out->p, line)) continue;
        if (len + (size_t)written >= sizeof decls) return;
        memcpy(decls + len, line, (size_t)written);
        len += (size_t)written;
    }
    buf_insert_after_line(out, needle, decls, len);
}

static void rewrite_file(const char *path, const char *out_dir,
                         const VaVec *leafs, const VaVec *bare_leafs,
                         const VaVec *ret_leafs, const VaVec *depths,
                         const VaVec *depth_safe,
                         const VaVec *known, const VaVec *unsafe,
                         const GuardVec *guards,
                         const VaVec *clean_helpers_global,
                         size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                         size_t *depth_rw, size_t *clean_rw,
                         size_t *tails, size_t *tail_leaf_rw,
                         size_t *tail_bare_rw, size_t *tail_depth_candidates,
                         size_t *tail_depth_safe_candidates,
                         size_t *tail_depth_rw, size_t *gs_rw,
                         size_t *clean_helper_funcs,
                         size_t *clean_helper_rw,
                         size_t *clean_generic_rw)
{
    size_t n;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    Buf out = {0};
    Buf clean_helper_defs = {0};
    VaVec clean_helpers = {0};
    size_t *clean_helper_counts = NULL;
    size_t scan = 0;
    size_t last;
    size_t file_gs = 0;
    const char *gs_header;
    const char *base = path_base(path);
    char *out_path;
    size_t out_len = strlen(out_dir);
    size_t base_len = strlen(base);
    if (out_len == 0) die("empty --out-dir");
    out_path = (char *)xmalloc(out_len + base_len + 2u);
    memcpy(out_path, out_dir, out_len);
    if (out_path[out_len - 1u] != '/' && out_path[out_len - 1u] != '\\')
        out_path[out_len++] = '/';
    memcpy(out_path + out_len, base, base_len + 1u);

    mask_code(text, n, masked);
    if (g_clean_helper && clean_helpers_global && clean_helpers_global->n) {
        size_t i;
        if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL) {
            /* The driver selected one helper per target for the whole corpus;
             * do not re-decide per TU.  The definition lives in the generated
             * helper file, not here. */
            for (i = 0; i < clean_helpers_global->n; i++)
                vec_push(&clean_helpers, clean_helpers_global->p[i]);
            sort_vas(&clean_helpers);
        } else {
            clean_helper_counts = (size_t *)calloc(clean_helpers_global->n,
                                                   sizeof *clean_helper_counts);
            if (!clean_helper_counts) die("out of memory");
            collect_clean_counts_file(path, leafs, bare_leafs, depths, known,
                                      unsafe, guards, clean_helpers_global,
                                      clean_helper_counts);
            for (i = 0; i < clean_helpers_global->n; i++) {
                uint32_t target = clean_helpers_global->p[i];
                int hot = g_clean_hot.n && va_contains(&g_clean_hot, target);
                if (clean_helper_counts[i] == 0u) continue;
                if (!hot && clean_helper_counts[i] < g_clean_helper_file_min)
                    continue;
                vec_push(&clean_helpers, target);
                if (!clean_helper_defined(text, target)) {
                    append_clean_helper_def(&clean_helper_defs, target,
                                            clean_helper_counts[i]);
                    (*clean_helper_funcs)++;
                }
            }
            sort_vas(&clean_helpers);
        }
    }
    last = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        int allow_clean = 0;
        int single_tail = 0;
        int all_tails_bare = 0;
        int all_tails_depth_safe = 0;
        char saved;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open + 1u < n && masked[open] == '\r' && masked[open + 1u] == '{') open++;
        if (open >= n || masked[open] != '{') {
            scan = open + 1u;
            continue;
        }
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        if (func_va(masked, n, hdr, &va) && !va_contains(unsafe, va))
            allow_clean = 1;
        saved = masked[close + 1u];
        masked[close + 1u] = 0;
        single_tail = body_tail_count(masked + open) == 1u;
        all_tails_bare = body_all_tails_bare(masked + open, bare_leafs);
        all_tails_depth_safe = body_all_tails_depth_safe(
            masked + open, depths, depth_safe);
        masked[close + 1u] = saved;
        buf_add(&out, text + last, open - last);
        rewrite_calls(text, masked, open, close + 1u, allow_clean,
                      single_tail, all_tails_bare, all_tails_depth_safe,
                      leafs, bare_leafs,
                      ret_leafs, depths, depth_safe, known,
                      guards, &clean_helpers, &out, calls, leaf_rw, bare_rw,
                      depth_rw, clean_rw, tails, tail_leaf_rw, tail_bare_rw,
                      tail_depth_candidates, tail_depth_safe_candidates,
                      tail_depth_rw, &file_gs, clean_helper_rw,
                      clean_generic_rw);
        last = close + 1u;
        scan = close + 1u;
    }
    buf_add(&out, text + last, n - last);
    if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL)
        buf_insert_clean_helper_decls(&out, &clean_helpers);
    if (clean_helper_defs.n) {
        size_t first = find_func(masked, n, 0);
        if (first != SIZE_MAX)
            buf_insert_at(&out, first, clean_helper_defs.p,
                          clean_helper_defs.n);
    }
    *gs_rw += file_gs;
    if (file_gs) {
        /* Same rule as the batch path: pay for a static helper only when this
         * file actually received enough rewritten sites. */
        gs_header = gs_include_name(file_gs);
        buf_insert_gs_include(&out, gs_header);
        buf_insert_guard_decls(&out, guards, gs_header);
    }
    write_file(out_path, out.p ? out.p : "", out.n);
    free(out.p);
    free(out_path);
    free(masked);
    free(text);
    free(clean_helper_defs.p);
    free(clean_helpers.p);
    free(clean_helper_counts);
}

static void read_paths(const char *list, PathVec *paths)
{
    FILE *f = fopen(list, "rb");
    char line[8192];
    if (!f) die("cannot open input list %s", list);
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        size_t n;
        while (*p == ' ' || *p == '\t') p++;
        n = strlen(p);
        while (n && (p[n - 1u] == '\n' || p[n - 1u] == '\r' ||
                     p[n - 1u] == ' ' || p[n - 1u] == '\t')) p[--n] = 0;
        if (!n || p[0] == '#') continue;
        path_push(paths, xstrdup(p));
    }
    fclose(f);
    if (!paths->n) die("input list is empty: %s", list);
}

#ifndef LEAF_THREADS
#define LEAF_THREADS 8
#endif

static unsigned leaf_worker_count(size_t n)
{
    unsigned jobs = LEAF_THREADS;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (jobs > si.dwNumberOfProcessors * 2u)
        jobs = si.dwNumberOfProcessors * 2u;
#endif
    if (jobs < 1u) jobs = 1u;
    if (jobs > 8u) jobs = 8u;
    if ((size_t)jobs > n) jobs = (unsigned)n;
    return jobs;
}

typedef struct {
    size_t next;
    const PathVec *paths;
    VaVec *leafs;
    VaVec *bare_leafs;
    VaVec *ret_leafs;
    VaVec *depths;
    VaVec *known;
    VaVec *unsafe;
    GuardVec *guards;
    size_t *funcs;
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#endif
} CollectCtx;

typedef struct {
    CollectCtx *ctx;
    size_t id;
} CollectWorker;

static void collect_worker_body(CollectCtx *c, size_t id)
{
    for (;;) {
        size_t i;
#if defined(_WIN32)
        EnterCriticalSection(&c->lock);
#endif
        i = c->next;
        if (i < c->paths->n) c->next = i + 1u;
#if defined(_WIN32)
        LeaveCriticalSection(&c->lock);
#endif
        if (i >= c->paths->n) break;
        collect_sets(c->paths->p[i], &c->leafs[id], &c->bare_leafs[id],
                     &c->ret_leafs[id], &c->depths[id], &c->known[id],
                     &c->unsafe[id], &c->guards[id], &c->funcs[id]);
    }
}

#if defined(_WIN32)
static DWORD WINAPI collect_worker(LPVOID arg)
{
    CollectWorker *w = (CollectWorker *)arg;
    collect_worker_body(w->ctx, w->id);
    return 0;
}
#endif

static void collect_parallel(const PathVec *paths, unsigned jobs,
                             VaVec *leafs, VaVec *bare_leafs, VaVec *ret_leafs,
                             VaVec *depths, VaVec *known, VaVec *unsafe,
                             GuardVec *guards, size_t *funcs)
{
    CollectCtx c;
    VaVec *local_leafs;
    VaVec *local_bare_leafs;
    VaVec *local_ret_leafs;
    VaVec *local_depths;
    VaVec *local_known;
    VaVec *local_unsafe;
    GuardVec *local_guards;
    size_t *local_funcs;
    size_t i, w;
#if defined(_WIN32)
    HANDLE threads[8];
    CollectWorker workers[8];
    unsigned created = 0;
#endif

    memset(&c, 0, sizeof c);
    c.paths = paths;
    local_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_leafs));
    local_bare_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_bare_leafs));
    local_ret_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_ret_leafs));
    local_depths = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_depths));
    local_known = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_known));
    local_unsafe = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_unsafe));
    local_guards = (GuardVec *)xmalloc((size_t)jobs * sizeof(*local_guards));
    local_funcs = (size_t *)xmalloc((size_t)jobs * sizeof(*local_funcs));
    memset(local_leafs, 0, (size_t)jobs * sizeof(*local_leafs));
    memset(local_bare_leafs, 0, (size_t)jobs * sizeof(*local_bare_leafs));
    memset(local_ret_leafs, 0, (size_t)jobs * sizeof(*local_ret_leafs));
    memset(local_depths, 0, (size_t)jobs * sizeof(*local_depths));
    memset(local_known, 0, (size_t)jobs * sizeof(*local_known));
    memset(local_unsafe, 0, (size_t)jobs * sizeof(*local_unsafe));
    memset(local_guards, 0, (size_t)jobs * sizeof(*local_guards));
    memset(local_funcs, 0, (size_t)jobs * sizeof(*local_funcs));
    c.leafs = local_leafs;
    c.bare_leafs = local_bare_leafs;
    c.ret_leafs = local_ret_leafs;
    c.depths = local_depths;
    c.known = local_known;
    c.unsafe = local_unsafe;
    c.guards = local_guards;
    c.funcs = local_funcs;
#if defined(_WIN32)
    InitializeCriticalSection(&c.lock);
    for (i = 0; i < jobs; i++) {
        workers[i].ctx = &c;
        workers[i].id = i;
        threads[created] = CreateThread(NULL, 0, collect_worker,
                                        &workers[i], 0, NULL);
        if (threads[created]) created++;
        else break;
    }
    if (created < jobs)
        collect_worker_body(&c, created);
    if (created)
        WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0; i < created; i++) CloseHandle(threads[i]);
    DeleteCriticalSection(&c.lock);
#else
    collect_worker_body(&c, 0);
#endif

    for (w = 0; w < jobs; w++) {
        for (i = 0; i < local_leafs[w].n; i++)
            vec_push(leafs, local_leafs[w].p[i]);
        for (i = 0; i < local_bare_leafs[w].n; i++)
            vec_push(bare_leafs, local_bare_leafs[w].p[i]);
        for (i = 0; i < local_ret_leafs[w].n; i++)
            vec_push(ret_leafs, local_ret_leafs[w].p[i]);
        for (i = 0; i < local_depths[w].n; i++)
            vec_push(depths, local_depths[w].p[i]);
        for (i = 0; i < local_known[w].n; i++)
            vec_push(known, local_known[w].p[i]);
        for (i = 0; i < local_unsafe[w].n; i++)
            vec_push(unsafe, local_unsafe[w].p[i]);
        for (i = 0; i < local_guards[w].n; i++)
            guard_push(guards, local_guards[w].p[i].target,
                       local_guards[w].p[i].cookie,
                       local_guards[w].p[i].fail);
        *funcs += local_funcs[w];
        free(local_leafs[w].p);
        free(local_bare_leafs[w].p);
        free(local_ret_leafs[w].p);
        free(local_depths[w].p);
        free(local_known[w].p);
        free(local_unsafe[w].p);
        free(local_guards[w].p);
    }
    free(local_leafs);
    free(local_bare_leafs);
    free(local_ret_leafs);
    free(local_depths);
    free(local_known);
    free(local_unsafe);
    free(local_guards);
    free(local_funcs);
}

static int depth_hex8(const char *s, size_t n, size_t p, uint32_t *out)
{
    uint32_t v = 0;
    size_t i;
    if (p + 8u > n) return 0;
    for (i = 0; i < 8u; i++) {
        int c = (unsigned char)s[p + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return 1;
}

/* Parse the first argument of WC3_DIRECT_CALL[_*] / WC3_DIRECT_TAIL[_*].
 * The suffix, if any, is skipped; the target must be the generated L_<VA>. */
static int depth_macro_target(const char *s, size_t n, size_t pos,
                              size_t prefix_len, uint32_t *out)
{
    size_t p = pos + prefix_len;
    if (pos > 0 && word_char((unsigned char)s[pos - 1u])) return 0;
    while (p < n && s[p] != '(') {
        unsigned char c = (unsigned char)s[p];
        if (!(isalnum(c) || c == '_')) return 0;
        p++;
    }
    if (p >= n || s[p] != '(') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p + 2u > n || s[p] != 'L' || s[p + 1u] != '_') return 0;
    p += 2u;
    return depth_hex8(s, n, p, out);
}

/* Parse dispatch(c, 0xVA) and dispatch_jmp(c, 0xVA).  Any other shape is an
 * unknown target and makes the function depth-unsafe. */
static int depth_dispatch_target(const char *s, size_t n, size_t pos,
                                 size_t prefix_len, uint32_t *out)
{
    size_t p = pos + prefix_len;
    if (pos > 0 && word_char((unsigned char)s[pos - 1u])) return 0;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != '(') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != 'c') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != ',') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p + 2u > n || s[p] != '0' || s[p + 1u] != 'x') return 0;
    p += 2u;
    if (!depth_hex8(s, n, p, out)) return 0;
    p += 8u;
    if (p < n && s[p] == 'u') p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    return p < n && s[p] == ')';
}

static int body_depth_unsafe(const char *s)
{
    if (strstr(s, "disp_")) return 1;
    if (strstr(s, "wc3_")) return 1;
    if (strstr(s, "hle_")) return 1;
    if (strstr(s, "w3l_")) return 1;
    if (strstr(s, "guest_")) return 1;
    if (strstr(s, "RECOMP_TODO")) return 1;
    if (strstr(s, "WC3_DEBUG")) return 1;
    if (strstr(s, "WC3_GUEST_")) return 1;
    if (strstr(s, "WC3_CLEAN_DRAIN")) return 1;
    if (strstr(s, "WC3_CALL_")) return 1;
    if (strstr(s, "WC3_CALLSITE_OUTLINE")) return 1;
    if (strstr(s, "WC3_CLEAN_CALL_HELPER")) return 1;
    if (strstr(s, CLEAN_GENERIC_CALL)) return 1;
    return 0;
}

static DepthNode *depth_node_add(DepthGraph *g, uint32_t va)
{
    DepthNode *n;
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2u : 256u;
        g->v = (DepthNode *)xrealloc(g->v, g->cap * sizeof(*g->v));
    }
    n = &g->v[g->n++];
    memset(n, 0, sizeof(*n));
    n->va = va;
    return n;
}

static void depth_edge_add(DepthNode *n, uint32_t target)
{
    if (n->n == n->cap) {
        n->cap = n->cap ? n->cap * 2u : 4u;
        n->edges = (uint32_t *)xrealloc(n->edges, n->cap * sizeof(*n->edges));
    }
    n->edges[n->n++] = target;
}

static void depth_scan_body(const char *s, size_t n, DepthNode *node)
{
    const char *p;
    if (body_depth_unsafe(s)) node->unsafe = 1;
    for (p = s; (p = strstr(p, CALL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_macro_target(s, n, pos, CALL_MACRO_LEN, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, TAIL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_macro_target(s, n, pos, TAIL_MACRO_LEN, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, "dispatch_jmp")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_dispatch_target(s, n, pos, 12u, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, "dispatch")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (pos + 12u <= n && memcmp(s + pos, "dispatch_jmp", 12u) == 0) {
            p += 11;
            continue;
        }
        if (!depth_dispatch_target(s, n, pos, 8u, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
}

static void depth_graph_add_file(DepthGraph *g, const char *path)
{
    size_t n, scan = 0;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    mask_code(text, n, masked);
    masked[n] = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        char saved = 0;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open + 1u < n && masked[open] == '\r' && masked[open + 1u] == '{')
            open++;
        if (open >= n || masked[open] != '{') {
            scan = open + 1u;
            continue;
        }
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        if (func_va(masked, n, hdr, &va)) {
            DepthNode *node = depth_node_add(g, va);
            if (close + 1u < n) {
                saved = masked[close + 1u];
                masked[close + 1u] = 0;
            }
            depth_scan_body(masked + open, close - open, node);
            if (close + 1u < n) masked[close + 1u] = saved;
        }
        scan = close + 1u;
    }
    free(masked);
    free(text);
}

static int cmp_depth_node(const void *pa, const void *pb)
{
    const DepthNode *a = (const DepthNode *)pa;
    const DepthNode *b = (const DepthNode *)pb;
    if (a->va < b->va) return -1;
    if (a->va > b->va) return 1;
    return 0;
}

static void depth_graph_finalize(DepthGraph *g)
{
    size_t i, w = 0;
    if (g->n < 2u) return;
    qsort(g->v, g->n, sizeof(*g->v), cmp_depth_node);
    for (i = 0; i < g->n; i++) {
        if (w > 0 && g->v[w - 1u].va == g->v[i].va) {
            size_t k;
            g->v[w - 1u].unsafe |= g->v[i].unsafe;
            for (k = 0; k < g->v[i].n; k++)
                depth_edge_add(&g->v[w - 1u], g->v[i].edges[k]);
            free(g->v[i].edges);
        } else {
            g->v[w++] = g->v[i];
        }
    }
    g->n = w;
}

static size_t depth_find(const DepthGraph *g, uint32_t va)
{
    size_t lo = 0, hi = g->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (g->v[mid].va < va) lo = mid + 1u;
        else hi = mid;
    }
    return (lo < g->n && g->v[lo].va == va) ? lo : SIZE_MAX;
}

static void depth_safe_compute(const DepthGraph *g, VaVec *out)
{
    unsigned char *safe;
    size_t i;
    int changed;
    if (g->n == 0) return;
    safe = (unsigned char *)xmalloc(g->n);
    for (i = 0; i < g->n; i++) safe[i] = g->v[i].unsafe ? 0u : 1u;
    changed = 1;
    while (changed) {
        changed = 0;
        for (i = 0; i < g->n; i++) {
            size_t k;
            if (!safe[i]) continue;
            for (k = 0; k < g->v[i].n; k++) {
                size_t j = depth_find(g, g->v[i].edges[k]);
                if (j == SIZE_MAX || !safe[j]) {
                    safe[i] = 0;
                    changed = 1;
                    break;
                }
            }
        }
    }
    for (i = 0; i < g->n; i++)
        if (safe[i]) vec_push(out, g->v[i].va);
    sort_vas(out);
    free(safe);
}

static void depth_graph_free(DepthGraph *g)
{
    size_t i;
    for (i = 0; i < g->n; i++) free(g->v[i].edges);
    free(g->v);
}

static void depth_safe_build(const PathVec *paths, VaVec *out)
{
    DepthGraph g;
    size_t i;
    memset(&g, 0, sizeof(g));
    for (i = 0; i < paths->n; i++) depth_graph_add_file(&g, paths->p[i]);
    depth_graph_finalize(&g);
    depth_safe_compute(&g, out);
    depth_graph_free(&g);
}

typedef struct {
    size_t calls;
    size_t leaf_rw;
    size_t bare_rw;
    size_t depth_rw;
    size_t clean_rw;
    size_t gs_rw;
    size_t tails;
    size_t tail_leaf_rw;
    size_t tail_bare_rw;
    size_t tail_depth_candidates;
    size_t tail_depth_safe_candidates;
    size_t tail_depth_safe_target_sites;
    size_t tail_depth_safe_tailfree_sites;
    size_t tail_depth_safe_pending_unsafe;
    size_t tail_depth_safe_multi_tail;
    size_t tail_depth_safe_no_return;
    size_t tail_depth_rw;
    size_t clean_helper_funcs;
    size_t clean_helper_rw;
    size_t clean_generic_rw;
} LeafStats;

typedef struct {
    size_t next;
    const PathVec *paths;
    const char *out_dir;
    const VaVec *leafs;
    const VaVec *bare_leafs;
    const VaVec *ret_leafs;
    const VaVec *depths;
    const VaVec *depth_safe;
    const VaVec *known;
    const VaVec *unsafe;
    const GuardVec *guards;
    const VaVec *clean_helpers;
    LeafStats *stats;
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#endif
} RewriteCtx;

typedef struct {
    RewriteCtx *ctx;
    size_t id;
} RewriteWorker;

static void rewrite_worker_body(RewriteCtx *c, size_t id)
{
    LeafStats *s = &c->stats[id];
    for (;;) {
        size_t i;
#if defined(_WIN32)
        EnterCriticalSection(&c->lock);
#endif
        i = c->next;
        if (i < c->paths->n) c->next = i + 1u;
#if defined(_WIN32)
        LeaveCriticalSection(&c->lock);
#endif
        if (i >= c->paths->n) break;
        rewrite_file(c->paths->p[i], c->out_dir, c->leafs, c->bare_leafs,
                     c->ret_leafs, c->depths, c->depth_safe, c->known,
                     c->unsafe, c->guards, c->clean_helpers,
                     &s->calls, &s->leaf_rw, &s->bare_rw, &s->depth_rw,
                     &s->clean_rw, &s->tails, &s->tail_leaf_rw,
                     &s->tail_bare_rw, &s->tail_depth_candidates,
                     &s->tail_depth_safe_candidates, &s->tail_depth_rw,
                     &s->gs_rw, &s->clean_helper_funcs,
                     &s->clean_helper_rw, &s->clean_generic_rw);
    }
}

#if defined(_WIN32)
static DWORD WINAPI rewrite_worker(LPVOID arg)
{
    RewriteWorker *w = (RewriteWorker *)arg;
    rewrite_worker_body(w->ctx, w->id);
    return 0;
}
#endif

static void rewrite_parallel(const PathVec *paths, unsigned jobs,
                             const char *out_dir, const VaVec *leafs,
                             const VaVec *bare_leafs, const VaVec *ret_leafs,
                             const VaVec *depths, const VaVec *depth_safe,
                             const VaVec *known,
                             const VaVec *unsafe, const GuardVec *guards,
                             const VaVec *clean_helpers,
                             size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                             size_t *depth_rw, size_t *clean_rw, size_t *tails,
                             size_t *tail_leaf_rw, size_t *tail_bare_rw,
                             size_t *tail_depth_candidates,
                             size_t *tail_depth_safe_candidates,
                             size_t *tail_depth_rw, size_t *gs_rw,
                             size_t *clean_helper_funcs,
                             size_t *clean_helper_rw,
                             size_t *clean_generic_rw)
{
    RewriteCtx c;
    LeafStats *stats;
    size_t i;
#if defined(_WIN32)
    HANDLE threads[8];
    RewriteWorker workers[8];
    unsigned created = 0;
#endif

    memset(&c, 0, sizeof c);
    c.paths = paths;
    c.out_dir = out_dir;
    c.leafs = leafs;
    c.bare_leafs = bare_leafs;
    c.ret_leafs = ret_leafs;
    c.depths = depths;
    c.depth_safe = depth_safe;
    c.known = known;
    c.unsafe = unsafe;
    c.guards = guards;
    c.clean_helpers = clean_helpers;
    stats = (LeafStats *)xmalloc((size_t)jobs * sizeof(*stats));
    memset(stats, 0, (size_t)jobs * sizeof(*stats));
    c.stats = stats;
#if defined(_WIN32)
    InitializeCriticalSection(&c.lock);
    for (i = 0; i < jobs; i++) {
        workers[i].ctx = &c;
        workers[i].id = i;
        threads[created] = CreateThread(NULL, 0, rewrite_worker,
                                        &workers[i], 0, NULL);
        if (threads[created]) created++;
        else break;
    }
    if (created < jobs)
        rewrite_worker_body(&c, created);
    if (created)
        WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0; i < created; i++) CloseHandle(threads[i]);
    DeleteCriticalSection(&c.lock);
#else
    rewrite_worker_body(&c, 0);
#endif

    for (i = 0; i < jobs; i++) {
        *calls += stats[i].calls;
        *leaf_rw += stats[i].leaf_rw;
        *bare_rw += stats[i].bare_rw;
        *depth_rw += stats[i].depth_rw;
        *clean_rw += stats[i].clean_rw;
        *gs_rw += stats[i].gs_rw;
        *tails += stats[i].tails;
        *tail_leaf_rw += stats[i].tail_leaf_rw;
        *tail_bare_rw += stats[i].tail_bare_rw;
        *tail_depth_candidates += stats[i].tail_depth_candidates;
        *tail_depth_safe_candidates += stats[i].tail_depth_safe_candidates;
        *tail_depth_rw += stats[i].tail_depth_rw;
        *clean_helper_funcs += stats[i].clean_helper_funcs;
        *clean_helper_rw += stats[i].clean_helper_rw;
        *clean_generic_rw += stats[i].clean_generic_rw;
    }
    free(stats);
}

static int clean_helper_self_test(void)
{
    CleanCountVec counts = {0};
    VaVec helpers = {0};
    Buf defs = {0};
    Buf insert = {0};
    Buf caller = {0};
    Buf global = {0};
    size_t i;
    unsigned saved_max = g_clean_helper_max;
    unsigned saved_min = g_clean_helper_min;
    int failed = 0;
    static const char *src =
        "void L_00000020(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000020, c);\n"
        "}\n";
    size_t n = strlen(src);
    char *text;
    char *masked;
    VaVec leafs = {0}, bare_leafs = {0}, ret_leafs = {0};
    VaVec depths = {0}, depth_safe = {0}, known = {0}, call_helpers = {0};
    GuardVec guards = {0};
    Buf out = {0};
    size_t calls = 0, leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0, gs_rw = 0, helper_rw = 0, generic_rw = 0;

    g_clean_helper_max = 20u;
    g_clean_helper_min = 20u;
    for (i = 0; i < 9u; i++) clean_count_add(&counts, 0x20u);
    for (i = 0; i < 20u; i++) clean_count_add(&counts, 0x21u);
    for (i = 0; i < 20u; i++) clean_count_add(&counts, 0x22u);
    clean_helper_select(&counts, &helpers);
    if (helpers.n != 2u || helpers.p[0] != 0x21u || helpers.p[1] != 0x22u) {
        fprintf(stderr, "clean helper self-test: selection failed\n");
        failed = 1;
    }
    append_clean_helper_def(&defs, 0x21u, 20u);
    if (!defs.p ||
        !strstr(defs.p, "static __attribute__((noinline)) void "
                         "wc3_clean_L_00000021(CPU *c)") ||
        !strstr(defs.p, "WC3_DIRECT_CALL_CLEAN(L_00000021, c);")) {
        fprintf(stderr, "clean helper self-test: definition failed\n");
        failed = 1;
    }
    buf_str(&insert, "prefix\nvoid L_00000001(CPU *c)\n{\n}\n");
    buf_insert_at(&insert, 7u, defs.p, defs.n);
    if (!insert.p || strncmp(insert.p, "prefix\n", 7u) != 0 ||
        !strstr(insert.p, "wc3_clean_L_00000021") ||
        !strstr(insert.p, "void L_00000001(CPU *c)")) {
        fprintf(stderr, "clean helper self-test: insertion failed\n");
        failed = 1;
    }

    text = (char *)xmalloc(n + 1u);
    masked = (char *)xmalloc(n + 1u);
    memcpy(text, src, n + 1u);
    mask_code(text, n, masked);
    vec_push(&known, 0x20u);
    vec_push(&call_helpers, 0x20u);
    sort_vas(&known);
    sort_vas(&call_helpers);
    rewrite_calls(text, masked, 0, n, 1, 0, 0, 0, &leafs, &bare_leafs,
                  &ret_leafs, &depths, &depth_safe, &known, &guards,
                  &call_helpers, &out, &calls, &leaf_rw, &bare_rw, &depth_rw,
                  &clean_rw, &tails, &tail_leaf_rw, &tail_bare_rw,
                  &tail_depth_candidates, &tail_depth_safe_candidates,
                  &tail_depth_rw, &gs_rw, &helper_rw, &generic_rw);
    if (!out.p ||
        !strstr(out.p, "WC3_CLEAN_CALL_HELPER(L_00000020, c);") ||
        strstr(out.p, "WC3_DIRECT_CALL(L_00000020") || helper_rw != 1u) {
        fprintf(stderr, "clean helper self-test: rewrite failed\n");
        failed = 1;
    }

    buf_str(&caller,
            "#include \"cpu.h\"\n"
            "#include \"direct_call.h\"\n"
            "void L_00000030(CPU *c)\n"
            "{\n"
            "    WC3_CLEAN_CALL_HELPER(L_00000021, c);\n"
            "}\n");
    buf_insert_clean_helper_decls(&caller, &helpers);
    if (!caller.p ||
        !strstr(caller.p, "extern __attribute__((visibility(\"hidden\"))) "
                           "void wc3_clean_L_00000021(CPU *c);") ||
        !strstr(caller.p, "WC3_CLEAN_CALL_HELPER(L_00000021, c);")) {
        fprintf(stderr, "clean helper self-test: global declaration failed\n");
        failed = 1;
    }

    render_global_clean_helpers(&global, &helpers, 1);
    if (!global.p ||
        !strstr(global.p, "void L_00000021(CPU *c);") ||
        !strstr(global.p, "void wc3_clean_L_00000021(CPU *c)") ||
        !strstr(global.p, "void wc3_clean_call(wc3_lifted_fn fn, CPU *c)") ||
        !strstr(global.p, "WC3_DIRECT_CALL_CLEAN(fn, c);")) {
        fprintf(stderr, "clean helper self-test: global definition failed\n");
        failed = 1;
    }
    {
        Buf direct_only = {0};
        render_global_clean_helpers(&direct_only, &helpers, 0);
        if (!direct_only.p ||
            strstr(direct_only.p, "wc3_clean_call") ||
            !strstr(direct_only.p, "void wc3_clean_L_00000021(CPU *c)")) {
            fprintf(stderr,
                    "clean helper self-test: generic-off definition failed\n");
            failed = 1;
        }
        free(direct_only.p);
    }

    {
        Buf generic_out = {0};
        VaVec no_helpers = {0};
        size_t h = 0, g = 0;
        g_clean_helper_generic = 1;
        rewrite_calls(text, masked, 0, n, 1, 0, 0, 0, &leafs, &bare_leafs,
                      &ret_leafs, &depths, &depth_safe, &known, &guards,
                      &no_helpers, &generic_out, &calls, &leaf_rw, &bare_rw,
                      &depth_rw, &clean_rw, &tails, &tail_leaf_rw,
                      &tail_bare_rw, &tail_depth_candidates,
                      &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw, &h,
                      &g);
        if (!generic_out.p ||
            !strstr(generic_out.p, "WC3_CLEAN_CALL_GENERIC(L_00000020, c);") ||
            strstr(generic_out.p, "WC3_DIRECT_CALL(L_00000020") || g != 1u ||
            h != 0u ||
            body_is_leaf("{WC3_CLEAN_CALL_GENERIC(L_00000020, c);}") ||
            body_is_bare_leaf("{WC3_CLEAN_CALL_GENERIC(L_00000020, c);}")) {
            fprintf(stderr, "clean helper self-test: generic rewrite failed\n");
            failed = 1;
        }
        g_clean_helper_generic = 0;
        free(no_helpers.p);
        free(generic_out.p);
    }

    g_clean_helper_max = saved_max;
    g_clean_helper_min = saved_min;
    free(counts.p);
    free(helpers.p);
    free(defs.p);
    free(insert.p);
    free(caller.p);
    free(global.p);
    free(text);
    free(masked);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(call_helpers.p);
    free(guards.p);
    free(out.p);
    return failed;
}

/* A /GS guard target must never be downgraded just because the call form
 * does not match the cookie-helper proof.  This covers both the raw and the
 * already-cleaned site, with the generic fallback enabled. */
static int guard_skip_self_test(void)
{
    static const char *src =
        "void L_00000020(CPU *restrict c)\n"
        "{\n"
        "    c->esp += 4; return;\n"
        "}\n"
        "void L_00000021(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000020, c);\n"
        "}\n"
        "void L_00000022(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL_CLEAN(L_00000020, c);\n"
        "}\n";
    size_t n = strlen(src);
    char *text = (char *)xmalloc(n + 1u);
    char *masked = (char *)xmalloc(n + 1u);
    VaVec known = {0}, empty = {0};
    GuardVec guards = {0};
    Buf out = {0};
    size_t calls = 0, clean_helper_rw = 0, clean_generic_rw = 0;
    size_t leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0, gs_rw = 0;
    int saved_generic = g_clean_helper_generic;
    int ok;

    memcpy(text, src, n + 1u);
    mask_code(text, n, masked);
    vec_push(&known, 0x20u);
    guard_push(&guards, 0x20u, 0x12345678u, 0x1u);
    g_clean_helper_generic = 1;
    rewrite_calls(text, masked, 0, n, 1, 0, 0, 0,
                  &empty, &empty, &empty, &empty, &empty,
                  &known, &guards, &empty, &out,
                  &calls, &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                  &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                  &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                  &clean_helper_rw, &clean_generic_rw);
    g_clean_helper_generic = saved_generic;
    ok = out.p != NULL &&
         strstr(out.p, "WC3_DIRECT_CALL(L_00000020, c);") != NULL &&
         strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000020, c);") != NULL &&
         strstr(out.p, "WC3_CLEAN_CALL_GENERIC") == NULL &&
         strstr(out.p, "WC3_CLEAN_CALL_HELPER") == NULL &&
         calls == 1u && gs_rw == 0u && clean_helper_rw == 0u &&
         clean_generic_rw == 0u;
    free(out.p);
    free(guards.p);
    free(known.p);
    free(masked);
    free(text);
    if (!ok) {
        fprintf(stderr, "leaf_call guard-skip self-test failed\n");
        return 1;
    }
    return 0;
}

static int self_test(void)
{
    if (clean_helper_self_test()) return 1;
    if (guard_skip_self_test()) return 1;
    static const char *src =
        "#include \"cpu.h\"\n"
        "#include \"direct_call.h\"\n"
        "/* void L_00000007(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "*/\n"
        "void L_00000001(CPU *restrict c)\n"
        "{\n"
        "    c->esp += 4; return; /* WC3_DIRECT_CALL(L_0000000D, c); */\n"
        "}\n"
        "void L_00000002(CPU *restrict c)\n"
        "{\n"
        "    push32(c, 0u); WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "void L_00000003(CPU *restrict c)\n"
        "{\n"
        "    dispatch(c, 0x1u);\n"
        "}\n"
        "void L_00000004(CPU *restrict c)\n"
        "{\n"
        "    wc3_w3l_handle_0x83(c);\n"
        "}\n"
        "void L_00000005(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL_LEAF(L_00000001, c);\n"
        "}\n"
        "void L_00000006(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000003, c);\n"
        "}\n"
        "void L_00000007(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c);\n"
        "}\n"
        "void L_00000008(CPU *restrict c)\n"
        "{\n"
        "    c->disp_pending_valid = 1u;\n"
        "    WC3_DIRECT_CALL(L_0000000D, c);\n"
        "}\n"
        "void L_00000009(CPU *restrict c)\n"
        "{\n"
        "    hle_probe(c);\n"
        "}\n"
        "void L_0000000A(CPU *restrict c)\n"
        "{\n"
        "    guest_probe(c);\n"
        "}\n"
        "void L_0000000B(CPU *restrict c)\n"
        "{\n"
        "    WC3_GUEST_DRAIN(c);\n"
        "}\n"
        "void L_0000000C(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000008, c);\n"
        "    WC3_DIRECT_CALL(L_00000009, c);\n"
        "    WC3_DIRECT_CALL(L_0000000A, c);\n"
        "    WC3_DIRECT_CALL(L_0000000B, c);\n"
        "}\n"
        "void L_0000000D(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c);\n"
        "    return;\n"
        "}\n"
        "void L_0000000E(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_0000000D, c);\n"
        "}\n"
        "void L_0000000F(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "void L_00000010(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_0000000F, c);\n"
        "}\n"
        "void L_00000011(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000099, c);\n"
        "}\n"
        "void L_00000012(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000003, c);\n"
        "    return;\n"
        "}\n"
        "void L_00000013(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c); return;\n"
        "    WC3_DIRECT_TAIL(L_00000001, c); return;\n"
        "}\n"
        "void L_00000014(CPU *restrict c)\n"
        "{\n"
        "    flags_sub(c, c->ecx, rd32((GVA(0x12345678))), 4);\n"
        "    if (!c->zf) { WC3_DIRECT_TAIL(L_00000001, c); return; }\n"
        "    c->esp += 4; return;\n"
        "}\n"
        "void L_00000015(CPU *restrict c)\n"
        "{\n"
        "    push32(c, 0u); xmm_store_full(&c->xmm[0], &_wc3_xmm_local[0]);\n"
        "    WC3_DIRECT_CALL(L_00000014, c);\n"
        "}\n"
        "void L_00000016(CPU *restrict c)\n"
        "{\n"
        "    c->eax += 1u; c->esp += 4; return;\n"
        "}\n"
        "void L_00000017(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000016, c);\n"
        "    return;\n"
        "}\n";
    size_t n = strlen(src);
    char *text = (char *)xmalloc(n + 1u);
    char *masked = (char *)xmalloc(n + 1u);
    VaVec leafs = {0}, bare_leafs = {0}, ret_leafs = {0};
    VaVec depths = {0}, known = {0}, unsafe = {0};
    VaVec depth_safe = {0};
    VaVec clean_helpers = {0};
    GuardVec guards = {0};
    size_t scan = 0, funcs = 0;
    Buf out = {0};
    size_t last = 0;
    size_t calls = 0, leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t gs_rw = 0;
    size_t clean_helper_rw = 0, clean_generic_rw = 0;
    size_t gs_sites;
    const char *gs_header;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0;
    if (!body_is_bare_leaf("{c->esp+=4;return;}") ||
        body_is_bare_leaf("{wc3_sel_cap(c);}") ||
        body_is_bare_leaf("{c->disp_depth=0;}"))
        return 1;
    memcpy(text, src, n + 1u);
    mask_code(text, n, masked);
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        uint32_t cookie, fail;
        char saved;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open >= n || masked[open] != '{') break;
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        funcs++;
        if (func_va(masked, n, hdr, &va)) {
            saved = masked[close + 1u];
            masked[close + 1u] = 0;
            vec_push(&known, va);
            if (body_is_leaf(masked + open)) vec_push(&leafs, va);
            if (body_is_bare_leaf(masked + open)) vec_push(&bare_leafs, va);
            if (body_is_ret_leaf(masked + open)) vec_push(&ret_leafs, va);
            if (body_is_tail_free(masked + open)) vec_push(&depths, va);
            if (!body_pending_safe(masked + open)) vec_push(&unsafe, va);
            if (parse_gs_cookie_guard(masked + open, &cookie, &fail))
                guard_push(&guards, va, cookie, fail);
            masked[close + 1u] = saved;
        }
        scan = close + 1u;
    }
    sort_vas(&leafs);
    sort_vas(&bare_leafs);
    sort_vas(&ret_leafs);
    sort_vas(&depths);
    sort_vas(&known);
    sort_vas(&unsafe);
    vec_push(&depth_safe, 3u);
    sort_vas(&depth_safe);
    sort_guards(&guards);
    gs_sites = count_guard_sites(masked, n, &guards);
    g_tail_depth = 1;
    scan = 0;
    last = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        int allow_clean = 0;
        int single_tail = 0;
        int all_tails_bare = 0;
        int all_tails_depth_safe = 0;
        char saved;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open >= n || masked[open] != '{') break;
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        if (func_va(masked, n, hdr, &va) && !va_contains(&unsafe, va))
            allow_clean = 1;
        saved = masked[close + 1u];
        masked[close + 1u] = 0;
        single_tail = body_tail_count(masked + open) == 1u;
        all_tails_bare = body_all_tails_bare(masked + open, &bare_leafs);
        all_tails_depth_safe = body_all_tails_depth_safe(
            masked + open, &depths, &depth_safe);
        masked[close + 1u] = saved;
        buf_add(&out, text + last, open - last);
        rewrite_calls(text, masked, open, close + 1u, allow_clean,
                      single_tail, all_tails_bare, all_tails_depth_safe,
                      &leafs, &bare_leafs,
                      &ret_leafs, &depths, &depth_safe,
                      &known, &guards, &clean_helpers, &out, &calls,
                      &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                      &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                      &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                      &clean_helper_rw, &clean_generic_rw);
        last = close + 1u;
        scan = close + 1u;
    }
    buf_add(&out, text + last, n - last);
    /* Choose the helper from the sites that actually passed pending_safe and
     * were rewritten.  The candidate count is useful for the report, but an
     * unsafe caller must not amortize a static helper it never uses. */
    gs_header = gs_include_name(gs_rw);
    if (gs_rw) {
        buf_insert_gs_include(&out, gs_header);
        buf_insert_guard_decls(&out, &guards, gs_header);
    }
    if (funcs != 23u || leafs.n != 2u || leafs.p[0] != 1u ||
        bare_leafs.n != 2u || bare_leafs.p[0] != 1u ||
        ret_leafs.n != 1u || ret_leafs.p[0] != 1u ||
        depths.n != 16u || known.n != 23u || unsafe.n != 2u ||
        guards.n != 1u || guards.p[0].target != 0x14u ||
        !va_contains(&unsafe, 7u) || !va_contains(&unsafe, 8u) ||
        calls != 12u || leaf_rw != 0u || bare_rw != 3u || depth_rw != 5u ||
        clean_rw != 2u || gs_rw != 1u || gs_sites != 1u || tails != 7u ||
        tail_leaf_rw != 2u || tail_bare_rw != 3u ||
        tail_depth_candidates != 1u || tail_depth_safe_candidates != 1u ||
        tail_depth_rw != 1u ||
        strcmp(gs_include_name(1u), "gs_cookie_call.h") != 0 ||
        strcmp(gs_include_name(20u), "gs_cookie_call_static.h") != 0 ||
        !strstr(out.p, "#include \"gs_cookie_call.h\"") ||
        !strstr(out.p, "void L_00000001(CPU *c);") ||
        !strstr(out.p, "WC3_CALL_GS_COOKIE(c, 0x12345678u, L_00000001);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_BARE(L_00000001, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000003, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000009, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000A, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000B, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000F, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000008, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_0000000D, c);") ||
        !strstr(out.p, "c->disp_pending_valid = 1u;\n"
                       "    WC3_DIRECT_CALL(L_0000000D, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL(L_00000099, c);") ||
        !strstr(out.p, "/* WC3_DIRECT_CALL(L_0000000D, c); */") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_LEAF(L_00000001, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_BARE(L_00000016, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_DEPTH(L_00000003, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL(L_00000001, c);") ||
        strstr(out.p, "WC3_DIRECT_TAIL(L_00000003, c);") ||
        strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000D") ||
        strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000099") ||
        strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000007") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000003") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000008") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000009") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_0000000A") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_0000000B") ||
        strstr(out.p, "WC3_DIRECT_TAIL_LEAF(L_00000003")) {
        fprintf(stderr, "leaf_call self-test failed: funcs=%zu leafs=%zu "
                        "bare_leafs=%zu ret_leafs=%zu depths=%zu known=%zu "
                        "unsafe=%zu guards=%zu calls=%zu tails=%zu leaf_rw=%zu "
                        "bare_rw=%zu depth_rw=%zu clean_rw=%zu gs_rw=%zu "
                        "tail_leaf_rw=%zu tail_bare_rw=%zu "
                        "tail_depth_candidates=%zu "
                        "tail_depth_safe_candidates=%zu tail_depth_rw=%zu\n",
                funcs, leafs.n, bare_leafs.n, ret_leafs.n, depths.n, known.n,
                unsafe.n, guards.n, calls, tails, leaf_rw, bare_rw, depth_rw,
                clean_rw, gs_rw, tail_leaf_rw, tail_bare_rw,
                tail_depth_candidates, tail_depth_safe_candidates,
                tail_depth_rw);
        return 1;
    }
    puts("leaf_call self-test: OK");
    free(out.p);
    free(masked);
    free(text);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(unsafe.p);
    free(guards.p);
    return 0;
}


#endif /* WC3_LIFT_LEAF_CALL_REWRITE_H */

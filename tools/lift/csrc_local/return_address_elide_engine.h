/* Analysis, index, rewrite and report engine for
 * return_address_elide.c.  Moved verbatim out of the pass to keep its
 * source under R4; include it where the block used to sit. */
#ifndef WC3_LIFT_RETURN_ADDRESS_ELIDE_ENGINE_H
#define WC3_LIFT_RETURN_ADDRESS_ELIDE_ENGINE_H

static void analyze_body(const char *body, size_t body_len,
                         const char *va, const InfoVec *cleanup,
                         int *out_unsafe, StrVec *out_tails,
                         int *out_tail_unknown)
{
    size_t n = 0, i;
    char **raw = split_lines(body, body_len, &n);
    char **lines = (char **)xrealloc(NULL, (n ? n : 1) * sizeof(*lines));
    Label *labels = NULL;
    size_t nlabels = 0, caplabels = 0;
    int *depth_before = NULL, *depth_after = NULL;
    long *ebp_writes = NULL;
    size_t nebp = 0, capebp = 0;
    long prologue = -1;
    int prologue_ok = 0;
    int frame_rel_set = 0;
    long frame_rel = LONG_MIN;
    StateSet *states = NULL;
    long *work = NULL;
    size_t nwork = 0;
    int unsafe = 0, tail_unknown = 0;
    int saw_known_call = 0;
    StrVec tails = {0};
    int depth = 0;

    for (i = 0; i < n; i++) {
        clean_line_inplace(raw[i]);
        lines[i] = raw[i];
    }
    free(raw);
    if (n == 0) {
        free(lines);
        *out_unsafe = 0;
        *out_tails = tails;
        *out_tail_unknown = 0;
        return;
    }

    for (i = 0; i < n; i++) {
        size_t p = skip_ws(lines[i], strlen(lines[i]), 0);
        size_t m = strlen(lines[i]);
        if (p + 2 <= m && lines[i][p] == 'L' && lines[i][p + 1] == '_') {
            size_t q = p + 2;
            while (q < m && is_hex((unsigned char)lines[i][q])) q++;
            if (q > p + 2) {
                size_t z = skip_ws(lines[i], m, q);
                if (z < m && lines[i][z] == ':') {
                    if (nlabels == caplabels) {
                        caplabels = caplabels ? caplabels * 2 : 16;
                        labels = (Label *)xrealloc(
                            labels, caplabels * sizeof(*labels));
                    }
                    labels[nlabels].name = xstrndup(lines[i] + p, q - p);
                    labels[nlabels].line = (long)i;
                    nlabels++;
                }
            }
        }
    }

    depth_before = (int *)xrealloc(NULL, n * sizeof(*depth_before));
    depth_after = (int *)xrealloc(NULL, n * sizeof(*depth_after));
    for (i = 0; i < n; i++) {
        size_t k;
        depth_before[i] = depth;
        for (k = 0; k < strlen(lines[i]); k++) {
            if (lines[i][k] == '{') depth++;
            else if (lines[i][k] == '}') depth--;
        }
        depth_after[i] = depth;
    }

    for (i = 0; i < n; i++) {
        if (has_ebp_assign(lines[i], strlen(lines[i]))) {
            if (nebp == capebp) {
                capebp = capebp ? capebp * 2 : 16;
                ebp_writes = (long *)xrealloc(
                    ebp_writes, capebp * sizeof(*ebp_writes));
            }
            ebp_writes[nebp++] = (long)i;
        }
    }
    for (i = 0; i < n; i++) {
        if (has_prologue(lines[i], strlen(lines[i]))) {
            prologue = (long)i;
            break;
        }
    }

    if (prologue >= 0) {
        int others = 0;
        size_t k;
        for (k = 0; k < nebp; k++) {
            long w = ebp_writes[k];
            if (w != prologue &&
                !has_pop32_ebp_assign(lines[w], strlen(lines[w]))) {
                others = 1;
                break;
            }
        }
        if (!others) prologue_ok = 1;
    }

    states = (StateSet *)xrealloc(NULL, n * sizeof(*states));
    memset(states, 0, n * sizeof(*states));
    state_add(&states[0], 0);
    work = (long *)xrealloc(NULL, sizeof(*work));
    work[nwork++] = 0;

    {
        size_t analysis_steps = 0;
        while (nwork) {
        long li = work[--nwork];
        StateSet snap;
        if (++analysis_steps > 10000000) {
            fprintf(stderr, "return_address_elide: analysis did not converge "
                            "for L_%s (lines=%zu work=%zu)\n",
                    va, n, nwork);
            exit(3);
        }
        size_t si;
        if (li < 0 || (size_t)li >= n) continue;
        snap = state_clone(&states[li]);
        for (si = 0; si <= snap.n; si++) {
            long delta, incoming;
            const char *line;
            char *rest, *tmp;
            ReadSpan *reads;
            size_t nreads, r;
            size_t push_start, push_end, arg_start, arg_end;
            size_t op_start, op_end;
            long add;
            char *stripped;

            if (si == snap.n) {
                if (!snap.unknown) break;
                incoming = LONG_MIN;
            } else {
                incoming = snap.v[si];
            }
            delta = incoming;
            line = lines[li];

            reads = collect_reads(line, strlen(line), "ebp", &nreads);
            for (r = 0; r < nreads; r++) {
                long off = reads[r].has_off ? reads[r].off : 0;
                if (!reads[r].has_off && reads[r].off != 0) { /* unreachable */ }
                if (frame_rel == LONG_MIN || frame_rel + off == 0)
                    unsafe = 1;
            }
            free(reads);

            reads = collect_reads(line, strlen(line), "esp", &nreads);
            for (r = 0; r < nreads; r++) {
                long off = reads[r].has_off ? reads[r].off : 0;
                if (delta == LONG_MIN || delta + off == 0)
                    unsafe = 1;
            }
            rest = sub_spans(line, strlen(line), reads, nreads);
            free(reads);
            {
                ReadSpan *ebps = collect_reads(rest, strlen(rest), "ebp",
                                               &nreads);
                tmp = sub_spans(rest, strlen(rest), ebps, nreads);
                free(ebps);
                free(rest);
                rest = tmp;
            }

            if (find_push32(rest, strlen(rest), 0, &push_start, &push_end,
                            &arg_start, &arg_end)) {
                char *arg = xstrndup(rest + arg_start, arg_end - arg_start);
                if (strstr(arg, "c->esp") != NULL) unsafe = 1;
                if (strstr(arg, "c->ebp") != NULL && has_call(line, strlen(line)))
                    unsafe = 1;
                free(arg);
                if (delta != LONG_MIN) delta -= 4;
                {
                    Buf b = {0};
                    buf_add(&b, rest, push_start);
                    buf_ch(&b, ' ');
                    buf_add(&b, rest + push_end, strlen(rest) - push_end);
                    free(rest);
                    rest = buf_take(&b);
                }
            }

            if (find_pop32(rest, strlen(rest), 0, &push_start, &push_end)) {
                if (delta == LONG_MIN || delta == 0) {
                    if (delta == 0) {
                        if (saw_known_call)
                            ra_diag_inc(&ra_diag_pop0_known);
                        else
                            ra_diag_inc(&ra_diag_pop0_other);
                    } else {
                        if (saw_known_call)
                            ra_diag_inc(&ra_diag_popunk_known);
                        else
                            ra_diag_inc(&ra_diag_popunk_other);
                    }
                    unsafe = 1;
                } else {
                    delta += 4;
                }
            }

            if (find_esp_op(rest, strlen(rest), "+=", &op_start, &add,
                            &op_end)) {
                delta = (delta == LONG_MIN) ? LONG_MIN : delta + add;
                tmp = remove_esp_op(rest, strlen(rest), "+=");
                free(rest);
                rest = tmp;
            }
            if (find_esp_op(rest, strlen(rest), "-=", &op_start, &add,
                            &op_end)) {
                delta = (delta == LONG_MIN) ? LONG_MIN : delta - add;
                tmp = remove_esp_op(rest, strlen(rest), "-=");
                free(rest);
                rest = tmp;
            }

            if (find_flags_add(rest, strlen(rest), &add)) {
                delta = (delta == LONG_MIN) ? LONG_MIN : delta + add;
                tmp = remove_esp_assign(rest, strlen(rest));
                free(rest);
                rest = tmp;
            } else if (has_esp_assign_ebp(rest, strlen(rest))) {
                delta = frame_rel;
                tmp = remove_esp_assign(rest, strlen(rest));
                free(rest);
                rest = tmp;
            } else if (has_esp_assign(rest, strlen(rest))) {
                delta = LONG_MIN;
                tmp = remove_esp_assign(rest, strlen(rest));
                free(rest);
                rest = tmp;
            }

            if (li == prologue && prologue_ok) {
                if (!frame_rel_set) {
                    frame_rel = (delta == LONG_MIN) ? LONG_MIN : delta;
                    frame_rel_set = 1;
                } else if (delta == LONG_MIN || frame_rel != delta) {
                    frame_rel = LONG_MIN;
                }
            }
            if (li == prologue) {
                tmp = replace_literal(rest, strlen(rest), "c->esp");
                free(rest);
                rest = tmp;
            }
            if (strstr(rest, "c->esp") != NULL) unsafe = 1;

            {
                long call_cleanup = 0;
                int call_kind = line_call_cleanup(line, strlen(line),
                                                  cleanup, &call_cleanup);
                if (call_kind < 0) {
                    delta = LONG_MIN;
                    saw_known_call = 0;
                } else if (call_kind > 0) {
                    saw_known_call = 1;
                    if (delta != LONG_MIN) delta += call_cleanup;
                }
            }

            if (has_ebp_assign(rest, strlen(rest))) {
                if (li == prologue) {
                    tmp = replace_literal(rest, strlen(rest), "c->ebp");
                    free(rest);
                    rest = tmp;
                } else if (has_pop32_ebp_assign(rest, strlen(rest))) {
                    frame_rel = LONG_MIN;
                    tmp = replace_literal(rest, strlen(rest), "c->ebp");
                    free(rest);
                    rest = tmp;
                } else {
                    unsafe = 1;
                }
            }
            if (strstr(rest, "c->ebp") != NULL) unsafe = 1;

            collect_direct_tails(line, strlen(line), &tails);
            {
                size_t before = tails.n;
                collect_dispatch_tails(line, strlen(line), &tails);
                for (r = before; r < tails.n; r++) {
                    unsigned long t = strtoul(tails.v[r], NULL, 16);
                    if (t >= HLE_LO && t < HLE_HI) {
                        tail_unknown = 1;
                        free(tails.v[r]);
                        memmove(&tails.v[r], &tails.v[r + 1],
                                (tails.n - r - 1) * sizeof(*tails.v));
                        tails.n--;
                        r--;
                    }
                }
            }
            if (has_dispatch_jmp(line, strlen(line))) {
                size_t nd = 0, ndir = 0;
                StrVec probe = {0};
                nd = (size_t)collect_dispatch_tails(line, strlen(line), &probe);
                ndir = (size_t)collect_direct_tails(line, strlen(line), &probe);
                strvec_free(&probe);
                if (nd == 0 && ndir == 0) tail_unknown = 1;
            }

            stripped = trim_dup(line);
            if (has_return(line, strlen(line)) && !starts_with_if(stripped)) {
                free(stripped);
                free(rest);
                continue;
            }

            {
                char *target = NULL;
                if (find_goto(line, strlen(line), &target)) {
                    long tl = find_label(labels, nlabels, target);
                    if (tl >= 0 && state_add(&states[tl], delta)) {
                        work = (long *)xrealloc(
                            work, (nwork + 1) * sizeof(*work));
                        work[nwork++] = tl;
                    }
                    free(target);
                    if (!starts_with_if(stripped)) {
                        free(stripped);
                        free(rest);
                        continue;
                    }
                    if ((size_t)li + 1 < n &&
                        state_add(&states[li + 1], incoming)) {
                        work = (long *)xrealloc(
                            work, (nwork + 1) * sizeof(*work));
                        work[nwork++] = li + 1;
                    }
                    free(stripped);
                    free(rest);
                    continue;
                }
            }

            if (starts_with_if(stripped)) {
                if (strchr(stripped, '{') != NULL) {
                    long end = match_end((size_t)li, n, depth_before,
                                         depth_after, lines);
                    if (end + 1 < (long)n &&
                        state_add(&states[end + 1], incoming)) {
                        work = (long *)xrealloc(
                            work, (nwork + 1) * sizeof(*work));
                        work[nwork++] = end + 1;
                    }
                } else {
                    unsafe = 1;
                }
            }

            if (starts_with_loop(stripped)) {
                if (strstr(stripped, "push32") != NULL ||
                    strstr(stripped, "pop32") != NULL ||
                    strstr(stripped, "c->esp") != NULL) unsafe = 1;
                if ((size_t)li + 1 < n &&
                    state_add(&states[li + 1], incoming)) {
                    work = (long *)xrealloc(work,
                                            (nwork + 1) * sizeof(*work));
                    work[nwork++] = li + 1;
                }
            }

            if ((size_t)li + 1 < n &&
                state_add(&states[li + 1], delta)) {
                work = (long *)xrealloc(work, (nwork + 1) * sizeof(*work));
                work[nwork++] = li + 1;
            }
            free(stripped);
            free(rest);
        }
        state_free(&snap);
        }
    }

    for (i = 0; i < n; i++) free(lines[i]);
    free(lines);
    for (i = 0; i < nlabels; i++) free(labels[i].name);
    free(labels);
    free(depth_before);
    free(depth_after);
    free(ebp_writes);
    for (i = 0; i < n; i++) state_free(&states[i]);
    free(states);
    free(work);

    *out_unsafe = unsafe;
    *out_tails = tails;
    *out_tail_unknown = tail_unknown;
}

/* Parse only the return-cleanup metadata of a function.  A normal `ret`
 * removes a fixed number of bytes (return address plus stdcall arguments);
 * a tail call removes whatever the ultimate tail target's `ret` removes.
 * Anything that cannot be resolved to exactly one value keeps the summary
 * unknown, which makes the caller-side analysis fall back to the old
 * conservative `delta = unknown` rule. */
static void analyze_meta(const char *body, size_t body_len,
                         int *out_has_normal, int *out_normal_known,
                         long *out_normal_cleanup, StrVec *out_tails,
                         int *out_tail_unknown)
{
    size_t n = 0, i;
    char **raw = split_lines(body, body_len, &n);
    char **lines = (char **)xrealloc(NULL, (n ? n : 1) * sizeof(*lines));
    StrVec tails = {0};
    int has_normal = 0, normal_have = 0, normal_bad = 0;
    long normal_val = 0;
    int tail_unknown = 0, tail_pending = 0;

    for (i = 0; i < n; i++) {
        clean_line_inplace(raw[i]);
        lines[i] = raw[i];
    }
    free(raw);

    for (i = 0; i < n; i++) {
        const char *line = lines[i];
        size_t len = strlen(line);
        size_t before = tails.n;
        int nd, nj, has_djmp, line_has_tail, line_has_return;
        size_t r;

        nd = collect_direct_tails(line, len, &tails);
        nj = collect_dispatch_tails(line, len, &tails);
        has_djmp = has_dispatch_jmp(line, len);
        for (r = before; r < tails.n; r++) {
            unsigned long t = strtoul(tails.v[r], NULL, 16);
            if (t >= HLE_LO && t < HLE_HI) {
                tail_unknown = 1;
                free(tails.v[r]);
                memmove(&tails.v[r], &tails.v[r + 1],
                        (tails.n - r - 1) * sizeof(*tails.v));
                tails.n--;
                r--;
            }
        }
        if (has_djmp && nd + nj == 0) tail_unknown = 1;
        if (strstr(line, "WC3_DIRECT_TAIL(") != NULL && nd == 0)
            tail_unknown = 1;

        line_has_tail = (nd + nj > 0) || has_djmp ||
                        strstr(line, "WC3_DIRECT_TAIL(") != NULL;
        line_has_return = strstr(line, "return;") != NULL;

        if (line_has_tail) {
            /* A tail does not return through this function's own `ret`; its
             * cleanup follows the tail target. */
            if (!line_has_return) tail_pending = 1;
            else tail_pending = 0;
            continue;
        }
        if (line_has_return) {
            if (tail_pending) {
                tail_pending = 0;
            } else {
                long v;
                has_normal = 1;
                if (parse_ret_cleanup(line, len, &v)) {
                    if (!normal_have) {
                        normal_have = 1;
                        normal_val = v;
                    } else if (normal_val != v) {
                        normal_bad = 1;
                    }
                } else {
                    normal_bad = 1;
                }
            }
            continue;
        }
        if (tail_pending) {
            const char *q = line;
            while (*q && isspace((unsigned char)*q)) q++;
            if (*q && strcmp(q, "}") != 0) tail_pending = 0;
        }
    }

    for (i = 0; i < n; i++) free(lines[i]);
    free(lines);

    *out_has_normal = has_normal;
    *out_normal_known = has_normal && normal_have && !normal_bad;
    *out_normal_cleanup = normal_val;
    *out_tails = tails;
    *out_tail_unknown = tail_unknown;
}

/* ---- function index and closure -------------------------------------- */

static void info_free(FuncInfo *f)
{
    free(f->body);
    strvec_free(&f->tail_targets);
    memset(f, 0, sizeof(*f));
}

static void infovec_free(InfoVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) info_free(&v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = v->cap = 0;
}

static int cmp_info(const void *a, const void *b)
{
    return strcmp(((const FuncInfo *)a)->va, ((const FuncInfo *)b)->va);
}

static FuncInfo *info_lookup(InfoVec *v, const char *va)
{
    size_t lo = 0, hi = v->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(va, v->v[mid].va);
        if (c == 0) return &v->v[mid];
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

static InfoVec index_functions(const char *text, size_t n,
                               const InfoVec *cleanup)
{
    InfoVec v = {0};
    size_t nspans = 0, i;
    FuncSpan *spans = find_functions(text, n, &nspans);
    v.v = (FuncInfo *)xrealloc(NULL, (nspans ? nspans : 1) *
                               sizeof(*v.v));
    v.cap = nspans ? nspans : 1;
    for (i = 0; i < nspans; i++) {
        FuncInfo *f = &v.v[v.n];
        size_t len = spans[i].end - spans[i].start;
        memset(f, 0, sizeof(*f));
        memcpy(f->va, spans[i].va, 9);
        f->body = xstrndup(text + spans[i].start, len);
        f->body_len = len;
        analyze_body(f->body, len, f->va, cleanup,
                     &f->reads_return_address,
                     &f->tail_targets, &f->tail_unknown);
        v.n++;
    }
    free(spans);
    qsort(v.v, v.n, sizeof(*v.v), cmp_info);
    /* Python's dict keeps the last body for a duplicate VA.  The corpus has
     * unique VAs; keep the first sorted entry if that ever changes. */
    {
        size_t w = 0;
        for (i = 0; i < v.n; i++) {
            if (w > 0 && strcmp(v.v[w - 1].va, v.v[i].va) == 0) {
                info_free(&v.v[i]);
                continue;
            }
            if (w != i) v.v[w] = v.v[i];
            w++;
        }
        v.n = w;
    }
    return v;
}

/* Phase-A metadata pass: extract bodies, but keep only the return-cleanup
 * summary and tail targets.  Bodies are freed immediately so the whole
 * 202k-function corpus fits in memory. */
static InfoVec index_meta(const char *text, size_t n)
{
    InfoVec v = {0};
    size_t nspans = 0, i;
    FuncSpan *spans = find_functions(text, n, &nspans);
    v.v = (FuncInfo *)xrealloc(NULL, (nspans ? nspans : 1) * sizeof(*v.v));
    v.cap = nspans ? nspans : 1;
    for (i = 0; i < nspans; i++) {
        FuncInfo *f = &v.v[v.n];
        size_t len = spans[i].end - spans[i].start;
        memset(f, 0, sizeof(*f));
        memcpy(f->va, spans[i].va, 9);
        f->body = xstrndup(text + spans[i].start, len);
        f->body_len = len;
        analyze_meta(f->body, len, &f->has_normal_ret,
                     &f->normal_cleanup_known, &f->normal_cleanup,
                     &f->tail_targets, &f->tail_unknown);
        free(f->body);
        f->body = NULL;
        f->body_len = 0;
        v.n++;
    }
    free(spans);
    qsort(v.v, v.n, sizeof(*v.v), cmp_info);
    {
        size_t w = 0;
        for (i = 0; i < v.n; i++) {
            if (w > 0 && strcmp(v.v[w - 1].va, v.v[i].va) == 0) {
                FuncInfo *keep = &v.v[w - 1];
                FuncInfo *dup = &v.v[i];
                size_t k;
                if (dup->has_normal_ret) {
                    if (!keep->has_normal_ret) {
                        keep->has_normal_ret = 1;
                        keep->normal_cleanup_known = dup->normal_cleanup_known;
                        keep->normal_cleanup = dup->normal_cleanup;
                    } else if (!keep->normal_cleanup_known ||
                               !dup->normal_cleanup_known ||
                               keep->normal_cleanup != dup->normal_cleanup) {
                        keep->normal_cleanup_known = 0;
                    }
                }
                if (dup->tail_unknown) keep->tail_unknown = 1;
                for (k = 0; k < dup->tail_targets.n; k++)
                    strvec_push(&keep->tail_targets,
                                dup->tail_targets.v[k]);
                info_free(dup);
                continue;
            }
            if (w != i) v.v[w] = v.v[i];
            w++;
        }
        v.n = w;
    }
    return v;
}

/* Resolve each function's `ret` cleanup through tail calls.  A function is
 * resolved only when every normal return path and every tail path agrees on
 * one value; cycles, unknown tails and HLE tails stay unknown. */
static void compute_cleanup_closures(InfoVec *infos)
{
    int changed = 1;
    size_t i;
    for (i = 0; i < infos->n; i++) {
        infos->v[i].cleanup_known = 0;
        infos->v[i].cleanup = 0;
    }
    while (changed) {
        changed = 0;
        for (i = 0; i < infos->n; i++) {
            FuncInfo *f = &infos->v[i];
            int unknown = f->tail_unknown;
            int have = 0;
            long val = 0;
            size_t k;
            if (f->cleanup_known) continue;
            if (f->has_normal_ret) {
                if (!f->normal_cleanup_known) {
                    unknown = 1;
                } else {
                    have = 1;
                    val = f->normal_cleanup;
                }
            }
            for (k = 0; k < f->tail_targets.n && !unknown; k++) {
                FuncInfo *t = info_lookup(infos, f->tail_targets.v[k]);
                if (t == NULL || !t->cleanup_known) {
                    unknown = 1;
                    break;
                }
                if (!have) {
                    have = 1;
                    val = t->cleanup;
                } else if (val != t->cleanup) {
                    unknown = 1;
                }
            }
            if (unknown || !have) continue;
            f->cleanup = val;
            f->cleanup_known = 1;
            changed = 1;
        }
    }
}

static void compute_tail_closures(InfoVec *infos)
{
    int changed = 1;
    while (changed) {
        size_t i;
        changed = 0;
        for (i = 0; i < infos->n; i++) {
            FuncInfo *f = &infos->v[i];
            size_t k;
            if (f->reads_return_address) continue;
            if (f->tail_unknown) {
                f->reads_return_address = 1;
                changed = 1;
                continue;
            }
            for (k = 0; k < f->tail_targets.n; k++) {
                FuncInfo *t = info_lookup(infos, f->tail_targets.v[k]);
                if (!t || t->reads_return_address) {
                    f->reads_return_address = 1;
                    changed = 1;
                    break;
                }
            }
        }
    }
}

/* ---- global function index (two-phase mode) -------------------------- */

static char *slurp_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *text;
    if (!f) {
        fprintf(stderr, "return_address_elide: cannot read %s\n", path);
        exit(2);
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "return_address_elide: cannot read %s\n", path);
        exit(2);
    }
    text = (char *)xrealloc(NULL, (size_t)sz + 1);
    if (fread(text, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(text);
        fprintf(stderr, "return_address_elide: cannot read %s\n", path);
        exit(2);
    }
    fclose(f);
    text[sz] = 0;
    *out_n = (size_t)sz;
    return text;
}

/* -1: unknown target, 0: safe, 1: reads the entry [esp] slot. */
static int flagmap_lookup(const FlagMap *m, const char *va)
{
    size_t lo = 0, hi = m->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(va, m->v[mid].va);
        if (c == 0) return m->v[mid].reads ? 1 : 0;
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return -1;
}

static void flagmap_push(FlagMap *m, const char *va, int reads)
{
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 256;
        m->v = (MapEntry *)xrealloc(m->v, m->cap * sizeof(*m->v));
    }
    memcpy(m->v[m->n].va, va, 9);
    m->v[m->n].reads = reads ? 1 : 0;
    m->n++;
}

static void flagmap_free(FlagMap *m)
{
    free(m->v);
    m->v = NULL;
    m->n = m->cap = 0;
}

static FlagMap flagmap_from_infos(InfoVec *infos)
{
    FlagMap m = {0};
    size_t i;
    for (i = 0; i < infos->n; i++)
        flagmap_push(&m, infos->v[i].va, infos->v[i].reads_return_address);
    return m;
}

static FlagMap load_index(const char *path)
{
    FlagMap m = {0};
    size_t n = 0, pos = 0;
    char prev[9] = {0};
    char *text = slurp_file(path, &n);
    while (pos < n) {
        size_t start = pos, end;
        int k;
        while (pos < n && text[pos] != '\n') pos++;
        end = pos;
        if (pos < n) pos++;
        if (end > start && text[end - 1] == '\r') end--;
        if (end == start) continue;
        if (end - start != 10 || text[start + 8] != ' ' ||
            (text[start + 9] != '0' && text[start + 9] != '1')) {
            fprintf(stderr,
                    "return_address_elide: malformed index line in %s\n", path);
            exit(2);
        }
        for (k = 0; k < 8; k++) {
            if (!is_hex((unsigned char)text[start + k])) {
                fprintf(stderr,
                        "return_address_elide: malformed index line in %s\n",
                        path);
                exit(2);
            }
        }
        {
            char va[9];
            memcpy(va, text + start, 8);
            va[8] = 0;
            /* write_index emits sorted unique VAs.  Refuse to binary-search
             * anything else instead of silently mis-resolving a target. */
            if (m.n > 0 && strcmp(prev, va) >= 0) {
                fprintf(stderr,
                        "return_address_elide: unsorted/duplicate index entry "
                        "%s in %s\n", va, path);
                exit(2);
            }
            memcpy(prev, va, 9);
            flagmap_push(&m, va, text[start + 9] == '1');
        }
    }
    free(text);
    return m;
}

static int write_index(const char *path, InfoVec *infos)
{
    FILE *f = fopen(path, "wb");
    size_t i;
    if (!f) {
        fprintf(stderr, "return_address_elide: cannot write %s\n", path);
        return 2;
    }
    for (i = 0; i < infos->n; i++) {
        if (fprintf(f, "%s %d\n", infos->v[i].va,
                    infos->v[i].reads_return_address ? 1 : 0) < 0) {
            fclose(f);
            fprintf(stderr, "return_address_elide: cannot write %s\n", path);
            return 2;
        }
    }
    if (fclose(f) != 0) {
        fprintf(stderr, "return_address_elide: cannot write %s\n", path);
        return 2;
    }
    return 0;
}

typedef void (*IndexTaskFn)(size_t index, void *ctx);

typedef struct {
    size_t n;
    size_t next;
    IndexTaskFn fn;
    void *ctx;
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#endif
} IndexWork;

#if defined(_WIN32)
static DWORD WINAPI index_worker(LPVOID arg)
{
    IndexWork *w = (IndexWork *)arg;
    for (;;) {
        size_t i;
        EnterCriticalSection(&w->lock);
        i = w->next;
        if (i < w->n) w->next = i + 1;
        LeaveCriticalSection(&w->lock);
        if (i >= w->n) break;
        w->fn(i, w->ctx);
    }
    return 0;
}
#endif

/* The per-file work is independent until the final merge/sort.  Four workers
 * turn the two full-corpus scans into the dominant-but-bounded part of a
 * configure instead of a single-threaded 50 s stall. */
static void index_parallel_for(size_t n, IndexTaskFn fn, void *ctx)
{
#if defined(_WIN32)
    SYSTEM_INFO si;
    unsigned jobs, created = 0, i;
    HANDLE threads[8];
    IndexWork w;

    GetSystemInfo(&si);
    jobs = si.dwNumberOfProcessors;
    if (jobs < 1) jobs = 1;
    if (jobs > 8) jobs = 8;
    if (jobs > n) jobs = (unsigned)n;
    if (jobs <= 1) {
        for (i = 0; i < n; i++) fn(i, ctx);
        return;
    }
    memset(&w, 0, sizeof(w));
    w.n = n;
    w.fn = fn;
    w.ctx = ctx;
    InitializeCriticalSection(&w.lock);
    for (i = 0; i < jobs; i++) {
        threads[created] = CreateThread(NULL, 0, index_worker, &w, 0, NULL);
        if (threads[created]) created++;
        else break;
    }
    if (created == 0) {
        DeleteCriticalSection(&w.lock);
        for (i = 0; i < n; i++) fn(i, ctx);
        return;
    }
    WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0; i < created; i++) CloseHandle(threads[i]);
    DeleteCriticalSection(&w.lock);
#else
    size_t i;
    for (i = 0; i < n; i++) fn(i, ctx);
#endif
}

static void dedup_meta_infos(InfoVec *v)
{
    size_t i, w = 0;
    for (i = 0; i < v->n; i++) {
        if (w > 0 && strcmp(v->v[w - 1].va, v->v[i].va) == 0) {
            FuncInfo *keep = &v->v[w - 1];
            FuncInfo *dup = &v->v[i];
            size_t k;
            if (dup->has_normal_ret) {
                if (!keep->has_normal_ret) {
                    keep->has_normal_ret = 1;
                    keep->normal_cleanup_known =
                        dup->normal_cleanup_known;
                    keep->normal_cleanup = dup->normal_cleanup;
                } else if (!keep->normal_cleanup_known ||
                           !dup->normal_cleanup_known ||
                           keep->normal_cleanup != dup->normal_cleanup) {
                    keep->normal_cleanup_known = 0;
                }
            }
            if (dup->tail_unknown) keep->tail_unknown = 1;
            for (k = 0; k < dup->tail_targets.n; k++)
                strvec_push(&keep->tail_targets,
                            dup->tail_targets.v[k]);
            info_free(dup);
            continue;
        }
        if (w != i) v->v[w] = v->v[i];
        w++;
    }
    v->n = w;
}

static void dedup_func_infos(InfoVec *v)
{
    size_t i, w = 0;
    for (i = 0; i < v->n; i++) {
        if (w > 0 && strcmp(v->v[w - 1].va, v->v[i].va) == 0) {
            FuncInfo *keep = &v->v[w - 1];
            FuncInfo *dup = &v->v[i];
            size_t k;
            if (dup->reads_return_address) keep->reads_return_address = 1;
            if (dup->tail_unknown) keep->tail_unknown = 1;
            for (k = 0; k < dup->tail_targets.n; k++)
                strvec_push(&keep->tail_targets, dup->tail_targets.v[k]);
            info_free(dup);
            continue;
        }
        if (w != i) v->v[w] = v->v[i];
        w++;
    }
    v->n = w;
}

typedef struct {
    const char *text;
    const FuncSpan *spans;
    FuncInfo *out;
} MetaSpanCtx;

static void meta_span_task(size_t i, void *p)
{
    MetaSpanCtx *c = (MetaSpanCtx *)p;
    FuncInfo *f = &c->out[i];
    size_t len = c->spans[i].end - c->spans[i].start;
    memset(f, 0, sizeof(*f));
    memcpy(f->va, c->spans[i].va, 9);
    analyze_meta(c->text + c->spans[i].start, len,
                 &f->has_normal_ret,
                 &f->normal_cleanup_known,
                 &f->normal_cleanup,
                 &f->tail_targets,
                 &f->tail_unknown);
}

static InfoVec index_meta_parallel(const char *text, size_t n)
{
    InfoVec v = {0};
    size_t nspans = 0;
    FuncSpan *spans = find_functions(text, n, &nspans);
    MetaSpanCtx ctx;

    v.v = (FuncInfo *)xrealloc(NULL, (nspans ? nspans : 1) *
                               sizeof(*v.v));
    v.cap = nspans ? nspans : 1;
    memset(v.v, 0, v.cap * sizeof(*v.v));
    ctx.text = text;
    ctx.spans = spans;
    ctx.out = v.v;
    index_parallel_for(nspans, meta_span_task, &ctx);
    v.n = nspans;
    free(spans);
    if (v.n > 1) qsort(v.v, v.n, sizeof(*v.v), cmp_info);
    dedup_meta_infos(&v);
    return v;
}

typedef struct {
    const char *text;
    const FuncSpan *spans;
    FuncInfo *out;
    const InfoVec *cleanup;
} FuncSpanCtx;

static void func_span_task(size_t i, void *p)
{
    FuncSpanCtx *c = (FuncSpanCtx *)p;
    FuncInfo *f = &c->out[i];
    size_t len = c->spans[i].end - c->spans[i].start;
    memset(f, 0, sizeof(*f));
    memcpy(f->va, c->spans[i].va, 9);
    analyze_body(c->text + c->spans[i].start, len, f->va, c->cleanup,
                 &f->reads_return_address,
                 &f->tail_targets, &f->tail_unknown);
}

static InfoVec index_functions_parallel(const char *text, size_t n,
                                        const InfoVec *cleanup)
{
    InfoVec v = {0};
    size_t nspans = 0;
    FuncSpan *spans = find_functions(text, n, &nspans);
    FuncSpanCtx ctx;

    v.v = (FuncInfo *)xrealloc(NULL, (nspans ? nspans : 1) *
                               sizeof(*v.v));
    v.cap = nspans ? nspans : 1;
    memset(v.v, 0, v.cap * sizeof(*v.v));
    ctx.text = text;
    ctx.spans = spans;
    ctx.out = v.v;
    ctx.cleanup = cleanup;
    index_parallel_for(nspans, func_span_task, &ctx);
    v.n = nspans;
    free(spans);
    if (v.n > 1) qsort(v.v, v.n, sizeof(*v.v), cmp_info);
    dedup_func_infos(&v);
    return v;
}

/* Phase A: analyze every function of every input, run one global tail
 * closure, and write the compact safety map.  Bodies are dropped right after
 * analysis so a multi-hundred-MB module can be indexed in one process. */
static int build_index(char **inputs, size_t ninputs, const char *out)
{
    InfoVec meta = {0};
    InfoVec all = {0};
    size_t i, unsafe = 0;

    /* Pass 1: collect ret-cleanup summaries for every function before
     * analyzing any caller.  A direct call's stack effect depends on the
     * callee's `ret`, which may live in another chunk or module. */
    for (i = 0; i < ninputs; i++) {
        size_t n = 0;
        char *text = slurp_file(inputs[i], &n);
        InfoVec part = index_meta_parallel(text, n);
        free(text);
        if (part.n) {
            meta.v = (FuncInfo *)xrealloc(
                meta.v, (meta.n + part.n) * sizeof(*meta.v));
            memcpy(meta.v + meta.n, part.v, part.n * sizeof(*part.v));
            meta.n += part.n;
        }
        meta.cap = meta.n;
        free(part.v);
    }
    if (meta.n > 1) qsort(meta.v, meta.n, sizeof(*meta.v), cmp_info);
    {
        size_t w = 0;
        for (i = 0; i < meta.n; i++) {
            if (w > 0 && strcmp(meta.v[w - 1].va, meta.v[i].va) == 0) {
                FuncInfo *keep = &meta.v[w - 1];
                FuncInfo *dup = &meta.v[i];
                size_t k;
                if (dup->has_normal_ret) {
                    if (!keep->has_normal_ret) {
                        keep->has_normal_ret = 1;
                        keep->normal_cleanup_known =
                            dup->normal_cleanup_known;
                        keep->normal_cleanup = dup->normal_cleanup;
                    } else if (!keep->normal_cleanup_known ||
                               !dup->normal_cleanup_known ||
                               keep->normal_cleanup != dup->normal_cleanup) {
                        keep->normal_cleanup_known = 0;
                    }
                }
                if (dup->tail_unknown) keep->tail_unknown = 1;
                for (k = 0; k < dup->tail_targets.n; k++)
                    strvec_push(&keep->tail_targets,
                                dup->tail_targets.v[k]);
                info_free(dup);
                continue;
            }
            if (w != i) meta.v[w] = meta.v[i];
            w++;
        }
        meta.n = w;
    }
    compute_cleanup_closures(&meta);
    for (i = 0; i < meta.n; i++) {
        if (meta.v[i].cleanup_known) ra_diag_cleanup_known++;
        else ra_diag_cleanup_unknown++;
    }

    /* Pass 2: analyze each body with the global cleanup map. */
    ra_diag_threaded = 1;
    for (i = 0; i < ninputs; i++) {
        size_t n = 0;
        char *text = slurp_file(inputs[i], &n);
        InfoVec part = index_functions_parallel(text, n, &meta);
        free(text);
        if (part.n) {
            all.v = (FuncInfo *)xrealloc(
                all.v, (all.n + part.n) * sizeof(*all.v));
            memcpy(all.v + all.n, part.v, part.n * sizeof(*part.v));
            all.n += part.n;
        }
        all.cap = all.n;
        free(part.v);
    }
    ra_diag_threaded = 0;
    if (all.n > 1) qsort(all.v, all.n, sizeof(*all.v), cmp_info);
    /* Merge duplicate VAs conservatively: either body reading the slot or an
     * unresolved tail makes the summary unsafe.  The corpus is expected to be
     * unique; this keeps a malformed duplicate from weakening the proof. */
    {
        size_t w = 0;
        for (i = 0; i < all.n; i++) {
            if (w > 0 && strcmp(all.v[w - 1].va, all.v[i].va) == 0) {
                FuncInfo *keep = &all.v[w - 1];
                FuncInfo *dup = &all.v[i];
                size_t k;
                if (dup->reads_return_address) keep->reads_return_address = 1;
                if (dup->tail_unknown) keep->tail_unknown = 1;
                for (k = 0; k < dup->tail_targets.n; k++)
                    strvec_push(&keep->tail_targets, dup->tail_targets.v[k]);
                info_free(dup);
                continue;
            }
            if (w != i) all.v[w] = all.v[i];
            w++;
        }
        all.n = w;
    }
    compute_tail_closures(&all);
    for (i = 0; i < all.n; i++)
        if (all.v[i].reads_return_address) unsafe++;
    i = (size_t)write_index(out, &all);
    if (i == 0)
        printf("return_address_elide: indexed %zu function(s), %zu unsafe\n",
               all.n, unsafe);
    if (getenv("WC3_RA_DIAG") != NULL) {
        fprintf(stderr,
                "return_address_elide diag: cleanup known=%llu unknown=%llu; "
                "call lines known=%llu unknown=%llu none=%llu; "
                "pop0 known=%llu other=%llu; popunknown known=%llu other=%llu\n",
                ra_diag_cleanup_known, ra_diag_cleanup_unknown,
                ra_diag_calls_known, ra_diag_calls_unknown,
                ra_diag_calls_none, ra_diag_pop0_known, ra_diag_pop0_other,
                ra_diag_popunk_known, ra_diag_popunk_other);
    }
    infovec_free(&meta);
    infovec_free(&all);
    return (int)i;
}

/* ---- code mask -------------------------------------------------------- */

static size_t find_sub(const char *s, size_t n, size_t from,
                       const char *needle)
{
    size_t m = strlen(needle), p;
    if (m == 0) return from;
    for (p = from; p + m <= n; p++)
        if (memcmp(s + p, needle, m) == 0) return p;
    return (size_t)-1;
}

static unsigned char *code_mask(const char *text, size_t n)
{
    unsigned char *mask = (unsigned char *)calloc(n ? n : 1, 1);
    size_t nspans = 0, i;
    FuncSpan *spans;
    if (!mask) die_oom();
    spans = find_functions(text, n, &nspans);
    for (i = 0; i < nspans; i++) {
        if (spans[i].end > spans[i].start)
            memset(mask + spans[i].start, 1, spans[i].end - spans[i].start);
    }
    free(spans);
    i = 0;
    while (i < n) {
        if (!mask[i]) { i++; continue; }
        if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
            size_t e = find_sub(text, n, i + 2, "*/");
            e = (e == (size_t)-1) ? n : e + 2;
            memset(mask + i, 0, e - i);
            i = e;
        } else if (text[i] == '/' && i + 1 < n && text[i + 1] == '/') {
            size_t e = find_sub(text, n, i + 2, "\n");
            e = (e == (size_t)-1) ? n : e;
            memset(mask + i, 0, e - i);
            i = e;
        } else if (text[i] == '"' || text[i] == '\'') {
            char quote = text[i];
            size_t j = i + 1;
            while (j < n) {
                if (text[j] == '\\') { j += 2; continue; }
                if (text[j] == quote) { j++; break; }
                j++;
            }
            if (j > n) j = n;
            memset(mask + i, 0, j - i);
            i = j;
        } else {
            i++;
        }
    }
    return mask;
}

static int is_code_match(size_t start, size_t end, const char *text,
                         const unsigned char *mask)
{
    size_t i;
    for (i = start; i < end; i++)
        if (!mask[i] && !is_space((unsigned char)text[i])) return 0;
    return 1;
}

/* ---- call-site transform --------------------------------------------- */

static int call_site_at(const char *s, size_t n, size_t from, CallSite *out)
{
    size_t p = from;
    while (p + 6 <= n) {
        size_t i;
        char ret[9];
        if (memcmp(s + p, "push32", 6) != 0) { p++; continue; }
        i = skip_ws(s, n, p + 6);
        if (i >= n || s[i] != '(') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != 'c') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ',') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i + 2 > n || s[i] != '0' || s[i + 1] != 'x') { p++; continue; }
        i += 2;
        if (!hex8_at(s, n, i, ret)) { p++; continue; }
        i += 8;
        if (i < n && s[i] == 'u') i++;
        i = skip_ws(s, n, i);
        if (i >= n || s[i] != ')') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ';') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        out->start = p;
        out->push_start = p;
        out->call_start = i;
        memcpy(out->ret, ret, 9);
        {
            size_t name_end;
            if (direct_call_name_at(s, n, i, &name_end)) {
                char target[9];
                i = skip_ws(s, n, name_end);
                if (i >= n || s[i] != '(') { p++; continue; }
                i = skip_ws(s, n, i + 1);
                if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') {
                    p++;
                    continue;
                }
                i += 2;
                if (!hex8_at(s, n, i, target)) { p++; continue; }
                i += 8;
                i = skip_ws(s, n, i);
                if (i >= n || s[i] != ',') { p++; continue; }
                i = skip_ws(s, n, i + 1);
                if (i >= n || s[i] != 'c') { p++; continue; }
                i = skip_ws(s, n, i + 1);
                if (i >= n || s[i] != ')') { p++; continue; }
                out->end = i + 1;
                memcpy(out->target, target, 9);
                return 1;
            }
        }
        if (word_at(s, n, i, "dispatch", &i)) {
            char target[9];
            i = skip_ws(s, n, i);
            if (i >= n || s[i] != '(') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != 'c') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != ',') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i + 2 > n || s[i] != '0' || s[i + 1] != 'x') {
                p++;
                continue;
            }
            i += 2;
            if (!hex8_at(s, n, i, target)) { p++; continue; }
            i += 8;
            if (i < n && s[i] == 'u') i++;
            i = skip_ws(s, n, i);
            if (i >= n || s[i] != ')') { p++; continue; }
            out->end = i + 1;
            memcpy(out->target, target, 9);
            return 1;
        }
        p++;
    }
    return 0;
}

static char *rewrite_push_prefix(const char *prefix, size_t n)
{
    size_t start, end, a, b;
    Buf out = {0};
    if (!find_push32(prefix, n, 0, &start, &end, &a, &b))
        return NULL;
    buf_add(&out, prefix, start);
    buf_str(&out, "c->esp -= 4;");
    buf_add(&out, prefix + end, n - end);
    return buf_take(&out);
}

typedef struct {
    char va[9];
    const char *body;
    size_t len;
} BodyEntry;

static int cmp_body_entry(const void *a, const void *b)
{
    return strcmp(((const BodyEntry *)a)->va, ((const BodyEntry *)b)->va);
}

static BodyEntry *build_bodies(const char *text, size_t n, size_t *out_n)
{
    size_t nspans = 0, i, w = 0;
    FuncSpan *spans = find_functions(text, n, &nspans);
    BodyEntry *v = (BodyEntry *)xrealloc(NULL, (nspans ? nspans : 1) *
                                        sizeof(*v));
    for (i = 0; i < nspans; i++) {
        memcpy(v[w].va, spans[i].va, 9);
        v[w].body = text + spans[i].start;
        v[w].len = spans[i].end - spans[i].start;
        w++;
    }
    free(spans);
    qsort(v, w, sizeof(*v), cmp_body_entry);
    /* Keep the last duplicate (Python dict assignment order). */
    if (w > 1) {
        size_t r = 0;
        for (i = 0; i < w; i++) {
            if (r > 0 && strcmp(v[r - 1].va, v[i].va) == 0)
                v[r - 1] = v[i];
            else
                v[r++] = v[i];
        }
        w = r;
    }
    *out_n = w;
    return v;
}

static void change_push(Report *r, const char *va, const char *before,
                        const char *after)
{
    if (r->nchanges == r->capchanges) {
        r->capchanges = r->capchanges ? r->capchanges * 2 : 8;
        r->changes = (Change *)xrealloc(
            r->changes, r->capchanges * sizeof(*r->changes));
    }
    memcpy(r->changes[r->nchanges].va, va, 9);
    memcpy(r->changes[r->nchanges].before_sha, before, 65);
    memcpy(r->changes[r->nchanges].after_sha, after, 65);
    r->nchanges++;
}

static char *transform_text(const char *text, size_t n, InfoVec *infos,
                            const FlagMap *map, Report *report)
{
    unsigned char *mask = code_mask(text, n);
    Buf out = {0};
    size_t last = 0, p = 0;
    CallSite site;
    while (call_site_at(text, n, p, &site)) {
        report->call_sites++;
        if (!is_code_match(site.start, site.end, text, mask)) {
            p = site.end;
            continue;
        }
        {
            unsigned long tva = strtoul(site.target, NULL, 16);
            if (tva >= HLE_LO && tva < HLE_HI) {
                report->skipped_hle++;
                p = site.end;
                continue;
            }
            if (map) {
                int reads = flagmap_lookup(map, site.target);
                if (reads < 0) {
                    report->skipped_unknown++;
                    p = site.end;
                    continue;
                }
                if (reads > 0) {
                    report->skipped_reads_ra++;
                    p = site.end;
                    continue;
                }
            } else {
                FuncInfo *info = info_lookup(infos, site.target);
                if (!info) {
                    report->skipped_unknown++;
                    p = site.end;
                    continue;
                }
                if (info->reads_return_address) {
                    report->skipped_reads_ra++;
                    p = site.end;
                    continue;
                }
            }
            if (strtoul(site.ret, NULL, 16) == 0) {
                report->skipped_unknown++;
                p = site.end;
                continue;
            }
            {
                size_t prefix_len = site.call_start - site.push_start;
                char *prefix = xstrndup(text + site.push_start, prefix_len);
                char *rewritten = rewrite_push_prefix(prefix, prefix_len);
                free(prefix);
                if (!rewritten) {
                    char msg[128];
                    snprintf(msg, sizeof(msg),
                             "could not rewrite push at %zu", site.start);
                    strvec_push(&report->errors, msg);
                    p = site.end;
                    continue;
                }
                buf_add(&out, text + last, site.push_start - last);
                buf_str(&out, rewritten);
                free(rewritten);
                last = site.call_start;
                report->elided++;
            }
        }
        p = site.end;
    }
    buf_add(&out, text + last, n - last);
    free(mask);
    if (report->elided == 0)
        return buf_take(&out);

    {
        size_t nb = 0, na = 0, ib = 0, ia = 0;
        BodyEntry *before = build_bodies(text, n, &nb);
        BodyEntry *after = build_bodies(out.p, out.n, &na);
        while (ib < nb || ia < na) {
            int cmp;
            if (ib >= nb) cmp = 1;
            else if (ia >= na) cmp = -1;
            else cmp = strcmp(before[ib].va, after[ia].va);
            if (cmp < 0) {
                char msg[64];
                snprintf(msg, sizeof(msg), "function set changed for L_%s",
                         before[ib].va);
                strvec_push(&report->errors, msg);
                ib++;
            } else if (cmp > 0) {
                char msg[64];
                snprintf(msg, sizeof(msg), "function set changed for L_%s",
                         after[ia].va);
                strvec_push(&report->errors, msg);
                ia++;
            } else {
                char *nb_norm = normalize_body(before[ib].body,
                                               before[ib].len);
                char *na_norm = normalize_body(after[ia].body,
                                               after[ia].len);
                if (strcmp(nb_norm, na_norm) != 0) {
                    char *sb = NULL, *sa = NULL;
                    char bsha[65], asha[65];
                    /* structural_body: canonicalize the two allowed forms. */
                    {
                        /* inline structural canonicalization */
                        Buf bb = {0};
                        size_t q = 0;
                        size_t len_b = strlen(nb_norm);
                        while (q < len_b) {
                            size_t ps, pe, pa, pb;
                            if (find_push32(nb_norm, len_b, q,
                                            &ps, &pe, &pa, &pb) &&
                                ps == q) {
                                buf_str(&bb, "SITE;");
                                q = pe;
                                continue;
                            }
                            if (memcmp(nb_norm + q, "c->esp", 6) == 0) {
                                size_t z = skip_ws(nb_norm, len_b,
                                                   q + 6);
                                if (z + 1 < len_b &&
                                    nb_norm[z] == '-' && nb_norm[z + 1] == '=') {
                                    z = skip_ws(nb_norm, len_b, z + 2);
                                    if (z < len_b && nb_norm[z] == '4') {
                                        size_t e = skip_ws(nb_norm,
                                                           len_b,
                                                           z + 1);
                                        if (e < len_b &&
                                            nb_norm[e] == ';') {
                                            buf_str(&bb, "SITE;");
                                            q = e + 1;
                                            continue;
                                        }
                                    }
                                }
                            }
                            buf_ch(&bb, nb_norm[q]);
                            q++;
                        }
                        sb = buf_take(&bb);
                    }
                    {
                        Buf ab = {0};
                        size_t q = 0;
                        size_t len_a = strlen(na_norm);
                        while (q < len_a) {
                            size_t ps, pe, pa, pb;
                            if (find_push32(na_norm, len_a, q,
                                            &ps, &pe, &pa, &pb) &&
                                ps == q) {
                                buf_str(&ab, "SITE;");
                                q = pe;
                                continue;
                            }
                            if (memcmp(na_norm + q, "c->esp", 6) == 0) {
                                size_t z = skip_ws(na_norm, len_a,
                                                   q + 6);
                                if (z + 1 < len_a &&
                                    na_norm[z] == '-' && na_norm[z + 1] == '=') {
                                    z = skip_ws(na_norm, len_a, z + 2);
                                    if (z < len_a && na_norm[z] == '4') {
                                        size_t e = skip_ws(na_norm,
                                                           len_a,
                                                           z + 1);
                                        if (e < len_a &&
                                            na_norm[e] == ';') {
                                            buf_str(&ab, "SITE;");
                                            q = e + 1;
                                            continue;
                                        }
                                    }
                                }
                            }
                            buf_ch(&ab, na_norm[q]);
                            q++;
                        }
                        sa = buf_take(&ab);
                    }
                    if (strcmp(sb, sa) != 0) {
                        char msg[64];
                        snprintf(msg, sizeof(msg),
                                 "unexpected body change in L_%s",
                                 before[ib].va);
                        strvec_push(&report->errors, msg);
                    } else {
                        body_sha(before[ib].body, before[ib].len, bsha);
                        body_sha(after[ia].body, after[ia].len, asha);
                        report->changed_functions++;
                        change_push(report, before[ib].va, bsha, asha);
                    }
                    free(sb);
                    free(sa);
                }
                free(nb_norm);
                free(na_norm);
                ib++;
                ia++;
            }
        }
        free(before);
        free(after);
    }
    return buf_take(&out);
}

/* ---- verification ----------------------------------------------------- */

static int verify_text(const char *text, size_t n, Report *report)
{
    int errors_before = (int)report->errors.n;
    if (report->elided && report->nchanges == 0)
        strvec_push(&report->errors,
                    "elided sites but no function-level change set");
    {
        size_t p = 0;
        while (p + 5 <= n) {
            size_t i;
            unsigned long target = 0;
            if (memcmp(text + p, "c->esp", 6) != 0 ||
                (p > 0 && is_word((unsigned char)text[p - 1]))) {
                p++;
                continue;
            }
            i = skip_ws(text, n, p + 6);
            if (i + 1 >= n || text[i] != '-' || text[i + 1] != '=') {
                p++;
                continue;
            }
            i = skip_ws(text, n, i + 2);
            if (i >= n || text[i] != '4') { p++; continue; }
            i = skip_ws(text, n, i + 1);
            if (i >= n || text[i] != ';') { p++; continue; }
            i = skip_ws(text, n, i + 1);
            if (word_at(text, n, i, "dispatch", &i)) {
                i = skip_ws(text, n, i);
                if (i >= n || text[i] != '(') { p++; continue; }
                i = skip_ws(text, n, i + 1);
                if (i >= n || text[i] != 'c') { p++; continue; }
                i = skip_ws(text, n, i + 1);
                if (i >= n || text[i] != ',') { p++; continue; }
                i = skip_ws(text, n, i + 1);
                if (i + 2 <= n && text[i] == '0' && text[i + 1] == 'x') {
                    char va[9];
                    i += 2;
                    if (!hex8_at(text, n, i, va)) { p++; continue; }
                    target = strtoul(va, NULL, 16);
                } else if (i + 2 <= n && text[i] == 'L' && text[i + 1] == '_') {
                    char va[9];
                    i += 2;
                    if (!hex8_at(text, n, i, va)) { p++; continue; }
                    target = strtoul(va, NULL, 16);
                } else {
                    p++;
                    continue;
                }
            } else if (direct_call_name_at(text, n, i, &i)) {
                char va[9];
                i = skip_ws(text, n, i);
                if (i >= n || text[i] != '(') { p++; continue; }
                i = skip_ws(text, n, i + 1);
                if (i + 2 > n || text[i] != 'L' || text[i + 1] != '_') {
                    p++;
                    continue;
                }
                i += 2;
                if (!hex8_at(text, n, i, va)) { p++; continue; }
                target = strtoul(va, NULL, 16);
            } else {
                p++;
                continue;
            }
            if (target >= HLE_LO && target < HLE_HI) {
                strvec_push(&report->errors, "HLE call was rewritten");
                break;
            }
            p++;
        }
    }
    return (int)report->errors.n == errors_before;
}

/* ---- report ----------------------------------------------------------- */

static int write_json_string(FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', f);
    while (*p) {
        switch (*p) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\b': fputs("\\b", f); break;
        case '\f': fputs("\\f", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (*p < 0x20) fprintf(f, "\\u%04x", *p);
            else fputc(*p, f);
        }
        p++;
    }
    fputc('"', f);
    return 0;
}

static void write_json_path(FILE *f, const char *s)
{
    size_t i;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    for (i = 0; i < n; i++) p[i] = s[i] == '\\' ? '/' : s[i];
    p[n] = '\0';
    write_json_string(f, p);
    free(p);
}

static int write_report(const char *path, Report *r)
{
    FILE *f;
    size_t i;
    if (!path) return 0;
    /* Text mode gives the CRLF newlines that Python's Path.write_text uses
     * on Windows; the JSON escapes themselves contain no raw newlines. */
    f = fopen(path, "w");
    if (!f) return -1;
    fputs("{\n  \"schema\": 1,\n  \"pass_id\": \"return_address_elide\",\n"
          "  \"files\": 1,\n  \"functions\": ", f);
    fprintf(f, "%zu,\n  \"call_sites\": %zu,\n  \"elided\": %zu,\n"
               "  \"skipped_reads_ra\": %zu,\n  \"skipped_unknown\": %zu,\n"
               "  \"skipped_hle\": %zu,\n  \"changed_functions\": %zu,\n"
               "  \"change_set\": [",
            r->functions, r->call_sites, r->elided, r->skipped_reads_ra,
            r->skipped_unknown, r->skipped_hle, r->changed_functions);
    for (i = 0; i < r->nchanges; i++) {
        fputs("\n    {\n      \"file\": ", f);
        write_json_path(f, r->file);
        fputs(",\n      \"va\": ", f);
        write_json_string(f, r->changes[i].va);
        fputs(",\n      \"pass_id\": \"return_address_elide\",\n"
              "      \"before_sha256\": ", f);
        write_json_string(f, r->changes[i].before_sha);
        fputs(",\n      \"after_sha256\": ", f);
        write_json_string(f, r->changes[i].after_sha);
        fputs(",\n      \"reason\": \"return-address store elided before a "
              "direct call whose target does not read [esp]\"\n    }", f);
        if (i + 1 != r->nchanges) fputc(',', f);
    }
    fputs(r->nchanges ? "\n  ],\n  \"errors\": [" : "],\n  \"errors\": [",
          f);
    if (r->errors.n) {
        for (i = 0; i < r->errors.n; i++) {
            fputs("\n    ", f);
            write_json_string(f, r->errors.v[i]);
            if (i + 1 != r->errors.n) fputc(',', f);
        }
        fputs("\n  ", f);
    }
    fprintf(f, "],\n  \"verdict\": \"%s\"\n}\n",
            r->errors.n ? "fail" : "pass");
    fclose(f);
    return 0;
}

static void report_free(Report *r)
{
    size_t i;
    free(r->file);
    free(r->output);
    free(r->changes);
    for (i = 0; i < r->errors.n; i++) free(r->errors.v[i]);
    free(r->errors.v);
    memset(r, 0, sizeof(*r));
}

static int process_file(const char *src, const char *dst, const FlagMap *map,
                        Report *report)
{
    char *text;
    size_t n;
    char *out;
    InfoVec infos;
    InfoVec meta;
    size_t i;
    FILE *f = fopen(src, "rb");
    long sz;
    if (!f) {
        fprintf(stderr, "return_address_elide: cannot read %s\n", src);
        return 2;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "return_address_elide: cannot read %s\n", src);
        return 2;
    }
    text = (char *)xrealloc(NULL, (size_t)sz + 1);
    if (fread(text, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(text);
        fprintf(stderr, "return_address_elide: cannot read %s\n", src);
        return 2;
    }
    fclose(f);
    text[sz] = 0;
    n = (size_t)sz;
    report->file = xstrdup(src);

    memset(&infos, 0, sizeof(infos));
    memset(&meta, 0, sizeof(meta));
    if (!map) {
        meta = index_meta(text, n);
        compute_cleanup_closures(&meta);
        infos = index_functions(text, n, &meta);
        compute_tail_closures(&infos);
    }
    {
        size_t nb = 0;
        BodyEntry *b = build_bodies(text, n, &nb);
        report->functions = nb;
        free(b);
    }
    out = transform_text(text, n, map ? NULL : &infos, map, report);
    verify_text(out, strlen(out), report);
    if (report->errors.n == 0 && dst) {
        const char *slash = strrchr(dst, '/');
        const char *bslash = strrchr(dst, '\\');
        const char *last = slash;
        if (bslash && (!last || bslash > last)) last = bslash;
        if (last && last != dst) {
            char *parent = xstrdup(dst);
            parent[(size_t)(last - dst)] = 0;
            {
                char *p;
                for (p = parent; *p; p++) {
                    if ((*p == '/' || *p == '\\') && p != parent && p[1]) {
                        char c = *p;
                        *p = 0;
                        make_dir(parent);
                        *p = c;
                    }
                }
                make_dir(parent);
            }
            free(parent);
        }
        f = fopen(dst, "wb");
        if (!f) {
            fprintf(stderr, "return_address_elide: cannot write %s\n", dst);
            free(out);
            free(text);
            infovec_free(&infos);
            return 2;
        }
        if (fwrite(out, 1, strlen(out), f) != strlen(out) || fclose(f) != 0) {
            fprintf(stderr, "return_address_elide: cannot write %s\n", dst);
            free(out);
            free(text);
            infovec_free(&infos);
            return 2;
        }
        report->output = xstrdup(dst);
    }
    free(out);
    free(text);
    infovec_free(&infos);
    infovec_free(&meta);
    for (i = 0; i < report->errors.n; i++)
        fprintf(stderr, "%s: %s\n", src, report->errors.v[i]);
    return report->errors.n ? 1 : 0;
}

/* ---- self-test -------------------------------------------------------- */


#endif /* WC3_LIFT_RETURN_ADDRESS_ELIDE_ENGINE_H */

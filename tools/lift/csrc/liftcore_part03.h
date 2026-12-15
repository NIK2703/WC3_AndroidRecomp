static void lf_summary_enqueue(Lifter *L, uint32_t addr)
{
    LfFlagSummary *s = lf_summary_lookup(L, addr);
    if (!s) s = lf_summary_insert(L, addr);
    if (!s) {
        L->summary_incomplete = 1;
        return;
    }
    if (s->queued) return;
    if (L->summary_qtail == L->summary_qcap) {
        size_t ncap = L->summary_qcap ? L->summary_qcap * 2 : 1024;
        uint32_t *nq = (uint32_t *)realloc(L->summary_queue,
                                           ncap * sizeof(uint32_t));
        if (!nq) {
            L->summary_incomplete = 1;
            return;
        }
        L->summary_queue = nq;
        L->summary_qcap = ncap;
    }
    s->queued = 1;
    L->summary_queue[L->summary_qtail++] = addr;
}

static int lf_summary_add_needed(Lifter *L, uint32_t addr, uint8_t mask)
{
    LfFlagSummary *s = lf_summary_lookup(L, addr);
    if (!s) s = lf_summary_insert(L, addr);
    if (!s) {
        L->summary_incomplete = 1;
        return 0;
    }
    mask = (uint8_t)(mask & LF_FLAG_ALL);
    if ((mask & (uint8_t)~s->exit_flags_needed) == 0) return 0;
    s->exit_flags_needed |= mask;
    /* Targets outside func_map have no lifted ret to update. */
    if (s->computed && lf_func_size(L, addr))
        lf_summary_enqueue(L, addr);
    return 1;
}

/* Re-run one function's liveness with its current exit_flags_needed and push
 * the resulting call/tail needs to the targets.  The initial pass below does
 * the same work on the already-decoded extent; the worklist uses this helper
 * when a function gains a needed flag after it was first visited. */
static void lf_summary_pass(Lifter *L, uint32_t addr)
{
    uint32_t size = lf_func_size(L, addr);
    InsnCopy *ins = NULL;
    int n = 0;
    uint32_t *labels = NULL;
    int nlabels = 0;
    uint8_t *role = NULL;
    LfFlagFuse *fuse = NULL;
    uint8_t *live_out = NULL;
    LfFlagSummary *s;
    LfFlagSummary cur;
    int i;

    if (!size) return;
    if (!lf_decode_extent(L, addr, size, &ins, &n, NULL) || n <= 0) {
        L->summary_incomplete = 1;
        free(ins);
        return;
    }
    labels = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
    if (!labels) {
        L->summary_incomplete = 1;
        free(ins);
        return;
    }
    for (i = 0; i < n; i++) labels[i] = (uint32_t)ins[i].insn.address;
    qsort(labels, (size_t)n, sizeof(uint32_t), u32_cmp);
    nlabels = 1;
    for (i = 1; i < n; i++)
        if (labels[i] != labels[nlabels - 1]) labels[nlabels++] = labels[i];

    s = lf_summary_lookup(L, addr);
    if (!s || !s->computed) {
        L->summary_incomplete = 1;
        free(labels); free(ins);
        return;
    }
    cur = *s;
    /* Tail jumps first: N(F) travels through the jump to the target's ret,
     * because the caller of F still needs those flags after the target
     * eventually returns.  flag_use() separately models what the jump itself
     * must keep live (target entry_reads and N(F) the target does not
     * definitely overwrite). */
    if (cur.exit_flags_needed) {
        for (i = 0; i < n; i++) {
            const char *m = ins[i].insn.mnemonic;
            if ((!strcmp(m, "jmp") || m[0] == 'j' ||
                 !strncmp(m, "loop", 4)) &&
                NOPS(&ins[i].insn) >= 1 &&
                OP(&ins[i].insn, 0)->type == X86_OP_IMM) {
                uint32_t target = (uint32_t)OP(&ins[i].insn, 0)->imm;
                if (target != addr && !label_has(labels, nlabels, target) &&
                    lf_func_size(L, target))
                    lf_summary_add_needed(L, target, cur.exit_flags_needed);
            }
        }
    }
    if (n > 0) {
        int save = L->flag_boundary;
        L->flag_boundary = 1;
        L->summary = cur;
        if (build_flag_plan(L, ins, n, labels, nlabels,
                            &role, &fuse, &live_out) < 0) {
            role = NULL; fuse = NULL; live_out = NULL;
            /* Without live_out the calls below keep the callee's old N. */
            L->summary_incomplete = 1;
        }
        L->flag_boundary = save;
    }
    if (live_out) {
        for (i = 0; i < n; i++) {
            const char *m = ins[i].insn.mnemonic;
            if (!strcmp(m, "call") && NOPS(&ins[i].insn) >= 1 &&
                OP(&ins[i].insn, 0)->type == X86_OP_IMM) {
                uint32_t target = (uint32_t)OP(&ins[i].insn, 0)->imm;
                lf_summary_add_needed(L, target, live_out[i]);
            }
        }
    }
    free(role); free(fuse); free(live_out);
    free(labels); free(ins);
}

/* A function whose address appears in the image may be reached by an
 * indirect call/jmp.  Such a caller cannot name the target, so it cannot
 * contribute to exit_flags_needed; the target must keep every flag it may
 * write visible at its ret.  Marking is global (relocation table plus code
 * immediates), not an address denylist. */
static void lf_mark_taken(Lifter *L, uint8_t *taken, uint32_t v)
{
    LfFlagSummary *s;
    int idx;
    if (!taken || v < L->image_lo || v >= L->image_hi) return;
    idx = lf_func_containing(L, v);
    if (idx < 0 || taken[idx]) return;
    taken[idx] = 1;
    s = lf_summary_lookup(L, L->func_map[idx].addr);
    if (s && s->computed)
        lf_summary_add_needed(L, L->func_map[idx].addr, LF_FLAG_ALL);
}

static void lf_scan_addr_taken(Lifter *L, uint8_t *taken,
                               const InsnCopy *ins, int n)
{
    int i, k;
    if (!taken) return;
    for (i = 0; i < n; i++) {
        const cs_insn *in = &ins[i].insn;
        const char *m = in->mnemonic;
        int direct = !strcmp(m, "call") || !strcmp(m, "jmp") ||
                     m[0] == 'j' || !strncmp(m, "loop", 4);
        for (k = 0; k < NOPS(in); k++) {
            const cs_x86_op *op = OP(in, k);
            uint32_t v;
            if (op->type == X86_OP_IMM) {
                if (direct && k == 0) continue; /* direct branch target */
                v = (uint32_t)op->imm;
            } else if (op->type == X86_OP_MEM && !strcmp(m, "lea") &&
                       op->mem.base == 0 && op->mem.index == 0) {
                v = (uint32_t)op->mem.disp;
            } else {
                continue;
            }
            lf_mark_taken(L, taken, v);
        }
    }
}

/* Sound only for the exact func_map handed in: every direct call and tail
 * edge in the corpus has to be represented, otherwise a callee's N omits a
 * later caller's live flags and flag_dead can delete a writer that caller
 * still observes.  Seed/closure rounds pass a partial map for target
 * discovery; closure2's final pass repeats the lift with seed + all closure
 * targets before publishing seed.c/closed.c. */
void lf_precompute_summaries(Lifter *L)
{
    size_t fi;
    uint8_t *addr_taken = NULL;
    uint8_t *phase1_done = NULL;
    int g_pass, pass_changed;
    int plan_pass = 0;

    /* Per-function x87/MMX read summaries are built lazily at emission time.
     * The arrays are keyed by func_map index so they do not disturb the flag
     * summary table. */
    if (L->func_n && !L->x87_callee_state) {
        L->x87_callee_state = (uint8_t *)calloc(L->func_n, 1);
        L->x87_callee_may = (uint8_t *)calloc(L->func_n, 1);
        if (!L->x87_callee_state || !L->x87_callee_may) {
            free(L->x87_callee_state);
            free(L->x87_callee_may);
            L->x87_callee_state = NULL;
            L->x87_callee_may = NULL;
        }
    }
    if (!L->flag_boundary) {
        L->summary_precomputed = 1;
        return;
    }
    L->summary_qhead = L->summary_qtail = 0;

    addr_taken = (uint8_t *)calloc(L->func_n ? L->func_n : 1, 1);
    if (addr_taken) {
        size_t ri;
        if (!L->nreloc) {
            /* Without relocations a function address can be hidden in any
             * initialized data word; keep every ret conservative. */
            memset(addr_taken, 1, L->func_n);
        } else {
            for (ri = 0; ri < L->nreloc; ri++) {
                uint8_t raw[4];
                if (lf_read_va(L, L->reloc[ri], raw, 4) != 4) continue;
                lf_mark_taken(L, addr_taken, pe_rd32(raw));
            }
        }
    }
    /* Per-function proof that the Phase 1 body reached its end.  A summary
     * can be computed on demand while an earlier caller is processed; that
     * sets computed=1 without propagating this function's call needs or
     * scanning its code immediates. */
    phase1_done = (uint8_t *)calloc(L->func_n ? L->func_n : 1, 1);
    if (!phase1_done) L->summary_incomplete = 1;

    /* Phase 1a: entry_reads / exit_may_writes / exit_must_writes as the
     * greatest fixpoint over the call graph.  Pass 0 keeps the barrier model,
     * where a call and a tail jump out of the extent read every flag; later
     * passes read the previous pass, so a mask can only shrink and every
     * intermediate result is still a sound post-fixpoint.  Capping the pass
     * count therefore costs precision, never correctness.
     *
     * Phase 1b builds the plans and propagates exit_flags_needed.  It runs in
     * a single extra pass, after the masks have settled: needs propagation is
     * a union that never shrinks, so feeding it intermediate masks would
     * inflate N for every later pass and turn extra passes into a net loss. */
    for (g_pass = 0; ; g_pass++) {
        g_summary_xproc = LF_SUMMARY_PASSES > 1 && (g_pass > 0 || plan_pass);
        pass_changed = 0;
        for (fi = 0; fi < L->func_n; fi++) {
            uint32_t addr = L->func_map[fi].addr;
            uint32_t size = L->func_map[fi].size;
            InsnCopy *ins = NULL;
            int n = 0;
            uint32_t *labels = NULL;
            int nlabels = 0;
            uint8_t *role = NULL;
            LfFlagFuse *fuse = NULL;
            uint8_t *live_out = NULL;
            int i;
            int indirect = 0;
            int have_s = 0;
            uint8_t cur_needed = 0;
            LfFlagSummary tmp;
            LfFlagSummary *s;

            if (!lf_decode_extent(L, addr, size, &ins, &n, NULL) || n <= 0) {
                free(ins);
                continue;
            }
            labels = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
            if (!labels) { free(ins); continue; }
            for (i = 0; i < n; i++) labels[i] = (uint32_t)ins[i].insn.address;
            qsort(labels, (size_t)n, sizeof(uint32_t), u32_cmp);
            nlabels = 1;
            for (i = 1; i < n; i++)
                if (labels[i] != labels[nlabels - 1]) labels[nlabels++] = labels[i];

            for (i = 0; i < n; i++) {
                const char *m = ins[i].insn.mnemonic;
                if ((!strcmp(m, "jmp") || m[0] == 'j' ||
                     !strncmp(m, "loop", 4) || !strcmp(m, "call")) &&
                    (NOPS(&ins[i].insn) < 1 ||
                     OP(&ins[i].insn, 0)->type != X86_OP_IMM))
                    indirect = 1;
            }
            lf_scan_addr_taken(L, addr_taken, ins, n);

            lf_compute_summary(L, ins, n, addr, &tmp);
            tmp.computed = 1;
            tmp.queued = 0;
            if (indirect || tmp.conservative) {
                tmp.entry_reads = LF_FLAG_ALL;
                tmp.exit_may_writes = LF_FLAG_ALL;
                tmp.exit_must_writes = 0;
                tmp.exit_flags_needed = LF_FLAG_ALL;
                tmp.conservative = 1;
            } else {
                LfFlagSummary *old = lf_summary_lookup(L, addr);
                tmp.exit_flags_needed = old ? old->exit_flags_needed : 0;
                /* An indirect caller cannot add its needs to this function;
                 * keep every may-written flag visible at its ret instead. */
                if (!addr_taken || addr_taken[fi])
                    tmp.exit_flags_needed = LF_FLAG_ALL;
                tmp.conservative = 0;
            }
            /* The masks are solved by Gauss-Seidel over a call graph with
             * cycles and one shared summary table, and the unclamped
             * iteration is not monotone: measured on game, six passes emit
             * more flag helpers than two, because a later pass can widen a
             * mask again.  Clamp each refinement against the previous pass —
             * reads/may from above, must from below.  Every intermediate
             * value is a sound post-fixpoint, the sequence is monotone over a
             * finite lattice, so it converges and cannot end above the best
             * pass it went through. */
            {
                LfFlagSummary *prev = lf_summary_lookup(L, addr);
                if (g_pass > 0 && prev && prev->computed) {
                    tmp.entry_reads &= prev->entry_reads;
                    tmp.exit_may_writes &= prev->exit_may_writes;
                    tmp.exit_must_writes |= prev->exit_must_writes;
                }
                if (!pass_changed) {
                    if (!prev || prev->entry_reads != tmp.entry_reads ||
                        prev->exit_may_writes != tmp.exit_may_writes ||
                        prev->exit_must_writes != tmp.exit_must_writes)
                        pass_changed = 1;
                }
            }
            s = lf_summary_insert(L, addr);
            have_s = s != NULL;
            if (s) {
                uint8_t q = s->queued;
                *s = tmp;
                s->queued = q;
                tmp = *s;
                cur_needed = tmp.exit_flags_needed;
            }
            if (!plan_pass) { free(labels); free(ins); continue; }

            /* Tail jumps first: N(F) travels through the jump to the target's
             * ret, because the caller of F still needs those flags after the
             * target eventually returns.  This may rehash the summary table; tmp
             * and have_s are the only values used below. */
            if (cur_needed) {
                for (i = 0; i < n; i++) {
                    const char *m = ins[i].insn.mnemonic;
                    if ((!strcmp(m, "jmp") || m[0] == 'j' ||
                         !strncmp(m, "loop", 4)) &&
                        NOPS(&ins[i].insn) >= 1 &&
                        OP(&ins[i].insn, 0)->type == X86_OP_IMM) {
                        uint32_t target = (uint32_t)OP(&ins[i].insn, 0)->imm;
                        if (target != addr && !label_has(labels, nlabels, target) &&
                            lf_func_size(L, target))
                            lf_summary_add_needed(L, target, cur_needed);
                    }
                }
            }

            if (n > 0 && have_s) {
                int save = L->flag_boundary;
                L->flag_boundary = 1;
                L->summary = tmp;
                if (build_flag_plan(L, ins, n, labels, nlabels,
                                    &role, &fuse, &live_out) < 0) {
                    role = NULL; fuse = NULL; live_out = NULL;
                    /* No live_out means no call-needs propagation below. */
                    L->summary_incomplete = 1;
                }
                L->flag_boundary = save;
            }
            if (live_out) {
                for (i = 0; i < n; i++) {
                    const char *m = ins[i].insn.mnemonic;
                    if (!strcmp(m, "call") && NOPS(&ins[i].insn) >= 1 &&
                        OP(&ins[i].insn, 0)->type == X86_OP_IMM) {
                        uint32_t target = (uint32_t)OP(&ins[i].insn, 0)->imm;
                        lf_summary_add_needed(L, target, live_out[i]);
                    }
                }
            }
            free(role); free(fuse); free(live_out);
            free(labels);
            free(ins);
            if (phase1_done) phase1_done[fi] = 1;
        }
        if (plan_pass) break;
        if (!pass_changed || g_pass + 1 >= LF_SUMMARY_PASSES) plan_pass = 1;
    }
    g_summary_xproc = 0;

    /* Phase 1 can compute a summary on demand while an earlier caller is
     * processed.  computed=1 then only proves that the masks exist; it does
     * not prove that this function's own pass ran, so its call needs were
     * never propagated and its code immediates were never scanned.  A missed
     * pass can still lift later (lf_lift_function decodes independently), so
     * force the global ALL fallback before the first lift; there is no safe
     * repair after some functions were already emitted.  A persistent decode
     * failure costs precision but not correctness. */
    if (phase1_done) {
        for (fi = 0; fi < L->func_n; fi++) {
            if (!L->func_map[fi].size) continue;
            if (phase1_done[fi]) continue;
            L->summary_incomplete = 1;
            break;
        }
    }

    /* Phase 2: propagate exit_flags_needed backwards.  A function that gains
     * a needed flag must be re-run because its ret may now keep an additional
     * flag alive at calls inside it. */
    while (L->summary_qhead < L->summary_qtail) {
        uint32_t addr = L->summary_queue[L->summary_qhead++];
        LfFlagSummary *s = lf_summary_lookup(L, addr);
        if (!s) {
            L->summary_incomplete = 1;
            continue;
        }
        s->queued = 0;
        if (s->computed) lf_summary_pass(L, addr);
        else L->summary_incomplete = 1;
    }

    L->summary_precomputed = 1;
    free(addr_taken);
    free(phase1_done);
    free(L->summary_queue);
    L->summary_queue = NULL;
    L->summary_qhead = L->summary_qtail = L->summary_qcap = 0;
}
/* ---- optional lifter-level GPR cache (A.4 prototype) ----
 *
 * The generated C reads and writes guest registers through c->eax and friends.
 * Within a straight-line run (no label, branch, call or implicit-clobber
 * instruction) those accesses can be redirected to local variables, with a
 * load at the run start and a flush at the run end.  The cache does not cross
 * barriers, so calls, returns, string ops and other implicit register users
 * observe the canonical c-> fields.  This is the cheap lifter-level half of
 * A.4; the CFG/LIR version is CGP-6.
 */
static const char *const gpr_cache_regs[7] = {
    "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"
};

static char *gpr_cache_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char **gpr_cache_split(const char *s, size_t *n)
{
    size_t cap = 16, cnt = 0;
    char **v = (char **)malloc(cap * sizeof(char *));
    const char *p = s;
    if (!v) return NULL;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char *line = (char *)malloc(len + 1);
        if (!line) break;
        memcpy(line, p, len);
        line[len] = 0;
        if (cnt == cap) {
            cap *= 2;
            v = (char **)realloc(v, cap * sizeof(char *));
            if (!v) break;
        }
        v[cnt++] = line;
        if (!e) break;
        p = e + 1;
    }
    *n = cnt;
    return v;
}

static char *gpr_cache_join(char **v, size_t n, size_t *len)
{
    size_t total = 1, i, k = 0;
    char *s;
    for (i = 0; i < n; i++) total += strlen(v[i]) + 1;
    s = (char *)malloc(total);
    if (!s) return NULL;
    for (i = 0; i < n; i++) {
        size_t l = strlen(v[i]);
        memcpy(s + k, v[i], l);
        k += l;
        if (i + 1 < n) s[k++] = '\n';
    }
    s[k] = 0;
    *len = k;
    return s;
}

static const char *gpr_cache_find_before(const char *s, const char *pat,
                                         const char *end)
{
    size_t plen = strlen(pat);
    const char *p = s;
    while (p < end && *p) {
        if (!strncmp(p, pat, plen)) return p;
        p++;
    }
    return NULL;
}

static char *gpr_cache_replace_line(const char *line, const int *used)
{
    const char *cm = strstr(line, "/*");
    size_t code_len = cm ? (size_t)(cm - line) : strlen(line);
    size_t cap = strlen(line) + 64, o = 0, i = 0;
    char *out = (char *)malloc(cap);
    int r;
    if (!out) return NULL;
    while (i < code_len) {
        int replaced = 0;
        for (r = 0; r < 7; r++) {
            char pat[16], local[16];
            size_t plen, llen;
            if (!used[r]) continue;
            snprintf(pat, sizeof pat, "c->%s", gpr_cache_regs[r]);
            plen = strlen(pat);
            if (i + plen <= code_len && !strncmp(line + i, pat, plen)) {
                snprintf(local, sizeof local, "gpr_%s", gpr_cache_regs[r]);
                llen = strlen(local);
                if (o + llen + 1 > cap) {
                    cap = cap * 2 + llen + 1;
                    out = (char *)realloc(out, cap);
                    if (!out) return NULL;
                }
                memcpy(out + o, local, llen);
                o += llen;
                i += plen;
                replaced = 1;
                break;
            }
        }
        if (!replaced) {
            if (o + 2 > cap) {
                cap = cap * 2 + 2;
                out = (char *)realloc(out, cap);
                if (!out) return NULL;
            }
            out[o++] = line[i++];
        }
    }
    {
        size_t rest = strlen(line) - code_len;
        if (o + rest + 1 > cap) {
            cap = o + rest + 1;
            out = (char *)realloc(out, cap);
            if (!out) return NULL;
        }
        memcpy(out + o, line + code_len, rest);
        o += rest;
    }
    out[o] = 0;
    return out;
}

static int gpr_cache_clobber_mnemonic(const char *mn)
{
    static const char *const clobber[] = {
        "call", "ret", "retf", "hlt", "iret", "iretw", "iretd", "iretq",
        "mul", "imul", "div", "idiv", "pusha", "popa", "pushad", "popad",
        "cpuid", "rdtsc", "rdtscp", "xlat", "xlatb", "cmpxchg", "cmpxchg8b",
        "cmpxchg16b", "xadd", "movs", "movsb", "movsw", "movsd", "movsq",
        "stos", "stosb", "stosw", "stosd", "stosq", "lods", "lodsb",
        "lodsw", "lodsd", "lodsq", "scas", "scasb", "scasw", "scasd",
        "scasq", "cmps", "cmpsb", "cmpsw", "cmpsd", "cmpsq", "rep",
        "repe", "repz", "repne", "repnz", "ins", "insb", "insw", "insd",
        "outs", "outsb", "outsw", "outsd", "in", "inb", "inw", "ind",
        "out", "outb", "outw", "outd", "int", "int1", "int3", "into",
        "syscall", "sysenter", "sysexit", "sysret", "rdmsr", "wrmsr",
        "rdpmc", "xgetbv", "xsetbv", "xbegin", "xabort", "xend",
        "invlpg", "invpcid", "invd", "wbinvd", "clts", "lmsw", "smsw",
        "ltr", "str", "lldt", "sldt", "verr", "verw", "lar", "lsl",
        "arpl", "clgi", "stgi", "skinit", "vmload", "vmmrun", "vmmsave",
        "vmrun", "invlpga", "rdpkru", "wrpkru", "pconfig", "wrmsrns",
        "urmsr", "umsr", "uiret", "testui", "clui", "stui", "senduipi",
        "hreset", "seamops", "seamret", "seamcall", "tdcall", "tdret",
        "encls", "enclu", "getsec", "vmread", "vmwrite", "vmlaunch",
        "vmresume", "vmxoff", "vmcall", "vmfunc", "ud0", "ud1", "ud2"
    };
    size_t i;
    for (i = 0; i < sizeof(clobber) / sizeof(clobber[0]); i++)
        if (!strcmp(mn, clobber[i])) return 1;
    if (mn[0] == 'j' && mn[1]) return 1;   /* jmp and every jcc */
    if (!strncmp(mn, "loop", 4)) return 1;
    return 0;
}

static int gpr_cache_barrier_line(const char *line)
{
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] == 'L' && p[1] == '_' && strchr(p, ':')) return 1;
    if (strstr(p, "goto ") || strstr(p, "return") ||
        strstr(p, "dispatch") || strstr(p, "RECOMP_TODO") ||
        strstr(p, "HLE_") || strstr(p, "switch") ||
        strstr(p, "case ") || strstr(p, "default:") ||
        strstr(p, "break;") || strstr(p, "continue;") ||
        strstr(p, "do {") || strstr(p, "while (") ||
        strstr(p, "for (") || strstr(p, "else") ||
        p[0] == '{' || p[0] == '}' || p[0] == '#')
        return 1;
    {
        const char *cm = strstr(p, "/* ");
        if (cm) {
            const char *q = cm + 3;
            while (*q && *q != ':') q++;
            if (*q == ':') q++;
            while (*q == ' ') q++;
            {
                char mn[32];
                int n = 0;
                while (*q && *q != ' ' && *q != '*' && n < 31) mn[n++] = *q++;
                mn[n] = 0;
                if (gpr_cache_clobber_mnemonic(mn)) return 1;
            }
            if (strstr(q, "rep ") || strstr(q, "rep;")) return 1;
        }
    }
    return 0;
}

static int gpr_cache_is_set_write(const char *line, const char *p)
{
    static const char *const sets[] = { "SET8L(", "SET8H(", "SET16(" };
    const char *q = p;
    size_t i;
    while (q > line && (q[-1] == ' ' || q[-1] == '\t')) q--;
    for (i = 0; i < sizeof(sets) / sizeof(sets[0]); i++) {
        size_t len = strlen(sets[i]);
        size_t off = (size_t)(q - line);
        if (off >= len && !strncmp(q - len, sets[i], len)) return 1;
    }
    return 0;
}

static void gpr_cache_scan_reg(const char *line, const char *reg,
                               int *read, int *write, int *count)
{
    char pat[16];
    const char *cm = strstr(line, "/*");
    const char *end = cm ? cm : line + strlen(line);
    const char *p = line;
    size_t plen;
    snprintf(pat, sizeof pat, "c->%s", reg);
    plen = strlen(pat);
    while (p < end && *p) {
        if (!strncmp(p, pat, plen)) {
            const char *q = p + plen;
            int is_write = 0;
            while (*q == ' ' || *q == '\t') q++;
            if (q < end) {
                if (q[0] == '=' && q[1] != '=') is_write = 1;
                else if (q[0] == '+' && (q[1] == '+' || q[1] == '=')) is_write = 1;
                else if (q[0] == '-' && (q[1] == '-' || q[1] == '=')) is_write = 1;
                else if (q[0] == '*' && q[1] == '=') is_write = 1;
                else if (q[0] == '/' && q[1] == '=') is_write = 1;
                else if (q[0] == '%' && q[1] == '=') is_write = 1;
                else if (q[0] == '&' && q[1] == '=') is_write = 1;
                else if (q[0] == '|' && q[1] == '=') is_write = 1;
                else if (q[0] == '^' && q[1] == '=') is_write = 1;
                else if (q[0] == '<' && q[1] == '<' && q[2] == '=') is_write = 1;
                else if (q[0] == '>' && q[1] == '>' && q[2] == '=') is_write = 1;
            }
            if (!is_write && gpr_cache_is_set_write(line, p)) is_write = 1;
            if (is_write) *write = 1;
            else *read = 1;
            *count += 1;
        }
        p++;
    }
}

static void gpr_cache_flush_run(char ***bv, size_t *bn, size_t *cap,
                                char **run, size_t run_n)
{
    int used[7] = {0}, load[7] = {0}, flush[7] = {0}, count[7] = {0};
    size_t i;
    int r;
    if (run_n == 0) return;
    for (i = 0; i < run_n; i++) {
        for (r = 0; r < 7; r++) {
            int rd = 0, wr = 0, cnt = 0;
            gpr_cache_scan_reg(run[i], gpr_cache_regs[r], &rd, &wr, &cnt);
            count[r] += cnt;
            if (rd) load[r] = 1;
            if (wr) flush[r] = 1;
        }
    }
    for (r = 0; r < 7; r++) {
        if (count[r] < 2) {
            used[r] = 0;
            load[r] = 0;
            flush[r] = 0;
        } else {
            used[r] = 1;
        }
    }
    {
        int any = 0;
        for (r = 0; r < 7; r++) if (used[r]) any = 1;
        if (!any) {
            for (i = 0; i < run_n; i++) {
                if (*bn >= *cap) {
                    *cap = *cap * 2 + 16;
                    *bv = (char **)realloc(*bv, *cap * sizeof(char *));
                }
                (*bv)[(*bn)++] = gpr_cache_strdup(run[i]);
            }
            return;
        }
    }
    for (r = 0; r < 7; r++) if (load[r]) {
        char buf[64];
        if (*bn >= *cap) {
            *cap = *cap * 2 + 16;
            *bv = (char **)realloc(*bv, *cap * sizeof(char *));
        }
        snprintf(buf, sizeof buf, "    gpr_%s = c->%s;",
                 gpr_cache_regs[r], gpr_cache_regs[r]);
        (*bv)[(*bn)++] = gpr_cache_strdup(buf);
    }
    for (i = 0; i < run_n; i++) {
        char *nl;
        if (*bn >= *cap) {
            *cap = *cap * 2 + 16;
            *bv = (char **)realloc(*bv, *cap * sizeof(char *));
        }
        nl = gpr_cache_replace_line(run[i], used);
        (*bv)[(*bn)++] = nl;
    }
    for (r = 0; r < 7; r++) if (flush[r]) {
        char buf[64];
        if (*bn >= *cap) {
            *cap = *cap * 2 + 16;
            *bv = (char **)realloc(*bv, *cap * sizeof(char *));
        }
        snprintf(buf, sizeof buf, "    c->%s = gpr_%s;",
                 gpr_cache_regs[r], gpr_cache_regs[r]);
        (*bv)[(*bn)++] = gpr_cache_strdup(buf);
    }
}

static void gpr_cache_apply(char **out, size_t *out_len)
{
    size_t nlines, i, body_start = 0, body_end, bn = 0, bcap, run_n = 0;
    char **lines, **bv, **run, **nv, *ns;
    size_t nn = 0, nlen;
    int used[7] = {0}, r;
    if (!out || !*out) return;
    lines = gpr_cache_split(*out, &nlines);
    if (!lines) return;
    body_end = nlines;
    for (i = 0; i < nlines; i++) {
        if (strchr(lines[i], '{')) { body_start = i + 1; break; }
    }
    for (i = nlines; i > body_start; i--) {
        const char *t = lines[i - 1];
        while (*t == ' ' || *t == '\t') t++;
        if (*t == '}') { body_end = i - 1; break; }
    }
    bcap = (body_end - body_start) + 1;
    if (bcap < 16) bcap = 16;
    bv = (char **)malloc(bcap * sizeof(char *));
    run = (char **)malloc(((body_end - body_start) + 1) * sizeof(char *));
    if (!bv || !run) { free(bv); free(run); return; }
    for (i = body_start; i < body_end; i++) {
        if (gpr_cache_barrier_line(lines[i])) {
            gpr_cache_flush_run(&bv, &bn, &bcap, run, run_n);
            run_n = 0;
            if (bn >= bcap) {
                bcap = bcap * 2 + 16;
                bv = (char **)realloc(bv, bcap * sizeof(char *));
            }
            bv[bn++] = gpr_cache_strdup(lines[i]);
        } else {
            run[run_n++] = lines[i];
        }
    }
    gpr_cache_flush_run(&bv, &bn, &bcap, run, run_n);
    free(run);
    for (i = 0; i < bn; i++) {
        for (r = 0; r < 7; r++) {
            char pat[16];
            snprintf(pat, sizeof pat, "gpr_%s", gpr_cache_regs[r]);
            if (strstr(bv[i], pat)) used[r] = 1;
        }
    }
    nv = (char **)malloc((body_start + bn + 8) * sizeof(char *));
    if (!nv) { free(bv); return; }
    for (i = 0; i < body_start; i++) nv[nn++] = gpr_cache_strdup(lines[i]);
    for (r = 0; r < 7; r++) if (used[r]) {
        char buf[64];
        snprintf(buf, sizeof buf, "    uint32_t gpr_%s;", gpr_cache_regs[r]);
        nv[nn++] = gpr_cache_strdup(buf);
    }
    for (i = 0; i < bn; i++) nv[nn++] = bv[i];
    if (body_end < nlines) nv[nn++] = gpr_cache_strdup(lines[body_end]);
    ns = gpr_cache_join(nv, nn, &nlen);
    for (i = 0; i < nn; i++) free(nv[i]);
    free(nv);
    for (i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    if (ns) {
        free(*out);
        *out = ns;
        *out_len = nlen;
    }
    free(bv);
}

char *lf_lift_function(Lifter *L, uint32_t start, uint32_t size)
{
    InsnCopy *ins = NULL;
    int n = 0;
    uint32_t end;
    uint32_t *labels = NULL;
    size_t lcap = 0;
    int nlabels = 0;
    char *out;
    size_t out_len = 0, out_cap = 0;
    int i;
    int has_x87 = 0;
    int has_x87_use = 0;
    uint8_t *flag_role = NULL;
    LfFlagFuse *flag_fuse = NULL;
    uint8_t *flag_live_out = NULL;

    if (!lf_decode_extent(L, start, size, &ins, &n, &end)) return NULL;

    L->func_start = start;
    L->func_end = end;
    L->njt = 0;

    /* branch targets that are instruction boundaries of this function */
    /* every instruction can contribute a branch label, and one jump table can
     * contribute up to LF_MAX_JT_ENT arms, so size for both. */
    lcap = (size_t)(n ? n : 1) + (size_t)LF_MAX_JT * LF_MAX_JT_ENT + 64;
    labels = (uint32_t *)malloc(sizeof(uint32_t) * lcap);
    for (i = 0; i < n; i++) {
        cs_insn *in = &ins[i].insn;
        int j;
        if (in->mnemonic[0] != 'j' &&
            !LST(in->mnemonic, "loop", "loopne", "loope", "loopz", "loopnz"))
            continue;
        for (j = 0; j < NOPS(in); j++) {
            cs_x86_op *op = OP(in, j);
            if (op->type == X86_OP_IMM) {
                int k, hit = 0;
                for (k = 0; k < n; k++)
                    if ((uint64_t)ins[k].insn.address == (uint64_t)op->imm) { hit = 1; break; }
                if (hit) labels[nlabels++] = (uint32_t)op->imm;
            } else if (op->type == X86_OP_MEM && !strcmp(in->mnemonic, "jmp")) {
                uint32_t d = (uint32_t)op->mem.disp;
                if (op->mem.index && op->mem.scale == 4 && lf_in_image(L, d)) {
                    uint32_t tg[LF_MAX_JT_ENT];
                    int nt = 0, k;
                    for (k = 0; k < LF_MAX_JT_ENT; k++) {
                        uint8_t raw[4];
                        uint32_t v;
                        if (lf_read_va(L, d + 4u * (uint32_t)k, raw, 4) != 4) break;
                        v = pe_rd32(raw);
                        if (!lf_in_image(L, v)) break;
                        tg[nt++] = v;
                    }
                    if (nt) {
                        int a, b, hit;
                        LfJumpTable *jt = &L->jt[L->njt < LF_MAX_JT ? L->njt++ : LF_MAX_JT - 1];
                        jt->ea = (uint32_t)in->address;
                        jt->n = nt;
                        memcpy(jt->t, tg, sizeof(uint32_t) * (size_t)nt);
                        for (a = 0; a < nt; a++) {
                            hit = 0;
                            for (b = 0; b < n; b++)
                                if ((uint64_t)ins[b].insn.address == (uint64_t)tg[a]) { hit = 1; break; }
                            if (hit) labels[nlabels++] = tg[a];
                        }
                    }
                }
            }
        }
    }
    /* sort + unique labels */
    for (i = 1; i < nlabels; i++) {
        uint32_t v = labels[i];
        int j = i - 1;
        while (j >= 0 && labels[j] > v) { labels[j + 1] = labels[j]; j--; }
        labels[j + 1] = v;
    }
    {
        int w = 0;
        for (i = 0; i < nlabels; i++)
            if (!w || labels[w - 1] != labels[i]) labels[w++] = labels[i];
        nlabels = w;
    }

    /* The x87 prologue decision must see every instruction, including the
     * ones decoded while growing the extent: a short seed extent can end
     * before the first fpu instruction, and deciding early left functions
     * using `st`/`x87_top` without declaring them. */
    for (i = 0; i < n; i++) {
        const char *m = ins[i].insn.mnemonic;
        if (m[0] != 'f') continue;
        has_x87 = 1;
        if (x87_is_local_stack_op(m))
            has_x87_use = 1;
    }
    /* MMX aliases the low 64 bits of st[], but the MMX translation reads and
     * writes c->st[] directly.  A function whose only vector instructions are
     * MMX needs no local x87 frame; a mixed function already sets has_x87_use
     * from its real x87 stack instructions above. */

    /* A function whose only x87 mnemonics are control/status transfers (or
     * fwait/fnop) has no virtual stack state to maintain.  Suppressing the
     * frame here also suppresses stale-label/pending bookkeeping and keeps
     * lf_fpu() from seeing an uninitialized local frame. */
    if (!has_x87_use) has_x87 = 0;

    L->flag_boundary = 1;
    L->x87_dirty = 0;
    L->x87_load_pending = 0;
#if WC3_DEBUG && WC3_DEBUG_LIFT
    if (g_x87_dbg_on && has_x87)
        g_x87_dbg.funcs_x87++;
#endif

    L->summary.addr = 0xffffffffu;
    lf_compute_summary(L, ins, n, start, &L->summary);
    {
        LfFlagSummary *sp = lf_summary_lookup(L, start);
        if (sp && L->summary_precomputed && !L->summary_incomplete)
            L->summary.exit_flags_needed = sp->exit_flags_needed;
        else
            /* No stored summary or a failed/skipped summary step: some
             * callee N may be 0 even though this function's callers need its
             * result.  Keep every flag visible at its ret. */
            L->summary.exit_flags_needed = LF_FLAG_ALL;
        sp = lf_summary_insert(L, start);
        if (sp) {
            uint8_t q = sp->queued;
            *sp = L->summary;
            sp->queued = q;
            sp->computed = 1;
        }
    }
    if (L->flag_fusion && n > 1) {
        if (build_flag_plan(L, ins, n, labels, nlabels,
                            &flag_role, &flag_fuse, &flag_live_out) < 0) {
            flag_role = NULL;
            flag_fuse = NULL;
            flag_live_out = NULL;
        }
    }
    L->flag_ins = ins;
    L->flag_role = flag_role;
    L->flag_fuse = flag_fuse;
    L->flag_live_out = flag_live_out;

    /* AF is observable only where the function itself packs EFlags or reads
     * the field.  Deciding it once per function keeps the mask rule exact
     * without a post-lift text pass.  The two readers in the emitter are:
     *   - eflags_pack() on pushfd/pushf;
     *   - the unfused LAHF form, SET8H(... c->af << 4 ...).  A LAHF that
     *     closes an SSE compare fusion is emitted as sse_compare_lahf(),
     *     which computes AH from the condition and never reads CPU.af; the
     *     fused form is the only LAHF shape in the 1.27b corpus.
     * DAA/DAS/AAA/AAS are deliberately absent: they emit RECOMP_TODO today and
     * read nothing.  Whoever implements them must read c->af and add them
     * here, otherwise this rule would hide a live AF.
     * Keep this set equal to af_prune's keep rule (eflags_pack or c->af):
     * tools/lift/csrc_local/af_prune.c. */
    L->af_visible = 0;
    for (i = 0; i < n; i++) {
        const char *fm = ins[i].insn.mnemonic;
        if (!strcmp(fm, "lahf")) {
            if (L->flag_role && L->flag_role[i] == 2 &&
                L->flag_fuse && L->flag_fuse[i].kind == LF_FLAG_FP_CMP)
                continue;
            L->af_visible = 1;
            break;
        }
        if (!strcmp(fm, "pushfd") || !strcmp(fm, "pushf")) {
            L->af_visible = 1;
            break;
        }
    }

    /* ---- emit ---- */
    out_cap = 4096 + (size_t)n * 200;
    out = (char *)malloc(out_cap);
    out[0] = 0;
    {
        char hdr[64];
        int hn = snprintf(hdr, sizeof hdr, "void L_%08X(CPU *restrict c)\n{\n", start);
        memcpy(out, hdr, (size_t)hn);
        out_len = (size_t)hn;
    }
    if (has_x87) {
        append_str(&out, &out_len, &out_cap,
                   "    x87_ext st[8]; int x87_base; uint16_t x87_tag;\n");
        L->x87_top = 0;
        L->x87_dirty = 0;
        /* The CPU always owns the architectural x87 state on entry.  Defer
         * the local copy until the first instruction/block that actually
         * needs it.  A label/jump/use will load the frame before consuming
         * it.  Keeping the frame uninitialized here also prevents a
         * control/status-only function from paying for a stack copy it never
         * reads. */
        L->x87_load_pending = 1;
    }
    for (i = 0; i < n; i++) {
        cs_insn *in = &ins[i].insn;
        Emit em;
        int k;
        int is_branch = (in->mnemonic[0] == 'j') ||
                        !strcmp(in->mnemonic, "call") ||
                        !strcmp(in->mnemonic, "hlt") ||
                        strstr(in->mnemonic, "ret") ||
                        strstr(in->mnemonic, "iret") ||
                        LST(in->mnemonic, "loop", "loope", "loopz", "loopne", "loopnz");
        int is_label = label_has(labels, nlabels, in->address);
        /* MMX aliases the low 64 bits of the same physical st[8].  A mixed
         * x87/MMX function must spill a dirty virtual stack before the MMX
         * instruction and reload it afterwards, or MMX reads stale values and
         * later x87 ops overwrite the MMX result.  A clean/authoritative local
         * frame already matches CPU and needs no pre-flush. */
        int is_mmx = has_x87 && lf_is_mmx(L, in);
        /* Only a real stack/control-flow-relevant x87 instruction needs the
         * local st[] frame.  fnstcw/fnstsw/fldcw/fnclex/fclex operate on the
         * CPU control/status words directly.  MMX also needs no VS_LOAD: it
         * addresses the CPU-visible st[] aliases, and the pre-MMX flush below
         * is the only required synchronization when the local frame is dirty. */
        int x87_stack_use = has_x87 && x87_is_local_stack_op(in->mnemonic);
        int x87_callee_no_read = 0;
#if WC3_DEBUG && WC3_DEBUG_LIFT
        int x87_dbg_flush = 0;
        int x87_dbg_known = 0;
        int x87_dbg_may = -1;
        int x87_dbg_top_in = 0;
        int x87_dbg_dirty_in = 0;
#endif

#if WC3_DEBUG && WC3_DEBUG_LIFT
        x87_dbg_top_in = L->x87_top;
        x87_dbg_dirty_in = L->x87_dirty;
#endif

        /* Demand-driven x87 load.  The CPU is the authoritative owner of the
         * architectural state at every boundary.  After a call or MMX the
         * local st/tag/base are stale, so defer the copy until the first
         * instruction that actually needs the local stack.  A label with a
         * local-stack instruction loads in the label block below; a jump has
         * no local consumer of its own, and an external transfer leaves with
         * the CPU already authoritative. */
        if (has_x87 && L->x87_load_pending) {
            int x87_demand = x87_stack_use && !is_label;
            if (x87_demand) {
                append_str(&out, &out_len, &out_cap,
                           "    VS_LOAD(c, st, x87_tag, x87_base);\n");
#if WC3_DEBUG && WC3_DEBUG_LIFT
                if (g_x87_dbg_on) g_x87_dbg.load_emitted++;
#endif
                L->x87_load_pending = 0;
                L->x87_top = 0;
                L->x87_dirty = 0;
            }
        }

#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on && has_x87 && !strcmp(in->mnemonic, "call")) {
            uint32_t dbg_tgt = (NOPS(in) == 1 && OP(in, 0)->type == X86_OP_IMM)
                               ? (uint32_t)OP(in, 0)->imm : 0;
            g_x87_dbg.calls++;
            g_x87_dbg.calls_x87++;
            if (L->x87_top == 0) g_x87_dbg.calls_top0++;
            if (dbg_tgt) {
                g_x87_dbg.calls_direct++;
                x87_dbg_known = lf_func_index(L, dbg_tgt) >= 0;
                if (x87_dbg_known) g_x87_dbg.calls_known++;
                else g_x87_dbg.calls_unknown++;
                x87_dbg_may = lf_x87_callee_may_read(L, dbg_tgt);
                if (x87_dbg_may) g_x87_dbg.calls_may++;
                else g_x87_dbg.calls_no_read++;
            }
        }
#endif

        /* A direct callee that never reads x87/MMX does not need the local
         * stack in CPU.  A call that is itself a label target is kept
         * conservative because other incoming paths may carry a dirty frame;
         * the label/transfer rule below flushes it before the call. */
        if (has_x87 && !strcmp(in->mnemonic, "call") &&
            NOPS(in) == 1 && OP(in, 0)->type == X86_OP_IMM && !is_label) {
            x87_callee_no_read = !lf_x87_callee_may_read(
                L, (uint32_t)OP(in, 0)->imm);
        }

        /* The local x87 frame is a cache, not the architectural copy.  At
         * every control-flow join and every call/return the CPU must own the
         * current values before another path or callee can observe them.  A
         * dirty frame is therefore flushed before a branch target or label,
         * and before any call/ret unless the callee provably never reads
         * x87/MMX.  A clean or pending frame already matches CPU. */
        if (has_x87 && (is_branch || is_label) && L->x87_dirty &&
            !x87_callee_no_read) {
            char x87buf[128];
            snprintf(x87buf, sizeof x87buf,
                     "    VS_FLUSH(c, st, x87_tag, x87_base, %d);\n", L->x87_top);
#if WC3_DEBUG && WC3_DEBUG_LIFT
            if (!strcmp(in->mnemonic, "call")) x87_dbg_flush = 1;
#endif
            append_str(&out, &out_len, &out_cap, x87buf);
            L->x87_dirty = 0;
        }
#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on && has_x87 && !strcmp(in->mnemonic, "call")) {
            if (x87_callee_no_read) {
                g_x87_dbg.flush_skipped++;
            } else if (!x87_dbg_flush && x87_dbg_dirty_in == 0) {
                g_x87_dbg.flush_clean_skipped++;
            } else if (x87_dbg_flush) {
                g_x87_dbg.flush_emitted++;
                if (x87_dbg_top_in != 0) g_x87_dbg.flush_top++;
                else if (x87_dbg_known) g_x87_dbg.flush_may++;
                else g_x87_dbg.flush_unknown++;
            }
            if (g_x87_dbg_trace && lf_x87_dbg_sel(start))
                fprintf(stderr,
                        "[x87dbg] L_%08X call %08X in_top=%d in_dirty=%d "
                        "out_top=%d out_dirty=%d pending=%d known=%d "
                        "may=%d no_read=%d flush=%d\n",
                        start,
                        (NOPS(in) == 1 && OP(in, 0)->type == X86_OP_IMM)
                            ? (uint32_t)OP(in, 0)->imm : 0,
                        x87_dbg_top_in, x87_dbg_dirty_in,
                        L->x87_top, L->x87_dirty, L->x87_load_pending,
                        x87_dbg_known, x87_dbg_may,
                        x87_callee_no_read, x87_dbg_flush);
        }
#endif
        if (is_label) {
            char lb[32];
            int ln = snprintf(lb, sizeof lb, "L_%08X:\n", (uint32_t)in->address);
            if (out_len + (size_t)ln + 1 > out_cap) { out_cap = out_cap * 2 + 4096; out = realloc(out, out_cap); }
            memcpy(out + out_len, lb, (size_t)ln);
            out_len += (size_t)ln;
            if (has_x87) {
                /* A label can be entered from a path whose local x87 copy is
                 * stale.  If the label instruction itself is a local-stack
                 * user, load now; otherwise remember that the local copy is
                 * stale and defer the load to the first real use.  The transfer
                 * rule above flushed any dirty fall-through state before this
                 * label, and every branch into the label did the same at its
                 * own site, so CPU is authoritative on all incoming paths.
                 * MMX and control/status instructions need no local frame. */
                if (x87_stack_use) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
                    if (g_x87_dbg_on) g_x87_dbg.load_emitted++;
#endif
                    append_str(&out, &out_len, &out_cap,
                               "    VS_LOAD(c, st, x87_tag, x87_base);\n");
                    L->x87_load_pending = 0;
                    L->x87_top = 0;
                    L->x87_dirty = 0;
                } else {
                    L->x87_load_pending = 1;
                    L->x87_top = 0;
                    L->x87_dirty = 0;
                }
            }
        }
        if (is_mmx) {
            if (has_x87 && L->x87_dirty) {
                char x87buf[128];
                snprintf(x87buf, sizeof x87buf,
                         "    VS_FLUSH(c, st, x87_tag, x87_base, %d);\n",
                         L->x87_top);
                append_str(&out, &out_len, &out_cap, x87buf);
                L->x87_dirty = 0;
            }
        }
        lf_arena_reset();
        L->flag_current_index = i;
        em = lf_translate(L, in, labels, nlabels);
        for (k = 0; k < em.n; k++) {
            char line[8192];
            int ln = snprintf(line, sizeof line, "    %-60s /* %08X: %s %s */\n",
                              em.v[k], (uint32_t)in->address, in->mnemonic, in->op_str);
            if (ln < 0) continue;
            if (out_len + (size_t)ln + 1 > out_cap) {
                while (out_len + (size_t)ln + 1 > out_cap) out_cap = out_cap * 2 + 4096;
                out = realloc(out, out_cap);
            }
            memcpy(out + out_len, line, (size_t)ln);
            out_len += (size_t)ln;
        }
        if (has_x87) {
            if (!strcmp(in->mnemonic, "call")) {
                if (!x87_callee_no_read) {
                    /* The callee owns the authoritative x87 state.  Keep the
                     * local copy stale until a real reader needs it: a
                     * subsequent call reads CPU, not the caller's local copy,
                     * and a label/real use will load it on demand. */
#if WC3_DEBUG && WC3_DEBUG_LIFT
                    if (g_x87_dbg_on) g_x87_dbg.load_deferred++;
#endif
                    L->x87_load_pending = 1;
                    L->x87_top = 0;
                    L->x87_dirty = 0;
                }
                /* A no-read callee leaves st/top/dirty/pending untouched. */
            } else if (is_mmx) {
                /* MMX operates on the CPU-visible low 64 bits of st[]; the
                 * pre-MMX flush (only when dirty) has synchronized them.  Do
                 * not reload the local x87 frame now: the next x87 reader can
                 * take the authoritative values from CPU on demand. */
#if WC3_DEBUG && WC3_DEBUG_LIFT
                if (g_x87_dbg_on) g_x87_dbg.mmx_deferred++;
#endif
                L->x87_load_pending = 1;
                L->x87_top = 0;
                L->x87_dirty = 0;
            } else {
                x87_top_after(L, in->mnemonic);
                /* Only instructions that can change st[]/tag/top make the
                 * CPU copy stale.  Control/status transfers, resets that
                 * reload the frame, and fxam (which flushes first) must not
                 * turn a still-pending or clean frame into a dirty one. */
                if (x87_modifies_local_stack(in->mnemonic)) {
                    L->x87_dirty = 1;
                }
            }
        }
    }
    /* An extent that decoded to nothing at all is still a body with no
     * transfer: Python emits the fall-through with the extent end, and a
     * dispatcher target that is not lifted is a runtime abort, so the empty
     * case has to keep emitting it. */
    if (n == 0 || !last_word_is_term(ins[n - 1].insn.mnemonic)) {
        uint32_t nxt = n ? (uint32_t)(ins[n - 1].insn.address + ins[n - 1].insn.size) : end;
        char tail[160];
        int tn;
        if (has_x87 && L->x87_dirty) {
            char x87buf[128];
            snprintf(x87buf, sizeof x87buf,
                     "    VS_FLUSH(c, st, x87_tag, x87_base, %d);\n", L->x87_top);
            append_str(&out, &out_len, &out_cap, x87buf);
            L->x87_dirty = 0;
        }
        tn = snprintf(tail, sizeof tail,
                      "    /* extent ends mid-function: fall through */\n"
                      "    dispatch_jmp(c, 0x%08Xu); return;\n", nxt);
        if (out_len + (size_t)tn + 1 > out_cap) { out_cap += (size_t)tn + 4096; out = realloc(out, out_cap); }
        memcpy(out + out_len, tail, (size_t)tn);
        out_len += (size_t)tn;
    }
    if (out_len + 3 > out_cap) { out_cap += 16; out = realloc(out, out_cap); }
    out[out_len++] = '}';
    out[out_len] = 0;

    if (L->gpr_cache) gpr_cache_apply(&out, &out_len);

    L->flag_ins = NULL;
    L->flag_current_index = 0;
    L->flag_role = NULL;
    L->flag_fuse = NULL;
    L->flag_live_out = NULL;
    free(flag_role);
    free(flag_fuse);
    free(flag_live_out);
    free(labels);
    free(ins);
    return out;
}

size_t lf_read_va(Lifter *L, uint32_t va, uint8_t *buf, size_t n)
{
    Pe *pe = L->pe;
    int i;
    for (i = 0; i < pe->nsec; i++) {
        uint32_t start = pe->base + pe->sec[i].va;
        uint32_t vsize = pe->sec[i].vsize ? pe->sec[i].vsize : pe->sec[i].rawsize;
        uint32_t avail;
        if (va < start || va - start >= vsize) continue;
        avail = vsize - (va - start);
        if (pe->sec[i].rawsize) {
            uint32_t ravail = pe->sec[i].rawsize > (va - start)
                            ? pe->sec[i].rawsize - (va - start) : 0;
            if (ravail < avail) avail = ravail;
        } else {
            return 0;
        }
        if (avail > n) avail = (uint32_t)n;
        if (!avail) return 0;
        if (!pe_read_at(pe, (long long)pe->sec[i].rawptr + (va - start), buf, avail))
            return 0;
        return avail;
    }
    return 0;
}

/* ------------------------------------------------------------- one func */
static int last_word_is_term(const char *mnemonic)
{
    const char *p = strrchr(mnemonic, ' ');
    const char *w = p ? p + 1 : mnemonic;
    return !strcmp(w, "ret") || !strcmp(w, "retn") || !strcmp(w, "retf") ||
           !strcmp(w, "jmp") || !strcmp(w, "iret") || !strcmp(w, "iretd") ||
           !strcmp(w, "hlt");
}

static int decode_into(Lifter *L, const uint8_t *code, size_t len, uint32_t addr,
                       InsnCopy **arr, int *count, int *cap)
{
    const uint8_t *p = code;
    size_t left = len;
    uint64_t a = addr;
    int k;
    cs_insn *tmp = csg.malloc_insn(L->h);

    if (!tmp) return 0;
    while (left && csg.iter(L->h, &p, &left, &a, tmp)) {
        if (*count == *cap) {
            int nc = *cap ? *cap * 2 : 256;
            InsnCopy *na = (InsnCopy *)realloc(*arr, (size_t)nc * sizeof(InsnCopy));
            if (!na) { csg.free_insn(tmp, 1); return 0; }
            *arr = na;
            *cap = nc;
        }
        (*arr)[*count].insn = *tmp;
        if (tmp->detail) (*arr)[*count].det = *tmp->detail;
        (*count)++;
    }
    csg.free_insn(tmp, 1);
    /* The array is reallocated while it grows, so every stored detail pointer
     * has to be re-based on the final address; a pointer captured at insert
     * time dangles after the first move. */
    for (k = 0; k < *count; k++) (*arr)[k].insn.detail = &(*arr)[k].det;
    return 1;
}

/* Decode the exact extent lf_lift_function() emits for a seed.  The flag
 * summary must see the same instructions as the emitted fragment: funcs.txt
 * often cuts a function at a jmp to a shared epilogue, and a summary built
 * from that prefix would miss tail calls and the real ret paths in the grown
 * part. */
static int lf_decode_extent(Lifter *L, uint32_t start, uint32_t size,
                            InsnCopy **out_ins, int *out_n, uint32_t *out_end)
{
    uint8_t *code;
    size_t got;
    InsnCopy *ins = NULL;
    int n = 0, cap = 0;
    uint32_t end;
    int i;

    *out_ins = NULL;
    *out_n = 0;
    if (out_end) *out_end = start;
    code = (uint8_t *)malloc(size ? size : 1);
    if (!code) return 0;
    got = lf_read_va(L, start, code, size);
    if (!decode_into(L, code, got, start, &ins, &n, &cap)) {
        free(code);
        free(ins);
        return 0;
    }
    free(code);
    end = start + (uint32_t)got;

    /* an extent that ends inside an instruction: read the few more bytes */
    if (n > 0) {
        uint32_t tail = (uint32_t)(ins[n - 1].insn.address + ins[n - 1].insn.size);
        if (tail < end) {
            size_t want = (size_t)(end - tail) + 15;
            uint8_t *extra = (uint8_t *)malloc(want);
            size_t got2 = extra ? lf_read_va(L, tail, extra, want) : 0;
            if (got2) {
                int before = n;
                decode_into(L, extra, got2, tail, &ins, &n, &cap);
                for (i = before; i < n; i++)
                    if (ins[i].insn.address >= end) { n = i; break; }
                if (n > 0) {
                    uint32_t ne = (uint32_t)(ins[n - 1].insn.address + ins[n - 1].insn.size);
                    if (ne > end) end = ne;
                }
            }
            free(extra);
        }
    }

    if (L->block_mode && n > 0) {
        for (i = 0; i < n; i++)
            if (last_word_is_term(ins[i].insn.mnemonic)) { n = i + 1; break; }
    }

    {
        /* Two very different things can be seeded here, and they need
         * different extents.
         *
         * A *function entry* - one preceded by int3/nop/zero padding - has to
         * be lifted whole, up to its `ret`.  If it is cut short the prologue's
         * pushes land in one fragment and the epilogue's pops in another, and
         * since each fragment is entered as an independent "function" the pops
         * are balanced against the wrong frame.  That is not a cosmetic
         * problem: game.dll 6F1ACD50 lost its `pop edi` that way (its extent
         * ended on the `jmp` at 6F1ACD78) and the caller then read a field of
         * its object through a zeroed edi.
         *
         * A *mid-function* seed - a jump-table or branch target - must stay
         * short, because the prologue before it is not part of the fragment.
         * Growing those to the function's `ret` is what made a 0x4000 cap
         * explode ijl15 from 44 MB to 1.4 GB.
         *
         * So: whole function when the preceding byte says "entry", otherwise
         * the old 0x100 tail growth.  Note the guard is `whole ||` and not
         * just "not a terminator": an extent that ends exactly on a `jmp` is
         * still only half a function. */
        int whole = 0;
        {
            uint8_t prev = 0;
            if (start == L->image_lo ||
                (lf_read_va(L, start - 1, &prev, 1) == 1 &&
                 (prev == 0xCC || prev == 0x90 || prev == 0x00)))
                whole = 1;
        }
        if (L->exact_extent && !L->block_mode) {
            /* The caller supplied a validated whole-function extent.  Never
             * grow past it: the old whole-entry heuristic is what made full
             * seeds decode inline data and fabricate dispatch targets. */
            if (n > 0 && !last_word_is_term(ins[n - 1].insn.mnemonic)) {
                int k, last = 0;
                for (k = 0; k < n; k++)
                    if (last_word_is_term(ins[k].insn.mnemonic)) last = k + 1;
                if (last) n = last;
            }
        } else if (n > 0 && (whole || !last_word_is_term(ins[n - 1].insn.mnemonic))) {
            int grown = 0;
            int cap_grow = whole ? 0x800 : 0x100;
            while (grown < cap_grow) {
                InsnCopy *last = &ins[n - 1];
                uint32_t nxt;
                uint8_t more[300];
                size_t got3;
                int before;
                if (last_word_is_term(last->insn.mnemonic)) {
                    uint8_t pad = 0;
                    size_t pg = lf_read_va(L, (uint32_t)(last->insn.address + last->insn.size),
                                           &pad, 1);
                    if (whole && strstr(last->insn.mnemonic, "ret")) break;
                    if (!pg || pad == 0xCC || pad == 0x90) break;
                    if (strstr(last->insn.mnemonic, "jmp") &&
                        strchr(last->insn.op_str, '[')) break;
                }
                nxt = (uint32_t)(last->insn.address + last->insn.size);
                {
                    size_t budget = (size_t)(cap_grow - grown);
                    if (budget > sizeof more - 15) budget = sizeof more - 15;
                    got3 = lf_read_va(L, nxt, more, budget + 15);
                }
                if (!got3) break;
                before = n;
                decode_into(L, more, got3, nxt, &ins, &n, &cap);
                if (n == before) break;
                if (whole) {
                    int k;
                    for (k = before; k < n; k++)
                        if (strstr(ins[k].insn.mnemonic, "ret")) { n = k + 1; break; }
                }
                if (L->block_mode) {
                    int k;
                    for (k = before; k < n; k++)
                        if (last_word_is_term(ins[k].insn.mnemonic)) { n = k + 1; break; }
                }
                {
                    uint32_t ne = (uint32_t)(ins[n - 1].insn.address + ins[n - 1].insn.size);
                    grown += (int)(ne - nxt);
                }
                if (L->block_mode && last_word_is_term(ins[n - 1].insn.mnemonic))
                    break;
            }
            if (n > 0) {
                uint32_t ne = (uint32_t)(ins[n - 1].insn.address + ins[n - 1].insn.size);
                if (ne > end) end = ne;
            }
        }
    }

    *out_ins = ins;
    *out_n = n;
    if (out_end) *out_end = end;
    return 1;
}

static void append_str(char **out, size_t *len, size_t *cap, const char *s)
{
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap = *cap * 2 + 4096;
        *out = (char *)realloc(*out, *cap);
    }
    memcpy(*out + *len, s, n);
    *len += n;
}

/* ------------------------------------------------ A.2 flag planning */

static const char *flag_strip_rep(const char *m)
{
    if (!strncmp(m, "rep ", 4)) return m + 4;
    if (!strncmp(m, "repe ", 5)) return m + 5;
    if (!strncmp(m, "repne ", 6)) return m + 6;
    if (!strncmp(m, "repz ", 5)) return m + 5;
    if (!strncmp(m, "repnz ", 6)) return m + 6;
    return m;
}

static int flag_is_control(const char *m)
{
    m = flag_strip_rep(m);
    if (m[0] == 'j') return 1;
    if (!strncmp(m, "loop", 4)) return 1;
    return !strcmp(m, "call") || !strcmp(m, "ret") || !strcmp(m, "retn") ||
           !strcmp(m, "retf") || !strcmp(m, "iret") || !strcmp(m, "iretd") ||
           !strcmp(m, "hlt") || !strcmp(m, "int") || !strcmp(m, "int3") ||
           !strcmp(m, "into") || !strcmp(m, "ud2") ||
           !strcmp(m, "syscall") || !strcmp(m, "sysenter");
}

static LfFlagConsumer flag_consumer_of(Lifter *L, const cs_insn *in,
                                       uint8_t *mask)
{
    const char *m = in->mnemonic;
    const char *cc;
    (void)L;
    *mask = 0;
    if (m[0] == 'j' && strcmp(m, "jmp") &&
        strcmp(m, "jecxz") && strcmp(m, "jcxz")) {
        cc = m + 1;
        *mask = lf_cond_mask(cc);
        if (*mask && NOPS(in) >= 1 && OP(in, 0)->type == X86_OP_IMM)
            return LF_CONS_JCC;
        return LF_CONS_NONE;
    }
    if (!strncmp(m, "set", 3) && strcmp(m, "setssbsy")) {
        cc = m + 3;
        *mask = lf_cond_mask(cc);
        if (*mask && NOPS(in) == 1) return LF_CONS_SETCC;
        return LF_CONS_NONE;
    }
    if (!strncmp(m, "cmov", 4)) {
        cc = m + 4;
        *mask = lf_cond_mask(cc);
        if (*mask && NOPS(in) == 2) return LF_CONS_CMOV;
        return LF_CONS_NONE;
    }
    if (!strcmp(m, "lahf")) {
        /* LAHF is a flag reader but not a branch: it copies SF/ZF/AF/PF/CF
         * into AH.  Folding an FP compare into it removes the flag stores and
         * the separate LAHF read without changing the AH value. */
        *mask = LF_FLAG_SF | LF_FLAG_ZF | LF_FLAG_AF | LF_FLAG_PF | LF_FLAG_CF;
        return LF_CONS_LAHF;
    }
    return LF_CONS_NONE;
}

static LfFlagKind flag_producer_of(const cs_insn *in, int *sz)
{
    const char *m = in->mnemonic;
    int nops = NOPS(in);
    int s;

    *sz = 0;
    if (!strncmp(m, "lock ", 5)) return LF_FLAG_NONE;
    if (!strcmp(m, "ucomiss") || !strcmp(m, "comiss") ||
        !strcmp(m, "ucomisd") || !strcmp(m, "comisd")) {
        if (nops < 2) return LF_FLAG_NONE;
        /* Capstone reports the XMM register as 16 bytes; the compare width is
         * encoded in the mnemonic suffix, not in the operand size. */
        *sz = (m[strlen(m) - 1] == 'd') ? 8 : 4;
        return LF_FLAG_FP_CMP;
    }
    if (!strcmp(m, "inc") || !strcmp(m, "dec") || !strcmp(m, "neg")) {
        if (nops < 1 || OP(in, 0)->type == X86_OP_IMM) return LF_FLAG_NONE;
        s = OP(in, 0)->size;
        if (s != 1 && s != 2 && s != 4) return LF_FLAG_NONE;
        *sz = s;
        if (!strcmp(m, "inc")) return LF_FLAG_INC;
        if (!strcmp(m, "dec")) return LF_FLAG_DEC;
        return LF_FLAG_NEG;
    }
    if (!strcmp(m, "cmp") || !strcmp(m, "test") ||
        !strcmp(m, "add") || !strcmp(m, "sub") ||
        !strcmp(m, "and") || !strcmp(m, "or") || !strcmp(m, "xor") ||
        !strcmp(m, "adc") || !strcmp(m, "sbb")) {
        if (nops < 2 || OP(in, 0)->type == X86_OP_IMM) return LF_FLAG_NONE;
        s = OP(in, 0)->size;
        if (s != 1 && s != 2 && s != 4) return LF_FLAG_NONE;
        *sz = s;
        if (!strcmp(m, "cmp")) return LF_FLAG_CMP;
        if (!strcmp(m, "test")) return LF_FLAG_TEST;
        if (!strcmp(m, "add")) return LF_FLAG_ADD;
        if (!strcmp(m, "sub")) return LF_FLAG_SUB;
        if (!strcmp(m, "and")) return LF_FLAG_AND;
        if (!strcmp(m, "or")) return LF_FLAG_OR;
        if (!strcmp(m, "xor")) return LF_FLAG_XOR;
        if (!strcmp(m, "adc")) return LF_FLAG_ADC;
        return LF_FLAG_SBB;
    }
    return LF_FLAG_NONE;
}

/* Conservative flag-use summary.  Under-reporting a write would wrongly let a
 * producer's flags be treated as dead, so unknown integer instructions are
 * marked as readers of every flag and writers of none.  That keeps liveness
 * live and blocks fusion rather than changing behaviour. */
static LfFlagSummary *lf_get_summary(Lifter *L, uint32_t addr);

/* Flags live at an external tail jump.  entry_reads is what the target reads
 * before overwriting; the current function's exit needs must survive the jump
 * unless the target definitely overwrites them on every exit path. */
static uint8_t lf_tail_reads(Lifter *L, const cs_insn *in,
                             const uint32_t *labels, int nlabels)
{
    LfFlagSummary *s;
    if (!L->flag_boundary) return 0;
    if (NOPS(in) < 1 || OP(in, 0)->type != X86_OP_IMM)
        return LF_FLAG_ALL; /* unknown target */
    if (labels && label_has(labels, nlabels, (uint32_t)OP(in, 0)->imm))
        return 0;
    s = lf_get_summary(L, (uint32_t)OP(in, 0)->imm);
    if (!s) return LF_FLAG_ALL;
    return (uint8_t)((s->entry_reads |
                      (L->summary.exit_flags_needed &
                       (uint8_t)(LF_FLAG_ALL & ~s->exit_must_writes))) &
                     LF_FLAG_ALL);
}

static void flag_use(Lifter *L, const cs_insn *in, const uint32_t *labels,
                     int nlabels, uint8_t *reads, uint8_t *writes)
{
    const char *m = in->mnemonic;
    uint8_t r = 0, w = 0, cmask = 0;
    LfFlagConsumer cons;
    int is_cond = 0;

    if (!strncmp(m, "lock ", 5)) m += 5;

    if (!strncmp(m, "rep ", 4) || !strncmp(m, "repe ", 5) ||
        !strncmp(m, "repne ", 6) || !strncmp(m, "repz ", 5) ||
        !strncmp(m, "repnz ", 6)) {
        const char *op = strchr(m, ' ');
        op = op ? op + 1 : m;
        if (!strncmp(op, "cmps", 4) || !strncmp(op, "scas", 4)) {
            r |= LF_FLAG_ALL;
            w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF |
                 LF_FLAG_AF | LF_FLAG_PF;
        } else if (strncmp(op, "movs", 4) && strncmp(op, "stos", 4) &&
                   strncmp(op, "lods", 4)) {
            /* A rep prefix on a non-string instruction is outside the fast
             * path (notably the `rep ret` idiom).  Treat it as a full flag
             * barrier instead of silently calling it transparent. */
            r |= LF_FLAG_ALL;
        }
        *reads = (uint8_t)(r & LF_FLAG_ALL);
        *writes = (uint8_t)(w & LF_FLAG_ALL);
        return;
    }

    cons = flag_consumer_of(L, in, &cmask);
    if (cons != LF_CONS_NONE) {
        r |= cmask;
        is_cond = 1;
    } else if (m[0] == 'j' && strcmp(m, "jmp") &&
               strcmp(m, "jecxz") && strcmp(m, "jcxz")) {
        r |= LF_FLAG_ALL;
        is_cond = 1;
    } else if (!strncmp(m, "set", 3) && strcmp(m, "setssbsy")) {
        r |= LF_FLAG_ALL;
        is_cond = 1;
    } else if (!strncmp(m, "cmov", 4)) {
        r |= LF_FLAG_ALL;
        is_cond = 1;
    }
    if (is_cond) {
        if (cons == LF_CONS_JCC)
            r |= lf_tail_reads(L, in, labels, nlabels);
        *reads = (uint8_t)(r & LF_FLAG_ALL);
        *writes = (uint8_t)(w & LF_FLAG_ALL);
        return;
    }

    if (!strcmp(m, "loop") || !strcmp(m, "loope") || !strcmp(m, "loopz") ||
        !strcmp(m, "loopne") || !strcmp(m, "loopnz")) {
        if (strcmp(m, "loop")) r |= LF_FLAG_ZF;
        /* loop is also a control transfer; its external target needs the same
         * boundary reads as jmp/jcc.  The earlier else-if used to skip the
         * control branch below and silently lost the target's needs. */
        r |= lf_tail_reads(L, in, labels, nlabels);
    } else if (!strcmp(m, "pushf") || !strcmp(m, "pushfd") ||
               !strcmp(m, "pushfq")) {
        r |= LF_FLAG_ALL;
    } else if (!strcmp(m, "popf") || !strcmp(m, "popfd") ||
               !strcmp(m, "popfq")) {
        w |= LF_FLAG_ALL;
    } else if (!strcmp(m, "lahf")) {
        r |= LF_FLAG_CF | LF_FLAG_PF | LF_FLAG_AF | LF_FLAG_ZF | LF_FLAG_SF;
    } else if (!strcmp(m, "sahf")) {
        w |= LF_FLAG_CF | LF_FLAG_PF | LF_FLAG_AF | LF_FLAG_ZF | LF_FLAG_SF;
    } else if (!strcmp(m, "into")) {
        r |= LF_FLAG_ALL;
    } else if (!strcmp(m, "clc") || !strcmp(m, "stc")) {
        w |= LF_FLAG_CF;
    } else if (!strcmp(m, "cmc")) {
        r |= LF_FLAG_CF;
        w |= LF_FLAG_CF;
    } else if (!strcmp(m, "adc") || !strcmp(m, "sbb")) {
        r |= LF_FLAG_CF;
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF |
             LF_FLAG_AF | LF_FLAG_PF;
    } else if (!strcmp(m, "rcl") || !strcmp(m, "rcr")) {
        r |= LF_FLAG_CF;
        w |= LF_FLAG_CF | LF_FLAG_OF;
    } else if (!strcmp(m, "rol") || !strcmp(m, "ror")) {
        w |= LF_FLAG_CF | LF_FLAG_OF;
    } else if (!strcmp(m, "shl") || !strcmp(m, "sal") ||
               !strcmp(m, "shr") || !strcmp(m, "sar") ||
               !strcmp(m, "shld") || !strcmp(m, "shrd")) {
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_PF;
    } else if (!strcmp(m, "cmp") || !strcmp(m, "add") ||
               !strcmp(m, "sub") || !strcmp(m, "neg")) {
        /* flags_sub/flags_add/flags_logicz: the first three write AF too;
         * flags_* logic (and/or/xor/test) leaves AF undefined, so it must
         * stay conservative and not kill an incoming AF. */
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF |
             LF_FLAG_AF | LF_FLAG_PF;
    } else if (!strcmp(m, "test") || !strcmp(m, "and") ||
               !strcmp(m, "or") || !strcmp(m, "xor")) {
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF | LF_FLAG_PF;
    } else if (!strcmp(m, "inc") || !strcmp(m, "dec")) {
        w |= LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF | LF_FLAG_AF | LF_FLAG_PF;
    } else if (!strcmp(m, "bt") || !strcmp(m, "bts") ||
               !strcmp(m, "btr") || !strcmp(m, "btc")) {
        w |= LF_FLAG_CF;
    } else if (!strcmp(m, "bsf") || !strcmp(m, "bsr")) {
        w |= LF_FLAG_ZF;
    } else if (!strcmp(m, "xadd") || !strcmp(m, "cmpxchg")) {
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF |
             LF_FLAG_AF | LF_FLAG_PF;
    } else if (!strcmp(m, "cmpxchg8b")) {
        w |= LF_FLAG_ZF;
    } else if (!strcmp(m, "daa") || !strcmp(m, "das") ||
               !strcmp(m, "aaa") || !strcmp(m, "aas") ||
               !strcmp(m, "aam") || !strcmp(m, "aad")) {
        r |= LF_FLAG_ALL;
        w |= LF_FLAG_ALL;
    } else if (!strcmp(m, "mul") || !strcmp(m, "imul")) {
        /* MUL/IMUL write CF/OF and read no flags.  A.24 drops the write when
         * both are dead instead of treating the instruction as a full barrier. */
        w |= LF_FLAG_CF | LF_FLAG_OF;
    } else if (!strcmp(m, "div") || !strcmp(m, "idiv")) {
        /* DIV leaves flags undefined.  Keep the existing helper behaviour
         * (they are untouched), but kill the liveness state so an earlier
         * producer is not kept alive across the division. */
        w |= LF_FLAG_ALL;
    } else if (m[0] == 'f') {
        if (!strncmp(m, "fcmov", 5))
            r |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_PF;
        else if (!strncmp(m, "fcomi", 5) || !strncmp(m, "fucomi", 6) ||
                 !strncmp(m, "fcompi", 6) || !strncmp(m, "fucompi", 7))
            w |= LF_FLAG_ALL;
    } else if (lf_is_mmx(L, (cs_insn *)in) || lf_is_sse(L, (cs_insn *)in)) {
        if (strstr(m, "comis") || strstr(m, "ucomis"))
            w |= LF_FLAG_ALL;
        else if (strstr(m, "ptest") || strstr(m, "vptest"))
            r |= LF_FLAG_ALL;
    } else if (!strncmp(m, "movs", 4) || !strncmp(m, "stos", 4) ||
               !strncmp(m, "lods", 4)) {
        /* string move: no flags */
    } else if (!strncmp(m, "cmps", 4) || !strncmp(m, "scas", 4)) {
        w |= LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF |
             LF_FLAG_AF | LF_FLAG_PF;
    } else if (!strcmp(m, "mov") || !strcmp(m, "movzx") ||
               !strcmp(m, "movsx") || !strcmp(m, "movsxd") ||
               !strcmp(m, "lea") || !strcmp(m, "not") ||
               !strcmp(m, "push") || !strcmp(m, "pop") ||
               !strcmp(m, "xchg") ||
               !strcmp(m, "bswap") || !strcmp(m, "nop") ||
               !strcmp(m, "hint_nop") || !strncmp(m, "prefetch", 8) ||
               !strcmp(m, "cbw") || !strcmp(m, "cwde") ||
               !strcmp(m, "cwd") || !strcmp(m, "cdq") ||
               !strcmp(m, "pusha") || !strcmp(m, "popa") ||
               !strcmp(m, "pushad") || !strcmp(m, "popad") ||
               !strcmp(m, "enter") || !strcmp(m, "leave") ||
               !strcmp(m, "xlat") || !strcmp(m, "stmxcsr") ||
               !strcmp(m, "ldmxcsr") || !strcmp(m, "emms") ||
               !strcmp(m, "lfence") || !strcmp(m, "mfence") ||
               !strcmp(m, "sfence") || !strcmp(m, "pause") ||
               !strcmp(m, "wait") || !strcmp(m, "cpuid") ||
               !strcmp(m, "rdtsc") || !strcmp(m, "rdtscp")) {
        /* no EFLAGS effect */
    } else if (flag_is_control(m)) {
        /* call/ret/int and unsupported transfers: a caller, callee or trap
         * handler may observe every flag.  With the global boundary model,
         * use per-function summaries instead of the conservative ALL. */
        if (!strcmp(m, "call")) {
            if (L->flag_boundary && NOPS(in) >= 1 &&
                OP(in, 0)->type == X86_OP_IMM) {
                LfFlagSummary *s = lf_get_summary(L, (uint32_t)OP(in, 0)->imm);
                if (s) {
                    /* The callee needs the caller's incoming flags only for
                     * what it reads before overwriting them (entry_reads).
                     * The flags it leaves untouched are the caller's own
                     * values, so they must stay live only when the
                     * continuation after the call reads them: that is exactly
                     * the generic liveness rule `in = reads | (out & ~writes)`
                     * with `writes = exit_must_writes` (a flag written on
                     * every exit path carries the callee's value).  Adding
                     * `~exit_must_writes` to `reads` here as well would make
                     * every flag the callee might preserve live at every call
                     * regardless of the continuation, cancelling that rule.
                     * The must-set is sound (intersection over every exit;
                     * external tails and traps count as must-write-none), so
                     * the continuation rule is strictly tighter and
                     * equivalent.  Measured on the game module (116 942
                     * functions, shared func_map): 226 237 -> 225 901 flag
                     * helper sites. */
                    r |= s->entry_reads;
                    w |= s->exit_must_writes;
                } else {
                    /* No summary (table or allocation failure).  The callee
                     * may leave a flag untouched, so killing it here would
                     * expose a stale pre-call value.  Keep every incoming
                     * flag. */
                    r |= LF_FLAG_ALL;
                }
            } else {
                r |= LF_FLAG_ALL;
            }
        } else if (!strcmp(m, "jmp") || m[0] == 'j' ||
                   !strncmp(m, "loop", 4)) {
            r |= lf_tail_reads(L, in, labels, nlabels);
        } else if (L->flag_boundary &&
                   (!strcmp(m, "ret") || !strcmp(m, "retn") ||
                    !strcmp(m, "retf"))) {
            /* The ret must keep every flag the caller needs alive, not only
             * the flags the summary believes this function may write.  The
             * may-write set can still be incomplete for conditional OF forms
             * and for helpers whose exact EFLAGS effect is not modelled;
             * filtering by it would drop the function's own writer and
             * expose a stale incoming value.  An unknown/no-summary function
             * still takes the conservative ALL path below. */
            if (L->summary.addr != 0xffffffffu)
                r |= (uint8_t)(L->summary.exit_flags_needed & LF_FLAG_ALL);
            else
                r |= LF_FLAG_ALL;
        } else {
            r |= LF_FLAG_ALL;
        }
    } else {
        r |= LF_FLAG_ALL;
    }

    *reads = (uint8_t)(r & LF_FLAG_ALL);
    *writes = (uint8_t)(w & LF_FLAG_ALL);
}

/* Can this producer drop its flag writes?  Only when every flag it writes is
 * dead on every outgoing edge.  flag_use() already adds AF for the producer
 * kinds whose helper writes it; the extra AF term below is a defensive guard
 * for a future kind/helper mismatch, not the primary source of that bit. */
static int flag_dead(Lifter *L, const cs_insn *in, int *kind, int *sz)
{
    uint8_t reads, writes;
    int k;
    if (!L->flagless || !L->flag_live_out || L->flag_current_index < 0) return 0;
    /* cmp/test with a memory operand is also a guest load.  Dropping it would
     * hide a possible page fault, so only the register/immediate forms may be
     * removed outright; memory forms fall back to the flags helper. */
    if (!strcmp(in->mnemonic, "cmp") || !strcmp(in->mnemonic, "test")) {
        for (k = 0; k < NOPS(in); k++)
            if (OP(in, k)->type == X86_OP_MEM) return 0;
    }
    *kind = flag_producer_of(in, sz);
    if (*kind == LF_FLAG_NONE) return 0;
    flag_use(L, in, NULL, 0, &reads, &writes);
    if (L->flag_live_out[L->flag_current_index] &
        (writes | (lf_flag_producer_af(*kind) ? LF_FLAG_AF : 0)))
        return 0;
    return 1;
}

static int flag_insn_index(const InsnCopy *ins, int n, uint64_t addr)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint64_t a = ins[mid].insn.address;
        if (a == addr) return mid;
        if (a < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

/* ---- global call/ret flag summaries ---- */

static int is_ret_mnemonic(const char *m)
{
    return !strcmp(m, "ret") || !strcmp(m, "retn") || !strcmp(m, "retf");
}

static void flag_use_arch(Lifter *L, const cs_insn *in, uint8_t *reads,
                          uint8_t *writes)
{
    int save = L->flag_boundary;
    L->flag_boundary = 0;
    flag_use(L, in, NULL, 0, reads, writes);
    L->flag_boundary = save;
    if (!strcmp(in->mnemonic, "call") || !strcmp(in->mnemonic, "ret") ||
        !strcmp(in->mnemonic, "retn") || !strcmp(in->mnemonic, "retf") ||
        !strcmp(in->mnemonic, "iret") || !strcmp(in->mnemonic, "iretd") ||
        !strcmp(in->mnemonic, "hlt") || !strcmp(in->mnemonic, "int") ||
        !strcmp(in->mnemonic, "int3") || !strcmp(in->mnemonic, "into") ||
        !strcmp(in->mnemonic, "syscall") ||
        !strcmp(in->mnemonic, "sysenter")) {
        *reads = 0;
        *writes = 0;
    }
    if (*reads == LF_FLAG_ALL && *writes == 0)
        *writes = LF_FLAG_ALL; /* unknown instruction may write flags */
}

static int lf_func_index(Lifter *L, uint32_t addr)
{
    size_t lo = 0, hi = L->func_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (L->func_map[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo < L->func_n && L->func_map[lo].addr == addr)
        return (int)lo;
    return -1;
}

static uint32_t lf_func_size(Lifter *L, uint32_t addr)
{
    int idx = lf_func_index(L, addr);
    return idx >= 0 ? L->func_map[idx].size : 0;
}

/* The function whose claimed [addr, addr+size) range contains the value.
 * Used only by the address-taken scan: an interior pointer (a thunk or a
 * computed entry) still makes that function's ret indirectly reachable, so
 * the containing function has to stay conservative. */
static int lf_func_containing(Lifter *L, uint32_t addr)
{
    size_t lo = 0, hi = L->func_n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (L->func_map[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo < L->func_n && L->func_map[lo].addr == addr)
        return (int)lo;
    if (lo > 0) {
        size_t p = lo - 1;
        /* funcs.txt can end a function at a jmp to a shared epilogue, while
         * lf_decode_extent() keeps growing it: the 0x800 cap is checked per
         * batch, so the grown extent can overshoot it by one 300-byte batch.
         * Accept 0xC00 past the claimed size too: an interior pointer there
         * still makes the function's ret indirectly reachable.  Over-marking
         * only costs optimization; a missed mark would hide the ret. */
        uint64_t end = (uint64_t)L->func_map[p].addr + L->func_map[p].size + 0xC00u;
        if ((uint64_t)addr < end) return (int)p;
    }
    return -1;
}

static uint32_t lf_summary_hash(uint32_t addr)
{
    return (addr * 2654435761u) >> 8;
}

static void lf_summary_table_init(Lifter *L, size_t cap)
{
    size_t i;
    if (L->summary_table) return;
    while (cap & (cap - 1)) cap++;
    if (cap < 1024) cap = 1024;
    L->summary_table_cap = cap;
    L->summary_table = (LfFlagSummary *)calloc(cap, sizeof(LfFlagSummary));
    if (!L->summary_table) return;
    for (i = 0; i < cap; i++) L->summary_table[i].addr = 0xffffffffu;
}

static LfFlagSummary *lf_summary_lookup(Lifter *L, uint32_t addr)
{
    size_t mask, idx;
    if (!L->summary_table) return NULL;
    mask = L->summary_table_cap - 1;
    idx = lf_summary_hash(addr) & mask;
    while (L->summary_table[idx].addr != 0xffffffffu) {
        if (L->summary_table[idx].addr == addr)
            return &L->summary_table[idx];
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static LfFlagSummary *lf_summary_insert_raw(Lifter *L, uint32_t addr)
{
    size_t mask = L->summary_table_cap - 1;
    size_t idx = lf_summary_hash(addr) & mask;
    while (L->summary_table[idx].addr != 0xffffffffu) {
        if (L->summary_table[idx].addr == addr)
            return &L->summary_table[idx];
        idx = (idx + 1) & mask;
    }
    L->summary_table[idx].addr = addr;
    L->summary_table[idx].entry_reads = LF_FLAG_ALL;
    L->summary_table[idx].exit_may_writes = LF_FLAG_ALL;
    L->summary_table[idx].exit_must_writes = 0;
    L->summary_table[idx].exit_flags_needed = 0;
    L->summary_table[idx].computed = 0;
    L->summary_table[idx].conservative = 1;
    L->summary_table[idx].queued = 0;
    L->summary_table_n++;
    return &L->summary_table[idx];
}

static void lf_summary_grow(Lifter *L)
{
    size_t old_cap = L->summary_table_cap;
    LfFlagSummary *old_table = L->summary_table;
    size_t new_cap = old_cap * 2;
    LfFlagSummary *new_table;
    size_t i;
    if (!old_table) { lf_summary_table_init(L, 1024); return; }
    new_table = (LfFlagSummary *)calloc(new_cap, sizeof(LfFlagSummary));
    if (!new_table) return;
    for (i = 0; i < new_cap; i++) new_table[i].addr = 0xffffffffu;
    L->summary_table = new_table;
    L->summary_table_cap = new_cap;
    L->summary_table_n = 0;
    for (i = 0; i < old_cap; i++) {
        if (old_table[i].addr != 0xffffffffu) {
            LfFlagSummary *s = lf_summary_insert_raw(L, old_table[i].addr);
            if (s) *s = old_table[i];
        }
    }
    free(old_table);
}

static LfFlagSummary *lf_summary_insert(Lifter *L, uint32_t addr)
{
    LfFlagSummary *s;
    if (!L->summary_table) lf_summary_table_init(L, 1024);
    if (!L->summary_table) {
        L->summary_incomplete = 1;
        return NULL;
    }
    /* Updating an existing entry must not depend on the load factor: a full
     * table used to return NULL for an address that was already present. */
    s = lf_summary_lookup(L, addr);
    if (s) return s;
    if (L->summary_table_n * 10 >= L->summary_table_cap * 7)
        lf_summary_grow(L);
    if (!L->summary_table ||
        L->summary_table_n * 10 >= L->summary_table_cap * 7) {
        /* A full table must not silently drop summaries: callers would use
         * stale N=0 and the ret would not store their flags. */
        L->summary_incomplete = 1;
        return NULL;
    }
    s = lf_summary_insert_raw(L, addr);
    if (!s) L->summary_incomplete = 1;
    return s;
}

static int is_flag_barrier(const char *m)
{
    return !strcmp(m, "hlt") || !strcmp(m, "int") || !strcmp(m, "int3") ||
           !strcmp(m, "into") || !strcmp(m, "iret") ||
           !strcmp(m, "iretd") || !strcmp(m, "syscall") ||
           !strcmp(m, "sysenter") || !strcmp(m, "rsm") ||
           !strcmp(m, "ud2");
}

/* True only when the instruction defines the flags it writes on every
 * execution.  Call/return/trap barriers are handled separately; shifts and
 * rotates with a zero or variable count, and DIV/IDIV, are deliberately not
 * in this set because their flag effects are conditional or undefined. */
static int is_must_flag_writer(const cs_insn *in)
{
    const char *m = in->mnemonic;
    int sz;
    if (flag_producer_of(in, &sz) != LF_FLAG_NONE) return 1;
    return !strcmp(m, "popf") || !strcmp(m, "popfd") ||
           !strcmp(m, "popfq") || !strcmp(m, "sahf") ||
           !strncmp(m, "cmps", 4) || !strncmp(m, "scas", 4) ||
           !strncmp(m, "fcomi", 5) || !strncmp(m, "fucomi", 6) ||
           !strncmp(m, "fcompi", 6) || !strncmp(m, "fucompi", 7) ||
           !strcmp(m, "mul") || !strcmp(m, "imul") ||
           !strcmp(m, "bt") || !strcmp(m, "bts") ||
           !strcmp(m, "btr") || !strcmp(m, "btc") ||
           !strcmp(m, "bsf") || !strcmp(m, "bsr") ||
           !strcmp(m, "stc") || !strcmp(m, "clc") ||
           !strcmp(m, "cmc") || !strcmp(m, "xadd") ||
           !strcmp(m, "cmpxchg") || !strcmp(m, "cmpxchg8b");
}

/* Interprocedural summary refinement.
 *
 * A direct call or a tail jump to a function of this module is not an opaque
 * barrier: the target reads exactly entry_reads[target] before overwriting
 * and guarantees exit_must_writes[target].  The masks are therefore a
 * fixpoint over the call graph.  lf_precompute_summaries() repeats Phase 1
 * from the barrier model until nothing changes; g_summary_xproc is set for
 * the refinement passes only, so pass 0 is byte-identical to the old model
 * and every pass can only shrink a mask (sound post-fixpoint at any cap).
 */
#ifndef LF_SUMMARY_PASSES
/* Measured on the final game list (159 329 functions), entry_reads = ALL per
 * pass: 75 790 (barrier), 43 935, 42 060, 41 948, 41 944, 41 944.  The fourth
 * pass onward changes 193 / 86 / 31 functions and moves the emitted helper
 * count from 178 636 to 178 488 (0,08%), so the lifter stops after three
 * passes instead of paying for three more full decodes of every function. */
#define LF_SUMMARY_PASSES 3
#endif

static int g_summary_xproc;

static LfFlagSummary *summary_known(Lifter *L, uint32_t addr)
{
    LfFlagSummary *s;
    if (!g_summary_xproc) return NULL;
    s = lf_summary_lookup(L, addr);
    if (!s || !s->computed) return NULL;
    return s;
}

static int lf_summary_cfg(Lifter *L, const InsnCopy *ins, int n,
                          LfFlagInsn *d)
{
    int i;
    int has_indirect = 0;
    for (i = 0; i < n; i++) {
        const cs_insn *in = &ins[i].insn;
        const char *m = in->mnemonic;
        d[i].reads = d[i].writes = d[i].must_writes = 0;
        d[i].is_ret = (uint8_t)is_ret_mnemonic(m);
        flag_use_arch(L, in, &d[i].reads, &d[i].writes);
        if (!strcmp(m, "call") || is_flag_barrier(m)) {
            /* A callee or trap handler may read any incoming flag and leave
             * any outgoing flag; nothing is a guaranteed write.  A direct
             * call to a function of this module is not an opaque barrier in
             * the refinement passes: its summary says exactly what it reads
             * before overwriting and what it guarantees to write. */
            LfFlagSummary *cs = NULL;
            if (!strcmp(m, "call") && NOPS(in) >= 1 &&
                OP(in, 0)->type == X86_OP_IMM)
                cs = summary_known(L, (uint32_t)OP(in, 0)->imm);
            if (cs) {
                d[i].reads = cs->entry_reads;
                d[i].writes = cs->exit_may_writes;
                d[i].must_writes = cs->exit_must_writes;
            } else {
                d[i].reads = LF_FLAG_ALL;
                d[i].writes = LF_FLAG_ALL;
                d[i].must_writes = 0;
            }
        } else if (d[i].is_ret) {
            d[i].reads = 0;
            d[i].writes = 0;
            d[i].must_writes = 0;
        } else if (d[i].reads == LF_FLAG_ALL &&
                   d[i].writes == LF_FLAG_ALL) {
            d[i].must_writes = 0;
        } else if (is_must_flag_writer(in)) {
            d[i].must_writes = d[i].writes;
        } else {
            d[i].must_writes = 0;
        }
        d[i].succ1 = d[i].succ2 = -2;
        if (!strcmp(m, "jmp")) {
            if (NOPS(in) >= 1 && OP(in, 0)->type == X86_OP_IMM) {
                int t = flag_insn_index(ins, n, (uint64_t)OP(in, 0)->imm);
                if (t < 0) {
                    /* The target leaves the decoded extent.  In a refinement
                     * pass a known function of this module is exact; only an
                     * unknown target has to read any incoming flag. */
                    LfFlagSummary *js =
                        summary_known(L, (uint32_t)OP(in, 0)->imm);
                    if (js) {
                        d[i].reads = js->entry_reads;
                        d[i].writes = js->exit_may_writes;
                        d[i].must_writes = js->exit_must_writes;
                    } else {
                        d[i].reads = LF_FLAG_ALL;
                        d[i].writes = LF_FLAG_ALL;
                        d[i].must_writes = 0;
                    }
                }
                d[i].succ1 = t >= 0 ? t : -1;
            } else {
                /* The target is unknown: it may read any incoming flag and
                 * leave any outgoing one, exactly like an indirect call. */
                d[i].reads = LF_FLAG_ALL;
                d[i].writes = LF_FLAG_ALL;
                d[i].must_writes = 0;
                d[i].succ1 = -1;
                has_indirect = 1;
            }
        } else if (m[0] == 'j' || !strncmp(m, "loop", 4)) {
            if (NOPS(in) >= 1 && OP(in, 0)->type == X86_OP_IMM) {
                int t = flag_insn_index(ins, n, (uint64_t)OP(in, 0)->imm);
                if (t < 0) {
                    /* Only the taken edge leaves the extent: it needs what
                     * the target reads before overwriting, while the
                     * fallthrough keeps the ordinary dataflow.  Modelling the
                     * whole instruction as a barrier would poison both. */
                    LfFlagSummary *js =
                        summary_known(L, (uint32_t)OP(in, 0)->imm);
                    if (js) {
                        d[i].reads |= js->entry_reads;
                        d[i].writes |= js->exit_may_writes;
                    } else {
                        d[i].reads = LF_FLAG_ALL;
                        d[i].writes = LF_FLAG_ALL;
                    }
                    d[i].must_writes = 0;
                }
                d[i].succ1 = t >= 0 ? t : -1;
            } else {
                d[i].reads = LF_FLAG_ALL;
                d[i].writes = LF_FLAG_ALL;
                d[i].must_writes = 0;
                d[i].succ1 = -1;
                has_indirect = 1;
            }
            d[i].succ2 = (i + 1 < n) ? i + 1 : -1;
        } else if (!strcmp(m, "call")) {
            if (NOPS(in) >= 1 && OP(in, 0)->type != X86_OP_IMM)
                has_indirect = 1;
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
        } else if (!strcmp(m, "ret") || !strcmp(m, "retn") ||
                   !strcmp(m, "retf") || !strcmp(m, "hlt") ||
                   !strcmp(m, "iret") || !strcmp(m, "iretd")) {
            /* no successor */
        } else if (!strcmp(m, "int3") || !strcmp(m, "int") ||
                   !strcmp(m, "into")) {
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
            d[i].succ2 = -1;
        } else if (flag_is_control(m)) {
            d[i].succ1 = -1;
            d[i].succ2 = -1;
        } else {
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
        }
    }
    return has_indirect;
}

static uint8_t lf_entry_reads(const LfFlagInsn *d, int n)
{
    uint8_t *in, *queued, entry_reads = 0;
    int *work;
    size_t head = 0, tail = 0, work_cap;
    if (n <= 0) return LF_FLAG_ALL;
    work_cap = (size_t)n * 8 + 8;
    in = (uint8_t *)calloc((size_t)n, 1);
    queued = (uint8_t *)calloc((size_t)n, 1);
    work = (int *)malloc(work_cap * sizeof(int));
    if (!in || !queued || !work) {
        free(in); free(queued); free(work);
        return LF_FLAG_ALL;
    }
    in[0] = LF_FLAG_ALL;
    work[tail++] = 0;
    queued[0] = 1;
    while (head < tail) {
        int i = work[head++];
        uint8_t out = (uint8_t)(in[i] & ~d[i].must_writes);
        entry_reads |= (uint8_t)(d[i].reads & in[i]);
        int s;
        for (s = 0; s < 2; s++) {
            int succ = s == 0 ? d[i].succ1 : d[i].succ2;
            if (succ >= 0 && succ < n) {
                uint8_t ni = (uint8_t)(in[succ] | out);
                if (ni != in[succ]) {
                    in[succ] = ni;
                    if (!queued[succ]) {
                        if (tail >= work_cap) {
                            free(in); free(queued); free(work);
                            return LF_FLAG_ALL;
                        }
                        queued[succ] = 1;
                        work[tail++] = succ;
                    }
                }
            }
        }
        queued[i] = 0;
    }
    free(in); free(queued); free(work);
    return entry_reads;
}

static uint8_t lf_exit_may_writes(const LfFlagInsn *d, int n)
{
    uint8_t *in, *queued, exit_may = 0;
    int *work, any_exit = 0;
    size_t head = 0, tail = 0, work_cap;
    if (n <= 0) return LF_FLAG_ALL;
    work_cap = (size_t)n * 8 + 8;
    in = (uint8_t *)calloc((size_t)n, 1);
    queued = (uint8_t *)calloc((size_t)n, 1);
    work = (int *)malloc(work_cap * sizeof(int));
    if (!in || !queued || !work) {
        free(in); free(queued); free(work);
        return LF_FLAG_ALL;
    }
    in[0] = 0;
    work[tail++] = 0;
    queued[0] = 1;
    while (head < tail) {
        int i = work[head++];
        uint8_t out = (uint8_t)(in[i] | d[i].writes);
        int s;
        /* Every path that leaves the function counts, not only a direct ret.
         * An external tail jump, hlt/iret or an unresolved branch is modelled
         * as a barrier with writes=ALL and must=0 by lf_summary_cfg(); if it
         * were ignored whenever another path has a ret, the caller would
         * wrongly assume that this exit preserves or rewrites a flag. */
        if (d[i].succ1 == -1 || d[i].succ2 == -1 ||
            (d[i].succ1 < 0 && d[i].succ2 < 0)) {
            exit_may |= out;
            any_exit = 1;
        }
        for (s = 0; s < 2; s++) {
            int succ = s == 0 ? d[i].succ1 : d[i].succ2;
            if (succ >= 0 && succ < n) {
                uint8_t ni = (uint8_t)(in[succ] | out);
                if (ni != in[succ]) {
                    in[succ] = ni;
                    if (!queued[succ]) {
                        if (tail >= work_cap) {
                            free(in); free(queued); free(work);
                            return LF_FLAG_ALL;
                        }
                        queued[succ] = 1;
                        work[tail++] = succ;
                    }
                }
            }
        }
        queued[i] = 0;
    }
    free(in); free(queued); free(work);
    return any_exit ? exit_may : LF_FLAG_ALL;
}

static uint8_t lf_exit_must_writes(const LfFlagInsn *d, int n)
{
    uint8_t *in, *queued, *valid, exit_must = LF_FLAG_ALL;
    int *work, any_exit = 0;
    size_t head = 0, tail = 0, work_cap;
    if (n <= 0) return 0;
    work_cap = (size_t)n * 8 + 8;
    in = (uint8_t *)calloc((size_t)n, 1);
    queued = (uint8_t *)calloc((size_t)n, 1);
    valid = (uint8_t *)calloc((size_t)n, 1);
    work = (int *)malloc((size_t)work_cap * sizeof(int));
    if (!in || !queued || !valid || !work) {
        free(in); free(queued); free(valid); free(work);
        return 0;
    }
    /* Intersection analysis: a successor starts at TOP and is tightened by
     * every predecessor.  The valid[] bit distinguishes "not visited yet"
     * from a real ALL value, so a first predecessor that writes all flags
     * still schedules the successor. */
    in[0] = 0;
    valid[0] = 1;
    work[tail++] = 0;
    queued[0] = 1;
    while (head < tail) {
        int i = work[head++];
        uint8_t out = (uint8_t)(in[i] | d[i].must_writes);
        int s;
        /* Intersect over every exit path, including external tail jumps and
         * traps.  Such a barrier has must_writes=0, so a flag written only on
         * the ret path is not claimed as a must-write for the whole function;
         * otherwise the caller could drop the pre-call value and observe a
         * stale flag after the barrier's target eventually returns. */
        if (d[i].succ1 == -1 || d[i].succ2 == -1 ||
            (d[i].succ1 < 0 && d[i].succ2 < 0)) {
            exit_must &= out;
            any_exit = 1;
        }
        for (s = 0; s < 2; s++) {
            int succ = s == 0 ? d[i].succ1 : d[i].succ2;
            if (succ >= 0 && succ < n) {
                int first = !valid[succ];
                uint8_t ni = first ? out : (uint8_t)(in[succ] & out);
                if (first || ni != in[succ]) {
                    valid[succ] = 1;
                    in[succ] = ni;
                    if (!queued[succ]) {
                        if (tail >= work_cap) {
                            free(in); free(queued); free(valid); free(work);
                            return 0;
                        }
                        queued[succ] = 1;
                        work[tail++] = succ;
                    }
                }
            }
        }
        queued[i] = 0;
    }
    free(in); free(queued); free(valid); free(work);
    /* No direct ret: the function may leave through a tail jump or never
     * return.  Claiming that it must write flags would let its caller drop
     * pre-call flag values; return "none" instead. */
    return any_exit ? exit_must : 0;
}

static void lf_compute_summary(Lifter *L, const InsnCopy *ins, int n,
                               uint32_t addr, LfFlagSummary *out)
{
    LfFlagInsn *d;
    out->addr = addr;
    out->computed = 0;
    out->queued = 0;
    out->conservative = 1;
    if (n <= 0) {
        out->entry_reads = LF_FLAG_ALL;
        out->exit_may_writes = LF_FLAG_ALL;
        out->exit_must_writes = 0;
        out->exit_flags_needed = LF_FLAG_ALL;
        return;
    }
    d = (LfFlagInsn *)calloc((size_t)n, sizeof *d);
    if (!d) {
        out->entry_reads = LF_FLAG_ALL;
        out->exit_may_writes = LF_FLAG_ALL;
        out->exit_must_writes = 0;
        out->exit_flags_needed = LF_FLAG_ALL;
        return;
    }
    if (lf_summary_cfg(L, ins, n, d)) {
        out->entry_reads = LF_FLAG_ALL;
        out->exit_may_writes = LF_FLAG_ALL;
        out->exit_must_writes = 0;
        out->exit_flags_needed = LF_FLAG_ALL;
        free(d);
        return;
    }
    /* The size in funcs.txt can end before the real terminator (the lifted
     * extent is grown past a jmp to a shared epilogue).  A trailing jmp/jcc
     * is modelled as an external barrier and its needs are propagated to the
     * target, but a non-terminator means the decoded extent is cut in the
     * middle of the function; its continuation is unknown. */
    if (!last_word_is_term(ins[n - 1].insn.mnemonic)) {
        out->entry_reads = LF_FLAG_ALL;
        out->exit_may_writes = LF_FLAG_ALL;
        out->exit_must_writes = 0;
        out->exit_flags_needed = LF_FLAG_ALL;
        out->conservative = 1;
        free(d);
        return;
    }
    out->entry_reads = lf_entry_reads(d, n);
    out->exit_may_writes = lf_exit_may_writes(d, n);
    out->exit_must_writes = lf_exit_must_writes(d, n);
    /* Callers replace this with the propagated N or the global fallback; the
     * default only matters when no summary could be stored, where ALL is the
     * only safe choice (may_writes does not cover AF and some OF forms). */
    out->exit_flags_needed = LF_FLAG_ALL;
    out->conservative = 0;
    free(d);
}

static LfFlagSummary *lf_get_summary(Lifter *L, uint32_t addr)
{
    LfFlagSummary *s;
    LfFlagSummary tmp;
    uint32_t size;
    InsnCopy *ins = NULL;
    int n = 0;
    uint8_t need, queued;
    uint8_t precomputed = (uint8_t)(L->summary_precomputed != 0);

    s = lf_summary_lookup(L, addr);
    if (s && s->computed) return s;
    size = lf_func_size(L, addr);
    if (!size) {
        s = lf_summary_insert(L, addr);
        if (s) {
            queued = s->queued;
            s->entry_reads = LF_FLAG_ALL;
            s->exit_may_writes = LF_FLAG_ALL;
            s->exit_must_writes = 0;
            s->exit_flags_needed = LF_FLAG_ALL;
            s->computed = 1;
            s->conservative = 1;
            s->queued = queued;
        }
        return s;
    }
    if (!lf_decode_extent(L, addr, size, &ins, &n, NULL) || n <= 0) {
        free(ins);
        s = lf_summary_insert(L, addr);
        if (s) {
            queued = s->queued;
            s->entry_reads = LF_FLAG_ALL;
            s->exit_may_writes = LF_FLAG_ALL;
            s->exit_must_writes = 0;
            s->exit_flags_needed = LF_FLAG_ALL;
            s->computed = 1;
            s->conservative = 1;
            s->queued = queued;
        }
        return s;
    }
    lf_compute_summary(L, ins, n, addr, &tmp);
    s = lf_summary_insert(L, addr);
    if (s) {
        need = s->exit_flags_needed;
        queued = s->queued;
        /* During precompute a fresh summary starts with N=0; Phase 2 fixes
         * that after callers have propagated their live_out.  After
         * precompute that would be a hole (the function was skipped because
         * decode or insertion failed), so keep every flag. */
        if (!tmp.conservative)
            tmp.exit_flags_needed = precomputed ? LF_FLAG_ALL : need;
        tmp.computed = 1;
        tmp.queued = queued;
        *s = tmp;
    }
    free(ins);
    return s;
}

void lf_summary_init(Lifter *L, size_t cap)
{
    lf_summary_table_init(L, cap);
}

static int build_flag_plan(Lifter *L, const InsnCopy *ins, int n,
                           const uint32_t *labels, int nlabels,
                           uint8_t **role_out, LfFlagFuse **fuse_out,
                           uint8_t **live_out_out)
{
    LfFlagInsn *d;
    LfFlagFuse *pairs, *fuse;
    uint8_t *role, *live_out;
    int i, nf;

    *role_out = NULL;
    *fuse_out = NULL;
    *live_out_out = NULL;
    if (n <= 0) return 0;
    d = (LfFlagInsn *)calloc((size_t)n, sizeof *d);
    pairs = (LfFlagFuse *)calloc((size_t)n, sizeof *pairs);
    live_out = (uint8_t *)calloc((size_t)n, 1);
    if (!d || !pairs || !live_out) {
        free(d);
        free(pairs);
        free(live_out);
        return -1;
    }
    for (i = 0; i < n; i++) {
        const cs_insn *in = &ins[i].insn;
        const char *m = in->mnemonic;
        int sz = 0;
        uint8_t mask = 0;
        d[i].is_label = (uint8_t)(label_has(labels, nlabels, in->address) != 0);
        d[i].is_control = (uint8_t)flag_is_control(m);
        d[i].is_ret = (uint8_t)is_ret_mnemonic(m);
        d[i].is_call = (uint8_t)!strcmp(m, "call");
        d[i].tail_exact = (uint8_t)L->flag_boundary;
        d[i].consumer = (uint8_t)flag_consumer_of(L, in, &mask);
        d[i].cond_mask = mask;
        d[i].producer = (uint8_t)flag_producer_of(in, &sz);
        d[i].size = (uint8_t)sz;
        flag_use(L, in, labels, nlabels, &d[i].reads, &d[i].writes);

        d[i].succ1 = d[i].succ2 = -2;
        if (!strcmp(m, "jmp")) {
            if (NOPS(in) >= 1 && OP(in, 0)->type == X86_OP_IMM) {
                int t = flag_insn_index(ins, n, (uint64_t)OP(in, 0)->imm);
                d[i].succ1 = t >= 0 ? t : -1;
            } else {
                d[i].succ1 = -1;
            }
        } else if (m[0] == 'j' || !strncmp(m, "loop", 4)) {
            if (NOPS(in) >= 1 && OP(in, 0)->type == X86_OP_IMM) {
                int t = flag_insn_index(ins, n, (uint64_t)OP(in, 0)->imm);
                d[i].succ1 = t >= 0 ? t : -1;
            } else {
                d[i].succ1 = -1;
            }
            d[i].succ2 = (i + 1 < n) ? i + 1 : -1;
        } else if (!strcmp(m, "call")) {
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
        } else if (!strcmp(m, "ret") || !strcmp(m, "retn") ||
                   !strcmp(m, "retf") || !strcmp(m, "hlt") ||
                   !strcmp(m, "iret") || !strcmp(m, "iretd")) {
            /* no successor */
        } else if (!strcmp(m, "int3") || !strcmp(m, "int") ||
                   !strcmp(m, "into")) {
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
            d[i].succ2 = -1;
        } else if (flag_is_control(m)) {
            d[i].succ1 = -1;
            d[i].succ2 = -1;
        } else {
            d[i].succ1 = (i + 1 < n) ? i + 1 : -1;
        }
    }
    /* flag_use() folds the external target's needs into reads[] for liveness,
     * but the fusion planner decides the taken and fall-through edges
     * separately.  Give it the exact tail reads instead of the generic
     * live_at(-1) == ALL fallback.  Leave ALL everywhere else so a caller
     * that does not compute an exact boundary stays conservative. */
    for (i = 0; i < n; i++) {
        d[i].tail_reads = LF_FLAG_ALL;
        if (d[i].consumer == LF_CONS_JCC && d[i].succ1 == -1 &&
            d[i].is_control && !d[i].is_call && d[i].tail_exact)
            d[i].tail_reads = lf_tail_reads(L, &ins[i].insn, labels, nlabels);
    }
    nf = lf_flag_plan_ex(d, n, pairs, n, live_out);
    free(d);
    if (nf < 0) {
        free(pairs);
        free(live_out);
        return -1;
    }
    if (nf == 0) {
        free(pairs);
        *live_out_out = live_out;
        return 0;
    }
    role = (uint8_t *)calloc((size_t)n, 1);
    fuse = (LfFlagFuse *)calloc((size_t)n, sizeof *fuse);
    if (!role || !fuse) {
        free(role);
        free(fuse);
        free(pairs);
        free(live_out);
        return -1;
    }
    for (i = 0; i < nf; i++) {
        int p = pairs[i].producer;
        int c = pairs[i].consumer;
        pairs[i].producer_addr = (uint32_t)ins[p].insn.address;
        role[p] = 1;
        role[c] = 2;
        fuse[p] = pairs[i];
        fuse[c] = pairs[i];
    }
    free(pairs);
    *role_out = role;
    *fuse_out = fuse;
    *live_out_out = live_out;
    return nf;
}

static int u32_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Transitive x87/MMX read summary for a direct callee.
 *
 * A callee that never reads the caller's x87/MMX state does not need the
 * caller's dirty stack in CPU before the call; the caller can keep its local
 * copy.  Unknown, indirect, recursive and partially decoded targets are
 * conservative.  Any x87/MMX instruction in the body counts as a read, even a
 * pure store or fnop: a function with any x87 mnemonic has a local
 * VS_LOAD/VS_FLUSH frame, and its labels/ret could write stale local state
 * back if the caller skipped the flush.  `wait` is capstone's mnemonic for
 * 0x9B; the lifter emits it as a no-op and it does not touch the virtual
 * stack, so it is not a read here.
 */

/* One target outside the current decoded extent.  Returns 1 when the target
 * may read x87/MMX. */
typedef int (*LfX87TargetFn)(void *ctx, uint32_t target);

static int lf_x87_scan_may_read(Lifter *L, InsnCopy *ins, int n,
                                const uint32_t *labels, int nlabels,
                                LfX87TargetFn target_fn, void *ctx)
{
    uint32_t max_branch = 0;
    int i;
#if WC3_DEBUG && WC3_DEBUG_LIFT
    g_x87_dbg_may_reason = NULL;
    g_x87_dbg_stop_reason = NULL;
#endif

    for (i = 0; i < n; i++) {
        const char *m = ins[i].insn.mnemonic;
        int is_mmx = lf_is_mmx(L, &ins[i].insn);

        if (is_mmx || m[0] == 'f' || x87_is_barrier(m) ||
            LST(m, "xsave", "xsave64", "xsaveopt", "xsaveopt64",
                    "xsavec", "xsavec64", "xsaves", "xsaves64",
                    "xrstor", "xrstor64", "xrstors", "xrstors64")) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
            const char *r = is_mmx ? "mmx" :
                            (m[0] == 'f' ? "x87" :
                             (x87_is_barrier(m) ? "barrier" : "xsave"));
            X87_DBG_MAY(ins[i].insn.address, r, m);
#endif
            return 1;
        }
        /* Far returns/jumps, system returns and traps can switch to a context
         * this summary cannot see.  xbegin/xabort can enter a fallback path
         * that is not the direct successor scanned here. */
        if (!strcmp(m, "lcall") || !strcmp(m, "ljmp") ||
            !strcmp(m, "retf") || !strcmp(m, "lret") ||
            LST(m, "sysret", "sysretq", "sysexit", "sysexitq",
                    "ud0", "ud1", "ud2", "int1", "bound",
                    "xbegin", "xabort")) {
            X87_DBG_MAY(ins[i].insn.address, "transfer", m);
            return 1;
        }
        if (!strcmp(m, "call")) {
            if (NOPS(&ins[i].insn) != 1 ||
                OP(&ins[i].insn, 0)->type != X86_OP_IMM) {
                X87_DBG_MAY(ins[i].insn.address, "indirect_call", m);
                return 1;
            }
            if (target_fn(ctx, (uint32_t)OP(&ins[i].insn, 0)->imm)) {
                X87_DBG_MAY(ins[i].insn.address, "callee", m);
                return 1;
            }
            continue;
        }
        if (m[0] == 'j' || !strncmp(m, "loop", 4)) {
            uint32_t target;
            if (NOPS(&ins[i].insn) != 1 ||
                OP(&ins[i].insn, 0)->type != X86_OP_IMM) {
                X87_DBG_MAY(ins[i].insn.address, "indirect_jump", m);
                return 1;
            }
            target = (uint32_t)OP(&ins[i].insn, 0)->imm;
            if (label_has(labels, nlabels, target)) {
                if (target > max_branch) max_branch = target;
                /* A backward unconditional jmp ends the linear path.  Only a
                 * branch past it can make the following bytes reachable. */
                if (!strcmp(m, "jmp") &&
                    max_branch <= ins[i].insn.address) {
                    X87_DBG_STOP(ins[i].insn.address, "jmp");
                    break;
                }
                continue;
            }
            if (target_fn(ctx, target)) {
                X87_DBG_MAY(ins[i].insn.address, "callee", m);
                return 1;
            }
            if (!strcmp(m, "jmp") &&
                max_branch <= ins[i].insn.address) {
                X87_DBG_STOP(ins[i].insn.address, "jmp");
                break;
            }
            continue;
        }
        /* A near return ends the reachable linear path.  The extent can still
         * contain trailing int3 padding or the next function because it was
         * sized to the next catalogue entry; that code cannot run unless an
         * earlier branch targets past the return.  Treating the padding as a
         * live trap made every padded leaf look like an x87 reader.  Far
         * returns are handled as unknown transfers above. */
        if (!strcmp(m, "ret") || !strcmp(m, "retn")) {
            if (max_branch <= ins[i].insn.address) {
                X87_DBG_STOP(ins[i].insn.address, "ret");
                break;
            }
        }
    }
    return 0;
}

static int lf_x87_callee_may_read_depth(Lifter *L, uint32_t addr, int depth);

typedef struct {
    Lifter *L;
    int depth;
} LfX87Walk;

static int lf_x87_walk_target(void *ctx, uint32_t target)
{
    LfX87Walk *w = (LfX87Walk *)ctx;
    return lf_x87_callee_may_read_depth(w->L, target, w->depth + 1);
}

static int lf_x87_callee_may_read_depth(Lifter *L, uint32_t addr, int depth)
{
    int idx;
    uint8_t state;
    int may = 1;
    uint32_t size;
    InsnCopy *ins = NULL;
    int n = 0;
    uint32_t *labels = NULL;
    int nlabels = 0;
    int i;
    int decode_ok;
    int saved_block_mode;
    LfX87Walk walk;

    idx = lf_func_index(L, addr);
    if (idx < 0 || !L->x87_callee_state || !L->x87_callee_may) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on) g_x87_dbg.sum_unknown++;
#endif
        return 1;
    }
    state = L->x87_callee_state[idx];
    if (state == 2) return L->x87_callee_may[idx];
    if (state == 1 || depth > 128) return 1;
    L->x87_callee_state[idx] = 1;

    size = L->func_map[idx].size;
    if (!size) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on) g_x87_dbg.sum_size0++;
#endif
        may = 1;
        goto done;
    }
    /* The summary needs every block of the callee, not only the first block
     * before a terminator.  Emission may run in block mode, but a call enters
     * the function entry and can dispatch into a later block that reads x87. */
    saved_block_mode = L->block_mode;
    L->block_mode = 0;
    decode_ok = lf_decode_extent(L, addr, size, &ins, &n, NULL);
    L->block_mode = saved_block_mode;
    if (!decode_ok || n <= 0) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on) g_x87_dbg.sum_cut++;
#endif
        may = 1;
        goto done;
    }
    /* A cut extent has an unknown continuation. */
    if (!last_word_is_term(ins[n - 1].insn.mnemonic)) {
#if WC3_DEBUG && WC3_DEBUG_LIFT
        if (g_x87_dbg_on) g_x87_dbg.sum_cut++;
#endif
        may = 1;
        goto done;
    }

    labels = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
    if (!labels) { may = 1; goto done; }
    for (i = 0; i < n; i++) labels[i] = (uint32_t)ins[i].insn.address;
    qsort(labels, (size_t)n, sizeof(uint32_t), u32_cmp);
    nlabels = 1;
    for (i = 1; i < n; i++)
        if (labels[i] != labels[nlabels - 1]) labels[nlabels++] = labels[i];

    walk.L = L;
    walk.depth = depth;
    may = lf_x87_scan_may_read(L, ins, n, labels, nlabels,
                               lf_x87_walk_target, &walk);
#if WC3_DEBUG && WC3_DEBUG_LIFT
    if (g_x87_dbg_on) {
        g_x87_dbg.sum_known++;
        if (may && g_x87_dbg_may_reason) {
            if (!strcmp(g_x87_dbg_may_reason, "barrier")) g_x87_dbg.sum_barrier++;
            else if (!strcmp(g_x87_dbg_may_reason, "x87")) g_x87_dbg.sum_x87++;
            else if (!strcmp(g_x87_dbg_may_reason, "mmx")) g_x87_dbg.sum_mmx++;
            else if (!strcmp(g_x87_dbg_may_reason, "xsave")) g_x87_dbg.sum_xsave++;
            else if (!strcmp(g_x87_dbg_may_reason, "transfer")) g_x87_dbg.sum_transfer++;
            else if (!strcmp(g_x87_dbg_may_reason, "indirect_call")) g_x87_dbg.sum_ind_call++;
            else if (!strcmp(g_x87_dbg_may_reason, "indirect_jump")) g_x87_dbg.sum_ind_jmp++;
            else if (!strcmp(g_x87_dbg_may_reason, "callee")) g_x87_dbg.sum_callee++;
        } else if (!may && g_x87_dbg_stop_reason) {
            if (!strcmp(g_x87_dbg_stop_reason, "ret")) g_x87_dbg.sum_stop_ret++;
            else if (!strcmp(g_x87_dbg_stop_reason, "jmp")) g_x87_dbg.sum_stop_jmp++;
        }
        if (g_x87_dbg_trace && lf_x87_dbg_sel(L->func_start))
            fprintf(stderr,
                    "[x87dbg] callee %08X size=%u may=%d reason=%s at %08X %s "
                    "stop=%s at %08X\n",
                    addr, size, may,
                    g_x87_dbg_may_reason ? g_x87_dbg_may_reason : "-",
                    g_x87_dbg_may_addr, g_x87_dbg_may_mnem,
                    g_x87_dbg_stop_reason ? g_x87_dbg_stop_reason : "-",
                    g_x87_dbg_stop_addr);
    }
#endif

done:
    free(labels);
    free(ins);
    L->x87_callee_may[idx] = (uint8_t)may;
    L->x87_callee_state[idx] = 2;
    return may;
}

static int lf_x87_callee_may_read(Lifter *L, uint32_t addr)
{
    return lf_x87_callee_may_read_depth(L, addr, 0);
}

/* --- x87/MMX callee policy self-test (lift32 --self-test-x87) ------------ */

typedef struct {
    uint32_t addr;
    const char *mn;
    int nops;
    int op0_type;
    uint64_t imm;
    unsigned reg;
} LfX87TestInsn;

typedef struct {
    uint32_t seen[8];
    int nseen;
    uint32_t reads_addr;
} LfX87TestCtx;

static int lf_x87_test_target(void *ctx, uint32_t target)
{
    LfX87TestCtx *t = (LfX87TestCtx *)ctx;
    if (t->nseen < (int)(sizeof t->seen / sizeof t->seen[0]))
        t->seen[t->nseen++] = target;
    return target == t->reads_addr;
}

static void lf_x87_test_fill(InsnCopy *ic, const LfX87TestInsn *t)
{
    memset(ic, 0, sizeof *ic);
    ic->insn.address = t->addr;
    snprintf(ic->insn.mnemonic, sizeof ic->insn.mnemonic, "%s", t->mn);
    ic->insn.detail = &ic->det;
    ic->det.x86.op_count = (uint8_t)t->nops;
    if (t->nops > 0) {
        cs_x86_op *op = &ic->det.x86.operands[0];
        op->type = (x86_op_type)t->op0_type;
        if (op->type == X86_OP_IMM) op->imm = (int64_t)t->imm;
        else if (op->type == X86_OP_REG) op->reg = (x86_reg)t->reg;
        op->size = 4;
    }
}

static int lf_x87_test_scan(Lifter *L, const LfX87TestInsn *spec, int n,
                            uint32_t reads_addr, uint32_t must_see, int expect)
{
    InsnCopy ins[16];
    uint32_t labels[16];
    LfX87TestCtx ctx;
    int i, j, may;

    if (n <= 0 || n > (int)(sizeof ins / sizeof ins[0])) return 1;
    for (i = 0; i < n; i++) lf_x87_test_fill(&ins[i], &spec[i]);
    for (i = 0; i < n; i++) labels[i] = spec[i].addr;
    for (i = 1; i < n; i++) {
        uint32_t v = labels[i];
        for (j = i - 1; j >= 0 && labels[j] > v; j--) labels[j + 1] = labels[j];
        labels[j + 1] = v;
    }
    memset(&ctx, 0, sizeof ctx);
    ctx.reads_addr = reads_addr;
    may = lf_x87_scan_may_read(L, ins, n, labels, n, lf_x87_test_target, &ctx);
    if (may != expect) return 1;
    if (must_see) {
        if (ctx.nseen != 1 || ctx.seen[0] != must_see) return 1;
    } else if (ctx.nseen != 0) {
        return 1;
    }
    return 0;
}

/* FNSTSW reads TOP from c->fpu_sw.  A dirty local frame must publish the
 * physical top before that read; a clean or pending frame must not. */
static int lf_x87_test_fnstsw_sync(void)
{
    const LfX87TestInsn spec = {
        0x1000, "fnstsw", 1, X86_OP_REG, 0, X86_REG_EAX
    };
    InsnCopy ic;
    Lifter L;
    Emit e;

    memset(&L, 0, sizeof L);
    lf_x87_test_fill(&ic, &spec);
    L.x87_dirty = 1;
    L.x87_top = 3;
    lf_arena_reset();
    e = lf_fpu(&L, &ic.insn);
    if (e.n != 2) return 1;
    if (strcmp(e.v[0],
               "c->fpu_top = (x87_base + 3) & 7; x87_set_top(c);")) return 1;
    if (strcmp(e.v[1], "SET16(c->eax, (uint16_t)c->fpu_sw);")) return 1;

    L.x87_dirty = 0;
    lf_arena_reset();
    e = lf_fpu(&L, &ic.insn);
    if (e.n != 1) return 1;
    if (strcmp(e.v[0], "SET16(c->eax, (uint16_t)c->fpu_sw);")) return 1;
    return 0;
}

int lf_x87_summary_selftest(void)
{
    static const LfX87TestInsn ret[] = {
        { 0x1000, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn wait_ret[] = {
        { 0x1000, "wait", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn fwait_ret[] = {
        { 0x1000, "fwait", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn fnop_ret[] = {
        { 0x1000, "fnop", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn fld1_ret[] = {
        { 0x1000, "fld1", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn emms_ret[] = {
        { 0x1000, "emms", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn mmx_ret[] = {
        { 0x1000, "movq", 2, X86_OP_REG, 0, X86_REG_MM0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn xsave_ret[] = {
        { 0x1000, "xsave", 1, X86_OP_MEM, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn xrstor_ret[] = {
        { 0x1000, "xrstor", 1, X86_OP_MEM, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn call_no_read[] = {
        { 0x1000, "call", 1, X86_OP_IMM, 0x3000, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn call_read[] = {
        { 0x1000, "call", 1, X86_OP_IMM, 0x2000, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn call_indirect[] = {
        { 0x1000, "call", 1, X86_OP_MEM, 0, 0 },
        { 0x1002, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn jmp_no_read[] = {
        { 0x1000, "jmp", 1, X86_OP_IMM, 0x3000, 0 },
    };
    static const LfX87TestInsn jmp_read[] = {
        { 0x1000, "jmp", 1, X86_OP_IMM, 0x2000, 0 },
    };
    static const LfX87TestInsn jmp_indirect[] = {
        { 0x1000, "jmp", 1, X86_OP_MEM, 0, 0 },
    };
    static const LfX87TestInsn jcc_internal[] = {
        { 0x1000, "jne", 1, X86_OP_IMM, 0x1005, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn jcc_external[] = {
        { 0x1000, "jne", 1, X86_OP_IMM, 0x3000, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn loop_internal[] = {
        { 0x1000, "loop", 1, X86_OP_IMM, 0x1005, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn loop_external[] = {
        { 0x1000, "loop", 1, X86_OP_IMM, 0x2000, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn int1_ret[] = {
        { 0x1000, "int1", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn int3_ret[] = {
        { 0x1000, "int3", 0, 0, 0, 0 },
        { 0x1001, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn lret[] = {
        { 0x1000, "lret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn retf[] = {
        { 0x1000, "retf", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn ud2[] = {
        { 0x1000, "ud2", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn bound_ret[] = {
        { 0x1000, "bound", 2, X86_OP_REG, 0, X86_REG_EAX },
        { 0x1002, "ret", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn sysenter[] = {
        { 0x1000, "sysenter", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn rsm[] = {
        { 0x1000, "rsm", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn xbegin[] = {
        { 0x1000, "xbegin", 1, X86_OP_IMM, 0x3000, 0 },
    };
    static const LfX87TestInsn xabort[] = {
        { 0x1000, "xabort", 1, X86_OP_IMM, 0x01, 0 },
    };
    static const LfX87TestInsn mov_ret[] = {
        { 0x1000, "mov", 2, X86_OP_REG, 0, X86_REG_EAX },
        { 0x1005, "ret", 0, 0, 0, 0 },
    };
    /* Code after a near return is unreachable unless an earlier branch
     * targets past it.  Trailing int3 padding must not turn a padded leaf
     * into an x87 reader. */
    static const LfX87TestInsn ret_int3[] = {
        { 0x1000, "ret", 0, 0, 0, 0 },
        { 0x1001, "int3", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn ret_fld1[] = {
        { 0x1000, "ret", 0, 0, 0, 0 },
        { 0x1001, "fld1", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn jmp_int3[] = {
        { 0x1000, "jmp", 1, X86_OP_IMM, 0x3000, 0 },
        { 0x1005, "int3", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn jmp_fld1[] = {
        { 0x1000, "jmp", 1, X86_OP_IMM, 0x3000, 0 },
        { 0x1005, "fld1", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn jmp_back[] = {
        { 0x1000, "jmp", 1, X86_OP_IMM, 0x1000, 0 },
        { 0x1002, "int3", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn ret_branch_over[] = {
        { 0x1000, "jne", 1, X86_OP_IMM, 0x1005, 0 },
        { 0x1002, "ret", 0, 0, 0, 0 },
        { 0x1005, "fld1", 0, 0, 0, 0 },
    };
    static const LfX87TestInsn ret_branch_over_no_read[] = {
        { 0x1000, "jne", 1, X86_OP_IMM, 0x1005, 0 },
        { 0x1002, "ret", 0, 0, 0, 0 },
        { 0x1005, "mov", 2, X86_OP_REG, 0, X86_REG_EAX },
    };
    static const LfX87TestInsn call_ret_int3[] = {
        { 0x1000, "call", 1, X86_OP_IMM, 0x3000, 0 },
        { 0x1005, "ret", 0, 0, 0, 0 },
        { 0x1006, "int3", 0, 0, 0, 0 },
    };
    Lifter L;
    int rc = 0;

    memset(&L, 0, sizeof L);
    if (csg_open_x86(&L.h) != 0) return 2;

    if (lf_x87_test_scan(&L, ret, 1, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, wait_ret, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, fwait_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, fnop_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, fld1_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, emms_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, mmx_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, xsave_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, xrstor_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, call_no_read, 2, 0x2000, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, call_read, 2, 0x2000, 0x2000, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, call_indirect, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_no_read, 1, 0x2000, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_read, 1, 0x2000, 0x2000, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_indirect, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jcc_internal, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jcc_external, 2, 0x2000, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, loop_internal, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, loop_external, 2, 0x2000, 0x2000, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, int1_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, int3_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, lret, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, retf, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, ud2, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, bound_ret, 2, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, sysenter, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, rsm, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, xbegin, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, xabort, 1, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, mov_ret, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, ret_int3, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, ret_fld1, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_int3, 2, 0, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_fld1, 2, 0, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, jmp_back, 2, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, ret_branch_over, 3, 0, 0, 1)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, ret_branch_over_no_read, 3, 0, 0, 0)) rc = 1;
    if (!rc && lf_x87_test_scan(&L, call_ret_int3, 3, 0x2000, 0x3000, 0)) rc = 1;
    if (!rc && lf_x87_test_fnstsw_sync()) rc = 1;

    csg.close(&L.h);
    return rc;
}


/* liftcore.c - the compiled x86-32 -> C lifter (port of lift32_cpu.py).
 *
 * One C statement per guest instruction, emitted as text.  The Python lifter
 * remains the reference implementation; `lift.exe verify` diffs the two.
 */
#include <stdarg.h>
#include "liftcore.h"
#include "state_hooks_gen.h"

#define NOPS(insn)  ((insn)->detail ? (insn)->detail->x86.op_count : 0)
#define OPS(insn)   ((insn)->detail->x86.operands)
#define OP(insn, i) (&(insn)->detail->x86.operands[i])

/* One decoded instruction plus its capstone detail.  The array stride is
 * sizeof(InsnCopy), not sizeof(cs_insn); flag planning indexes this array. */
typedef struct {
    cs_insn insn;
    cs_detail det;
} InsnCopy;

static int in_list(const char *s, const char *const *list, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) if (!strcmp(s, list[i])) return 1;
    return 0;
}

#define LST(s, ...) in_list((s), (const char *const[]){ __VA_ARGS__ }, \
                           sizeof((const char *const[]){ __VA_ARGS__ }) / sizeof(char *))

/* The generated table is pinned to exact store VAs.  Emit the state hook after
 * the translated store, never instead of it. */
static void lf_state_hook_after(Emit *e, const cs_insn *insn)
{
    size_t i;
    for (i = 0; i < WC3_STATE_HOOK_COUNT; i++) {
        const Wc3StateHook *h = &wc3_state_hooks[i];
        if (h->store_va != (uint32_t)insn->address)
            continue;
        if (strcmp(h->guard, "0") != 0)
            lf_push(e, lf_afmt("if (!%s) wc3_game_state_hook(%uu, 0u);",
                               h->guard, h->kind));
        else
            lf_push(e, lf_afmt("wc3_game_state_hook(%uu, %s);",
                               h->kind, h->value));
        return;
    }
}

static char *strip_semi(const char *s)
{
    size_t n = strlen(s);
    while (n && s[n - 1] == ';') n--;
    return lf_afmt("%.*s", (int)n, s);
}

static int label_has(const uint32_t *labels, int n, uint64_t v)
{
    int lo = 0, hi = n - 1;
    uint32_t a = (uint32_t)v;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (labels[mid] == a) return 1;
        if (labels[mid] < a) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

#if WC3_DEBUG && WC3_DEBUG_LIFT
/* WC3_DEBUG_LIFT: x87/lift diagnostics for the compiled lifter.  Compiled only
 * in debug builds; release builds are byte-identical because the whole block
 * disappears.  Env:
 *   WC3_DEBUG_LIFT=1        enable counters and the end-of-lift summary
 *   WC3_DEBUG_LIFT_TRACE=1  print per-call decisions and callee summaries for
 *                           the caller selected by WC3_DEBUG_LIFT_ADDR
 *   WC3_DEBUG_LIFT_ADDR=HEX caller address (0 = all callers)
 */
typedef struct {
    unsigned long long funcs_x87;
    unsigned long long calls, calls_x87, calls_top0, calls_direct;
    unsigned long long calls_known, calls_unknown, calls_may, calls_no_read;
    unsigned long long flush_skipped, flush_clean_skipped, flush_emitted;
    unsigned long long flush_top, flush_may, flush_unknown;
    unsigned long long load_emitted, load_deferred, mmx_deferred;
    unsigned long long sum_known, sum_unknown, sum_size0, sum_cut;
    unsigned long long sum_barrier, sum_x87, sum_mmx, sum_xsave;
    unsigned long long sum_transfer, sum_ind_call, sum_ind_jmp, sum_callee;
    unsigned long long sum_stop_ret, sum_stop_jmp;
} LfX87Dbg;

static LfX87Dbg g_x87_dbg;
static int g_x87_dbg_on;
static int g_x87_dbg_trace;
static uint32_t g_x87_dbg_addr;
static uint32_t g_x87_dbg_may_addr;
static const char *g_x87_dbg_may_reason;
static char g_x87_dbg_may_mnem[32];
static uint32_t g_x87_dbg_stop_addr;
static const char *g_x87_dbg_stop_reason;

void lf_x87_dbg_init(void)
{
    const char *s;
    memset(&g_x87_dbg, 0, sizeof g_x87_dbg);
    g_x87_dbg_on = 0;
    g_x87_dbg_trace = 0;
    g_x87_dbg_addr = 0;
    s = getenv("WC3_DEBUG_LIFT");
    if (s && *s == '1') g_x87_dbg_on = 1;
    s = getenv("WC3_DEBUG_LIFT_TRACE");
    if (s && *s == '1') g_x87_dbg_trace = 1;
    s = getenv("WC3_DEBUG_LIFT_ADDR");
    if (s && *s) g_x87_dbg_addr = (uint32_t)strtoul(s, NULL, 16);
}

static int lf_x87_dbg_sel(uint32_t addr)
{
    return g_x87_dbg_addr == 0 || g_x87_dbg_addr == addr;
}

void lf_x87_dbg_print(void)
{
    if (!g_x87_dbg_on) return;
    fprintf(stderr,
            "[x87dbg] funcs_x87=%llu\n",
            g_x87_dbg.funcs_x87);
    fprintf(stderr,
            "[x87dbg] calls=%llu x87=%llu top0=%llu direct=%llu "
            "known=%llu unknown=%llu may=%llu no_read=%llu\n",
            g_x87_dbg.calls, g_x87_dbg.calls_x87, g_x87_dbg.calls_top0,
            g_x87_dbg.calls_direct, g_x87_dbg.calls_known,
            g_x87_dbg.calls_unknown, g_x87_dbg.calls_may,
            g_x87_dbg.calls_no_read);
    fprintf(stderr,
            "[x87dbg] flush skipped=%llu clean_skip=%llu emitted=%llu "
            "(top=%llu may_read=%llu unknown=%llu) "
            "load emitted=%llu deferred=%llu mmx_deferred=%llu\n",
            g_x87_dbg.flush_skipped, g_x87_dbg.flush_clean_skipped,
            g_x87_dbg.flush_emitted,
            g_x87_dbg.flush_top, g_x87_dbg.flush_may,
            g_x87_dbg.flush_unknown,
            g_x87_dbg.load_emitted, g_x87_dbg.load_deferred,
            g_x87_dbg.mmx_deferred);
    fprintf(stderr,
            "[x87dbg] summary known=%llu unknown=%llu size0=%llu cut=%llu "
            "may(barrier=%llu x87=%llu mmx=%llu xsave=%llu transfer=%llu "
            "ind_call=%llu ind_jmp=%llu callee=%llu) "
            "stop(ret=%llu jmp=%llu)\n",
            g_x87_dbg.sum_known, g_x87_dbg.sum_unknown,
            g_x87_dbg.sum_size0, g_x87_dbg.sum_cut,
            g_x87_dbg.sum_barrier, g_x87_dbg.sum_x87, g_x87_dbg.sum_mmx,
            g_x87_dbg.sum_xsave, g_x87_dbg.sum_transfer,
            g_x87_dbg.sum_ind_call, g_x87_dbg.sum_ind_jmp,
            g_x87_dbg.sum_callee, g_x87_dbg.sum_stop_ret,
            g_x87_dbg.sum_stop_jmp);
}

#define X87_DBG_MAY(addr, reason, mnem) \
    do { g_x87_dbg_may_addr = (uint32_t)(addr); \
         g_x87_dbg_may_reason = (reason); \
         snprintf(g_x87_dbg_may_mnem, sizeof g_x87_dbg_may_mnem, "%s", (mnem)); \
    } while (0)
#define X87_DBG_STOP(addr, reason) \
    do { g_x87_dbg_stop_addr = (uint32_t)(addr); \
         g_x87_dbg_stop_reason = (reason); } while (0)
#else
#define X87_DBG_MAY(addr, reason, mnem) ((void)0)
#define X87_DBG_STOP(addr, reason) ((void)0)
#endif

/* Global call/ret flag summaries are defined after flag_use. */

/* A.27: only the eight 32-bit GPRs are safe as an identity `lea` base.
 * 16-bit bases are windows into the low half of a 32-bit field and would
 * truncate the result, so they must not be elided. */
static int reg_is_r32(unsigned r)
{
    return r == X86_REG_EAX || r == X86_REG_EBX ||
           r == X86_REG_ECX || r == X86_REG_EDX ||
           r == X86_REG_ESI || r == X86_REG_EDI ||
           r == X86_REG_ESP || r == X86_REG_EBP;
}

static int mov_is_identity(const cs_insn *insn)
{
    const cs_x86_op *d = OP(insn, 0), *s = OP(insn, 1);
    return d->type == X86_OP_REG && s->type == X86_OP_REG &&
           d->reg == s->reg && d->size == s->size;
}

static int lea_is_identity(const cs_insn *insn)
{
    const cs_x86_op *d = OP(insn, 0), *m = OP(insn, 1);
    return d->type == X86_OP_REG && m->type == X86_OP_MEM &&
           reg_is_r32((unsigned)d->reg) &&
           m->mem.base == d->reg && m->mem.index == 0 &&
           m->mem.disp == 0;
}

/* A.28: pick the value-only helper when no flag is observable. */
static const char *shift_fn(const char *m, int keep)
{
    if (!strcmp(m, "shr")) return keep ? "op_shr" : "op_shr_nf";
    if (!strcmp(m, "sar")) return keep ? "op_sar" : "op_sar_nf";
    if (!strcmp(m, "ror")) return keep ? "op_ror" : "op_ror_nf";
    if (!strcmp(m, "rol")) return keep ? "op_rol" : "op_rol_nf";
    return keep ? "op_shl" : "op_shl_nf";   /* shl/sal */
}

static char *target_expr(Lifter *L, cs_insn *insn, cs_x86_op *op)
{
    if (op->type == X86_OP_IMM) return lf_afmt("0x%08Xu", (uint32_t)op->imm);
    if (op->type == X86_OP_REG) return lf_src(L, insn, op);
    if (op->type == X86_OP_MEM) return lf_rd(L, insn, op);
    return lf_afmt("0u");
}

/* Stack effect of the x87 instructions the fast path models.  A reset means
 * lf_fpu emitted a load after an observation point, so the next block starts
 * with virtual top 0.  fdecstp/fincstp move the top without moving values. */
static int x87_is_reset(const char *m)
{
    return LST(m, "fldenv", "fnstenv", "fsave", "fnsave", "frstor",
                  "fprem", "fprem1", "frndint", "fscale", "fxtract",
                  "fptan", "fpatan", "fyl2x", "fyl2xp1", "fsincos",
                  "fninit", "finit");
}
static int x87_is_push(const char *m)
{
    return LST(m, "fld", "fild", "fbld", "fldz", "fld1", "fldpi",
                  "fldl2e", "fldl2t", "fldlg2", "fldln2");
}
static int x87_pop_count(const char *m)
{
    if (LST(m, "fstp", "fistp", "fisttp", "fbstp",
               "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp",
               "fcomp", "fucomp", "ficomp",
               "fcomip", "fucomip", "fcompi", "fucompi"))
        return 1;
    if (LST(m, "fcompp", "fucompp"))
        return 2;
    return 0;
}
static int x87_top_after_value(const char *m, int top)
{
    int n;
    if (!strcmp(m, "fdecstp")) return (top - 1) & 7;
    if (!strcmp(m, "fincstp")) return (top + 1) & 7;
    if (x87_is_reset(m)) return 0;
    if (x87_is_push(m)) top = (top - 1) & 7;
    n = x87_pop_count(m);
    while (n--) top = (top + 1) & 7;
    return top;
}
static void x87_top_after(Lifter *L, const char *m)
{
    L->x87_top = x87_top_after_value(m, L->x87_top);
}
/* Control/status transfers read or write c->fpu_cw/c->fpu_sw only.  They do
 * not touch the virtual st[] stack, so they must not force a VS_LOAD or a
 * VS_FLUSH.  fninit/finit are deliberately not in this list: lf_fpu() resets
 * CPU state and then reloads the local frame for them. */
static int x87_is_control_only(const char *m)
{
    return LST(m, "fnstcw", "fnstsw", "fldcw", "fnclex", "fclex");
}
static int x87_is_local_stack_op(const char *m)
{
    if (m[0] != 'f') return 0;
    if (LST(m, "fwait", "fnop", "wait")) return 0;
    if (x87_is_control_only(m)) return 0;
    return 1;
}
/* Instructions that leave the virtual st[] values/tags unchanged even though
 * they touch x87.  lf_fpu() handles finit/fninit by resetting CPU and loading
 * the local frame; fxam flushes before reading CPU.  None of them should make
 * a later transfer flush the frame again. */
static int x87_modifies_local_stack(const char *m)
{
    if (!x87_is_local_stack_op(m)) return 0;
    if (LST(m, "finit", "fninit", "fxam")) return 0;
    return 1;
}
static int x87_is_barrier(const char *m)
{
    return LST(m, "fnclex", "finit", "fninit",
               "fldenv", "fnstenv", "fstenv", "fnsave", "fsave",
               "frstor", "fxsave", "fxrstor", "fprem", "fprem1",
               "frndint", "fscale", "fxtract", "fldcw", "fnstcw",
               "fxam", "fptan", "fpatan", "fyl2x", "fyl2xp1",
               "fsincos", "int", "int1", "int3", "into", "syscall",
               "sysenter", "hlt", "iret", "iretd", "xbegin", "xabort",
               "rsm");
}

static void flag_tmp_name(uint32_t addr, const char *kind, char *buf, size_t cap)
{
    snprintf(buf, cap, "_f%s_%08X", kind, addr);
}

static const char *flag_mask_suffix(int sz)
{
    if (sz == 1) return " & 0xFFu";
    if (sz == 2) return " & 0xFFFFu";
    return "";
}

static const char *flag_helper_name(LfFlagKind kind, int nopf)
{
    switch (kind) {
    case LF_FLAG_CMP:
    case LF_FLAG_SUB:
    case LF_FLAG_NEG: return nopf ? "flags_sub_nopf" : "flags_sub";
    case LF_FLAG_TEST:
    case LF_FLAG_AND:
    case LF_FLAG_OR:
    case LF_FLAG_XOR: return nopf ? "flags_logicz_nopf" : "flags_logicz";
    case LF_FLAG_ADD: return nopf ? "flags_add_nopf" : "flags_add";
    case LF_FLAG_INC: return nopf ? "flags_incs_nopf" : "flags_incs";
    case LF_FLAG_DEC: return nopf ? "flags_decs_nopf" : "flags_decs";
    case LF_FLAG_ADC: return nopf ? "flags_adc_nopf" : "flags_adc";
    case LF_FLAG_SBB: return nopf ? "flags_sbb_nopf" : "flags_sbb";
    default: return NULL;
    }
}

/* Flags a producer actually defines.  AF is intentionally absent for
 * TEST/AND/OR/XOR and CF is absent for INC/DEC: their original helpers leave
 * those fields unchanged.  The exact-mask helpers below preserve the same
 * contract. */
static uint8_t flag_kind_writes(LfFlagKind kind)
{
    switch (kind) {
    case LF_FLAG_TEST:
    case LF_FLAG_AND:
    case LF_FLAG_OR:
    case LF_FLAG_XOR:
        return LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF | LF_FLAG_PF;
    case LF_FLAG_INC:
    case LF_FLAG_DEC:
        return LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_OF | LF_FLAG_AF | LF_FLAG_PF;
    case LF_FLAG_CMP:
    case LF_FLAG_SUB:
    case LF_FLAG_NEG:
    case LF_FLAG_ADD:
    case LF_FLAG_ADC:
    case LF_FLAG_SBB:
    case LF_FLAG_FP_CMP:
        return LF_FLAG_ALL;
    default:
        return 0;
    }
}

/* AF is not architecturally readable except through LAHF and the EFlags pack
 * in PUSHFD/PUSHF.  The liveness treats every call and tail boundary as
 * "every flag may be read", so leaving AF in those masks materialises an
 * AF-only field that no lifted function can observe.  A function that never
 * packs EFlags therefore masks AF out of every helper it emits; the nine
 * corpus functions that do pack keep the full helper.  This is the same rule
 * the af_prune text pass applies, moved into the emitter. */
static uint8_t flag_mask_visible(Lifter *L, uint8_t mask)
{
    if (!L->af_visible) mask &= (uint8_t)~LF_FLAG_AF;
    return mask;
}

static const char *flag_mask_helper_name(LfFlagKind kind)
{
    switch (kind) {
    case LF_FLAG_CMP:
    case LF_FLAG_SUB:
    case LF_FLAG_NEG: return "flags_sub_mask";
    case LF_FLAG_TEST:
    case LF_FLAG_AND:
    case LF_FLAG_OR:
    case LF_FLAG_XOR: return "flags_logicz_mask";
    case LF_FLAG_ADD: return "flags_add_mask";
    case LF_FLAG_INC: return "flags_incs_mask";
    case LF_FLAG_DEC: return "flags_decs_mask";
    case LF_FLAG_ADC: return "flags_adc_mask";
    case LF_FLAG_SBB: return "flags_sbb_mask";
    default: return NULL;
    }
}

/* Full masks keep the original helper, so the common case is unchanged.
 * Every partial mask uses the exact-mask helper; a zero mask means the caller
 * must omit the helper (or use pure arithmetic) instead. */
static const char *flag_helper_for_mask(LfFlagKind kind, uint8_t mask)
{
    uint8_t writes = flag_kind_writes(kind);
    mask &= writes;
    if (mask == 0) return NULL;
    if (mask == writes) return flag_helper_name(kind, 0);
    return flag_mask_helper_name(kind);
}

/* Argument text for an exact-mask helper.  The full mask uses the original
 * helper and therefore has no extra argument. */
static char *flag_mask_arg(LfFlagKind kind, uint8_t mask)
{
    uint8_t writes = flag_kind_writes(kind);
    mask &= writes;
    if (mask == 0 || mask == writes) return "";
    return lf_afmt(", 0x%02Xu", mask);
}

static char *flag_mat_call(int kind, int sz, uint32_t addr, uint8_t mask)
{
    char fa[32], fb[32];
    LfFlagKind k = (LfFlagKind)kind;
    uint8_t writes = flag_kind_writes(k);
    const char *fn;
    int exact;
    flag_tmp_name(addr, "a", fa, sizeof fa);
    flag_tmp_name(addr, "b", fb, sizeof fb);
    mask &= writes;
    if (mask == 0) return "";
    fn = flag_helper_for_mask(k, mask);
    if (!fn) return "";
    exact = mask != writes;
    switch (kind) {
    case LF_FLAG_CMP:
    case LF_FLAG_SUB:
    case LF_FLAG_NEG:
        return kind == LF_FLAG_NEG
            ? lf_afmt(exact ? "%s(c, 0, %s, %d, 0x%02Xu);"
                            : "%s(c, 0, %s, %d);", fn, fb, sz, mask)
            : lf_afmt(exact ? "%s(c, %s, %s, %d, 0x%02Xu);"
                            : "%s(c, %s, %s, %d);", fn, fa, fb, sz, mask);
    case LF_FLAG_TEST:
    case LF_FLAG_AND:
    case LF_FLAG_OR:
    case LF_FLAG_XOR: {
        const char *op = kind == LF_FLAG_TEST || kind == LF_FLAG_AND ? "&" :
                         kind == LF_FLAG_OR ? "|" : "^";
        return lf_afmt(exact ? "%s(c, %s %s %s, %d, 0x%02Xu);"
                             : "%s(c, %s %s %s, %d);", fn, fa, op, fb, sz, mask);
    }
    case LF_FLAG_ADD:
    case LF_FLAG_ADC:
    case LF_FLAG_SBB:
        return lf_afmt(exact ? "%s(c, %s, %s, %d, 0x%02Xu);"
                             : "%s(c, %s, %s, %d);", fn, fa, fb, sz, mask);
    case LF_FLAG_INC:
    case LF_FLAG_DEC:
        return lf_afmt(exact ? "%s(c, %s, %d, 0x%02Xu);"
                             : "%s(c, %s, %d);", fn, fa, sz, mask);
    default:
        return "";
    }
}

/* A.29: lf_flag_cond() has exact constant spellings for TEST/AND/OR/XOR
 * consumers.  The CF and OF of those producers are architecturally zero, so
 * "jb/jc" is the literal 0u and "jae/jnc" is !(0u).  Fold only those exact
 * strings; compound conditions are left to the normal path because an
 * unreachable arm can still carry a different predecessor at a join. */
static int lf_cond_const(const char *cond, int *value)
{
    if (!cond || !value) return 0;
    if (!strcmp(cond, "0u")) {
        *value = 0;
        return 1;
    }
    if (!strcmp(cond, "!(0u)")) {
        *value = 1;
        return 1;
    }
    if (!strcmp(cond, "1u")) {
        *value = 1;
        return 1;
    }
    if (!strcmp(cond, "!(1u)")) {
        *value = 0;
        return 1;
    }
    return 0;
}

/* A constant condition can make the flag materialisation of one edge
 * unreachable.  lf_fused_start() still declared the temporaries referenced by
 * that edge, so keep them syntactically used without executing the helper.
 * The emitted expressions have no side effects: they only prevent
 * -Werror=unused-variable. */
static void lf_fused_void_mat_temps(Emit *e, const char *mat,
                                    const char *fa, const char *fb,
                                    const char *fr, const char *ffull,
                                    const char *fcin)
{
    if (!mat) return;
    if (strstr(mat, fa)) lf_push(e, lf_afmt("(void)%s;", fa));
    if (strstr(mat, fb)) lf_push(e, lf_afmt("(void)%s;", fb));
    if (strstr(mat, fr)) lf_push(e, lf_afmt("(void)%s;", fr));
    if (strstr(mat, ffull)) lf_push(e, lf_afmt("(void)%s;", ffull));
    if (strstr(mat, fcin)) lf_push(e, lf_afmt("(void)%s;", fcin));
}

int lf_cond_fold_selftest(void)
{
    static const struct {
        const char *text;
        int found;
        int value;
    } cases[] = {
        { "0u",     1, 0 },
        { "!(0u)",  1, 1 },
        { "1u",     1, 1 },
        { "!(1u)",  1, 0 },
        { "(0u)",   0, 0 },
        { "",       0, 0 },
        { NULL,     0, 0 },
    };
    size_t i;
    Emit e;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int value = -1;
        int found = lf_cond_const(cases[i].text, &value);
        if (found != cases[i].found) return 1;
        if (found && value != cases[i].value) return 1;
    }

    lf_arena_reset();
    e = lf_emit();
    lf_fused_void_mat_temps(&e, "flags_logicz(c, _fa & _fb, 4);",
                            "_fa", "_fb", "_fr", "_ffull", "_fcin");
    if (e.n != 2) return 1;
    if (strcmp(e.v[0], "(void)_fa;") != 0) return 1;
    if (strcmp(e.v[1], "(void)_fb;") != 0) return 1;

    e = lf_emit();
    lf_fused_void_mat_temps(&e, NULL,
                            "_fa", "_fb", "_fr", "_ffull", "_fcin");
    if (e.n != 0) return 1;

    return 0;
}

/* Open the fused region at the producer.  The closing brace is emitted at the
 * consumer, so instructions between the two (moves, pushes, x87 bookkeeping)
 * stay inside the same C block.  The flag helper is deliberately not called
 * here: it is either dropped or emitted on one edge by lf_fused_end(). */
static Emit lf_fused_start(Lifter *L, cs_insn *p, const LfFlagFuse *f)
{
    Emit e = lf_emit();
    char fa[32], fb[32], fr[32], ffull[32], fcin[32];
    const char *a = "0u", *b = NULL, *fr_expr = NULL;
    const char *mask = flag_mask_suffix(f->size);
    char *decl, *dw = NULL;

    flag_tmp_name(f->producer_addr, "a", fa, sizeof fa);
    flag_tmp_name(f->producer_addr, "b", fb, sizeof fb);
    flag_tmp_name(f->producer_addr, "r", fr, sizeof fr);
    flag_tmp_name(f->producer_addr, "full", ffull, sizeof ffull);
    flag_tmp_name(f->producer_addr, "cin", fcin, sizeof fcin);

    /* A.8: evaluate both FP operands once at the compare, then select or
     * materialize the flags at the consumer. */
    if (f->kind == LF_FLAG_FP_CMP) {
        int wide = !strcmp(p->mnemonic, "ucomisd") || !strcmp(p->mnemonic, "comisd");
        const char *ctype = wide ? "double" : "float";
        char *a = wide ? lf_sd(L, p, OP(p, 0)) : lf_ss(L, p, OP(p, 0));
        char *b = wide ? lf_sd(L, p, OP(p, 1)) : lf_ss(L, p, OP(p, 1));
        lf_push(&e, lf_afmt("{ %s %s = %s; %s %s = %s;",
                            ctype, fa, a, ctype, fb, b));
        return e;
    }

    switch (f->kind) {
    case LF_FLAG_CMP:
    case LF_FLAG_TEST:
    case LF_FLAG_ADD:
    case LF_FLAG_SUB:
    case LF_FLAG_AND:
    case LF_FLAG_OR:
    case LF_FLAG_XOR:
    case LF_FLAG_ADC:
    case LF_FLAG_SBB:
        if (NOPS(p) < 2) return e;
        a = lf_read_dst(L, p, OP(p, 0));
        b = lf_src(L, p, OP(p, 1));
        break;
    case LF_FLAG_INC:
    case LF_FLAG_DEC:
        if (NOPS(p) < 1) return e;
        a = lf_read_dst(L, p, OP(p, 0));
        break;
    case LF_FLAG_NEG:
        if (NOPS(p) < 1) return e;
        b = lf_read_dst(L, p, OP(p, 0));
        break;
    default:
        return e;
    }

    switch (f->kind) {
    case LF_FLAG_CMP:
    case LF_FLAG_SUB: fr_expr = lf_afmt("%s - %s", fa, fb); break;
    case LF_FLAG_TEST:
    case LF_FLAG_AND: fr_expr = lf_afmt("%s & %s", fa, fb); break;
    case LF_FLAG_OR:  fr_expr = lf_afmt("%s | %s", fa, fb); break;
    case LF_FLAG_XOR: fr_expr = lf_afmt("%s ^ %s", fa, fb); break;
    case LF_FLAG_ADD: fr_expr = lf_afmt("%s + %s", fa, fb); break;
    case LF_FLAG_ADC: fr_expr = lf_afmt("%s + %s + %s", fa, fb, fcin); break;
    case LF_FLAG_SBB: fr_expr = lf_afmt("%s - %s - %s", fa, fb, fcin); break;
    case LF_FLAG_INC: fr_expr = lf_afmt("%s + 1u", fa); break;
    case LF_FLAG_DEC: fr_expr = lf_afmt("%s - 1u", fa); break;
    case LF_FLAG_NEG: fr_expr = lf_afmt("0u - %s", fb); break;
    default: return e;
    }

    /* Decide which temporaries the emitted block actually references.  A
     * cmp/test result is not architecturally visible, and its direct
     * condition may be constant (for example CF-only after test).  Emitting
     * unused temporaries would fail -Werror=unused-variable; dropping them
     * is safe only when the operand expression has no side effects. */
    {
        int need_a = 0, need_b = 0, need_r = 0, need_full = 0, need_cin = 0;
        int has_dest = (f->kind != LF_FLAG_CMP && f->kind != LF_FLAG_TEST);
        int known_consumer = 0;

        if (has_dest) {
            need_r = 1;
            switch (f->kind) {
            case LF_FLAG_CMP:
            case LF_FLAG_TEST:
            case LF_FLAG_ADD:
            case LF_FLAG_SUB:
            case LF_FLAG_AND:
            case LF_FLAG_OR:
            case LF_FLAG_XOR:
                need_a = need_b = 1;
                break;
            case LF_FLAG_ADC:
            case LF_FLAG_SBB:
                /* The result expression uses a/b/cin; the 64-bit full sum is
                 * only for carry/overflow materialisation, which is added
                 * below when the consumer or a helper actually needs it. */
                need_a = need_b = 1;
                break;
            case LF_FLAG_INC:
            case LF_FLAG_DEC:
                need_a = 1;
                break;
            case LF_FLAG_NEG:
                need_b = 1;
                break;
            default:
                break;
            }
        }

        /* Memory operands must still be evaluated: a guest read can fault. */
        if (a && (strstr(a, "rd8(") || strstr(a, "rd16(") ||
                  strstr(a, "rd32(") || strstr(a, "rd64(")))
            need_a = 1;
        if (b && (strstr(b, "rd8(") || strstr(b, "rd16(") ||
                  strstr(b, "rd32(") || strstr(b, "rd64(")))
            need_b = 1;

        /* The direct condition text is produced again by lf_fused_end(); ask
         * the same builder now so operand use matches exactly. */
        {
            const InsnCopy *ic = (const InsnCopy *)L->flag_ins;
            cs_insn *cons = (cs_insn *)&ic[f->consumer].insn;
            const char *cm = cons->mnemonic;
            const char *cc = NULL;
            char cond[4096];
            if (cm[0] == 'j' && strcmp(cm, "jmp"))
                cc = cm + 1;
            else if (!strncmp(cm, "set", 3))
                cc = cm + 3;
            else if (!strncmp(cm, "cmov", 4))
                cc = cm + 4;
            if (cc && lf_flag_cond(cond, sizeof cond, cc,
                                   (LfFlagKind)f->kind, f->size,
                                   fa, fb, fr, ffull, fcin) == 0) {
                known_consumer = 1;
                if (strstr(cond, fa)) need_a = 1;
                if (strstr(cond, fb)) need_b = 1;
                if (strstr(cond, fr)) need_r = 1;
                if (strstr(cond, ffull)) need_full = 1;
                if (strstr(cond, fcin)) need_cin = 1;
            } else if (!cc) {
                /* LAHF or something without a direct condition. */
                known_consumer = 1;
            }
        }

        /* Materialisation on one edge runs the original helper. */
        if (f->mat_taken || f->mat_fall) {
            char *mat = NULL;
            if (f->kind != LF_FLAG_FP_CMP) {
                uint8_t mm = 0;
                if (f->mat_taken) mm |= f->mat_taken_mask;
                if (f->mat_fall) mm |= f->mat_fall_mask;
                mm = flag_mask_visible(L, mm);
                mat = flag_mat_call((LfFlagKind)f->kind, f->size,
                                    f->producer_addr, mm);
            }
            if (mat) {
                if (strstr(mat, fa)) need_a = 1;
                if (strstr(mat, fb)) need_b = 1;
                if (strstr(mat, fr)) need_r = 1;
                if (strstr(mat, ffull)) need_full = 1;
                if (strstr(mat, fcin)) need_cin = 1;
                /* lf_afmt() hands out arena memory; lf_arena_reset() owns it. */
            } else {
                need_a = need_b = need_r = 1;
            }
        }

        if (!known_consumer) {
            need_a = need_b = need_r = 1;
            if (f->kind == LF_FLAG_ADC || f->kind == LF_FLAG_SBB)
                need_full = need_cin = 1;
        }

        /* The result expression itself may reference the operand temps. */
        if (need_r) {
            switch (f->kind) {
            case LF_FLAG_CMP:
            case LF_FLAG_TEST:
            case LF_FLAG_ADD:
            case LF_FLAG_SUB:
            case LF_FLAG_AND:
            case LF_FLAG_OR:
            case LF_FLAG_XOR:
                need_a = need_b = 1;
                break;
            case LF_FLAG_ADC:
            case LF_FLAG_SBB:
                /* _fr is written from a/b/cin; it does not read _ffull. */
                need_a = need_b = need_cin = 1;
                break;
            case LF_FLAG_INC:
            case LF_FLAG_DEC:
                need_a = 1;
                break;
            case LF_FLAG_NEG:
                need_b = 1;
                break;
            default:
                break;
            }
        }

        /* _ffull is defined in terms of _fcin; a consumer that needs the
         * carry/overflow expression must keep that input alive. */
        if (need_full)
            need_cin = 1;

        decl = NULL;
        if (need_a)
            decl = lf_afmt("uint32_t %s = (uint32_t)(%s)%s;", fa, a, mask);
        if (need_b && f->kind != LF_FLAG_INC && f->kind != LF_FLAG_DEC)
            decl = lf_afmt("%s uint32_t %s = (uint32_t)(%s)%s;",
                           decl ? decl : "", fb, b, mask);
        if ((f->kind == LF_FLAG_ADC || f->kind == LF_FLAG_SBB) && need_cin)
            decl = lf_afmt("%s uint32_t %s = c->cf & 1u;",
                           decl ? decl : "", fcin);
        if ((f->kind == LF_FLAG_ADC || f->kind == LF_FLAG_SBB) && need_full) {
            const char *op = f->kind == LF_FLAG_ADC ? "+" : "-";
            decl = lf_afmt("%s uint64_t %s = (uint64_t)%s %s %s %s %s;",
                           decl ? decl : "", ffull, fa, op, fb, op, fcin);
        }
        if (need_r)
            decl = lf_afmt("%s uint32_t %s = (%s)%s;",
                           decl ? decl : "", fr, fr_expr, mask);
    }

    if (f->kind != LF_FLAG_CMP && f->kind != LF_FLAG_TEST)
        dw = lf_dst_write(L, p, OP(p, 0), fr);

    lf_push(&e, lf_afmt("{ %s %s", decl ? decl : "", dw ? dw : ""));
    return e;
}

/* A.8: direct condition for UCOMISS/COMISS/UCOMISD/COMISD.  The unordered
 * case maps to CF=ZF=PF=1 exactly as sse_compare() stores it. */
static int lf_fp_cond(char *buf, size_t cap, const char *cc,
                      const char *fa, const char *fb)
{
    const char *expr;
    if (!strcmp(cc, "a") || !strcmp(cc, "nbe")) expr = "(%s > %s)";
    else if (!strcmp(cc, "ae") || !strcmp(cc, "nb") || !strcmp(cc, "nc"))
        expr = "(%s >= %s)";
    else if (!strcmp(cc, "b") || !strcmp(cc, "nae") || !strcmp(cc, "c"))
        expr = "(!(%s >= %s))";
    else if (!strcmp(cc, "be") || !strcmp(cc, "na")) expr = "(!(%s > %s))";
    else if (!strcmp(cc, "e") || !strcmp(cc, "z"))
        expr = "(!(%s < %s) && !(%s > %s))";
    else if (!strcmp(cc, "ne") || !strcmp(cc, "nz"))
        expr = "((%s < %s) || (%s > %s))";
    else if (!strcmp(cc, "p") || !strcmp(cc, "pe"))
        expr = "((%s != %s) || (%s != %s))";
    else if (!strcmp(cc, "np") || !strcmp(cc, "po"))
        expr = "((%s == %s) && (%s == %s))";
    else if (!strcmp(cc, "s")) expr = "0";
    else if (!strcmp(cc, "ns")) expr = "1";
    else if (!strcmp(cc, "o")) expr = "0";
    else if (!strcmp(cc, "no")) expr = "1";
    else return -1;
    if (!strcmp(cc, "e") || !strcmp(cc, "z") ||
        !strcmp(cc, "ne") || !strcmp(cc, "nz") ||
        !strcmp(cc, "p") || !strcmp(cc, "pe") ||
        !strcmp(cc, "np") || !strcmp(cc, "po"))
        snprintf(buf, cap, expr, fa, fb, fa, fb);
    else if (!strcmp(cc, "s") || !strcmp(cc, "ns") ||
             !strcmp(cc, "o") || !strcmp(cc, "no"))
        snprintf(buf, cap, "%s", expr);
    else
        snprintf(buf, cap, expr, fa, fb);
    return 0;
}

/* Close the fused region at the consumer.  jcc may run the original flag
 * helper on exactly one edge: the other edge has no live flag read before a
 * later flag write, so its state is unobservable. */
static Emit lf_fused_end(Lifter *L, const LfFlagFuse *f,
                         const uint32_t *labels, int nlabels)
{
    Emit e = lf_emit();
    const InsnCopy *ic = (const InsnCopy *)L->flag_ins;
    cs_insn *c = (cs_insn *)&ic[f->consumer].insn;
    const char *m = c->mnemonic;
    const char *cc;
    char fa[32], fb[32], fr[32], ffull[32], fcin[32], cond[4096];
    char *mat = NULL;
    int cond_value = 0, fold_const = 0;
    uint8_t mat_mask = 0;

    flag_tmp_name(f->producer_addr, "a", fa, sizeof fa);
    flag_tmp_name(f->producer_addr, "b", fb, sizeof fb);
    flag_tmp_name(f->producer_addr, "r", fr, sizeof fr);
    flag_tmp_name(f->producer_addr, "full", ffull, sizeof ffull);
    flag_tmp_name(f->producer_addr, "cin", fcin, sizeof fcin);

    if (!strcmp(m, "lahf")) {
        if (f->kind == LF_FLAG_FP_CMP) {
            /* AH = SF<<7 | ZF<<6 | AF<<4 | PF<<2 | 1<<1 | CF.  SSE compare
             * clears SF/AF; unordered sets ZF/PF/CF together. */
            lf_push(&e, lf_afmt("sse_compare_lahf(c, %s, %s);", fa, fb));
            lf_push(&e, "}");
            return e;
        }
        return e;
    }

    if (m[0] == 'j' && strcmp(m, "jmp"))
        cc = m + 1;
    else if (!strncmp(m, "set", 3))
        cc = m + 3;
    else if (!strncmp(m, "cmov", 4))
        cc = m + 4;
    else
        return e;

    if (f->kind == LF_FLAG_FP_CMP) {
        if (lf_fp_cond(cond, sizeof cond, cc, fa, fb) != 0) {
            lf_push(&e, lf_todo((uint32_t)c->address, "fused fp condition"));
            lf_push(&e, "}");
            return e;
        }
    } else if (lf_flag_cond(cond, sizeof cond, cc, (LfFlagKind)f->kind, f->size,
                            fa, fb, fr, ffull, fcin) != 0) {
        lf_push(&e, lf_todo((uint32_t)c->address, "fused condition"));
        lf_push(&e, "}");
        return e;
    } else {
        fold_const = lf_cond_const(cond, &cond_value);
    }

    if (f->mat_taken) mat_mask |= f->mat_taken_mask;
    if (f->mat_fall) mat_mask |= f->mat_fall_mask;
    mat_mask &= flag_mask_visible(L, flag_kind_writes((LfFlagKind)f->kind));

    if (f->kind == LF_FLAG_FP_CMP) {
        if (f->mat_taken || f->mat_fall)
            mat = lf_afmt("sse_compare(c, %s, %s);", fa, fb);
    } else if (f->mat_taken || f->mat_fall) {
        mat = mat_mask
            ? flag_mat_call(f->kind, f->size, f->producer_addr, mat_mask)
            : "";
    }

    if (!strncmp(m, "cmov", 4)) {
        if (!fold_const) {
            char *src = lf_src(L, c, OP(c, 1));
            char *dw = lf_dst_write(L, c, OP(c, 0), src);
            lf_push(&e, lf_afmt("if (%s) { %s }", cond, dw));
        } else if (cond_value) {
            char *src = lf_src(L, c, OP(c, 1));
            char *dw = lf_dst_write(L, c, OP(c, 0), src);
            lf_push(&e, dw);
        }
    } else if (!strncmp(m, "set", 3)) {
        char *dw;
        if (fold_const)
            dw = lf_dst_write(L, c, OP(c, 0), cond_value ? "1u" : "0u");
        else
            dw = lf_dst_write(L, c, OP(c, 0),
                              lf_afmt("((%s) ? 1u : 0u)", cond));
        lf_push(&e, dw);
    } else {
        uint32_t target = (uint32_t)OP(c, 0)->imm;
        int internal = label_has(labels, nlabels, target);
        if (fold_const) {
            if (cond_value) {
                if (f->mat_taken)
                    lf_push(&e, mat);
                else if (f->mat_fall)
                    lf_fused_void_mat_temps(&e, mat, fa, fb, fr, ffull, fcin);
                if (internal)
                    lf_push(&e, lf_afmt("goto L_%08X;", target));
                else
                    lf_push(&e, lf_afmt("dispatch_jmp(c, 0x%08Xu); return;",
                                        target));
            } else {
                if (f->mat_fall)
                    lf_push(&e, mat);
                else if (f->mat_taken)
                    lf_fused_void_mat_temps(&e, mat, fa, fb, fr, ffull, fcin);
            }
        } else if (internal) {
            if (f->mat_taken)
                lf_push(&e, lf_afmt("if (%s) { %s goto L_%08X; }",
                                    cond, mat, target));
            else
                lf_push(&e, lf_afmt("if (%s) goto L_%08X;", cond, target));
        } else {
            if (f->mat_taken)
                lf_push(&e, lf_afmt("if (%s) { %s dispatch_jmp(c, 0x%08Xu); return; }",
                                    cond, mat, target));
            else
                lf_push(&e, lf_afmt("if (%s) { dispatch_jmp(c, 0x%08Xu); return; }",
                                    cond, target));
        }
        if (!fold_const && f->mat_fall)
            lf_push(&e, mat);
    }
    lf_push(&e, "}");
    return e;
}

/* ------------------------------------------------------------- translate */
static int flag_dead(Lifter *L, const cs_insn *in, int *kind, int *sz);

/* True when at least one flag in mask is observable after this instruction.
 * The conservative answer outside the flagless path keeps the original
 * helpers in place. */
static int flag_live_any(Lifter *L, uint8_t mask)
{
    if (!L->flagless || !L->flag_live_out || L->flag_current_index < 0)
        return 1;
    return (L->flag_live_out[L->flag_current_index] & mask) != 0;
}

/* Exact flags this producer must materialise at this site.  Outside the
 * flagless path the answer is the full producer mask, so the original helper
 * is kept. */
static uint8_t flag_live_written(Lifter *L, LfFlagKind kind)
{
    uint8_t writes = flag_mask_visible(L, flag_kind_writes(kind));
    if (!L->flagless || !L->flag_live_out || L->flag_current_index < 0)
        return writes;
    return (uint8_t)(L->flag_live_out[L->flag_current_index] & writes);
}

int lf_af_mask_selftest(void)
{
    Lifter L;
    uint8_t live;

    memset(&L, 0, sizeof L);
    /* Outside the flagless path the mask is the producer's write set.  A
     * function without a pack must not materialise AF. */
    if (flag_live_written(&L, LF_FLAG_ADD) != 0x2Fu) return 1;
    if (flag_live_written(&L, LF_FLAG_SUB) != 0x2Fu) return 2;
    if (flag_live_written(&L, LF_FLAG_INC) != 0x2Eu) return 3;
    if (flag_live_written(&L, LF_FLAG_DEC) != 0x2Eu) return 4;
    /* Logic producers never write AF, so the mask is unchanged. */
    if (flag_live_written(&L, LF_FLAG_TEST) != 0x2Fu) return 5;

    /* A function that packs EFlags keeps the full helper. */
    L.af_visible = 1;
    if (flag_live_written(&L, LF_FLAG_ADD) != 0x3Fu) return 6;
    if (flag_live_written(&L, LF_FLAG_INC) != 0x3Eu) return 7;
    L.af_visible = 0;

    /* AF-only liveness: the helper disappears entirely and the emitter keeps
     * pure arithmetic.  In a packing function the same liveness keeps it. */
    live = LF_FLAG_AF;
    L.flagless = 1;
    L.flag_live_out = &live;
    L.flag_current_index = 0;
    if (flag_live_written(&L, LF_FLAG_ADD) != 0u) return 8;
    L.af_visible = 1;
    if (flag_live_written(&L, LF_FLAG_ADD) != LF_FLAG_AF) return 9;
    return 0;
}


Emit lf_translate(Lifter *L, cs_insn *insn, const uint32_t *labels, int nlabels)
{
    Emit e = lf_emit();
    cs_x86_op *ops = OPS(insn);
    int nops = NOPS(insn);
    uint64_t ea = insn->address;
    uint64_t nxt = insn->address + insn->size;
    char mbuf[64];
    const char *m;
    int i;
    int locked = 0;

    strncpy(mbuf, insn->mnemonic, sizeof mbuf - 1);
    mbuf[sizeof mbuf - 1] = 0;
    m = mbuf;

    /* A.2: the planning pass tagged this instruction as either the producer
     * that opens a fused block or the consumer that closes it. */
    if (L->flag_role) {
        int fi = L->flag_current_index;
        if (fi >= 0) {
            if (L->flag_role[fi] == 2)
                return lf_fused_end(L, &L->flag_fuse[fi], labels, nlabels);
            if (L->flag_role[fi] == 1)
                return lf_fused_start(L, insn, &L->flag_fuse[fi]);
        }
    }

    /* A memory operand with size 0 cannot be an integer access: data decoded
     * as code.  Keep it as a TODO rather than keying a size table with 0. */
    if (LST(m, "rcl", "rcr", "rol", "ror", "shl", "sal", "shr", "sar")) {
        for (i = 0; i < nops; i++)
            if (ops[i].type == X86_OP_MEM && ops[i].size == 0) {
                lf_push(&e, lf_afmt("RECOMP_TODO(0x%08X, \"%s %s\");",
                                    (uint32_t)ea, m, insn->op_str));
                return e;
            }
    }

    /* capstone keeps the `lock` prefix in the mnemonic. */
    if (!strncmp(m, "lock ", 5)) { locked = 1; m += 5; }

    /* ---- lock-prefixed read-modify-write ---- */
    /* x86 `lock inc/dec/add [mem]` is one atomic operation.  The generic
     * arithmetic path is a plain load and store, so emit the atomic form
     * before it; otherwise two guest threads can lose an update. */
    if (locked && nops > 0 && OP(insn, 0)->type == X86_OP_MEM &&
        OP(insn, 0)->size == 4) {
        cs_x86_op *d = OP(insn, 0);
        char *a = lf_addr_expr(L, insn, d);
        if (!strcmp(m, "inc")) {
            uint8_t fmask = flag_live_written(L, LF_FLAG_INC);
            if (fmask) {
                const char *fn = flag_helper_for_mask(LF_FLAG_INC, fmask);
                char *marg = flag_mask_arg(LF_FLAG_INC, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_xadd32(%s, 1u); "
                                    "%s(c, _old, 4%s); }", a, fn, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_xadd32(%s, 1u);", a));
            }
            return e;
        }
        if (!strcmp(m, "dec")) {
            uint8_t fmask = flag_live_written(L, LF_FLAG_DEC);
            if (fmask) {
                const char *fn = flag_helper_for_mask(LF_FLAG_DEC, fmask);
                char *marg = flag_mask_arg(LF_FLAG_DEC, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_xadd32(%s, 0xFFFFFFFFu); "
                                    "%s(c, _old, 4%s); }", a, fn, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_xadd32(%s, 0xFFFFFFFFu);", a));
            }
            return e;
        }
        if (!strcmp(m, "add") && nops > 1) {
            char *v = lf_src(L, insn, OP(insn, 1));
            uint8_t fmask = flag_live_written(L, LF_FLAG_ADD);
            if (fmask) {
                const char *fn = flag_helper_for_mask(LF_FLAG_ADD, fmask);
                char *marg = flag_mask_arg(LF_FLAG_ADD, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_xadd32(%s, %s); "
                                    "%s(c, _old, %s, 4%s); }", a, v, fn, v, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_xadd32(%s, %s);", a, v));
            }
            return e;
        }
        if (!strcmp(m, "sub") && nops > 1) {
            char *v = lf_src(L, insn, OP(insn, 1));
            uint8_t fmask = flag_live_written(L, LF_FLAG_SUB);
            if (fmask) {
                const char *fn = flag_helper_for_mask(LF_FLAG_SUB, fmask);
                char *marg = flag_mask_arg(LF_FLAG_SUB, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_sub32(%s, %s); "
                                    "%s(c, _old, %s, 4%s); }", a, v, fn, v, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_sub32(%s, %s);", a, v));
            }
            return e;
        }
        if ((!strcmp(m, "and") || !strcmp(m, "or") || !strcmp(m, "xor")) && nops > 1) {
            char *v = lf_src(L, insn, OP(insn, 1));
            const char *op = !strcmp(m, "and") ? "&" : !strcmp(m, "or") ? "|" : "^";
            LfFlagKind lk = !strcmp(m, "and") ? LF_FLAG_AND :
                            !strcmp(m, "or") ? LF_FLAG_OR : LF_FLAG_XOR;
            uint8_t fmask = flag_live_written(L, lk);
            if (fmask) {
                const char *fn = flag_helper_for_mask(lk, fmask);
                char *marg = flag_mask_arg(lk, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_%s32(%s, %s); "
                                    "%s(c, _old %s %s, 4%s); }",
                                    m, a, v, fn, op, v, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_%s32(%s, %s);", m, a, v));
            }
            return e;
        }
        if ((!strcmp(m, "adc") || !strcmp(m, "sbb")) && nops > 1) {
            char *v = lf_src(L, insn, OP(insn, 1));
            LfFlagKind lk = !strcmp(m, "adc") ? LF_FLAG_ADC : LF_FLAG_SBB;
            uint8_t fmask = flag_live_written(L, lk);
            if (fmask) {
                const char *fn = flag_helper_for_mask(lk, fmask);
                char *marg = flag_mask_arg(lk, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = %s(%s, %s + c->cf); "
                                    "%s(c, _old, %s, 4%s); }",
                                    !strcmp(m, "adc") ? "atomic_xadd32" : "atomic_sub32",
                                    a, v, fn, v, marg));
            } else {
                lf_push(&e, lf_afmt("%s(%s, %s + c->cf);",
                                    !strcmp(m, "adc") ? "atomic_xadd32" : "atomic_sub32",
                                    a, v));
            }
            return e;
        }
        if (!strcmp(m, "neg")) {
            uint8_t fmask = flag_live_written(L, LF_FLAG_NEG);
            if (fmask) {
                const char *fn = flag_helper_for_mask(LF_FLAG_NEG, fmask);
                char *marg = flag_mask_arg(LF_FLAG_NEG, fmask);
                lf_push(&e, lf_afmt("{ uint32_t _old = atomic_neg32(%s); "
                                    "%s(c, 0, _old, 4%s); }", a, fn, marg));
            } else {
                lf_push(&e, lf_afmt("atomic_neg32(%s);", a));
            }
            return e;
        }
        if (!strcmp(m, "not")) {
            lf_push(&e, lf_afmt("atomic_xor32(%s, 0xFFFFFFFFu);", a));
            return e;
        }
    }

    /* ---- bit test ---- */
    if (LST(m, "bt", "bts", "btr", "btc")) {
        int opnum = !strcmp(m, "bt") ? 0 : !strcmp(m, "bts") ? 1 : !strcmp(m, "btr") ? 2 : 3;
        int keep_cf = flag_live_any(L, LF_FLAG_CF);
        char *idx = lf_src(L, insn, OP(insn, 1));
        if (OP(insn, 0)->type == X86_OP_MEM) {
            if (locked && OP(insn, 0)->size == 4 && strcmp(m, "bt") != 0) {
                const char *fn = !strcmp(m, "bts") ? "atomic_or32" :
                                 !strcmp(m, "btr") ? "atomic_and32" : "atomic_xor32";
                const char *arg = !strcmp(m, "btr") ? "(~_m)" : "_m";
                if (keep_cf)
                    lf_push(&e, lf_afmt("{ uint32_t _a = (%s) + 4u * (uint32_t)((int32_t)(%s) >> 5); "
                                        "uint32_t _m = 1u << ((int32_t)(%s) & 31); "
                                        "uint32_t _old = %s(_a, %s); "
                                        "c->cf = (_old >> ((int32_t)(%s) & 31)) & 1; }",
                                        lf_addr_expr(L, insn, OP(insn, 0)), idx, idx, fn, arg, idx));
                else
                    lf_push(&e, lf_afmt("{ uint32_t _a = (%s) + 4u * (uint32_t)((int32_t)(%s) >> 5); "
                                        "uint32_t _m = 1u << ((int32_t)(%s) & 31); %s(_a, %s); }",
                                        lf_addr_expr(L, insn, OP(insn, 0)), idx, idx, fn, arg));
            } else if (keep_cf) {
                lf_push(&e, lf_afmt("bit_string_op(c, %s, (int32_t)(%s), %d);",
                                    lf_addr_expr(L, insn, OP(insn, 0)), idx, opnum));
            } else {
                lf_push(&e, lf_afmt("bit_string_op_nf(%s, (int32_t)(%s), %d);",
                                    lf_addr_expr(L, insn, OP(insn, 0)), idx, opnum));
            }
        } else if (keep_cf) {
            lf_push(&e, lf_dst_write(L, insn, OP(insn, 0),
                    lf_afmt("op_bittest(c, %s, %s, %d, %d)",
                            lf_read_dst(L, insn, OP(insn, 0)), idx,
                            (int)OP(insn, 0)->size, opnum)));
        } else if (opnum != 0) {
            lf_push(&e, lf_dst_write(L, insn, OP(insn, 0),
                    lf_afmt("op_bittest_nf(%s, %s, %d, %d)",
                            lf_read_dst(L, insn, OP(insn, 0)), idx,
                            (int)OP(insn, 0)->size, opnum)));
        }
        return e;
    }

    if (m[0] == 'f') return lf_fpu(L, insn);
    if (lf_is_mmx(L, insn)) return lf_mmx(L, insn);
    if (lf_is_sse(L, insn)) return lf_sse(L, insn);

    if (!strncmp(m, "prefetch", 8)) {
        lf_push(&e, "/* prefetch: hint only */");
        return e;
    }

    if (!strncmp(m, "cmov", 4)) {
        char jm[16];
        const char *cond;
        snprintf(jm, sizeof jm, "j%s", m + 4);
        cond = lf_cond(jm);
        if (cond) {
            lf_push(&e, lf_afmt("if (%s) { %s }", cond,
                                lf_dst_write(L, insn, OP(insn, 0),
                                             lf_src(L, insn, OP(insn, 1)))));
            return e;
        }
    }
    if (!strcmp(m, "sahf")) { lf_push(&e, "do_sahf(c, R8H(c->eax));"); return e; }
    if (!strcmp(m, "lahf")) {
        lf_push(&e, "SET8H(c->eax, (c->sf<<7)|(c->zf<<6)|(c->af<<4)|(WC3_PF(c)<<2)|2|c->cf);");
        return e;
    }

    /* ---- arithmetic / logic ---- */
    if (!strcmp(m, "mov")) {
        if (mov_is_identity(insn)) {
            lf_push(&e, lf_afmt("/* %08X: %s %s: identity */",
                                (uint32_t)ea, insn->mnemonic, insn->op_str));
            return e;
        }
        lf_push(&e, lf_dst_write(L, insn, OP(insn, 0), lf_src(L, insn, OP(insn, 1))));
        lf_state_hook_after(&e, insn);
        return e;
    }
    if (!strcmp(m, "lea")) {
        if (lea_is_identity(insn)) {
            lf_push(&e, lf_afmt("/* %08X: %s %s: identity */",
                                (uint32_t)ea, insn->mnemonic, insn->op_str));
            return e;
        }
        lf_push(&e, lf_afmt("c->%s = (uint32_t)(%s);",
                            lf_reg_name(L, (unsigned)OP(insn, 0)->reg),
                            lf_addr_expr(L, insn, OP(insn, 1))));
        return e;
    }
    if (LST(m, "add", "sub", "and", "or", "xor", "adc", "sbb")) {
        cs_x86_op *d = OP(insn, 0), *s = OP(insn, 1);
        int sz = d->size;
        char *a = lf_read_dst(L, insn, d), *b = lf_src(L, insn, s);
        char *r;
        int kind, ksz = 0;
        LfFlagKind fk;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (!strcmp(m, "add")) fk = LF_FLAG_ADD;
        else if (!strcmp(m, "sub")) fk = LF_FLAG_SUB;
        else if (!strcmp(m, "adc")) fk = LF_FLAG_ADC;
        else if (!strcmp(m, "sbb")) fk = LF_FLAG_SBB;
        else if (!strcmp(m, "and")) fk = LF_FLAG_AND;
        else if (!strcmp(m, "or")) fk = LF_FLAG_OR;
        else fk = LF_FLAG_XOR;
        fmask = flag_live_written(L, fk);
        if (flag_dead(L, insn, &kind, &ksz) || fmask == 0) {
            if (!strcmp(m, "add")) r = lf_afmt("add32(%s, %s, %d)", a, b, sz);
            else if (!strcmp(m, "sub")) r = lf_afmt("sub32(%s, %s, %d)", a, b, sz);
            else if (!strcmp(m, "adc")) r = lf_afmt("adc32(c, %s, %s, %d)", a, b, sz);
            else if (!strcmp(m, "sbb")) r = lf_afmt("sbb32(c, %s, %s, %d)", a, b, sz);
            else if (!strcmp(m, "and")) r = lf_afmt("and32(%s, %s, %d)", a, b, sz);
            else if (!strcmp(m, "or"))  r = lf_afmt("or32(%s, %s, %d)", a, b, sz);
            else                        r = lf_afmt("xor32(%s, %s, %d)", a, b, sz);
            lf_push(&e, lf_dst_write(L, insn, d, r));
            return e;
        }
        fn = flag_helper_for_mask(fk, fmask);
        marg = flag_mask_arg(fk, fmask);
        if (fk == LF_FLAG_AND || fk == LF_FLAG_OR || fk == LF_FLAG_XOR) {
            const char *op = fk == LF_FLAG_AND ? "&" :
                             fk == LF_FLAG_OR ? "|" : "^";
            r = lf_afmt("%s(c, %s %s %s, %d%s)", fn, a, op, b, sz, marg);
        } else {
            r = lf_afmt("%s(c, %s, %s, %d%s)", fn, a, b, sz, marg);
        }
        lf_push(&e, lf_dst_write(L, insn, d, r));
        return e;
    }
    if (!strcmp(m, "cmp")) {
        int kind, ksz = 0;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (flag_dead(L, insn, &kind, &ksz)) return e;
        fmask = flag_live_written(L, LF_FLAG_CMP);
        /* A memory cmp/test is a guest load.  If all flags are dead, keep the
         * full helper as the load fence; a partial mask is still exact. */
        if (fmask == 0) fmask = flag_mask_visible(L, flag_kind_writes(LF_FLAG_CMP));
        fn = flag_helper_for_mask(LF_FLAG_CMP, fmask);
        marg = flag_mask_arg(LF_FLAG_CMP, fmask);
        lf_push(&e, lf_afmt("%s(c, %s, %s, %d%s);", fn,
                            lf_read_dst(L, insn, OP(insn, 0)),
                            lf_src(L, insn, OP(insn, 1)), OP(insn, 0)->size,
                            marg));
        return e;
    }
    if (!strcmp(m, "test")) {
        int kind, ksz = 0;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (flag_dead(L, insn, &kind, &ksz)) return e;
        fmask = flag_live_written(L, LF_FLAG_TEST);
        if (fmask == 0) fmask = flag_mask_visible(L, flag_kind_writes(LF_FLAG_TEST));
        fn = flag_helper_for_mask(LF_FLAG_TEST, fmask);
        marg = flag_mask_arg(LF_FLAG_TEST, fmask);
        lf_push(&e, lf_afmt("%s(c, %s & %s, %d%s);", fn,
                            lf_read_dst(L, insn, OP(insn, 0)),
                            lf_src(L, insn, OP(insn, 1)), OP(insn, 0)->size,
                            marg));
        return e;
    }
    if (!strcmp(m, "inc")) {
        cs_x86_op *d = OP(insn, 0);
        int kind, ksz = 0;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (flag_dead(L, insn, &kind, &ksz)) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("inc32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fmask = flag_live_written(L, LF_FLAG_INC);
        if (fmask == 0) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("inc32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fn = flag_helper_for_mask(LF_FLAG_INC, fmask);
        marg = flag_mask_arg(LF_FLAG_INC, fmask);
        lf_push(&e, lf_dst_write(L, insn, d,
                lf_afmt("%s(c, %s, %d%s)", fn, lf_read_dst(L, insn, d),
                        d->size, marg)));
        return e;
    }
    if (!strcmp(m, "dec")) {
        cs_x86_op *d = OP(insn, 0);
        int kind, ksz = 0;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (flag_dead(L, insn, &kind, &ksz)) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("dec32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fmask = flag_live_written(L, LF_FLAG_DEC);
        if (fmask == 0) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("dec32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fn = flag_helper_for_mask(LF_FLAG_DEC, fmask);
        marg = flag_mask_arg(LF_FLAG_DEC, fmask);
        lf_push(&e, lf_dst_write(L, insn, d,
                lf_afmt("%s(c, %s, %d%s)", fn, lf_read_dst(L, insn, d),
                        d->size, marg)));
        return e;
    }
    if (!strcmp(m, "neg")) {
        cs_x86_op *d = OP(insn, 0);
        int kind, ksz = 0;
        const char *fn;
        char *marg;
        uint8_t fmask;
        if (flag_dead(L, insn, &kind, &ksz)) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("neg32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fmask = flag_live_written(L, LF_FLAG_NEG);
        if (fmask == 0) {
            lf_push(&e, lf_dst_write(L, insn, d,
                    lf_afmt("neg32(%s, %d)", lf_read_dst(L, insn, d), d->size)));
            return e;
        }
        fn = flag_helper_for_mask(LF_FLAG_NEG, fmask);
        marg = flag_mask_arg(LF_FLAG_NEG, fmask);
        lf_push(&e, lf_dst_write(L, insn, d,
                lf_afmt("%s(c, 0, %s, %d%s)", fn, lf_read_dst(L, insn, d),
                        d->size, marg)));
        return e;
    }
    if (!strcmp(m, "not")) {
        cs_x86_op *d = OP(insn, 0);
        lf_push(&e, lf_dst_write(L, insn, d, lf_afmt("(~(%s))", lf_read_dst(L, insn, d))));
        return e;
    }
    if (LST(m, "shl", "sal", "shr", "sar")) {
        cs_x86_op *d = OP(insn, 0);
        char *cnt = nops > 1 ? lf_src(L, insn, OP(insn, 1)) : (char *)"1";
        int keep = flag_live_any(L, LF_FLAG_CF | LF_FLAG_ZF |
                                    LF_FLAG_SF | LF_FLAG_PF);
        const char *fn = shift_fn(m, keep);
        char *dw = keep
            ? lf_afmt("%s(c, %s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size)
            : lf_afmt("%s(%s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size);
        lf_push(&e, lf_dst_write(L, insn, d, dw));
        return e;
    }
    if (LST(m, "rol", "ror")) {
        cs_x86_op *d = OP(insn, 0);
        char *cnt = nops > 1 ? lf_src(L, insn, OP(insn, 1)) : (char *)"1";
        int keep = flag_live_any(L, LF_FLAG_CF | LF_FLAG_OF);
        const char *fn = shift_fn(m, keep);
        char *dw = keep
            ? lf_afmt("%s(c, %s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size)
            : lf_afmt("%s(%s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size);
        lf_push(&e, lf_dst_write(L, insn, d, dw));
        return e;
    }
    if (!strcmp(m, "bswap")) {
        cs_x86_op *d = OP(insn, 0);
        if (d->size == 4) {
            lf_push(&e, lf_dst_write(L, insn, d, lf_afmt("op_bswap32(%s)", lf_read_dst(L, insn, d))));
            return e;
        }
    }
    if (LST(m, "bsf", "bsr")) {
        cs_x86_op *d = OP(insn, 0);
        int keep_zf = flag_live_any(L, LF_FLAG_ZF);
        const char *fn = !strcmp(m, "bsf") ? "op_bsf" : "op_bsr";
        lf_push(&e, lf_dst_write(L, insn, d,
                keep_zf ? lf_afmt("%s(c, %s, %s, %d)", fn, lf_read_dst(L, insn, d),
                                  lf_src(L, insn, OP(insn, 1)), d->size)
                        : lf_afmt("%s_nf(%s, %s, %d)", fn, lf_read_dst(L, insn, d),
                                  lf_src(L, insn, OP(insn, 1)), d->size)));
        return e;
    }
    if (LST(m, "rcl", "rcr")) {
        cs_x86_op *d = OP(insn, 0);
        char *cnt = nops > 1 ? lf_src(L, insn, OP(insn, 1)) : (char *)"1";
        int keep_flags = flag_live_any(L, LF_FLAG_CF | LF_FLAG_OF);
        const char *fn = !strcmp(m, "rcl") ? "op_rcl" : "op_rcr";
        lf_push(&e, lf_dst_write(L, insn, d,
                keep_flags ? lf_afmt("%s(c, %s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size)
                           : lf_afmt("%s_nf(c, %s, %s, %d)", fn, lf_read_dst(L, insn, d), cnt, d->size)));
        return e;
    }
    if (LST(m, "shld", "shrd")) {
        cs_x86_op *d = OP(insn, 0);
        char *cnt = nops > 2 ? lf_src(L, insn, OP(insn, 2)) : (char *)"R8L(c->ecx)";
        int keep_flags = flag_live_any(L, LF_FLAG_CF | LF_FLAG_ZF | LF_FLAG_SF | LF_FLAG_PF);
        const char *fn = !strcmp(m, "shld") ? "op_shld" : "op_shrd";
        lf_push(&e, lf_dst_write(L, insn, d,
                keep_flags ? lf_afmt("%s(c, %s, %s, %s, %d)", fn, lf_read_dst(L, insn, d),
                                     lf_src(L, insn, OP(insn, 1)), cnt, d->size)
                           : lf_afmt("%s_nf(%s, %s, %s, %d)", fn, lf_read_dst(L, insn, d),
                                     lf_src(L, insn, OP(insn, 1)), cnt, d->size)));
        return e;
    }
    if (LST(m, "lds", "les", "lfs", "lgs", "lss")) {
        cs_x86_op *d = OP(insn, 0), *s = OP(insn, 1);
        int sz = d->size;
        char *dw = lf_dst_write(L, insn, d, lf_afmt("rd%d(_a)", sz * 8));
        lf_push(&e, lf_afmt("{ uint32_t _a = %s; %s c->%s = rd16(_a + %d); }",
                            lf_addr_expr(L, insn, s), dw, m + 1, sz));
        return e;
    }
    if (!strcmp(m, "retf")) {
        int n = (nops && OP(insn, 0)->type == X86_OP_IMM) ? (int)OP(insn, 0)->imm : 0;
        lf_push(&e, lf_afmt("/* retf %d: far frame unwound by the caller */ return;", n));
        return e;
    }
    if (!strcmp(m, "movzx")) {
        lf_push(&e, lf_dst_write(L, insn, OP(insn, 0),
                                 lf_afmt("(%s)", lf_src(L, insn, OP(insn, 1)))));
        return e;
    }
    if (!strcmp(m, "movsx")) {
        int ssz = OP(insn, 1)->size;
        const char *cast = ssz == 1 ? "int8_t" : "int16_t";
        lf_push(&e, lf_dst_write(L, insn, OP(insn, 0),
                lf_afmt("(uint32_t)(int32_t)(%s)(%s)", cast, lf_src(L, insn, OP(insn, 1)))));
        return e;
    }
    if (!strcmp(m, "cdq")) {
        lf_push(&e, "c->edx = (c->eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;");
        return e;
    }
    if (!strcmp(m, "cwde")) {
        lf_push(&e, "c->eax = (uint32_t)(int32_t)(int16_t)R16(c->eax);");
        return e;
    }
    if (!strcmp(m, "xchg")) {
        cs_x86_op *op0 = OP(insn, 0), *op1 = OP(insn, 1);
        cs_x86_op *mem = NULL, *reg = NULL;
        if (op0->type == X86_OP_MEM && op0->size == 4) {
            mem = op0; reg = op1;
        } else if (op1->type == X86_OP_MEM && op1->size == 4) {
            mem = op1; reg = op0;
        }
        if (mem != NULL && reg != NULL && reg->type != X86_OP_MEM) {
            /* x86 xchg with a memory operand is implicitly locked, even
             * without a LOCK prefix.  A plain read/write pair is not: a
             * waiter can read "held", be preempted, the holder writes
             * "free", and the waiter's stale store writes "held" back.
             * The lock is then held with no owner and no release wakes it. */
            char *a = lf_addr_expr(L, insn, mem);
            lf_push(&e, lf_afmt("{ uint32_t _v = %s;", lf_src(L, insn, reg)));
            lf_push(&e, lf_afmt("  uint32_t _old = atomic_xchg32(%s, _v);", a));
            lf_push(&e, lf_afmt("  %s }", lf_dst_write(L, insn, reg, "_old")));
            return e;
        }
        char *t = lf_read_dst(L, insn, OP(insn, 0));
        char *w1 = strip_semi(lf_dst_write(L, insn, OP(insn, 0), lf_src(L, insn, OP(insn, 1))));
        char *w2 = strip_semi(lf_dst_write(L, insn, OP(insn, 1), "_t"));
        lf_push(&e, lf_afmt("{ uint32_t _t = %s; %s; %s; }", t, w1, w2));
        return e;
    }

    if (LST(m, "xadd", "cmpxchg") && OP(insn, 0)->size == 4) {
        cs_x86_op *d = OP(insn, 0), *s = OP(insn, 1);
        if (d->type == X86_OP_MEM) {
            char *a = lf_addr_expr(L, insn, d);
            if (!strcmp(m, "xadd")) {
                lf_push(&e, lf_afmt("{ uint32_t _v = %s;", lf_src(L, insn, s)));
                lf_push(&e, lf_afmt("  uint32_t _old = atomic_xadd32(%s, _v);", a));
                lf_push(&e, lf_afmt("  %s", lf_dst_write(L, insn, s, "_old")));
                {
                    uint8_t fmask = flag_live_written(L, LF_FLAG_ADD);
                    if (fmask) {
                        const char *fn = flag_helper_for_mask(LF_FLAG_ADD, fmask);
                        char *marg = flag_mask_arg(LF_FLAG_ADD, fmask);
                        lf_push(&e, lf_afmt("  %s(c, _old, _v, 4%s); }",
                                            fn, marg));
                    } else {
                        lf_push(&e, "}");
                    }
                }
                return e;
            }
            lf_push(&e, lf_afmt("{ uint32_t _old = atomic_cmpxchg32(%s, c->eax, %s);",
                                a, lf_src(L, insn, s)));
            {
                uint8_t fmask = flag_live_written(L, LF_FLAG_CMP);
                if (fmask & ~(uint8_t)LF_FLAG_ZF) {
                    const char *fn = flag_helper_for_mask(LF_FLAG_CMP, fmask);
                    char *marg = flag_mask_arg(LF_FLAG_CMP, fmask);
                    lf_push(&e, lf_afmt("  %s(c, c->eax, _old, 4%s);",
                                        fn, marg));
                } else if (fmask & LF_FLAG_ZF) {
                    lf_push(&e, "  c->zf = (_old == c->eax);");
                }
            }
            lf_push(&e, "  if (_old != c->eax) c->eax = _old; }");
            return e;
        }
    }
    if (!strcmp(m, "cmpxchg8b") && nops && OP(insn, 0)->type == X86_OP_MEM) {
        char *a = lf_addr_expr(L, insn, OP(insn, 0));
        lf_push(&e, "{ uint64_t _exp = ((uint64_t)c->edx << 32) | c->eax;");
        lf_push(&e, "  uint64_t _des = ((uint64_t)c->ecx << 32) | c->ebx;");
        lf_push(&e, lf_afmt("  uint64_t _old = atomic_cmpxchg64(%s, _exp, _des);", a));
        if (flag_live_any(L, LF_FLAG_ZF)) {
            lf_push(&e, "  if (_old == _exp) c->zf = 1;");
            lf_push(&e, "  else { c->zf = 0; c->eax = (uint32_t)_old;");
            lf_push(&e, "         c->edx = (uint32_t)(_old >> 32); } }");
        } else {
            lf_push(&e, "  if (_old != _exp) { c->eax = (uint32_t)_old;");
            lf_push(&e, "         c->edx = (uint32_t)(_old >> 32); } }");
        }
        return e;
    }
    if (!strcmp(m, "cpuid")) { lf_push(&e, "do_cpuid(c);"); return e; }
    if (!strcmp(m, "rdtsc")) { lf_push(&e, "do_rdtsc(c);"); return e; }

    if (!strncmp(m, "set", 3) && strcmp(m, "setssbsy")) {
        char jm[16];
        const char *cond;
        snprintf(jm, sizeof jm, "j%s", m + 3);
        cond = lf_cond(jm);
        if (cond) {
            lf_push(&e, lf_dst_write(L, insn, OP(insn, 0), lf_afmt("((%s) ? 1 : 0)", cond)));
            return e;
        }
    }
    if (!strcmp(m, "pushfd")) { lf_push(&e, "push32(c, eflags_pack(c));"); return e; }
    if (!strcmp(m, "popfd"))  { lf_push(&e, "eflags_unpack(c, pop32(c));"); return e; }
    if (!strcmp(m, "pushf"))  { lf_push(&e, "push32(c, eflags_pack(c) & 0xFFFFu);"); return e; }
    if (!strcmp(m, "popf"))   { lf_push(&e, "eflags_unpack(c, pop32(c) & 0xFFFFu);"); return e; }
    if (!strcmp(m, "cbw")) { lf_push(&e, "SET16(c->eax, (uint16_t)(int16_t)(int8_t)R8L(c->eax));"); return e; }
    if (!strcmp(m, "cwd")) { lf_push(&e, "SET16(c->edx, (R16(c->eax) & 0x8000u) ? 0xFFFFu : 0u);"); return e; }
    if (LST(m, "wait", "fwait", "nop", "int3", "cld", "fnop", "hint_nop")) {
        lf_push(&e, lf_afmt("/* %s */", m));
        return e;
    }
    if (!strcmp(m, "clc")) { lf_push(&e, "c->cf = 0;"); return e; }
    if (!strcmp(m, "stc")) { lf_push(&e, "c->cf = 1;"); return e; }
    if (!strcmp(m, "cmc")) { lf_push(&e, "c->cf ^= 1;"); return e; }
    if (LST(m, "cli", "sti")) { lf_push(&e, lf_afmt("/* %s: IRQs are host-managed */", m)); return e; }
    if (!strcmp(m, "std")) { lf_push(&e, "/* std (DF=1 unsupported; string ops assume forward) */"); return e; }
    if (!strcmp(m, "enter")) {
        long n = nops ? (long)OP(insn, 0)->imm : 0;
        lf_push(&e, lf_afmt("push32(c, c->ebp); c->ebp = c->esp; c->esp -= %ld;", n));
        return e;
    }
    if (LST(m, "loop", "loope", "loopz", "loopne", "loopnz")) {
        cs_x86_op *t = OP(insn, 0);
        const char *extra = "";
        if (!strcmp(m, "loope") || !strcmp(m, "loopz")) extra = " && c->zf";
        else if (!strcmp(m, "loopne") || !strcmp(m, "loopnz")) extra = " && !c->zf";
        if (t->type == X86_OP_IMM && label_has(labels, nlabels, (uint64_t)t->imm))
            lf_push(&e, lf_afmt("c->ecx--; if (c->ecx%s) goto L_%08X;", extra, (uint32_t)t->imm));
        else
            lf_push(&e, lf_afmt("c->ecx--; if (c->ecx%s) { dispatch_jmp(c, 0x%08Xu); return; }",
                                extra, (uint32_t)t->imm));
        return e;
    }

    /* ---- multiply / divide ---- */
    if (!strcmp(m, "mul")) {
        cs_x86_op *s = OP(insn, 0);
        int sz = s->size;
        char *v = lf_src(L, insn, s);
        int keep = flag_live_any(L, LF_FLAG_CF | LF_FLAG_OF);
        if (sz == 4)
            lf_push(&e, lf_afmt("{ uint64_t _p=(uint64_t)c->eax*(uint32_t)(%s); c->eax=(uint32_t)_p; c->edx=(uint32_t)(_p>>32);%s }", v,
                                keep ? " c->cf=c->of=(c->edx!=0);" : ""));
        else if (sz == 2)
            lf_push(&e, lf_afmt("{ uint32_t _p=(uint32_t)R16(c->eax)*(uint16_t)(%s); SET16(c->eax,_p); SET16(c->edx,_p>>16);%s }", v,
                                keep ? " c->cf=c->of=((_p>>16)!=0);" : ""));
        else
            lf_push(&e, lf_afmt("{ uint16_t _p=(uint16_t)R8L(c->eax)*(uint8_t)(%s); SET16(c->eax,_p);%s }", v,
                                keep ? " c->cf=c->of=((_p>>8)!=0);" : ""));
        return e;
    }
    if (!strcmp(m, "imul")) {
        if (nops == 1) {
            cs_x86_op *s = OP(insn, 0);
            int sz = s->size;
            char *v = lf_src(L, insn, s);
            int keep = flag_live_any(L, LF_FLAG_CF | LF_FLAG_OF);
            if (sz == 4)
                lf_push(&e, lf_afmt("{ int64_t _p=(int64_t)(int32_t)c->eax*(int32_t)(%s); c->eax=(uint32_t)_p; c->edx=(uint32_t)((uint64_t)_p>>32);%s }", v,
                                    keep ? " c->cf=c->of=((int32_t)_p!=_p);" : ""));
            else if (sz == 2)
                lf_push(&e, lf_afmt("{ int32_t _p=(int32_t)(int16_t)R16(c->eax)*(int16_t)(%s); SET16(c->eax,_p); SET16(c->edx,_p>>16);%s }", v,
                                    keep ? " c->cf=c->of=((int16_t)_p!=_p);" : ""));
            else
                lf_push(&e, lf_afmt("{ int16_t _p=(int16_t)(int8_t)R8L(c->eax)*(int8_t)(%s); SET16(c->eax,_p);%s }", v,
                                    keep ? " c->cf=c->of=((int8_t)_p!=_p);" : ""));
            return e;
        }
        {
            cs_x86_op *d = OP(insn, 0);
            int sz = d->size;
            const char *cast = sz == 1 ? "int8_t" : sz == 2 ? "int16_t" : "int32_t";
            char *a, *b, *dw;
            char fbuf[80];
            if (nops == 2) { a = lf_read_dst(L, insn, d); b = lf_src(L, insn, OP(insn, 1)); }
            else           { a = lf_src(L, insn, OP(insn, 1)); b = lf_src(L, insn, OP(insn, 2)); }
            dw = strip_semi(lf_dst_write(L, insn, d, "(uint32_t)_p"));
            snprintf(fbuf, sizeof fbuf, "c->cf=c->of=((%s)_p!=_p);", cast);
            lf_push(&e, lf_afmt("{ int64_t _p=(int64_t)(%s)(%s)*(%s)(%s); %s;%s }",
                                cast, a, cast, b, dw,
                                flag_live_any(L, LF_FLAG_CF | LF_FLAG_OF) ? fbuf : ""));
            return e;
        }
    }
    if (LST(m, "div", "idiv")) {
        cs_x86_op *s = OP(insn, 0);
        int sz = s->size;
        int sg = !strcmp(m, "idiv");
        char *v = lf_src(L, insn, s);
        if (sz == 4) {
            if (sg) lf_push(&e, lf_afmt("{ int64_t _n=(int64_t)(((uint64_t)c->edx<<32)|c->eax); int32_t _d=(int32_t)(%s); c->eax=(uint32_t)(_n/_d); c->edx=(uint32_t)(_n%%_d); }", v));
            else    lf_push(&e, lf_afmt("{ uint64_t _n=((uint64_t)c->edx<<32)|c->eax; uint32_t _d=(uint32_t)(%s); c->eax=(uint32_t)(_n/_d); c->edx=(uint32_t)(_n%%_d); }", v));
        } else if (sz == 2) {
            if (sg) lf_push(&e, lf_afmt("{ int32_t _n=(int32_t)(((uint32_t)R16(c->edx)<<16)|R16(c->eax)); int16_t _d=(int16_t)(%s); SET16(c->eax,(uint16_t)(int16_t)(_n/_d)); SET16(c->edx,(uint16_t)(int16_t)(_n%%_d)); }", v));
            else    lf_push(&e, lf_afmt("{ uint32_t _n=((uint32_t)R16(c->edx)<<16)|R16(c->eax); uint16_t _d=(uint16_t)(%s); SET16(c->eax,_n/_d); SET16(c->edx,_n%%_d); }", v));
        } else {
            if (sg) lf_push(&e, lf_afmt("{ int16_t _n=(int16_t)R16(c->eax); int8_t _d=(int8_t)(%s); SET8L(c->eax,(uint8_t)(int8_t)(_n/_d)); SET8H(c->eax,(uint8_t)(int8_t)(_n%%_d)); }", v));
            else    lf_push(&e, lf_afmt("{ uint16_t _n=R16(c->eax); uint8_t _d=(uint8_t)(%s); SET8L(c->eax,_n/_d); SET8H(c->eax,_n%%_d); }", v));
        }
        return e;
    }

    /* ---- string ops (DF=0 assumed, rep loops on ECX) ---- */
    {
        char sbuf[64];
        char *tok[4] = { 0 };
        int nt = 0;
        char *p;
        const char *rep = NULL, *base;
        int esz;
        const char *wfn, *rfn, *ar;

        strncpy(sbuf, m, sizeof sbuf - 1);
        sbuf[sizeof sbuf - 1] = 0;
        for (p = strtok(sbuf, " "); p && nt < 4; p = strtok(NULL, " ")) tok[nt++] = p;
        if (nt == 0) { tok[nt++] = sbuf; }

        if (LST(tok[0], "rep", "repe", "repz", "repne", "repnz") && nt > 1 &&
            !LST(tok[1], "movsb", "movsw", "movsd", "stosb", "stosw", "stosd",
               "scasb", "scasw", "scasd", "lodsb", "lodsw", "lodsd",
               "cmpsb", "cmpsw", "cmpsd", "insb", "insw", "insd",
               "outsb", "outsw", "outsd")) {
            m = tok[1];
            tok[0] = tok[1];
            nt = 1;
        }
        if (!strcmp(tok[0], "bnd") && nt > 1) {
            m = tok[1];
            tok[0] = tok[1];
            nt = 1;
        }
        if (LST(tok[0], "rep", "repe", "repz", "repne", "repnz", "movsb", "movsw", "movsd",
               "stosb", "stosw", "stosd", "scasb", "scasw", "scasd", "lodsb", "lodsw",
               "lodsd", "cmpsb", "cmpsw", "cmpsd", "insb", "insw", "insd", "outsb",
               "outsw", "outsd")) {
            rep = nt > 1 ? tok[0] : NULL;
            base = rep ? tok[1] : tok[0];
            esz = base[strlen(base) - 1] == 'b' ? 1 :
                  base[strlen(base) - 1] == 'w' ? 2 : 4;
            wfn = esz == 1 ? "wr8" : esz == 2 ? "wr16" : "wr32";
            rfn = esz == 1 ? "rd8" : esz == 2 ? "rd16" : "rd32";
            ar  = esz == 1 ? "R8L(c->eax)" : esz == 2 ? "R16(c->eax)" : "c->eax";
            if (!strncmp(base, "stos", 4)) {
                if (rep && esz == 1) {
                    /* memcpy/memset have a call overhead that dominates tiny
                     * fills and copies; the measured crossover is 16 bytes.
                     * Keep the scalar loop below it, and for overlapping
                     * movs where forward byte semantics are required. */
                    lf_push(&e, lf_afmt("if (c->ecx) { if (c->ecx >= 16) { "
                                        "memset((void *)(uintptr_t)guest_host_ptr(c->edi), "
                                        "(int)(uint8_t)(%s), (size_t)c->ecx); "
                                        "c->edi += c->ecx; } "
                                        "else while (c->ecx) { wr8(c->edi, %s); "
                                        "c->edi++; c->ecx--; } c->ecx = 0; }",
                                        ar, ar));
                    return e;
                }
                if (rep && esz > 1) {
                    /* C.4.3: the wider REP STOS forms are a repeated scalar
                     * pattern, not a byte fill.  A NEON broadcast/store is the
                     * natural implementation; the scalar helper keeps the
                     * host build exact. */
                    lf_push(&e, lf_afmt("if (c->ecx) { rep_stos%s(c->edi, %s, c->ecx); "
                                        "c->edi += c->ecx * %du; c->ecx = 0; }",
                                        esz == 2 ? "w" : "d", ar, esz));
                    return e;
                }
                lf_push(&e, lf_afmt("%s(c->edi, %s); c->edi += %d;", wfn, ar, esz));
            } else if (!strncmp(base, "movs", 4)) {
                char *body = lf_afmt("%s(c->edi, %s(c->esi)); c->esi += %d; c->edi += %d;",
                                     wfn, rfn, esz, esz);
                if (rep) {
                    lf_push(&e, lf_afmt("if (c->ecx) { uint64_t _n = (uint64_t)c->ecx * %dull; "
                                        "if (_n >= 16 && (c->esi + _n <= c->edi || c->edi + _n <= c->esi)) { "
                                        "memcpy((void *)(uintptr_t)guest_host_ptr(c->edi), "
                                        "(void *)(uintptr_t)guest_host_ptr(c->esi), (size_t)_n); "
                                        "c->esi += (uint32_t)_n; c->edi += (uint32_t)_n; } "
                                        "else while (c->ecx) { %s c->ecx--; } "
                                        "c->ecx = 0; }",
                                        esz, body));
                    return e;
                }
                lf_push(&e, body);
            } else if (!strncmp(base, "lods", 4)) {
                if (esz == 1) lf_push(&e, lf_afmt("SET8L(c->eax,%s(c->esi)); c->esi += %d;", rfn, esz));
                else if (esz == 2) lf_push(&e, lf_afmt("SET16(c->eax,%s(c->esi)); c->esi += %d;", rfn, esz));
                else lf_push(&e, lf_afmt("c->eax = %s(c->esi); c->esi += %d;", rfn, esz));
            } else if (!strncmp(base, "scas", 4)) {
                uint8_t fmask = flag_live_written(L, LF_FLAG_CMP);
                const char *fn;
                char *marg;
                /* REP reads ZF on every iteration; a plain SCAS still performs
                 * the guest load, so never pass a zero mask here. */
                if (rep) fmask |= LF_FLAG_ZF;
                if (fmask == 0)
                    fmask = flag_mask_visible(L, LF_FLAG_ALL);
                fn = flag_helper_for_mask(LF_FLAG_CMP, fmask);
                marg = flag_mask_arg(LF_FLAG_CMP, fmask);
                char *cmp = lf_afmt("%s(c, %s, %s(c->edi), %d%s); c->edi += %d;",
                                    fn, ar, rfn, esz, marg, esz);
                if (rep && (!strcmp(rep, "repe") || !strcmp(rep, "repz")))
                    lf_push(&e, lf_afmt("while (c->ecx) { c->ecx--; %s if (!c->zf) break; }", cmp));
                else if (rep && (!strcmp(rep, "repne") || !strcmp(rep, "repnz")))
                    lf_push(&e, lf_afmt("while (c->ecx) { c->ecx--; %s if (c->zf) break; }", cmp));
                else
                    lf_push(&e, cmp);
                return e;
            } else if (!strncmp(base, "cmps", 4)) {
                uint8_t fmask = flag_live_written(L, LF_FLAG_CMP);
                const char *fn;
                char *marg;
                if (rep) fmask |= LF_FLAG_ZF;
                if (fmask == 0)
                    fmask = flag_mask_visible(L, LF_FLAG_ALL);
                fn = flag_helper_for_mask(LF_FLAG_CMP, fmask);
                marg = flag_mask_arg(LF_FLAG_CMP, fmask);
                char *cmp = lf_afmt("%s(c, %s(c->esi), %s(c->edi), %d%s); c->esi += %d; c->edi += %d;",
                                    fn, rfn, rfn, esz, marg, esz, esz);
                if (rep && (!strcmp(rep, "repe") || !strcmp(rep, "repz")))
                    lf_push(&e, lf_afmt("while (c->ecx) { c->ecx--; %s if (!c->zf) break; }", cmp));
                else if (rep && (!strcmp(rep, "repne") || !strcmp(rep, "repnz")))
                    lf_push(&e, lf_afmt("while (c->ecx) { c->ecx--; %s if (c->zf) break; }", cmp));
                else
                    lf_push(&e, cmp);
                return e;
            } else {
                lf_push(&e, lf_todo((uint32_t)ea, lf_afmt("string %s %s", m, insn->op_str)));
                return e;
            }
            if (rep) {
                /* the body was pushed; wrap it */
                const char *body = e.v[e.n - 1];
                e.n--;
                lf_push(&e, lf_afmt("while (c->ecx) { %s c->ecx--; }", body));
            }
            return e;
        }
    }

    /* ---- stack ---- */
    if (!strcmp(m, "push")) {
        lf_push(&e, lf_afmt("push32(c, %s);", lf_src(L, insn, OP(insn, 0))));
        return e;
    }
    if (!strcmp(m, "pop")) {
        cs_x86_op *d = OP(insn, 0);
        if (d->type == X86_OP_REG)
            lf_push(&e, lf_afmt("c->%s = (uint32_t)(pop32(c));", lf_reg_name(L, (unsigned)d->reg)));
        else
            lf_push(&e, lf_wr(L, insn, d, "pop32(c)"));
        return e;
    }
    if (LST(m, "pushal", "pushad")) {
        lf_push(&e, "{ uint32_t _sp = c->esp; push32(c, c->eax); push32(c, c->ecx); push32(c, c->edx); push32(c, c->ebx); push32(c, _sp); push32(c, c->ebp); push32(c, c->esi); push32(c, c->edi); }");
        return e;
    }
    if (LST(m, "popal", "popad")) {
        lf_push(&e, "{ c->edi = pop32(c); c->esi = pop32(c); c->ebp = pop32(c); (void)pop32(c); c->ebx = pop32(c); c->edx = pop32(c); c->ecx = pop32(c); c->eax = pop32(c); }");
        return e;
    }

    /* ---- control flow ---- */
    if ((!strcmp(m, "jmp") || !strcmp(m, "call")) && nops &&
        OP(insn, 0)->type == X86_OP_MEM && OP(insn, 0)->size == 6) {
        lf_push(&e, lf_todo((uint32_t)ea, lf_afmt("far %s m16:32", m)));
        return e;
    }
    if (!strcmp(m, "jmp")) {
        cs_x86_op *t = OP(insn, 0);
        if (t->type == X86_OP_IMM && label_has(labels, nlabels, (uint64_t)t->imm)) {
            lf_push(&e, lf_afmt("goto L_%08X;", (uint32_t)t->imm));
            return e;
        }
        {
            int k;
            for (k = 0; k < L->njt; k++) {
                int j, n = 0;
                uint32_t seen[LF_MAX_JT_ENT];
                if (L->jt[k].ea != (uint32_t)ea) continue;
                lf_push(&e, lf_afmt("{ uint32_t _jt = rd32(%s);", lf_addr_expr(L, insn, t)));
                /* sorted unique arms, like sorted(set(tgts)) */
                {
                    uint32_t tmp[LF_MAX_JT_ENT];
                    int a, b;
                    memcpy(tmp, L->jt[k].t, sizeof(uint32_t) * (size_t)L->jt[k].n);
                    for (a = 1; a < L->jt[k].n; a++) {
                        uint32_t v = tmp[a];
                        for (b = a - 1; b >= 0 && tmp[b] > v; b--) tmp[b + 1] = tmp[b];
                        tmp[b + 1] = v;
                    }
                    for (a = 0; a < L->jt[k].n; a++)
                        if (!n || seen[n - 1] != tmp[a]) seen[n++] = tmp[a];
                }
                lf_push(&e, "  switch (_jt) {");
                for (j = 0; j < n; j++) {
                    if (label_has(labels, nlabels, seen[j]))
                        lf_push(&e, lf_afmt("  case GVA(0x%08X): goto L_%08X;", seen[j], seen[j]));
                    else
                        lf_push(&e, lf_afmt("  case GVA(0x%08X): { dispatch_jmp(c, 0x%08Xu); return; }",
                                            seen[j], seen[j]));
                }
                lf_push(&e, "  default: dispatch_jmp(c, _jt); return; }");
                lf_push(&e, "}");
                return e;
            }
        }
        if (t->type == X86_OP_IMM) {
            lf_push(&e, lf_afmt("dispatch_jmp(c, 0x%08Xu); return;", (uint32_t)t->imm));
            return e;
        }
        lf_push(&e, lf_afmt("/* indirect jmp */ dispatch_jmp(c, %s); return;",
                            target_expr(L, insn, t)));
        return e;
    }
    if (!strcmp(m, "call")) {
        cs_x86_op *t = OP(insn, 0);
        char *tgt = target_expr(L, insn, t);
        if (t->type == X86_OP_IMM && (uint64_t)t->imm == nxt) {
            lf_push(&e, lf_afmt("push32(c, 0x%08Xu); /* get-PC, no callee */", (uint32_t)nxt));
            return e;
        }
        if (t->type == X86_OP_IMM) {
            lf_push(&e, lf_afmt("push32(c, 0x%08Xu); dispatch(c, %s);", (uint32_t)nxt, tgt));
            return e;
        }
        lf_push(&e, lf_afmt("{ uint32_t _ct = %s; push32(c, 0x%08Xu); dispatch(c, _ct); }",
                            tgt, (uint32_t)nxt));
        return e;
    }
    if (!strcmp(m, "ret")) {
        int n = (nops && OP(insn, 0)->type == X86_OP_IMM) ? (int)OP(insn, 0)->imm : 0;
        lf_push(&e, lf_afmt("c->esp += %d; return;", 4 + n));
        return e;
    }
    if (m[0] == 'j') {
        const char *cond = lf_cond(m);
        cs_x86_op *t = OP(insn, 0);
        if (!cond) { lf_push(&e, lf_todo((uint32_t)ea, m)); return e; }
        if (t->type == X86_OP_IMM && label_has(labels, nlabels, (uint64_t)t->imm)) {
            lf_push(&e, lf_afmt("if (%s) goto L_%08X;", cond, (uint32_t)t->imm));
            return e;
        }
        if (t->type == X86_OP_IMM) {
            lf_push(&e, lf_afmt("if (%s) { dispatch_jmp(c, 0x%08Xu); return; }",
                                cond, (uint32_t)t->imm));
            return e;
        }
        lf_push(&e, lf_todo((uint32_t)ea, lf_afmt("jcc %s %s", m, insn->op_str)));
        return e;
    }
    if (!strcmp(m, "nop")) { lf_push(&e, "/* nop */"); return e; }
    if (!strcmp(m, "leave")) { lf_push(&e, "c->esp = c->ebp; c->ebp = pop32(c);"); return e; }
    if (!strcmp(m, "stmxcsr")) { lf_push(&e, lf_wr(L, insn, OP(insn, 0), "0x00001F80u")); return e; }
    if (!strcmp(m, "ldmxcsr")) { lf_push(&e, "/* ldmxcsr ignored (no rounding modes or FP exceptions) */"); return e; }

    lf_push(&e, lf_todo((uint32_t)ea, lf_afmt("%s %s", m, insn->op_str)));
    return e;
}

/* ------------------------------------------------------------ PE reading */

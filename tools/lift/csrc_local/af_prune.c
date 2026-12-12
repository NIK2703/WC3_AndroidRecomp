/* af_prune.c - prune AF materialisation where nothing observes it.
 *
 * Why: the lifter's flag planner is conservative at every barrier.  A `call`
 * says "the callee may leave a flag untouched", so every incoming flag is
 * kept live, and AF is part of that set (tools/lift/csrc/liftflags.h:8-12).
 * The result is visible in the generated C: 66 478 exact-mask sites carry AF
 * (80.7%), and 40 957 of them carry AF *only* -- a one-bit mask that expands a
 * single `add`/`sub`/`inc` into sub, two eor, tst, cset and strb.
 * 196 939 full-helper sites pay for AF the same way.
 *
 * AF is not readable by any lifted instruction.  The only reader in the whole
 * product is eflags_pack() (runtime/cpu/cpu.h:573), reached from the 12
 * pushfd/pushf sites in war3, game, Storm and Mss32.  do_sahf() writes AF from
 * AH, sse_compare_lahf() rebuilds AH without touching the field, and no
 * daa/das exists in the corpus.  PF is deliberately left alone: dyn_cc() in
 * runtime/cpu/dyn_x86.c reads c->pf for jp/jnp inside guest code generated at
 * runtime, so PF has a reader outside the lifted corpus.
 *
 * This pass therefore rewrites, per function:
 *   flags_<op>_mask(c, ..., sz, 0xNNu)  ->  mask & ~AF
 *                                        or the pure arithmetic helper when
 *                                        nothing is left
 *   flags_<op>(c, ...)                  ->  flags_<op>_mask(c, ..., 0x2Fu)
 *                                        (0x2Eu for inc/dec)
 * and leaves any function that contains eflags_pack() byte-identical, so the
 * 12 real observers keep exact AF semantics.  Pure arithmetic helpers and the
 * exact-mask helpers already exist in runtime/cpu/cpu.h; no helper changes, no
 * CPU struct changes, no relift.
 *
 * Scope of the claim: this removes *dead* AF materialisation.  It does not
 * re-check the 12 pushfd sites; that review is CP-1 in
 * docs/plans/2026-12-12-hle-cpu-fps-plan.md, and the report lists every kept
 * function so the review is cheap.
 *
 * CP-1b moved the same rule into the lifter (tools/lift/csrc/liftcore.c:
 * af_visible + flag_mask_visible), so a corpus lifted after that change needs
 * no rewrite here.  `--verify` enforces that: the stage fails when it would
 * still change a helper, which means the emitter lost the rule.
 *
 *   af_prune --lift IN --out OUT [--json REPORT] [--quiet]
 *   af_prune --self-test
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sha256.h"

#if defined(_WIN32)
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#define make_dir(p) mkdir((p), 0777)
#endif

#define AF_BIT 0x10u

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    size_t start;
    size_t end;
    char va[9];
} FuncSpan;

typedef struct {
    size_t start;
    size_t end;
    char *text;
} Edit;

typedef struct {
    Edit *v;
    size_t n;
    size_t cap;
} EditVec;

typedef struct {
    size_t functions;
    size_t kept_functions;
    size_t full_rewritten;
    size_t masked_reduced;
    size_t masked_pure;
    size_t unchanged;
    size_t skipped_shape;
    size_t errors;
    size_t changed_functions;
    Buf change_set;
    Buf kept_set;
} Report;

static const char *k_ops[] = {"add",  "sub",  "adc",  "sbb",
                              "incs", "decs", "logicz", "neg"};

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

static void die_oom(void) { die("af_prune: out of memory"); }

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) die_oom();
    return q;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)xrealloc(NULL, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static void buf_need(Buf *b, size_t extra)
{
    size_t need = b->n + extra;
    if (need < b->cap) return;
    if (b->cap == 0) b->cap = 4096;
    while (b->cap <= need) {
        if (b->cap > (size_t)-1 / 2) die_oom();
        b->cap *= 2;
    }
    b->p = (char *)xrealloc(b->p, b->cap);
    b->p[b->n] = 0;
}

static void buf_add(Buf *b, const void *p, size_t n)
{
    buf_need(b, n);
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_str(Buf *b, const char *s) { buf_add(b, s, strlen(s)); }

static void buf_printf(Buf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) die("af_prune: formatting failed");
    buf_need(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
    b->p[b->n] = 0;
}

static int write_all(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    size_t put;
    if (!f) return -1;
    put = fwrite(data, 1, n, f);
    if (fclose(f) != 0 || put != n) return -1;
    return 0;
}

static int starts_line(const char *s, size_t p)
{
    return p == 0 || s[p - 1] == '\n';
}

static int is_word(int c) { return isalnum((unsigned char)c) || c == '_'; }

static int is_hex(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

/* Blank comments and string literals, keeping every offset and length. */
static char *mask_code(const char *s, size_t n)
{
    char *out = xstrndup(s, n);
    size_t i = 0;
    while (i < n) {
        if (out[i] == '/' && i + 1 < n && out[i + 1] == '*') {
            size_t end = i + 2;
            while (end + 1 < n && !(out[end] == '*' && out[end + 1] == '/'))
                end++;
            end = (end + 1 < n) ? end + 2 : n;
            while (i < end) out[i++] = ' ';
        } else if (out[i] == '/' && i + 1 < n && out[i + 1] == '/') {
            while (i < n && out[i] != '\n') out[i++] = ' ';
        } else if (out[i] == '"' || out[i] == '\'') {
            char quote = out[i];
            size_t j = i + 1;
            while (j < n) {
                if (out[j] == '\\') {
                    j += 2;
                    continue;
                }
                if (out[j] == quote) {
                    j++;
                    break;
                }
                j++;
            }
            if (j > n) j = n;
            while (i < j) out[i++] = ' ';
        } else {
            i++;
        }
    }
    return out;
}

static size_t function_header_at(const char *s, size_t n, size_t p, char va[9])
{
    size_t i = p;
    if (!starts_line(s, p)) return 0;
    if (i + 4 > n || memcmp(s + i, "void", 4) != 0) return 0;
    i += 4;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') return 0;
    i += 2;
    if (i + 8 > n) return 0;
    for (int k = 0; k < 8; k++) {
        if (!is_hex((unsigned char)s[i + k])) return 0;
        va[k] = (char)toupper((unsigned char)s[i + k]);
    }
    va[8] = 0;
    i += 8;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '(') return 0;
    i++;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i + 3 > n || memcmp(s + i, "CPU", 3) != 0) return 0;
    i += 3;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '*') return 0;
    i++;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i + 8 <= n && memcmp(s + i, "restrict", 8) == 0 &&
        (i + 8 == n || isspace((unsigned char)s[i + 8]))) {
        i += 8;
        while (i < n && isspace((unsigned char)s[i])) i++;
    }
    if (i >= n || s[i] != 'c') return 0;
    i++;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i >= n || s[i] != ')') return 0;
    i++;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '{') return 0;
    return i + 1;
}

static FuncSpan *find_functions(const char *s, size_t n, size_t *out_n)
{
    FuncSpan *v = NULL;
    size_t count = 0, cap = 0;
    for (size_t i = 0; i < n; i++) {
        char va[9];
        size_t end;
        if (s[i] != 'v') continue;
        end = function_header_at(s, n, i, va);
        if (!end) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            v = (FuncSpan *)xrealloc(v, cap * sizeof(*v));
        }
        v[count].start = i;
        v[count].end = end;
        memcpy(v[count].va, va, 9);
        count++;
        i = end - 1;
    }
    *out_n = count;
    return v;
}

/* Body end: brace depth returns to zero.  Operates on comment-masked text. */
static size_t body_end(const char *m, size_t n, size_t after_brace)
{
    int depth = 1;
    for (size_t i = after_brace; i < n; i++) {
        if (m[i] == '{') depth++;
        else if (m[i] == '}') {
            depth--;
            if (depth == 0) return i + 1;
        }
    }
    return n;
}

static size_t match_paren(const char *m, size_t n, size_t open)
{
    int depth = 0;
    for (size_t i = open; i < n; i++) {
        if (m[i] == '(') depth++;
        else if (m[i] == ')') {
            depth--;
            if (depth == 0) return i;
        }
    }
    return n;
}

typedef struct {
    size_t start;
    size_t end;
} Arg;

/* Split (open, close) on top-level commas.  Returns the argument count. */
static size_t split_args(const char *s, size_t open, size_t close, Arg *out,
                         size_t cap)
{
    size_t n = 0, start = open + 1;
    int depth = 0;
    for (size_t i = open + 1; i < close; i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')') depth--;
        else if (s[i] == ',' && depth == 0) {
            if (n < cap) {
                out[n].start = start;
                out[n].end = i;
            }
            n++;
            start = i + 1;
        }
    }
    if (n < cap) {
        out[n].start = start;
        out[n].end = close;
    }
    return n + 1;
}

static void trim_arg(const char *s, Arg *a)
{
    while (a->start < a->end && isspace((unsigned char)s[a->start])) a->start++;
    while (a->end > a->start && isspace((unsigned char)s[a->end - 1])) a->end--;
}

static int parse_mask_literal(const char *s, Arg a, unsigned *out)
{
    size_t i = a.start;
    unsigned v = 0;
    size_t digits = 0;
    if (a.end - a.start < 4) return 0;
    if (s[i] != '0' || (s[i + 1] != 'x' && s[i + 1] != 'X')) return 0;
    i += 2;
    while (i < a.end && is_hex((unsigned char)s[i])) {
        int c = (unsigned char)s[i];
        unsigned d = (unsigned)(isdigit(c) ? c - '0' : (tolower(c) - 'a' + 10));
        v = v * 16u + d;
        digits++;
        i++;
    }
    if (!digits || i >= a.end) return 0;
    while (i < a.end &&
           (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L'))
        i++;
    if (i != a.end) return 0;
    *out = v;
    return 1;
}

static void push_edit(EditVec *v, size_t start, size_t end, char *text)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->v = (Edit *)xrealloc(v->v, v->cap * sizeof(*v->v));
    }
    v->v[v->n].start = start;
    v->v[v->n].end = end;
    v->v[v->n].text = text;
    v->n++;
}

static char *pure_expr(const char *s, const char *op, Arg *a, size_t nargs)
{
    Buf b = {0};
    const char *A = s + a[1].start, *B = s + a[2].start, *SZ = s + a[3].start;
    size_t Alen = a[1].end - a[1].start, Blen = a[2].end - a[2].start;
    size_t Slen = a[3].end - a[3].start;
    if (!strcmp(op, "add") && nargs == 5) {
        buf_str(&b, "add32(");
        buf_add(&b, A, Alen);
        buf_str(&b, ", ");
        buf_add(&b, B, Blen);
        buf_str(&b, ", ");
        buf_add(&b, SZ, Slen);
        buf_str(&b, ")");
    } else if (!strcmp(op, "sub") && nargs == 5) {
        buf_str(&b, "sub32(");
        buf_add(&b, A, Alen);
        buf_str(&b, ", ");
        buf_add(&b, B, Blen);
        buf_str(&b, ", ");
        buf_add(&b, SZ, Slen);
        buf_str(&b, ")");
    } else if ((!strcmp(op, "adc") || !strcmp(op, "sbb")) && nargs == 5) {
        buf_str(&b, !strcmp(op, "adc") ? "adc32(c, " : "sbb32(c, ");
        buf_add(&b, A, Alen);
        buf_str(&b, ", ");
        buf_add(&b, B, Blen);
        buf_str(&b, ", ");
        buf_add(&b, SZ, Slen);
        buf_str(&b, ")");
    } else if ((!strcmp(op, "incs") || !strcmp(op, "decs")) && nargs == 4) {
        buf_str(&b, !strcmp(op, "incs") ? "inc32(" : "dec32(");
        buf_add(&b, A, Alen);
        buf_str(&b, ", ");
        buf_add(&b, SZ, Slen);
        buf_str(&b, ")");
    } else if (!strcmp(op, "neg") && nargs == 4) {
        buf_str(&b, "neg32(");
        buf_add(&b, A, Alen);
        buf_str(&b, ", ");
        buf_add(&b, SZ, Slen);
        buf_str(&b, ")");
    } else if (!strcmp(op, "logicz") && nargs == 4) {
        /* The result is already computed by the caller.  Keep the expression
         * (it may contain a volatile guest load) and drop only the flag
         * write. */
        buf_str(&b, "(");
        buf_add(&b, A, Alen);
        buf_str(&b, ")");
    } else {
        return NULL;
    }
    return b.p;
}

static int is_known_op(const char *s, size_t n)
{
    for (size_t i = 0; i < sizeof(k_ops) / sizeof(k_ops[0]); i++) {
        size_t l = strlen(k_ops[i]);
        if (n == l && memcmp(s, k_ops[i], l) == 0) return 1;
    }
    return 0;
}

/* Flags written by a full helper, minus AF.  INC/DEC leave CF alone. */
static unsigned full_mask_without_af(const char *op)
{
    if (!strcmp(op, "incs") || !strcmp(op, "decs")) return 0x2Eu;
    return 0x2Fu;
}

static int transform_file(const char *in, const char *out, Report *rep,
                          int quiet)
{
    FILE *f = fopen(in, "rb");
    long sz;
    char *text, *m;
    FuncSpan *funcs;
    size_t nfuncs = 0, n;
    EditVec ev = {0};
    int rc = 0;

    if (!f) {
        fprintf(stderr, "af_prune: cannot read %s\n", in);
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    text = (char *)xrealloc(NULL, (size_t)sz + 1);
    if (fread(text, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(text);
        return -1;
    }
    fclose(f);
    text[sz] = 0;
    n = (size_t)sz;

    m = mask_code(text, n);
    funcs = find_functions(m, n, &nfuncs);
    if (!nfuncs) {
        rep->errors++;
        if (!quiet) fprintf(stderr, "af_prune: %s: no lifted functions\n", in);
        free(m);
        free(funcs);
        free(text);
        return -1;
    }
    rep->functions += nfuncs;

    for (size_t fi = 0; fi < nfuncs; fi++) {
        size_t fs = funcs[fi].start;
        size_t fe = body_end(m, n, funcs[fi].end);
        size_t full = 0, red = 0, pure = 0;
        int has_pack = 0;

        for (size_t i = fs; i + 6 < fe; i++) {
            if (m[i] == 'e' && memcmp(m + i, "eflags_pack(", 12) == 0) {
                has_pack = 1;
                break;
            }
            /* The non-fused LAHF form reads CPU.af directly.  The lifter keeps
             * AF live there (af_visible), so a text pass that pruned it would
             * change the semantics; keep the function byte-identical. */
            if (m[i] == 'c' && memcmp(m + i, "c->af", 5) == 0) {
                has_pack = 1;
                break;
            }
        }
        if (has_pack) {
            rep->kept_functions++;
            buf_printf(&rep->kept_set, "%s\"%s\"",
                       rep->kept_set.n ? ", " : "", funcs[fi].va);
            continue;
        }

        for (size_t i = fs; i + 6 < fe; i++) {
            size_t j, op_start;
            if (m[i] != 'f' || memcmp(m + i, "flags_", 6) != 0) continue;
            if (i > 0 && is_word((unsigned char)m[i - 1])) continue;
            j = i + 6;
            op_start = j;
            while (j < fe && is_word((unsigned char)m[j])) j++;
            if (j == op_start || j >= fe || m[j] != '(') continue;
            if (j - op_start > 5 &&
                memcmp(m + j - 5, "_mask", 5) == 0 &&
                is_known_op(m + op_start, j - op_start - 5)) {
                char *op = xstrndup(m + op_start, j - op_start - 5);
                size_t open = j;
                size_t close = match_paren(m, fe, open);
                Arg args[8];
                size_t nargs;
                unsigned mask;
                if (close >= fe) {
                    rep->skipped_shape++;
                    free(op);
                    continue;
                }
                nargs = split_args(m, open, close, args, 8);
                if (nargs > 8) {
                    rep->skipped_shape++;
                    free(op);
                    continue;
                }
                for (size_t k = 0; k < nargs; k++) trim_arg(m, &args[k]);
                trim_arg(m, &args[nargs - 1]);
                if (!parse_mask_literal(m, args[nargs - 1], &mask)) {
                    rep->skipped_shape++;
                    free(op);
                    continue;
                }
                {
                    unsigned newmask = mask & ~AF_BIT;
                    if (newmask == mask) {
                        rep->unchanged++;
                    } else if (newmask == 0) {
                        char *expr = pure_expr(m, op, args, nargs);
                        if (!expr) {
                            rep->skipped_shape++;
                        } else {
                            push_edit(&ev, i, close + 1, expr);
                            pure++;
                        }
                    } else {
                        char lit[16];
                        snprintf(lit, sizeof lit, "0x%02Xu", newmask);
                        push_edit(&ev, args[nargs - 1].start,
                                  args[nargs - 1].end,
                                  xstrndup(lit, strlen(lit)));
                        red++;
                    }
                }
                free(op);
                i = close;
                continue;
            }
            if (is_known_op(m + op_start, j - op_start)) {
                char *op = xstrndup(m + op_start, j - op_start);
                if (!strcmp(op, "logicz")) {
                    /* Logic ops never write AF: nothing to prune. */
                    free(op);
                    continue;
                }
                {
                    size_t close = match_paren(m, fe, j);
                    char lit[24];
                    if (close >= fe) {
                        rep->skipped_shape++;
                        free(op);
                        continue;
                    }
                    snprintf(lit, sizeof lit, ", 0x%02Xu",
                             full_mask_without_af(op));
                    /* flags_add( -> flags_add_mask(..., 0x2Fu) */
                    push_edit(&ev, j, j, xstrndup("_mask", 5));
                    push_edit(&ev, close, close, xstrndup(lit, strlen(lit)));
                    full++;
                    i = close;
                }
                free(op);
            }
        }

        rep->full_rewritten += full;
        rep->masked_reduced += red;
        rep->masked_pure += pure;
        if (full || red || pure) {
            sha256_ctx sc;
            unsigned char dg[32];
            char hex[65];
            sha256_init(&sc);
            sha256_update(&sc, text + fs, fe - fs);
            sha256_final(&sc, dg);
            sha256_hex(dg, hex);
            rep->changed_functions++;
            buf_printf(&rep->change_set,
                       "%s{\"va\": \"%s\", \"full\": %zu, "
                       "\"masked_reduced\": %zu, \"masked_pure\": %zu, "
                       "\"sha256_before\": \"%s\"}",
                       rep->change_set.n ? ",\n        " : "", funcs[fi].va,
                       full, red, pure, hex);
        }
    }

    if (ev.n) {
        Buf outbuf = {0};
        size_t pos = 0;
        for (size_t k = 0; k < ev.n; k++) {
            if (ev.v[k].start < pos) {
                rep->errors++;
                if (!quiet)
                    fprintf(stderr, "af_prune: %s: overlapping edits\n", in);
                break;
            }
            buf_add(&outbuf, text + pos, ev.v[k].start - pos);
            buf_str(&outbuf, ev.v[k].text);
            pos = ev.v[k].end;
        }
        buf_add(&outbuf, text + pos, n - pos);
        if (rep->errors || write_all(out, outbuf.p, outbuf.n) != 0) rc = -1;
        free(outbuf.p);
    } else if (write_all(out, text, n) != 0) {
        rc = -1;
    }

    for (size_t k = 0; k < ev.n; k++) free(ev.v[k].text);
    free(ev.v);
    free(m);
    free(funcs);
    free(text);
    if (rc != 0 && !quiet) fprintf(stderr, "af_prune: %s: failed\n", in);
    return rc;
}

/* ---------------- self-test ---------------- */

static const char k_self_in[] =
    "void L_00000001(CPU *restrict c)\n"
    "{\n"
    "    c->esp = flags_add_mask(c, c->esp, 0x18u, 4, 0x10u);  /* add esp, 0x18 */\n"
    "    c->eax = flags_sub_mask(c, c->eax, c->ebx, 4, 0x11u); /* sub eax, ebx */\n"
    "    c->ecx = flags_adc_mask(c, c->ecx, rd32((c->edi)), 4, 0x10u); /* adc */\n"
    "    c->esi = flags_incs_mask(c, c->esi, 4, 0x12u);        /* inc esi */\n"
    "    flags_logicz_mask(c, c->edx & c->edx, 4, 0x20u);      /* test edx, edx */\n"
    "    c->ebx = flags_add(c, c->ebx, 0x4u, 4);               /* add ebx, 4 */\n"
    "    c->edx = flags_subb(c, c->edx, c->eax, 4);            /* unknown helper */\n"
    "}\n"
    "void L_00000002(CPU *restrict c)\n"
    "{\n"
    "    push32(c, eflags_pack(c));                            /* pushfd */\n"
    "    c->esp = flags_add_mask(c, c->esp, 0x18u, 4, 0x10u);  /* add esp, 0x18 */\n"
    "    c->esi = flags_incs(c, c->esi, 4);                    /* inc esi */\n"
    "}\n";

static int contains(const char *hay, const char *needle)
{
    return strstr(hay, needle) != NULL;
}

static int self_test(void)
{
    const char *tmpdir = getenv("TMPDIR");
    char in[512], out[512];
    Report rep = {0};
    int rc = 0;
    char *got = NULL;
    size_t got_n = 0;

    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    snprintf(in, sizeof in, "%s/af_prune_selftest_in.c", tmpdir);
    snprintf(out, sizeof out, "%s/af_prune_selftest_out.c", tmpdir);
    if (write_all(in, k_self_in, sizeof k_self_in - 1) != 0) {
        fprintf(stderr, "af_prune self-test: cannot write %s\n", in);
        return 1;
    }
    if (transform_file(in, out, &rep, 1) != 0) {
        fprintf(stderr, "af_prune self-test: transform failed\n");
        rc = 1;
    } else {
        FILE *g = fopen(out, "rb");
        long sz;
        if (!g || fseek(g, 0, SEEK_END) != 0 || (sz = ftell(g)) < 0 ||
            fseek(g, 0, SEEK_SET) != 0) {
            fprintf(stderr, "af_prune self-test: cannot read output\n");
            rc = 1;
        } else {
            got = (char *)xrealloc(NULL, (size_t)sz + 1);
            if (fread(got, 1, (size_t)sz, g) != (size_t)sz) rc = 1;
            got[sz] = 0;
            got_n = (size_t)sz;
        }
        if (g) fclose(g);
    }

    if (!rc) {
        const char *second = strstr(k_self_in, "void L_00000002");
        const char *second_out = strstr(got, "void L_00000002");
        if (!contains(got, "c->esp = add32(c->esp, 0x18u, 4);")) rc = 1;
        else if (!contains(got, "flags_sub_mask(c, c->eax, c->ebx, 4, 0x01u)"))
            rc = 1;
        else if (!contains(got, "adc32(c, c->ecx, rd32((c->edi)), 4)")) rc = 1;
        else if (!contains(got, "flags_incs_mask(c, c->esi, 4, 0x02u)")) rc = 1;
        else if (!contains(got, "flags_logicz_mask(c, c->edx & c->edx, 4, 0x20u)"))
            rc = 1;
        else if (!contains(got, "flags_add_mask(c, c->ebx, 0x4u, 4, 0x2Fu)"))
            rc = 1;
        else if (!contains(got, "flags_subb(c, c->edx, c->eax, 4)")) rc = 1;
        else if (!second || !second_out ||
                 strcmp(second, second_out) != 0) /* kept function intact */
            rc = 1;
        else {
            /* The pruned function must not keep a one-bit AF mask. */
            char first[512];
            size_t flen = second_out ? (size_t)(second_out - got) : 0;
            if (flen >= sizeof first) flen = sizeof first - 1;
            memcpy(first, got, flen);
            first[flen] = 0;
            if (contains(first, "0x10u")) rc = 1;
        }
        if (!rc && rep.kept_functions != 1) rc = 1;
        if (!rc && (rep.full_rewritten != 1 || rep.masked_reduced != 2 ||
                    rep.masked_pure != 2 || rep.unchanged != 1))
            rc = 1;
        if (!rc && (rep.errors != 0 || rep.skipped_shape != 0)) rc = 1;
        if (rc) {
            fprintf(stderr,
                    "af_prune self-test: mismatch (kept=%zu full=%zu red=%zu "
                    "pure=%zu errors=%zu skipped=%zu)\n",
                    rep.kept_functions, rep.full_rewritten, rep.masked_reduced,
                    rep.masked_pure, rep.errors, rep.skipped_shape);
            if (got) fprintf(stderr, "--- got ---\n%s\n", got);
        }
    }
    (void)got_n;
    free(got);
    remove(in);
    remove(out);
    free(rep.change_set.p);
    free(rep.kept_set.p);
    if (!rc) printf("af_prune: self-test ok\n");
    return rc;
}

static void usage(void)
{
    fputs("usage: af_prune --lift IN --out OUT [--json REPORT] [--quiet]\n"
          "       af_prune --lift IN --out OUT --verify [--json REPORT]\n"
          "       af_prune --self-test\n"
          "  --verify  fail when any helper would change: the lifter must\n"
          "            already emit AF-free masks (CP-1b, liftcore.c)\n",
          stderr);
}

static void write_report(const char *path, const Report *r)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("af_prune: cannot write %s", path);
    fprintf(f,
            "{\n  \"schema\": 1,\n  \"pass\": \"af_prune\",\n"
            "  \"totals\": {\n"
            "      \"errors\": %zu,\n      \"functions\": %zu,\n"
            "      \"kept_functions\": %zu,\n"
            "      \"changed_functions\": %zu,\n"
            "      \"full_rewritten\": %zu,\n"
            "      \"masked_reduced\": %zu,\n"
            "      \"masked_pure\": %zu,\n"
            "      \"unchanged\": %zu,\n"
            "      \"skipped_shape\": %zu\n  },\n",
            r->errors, r->functions, r->kept_functions, r->changed_functions,
            r->full_rewritten, r->masked_reduced, r->masked_pure, r->unchanged,
            r->skipped_shape);
    fprintf(f, "  \"kept_functions\": [%s],\n",
            r->kept_set.p ? r->kept_set.p : "");
    fprintf(f, "  \"change_set\": [\n        %s\n  ]\n}\n",
            r->change_set.p ? r->change_set.p : "");
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL, *json = NULL;
    int quiet = 0;
    int verify = 0;
    Report rep = {0};

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--self-test")) return self_test();
        else if (!strcmp(argv[i], "--lift") && i + 1 < argc) in = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--json") && i + 1 < argc) json = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!strcmp(argv[i], "--verify")) verify = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    if (!in || !out) {
        usage();
        return 2;
    }
    if (transform_file(in, out, &rep, quiet) != 0) return 1;
    if (json) write_report(json, &rep);
    if (!quiet)
        printf("af_prune: functions=%zu kept=%zu full=%zu reduced=%zu "
               "pure=%zu unchanged=%zu skipped=%zu errors=%zu\n",
               rep.functions, rep.kept_functions, rep.full_rewritten,
               rep.masked_reduced, rep.masked_pure, rep.unchanged,
               rep.skipped_shape, rep.errors);
    if (verify && rep.changed_functions != 0)
        fprintf(stderr, "af_prune: verify FAIL: %zu function(s) still carry AF\n",
                rep.changed_functions);
    free(rep.change_set.p);
    free(rep.kept_set.p);
    if (rep.errors) return 1;
    if (verify && rep.changed_functions != 0) return 1;
    return 0;
}

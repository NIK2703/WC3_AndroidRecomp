/* hot_opt.c - allowlisted Q1/Q2/Q3/Q5 rewrites for L_6F1BB6F0.
 *
 * This is a build-time transform over the already lifted and already patched
 * C.  It is deliberately not a census: every rewrite is a pinned exact
 * template keyed by a guest address, and a missing, changed or duplicated
 * template fails the stage.  The corpus is never edited in place.
 *
 * Modes:
 *   q1a  L_6F1B7B40: replace full VS_LOAD/VS_PUSH/VS_FLUSH with fpush().
 *   q1b  L_6F1BB6F0: fold the two `fld1; fmul` groups through the x87
 *        helpers; non-normal operands keep the exact software multiply.
 *   q3   L_6F1BB6F0: collapse the register-only L_6F78EA10 wrapper at its
 *        two hot call sites.  The wrapper itself stays in the corpus; each
 *        site gets a block-scope prototype because L_6F78EA3B can live in a
 *        different generated chunk.
 *   q5   L_6F1BB6F0: replace the signed-fixup unsigned conversion with one
 *        direct uint32-to-float conversion; the no-flags shift result is
 *        dead and the upper lanes are zeroed exactly as before.
 *   q2   L_6F1BB6F0: drop the two push-ECX stores that the next instruction
 *        overwrites before any read.  ESP and the observable overwrite stay.
 *        Precondition: identity guest stack, STACK_BASE(c)==0 (the product and
 *        headless targets); Q2 is opt-in because a concurrent observer of the
 *        private stack slot would see the removed intermediate write.
 *
 * The transformation order is q1a, q1b, q3, q5, q2.  Q1b runs before Q2 so
 * the Q2 patterns still see the original stack stores.
 *
 * Usage:
 *   hot_opt --inputs FILE --out-dir DIR --modes q1a,q1b,q3,q5,q2 \
 *           --report REPORT.json [--quiet]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

typedef struct {
    const char *mode;
    const char *name;
    const char *needle;
    const char *replacement;
    int applied;
    int duplicate;
} Site;

typedef struct {
    size_t inputs;
    size_t files_rewritten;
    int applied;
    int failed;
    size_t q1g;
    size_t q3g_wrappers;
    size_t q3g;
    size_t q5g;
} Stats;

static int mode_q1a, mode_q1b, mode_q2, mode_q3, mode_q5;
static int mode_q1g, mode_q3g, mode_q5g;

#define MAX_WRAPPERS 4096
typedef struct {
    char name[16];
    char target[16];
    char setup[768];
} Wrapper;
static Wrapper wrappers[MAX_WRAPPERS];
static size_t wrapper_count;

static void die(const char *what) {
    fprintf(stderr, "hot_opt: %s\n", what);
    exit(2);
}

static char *read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    char *p;
    long n;
    if (!f) {
        fprintf(stderr, "hot_opt: cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) die("fseek failed");
    n = ftell(f);
    if (n < 0) die("ftell failed");
    if (fseek(f, 0, SEEK_SET) != 0) die("fseek failed");
    p = (char *)malloc((size_t)n + 1);
    if (!p) die("out of memory");
    if (n && fread(p, 1, (size_t)n, f) != (size_t)n) die("read failed");
    fclose(f);
    p[n] = 0;
    *len_out = (size_t)n;
    return p;
}

static int write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "hot_opt: cannot write %s\n", path);
        return 0;
    }
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        fprintf(stderr, "hot_opt: write failed for %s\n", path);
        return 0;
    }
    fclose(f);
    return 1;
}

static const char *base_name(const char *path) {
    const char *p = path;
    const char *base = path;
    for (; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static size_t count_sub(const char *text, const char *needle) {
    size_t n = 0;
    const char *p = text;
    const size_t nl = strlen(needle);
    if (!nl) return 0;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += nl;
    }
    return n;
}

/* Replace exactly one occurrence.  Returns 1 on rewrite, 0 on no match,
 * -1 on duplicate or allocation failure. */
static int replace_once(char **text, const Site *site) {
    char *s = *text;
    const char *hit = strstr(s, site->needle);
    const size_t nl = strlen(site->needle);
    const size_t rl = strlen(site->replacement);
    const size_t sl = strlen(s);
    char *out;
    size_t prefix;
    if (!hit) return 0;
    if (count_sub(s, site->needle) != 1) return -1;
    prefix = (size_t)(hit - s);
    out = (char *)malloc(sl - nl + rl + 1);
    if (!out) return -1;
    memcpy(out, s, prefix);
    memcpy(out + prefix, site->replacement, rl);
    memcpy(out + prefix + rl, hit + nl, sl - prefix - nl + 1);
    free(s);
    *text = out;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Generalized passes.  These are not address-pinned: they accept only exact
 * generated-C templates with explicit structural preconditions.  A zero match
 * is reported but is not a build failure; the eight pinned sites above remain
 * the regression gate. */

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
    size_t need = b->n + extra + 1;
    size_t cap;
    if (need <= b->cap) return;
    cap = b->cap ? b->cap : 4096;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) die("buffer overflow");
        cap *= 2;
    }
    b->p = (char *)realloc(b->p, cap);
    if (!b->p) die("out of memory");
    b->cap = cap;
}

static void buf_add(Buf *b, const char *s, size_t n) {
    buf_reserve(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_adds(Buf *b, const char *s) {
    buf_add(b, s, strlen(s));
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    char tmp[4096];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tmp)) die("formatted line is too long");
    buf_add(b, tmp, (size_t)n);
}

static int is_gpr(const char *r) {
    static const char *const names[] = {
        "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"
    };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(r, names[i]) == 0) return 1;
    return 0;
}

/* Remove a trailing generated comment and surrounding whitespace. */
static int trim_stmt(const char *start, size_t len, char *out, size_t cap) {
    const char *end = start + len;
    const char *p;
    for (p = start; p + 1 < end; p++) {
        if (p[0] == '/' && (p[1] == '*' || p[1] == '/')) {
            end = p;
            break;
        }
    }
    while (start < end && isspace((unsigned char)*start)) start++;
    while (end > start && isspace((unsigned char)end[-1])) end--;
    if ((size_t)(end - start) >= cap) return 0;
    memcpy(out, start, (size_t)(end - start));
    out[end - start] = 0;
    return 1;
}

typedef struct {
    const char *start;       /* first byte of "void" */
    const char *name;        /* "L_..." */
    size_t name_len;
    const char *body_start;  /* just after '{' */
    const char *body_end;    /* at '}' */
    const char *end;         /* just after '}' */
} FuncRef;

/* Find the next generated function definition, skipping forward prototypes. */
static int next_function(const char *text, size_t *pos, FuncRef *f) {
    const char *p = text + *pos;
    while ((p = strstr(p, "void L_")) != NULL) {
        const char *header_end;
        const char *sig;
        const char *tail;
        const char *name;
        const char *q;
        const char *b;
        const char *r;
        int depth = 1;
        int state = 0; /* 0 normal, 1 block comment, 2 line comment, 3 string, 4 char */

        if (p != text && p[-1] != '\n') {
            p += 7;
            continue;
        }
        name = p + 5;
        q = name + 2; /* skip the fixed L_ prefix */
        while (isxdigit((unsigned char)*q) || *q == '_') q++;
        if (q == name + 2) {
            p += 7;
            continue;
        }
        header_end = strchr(p, '\n');
        if (!header_end) return 0;
        sig = strstr(p, "(CPU *restrict c)");
        if (!sig || sig >= header_end) {
            p = header_end + 1;
            continue;
        }
        tail = sig + strlen("(CPU *restrict c)");
        while (tail < header_end &&
               (*tail == ' ' || *tail == '\t' || *tail == '\r')) tail++;
        if (tail != header_end) {
            p = header_end + 1;
            continue;
        }
        b = header_end;
        while (*b == '\n' || *b == '\r' || *b == ' ' || *b == '\t') b++;
        if (*b != '{') {
            p = header_end + 1;
            continue;
        }
        for (r = b + 1; *r; r++) {
            if (state == 1) {
                if (r[0] == '*' && r[1] == '/') { state = 0; r++; }
                continue;
            }
            if (state == 2) {
                if (*r == '\n') state = 0;
                continue;
            }
            if (state == 3) {
                if (*r == '\\' && r[1]) { r++; continue; }
                if (*r == '"') state = 0;
                continue;
            }
            if (state == 4) {
                if (*r == '\\' && r[1]) { r++; continue; }
                if (*r == '\'') state = 0;
                continue;
            }
            if (r[0] == '/' && r[1] == '*') { state = 1; r++; continue; }
            if (r[0] == '/' && r[1] == '/') { state = 2; r++; continue; }
            if (*r == '"') { state = 3; continue; }
            if (*r == '\'') { state = 4; continue; }
            if (*r == '{') depth++;
            else if (*r == '}') {
                depth--;
                if (depth == 0) {
                    f->start = p;
                    f->name = name;
                    f->name_len = (size_t)(q - name);
                    f->body_start = b + 1;
                    f->body_end = r;
                    f->end = r + 1;
                    *pos = (size_t)(f->end - text);
                    return 1;
                }
            }
        }
        return 0;
    }
    return 0;
}

/* Match the exact constant-fld leaf helper and extract the x87_ld_f32(...)
 * expression.  Any extra local, statement or a different VS_FLUSH index is
 * rejected. */
static int match_q1g(const FuncRef *f, char *expr, size_t expr_cap) {
    char lines[6][512];
    int n = 0;
    const char *p = f->body_start;
    const char *line3;
    const char *arg;
    const char *end;
    int depth;
    size_t elen;

    while (p < f->body_end) {
        const char *nl = memchr(p, '\n', (size_t)(f->body_end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(f->body_end - p);
        char tmp[512];
        if (trim_stmt(p, len, tmp, sizeof(tmp)) && tmp[0]) {
            if (n >= 5) return 0;
            snprintf(lines[n], sizeof(lines[n]), "%s", tmp);
            n++;
        }
        p = nl ? nl + 1 : f->body_end;
    }
    if (n != 5) return 0;
    if (strcmp(lines[0], "double st[8]; int x87_base; uint16_t x87_tag;") != 0) return 0;
    if (strcmp(lines[1], "VS_LOAD(c, st, x87_tag, x87_base);") != 0) return 0;
    if (strncmp(lines[2], "VS_PUSH(c, st, x87_tag, 0, ", 27) != 0) return 0;
    if (strcmp(lines[3], "VS_FLUSH(c, st, x87_tag, x87_base, 7);") != 0) return 0;
    if (strcmp(lines[4], "c->esp += 4; return;") != 0) return 0;

    line3 = lines[2] + 27;
    if (strncmp(line3, "x87_ld_f32(", 11) != 0) return 0;
    arg = line3;
    depth = 0;
    end = NULL;
    for (p = arg; *p; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') {
            depth--;
            if (depth == 0) { end = p + 1; break; }
        }
    }
    if (!end) return 0;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] != ')' || p[1] != ';') return 0;
    elen = (size_t)(end - arg);
    if (elen >= expr_cap) return 0;
    memcpy(expr, arg, elen);
    expr[elen] = 0;
    return 1;
}

static int apply_q1g(char **text, Stats *st) {
    const char *s = *text;
    size_t pos = 0;
    size_t copied = 0;
    Buf out;
    FuncRef f;
    int changed = 0;
    memset(&out, 0, sizeof(out));
    while (next_function(s, &pos, &f)) {
        char expr[256];
        if (match_q1g(&f, expr, sizeof(expr))) {
            buf_add(&out, s + copied, (size_t)(f.start - (s + copied)));
            buf_printf(&out,
                       "void %.*s(CPU *restrict c)\n"
                       "{\n"
                       "    fpush(c, %s);                       /* Q1g: leaf constant fld */\n"
                       "    c->esp += 4; return;\n"
                       "}",
                       (int)f.name_len, f.name, expr);
            copied = (size_t)(f.end - s);
            st->q1g++;
            changed = 1;
        }
    }
    if (!changed) {
        free(out.p);
        return 0;
    }
    buf_add(&out, s + copied, strlen(s + copied));
    free(*text);
    *text = out.p;
    return 1;
}

static const char *const q1a_needle =
    "void L_6F1B7B40(CPU *restrict c)\n"
    "{\n"
    "    double st[8]; int x87_base; uint16_t x87_tag;\n"
    "    VS_LOAD(c, st, x87_tag, x87_base);\n"
    "    VS_PUSH(c, st, x87_tag, 0, x87_ld_f32((GVA(0x6FCE4A38))));   /* 6F1B7B40: fld dword ptr [0x6fce4a38] */\n"
    "    VS_FLUSH(c, st, x87_tag, x87_base, 7);\n"
    "    c->esp += 4; return;                                         /* 6F1B7B46: ret  */\n"
    "}\n";

static const char *const q1a_repl =
    "void L_6F1B7B40(CPU *restrict c)\n"
    "{\n"
    "    fpush(c, x87_ld_f32(GVA(0x6FCE4A38)));                       /* Q1a: fld dword ptr [0x6fce4a38] */\n"
    "    c->esp += 4; return;                                         /* 6F1B7B46: ret  */\n"
    "}\n";

static const char *const q1b_group1_needle =
    "    c->esp -= 4; WC3_DIRECT_CALL_BARE(L_6F1B7B40, c);            /* 6F1BB74F: call 0x6f1b7b40 */\n"
    "    esp = c->esp;\n"
    "    VS_LOAD(c, st, x87_tag, x87_base);\n"
    "    VS_FST(st, 0, 0) = x87_mul(c, VS_FST(st, 0, 0), x87_ld_f32((c->esi + 0x000000A8u))); /* 6F1BB754: fmul dword ptr [esi + 0xa8] */\n"
    "    x87_st_f32(c, (c->ebp + 0xFFFFFFFCu), VS_FST(st, 0, 0)); VS_POP(c, x87_tag, 0); /* 6F1BB75A: fstp dword ptr [ebp - 4] */\n"
    "    sse_load_ss(&c->xmm[0], rdss((c->ebp + 0xFFFFFFFCu)));       /* 6F1BB75D: movss xmm0, dword ptr [ebp - 4] */\n"
    "    VS_FLUSH(c, st, x87_tag, x87_base, 1);\n";

static const char *const q1b_group1_repl =
    "    /* Q1b: fld1; fmul 1.0 folded; non-normal operands use x87_mul. */\n"
    "    esp = c->esp;\n"
    "    x87_fld1_mul_f32_store_pop(c, (c->esi + 0x000000A8u), (c->ebp + 0xFFFFFFFCu)); /* 6F1BB74F: fld1; fmul; fstp [ebp-4] */\n"
    "    sse_load_ss(&c->xmm[0], rdss((c->ebp + 0xFFFFFFFCu)));       /* 6F1BB75D: movss xmm0, dword ptr [ebp - 4] */\n";

static const char *const q1b_group2_needle =
    "    c->esp = esp;\n"
    "    c->esp -= 4; WC3_DIRECT_CALL_BARE(L_6F1B7B40, c);            /* 6F1BB7F9: call 0x6f1b7b40 */\n"
    "    esp = c->esp;\n"
    "    sse_load_ss(&_wc3_xmm_local[0], rdss((c->esi + 0x000000A8u)));       /* 6F1BB7FE: movss xmm0, dword ptr [esi + 0xa8] */\n"
    "    _wc3_xmm_local[0].f32[0] = _wc3_xmm_local[0].f32[0] * rdss((c->ebp + 0x00000008u)); /* 6F1BB806: mulss xmm0, dword ptr [ebp + 8] */\n"
    "    wrss((c->ebp + 0xFFFFFFFCu), _wc3_xmm_local[0].f32[0]);              /* 6F1BB80B: movss dword ptr [ebp - 4], xmm0 */\n"
    "    VS_LOAD(c, st, x87_tag, x87_base);\n"
    "    VS_FST(st, 0, 0) = x87_mul(c, VS_FST(st, 0, 0), x87_ld_f32((c->ebp + 0xFFFFFFFCu))); /* 6F1BB810: fmul dword ptr [ebp - 4] */\n"
    "    VS_FST(st, 0, 0) = x87_add(c, VS_FST(st, 0, 0), x87_ld_f32((c->esi + 0x00000008u))); /* 6F1BB813: fadd dword ptr [esi + 8] */\n"
    "    x87_st_f32(c, (c->ebp + 0xFFFFFFFCu), VS_FST(st, 0, 0)); VS_POP(c, x87_tag, 0); /* 6F1BB816: fstp dword ptr [ebp - 4] */\n"
    "    _wc3_xmm_local[0].f32[0] = rdss((c->ebp + 0xFFFFFFFCu));       /* 6F1BB819: movss xmm0, dword ptr [ebp - 4] */\n"
    "    wrss((c->esi + 0x00000008u), _wc3_xmm_local[0].f32[0]);              /* 6F1BB81E: movss dword ptr [esi + 8], xmm0 */\n"
    "    VS_FLUSH(c, st, x87_tag, x87_base, 1);\n";

static const char *const q1b_group2_repl =
    "    c->esp = esp;\n"
    "    sse_load_ss(&_wc3_xmm_local[0], rdss((c->esi + 0x000000A8u)));       /* 6F1BB7FE: movss xmm0, dword ptr [esi + 0xa8] */\n"
    "    _wc3_xmm_local[0].f32[0] = _wc3_xmm_local[0].f32[0] * rdss((c->ebp + 0x00000008u)); /* 6F1BB806: mulss xmm0, dword ptr [ebp + 8] */\n"
    "    wrss((c->ebp + 0xFFFFFFFCu), _wc3_xmm_local[0].f32[0]);              /* 6F1BB80B: movss dword ptr [ebp - 4], xmm0 */\n"
    "    /* Q1b: the fld1 push is moved after the SSE write, where the fmul reads [ebp-4]. */\n"
    "    x87_fld1_mul_f32_add_f32_store_pop(c, (c->ebp + 0xFFFFFFFCu), (c->esi + 0x00000008u), (c->ebp + 0xFFFFFFFCu)); /* 6F1BB80F: fld1; fmul; fadd; fstp */\n"
    "    _wc3_xmm_local[0].f32[0] = rdss((c->ebp + 0xFFFFFFFCu));       /* 6F1BB819: movss xmm0, dword ptr [ebp - 4] */\n"
    "    wrss((c->esi + 0x00000008u), _wc3_xmm_local[0].f32[0]);              /* 6F1BB81E: movss dword ptr [esi + 8], xmm0 */\n";

static const char *const q3_site1_needle =
    "    push32(c, 0x6F1BB767u); WC3_DIRECT_CALL_CLEAN_ALWAYS(L_6F78EA10, c);            /* 6F1BB762: call 0x6f78ea10 */\n";

static const char *const q3_site1_repl =
    "    extern void L_6F78EA3B(CPU *c);   /* cross-chunk target */\n"
    "    c->ecx = 0x1u;\n"
    "    sse_load_sd(&c->xmm[5], rdsd((GVA(0x6FB880E8))));\n"
    "    push32(c, 0x6F1BB767u);\n"
    "    WC3_DIRECT_CALL_COLLAPSED_TAIL(L_6F78EA3B, c);                         /* 6F1BB762: collapsed L_6F78EA10 -> L_6F78EA3B */\n";

static const char *const q3_site2_needle =
    "    push32(c, 0x6F1BB828u); WC3_DIRECT_CALL_CLEAN_ALWAYS(L_6F78EA10, c);            /* 6F1BB823: call 0x6f78ea10 */\n";

static const char *const q3_site2_repl =
    "    extern void L_6F78EA3B(CPU *c);   /* cross-chunk target */\n"
    "    c->ecx = 0x1u;\n"
    "    sse_load_sd(&c->xmm[5], rdsd((GVA(0x6FB880E8))));\n"
    "    push32(c, 0x6F1BB828u);\n"
    "    WC3_DIRECT_CALL_COLLAPSED_TAIL(L_6F78EA3B, c);                         /* 6F1BB823: collapsed L_6F78EA10 -> L_6F78EA3B */\n";

static const char *const q5_needle =
    "    sse_load_ss(&c->xmm[1], rdss((c->esi + 0x00000008u)));       /* 6F1BB88A: movss xmm1, dword ptr [esi + 8] */\n"
    "    c->xmm[0].u64[0] = c->ebx; c->xmm[0].u64[1] = 0;             /* 6F1BB88F: movd xmm0, ebx */\n"
    "    { XMM _s = c->xmm[0]; c->xmm[0].f64[0] = (double)_s.i32[0]; c->xmm[0].f64[1] = (double)_s.i32[1]; } /* 6F1BB893: cvtdq2pd xmm0, xmm0 */\n"
    "    _wc3_xmm_local[0].f64[0] = c->xmm[0].f64[0];\n"
    "    c->ebx = op_shr_nf(c->ebx, 0x1Fu, 4);                        /* 6F1BB897: shr ebx, 0x1f */\n"
    "    _wc3_xmm_local[0].f64[0] = _wc3_xmm_local[0].f64[0] + rdsd((c->ebx*8 + GVA(0x6FBE39B0))); /* 6F1BB89A: addsd xmm0, qword ptr [ebx*8 + 0x6fbe39b0] */\n"
    "    c->ebx = (uint32_t)(WC3_POP_ESP(c, esp));                               /* 6F1BB8A3: pop ebx */\n"
    "    c->xmm[0].f64[0] = _wc3_xmm_local[0].f64[0];\n"
    "    { XMM _s = c->xmm[0]; c->xmm[0].f32[0] = (float)_s.f64[0]; c->xmm[0].f32[1] = (float)_s.f64[1]; c->xmm[0].i32[2] = 0; c->xmm[0].i32[3] = 0; } /* 6F1BB8A4: cvtpd2ps xmm0, xmm0 */\n"
    "    _wc3_xmm_local[1].f32[0] = c->xmm[1].f32[0];\n"
    "    _wc3_xmm_local[1].f32[0] = _wc3_xmm_local[1].f32[0] - c->xmm[0].f32[0];      /* 6F1BB8A8: subss xmm1, xmm0 */\n"
    "    wrss((c->esi + 0x00000008u), _wc3_xmm_local[1].f32[0]);              /* 6F1BB8AC: movss dword ptr [esi + 8], xmm1 */\n"
    "    c->xmm[1].f32[0] = _wc3_xmm_local[1].f32[0];\n";

static const char *const q5_repl =
    "    sse_load_ss(&c->xmm[1], rdss((c->esi + 0x00000008u)));       /* 6F1BB88A: movss xmm1, dword ptr [esi + 8] */\n"
    "    c->xmm[0].f32[0] = (float)(uint32_t)c->ebx;                  /* Q5: unsigned ucvtf, no signed fixup */\n"
    "    /* op_shr_nf(ebx,31) touched no flags and only indexed the 2^32 table. */\n"
    "    c->xmm[0].f32[1] = 0.0f;\n"
    "    c->xmm[0].u64[1] = 0;\n"
    "    c->ebx = (uint32_t)(WC3_POP_ESP(c, esp));                   /* 6F1BB8A3: pop ebx */\n"
    "    c->xmm[1].f32[0] = c->xmm[1].f32[0] - c->xmm[0].f32[0];      /* 6F1BB8A8: subss xmm1, xmm0 */\n"
    "    wrss((c->esi + 0x00000008u), c->xmm[1].f32[0]);              /* 6F1BB8AC: movss dword ptr [esi + 8], xmm1 */\n";

static const char *const q2a_needle =
    "    { esp -= 4u; wr32(STACK_BASE(c) + esp, (c->ecx)); };                                           /* 6F1BB795: push ecx */\n"
    "    wr32((esp), 0x0u);                                        /* 6F1BB796: mov dword ptr [esp], 0 */\n";

static const char *const q2a_repl =
    "    esp -= 4u;                                                /* 6F1BB795: push ecx slot; stored value is dead */\n"
    "    wr32((esp), 0x0u);                                        /* 6F1BB796: mov dword ptr [esp], 0 */\n";

static const char *const q2b_needle =
    "    { esp -= 4u; wr32(STACK_BASE(c) + esp, (c->ecx)); };                                           /* 6F1BB85A: push ecx */\n"
    "    wrss((esp), c->xmm[0].f32[0]);                            /* 6F1BB85B: movss dword ptr [esp], xmm0 */\n";

static const char *const q2b_repl =
    "    esp -= 4u;                                                /* 6F1BB85A: push ecx slot; stored value is dead */\n"
    "    wrss((esp), c->xmm[0].f32[0]);                            /* 6F1BB85B: movss dword ptr [esp], xmm0 */\n";

/* ------------------------------------------------------------------------- */
/* Q3g: collapse pure register/XMM tail wrappers at their CLEAN_ALWAYS call
 * sites.  Only an exact three-statement wrapper body is accepted.  The call
 * site's own prefix (push32 and any XMM stores) stays in place, so the wrapper
 * body is inserted exactly where the call used to execute. */

static Wrapper *wrapper_find(const char *name) {
    size_t i;
    for (i = 0; i < wrapper_count; i++)
        if (strcmp(wrappers[i].name, name) == 0) return &wrappers[i];
    return NULL;
}

static void wrapper_add(const Wrapper *w) {
    Wrapper *old = wrapper_find(w->name);
    if (old) {
        if (strcmp(old->target, w->target) != 0 ||
            strcmp(old->setup, w->setup) != 0)
            die("conflicting Q3g wrapper definitions");
        return;
    }
    if (wrapper_count >= MAX_WRAPPERS) die("too many Q3g wrappers");
    wrappers[wrapper_count++] = *w;
}

static int match_wrapper(const FuncRef *f, Wrapper *w) {
    char lines[4][768];
    int n = 0;
    const char *p = f->body_start;
    char reg[16], value[512], target[16];
    const char *q;
    const char *comma;
    size_t target_len;

    memset(w, 0, sizeof(*w));
    while (p < f->body_end) {
        const char *nl = memchr(p, '\n', (size_t)(f->body_end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(f->body_end - p);
        char tmp[768];
        if (trim_stmt(p, len, tmp, sizeof(tmp)) && tmp[0]) {
            if (n >= 3) return 0;
            snprintf(lines[n], sizeof(lines[n]), "%s", tmp);
            n++;
        }
        p = nl ? nl + 1 : f->body_end;
    }
    if (n != 3) return 0;

    if (sscanf(lines[0], "c->%15[a-z0-9] = %511[^;];", reg, value) != 2)
        return 0;
    if (!is_gpr(reg)) return 0;
    if (strlen(lines[0]) >= 700) return 0;

    q = lines[1];
    if (strncmp(q, "sse_load_sd(&c->xmm[", 20) == 0) {
        q += 20;
    } else if (strncmp(q, "sse_load_ss(&c->xmm[", 20) == 0) {
        q += 20;
    } else {
        return 0;
    }
    {
        char *endp = NULL;
        unsigned idx = (unsigned)strtoul(q, &endp, 10);
        if (!endp || *endp != ']' || idx > 7) return 0;
        if (strncmp(endp + 1, ", rdsd(", 7) != 0 &&
            strncmp(endp + 1, ", rdss(", 7) != 0) return 0;
        if (lines[1][strlen(lines[1]) - 1] != ';') return 0;
    }

    q = lines[2];
    if (strncmp(q, "WC3_DIRECT_TAIL(", 16) != 0) return 0;
    q += 16;
    comma = strchr(q, ',');
    if (!comma) return 0;
    target_len = (size_t)(comma - q);
    if (target_len == 0 || target_len >= sizeof(target)) return 0;
    memcpy(target, q, target_len);
    target[target_len] = 0;
    if (strncmp(target, "L_", 2) != 0) return 0;
    if (strcmp(comma, ", c); return;") != 0) return 0;

    if (f->name_len >= sizeof(w->name)) return 0;
    memcpy(w->name, f->name, f->name_len);
    w->name[f->name_len] = 0;
    snprintf(w->target, sizeof(w->target), "%s", target);
    if (snprintf(w->setup, sizeof(w->setup), "%s %s", lines[0], lines[1]) >=
        (int)sizeof(w->setup))
        return 0;
    return 1;
}

static void scan_wrappers(char **paths, size_t count, Stats *st) {
    size_t i;
    for (i = 0; i < count; i++) {
        size_t len = 0;
        char *text = read_file(paths[i], &len);
        size_t pos = 0;
        FuncRef f;
        Wrapper w;
        if (!text) die("cannot read input while scanning Q3g wrappers");
        while (next_function(text, &pos, &f))
            if (match_wrapper(&f, &w)) wrapper_add(&w);
        free(text);
    }
    st->q3g_wrappers = wrapper_count;
}

static int has_control_before(const char *line, const char *macro) {
    const char *p;
    for (p = line; p < macro; p++) {
        if (strncmp(p, "if (", 4) == 0 || strncmp(p, "for (", 5) == 0 ||
            strncmp(p, "while (", 7) == 0 || strncmp(p, "switch (", 8) == 0 ||
            strncmp(p, "else", 4) == 0 || strncmp(p, "case", 4) == 0 ||
            strncmp(p, "default", 7) == 0)
            return 1;
    }
    return 0;
}

static int proto_add(char protos[][16], size_t *count, const char *name) {
    size_t i;
    for (i = 0; i < *count; i++)
        if (strcmp(protos[i], name) == 0) return 1;
    if (*count >= 256 || strlen(name) >= 16) return 0;
    snprintf(protos[*count], 16, "%s", name);
    (*count)++;
    return 1;
}

static int apply_q3g(char **text, Stats *st) {
    const char *s = *text;
    const char *line = s;
    Buf out;
    char protos[256][16];
    size_t proto_count = 0;
    int changed = 0;
    memset(&out, 0, sizeof(out));

    while (*line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char linebuf[32768];
        const char *macro;
        const char *name_start;
        const char *comma;
        const char *macro_end;
        Wrapper *w;
        char name[16];
        size_t name_len;

        if (len + 1 > sizeof(linebuf)) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        memcpy(linebuf, line, len);
        linebuf[len] = 0;
        macro = strstr(linebuf, "WC3_DIRECT_CALL_CLEAN_ALWAYS(");
        if (!macro || strstr(macro + 1, "WC3_DIRECT_CALL_CLEAN_ALWAYS(") != NULL) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        if (!strstr(linebuf, "push32(c,") || has_control_before(linebuf, macro)) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        name_start = macro + strlen("WC3_DIRECT_CALL_CLEAN_ALWAYS(");
        comma = strchr(name_start, ',');
        if (!comma) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        name_len = (size_t)(comma - name_start);
        if (name_len == 0 || name_len >= sizeof(name)) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        memcpy(name, name_start, name_len);
        name[name_len] = 0;
        w = wrapper_find(name);
        macro_end = strstr(macro, ");");
        if (!w || !macro_end || !proto_add(protos, &proto_count, w->target)) {
            buf_add(&out, line, len);
            if (nl) buf_adds(&out, "\n");
            line = nl ? nl + 1 : line + len;
            continue;
        }
        buf_add(&out, linebuf, (size_t)(macro - linebuf));
        buf_adds(&out, w->setup);
        buf_printf(&out, " WC3_DIRECT_CALL_COLLAPSED_TAIL(%s, c);", w->target);
        buf_adds(&out, macro_end + 2); /* original comment tail */
        if (nl) buf_adds(&out, "\n");
        changed = 1;
        st->q3g++;
        line = nl ? nl + 1 : line + len;
    }

    if (!changed) {
        free(out.p);
        return 0;
    }
    {
        Buf final;
        size_t insert = 0;
        const char *hit = strstr(out.p, "void L_");
        if (hit && (hit == out.p || hit[-1] == '\n'))
            insert = (size_t)(hit - out.p);
        memset(&final, 0, sizeof(final));
        buf_add(&final, out.p, insert);
        for (size_t i = 0; i < proto_count; i++)
            buf_printf(&final, "extern void %s(CPU *c);\n", protos[i]);
        buf_adds(&final, out.p + insert);
        free(out.p);
        free(*text);
        *text = final.p;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Q5g: the local-XMM form of the signed unsigned-conversion fixup.  The
 * original cvtdq2pd+table sequence is replaced by one uint32-to-double
 * conversion.  The following shift stays in place, so the guest register and
 * the no-flags result keep their exact values. */

static int match_q5g(const char *a, const char *b, const char *c,
                     const char *d, unsigned *idx_out, char *reg_out,
                     size_t reg_cap) {
    unsigned k = 0, k2 = 0;
    char reg[16];
    char expect[1024];
    if (sscanf(a,
               "_wc3_xmm_local[%u].u64[0] = c->%15[a-z0-9]; "
               "_wc3_xmm_local[%u].u64[1] = 0;",
               &k, reg, &k2) != 3)
        return 0;
    if (k > 7 || k != k2 || !is_gpr(reg)) return 0;

    snprintf(expect, sizeof(expect),
             "{ XMM _s = _wc3_xmm_local[%u]; "
             "_wc3_xmm_local[%u].f64[0] = (double)_s.i32[0]; "
             "_wc3_xmm_local[%u].f64[1] = (double)_s.i32[1]; }",
             k, k, k);
    if (strcmp(b, expect) != 0) return 0;

    snprintf(expect, sizeof(expect),
             "c->%s = op_shr_nf(c->%s, 0x1Fu, 4);", reg, reg);
    if (strcmp(c, expect) != 0) return 0;

    snprintf(expect, sizeof(expect),
             "_wc3_xmm_local[%u].f64[0] = _wc3_xmm_local[%u].f64[0] + "
             "rdsd((c->%s*8 + GVA(0x6FBE39B0)));",
             k, k, reg);
    if (strcmp(d, expect) != 0) return 0;

    if (strlen(reg) >= reg_cap) return 0;
    strcpy(reg_out, reg);
    *idx_out = k;
    return 1;
}

typedef struct {
    const char *p;
    size_t len;
} LineRef;

static int apply_q5g(char **text, Stats *st) {
    const char *s = *text;
    size_t cap = 1024, n = 0, i;
    LineRef *lines = (LineRef *)malloc(cap * sizeof(*lines));
    Buf out;
    int changed = 0;
    const char *p = s;
    if (!lines) die("out of memory");
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (n == cap) {
            cap *= 2;
            lines = (LineRef *)realloc(lines, cap * sizeof(*lines));
            if (!lines) die("out of memory");
        }
        lines[n].p = p;
        lines[n].len = len;
        n++;
        p = nl ? nl + 1 : p + len;
    }
    memset(&out, 0, sizeof(out));
    for (i = 0; i < n; i++) {
        char a[1024], b[1024], c[1024], d[1024];
        unsigned k = 0;
        char reg[16];
        size_t indent;
        if (i + 3 < n &&
            trim_stmt(lines[i].p, lines[i].len, a, sizeof(a)) &&
            trim_stmt(lines[i + 1].p, lines[i + 1].len, b, sizeof(b)) &&
            trim_stmt(lines[i + 2].p, lines[i + 2].len, c, sizeof(c)) &&
            trim_stmt(lines[i + 3].p, lines[i + 3].len, d, sizeof(d)) &&
            match_q5g(a, b, c, d, &k, reg, sizeof(reg))) {
            for (indent = 0; indent < lines[i].len; indent++) {
                if (lines[i].p[indent] != ' ' && lines[i].p[indent] != '\t')
                    break;
            }
            buf_printf(&out,
                       "%.*s_wc3_xmm_local[%u].f64[0] = "
                       "(double)(uint32_t)c->%s; /* Q5g: direct unsigned conversion */\n",
                       (int)indent, lines[i].p, k, reg);
            buf_printf(&out, "%.*s_wc3_xmm_local[%u].f64[1] = 0;\n",
                       (int)indent, lines[i].p, k);
            buf_printf(&out, "%.*sc->%s = op_shr_nf(c->%s, 0x1Fu, 4);\n",
                       (int)indent, lines[i].p, reg, reg);
            i += 3;
            st->q5g++;
            changed = 1;
            continue;
        }
        buf_add(&out, lines[i].p, lines[i].len);
        buf_adds(&out, "\n");
    }
    free(lines);
    if (!changed) {
        free(out.p);
        return 0;
    }
    free(*text);
    *text = out.p;
    return 1;
}

static Site sites[] = {
    {"q1a", "L_6F1B7B40-leaf", q1a_needle, q1a_repl, 0, 0},
    {"q1b", "L_6F1BB6F0-group1", q1b_group1_needle, q1b_group1_repl, 0, 0},
    {"q1b", "L_6F1BB6F0-group2", q1b_group2_needle, q1b_group2_repl, 0, 0},
    {"q3", "L_6F1BB6F0-thunk1", q3_site1_needle, q3_site1_repl, 0, 0},
    {"q3", "L_6F1BB6F0-thunk2", q3_site2_needle, q3_site2_repl, 0, 0},
    {"q5", "L_6F1BB6F0-sse-unsigned", q5_needle, q5_repl, 0, 0},
    {"q2", "L_6F1BB6F0-dead-push1", q2a_needle, q2a_repl, 0, 0},
    {"q2", "L_6F1BB6F0-dead-push2", q2b_needle, q2b_repl, 0, 0},
};

static int site_active(const Site *s) {
    if (strcmp(s->mode, "q1a") == 0) return mode_q1a;
    if (strcmp(s->mode, "q1b") == 0) return mode_q1b;
    if (strcmp(s->mode, "q2") == 0) return mode_q2;
    if (strcmp(s->mode, "q3") == 0) return mode_q3;
    if (strcmp(s->mode, "q5") == 0) return mode_q5;
    return 0;
}

static void parse_modes(const char *text) {
    char buf[128];
    char *p;
    if (strlen(text) >= sizeof(buf)) die("--modes is too long");
    strcpy(buf, text);
    p = strtok(buf, ",");
    while (p) {
        if (strcmp(p, "q1a") == 0) mode_q1a = 1;
        else if (strcmp(p, "q1b") == 0) mode_q1b = 1;
        else if (strcmp(p, "q2") == 0) mode_q2 = 1;
        else if (strcmp(p, "q3") == 0) mode_q3 = 1;
        else if (strcmp(p, "q5") == 0) mode_q5 = 1;
        else if (strcmp(p, "q1g") == 0) mode_q1g = 1;
        else if (strcmp(p, "q3g") == 0) mode_q3g = 1;
        else if (strcmp(p, "q5g") == 0) mode_q5g = 1;
        else {
            fprintf(stderr, "hot_opt: unknown mode '%s'\n", p);
            exit(2);
        }
        p = strtok(NULL, ",");
    }
    if (!mode_q1a && !mode_q1b && !mode_q2 && !mode_q3 && !mode_q5 &&
        !mode_q1g && !mode_q3g && !mode_q5g)
        die("no modes selected");
}

static void process_file(const char *path, const char *out_dir, Stats *st) {
    size_t len = 0;
    char *text = read_file(path, &len);
    char *out_path;
    size_t need;
    int changed = 0;
    size_t i;
    if (!text) {
        st->failed++;
        return;
    }
    for (i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        Site *s = &sites[i];
        int r;
        if (!site_active(s) || s->duplicate) continue;
        if (s->applied) {
            /* The rewrite happened in one file; the same template must not
             * occur in another chunk.  A per-file first-match search would
             * otherwise hide that duplicate. */
            if (count_sub(text, s->needle) != 0) {
                fprintf(stderr, "hot_opt: duplicate template %s (%s)\n",
                        s->name, s->mode);
                s->duplicate = 1;
                st->failed++;
            }
            continue;
        }
        r = replace_once(&text, s);
        if (r < 0) {
            fprintf(stderr, "hot_opt: duplicate template %s (%s)\n",
                    s->name, s->mode);
            s->duplicate = 1;
            st->failed++;
        } else if (r > 0) {
            s->applied = 1;
            st->applied++;
            changed = 1;
        }
    }
    if (mode_q1g && apply_q1g(&text, st)) changed = 1;
    if (mode_q5g && apply_q5g(&text, st)) changed = 1;
    if (mode_q3g && apply_q3g(&text, st)) changed = 1;
    need = strlen(out_dir) + strlen(base_name(path)) + 2;
    out_path = (char *)malloc(need);
    if (!out_path) die("out of memory");
    snprintf(out_path, need, "%s/%s", out_dir, base_name(path));
    if (!write_file(out_path, text, strlen(text))) st->failed++;
    free(out_path);
    free(text);
    if (changed) st->files_rewritten++;
}

static char **read_inputs(const char *list, size_t *count_out) {
    FILE *f = fopen(list, "rb");
    char **paths = NULL;
    size_t count = 0, cap = 0;
    char line[4096];
    if (!f) {
        fprintf(stderr, "hot_opt: cannot open input list %s\n", list);
        exit(2);
    }
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        char *copy;
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n) continue;
        if (count == cap) {
            size_t next = cap ? cap * 2 : 64;
            char **grown = (char **)realloc(paths, next * sizeof(*paths));
            if (!grown) die("out of memory");
            paths = grown;
            cap = next;
        }
        copy = (char *)malloc(n + 1);
        if (!copy) die("out of memory");
        memcpy(copy, line, n + 1);
        paths[count++] = copy;
    }
    fclose(f);
    *count_out = count;
    return paths;
}

static void write_report(const char *path, const Stats *st, int selected,
                         int missing) {
    FILE *f = fopen(path, "wb");
    int n = 0;
    if (!f) die("cannot write report");
    fprintf(f, "{\n");
    fprintf(f, "  \"verdict\": \"%s\",\n",
            (st->failed == 0 && missing == 0) ? "pass" : "fail");
    fprintf(f, "  \"inputs\": %zu,\n", st->inputs);
    fprintf(f, "  \"files_rewritten\": %zu,\n", st->files_rewritten);
    fprintf(f, "  \"sites\": %d,\n", selected);
    fprintf(f, "  \"applied\": %d,\n", st->applied);
    fprintf(f, "  \"missing\": %d,\n", missing);
    fprintf(f, "  \"failed\": %d,\n", st->failed);
    fprintf(f, "  \"by_mode\": {");
    if (mode_q1a) { fprintf(f, "%s\"q1a\": 1", n++ ? ", " : ""); }
    if (mode_q1b) { fprintf(f, "%s\"q1b\": 2", n++ ? ", " : ""); }
    if (mode_q2) { fprintf(f, "%s\"q2\": 2", n++ ? ", " : ""); }
    if (mode_q3) { fprintf(f, "%s\"q3\": 2", n++ ? ", " : ""); }
    if (mode_q5) { fprintf(f, "%s\"q5\": 1", n++ ? ", " : ""); }
    fprintf(f, "},\n");
    fprintf(f, "  \"general\": {\"q1g\": %zu, \"q3g_wrappers\": %zu, \"q3g\": %zu, \"q5g\": %zu},\n",
            st->q1g, st->q3g_wrappers, st->q3g, st->q5g);
    fprintf(f, "  \"q3g_wrapper_list\": [");
    for (size_t i = 0; i < wrapper_count; i++)
        fprintf(f, "%s\"%s\"", i ? ", " : "", wrappers[i].name);
    fprintf(f, "]\n");
    fprintf(f, "}\n");
    fclose(f);
}

int main(int argc, char **argv) {
    const char *inputs = NULL, *out_dir = NULL, *report = NULL;
    const char *modes = NULL;
    int quiet = 0;
    char **paths;
    size_t count = 0, i;
    Stats st;
    int selected = 0, missing;
    memset(&st, 0, sizeof(st));
    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--inputs") == 0 && i + 1 < (size_t)argc)
            inputs = argv[++i];
        else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < (size_t)argc)
            out_dir = argv[++i];
        else if (strcmp(argv[i], "--report") == 0 && i + 1 < (size_t)argc)
            report = argv[++i];
        else if (strcmp(argv[i], "--modes") == 0 && i + 1 < (size_t)argc)
            modes = argv[++i];
        else if (strcmp(argv[i], "--quiet") == 0)
            quiet = 1;
        else {
            fprintf(stderr, "hot_opt: unknown argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!inputs || !out_dir || !report || !modes) {
        fprintf(stderr, "hot_opt: --inputs, --out-dir, --report and --modes are required\n");
        return 2;
    }
    parse_modes(modes);
    for (i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        if (site_active(&sites[i])) selected++;
    paths = read_inputs(inputs, &count);
    st.inputs = count;
    if (mode_q3g) scan_wrappers(paths, count, &st);
    for (i = 0; i < count; i++) {
        process_file(paths[i], out_dir, &st);
        free(paths[i]);
    }
    free(paths);
    missing = 0;
    for (i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        if (site_active(&sites[i]) && !sites[i].applied) missing++;
    write_report(report, &st, selected, missing);
    if (!quiet)
        fprintf(stderr,
                "hot_opt: files=%zu rewritten=%zu sites=%d applied=%d missing=%d "
                "q1g=%zu q3g=%zu/%zu q5g=%zu\n",
                st.inputs, st.files_rewritten, selected, st.applied, missing,
                st.q1g, st.q3g, st.q3g_wrappers, st.q5g);
    return (st.failed == 0 && missing == 0) ? 0 : 1;
}

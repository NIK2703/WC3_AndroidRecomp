/* ebp_host.c - lift-time guest frame-base host pointer.
 *
 * gpr_local turns the seven guest GPRs into function-scope locals, so the
 * guest ebp is a uint32_t local.  Every access through it still has to form
 * the 32-bit guest address and index the guest window:
 *
 *     rd32((ebp + 0xFFFFFFF8u))
 *     -> sub w_idx, w_ebp, #8 ; ldr w, [x_base, w_idx, uxtw]
 *
 * This pass instead keeps one host pointer per function:
 *
 *     uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp);
 *
 * and rewrites every direct access through a constant ebp displacement:
 *
 *     rd32_h(h_ebp, -8)
 *     -> ldur w, [x_h_ebp, #-8]
 *
 * The host pointer is refreshed after every assignment to the guest ebp
 * (prologue, `pop ebp`, a call reload).  It is only a derived address: guest
 * stores cannot change the register value, so no other refresh is needed.
 *
 * The transform is exact while guest_host_base is 4 GiB aligned (the default
 * WC3_GUEST_WINDOW mode, enforced by the window bootstrap): then
 * guest_host_base + ebp + off == guest_host_base + (uint32_t)(ebp + off).
 * Identity mode (base 0) is trivially exact.
 *
 * Runs after gpr_local.  Measured on the 2026-12-08 hot set of 72 functions:
 * 18 676 -> 18 385 A64 (-291, -1.56 %).  OFF by default until a T1 difftest
 * and a PM-19 A/B exist.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static const void *eb_memmem(const void *hay, size_t n,
                             const void *needle, size_t m)
{
    const unsigned char *h = (const unsigned char *)hay;
    const unsigned char *p = (const unsigned char *)needle;
    size_t i;
    if (!m) return hay;
    if (m > n) return NULL;
    for (i = 0; i + m <= n; i++)
        if (!memcmp(h + i, p, m)) return h + i;
    return NULL;
}

static void append_n(char **out, size_t *len, size_t *cap,
                     const char *s, size_t n)
{
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap = *cap * 2 + 4096;
        *out = (char *)realloc(*out, *cap);
        if (!*out) abort();
    }
    memcpy(*out + *len, s, n);
    *len += n;
    (*out)[*len] = 0;
}

static void append_s(char **out, size_t *len, size_t *cap, const char *s)
{
    append_n(out, len, cap, s, strlen(s));
}

static int has(const char *s, size_t n, const char *needle)
{
    return eb_memmem(s, n, needle, strlen(needle)) != NULL;
}

static size_t line_code_len(const char *s, size_t n)
{
    const char *c = (const char *)eb_memmem(s, n, "/*", 2);
    return c ? (size_t)(c - s) : n;
}

static int is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int is_hex_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

/* Map a guest accessor name to its host-pointer helper.  Returns 0 when the
 * name is not a direct memory accessor. */
static int read_helper(const char *name, size_t n, const char **helper)
{
    static const struct { const char *from, *to; } map[] = {
        { "rd8",  "rd8_h"  }, { "rd16", "rd16_h" }, { "rd32", "rd32_h" },
        { "rd64", "rd64_h" }, { "rdss", "rdss_h" }, { "rdsd", "rdsd_h" },
        { "rdxm", "rdxm_h" },
    };
    size_t i;
    for (i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (strlen(map[i].from) == n && !memcmp(name, map[i].from, n)) {
            *helper = map[i].to;
            return 1;
        }
    }
    return 0;
}

/* Writes: wr8/wr32 keep the host-side WC3_WR32_HOOK and therefore take the
 * guest VA as an extra argument; the remaining widths never had the hook. */
static int write_helper(const char *name, size_t n, const char **helper,
                        int *hook)
{
    static const struct { const char *from, *to; int hook; } map[] = {
        { "wr8",  "wr8_h",  1 }, { "wr16", "wr16_h", 0 },
        { "wr32", "wr32_h", 1 }, { "wr64", "wr64_h", 0 },
        { "wrss", "wrss_h", 0 }, { "wrsd", "wrsd_h", 0 },
        { "wrxm", "wrxm_h", 0 },
    };
    size_t i;
    for (i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (strlen(map[i].from) == n && !memcmp(name, map[i].from, n)) {
            *helper = map[i].to;
            *hook = map[i].hook;
            return 1;
        }
    }
    return 0;
}

/* Count braces outside string and character literals.  The generated C keeps
 * guest instruction text in RECOMP_TODO strings, so a raw byte count would
 * mistake a `{` inside a message for a block. */
static void brace_delta(const char *code, size_t n, int *open, int *close)
{
    int in_str = 0, in_chr = 0, esc = 0;
    size_t i;
    *open = *close = 0;
    for (i = 0; i < n; i++) {
        char ch = code[i];
        if (in_str) {
            if (esc) esc = 0;
            else if (ch == '\\') esc = 1;
            else if (ch == '"') in_str = 0;
            continue;
        }
        if (in_chr) {
            if (esc) esc = 0;
            else if (ch == '\\') esc = 1;
            else if (ch == '\'') in_chr = 0;
            continue;
        }
        if (ch == '"') { in_str = 1; continue; }
        if (ch == '\'') { in_chr = 1; continue; }
        if (ch == '{') (*open)++;
        else if (ch == '}') (*close)++;
    }
}

/* End of a function definition: the first line where the brace depth returns
 * to zero, starting at the line that opens the body.  A plain `trimmed == "}"`
 * test would stop at the first nested block whose closing brace is alone on
 * its line; the generated C keeps most of them inline, but a few functions
 * (6 of 202 409 in the 2026-12-08 corpus) would otherwise be half-rewritten. */
static int find_function_end(const char *s, size_t n, size_t open_line_start,
                             size_t *close_start, size_t *close_end)
{
    size_t pos = open_line_start;
    int depth = 0;
    while (pos < n) {
        size_t le = pos;
        size_t cl;
        int o, c;
        while (le < n && s[le] != '\n') le++;
        cl = line_code_len(s + pos, le - pos);
        brace_delta(s + pos, cl, &o, &c);
        depth += o - c;
        if (depth <= 0 && pos > open_line_start) {
            *close_start = pos;
            *close_end = (le < n) ? le + 1 : le;
            return 1;
        }
        pos = (le < n) ? le + 1 : le;
    }
    return 0;
}

/* Rewrite every `op((ebp + 0xNNu))` / `op((ebp))` in one line of code.
 * `sites` counts the rewritten accesses. */
static void emit_memops(const char *s, size_t n, char **out, size_t *olen,
                        size_t *sites)
{
    char *dst = NULL;
    size_t dn = 0, dcap = 0, last = 0, i = 0;
    while (i + 5 <= n) {
        const char *h = (const char *)eb_memmem(s + i, n - i, "((ebp", 5);
        size_t q, a, nl, p, k, arg_close;
        const char *helper;
        int hook = 0;
        uint32_t v = 0;
        int any = 0;
        int32_t soff;
        char buf[160];
        if (!h) break;
        q = (size_t)(h - s);
        a = q;
        while (a > 0 && is_ident_char(s[a - 1])) a--;
        nl = q - a;
        if (nl < 3) { i = q + 5; continue; }
        if (!read_helper(s + a, nl, &helper) &&
            !write_helper(s + a, nl, &helper, &hook)) {
            i = q + 5;
            continue;
        }
        p = q + 5;
        if (p < n && s[p] == ')') {
            v = 0;
            arg_close = p;
        } else {
            k = p;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k >= n || s[k] != '+') { i = q + 5; continue; }
            k++;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k + 2 > n || s[k] != '0' || s[k + 1] != 'x') { i = q + 5; continue; }
            k += 2;
            while (k < n && is_hex_char(s[k])) {
                v = v * 16u + (uint32_t)hex_val(s[k]);
                k++;
                any = 1;
            }
            if (!any) { i = q + 5; continue; }
            if (k < n && (s[k] == 'u' || s[k] == 'U')) k++;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k >= n || s[k] != ')') { i = q + 5; continue; }
            arg_close = k;
        }
        if (arg_close + 1 >= n) { i = q + 5; continue; }
        soff = (int32_t)v;
        if (s[arg_close + 1] == ')') {
            append_n(&dst, &dn, &dcap, s + last, a - last);
            snprintf(buf, sizeof buf, "%s(h_ebp, %ld)", helper, (long)soff);
            append_s(&dst, &dn, &dcap, buf);
            last = arg_close + 2;
            i = last;
            (*sites)++;
            continue;
        }
        if (s[arg_close + 1] == ',') {
            size_t rest = arg_close + 2;
            while (rest < n && (s[rest] == ' ' || s[rest] == '\t')) rest++;
            append_n(&dst, &dn, &dcap, s + last, a - last);
            if (hook) {
                if (v == 0)
                    snprintf(buf, sizeof buf,
                             "%s(h_ebp, %ld, (uint32_t)(ebp), ",
                             helper, (long)soff);
                else
                    snprintf(buf, sizeof buf,
                             "%s(h_ebp, %ld, (uint32_t)(ebp + 0x%Xu), ",
                             helper, (long)soff, v);
            } else {
                snprintf(buf, sizeof buf, "%s(h_ebp, %ld, ",
                         helper, (long)soff);
            }
            append_s(&dst, &dn, &dcap, buf);
            last = rest;
            i = rest;
            (*sites)++;
            continue;
        }
        i = q + 5;
    }
    append_n(&dst, &dn, &dcap, s + last, n - last);
    if (!dst) {
        dst = (char *)malloc(1);
        dst[0] = 0;
    }
    *out = dst;
    *olen = dn;
}

/* Insert `h_ebp = guest_host_ptr(ebp);` after every assignment to the guest
 * ebp.  c->ebp writes and the declaration initializer are not assignments to
 * the local and are never matched. */
static void insert_refresh(const char *s, size_t n, char **out, size_t *olen)
{
    char *dst = NULL;
    size_t dn = 0, dcap = 0, last = 0, i = 0;
    while (i + 3 <= n) {
        if (s[i] == 'e' && s[i + 1] == 'b' && s[i + 2] == 'p' &&
            (i == 0 || !is_ident_char(s[i - 1])) &&
            (i + 3 >= n || !is_ident_char(s[i + 3])) &&
            !(i >= 2 && s[i - 1] == '>' && s[i - 2] == '-')) {
            size_t j = i + 3, k;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j < n && s[j] == '=' && (j + 1 >= n || s[j + 1] != '=')) {
                k = j + 1;
                while (k < n && s[k] != ';') k++;
                if (k < n) {
                    append_n(&dst, &dn, &dcap, s + last, k + 1 - last);
                    append_s(&dst, &dn, &dcap,
                             " h_ebp = (uint8_t *)guest_host_ptr(ebp);");
                    last = k + 1;
                    i = k + 1;
                    continue;
                }
            }
        }
        i++;
    }
    append_n(&dst, &dn, &dcap, s + last, n - last);
    if (!dst) {
        dst = (char *)malloc(1);
        dst[0] = 0;
    }
    *out = dst;
    *olen = dn;
}

void lf_ebp_host(char **out, size_t *len, size_t *sites)
{
    char *s = *out;
    size_t n = *len;
    size_t start, pos;
    char *bd = NULL;
    size_t bn = 0, bcap = 0;
    int declared = 0, changed = 0;

    if (has(s, n, "h_ebp = (uint8_t *)guest_host_ptr"))
        return;
    if (!has(s, n, "ebp = c->ebp"))
        return;
    {
        const char *brace = (const char *)eb_memmem(s, n, "\n{", 2);
        if (!brace) return;
        start = (size_t)(brace - s) + 2;
        if (start < n && s[start] == '\r') start++;
        if (start >= n || s[start] != '\n') return;
        start++;
    }

    pos = start;
    while (pos < n) {
        size_t le = pos, ll, cl, a;
        const char *line = s + pos;
        char *code = NULL, *code2 = NULL;
        size_t cn = 0, cn2 = 0;
        while (le < n && s[le] != '\n') le++;
        ll = le - pos;
        cl = line_code_len(line, ll);
        a = 0;
        while (a < cl && (line[a] == ' ' || line[a] == '\t')) a++;

        if (!declared && cl - a >= 9 && !memcmp(line + a, "uint32_t ", 9) &&
            has(line, cl, "ebp = c->ebp")) {
            append_n(&bd, &bn, &bcap, line, ll);
            if (le < n) append_s(&bd, &bn, &bcap, "\n");
            append_s(&bd, &bn, &bcap,
                     "    uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp);\n");
            declared = 1;
            changed = 1;
            pos = (le < n) ? le + 1 : le;
            continue;
        }
        if (!declared) {
            append_n(&bd, &bn, &bcap, line, ll);
            if (le < n) append_s(&bd, &bn, &bcap, "\n");
            pos = (le < n) ? le + 1 : le;
            continue;
        }

        emit_memops(line, cl, &code, &cn, sites);
        insert_refresh(code, cn, &code2, &cn2);
        free(code);
        append_n(&bd, &bn, &bcap, code2, cn2);
        free(code2);
        append_n(&bd, &bn, &bcap, line + cl, ll - cl);
        if (le < n) append_s(&bd, &bn, &bcap, "\n");
        pos = (le < n) ? le + 1 : le;
    }

    if (!declared || !changed) {
        free(bd);
        return;
    }

    {
        char *dst = NULL;
        size_t dn = 0, dcap = 0;
        append_n(&dst, &dn, &dcap, s, start);
        append_n(&dst, &dn, &dcap, bd, bn);
        free(bd);
        free(*out);
        *out = dst;
        *len = dn;
    }
}

/* ------------------------------------------------------------------ */
/* Batch CLI: process every chunk from --inputs into --out-dir.        */
/* ------------------------------------------------------------------ */

typedef struct {
    size_t files;
    size_t files_rewritten;
    size_t functions;
    size_t functions_rewritten;
    size_t sites;
    size_t inputs;
} Stats;

static void die(const char *msg)
{
    fprintf(stderr, "ebp_host: %s\n", msg);
    exit(2);
}

static char *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *p = NULL;
    size_t cap = 0, len = 0;
    if (!f) die("cannot open input");
    for (;;) {
        size_t got;
        if (len + 65536 + 1 > cap) {
            cap = cap ? cap * 2 + 65536 : 131072;
            p = (char *)realloc(p, cap);
            if (!p) die("out of memory");
        }
        got = fread(p + len, 1, 65536, f);
        len += got;
        if (got < 65536) break;
    }
    if (ferror(f)) die("read failed");
    fclose(f);
    p[len] = 0;
    *n = len;
    return p;
}

static void write_file(const char *path, const char *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot open output");
    if (n && fwrite(p, 1, n, f) != n) die("write failed");
    fclose(f);
}

static void load_paths(const char *path, char ***out, size_t *count)
{
    size_t dummy;
    char *text = read_file(path, &dummy);
    char **v = (char **)malloc(16 * sizeof(char *));
    size_t cap = 16, n = 0, pos = 0;
    while (pos < dummy) {
        size_t le = pos;
        size_t a, b;
        while (le < dummy && text[le] != '\n') le++;
        a = pos; b = le;
        while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r')) a++;
        while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' || text[b - 1] == '\r')) b--;
        if (b > a) {
            if (n == cap) {
                cap *= 2;
                v = (char **)realloc(v, cap * sizeof(char *));
                if (!v) die("out of memory");
            }
            v[n] = (char *)malloc(b - a + 1);
            memcpy(v[n], text + a, b - a);
            v[n][b - a] = 0;
            n++;
        }
        pos = (le < dummy) ? le + 1 : le;
    }
    free(text);
    *out = v;
    *count = n;
}

static const char *path_base(const char *path)
{
    const char *p = path;
    const char *base = path;
    for (; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static int trimmed_is(const char *s, size_t n, const char *want)
{
    size_t a = 0, b = n, wl = strlen(want);
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return b - a == wl && !memcmp(s + a, want, wl);
}

static void transform_text(const char *s, size_t n, char **out, Stats *st)
{
    char *dst = NULL;
    size_t dn = 0, dcap = 0, pos = 0;
    int need_include = 0;

    while (pos < n) {
        size_t le = pos, next, open_end, bend, fnn;
        const char *line = s + pos;
        char *fn, *res;
        int is_header;

        while (le < n && s[le] != '\n') le++;
        {
            size_t cl = line_code_len(line, le - pos);
            is_header = has(line, cl, "void L_") &&
                        has(line, cl, "(CPU *restrict c)");
        }
        if (!is_header || le >= n) {
            append_n(&dst, &dn, &dcap, s + pos,
                     (le < n) ? (le - pos + 1) : (le - pos));
            pos = (le < n) ? le + 1 : le;
            continue;
        }

        next = le + 1;
        open_end = next;
        while (open_end < n && s[open_end] != '\n') open_end++;
        if (!trimmed_is(s + next, open_end - next, "{")) {
            append_n(&dst, &dn, &dcap, s + pos,
                     (open_end < n) ? (open_end - pos + 1) : (open_end - pos));
            pos = (open_end < n) ? open_end + 1 : open_end;
            continue;
        }

        {
            size_t cs, ce;
            if (!find_function_end(s, n, next, &cs, &ce)) {
                append_n(&dst, &dn, &dcap, s + pos,
                         (le < n) ? (le - pos + 1) : (le - pos));
                pos = (le < n) ? le + 1 : le;
                continue;
            }
            bend = ce;
        }

        fnn = bend - pos;
        fn = (char *)malloc(fnn + 1);
        memcpy(fn, s + pos, fnn);
        fn[fnn] = 0;
        res = (char *)fn;
        lf_ebp_host(&res, &fnn, &st->sites);
        st->functions++;
        if (res != fn) {
            st->functions_rewritten++;
            need_include = 1;
        }
        append_n(&dst, &dn, &dcap, res, fnn);
        if (res != fn) free(res);
        else free(fn);
        pos = bend;
    }
    if (!dst) {
        dst = (char *)malloc(1);
        dn = 0;
        dst[0] = 0;
    }

    if (need_include && !has(dst, dn, "ebp_host_local.h")) {
        /* The chunk prologue can carry functions before the corpus include
         * block, so the helper header must go at the very top: right after the
         * first cpu.h include (every generated chunk starts with it). */
        const char *at = (const char *)eb_memmem(dst, dn,
            "#include \"cpu.h\"", strlen("#include \"cpu.h\""));
        size_t cut;
        char *with = NULL;
        size_t wn = 0, wcap = 0;
        if (!at) {
            append_s(&with, &wn, &wcap, "#include \"ebp_host_local.h\"\n");
            append_n(&with, &wn, &wcap, dst, dn);
        } else {
            cut = (size_t)(at - dst);
            while (cut < dn && dst[cut] != '\n') cut++;
            if (cut < dn) cut++;
            append_n(&with, &wn, &wcap, dst, cut);
            append_s(&with, &wn, &wcap, "#include \"ebp_host_local.h\"\n");
            append_n(&with, &wn, &wcap, dst + cut, dn - cut);
        }
        free(dst);
        dst = with;
        dn = wn;
    }
    *out = dst;
}

static void write_report(const char *path, const Stats *st)
{
    char buf[512];
    int n;
    FILE *f;
    if (!path) return;
    n = snprintf(buf, sizeof buf,
        "{\"verdict\":\"pass\",\"files\":%zu,\"files_rewritten\":%zu,"
        "\"functions\":%zu,\"functions_rewritten\":%zu,\"sites\":%zu,"
        "\"inputs\":%zu,\"files_skipped_existing\":0}\n",
        st->files, st->files_rewritten, st->functions,
        st->functions_rewritten, st->sites, st->inputs);
    if (n < 0) die("report format failed");
    f = fopen(path, "wb");
    if (!f) die("cannot open report");
    if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) die("report write failed");
    fclose(f);
}

/* --self-test: one function, exact expected text and idempotence.  Run from
 * tools/lift/build_tools.ps1 -Smoke; it does not touch the corpus. */
static int self_test(void)
{
    static const char *in =
        "void L_00000001(CPU *restrict c)\n"
        "{\n"
        "    uint32_t eax = c->eax, ebp = c->ebp;\n"
        "    eax = rd32((ebp + 0xFFFFFFF8u));\n"
        "    wr32((ebp + 0x00000008u), eax);\n"
        "    wr8((ebp + 0x00000003u), 0x7Fu);\n"
        "    ebp = (uint32_t)(WC3_POP_ESP(c, esp));\n"
        "    eax = rd32((ebp));\n"
        "    c->ebp = ebp;\n"
        "}\n";
    static const char *want[] = {
        "uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp);",
        "rd32_h(h_ebp, -8)",
        "wr32_h(h_ebp, 8, (uint32_t)(ebp + 0x8u), eax)",
        "wr8_h(h_ebp, 3, (uint32_t)(ebp + 0x3u), 0x7Fu)",
        "ebp = (uint32_t)(WC3_POP_ESP(c, esp)); h_ebp = (uint8_t *)guest_host_ptr(ebp);",
        "rd32_h(h_ebp, 0)",
    };
    char *buf = (char *)malloc(strlen(in) + 1);
    char *again;
    size_t n, i;
    int rc = 0;

    strcpy(buf, in);
    n = strlen(buf);
    lf_ebp_host(&buf, &n, &(size_t){0});
    for (i = 0; i < sizeof want / sizeof want[0]; i++) {
        if (!has(buf, n, want[i])) {
            fprintf(stderr, "ebp_host: self-test missing: %s\n", want[i]);
            rc = 1;
        }
    }
    if (has(buf, n, "c->ebp = ebp; h_ebp =")) {
        fprintf(stderr, "ebp_host: self-test refreshed after c->ebp flush\n");
        rc = 1;
    }
    again = (char *)malloc(n + 1);
    memcpy(again, buf, n + 1);
    {
        size_t m = n;
        lf_ebp_host(&again, &m, &(size_t){0});
        if (m != n || memcmp(again, buf, n)) {
            fprintf(stderr, "ebp_host: self-test is not idempotent\n");
            rc = 1;
        }
        free(again);
    }
    free(buf);
    if (!rc) puts("ebp_host self-test: OK");
    return rc;
}

int main(int argc, char **argv)
{
    const char *inputs = NULL, *out_dir = NULL, *report = NULL;
    int quiet = 0;
    char **paths = NULL;
    size_t count = 0, i;
    Stats st = {0};

    if (argc == 2 && !strcmp(argv[1], "--self-test"))
        return self_test();

    for (i = 1; i < (size_t)argc; i++) {
        if (!strcmp(argv[i], "--inputs") && i + 1 < (size_t)argc) inputs = argv[++i];
        else if (!strcmp(argv[i], "--out-dir") && i + 1 < (size_t)argc) out_dir = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < (size_t)argc) report = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!strcmp(argv[i], "--help")) {
            puts("ebp_host --inputs FILE --out-dir DIR [--report JSON] [--quiet]");
            return 0;
        } else die("unknown argument");
    }
    if (!inputs || !out_dir) die("--inputs and --out-dir are required");
    load_paths(inputs, &paths, &count);
    st.inputs = count;
    st.files = count;

    for (i = 0; i < count; i++) {
        size_t n;
        char *text = read_file(paths[i], &n);
        char *out = NULL;
        char *before = (char *)malloc(n + 1);
        size_t need = strlen(out_dir) + strlen(path_base(paths[i])) + 2;
        char *out_path = (char *)malloc(need);
        size_t fn_before = st.functions_rewritten;
        memcpy(before, text, n);
        before[n] = 0;
        transform_text(text, n, &out, &st);
        snprintf(out_path, need, "%s/%s", out_dir, path_base(paths[i]));
        write_file(out_path, out, strlen(out));
        if (strcmp(before, out)) st.files_rewritten++;
        (void)fn_before;
        free(out_path);
        free(before);
        free(out);
        free(text);
    }
    if (!quiet)
        fprintf(stderr, "ebp_host: %zu files, %zu rewritten, %zu functions, "
                        "%zu rewritten, %zu sites\n",
                st.files, st.files_rewritten, st.functions,
                st.functions_rewritten, st.sites);
    write_report(report, &st);
    return 0;
}

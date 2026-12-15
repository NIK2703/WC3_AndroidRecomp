/* gpr_host.c - lift-time host pointer for the non-ebp guest GPRs.
 *
 * gpr_local makes the seven guest GPRs function-scope uint32_t locals.  Every
 * direct access through one of them still forms a 32-bit guest address and
 * indexes the window:
 *
 *     rd32((eax + 0x1c))
 *     -> add w_idx, w_eax, #0x1c ; ldr w, [x_base, w_idx, uxtw]
 *
 * This pass keeps one host pointer per selected register:
 *
 *     uint8_t *h_eax = (uint8_t *)guest_host_ptr(eax);
 *
 * and rewrites direct constant-displacement accesses:
 *
 *     rd32_h(h_eax, 0x1c)
 *     x87_ld_f32_h(c, h_esi, 0x8b8)
 *     x87_st_f32_h(c, h_edi, 0x4c, v)
 *
 * A register is selected per function only when it has at least three direct
 * accessor sites and more sites than assignments; otherwise the refresh after
 * each assignment cancels the folded address.  The criterion is deliberately
 * conservative: it is the same shape that the 2026-12-11 measurement
 * prototype (`tools/analysis/proto_gpr_host.py`) used on the hot TU.
 *
 * Runs after ebp_host (both require gpr_local).  It never touches ebp: the
 * ebp_host pass owns that register, so the two passes can be enabled
 * independently and A/B'd separately.
 *
 * Exactness is the same as ebp_host: while guest_host_base is 4 GiB aligned
 * (WC3_GUEST_WINDOW default), guest_host_base + reg + off equals
 * guest_host_base + (uint32_t)(reg + off); identity mode is exact.
 *
 * This pass is OFF by default until a T1 difftest and a PM-19 A/B exist.  The
 * product build can enable it with -DWC3_GPR_HOST=ON.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define GH_NREG 6

static const char *const gh_regs[GH_NREG] = {
    "eax", "ebx", "ecx", "edx", "esi", "edi"
};

static const void *gh_memmem(const void *hay, size_t n,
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
    return gh_memmem(s, n, needle, strlen(needle)) != NULL;
}

static size_t line_code_len(const char *s, size_t n)
{
    const char *c = (const char *)gh_memmem(s, n, "/*", 2);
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

/* Map a guest accessor name to its host-pointer helper.  x87 loads are
 * included here; x87 stores have a different argument shape and are handled
 * by emit_x87_stores(). */
static int read_helper(const char *name, size_t n, const char **helper)
{
    static const struct { const char *from, *to; } map[] = {
        { "rd8",  "rd8_h"  }, { "rd16", "rd16_h" }, { "rd32", "rd32_h" },
        { "rd64", "rd64_h" }, { "rdss", "rdss_h" }, { "rdsd", "rdsd_h" },
        { "rdxm", "rdxm_h" },
        { "x87_ld_f32", "x87_ld_f32_h" },
        { "x87_ld_f64", "x87_ld_f64_h" },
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

/* Count braces outside string and character literals. */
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

/* Parse `(reg)`, `(reg + 0xNNu)` or `(reg + 0xNN)`.  `p` points at the opening
 * parenthesis.  Returns the index of the closing base parenthesis. */
static int parse_base(const char *s, size_t n, size_t p, const char *reg,
                      int32_t *off, size_t *close)
{
    size_t rl = strlen(reg);
    uint32_t v = 0;
    int any = 0;
    if (p >= n || s[p] != '(') return 0;
    p++;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p + rl > n || memcmp(s + p, reg, rl)) return 0;
    p += rl;
    if (p < n && is_ident_char(s[p])) return 0;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p < n && s[p] == '+') {
        p++;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p + 2 > n || s[p] != '0' || s[p + 1] != 'x') return 0;
        p += 2;
        while (p < n && is_hex_char(s[p])) {
            v = v * 16u + (uint32_t)hex_val(s[p]);
            p++;
            any = 1;
        }
        if (!any) return 0;
        if (p < n && (s[p] == 'u' || s[p] == 'U')) p++;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    }
    if (p >= n || s[p] != ')') return 0;
    *off = (int32_t)v;
    *close = p;
    return 1;
}

/* Count direct accessors through one register: regular reads/writes and x87
 * loads.  x87 stores are counted by count_x87_stores(). */
static size_t count_accessors(const char *s, size_t n, const char *reg)
{
    char needle[32];
    size_t rl = strlen(reg), i = 0, count = 0;
    snprintf(needle, sizeof needle, "((%s", reg);
    while (i + rl + 2 <= n) {
        const char *h = (const char *)gh_memmem(s + i, n - i, needle,
                                                rl + 2);
        size_t q, a, nl, p, close;
        int32_t off;
        const char *helper;
        int hook = 0;
        if (!h) break;
        q = (size_t)(h - s);
        a = q;
        while (a > 0 && is_ident_char(s[a - 1])) a--;
        nl = q - a;
        if (nl < 3 ||
            (!read_helper(s + a, nl, &helper) &&
             !write_helper(s + a, nl, &helper, &hook))) {
            i = q + 2;
            continue;
        }
        p = q + 2 + rl;
        if (p < n && s[p] == ')' && p + 1 < n &&
            (s[p + 1] == ')' || s[p + 1] == ',')) {
            count++;
            i = p + 2;
            continue;
        }
        if (parse_base(s, n, q + 1, reg, &off, &close) &&
            close + 1 < n &&
            (s[close + 1] == ')' || s[close + 1] == ',')) {
            count++;
            i = close + 2;
        } else {
            i = q + 2;
        }
    }
    return count;
}

/* Count x87 f32/f64 stores with a direct register address. */
static size_t count_x87_stores(const char *s, size_t n, const char *reg)
{
    static const char *const names[] = { "x87_st_f32", "x87_st_f64" };
    size_t total = 0, ni;
    for (ni = 0; ni < sizeof names / sizeof names[0]; ni++) {
        const char *name = names[ni];
        size_t nl = strlen(name), i = 0;
        while (i + nl <= n) {
            const char *h = (const char *)gh_memmem(s + i, n - i, name, nl);
            size_t q, p, close;
            int32_t off;
            if (!h) break;
            q = (size_t)(h - s);
            if ((q > 0 && is_ident_char(s[q - 1])) ||
                (q + nl < n && is_ident_char(s[q + nl]))) {
                i = q + nl;
                continue;
            }
            p = q + nl;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p >= n || s[p] != '(') { i = q + nl; continue; }
            p++;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p >= n || s[p] != 'c') { i = q + nl; continue; }
            p++;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p >= n || s[p] != ',') { i = q + nl; continue; }
            p++;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p < n && s[p] == '(' && p + 1 < n && s[p + 1] == '(') p++;
            if (!parse_base(s, n, p, reg, &off, &close)) {
                i = q + nl;
                continue;
            }
            p = close + 1;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p < n && s[p] == ')') {
                p++;
                while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            }
            if (p >= n || s[p] != ',') { i = q + nl; continue; }
            total++;
            i = p + 1;
        }
    }
    return total;
}

/* True when the identifier at [q, q+rl) is modified in place.  The lifted C
 * uses both `reg = ...` and compound forms (`esi +=`, `ecx--`), and a stale
 * host pointer after the latter is just as wrong as after a plain store. */
static int modifies_reg(const char *s, size_t n, size_t q, size_t rl)
{
    size_t p = q + rl, t = p, b = q;

    while (t < n && (s[t] == ' ' || s[t] == '\t')) t++;
    if (t + 1 < n &&
        ((s[t] == '+' && s[t + 1] == '+') ||
         (s[t] == '-' && s[t + 1] == '-')))
        return 1;
    if (t < n) {
        if (s[t] == '=' && (t + 1 >= n || s[t + 1] != '='))
            return 1;
        if ((s[t] == '+' || s[t] == '-' || s[t] == '*' || s[t] == '/' ||
             s[t] == '%' || s[t] == '&' || s[t] == '|' || s[t] == '^') &&
            t + 1 < n && s[t + 1] == '=')
            return 1;
        if ((s[t] == '<' || s[t] == '>') && t + 2 < n &&
            s[t + 1] == s[t] && s[t + 2] == '=')
            return 1;
    }
    while (b > 0 && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
    if (b >= 2 &&
        ((s[b - 1] == '+' && s[b - 2] == '+') ||
         (s[b - 1] == '-' && s[b - 2] == '-')))
        return 1;
    return 0;
}

/* Count modifications to the local `reg`, excluding c->reg, c.reg, h_reg and
 * the declaration itself is included (it costs one refresh). */
static size_t count_assigns(const char *s, size_t n, const char *reg)
{
    size_t rl = strlen(reg), i = 0, count = 0;
    while (i + rl <= n) {
        const char *h = (const char *)gh_memmem(s + i, n - i, reg, rl);
        size_t q;
        if (!h) break;
        q = (size_t)(h - s);
        if ((q > 0 && is_ident_char(s[q - 1])) ||
            (q + rl < n && is_ident_char(s[q + rl]))) {
            i = q + rl;
            continue;
        }
        if (q > 0 && (s[q - 1] == '>' || s[q - 1] == '.')) {
            i = q + rl;
            continue;
        }
        if (modifies_reg(s, n, q, rl)) {
            count++;
            i = q + rl;
        } else {
            i = q + rl;
        }
    }
    return count;
}

/* x87 m32/m64 loads take the owning CPU first: the f32/f64 -> extF80
 * conversion must publish a signaling-NaN invalid flag before the next
 * x87_begin() clears the global SoftFloat flags. */
static int x87_load_helper(const char *helper)
{
    return !strcmp(helper, "x87_ld_f32_h") ||
           !strcmp(helper, "x87_ld_f64_h");
}

/* Rewrite regular accessors and x87 loads in one code fragment. */
static void emit_memops(const char *s, size_t n, const char *reg,
                        const char *hreg, char **out, size_t *olen,
                        size_t *sites)
{
    char *dst = NULL;
    size_t dn = 0, dcap = 0, last = 0, i = 0;
    char needle[32];
    size_t rl = strlen(reg);
    snprintf(needle, sizeof needle, "((%s", reg);
    while (i + rl + 2 <= n) {
        const char *h = (const char *)gh_memmem(s + i, n - i, needle,
                                                rl + 2);
        size_t q, a, nl, p, close;
        int32_t off;
        const char *helper;
        int hook = 0;
        char buf[192];
        if (!h) break;
        q = (size_t)(h - s);
        a = q;
        while (a > 0 && is_ident_char(s[a - 1])) a--;
        nl = q - a;
        if (nl < 3 ||
            (!read_helper(s + a, nl, &helper) &&
             !write_helper(s + a, nl, &helper, &hook))) {
            i = q + 2;
            continue;
        }
        p = q + 2 + rl;
        if (p < n && s[p] == ')' && p + 1 < n && s[p + 1] == ')') {
            append_n(&dst, &dn, &dcap, s + last, a - last);
            if (x87_load_helper(helper))
                snprintf(buf, sizeof buf, "%s(c, %s, 0)", helper, hreg);
            else
                snprintf(buf, sizeof buf, "%s(%s, 0)", helper, hreg);
            append_s(&dst, &dn, &dcap, buf);
            last = p + 2;
            i = last;
            (*sites)++;
            continue;
        }
        if (!parse_base(s, n, q + 1, reg, &off, &close)) {
            i = q + 2;
            continue;
        }
        if (close + 1 >= n) { i = q + 2; continue; }
        if (s[close + 1] == ')') {
            append_n(&dst, &dn, &dcap, s + last, a - last);
            if (x87_load_helper(helper))
                snprintf(buf, sizeof buf, "%s(c, %s, %ld)",
                         helper, hreg, (long)off);
            else
                snprintf(buf, sizeof buf, "%s(%s, %ld)",
                         helper, hreg, (long)off);
            append_s(&dst, &dn, &dcap, buf);
            last = close + 2;
            i = last;
            (*sites)++;
            continue;
        }
        if (s[close + 1] == ',') {
            size_t rest = close + 2;
            while (rest < n && (s[rest] == ' ' || s[rest] == '\t')) rest++;
            append_n(&dst, &dn, &dcap, s + last, a - last);
            if (hook) {
                if (off == 0)
                    snprintf(buf, sizeof buf,
                             "%s(%s, 0, (uint32_t)(%s), ",
                             helper, hreg, reg);
                else
                    snprintf(buf, sizeof buf,
                             "%s(%s, %ld, (uint32_t)(%s + 0x%Xu), ",
                             helper, hreg, (long)off, reg, (uint32_t)off);
            } else {
                snprintf(buf, sizeof buf, "%s(%s, %ld, ",
                         helper, hreg, (long)off);
            }
            append_s(&dst, &dn, &dcap, buf);
            last = rest;
            i = rest;
            (*sites)++;
            continue;
        }
        i = q + 2;
    }
    append_n(&dst, &dn, &dcap, s + last, n - last);
    if (!dst) {
        dst = (char *)malloc(1);
        dst[0] = 0;
    }
    *out = dst;
    *olen = dn;
}

/* Rewrite x87_st_f32/f64 calls with a direct register address. */
static void emit_x87_stores(const char *s, size_t n, const char *reg,
                            const char *hreg, char **out, size_t *olen,
                            size_t *sites)
{
    static const char *const names[] = { "x87_st_f32", "x87_st_f64" };
    char *dst = NULL;
    size_t dn = 0, dcap = 0, last = 0, i = 0;
    while (i < n) {
        size_t best = n, bi = 0, bl = 0, ni;
        const char *name;
        size_t nl, q, p, close;
        int32_t off;
        char buf[192];
        for (ni = 0; ni < sizeof names / sizeof names[0]; ni++) {
            size_t l = strlen(names[ni]);
            const char *h = (const char *)gh_memmem(s + i, n - i,
                                                    names[ni], l);
            if (h) {
                size_t at = (size_t)(h - s);
                if (at < best) { best = at; bi = ni; bl = l; }
            }
        }
        if (best == n) break;
        name = names[bi];
        nl = bl;
        q = best;
        if ((q > 0 && is_ident_char(s[q - 1])) ||
            (q + nl < n && is_ident_char(s[q + nl]))) {
            i = q + nl;
            continue;
        }
        p = q + nl;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p >= n || s[p] != '(') { i = q + nl; continue; }
        p++;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p >= n || s[p] != 'c') { i = q + nl; continue; }
        p++;
        if (p < n && is_ident_char(s[p])) { i = q + nl; continue; }
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p >= n || s[p] != ',') { i = q + nl; continue; }
        p++;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p < n && s[p] == '(' && p + 1 < n && s[p + 1] == '(') p++;
        if (!parse_base(s, n, p, reg, &off, &close)) {
            i = q + nl;
            continue;
        }
        p = close + 1;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p < n && s[p] == ')') {
            p++;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        }
        if (p >= n || s[p] != ',') { i = q + nl; continue; }
        p++;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        append_n(&dst, &dn, &dcap, s + last, q - last);
        snprintf(buf, sizeof buf, "%s_h(c, %s, %ld, ",
                 name, hreg, (long)off);
        append_s(&dst, &dn, &dcap, buf);
        last = p;
        i = p;
        (*sites)++;
    }
    append_n(&dst, &dn, &dcap, s + last, n - last);
    if (!dst) {
        dst = (char *)malloc(1);
        dst[0] = 0;
    }
    *out = dst;
    *olen = dn;
}

/* Insert a host-pointer refresh after each top-level statement that assigns
 * an eligible register.  The generated C puts several statements on one line
 * (for example inside an `if` body), so refreshing only at the end of the line
 * would leave a stale pointer for a later access on the same line. */
static void add_refreshes(char **code, size_t *cn, const int *eligible,
                          size_t *refresh)
{
    char *s = *code;
    size_t n = *cn, seg = 0, i = 0;
    char *dst = NULL;
    size_t dn = 0, dcap = 0;
    int depth = 0, in_str = 0, in_chr = 0, esc = 0;

    while (i < n) {
        char ch = s[i];
        if (in_str) {
            if (esc) esc = 0;
            else if (ch == '\\') esc = 1;
            else if (ch == '"') in_str = 0;
            i++;
            continue;
        }
        if (in_chr) {
            if (esc) esc = 0;
            else if (ch == '\\') esc = 1;
            else if (ch == '\'') in_chr = 0;
            i++;
            continue;
        }
        if (ch == '"') { in_str = 1; i++; continue; }
        if (ch == '\'') { in_chr = 1; i++; continue; }
        if (ch == '(') depth++;
        else if (ch == ')' && depth > 0) depth--;
        else if (ch == ';' && depth == 0) {
            int hit[GH_NREG] = { 0 };
            int any = 0, r;
            size_t seglen = i - seg + 1;
            for (r = 0; r < GH_NREG; r++) {
                if (!eligible[r]) continue;
                if (count_assigns(s + seg, seglen, gh_regs[r])) {
                    hit[r] = 1;
                    any = 1;
                }
            }
            append_n(&dst, &dn, &dcap, s + seg, seglen);
            if (any) {
                char buf[96];
                for (r = 0; r < GH_NREG; r++) {
                    if (!hit[r]) continue;
                    snprintf(buf, sizeof buf,
                             "\n    h_%s = (uint8_t *)guest_host_ptr(%s);\n",
                             gh_regs[r], gh_regs[r]);
                    append_s(&dst, &dn, &dcap, buf);
                    (*refresh)++;
                }
            }
            seg = i + 1;
        }
        i++;
    }
    append_n(&dst, &dn, &dcap, s + seg, n - seg);
    free(s);
    *code = dst;
    *cn = dn;
}

static int declared_reg(const char *line, size_t n, const char *reg)
{
    char needle[32];
    snprintf(needle, sizeof needle, "%s = c->%s", reg, reg);
    return has(line, n, needle);
}

/* Rewrite one function.  Returns a new string, or the same pointer when the
 * function is not eligible or already rewritten. */
void lf_gpr_host(char **out, size_t *len, size_t *sites, size_t *refresh)
{
    char *s = *out;
    size_t n = *len;
    size_t body_start, body_end, pos;
    int declared[GH_NREG] = { 0 };
    int eligible[GH_NREG] = { 0 };
    size_t nsites[GH_NREG] = { 0 };
    size_t nassign[GH_NREG] = { 0 };
    int any = 0, decl_found = 0;
    char *hdr = NULL;
    size_t hn = 0, hcap = 0;

    {
        const char *brace = (const char *)gh_memmem(s, n, "\n{", 2);
        size_t open_line;
        if (!brace) return;
        open_line = (size_t)(brace - s) + 1;   /* the line that holds '{' */
        body_start = (size_t)(brace - s) + 2;
        if (body_start < n && s[body_start] == '\r') body_start++;
        if (body_start >= n || s[body_start] != '\n') return;
        body_start++;
        {
            size_t cs, ce;
            if (!find_function_end(s, n, open_line, &cs, &ce)) return;
            body_end = cs;
        }
    }

    /* Declared registers: the generated prologue has one uint32_t line. */
    pos = body_start;
    while (pos < body_end) {
        size_t le = pos;
        const char *line = s + pos;
        size_t ll, cl, a;
        while (le < body_end && s[le] != '\n') le++;
        ll = le - pos;
        cl = line_code_len(line, ll);
        a = 0;
        while (a < cl && (line[a] == ' ' || line[a] == '\t')) a++;
        if (cl - a >= 9 && !memcmp(line + a, "uint32_t ", 9)) {
            int i;
            for (i = 0; i < GH_NREG; i++)
                if (declared_reg(line, cl, gh_regs[i]))
                    declared[i] = 1;
        }
        pos = (le < body_end) ? le + 1 : le;
    }

    for (int i = 0; i < GH_NREG; i++) {
        char hneedle[64];
        if (!declared[i]) continue;
        snprintf(hneedle, sizeof hneedle,
                 "uint8_t *h_%s = (uint8_t *)guest_host_ptr(%s);",
                 gh_regs[i], gh_regs[i]);
        if (has(s, n, hneedle)) return;  /* idempotence */
        nsites[i] = count_accessors(s, n, gh_regs[i]) +
                    count_x87_stores(s, n, gh_regs[i]);
        nassign[i] = count_assigns(s, n, gh_regs[i]);
        if (nsites[i] >= 3 && nsites[i] > nassign[i]) {
            eligible[i] = 1;
            any = 1;
        }
    }
    if (!any) return;

    for (int i = 0; i < GH_NREG; i++) {
        if (!eligible[i]) continue;
        char buf[96];
        snprintf(buf, sizeof buf,
                 "    uint8_t *h_%s = (uint8_t *)guest_host_ptr(%s);\n",
                 gh_regs[i], gh_regs[i]);
        append_s(&hdr, &hn, &hcap, buf);
    }

    {
        char *dst = NULL;
        size_t dn = 0, dcap = 0;
        append_n(&dst, &dn, &dcap, s, body_start);
        pos = body_start;
        while (pos < body_end) {
            size_t le = pos;
            const char *line = s + pos;
            size_t ll, cl;
            char *code = NULL;
            size_t cn = 0;
            int is_decl = 0;
            while (le < body_end && s[le] != '\n') le++;
            ll = le - pos;
            cl = line_code_len(line, ll);

            {
                size_t a = 0;
                while (a < cl && (line[a] == ' ' || line[a] == '\t')) a++;
                if (!decl_found && cl - a >= 9 &&
                    !memcmp(line + a, "uint32_t ", 9)) {
                    int any_decl = 0, i;
                    for (i = 0; i < GH_NREG; i++)
                        if (eligible[i] && declared_reg(line, cl, gh_regs[i]))
                            any_decl = 1;
                    if (any_decl) {
                        is_decl = 1;
                        decl_found = 1;
                    }
                }
            }

            if (is_decl) {
                append_n(&dst, &dn, &dcap, line, ll);
                if (le < body_end) append_s(&dst, &dn, &dcap, "\n");
                append_n(&dst, &dn, &dcap, hdr, hn);
            } else {
                code = (char *)malloc(cl + 1);
                memcpy(code, line, cl);
                code[cl] = 0;
                cn = cl;
                for (int i = 0; i < GH_NREG; i++) {
                    char hreg[8];
                    char *tmp = NULL;
                    size_t tn = 0;
                    if (!eligible[i]) continue;
                    snprintf(hreg, sizeof hreg, "h_%s", gh_regs[i]);
                    emit_x87_stores(code, cn, gh_regs[i], hreg, &tmp, &tn,
                                    sites);
                    free(code);
                    code = tmp;
                    cn = tn;
                    tmp = NULL;
                    tn = 0;
                    emit_memops(code, cn, gh_regs[i], hreg, &tmp, &tn, sites);
                    free(code);
                    code = tmp;
                    cn = tn;
                }
                add_refreshes(&code, &cn, eligible, refresh);
                append_n(&dst, &dn, &dcap, code, cn);
                free(code);
                append_n(&dst, &dn, &dcap, line + cl, ll - cl);
                if (le < body_end) append_s(&dst, &dn, &dcap, "\n");
            }
            pos = (le < body_end) ? le + 1 : le;
        }
        /* Preserve the closing brace and anything after it. */
        append_n(&dst, &dn, &dcap, s + body_end, n - body_end);
        if (!decl_found) {
            free(dst);
            free(hdr);
            return;
        }
        free(hdr);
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
    size_t refreshes;
    size_t inputs;
} Stats;

static void die(const char *msg)
{
    fprintf(stderr, "gpr_host: %s\n", msg);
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
                        (has(line, cl, "(CPU *restrict c)") ||
                         has(line, cl, "(CPU *c)"));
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
        res = fn;
        lf_gpr_host(&res, &fnn, &st->sites, &st->refreshes);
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

    if (need_include && !has(dst, dn, "gpr_host_local.h")) {
        const char *at = (const char *)gh_memmem(dst, dn,
            "#include \"cpu.h\"", strlen("#include \"cpu.h\""));
        size_t cut;
        char *with = NULL;
        size_t wn = 0, wcap = 0;
        if (!at) {
            append_s(&with, &wn, &wcap, "#include \"gpr_host_local.h\"\n");
            append_n(&with, &wn, &wcap, dst, dn);
        } else {
            cut = (size_t)(at - dst);
            while (cut < dn && dst[cut] != '\n') cut++;
            if (cut < dn) cut++;
            append_n(&with, &wn, &wcap, dst, cut);
            append_s(&with, &wn, &wcap, "#include \"gpr_host_local.h\"\n");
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
        "\"refreshes\":%zu,\"inputs\":%zu,\"files_skipped_existing\":0}\n",
        st->files, st->files_rewritten, st->functions,
        st->functions_rewritten, st->sites, st->refreshes, st->inputs);
    if (n < 0) die("report format failed");
    f = fopen(path, "wb");
    if (!f) die("cannot open report");
    if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) die("report write failed");
    fclose(f);
}

/* --self-test: one function, exact expected text and idempotence. */
static int self_test(void)
{
    static const char *in =
        "void L_00000001(CPU *restrict c)\n"
        "{\n"
        "    uint32_t eax = c->eax, ebx = c->ebx, esi = c->esi;\n"
        "    eax = rd32((ebx + 0xFFFFFFF8u));\n"
        "    wr32((eax + 0x00000008u), eax);\n"
        "    wr32((eax + 0x00000020u), ebx);\n"
        "    wr32((eax + 0x00000024u), ebx);\n"
        "    wr32((eax + 0x00000028u), ebx);\n"
        "    eax = rd32((eax + 0x0000002Cu));\n"
        "    eax = rd32((ebx + 0x00000004u)); wr32((eax + 0x00000030u), ebx);\n"
        "    x87_st_f32(c, (ebx + 0x0000000Cu), 1.0);\n"
        "    x87_st_f64(c, (eax + 0x00000038u), 2.0);\n"
        "    x87_ext d = x87_ld_f32((ebx + 0x0000003Cu));\n"
        "    x87_ext e = x87_ld_f64((eax + 0x00000040u));\n"
        "    eax = (uint32_t)(WC3_POP_ESP(c, esp));\n"
        "    ebx = rd32((eax));\n"
        "    wr32((ebx + 0x00000010u), eax);\n"
        "    esi += 4; wr32((esi + 0x00000050u), eax);\n"
        "    wr32((esi + 0x00000054u), ebx);\n"
        "    wr32((esi + 0x00000058u), eax);\n"
        "    c->eax = eax;\n"
        "}\n";
    static const char *want[] = {
        "uint8_t *h_eax = (uint8_t *)guest_host_ptr(eax);",
        "uint8_t *h_ebx = (uint8_t *)guest_host_ptr(ebx);",
        "uint8_t *h_esi = (uint8_t *)guest_host_ptr(esi);",
        "eax = rd32_h(h_ebx, -8);",
        "wr32_h(h_eax, 8, (uint32_t)(eax + 0x8u), eax);",
        "wr32_h(h_eax, 32, (uint32_t)(eax + 0x20u), ebx);",
        "eax = rd32_h(h_eax, 44);",
        "eax = rd32_h(h_ebx, 4);\n    h_eax = (uint8_t *)guest_host_ptr(eax);\n wr32_h(h_eax, 48, (uint32_t)(eax + 0x30u), ebx);",
        "x87_st_f32_h(c, h_ebx, 12, 1.0);",
        "x87_st_f64_h(c, h_eax, 56, 2.0);",
        "x87_ext d = x87_ld_f32_h(c, h_ebx, 60);",
        "x87_ext e = x87_ld_f64_h(c, h_eax, 64);",
        "ebx = rd32_h(h_eax, 0);",
        "wr32_h(h_ebx, 16, (uint32_t)(ebx + 0x10u), eax);",
        "esi += 4;\n    h_esi = (uint8_t *)guest_host_ptr(esi);\n wr32_h(h_esi, 80, (uint32_t)(esi + 0x50u), eax);",
        "wr32_h(h_esi, 84, (uint32_t)(esi + 0x54u), ebx);",
        "wr32_h(h_esi, 88, (uint32_t)(esi + 0x58u), eax);",
        "h_eax = (uint8_t *)guest_host_ptr(eax);",
        "h_ebx = (uint8_t *)guest_host_ptr(ebx);",
        NULL
    };
    char *fn = (char *)malloc(strlen(in) + 1);
    char *res;
    size_t n = strlen(in), sites = 0, refresh = 0;
    int i, ok = 1;
    strcpy(fn, in);
    res = fn;
    lf_gpr_host(&res, &n, &sites, &refresh);
    if (res == fn) {
        fprintf(stderr, "gpr_host self-test: no rewrite\n");
        ok = 0;
    }
    for (i = 0; want[i]; i++) {
        if (!has(res, n, want[i])) {
            fprintf(stderr, "gpr_host self-test: missing %s\n", want[i]);
            ok = 0;
        }
    }
    if (sites != 17) {
        fprintf(stderr, "gpr_host self-test: sites=%zu, want 17\n", sites);
        ok = 0;
    }
    if (refresh != 6) {
        fprintf(stderr, "gpr_host self-test: refreshes=%zu, want 6\n", refresh);
        ok = 0;
    }
    if (ok) {
        char *again = (char *)malloc(n + 1);
        size_t an = n, asites = 0, arefresh = 0;
        memcpy(again, res, n + 1);
        lf_gpr_host(&again, &an, &asites, &arefresh);
        if (an != n || memcmp(again, res, n) != 0) {
            fprintf(stderr, "gpr_host self-test: not idempotent\n");
            ok = 0;
        }
        if (again != res) free(again);
    }
    if (res != fn) free(res);
    else free(fn);
    if (!ok) return 1;
    printf("gpr_host self-test: ok (sites=%zu, refreshes=%zu)\n",
           sites, refresh);
    return 0;
}

int main(int argc, char **argv)
{
    const char *inputs = NULL, *out_dir = NULL, *report = NULL;
    int quiet = 0, i;
    Stats st = { 0 };
    char **paths = NULL;
    size_t npaths = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--self-test")) return self_test();
        else if (!strcmp(argv[i], "--inputs") && i + 1 < argc) inputs = argv[++i];
        else if (!strcmp(argv[i], "--out-dir") && i + 1 < argc) out_dir = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else {
            fprintf(stderr, "gpr_host: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (!inputs || !out_dir) {
        fprintf(stderr, "usage: gpr_host --inputs LIST --out-dir DIR "
                        "[--report JSON] [--quiet]\n");
        return 2;
    }

    load_paths(inputs, &paths, &npaths);
    st.inputs = npaths;
    for (i = 0; i < (int)npaths; i++) {
        size_t n = 0;
        char *src = read_file(paths[i], &n);
        char *dst = NULL;
        char outpath[4096];
        snprintf(outpath, sizeof outpath, "%s/%s", out_dir,
                 path_base(paths[i]));
        transform_text(src, n, &dst, &st);
        st.files++;
        if (dst && (dst != src)) {
            write_file(outpath, dst, strlen(dst));
            st.files_rewritten++;
        } else {
            write_file(outpath, src, n);
        }
        free(dst);
        free(src);
    }
    for (i = 0; i < (int)npaths; i++) free(paths[i]);
    free(paths);
    if (report) write_report(report, &st);
    if (!quiet)
        printf("gpr_host: files=%zu rewritten=%zu functions=%zu "
               "rewritten=%zu sites=%zu refreshes=%zu\n",
               st.files, st.files_rewritten, st.functions,
               st.functions_rewritten, st.sites, st.refreshes);
    return 0;
}

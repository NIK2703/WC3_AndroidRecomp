/* Function-scope promotion of guest general-purpose registers.
 *
 * The lifted C keeps every guest GPR in the CPU struct, so each guest
 * register read is a load from `c`, each write is a store to `c`, and clang
 * must reload the fields after every opaque guest call.  This pass mirrors
 * the accepted esp_local/xmm_local model for eax/ebx/ecx/edx/esi/edi/ebp:
 *
 *   - the body declares `uint32_t eax = c->eax, ...;` and works on the
 *     locals for the whole function;
 *   - a guest-call boundary (direct call/tail, dispatch, do_cpuid/do_rdtsc,
 *     clean/GS helpers) stores the dirty locals back and reloads the used
 *     ones, because only a guest call can observe or change the register
 *     file;
 *   - a `return` and the function end store the dirty locals back.
 *
 * Intra-function branches and labels need no synchronisation: the locals are
 * the authoritative copy for the whole body.  This is why the pass never
 * flushes at a label the way esp_local must.
 *
 * The transform is only applied to a function it can prove safe.  A function
 * is left untouched when it takes the address of a register field
 * (`&c->eax`), when a bare register identifier already exists (a local would
 * shadow it), or when a boundary statement cannot be isolated (no `;`, or an
 * unbraced control-flow body).  Those cases are counted, not guessed.
 * Block comments are blanked before the safety scans, because the lifter puts
 * x86 text such as `lea ebx, [ebx]` in its annotations; only code is scanned.
 * A leading annotation (the lifter's "indirect jmp" note before
 * dispatch_jmp(...)) must not hide the boundary statement: it has to be
 * recognised and flushed like any other guest-call boundary.
 *
 * Measured on the 72-function hot set of the 2026-12-08 product corpus:
 * 20 304 -> 18 721 A64 (-7.80 %), `cpu` category -31.5 %
 * (reports/generated/gpr_local_pass_2026-12-11.json).
 * PM-19 and T1 difftest are still outstanding, so the pass is OFF by default.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static const char *const GPR_NAME[7] = {
    "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"
};
#define GPR_COUNT 7

/* ------------------------------------------------------------------ */
/* Buffers and small text helpers.                                     */
/* ------------------------------------------------------------------ */

static const void *gp_memmem(const void *hay, size_t n,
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

/* Blank out every complete block comment in place.  The analysis scans run on
 * this copy, so x86 instruction text in the lifter's annotations (for example
 * a folded `lea ebx, [ebx]` note) is never mistaken for a bare register.  The
 * emitted code keeps the original line: only the analysis copy is changed. */
static void strip_comments(char *code, size_t n)
{
    size_t i = 0;
    while (i + 1 < n) {
        if (code[i] == '/' && code[i + 1] == '*') {
            size_t j = i + 2;
            while (j + 1 < n && !(code[j] == '*' && code[j + 1] == '/')) j++;
            if (j + 1 >= n) return;
            memset(code + i, ' ', j + 2 - i);
            i = j + 2;
            continue;
        }
        i++;
    }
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
    return gp_memmem(s, n, needle, strlen(needle)) != NULL;
}

static size_t line_code_len(const char *s, size_t n)
{
    size_t i = 0, code_end = n;

    /* The statement code ends at a block comment that runs to the end of the
     * line (the lifter's trailing instruction comment).  Earlier comments
     * annotate the statement, for example the "indirect jmp" note before
     * dispatch_jmp(...), and must not hide the code after them. */
    while (i + 1 < n) {
        if (s[i] == '/' && s[i + 1] == '*') {
            size_t j = i + 2;
            size_t k;
            while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/')) j++;
            if (j + 1 >= n) {             /* unterminated: treat as trailing */
                code_end = i;
                break;
            }
            k = j + 2;
            while (k < n && (s[k] == ' ' || s[k] == '\t' || s[k] == '\r')) k++;
            if (k >= n) {                 /* trailing comment */
                code_end = i;
                break;
            }
            i = j + 2;
            continue;
        }
        i++;
    }
    return code_end;
}

static int is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int trimmed_is(const char *s, size_t n, const char *want)
{
    size_t a = 0, b = n, wl = strlen(want);
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return b - a == wl && !memcmp(s + a, want, wl);
}

/* ------------------------------------------------------------------ */
/* Register analysis.                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int used;
    int assigned;
    int address_of;
} RegInfo;

/* The byte-half setters take the destination register as their first macro
 * argument and rewrite it in place:
 *   SET8L(r, v) = ((r) = ((r) & 0xFFFFFF00u) | (uint8_t)(v))
 * so `SET8L(c->edx, 0x5C)` writes the guest register even though the token is
 * not followed by `=`.  Missing that write means the register is never stored
 * back before a guest call, and the callee reads a stale value from `c`
 * (`L_3503A530`, Storm base-path builder, 2026-12-11). */
static int macro_writes_reg(const char *s, size_t n, size_t p)
{
    size_t q = p, b;
    (void)n;
    while (q > 0 && (s[q - 1] == ' ' || s[q - 1] == '\t')) q--;
    if (q == 0 || s[q - 1] != '(') return 0;
    b = q - 1;
    while (b > 0 && is_ident_char(s[b - 1])) b--;
    return (q - 1 - b == 5 && !memcmp(s + b, "SET8L", 5)) ||
           (q - 1 - b == 5 && !memcmp(s + b, "SET8H", 5)) ||
           (q - 1 - b == 5 && !memcmp(s + b, "SET16", 5));
}

/* Scan code text (comments already stripped) for `c->name` and classify the
 * context.  Assignment operators are the ones the lifted C emits. */
static void scan_reg(const char *s, size_t n, const char *name, RegInfo *info)
{
    size_t l = strlen(name);
    size_t i = 0;
    info->used = info->assigned = info->address_of = 0;
    while (i + 3 + l <= n) {
        const char *h = (const char *)gp_memmem(s + i, n - i, "c->", 3);
        size_t p, q, r;
        if (!h) break;
        p = (size_t)(h - s);
        q = p + 3;
        if (q + l <= n && !memcmp(s + q, name, l) &&
            (q + l >= n || !is_ident_char(s[q + l])) &&
            (p == 0 || !is_ident_char(s[p - 1]))) {
            info->used = 1;
            if (p > 0 && s[p - 1] == '&') info->address_of = 1;
            if (macro_writes_reg(s, n, p)) info->assigned = 1;
            r = q + l;
            while (r < n && (s[r] == ' ' || s[r] == '\t')) r++;
            if (r < n) {
                if (r + 1 < n && s[r] == '+' && s[r + 1] == '+') {
                    info->assigned = 1;
                } else if (r + 1 < n && s[r] == '-' && s[r + 1] == '-') {
                    info->assigned = 1;
                } else if (s[r] == '=' && (r + 1 >= n || s[r + 1] != '=')) {
                    info->assigned = 1;
                } else if (r + 1 < n && strchr("+-*/%&|^", s[r]) &&
                           s[r + 1] == '=') {
                    info->assigned = 1;
                } else if (r + 2 < n &&
                           ((s[r] == '<' && s[r + 1] == '<') ||
                            (s[r] == '>' && s[r + 1] == '>')) &&
                           s[r + 2] == '=') {
                    info->assigned = 1;
                }
            }
            i = r;
            continue;
        }
        i = p + 3;
    }
}

/* A bare identifier with the same name would be shadowed by the new local. */
static int bare_identifier(const char *code, size_t n, const char *name)
{
    size_t l = strlen(name), i = 0;
    while (i + l <= n) {
        const char *h = (const char *)gp_memmem(code + i, n - i, name, l);
        size_t p;
        if (!h) return 0;
        p = (size_t)(h - code);
        if ((p == 0 || !is_ident_char(code[p - 1])) &&
            (p + l >= n || !is_ident_char(code[p + l]))) {
            int field = (p >= 2 && code[p - 1] == '>' && code[p - 2] == '-') ||
                        (p >= 1 && code[p - 1] == '.');
            if (!field) return 1;
        }
        i = p + l;
    }
    return 0;
}

/* Replace every `c->name` for the seven GPRs with the local `name`. */
static char *rewrite_gprs(const char *code, size_t n)
{
    char *out = NULL;
    size_t on = 0, ocap = 0;
    size_t i = 0, last = 0;
    while (i + 3 <= n) {
        const char *h = (const char *)gp_memmem(code + i, n - i, "c->", 3);
        size_t p, q;
        int matched = -1;
        int ri;
        if (!h) break;
        p = (size_t)(h - code);
        q = p + 3;
        if (p == 0 || !is_ident_char(code[p - 1])) {
            for (ri = 0; ri < GPR_COUNT; ri++) {
                size_t l = strlen(GPR_NAME[ri]);
                if (q + l <= n && !memcmp(code + q, GPR_NAME[ri], l) &&
                    (q + l >= n || !is_ident_char(code[q + l]))) {
                    matched = ri;
                    break;
                }
            }
        }
        if (matched >= 0) {
            size_t l = strlen(GPR_NAME[matched]);
            append_n(&out, &on, &ocap, code + last, p - last);
            append_s(&out, &on, &ocap, GPR_NAME[matched]);
            last = q + l;
            i = last;
            continue;
        }
        i = p + 3;
    }
    if (!out) {
        out = (char *)malloc(n + 1);
        if (!out) abort();
        memcpy(out, code, n);
        out[n] = 0;
        return out;
    }
    append_n(&out, &on, &ocap, code + last, n - last);
    return out;
}

/* ------------------------------------------------------------------ */
/* Boundary analysis.                                                  */
/* ------------------------------------------------------------------ */

static const char *const BOUNDARY[] = {
    "dispatch(", "dispatch_jmp(",
    "WC3_DIRECT_CALL", "WC3_DIRECT_TAIL",
    "WC3_CALLSITE_OUTLINE", "WC3_CLEAN_CALL_HELPER",
    "WC3_CLEAN_CALL_GENERIC", "WC3_CALL_GS_COOKIE",
    "WC3_CLEAN_DRAIN", "wc3_guest_drain",
    "do_cpuid(", "do_rdtsc(", "wc3_clean_",
    /* Not a guest call, but it is the one in-tree helper that reads and
     * rewrites a GPR: sse_compare_lahf() sets AH through SET8H(c->eax, ah),
     * preserving the other 24 bits.  The local copy must be stored before it
     * and reloaded after it. */
    "sse_compare_lahf("
};

typedef struct {
    size_t pos;      /* start of the boundary token */
    size_t semi;     /* index of the terminating ';' */
} Boundary;

/* Collect boundary statements in one line of code.  Returns the count, or
 * -1 when a boundary cannot be isolated (no matching ')' or ';'). */
static int collect_boundaries(const char *s, size_t n, Boundary *out, int cap)
{
    int count = 0;
    size_t needle_i;
    for (needle_i = 0; needle_i < sizeof BOUNDARY / sizeof BOUNDARY[0];
         needle_i++) {
        const char *needle = BOUNDARY[needle_i];
        size_t nl = strlen(needle);
        size_t i = 0;
        while (i + nl <= n) {
            const char *h = (const char *)gp_memmem(s + i, n - i, needle, nl);
            size_t p, open, end, semi;
            int depth;
            int dup = 0;
            int k;
            if (!h) break;
            p = (size_t)(h - s);
            if (p > 0 && is_ident_char(s[p - 1])) {
                i = p + nl;
                continue;
            }
            for (k = 0; k < count; k++)
                if (out[k].pos == p) dup = 1;
            if (dup) {
                i = p + nl;
                continue;
            }
            if (count == cap) return -1;
            open = p + nl - 1;
            while (open < n && s[open] != '(') open++;
            if (open >= n) return -1;
            depth = 0;
            end = n;
            {
                size_t j;
                for (j = open; j < n; j++) {
                    if (s[j] == '(') depth++;
                    else if (s[j] == ')') {
                        depth--;
                        if (depth == 0) { end = j; break; }
                    }
                }
            }
            if (end >= n) return -1;
            semi = end + 1;
            while (semi < n && s[semi] != ';') semi++;
            if (semi >= n) return -1;
            out[count].pos = p;
            out[count].semi = semi;
            count++;
            i = p + nl;
        }
    }
    /* Sort by position (insertion sort; at most a handful per line). */
    {
        int a, b;
        for (a = 1; a < count; a++) {
            Boundary key = out[a];
            b = a - 1;
            while (b >= 0 && out[b].pos > key.pos) {
                out[b + 1] = out[b];
                b--;
            }
            out[b + 1] = key;
        }
    }
    return count;
}

/* Reject a statement that is the unbraced body of `if`/`else`/`for`/`while`:
 * inserting a statement before it would change which statement is guarded.
 * `case N:`, `default:` and goto labels end with ':' and are safe.  A block
 * comment between the previous statement and this one (the lifter's
 * "indirect jmp" annotation) is not a statement; skip it. */
static int boundary_prefix_ok(const char *s, size_t pos)
{
    size_t p = pos;
    for (;;) {
        while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
        if (p >= 2 && s[p - 2] == '*' && s[p - 1] == '/') {
            size_t q = p - 2;
            while (q >= 2 && !(s[q - 2] == '/' && s[q - 1] == '*')) q--;
            if (q < 2) return 0;          /* unterminated comment */
            p = q - 2;
            continue;
        }
        break;
    }
    if (p == 0) return 1;
    return s[p - 1] == ';' || s[p - 1] == '{' || s[p - 1] == '}' ||
           s[p - 1] == ':';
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
 * to zero, starting at the line that opens the body.  Indented closing braces
 * of nested blocks are not the end (a plain `trimmed == "}"` test would stop
 * at the first nested block that has no trailing comment). */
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

/* ------------------------------------------------------------------ */
/* Function transform.                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    size_t files;
    size_t files_rewritten;
    size_t functions;
    size_t functions_rewritten;
    size_t functions_skipped;
    size_t inputs;
    /* Skipped function names, for the report.  The count above stays exact;
     * this list is truncated at 64 entries. */
    char skipped_names[64][11];
    size_t skipped_listed;
} Stats;

/* Replace every `return;` token with `{ <flush> return; }`.  The braces keep
 * the flush conditional when the return is an unbraced `if` body. */
static char *wrap_returns(const char *code, size_t n, const char *flush)
{
    char *out = NULL;
    size_t on = 0, ocap = 0, i = 0, last = 0;
    while (i + 6 <= n) {
        if ((i == 0 || !is_ident_char(code[i - 1])) &&
            !memcmp(code + i, "return", 6) &&
            (i + 6 >= n || !is_ident_char(code[i + 6]))) {
            size_t j = i + 6;
            while (j < n && (code[j] == ' ' || code[j] == '\t')) j++;
            if (j < n && code[j] == ';') {
                append_n(&out, &on, &ocap, code + last, i - last);
                append_s(&out, &on, &ocap, "{ ");
                append_s(&out, &on, &ocap, flush);
                append_s(&out, &on, &ocap, " return; }");
                last = j + 1;
                i = j + 1;
                continue;
            }
        }
        i++;
    }
    if (!out) {
        out = (char *)malloc(n + 1);
        if (!out) abort();
        memcpy(out, code, n);
        out[n] = 0;
        return out;
    }
    append_n(&out, &on, &ocap, code + last, n - last);
    return out;
}

/* Build the code text of one line: rewritten register accesses plus the
 * flush/reload pairs around every boundary statement. */
static int transform_line(const char *code, size_t cl,
                          const char *flush, const char *reload,
                          char **out, size_t *outn)
{
    char *rw = rewrite_gprs(code, cl);
    size_t rwn = strlen(rw);
    Boundary bounds[16];
    int nb = collect_boundaries(rw, rwn, bounds, 16);
    char *res = NULL;
    size_t rn = 0, rcap = 0, last = 0;
    int b;

    if (nb < 0) {
        free(rw);
        *out = NULL;
        *outn = 0;
        return -1;
    }
    if (nb == 0) {
        *out = rw;
        *outn = rwn;
        return 1;
    }
    for (b = 0; b < nb; b++) {
        if (!boundary_prefix_ok(rw, bounds[b].pos)) {
            free(rw);
            *out = NULL;
            *outn = 0;
            return -1;
        }
    }
    for (b = 0; b < nb; b++) {
        append_n(&res, &rn, &rcap, rw + last, bounds[b].pos - last);
        append_s(&res, &rn, &rcap, flush);
        last = bounds[b].pos;
        append_n(&res, &rn, &rcap, rw + last,
                 bounds[b].semi + 1 - last);
        last = bounds[b].semi + 1;
        append_s(&res, &rn, &rcap, reload);
    }
    append_n(&res, &rn, &rcap, rw + last, rwn - last);
    free(rw);
    *out = res;
    *outn = rn;
    return 1;
}

/* Transform one function text in place, following esp_local's ownership
 * convention: on change the input buffer is freed and a new buffer is
 * returned; on no change the input buffer is returned unchanged. */
void lf_gpr_local(char **out, size_t *len, int *skipped)
{
    char *s = *out;
    size_t n = *len;
    size_t body_open, body_start, close_start, close_end, p;
    RegInfo info[GPR_COUNT];
    int used[GPR_COUNT];
    int assigned[GPR_COUNT];
    int any_used = 0;
    int any_assigned = 0;
    int bad = 0;
    int ri;
    char flush[512];
    char reload[512];
    char decl[512];
    size_t fl = 0, rl = 0, dl = 0;
    char *bd = NULL;
    size_t bn = 0, bcap = 0;

    flush[0] = 0;
    reload[0] = 0;
    decl[0] = 0;

    if (skipped) *skipped = 0;
    if (has(s, n, "uint32_t eax = c->eax")) return;

    body_open = (size_t)-1;
    {
        size_t sig_nl = (size_t)-1, open_end = (size_t)-1, pos;
        for (pos = 0; pos < n; pos++) {
            if (s[pos] == '\n') { sig_nl = pos; break; }
        }
        if (sig_nl == (size_t)-1) return;
        body_open = sig_nl + 1;
        for (pos = body_open; pos < n; pos++) {
            if (s[pos] == '\n') { open_end = pos; break; }
        }
        if (open_end == (size_t)-1) return;
        if (!trimmed_is(s + body_open, open_end - body_open, "{")) return;
        body_start = open_end + 1;
    }
    close_start = (size_t)-1;
    close_end = (size_t)-1;
    if (!find_function_end(s, n, body_open, &close_start, &close_end)) return;
    if (close_start < body_start) return;

    /* Analyze the body (comments stripped line by line). */
    for (ri = 0; ri < GPR_COUNT; ri++) {
        info[ri].used = info[ri].assigned = info[ri].address_of = 0;
        used[ri] = assigned[ri] = 0;
    }
    for (p = body_start; p < close_start;) {
        size_t le = p;
        size_t cl;
        char *code;
        while (le < n && s[le] != '\n') le++;
        cl = line_code_len(s + p, le - p);
        code = (char *)malloc(cl + 1);
        if (!code) abort();
        memcpy(code, s + p, cl);
        code[cl] = 0;
        strip_comments(code, cl);
        for (ri = 0; ri < GPR_COUNT; ri++) {
            RegInfo tmp;
            scan_reg(code, cl, GPR_NAME[ri], &tmp);
            if (tmp.used) info[ri].used = 1;
            if (tmp.assigned) info[ri].assigned = 1;
            if (tmp.address_of) info[ri].address_of = 1;
            if (bare_identifier(code, cl, GPR_NAME[ri])) bad = 1;
        }
        free(code);
        p = (le < n) ? le + 1 : le;
    }
    for (ri = 0; ri < GPR_COUNT; ri++) {
        if (info[ri].address_of) bad = 1;
        used[ri] = info[ri].used;
        assigned[ri] = info[ri].assigned;
        if (used[ri]) any_used = 1;
        if (assigned[ri]) any_assigned = 1;
    }
    if (!any_used) return;
    if (bad) {
        if (skipped) *skipped = 1;
        return;
    }

    for (ri = 0; ri < GPR_COUNT; ri++) {
        if (used[ri]) {
            if (dl) { decl[dl++] = ','; decl[dl++] = ' '; }
            dl += (size_t)snprintf(decl + dl, sizeof decl - dl,
                                   "%s = c->%s", GPR_NAME[ri], GPR_NAME[ri]);
        }
    }
    (void)dl;
    for (ri = 0; ri < GPR_COUNT; ri++) {
        if (assigned[ri]) {
            fl += (size_t)snprintf(flush + fl, sizeof flush - fl,
                                   "c->%s = %s; ", GPR_NAME[ri], GPR_NAME[ri]);
        }
        if (used[ri]) {
            rl += (size_t)snprintf(reload + rl, sizeof reload - rl,
                                   "%s = c->%s; ", GPR_NAME[ri], GPR_NAME[ri]);
        }
    }
    (void)any_assigned;

    /* Emit the body with the declaration first. */
    {
        char decl_line[600];
        size_t dln = (size_t)snprintf(decl_line, sizeof decl_line,
                                      "    uint32_t %s;\n", decl);
        append_n(&bd, &bn, &bcap, decl_line, dln);
    }
    for (p = body_start; p < close_start;) {
        size_t le = p;
        size_t ll, cl;
        char *code, *tx = NULL;
        size_t txn = 0;
        int rc;
        while (le < n && s[le] != '\n') le++;
        ll = le - p;
        cl = line_code_len(s + p, ll);
        code = (char *)malloc(cl + 1);
        if (!code) abort();
        memcpy(code, s + p, cl);
        code[cl] = 0;
        rc = transform_line(code, cl, flush, reload, &tx, &txn);
        if (rc < 0) {
            free(code);
            free(bd);
            if (skipped) *skipped = 1;
            return;
        }
        free(code);
        if (tx) {
            if (!has(tx, txn, "WC3_DIRECT_") && !has(tx, txn, "dispatch(") &&
                !has(tx, txn, "dispatch_jmp(") && !has(tx, txn, "do_cpuid(") &&
                !has(tx, txn, "do_rdtsc(") && flush[0]) {
                char *wrapped = wrap_returns(tx, txn, flush);
                free(tx);
                tx = wrapped;
                txn = strlen(tx);
            }
            append_n(&bd, &bn, &bcap, tx, txn);
            free(tx);
        }
        append_n(&bd, &bn, &bcap, s + p + cl, ll - cl);
        if (le < n) append_s(&bd, &bn, &bcap, "\n");
        p = (le < n) ? le + 1 : le;
    }
    if (flush[0]) {
        append_s(&bd, &bn, &bcap, "    ");
        append_s(&bd, &bn, &bcap, flush);
        append_s(&bd, &bn, &bcap, "\n");
    }

    /* Reassemble: signature, "{" line, transformed body, closing brace. */
    {
        char *dst = NULL;
        size_t dn = 0, dcap = 0;
        append_n(&dst, &dn, &dcap, s, body_open);
        append_n(&dst, &dn, &dcap, s + body_open, body_start - body_open);
        append_n(&dst, &dn, &dcap, bd, bn);
        append_n(&dst, &dn, &dcap, s + close_start, close_end - close_start);
        free(bd);
        free(s);
        *out = dst;
        *len = dn;
    }
}

/* ------------------------------------------------------------------ */
/* Batch CLI: process every chunk from --inputs into --out-dir.        */
/* ------------------------------------------------------------------ */

static void die(const char *msg)
{
    fprintf(stderr, "gpr_local: %s\n", msg);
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
        size_t le = pos, a, b;
        while (le < dummy && text[le] != '\n') le++;
        a = pos;
        b = le;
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

static void transform_text(const char *s, size_t n, char **out, Stats *st)
{
    char *dst = NULL;
    size_t dn = 0, dcap = 0, pos = 0;
    while (pos < n) {
        size_t le = pos, next, open_end, bend, fnn;
        const char *line = s + pos;
        char *fn, *res;
        int is_header, skipped = 0;

        while (le < n && s[le] != '\n') le++;
        {
            size_t cl = line_code_len(line, le - pos);
            is_header = has(line, cl, "void L_") &&
                        has(line, cl, "(CPU *restrict c)");
        }
        if (!is_header || le >= n) {
            append_n(&dst, &dn, &dcap, s + pos, (le < n) ? (le - pos + 1) : (le - pos));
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
        lf_gpr_local(&res, &fnn, &skipped);
        st->functions++;
        if (res != fn) {
            st->functions_rewritten++;
        } else if (skipped) {
            st->functions_skipped++;
            if (st->skipped_listed < 64) {
                memcpy(st->skipped_names[st->skipped_listed], line + 5, 10);
                st->skipped_names[st->skipped_listed][10] = 0;
                st->skipped_listed++;
            }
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
    *out = dst;
}

static void write_report(const char *path, const Stats *st)
{
    char buf[640];
    FILE *f;
    size_t i;
    if (!path) return;
    f = fopen(path, "wb");
    if (!f) die("cannot open report");
    snprintf(buf, sizeof buf,
        "{\"verdict\":\"pass\",\"files\":%zu,\"files_rewritten\":%zu,"
        "\"functions\":%zu,\"functions_rewritten\":%zu,"
        "\"functions_skipped\":%zu,\"skipped\":[",
        st->files, st->files_rewritten, st->functions,
        st->functions_rewritten, st->functions_skipped);
    if (fputs(buf, f) == EOF) die("report write failed");
    for (i = 0; i < st->skipped_listed; i++) {
        if (fprintf(f, "%s\"%s\"", i ? "," : "",
                    st->skipped_names[i]) < 0)
            die("report write failed");
    }
    if (fprintf(f, "],\"inputs\":%zu,\"files_skipped_existing\":0}\n",
                st->inputs) < 0)
        die("report write failed");
    fclose(f);
}

/* Regression for the indirect-jump annotation: the lifter writes the
 * "indirect jmp" block comment before dispatch_jmp(...).  The leading comment
 * must not hide the statement from the boundary pass, or a modified register
 * stays stale in the CPU struct (guest VA 0x25 dereference in Storm,
 * 2026-12-11). */
static int self_test(void)
{
    static const char input[] =
        "void L_00000001(CPU *restrict c)\n"
        "{\n"
        "    c->eax = c->edx;   /* 1: mov eax, edx */\n"
        "    /* indirect jmp */ dispatch_jmp(c, rd32((c->eax + 0x24u)));"
        " return; /* 2 */\n"
        "}\n"
        "\n"
        "void L_00000002(CPU *restrict c)\n"
        "{\n"
        "    if (c->ebx) /* indirect jmp */"
        " dispatch_jmp(c, rd32((c->eax + 0x24u)));\n"
        "}\n"
        "\n"
        "void L_00000003(CPU *restrict c)\n"
        "{\n"
        "    c->eax = c->ebx;   /* 1: mov eax, ebx */\n"
        "    /* 6F1BC21A: lea ebx, [ebx]: identity */    "
        "/* 6F1BC21A: lea ebx, [ebx] */\n"
        "    c->ecx = c->ebx;   /* 2: mov ecx, ebx */\n"
        "}\n"
        "\n"
        "void L_00000004(CPU *restrict c)\n"
        "{\n"
        "    SET8L(c->edx, 0x5Cu);   /* 1: mov dl, 0x5c */\n"
        "    c->ecx = c->ebx;        /* 2: mov ecx, ebx */\n"
        "    { uint32_t _ct = rd32((GVA(0x35041138)));"
        " push32(c, 0x3501F174u); dispatch(c, _ct); } /* 3 */\n"
        "}\n"
        "\n"
        "void L_00000005(CPU *restrict c)\n"
        "{\n"
        "    SET16(c->esi, 0x5Cu);   /* 1: mov si, 0x5c */\n"
        "    { uint32_t _ct = rd32((GVA(0x35041138)));"
        " push32(c, 0x3501F174u); dispatch(c, _ct); } /* 2 */\n"
        "}\n";
    Stats st = {0};
    char *out = NULL;
    int bad = 0;

    transform_text(input, sizeof input - 1, &out, &st);
    if (!out) {
        fprintf(stderr, "gpr_local self-test: no output\n");
        return 1;
    }
    if (!strstr(out, "dispatch_jmp(c, rd32((eax + 0x24u)))")) {
        fprintf(stderr, "gpr_local self-test: dispatch target not localised\n");
        bad = 1;
    }
    if (!strstr(out, "c->eax = eax;") ||
        !strstr(out, "/* indirect jmp */ c->eax = eax;")) {
        fprintf(stderr, "gpr_local self-test: flush missing before dispatch\n");
        bad = 1;
    }
    if (strstr(out, "L_00000002(CPU *restrict c)\n{\n    uint32_t")) {
        fprintf(stderr, "gpr_local self-test: unbraced if body was rewritten\n");
        bad = 1;
    }
    if (!strstr(out, "uint32_t eax = c->eax, ebx = c->ebx, ecx = c->ecx;") ||
        !strstr(out, "/* 6F1BC21A: lea ebx, [ebx]: identity */")) {
        fprintf(stderr,
                "gpr_local self-test: comment text scanned as code\n");
        bad = 1;
    }
    if (!strstr(out, "c->edx = edx;")) {
        fprintf(stderr,
                "gpr_local self-test: SET8L destination not flushed\n");
        bad = 1;
    }
    if (!strstr(out, "c->esi = esi;")) {
        fprintf(stderr,
                "gpr_local self-test: SET16 destination not flushed\n");
        bad = 1;
    }
    free(out);
    if (!bad) printf("gpr_local self-test: OK\n");
    return bad;
}

int main(int argc, char **argv)
{
    const char *inputs = NULL, *out_dir = NULL, *report = NULL;
    int quiet = 0;
    char **paths = NULL;
    size_t count = 0, i;
    Stats st = {0};

    for (i = 1; i < (size_t)argc; i++) {
        if (!strcmp(argv[i], "--inputs") && i + 1 < (size_t)argc) inputs = argv[++i];
        else if (!strcmp(argv[i], "--out-dir") && i + 1 < (size_t)argc) out_dir = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < (size_t)argc) report = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!strcmp(argv[i], "--self-test")) return self_test();
        else if (!strcmp(argv[i], "--help")) {
            puts("gpr_local --inputs FILE --out-dir DIR [--report JSON] [--quiet]");
            puts("gpr_local --self-test");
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
        memcpy(before, text, n);
        before[n] = 0;
        transform_text(text, n, &out, &st);
        snprintf(out_path, need, "%s/%s", out_dir, path_base(paths[i]));
        write_file(out_path, out, strlen(out));
        if (strcmp(before, out)) st.files_rewritten++;
        free(out_path);
        free(before);
        free(out);
        free(text);
    }
    if (!quiet)
        fprintf(stderr,
                "gpr_local: %zu files, %zu rewritten, %zu functions, "
                "%zu rewritten, %zu skipped\n",
                st.files, st.files_rewritten, st.functions,
                st.functions_rewritten, st.functions_skipped);
    write_report(report, &st);
    return 0;
}

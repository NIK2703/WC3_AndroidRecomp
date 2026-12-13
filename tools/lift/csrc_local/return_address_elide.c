/* return_address_elide.c - P0-6 return-address-store elimination.
 *
 * P0-6: replace a guest return-address store before a direct call with a bare
 * stack-slot adjustment, but only when the callee summary proves that the
 * target never reads the entry [esp] slot.  The analysis is deliberately
 * textual and conservative; see the Python reference for the safety boundary.
 *
 *   return_address_elide --lift IN --out OUT [--json REPORT] [--quiet]
 *   return_address_elide --self-test
 */
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sha256.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#define make_dir(p) mkdir((p), 0777)
#endif

#define HLE_LO 0x7F000000u
#define HLE_HI 0x7F100000u

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    char **v;
    size_t n;
    size_t cap;
} StrVec;

typedef struct {
    size_t start;
    size_t end;
    char va[9];
} FuncSpan;

typedef struct {
    char va[9];
    char *body;
    size_t body_len;
    int reads_return_address;
    StrVec tail_targets;
    int tail_unknown;
    /* Phase-A metadata: the cleanup performed by this function's normal
     * return paths, and the value resolved through direct tail calls.  The
     * value is the number of bytes removed from the caller's stack when
     * control returns (return address plus stdcall arguments). */
    int has_normal_ret;
    int normal_cleanup_known;
    long normal_cleanup;
    int cleanup_known;
    long cleanup;
} FuncInfo;

typedef struct {
    FuncInfo *v;
    size_t n;
    size_t cap;
} InfoVec;

/* Compact serf-result map for the two-phase mode.  Phase A (--index-out)
 * analyzes every function of the corpus once and writes "<VA> <0|1>" lines;
 * phase B (--index) only needs this map, so a per-chunk run no longer rebuilds
 * a local function index and loses every callee that lives in another chunk. */
typedef struct {
    char va[9];
    unsigned char reads;
} MapEntry;

typedef struct {
    MapEntry *v;
    size_t n;
    size_t cap;
} FlagMap;

typedef struct {
    size_t start;
    size_t end;
    int has_off;
    long off;
} ReadSpan;

typedef struct {
    long *v;
    size_t n;
    size_t cap;
    int unknown;
} StateSet;

typedef struct {
    char va[9];
    char before_sha[65];
    char after_sha[65];
} Change;

typedef struct {
    char *file;
    char *output;
    size_t functions;
    size_t call_sites;
    size_t elided;
    size_t skipped_reads_ra;
    size_t skipped_unknown;
    size_t skipped_hle;
    size_t changed_functions;
    Change *changes;
    size_t nchanges;
    size_t capchanges;
    StrVec errors;
} Report;

typedef struct {
    size_t start;
    size_t end;
    size_t push_start;
    size_t call_start;
    char ret[9];
    char target[9];
} CallSite;

static FuncInfo *info_lookup(InfoVec *v, const char *va);

/* Diagnostic counters for the call-aware stack analysis.  They are cheap
 * increments and are printed only when WC3_RA_DIAG is set. */
static unsigned long long ra_diag_calls_known;
static unsigned long long ra_diag_calls_unknown;
static unsigned long long ra_diag_calls_none;
static unsigned long long ra_diag_pop0_known;
static unsigned long long ra_diag_pop0_other;
static unsigned long long ra_diag_popunk_known;
static unsigned long long ra_diag_popunk_other;
static unsigned long long ra_diag_cleanup_known;
static unsigned long long ra_diag_cleanup_unknown;
static int ra_diag_threaded;

static void ra_diag_inc(unsigned long long *p)
{
#if defined(_WIN32)
    if (ra_diag_threaded) {
        InterlockedIncrement64((volatile LONG64 *)p);
        return;
    }
#endif
    (*p)++;
}

static void die(const char *msg)
{
    fprintf(stderr, "return_address_elide: %s\n", msg);
    exit(2);
}

static void die_oom(void)
{
    die("out of memory");
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) die_oom();
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)xrealloc(NULL, n);
    memcpy(p, s, n);
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)xrealloc(NULL, n + 1);
    memcpy(p, s, n);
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
    memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_str(Buf *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

static void buf_ch(Buf *b, char c)
{
    buf_add(b, &c, 1);
}

static char *buf_take(Buf *b)
{
    if (!b->p) return xstrdup("");
    return b->p;
}

static void strvec_push(StrVec *v, const char *s)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->v = (char **)xrealloc(v->v, v->cap * sizeof(*v->v));
    }
    v->v[v->n++] = xstrdup(s);
}

static void strvec_free(StrVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = v->cap = 0;
}

static int is_word(int c)
{
    return isalnum((unsigned char)c) || c == '_';
}

static int is_hex(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int is_space(int c)
{
    return isspace((unsigned char)c) != 0;
}

static size_t skip_ws(const char *s, size_t n, size_t p)
{
    while (p < n && is_space((unsigned char)s[p])) p++;
    return p;
}

static int starts_line(const char *s, size_t p)
{
    return p == 0 || s[p - 1] == '\n';
}

/* Returns the end of the function header (after the opening brace), or 0. */
static size_t function_header_at(const char *s, size_t n, size_t p,
                                 char va[9])
{
    size_t i = p;
    if (!starts_line(s, p)) return 0;
    if (i + 4 > n || memcmp(s + i, "void", 4) != 0) return 0;
    i += 4;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') return 0;
    i += 2;
    if (i + 8 > n) return 0;
    {
        int k;
        for (k = 0; k < 8; k++) {
            if (!is_hex((unsigned char)s[i + k])) return 0;
            va[k] = (char)toupper((unsigned char)s[i + k]);
        }
        va[8] = 0;
    }
    i += 8;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '(') return 0;
    i++;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i + 3 > n || memcmp(s + i, "CPU", 3) != 0) return 0;
    i += 3;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '*') return 0;
    i++;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i + 8 <= n && memcmp(s + i, "restrict", 8) == 0 &&
        (i + 8 == n || is_space((unsigned char)s[i + 8]))) {
        i += 8;
        while (i < n && is_space((unsigned char)s[i])) i++;
    }
    if (i >= n || s[i] != 'c') return 0;
    i++;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != ')') return 0;
    i++;
    while (i < n && is_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '{') return 0;
    return i + 1;
}

static FuncSpan *find_functions(const char *s, size_t n, size_t *out_n)
{
    FuncSpan *v = NULL;
    size_t count = 0, cap = 0, i;
    for (i = 0; i < n; i++) {
        char va[9];
        size_t end;
        if (s[i] != 'v') continue;
        if (i != 0 && s[i - 1] != '\n') continue;
        end = function_header_at(s, n, i, va);
        if (!end) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            v = (FuncSpan *)xrealloc(v, cap * sizeof(*v));
        }
        if (count > 0) v[count - 1].end = i;
        v[count].start = end;
        v[count].end = n;
        memcpy(v[count].va, va, 9);
        count++;
        i = end - 1;
    }
    *out_n = count;
    return v;
}

/* Strip comments and string contents in place.  The analysis only needs the
 * normalized line, so three temporary copies per source line were pure
 * allocation and copy overhead.  The order matches the old helpers: block
 * comments, then line comments, then string literals. */
static void clean_line_inplace(char *s)
{
    size_t i, w, n = strlen(s);

    i = w = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            size_t j = i + 2;
            while (j + 1 < n && !(s[j] == '*' && s[j + 1] == '/')) j++;
            i = (j + 1 < n) ? j + 2 : n;
            s[w++] = ' ';
        } else {
            s[w++] = s[i++];
        }
    }
    s[w] = '\0';
    n = w;

    for (i = 0; i + 1 < n; i++) {
        if (s[i] == '/' && s[i + 1] == '/') {
            s[i] = ' ';
            s[i + 1] = '\0';
            n = i + 1;
            break;
        }
    }

    i = w = 0;
    while (i < n) {
        if (s[i] == '"') {
            size_t j = i + 1;
            while (j < n) {
                if (s[j] == '\\') {
                    j += 2;
                    continue;
                }
                if (s[j] == '"') {
                    j++;
                    break;
                }
                j++;
            }
            if (j <= n && j > i + 1) {
                s[w++] = '"';
                s[w++] = '"';
                i = j;
                continue;
            }
        }
        s[w++] = s[i++];
    }
    s[w] = '\0';
}

static char *collapse_ws(const char *s, size_t n)
{
    Buf b = {0};
    size_t i = 0;
    int have = 0;
    while (i < n) {
        if (is_space((unsigned char)s[i])) {
            i++;
            continue;
        }
        if (have) buf_ch(&b, ' ');
        while (i < n && !is_space((unsigned char)s[i])) {
            buf_ch(&b, s[i]);
            i++;
        }
        have = 1;
    }
    return buf_take(&b);
}

static char *normalize_body(const char *s, size_t n)
{
    char *tmp = (char *)xrealloc(NULL, n + 1);
    char *out;
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    clean_line_inplace(tmp);
    out = collapse_ws(tmp, strlen(tmp));
    free(tmp);
    return out;
}

static void body_sha(const char *body, size_t n, char out[65])
{
    char *norm = normalize_body(body, n);
    unsigned char digest[32];
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, norm, strlen(norm));
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
    free(norm);
}

/* Parse a hexadecimal or decimal number with an optional u suffix. */
static int parse_number_at(const char *s, size_t n, size_t p, long *out,
                           size_t *end)
{
    size_t i = p;
    int base = 10;
    unsigned long v = 0;
    int any = 0;
    if (i + 1 < n && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        base = 16;
        i += 2;
        while (i < n && is_hex((unsigned char)s[i])) {
            int c = s[i];
            int d = (c >= '0' && c <= '9') ? c - '0'
                    : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                    : c - 'A' + 10;
            v = v * (unsigned long)base + (unsigned long)d;
            i++;
            any = 1;
        }
    } else {
        while (i < n && isdigit((unsigned char)s[i])) {
            v = v * 10u + (unsigned long)(s[i] - '0');
            i++;
            any = 1;
        }
    }
    if (!any) return 0;
    if (i < n && s[i] == 'u') i++;
    *out = (long)v;
    if (end) *end = i;
    return 1;
}

static int word_at(const char *s, size_t n, size_t p, const char *w,
                   size_t *end)
{
    size_t m = strlen(w);
    if (p >= n || s[p] != w[0]) return 0;
    if (p + m > n) return 0;
    if (memcmp(s + p, w, m) != 0) return 0;
    if (p > 0 && is_word((unsigned char)s[p - 1])) return 0;
    if (p + m < n && is_word((unsigned char)s[p + m])) return 0;
    if (end) *end = p + m;
    return 1;
}

static int hex8_at(const char *s, size_t n, size_t p, char out[9])
{
    size_t i;
    if (p + 8 > n) return 0;
    for (i = 0; i < 8; i++) {
        if (!is_hex((unsigned char)s[p + i])) return 0;
        out[i] = (char)toupper((unsigned char)s[p + i]);
    }
    out[8] = 0;
    return 1;
}

/* Match a direct-call macro name, including the leaf_call variants:
 * WC3_DIRECT_CALL, _DEPTH, _LEAF, _BARE, _CLEAN.  The suffix must be one of
 * the known forms and must end at a non-word character; this keeps a future
 * WC3_DIRECT_CALLSITE_* from being treated as a call here. */
static int direct_call_name_at(const char *s, size_t n, size_t p, size_t *end)
{
    static const char *const suffixes[] = {
        "_DEPTH", "_LEAF", "_BARE", "_CLEAN", NULL
    };
    size_t i, k;
    if (p + 15 > n || memcmp(s + p, "WC3_DIRECT_CALL", 15) != 0) return 0;
    if (p > 0 && is_word((unsigned char)s[p - 1])) return 0;
    i = p + 15;
    if (i < n && is_word((unsigned char)s[i])) {
        for (k = 0; suffixes[k]; k++) {
            size_t m = strlen(suffixes[k]);
            if (i + m <= n && memcmp(s + i, suffixes[k], m) == 0 &&
                (i + m == n || !is_word((unsigned char)s[i + m]))) {
                *end = i + m;
                return 1;
            }
        }
        return 0;
    }
    *end = i;
    return 1;
}

/* Match a direct-tail macro name, including _LEAF, _BARE and _DEPTH. */
static int direct_tail_name_at(const char *s, size_t n, size_t p, size_t *end)
{
    static const char *const suffixes[] = {
        "_LEAF", "_BARE", "_DEPTH", NULL
    };
    size_t i, k;
    if (p + 15 > n || memcmp(s + p, "WC3_DIRECT_TAIL", 15) != 0) return 0;
    if (p > 0 && is_word((unsigned char)s[p - 1])) return 0;
    i = p + 15;
    if (i < n && is_word((unsigned char)s[i])) {
        for (k = 0; suffixes[k]; k++) {
            size_t m = strlen(suffixes[k]);
            if (i + m <= n && memcmp(s + i, suffixes[k], m) == 0 &&
                (i + m == n || !is_word((unsigned char)s[i + m]))) {
                *end = i + m;
                return 1;
            }
        }
        return 0;
    }
    *end = i;
    return 1;
}

static int hex_any_at(const char *s, size_t n, size_t p, char **out,
                      size_t *end)
{
    size_t i = p;
    while (i < n && is_hex((unsigned char)s[i])) i++;
    if (i == p) return 0;
    *out = xstrndup(s + p, i - p);
    if (end) *end = i;
    return 1;
}

/* ---- stack-read parser ------------------------------------------------ */

static int read_match_at(const char *s, size_t n, size_t p, const char *reg,
                         size_t *end, int *has_off, long *off)
{
    size_t i;
    if (p > 0 && is_word((unsigned char)s[p - 1])) return 0;
    if (p + 2 > n || s[p] != 'r' || s[p + 1] != 'd') return 0;
    i = p + 2;
    if (i + 2 <= n && s[i] == '1' && s[i + 1] == '6') i += 2;
    else if (i + 2 <= n && s[i] == '3' && s[i + 1] == '2') i += 2;
    else if (i + 2 <= n && s[i] == '6' && s[i + 1] == '4') i += 2;
    else if (i + 1 <= n && s[i] == '8') i += 1;
    else return 0;
    i = skip_ws(s, n, i);
    if (i >= n || s[i] != '(') return 0;
    i++;
    i = skip_ws(s, n, i);
    if (i < n && s[i] == '(') {
        i++;
        i = skip_ws(s, n, i);
    }
    if (i + 5 > n || memcmp(s + i, "c->", 3) != 0) return 0;
    if (i + 3 + strlen(reg) > n || memcmp(s + i + 3, reg, strlen(reg)) != 0)
        return 0;
    i += 3 + strlen(reg);
    *has_off = 0;
    *off = 0;
    {
        size_t q = skip_ws(s, n, i);
        if (q < n && s[q] == '+') {
            long v;
            size_t ne;
            q = skip_ws(s, n, q + 1);
            if (!parse_number_at(s, n, q, &v, &ne)) return 0;
            *has_off = 1;
            *off = v;
            i = ne;
        }
    }
    i = skip_ws(s, n, i);
    if (i < n && s[i] == ')') i++;
    i = skip_ws(s, n, i);
    if (i >= n || s[i] != ')') return 0;
    i++;
    *end = i;
    return 1;
}

static ReadSpan *collect_reads(const char *s, size_t n, const char *reg,
                               size_t *out_n)
{
    ReadSpan *v = NULL;
    size_t count = 0, cap = 0, p = 0;
    while (p < n) {
        size_t end;
        int has_off;
        long off;
        if (read_match_at(s, n, p, reg, &end, &has_off, &off)) {
            if (count == cap) {
                cap = cap ? cap * 2 : 8;
                v = (ReadSpan *)xrealloc(v, cap * sizeof(*v));
            }
            v[count].start = p;
            v[count].end = end;
            v[count].has_off = has_off;
            v[count].off = off;
            count++;
            p = end;
        } else {
            p++;
        }
    }
    *out_n = count;
    return v;
}

static char *sub_spans(const char *s, size_t n, const ReadSpan *v, size_t nv)
{
    Buf b = {0};
    size_t p = 0, i;
    for (i = 0; i < nv; i++) {
        if (v[i].start < p) continue;
        buf_add(&b, s + p, v[i].start - p);
        buf_ch(&b, ' ');
        p = v[i].end;
    }
    if (p < n) buf_add(&b, s + p, n - p);
    return buf_take(&b);
}

/* ---- small textual matchers ------------------------------------------ */

static int find_push32(const char *s, size_t n, size_t from, size_t *start,
                       size_t *end, size_t *arg_start, size_t *arg_end)
{
    size_t p = from;
    while (p + 6 <= n) {
        size_t i;
        if (memcmp(s + p, "push32", 6) != 0) {
            p++;
            continue;
        }
        i = skip_ws(s, n, p + 6);
        if (i >= n || s[i] != '(') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != 'c') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ',') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        {
            size_t a = i;
            size_t q = i;
            while (q < n) {
                if (s[q] == ')') {
                    size_t z = skip_ws(s, n, q + 1);
                    if (z < n && s[z] == ';') {
                        *start = p;
                        *end = z + 1;
                        *arg_start = a;
                        *arg_end = q;
                        return 1;
                    }
                }
                q++;
            }
        }
        p++;
    }
    return 0;
}

static int find_pop32(const char *s, size_t n, size_t from, size_t *start,
                      size_t *end)
{
    size_t p = from;
    while (p < n) {
        size_t i, e;
        if (!word_at(s, n, p, "pop32", &e)) { p++; continue; }
        i = skip_ws(s, n, e);
        if (i >= n || s[i] != '(') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != 'c') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ')') { p++; continue; }
        *start = p;
        *end = i + 1;
        return 1;
    }
    return 0;
}

/* Find `c->esp <op> <number>`; op is "+=" or "-=". */
static int find_esp_op(const char *s, size_t n, const char *op,
                       size_t *start, long *value, size_t *end)
{
    size_t p = 0;
    size_t oplen = strlen(op);
    while (p + 5 <= n) {
        size_t i;
        if (memcmp(s + p, "c->esp", 6) != 0 ||
            (p > 0 && is_word((unsigned char)s[p - 1]))) {
            p++;
            continue;
        }
        i = skip_ws(s, n, p + 6);
        if (i + oplen > n || memcmp(s + i, op, oplen) != 0) {
            p++;
            continue;
        }
        i = skip_ws(s, n, i + oplen);
        if (parse_number_at(s, n, i, value, &i)) {
            *start = p;
            *end = i;
            return 1;
        }
        p++;
    }
    return 0;
}

/* Parse the epilogue form `c->esp += N; ... return;` on one line.  The
 * value is the number of bytes the lifted `ret` removes (return address and,
 * for stdcall, the arguments).  A line without a literal `+= N` is not a
 * clean ret and must keep the callee's cleanup unknown. */
static int parse_ret_cleanup(const char *s, size_t n, long *value)
{
    size_t p = 0;
    while (p < n) {
        size_t e, i, st, en;
        long v;
        if (!word_at(s, n, p, "return", &e)) { p++; continue; }
        i = skip_ws(s, n, e);
        if (i >= n || s[i] != ';') { p++; continue; }
        if (find_esp_op(s, p, "+=", &st, &v, &en)) {
            *value = v;
            return 1;
        }
        return 0;
    }
    return 0;
}

/* Remove every `c->esp <op> ...;` statement, matching the Python re.sub. */
static char *remove_esp_op(const char *s, size_t n, const char *op)
{
    Buf b = {0};
    size_t p = 0;
    size_t oplen = strlen(op);
    while (p < n) {
        if (memcmp(s + p, "c->esp", 6) == 0 &&
            (p == 0 || !is_word((unsigned char)s[p - 1]))) {
            size_t i = skip_ws(s, n, p + 6);
            if (i + oplen <= n && memcmp(s + i, op, oplen) == 0) {
                size_t e = i + oplen;
                while (e < n && s[e] != ';') e++;
                if (e < n && s[e] == ';') e++;
                buf_ch(&b, ' ');
                p = e;
                continue;
            }
        }
        buf_ch(&b, s[p]);
        p++;
    }
    return buf_take(&b);
}

static int has_esp_assign(const char *s, size_t n)
{
    size_t p = 0;
    while (p + 5 <= n) {
        if (memcmp(s + p, "c->esp", 6) == 0 &&
            (p == 0 || !is_word((unsigned char)s[p - 1]))) {
            size_t i = skip_ws(s, n, p + 6);
            if (i < n && s[i] == '=' &&
                (i + 1 >= n || s[i + 1] != '=')) return 1;
        }
        p++;
    }
    return 0;
}

/* Remove every `c->esp = ...;` statement. */
static char *remove_esp_assign(const char *s, size_t n)
{
    Buf b = {0};
    size_t p = 0;
    while (p < n) {
        if (memcmp(s + p, "c->esp", 6) == 0 &&
            (p == 0 || !is_word((unsigned char)s[p - 1]))) {
            size_t i = skip_ws(s, n, p + 6);
            if (i < n && s[i] == '=' &&
                (i + 1 >= n || s[i + 1] != '=')) {
                size_t q = i + 1;
                while (q < n && is_space((unsigned char)s[q])) q++;
                if (q < n && s[q] != ';') {
                    size_t e = q;
                    while (e < n && s[e] != ';') e++;
                    if (e < n && s[e] == ';') e++;
                    buf_ch(&b, ' ');
                    p = e;
                    continue;
                }
            }
        }
        buf_ch(&b, s[p]);
        p++;
    }
    return buf_take(&b);
}

static int has_ebp_assign(const char *s, size_t n)
{
    size_t p = 0;
    while (p + 5 <= n) {
        if (memcmp(s + p, "c->ebp", 6) == 0 &&
            (p == 0 || !is_word((unsigned char)s[p - 1]))) {
            size_t i = skip_ws(s, n, p + 6);
            if (i < n && s[i] == '=' &&
                (i + 1 >= n || s[i + 1] != '=')) return 1;
        }
        p++;
    }
    return 0;
}

/* `c->ebp = (uint32_t)(pop32(...))` frame restore. */
static int has_pop32_ebp_assign(const char *s, size_t n)
{
    size_t p = 0;
    while (p + 5 <= n) {
        size_t i;
        if (memcmp(s + p, "c->ebp", 6) != 0 ||
            (p > 0 && is_word((unsigned char)s[p - 1]))) {
            p++;
            continue;
        }
        i = skip_ws(s, n, p + 6);
        if (i >= n || s[i] != '=') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        if (!word_at(s, n, i, "uint32_t", &i)) { p++; continue; }
        i = skip_ws(s, n, i);
        if (i < n && s[i] == ')') { i = skip_ws(s, n, i + 1); }
        if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        if (word_at(s, n, i, "pop32", &i)) {
            i = skip_ws(s, n, i);
            if (i < n && s[i] == '(') return 1;
        }
        p++;
    }
    return 0;
}

/* `c->ebp = (uint32_t)(c->esp)` or `c->ebp = c->esp`. */
static int has_prologue(const char *s, size_t n)
{
    size_t p = 0;
    while (p + 5 <= n) {
        size_t i;
        if (memcmp(s + p, "c->ebp", 6) != 0 ||
            (p > 0 && is_word((unsigned char)s[p - 1]))) {
            p++;
            continue;
        }
        i = skip_ws(s, n, p + 6);
        if (i >= n || s[i] != '=') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        if (word_at(s, n, i, "uint32_t", &i)) {
            i = skip_ws(s, n, i);
            if (i < n && s[i] == ')') { i = skip_ws(s, n, i + 1); }
            if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        }
        if (i + 6 <= n && memcmp(s + i, "c->esp", 6) == 0) {
            size_t e = i + 6;
            if (e >= n || !is_word((unsigned char)s[e])) return 1;
        }
        p++;
    }
    return 0;
}

/* `c->esp = (uint32_t)(c->ebp)` */
static int has_esp_assign_ebp(const char *s, size_t n)
{
    size_t p = 0;
    while (p + 5 <= n) {
        size_t i;
        if (memcmp(s + p, "c->esp", 6) != 0 ||
            (p > 0 && is_word((unsigned char)s[p - 1]))) {
            p++;
            continue;
        }
        i = skip_ws(s, n, p + 6);
        if (i >= n || s[i] != '=') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        if (!word_at(s, n, i, "uint32_t", &i)) { p++; continue; }
        i = skip_ws(s, n, i);
        if (i < n && s[i] == ')') { i = skip_ws(s, n, i + 1); }
        if (i < n && s[i] == '(') { i = skip_ws(s, n, i + 1); }
        if (i + 6 <= n && memcmp(s + i, "c->ebp", 6) == 0) {
            size_t e = i + 6;
            if (e >= n || !is_word((unsigned char)s[e])) return 1;
        }
        p++;
    }
    return 0;
}

/* `c->esp = ... flags_add(c, c->esp, N) ...;` */
static int find_flags_add(const char *s, size_t n, long *value)
{
    size_t p = 0;
    while (p < n) {
        size_t e;
        if (!word_at(s, n, p, "flags_add", &e)) { p++; continue; }
        {
            size_t i = skip_ws(s, n, e);
            size_t stmt = p;
            size_t q;
            if (i >= n || s[i] != '(') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != 'c') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != ',') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (i + 6 > n || memcmp(s + i, "c->esp", 6) != 0) {
                p++;
                continue;
            }
            i = skip_ws(s, n, i + 6);
            if (i >= n || s[i] != ',') { p++; continue; }
            i = skip_ws(s, n, i + 1);
            if (!parse_number_at(s, n, i, value, &i)) { p++; continue; }
            i = skip_ws(s, n, i);
            if (i >= n || s[i] != ')') { p++; continue; }
            while (stmt > 0 && s[stmt - 1] != ';') stmt--;
            q = stmt;
            while (q < p) {
                if (memcmp(s + q, "c->esp", 6) == 0 &&
                    (q == 0 || !is_word((unsigned char)s[q - 1]))) {
                    size_t z = skip_ws(s, n, q + 6);
                    if (z < n && s[z] == '=') return 1;
                }
                q++;
            }
        }
        p++;
    }
    return 0;
}

static char *replace_literal(const char *s, size_t n, const char *lit)
{
    Buf b = {0};
    size_t p = 0;
    size_t m = strlen(lit);
    while (p < n) {
        if (p + m <= n && memcmp(s + p, lit, m) == 0) {
            buf_ch(&b, ' ');
            p += m;
        } else {
            buf_ch(&b, s[p]);
            p++;
        }
    }
    return buf_take(&b);
}

static int has_call(const char *s, size_t n)
{
    size_t p = 0;
    static const char *const names[] = {
        "dispatch", "dispatch_jmp", "WC3_DIRECT_CALL", "WC3_DIRECT_TAIL",
        "wc3_legacy_hle_call", "hle_call", NULL
    };
    while (p < n) {
        size_t start, end, i;
        int hit = 0, k;
        if (!(isalpha((unsigned char)s[p]) || s[p] == '_')) { p++; continue; }
        start = p;
        p++;
        while (p < n && is_word((unsigned char)s[p])) p++;
        end = p;
        for (k = 0; names[k]; k++) {
            if (strlen(names[k]) == end - start &&
                memcmp(s + start, names[k], end - start) == 0) {
                hit = 1;
                break;
            }
        }
        if (!hit) {
            size_t name_end;
            if ((direct_call_name_at(s, n, start, &name_end) ||
                 direct_tail_name_at(s, n, start, &name_end)) &&
                name_end == end)
                hit = 1;
        }
        if (!hit && end - start >= 4 &&
            memcmp(s + start, "hle_", 4) == 0) hit = 1;
        if (!hit) continue;
        i = skip_ws(s, n, end);
        if (i < n && s[i] == '(') return 1;
    }
    return 0;
}

static int has_dispatch_jmp(const char *s, size_t n)
{
    size_t p = 0;
    while (p < n) {
        size_t e;
        if (!word_at(s, n, p, "dispatch_jmp", &e)) { p++; continue; }
        e = skip_ws(s, n, e);
        if (e < n && s[e] == '(') return 1;
        p++;
    }
    return 0;
}

static int collect_direct_tails(const char *s, size_t n, StrVec *out)
{
    size_t p = 0;
    size_t before = out->n;
    while (p < n) {
        size_t e, i;
        char va[9];
        if (!direct_tail_name_at(s, n, p, &e)) { p++; continue; }
        i = skip_ws(s, n, e);
        if (i >= n || s[i] != '(') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') { p++; continue; }
        i += 2;
        if (!hex8_at(s, n, i, va)) { p++; continue; }
        i += 8;
        i = skip_ws(s, n, i);
        if (i >= n || s[i] != ',') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != 'c') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ')') { p++; continue; }
        strvec_push(out, va);
        p = i + 1;
    }
    return (int)(out->n - before);
}

static int collect_dispatch_tails(const char *s, size_t n, StrVec *out)
{
    size_t p = 0;
    size_t before = out->n;
    while (p < n) {
        size_t e, i;
        char va[9];
        if (!word_at(s, n, p, "dispatch_jmp", &e)) { p++; continue; }
        i = skip_ws(s, n, e);
        if (i >= n || s[i] != '(') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != 'c') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i >= n || s[i] != ',') { p++; continue; }
        i = skip_ws(s, n, i + 1);
        if (i + 2 > n || s[i] != '0' || s[i + 1] != 'x') { p++; continue; }
        i += 2;
        if (!hex8_at(s, n, i, va)) { p++; continue; }
        i += 8;
        if (i < n && s[i] == 'u') i++;
        i = skip_ws(s, n, i);
        if (i >= n || s[i] != ')') { p++; continue; }
        strvec_push(out, va);
        p = i + 1;
    }
    return (int)(out->n - before);
}

/* Net stack effect of the calls on one generated line.
 *
 * Returns 0 when the line has no call, 1 when it has exactly one direct call
 * whose target has a resolved `ret` cleanup, and -1 when the line must reset
 * the stack state (indirect/HLE/tail call, unknown target, several calls).
 * The cleanup is the number of bytes the callee's `ret` removes: the return
 * address plus stdcall arguments.  The caller's explicit cdecl argument
 * cleanup is a separate `c->esp += N` and is already tracked by the analyzer. */
static int line_call_cleanup(const char *s, size_t n,
                             const InfoVec *cleanup, long *out)
{
    size_t p = 0;
    int ncalls = 0, unknown = 0;
    long total = 0;
    while (p < n) {
        size_t start, end, i;
        int kind = 0;
        if (!(isalpha((unsigned char)s[p]) || s[p] == '_')) { p++; continue; }
        start = p;
        p++;
        while (p < n && is_word((unsigned char)s[p])) p++;
        end = p;
        if (end - start == 8 && memcmp(s + start, "dispatch", 8) == 0) {
            kind = 1;
        } else if (end - start == 12 &&
                   memcmp(s + start, "dispatch_jmp", 12) == 0) {
            kind = 2;
        } else if (end - start == 15 &&
                   memcmp(s + start, "WC3_DIRECT_TAIL", 15) == 0) {
            kind = 2;
        } else if (end - start >= 15 &&
                   memcmp(s + start, "WC3_DIRECT_CALL", 15) == 0 &&
                   (end - start == 15 || s[start + 15] == '_')) {
            kind = 3;
        } else if ((end - start == 19 &&
                    memcmp(s + start, "wc3_legacy_hle_call", 19) == 0) ||
                   (end - start == 8 &&
                    memcmp(s + start, "hle_call", 8) == 0) ||
                   (end - start >= 4 &&
                    memcmp(s + start, "hle_", 4) == 0)) {
            kind = 4;
        }
        if (!kind) continue;
        i = skip_ws(s, n, end);
        if (i >= n || s[i] != '(') continue;
        ncalls++;
        if (kind == 2 || kind == 4) { unknown = 1; continue; }
        if (kind == 1) {
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != 'c') { unknown = 1; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != ',') { unknown = 1; continue; }
            i = skip_ws(s, n, i + 1);
            if (i + 2 <= n && s[i] == '0' &&
                (s[i + 1] == 'x' || s[i + 1] == 'X')) {
                char va[9];
                size_t z;
                i += 2;
                if (hex8_at(s, n, i, va)) {
                    i += 8;
                    z = skip_ws(s, n, i);
                    if (z < n && (s[z] == 'u' || s[z] == 'U')) z++;
                    z = skip_ws(s, n, z);
                    if (z < n && s[z] == ')') {
                        unsigned long t = strtoul(va, NULL, 16);
                        FuncInfo *f = NULL;
                        if (t >= HLE_LO && t < HLE_HI) {
                            unknown = 1;
                        } else if (cleanup != NULL) {
                            f = info_lookup((InfoVec *)cleanup, va);
                        }
                        if (f != NULL && f->cleanup_known) {
                            total += f->cleanup;
                        } else {
                            unknown = 1;
                        }
                        p = z + 1;
                        continue;
                    }
                }
            }
            unknown = 1;
            continue;
        }
        if (kind == 3) {
            char va[9];
            i = skip_ws(s, n, i + 1);
            if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') {
                unknown = 1;
                continue;
            }
            i += 2;
            if (!hex8_at(s, n, i, va)) { unknown = 1; continue; }
            i += 8;
            i = skip_ws(s, n, i);
            if (i >= n || s[i] != ',') { unknown = 1; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != 'c') { unknown = 1; continue; }
            i = skip_ws(s, n, i + 1);
            if (i >= n || s[i] != ')') { unknown = 1; continue; }
            {
                FuncInfo *f = cleanup ? info_lookup((InfoVec *)cleanup, va) : NULL;
                if (f != NULL && f->cleanup_known) total += f->cleanup;
                else unknown = 1;
            }
            p = i + 1;
            continue;
        }
    }
    if (ncalls == 0) {
        ra_diag_inc(&ra_diag_calls_none);
        return 0;
    }
    if (unknown || ncalls != 1) {
        ra_diag_inc(&ra_diag_calls_unknown);
        return -1;
    }
    ra_diag_inc(&ra_diag_calls_known);
    *out = total;
    return 1;
}

static int find_goto(const char *s, size_t n, char **out)
{
    size_t p = 0;
    while (p < n) {
        size_t e, i;
        char *va = NULL;
        if (!word_at(s, n, p, "goto", &e)) { p++; continue; }
        i = skip_ws(s, n, e);
        if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_') { p++; continue; }
        i += 2;
        if (!hex_any_at(s, n, i, &va, &i)) { p++; continue; }
        {
            char *full = (char *)xrealloc(NULL, strlen(va) + 3);
            full[0] = 'L';
            full[1] = '_';
            strcpy(full + 2, va);
            free(va);
            va = full;
        }
        i = skip_ws(s, n, i);
        if (i < n && s[i] == ';') {
            *out = va;
            return 1;
        }
        free(va);
        p++;
    }
    return 0;
}

static int has_return(const char *s, size_t n)
{
    size_t p = 0;
    while (p < n) {
        size_t e;
        if (!word_at(s, n, p, "return", &e)) { p++; continue; }
        e = skip_ws(s, n, e);
        if (e < n && s[e] == ';') return 1;
        p++;
    }
    return 0;
}

static int starts_with_if(const char *s)
{
    size_t p = 0, n = strlen(s), e;
    p = skip_ws(s, n, p);
    return word_at(s, n, p, "if", &e);
}

static int starts_with_loop(const char *s)
{
    size_t p = 0, n = strlen(s), e;
    p = skip_ws(s, n, p);
    return word_at(s, n, p, "while", &e) ||
           word_at(s, n, p, "for", &e) ||
           word_at(s, n, p, "switch", &e) ||
           word_at(s, n, p, "do", &e);
}

static char *trim_dup(const char *s)
{
    size_t n = strlen(s), a = 0, b = n;
    while (a < b && is_space((unsigned char)s[a])) a++;
    while (b > a && is_space((unsigned char)s[b - 1])) b--;
    return xstrndup(s + a, b - a);
}

/* ---- function analysis ------------------------------------------------ */

static int state_add(StateSet *s, long v)
{
    size_t i;
    if (v == LONG_MIN) {
        if (s->unknown) return 0;
        s->unknown = 1;
        return 1;
    }
    for (i = 0; i < s->n; i++)
        if (s->v[i] == v) return 0;
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->v = (long *)xrealloc(s->v, s->cap * sizeof(*s->v));
    }
    s->v[s->n++] = v;
    return 1;
}

static StateSet state_clone(const StateSet *s)
{
    StateSet c;
    memset(&c, 0, sizeof(c));
    if (s->n) {
        c.v = (long *)xrealloc(NULL, s->n * sizeof(*c.v));
        memcpy(c.v, s->v, s->n * sizeof(*c.v));
        c.n = c.cap = s->n;
    }
    c.unknown = s->unknown;
    return c;
}

static void state_free(StateSet *s)
{
    free(s->v);
    memset(s, 0, sizeof(*s));
}

static char **split_lines(const char *s, size_t n, size_t *out_n)
{
    char **v = NULL;
    size_t count = 0, cap = 0, i = 0;
    while (i < n) {
        size_t start = i;
        while (i < n && s[i] != '\n' && s[i] != '\r' &&
               s[i] != '\v' && s[i] != '\f') i++;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            v = (char **)xrealloc(v, cap * sizeof(*v));
        }
        v[count++] = xstrndup(s + start, i - start);
        if (i < n) {
            if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') i += 2;
            else i++;
        }
    }
    *out_n = count;
    return v;
}

typedef struct {
    char *name;
    long line;
} Label;

static long find_label(Label *v, size_t n, const char *name)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (strcmp(v[i].name, name) == 0) return v[i].line;
    return -1;
}

static long match_end(size_t i, size_t n, const int *depth_before,
                      const int *depth_after, char **lines)
{
    int base = depth_before[i];
    size_t j;
    if (depth_after[i] == base) return (long)i;
    for (j = i + 1; j < n; j++) {
        if (depth_after[j] == base && strchr(lines[j], '}') != NULL)
            return (long)j;
    }
    return (long)n - 1;
}

#include "return_address_elide_engine.h"

static const char SELF_TEST[] =
    "#include \"cpu.h\"\n"
    "void L_00401000(CPU *restrict c)\n"
    "{\n"
    "    /* safe: no stack read */\n"
    "    c->eax = 1u;\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401010(CPU *c)\n"
    "{\n"
    "    /* unsafe: reads the entry return-address slot */\n"
    "    c->eax = (uint32_t)(rd32((c->esp)));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401020(CPU *c)\n"
    "{\n"
    "    /* safe: reads a value it pushed itself */\n"
    "    push32(c, 7u);\n"
    "    c->eax = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401030(CPU *c)\n"
    "{\n"
    "    /* unsafe: pops the entry return-address slot */\n"
    "    c->eax = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401040(CPU *c)\n"
    "{\n"
    "    /* unsafe: tails to a reader */\n"
    "    WC3_DIRECT_TAIL(L_00401010, c);\n"
    "    return;\n"
    "}\n"
    "void L_00401050(CPU *c)\n"
    "{\n"
    "    /* safe standard frame: [ebp+8] is an argument, not the return address */\n"
    "    push32(c, c->ebp);\n"
    "    c->ebp = (uint32_t)(c->esp);\n"
    "    c->eax = (uint32_t)(rd32((c->ebp + 8u)));\n"
    "    c->ebp = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401060(CPU *c)\n"
    "{\n"
    "    /* unsafe standard frame: [ebp+4] is the return address */\n"
    "    push32(c, c->ebp);\n"
    "    c->ebp = (uint32_t)(c->esp);\n"
    "    c->eax = (uint32_t)(rd32((c->ebp + 4u)));\n"
    "    c->ebp = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00402000(CPU *c)\n"
    "{\n"
    "    push32(c, 0x00402010u); dispatch(c, 0x00401000u);\n"
    "    push32(c, 0x00402020u); dispatch(c, 0x00401010u);\n"
    "    push32(c, 0x00402030u); dispatch(c, 0x00401020u);\n"
    "    push32(c, 0x00402040u); dispatch(c, 0x00401030u);\n"
    "    push32(c, 0x00402050u); dispatch(c, 0x00401040u);\n"
    "    push32(c, 0x00402060u); dispatch(c, 0x00401050u);\n"
    "    push32(c, 0x00402070u); dispatch(c, 0x00401060u);\n"
    "    push32(c, 0x00402080u); dispatch(c, 0x7F000010u);\n"
    "    /* push32(c, 0x00402090u); dispatch(c, 0x00401000u); */\n"
    "    const char *s = \"push32(c, 0x004020A0u); dispatch(c, 0x00401000u);\";\n"
    "    (void)s;\n"
    "    push32(c, 0x004020B0u); WC3_DIRECT_CALL_BARE(L_00401000, c);\n"
    "    push32(c, 0x004020C0u); WC3_DIRECT_CALL_DEPTH(L_00401020, c);\n"
    "    push32(c, 0x004020D0u); WC3_DIRECT_CALL_LEAF(L_00401050, c);\n"
    "    push32(c, 0x004020E0u); WC3_DIRECT_CALL_CLEAN(L_00401020, c);\n"
    "    c->esp += 4; return;\n"
    "}\n";

/* Call-aware stack tracking cases.  These are analyzed but not transformed;
 * the assertions inspect the resulting safety/cleanup summaries directly. */
static const char SELF_TEST_META[] =
    "void L_00401000(CPU *c)\n"
    "{\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401100(CPU *c)\n"
    "{\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x00401110u); dispatch(c, 0x00401000u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401120(CPU *c)\n"
    "{\n"
    "    c->esp += 8; return;\n"
    "}\n"
    "void L_00401130(CPU *c)\n"
    "{\n"
    "    push32(c, 1u);\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x00401140u); dispatch(c, 0x00401120u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401150(CPU *c)\n"
    "{\n"
    "    push32(c, 0x00401160u); dispatch(c, 0x00401000u);\n"
    "    c->eax = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401170(CPU *c)\n"
    "{\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x00401180u); dispatch(c, c->eax);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401190(CPU *c)\n"
    "{\n"
    "    WC3_DIRECT_TAIL(L_00401120, c);\n"
    "    return;\n"
    "}\n"
    "void L_004011A0(CPU *c)\n"
    "{\n"
    "    push32(c, 1u);\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x004011B0u); dispatch(c, 0x00401190u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_004011C0(CPU *c)\n"
    "{\n"
    "    dispatch_jmp(c, c->eax); return;\n"
    "}\n"
    "void L_004011D0(CPU *c)\n"
    "{\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x004011E0u); dispatch(c, 0x004011C0u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_004011F0(CPU *c)\n"
    "{\n"
    "    return;\n"
    "}\n"
    "void L_00401200(CPU *c)\n"
    "{\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x00401210u); dispatch(c, 0x004011F0u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401220(CPU *c)\n"
    "{\n"
    "    if (c->eax != 0u) {\n"
    "        WC3_DIRECT_TAIL(L_00401120, c);\n"
    "        return;\n"
    "    }\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401230(CPU *c)\n"
    "{\n"
    "    push32(c, c->ebx);\n"
    "    push32(c, 0x00401240u); dispatch(c, 0x00401220u);\n"
    "    c->ebx = (uint32_t)(pop32(c));\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401240(CPU *c)\n"
    "{\n"
    "    WC3_DIRECT_TAIL_BARE(L_00401000, c);\n"
    "    return;\n"
    "}\n"
    "void L_00401250(CPU *c)\n"
    "{\n"
    "    push32(c, 0x00401260u); dispatch(c, 0x00401240u);\n"
    "    c->esp += 4; return;\n"
    "}\n"
    "void L_00401300(CPU *c)\n"
    "{\n"
    "    c->esp -= 4;\n"
    "    c->ebp = c->esp;\n"
    "    if (rd32(c->ebp + 4) != 0u) { c->eax = 1u; }\n"
    "    c->esp += 4; return;\n"
    "}\n";

static int self_test(void)
{
    Report report;
    InfoVec infos;
    char *out;
    size_t n = sizeof(SELF_TEST) - 1;
    static const char *const checks[] = {
        "c->esp -= 4; dispatch(c, 0x00401000u);",
        "push32(c, 0x00402020u); dispatch(c, 0x00401010u);",
        "c->esp -= 4; dispatch(c, 0x00401020u);",
        "push32(c, 0x00402040u); dispatch(c, 0x00401030u);",
        "push32(c, 0x00402050u); dispatch(c, 0x00401040u);",
        "c->esp -= 4; dispatch(c, 0x00401050u);",
        "push32(c, 0x00402070u); dispatch(c, 0x00401060u);",
        "push32(c, 0x00402080u); dispatch(c, 0x7F000010u);",
        "/* push32(c, 0x00402090u); dispatch(c, 0x00401000u); */",
        "\"push32(c, 0x004020A0u); dispatch(c, 0x00401000u);\"",
        "c->esp -= 4; WC3_DIRECT_CALL_BARE(L_00401000, c);",
        "c->esp -= 4; WC3_DIRECT_CALL_DEPTH(L_00401020, c);",
        "c->esp -= 4; WC3_DIRECT_CALL_LEAF(L_00401050, c);",
        "c->esp -= 4; WC3_DIRECT_CALL_CLEAN(L_00401020, c);",
        NULL
    };
    size_t i;
    memset(&report, 0, sizeof(report));
    report.file = xstrdup("self-test");
    {
        InfoVec meta = index_meta(SELF_TEST, n);
        compute_cleanup_closures(&meta);
        infos = index_functions(SELF_TEST, n, &meta);
        infovec_free(&meta);
    }
    compute_tail_closures(&infos);
    {
        /* The pipeline always runs phase B with the global map; exercise that
         * path here instead of the legacy local-index lookup. */
        FlagMap map = flagmap_from_infos(&infos);
        out = transform_text(SELF_TEST, n, NULL, &map, &report);
        flagmap_free(&map);
    }
    verify_text(out, strlen(out), &report);
    if (report.errors.n) {
        fprintf(stderr, "return_address_elide self-test: FAIL errors\n");
        for (i = 0; i < report.errors.n; i++)
            fprintf(stderr, "  %s\n", report.errors.v[i]);
        free(out);
        infovec_free(&infos);
        report_free(&report);
        return 1;
    }
    for (i = 0; checks[i]; i++) {
        if (!strstr(out, checks[i])) {
            fprintf(stderr, "return_address_elide self-test: FAIL missing %s\n",
                    checks[i]);
            free(out);
            infovec_free(&infos);
            report_free(&report);
            return 1;
        }
    }
    if (report.elided != 7) {
        fprintf(stderr, "return_address_elide self-test: FAIL elided=%zu\n",
                report.elided);
        free(out);
        infovec_free(&infos);
        report_free(&report);
        return 1;
    }
    if (report.nchanges == 0 || report.changed_functions != 1) {
        fprintf(stderr, "return_address_elide self-test: FAIL change set\n");
        free(out);
        infovec_free(&infos);
        report_free(&report);
        return 1;
    }
    for (i = 0; i < report.nchanges; i++) {
        if (strcmp(report.changes[i].before_sha,
                   report.changes[i].after_sha) == 0) {
            fprintf(stderr, "return_address_elide self-test: FAIL unchanged "
                            "body in change set\n");
            free(out);
            infovec_free(&infos);
            report_free(&report);
            return 1;
        }
    }
    {
        static const char forbidden[] =
            "void L_00403000(CPU *c)\n{\n"
            "    c->esp -= 4; WC3_DIRECT_CALL(L_7F000010, c);\n"
            "    c->esp += 4; return;\n}\n";
        Report probe;
        memset(&probe, 0, sizeof(probe));
        probe.elided = 1;
        probe.nchanges = 1;
        if (verify_text(forbidden, sizeof(forbidden) - 1, &probe)) {
            fprintf(stderr, "return_address_elide self-test: FAIL HLE "
                            "direct-call guard\n");
            report_free(&probe);
            free(out);
            infovec_free(&infos);
            report_free(&report);
            return 1;
        }
        report_free(&probe);
    }
    {
        static const struct {
            const char *va;
            int safe;
            int cleanup_known;
            long cleanup;
        } expect[] = {
            { "00401100", 1, 1, 4 },
            { "00401120", 1, 1, 8 },
            { "00401130", 1, 1, 4 },
            { "00401150", 0, 1, 4 },
            { "00401170", 0, 1, 4 },
            { "00401190", 1, 1, 8 },
            { "004011A0", 1, 1, 4 },
            { "004011C0", 0, 0, 0 },
            { "004011D0", 0, 1, 4 },
            { "004011F0", 1, 0, 0 },
            { "00401200", 0, 1, 4 },
            { "00401220", 1, 0, 0 },
            { "00401230", 0, 1, 4 },
            { "00401240", 1, 1, 4 },
            { "00401250", 1, 1, 4 },
            { "00401300", 0, 1, 4 },
            { NULL, 0, 0, 0 }
        };
        InfoVec mmeta = index_meta(SELF_TEST_META,
                                   sizeof(SELF_TEST_META) - 1);
        InfoVec minfos;
        int bad = 0;
        size_t k;
        compute_cleanup_closures(&mmeta);
        minfos = index_functions(SELF_TEST_META,
                                 sizeof(SELF_TEST_META) - 1, &mmeta);
        compute_tail_closures(&minfos);
        for (k = 0; expect[k].va; k++) {
            FuncInfo *sf = info_lookup(&minfos, expect[k].va);
            FuncInfo *mf = info_lookup(&mmeta, expect[k].va);
            int safe;
            if (sf == NULL || mf == NULL) {
                fprintf(stderr, "return_address_elide self-test: FAIL "
                                "missing L_%s\n", expect[k].va);
                bad = 1;
                continue;
            }
            safe = sf->reads_return_address == 0;
            if (safe != expect[k].safe) {
                fprintf(stderr, "return_address_elide self-test: FAIL "
                                "L_%s safe=%d want %d cleanup=%ld known=%d\n",
                        expect[k].va, safe, expect[k].safe,
                        mf->cleanup, mf->cleanup_known);
                bad = 1;
            }
            if (mf->cleanup_known != expect[k].cleanup_known ||
                (mf->cleanup_known &&
                 mf->cleanup != expect[k].cleanup)) {
                fprintf(stderr, "return_address_elide self-test: FAIL "
                                "L_%s cleanup=%ld known=%d want %ld/%d\n",
                        expect[k].va, mf->cleanup, mf->cleanup_known,
                        expect[k].cleanup, expect[k].cleanup_known);
                bad = 1;
            }
        }
        infovec_free(&minfos);
        infovec_free(&mmeta);
        if (bad) {
            free(out);
            infovec_free(&infos);
            report_free(&report);
            return 1;
        }
    }
    free(out);
    infovec_free(&infos);
    report_free(&report);
    puts("return_address_elide self-test: OK");
    return 0;
}

static void usage(void)
{
    fputs("usage: return_address_elide --lift IN --out OUT "
          "[--index INDEX] [--json REPORT] [--quiet]\n"
          "       return_address_elide --index-out FILE "
          "--index-input IN [--index-input IN ...]\n"
          "       return_address_elide --self-test\n", stderr);
}

int main(int argc, char **argv)
{
    const char *lift = NULL, *out = NULL, *json = NULL;
    const char *index_in = NULL, *index_out = NULL;
    char **index_inputs = NULL;
    size_t nindex_inputs = 0, cap_index_inputs = 0;
    int quiet = 0, i, rc;
    Report report;
    FlagMap map;
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0)
        return self_test();
    memset(&map, 0, sizeof(map));
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lift") && i + 1 < argc) lift = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--json") && i + 1 < argc) json = argv[++i];
        else if (!strcmp(argv[i], "--index") && i + 1 < argc)
            index_in = argv[++i];
        else if (!strcmp(argv[i], "--index-out") && i + 1 < argc)
            index_out = argv[++i];
        else if (!strcmp(argv[i], "--index-input") && i + 1 < argc) {
            if (nindex_inputs == cap_index_inputs) {
                cap_index_inputs = cap_index_inputs ? cap_index_inputs * 2 : 4;
                index_inputs = (char **)xrealloc(
                    index_inputs, cap_index_inputs * sizeof(*index_inputs));
            }
            index_inputs[nindex_inputs++] = argv[++i];
        }
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else { usage(); return 2; }
    }
    if (index_out) {
        if (lift || out || nindex_inputs == 0) {
            usage();
            return 2;
        }
        rc = build_index(index_inputs, nindex_inputs, index_out);
        free(index_inputs);
        return rc;
    }
    free(index_inputs);
    if (!lift || !out) { usage(); return 2; }
    if (index_in) map = load_index(index_in);
    memset(&report, 0, sizeof(report));
    rc = process_file(lift, out, index_in ? &map : NULL, &report);
    if (write_report(json, &report) != 0) {
        fprintf(stderr, "return_address_elide: cannot write report %s\n", json);
        rc = 2;
    }
    if (!quiet) {
        printf("return_address_elide: %zu site(s) elided, %zu kept "
               "(target reads [esp]), %zu kept (unknown target)\n",
               report.elided, report.skipped_reads_ra,
               report.skipped_unknown);
    }
    report_free(&report);
    flagmap_free(&map);
    return rc;
}

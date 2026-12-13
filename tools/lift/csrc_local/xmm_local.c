/* xmm_local.c - function-local XMM promotion.
 *
 * The generated C keeps every XMM register in CPU.xmm, even when a function
 * body can keep them in a local XMM[8] across long straight-line stretches.
 * This pass promotes the eight guest XMM registers to a local array, loads
 * them only at dominating points, and writes back only the registers that
 * were actually modified.
 *
 * The cache is kept across ordinary if/else/brace merge points.  XMM state is
 * only observed at a guest call, a label (a join point), a goto (before control
 * leaves the current path), or a function exit.  Conditional exits are safe:
 * the exit flushes the current path, while the fall-through path keeps its own
 * local values.  A label is the canonical join: it flushes and invalidates the
 * cache, so a fall-through path arrives with c->xmm current; a path arriving by
 * goto has already written its state before the jump.  The same applies to a
 * guest call.  Tail calls keep the generated `return;` immediately after the macro;
 * the return is skipped by the flush logic because the tail already made
 * c->xmm current.
 *
 * Loads happen only at top-level statements that dominate the code using
 * them: the first top-level statement of a function and the first top-level
 * statement after a call or label.  All used registers are loaded together.
 * A load inside a braced branch would not execute when the branch is skipped,
 * while a static "loaded" bit would still be set at the merge; loading only at
 * dominating points avoids that whole class of stale-local bugs.  Calls and
 * labels are restricted to brace depth zero for the same reason.
 *
 * A goto flushes dirty locals but does not clear them: the fall-through path
 * may still need its own values, and a path that skips a later call must have
 * already written its state before jumping.  A top-level return or tail clears
 * the cache after writing it; a conditional exit keeps it for fall-through.
 *
 * Eligibility:
 *   - no switch/while/for/do/break/continue;
 *   - an unbraced if body is accepted only in the generated
 *     `if (cond) goto label;` form, where the transform can add braces around
 *     the writeback and keep the jump conditional; unbraced else bodies are
 *     accepted only as `else if` or a braced block;
 *   - no wc3_guest_* helper (it can observe/alter state outside the XMM
 *     model); WC3_GUEST_DRAIN is treated as a call;
 *   - guest calls are accepted only at brace depth zero, at a statement
 *     boundary and outside parentheses, where the cache can be flushed and
 *     invalidated on every path that reaches them;
 *   - labels are accepted only at brace depth zero;
 *   - every dispatch_jmp/WC3_DIRECT_TAIL is at a statement boundary and is
 *     followed by the generated `return;` (no code may run between);
 *   - only constant c->xmm[0..7] accesses (no whole-array/dynamic access);
 *   - at least three XMM accesses, so tiny functions are left alone.
 *
 * The JSON report carries a function-level change set (ABI-11.2): one row per
 * transformed function with access count, used-register mask, lazy mask, block
 * mask and body sizes.  The default whole-function pass is part of the normal
 * relifted-corpus pipeline and runs unconditionally after dead_flags.
 * --planner and --lazy remain calibration switches.  The canonical build
 * additionally enables the block fallback and its entry-load elision with
 * --block --block-lazy; the switches stay explicit so a manual A/B can omit
 * either one.
 *
 *   xmm_local --lift IN --out OUT [--json REPORT] [--planner] [--lazy]
 *             [--block] [--block-lazy] [--quiet]
 *   xmm_local --self-test
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

/* Function-level change set (ABI-11.2).  A chunk can contain thousands of
 * functions; only the transformed ones are recorded. */
typedef struct {
    char *func;
    size_t accesses;
    size_t bytes_before;
    size_t bytes_after;
    unsigned used_mask;
    unsigned plan_mask;
    unsigned lazy_mask;
    unsigned block_mask;
    int plan_score;
} Change;

typedef struct {
    Change *v;
    size_t n;
    size_t cap;
} Changes;

static void die(const char *msg)
{
    fprintf(stderr, "xmm_local: %s\n", msg);
    exit(2);
}

static void die_oom(void)
{
    die("out of memory");
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) die_oom();
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) die_oom();
    return q;
}

/* The planner is opt-in until its selection model has a full-corpus object
 * A/B.  Without the flag the pass keeps the live-in-only policy for
 * packed-double functions and the full cache elsewhere; the report still
 * carries the planner proposal for calibration. */
static int planner_enabled;
static int lazy_enabled;
static int block_enabled;
static int block_lazy_enabled;

static void changes_free(Changes *cs)
{
    size_t i;
    for (i = 0; i < cs->n; i++) free(cs->v[i].func);
    free(cs->v);
    cs->v = NULL;
    cs->n = 0;
    cs->cap = 0;
}

static void changes_add(Changes *cs, const char *func, size_t accesses,
                        size_t before, size_t after, unsigned mask,
                        unsigned plan_mask, unsigned lazy_mask,
                        unsigned block_mask, int plan_score)
{
    Change *ch;
    size_t len;
    if (cs->n == cs->cap) {
        cs->cap = cs->cap ? cs->cap * 2 : 8;
        cs->v = (Change *)xrealloc(cs->v, cs->cap * sizeof *cs->v);
    }
    ch = &cs->v[cs->n++];
    len = strlen(func);
    ch->func = (char *)xmalloc(len + 1);
    memcpy(ch->func, func, len + 1);
    ch->accesses = accesses;
    ch->bytes_before = before;
    ch->bytes_after = after;
    ch->used_mask = mask;
    ch->plan_mask = plan_mask;
    ch->lazy_mask = lazy_mask;
    ch->block_mask = block_mask;
    ch->plan_score = plan_score;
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
    if (!b->p) die_oom();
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

static void buf_printf(Buf *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) die("formatting failed");
    buf_need(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
    b->p[b->n] = 0;
}

static char *slurp(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *p;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    p = (char *)xmalloc((size_t)sz + 1);
    if (fread(p, 1, (size_t)sz, f) != (size_t)sz) {
        free(p);
        fclose(f);
        return NULL;
    }
    fclose(f);
    p[sz] = 0;
    *out_n = (size_t)sz;
    return p;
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

static int word_char(char c)
{
    unsigned char u = (unsigned char)c;
    return isalnum(u) || c == '_';
}

static int has_word(const char *s, size_t n, const char *w)
{
    size_t wl = strlen(w);
    size_t i;
    if (wl == 0 || wl > n) return 0;
    for (i = 0; i + wl <= n; i++) {
        if (s[i] != w[0]) continue;
        if (strncmp(s + i, w, wl) != 0) continue;
        if (i > 0 && word_char(s[i - 1])) continue;
        if (i + wl < n && word_char(s[i + wl])) continue;
        return 1;
    }
    return 0;
}

static int starts_word(const char *s, size_t n, size_t i, const char *w)
{
    size_t wl = strlen(w);
    if (i + wl > n) return 0;
    if (s[i] != w[0]) return 0;
    if (strncmp(s + i, w, wl) != 0) return 0;
    if (i > 0 && word_char(s[i - 1])) return 0;
    if (i + wl < n && word_char(s[i + wl])) return 0;
    return 1;
}

/* Dispatch a control keyword by its first byte before comparing the whole
 * word.  The generated corpus is dense with identifiers, so the first-byte
 * reject avoids most of the starts_word calls in the line scanners. */
static int starts_control_keyword(const char *s, size_t n, size_t p)
{
    switch (s[p]) {
    case 'i': return starts_word(s, n, p, "if");
    case 'e': return starts_word(s, n, p, "else");
    case 's': return starts_word(s, n, p, "switch");
    case 'w': return starts_word(s, n, p, "while");
    case 'f': return starts_word(s, n, p, "for");
    case 'd': return starts_word(s, n, p, "do") ||
                     starts_word(s, n, p, "default");
    case 'g': return starts_word(s, n, p, "goto");
    case 'r': return starts_word(s, n, p, "return");
    case 'b': return starts_word(s, n, p, "break");
    case 'c': return starts_word(s, n, p, "continue") ||
                     starts_word(s, n, p, "case");
    default: return 0;
    }
}

static int starts_branch_keyword(const char *s, size_t n, size_t p)
{
    switch (s[p]) {
    case 'i': return starts_word(s, n, p, "if");
    case 'e': return starts_word(s, n, p, "else");
    case 's': return starts_word(s, n, p, "switch");
    case 'w': return starts_word(s, n, p, "while");
    case 'f': return starts_word(s, n, p, "for");
    case 'd': return starts_word(s, n, p, "do");
    default: return 0;
    }
}

/* Parse one canonical c->xmm[N] access at i.  Returns the index and stores
 * the first byte after the closing bracket in *end, or -1 when the access is
 * dynamic, out of range or not a standalone c->xmm token. */
static int parse_xmm_access(const char *s, size_t n, size_t i, size_t *end)
{
    size_t q;
    size_t value = 0;
    int digits = 0;
    if (i + 7 > n || strncmp(s + i, "c->xmm[", 7) != 0) return -1;
    if (i > 0 && word_char(s[i - 1])) return -1;
    q = i + 7;
    while (q < n && isdigit((unsigned char)s[q])) {
        value = value * 10 + (size_t)(s[q] - '0');
        if (value > 7) return -1;
        digits = 1;
        q++;
    }
    if (!digits || q >= n || s[q] != ']') return -1;
    *end = q + 1;
    return (int)value;
}

static void mask_code(const char *s, size_t n, char *m)
{
    size_t i = 0;
    memcpy(m, s, n);
    m[n] = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            m[i] = m[i + 1] = ' ';
            i += 2;
            while (i < n) {
                if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') {
                    m[i] = m[i + 1] = ' ';
                    i += 2;
                    break;
                }
                m[i] = s[i] == '\n' ? '\n' : ' ';
                i++;
            }
        } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n') {
                m[i] = ' ';
                i++;
            }
        } else if (s[i] == '"' || s[i] == '\'') {
            char quote = s[i];
            m[i] = ' ';
            i++;
            while (i < n) {
                if (s[i] == '\\' && i + 1 < n) {
                    m[i] = m[i + 1] = ' ';
                    i += 2;
                } else {
                    int done = s[i] == quote;
                    m[i] = s[i] == '\n' ? '\n' : ' ';
                    i++;
                    if (done) break;
                }
            }
        } else {
            i++;
        }
    }
}

/* Find the closing brace of the block at text[open]; comments and strings are
 * skipped.  Returns SIZE_MAX when the block is not terminated. */
static size_t matching_brace(const char *s, size_t n, size_t open)
{
    size_t i = open;
    size_t depth = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            if (i + 1 < n) i += 2;
            continue;
        }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            i += 2;
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        if (s[i] == '"' || s[i] == '\'') {
            char quote = s[i++];
            while (i < n) {
                if (s[i] == '\\' && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if (s[i] == quote) {
                    i++;
                    break;
                }
                i++;
            }
            continue;
        }
        if (s[i] == '{') depth++;
        else if (s[i] == '}') {
            depth--;
            if (depth == 0) return i;
        }
        i++;
    }
    return SIZE_MAX;
}

/* A generated label is L_<hex>: at the beginning of a line. */
static int label_at(const char *s, size_t n, size_t i, size_t end)
{
    size_t q;
    if (i + 2 >= end || s[i] != 'L' || s[i + 1] != '_') return 0;
    q = i + 2;
    while (q < end && isxdigit((unsigned char)s[q])) q++;
    (void)n;
    return q < end && s[q] == ':';
}

/* True when the last non-space token before p is `else`.  An `if` on the
 * next line then belongs to `else if`; inserting loads between the two would
 * break the grammar. */
static int preceded_by_else(const char *s, size_t p)
{
    size_t q = p;
    while (q > 0 && (s[q - 1] == ' ' || s[q - 1] == '\t' ||
                     s[q - 1] == '\r' || s[q - 1] == '\n')) q--;
    if (q < 4) return 0;
    if (strncmp(s + q - 4, "else", 4) != 0) return 0;
    if (q - 4 > 0 && word_char(s[q - 5])) return 0;
    return 1;
}

static int is_call_at(const char *s, size_t n, size_t i)
{
    size_t p;
    if (starts_word(s, n, i, "WC3_DIRECT_CALL") ||
        starts_word(s, n, i, "WC3_DIRECT_CALL_LEAF") ||
        starts_word(s, n, i, "WC3_GUEST_DRAIN"))
        return 1;
    if (starts_word(s, n, i, "dispatch")) {
        p = i + 8;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        return p < n && s[p] == '(';
    }
    if (starts_word(s, n, i, "dispatch_common")) {
        p = i + 15;
        while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
        return p < n && s[p] == '(';
    }
    return 0;
}

/* A guest call inside an expression cannot be surrounded by flush
 * statements.  Reject those functions instead of leaving a stale cache. */
static int has_call_in_parens(const char *s, size_t n)
{
    size_t i;
    int depth = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')') {
            if (depth > 0) depth--;
        } else if (depth > 0 && is_call_at(s, n, i)) {
            return 1;
        }
    }
    return 0;
}

/* A colon is a statement boundary only when it terminates a line-start label.
 * A ternary or bitfield colon before a call/tail would otherwise let the
 * flush be inserted into an expression. */
static int label_colon_before(const char *s, size_t colon)
{
    size_t q = colon;
    while (q > 0 && isxdigit((unsigned char)s[q - 1])) q--;
    if (q < 2 || s[q - 1] != '_' || s[q - 2] != 'L') return 0;
    q -= 2;
    while (q > 0 && (s[q - 1] == ' ' || s[q - 1] == '\t' ||
                     s[q - 1] == '\r'))
        q--;
    return q == 0 || s[q - 1] == '\n';
}

/* True when only whitespace separates i from a statement boundary.  A call or
 * a tail must start a statement, otherwise the flush statement would be
 * inserted in the middle of an expression.  A line-start label colon is
 * accepted because a label already invalidates the cache. */
static int statement_boundary_before(const char *s, size_t i)
{
    size_t p = i;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t' ||
                     s[p - 1] == '\r' || s[p - 1] == '\n'))
        p--;
    if (p == 0) return 1;
    if (s[p - 1] == ':') return label_colon_before(s, p - 1);
    return s[p - 1] == ';' || s[p - 1] == '{' || s[p - 1] == '}';
}

/* Guest calls are only safe at brace depth zero: a call inside a branch would
 * be reached on one side of a merge, and a path that skips it would keep stale
 * locals after the static cache was invalidated.  The statement-boundary check
 * also rejects `return dispatch(...)` and `x = dispatch(...)`, where inserting
 * a flush statement would not even be legal. */
static int calls_are_top_level(const char *s, size_t n)
{
    size_t i;
    int depth = 0;
    for (i = 1; i < n; i++) {
        if (s[i] == '{') {
            depth++;
        } else if (s[i] == '}') {
            if (depth > 0) depth--;
        } else if (is_call_at(s, n, i)) {
            if (depth != 0) return 0;
            if (!statement_boundary_before(s, i)) return 0;
        }
    }
    return 1;
}

static int label_is_line_start(const char *s, size_t i)
{
    while (i > 0 && s[i - 1] != '\n') {
        if (s[i - 1] != ' ' && s[i - 1] != '\t' && s[i - 1] != '\r')
            return 0;
        i--;
    }
    return 1;
}

/* A label inside a braced branch is skipped on the other side of the branch.
 * Flushing and invalidating there would clear the static state for a path that
 * never executed the label and still owns dirty locals, so such functions are
 * left unchanged.  Mid-line labels are rejected too: the transform only knows
 * how to flush before a line-start label. */
static int labels_are_top_level(const char *s, size_t n)
{
    size_t i;
    int depth = 0;
    for (i = 1; i < n; i++) {
        if (s[i] == '{') {
            depth++;
        } else if (s[i] == '}') {
            if (depth > 0) depth--;
        } else if (s[i] == 'L' && label_at(s, n, i, n)) {
            if (!label_is_line_start(s, i)) return 0;
            if (depth != 0) return 0;
        }
    }
    return 1;
}

/* Mark the registers whose local copy is written by this access.  A missed
 * write would lose guest state, so address-taking and all assignment forms
 * are treated as writes; a false positive only costs one store. */
static int xmm_write_access(const char *s, size_t n, size_t i, size_t end)
{
    size_t p = i;
    while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
    if (p > 0 && s[p - 1] == '&') return 1;
    /* Prefix ++/-- also write the lvalue. */
    if (p >= 2 && ((s[p - 1] == '+' && s[p - 2] == '+') ||
                   (s[p - 1] == '-' && s[p - 2] == '-')))
        return 1;
    p = end;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p >= n) return 0;
    if (s[p] == '=') {
        if (p + 1 < n && s[p + 1] == '=') return 0;
        return 1;
    }
    if ((s[p] == '+' || s[p] == '-' || s[p] == '*' || s[p] == '/' ||
         s[p] == '%' || s[p] == '&' || s[p] == '|' || s[p] == '^' ||
         s[p] == '<' || s[p] == '>') && p + 1 < n && s[p + 1] == '=') {
        if (s[p] == '<' || s[p] == '>') return 0;
        return 1;
    }
    if ((s[p] == '+' && p + 1 < n && s[p + 1] == '+') ||
        (s[p] == '-' && p + 1 < n && s[p + 1] == '-'))
        return 1;
    if (s[p] == ')') {
        /* A parenthesized access can still be the base of a member lvalue,
         * `(c->xmm[0]).f32[0] = ...`.  Treat that rare form as a write; a
         * false positive only costs one extra store. */
        size_t r = p + 1;
        while (r < n && (s[r] == ' ' || s[r] == '\t')) r++;
        if (r < n && (s[r] == '.' ||
                      (s[r] == '-' && r + 1 < n && s[r + 1] == '>')))
            return 1;
    }
    if (s[p] == '.' || (s[p] == '-' && p + 1 < n && s[p + 1] == '>')) {
        size_t q = p;
        int depth = 0;
        while (q < n) {
            char ch = s[q];
            if (ch == '(' || ch == '[') depth++;
            else if (ch == ')' || ch == ']') {
                if (depth == 0) break;
                depth--;
            } else if (depth == 0) {
                if (ch == ';' || ch == ',' || ch == '}' || ch == '?' ||
                    ch == ':')
                    break;
                if (ch == '=') {
                    char prev = q > 0 ? s[q - 1] : 0;
                    if (prev == '=' || prev == '!' || prev == '<' ||
                        prev == '>') {
                        q++;
                        continue;
                    }
                    if (q + 1 < n && s[q + 1] == '=') {
                        q += 2;
                        continue;
                    }
                    return 1;
                }
                if (((ch == '<' && q + 2 < n && s[q + 1] == '<' &&
                      s[q + 2] == '=') ||
                     (ch == '>' && q + 2 < n && s[q + 1] == '>' &&
                      s[q + 2] == '=')))
                    return 1;
                if ((ch == '+' || ch == '-' || ch == '*' || ch == '/' ||
                     ch == '%' || ch == '&' || ch == '|' || ch == '^') &&
                    q + 1 < n && s[q + 1] == '=')
                    return 1;
                if ((ch == '+' && q + 1 < n && s[q + 1] == '+') ||
                    (ch == '-' && q + 1 < n && s[q + 1] == '-'))
                    return 1;
            }
            q++;
        }
    }
    return 0;
}

/* Recognize the dominant generated form `if (cond) goto L;` when it starts a
 * line.  The transform wraps the goto body in braces so the flush stays
 * conditional and does not mark the following statements unreachable.  Other
 * unbraced bodies are rejected: the transform cannot wrap return/tail/call
 * forms without changing their semantics. */
static int if_body_is_goto(const char *s, size_t n, size_t i)
{
    size_t p = i + 2;
    size_t q;
    int depth = 0;
    if (!label_is_line_start(s, i)) return 0;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p >= n || s[p] != '(') return 0;
    while (p < n) {
        if (s[p] == '(') depth++;
        else if (s[p] == ')') {
            depth--;
            if (depth == 0) {
                p++;
                break;
            }
        }
        p++;
    }
    if (depth != 0) return 0;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (!starts_word(s, n, p, "goto")) return 0;
    q = p + 4;
    depth = 0;
    while (q < n) {
        if (s[q] == '\n') return 0;
        if (s[q] == '(') depth++;
        else if (s[q] == ')') {
            if (depth > 0) depth--;
        } else if (s[q] == ';' && depth == 0) {
            q++;
            while (q < n && (s[q] == ' ' || s[q] == '\t' || s[q] == '\r'))
                q++;
            return q < n && s[q] == '\n';
        }
        q++;
    }
    return 0;
}

static int has_unsupported_unbraced_if(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (starts_word(s, n, i, "if")) {
            size_t p = i + 2;
            size_t depth = 0;
            while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
            if (p >= n || s[p] != '(') return 1;
            while (p < n) {
                if (s[p] == '(') depth++;
                else if (s[p] == ')') {
                    depth--;
                    if (depth == 0) {
                        p++;
                        break;
                    }
                }
                p++;
            }
            if (depth != 0) return 1;
            while (p < n && (s[p] == ' ' || s[p] == '\t' ||
                             s[p] == '\r' || s[p] == '\n')) p++;
            if (p < n && s[p] == '{') continue;
            if (!if_body_is_goto(s, n, i)) return 1;
        } else if (starts_word(s, n, i, "else")) {
            size_t p = i + 4;
            while (p < n && (s[p] == ' ' || s[p] == '\t' ||
                             s[p] == '\r' || s[p] == '\n')) p++;
            if (p < n && starts_word(s, n, p, "if")) continue;
            if (p >= n || s[p] != '{') return 1;
        }
    }
    return 0;
}

/* Collect constant c->xmm[N] indices.  Returns -1 for a whole-array or
 * dynamic access, so the caller can skip the function. */
static int collect_indices(const char *s, size_t n, unsigned char used[8])
{
    size_t i = 0;
    while (i + 6 <= n) {
        const char *hit = strstr(s + i, "c->xmm");
        size_t pos;
        size_t q;
        size_t value = 0;
        int digits = 0;
        if (!hit) break;
        pos = (size_t)(hit - s);
        if (pos > 0 && word_char(s[pos - 1])) {
            i = pos + 6;
            continue;
        }
        if (pos + 6 >= n || s[pos + 6] != '[') return -1;
        q = pos + 7;
        while (q < n && isdigit((unsigned char)s[q])) {
            value = value * 10 + (size_t)(s[q] - '0');
            if (value > 1000) return -1;
            digits = 1;
            q++;
        }
        if (!digits || q >= n || s[q] != ']') return -1;
        if (value > 7) return -1;   /* x86-32 has xmm0..xmm7 only */
        used[value] = 1;
        i = q + 1;
    }
    return 0;
}

static size_t count_xmm_accesses(const char *s, size_t n)
{
    size_t i = 0;
    size_t count = 0;
    while (i + 7 <= n) {
        const char *hit = strstr(s + i, "c->xmm[");
        size_t pos;
        if (!hit) break;
        pos = (size_t)(hit - s);
        if (pos > 0 && word_char(s[pos - 1])) {
            i = pos + 7;
            continue;
        }
        count++;
        i = pos + 7;
    }
    return count;
}

static int is_dispatch_exit(const char *s, size_t n, size_t i)
{
    if (i > 0 && word_char(s[i - 1])) return 0;
    if (i + 12 <= n && strncmp(s + i, "dispatch_jmp", 12) == 0 &&
        (i + 12 == n || !word_char(s[i + 12]))) return 1;
    if (i + 15 <= n && strncmp(s + i, "WC3_DIRECT_TAIL", 15) == 0 &&
        (i + 15 == n || !word_char(s[i + 15]))) return 1;
    return 0;
}

/* A generated tail is always followed by its own return.  If the macro were
 * followed by ordinary code the local cache would be stale after guest code
 * changed c->xmm, so those functions are left alone. */
static int tail_has_return(const char *s, size_t n, size_t i)
{
    size_t p = i;
    int depth = 0;
    while (p < n) {
        if (s[p] == '(') depth++;
        else if (s[p] == ')') {
            if (depth > 0) depth--;
        } else if (s[p] == ';' && depth == 0) {
            p++;
            break;
        }
        p++;
    }
    while (p < n && (s[p] == ' ' || s[p] == '\t' ||
                     s[p] == '\r' || s[p] == '\n')) p++;
    return starts_word(s, n, p, "return");
}

static int tails_have_return(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (is_dispatch_exit(s, n, i) && !tail_has_return(s, n, i))
            return 0;
    }
    return 1;
}

static int tails_at_statement_boundary(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (is_dispatch_exit(s, n, i) &&
            !statement_boundary_before(s, i))
            return 0;
    }
    return 1;
}

/* A multi-register flush is where a plain union assignment gets scalarised
 * into one 32-bit store plus two zero stores per register.  At three or more
 * live XMM registers that is more expensive than one explicit 128-bit
 * load/store pair, so use the named helper for that case.  Fewer registers
 * stay as assignments: there the scalar form is smaller and the helper only
 * adds a vector build.  The helper copies the complete register, so lane
 * semantics and upper lanes are unchanged. */
#define XMM_WRITEBACK_VECTOR_MIN 3

static int has_any_sse_op(const char *s, size_t n,
                          const char *const *ops, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++)
        if (has_word(s, n, ops[i])) return 1;
    return 0;
}

/* True when the function's SSE work is packed double and nothing else.  Such
 * functions keep the pass, but only for registers that are live-in: a full
 * cache made every written-first register live across the function and paid
 * more for its writeback than it saved.  Scalar and packed-single operations
 * keep the full cache: that is where the plain assignment scalarises into
 * per-lane stores and the helper pays off.  `shufps` is deliberately not
 * treated as packed-single work: it is a lane shuffle that also appears in
 * double/integer code. */
static int packed_double_only(const char *s, size_t n)
{
    static const char *const scalar_ops[] = {
        "movss", "movsd", "addss", "addsd", "subss", "subsd",
        "mulss", "mulsd", "divss", "divsd", "comiss", "comisd",
        "ucomiss", "ucomisd", "cvtsi2ss", "cvtsi2sd", "cvtss2sd",
        "cvtsd2ss", "cvttss2si", "cvttsd2si", "sqrtss", "sqrtsd",
        "minss", "maxss", "minsd", "maxsd", "rsqrtss", "rcpss"
    };
    static const char *const single_ops[] = {
        "movaps", "movups", "movhps", "movlps", "addps", "subps",
        "mulps", "divps", "andps", "andnps", "orps", "xorps",
        "cmpps", "unpcklps", "unpckhps", "cvtdq2ps",
        "cvtps2dq", "cvttps2dq", "cvtps2pd", "cvtpd2ps",
        "sqrtps", "maxps", "minps", "rcpps", "rsqrtps", "movntps",
        "movhlps", "movlhps"
    };
    static const char *const double_ops[] = {
        "movapd", "movupd", "movhpd", "movlpd", "addpd", "subpd",
        "mulpd", "divpd", "andpd", "andnpd", "orpd", "xorpd",
        "cmppd", "shufpd", "unpcklpd", "unpckhpd", "cvtdq2pd",
        "cvtpd2dq", "cvttpd2dq", "sqrtpd", "maxpd", "minpd",
        "movntpd"
    };
    return has_any_sse_op(s, n, double_ops,
                          sizeof double_ops / sizeof double_ops[0]) &&
           !has_any_sse_op(s, n, scalar_ops,
                           sizeof scalar_ops / sizeof scalar_ops[0]) &&
           !has_any_sse_op(s, n, single_ops,
                           sizeof single_ops / sizeof single_ops[0]);
}

/* For packed-double-only functions, keep only registers that are read before
 * their first write.  Those are the only ones that can avoid a real guest
 * load; a written-first register already has a store, and keeping it live in
 * the local cache only adds a writeback at every exit.  A register must also
 * be accessed at least twice, otherwise the entry load cannot pay for itself.
 * The scan is lexical, so it is conservative around branches: a register is
 * selected only when its first textual access is a read, and selecting it is
 * always safe because the existing preload path loads it at function entry. */
static int select_live_in(const char *s, size_t n,
                          const unsigned char used[8],
                          unsigned char cache[8])
{
    unsigned char seen[8];
    size_t count[8];
    size_t i = 0;
    int any = 0;

    memset(seen, 0, sizeof seen);
    memset(count, 0, sizeof count);
    memset(cache, 0, 8);
    while (i + 7 <= n) {
        const char *hit = strstr(s + i, "c->xmm[");
        size_t pos;
        size_t after;
        int idx;
        if (!hit) break;
        pos = (size_t)(hit - s);
        if (pos > 0 && word_char(s[pos - 1])) {
            i = pos + 7;
            continue;
        }
        idx = parse_xmm_access(s, n, pos, &after);
        if (idx < 0) {
            i = pos + 7;
            continue;
        }
        if (!used[idx]) {
            i = after;
            continue;
        }
        count[idx]++;
        if (!seen[idx]) {
            seen[idx] = 1;
            if (!xmm_write_access(s, n, pos, after)) cache[idx] = 1;
        }
        i = after;
    }
    for (i = 0; i < 8; i++) {
        if (cache[i] && count[i] < 2) cache[i] = 0;
        if (cache[i]) any = 1;
    }
    return any;
}

/* Per-register facts for the planner.  These are deliberately independent of
 * SSE mnemonic classes: the planner sees reads, writes, lane accesses and
 * control-flow join/exit sites, not `movapd` versus `movss`. */
typedef struct {
    size_t reads;
    size_t writes;
    size_t lane_reads;
    size_t lane_writes;
    size_t full_writes;
    size_t first_pos;
    int first_write;
    int first_lane;
    int lazy_safe;
    int seen;
} XmmRegFacts;

typedef struct {
    XmmRegFacts reg[8];
    size_t calls;
    size_t labels;
    size_t gotos;
    size_t exits;
} XmmFacts;

/* During P1 the model is intentionally small and provisional:
 *   - a read before the first write can avoid the entry load;
 *   - a lane read benefits more from scalar replacement than a full-register
 *     read, which is already one vector load/store;
 *   - a written-first register is cheap only when its lane reads dominate its
 *     full-register writes; otherwise the local copy just adds pressure;
 *   - one fixed entry/pressure allowance keeps tiny ranges out.
 * The values are object-code weights, not guest semantics.  They are kept in
 * one place so the full-corpus A/B can replace them with measured costs. */
#define PLAN_ENTRY_COST 1
#define PLAN_FIRST_WRITE_COST 2
#define PLAN_FULL_WRITE_WEIGHT 2
#define PLAN_LANE_READ_WEIGHT 4
#define PLAN_REMOVE_GAIN (-1)

/* A lane access is a member/index access after the register itself, e.g.
 * `c->xmm[3].f32[0]`.  A whole-register access or an address-taken register
 * (`&c->xmm[3]`) is a full access. */
static int xmm_lane_access(const char *s, size_t n, size_t after)
{
    size_t p = after;
    while (p < n && (s[p] == ' ' || s[p] == '\t')) p++;
    if (p < n && s[p] == '.') return 1;
    if (p + 1 < n && s[p] == '-' && s[p + 1] == '>') return 1;
    return 0;
}

/* A lazy local may be created by its first write instead of by an entry load.
 * That is safe only when the first access is a full-register store at the
 * function's top level and no branch, join or early exit precedes it.  A call
 * is allowed: it flushes the cache, and the store that follows still runs on
 * every path that reaches later code. */
static int prefix_has_control(const char *s, size_t end)
{
    static const char *const words[] = {
        "if", "else", "goto", "return", "switch", "while", "for", "do",
        "break", "continue"
    };
    size_t i;
    size_t j;
    for (i = 0; i < sizeof words / sizeof words[0]; i++) {
        if (has_word(s, end, words[i])) return 1;
    }
    for (j = 0; j < end; ) {
        size_t le = j;
        size_t p;
        while (le < end && s[le] != '\n') le++;
        p = j;
        while (p < le && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) p++;
        if (p < le && label_at(s, end, p, le)) return 1;
        j = le + (le < end ? 1 : 0);
    }
    return 0;
}

/* Count accesses to one register on [ls, le) and report whether the first one
 * is a plain full-register assignment.  A lazy first write is accepted only
 * when it is the sole access on the line, so an RHS read cannot observe an
 * uninitialized local. */
static int line_xmm_access(const char *s, size_t n, size_t ls, size_t le,
                           int idx, int *first_full_write)
{
    size_t i = ls;
    int count = 0;
    int first_full = 0;
    while (i < le) {
        const char *hit = strstr(s + i, "c->xmm[");
        size_t pos;
        size_t after;
        int got;
        if (!hit) break;
        pos = (size_t)(hit - s);
        if (pos >= le) break;
        if (pos > 0 && word_char(s[pos - 1])) {
            i = pos + 7;
            continue;
        }
        got = parse_xmm_access(s, n, pos, &after);
        if (got < 0 || after > le) {
            i = pos + 7;
            continue;
        }
        if (got == idx) {
            size_t p;
            int full;
            if (count == 0) {
                full = !xmm_lane_access(s, n, after) &&
                       xmm_write_access(s, n, pos, after);
                if (full) {
                    p = after;
                    while (p < le && (s[p] == ' ' || s[p] == '\t')) p++;
                    if (p >= le || s[p] != '=' ||
                        (p + 1 < le && s[p + 1] == '='))
                        full = 0;
                }
                first_full = full;
            }
            count++;
        }
        i = after;
    }
    *first_full_write = first_full;
    return count;
}

static int lazy_first_write_safe(const char *s, size_t n, size_t pos, int idx)
{
    size_t p = pos;
    size_t after;
    size_t ls;
    size_t le;
    size_t j;
    int depth = 0;
    int count;
    int first_full;
    while (p > 0 && s[p - 1] != '\n') p--;
    ls = p;
    while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) p++;
    if (p != pos) return 0;
    le = p;
    while (le < n && s[le] != '\n') le++;
    if (parse_xmm_access(s, n, pos, &after) != idx) return 0;
    if (line_xmm_access(s, n, ls, le, idx, &first_full) != 1 ||
        !first_full)
        return 0;
    for (j = 0; j < pos; j++) {
        if (s[j] == '{') depth++;
        else if (s[j] == '}') depth--;
    }
    if (depth != 1) return 0;
    return !prefix_has_control(s, pos);
}

static void collect_xmm_facts(const char *s, size_t n, XmmFacts *f)
{
    size_t i = 0;
    size_t ls = 0;

    memset(f, 0, sizeof *f);
    while (i + 7 <= n) {
        const char *hit = strstr(s + i, "c->xmm[");
        size_t pos;
        size_t after;
        int idx;
        int write;
        if (!hit) break;
        pos = (size_t)(hit - s);
        if (pos > 0 && word_char(s[pos - 1])) {
            i = pos + 7;
            continue;
        }
        idx = parse_xmm_access(s, n, pos, &after);
        if (idx < 0) {
            i = pos + 7;
            continue;
        }
        write = xmm_write_access(s, n, pos, after);
        if (!f->reg[idx].seen) {
            f->reg[idx].seen = 1;
            f->reg[idx].first_write = write;
            f->reg[idx].first_pos = pos;
            f->reg[idx].first_lane = xmm_lane_access(s, n, after);
        }
        if (write) {
            f->reg[idx].writes++;
            if (xmm_lane_access(s, n, after))
                f->reg[idx].lane_writes++;
            else
                f->reg[idx].full_writes++;
        } else {
            f->reg[idx].reads++;
            if (xmm_lane_access(s, n, after)) f->reg[idx].lane_reads++;
        }
        i = after;
    }
    for (i = 0; i < 8; i++) {
        if (f->reg[i].seen && f->reg[i].first_write &&
            !f->reg[i].first_lane)
            f->reg[i].lazy_safe = lazy_first_write_safe(
                s, n, f->reg[i].first_pos, (int)i);
    }

    /* Count the points where the existing transform flushes or invalidates
     * the cache.  A line may contain a tail and its generated return; that is
     * one exit, not two. */
    while (ls < n) {
        size_t le = ls;
        size_t p = ls;
        int line_exit = 0;
        int line_goto = 0;
        size_t q;
        while (le < n && s[le] != '\n') le++;
        while (p < le && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) p++;
        if (p < le) {
            if (label_at(s, n, p, le)) f->labels++;
            if (is_call_at(s, n, p)) f->calls++;
        }
        for (q = p; q < le; q++) {
            if (!line_goto && starts_word(s, n, q, "goto")) {
                line_goto = 1;
                f->gotos++;
            }
            if (starts_word(s, n, q, "return") ||
                is_dispatch_exit(s, n, q)) {
                line_exit = 1;
                break;
            }
        }
        if (line_exit) f->exits++;
        ls = le + (le < n ? 1 : 0);
    }
}

/* Start from the current policy's mask and remove only a register whose facts
 * make the local copy strongly unprofitable.  Keeping the current mask as the
 * baseline makes this first planner step monotone: a model error can leave a
 * store in place, but cannot silently drop a register that the existing
 * live-in/full policy already selected.  Adding profitable registers and a
 * full 2^8 search need pressure/lazy-load facts and are later stages. */
static int select_planned(const char *s, size_t n,
                          const unsigned char used[8],
                          const unsigned char current[8],
                          unsigned char cache[8], unsigned char lazy_out[8],
                          unsigned *mask_out)
{
    XmmFacts f;
    unsigned mask = 0;
    unsigned current_mask = 0;
    long score = 0;
    long current_score = 0;
    int k;

    collect_xmm_facts(s, n, &f);
    for (k = 0; k < 8; k++) {
        long g;
        if (!used[k] || !current[k] || !f.reg[k].seen) continue;
        current_mask |= 1u << k;
        g = (long)f.reg[k].reads +
            (long)PLAN_LANE_READ_WEIGHT * (long)f.reg[k].lane_reads;
        if (f.reg[k].first_write) {
            g -= PLAN_FIRST_WRITE_COST;
            g -= (long)PLAN_FULL_WRITE_WEIGHT *
                 (long)f.reg[k].full_writes;
        }
        g -= PLAN_ENTRY_COST;
        current_score += g;
        if (g < PLAN_REMOVE_GAIN) continue;
        mask |= 1u << k;
        score += g;
    }

    /* A full mask means the established policy deliberately promoted every
     * used register.  Partial selection changes LLVM's alias/register
     * allocation much more than the text size suggests, and the object A/B
     * rejected it.  Keep the proven full mask until the model can price that
     * pressure.  Likewise an empty proposal keeps the current mask instead of
     * replacing it with one arbitrary "least bad" register. */
    if (current_mask == 0xFFu || mask == 0) {
        mask = current_mask;
        score = current_score;
    }

    memset(cache, 0, 8);
    memset(lazy_out, 0, 8);
    for (k = 0; k < 8; k++) {
        if (!(mask & (1u << k))) continue;
        cache[k] = 1;
        if (f.reg[k].lazy_safe) lazy_out[k] = 1;
    }
    *mask_out = mask;
    return (int)score;
}

/* Lazy promotion is independent of the mask decision.  The current cache can
 * skip an entry load when its first access is a dominating full-register
 * store, exactly like a planner-selected register. */
static void select_lazy_current(const char *s, size_t n,
                                const unsigned char current[8],
                                unsigned char lazy[8])
{
    XmmFacts f;
    int k;
    collect_xmm_facts(s, n, &f);
    memset(lazy, 0, 8);
    for (k = 0; k < 8; k++) {
        if (current[k] && f.reg[k].seen && f.reg[k].lazy_safe)
            lazy[k] = 1;
    }
}

/* Write dirty locals to c->xmm without clearing the dirty mask.  A conditional
 * exit can be taken on one path while the other path still needs its own
 * dirty set; leaving the mask intact lets the fall-through path write later. */
static void write_dirty(Buf *b, const unsigned char loaded[8],
                        const unsigned char dirty[8])
{
    int i;
    int wrote = 0;
    int ndirty = 0;
    for (i = 0; i < 8; i++)
        if (loaded[i] && dirty[i]) ndirty++;
    if (ndirty >= XMM_WRITEBACK_VECTOR_MIN) {
        for (i = 0; i < 8; i++) {
            if (loaded[i] && dirty[i]) {
                buf_printf(b,
                           " xmm_store_full(&c->xmm[%d], &_wc3_xmm_local[%d]);",
                           i, i);
                wrote = 1;
            }
        }
    } else {
        for (i = 0; i < 8; i++) {
            if (loaded[i] && dirty[i]) {
                buf_printf(b, " c->xmm[%d] = _wc3_xmm_local[%d];", i, i);
                wrote = 1;
            }
        }
    }
    if (wrote) buf_str(b, " ");
}

/* A call or a label is reached on every path that continues past it.  Those
 * are the only points where the cache can be flushed and then discarded
 * without making the other side of a branch stale. */
static void flush_and_invalidate(Buf *b, unsigned char loaded[8],
                                 unsigned char dirty[8])
{
    write_dirty(b, loaded, dirty);
    memset(loaded, 0, 8);
    memset(dirty, 0, 8);
}

/* Preload one top-level line.  Ordinary locals are loaded eagerly at the
 * first line, preserving the established transform.  A lazy local is loaded
 * only when this line actually reads it; a sole plain full-register store can
 * create the local in place and skip the entry load entirely. */
static void preload_line(Buf *b, unsigned char loaded[8],
                         unsigned char dirty[8], const unsigned char used[8],
                         const unsigned char lazy[8], const char *masked,
                         size_t n, size_t ls, size_t le)
{
    int i;
    for (i = 0; i < 8; i++) {
        int count;
        int first_full;
        if (!used[i] || loaded[i]) continue;
        if (lazy[i]) {
            count = line_xmm_access(masked, n, ls, le, i, &first_full);
            if (count == 0) continue;
            if (count == 1 && first_full) {
                loaded[i] = 1;
                dirty[i] = 0;
                continue;
            }
        }
        if (b->n > 0 && b->p[b->n - 1] != '\n') buf_str(b, "\n");
        buf_printf(b, "    _wc3_xmm_local[%d] = c->xmm[%d];\n", i, i);
        loaded[i] = 1;
        dirty[i] = 0;
    }
}

/* A line that starts inside a block comment cannot receive preload statements:
 * they would be inserted before the comment closes and stay inside it.  The
 * generated corpus only uses one-line block comments, so reject the rare
 * multi-line form instead of tracking comment state in the transform. */
static int has_multiline_comment(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) {
                if (s[i] == '\n') return 1;
                i++;
            }
            if (i + 1 >= n) return 1;
            i += 2;
        } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n') i++;
        } else if (s[i] == '"' || s[i] == '\'') {
            char quote = s[i++];
            while (i < n) {
                if (s[i] == '\\' && i + 1 < n) {
                    i += 2;
                } else if (s[i] == quote) {
                    i++;
                    break;
                } else {
                    i++;
                }
            }
        } else {
            i++;
        }
    }
    return 0;
}

static int has_preprocessor_line(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        size_t p = i;
        while (p < n && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) p++;
        if (p < n && s[p] == '#') return 1;
        while (i < n && s[i] != '\n') i++;
        if (i < n) i++;
    }
    return 0;
}

/* A line break inside parentheses makes the rest of the expression a
 * continuation line.  The transform cannot insert a flush there without
 * changing the grammar; reject those functions rather than leave an
 * untracked guest write under a loaded cache. */
static int parens_cross_lines(const char *s, size_t n)
{
    int depth = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        if (s[i] == '(') {
            depth++;
        } else if (s[i] == ')') {
            if (depth > 0) depth--;
        } else if (s[i] == '\n' && depth > 0) {
            return 1;
        }
    }
    return 0;
}

static int eligible(const char *masked, size_t n, unsigned char used[8])
{
    int any = 0;
    int i;
    if (has_word(masked, n, "switch")) return 0;
    if (has_word(masked, n, "while")) return 0;
    if (has_word(masked, n, "for")) return 0;
    if (has_word(masked, n, "do")) return 0;
    if (has_word(masked, n, "break")) return 0;
    if (has_word(masked, n, "continue")) return 0;
    if (has_preprocessor_line(masked, n)) return 0;
    if (parens_cross_lines(masked, n)) return 0;
    if (has_unsupported_unbraced_if(masked, n)) return 0;
    if (strstr(masked, "wc3_guest_")) return 0;
    if (strstr(masked, "_wc3_xmm_local")) return 0;
    if (collect_indices(masked, n, used) != 0) return 0;
    if (count_xmm_accesses(masked, n) < 3) return 0;
    if (has_call_in_parens(masked, n)) return 0;
    if (!calls_are_top_level(masked, n)) return 0;
    if (!labels_are_top_level(masked, n)) return 0;
    if (!tails_have_return(masked, n)) return 0;
    if (!tails_at_statement_boundary(masked, n)) return 0;
    for (i = 0; i < 8; i++) {
        if (used[i]) {
            any = 1;
            break;
        }
    }
    return any;
}

static void drop_cache(unsigned char loaded[8], unsigned char dirty[8])
{
    memset(loaded, 0, 8);
    memset(dirty, 0, 8);
}

#include "xmm_local_transform.h"

static void usage(void)
{
    fputs("xmm_local: use --lift IN --out OUT [--json REPORT] [--planner] "
          "[--lazy] [--block] [--block-lazy] [--quiet]\n"
          "           or --self-test\n", stderr);
    exit(2);
}

int main(int argc, char **argv)
{
    const char *lift = NULL;
    const char *out_path = NULL;
    const char *json_path = NULL;
    int quiet = 0;
    int i;
    char *text;
    size_t n;
    Buf out;
    Changes changes;
    size_t funcs, changed;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) return self_test();
        if (strcmp(argv[i], "--planner") == 0) {
            planner_enabled = 1;
            continue;
        }
        if (strcmp(argv[i], "--lazy") == 0) {
            lazy_enabled = 1;
            continue;
        }
        if (strcmp(argv[i], "--block") == 0) {
            block_enabled = 1;
            continue;
        }
        if (strcmp(argv[i], "--block-lazy") == 0) {
            block_lazy_enabled = 1;
            continue;
        }
        if (strcmp(argv[i], "--quiet") == 0) { quiet = 1; continue; }
        if (strcmp(argv[i], "--lift") == 0 && i + 1 < argc) {
            lift = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
            continue;
        }
        usage();
    }
    if (!lift || !out_path) usage();
    text = slurp(lift, &n);
    if (!text) die("cannot read input");
    memset(&out, 0, sizeof out);
    memset(&changes, 0, sizeof changes);
    transform_text(text, n, &out, &funcs, &changed, &changes);
    if (write_all(out_path, out.p ? out.p : "", out.n) != 0) die("cannot write output");
    if (json_path) write_report(json_path, funcs, changed, n, out.n, &changes);
    if (!quiet)
        printf("xmm_local: %zu functions, %zu transformed, %zu -> %zu bytes\n",
               funcs, changed, n, out.n);
    changes_free(&changes);
    free(out.p);
    free(text);
    return 0;
}

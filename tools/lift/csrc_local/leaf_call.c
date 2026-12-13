/* leaf_call.c - D4/D4b/D4c call-frame and tail ladder.
 *
 * Generated C replaces every `dispatch(c, VA)` with WC3_DIRECT_CALL and every
 * `dispatch_jmp(c, VA); return;` with WC3_DIRECT_TAIL.  The full call macro
 * saves five transition fields and drains a pending target after every call.
 * That is required only when the callee can publish a tail at its own level.
 * This pass classifies the complete corpus and chooses the smallest safe frame
 * for every direct call:
 *
 *   bare leaf no guest call, tail, HLE/W3L helper, runtime helper, debug probe
 *             or dispatcher access: WC3_DIRECT_CALL_BARE, no frame at all.
 *   leaf      no guest call, tail, HLE/W3L helper or dispatcher access, but a
 *             runtime helper/debug probe may observe depth:
 *             WC3_DIRECT_CALL_LEAF, a depth-only frame.
 *   tail-free may enter other guests, but cannot publish pending at its own
 *             level: WC3_DIRECT_CALL_DEPTH, the same depth-only frame.
 *   tailful   may publish pending, so the caller drains after the call:
 *             WC3_DIRECT_CALL_CLEAN, which saves depth and draining only.
 *   unknown   target did not parse as a known function: leave the full
 *             WC3_DIRECT_CALL.
 *
 * A tail to a bare leaf needs no pending slot at all.  The leaf cannot call,
 * publish a tail, or read dispatcher state.  In a one-tail body the generated
 * `WC3_DIRECT_TAIL; return;` becomes a direct sibling call: the exact
 * `{ esp += 4; return; }` body uses WC3_DIRECT_TAIL_LEAF, other bare leaves use
 * WC3_DIRECT_TAIL_BARE.  The latter calls through a volatile function pointer
 * so a non-trivial leaf cannot inline into the caller; the D4c audit measured
 * that inlining as caller growth (CODEGEN_FINDINGS_2026-11-16).  Non-leaf
 * targets and mixed-tail bodies stay on the drain path: a mixed body changes
 * tail/merge decisions even when every target is a leaf.
 *
 * The clean form and the leaf-tail form rely on a structural invariant: at
 * every reachable direct call site the pending slot is empty.  Generated tails
 * are followed by `return;`, and a nested direct call owns and drains its own
 * frame.  The pass checks the caller body and falls back to the full macro if it
 * sees a manual pending write or a tail without its return, so a future corpus
 * cannot silently break the invariant.  Leaf and depth calls do not touch
 * pending; a leaf-tail rewrite is also rejected unless the containing body
 * passes the same pending-safety check.
 *
 * With --gs-cookie, the exact MSVC /GS cookie guard body
 * (`flags_sub(ecx,cookie); if (!zf) tail(fail); esp += 4`) is replaced by a
 * specialized clean-frame helper.  A generated call site must have the form
 * `push32(ret); [xmm spill;] WC3_DIRECT_CALL[_CLEAN](guard, c)`.  The helper
 * is shared (external) below 20 guard sites in a TU and static above that
 * threshold, where constant propagation amortizes its body.  The standalone
 * tool switch stays off unless --gs-cookie=1 is passed; the product build
 * selects it with -DWC3_LEAF_GS_COOKIE=ON (adopted 2026-11-21 by user
 * request; no PM-19 device A/B has been run yet).
 *
 * This pass runs once over all final relifted chunks, after every other
 * corpus text pass.  Its sets are global because splitcorpus can place a
 * caller and its callee in different translation units.
 *
 *   leaf_call --inputs FILE --out-dir DIR [--report JSON] [--quiet]
 *             [--gs-cookie[=0|1]]
 *   leaf_call --self-test
 *
 * `--inputs` is a text file with one final chunk path per line.  Output files
 * keep the input basename.  A function that cannot be parsed is never used as
 * a proof, so an unfamiliar generated form can only miss an optimization, not
 * change dispatch semantics.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#endif

#define DIRECT_PREFIX "WC3_DIRECT_"
#define DIRECT_PREFIX_LEN (sizeof(DIRECT_PREFIX) - 1u)
#define CALL_MACRO "WC3_DIRECT_CALL"
#define CALL_MACRO_LEN (sizeof(CALL_MACRO) - 1u)
#define CALL_LEAF CALL_MACRO "_LEAF"
#define CALL_LEAF_LEN (sizeof(CALL_LEAF) - 1u)
#define CALL_BARE CALL_MACRO "_BARE"
#define CALL_DEPTH CALL_MACRO "_DEPTH"
#define CALL_CLEAN CALL_MACRO "_CLEAN"
#define CALL_CLEAN_LEN (sizeof(CALL_CLEAN) - 1u)

/* Set once from --call-outline before the parallel rewrite starts.  Collapses
 * `push32(c, const); <clean call>` into one shared noinline host call.  The
 * line-local rewrite keeps the trailing VA comment; the function-level gate
 * below reverts sites where the helper costs more than the inline frame. */
#define CALLSITE_OUTLINE "WC3_CALLSITE_OUTLINE"
#define CALLSITE_OUTLINE_LEN (sizeof(CALLSITE_OUTLINE) - 1u)
static int g_call_outline;
static size_t g_outline_rw;
static size_t g_outline_skipped;
static int g_tail_depth;

/* D4f clean-helper pilot.  Disabled by default; --clean-helper turns it on.
 * The global cap limits the number of targets selected across the corpus; the
 * per-file minimum keeps a helper from being emitted in a TU where a handful
 * of sites cannot amortize its fixed cost. */
static int g_clean_helper;
static unsigned g_clean_helper_max = 20u;
static unsigned g_clean_helper_min = 20u;
static unsigned g_clean_helper_file_min = 8u;
static int g_clean_helper_stats;
static int g_clean_helper_generic;
static size_t g_clean_generic_seen;
static const char *g_clean_helper_out;
enum {
    CLEAN_HELPER_SCOPE_TU = 0,
    CLEAN_HELPER_SCOPE_GLOBAL = 1
};
static int g_clean_helper_scope = CLEAN_HELPER_SCOPE_TU;
#define CLEAN_HELPER_NAME "wc3_clean_L_"
#define CLEAN_HELPER_CALL "WC3_CLEAN_CALL_HELPER"
#define CLEAN_HELPER_CALL_LEN (sizeof(CLEAN_HELPER_CALL) - 1u)
#define CLEAN_GENERIC_CALL "WC3_CLEAN_CALL_GENERIC"
#define CLEAN_GENERIC_CALL_LEN (sizeof(CLEAN_GENERIC_CALL) - 1u)
#define CLEAN_GENERIC_NAME "wc3_clean_call"
#define TAIL_MACRO "WC3_DIRECT_TAIL"
#define TAIL_MACRO_LEN (sizeof(TAIL_MACRO) - 1u)
#define TAIL_LEAF TAIL_MACRO "_LEAF"
#define TAIL_BARE TAIL_MACRO "_BARE"
#define TAIL_DEPTH TAIL_MACRO "_DEPTH"
#define GS_STATIC_MIN_SITES 20u

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    uint32_t *p;
    size_t n;
    size_t cap;
} VaVec;

typedef struct {
    uint32_t target;
    size_t sites;
} CleanCount;

typedef struct {
    CleanCount *p;
    size_t n;
    size_t cap;
} CleanCountVec;

typedef struct {
    uint32_t target;
    uint32_t cookie;
    uint32_t fail;
} Guard;

typedef struct {
    Guard *p;
    size_t n;
    size_t cap;
} GuardVec;

typedef struct {
    char **p;
    size_t n;
    size_t cap;
} PathVec;

/* Corpus-wide C.2 depth-safety graph.  A function is depth-safe when its body
 * never touches CPU.disp_* and every direct/constant dispatch target is
 * depth-safe.  Unknown calls, HLE/W3L/runtime helpers and indirect dispatch
 * are unsafe.  The graph is built once per leaf_call batch; it is not emitted
 * into the product. */
typedef struct {
    uint32_t va;
    uint32_t *edges;
    size_t n;
    size_t cap;
    int unsafe;
} DepthNode;

typedef struct {
    DepthNode *v;
    size_t n;
    size_t cap;
} DepthGraph;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("leaf_call: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1u);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1u);
    if (!q) die("out of memory");
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1u;
    char *p = (char *)xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static void buf_reserve(Buf *b, size_t extra)
{
    size_t need = b->n + extra + 1u;
    size_t cap;
    if (need <= b->cap) return;
    cap = b->cap ? b->cap : 4096u;
    while (cap < need) {
        if (cap > (SIZE_MAX >> 1)) die("buffer overflow");
        cap <<= 1;
    }
    b->p = (char *)xrealloc(b->p, cap);
    b->cap = cap;
}

static void buf_add(Buf *b, const char *p, size_t n)
{
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_str(Buf *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

static void vec_push(VaVec *v, uint32_t x)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2u : 1024u;
        v->p = (uint32_t *)xrealloc(v->p, v->cap * sizeof *v->p);
    }
    v->p[v->n++] = x;
}

static void guard_push(GuardVec *v, uint32_t target, uint32_t cookie,
                       uint32_t fail)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2u : 16u;
        v->p = (Guard *)xrealloc(v->p, v->cap * sizeof *v->p);
    }
    v->p[v->n].target = target;
    v->p[v->n].cookie = cookie;
    v->p[v->n].fail = fail;
    v->n++;
}

static void path_push(PathVec *v, char *x)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2u : 256u;
        v->p = (char **)xrealloc(v->p, v->cap * sizeof *v->p);
    }
    v->p[v->n++] = x;
}

static char *read_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *p;
    size_t n;
    if (!f) die("cannot open %s", path);
    if (fseek(f, 0, SEEK_END) != 0) die("cannot seek %s", path);
    sz = ftell(f);
    if (sz < 0) die("cannot size %s", path);
    if (fseek(f, 0, SEEK_SET) != 0) die("cannot rewind %s", path);
    n = (size_t)sz;
    p = (char *)xmalloc(n + 1u);
    if (n && fread(p, 1, n, f) != n) die("cannot read %s", path);
    fclose(f);
    p[n] = 0;
    *out_n = n;
    return p;
}

static void write_file(const char *path, const char *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot create %s", path);
    if (n && fwrite(p, 1, n, f) != n) die("cannot write %s", path);
    if (fclose(f) != 0) die("cannot close %s", path);
}

static int word_char(int c)
{
    return isalnum((unsigned char)c) || c == '_';
}

/* Comments and string/char literals are blanked, byte for byte.  Positions in
 * the mask therefore address the same byte in the original text.  Newlines are
 * preserved so find_func still sees the original line structure. */
static char mask_blank(char c)
{
    return (c == '\n' || c == '\r') ? c : ' ';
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
                m[i] = mask_blank(s[i]);
                i++;
            }
        } else if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n') {
                m[i] = mask_blank(s[i]);
                i++;
            }
        } else if (s[i] == '"' || s[i] == '\'') {
            char quote = s[i];
            m[i] = ' ';
            i++;
            while (i < n) {
                if (s[i] == '\\' && i + 1 < n) {
                    m[i] = ' ';
                    m[i + 1] = mask_blank(s[i + 1]);
                    i += 2;
                } else {
                    int done = s[i] == quote;
                    m[i] = mask_blank(s[i]);
                    i++;
                    if (done) break;
                }
            }
        } else {
            i++;
        }
    }
}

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

/* Canonical generated form: `void L_<8 hex>(CPU *restrict c)\n{`. */
static size_t find_func(const char *s, size_t n, size_t start)
{
    size_t i;
    for (i = start; i + 7 <= n; i++) {
        const char *nl;
        size_t open;
        if (i != 0 && s[i - 1] != '\n') continue;
        if (strncmp(s + i, "void L_", 7) != 0) continue;
        nl = (const char *)memchr(s + i, '\n', n - i);
        if (!nl) return SIZE_MAX;
        open = (size_t)(nl - s) + 1;
        if (open < n && s[open] == '{') return i;
        if (open + 1 < n && s[open] == '\r' && s[open + 1] == '{') return i;
    }
    return SIZE_MAX;
}

static int func_va(const char *s, size_t n, size_t hdr, uint32_t *out)
{
    uint32_t v = 0;
    size_t i;
    if (hdr + 15u > n) return 0;
    if (strncmp(s + hdr, "void L_", 7) != 0) return 0;
    for (i = 0; i < 8u; i++) {
        int c = (unsigned char)s[hdr + 7u + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (uint32_t)d;
    }
    if (word_char((unsigned char)s[hdr + 15u])) return 0;
    *out = v;
    return 1;
}

/* A leaf may contain branch labels, loops and multiple returns: all of them
 * stay inside its host frame.  It must not contain anything that can enter
 * another guest function, publish a tail target, or touch dispatcher state. */
static int body_is_leaf(const char *s)
{
    if (strstr(s, CALL_MACRO)) return 0;
    if (strstr(s, "WC3_DIRECT_TAIL")) return 0;
    if (strstr(s, "WC3_GUEST_DRAIN")) return 0;
    if (strstr(s, "WC3_GUEST_")) return 0;
    if (strstr(s, "dispatch")) return 0;
    if (strstr(s, "hle_")) return 0;
    if (strstr(s, "w3l_")) return 0;
    if (strstr(s, "guest_")) return 0;
    if (strstr(s, "wc3_dispatch_")) return 0;
    if (strstr(s, "wc3_legacy_")) return 0;
    if (strstr(s, "WC3_CLEAN_CALL_HELPER")) return 0;
    if (strstr(s, CLEAN_GENERIC_CALL)) return 0;
    if (strstr(s, "WC3_CALLSITE_OUTLINE")) return 0;
    if (strstr(s, "disp_")) return 0;
    return 1;
}

/* WC3_DIRECT_CALL_BARE removes the depth counter as well, so the callee must
 * not be able to observe it through a runtime helper.  The generated C uses
 * `_wc3_xmm_local` as a local array name, so a plain strstr("wc3_") would
 * reject almost every SSE leaf; look for a real call identifier instead. */
static int body_has_wc3_call(const char *s)
{
    const char *p = s;
    while ((p = strstr(p, "wc3_")) != NULL) {
        const char *q;
        if (p > s && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) {
            p += 4;
            continue;
        }
        q = p + 4;
        while (isalnum((unsigned char)*q) || *q == '_') q++;
        while (isspace((unsigned char)*q)) q++;
        if (*q == '(') return 1;
        p = q;
    }
    return 0;
}

static int body_is_bare_leaf(const char *s)
{
    if (!body_is_leaf(s)) return 0;
    if (strstr(s, "RECOMP_TODO")) return 0;
    if (strstr(s, "WC3_DEBUG")) return 0;
    if (strstr(s, "WC3_CALL_")) return 0;
    if (strstr(s, "WC3_CALLSITE_OUTLINE")) return 0;
    if (strstr(s, "WC3_CLEAN_CALL_HELPER")) return 0;
    if (strstr(s, CLEAN_GENERIC_CALL)) return 0;
    if (body_has_wc3_call(s)) return 0;
    return 1;
}

/* The only leaf shape that D4c may enter directly.  A bare `ret` thunk has no
 * state to optimise: its host frame is just the guest return-address pop.  The
 * broader leaf set stays on WC3_DIRECT_TAIL; allowing a direct call to a
 * non-trivial leaf lets the compiler inline its body and changed the release
 * corpus by more than the frame saved (see CODEGEN_FINDINGS_2026-11-16). */
static int body_is_ret_leaf(const char *s)
{
    static const char pattern[] = "{c->esp+=4;return;}";
    size_t i = 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isspace(c)) continue;
        if (i >= sizeof(pattern) - 1u || c != (unsigned char)pattern[i]) return 0;
        i++;
    }
    return i == sizeof(pattern) - 1u;
}

/* Exact MSVC /GS cookie guard body:
 *
 *   flags_sub(c, c->ecx, rd32((GVA(cookie))), 4);
 *   if (!c->zf) { WC3_DIRECT_TAIL(L_fail, c); return; }
 *   c->esp += 4; return;
 *
 * The emitter materialises only the flags a lifted function reads, so the
 * same comparison also appears as `flags_sub_mask(..., 4, <visible mask>)`
 * when AF is not observable.  Both spellings carry the same operands; the
 * visible mask is accepted and ignored here because the guard only reads ZF.
 *
 * The call site form is `push32(ret); WC3_DIRECT_CALL[_CLEAN](L_guard, c);`.
 * Only this exact body is eligible for the shared guard helper: a different
 * register, extra instruction, or a non-tail failure path stays on the generic
 * direct-call frame. */
static int parse_gs_cookie_guard(const char *s, uint32_t *cookie,
                                 uint32_t *fail)
{
    static const char guard_tail[] =
        "if(!c->zf){WC3_DIRECT_TAIL(L_%8x,c);return;}"
        "c->esp+=4;return;}%n";
    static const char guard_head[] =
        "{flags_sub(c,c->ecx,rd32((GVA(0x%8x))),4);";
    static const char guard_head_mask[] =
        "{flags_sub_mask(c,c->ecx,rd32((GVA(0x%8x))),4,0x%2xu);";
    char pattern[256];
    size_t n = strlen(s);
    char *compact = (char *)xmalloc(n + 1u);
    size_t i;
    size_t j = 0;
    unsigned ck = 0, fl = 0, mask = 0;
    int used = 0;
    int r;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isspace(c)) compact[j++] = (char)c;
    }
    compact[j] = 0;
    snprintf(pattern, sizeof pattern, "%s%s", guard_head, guard_tail);
    r = sscanf(compact, pattern, &ck, &fl, &used);
    if (r != 2 || used != (int)j) {
        snprintf(pattern, sizeof pattern, "%s%s", guard_head_mask, guard_tail);
        r = sscanf(compact, pattern, &ck, &mask, &fl, &used);
        if (r != 3 || used != (int)j) {
            free(compact);
            return 0;
        }
    }
    free(compact);
    *cookie = (uint32_t)ck;
    *fail = (uint32_t)fl;
    return 1;
}

/* Count tail macros in a function body.  D4c is limited to one-tail bodies:
 * in a mixed body the direct form changes the compiler's tail/merge decisions
 * and can grow the caller even when every individual leaf is harmless. */
static size_t body_tail_count(const char *s)
{
    size_t n = 0;
    const char *p = s;
    while ((p = strstr(p, "WC3_DIRECT_TAIL")) != NULL) {
        n++;
        p += TAIL_MACRO_LEN;
    }
    return n;
}

static int call_target_from(const char *masked, size_t n, size_t pos,
                            size_t macro_len, int reject_suffix, uint32_t *out);
static int va_contains(const VaVec *v, uint32_t x);
static int tail_target(const char *masked, size_t n, size_t pos,
                       uint32_t *out);

/* D4d-mixed: a body may contain several direct tails.  TAIL_BARE is opaque
 * to the compiler (volatile function pointer), so converting every exact
 * `WC3_DIRECT_TAIL(L_X)` in the body is safe when every target is a bare leaf
 * and pending_safe already proves each tail is followed by its return.  A
 * non-bare or unparseable target keeps the whole body on the pending path. */
static int body_all_tails_bare(const char *masked, const VaVec *bare_leafs)
{
    size_t n = strlen(masked);
    const char *p = masked;
    while ((p = strstr(p, TAIL_MACRO)) != NULL) {
        size_t pos = (size_t)(p - masked);
        uint32_t va;
        if (pos > 0 && word_char((unsigned char)masked[pos - 1u])) {
            p += TAIL_MACRO_LEN;
            continue;
        }
        if (pos + TAIL_MACRO_LEN < n &&
            masked[pos + TAIL_MACRO_LEN] == '_') {
            p += TAIL_MACRO_LEN;
            continue;
        }
        if (!call_target_from(masked, n, pos, TAIL_MACRO_LEN, 1, &va))
            return 0;
        if (!va_contains(bare_leafs, va)) return 0;
        p += TAIL_MACRO_LEN;
    }
    return 1;
}

/* A tail-free callee may enter other guest functions, but cannot publish a
 * pending target at its own level.  A nested WC3_DIRECT_CALL owns and drains
 * its own frame; an indirect `dispatch` drains before returning.  Any textual
 * pending write is rejected: even a clear could hide a more complex state
 * change that the simple structural proof does not cover. */
/* D4e-mixed: every exact direct tail in the body must target a tail-free,
 * depth-safe function.  A bare target may join a non-bare one; the rewrite
 * picks TAIL_BARE or TAIL_DEPTH per site.  The body still has to pass
 * pending_safe, so each converted tail is the generated `tail; return;` form. */
static int body_all_tails_depth_safe(const char *masked, const VaVec *depths,
                                     const VaVec *depth_safe)
{
    size_t n = strlen(masked);
    const char *p = masked;
    int any = 0;
    while ((p = strstr(p, TAIL_MACRO)) != NULL) {
        size_t pos = (size_t)(p - masked);
        uint32_t va;
        if (pos > 0 && word_char((unsigned char)masked[pos - 1u])) {
            p += TAIL_MACRO_LEN;
            continue;
        }
        if (pos + TAIL_MACRO_LEN < n &&
            masked[pos + TAIL_MACRO_LEN] == '_') {
            p += TAIL_MACRO_LEN;
            continue;
        }
        if (!tail_target(masked, n, pos, &va) ||
            !va_contains(depths, va) || !va_contains(depth_safe, va))
            return 0;
        any = 1;
        p += TAIL_MACRO_LEN;
    }
    return any;
}

static int body_is_tail_free(const char *s)
{
    if (strstr(s, "WC3_DIRECT_TAIL")) return 0;
    if (strstr(s, "dispatch_jmp")) return 0;
    if (strstr(s, "wc3_guest_set_pending_fn")) return 0;
    if (strstr(s, "disp_pending_")) return 0;
    /* WC3_CLEAN_CALL_HELPER is not a tail: the helper owns its transition
     * frame and cannot publish a pending target at this level.  Leaving the
     * caller tail-free preserves the original classification on a rerun, so
     * a call to it keeps the same CALL_DEPTH/CALL_CLEAN frame. */
    return 1;
}

static int word_at(const char *s, size_t n, size_t i, const char *w)
{
    size_t len = strlen(w);
    if (i + len > n) return 0;
    if (i > 0 && word_char((unsigned char)s[i - 1u])) return 0;
    if (strncmp(s + i, w, len) != 0) return 0;
    if (i + len < n && word_char((unsigned char)s[i + len])) return 0;
    return 1;
}

/* True when the statement beginning at `i` (a tail macro or dispatch_jmp)
 * ends at `;` and the next token is `return`.  This is the generated form that
 * leaves the pending slot empty on every reachable fall-through path. */
static int tail_followed_by_return(const char *s, size_t n, size_t i)
{
    size_t p = i;
    size_t depth = 0;
    while (p < n) {
        int c = (unsigned char)s[p];
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            if (depth) depth--;
        } else if (c == ';' && depth == 0) {
            p++;
            break;
        }
        p++;
    }
    while (p < n && (s[p] == ' ' || s[p] == '\t' ||
                     s[p] == '\r' || s[p] == '\n')) p++;
    return word_at(s, n, p, "return");
}

/* The clean frame does not save pending_valid/kind/target, so the slot must be
 * empty at every call in this body.  A tail is safe only in the generated
 * `tail; return;` form; a manual pending write makes the body ineligible. */
static int body_pending_safe(const char *s)
{
    size_t n = strlen(s);
    const char *p;
    if (strstr(s, "disp_pending_")) return 0;
    if (strstr(s, "wc3_guest_set_pending_fn")) return 0;
    for (p = s; (p = strstr(p, "WC3_DIRECT_TAIL")) != NULL; p++) {
        size_t i = (size_t)(p - s);
        if (word_at(s, n, i, "WC3_DIRECT_TAIL") &&
            !tail_followed_by_return(s, n, i)) return 0;
    }
    for (p = s; (p = strstr(p, "dispatch_jmp")) != NULL; p++) {
        size_t i = (size_t)(p - s);
        if (word_at(s, n, i, "dispatch_jmp") &&
            !tail_followed_by_return(s, n, i)) return 0;
    }
    return 1;
}

static int call_target_from(const char *masked, size_t n, size_t pos,
                            size_t macro_len, int reject_suffix, uint32_t *out)
{
    size_t p = pos + macro_len;
    uint32_t v = 0;
    size_t i;
    if (pos > 0 && word_char((unsigned char)masked[pos - 1u])) return 0;
    if (reject_suffix && p < n && masked[p] == '_') return 0;
    while (p < n && (masked[p] == ' ' || masked[p] == '\t')) p++;
    if (p >= n || masked[p] != '(') return 0;
    p++;
    while (p < n && (masked[p] == ' ' || masked[p] == '\t')) p++;
    if (p + 10u > n || masked[p] != 'L' || masked[p + 1] != '_') return 0;
    p += 2;
    for (i = 0; i < 8u; i++) {
        int c = (unsigned char)masked[p + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (uint32_t)d;
    }
    if (p + 8u < n && word_char((unsigned char)masked[p + 8u])) return 0;
    *out = v;
    return 1;
}

static int call_target(const char *masked, size_t n, size_t pos, uint32_t *out)
{
    return call_target_from(masked, n, pos, CALL_MACRO_LEN, 1, out);
}

static int clean_call_target(const char *masked, size_t n, size_t pos,
                             uint32_t *out)
{
    return call_target_from(masked, n, pos, CALL_CLEAN_LEN, 0, out);
}

/* End of a macro invocation, including the closing ')'.  The arguments are
 * simple generated tokens but scan parentheses so a future argument expression
 * cannot silently truncate the replacement. */
static size_t call_invocation_end(const char *masked, size_t n, size_t pos,
                                  size_t macro_len)
{
    size_t p = pos + macro_len;
    size_t depth = 0;
    while (p < n && (masked[p] == ' ' || masked[p] == '\t')) p++;
    if (p >= n || masked[p] != '(') return SIZE_MAX;
    for (; p < n; p++) {
        if (masked[p] == '(') {
            depth++;
        } else if (masked[p] == ')') {
            depth--;
            if (!depth) return p + 1u;
        }
    }
    return SIZE_MAX;
}

static int skip_index(const char *s, size_t end, size_t *p,
                      const char *prefix, char close)
{
    size_t len = strlen(prefix);
    size_t digits;
    if (*p + len > end || strncmp(s + *p, prefix, len) != 0) return 0;
    *p += len;
    digits = *p;
    while (*p < end && isdigit((unsigned char)s[*p])) (*p)++;
    if (*p == digits || *p >= end || s[*p] != close) return 0;
    (*p)++;
    return 1;
}

/* The post-P0 xmm pass can insert register spills between push32 and the
 * guard call on the same generated line.  Those stores cannot change esp or
 * the guest return address, so they do not invalidate the guard frame.  Accept
 * only the two exact spill forms emitted by that pass; any other intervening
 * statement keeps the generic clean frame. */
static int statement_is_xmm_spill(const char *s, size_t start, size_t end)
{
    size_t p = start;
    size_t len;
    while (p < end && isspace((unsigned char)s[p])) p++;

    len = strlen("xmm_store_full(");
    if (p + len <= end && strncmp(s + p, "xmm_store_full(", len) == 0) {
        p += len;
        if (p >= end || s[p] != '&') return 0;
        p++;
        if (!skip_index(s, end, &p, "c->xmm[", ']')) return 0;
        while (p < end && isspace((unsigned char)s[p])) p++;
        if (p >= end || s[p] != ',') return 0;
        p++;
        while (p < end && isspace((unsigned char)s[p])) p++;
        if (p >= end || s[p] != '&') return 0;
        p++;
        if (!skip_index(s, end, &p, "_wc3_xmm_local[", ']')) return 0;
        while (p < end && isspace((unsigned char)s[p])) p++;
        if (p >= end || s[p] != ')') return 0;
        p++;
        while (p < end && isspace((unsigned char)s[p])) p++;
        return p == end;
    }

    if (!skip_index(s, end, &p, "c->xmm[", ']')) return 0;
    while (p < end && isspace((unsigned char)s[p])) p++;
    if (p >= end || s[p] != '=') return 0;
    p++;
    while (p < end && isspace((unsigned char)s[p])) p++;
    if (!skip_index(s, end, &p, "_wc3_xmm_local[", ']')) return 0;
    while (p < end && isspace((unsigned char)s[p])) p++;
    return p == end;
}

/* The guard helper owns the callee's return-address pop, so the call site must
 * be the generated `push32(ret); [xmm spill;] WC3_DIRECT_CALL...` sequence.
 * Check backwards over exact XMM spill statements instead of assuming that
 * push32 is the immediately preceding token. */
static int call_has_push32(const char *masked, size_t pos)
{
    size_t p = pos;
    for (;;) {
        size_t end;
        size_t start;
        while (p > 0 && isspace((unsigned char)masked[p - 1u])) p--;
        if (p == 0 || masked[p - 1u] != ';') return 0;
        end = p - 1u;
        while (end > 0 && isspace((unsigned char)masked[end - 1u])) end--;
        start = end;
        while (start > 0 && masked[start - 1u] != ';' &&
               masked[start - 1u] != '{' && masked[start - 1u] != '}') start--;
        while (start < end && isspace((unsigned char)masked[start])) start++;
        if (word_at(masked, end, start, "push32")) return 1;
        if (!statement_is_xmm_spill(masked, start, end)) return 0;
        p = start;
    }
}

static int tail_target(const char *masked, size_t n, size_t pos, uint32_t *out)
{
    size_t p = pos + TAIL_MACRO_LEN;
    uint32_t v = 0;
    size_t i;
    if (pos > 0 && word_char((unsigned char)masked[pos - 1u])) return 0;
    if (p < n && masked[p] == '_') return 0;   /* already _LEAF */
    while (p < n && (masked[p] == ' ' || masked[p] == '\t')) p++;
    if (p >= n || masked[p] != '(') return 0;
    p++;
    while (p < n && (masked[p] == ' ' || masked[p] == '\t')) p++;
    if (p + 10u > n || masked[p] != 'L' || masked[p + 1] != '_') return 0;
    p += 2;
    for (i = 0; i < 8u; i++) {
        int c = (unsigned char)masked[p + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (uint32_t)d;
    }
    if (p + 8u < n && word_char((unsigned char)masked[p + 8u])) return 0;
    *out = v;
    return 1;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static int cmp_guard(const void *a, const void *b)
{
    uint32_t x = ((const Guard *)a)->target;
    uint32_t y = ((const Guard *)b)->target;
    return (x > y) - (x < y);
}

static const Guard *guard_find(const GuardVec *v, uint32_t target)
{
    Guard key;
    if (!v || !v->n) return NULL;
    key.target = target;
    key.cookie = 0;
    key.fail = 0;
    return (const Guard *)bsearch(&key, v->p, v->n, sizeof *v->p, cmp_guard);
}

static void sort_guards(GuardVec *v)
{
    if (v->n > 1u) qsort(v->p, v->n, sizeof *v->p, cmp_guard);
}

/* Structural count used only to choose the static or shared helper.  The
 * rewrite itself repeats the pending-safety proof per function; this count is
 * deliberately independent of that proof because both helper variants have
 * identical semantics. */
static size_t count_guard_sites(const char *masked, size_t n,
                                const GuardVec *guards)
{
    size_t scan = 0;
    size_t count = 0;
    while (scan + DIRECT_PREFIX_LEN <= n) {
        const char *hit = strstr(masked + scan, DIRECT_PREFIX);
        size_t pos;
        size_t end;
        uint32_t va;
        if (!hit) break;
        pos = (size_t)(hit - masked);
        if (pos + DIRECT_PREFIX_LEN > n) break;
        if (!strncmp(hit, CALL_CLEAN, CALL_CLEAN_LEN)) {
            if (clean_call_target(masked, n, pos, &va) &&
                guard_find(guards, va) != NULL && call_has_push32(masked, pos) &&
                (end = call_invocation_end(masked, n, pos, CALL_CLEAN_LEN)) !=
                    SIZE_MAX) {
                count++;
                scan = end;
                continue;
            }
            scan = pos + CALL_CLEAN_LEN;
            continue;
        }
        if (!strncmp(hit, CALL_MACRO, CALL_MACRO_LEN)) {
            if (pos + CALL_MACRO_LEN > n) break;
            if (masked[pos + CALL_MACRO_LEN] == '_') {
                scan = pos + CALL_MACRO_LEN;
                continue;
            }
            if (call_target(masked, n, pos, &va) &&
                guard_find(guards, va) != NULL && call_has_push32(masked, pos) &&
                (end = call_invocation_end(masked, n, pos, CALL_MACRO_LEN)) !=
                    SIZE_MAX) {
                count++;
                scan = end;
                continue;
            }
            scan = pos + CALL_MACRO_LEN;
            continue;
        }
        scan = pos + DIRECT_PREFIX_LEN;
    }
    return count;
}

static const char *gs_include_name(size_t sites)
{
    return sites >= GS_STATIC_MIN_SITES ? "gs_cookie_call_static.h"
                                        : "gs_cookie_call.h";
}

static int va_contains(const VaVec *v, uint32_t x)
{
    if (!v->n) return 0;
    return bsearch(&x, v->p, v->n, sizeof x, cmp_u32) != NULL;
}

static size_t va_index(const VaVec *v, uint32_t x)
{
    const uint32_t *hit;
    if (!v->n) return SIZE_MAX;
    hit = (const uint32_t *)bsearch(&x, v->p, v->n, sizeof x, cmp_u32);
    return hit ? (size_t)(hit - v->p) : SIZE_MAX;
}

static void sort_vas(VaVec *v)
{
    if (v->n > 1u) qsort(v->p, v->n, sizeof *v->p, cmp_u32);
}

static void clean_count_add(CleanCountVec *v, uint32_t target)
{
    size_t i;
    for (i = 0; i < v->n; i++) {
        if (v->p[i].target == target) {
            v->p[i].sites++;
            return;
        }
    }
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2u : 256u;
        v->p = (CleanCount *)xrealloc(v->p, v->cap * sizeof *v->p);
    }
    v->p[v->n].target = target;
    v->p[v->n].sites = 1u;
    v->n++;
}

static int cmp_clean_count(const void *pa, const void *pb)
{
    const CleanCount *a = (const CleanCount *)pa;
    const CleanCount *b = (const CleanCount *)pb;
    if (a->sites != b->sites) return a->sites < b->sites ? 1 : -1;
    return (a->target > b->target) - (a->target < b->target);
}

/* P-6: profile-ranked clean targets.  The cap below selects by *site count*,
 * which is the wrong unit: a target called from one place 27.8 million times
 * looks cold next to one called from 700 places.  The boot/menu profile showed
 * 101 183 generic sites over 16 770 targets, and the top 20 targets alone
 * accounted for 69.3% of the 412.5 M generic executions.  A list of targets in
 * execution order (tools/lift/clean_hot_from_pgo.py) turns those sites into
 * direct calls. */
static VaVec g_clean_hot;

static void load_clean_hot(const char *path)
{
    char line[128];
    FILE *f;
    size_t i, w;
    if (!path || !*path) return;   /* the pipeline passes an empty param */
    f = fopen(path, "r");
    if (!f) die("cannot read --clean-hot file: %s", path);
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        char *end;
        unsigned long va;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || !*p) continue;
        if ((p[0] == 'L' || p[0] == 'l') && p[1] == '_') p += 2;
        va = strtoul(p, &end, 16);
        if (end == p || va > 0xFFFFFFFFul) continue;
        vec_push(&g_clean_hot, (uint32_t)va);
    }
    fclose(f);
    sort_vas(&g_clean_hot);
    /* Deduplicate: a repeated address would select the same helper twice. */
    for (i = 0, w = 0; i < g_clean_hot.n; i++)
        if (w == 0 || g_clean_hot.p[w - 1u] != g_clean_hot.p[i])
            g_clean_hot.p[w++] = g_clean_hot.p[i];
    g_clean_hot.n = w;
    if (g_clean_hot.n == 0u)
        fprintf(stderr, "leaf_call: --clean-hot list is empty: %s\n", path);
}

/* Pick the globally hottest clean targets.  The cap is deliberately small for
 * the site-count heuristic; the profile list is exempt because it was already
 * ranked by measured executions.  A listed address that this corpus does not
 * contain is skipped: emitting a helper prototype for a missing function would
 * fail the link after a corpus change. */
static void clean_helper_select(CleanCountVec *counts, VaVec *helpers)
{
    size_t i;
    if (counts->n > 1u)
        qsort(counts->p, counts->n, sizeof *counts->p, cmp_clean_count);
    for (i = 0; i < counts->n && helpers->n < g_clean_helper_max; i++) {
        if (counts->p[i].sites < g_clean_helper_min) break;
        vec_push(helpers, counts->p[i].target);
    }
    sort_vas(helpers);
    for (i = 0; i < g_clean_hot.n; i++) {
        size_t k;
        for (k = 0; k < counts->n; k++)
            if (counts->p[k].target == g_clean_hot.p[i]) break;
        if (k == counts->n) continue;
        if (!va_contains(helpers, g_clean_hot.p[i]))
            vec_push(helpers, g_clean_hot.p[i]);
    }
    sort_vas(helpers);
}

static size_t clean_count_selected_sites(const CleanCountVec *counts,
                                         const VaVec *helpers)
{
    size_t i;
    size_t sites = 0;
    for (i = 0; i < counts->n; i++)
        if (va_contains(helpers, counts->p[i].target))
            sites += counts->p[i].sites;
    return sites;
}

static void append_clean_helper_def(Buf *out, uint32_t va, size_t sites)
{
    char text[320];
    int len = snprintf(text, sizeof text,
                       "/* D4f clean helper: %zu call site%s in this TU. */\n"
                       "static __attribute__((noinline)) void "
                       "wc3_clean_L_%08X(CPU *c)\n"
                       "{\n"
                       "    WC3_DIRECT_CALL_CLEAN(L_%08X, c);\n"
                       "}\n\n",
                       sites, sites == 1u ? "" : "s", (unsigned)va,
                       (unsigned)va);
    if (len < 0 || (size_t)len >= sizeof text)
        die("clean helper definition overflow");
    buf_add(out, text, (size_t)len);
}

static int clean_helper_defined(const char *text, uint32_t va)
{
    char needle[128];
    int len = snprintf(needle, sizeof needle,
                       "static __attribute__((noinline)) void "
                       "wc3_clean_L_%08X(", (unsigned)va);
    if (len < 0 || (size_t)len >= sizeof needle)
        die("clean helper name overflow");
    return strstr(text, needle) != NULL;
}

/* Global-scope helper definitions live in one generated TU.  They are hidden
 * so a call site can bind directly without a PLT, and noinline so the helper
 * stays the single frame owner instead of being expanded back at every site. */
static void append_global_helper_def(Buf *out, uint32_t va)
{
    char text[320];
    int len = snprintf(text, sizeof text,
                       "__attribute__((noinline, visibility(\"hidden\")))\n"
                       "void wc3_clean_L_%08X(CPU *c)\n"
                       "{\n"
                       "    WC3_DIRECT_CALL_CLEAN(L_%08X, c);\n"
                       "}\n\n",
                       (unsigned)va, (unsigned)va);
    if (len < 0 || (size_t)len >= sizeof text)
        die("global clean helper definition overflow");
    buf_add(out, text, (size_t)len);
}

static void render_global_clean_helpers(Buf *b, const VaVec *helpers,
                                        int generic)
{
    size_t i;
    buf_str(b,
            "/* Generated by leaf_call --clean-helper-scope=global.\n"
            " * One hidden helper per selected target, plus the generic\n"
            " * low-site fallback.  Do not edit by hand. */\n"
            "#include \"cpu.h\"\n"
            "#include \"direct_call.h\"\n\n");
    for (i = 0; i < helpers->n; i++) {
        char line[80];
        int len = snprintf(line, sizeof line, "void L_%08X(CPU *c);\n",
                           (unsigned)helpers->p[i]);
        if (len < 0 || (size_t)len >= sizeof line)
            die("global clean helper prototype overflow");
        buf_add(b, line, (size_t)len);
    }
    if (helpers->n) buf_str(b, "\n");
    if (generic) {
        buf_str(b,
                "__attribute__((noinline, visibility(\"hidden\")))\n"
                "void wc3_clean_call(wc3_lifted_fn fn, CPU *c)\n"
                "{\n"
                "    WC3_DIRECT_CALL_CLEAN(fn, c);\n"
                "}\n\n");
    }
    for (i = 0; i < helpers->n; i++)
        append_global_helper_def(b, helpers->p[i]);
}

static void write_global_clean_helpers(const char *path, const VaVec *helpers,
                                       int generic)
{
    Buf b = {0};
    render_global_clean_helpers(&b, helpers, generic);
    write_file(path, b.p ? b.p : "", b.n);
    free(b.p);
}

static void buf_insert_after_line(Buf *out, const char *needle,
                                  const char *text, size_t text_len);

/* In global scope the helper is defined in another TU, so each caller needs a
 * declaration.  Insert only declarations for helpers this TU actually calls;
 * the helper definition itself is emitted once by the driver.  A rerun already
 * has the declaration and is left unchanged. */
static void buf_insert_clean_helper_decls(Buf *out, const VaVec *helpers)
{
    Buf decls = {0};
    size_t i;
    if (!out->p || !helpers->n) return;
    for (i = 0; i < helpers->n; i++) {
        char call[96];
        char line[160];
        uint32_t va = helpers->p[i];
        int call_len = snprintf(call, sizeof call,
                                "WC3_CLEAN_CALL_HELPER(L_%08X, c);",
                                (unsigned)va);
        int line_len;
        if (call_len <= 0 || (size_t)call_len >= sizeof call) continue;
        if (!strstr(out->p, call)) continue;
        line_len = snprintf(
            line, sizeof line,
            "extern __attribute__((visibility(\"hidden\"))) void "
            "wc3_clean_L_%08X(CPU *c);\n", (unsigned)va);
        if (line_len <= 0 || (size_t)line_len >= sizeof line)
            die("global clean helper declaration overflow");
        if (strstr(out->p, line)) continue;
        buf_add(&decls, line, (size_t)line_len);
    }
    if (decls.n) {
        if (!strstr(out->p, "#include \"direct_call.h\""))
            die("global clean helper call without a direct_call.h include");
        buf_insert_after_line(out, "#include \"direct_call.h\"",
                              decls.p, decls.n);
    }
    free(decls.p);
}

static void buf_insert_at(Buf *out, size_t at, const char *text, size_t text_len)
{
    if (!out->p || !text_len) return;
    if (at > out->n) at = out->n;
    buf_reserve(out, text_len);
    memmove(out->p + at + text_len, out->p + at, out->n - at + 1u);
    memcpy(out->p + at, text, text_len);
    out->n += text_len;
}

static const char *path_base(const char *path)
{
    const char *p = path;
    const char *last = NULL;
    for (; *p; p++)
        if (*p == '/' || *p == '\\') last = p;
    return last ? last + 1 : path;
}

static void collect_sets(const char *path, VaVec *leafs, VaVec *bare_leafs,
                         VaVec *ret_leafs, VaVec *depths, VaVec *known,
                         VaVec *unsafe, GuardVec *guards, size_t *funcs)
{
    size_t n;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    size_t scan = 0;
    mask_code(text, n, masked);
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        uint32_t cookie, fail;
        char saved;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open + 1u < n && masked[open] == '\r' && masked[open + 1u] == '{') open++;
        if (open >= n || masked[open] != '{') {
            scan = open + 1u;
            continue;
        }
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        (*funcs)++;
        if (func_va(masked, n, hdr, &va)) {
            saved = masked[close + 1u];
            masked[close + 1u] = 0;
            vec_push(known, va);
            if (body_is_leaf(masked + open)) vec_push(leafs, va);
            if (body_is_bare_leaf(masked + open)) vec_push(bare_leafs, va);
            if (body_is_ret_leaf(masked + open)) vec_push(ret_leafs, va);
            if (body_is_tail_free(masked + open)) vec_push(depths, va);
            if (!body_pending_safe(masked + open)) vec_push(unsafe, va);
            if (parse_gs_cookie_guard(masked + open, &cookie, &fail))
                guard_push(guards, va, cookie, fail);
            masked[close + 1u] = saved;
        }
        scan = close + 1u;
    }
    free(masked);
    free(text);
}

/* Count clean-frame candidate sites in one translation unit.  This is used
 * twice: once with `index == known` to pick the global pilot targets, and once
 * per file with `index == clean_helpers` to decide which helpers are worth
 * emitting in that TU.  The scanner mirrors the eligibility rules in
 * rewrite_calls; a mismatch would only produce an unused helper, never a
 * semantic change. */
static void collect_clean_counts_file(const char *path,
                                      const VaVec *leafs,
                                      const VaVec *bare_leafs,
                                      const VaVec *depths,
                                      const VaVec *known,
                                      const VaVec *unsafe,
                                      const GuardVec *guards,
                                      const VaVec *index, size_t *counts)
{
    size_t n;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    size_t scan = 0;
    mask_code(text, n, masked);
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t caller;
        char saved;
        size_t p;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open + 1u < n && masked[open] == '\r' && masked[open + 1u] == '{')
            open++;
        if (open >= n || masked[open] != '{') {
            scan = open + 1u;
            continue;
        }
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        if (!func_va(masked, n, hdr, &caller) ||
            va_contains(unsafe, caller)) {
            scan = close + 1u;
            continue;
        }
        saved = masked[close + 1u];
        masked[close + 1u] = 0;
        p = open;
        while (p < close + 1u) {
            const char *hit = strstr(masked + p, DIRECT_PREFIX);
            size_t pos;
            uint32_t va;
            size_t idx;
            if (!hit) break;
            pos = (size_t)(hit - masked);
            if (pos + DIRECT_PREFIX_LEN > close + 1u) break;
            if (!strncmp(hit, CALL_CLEAN, CALL_CLEAN_LEN)) {
                if (clean_call_target(masked, close + 1u, pos, &va) &&
                    va_contains(known, va) &&
                    !(guards && guard_find(guards, va) != NULL)) {
                    idx = va_index(index, va);
                    if (idx != SIZE_MAX) counts[idx]++;
                }
                p = pos + CALL_CLEAN_LEN;
                continue;
            }
            if (!strncmp(hit, CALL_MACRO, CALL_MACRO_LEN)) {
                if (pos + CALL_MACRO_LEN > close + 1u) break;
                if (masked[pos + CALL_MACRO_LEN] == '_') {
                    p = pos + CALL_MACRO_LEN;
                    continue;
                }
                if (call_target(masked, close + 1u, pos, &va) &&
                    va_contains(known, va) &&
                    !va_contains(leafs, va) &&
                    !va_contains(bare_leafs, va) &&
                    !va_contains(depths, va) &&
                    !(guards && guard_find(guards, va) != NULL)) {
                    idx = va_index(index, va);
                    if (idx != SIZE_MAX) counts[idx]++;
                }
                p = pos + CALL_MACRO_LEN;
                continue;
            }
            p = pos + DIRECT_PREFIX_LEN;
        }
        /* A rerun already contains helper calls.  Count them as clean sites so
         * the same global targets stay selected and existing helpers are not
         * duplicated.  The rewrite leaves these call sites untouched. */
        p = open;
        while (p < close + 1u) {
            const char *hit = strstr(masked + p, CLEAN_HELPER_CALL);
            size_t pos;
            uint32_t va;
            size_t idx;
            if (!hit) break;
            pos = (size_t)(hit - masked);
            if (pos + CLEAN_HELPER_CALL_LEN > close + 1u) break;
            if (call_target_from(masked, close + 1u, pos,
                                 CLEAN_HELPER_CALL_LEN, 0, &va) &&
                va_contains(known, va)) {
                idx = va_index(index, va);
                if (idx != SIZE_MAX) counts[idx]++;
            }
            p = pos + CLEAN_HELPER_CALL_LEN;
        }
        p = open;
        while (p < close + 1u) {
            const char *hit = strstr(masked + p, CLEAN_GENERIC_CALL);
            size_t pos;
            uint32_t va;
            size_t idx;
            if (!hit) break;
            pos = (size_t)(hit - masked);
            if (pos + CLEAN_GENERIC_CALL_LEN > close + 1u) break;
            if (call_target_from(masked, close + 1u, pos,
                                 CLEAN_GENERIC_CALL_LEN, 0, &va) &&
                va_contains(known, va)) {
                idx = va_index(index, va);
                if (idx != SIZE_MAX) counts[idx]++;
                g_clean_generic_seen++;
            }
            p = pos + CLEAN_GENERIC_CALL_LEN;
        }
        masked[close + 1u] = saved;
        scan = close + 1u;
    }
    free(masked);
    free(text);
}

#include "leaf_call_rewrite.h"

static unsigned parse_uint_option(const char *name, const char *value)
{
    char *end = NULL;
    unsigned long v;
    if (!value || !*value || value[0] == '-') die("invalid %s: %s", name, value);
    v = strtoul(value, &end, 10);
    if (!end || *end || v == 0 || v > 1000000ul)
        die("invalid %s: %s", name, value);
    return (unsigned)v;
}

int main(int argc, char **argv)
{
    const char *inputs = NULL;
    const char *out_dir = NULL;
    const char *report = NULL;
    int quiet = 0;
    int gs_cookie = 0;
    PathVec paths = {0};
    VaVec leafs = {0}, bare_leafs = {0}, ret_leafs = {0};
    VaVec depths = {0}, known = {0}, unsafe = {0};
    VaVec depth_safe = {0};
    VaVec clean_helpers = {0};
    GuardVec guards = {0};
    size_t funcs = 0, rewrites = 0;
    size_t calls = 0, leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t gs_rw = 0;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0;
    size_t clean_helper_funcs = 0, clean_helper_rw = 0, clean_generic_rw = 0;
    size_t clean_sites_total = 0, clean_targets_total = 0;
    size_t clean_targets_1 = 0, clean_targets_2 = 0;
    size_t clean_targets_3_7 = 0, clean_targets_8_plus = 0;
    size_t clean_sites_selected = 0;
    int need_clean_counts = 0;
    char *clean_helper_path = NULL;
    size_t calls_rw = 0;
    unsigned jobs;
    size_t i;

    if (argc == 2 && !strcmp(argv[1], "--self-test")) return self_test();
    for (i = 1; i < (size_t)argc; i++) {
        if (!strcmp(argv[i], "--inputs") && i + 1 < (size_t)argc) {
            inputs = argv[++i];
        } else if (!strcmp(argv[i], "--out-dir") && i + 1 < (size_t)argc) {
            out_dir = argv[++i];
        } else if (!strcmp(argv[i], "--report") && i + 1 < (size_t)argc) {
            report = argv[++i];
        } else if (!strcmp(argv[i], "--quiet")) {
            quiet = 1;
        } else if (!strcmp(argv[i], "--gs-cookie")) {
            gs_cookie = 1;
        } else if (!strncmp(argv[i], "--gs-cookie=", 12)) {
            const char *value = argv[i] + 12;
            if (!strcmp(value, "0")) {
                gs_cookie = 0;
            } else if (!strcmp(value, "1")) {
                gs_cookie = 1;
            } else {
                die("invalid --gs-cookie value: %s", value);
            }
        } else if (!strcmp(argv[i], "--tail-depth")) {
            g_tail_depth = 1;
        } else if (!strncmp(argv[i], "--tail-depth=", 13)) {
            const char *value = argv[i] + 13;
            if (!strcmp(value, "0")) {
                g_tail_depth = 0;
            } else if (!strcmp(value, "1")) {
                g_tail_depth = 1;
            } else {
                die("invalid --tail-depth value: %s", value);
            }
        } else if (!strcmp(argv[i], "--clean-helper")) {
            g_clean_helper = 1;
        } else if (!strncmp(argv[i], "--clean-helper=", 15)) {
            const char *value = argv[i] + 15;
            if (!strcmp(value, "0")) {
                g_clean_helper = 0;
            } else if (!strcmp(value, "1")) {
                g_clean_helper = 1;
            } else {
                die("invalid --clean-helper value: %s", value);
            }
        } else if (!strncmp(argv[i], "--clean-helper-max=", 19)) {
            g_clean_helper_max = parse_uint_option("--clean-helper-max",
                                                   argv[i] + 19);
        } else if (!strncmp(argv[i], "--clean-helper-min=", 19)) {
            g_clean_helper_min = parse_uint_option("--clean-helper-min",
                                                   argv[i] + 19);
        } else if (!strncmp(argv[i], "--clean-helper-file-min=", 24)) {
            g_clean_helper_file_min =
                parse_uint_option("--clean-helper-file-min", argv[i] + 24);
        } else if (!strcmp(argv[i], "--clean-helper-stats")) {
            g_clean_helper_stats = 1;
        } else if (!strcmp(argv[i], "--clean-helper-generic")) {
            g_clean_helper_generic = 1;
        } else if (!strncmp(argv[i], "--clean-helper-generic=", 23)) {
            const char *value = argv[i] + 23;
            if (!strcmp(value, "0")) {
                g_clean_helper_generic = 0;
            } else if (!strcmp(value, "1")) {
                g_clean_helper_generic = 1;
            } else {
                die("invalid --clean-helper-generic value: %s", value);
            }
        } else if (!strncmp(argv[i], "--clean-helper-scope=", 21)) {
            const char *value = argv[i] + 21;
            if (!strcmp(value, "tu")) {
                g_clean_helper_scope = CLEAN_HELPER_SCOPE_TU;
            } else if (!strcmp(value, "global")) {
                g_clean_helper_scope = CLEAN_HELPER_SCOPE_GLOBAL;
            } else {
                die("invalid --clean-helper-scope value: %s", value);
            }
        } else if (!strncmp(argv[i], "--clean-hot=", 12)) {
            load_clean_hot(argv[i] + 12);
        } else if (!strncmp(argv[i], "--clean-helper-out=", 19)) {
            g_clean_helper_out = argv[i] + 19;
            if (!*g_clean_helper_out) g_clean_helper_out = NULL;
        } else {
            die("unknown argument: %s", argv[i]);
        }
    }
    if (!inputs || !out_dir) die("--inputs and --out-dir are required");
    if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL && !g_clean_helper)
        die("--clean-helper-scope=global requires --clean-helper=1");
    if (g_clean_helper_generic && g_clean_helper_scope != CLEAN_HELPER_SCOPE_GLOBAL)
        die("--clean-helper-generic requires --clean-helper-scope=global");
    if (g_clean_helper_out && g_clean_helper_scope != CLEAN_HELPER_SCOPE_GLOBAL)
        die("--clean-helper-out requires --clean-helper-scope=global");
    if (g_clean_hot.n && !g_clean_helper)
        die("--clean-hot requires --clean-helper=1");

    read_paths(inputs, &paths);
    jobs = leaf_worker_count(paths.n);
    collect_parallel(&paths, jobs, &leafs, &bare_leafs, &ret_leafs, &depths,
                     &known, &unsafe, &guards, &funcs);
    if (!funcs) die("no canonical functions parsed from %zu inputs", paths.n);
    sort_vas(&leafs);
    sort_vas(&bare_leafs);
    sort_vas(&ret_leafs);
    sort_vas(&depths);
    sort_vas(&known);
    sort_vas(&unsafe);
    sort_guards(&guards);
    g_clean_generic_seen = 0;
    need_clean_counts = g_clean_helper || g_clean_helper_stats ||
                        g_clean_helper_generic;
    if (need_clean_counts) {
        CleanCountVec all = {0};
        size_t *counts;
        size_t i;
        if (!known.n) die("clean helper: empty known set");
        counts = (size_t *)calloc(known.n, sizeof *counts);
        if (!counts) die("out of memory");
        for (i = 0; i < paths.n; i++)
            collect_clean_counts_file(paths.p[i], &leafs, &bare_leafs, &depths,
                                      &known, &unsafe,
                                      gs_cookie ? &guards : NULL,
                                      &known, counts);
        for (i = 0; i < known.n; i++) {
            if (!counts[i]) continue;
            clean_sites_total += counts[i];
            clean_targets_total++;
            if (counts[i] == 1u) clean_targets_1++;
            else if (counts[i] == 2u) clean_targets_2++;
            else if (counts[i] < 8u) clean_targets_3_7++;
            else clean_targets_8_plus++;
            if (all.n == all.cap) {
                all.cap = all.cap ? all.cap * 2u : 256u;
                all.p = (CleanCount *)xrealloc(all.p,
                                               all.cap * sizeof *all.p);
            }
            all.p[all.n].target = known.p[i];
            all.p[all.n].sites = counts[i];
            all.n++;
        }
        clean_helper_select(&all, &clean_helpers);
        clean_sites_selected = clean_count_selected_sites(&all, &clean_helpers);
        free(all.p);
        free(counts);
    }
    if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL && g_clean_helper) {
        const char *base = "wc3_clean_helpers.c";
        size_t out_len = strlen(out_dir);
        size_t base_len = strlen(base);
        if (g_clean_helper_out) {
            clean_helper_path = xstrdup(g_clean_helper_out);
        } else {
            clean_helper_path = (char *)xmalloc(out_len + base_len + 2u);
            memcpy(clean_helper_path, out_dir, out_len);
            if (out_len && clean_helper_path[out_len - 1u] != '/' &&
                clean_helper_path[out_len - 1u] != '\\')
                clean_helper_path[out_len++] = '/';
            memcpy(clean_helper_path + out_len, base, base_len + 1u);
        }
        for (i = 0; i < paths.n; i++) {
            const char *pbase = path_base(paths.p[i]);
            if (!strcmp(pbase, path_base(clean_helper_path)))
                die("clean helper output collides with input %s",
                    paths.p[i]);
        }
    }
    depth_safe_build(&paths, &depth_safe);
    rewrite_parallel(&paths, jobs, out_dir, &leafs, &bare_leafs, &ret_leafs,
                     &depths, &depth_safe, &known, &unsafe,
                     gs_cookie ? &guards : NULL, &clean_helpers,
                     &calls, &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                     &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                     &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                     &clean_helper_funcs, &clean_helper_rw,
                     &clean_generic_rw);
    if (clean_helper_path) {
        int generic_used = (g_clean_helper_generic && clean_generic_rw != 0) ||
                           g_clean_generic_seen != 0;
        write_global_clean_helpers(clean_helper_path, &clean_helpers,
                                   generic_used);
        clean_helper_funcs = clean_helpers.n + (generic_used ? 1u : 0u);
    }
    rewrites = leaf_rw + bare_rw + depth_rw + clean_rw + tail_leaf_rw +
               tail_bare_rw + tail_depth_rw + gs_rw + clean_helper_rw +
               clean_generic_rw;
    calls_rw = leaf_rw + bare_rw + depth_rw + clean_rw + gs_rw +
               clean_helper_rw + clean_generic_rw;

    if (report) {
        FILE *f = fopen(report, "wb");
        if (!f) die("cannot create report %s", report);
        fprintf(f,
                "{\n"
                "  \"schema\": 1,\n"
                "  \"inputs\": %zu,\n"
                "  \"functions\": %zu,\n"
                "  \"leaf_functions\": %zu,\n"
                "  \"bare_leaf_functions\": %zu,\n"
                "  \"ret_leaf_functions\": %zu,\n"
                "  \"tail_free_functions\": %zu,\n"
                "  \"depth_safe_functions\": %zu,\n"
                "  \"known_functions\": %zu,\n"
                "  \"unsafe_callers\": %zu,\n"
                "  \"gs_cookie_guards\": %zu,\n"
                "  \"gs_cookie_enabled\": %d,\n"
                "  \"clean_helper_enabled\": %d,\n"
                "  \"clean_helper_scope\": \"%s\",\n"
                "  \"clean_helper_generic\": %d,\n"
                "  \"clean_helper_stats\": %d,\n"
                "  \"clean_helper_targets\": %zu,\n"
                "  \"clean_helper_functions\": %zu,\n"
                "  \"clean_helper_sites\": %zu,\n"
                "  \"clean_sites_total\": %zu,\n"
                "  \"clean_targets\": %zu,\n"
                "  \"clean_targets_1\": %zu,\n"
                "  \"clean_targets_2\": %zu,\n"
                "  \"clean_targets_3_7\": %zu,\n"
                "  \"clean_targets_8_plus\": %zu,\n"
                "  \"clean_sites_selected\": %zu,\n"
                "  \"clean_generic_rewritten\": %zu,\n"
                "  \"clean_generic_existing\": %zu,\n"
                "  \"calls_seen\": %zu,\n"
                "  \"calls_rewritten\": %zu,\n"
                "  \"calls_leaf_rewritten\": %zu,\n"
                "  \"calls_bare_rewritten\": %zu,\n"
                "  \"calls_depth_rewritten\": %zu,\n"
                "  \"calls_clean_rewritten\": %zu,\n"
                "  \"calls_gs_cookie_rewritten\": %zu,\n"
                "  \"tails_seen\": %zu,\n"
                "  \"tails_leaf_rewritten\": %zu,\n"
                "  \"tails_bare_rewritten\": %zu,\n"
                "  \"tails_depth_candidates\": %zu,\n"
                "  \"tails_depth_safe_candidates\": %zu,\n"
                "  \"tails_depth_rewritten\": %zu,\n"
                "  \"tail_depth_enabled\": %d,\n"
                "  \"rewrites_total\": %zu,\n"
                "  \"verdict\": \"pass\"\n"
                "}\n",
                paths.n, funcs, leafs.n, bare_leafs.n, ret_leafs.n, depths.n,
                depth_safe.n, known.n, unsafe.n, guards.n, gs_cookie ? 1 : 0,
                g_clean_helper ? 1 : 0,
                g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL ? "global"
                                                                   : "tu",
                g_clean_helper_generic ? 1 : 0, g_clean_helper_stats ? 1 : 0,
                clean_helpers.n, clean_helper_funcs, clean_helper_rw,
                clean_sites_total, clean_targets_total, clean_targets_1,
                clean_targets_2, clean_targets_3_7, clean_targets_8_plus,
                clean_sites_selected, clean_generic_rw, g_clean_generic_seen,
                calls, calls_rw, leaf_rw, bare_rw, depth_rw, clean_rw, gs_rw,
                tails, tail_leaf_rw, tail_bare_rw, tail_depth_candidates,
                tail_depth_safe_candidates, tail_depth_rw,
                g_tail_depth ? 1 : 0, rewrites);
        if (fclose(f) != 0) die("cannot close report %s", report);
    }
    if (!quiet)
        printf("leaf_call: %zu inputs, %zu functions, %zu leafs (%zu bare), "
               "%zu tail-free, %zu depth-safe, %zu guards, %zu calls, %zu tails, "
               "%zu rewritten (leaf %zu, bare %zu, depth %zu, clean %zu, "
               "gs-cookie %zu, clean-helper %zu sites in %zu functions "
               "(%zu targets), clean-generic %zu, tail-leaf %zu, tail-bare %zu, "
               "tail-depth-candidates %zu, tail-depth-safe-candidates %zu, "
               "tail-depth-rewritten %zu)\n",
               paths.n, funcs, leafs.n, bare_leafs.n, depths.n, depth_safe.n,
               guards.n, calls, tails, rewrites, leaf_rw, bare_rw, depth_rw,
               clean_rw, gs_rw, clean_helper_rw, clean_helper_funcs,
               clean_helpers.n, clean_generic_rw, tail_leaf_rw, tail_bare_rw,
               tail_depth_candidates, tail_depth_safe_candidates,
               tail_depth_rw);

    for (i = 0; i < paths.n; i++) free(paths.p[i]);
    free(paths.p);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(unsafe.p);
    free(guards.p);
    free(clean_helpers.p);
    free(clean_helper_path);
    return 0;
}

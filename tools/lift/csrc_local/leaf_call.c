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
static size_t g_clean_generic_always_seen;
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
#define CLEAN_GENERIC_ALWAYS_CALL "WC3_CLEAN_CALL_GENERIC_ALWAYS"
#define CLEAN_GENERIC_ALWAYS_LEN (sizeof(CLEAN_GENERIC_ALWAYS_CALL) - 1u)
#define CLEAN_GENERIC_NAME "wc3_clean_call"
#define CLEAN_GENERIC_ALWAYS_NAME "wc3_clean_call_always"
#define CALL_CLEAN_ALWAYS CALL_MACRO "_CLEAN_ALWAYS"
#define CALL_CLEAN_ALWAYS_LEN (sizeof(CALL_CLEAN_ALWAYS) - 1u)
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
 * The call site form is `push32(ret); WC3_DIRECT_CALL[_CLEAN](L_guard, c);`.
 * Only this exact body is eligible for the shared guard helper: a different
 * register, extra instruction, or a non-tail failure path stays on the generic
 * direct-call frame. */
static int parse_gs_cookie_guard(const char *s, uint32_t *cookie,
                                 uint32_t *fail)
{
    size_t n = strlen(s);
    char *compact = (char *)xmalloc(n + 1u);
    size_t i;
    size_t j = 0;
    unsigned ck = 0, fl = 0;
    int used = 0;
    int r;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isspace(c)) compact[j++] = (char)c;
    }
    compact[j] = 0;
    r = sscanf(compact,
               "{flags_sub(c,c->ecx,rd32((GVA(0x%8x))),4);"
               "if(!c->zf){WC3_DIRECT_TAIL(L_%8x,c);return;}"
               "c->esp+=4;return;}%n",
               &ck, &fl, &used);
    free(compact);
    if (r != 2 || used != (int)j) return 0;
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

static size_t word_count(const char *s, const char *w)
{
    size_t n = strlen(s);
    size_t len = strlen(w);
    size_t i, count = 0;
    for (i = 0; i + len <= n; i++)
        if (word_at(s, n, i, w)) count++;
    return count;
}

/* True only for the publishing WC3_DIRECT_TAIL(L_x, c) form.  The _LEAF,
 * _BARE and _DEPTH tails enter the target directly and never set
 * disp_pending_*; counting them as an always-published tail would be wrong. */
static int publishing_tail_at(const char *s, size_t n, size_t pos)
{
    if (pos + TAIL_MACRO_LEN > n) return 0;
    if (memcmp(s + pos, TAIL_MACRO, TAIL_MACRO_LEN) != 0) return 0;
    if (pos > 0 && word_char((unsigned char)s[pos - 1u])) return 0;
    if (pos + TAIL_MACRO_LEN < n && s[pos + TAIL_MACRO_LEN] == '_')
        return 0;
    return 1;
}

/* True when the last publishing direct tail / dispatch_jmp in the body is a
 * top-level statement.  A conditional tail is not enough: a path that skips
 * the branch would fall through without publishing pending.  The generated
 * form has the final top-level `tail; return;`, so this is the cheap
 * structural proof. */
static int body_ends_in_top_level_tail(const char *s)
{
    size_t n = strlen(s);
    size_t last = SIZE_MAX;
    size_t i;
    const char *p;
    int depth = 0;
    size_t depth_at_last = 0;
    for (p = s; (p = strstr(p, TAIL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        if (!publishing_tail_at(s, n, pos)) continue;
        last = pos;
    }
    for (p = s; (p = strstr(p, "dispatch_jmp")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        if (word_at(s, n, pos, "dispatch_jmp") &&
            (last == SIZE_MAX || pos > last)) last = pos;
    }
    if (last == SIZE_MAX) return 0;
    for (i = 0; i < last; i++) {
        if (s[i] == '{') depth++;
        else if (s[i] == '}') depth--;
    }
    depth_at_last = (size_t)depth;
    /* The body passed in starts at the function's opening brace, so a
     * top-level statement has relative depth 1. */
    if (depth_at_last != 1u) return 0;
    if (word_at(s, n, last, "dispatch_jmp"))
        return tail_followed_by_return(s, n, last);
    return tail_followed_by_return(s, n, last);
}

static size_t skip_space(const char *s, size_t n, size_t i)
{
    while (i < n && (s[i] == ' ' || s[i] == '\t' ||
                     s[i] == '\r' || s[i] == '\n')) i++;
    return i;
}

static size_t trim_space(const char *s, size_t start, size_t end)
{
    while (end > start && (s[end - 1u] == ' ' || s[end - 1u] == '\t' ||
                           s[end - 1u] == '\r' || s[end - 1u] == '\n'))
        end--;
    return end;
}

static int body_has_word(const char *s, size_t n, const char *word)
{
    size_t i;
    size_t len = strlen(word);
    for (i = 0; i + len <= n; i++)
        if (word_at(s, n, i, word)) return 1;
    return 0;
}

static int span_has_word(const char *s, size_t start, size_t end,
                         const char *word)
{
    size_t i;
    size_t len = strlen(word);
    for (i = start; i + len <= end; i++)
        if (word_at(s, end, i, word)) return 1;
    return 0;
}

static int word_ends_before(const char *s, size_t pos, const char *word)
{
    size_t len = strlen(word);
    if (pos < len || strncmp(s + pos - len, word, len) != 0) return 0;
    if (pos > len && word_char((unsigned char)s[pos - len - 1u])) return 0;
    return 1;
}

/* A switch or block that is the body of an if/else/loop without braces can be
 * skipped by the controlling condition.  A standalone block/switch has a
 * statement boundary (`;`, `}`, `{`, or a label colon) before it. */
static int controlled_statement_before(const char *s, size_t pos)
{
    size_t p = pos;
    while (p > 0 && (s[p - 1u] == ' ' || s[p - 1u] == '\t' ||
                     s[p - 1u] == '\r' || s[p - 1u] == '\n'))
        p--;
    if (p == 0) return 0;
    if (s[p - 1u] == ')') return 1;
    if (word_ends_before(s, p, "else") || word_ends_before(s, p, "do"))
        return 1;
    return 0;
}

/* One switch clause is a tail-publishing region when its last statement is a
 * plain tail/dispatch_jmp followed by `return;`.  A clause wrapped in braces
 * is unwrapped first.  An empty clause is allowed to fall through to the next
 * label; the caller rejects an empty *last* clause.  The proof is deliberately
 * local: an if/else clause that is not itself the final `tail; return;` shape
 * stays rejected rather than growing a complete statement parser. */
static int region_ends_in_tail_return(const char *s, size_t n,
                                      size_t start, size_t end)
{
    size_t p;
    size_t ret;
    size_t last_tail = SIZE_MAX;
    start = skip_space(s, n, start);
    end = trim_space(s, start, end);
    if (start >= end) return 1;
    while (s[start] == '{') {
        size_t close = matching_brace(s, end, start);
        if (close == SIZE_MAX || close + 1u != end) break;
        start = skip_space(s, n, start + 1u);
        end = trim_space(s, start, close);
        if (start >= end) return 0;
    }
    /* A branch before the final tail could skip it and reach a normal return.
     * Straight-line clause bodies are the narrow shape this proof accepts. */
    if (span_has_word(s, start, end, "if") ||
        span_has_word(s, start, end, "for") ||
        span_has_word(s, start, end, "while") ||
        span_has_word(s, start, end, "do") ||
        span_has_word(s, start, end, "switch"))
        return 0;
    ret = SIZE_MAX;
    for (p = start; p + 6u <= end; p++)
        if (word_at(s, end, p, "return")) ret = p;
    if (ret == SIZE_MAX) return 0;
    /* Keep the whitespace scan inside the clause.  Unwrapping a braced
     * clause trims the space before its closing brace, so an unbounded
     * skip would step over that brace and reject every `{ tail; return; }`
     * clause. */
    p = skip_space(s, end, ret + 6u);
    if (p >= end || s[p] != ';') return 0;
    p = skip_space(s, end, p + 1u);
    if (p != end) return 0;
    for (p = start; p < ret; p++) {
        if (publishing_tail_at(s, n, p) ||
            word_at(s, ret, p, "dispatch_jmp"))
            last_tail = p;
    }
    if (last_tail == SIZE_MAX) return 0;
    return tail_followed_by_return(s, n, last_tail);
}

/* A final top-level switch is a second sufficient proof: a `default` label
 * makes it exhaustive, every top-level clause ends in the generated
 * `tail; return;` form, and no goto/break/continue can leave a clause before
 * that tail.  This accepts the generated jump-table shape that the
 * top-level-final-tail rule deliberately rejected, while a switch without a
 * default, with a fall-through clause, or with an early transfer stays
 * checked. */
static int body_ends_in_exhaustive_switch(const char *s)
{
    size_t n = strlen(s);
    size_t i, p, sw = SIZE_MAX;
    size_t depth = 0;
    size_t sw_depth = 0;
    size_t top_block = SIZE_MAX;
    size_t sw_top_block = SIZE_MAX;
    size_t close_paren = SIZE_MAX;
    size_t sw_open, sw_close;
    size_t block_close = SIZE_MAX;
    size_t region_start;
    size_t defaults = 0;
    int saw_label = 0;
    int d = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == '{') {
            depth++;
            if (depth == 2) top_block = i;
        } else if (s[i] == '}') {
            if (depth == 2) top_block = SIZE_MAX;
            if (depth) depth--;
        } else if ((depth == 1 || depth == 2) &&
                   word_at(s, n, i, "switch")) {
            sw = i;
            sw_depth = depth;
            sw_top_block = top_block;
            i += 5u;
        }
    }
    if (sw == SIZE_MAX) return 0;
    /* Reject a switch that is the unbraced body of a controlling statement. */
    if (sw_depth == 1) {
        if (controlled_statement_before(s, sw)) return 0;
    } else if (sw_depth == 2) {
        if (sw_top_block == SIZE_MAX ||
            controlled_statement_before(s, sw_top_block))
            return 0;
    } else {
        return 0;
    }
    /* A goto can jump past the final switch or into a clause. */
    if (body_has_word(s, n, "goto")) return 0;
    p = skip_space(s, n, sw + 6u);
    if (p >= n || s[p] != '(') return 0;
    depth = 0;
    for (; p < n; p++) {
        if (s[p] == '(') {
            depth++;
        } else if (s[p] == ')') {
            if (!depth) return 0;
            depth--;
            if (!depth) {
                close_paren = p;
                break;
            }
        }
    }
    if (close_paren == SIZE_MAX) return 0;
    p = skip_space(s, n, close_paren + 1u);
    if (p >= n || s[p] != '{') return 0;
    sw_open = p;
    sw_close = matching_brace(s, n, sw_open);
    if (sw_close == SIZE_MAX) return 0;
    /* The generated jump-table lowering wraps the switch in a block:
     *   { uint32_t _jt = ...; switch (_jt) { ... } }
     * Accept either a top-level switch or a switch that is the final
     * statement of a top-level block, but nothing else after it. */
    p = skip_space(s, n, sw_close + 1u);
    if (p >= n || s[p] != '}') return 0;
    if (sw_depth == 1) {
        p = skip_space(s, n, p + 1u);
        if (p != n) return 0;
    } else {
        if (sw_depth != 2 || sw_top_block == SIZE_MAX) return 0;
        /* p is now the close of the wrapping top-level block. */
        block_close = p;
        if (matching_brace(s, n, sw_top_block) != block_close) return 0;
        p = skip_space(s, n, p + 1u);
        if (p >= n || s[p] != '}') return 0;
        p = skip_space(s, n, p + 1u);
        if (p != n) return 0;
    }
    for (p = sw_open + 1u; p < sw_close; p++) {
        if (word_at(s, sw_close, p, "break") ||
            word_at(s, sw_close, p, "continue"))
            return 0;
    }
    region_start = sw_open + 1u;
    for (p = sw_open + 1u; p < sw_close; p++) {
        size_t q;
        int paren = 0;
        if (s[p] == '{') {
            d++;
            continue;
        }
        if (s[p] == '}') {
            if (d) d--;
            continue;
        }
        if (d != 0) continue;
        if (!(word_at(s, sw_close, p, "case") ||
              word_at(s, sw_close, p, "default")))
            continue;
        q = p + (s[p] == 'c' ? 4u : 7u);
        for (; q < sw_close; q++) {
            if (s[q] == '(') {
                paren++;
            } else if (s[q] == ')') {
                if (paren) paren--;
            } else if (s[q] == ':' && paren == 0) {
                break;
            } else if (s[q] == ';' || s[q] == '{' || s[q] == '}') {
                return 0;
            }
        }
        if (q >= sw_close) return 0;
        if (saw_label) {
            if (!region_ends_in_tail_return(s, n, region_start, p))
                return 0;
        }
        saw_label = 1;
        if (s[p] == 'd') defaults++;
        region_start = q + 1u;
        p = q;
    }
    if (!saw_label || !defaults) return 0;
    if (skip_space(s, n, region_start) >= trim_space(s, region_start, sw_close))
        return 0;
    return region_ends_in_tail_return(s, n, region_start, sw_close);
}

/* Transition-owned proof: every terminating path publishes pending.  The
 * generated corpus uses `tail; return;` for each tail and has no normal return
 * in an always-tail body.  A top-level final tail rules out a conditional tail
 * with a fall-through path; equal return/tail counts rule out an additional
 * normal return.  A final exhaustive switch whose clauses are straight-line
 * tail/return bodies is the second sufficient shape (jump-table lowering).
 * This is deliberately conservative: a branchy switch clause, an unproven
 * fall-through, or an ambiguous tail count stays checked. */
static int body_always_publishes_pending(const char *s)
{
    size_t n = strlen(s);
    size_t tails = 0, dispatches = 0, returns = 0;
    const char *p;
    if (!body_pending_safe(s)) return 0;
    if (body_is_tail_free(s)) return 0;
    for (p = s; (p = strstr(p, TAIL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        if (!publishing_tail_at(s, n, pos)) continue;
        if (!tail_followed_by_return(s, n, pos)) return 0;
        tails++;
    }
    for (p = s; (p = strstr(p, "dispatch_jmp")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        if (!word_at(s, n, pos, "dispatch_jmp")) continue;
        if (!tail_followed_by_return(s, n, pos)) return 0;
        dispatches++;
    }
    returns = word_count(s, "return");
    if (tails + dispatches == 0) return 0;
    if (returns != tails + dispatches) return 0;
    if (body_ends_in_top_level_tail(s)) return 1;
    return body_ends_in_exhaustive_switch(s);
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

static int clean_call_target_len(const char *masked, size_t n, size_t pos,
                                 size_t macro_len, uint32_t *out)
{
    return call_target_from(masked, n, pos, macro_len, 0, out);
}

static int clean_call_target(const char *masked, size_t n, size_t pos,
                             uint32_t *out)
{
    return clean_call_target_len(masked, n, pos, CALL_CLEAN_LEN, out);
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

/* Pick the globally hottest clean targets.  The cap is deliberately small:
 * this is a pilot, not an unconditional rewrite of every clean site. */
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

static void append_clean_helper_def(Buf *out, uint32_t va, size_t sites,
                                    int always)
{
    char text[320];
    const char *macro = always ? "WC3_DIRECT_CALL_CLEAN_ALWAYS"
                               : "WC3_DIRECT_CALL_CLEAN";
    int len = snprintf(text, sizeof text,
                       "/* D4f clean helper: %zu call site%s in this TU. */\n"
                       "static __attribute__((noinline)) void "
                       "wc3_clean_L_%08X(CPU *c)\n"
                       "{\n"
                       "    %s(L_%08X, c);\n"
                       "}\n\n",
                       sites, sites == 1u ? "" : "s", (unsigned)va,
                       macro, (unsigned)va);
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
static void append_global_helper_def(Buf *out, uint32_t va, int always)
{
    char text[320];
    const char *macro = always ? "WC3_DIRECT_CALL_CLEAN_ALWAYS"
                               : "WC3_DIRECT_CALL_CLEAN";
    int len = snprintf(text, sizeof text,
                       "__attribute__((noinline, visibility(\"hidden\")))\n"
                       "void wc3_clean_L_%08X(CPU *c)\n"
                       "{\n"
                       "    %s(L_%08X, c);\n"
                       "}\n\n",
                       (unsigned)va, macro, (unsigned)va);
    if (len < 0 || (size_t)len >= sizeof text)
        die("global clean helper definition overflow");
    buf_add(out, text, (size_t)len);
}

static void render_global_clean_helpers(Buf *b, const VaVec *helpers,
                                        const VaVec *always, int generic,
                                        int generic_always)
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
    if (generic_always) {
        buf_str(b,
                "__attribute__((noinline, visibility(\"hidden\")))\n"
                "void wc3_clean_call_always(wc3_lifted_fn fn, CPU *c)\n"
                "{\n"
                "    WC3_DIRECT_CALL_CLEAN_ALWAYS(fn, c);\n"
                "}\n\n");
    }
    for (i = 0; i < helpers->n; i++)
        append_global_helper_def(b, helpers->p[i],
                                 va_contains(always, helpers->p[i]));
}

static void write_global_clean_helpers(const char *path, const VaVec *helpers,
                                       const VaVec *always, int generic,
                                       int generic_always)
{
    Buf b = {0};
    render_global_clean_helpers(&b, helpers, always, generic, generic_always);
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
                         VaVec *unsafe, VaVec *always, GuardVec *guards,
                         size_t *funcs)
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
            if (body_always_publishes_pending(masked + open))
                vec_push(always, va);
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
            if (!strncmp(hit, CALL_CLEAN_ALWAYS, CALL_CLEAN_ALWAYS_LEN) ||
                !strncmp(hit, CALL_CLEAN, CALL_CLEAN_LEN)) {
                size_t clean_len =
                    !strncmp(hit, CALL_CLEAN_ALWAYS, CALL_CLEAN_ALWAYS_LEN)
                        ? CALL_CLEAN_ALWAYS_LEN
                        : CALL_CLEAN_LEN;
                if (clean_call_target_len(masked, close + 1u, pos, clean_len,
                                          &va) &&
                    va_contains(known, va) &&
                    !(guards && guard_find(guards, va) != NULL)) {
                    idx = va_index(index, va);
                    if (idx != SIZE_MAX) counts[idx]++;
                }
                p = pos + clean_len;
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
        p = open;
        while (p < close + 1u) {
            const char *hit = strstr(masked + p, CLEAN_GENERIC_ALWAYS_CALL);
            size_t pos;
            uint32_t va;
            size_t idx;
            if (!hit) break;
            pos = (size_t)(hit - masked);
            if (pos + CLEAN_GENERIC_ALWAYS_LEN > close + 1u) break;
            if (call_target_from(masked, close + 1u, pos,
                                 CLEAN_GENERIC_ALWAYS_LEN, 0, &va) &&
                va_contains(known, va)) {
                idx = va_index(index, va);
                if (idx != SIZE_MAX) counts[idx]++;
                g_clean_generic_always_seen++;
            }
            p = pos + CLEAN_GENERIC_ALWAYS_LEN;
        }
        masked[close + 1u] = saved;
        scan = close + 1u;
    }
    free(masked);
    free(text);
}

static void rewrite_calls(const char *text, const char *masked,
                          size_t begin, size_t end, int pending_safe,
                          int single_tail, int all_tails_bare,
                          int all_tails_depth_safe,
                          const VaVec *leafs, const VaVec *bare_leafs,
                          const VaVec *ret_leafs, const VaVec *depths,
                          const VaVec *depth_safe,
                          const VaVec *known, const VaVec *always,
                          const GuardVec *guards,
                          const VaVec *clean_helpers, Buf *out,
                          size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                          size_t *depth_rw, size_t *clean_rw,
                          size_t *tails, size_t *tail_leaf_rw,
                          size_t *tail_bare_rw, size_t *tail_depth_candidates,
                          size_t *tail_depth_safe_candidates,
                          size_t *tail_depth_rw, size_t *gs_rw,
                          size_t *clean_helper_rw, size_t *clean_generic_rw,
                          size_t *clean_generic_always_rw)
{
    size_t scan = begin;
    size_t last = begin;
    while (scan + DIRECT_PREFIX_LEN <= end) {
        const char *hit = strstr(masked + scan, DIRECT_PREFIX);
        size_t pos;
        uint32_t va;
        const char *repl = NULL;
        const Guard *guard = NULL;
        size_t call_end;
        char guard_call[96];
        char helper_call[96];
        if (!hit) break;
        pos = (size_t)(hit - masked);
        if (pos + DIRECT_PREFIX_LEN > end) break;

        if (!strncmp(hit, TAIL_MACRO, TAIL_MACRO_LEN)) {
            if (pos + TAIL_MACRO_LEN > end) break;
            if (hit[TAIL_MACRO_LEN] == '_') {
                /* Already _LEAF: make a rerun idempotent. */
                scan = pos + TAIL_MACRO_LEN;
                continue;
            }
            if (tail_target(masked, end, pos, &va)) {
                (*tails)++;
                if (pending_safe && single_tail && va_contains(ret_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, TAIL_LEAF);
                    last = pos + TAIL_MACRO_LEN;
                    scan = last;
                    (*tail_leaf_rw)++;
                    continue;
                }
                if (pending_safe && all_tails_bare &&
                    va_contains(bare_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, TAIL_BARE);
                    last = pos + TAIL_MACRO_LEN;
                    scan = last;
                    (*tail_bare_rw)++;
                    continue;
                }
                /* D4e-mixed: all exact tails in this body target tail-free,
                 * depth-safe functions.  A bare member still uses TAIL_BARE;
                 * a non-bare member is emitted as TAIL_DEPTH only when the
                 * pilot is enabled. */
                if (pending_safe && !single_tail && all_tails_depth_safe &&
                    tail_followed_by_return(masked, end, pos)) {
                    if (va_contains(bare_leafs, va)) {
                        buf_add(out, text + last, pos - last);
                        buf_str(out, TAIL_BARE);
                        last = pos + TAIL_MACRO_LEN;
                        scan = last;
                        (*tail_bare_rw)++;
                        continue;
                    }
                    if (va_contains(depth_safe, va)) {
                        (*tail_depth_candidates)++;
                        (*tail_depth_safe_candidates)++;
                        if (g_tail_depth) {
                            buf_add(out, text + last, pos - last);
                            buf_str(out, TAIL_DEPTH);
                            last = pos + TAIL_MACRO_LEN;
                            scan = last;
                            (*tail_depth_rw)++;
                            continue;
                        }
                    }
                }
                /* Report-only pilot for C.2: a tail-free non-leaf target is
                 * the next candidate for a direct sibling call.  The subset
                 * whose transitive closure is depth-safe is counted
                 * separately; emission waits for the A/B gate. */
                if (pending_safe && single_tail && va_contains(depths, va) &&
                    !va_contains(bare_leafs, va) &&
                    tail_followed_by_return(masked, end, pos)) {
                    (*tail_depth_candidates)++;
                    if (va_contains(depth_safe, va)) {
                        (*tail_depth_safe_candidates)++;
                        if (g_tail_depth) {
                            buf_add(out, text + last, pos - last);
                            buf_str(out, TAIL_DEPTH);
                            last = pos + TAIL_MACRO_LEN;
                            scan = last;
                            (*tail_depth_rw)++;
                            continue;
                        }
                    }
                }
            }
            scan = pos + TAIL_MACRO_LEN;
            continue;
        }

        /* The leaf_call pass has already produced the clean form on a normal
         * rerun.  Rewrite a guard call from either the raw or the clean form;
         * keep the exact body/push32 proof for both.  CALL_CLEAN_ALWAYS is the
         * same site with the pending-valid check removed, so it must be
         * recognized before its CALL_CLEAN prefix. */
        {
            size_t clean_len = 0;
            int already_always = 0;
            if (!strncmp(hit, CALL_CLEAN_ALWAYS, CALL_CLEAN_ALWAYS_LEN)) {
                clean_len = CALL_CLEAN_ALWAYS_LEN;
                already_always = 1;
            } else if (!strncmp(hit, CALL_CLEAN, CALL_CLEAN_LEN)) {
                clean_len = CALL_CLEAN_LEN;
            }
            if (clean_len != 0) {
                int is_always = 0;
                if (pending_safe &&
                    clean_call_target_len(masked, end, pos, clean_len, &va)) {
                    is_always = va_contains(always, va);
                    if ((guard = guard_find(guards, va)) != NULL &&
                        call_has_push32(masked, pos) &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        clean_len)) !=
                            SIZE_MAX) {
                        snprintf(guard_call, sizeof guard_call,
                                 "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
                                 (unsigned)guard->cookie,
                                 (unsigned)guard->fail);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, guard_call);
                        last = call_end;
                        scan = call_end;
                        (*gs_rw)++;
                        continue;
                    }
                    if (guard != NULL) {
                        /* A guard call with a form this pass cannot prove is
                         * left alone; downgrading it would drop the /GS
                         * cookie check. */
                        scan = pos + clean_len;
                        continue;
                    }
                    if (va_contains(clean_helpers, va) &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        clean_len)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "WC3_CLEAN_CALL_HELPER(L_%08X, c)",
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        (*clean_helper_rw)++;
                        continue;
                    }
                    if (g_clean_helper_generic && guard == NULL &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        clean_len)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "%s(L_%08X, c)",
                                 is_always ? CLEAN_GENERIC_ALWAYS_CALL
                                           : CLEAN_GENERIC_CALL,
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        if (is_always) (*clean_generic_always_rw)++;
                        else (*clean_generic_rw)++;
                        continue;
                    }
                    if (is_always != already_always) {
                        buf_add(out, text + last, pos - last);
                        buf_str(out, is_always ? CALL_CLEAN_ALWAYS
                                               : CALL_CLEAN);
                        last = pos + clean_len;
                        scan = last;
                        (*clean_rw)++;
                        continue;
                    }
                }
                scan = pos + clean_len;
                continue;
            }
        }

        /* A rerun sees the old depth-only leaf form.  Upgrade it when the
         * target is now proven bare; the two macros have identical arguments. */
        if (!strncmp(hit, CALL_LEAF, CALL_LEAF_LEN)) {
            if (call_target_from(masked, end, pos, CALL_LEAF_LEN, 0, &va) &&
                va_contains(bare_leafs, va)) {
                buf_add(out, text + last, pos - last);
                buf_str(out, CALL_BARE);
                last = pos + CALL_LEAF_LEN;
                scan = last;
                (*bare_rw)++;
                continue;
            }
            scan = pos + CALL_LEAF_LEN;
            continue;
        }

        if (!strncmp(hit, CALL_MACRO, CALL_MACRO_LEN)) {
            if (pos + CALL_MACRO_LEN > end) break;
            if (hit[CALL_MACRO_LEN] == '_') {
                scan = pos + CALL_MACRO_LEN;
                continue;
            }
            if (call_target(masked, end, pos, &va)) {
                (*calls)++;
                if (pending_safe && (guard = guard_find(guards, va)) != NULL &&
                    call_has_push32(masked, pos) &&
                    (call_end = call_invocation_end(masked, end, pos,
                                                    CALL_MACRO_LEN)) !=
                        SIZE_MAX) {
                    snprintf(guard_call, sizeof guard_call,
                             "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
                             (unsigned)guard->cookie, (unsigned)guard->fail);
                    buf_add(out, text + last, pos - last);
                    buf_str(out, guard_call);
                    last = call_end;
                    scan = call_end;
                    (*gs_rw)++;
                    continue;
                }
                if (guard != NULL) {
                    scan = pos + CALL_MACRO_LEN;
                    continue;
                }
                if (va_contains(bare_leafs, va)) {
                    repl = CALL_BARE;
                    (*bare_rw)++;
                } else if (va_contains(leafs, va)) {
                    repl = CALL_LEAF;
                    (*leaf_rw)++;
                } else if (va_contains(depths, va)) {
                    repl = CALL_DEPTH;
                    (*depth_rw)++;
                } else if (pending_safe && va_contains(known, va)) {
                    int is_always = va_contains(always, va);
                    if (va_contains(clean_helpers, va) &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        CALL_MACRO_LEN)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "WC3_CLEAN_CALL_HELPER(L_%08X, c)",
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        (*clean_helper_rw)++;
                        continue;
                    }
                    if (g_clean_helper_generic && guard == NULL &&
                        (call_end = call_invocation_end(masked, end, pos,
                                                        CALL_MACRO_LEN)) !=
                            SIZE_MAX) {
                        snprintf(helper_call, sizeof helper_call,
                                 "%s(L_%08X, c)",
                                 is_always ? CLEAN_GENERIC_ALWAYS_CALL
                                           : CLEAN_GENERIC_CALL,
                                 (unsigned)va);
                        buf_add(out, text + last, pos - last);
                        buf_str(out, helper_call);
                        last = call_end;
                        scan = call_end;
                        if (is_always) (*clean_generic_always_rw)++;
                        else (*clean_generic_rw)++;
                        continue;
                    }
                    repl = is_always ? CALL_CLEAN_ALWAYS : CALL_CLEAN;
                    (*clean_rw)++;
                }
                if (repl) {
                    buf_add(out, text + last, pos - last);
                    buf_str(out, repl);
                    last = pos + CALL_MACRO_LEN;
                    scan = last;
                    continue;
                }
            }
            scan = pos + CALL_MACRO_LEN;
            continue;
        }

        /* A future WC3_DIRECT_* macro: leave it alone. */
        scan = pos + DIRECT_PREFIX_LEN;
    }
    buf_add(out, text + last, end - last);
}

static void buf_insert_after_line(Buf *out, const char *needle, const char *text,
                                  size_t text_len)
{
    const char *hit;
    size_t at;
    if (!out->p || !text_len) return;
    hit = strstr(out->p, needle);
    if (!hit) return;
    at = (size_t)(hit - out->p) + strlen(needle);
    while (at < out->n && out->p[at] != '\n') at++;
    if (at < out->n) at++;
    buf_reserve(out, text_len);
    memmove(out->p + at + text_len, out->p + at, out->n - at + 1u);
    memcpy(out->p + at, text, text_len);
    out->n += text_len;
}

/* Add the guard declaration only to a translation unit that actually received
 * a guard rewrite.  The helper itself is one external function in wc3_guest,
 * but an unused include would still add a needless source dependency. */
static void buf_insert_gs_include(Buf *out, const char *header)
{
    const char *direct;
    char line[96];
    int written;
    if (!out->p) return;
    if (strstr(out->p, "#include \"gs_cookie_call.h\"") ||
        strstr(out->p, "#include \"gs_cookie_call_static.h\""))
        return;
    direct = strstr(out->p, "#include \"direct_call.h\"");
    if (!direct) return;
    written = snprintf(line, sizeof line, "#include \"%s\"\n", header);
    if (written <= 0 || (size_t)written >= sizeof line) return;
    buf_insert_after_line(out, "#include \"direct_call.h\"", line,
                          (size_t)written);
}

/* The helper passes the fail function directly, so a caller TU needs the fail
 * symbol declared.  Insert only the guards this TU actually calls; the other
 * two guard definitions may live in a different module.  Duplicate compatible
 * declarations are legal; this also keeps a rerun idempotent. */
static void buf_insert_guard_decls(Buf *out, const GuardVec *guards,
                                   const char *header)
{
    char decls[768];
    char needle[96];
    size_t len = 0;
    size_t i;
    if (!out->p || !guards->n) return;
    if (snprintf(needle, sizeof needle, "#include \"%s\"", header) <= 0) return;
    for (i = 0; i < guards->n; i++) {
        char call[96];
        char line[64];
        int call_written;
        int written;
        call_written = snprintf(
            call, sizeof call, "WC3_CALL_GS_COOKIE(c, 0x%08Xu, L_%08X)",
            (unsigned)guards->p[i].cookie, (unsigned)guards->p[i].fail);
        if (call_written <= 0 || (size_t)call_written >= sizeof call) return;
        if (!strstr(out->p, call)) continue;
        written = snprintf(line, sizeof line, "void L_%08X(CPU *c);\n",
                           (unsigned)guards->p[i].fail);
        if (written <= 0 || (size_t)written >= sizeof line) return;
        if (strstr(out->p, line)) continue;
        if (len + (size_t)written >= sizeof decls) return;
        memcpy(decls + len, line, (size_t)written);
        len += (size_t)written;
    }
    buf_insert_after_line(out, needle, decls, len);
}

static void rewrite_file(const char *path, const char *out_dir,
                         const VaVec *leafs, const VaVec *bare_leafs,
                         const VaVec *ret_leafs, const VaVec *depths,
                         const VaVec *depth_safe,
                         const VaVec *known, const VaVec *unsafe,
                         const VaVec *always,
                         const GuardVec *guards,
                         const VaVec *clean_helpers_global,
                         size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                         size_t *depth_rw, size_t *clean_rw,
                         size_t *tails, size_t *tail_leaf_rw,
                         size_t *tail_bare_rw, size_t *tail_depth_candidates,
                         size_t *tail_depth_safe_candidates,
                         size_t *tail_depth_rw, size_t *gs_rw,
                         size_t *clean_helper_funcs,
                         size_t *clean_helper_rw,
                         size_t *clean_generic_rw,
                         size_t *clean_generic_always_rw)
{
    size_t n;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    Buf out = {0};
    Buf clean_helper_defs = {0};
    VaVec clean_helpers = {0};
    size_t *clean_helper_counts = NULL;
    size_t scan = 0;
    size_t last;
    size_t file_gs = 0;
    const char *gs_header;
    const char *base = path_base(path);
    char *out_path;
    size_t out_len = strlen(out_dir);
    size_t base_len = strlen(base);
    if (out_len == 0) die("empty --out-dir");
    out_path = (char *)xmalloc(out_len + base_len + 2u);
    memcpy(out_path, out_dir, out_len);
    if (out_path[out_len - 1u] != '/' && out_path[out_len - 1u] != '\\')
        out_path[out_len++] = '/';
    memcpy(out_path + out_len, base, base_len + 1u);

    mask_code(text, n, masked);
    if (g_clean_helper && clean_helpers_global && clean_helpers_global->n) {
        size_t i;
        if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL) {
            /* The driver selected one helper per target for the whole corpus;
             * do not re-decide per TU.  The definition lives in the generated
             * helper file, not here. */
            for (i = 0; i < clean_helpers_global->n; i++)
                vec_push(&clean_helpers, clean_helpers_global->p[i]);
            sort_vas(&clean_helpers);
        } else {
            clean_helper_counts = (size_t *)calloc(clean_helpers_global->n,
                                                   sizeof *clean_helper_counts);
            if (!clean_helper_counts) die("out of memory");
            collect_clean_counts_file(path, leafs, bare_leafs, depths, known,
                                      unsafe, guards, clean_helpers_global,
                                      clean_helper_counts);
            for (i = 0; i < clean_helpers_global->n; i++) {
                uint32_t target = clean_helpers_global->p[i];
                if (clean_helper_counts[i] < g_clean_helper_file_min) continue;
                vec_push(&clean_helpers, target);
                if (!clean_helper_defined(text, target)) {
                    append_clean_helper_def(&clean_helper_defs, target,
                                            clean_helper_counts[i],
                                            va_contains(always, target));
                    (*clean_helper_funcs)++;
                }
            }
            sort_vas(&clean_helpers);
        }
    }
    last = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        int allow_clean = 0;
        int single_tail = 0;
        int all_tails_bare = 0;
        int all_tails_depth_safe = 0;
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
        if (func_va(masked, n, hdr, &va) && !va_contains(unsafe, va))
            allow_clean = 1;
        saved = masked[close + 1u];
        masked[close + 1u] = 0;
        single_tail = body_tail_count(masked + open) == 1u;
        all_tails_bare = body_all_tails_bare(masked + open, bare_leafs);
        all_tails_depth_safe = body_all_tails_depth_safe(
            masked + open, depths, depth_safe);
        masked[close + 1u] = saved;
        buf_add(&out, text + last, open - last);
        rewrite_calls(text, masked, open, close + 1u, allow_clean,
                      single_tail, all_tails_bare, all_tails_depth_safe,
                      leafs, bare_leafs,
                      ret_leafs, depths, depth_safe, known, always,
                      guards, &clean_helpers, &out, calls, leaf_rw, bare_rw,
                      depth_rw, clean_rw, tails, tail_leaf_rw, tail_bare_rw,
                      tail_depth_candidates, tail_depth_safe_candidates,
                      tail_depth_rw, &file_gs, clean_helper_rw,
                      clean_generic_rw, clean_generic_always_rw);
        last = close + 1u;
        scan = close + 1u;
    }
    buf_add(&out, text + last, n - last);
    if (g_clean_helper_scope == CLEAN_HELPER_SCOPE_GLOBAL)
        buf_insert_clean_helper_decls(&out, &clean_helpers);
    if (clean_helper_defs.n) {
        size_t first = find_func(masked, n, 0);
        if (first != SIZE_MAX)
            buf_insert_at(&out, first, clean_helper_defs.p,
                          clean_helper_defs.n);
    }
    *gs_rw += file_gs;
    if (file_gs) {
        /* Same rule as the batch path: pay for a static helper only when this
         * file actually received enough rewritten sites. */
        gs_header = gs_include_name(file_gs);
        buf_insert_gs_include(&out, gs_header);
        buf_insert_guard_decls(&out, guards, gs_header);
    }
    write_file(out_path, out.p ? out.p : "", out.n);
    free(out.p);
    free(out_path);
    free(masked);
    free(text);
    free(clean_helper_defs.p);
    free(clean_helpers.p);
    free(clean_helper_counts);
}

static void read_paths(const char *list, PathVec *paths)
{
    FILE *f = fopen(list, "rb");
    char line[8192];
    if (!f) die("cannot open input list %s", list);
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        size_t n;
        while (*p == ' ' || *p == '\t') p++;
        n = strlen(p);
        while (n && (p[n - 1u] == '\n' || p[n - 1u] == '\r' ||
                     p[n - 1u] == ' ' || p[n - 1u] == '\t')) p[--n] = 0;
        if (!n || p[0] == '#') continue;
        path_push(paths, xstrdup(p));
    }
    fclose(f);
    if (!paths->n) die("input list is empty: %s", list);
}

#ifndef LEAF_THREADS
#define LEAF_THREADS 8
#endif

static unsigned leaf_worker_count(size_t n)
{
    unsigned jobs = LEAF_THREADS;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (jobs > si.dwNumberOfProcessors * 2u)
        jobs = si.dwNumberOfProcessors * 2u;
#endif
    if (jobs < 1u) jobs = 1u;
    if (jobs > 8u) jobs = 8u;
    if ((size_t)jobs > n) jobs = (unsigned)n;
    return jobs;
}

typedef struct {
    size_t next;
    const PathVec *paths;
    VaVec *leafs;
    VaVec *bare_leafs;
    VaVec *ret_leafs;
    VaVec *depths;
    VaVec *known;
    VaVec *unsafe;
    VaVec *always;
    GuardVec *guards;
    size_t *funcs;
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#endif
} CollectCtx;

typedef struct {
    CollectCtx *ctx;
    size_t id;
} CollectWorker;

static void collect_worker_body(CollectCtx *c, size_t id)
{
    for (;;) {
        size_t i;
#if defined(_WIN32)
        EnterCriticalSection(&c->lock);
#endif
        i = c->next;
        if (i < c->paths->n) c->next = i + 1u;
#if defined(_WIN32)
        LeaveCriticalSection(&c->lock);
#endif
        if (i >= c->paths->n) break;
        collect_sets(c->paths->p[i], &c->leafs[id], &c->bare_leafs[id],
                     &c->ret_leafs[id], &c->depths[id], &c->known[id],
                     &c->unsafe[id], &c->always[id], &c->guards[id],
                     &c->funcs[id]);
    }
}

#if defined(_WIN32)
static DWORD WINAPI collect_worker(LPVOID arg)
{
    CollectWorker *w = (CollectWorker *)arg;
    collect_worker_body(w->ctx, w->id);
    return 0;
}
#endif

static void collect_parallel(const PathVec *paths, unsigned jobs,
                             VaVec *leafs, VaVec *bare_leafs, VaVec *ret_leafs,
                             VaVec *depths, VaVec *known, VaVec *unsafe,
                             VaVec *always, GuardVec *guards, size_t *funcs)
{
    CollectCtx c;
    VaVec *local_leafs;
    VaVec *local_bare_leafs;
    VaVec *local_ret_leafs;
    VaVec *local_depths;
    VaVec *local_known;
    VaVec *local_unsafe;
    VaVec *local_always;
    GuardVec *local_guards;
    size_t *local_funcs;
    size_t i, w;
#if defined(_WIN32)
    HANDLE threads[8];
    CollectWorker workers[8];
    unsigned created = 0;
#endif

    memset(&c, 0, sizeof c);
    c.paths = paths;
    local_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_leafs));
    local_bare_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_bare_leafs));
    local_ret_leafs = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_ret_leafs));
    local_depths = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_depths));
    local_known = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_known));
    local_unsafe = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_unsafe));
    local_always = (VaVec *)xmalloc((size_t)jobs * sizeof(*local_always));
    local_guards = (GuardVec *)xmalloc((size_t)jobs * sizeof(*local_guards));
    local_funcs = (size_t *)xmalloc((size_t)jobs * sizeof(*local_funcs));
    memset(local_leafs, 0, (size_t)jobs * sizeof(*local_leafs));
    memset(local_bare_leafs, 0, (size_t)jobs * sizeof(*local_bare_leafs));
    memset(local_ret_leafs, 0, (size_t)jobs * sizeof(*local_ret_leafs));
    memset(local_depths, 0, (size_t)jobs * sizeof(*local_depths));
    memset(local_known, 0, (size_t)jobs * sizeof(*local_known));
    memset(local_unsafe, 0, (size_t)jobs * sizeof(*local_unsafe));
    memset(local_always, 0, (size_t)jobs * sizeof(*local_always));
    memset(local_guards, 0, (size_t)jobs * sizeof(*local_guards));
    memset(local_funcs, 0, (size_t)jobs * sizeof(*local_funcs));
    c.leafs = local_leafs;
    c.bare_leafs = local_bare_leafs;
    c.ret_leafs = local_ret_leafs;
    c.depths = local_depths;
    c.known = local_known;
    c.unsafe = local_unsafe;
    c.always = local_always;
    c.guards = local_guards;
    c.funcs = local_funcs;
#if defined(_WIN32)
    InitializeCriticalSection(&c.lock);
    for (i = 0; i < jobs; i++) {
        workers[i].ctx = &c;
        workers[i].id = i;
        threads[created] = CreateThread(NULL, 0, collect_worker,
                                        &workers[i], 0, NULL);
        if (threads[created]) created++;
        else break;
    }
    if (created < jobs)
        collect_worker_body(&c, created);
    if (created)
        WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0; i < created; i++) CloseHandle(threads[i]);
    DeleteCriticalSection(&c.lock);
#else
    collect_worker_body(&c, 0);
#endif

    for (w = 0; w < jobs; w++) {
        for (i = 0; i < local_leafs[w].n; i++)
            vec_push(leafs, local_leafs[w].p[i]);
        for (i = 0; i < local_bare_leafs[w].n; i++)
            vec_push(bare_leafs, local_bare_leafs[w].p[i]);
        for (i = 0; i < local_ret_leafs[w].n; i++)
            vec_push(ret_leafs, local_ret_leafs[w].p[i]);
        for (i = 0; i < local_depths[w].n; i++)
            vec_push(depths, local_depths[w].p[i]);
        for (i = 0; i < local_known[w].n; i++)
            vec_push(known, local_known[w].p[i]);
        for (i = 0; i < local_unsafe[w].n; i++)
            vec_push(unsafe, local_unsafe[w].p[i]);
        for (i = 0; i < local_always[w].n; i++)
            vec_push(always, local_always[w].p[i]);
        for (i = 0; i < local_guards[w].n; i++)
            guard_push(guards, local_guards[w].p[i].target,
                       local_guards[w].p[i].cookie,
                       local_guards[w].p[i].fail);
        *funcs += local_funcs[w];
        free(local_leafs[w].p);
        free(local_bare_leafs[w].p);
        free(local_ret_leafs[w].p);
        free(local_depths[w].p);
        free(local_known[w].p);
        free(local_unsafe[w].p);
        free(local_always[w].p);
        free(local_guards[w].p);
    }
    free(local_leafs);
    free(local_bare_leafs);
    free(local_ret_leafs);
    free(local_depths);
    free(local_known);
    free(local_unsafe);
    free(local_always);
    free(local_guards);
    free(local_funcs);
}

static int depth_hex8(const char *s, size_t n, size_t p, uint32_t *out)
{
    uint32_t v = 0;
    size_t i;
    if (p + 8u > n) return 0;
    for (i = 0; i < 8u; i++) {
        int c = (unsigned char)s[p + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return 1;
}

/* Parse the first argument of WC3_DIRECT_CALL[_*] / WC3_DIRECT_TAIL[_*].
 * The suffix, if any, is skipped; the target must be the generated L_<VA>. */
static int depth_macro_target(const char *s, size_t n, size_t pos,
                              size_t prefix_len, uint32_t *out)
{
    size_t p = pos + prefix_len;
    if (pos > 0 && word_char((unsigned char)s[pos - 1u])) return 0;
    while (p < n && s[p] != '(') {
        unsigned char c = (unsigned char)s[p];
        if (!(isalnum(c) || c == '_')) return 0;
        p++;
    }
    if (p >= n || s[p] != '(') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p + 2u > n || s[p] != 'L' || s[p + 1u] != '_') return 0;
    p += 2u;
    return depth_hex8(s, n, p, out);
}

/* Parse dispatch(c, 0xVA) and dispatch_jmp(c, 0xVA).  Any other shape is an
 * unknown target and makes the function depth-unsafe. */
static int depth_dispatch_target(const char *s, size_t n, size_t pos,
                                 size_t prefix_len, uint32_t *out)
{
    size_t p = pos + prefix_len;
    if (pos > 0 && word_char((unsigned char)s[pos - 1u])) return 0;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != '(') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != 'c') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p >= n || s[p] != ',') return 0;
    p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    if (p + 2u > n || s[p] != '0' || s[p + 1u] != 'x') return 0;
    p += 2u;
    if (!depth_hex8(s, n, p, out)) return 0;
    p += 8u;
    if (p < n && s[p] == 'u') p++;
    while (p < n && isspace((unsigned char)s[p])) p++;
    return p < n && s[p] == ')';
}

static int body_depth_unsafe(const char *s)
{
    if (strstr(s, "disp_")) return 1;
    if (strstr(s, "wc3_")) return 1;
    if (strstr(s, "hle_")) return 1;
    if (strstr(s, "w3l_")) return 1;
    if (strstr(s, "guest_")) return 1;
    if (strstr(s, "RECOMP_TODO")) return 1;
    if (strstr(s, "WC3_DEBUG")) return 1;
    if (strstr(s, "WC3_GUEST_")) return 1;
    if (strstr(s, "WC3_CLEAN_DRAIN")) return 1;
    if (strstr(s, "WC3_CALL_")) return 1;
    if (strstr(s, "WC3_CALLSITE_OUTLINE")) return 1;
    if (strstr(s, "WC3_CLEAN_CALL_HELPER")) return 1;
    if (strstr(s, CLEAN_GENERIC_CALL)) return 1;
    return 0;
}

static DepthNode *depth_node_add(DepthGraph *g, uint32_t va)
{
    DepthNode *n;
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2u : 256u;
        g->v = (DepthNode *)xrealloc(g->v, g->cap * sizeof(*g->v));
    }
    n = &g->v[g->n++];
    memset(n, 0, sizeof(*n));
    n->va = va;
    return n;
}

static void depth_edge_add(DepthNode *n, uint32_t target)
{
    if (n->n == n->cap) {
        n->cap = n->cap ? n->cap * 2u : 4u;
        n->edges = (uint32_t *)xrealloc(n->edges, n->cap * sizeof(*n->edges));
    }
    n->edges[n->n++] = target;
}

static void depth_scan_body(const char *s, size_t n, DepthNode *node)
{
    const char *p;
    if (body_depth_unsafe(s)) node->unsafe = 1;
    for (p = s; (p = strstr(p, CALL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_macro_target(s, n, pos, CALL_MACRO_LEN, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, TAIL_MACRO)) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_macro_target(s, n, pos, TAIL_MACRO_LEN, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, "dispatch_jmp")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (!depth_dispatch_target(s, n, pos, 12u, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
    for (p = s; (p = strstr(p, "dispatch")) != NULL; p++) {
        size_t pos = (size_t)(p - s);
        uint32_t va;
        if (pos + 12u <= n && memcmp(s + pos, "dispatch_jmp", 12u) == 0) {
            p += 11;
            continue;
        }
        if (!depth_dispatch_target(s, n, pos, 8u, &va)) {
            node->unsafe = 1;
            continue;
        }
        depth_edge_add(node, va);
    }
}

static void depth_graph_add_file(DepthGraph *g, const char *path)
{
    size_t n, scan = 0;
    char *text = read_file(path, &n);
    char *masked = (char *)xmalloc(n + 1u);
    mask_code(text, n, masked);
    masked[n] = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        char saved = 0;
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
        if (func_va(masked, n, hdr, &va)) {
            DepthNode *node = depth_node_add(g, va);
            if (close + 1u < n) {
                saved = masked[close + 1u];
                masked[close + 1u] = 0;
            }
            depth_scan_body(masked + open, close - open, node);
            if (close + 1u < n) masked[close + 1u] = saved;
        }
        scan = close + 1u;
    }
    free(masked);
    free(text);
}

static int cmp_depth_node(const void *pa, const void *pb)
{
    const DepthNode *a = (const DepthNode *)pa;
    const DepthNode *b = (const DepthNode *)pb;
    if (a->va < b->va) return -1;
    if (a->va > b->va) return 1;
    return 0;
}

static void depth_graph_finalize(DepthGraph *g)
{
    size_t i, w = 0;
    if (g->n < 2u) return;
    qsort(g->v, g->n, sizeof(*g->v), cmp_depth_node);
    for (i = 0; i < g->n; i++) {
        if (w > 0 && g->v[w - 1u].va == g->v[i].va) {
            size_t k;
            g->v[w - 1u].unsafe |= g->v[i].unsafe;
            for (k = 0; k < g->v[i].n; k++)
                depth_edge_add(&g->v[w - 1u], g->v[i].edges[k]);
            free(g->v[i].edges);
        } else {
            g->v[w++] = g->v[i];
        }
    }
    g->n = w;
}

static size_t depth_find(const DepthGraph *g, uint32_t va)
{
    size_t lo = 0, hi = g->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (g->v[mid].va < va) lo = mid + 1u;
        else hi = mid;
    }
    return (lo < g->n && g->v[lo].va == va) ? lo : SIZE_MAX;
}

static void depth_safe_compute(const DepthGraph *g, VaVec *out)
{
    unsigned char *safe;
    size_t i;
    int changed;
    if (g->n == 0) return;
    safe = (unsigned char *)xmalloc(g->n);
    for (i = 0; i < g->n; i++) safe[i] = g->v[i].unsafe ? 0u : 1u;
    changed = 1;
    while (changed) {
        changed = 0;
        for (i = 0; i < g->n; i++) {
            size_t k;
            if (!safe[i]) continue;
            for (k = 0; k < g->v[i].n; k++) {
                size_t j = depth_find(g, g->v[i].edges[k]);
                if (j == SIZE_MAX || !safe[j]) {
                    safe[i] = 0;
                    changed = 1;
                    break;
                }
            }
        }
    }
    for (i = 0; i < g->n; i++)
        if (safe[i]) vec_push(out, g->v[i].va);
    sort_vas(out);
    free(safe);
}

static void depth_graph_free(DepthGraph *g)
{
    size_t i;
    for (i = 0; i < g->n; i++) free(g->v[i].edges);
    free(g->v);
}

static void depth_safe_build(const PathVec *paths, VaVec *out)
{
    DepthGraph g;
    size_t i;
    memset(&g, 0, sizeof(g));
    for (i = 0; i < paths->n; i++) depth_graph_add_file(&g, paths->p[i]);
    depth_graph_finalize(&g);
    depth_safe_compute(&g, out);
    depth_graph_free(&g);
}

typedef struct {
    size_t calls;
    size_t leaf_rw;
    size_t bare_rw;
    size_t depth_rw;
    size_t clean_rw;
    size_t gs_rw;
    size_t tails;
    size_t tail_leaf_rw;
    size_t tail_bare_rw;
    size_t tail_depth_candidates;
    size_t tail_depth_safe_candidates;
    size_t tail_depth_safe_target_sites;
    size_t tail_depth_safe_tailfree_sites;
    size_t tail_depth_safe_pending_unsafe;
    size_t tail_depth_safe_multi_tail;
    size_t tail_depth_safe_no_return;
    size_t tail_depth_rw;
    size_t clean_helper_funcs;
    size_t clean_helper_rw;
    size_t clean_generic_rw;
    size_t clean_generic_always_rw;
} LeafStats;

typedef struct {
    size_t next;
    const PathVec *paths;
    const char *out_dir;
    const VaVec *leafs;
    const VaVec *bare_leafs;
    const VaVec *ret_leafs;
    const VaVec *depths;
    const VaVec *depth_safe;
    const VaVec *known;
    const VaVec *unsafe;
    const VaVec *always;
    const GuardVec *guards;
    const VaVec *clean_helpers;
    LeafStats *stats;
#if defined(_WIN32)
    CRITICAL_SECTION lock;
#endif
} RewriteCtx;

typedef struct {
    RewriteCtx *ctx;
    size_t id;
} RewriteWorker;

static void rewrite_worker_body(RewriteCtx *c, size_t id)
{
    LeafStats *s = &c->stats[id];
    for (;;) {
        size_t i;
#if defined(_WIN32)
        EnterCriticalSection(&c->lock);
#endif
        i = c->next;
        if (i < c->paths->n) c->next = i + 1u;
#if defined(_WIN32)
        LeaveCriticalSection(&c->lock);
#endif
        if (i >= c->paths->n) break;
        rewrite_file(c->paths->p[i], c->out_dir, c->leafs, c->bare_leafs,
                     c->ret_leafs, c->depths, c->depth_safe, c->known,
                     c->unsafe, c->always, c->guards, c->clean_helpers,
                     &s->calls, &s->leaf_rw, &s->bare_rw, &s->depth_rw,
                     &s->clean_rw, &s->tails, &s->tail_leaf_rw,
                     &s->tail_bare_rw, &s->tail_depth_candidates,
                     &s->tail_depth_safe_candidates, &s->tail_depth_rw,
                     &s->gs_rw, &s->clean_helper_funcs,
                     &s->clean_helper_rw, &s->clean_generic_rw,
                     &s->clean_generic_always_rw);
    }
}

#if defined(_WIN32)
static DWORD WINAPI rewrite_worker(LPVOID arg)
{
    RewriteWorker *w = (RewriteWorker *)arg;
    rewrite_worker_body(w->ctx, w->id);
    return 0;
}
#endif

static void rewrite_parallel(const PathVec *paths, unsigned jobs,
                             const char *out_dir, const VaVec *leafs,
                             const VaVec *bare_leafs, const VaVec *ret_leafs,
                             const VaVec *depths, const VaVec *depth_safe,
                             const VaVec *known,
                             const VaVec *unsafe, const VaVec *always,
                             const GuardVec *guards,
                             const VaVec *clean_helpers,
                             size_t *calls, size_t *leaf_rw, size_t *bare_rw,
                             size_t *depth_rw, size_t *clean_rw, size_t *tails,
                             size_t *tail_leaf_rw, size_t *tail_bare_rw,
                             size_t *tail_depth_candidates,
                             size_t *tail_depth_safe_candidates,
                             size_t *tail_depth_rw, size_t *gs_rw,
                             size_t *clean_helper_funcs,
                             size_t *clean_helper_rw,
                             size_t *clean_generic_rw,
                             size_t *clean_generic_always_rw)
{
    RewriteCtx c;
    LeafStats *stats;
    size_t i;
#if defined(_WIN32)
    HANDLE threads[8];
    RewriteWorker workers[8];
    unsigned created = 0;
#endif

    memset(&c, 0, sizeof c);
    c.paths = paths;
    c.out_dir = out_dir;
    c.leafs = leafs;
    c.bare_leafs = bare_leafs;
    c.ret_leafs = ret_leafs;
    c.depths = depths;
    c.depth_safe = depth_safe;
    c.known = known;
    c.unsafe = unsafe;
    c.always = always;
    c.guards = guards;
    c.clean_helpers = clean_helpers;
    stats = (LeafStats *)xmalloc((size_t)jobs * sizeof(*stats));
    memset(stats, 0, (size_t)jobs * sizeof(*stats));
    c.stats = stats;
#if defined(_WIN32)
    InitializeCriticalSection(&c.lock);
    for (i = 0; i < jobs; i++) {
        workers[i].ctx = &c;
        workers[i].id = i;
        threads[created] = CreateThread(NULL, 0, rewrite_worker,
                                        &workers[i], 0, NULL);
        if (threads[created]) created++;
        else break;
    }
    if (created < jobs)
        rewrite_worker_body(&c, created);
    if (created)
        WaitForMultipleObjects(created, threads, TRUE, INFINITE);
    for (i = 0; i < created; i++) CloseHandle(threads[i]);
    DeleteCriticalSection(&c.lock);
#else
    rewrite_worker_body(&c, 0);
#endif

    for (i = 0; i < jobs; i++) {
        *calls += stats[i].calls;
        *leaf_rw += stats[i].leaf_rw;
        *bare_rw += stats[i].bare_rw;
        *depth_rw += stats[i].depth_rw;
        *clean_rw += stats[i].clean_rw;
        *gs_rw += stats[i].gs_rw;
        *tails += stats[i].tails;
        *tail_leaf_rw += stats[i].tail_leaf_rw;
        *tail_bare_rw += stats[i].tail_bare_rw;
        *tail_depth_candidates += stats[i].tail_depth_candidates;
        *tail_depth_safe_candidates += stats[i].tail_depth_safe_candidates;
        *tail_depth_rw += stats[i].tail_depth_rw;
        *clean_helper_funcs += stats[i].clean_helper_funcs;
        *clean_helper_rw += stats[i].clean_helper_rw;
        *clean_generic_rw += stats[i].clean_generic_rw;
        *clean_generic_always_rw += stats[i].clean_generic_always_rw;
    }
    free(stats);
}

static int clean_helper_self_test(void)
{
    CleanCountVec counts = {0};
    VaVec helpers = {0};
    Buf defs = {0};
    Buf insert = {0};
    Buf caller = {0};
    Buf global = {0};
    size_t i;
    unsigned saved_max = g_clean_helper_max;
    unsigned saved_min = g_clean_helper_min;
    int saved_generic = g_clean_helper_generic;
    int failed = 0;
    static const char *src =
        "void L_00000020(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000020, c);\n"
        "}\n";
    size_t n = strlen(src);
    char *text;
    char *masked;
    VaVec leafs = {0}, bare_leafs = {0}, ret_leafs = {0};
    VaVec depths = {0}, depth_safe = {0}, known = {0}, call_helpers = {0};
    VaVec always = {0};
    GuardVec guards = {0};
    Buf out = {0};
    size_t calls = 0, leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0, gs_rw = 0, helper_rw = 0, generic_rw = 0;
    size_t generic_always_rw = 0;

    g_clean_helper_max = 20u;
    g_clean_helper_min = 20u;
    for (i = 0; i < 9u; i++) clean_count_add(&counts, 0x20u);
    for (i = 0; i < 20u; i++) clean_count_add(&counts, 0x21u);
    for (i = 0; i < 20u; i++) clean_count_add(&counts, 0x22u);
    clean_helper_select(&counts, &helpers);
    if (helpers.n != 2u || helpers.p[0] != 0x21u || helpers.p[1] != 0x22u) {
        fprintf(stderr, "clean helper self-test: selection failed\n");
        failed = 1;
    }
    vec_push(&always, 0x21u);
    sort_vas(&always);
    append_clean_helper_def(&defs, 0x21u, 20u, 1);
    if (!defs.p ||
        !strstr(defs.p, "static __attribute__((noinline)) void "
                         "wc3_clean_L_00000021(CPU *c)") ||
        !strstr(defs.p, "WC3_DIRECT_CALL_CLEAN_ALWAYS(L_00000021, c);")) {
        fprintf(stderr, "clean helper self-test: always definition failed\n");
        failed = 1;
    }
    buf_str(&insert, "prefix\nvoid L_00000001(CPU *c)\n{\n}\n");
    buf_insert_at(&insert, 7u, defs.p, defs.n);
    if (!insert.p || strncmp(insert.p, "prefix\n", 7u) != 0 ||
        !strstr(insert.p, "wc3_clean_L_00000021") ||
        !strstr(insert.p, "void L_00000001(CPU *c)")) {
        fprintf(stderr, "clean helper self-test: insertion failed\n");
        failed = 1;
    }

    text = (char *)xmalloc(n + 1u);
    masked = (char *)xmalloc(n + 1u);
    memcpy(text, src, n + 1u);
    mask_code(text, n, masked);
    vec_push(&known, 0x20u);
    vec_push(&call_helpers, 0x20u);
    sort_vas(&known);
    sort_vas(&call_helpers);
    rewrite_calls(text, masked, 0, n, 1, 0, 0, 0, &leafs, &bare_leafs,
                  &ret_leafs, &depths, &depth_safe, &known, &always, &guards,
                  &call_helpers, &out, &calls, &leaf_rw, &bare_rw, &depth_rw,
                  &clean_rw, &tails, &tail_leaf_rw, &tail_bare_rw,
                  &tail_depth_candidates, &tail_depth_safe_candidates,
                  &tail_depth_rw, &gs_rw, &helper_rw, &generic_rw,
                  &generic_always_rw);
    if (!out.p ||
        !strstr(out.p, "WC3_CLEAN_CALL_HELPER(L_00000020, c);") ||
        strstr(out.p, "WC3_DIRECT_CALL(L_00000020") || helper_rw != 1u) {
        fprintf(stderr, "clean helper self-test: rewrite failed\n");
        failed = 1;
    }

    buf_str(&caller,
            "#include \"cpu.h\"\n"
            "#include \"direct_call.h\"\n"
            "void L_00000030(CPU *c)\n"
            "{\n"
            "    WC3_CLEAN_CALL_HELPER(L_00000021, c);\n"
            "}\n");
    buf_insert_clean_helper_decls(&caller, &helpers);
    if (!caller.p ||
        !strstr(caller.p, "extern __attribute__((visibility(\"hidden\"))) "
                           "void wc3_clean_L_00000021(CPU *c);") ||
        !strstr(caller.p, "WC3_CLEAN_CALL_HELPER(L_00000021, c);")) {
        fprintf(stderr, "clean helper self-test: global declaration failed\n");
        failed = 1;
    }

    render_global_clean_helpers(&global, &helpers, &always, 1, 1);
    if (!global.p ||
        !strstr(global.p, "void L_00000021(CPU *c);") ||
        !strstr(global.p, "void wc3_clean_L_00000021(CPU *c)") ||
        !strstr(global.p, "WC3_DIRECT_CALL_CLEAN_ALWAYS(L_00000021, c);") ||
        !strstr(global.p, "void wc3_clean_L_00000022(CPU *c)") ||
        !strstr(global.p, "WC3_DIRECT_CALL_CLEAN(L_00000022, c);") ||
        !strstr(global.p, "void wc3_clean_call(wc3_lifted_fn fn, CPU *c)") ||
        !strstr(global.p, "WC3_DIRECT_CALL_CLEAN(fn, c);") ||
        !strstr(global.p,
                "void wc3_clean_call_always(wc3_lifted_fn fn, CPU *c)") ||
        !strstr(global.p, "WC3_DIRECT_CALL_CLEAN_ALWAYS(fn, c);")) {
        fprintf(stderr, "clean helper self-test: global definition failed\n");
        failed = 1;
    }
    {
        Buf direct_only = {0};
        render_global_clean_helpers(&direct_only, &helpers, &always, 0, 0);
        if (!direct_only.p ||
            strstr(direct_only.p, "wc3_clean_call") ||
            !strstr(direct_only.p, "void wc3_clean_L_00000021(CPU *c)") ||
            !strstr(direct_only.p,
                    "WC3_DIRECT_CALL_CLEAN_ALWAYS(L_00000021, c);")) {
            fprintf(stderr,
                    "clean helper self-test: generic-off definition failed\n");
            failed = 1;
        }
        free(direct_only.p);
    }

    {
        Buf generic_out = {0};
        VaVec no_helpers = {0};
        VaVec always_generic = {0};
        size_t h = 0, g = 0, ga = 0;
        g_clean_helper_generic = 1;
        rewrite_calls(text, masked, 0, n, 1, 0, 0, 0, &leafs, &bare_leafs,
                      &ret_leafs, &depths, &depth_safe, &known, &always,
                      &guards, &no_helpers, &generic_out, &calls, &leaf_rw,
                      &bare_rw, &depth_rw, &clean_rw, &tails, &tail_leaf_rw,
                      &tail_bare_rw, &tail_depth_candidates,
                      &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw, &h,
                      &g, &ga);
        if (!generic_out.p ||
            !strstr(generic_out.p, "WC3_CLEAN_CALL_GENERIC(L_00000020, c);") ||
            strstr(generic_out.p, "WC3_DIRECT_CALL(L_00000020") || g != 1u ||
            h != 0u || ga != 0u ||
            body_is_leaf("{WC3_CLEAN_CALL_GENERIC(L_00000020, c);}") ||
            body_is_bare_leaf("{WC3_CLEAN_CALL_GENERIC(L_00000020, c);}")) {
            fprintf(stderr, "clean helper self-test: generic rewrite failed\n");
            failed = 1;
        }
        free(generic_out.p);
        generic_out.p = NULL;
        generic_out.n = 0;
        generic_out.cap = 0;

        vec_push(&always_generic, 0x20u);
        sort_vas(&always_generic);
        h = 0;
        g = 0;
        ga = 0;
        rewrite_calls(text, masked, 0, n, 1, 0, 0, 0, &leafs, &bare_leafs,
                      &ret_leafs, &depths, &depth_safe, &known,
                      &always_generic, &guards, &no_helpers, &generic_out,
                      &calls, &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                      &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                      &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw, &h,
                      &g, &ga);
        if (!generic_out.p ||
            !strstr(generic_out.p,
                    "WC3_CLEAN_CALL_GENERIC_ALWAYS(L_00000020, c);") ||
            strstr(generic_out.p, "WC3_CLEAN_CALL_GENERIC(L_00000020") ||
            strstr(generic_out.p, "WC3_DIRECT_CALL(L_00000020") || g != 0u ||
            ga != 1u || h != 0u ||
            body_is_leaf("{WC3_CLEAN_CALL_GENERIC_ALWAYS(L_00000020, c);}") ||
            body_is_bare_leaf(
                "{WC3_CLEAN_CALL_GENERIC_ALWAYS(L_00000020, c);}")) {
            fprintf(stderr,
                    "clean helper self-test: generic-always rewrite failed\n");
            failed = 1;
        }
        free(no_helpers.p);
        free(generic_out.p);
        free(always_generic.p);
    }

    g_clean_helper_max = saved_max;
    g_clean_helper_min = saved_min;
    g_clean_helper_generic = saved_generic;
    free(counts.p);
    free(helpers.p);
    free(defs.p);
    free(insert.p);
    free(caller.p);
    free(global.p);
    free(text);
    free(masked);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(always.p);
    free(call_helpers.p);
    free(guards.p);
    free(out.p);
    return failed;
}

/* A /GS guard target must never be downgraded just because the call form
 * does not match the cookie-helper proof.  This covers both the raw and the
 * already-cleaned site, with the generic fallback enabled. */
static int guard_skip_self_test(void)
{
    static const char *src =
        "void L_00000020(CPU *restrict c)\n"
        "{\n"
        "    c->esp += 4; return;\n"
        "}\n"
        "void L_00000021(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000020, c);\n"
        "}\n"
        "void L_00000022(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL_CLEAN(L_00000020, c);\n"
        "}\n";
    size_t n = strlen(src);
    char *text = (char *)xmalloc(n + 1u);
    char *masked = (char *)xmalloc(n + 1u);
    VaVec known = {0}, empty = {0};
    GuardVec guards = {0};
    Buf out = {0};
    size_t calls = 0, clean_helper_rw = 0, clean_generic_rw = 0;
    size_t generic_always_rw = 0;
    size_t leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0, gs_rw = 0;
    int saved_generic = g_clean_helper_generic;
    int ok;

    memcpy(text, src, n + 1u);
    mask_code(text, n, masked);
    vec_push(&known, 0x20u);
    guard_push(&guards, 0x20u, 0x12345678u, 0x1u);
    g_clean_helper_generic = 1;
    rewrite_calls(text, masked, 0, n, 1, 0, 0, 0,
                  &empty, &empty, &empty, &empty, &empty,
                  &known, &empty, &guards, &empty, &out,
                  &calls, &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                  &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                  &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                  &clean_helper_rw, &clean_generic_rw, &generic_always_rw);
    g_clean_helper_generic = saved_generic;
    ok = out.p != NULL &&
         strstr(out.p, "WC3_DIRECT_CALL(L_00000020, c);") != NULL &&
         strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000020, c);") != NULL &&
         strstr(out.p, "WC3_CLEAN_CALL_GENERIC") == NULL &&
         strstr(out.p, "WC3_CLEAN_CALL_HELPER") == NULL &&
         calls == 1u && gs_rw == 0u && clean_helper_rw == 0u &&
         clean_generic_rw == 0u;
    free(out.p);
    free(guards.p);
    free(known.p);
    free(masked);
    free(text);
    if (!ok) {
        fprintf(stderr, "leaf_call guard-skip self-test failed\n");
        return 1;
    }
    return 0;
}

static int self_test(void)
{
    if (clean_helper_self_test()) return 1;
    if (guard_skip_self_test()) return 1;
    static const char *src =
        "#include \"cpu.h\"\n"
        "#include \"direct_call.h\"\n"
        "/* void L_00000007(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "*/\n"
        "void L_00000001(CPU *restrict c)\n"
        "{\n"
        "    c->esp += 4; return; /* WC3_DIRECT_CALL(L_0000000D, c); */\n"
        "}\n"
        "void L_00000002(CPU *restrict c)\n"
        "{\n"
        "    push32(c, 0u); WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "void L_00000003(CPU *restrict c)\n"
        "{\n"
        "    dispatch(c, 0x1u);\n"
        "}\n"
        "void L_00000004(CPU *restrict c)\n"
        "{\n"
        "    wc3_w3l_handle_0x83(c);\n"
        "}\n"
        "void L_00000005(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL_LEAF(L_00000001, c);\n"
        "}\n"
        "void L_00000006(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000003, c);\n"
        "}\n"
        "void L_00000007(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c);\n"
        "}\n"
        "void L_00000008(CPU *restrict c)\n"
        "{\n"
        "    c->disp_pending_valid = 1u;\n"
        "    WC3_DIRECT_CALL(L_0000000D, c);\n"
        "}\n"
        "void L_00000009(CPU *restrict c)\n"
        "{\n"
        "    hle_probe(c);\n"
        "}\n"
        "void L_0000000A(CPU *restrict c)\n"
        "{\n"
        "    guest_probe(c);\n"
        "}\n"
        "void L_0000000B(CPU *restrict c)\n"
        "{\n"
        "    WC3_GUEST_DRAIN(c);\n"
        "}\n"
        "void L_0000000C(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000008, c);\n"
        "    WC3_DIRECT_CALL(L_00000009, c);\n"
        "    WC3_DIRECT_CALL(L_0000000A, c);\n"
        "    WC3_DIRECT_CALL(L_0000000B, c);\n"
        "}\n"
        "void L_0000000D(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c);\n"
        "    return;\n"
        "}\n"
        "void L_0000000E(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_0000000D, c);\n"
        "}\n"
        "void L_0000000F(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000001, c);\n"
        "}\n"
        "void L_00000010(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_0000000F, c);\n"
        "}\n"
        "void L_00000011(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_CALL(L_00000099, c);\n"
        "}\n"
        "void L_00000012(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000003, c);\n"
        "    return;\n"
        "}\n"
        "void L_00000013(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000001, c); return;\n"
        "    WC3_DIRECT_TAIL(L_00000001, c); return;\n"
        "}\n"
        "void L_00000014(CPU *restrict c)\n"
        "{\n"
        "    flags_sub(c, c->ecx, rd32((GVA(0x12345678))), 4);\n"
        "    if (!c->zf) { WC3_DIRECT_TAIL(L_00000001, c); return; }\n"
        "    c->esp += 4; return;\n"
        "}\n"
        "void L_00000015(CPU *restrict c)\n"
        "{\n"
        "    push32(c, 0u); xmm_store_full(&c->xmm[0], &_wc3_xmm_local[0]);\n"
        "    WC3_DIRECT_CALL(L_00000014, c);\n"
        "}\n"
        "void L_00000016(CPU *restrict c)\n"
        "{\n"
        "    c->eax += 1u; c->esp += 4; return;\n"
        "}\n"
        "void L_00000017(CPU *restrict c)\n"
        "{\n"
        "    WC3_DIRECT_TAIL(L_00000016, c);\n"
        "    return;\n"
        "}\n";
    size_t n = strlen(src);
    char *text = (char *)xmalloc(n + 1u);
    char *masked = (char *)xmalloc(n + 1u);
    VaVec leafs = {0}, bare_leafs = {0}, ret_leafs = {0};
    VaVec depths = {0}, known = {0}, unsafe = {0}, always = {0};
    VaVec depth_safe = {0};
    VaVec clean_helpers = {0};
    GuardVec guards = {0};
    size_t scan = 0, funcs = 0;
    Buf out = {0};
    size_t last = 0;
    size_t calls = 0, leaf_rw = 0, bare_rw = 0, depth_rw = 0, clean_rw = 0;
    size_t gs_rw = 0;
    size_t clean_helper_rw = 0, clean_generic_rw = 0;
    size_t clean_generic_always_rw = 0;
    size_t gs_sites;
    const char *gs_header;
    size_t tails = 0, tail_leaf_rw = 0, tail_bare_rw = 0;
    size_t tail_depth_candidates = 0, tail_depth_safe_candidates = 0;
    size_t tail_depth_rw = 0;
    if (!body_is_bare_leaf("{c->esp+=4;return;}") ||
        body_is_bare_leaf("{wc3_sel_cap(c);}") ||
        body_is_bare_leaf("{c->disp_depth=0;}"))
        return 1;
    /* The always proof must count only the publishing WC3_DIRECT_TAIL form,
     * not _LEAF/_BARE/_DEPTH (those enter the target directly), and must
     * reject a normal return that does not publish pending. */
    if (!body_always_publishes_pending(
            "{ WC3_DIRECT_TAIL(L_00000001, c); return; }") ||
        body_always_publishes_pending(
            "{ WC3_DIRECT_TAIL_LEAF(L_00000001, c); return; }") ||
        body_always_publishes_pending(
            "{ if (c->eax) { WC3_DIRECT_TAIL(L_00000001, c); return; } "
            "return; }") ||
        /* An exhaustive switch whose default and every non-empty clause ends
         * in the generated tail/return form is the second proof.  This is the
         * generated jump-table shape: an early conditional tail, then a
         * switch with case tails and a default dispatch. */
        !body_always_publishes_pending(
            "{ if (c->eax) { WC3_DIRECT_TAIL(L_00000001, c); return; } "
            "{ uint32_t _jt = c->ecx; switch (_jt) { "
            "case 1u: { WC3_DIRECT_TAIL(L_00000002, c); return; } "
            "case 2u: { WC3_DIRECT_TAIL(L_00000003, c); return; } "
            "default: dispatch_jmp(c, _jt); return; } } }") ||
        !body_always_publishes_pending(
            "{ switch (c->eax) { "
            "case 1u: { WC3_DIRECT_TAIL(L_00000001, c); return; } "
            "default: dispatch_jmp(c, c->eax); return; } }") ||
        /* A switch used as an unbraced if/loop body can be skipped. */
        body_always_publishes_pending(
            "{ if (c->eax) switch (c->ebx) { "
            "default: { WC3_DIRECT_TAIL(L_00000001, c); return; } } }") ||
        body_always_publishes_pending(
            "{ if (c->eax) { switch (c->ebx) { "
            "default: { WC3_DIRECT_TAIL(L_00000001, c); return; } } } }") ||
        /* No default: a switch value can leave the function without a tail. */
        body_always_publishes_pending(
            "{ switch (c->eax) { "
            "case 1u: { WC3_DIRECT_TAIL(L_00000001, c); return; } } }") ||
        /* A clause without its own tail/return is not proven; fall-through is
         * allowed only when the next clause supplies the publishing return. */
        body_always_publishes_pending(
            "{ switch (c->eax) { "
            "case 1u: c->eax = 1u; "
            "default: { WC3_DIRECT_TAIL(L_00000001, c); return; } } }") ||
        /* A switch that is not the final statement can fall through. */
        body_always_publishes_pending(
            "{ switch (c->eax) { "
            "default: { WC3_DIRECT_TAIL(L_00000001, c); return; } } "
            "c->eax = 1u; }"))
        return 1;
    memcpy(text, src, n + 1u);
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
        if (open >= n || masked[open] != '{') break;
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        funcs++;
        if (func_va(masked, n, hdr, &va)) {
            saved = masked[close + 1u];
            masked[close + 1u] = 0;
            vec_push(&known, va);
            if (body_is_leaf(masked + open)) vec_push(&leafs, va);
            if (body_is_bare_leaf(masked + open)) vec_push(&bare_leafs, va);
            if (body_is_ret_leaf(masked + open)) vec_push(&ret_leafs, va);
            if (body_is_tail_free(masked + open)) vec_push(&depths, va);
            if (!body_pending_safe(masked + open)) vec_push(&unsafe, va);
            if (body_always_publishes_pending(masked + open))
                vec_push(&always, va);
            if (parse_gs_cookie_guard(masked + open, &cookie, &fail))
                guard_push(&guards, va, cookie, fail);
            masked[close + 1u] = saved;
        }
        scan = close + 1u;
    }
    sort_vas(&leafs);
    sort_vas(&bare_leafs);
    sort_vas(&ret_leafs);
    sort_vas(&depths);
    sort_vas(&known);
    sort_vas(&unsafe);
    sort_vas(&always);
    vec_push(&depth_safe, 3u);
    sort_vas(&depth_safe);
    sort_guards(&guards);
    gs_sites = count_guard_sites(masked, n, &guards);
    g_tail_depth = 1;
    scan = 0;
    last = 0;
    while (scan < n) {
        size_t hdr = find_func(masked, n, scan);
        const char *nl;
        size_t open, close;
        uint32_t va;
        int allow_clean = 0;
        int single_tail = 0;
        int all_tails_bare = 0;
        int all_tails_depth_safe = 0;
        char saved;
        if (hdr == SIZE_MAX) break;
        nl = (const char *)memchr(masked + hdr, '\n', n - hdr);
        if (!nl) break;
        open = (size_t)(nl - masked) + 1u;
        if (open >= n || masked[open] != '{') break;
        close = matching_brace(text, n, open);
        if (close == SIZE_MAX) break;
        if (func_va(masked, n, hdr, &va) && !va_contains(&unsafe, va))
            allow_clean = 1;
        saved = masked[close + 1u];
        masked[close + 1u] = 0;
        single_tail = body_tail_count(masked + open) == 1u;
        all_tails_bare = body_all_tails_bare(masked + open, &bare_leafs);
        all_tails_depth_safe = body_all_tails_depth_safe(
            masked + open, &depths, &depth_safe);
        masked[close + 1u] = saved;
        buf_add(&out, text + last, open - last);
        rewrite_calls(text, masked, open, close + 1u, allow_clean,
                      single_tail, all_tails_bare, all_tails_depth_safe,
                      &leafs, &bare_leafs,
                      &ret_leafs, &depths, &depth_safe,
                      &known, &always, &guards, &clean_helpers, &out, &calls,
                      &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                      &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                      &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                      &clean_helper_rw, &clean_generic_rw,
                      &clean_generic_always_rw);
        last = close + 1u;
        scan = close + 1u;
    }
    buf_add(&out, text + last, n - last);
    /* Choose the helper from the sites that actually passed pending_safe and
     * were rewritten.  The candidate count is useful for the report, but an
     * unsafe caller must not amortize a static helper it never uses. */
    gs_header = gs_include_name(gs_rw);
    if (gs_rw) {
        buf_insert_gs_include(&out, gs_header);
        buf_insert_guard_decls(&out, &guards, gs_header);
    }
    if (funcs != 23u || leafs.n != 2u || leafs.p[0] != 1u ||
        bare_leafs.n != 2u || bare_leafs.p[0] != 1u ||
        ret_leafs.n != 1u || ret_leafs.p[0] != 1u ||
        depths.n != 16u || known.n != 23u || unsafe.n != 2u ||
        guards.n != 1u || guards.p[0].target != 0x14u ||
        !va_contains(&unsafe, 7u) || !va_contains(&unsafe, 8u) ||
        calls != 12u || leaf_rw != 0u || bare_rw != 3u || depth_rw != 5u ||
        clean_rw != 2u || gs_rw != 1u || gs_sites != 1u || tails != 7u ||
        tail_leaf_rw != 2u || tail_bare_rw != 3u ||
        tail_depth_candidates != 1u || tail_depth_safe_candidates != 1u ||
        tail_depth_rw != 1u ||
        strcmp(gs_include_name(1u), "gs_cookie_call.h") != 0 ||
        strcmp(gs_include_name(20u), "gs_cookie_call_static.h") != 0 ||
        !strstr(out.p, "#include \"gs_cookie_call.h\"") ||
        !strstr(out.p, "void L_00000001(CPU *c);") ||
        !strstr(out.p, "WC3_CALL_GS_COOKIE(c, 0x12345678u, L_00000001);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_BARE(L_00000001, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000003, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000009, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000A, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000B, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000F, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000008, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL_CLEAN_ALWAYS(L_0000000D, c);") ||
        !va_contains(&always, 0x0Du) ||
        va_contains(&always, 0x14u) ||
        !strstr(out.p, "c->disp_pending_valid = 1u;\n"
                       "    WC3_DIRECT_CALL(L_0000000D, c);") ||
        !strstr(out.p, "WC3_DIRECT_CALL(L_00000099, c);") ||
        !strstr(out.p, "/* WC3_DIRECT_CALL(L_0000000D, c); */") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_LEAF(L_00000001, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_BARE(L_00000016, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL_DEPTH(L_00000003, c);") ||
        !strstr(out.p, "WC3_DIRECT_TAIL(L_00000001, c);") ||
        strstr(out.p, "WC3_DIRECT_TAIL(L_00000003, c);") ||
        strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_0000000D") ||
        strstr(out.p, "WC3_DIRECT_CALL_CLEAN(L_00000099") ||
        strstr(out.p, "WC3_DIRECT_CALL_DEPTH(L_00000007") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000003") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000008") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_00000009") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_0000000A") ||
        strstr(out.p, "WC3_DIRECT_CALL_LEAF(L_0000000B") ||
        strstr(out.p, "WC3_DIRECT_TAIL_LEAF(L_00000003")) {
        fprintf(stderr, "leaf_call self-test failed: funcs=%zu leafs=%zu "
                        "bare_leafs=%zu ret_leafs=%zu depths=%zu known=%zu "
                        "unsafe=%zu guards=%zu calls=%zu tails=%zu leaf_rw=%zu "
                        "bare_rw=%zu depth_rw=%zu clean_rw=%zu gs_rw=%zu "
                        "tail_leaf_rw=%zu tail_bare_rw=%zu "
                        "tail_depth_candidates=%zu "
                        "tail_depth_safe_candidates=%zu tail_depth_rw=%zu\n",
                funcs, leafs.n, bare_leafs.n, ret_leafs.n, depths.n, known.n,
                unsafe.n, guards.n, calls, tails, leaf_rw, bare_rw, depth_rw,
                clean_rw, gs_rw, tail_leaf_rw, tail_bare_rw,
                tail_depth_candidates, tail_depth_safe_candidates,
                tail_depth_rw);
        return 1;
    }
    puts("leaf_call self-test: OK");
    free(out.p);
    free(masked);
    free(text);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(unsafe.p);
    free(always.p);
    free(guards.p);
    return 0;
}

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
    VaVec depths = {0}, known = {0}, unsafe = {0}, always = {0};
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
    size_t clean_generic_always_rw = 0;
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

    read_paths(inputs, &paths);
    jobs = leaf_worker_count(paths.n);
    collect_parallel(&paths, jobs, &leafs, &bare_leafs, &ret_leafs, &depths,
                     &known, &unsafe, &always, &guards, &funcs);
    if (!funcs) die("no canonical functions parsed from %zu inputs", paths.n);
    sort_vas(&leafs);
    sort_vas(&bare_leafs);
    sort_vas(&ret_leafs);
    sort_vas(&depths);
    sort_vas(&known);
    sort_vas(&unsafe);
    sort_vas(&always);
    sort_guards(&guards);
    g_clean_generic_seen = 0;
    g_clean_generic_always_seen = 0;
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
                     &depths, &depth_safe, &known, &unsafe, &always,
                     gs_cookie ? &guards : NULL, &clean_helpers,
                     &calls, &leaf_rw, &bare_rw, &depth_rw, &clean_rw, &tails,
                     &tail_leaf_rw, &tail_bare_rw, &tail_depth_candidates,
                     &tail_depth_safe_candidates, &tail_depth_rw, &gs_rw,
                     &clean_helper_funcs, &clean_helper_rw,
                     &clean_generic_rw, &clean_generic_always_rw);
    if (clean_helper_path) {
        int generic_used = (g_clean_helper_generic && clean_generic_rw != 0) ||
                           g_clean_generic_seen != 0;
        int generic_always_used =
            (g_clean_helper_generic && clean_generic_always_rw != 0) ||
            g_clean_generic_always_seen != 0;
        write_global_clean_helpers(clean_helper_path, &clean_helpers, &always,
                                   generic_used, generic_always_used);
        clean_helper_funcs = clean_helpers.n + (generic_used ? 1u : 0u) +
                             (generic_always_used ? 1u : 0u);
    }
    rewrites = leaf_rw + bare_rw + depth_rw + clean_rw + tail_leaf_rw +
               tail_bare_rw + tail_depth_rw + gs_rw + clean_helper_rw +
               clean_generic_rw + clean_generic_always_rw;
    calls_rw = leaf_rw + bare_rw + depth_rw + clean_rw + gs_rw +
               clean_helper_rw + clean_generic_rw + clean_generic_always_rw;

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
                "  \"clean_generic_always_rewritten\": %zu,\n"
                "  \"clean_generic_always_existing\": %zu,\n"
                "  \"always_pending_functions\": %zu,\n"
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
                clean_generic_always_rw, g_clean_generic_always_seen, always.n,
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
               "(%zu targets), clean-generic %zu, clean-generic-always %zu, "
               "always-pending %zu, tail-leaf %zu, tail-bare %zu, "
               "tail-depth-candidates %zu, tail-depth-safe-candidates %zu, "
               "tail-depth-rewritten %zu)\n",
               paths.n, funcs, leafs.n, bare_leafs.n, depths.n, depth_safe.n,
               guards.n, calls, tails, rewrites, leaf_rw, bare_rw, depth_rw,
               clean_rw, gs_rw, clean_helper_rw, clean_helper_funcs,
               clean_helpers.n, clean_generic_rw, clean_generic_always_rw,
               always.n, tail_leaf_rw, tail_bare_rw, tail_depth_candidates,
               tail_depth_safe_candidates, tail_depth_rw);

    for (i = 0; i < paths.n; i++) free(paths.p[i]);
    free(paths.p);
    free(leafs.p);
    free(bare_leafs.p);
    free(ret_leafs.p);
    free(depths.p);
    free(depth_safe.p);
    free(known.p);
    free(unsafe.p);
    free(always.p);
    free(guards.p);
    free(clean_helpers.p);
    free(clean_helper_path);
    return 0;
}

/* selection_dual.c - deterministic merge of the OFF and ON selection
 * overlays into one dual-body overlay (debug-only WC3_SELECTION_DUAL).
 *
 *   selection_dual --orig DIR --sel DIR --out DIR --json REPORT [--quiet]
 *   selection_dual --self-test
 *
 * Inputs are the two final patch-pipeline overlays (after leaf_call,
 * x87_fpsr, esp_local, gpr_local, af_prune and the rest).  The merge
 * validates that both overlays carry the same chunk files, the same function
 * sequence, identical chunk preambles/separators/suffixes and identical
 * non-selection functions.  Every function whose body differs gets a static
 * noinline wc3_sd_orig_<VA>/wc3_sd_sel_<VA> pair and a dispatcher wrapper
 * with the original L_<VA> symbol; L_6F16AB20 gets the fail-closed save-marker
 * wrapper.  The global clean helper is merged by symbol with definition
 * equality enforced.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <direct.h>
#define SD_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define SD_MKDIR(p) mkdir((p), 0775)
#endif

#include "dirwalk.h"
#include "sha256.h"

#define PASS "selection_dual"
#define PASS_REV 1

#define CLEAN_HELPER_NAME "wc3_clean_helpers.c"
#define SPECIAL_VA "6F16AB20"

static const char *const hook_vas[] = {
    "6F1E7C20", /* session reset */
    "6F29E77C", /* slots success */
    "6F32BD80", /* provider request */
    "6F969A21", /* provider set */
    "6F969510", /* provider clear */
    "6F2A24C0", /* save restore ready (call site) */
    "6F2A0FD0"  /* replay marker (entry) */
};
#define HOOK_COUNT ((unsigned)(sizeof hook_vas / sizeof hook_vas[0]))

/* ------------------------------------------------------------------ */
/* Small helpers and buffers                                           */
/* ------------------------------------------------------------------ */

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "%s: out of memory\n", PASS);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "%s: out of memory\n", PASS);
        exit(1);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)xmalloc(n);

    memcpy(p, s, n);
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)xmalloc(n + 1);

    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

static void buf_free(Buf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

static int buf_reserve(Buf *b, size_t extra)
{
    size_t need = b->n + extra + 1;
    size_t cap;

    if (need <= b->cap)
        return 0;
    cap = b->cap ? b->cap : 4084;
    while (cap < need)
        cap *= 2;
    b->p = (char *)xrealloc(b->p, cap);
    b->cap = cap;
    return 0;
}

static int buf_append(Buf *b, const void *data, size_t n)
{
    if (n == 0)
        return 0;
    buf_reserve(b, n);
    memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = '\0';
    return 0;
}

static int buf_puts(Buf *b, const char *s)
{
    return buf_append(b, s, strlen(s));
}

static void buf_printf(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_list ap2;
    int n;

    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    buf_reserve(b, (size_t)n);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->n += (size_t)n;
}

static int ascii_lower(int ch)
{
    if (ch >= 'A' && ch <= 'Z')
        return ch - 'A' + 'a';
    return ch;
}

static int ascii_upper(int ch)
{
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 'A';
    return ch;
}

static int hex_value(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    ch = ascii_lower(ch);
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    return -1;
}

static int va_to_u32(const char *va, uint32_t *out)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < 8; ++i) {
        int h = hex_value((unsigned char)va[i]);
        if (h < 0)
            return -1;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return 0;
}

static void va_to_upper(const char *in, char out[9])
{
    int i;

    for (i = 0; i < 8; ++i)
        out[i] = (char)ascii_upper((unsigned char)in[i]);
    out[8] = '\0';
}

static void hash_range(const char *p, size_t n, char out[65])
{
    sha256_ctx ctx;
    unsigned char digest[32];

    sha256_init(&ctx);
    sha256_update(&ctx, p, n);
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
}

/* ------------------------------------------------------------------ */
/* File and directory helpers                                          */
/* ------------------------------------------------------------------ */

static char *read_file(const char *path, size_t *out_n, char *err,
                       size_t errsz)
{
    FILE *f;
    char *buf;
    size_t cap = 1 << 20;
    size_t n = 0;

    f = fopen(path, "rb");
    if (!f) {
        if (err)
            snprintf(err, errsz, "cannot open '%s': %s",
                     path, strerror(errno));
        return NULL;
    }
    buf = (char *)malloc(cap + 1);
    if (!buf) {
        fclose(f);
        if (err)
            snprintf(err, errsz, "out of memory reading '%s'", path);
        return NULL;
    }
    for (;;) {
        size_t got;
        if (n == cap) {
            char *nb;
            cap *= 2;
            nb = (char *)realloc(buf, cap + 1);
            if (!nb) {
                free(buf);
                fclose(f);
                if (err)
                    snprintf(err, errsz, "out of memory reading '%s'", path);
                return NULL;
            }
            buf = nb;
        }
        got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (got == 0) {
            if (ferror(f)) {
                free(buf);
                fclose(f);
                if (err)
                    snprintf(err, errsz, "read error on '%s': %s",
                             path, strerror(errno));
                return NULL;
            }
            break;
        }
    }
    fclose(f);
    buf[n] = '\0';
    *out_n = n;
    return buf;
}

static int files_equal(const char *path, const char *data, size_t n)
{
    size_t m = 0;
    char *old = read_file(path, &m, NULL, 0);
    int eq = 0;

    if (old) {
        eq = (m == n) && memcmp(old, data, n) == 0;
        free(old);
    }
    return eq;
}

static unsigned long temp_serial(void)
{
    static unsigned long serial;
    return (++serial * 2654435761u) + (unsigned long)(uintptr_t)&serial;
}

static int mkdir_p(const char *path)
{
    char tmp[DIR_MAX_PATH];
    size_t len = strlen(path);
    size_t i;

    if (len == 0 || len >= sizeof(tmp))
        return -1;
    memcpy(tmp, path, len + 1);
    for (i = 1; i < len; ++i) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char save = tmp[i];
            if (i == 2 && tmp[1] == ':')
                continue;
            tmp[i] = '\0';
            if (tmp[0] != '\0' && !path_is_dir(tmp)) {
                if (SD_MKDIR(tmp) != 0 && errno != EEXIST)
                    return -1;
            }
            tmp[i] = save;
        }
    }
    if (!path_is_dir(tmp)) {
        if (SD_MKDIR(tmp) != 0 && errno != EEXIST)
            return -1;
    }
    return path_is_dir(tmp) ? 0 : -1;
}

static int ensure_parent_dir(const char *path)
{
    char tmp[DIR_MAX_PATH];
    size_t len = strlen(path);
    size_t i;

    if (len == 0 || len >= sizeof(tmp))
        return -1;
    memcpy(tmp, path, len + 1);
    for (i = len; i > 0; --i) {
        if (tmp[i - 1] == '/' || tmp[i - 1] == '\\') {
            tmp[i - 1] = '\0';
            if (tmp[0] == '\0')
                return 0;
            if (i == 3 && tmp[1] == ':')
                return 0;
            return mkdir_p(tmp);
        }
    }
    return 0;
}

static int write_file_if_changed(const char *path, const char *data, size_t n,
                                 char *err, size_t errsz)
{
    char tmp[DIR_MAX_PATH];
    FILE *f;
    int wrote = 0;

    if (ensure_parent_dir(path) != 0) {
        snprintf(err, errsz, "cannot create parent directory for '%s': %s",
                 path, strerror(errno));
        return -1;
    }
    if (files_equal(path, data, n))
        return 0;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%lu", path,
                 temp_serial()) >= (int)sizeof(tmp)) {
        snprintf(err, errsz, "path too long: '%s'", path);
        return -1;
    }
    f = fopen(tmp, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create '%s': %s", tmp, strerror(errno));
        return -1;
    }
    wrote = (n == 0) || (fwrite(data, 1, n, f) == n);
    if (fclose(f) != 0)
        wrote = 0;
    if (!wrote) {
        remove(tmp);
        snprintf(err, errsz, "short write on '%s'", tmp);
        return -1;
    }
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    /* POSIX rename() replaces the destination atomically; the Win32 CRT
     * rename() refuses an existing target, so remove it first there. */
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        snprintf(err, errsz, "cannot replace '%s': %s",
                 path, strerror(errno));
        return -1;
    }
    return 0;
}

static void join_path(char *out, size_t outsz, const char *a, const char *b)
{
    size_t n = strlen(a);

    if (n && (a[n - 1] == '/' || a[n - 1] == '\\'))
        snprintf(out, outsz, "%s%s", a, b);
    else
        snprintf(out, outsz, "%s/%s", a, b);
}

typedef struct {
    char **v;
    size_t n;
    size_t cap;
} StrList;

static void strlist_push(StrList *l, const char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = (char **)xrealloc(l->v, l->cap * sizeof(char *));
    }
    l->v[l->n++] = xstrdup(s);
}

static void strlist_free(StrList *l)
{
    size_t i;

    for (i = 0; i < l->n; ++i)
        free(l->v[i]);
    free(l->v);
    l->v = NULL;
    l->n = 0;
    l->cap = 0;
}

static int cmp_str_ptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

typedef struct {
    size_t root_len;
    StrList *list;
} WalkCtx;

static int collect_visit(const char *path, void *user)
{
    WalkCtx *ctx = (WalkCtx *)user;
    const char *rel = path;

    if (ctx->root_len <= strlen(path))
        rel = path + ctx->root_len;
    while (*rel == '/')
        ++rel;
    if (strcmp(rel, CLEAN_HELPER_NAME) == 0)
        return 0;
    if (!path_ends_with(rel, ".c"))
        return 0;
    if (strlen(rel) >= DIR_MAX_PATH)
        return -1;
    strlist_push(ctx->list, rel);
    return 0;
}

static int collect_chunk_files(const char *root, StrList *out, char *err,
                               size_t errsz)
{
    char norm[DIR_MAX_PATH];
    size_t n;
    WalkCtx ctx;

    if (snprintf(norm, sizeof(norm), "%s", root) >= (int)sizeof(norm)) {
        snprintf(err, errsz, "path too long: '%s'", root);
        return -1;
    }
    path_slash(norm);
    n = strlen(norm);
    while (n > 1 && norm[n - 1] == '/')
        norm[--n] = '\0';
    ctx.root_len = n;
    ctx.list = out;
    if (dir_walk(norm, collect_visit, &ctx) != 0) {
        snprintf(err, errsz, "cannot walk '%s'", root);
        return -1;
    }
    if (out->n > 1)
        qsort(out->v, out->n, sizeof(char *), cmp_str_ptr);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Chunk parser: canonical L_<VA>(CPU *restrict c) definitions         */
/* ------------------------------------------------------------------ */

typedef struct {
    size_t start;
    size_t body_start;
    size_t end;
    char va[9];
    char name[11];
} FnSpan;

typedef struct {
    FnSpan *v;
    size_t n;
    size_t cap;
} FnList;

static void fnlist_push(FnList *l, const FnSpan *sp)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->v = (FnSpan *)xrealloc(l->v, l->cap * sizeof(FnSpan));
    }
    l->v[l->n++] = *sp;
}

static void fnlist_free(FnList *l)
{
    free(l->v);
    l->v = NULL;
    l->n = 0;
    l->cap = 0;
}

static int match_header(const char *data, size_t n, size_t pos, FnSpan *out)
{
    size_t i = pos;
    int k;

    if (n - i < 7 + 8 + 17 + 2)
        return 0;
    if (memcmp(data + i, "void L_", 7) != 0)
        return 0;
    i += 7;
    for (k = 0; k < 8; ++k) {
        if (hex_value((unsigned char)data[i + (size_t)k]) < 0)
            return 0;
    }
    memcpy(out->va, data + i, 8);
    out->va[8] = '\0';
    i += 8;
    if (memcmp(data + i, "(CPU *restrict c)", 17) != 0)
        return 0;
    i += 17;
    if (i < n && data[i] == '\r')
        ++i;
    if (i >= n || data[i] != '\n')
        return 0;
    ++i;
    if (i >= n || data[i] != '{')
        return 0;
    out->body_start = i;
    ++i;
    if (i < n && data[i] == '\r')
        ++i;
    if (i >= n || data[i] != '\n')
        return 0;
    return 1;
}

static int find_function_end(const char *data, size_t n, size_t after_brace,
                             size_t *out_end, char *err, size_t errsz)
{
    size_t i = after_brace;
    int depth = 1;

    while (i < n) {
        unsigned char ch = (unsigned char)data[i];
        if (ch == '/' && i + 1 < n && data[i + 1] == '*') {
            i += 2;
            while (i + 1 < n &&
                   !(data[i] == '*' && data[i + 1] == '/'))
                ++i;
            if (i + 1 >= n)
                break;
            i += 2;
            continue;
        }
        if (ch == '/' && i + 1 < n && data[i + 1] == '/') {
            i += 2;
            if (i < n && data[i - 1] == '\\') {
                /* escaped newline: keep scanning the comment */
            }
            while (i < n && data[i] != '\n')
                ++i;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            unsigned char q = ch;
            ++i;
            while (i < n) {
                if (data[i] == '\\' && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if ((unsigned char)data[i] == q) {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        if (ch == '{') {
            ++depth;
        } else if (ch == '}') {
            --depth;
            if (depth == 0) {
                *out_end = i + 1;
                return 0;
            }
        }
        ++i;
    }
    snprintf(err, errsz, "unterminated function body at offset %zu",
             after_brace);
    return -1;
}

static int parse_chunk(const char *label, const char *data, size_t n,
                       FnList *out, char *err, size_t errsz)
{
    size_t i = 0;
    int state = 0; /* 0 normal, 1 block comment, 2 line, 3 string, 4 char */
    int at_bol = 1;

    while (i < n) {
        unsigned char ch = (unsigned char)data[i];
        if (state == 0 && at_bol) {
            FnSpan sp;
            memset(&sp, 0, sizeof(sp));
            if (match_header(data, n, i, &sp)) {
                size_t end = 0;
                char e2[256];
                if (find_function_end(data, n, sp.body_start + 1, &end,
                                      e2, sizeof(e2)) != 0) {
                    snprintf(err, errsz, "%s: %s", label, e2);
                    return -1;
                }
                sp.start = i;
                sp.end = end;
                sp.name[0] = 'L';
                sp.name[1] = '_';
                memcpy(sp.name + 2, sp.va, 8);
                sp.name[10] = '\0';
                fnlist_push(out, &sp);
                i = end;
                at_bol = 0;
                continue;
            }
        }
        if (state == 0) {
            if (ch == '/' && i + 1 < n && data[i + 1] == '*') {
                state = 1;
                i += 2;
                at_bol = 0;
                continue;
            }
            if (ch == '/' && i + 1 < n && data[i + 1] == '/') {
                state = 2;
                i += 2;
                at_bol = 0;
                continue;
            }
            if (ch == '"') {
                state = 3;
                ++i;
                at_bol = 0;
                continue;
            }
            if (ch == '\'') {
                state = 4;
                ++i;
                at_bol = 0;
                continue;
            }
            at_bol = (ch == '\n');
            ++i;
            continue;
        }
        if (state == 1) {
            if (ch == '*' && i + 1 < n && data[i + 1] == '/') {
                state = 0;
                i += 2;
                at_bol = 0;
            } else {
                at_bol = (ch == '\n');
                ++i;
            }
            continue;
        }
        if (state == 2) {
            if (ch == '\n') {
                state = 0;
                at_bol = 1;
            } else {
                at_bol = 0;
            }
            ++i;
            continue;
        }
        if (state == 3 || state == 4) {
            unsigned char q = state == 3 ? '"' : '\'';
            if (ch == '\\' && i + 1 < n) {
                i += 2;
                at_bol = 0;
                continue;
            }
            if (ch == q)
                state = 0;
            at_bol = (ch == '\n');
            ++i;
            continue;
        }
        ++i;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Global unique VA set and wrapper records                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t *slots;
    size_t cap;
    size_t count;
} VaSet;

static void vaset_init(VaSet *s, size_t cap)
{
    s->slots = (uint32_t *)calloc(cap, sizeof(uint32_t));
    if (!s->slots) {
        fprintf(stderr, "%s: out of memory\n", PASS);
        exit(1);
    }
    s->cap = cap;
    s->count = 0;
}

static void vaset_free(VaSet *s)
{
    free(s->slots);
    s->slots = NULL;
    s->cap = 0;
    s->count = 0;
}

static size_t vaset_slot(uint32_t va, size_t cap)
{
    uint32_t h = va * 2654435761u;
    h ^= h >> 16;
    return (size_t)h & (cap - 1);
}

static void vaset_grow(VaSet *s)
{
    size_t ncap = s->cap * 2;
    uint32_t *old = s->slots;
    size_t old_cap = s->cap;
    size_t i;

    vaset_init(s, ncap);
    for (i = 0; i < old_cap; ++i) {
        uint32_t va = old[i];
        if (va != 0u) {
            size_t pos = vaset_slot(va, s->cap);
            while (s->slots[pos] != 0u)
                pos = (pos + 1) & (s->cap - 1);
            s->slots[pos] = va;
            ++s->count;
        }
    }
    free(old);
}

/* Returns 0 on insert, -1 on duplicate or invalid VA. */
static int vaset_add(VaSet *s, const char *va_text)
{
    uint32_t va;

    if (va_to_u32(va_text, &va) != 0 || va == 0u)
        return -1;
    if ((s->count + 1) * 10 >= s->cap * 7)
        vaset_grow(s);
    {
        size_t pos = vaset_slot(va, s->cap);
        while (s->slots[pos] != 0u) {
            if (s->slots[pos] == va)
                return -1;
            pos = (pos + 1) & (s->cap - 1);
        }
        s->slots[pos] = va;
        ++s->count;
    }
    return 0;
}

typedef struct {
    char *va;
    char *name;
    char *chunk;
    int special;
    char orig_sha[65];
    char sel_sha[65];
    char wrapper_sha[65];
} WrapRec;

typedef struct {
    WrapRec *v;
    size_t n;
    size_t cap;
} WrapList;

static void wraplist_push(WrapList *l, const WrapRec *r)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = (WrapRec *)xrealloc(l->v, l->cap * sizeof(WrapRec));
    }
    l->v[l->n] = *r;
    l->v[l->n].va = xstrdup(r->va);
    l->v[l->n].name = xstrdup(r->name);
    l->v[l->n].chunk = xstrdup(r->chunk);
    ++l->n;
}

static void wraplist_free(WrapList *l)
{
    size_t i;

    for (i = 0; i < l->n; ++i) {
        free(l->v[i].va);
        free(l->v[i].name);
        free(l->v[i].chunk);
    }
    free(l->v);
    l->v = NULL;
    l->n = 0;
    l->cap = 0;
}

static int cmp_wrap_rec(const void *a, const void *b)
{
    const WrapRec *ra = (const WrapRec *)a;
    const WrapRec *rb = (const WrapRec *)b;
    return strcmp(ra->va, rb->va);
}

typedef struct {
    unsigned seen_hook_mask;
    int special_seen;
    int special_diff;
    size_t function_count;
    size_t chunk_count;
    size_t diff_chunk_count;
} MergeStats;

static int is_hook_va(const char *va)
{
    unsigned i;
    char up[9];

    va_to_upper(va, up);
    for (i = 0; i < HOOK_COUNT; ++i) {
        if (strcmp(up, hook_vas[i]) == 0)
            return (int)i;
    }
    return -1;
}

static int is_special_va(const char *va)
{
    char up[9];

    va_to_upper(va, up);
    return strcmp(up, SPECIAL_VA) == 0;
}

/* ------------------------------------------------------------------ */
/* Wrapper generation                                                   */
/* ------------------------------------------------------------------ */

static void append_body(Buf *b, const char *data, const FnSpan *sp)
{
    buf_append(b, data + sp->body_start, sp->end - sp->body_start);
}

static void append_generic_public(Buf *b, const char *va)
{
    buf_printf(b,
        "void L_%s(CPU *restrict c)\n"
        "{\n"
        "    uint32_t s = atomic_load_explicit(&wc3_sel_state,\n"
        "                                      memory_order_acquire);\n"
        "    uint32_t p = s & WC3_SD_PROFILE_MASK;\n"
        "    if (__builtin_expect(p == WC3_SD_ORIG, 1)) {\n"
        "        wc3_sd_orig_%s(c);\n"
        "        return;\n"
        "    }\n"
        "    if (__builtin_expect(p == WC3_SD_SEL, 0)) {\n"
        "        wc3_sd_sel_%s(c);\n"
        "        return;\n"
        "    }\n"
        "    /* PROVISIONAL: the structures were built by the OFF body.  Never\n"
        "     * run an ON body before the world commits. */\n"
        "    if (__builtin_expect((s & WC3_SD_READY_BIT) != 0u, 0))\n"
        "        p = wc3_sel_profile_commit(c);\n"
        "    if (p == WC3_SD_SEL)\n"
        "        wc3_sd_sel_%s(c);\n"
        "    else\n"
        "        wc3_sd_orig_%s(c);\n"
        "}\n",
        va, va, va, va, va);
}

static void append_special_public(Buf *b, const char *va)
{
    buf_printf(b,
        "void L_%s(CPU *restrict c)\n"
        "{\n"
        "    uint32_t s = atomic_load_explicit(&wc3_sel_state,\n"
        "                                      memory_order_acquire);\n"
        "    uint32_t p = s & WC3_SD_PROFILE_MASK;\n"
        "    uint32_t stream;\n"
        "    uint32_t decision;\n"
        "\n"
        "    if (p == WC3_SD_PROVISIONAL &&\n"
        "        (s & WC3_SD_READY_BIT) != 0u)\n"
        "        p = wc3_sel_profile_commit(c);\n"
        "    stream = rd32(STACK_BASE(c) + c->esp + 4u);\n"
        "    decision = wc3_sel_profile_check_save_marker(stream);\n"
        "    /* A committed SEL world only reads the 24/40 stream width when\n"
        "     * the marker is actually present.  Everything else runs the\n"
        "     * exact original parser: fail closed without abort(). */\n"
        "    if (p == WC3_SD_SEL && decision == WC3_SD_SAVE_ALLOW) {\n"
        "        wc3_sd_sel_%s(c);\n"
        "        return;\n"
        "    }\n"
        "    wc3_sd_orig_%s(c);\n"
        "}\n",
        va, va, va);
}

static void build_wrapper_replacement(const char *va,
                                      const char *od, const FnSpan *of,
                                      const char *sd, const FnSpan *sf,
                                      int special, Buf *repl,
                                      char orig_sha[65], char sel_sha[65],
                                      char wrapper_sha[65])
{
    size_t pub_off;

    repl->n = 0;
    if (repl->p)
        repl->p[0] = '\0';
    hash_range(od + of->start, of->end - of->start, orig_sha);
    hash_range(sd + sf->start, sf->end - sf->start, sel_sha);
    buf_printf(repl,
        "static __attribute__((noinline))\n"
        "void wc3_sd_orig_%s(CPU *restrict c)\n", va);
    append_body(repl, od, of);
    buf_puts(repl, "\n");
    buf_printf(repl,
        "static __attribute__((noinline))\n"
        "void wc3_sd_sel_%s(CPU *restrict c)\n", va);
    append_body(repl, sd, sf);
    buf_puts(repl, "\n\n");
    pub_off = repl->n;
    if (special)
        append_special_public(repl, va);
    else
        append_generic_public(repl, va);
    hash_range(repl->p + pub_off, repl->n - pub_off, wrapper_sha);
    /* The caller's trailing separator/suffix starts with the newline after
     * the original function's closing brace, so the public wrapper itself
     * ends at its closing brace (no trailing newline). */
    if (repl->n > 0 && repl->p[repl->n - 1] == '\n')
        repl->n--;
    repl->p[repl->n] = '\0';
}

static int range_equal(const char *a, size_t an, const char *b, size_t bn,
                       const char *what, const char *rel, char *err,
                       size_t errsz)
{
    if (an != bn || (an != 0 && memcmp(a, b, an) != 0)) {
        snprintf(err, errsz,
                 "%s differs between OFF and ON overlays in %s "
                 "(OFF %zu bytes, ON %zu bytes)",
                 what, rel, an, bn);
        return -1;
    }
    return 0;
}

static int merge_chunk_buffers(const char *rel,
                               const char *od, size_t on,
                               const char *sd, size_t sn,
                               Buf *out, int *unchanged,
                               WrapList *wl, MergeStats *st, VaSet *vas,
                               char *err, size_t errsz)
{
    FnList of = {0};
    FnList sf = {0};
    unsigned char *diff = NULL;
    size_t i;
    size_t wrappers = 0;
    Buf repl = {0};
    int rc = -1;

    buf_free(out);
    *unchanged = 0;

    if (parse_chunk(rel, od, on, &of, err, errsz) != 0)
        goto done;
    for (i = 0; i < of.n; ++i) {
        int hk = is_hook_va(of.v[i].va);
        if (hk >= 0)
            st->seen_hook_mask |= 1u << (unsigned)hk;
        if (is_special_va(of.v[i].va))
            st->special_seen = 1;
        if (vas && vaset_add(vas, of.v[i].va) != 0) {
            snprintf(err, errsz,
                     "duplicate or invalid function %s in %s",
                     of.v[i].name, rel);
            goto done;
        }
        ++st->function_count;
    }
    if (on == sn && memcmp(od, sd, on) == 0) {
        *unchanged = 1;
        out->n = 0;
        rc = 0;
        goto done;
    }
    if (parse_chunk(rel, sd, sn, &sf, err, errsz) != 0)
        goto done;
    if (of.n != sf.n) {
        snprintf(err, errsz,
                 "function count mismatch in %s: OFF=%zu ON=%zu",
                 rel, of.n, sf.n);
        goto done;
    }
    if (of.n == 0) {
        if (range_equal(od, on, sd, sn, "chunk body", rel,
                        err, errsz) != 0)
            goto done;
        *unchanged = 1;
        rc = 0;
        goto done;
    }
    if (range_equal(od, of.v[0].start, sd, sf.v[0].start,
                    "preamble", rel, err, errsz) != 0)
        goto done;
    for (i = 0; i < of.n; ++i) {
        if (strcmp(of.v[i].name, sf.v[i].name) != 0) {
            snprintf(err, errsz,
                     "function mismatch in %s at index %zu: OFF=%s ON=%s",
                     rel, i, of.v[i].name, sf.v[i].name);
            goto done;
        }
        if (i > 0) {
            if (range_equal(od + of.v[i - 1].end,
                            of.v[i].start - of.v[i - 1].end,
                            sd + sf.v[i - 1].end,
                            sf.v[i].start - sf.v[i - 1].end,
                            "function separator", rel, err, errsz) != 0)
                goto done;
        }
    }
    if (range_equal(od + of.v[of.n - 1].end, on - of.v[of.n - 1].end,
                    sd + sf.v[sf.n - 1].end, sn - sf.v[sf.n - 1].end,
                    "suffix", rel, err, errsz) != 0)
        goto done;

    diff = (unsigned char *)xmalloc(of.n);
    for (i = 0; i < of.n; ++i) {
        size_t olen = of.v[i].end - of.v[i].start;
        size_t slen = sf.v[i].end - sf.v[i].start;
        if (olen == slen &&
            memcmp(od + of.v[i].start, sd + sf.v[i].start, olen) == 0) {
            diff[i] = 0;
        } else {
            int hk = is_hook_va(of.v[i].va);
            diff[i] = 1;
            if (hk >= 0) {
                snprintf(err, errsz,
                         "hook function %s (%s) differs between overlays; "
                         "hooks must stay outside the selection diff set",
                         of.v[i].name, hook_vas[hk]);
                goto done;
            }
            if (is_special_va(of.v[i].va))
                st->special_diff = 1;
            ++wrappers;
        }
    }

    if (wrappers == 0) {
        /* Identical function texts plus identical separators/suffix imply
         * identical files; copy OFF bytes verbatim. */
        *unchanged = 1;
        rc = 0;
        goto done;
    }

    /* Wrapper chunk preamble: the original preamble plus the profile header.
     * No stdlib/abort: a rejected world stays on the exact OFF body.  The
     * original preamble bytes were already verified identical. */
    buf_puts(out, "#include \"selection_profile.h\"\n");
    buf_append(out, od, of.v[0].start);
    for (i = 0; i < of.n; ++i) {
        if (i > 0)
            buf_append(out, od + of.v[i - 1].end,
                       of.v[i].start - of.v[i - 1].end);
        if (!diff[i]) {
            buf_append(out, od + of.v[i].start,
                       of.v[i].end - of.v[i].start);
        } else {
            WrapRec rec;
            int special = is_special_va(of.v[i].va);

            build_wrapper_replacement(of.v[i].va, od, &of.v[i],
                                      sd, &sf.v[i], special, &repl,
                                      rec.orig_sha, rec.sel_sha,
                                      rec.wrapper_sha);
            buf_append(out, repl.p, repl.n);
            rec.va = of.v[i].va;
            rec.name = of.v[i].name;
            rec.chunk = (char *)rel;
            rec.special = special;
            wraplist_push(wl, &rec);
        }
    }
    buf_append(out, od + of.v[of.n - 1].end, on - of.v[of.n - 1].end);
    ++st->diff_chunk_count;
    rc = 0;

done:
    buf_free(&repl);
    free(diff);
    fnlist_free(&of);
    fnlist_free(&sf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Clean-helper union (wc3_clean_helpers.c)                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *sym;
    char *block;
    size_t block_n;
} HelperDef;

typedef struct {
    char *pre;
    size_t pre_n;
    char *post;
    size_t post_n;
    char **protos;
    size_t nprotos;
    HelperDef *defs;
    size_t ndefs;
} HelperParsed;

static void helper_parsed_free(HelperParsed *h)
{
    size_t i;

    free(h->pre);
    free(h->post);
    for (i = 0; i < h->nprotos; ++i)
        free(h->protos[i]);
    free(h->protos);
    for (i = 0; i < h->ndefs; ++i) {
        free(h->defs[i].sym);
        free(h->defs[i].block);
    }
    free(h->defs);
    memset(h, 0, sizeof(*h));
}

static const char *find_bytes(const char *data, size_t n, const char *needle,
                              size_t m)
{
    size_t i;

    if (m == 0)
        return data;
    if (m > n)
        return NULL;
    for (i = 0; i + m <= n; ++i) {
        if (data[i] == needle[0] &&
            memcmp(data + i, needle, m) == 0)
            return data + i;
    }
    return NULL;
}

static int line_is_proto(const char *line, size_t len, char va[9])
{
    size_t l = len;

    if (l > 0 && line[l - 1] == '\n')
        --l;
    if (l > 0 && line[l - 1] == '\r')
        --l;
    if (l != 24)
        return 0;
    if (memcmp(line, "void L_", 7) != 0)
        return 0;
    {
        int k;
        for (k = 0; k < 8; ++k) {
            if (hex_value((unsigned char)line[7 + k]) < 0)
                return 0;
        }
    }
    if (memcmp(line + 15, "(CPU *c);", 9) != 0)
        return 0;
    memcpy(va, line + 7, 8);
    va[8] = '\0';
    return 1;
}

static void add_proto(HelperParsed *h, const char *va)
{
    char line[32];
    int n = snprintf(line, sizeof(line), "void L_%s(CPU *c);\n", va);

    h->protos = (char **)xrealloc(h->protos,
                                  (h->nprotos + 1) * sizeof(char *));
    h->protos[h->nprotos] = xstrndup(line, (size_t)n);
    ++h->nprotos;
}

static int parse_clean_helpers(const char *label, const char *data, size_t n,
                               HelperParsed *out, char *err, size_t errsz)
{
    static const char attr[] =
        "__attribute__((noinline, visibility(\"hidden\")))";
    const char *first;
    size_t header_n;
    size_t pos;
    int saw_proto = 0;
    int after_proto = 0;
    size_t first_proto_start = 0;
    size_t last_proto_end = 0;
    size_t line_start = 0;
    size_t i = 0;

    memset(out, 0, sizeof(*out));
    first = find_bytes(data, n, attr, strlen(attr));
    if (!first) {
        snprintf(err, errsz, "%s: no helper definitions found", label);
        return -1;
    }
    header_n = (size_t)(first - data);

    /* Parse header lines: prototypes must form one contiguous run. */
    while (i < header_n) {
        size_t end = i;
        char va[9];
        while (end < header_n && data[end] != '\n')
            ++end;
        line_start = i;
        if (end < header_n)
            ++end;
        if (line_is_proto(data + line_start, end - line_start, va)) {
            if (after_proto) {
                snprintf(err, errsz,
                         "%s: clean helper prototypes are not contiguous",
                         label);
                goto fail;
            }
            if (!saw_proto) {
                first_proto_start = line_start;
                saw_proto = 1;
            }
            last_proto_end = end;
            add_proto(out, va);
        } else if (saw_proto) {
            after_proto = 1;
        }
        i = end;
    }
    if (saw_proto) {
        out->pre = xstrndup(data, first_proto_start);
        out->pre_n = first_proto_start;
        out->post = xstrndup(data + last_proto_end,
                             header_n - last_proto_end);
        out->post_n = header_n - last_proto_end;
    } else {
        out->pre = xstrndup(data, header_n);
        out->pre_n = header_n;
        out->post = xstrndup("", 0);
        out->post_n = 0;
    }

    pos = header_n;
    while (pos < n) {
        size_t attr_start;
        size_t attr_line_end;
        size_t sig_start;
        size_t sig_end;
        size_t paren;
        size_t sym_start;
        size_t sym_len;
        size_t brace;
        size_t brace_end = 0;
        char e2[256];
        HelperDef d;
        size_t k;
        int known;

        while (pos < n && (data[pos] == ' ' || data[pos] == '\t' ||
                           data[pos] == '\r' || data[pos] == '\n'))
            ++pos;
        if (pos >= n)
            break;
        attr_start = pos;
        if ((size_t)(n - pos) < strlen(attr) ||
            memcmp(data + pos, attr, strlen(attr)) != 0) {
            snprintf(err, errsz,
                     "%s: unexpected text before helper at offset %zu",
                     label, pos);
            goto fail;
        }
        pos += strlen(attr);
        attr_line_end = pos;
        while (attr_line_end < n && data[attr_line_end] != '\n')
            ++attr_line_end;
        if (attr_line_end >= n) {
            snprintf(err, errsz, "%s: truncated helper header", label);
            goto fail;
        }
        pos = attr_line_end + 1;
        sig_start = pos;
        while (pos < n && data[pos] != '\n')
            ++pos;
        if (pos >= n) {
            snprintf(err, errsz, "%s: truncated helper signature", label);
            goto fail;
        }
        sig_end = pos;
        if (sig_start + 5 > sig_end ||
            memcmp(data + sig_start, "void ", 5) != 0) {
            snprintf(err, errsz,
                     "%s: helper signature does not start with void",
                     label);
            goto fail;
        }
        paren = sig_start + 5;
        while (paren < sig_end && data[paren] != '(')
            ++paren;
        if (paren >= sig_end) {
            snprintf(err, errsz, "%s: helper signature has no '('", label);
            goto fail;
        }
        sym_start = sig_start + 5;
        sym_len = paren - sym_start;
        while (sym_len > 0 &&
               (data[sym_start + sym_len - 1] == ' ' ||
                data[sym_start + sym_len - 1] == '\t'))
            --sym_len;
        if (sym_len == 0 || sym_len > 64) {
            snprintf(err, errsz, "%s: bad helper symbol length", label);
            goto fail;
        }
        known = 0;
        if (sym_len == strlen("wc3_clean_call") &&
            memcmp(data + sym_start, "wc3_clean_call", sym_len) == 0) {
            known = 1;
        } else if (sym_len == strlen("wc3_clean_L_") + 8 &&
                   memcmp(data + sym_start, "wc3_clean_L_",
                          strlen("wc3_clean_L_")) == 0) {
            int hk;
            known = 1;
            for (hk = 0; hk < 8; ++hk) {
                if (hex_value((unsigned char)
                              data[sym_start + strlen("wc3_clean_L_") +
                                   (size_t)hk]) < 0)
                    known = 0;
            }
        }
        if (!known) {
            snprintf(err, errsz, "%s: unknown helper symbol '%.*s'",
                     label, (int)sym_len, data + sym_start);
            goto fail;
        }
        pos = sig_end + 1;
        brace = pos;
        while (brace < n && data[brace] != '{')
            ++brace;
        if (brace >= n) {
            snprintf(err, errsz, "%s: helper body has no '{'", label);
            goto fail;
        }
        if (find_function_end(data, n, brace + 1, &brace_end,
                              e2, sizeof(e2)) != 0) {
            snprintf(err, errsz, "%s: %s", label, e2);
            goto fail;
        }
        d.sym = xstrndup(data + sym_start, sym_len);
        d.block = xstrndup(data + attr_start, brace_end - attr_start);
        d.block_n = brace_end - attr_start;
        for (k = 0; k < out->ndefs; ++k) {
            if (strcmp(out->defs[k].sym, d.sym) == 0) {
                snprintf(err, errsz, "%s: duplicate helper definition %s",
                         label, d.sym);
                free(d.sym);
                free(d.block);
                goto fail;
            }
        }
        out->defs = (HelperDef *)xrealloc(
            out->defs, (out->ndefs + 1) * sizeof(HelperDef));
        out->defs[out->ndefs++] = d;
        pos = brace_end;
    }
    return 0;

fail:
    helper_parsed_free(out);
    return -1;
}

typedef struct {
    char orig_sha[65];
    char sel_sha[65];
    char out_sha[65];
    size_t definitions;
    size_t added_from_orig;
    size_t added_from_sel;
    int generic_present;
} CleanStats;

static const HelperDef *find_def(const HelperParsed *h, const char *sym)
{
    size_t i;

    for (i = 0; i < h->ndefs; ++i) {
        if (strcmp(h->defs[i].sym, sym) == 0)
            return &h->defs[i];
    }
    return NULL;
}

static int def_in_list(char **syms, size_t n, const char *sym)
{
    size_t i;

    for (i = 0; i < n; ++i) {
        if (strcmp(syms[i], sym) == 0)
            return 1;
    }
    return 0;
}

static int merge_clean_helpers_buffers(const char *od, size_t on,
                                       const char *sd, size_t sn,
                                       Buf *out, int *unchanged,
                                       CleanStats *cst, char *err,
                                       size_t errsz)
{
    HelperParsed oh;
    HelperParsed sh;
    StrList protos = {0};
    StrList syms = {0};
    StrList helpers = {0};
    Buf header = {0};
    const HelperDef *og;
    const HelperDef *sg;
    size_t i;
    size_t added_o = 0;
    size_t added_s = 0;
    int rc = -1;

    memset(&oh, 0, sizeof(oh));
    memset(&sh, 0, sizeof(sh));
    memset(cst, 0, sizeof(*cst));
    hash_range(od, on, cst->orig_sha);
    hash_range(sd, sn, cst->sel_sha);
    *unchanged = 0;
    out->n = 0;
    if (out->p)
        out->p[0] = '\0';

    if (parse_clean_helpers("OFF " CLEAN_HELPER_NAME, od, on, &oh,
                            err, errsz) != 0)
        goto done;
    if (parse_clean_helpers("ON " CLEAN_HELPER_NAME, sd, sn, &sh,
                            err, errsz) != 0)
        goto done;
    if (range_equal(oh.pre, oh.pre_n, sh.pre, sh.pre_n,
                    "clean helper header prefix", CLEAN_HELPER_NAME,
                    err, errsz) != 0)
        goto done;
    if (range_equal(oh.post, oh.post_n, sh.post, sh.post_n,
                    "clean helper header suffix", CLEAN_HELPER_NAME,
                    err, errsz) != 0)
        goto done;

    og = find_def(&oh, "wc3_clean_call");
    sg = find_def(&sh, "wc3_clean_call");
    if (!og && !sg) {
        snprintf(err, errsz, "clean helper generic wc3_clean_call missing");
        goto done;
    }
    if (og && sg &&
        (og->block_n != sg->block_n ||
         memcmp(og->block, sg->block, og->block_n) != 0)) {
        snprintf(err, errsz,
                 "clean helper definition mismatch for wc3_clean_call");
        goto done;
    }
    cst->generic_present = 1;

    for (i = 0; i < oh.ndefs; ++i) {
        const HelperDef *b = find_def(&sh, oh.defs[i].sym);
        if (strcmp(oh.defs[i].sym, "wc3_clean_call") == 0)
            continue;
        if (b && (b->block_n != oh.defs[i].block_n ||
                  memcmp(b->block, oh.defs[i].block,
                         b->block_n) != 0)) {
            snprintf(err, errsz,
                     "clean helper definition mismatch for %s",
                     oh.defs[i].sym);
            goto done;
        }
        if (!b)
            ++added_o;
    }
    for (i = 0; i < sh.ndefs; ++i) {
        if (strcmp(sh.defs[i].sym, "wc3_clean_call") == 0)
            continue;
        if (!find_def(&oh, sh.defs[i].sym))
            ++added_s;
    }

    /* Union prototypes sorted by full line, deduplicated. */
    for (i = 0; i < oh.nprotos; ++i)
        strlist_push(&protos, oh.protos[i]);
    for (i = 0; i < sh.nprotos; ++i)
        strlist_push(&protos, sh.protos[i]);
    if (protos.n > 1)
        qsort(protos.v, protos.n, sizeof(char *), cmp_str_ptr);

    /* Union definition symbols; generic is emitted first. */
    for (i = 0; i < oh.ndefs; ++i)
        if (!def_in_list(syms.v, syms.n, oh.defs[i].sym))
            strlist_push(&syms, oh.defs[i].sym);
    for (i = 0; i < sh.ndefs; ++i)
        if (!def_in_list(syms.v, syms.n, sh.defs[i].sym))
            strlist_push(&syms, sh.defs[i].sym);
    for (i = 0; i < syms.n; ++i) {
        if (strcmp(syms.v[i], "wc3_clean_call") != 0)
            strlist_push(&helpers, syms.v[i]);
    }
    if (helpers.n > 1)
        qsort(helpers.v, helpers.n, sizeof(char *), cmp_str_ptr);
    cst->definitions = syms.n;
    cst->added_from_orig = added_o;
    cst->added_from_sel = added_s;

    if (on == sn && memcmp(od, sd, on) == 0) {
        buf_append(out, od, on);
        *unchanged = 1;
        hash_range(out->p, out->n, cst->out_sha);
        rc = 0;
        goto done;
    }

    buf_append(&header, oh.pre, oh.pre_n);
    for (i = 0; i < protos.n; ++i) {
        if (i > 0 && strcmp(protos.v[i], protos.v[i - 1]) == 0)
            continue;
        buf_puts(&header, protos.v[i]);
    }
    buf_append(&header, oh.post, oh.post_n);
    while (header.n > 0 &&
           (header.p[header.n - 1] == '\n' ||
            header.p[header.n - 1] == '\r'))
        --header.n;
    header.p[header.n] = '\0';
    buf_puts(&header, "\n\n");
    buf_append(out, header.p, header.n);
    {
        const HelperDef *g = og ? og : sg;
        buf_append(out, g->block, g->block_n);
        buf_puts(out, "\n");
    }
    for (i = 0; i < helpers.n; ++i) {
        const HelperDef *d = find_def(&oh, helpers.v[i]);
        if (!d)
            d = find_def(&sh, helpers.v[i]);
        buf_puts(out, "\n");
        buf_append(out, d->block, d->block_n);
        buf_puts(out, "\n");
    }
    hash_range(out->p, out->n, cst->out_sha);
    *unchanged = (out->n == on && memcmp(out->p, od, on) == 0);
    rc = 0;

done:
    buf_free(&header);
    strlist_free(&protos);
    strlist_free(&syms);
    strlist_free(&helpers);
    helper_parsed_free(&oh);
    helper_parsed_free(&sh);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Report JSON                                                          */
/* ------------------------------------------------------------------ */

static void write_json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (c < 0x20)
                fprintf(f, "\\u%04x", c);
            else
                fputc(c, f);
            break;
        }
    }
    fputc('"', f);
}

static void write_wrapper_json(FILE *f, const WrapRec *r, int indent)
{
    int i;
    const char *pad = indent ? "      " : "    ";

    fputs(pad, f);
    fputs("{\n", f);
    fprintf(f, "%s  \"chunk\": ", pad);
    write_json_string(f, r->chunk);
    fputs(",\n", f);
    fprintf(f, "%s  \"name\": ", pad);
    write_json_string(f, r->name);
    fputs(",\n", f);
    fprintf(f, "%s  \"va\": ", pad);
    write_json_string(f, r->va);
    fputs(",\n", f);
    fprintf(f, "%s  \"kind\": ", pad);
    write_json_string(f, r->special ? "save_marker" : "generic");
    fputs(",\n", f);
    fprintf(f, "%s  \"orig_sha256\": ", pad);
    write_json_string(f, r->orig_sha);
    fputs(",\n", f);
    fprintf(f, "%s  \"sel_sha256\": ", pad);
    write_json_string(f, r->sel_sha);
    fputs(",\n", f);
    fprintf(f, "%s  \"wrapper_sha256\": ", pad);
    write_json_string(f, r->wrapper_sha);
    fprintf(f, "\n%s}", pad);
    (void)i;
}

static int write_report(const char *path, const char *orig_dir,
                        const char *sel_dir, const char *out_dir,
                        const StrList *files, const MergeStats *st,
                        const WrapList *wraps, const CleanStats *cst,
                        char *err, size_t errsz)
{
    FILE *f;
    size_t i;
    size_t special_count = 0;
    int first;

    if (ensure_parent_dir(path) != 0) {
        snprintf(err, errsz, "cannot create report directory for '%s': %s",
                 path, strerror(errno));
        return -1;
    }
    f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create '%s': %s", path, strerror(errno));
        return -1;
    }
    for (i = 0; i < wraps->n; ++i)
        if (wraps->v[i].special)
            ++special_count;

    fputs("{\n", f);
    fputs("  \"pass\": \"" PASS "\",\n", f);
    fprintf(f, "  \"pass_rev\": %d,\n", PASS_REV);
    fputs("  \"verdict\": \"pass\",\n", f);
    fputs("  \"orig\": ", f);
    write_json_string(f, orig_dir);
    fputs(",\n  \"sel\": ", f);
    write_json_string(f, sel_dir);
    fputs(",\n  \"out\": ", f);
    write_json_string(f, out_dir);
    fputs(",\n  \"chunk_count\": ", f);
    fprintf(f, "%zu,\n", files->n);
    fputs("  \"function_count\": ", f);
    fprintf(f, "%zu,\n", st->function_count);
    fputs("  \"diff_chunk_count\": ", f);
    fprintf(f, "%zu,\n", st->diff_chunk_count);
    fputs("  \"wrapper_count\": ", f);
    fprintf(f, "%zu,\n", wraps->n);
    fputs("  \"generic_wrapper_count\": ", f);
    fprintf(f, "%zu,\n", wraps->n - special_count);
    fputs("  \"special_wrapper_count\": ", f);
    fprintf(f, "%zu,\n", special_count);
    fputs("  \"files\": [\n", f);
    for (i = 0; i < files->n; ++i) {
        fputs("    ", f);
        write_json_string(f, files->v[i]);
        fputs(i + 1 == files->n ? "\n" : ",\n", f);
    }
    fputs("  ],\n", f);

    fputs("  \"wrappers\": [", f);
    if (wraps->n) {
        fputc('\n', f);
        for (i = 0; i < wraps->n; ++i) {
            write_wrapper_json(f, &wraps->v[i], 0);
            fputs(i + 1 == wraps->n ? "\n" : ",\n", f);
        }
        fputs("  ],\n", f);
    } else {
        fputs("],\n", f);
    }

    fputs("  \"special_wrappers\": [", f);
    first = 1;
    for (i = 0; i < wraps->n; ++i) {
        if (!wraps->v[i].special)
            continue;
        if (first) {
            fputc('\n', f);
            first = 0;
        } else {
            fputs(",\n", f);
        }
        write_wrapper_json(f, &wraps->v[i], 0);
    }
    if (first) {
        fputs("],\n", f);
    } else {
        fputs("\n  ],\n", f);
    }

    fputs("  \"clean_helpers\": {\n", f);
    fputs("    \"orig_sha256\": ", f);
    write_json_string(f, cst->orig_sha);
    fputs(",\n    \"sel_sha256\": ", f);
    write_json_string(f, cst->sel_sha);
    fputs(",\n    \"out_sha256\": ", f);
    write_json_string(f, cst->out_sha);
    fputs(",\n    \"definitions\": ", f);
    fprintf(f, "%zu", cst->definitions);
    fputs(",\n    \"added_from_orig\": ", f);
    fprintf(f, "%zu", cst->added_from_orig);
    fputs(",\n    \"added_from_sel\": ", f);
    fprintf(f, "%zu", cst->added_from_sel);
    fputs(",\n    \"generic_present\": ", f);
    fputs(cst->generic_present ? "true" : "false", f);
    fputs("\n  }\n", f);
    fputs("}\n", f);
    if (fclose(f) != 0) {
        snprintf(err, errsz, "write error on '%s': %s",
                 path, strerror(errno));
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Full overlay merge                                                   */
/* ------------------------------------------------------------------ */

static int lists_match(const StrList *a, const StrList *b, char *err,
                       size_t errsz)
{
    size_t i;

    if (a->n != b->n) {
        snprintf(err, errsz,
                 "chunk file count mismatch: OFF=%zu ON=%zu",
                 a->n, b->n);
        return -1;
    }
    for (i = 0; i < a->n; ++i) {
        if (strcmp(a->v[i], b->v[i]) != 0) {
            snprintf(err, errsz,
                     "chunk file set mismatch: OFF has '%s', ON has '%s'",
                     a->v[i], b->v[i]);
            return -1;
        }
    }
    return 0;
}

static int validate_merge_stats(const MergeStats *st, char *err,
                                size_t errsz)
{
    if ((st->seen_hook_mask & ((1u << HOOK_COUNT) - 1u)) !=
        ((1u << HOOK_COUNT) - 1u)) {
        snprintf(err, errsz,
                 "one or more selection_profile hook functions are missing "
                 "(seen mask=0x%X)", st->seen_hook_mask);
        return -1;
    }
    if (!st->special_seen) {
        snprintf(err, errsz,
                 "special save-marker function L_" SPECIAL_VA " is missing");
        return -1;
    }
    if (!st->special_diff) {
        snprintf(err, errsz,
                 "special save-marker function L_" SPECIAL_VA
                 " does not differ between OFF and ON overlays");
        return -1;
    }
    return 0;
}

static int run_merge(const char *orig_dir, const char *sel_dir,
                     const char *out_dir, const char *json_path, int quiet,
                     char *err, size_t errsz)
{
    StrList ofiles = {0};
    StrList sfiles = {0};
    WrapList wraps = {0};
    MergeStats st;
    VaSet vas;
    CleanStats cst;
    size_t i;
    char opath[DIR_MAX_PATH];
    char spath[DIR_MAX_PATH];
    char cpath[DIR_MAX_PATH];
    char clean_out[DIR_MAX_PATH];
    int rc = -1;
    Buf cmerged = {0};
    int cunchanged = 0;
    char *cod = NULL;
    char *csd = NULL;
    size_t con = 0;
    size_t csn = 0;

    memset(&st, 0, sizeof(st));
    memset(&cst, 0, sizeof(cst));
    vaset_init(&vas, 1024);

    if (collect_chunk_files(orig_dir, &ofiles, err, errsz) != 0)
        goto done;
    if (collect_chunk_files(sel_dir, &sfiles, err, errsz) != 0)
        goto done;
    if (ofiles.n == 0) {
        snprintf(err, errsz, "no chunk .c files found in '%s'", orig_dir);
        goto done;
    }
    if (lists_match(&ofiles, &sfiles, err, errsz) != 0)
        goto done;
    if (mkdir_p(out_dir) != 0) {
        snprintf(err, errsz, "cannot create out directory '%s': %s",
                 out_dir, strerror(errno));
        goto done;
    }

    for (i = 0; i < ofiles.n; ++i) {
        char *od = NULL;
        char *sd = NULL;
        size_t on = 0;
        size_t sn = 0;
        Buf out = {0};
        int unchanged = 0;

        join_path(opath, sizeof(opath), orig_dir, ofiles.v[i]);
        join_path(spath, sizeof(spath), sel_dir, ofiles.v[i]);
        od = read_file(opath, &on, err, errsz);
        if (!od)
            goto done;
        sd = read_file(spath, &sn, err, errsz);
        if (!sd) {
            free(od);
            goto done;
        }
        if (merge_chunk_buffers(ofiles.v[i], od, on, sd, sn, &out,
                                &unchanged, &wraps, &st, &vas,
                                err, errsz) != 0) {
            free(od);
            free(sd);
            buf_free(&out);
            goto done;
        }
        join_path(opath, sizeof(opath), out_dir, ofiles.v[i]);
        if (unchanged) {
            if (write_file_if_changed(opath, od, on, err, errsz) != 0) {
                free(od);
                free(sd);
                buf_free(&out);
                goto done;
            }
        } else {
            if (write_file_if_changed(opath, out.p, out.n, err, errsz) != 0) {
                free(od);
                free(sd);
                buf_free(&out);
                goto done;
            }
        }
        buf_free(&out);
        free(od);
        free(sd);
        ++st.chunk_count;
    }

    if (validate_merge_stats(&st, err, errsz) != 0)
        goto done;

    join_path(cpath, sizeof(cpath), orig_dir, CLEAN_HELPER_NAME);
    cod = read_file(cpath, &con, err, errsz);
    if (!cod)
        goto done;
    join_path(cpath, sizeof(cpath), sel_dir, CLEAN_HELPER_NAME);
    csd = read_file(cpath, &csn, err, errsz);
    if (!csd)
        goto done;
    if (merge_clean_helpers_buffers(cod, con, csd, csn, &cmerged,
                                    &cunchanged, &cst, err, errsz) != 0)
        goto done;
    (void)cunchanged;
    join_path(clean_out, sizeof(clean_out), out_dir, CLEAN_HELPER_NAME);
    if (write_file_if_changed(clean_out, cmerged.p, cmerged.n,
                              err, errsz) != 0)
        goto done;

    if (wraps.n > 1)
        qsort(wraps.v, wraps.n, sizeof(WrapRec), cmp_wrap_rec);
    if (write_report(json_path, orig_dir, sel_dir, out_dir, &ofiles, &st,
                     &wraps, &cst, err, errsz) != 0)
        goto done;
    if (!quiet) {
        size_t special = 0;
        for (i = 0; i < wraps.n; ++i)
            if (wraps.v[i].special)
                ++special;
        printf("%s: %zu chunk(s), %zu function(s), %zu wrapper(s) "
               "(%zu save-marker) -> %s\n",
               PASS, ofiles.n, st.function_count, wraps.n, special,
               out_dir);
    }
    rc = 0;

done:
    free(cod);
    free(csd);
    buf_free(&cmerged);
    vaset_free(&vas);
    wraplist_free(&wraps);
    strlist_free(&ofiles);
    strlist_free(&sfiles);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Self-test                                                            */
/* ------------------------------------------------------------------ */

static size_t st_count(const char *hay, size_t n, const char *needle)
{
    size_t m = strlen(needle);
    size_t i;
    size_t c = 0;

    if (m == 0)
        return 0;
    for (i = 0; i + m <= n; ++i)
        if (hay[i] == needle[0] && memcmp(hay + i, needle, m) == 0)
            ++c;
    return c;
}

static void st_add_fn(Buf *b, const char *va, const char *body)
{
    buf_printf(b, "void L_%s(CPU *restrict c)\n{\n%s}\n", va, body);
}

static void st_fixture(Buf *b, int on, const char *hook1_body)
{
    const char *same = "    c->eax = 0u;\n";
    static const char *const hooks[] = {
        "6F1E7C20", "6F29E77C", "6F32BD80", "6F969A21",
        "6F969510", "6F2A24C0", "6F2A0FD0"
    };
    unsigned i;

    buf_puts(b, "#include \"cpu.h\"\n");
    st_add_fn(b, hooks[0], hook1_body ? hook1_body : same);
    for (i = 1; i < HOOK_COUNT; ++i)
        st_add_fn(b, hooks[i], same);
    st_add_fn(b, SPECIAL_VA, on ? "    c->eax = 0x20u;\n"
                                : "    c->eax = 0x10u;\n");
    st_add_fn(b, "6F001010", on ? "    c->eax = 2u;\n"
                                : "    c->eax = 1u;\n");
    st_add_fn(b, "6F001020", on ? "    c->eax = 4u;\n"
                                : "    c->eax = 3u;\n");
    st_add_fn(b, "6F001030", "    c->eax = 7u;\n");
}

static void st_clean_fixture(Buf *b, int with_b, const char *a_body)
{
    static const char attr[] =
        "__attribute__((noinline, visibility(\"hidden\")))\n";
    static const char generic[] =
        "void wc3_clean_call(wc3_lifted_fn fn, CPU *c)\n"
        "{\n"
        "    WC3_DIRECT_CALL_CLEAN(fn, c);\n"
        "}\n\n";

    buf_puts(b,
        "/* Generated by leaf_call --clean-helper-scope=global.\n"
        " * One hidden helper per selected target, plus the generic\n"
        " * low-site fallback.  Do not edit by hand. */\n"
        "#include \"cpu.h\"\n"
        "#include \"direct_call.h\"\n\n"
        "void L_6F000001(CPU *c);\n");
    if (with_b)
        buf_puts(b, "void L_6F000002(CPU *c);\n");
    buf_puts(b, "\n");
    buf_puts(b, attr);
    buf_puts(b, generic);
    buf_puts(b, attr);
    buf_puts(b, "void wc3_clean_L_6F000001(CPU *c)\n{\n");
    buf_printf(b, "    %s\n", a_body);
    buf_puts(b, "}\n\n");
    if (with_b) {
        buf_puts(b, attr);
        buf_puts(b, "void wc3_clean_L_6F000002(CPU *c)\n{\n");
        buf_puts(b, "    WC3_DIRECT_CALL_CLEAN(L_6F000002, c);\n");
        buf_puts(b, "}\n\n");
    }
}

static int self_test(char *err, size_t errsz)
{
    Buf off = {0};
    Buf on = {0};
    Buf out = {0};
    Buf out2 = {0};
    Buf bad = {0};
    char err2[512];
    int ok = 1;

    st_fixture(&off, 0, NULL);
    st_fixture(&on, 1, NULL);

    /* 1. Real diff merge: wrappers only for changed functions. */
    {
        WrapList wl = {0};
        MergeStats st;
        int unchanged = 0;
        size_t special = 0;
        size_t i;

        memset(&st, 0, sizeof(st));
        if (merge_chunk_buffers("game/game_closed_0000.c",
                                off.p, off.n, on.p, on.n,
                                &out, &unchanged, &wl, &st, NULL,
                                err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test diff merge failed: %s", err2);
            ok = 0;
            goto out_done;
        }
        if (unchanged || st.function_count != 11u ||
            st.diff_chunk_count != 1u || st.seen_hook_mask !=
                ((1u << HOOK_COUNT) - 1u) ||
            !st.special_seen || !st.special_diff) {
            snprintf(err, errsz, "self-test diff stats mismatch");
            ok = 0;
            goto out_done;
        }
        if (validate_merge_stats(&st, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test validate failed: %s", err2);
            ok = 0;
            goto out_done;
        }
        if (wl.n != 3u) {
            snprintf(err, errsz,
                     "self-test wrapper count mismatch: %zu (want 3)",
                     wl.n);
            ok = 0;
            goto out_done;
        }
        for (i = 0; i < wl.n; ++i) {
            if (wl.v[i].special)
                ++special;
            if (strlen(wl.v[i].orig_sha) != 64u ||
                strlen(wl.v[i].sel_sha) != 64u ||
                strlen(wl.v[i].wrapper_sha) != 64u ||
                strcmp(wl.v[i].orig_sha, wl.v[i].sel_sha) == 0) {
                snprintf(err, errsz, "self-test wrapper hashes mismatch");
                ok = 0;
                goto out_done;
            }
        }
        if (special != 1u) {
            snprintf(err, errsz,
                     "self-test special wrapper count mismatch");
            ok = 0;
            goto out_done;
        }
        {
            int first_special = 0;
            for (i = 0; i < wl.n; ++i)
                if (strcmp(wl.v[i].va, SPECIAL_VA) == 0)
                    first_special = wl.v[i].special;
            if (first_special != 1) {
                snprintf(err, errsz,
                         "self-test special wrapper flag missing");
                ok = 0;
                goto out_done;
            }
        }
        if (out.n < 60u ||
            memcmp(out.p,
                   "#include \"selection_profile.h\"\n"
                   "#include \"cpu.h\"\n",
                   sizeof("#include \"selection_profile.h\"\n"
                          "#include \"cpu.h\"\n") - 1u) != 0) {
            snprintf(err, errsz,
                     "self-test wrapper chunk preamble mismatch");
            ok = 0;
            goto out_done;
        }
        if (st_count(out.p, out.n, "static __attribute__((noinline))\n") != 6u ||
            st_count(out.p, out.n, "void L_6F16AB20(CPU *restrict c)") != 1u ||
            st_count(out.p, out.n, "void L_6F001010(CPU *restrict c)") != 1u ||
            st_count(out.p, out.n, "void L_6F001020(CPU *restrict c)") != 1u ||
            st_count(out.p, out.n, "void L_6F001030(CPU *restrict c)") != 1u ||
            st_count(out.p, out.n, "c->eax = 7u;") != 1u) {
            snprintf(err, errsz,
                     "self-test wrapper emission counts mismatch");
            ok = 0;
            goto out_done;
        }
        if (!strstr(out.p,
                "void wc3_sd_orig_6F001010(CPU *restrict c)\n"
                "{\n"
                "    c->eax = 1u;\n"
                "}") ||
            !strstr(out.p,
                "void wc3_sd_sel_6F001010(CPU *restrict c)\n"
                "{\n"
                "    c->eax = 2u;\n"
                "}")) {
            snprintf(err, errsz,
                     "self-test orig/sel bodies mismatch");
            ok = 0;
            goto out_done;
        }
        if (!strstr(out.p, "wc3_sel_profile_check_save_marker(stream)") ||
            !strstr(out.p, "wc3_sd_sel_6F16AB20(c);") ||
            !strstr(out.p, "wc3_sd_orig_6F16AB20(c);") ||
            strstr(out.p, "abort();") != NULL) {
            snprintf(err, errsz,
                     "self-test save-marker wrapper content mismatch");
            ok = 0;
            goto out_done;
        }
        if (!strstr(out.p, "atomic_load_explicit(&wc3_sel_state,") ||
            !strstr(out.p, "wc3_sel_profile_commit(c);")) {
            snprintf(err, errsz,
                     "self-test generic wrapper content mismatch");
            ok = 0;
            goto out_done;
        }

        /* Idempotent: merging OFF with itself copies bytes unchanged. */
        if (merge_chunk_buffers("game/game_closed_0000.c",
                                off.p, off.n, off.p, off.n,
                                &out2, &unchanged, &wl, &st, NULL,
                                err2, sizeof(err2)) != 0 ||
            !unchanged || out2.n != 0) {
            snprintf(err, errsz, "self-test equal merge failed: %s", err2);
            ok = 0;
            goto out_done;
        }
    out_done:
        wraplist_free(&wl);
        if (!ok)
            goto done;
    }

    /* 2. Fail-closed: a hook body differs between OFF and ON. */
    {
        WrapList wl = {0};
        MergeStats st;
        int unchanged = 0;
        memset(&st, 0, sizeof(st));
        buf_free(&bad);
        st_fixture(&bad, 1, "    c->eax = 9u;\n");
        if (merge_chunk_buffers("game/game_closed_0000.c",
                                off.p, off.n, bad.p, bad.n,
                                &out2, &unchanged, &wl, &st, NULL,
                                err2, sizeof(err2)) == 0 ||
            !strstr(err2, "hook function")) {
            snprintf(err, errsz,
                     "self-test accepted a differing hook function");
            wraplist_free(&wl);
            goto done;
        }
        wraplist_free(&wl);
    }

    /* 3. Fail-closed: preamble, separator or function set mismatch. */
    {
        WrapList wl = {0};
        MergeStats st;
        int unchanged = 0;
        const char *nl = strchr(on.p, '\n');

        memset(&st, 0, sizeof(st));
        buf_free(&bad);
        buf_puts(&bad, "#include  \"cpu.h\"\n");
        if (nl)
            buf_append(&bad, nl + 1, on.n - (size_t)(nl + 1 - on.p));
        if (merge_chunk_buffers("game/game_closed_0000.c",
                                off.p, off.n, bad.p, bad.n,
                                &out2, &unchanged, &wl, &st, NULL,
                                err2, sizeof(err2)) == 0 ||
            !strstr(err2, "preamble differs")) {
            snprintf(err, errsz,
                     "self-test accepted a differing preamble");
            wraplist_free(&wl);
            goto done;
        }
        wraplist_free(&wl);
    }
    {
        WrapList wl = {0};
        MergeStats st;
        int unchanged = 0;
        memset(&st, 0, sizeof(st));
        buf_free(&bad);
        buf_append(&bad, on.p, on.n);
        st_add_fn(&bad, "6F001040", "    c->eax = 8u;\n");
        if (merge_chunk_buffers("game/game_closed_0000.c",
                                off.p, off.n, bad.p, bad.n,
                                &out2, &unchanged, &wl, &st, NULL,
                                err2, sizeof(err2)) == 0 ||
            !strstr(err2, "function count mismatch")) {
            snprintf(err, errsz,
                     "self-test accepted a differing function set");
            wraplist_free(&wl);
            goto done;
        }
        wraplist_free(&wl);
    }

    /* 4. Fail-closed: hook coverage and special-wrapper requirements. */
    {
        MergeStats st;
        memset(&st, 0, sizeof(st));
        if (validate_merge_stats(&st, err2, sizeof(err2)) == 0 ||
            !strstr(err2, "hook functions are missing")) {
            snprintf(err, errsz,
                     "self-test accepted missing hook coverage");
            goto done;
        }
        st.seen_hook_mask = (1u << HOOK_COUNT) - 1u;
        if (validate_merge_stats(&st, err2, sizeof(err2)) == 0 ||
            !strstr(err2, "is missing")) {
            snprintf(err, errsz,
                     "self-test accepted missing special wrapper");
            goto done;
        }
        st.special_seen = 1;
        if (validate_merge_stats(&st, err2, sizeof(err2)) == 0 ||
            !strstr(err2, "does not differ")) {
            snprintf(err, errsz,
                     "self-test accepted equal special wrapper");
            goto done;
        }
        st.special_diff = 1;
        if (validate_merge_stats(&st, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz,
                     "self-test rejected valid merge stats: %s", err2);
            goto done;
        }
    }

    /* 5. Clean-helper union by symbol, sorted, definitions equal. */
    {
        Buf coff = {0};
        Buf con = {0};
        Buf cout = {0};
        Buf cbad = {0};
        CleanStats cst;
        int cunchanged = 0;
        const char *pg;
        const char *pa;
        const char *pb;

        st_clean_fixture(&coff, 0, "WC3_DIRECT_CALL_CLEAN(L_6F000001, c);");
        st_clean_fixture(&con, 1, "WC3_DIRECT_CALL_CLEAN(L_6F000001, c);");
        if (merge_clean_helpers_buffers(coff.p, coff.n, con.p, con.n,
                                        &cout, &cunchanged, &cst,
                                        err2, sizeof(err2)) != 0) {
            snprintf(err, errsz,
                     "self-test clean helper merge failed: %s", err2);
            ok = 0;
            goto clean_done;
        }
        if (cst.definitions != 3u || cst.added_from_orig != 0u ||
            cst.added_from_sel != 1u || !cst.generic_present ||
            strlen(cst.orig_sha) != 64u || strlen(cst.sel_sha) != 64u ||
            strlen(cst.out_sha) != 64u ||
            st_count(cout.p, cout.n,
                     "void wc3_clean_L_6F000001(CPU *c)") != 1u ||
            st_count(cout.p, cout.n,
                     "void wc3_clean_L_6F000002(CPU *c)") != 1u ||
            st_count(cout.p, cout.n,
                     "void wc3_clean_call(wc3_lifted_fn fn, CPU *c)") != 1u ||
            st_count(cout.p, cout.n, "void L_6F000001(CPU *c);\n") != 1u ||
            st_count(cout.p, cout.n, "void L_6F000002(CPU *c);\n") != 1u) {
            snprintf(err, errsz,
                     "self-test clean helper union mismatch");
            ok = 0;
            goto clean_done;
        }
        pg = strstr(cout.p, "void wc3_clean_call(");
        pa = strstr(cout.p, "void wc3_clean_L_6F000001(");
        pb = strstr(cout.p, "void wc3_clean_L_6F000002(");
        if (!pg || !pa || !pb || !(pg < pa && pa < pb)) {
            snprintf(err, errsz,
                     "self-test clean helper order mismatch");
            ok = 0;
            goto clean_done;
        }
        if (strstr(cout.p, "void L_6F000001(CPU *c);\nvoid L_6F000002(CPU *c);") == NULL) {
            snprintf(err, errsz,
                     "self-test clean helper prototype order mismatch");
            ok = 0;
            goto clean_done;
        }
        if (merge_clean_helpers_buffers(coff.p, coff.n, coff.p, coff.n,
                                        &cbad, &cunchanged, &cst,
                                        err2, sizeof(err2)) != 0 ||
            !cunchanged || cbad.n != coff.n ||
            memcmp(cbad.p, coff.p, coff.n) != 0) {
            snprintf(err, errsz,
                     "self-test equal clean helper merge mismatch: %s",
                     err2);
            ok = 0;
            goto clean_done;
        }
        buf_free(&cbad);
        buf_free(&cout);
        st_clean_fixture(&cbad, 1, "WC3_DIRECT_CALL_CLEAN(L_DEAD, c);");
        if (merge_clean_helpers_buffers(coff.p, coff.n, cbad.p, cbad.n,
                                        &cout, &cunchanged, &cst,
                                        err2, sizeof(err2)) == 0 ||
            !strstr(err2, "definition mismatch")) {
            snprintf(err, errsz,
                     "self-test accepted a differing clean helper definition");
            ok = 0;
            goto clean_done;
        }
    clean_done:
        buf_free(&coff);
        buf_free(&con);
        buf_free(&cout);
        buf_free(&cbad);
        if (!ok)
            goto done;
    }

    printf("self-test: OK (merge, save-marker wrapper, clean helpers, "
           "fail-closed)\n");

done:
    buf_free(&off);
    buf_free(&on);
    buf_free(&out);
    buf_free(&out2);
    buf_free(&bad);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* CLI                                                                  */
/* ------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
            "usage: " PASS " --orig DIR --sel DIR --out DIR --json REPORT"
            " [--quiet]\n"
            "       " PASS " --self-test\n");
}

int main(int argc, char **argv)
{
    const char *orig = NULL;
    const char *sel = NULL;
    const char *out = NULL;
    const char *json = NULL;
    int quiet = 0;
    int self = 0;
    int i;
    char err[1024];

    for (i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--orig") == 0 && i + 1 < argc) {
            orig = argv[++i];
        } else if (strcmp(a, "--sel") == 0 && i + 1 < argc) {
            sel = argv[++i];
        } else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (strcmp(a, "--json") == 0 && i + 1 < argc) {
            json = argv[++i];
        } else if (strcmp(a, "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(a, "--self-test") == 0) {
            self = 1;
        } else {
            usage();
            return 2;
        }
    }

    if (self) {
        if (self_test(err, sizeof(err)) != 0) {
            fprintf(stderr, "%s: %s\n", PASS, err);
            return 1;
        }
        return 0;
    }
    if (!orig || !sel || !out || !json) {
        usage();
        return 2;
    }
    if (run_merge(orig, sel, out, json, quiet, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", PASS, err);
        return 1;
    }
    return 0;
}

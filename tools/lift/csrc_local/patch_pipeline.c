/* patch_pipeline.c - C implementation of the build-time patch pipeline. */
#include "dirwalk.h"
#include "jval.h"
#include "sha256.h"
#include "subproc.h"
#include "tool_path.h"

#include <ctype.h>
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <process.h>
#define PP_GETPID _getpid
#define PP_MKDIR(p) _mkdir(p)
#define PP_CHMOD(p, m) (0)
#else
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define PP_GETPID getpid
#define PP_MKDIR(p) mkdir((p), 0700)
#define PP_CHMOD(p, m) chmod((p), (m))
#endif

#define SCHEMA 2
#define PP_PATH 4096

static char g_root[PP_PATH];
static char g_argv0[PP_PATH];
static jmp_buf g_main_jmp;
static jmp_buf *g_jmp;
static char g_err[65536];

static void failf(const char *fmt, ...)
{
    va_list ap;
    char tmp[sizeof g_err];
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    memcpy(g_err, tmp, strlen(tmp) + 1);
    if (g_jmp) longjmp(*g_jmp, 1);
    fprintf(stderr, "patch_pipeline: error: %s\n", g_err);
    exit(2);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "patch_pipeline: out of memory\n");
        exit(2);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "patch_pipeline: out of memory\n");
        exit(2);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char *xfmta(const char *fmt, ...)
{
    va_list ap, ap2;
    int n;
    char *p;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    p = xmalloc((size_t)(n > 0 ? n : 0) + 1);
    vsnprintf(p, (size_t)(n > 0 ? n : 0) + 1, fmt, ap2);
    va_end(ap2);
    return p;
}

/* ---- growable string builder ---- */
typedef struct {
    char *d;
    size_t n, cap;
} Sb;

static void sb_init(Sb *b)
{
    b->cap = 256;
    b->n = 0;
    b->d = xmalloc(b->cap);
    b->d[0] = 0;
}

static void sb_reserve(Sb *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        while (b->n + extra + 1 > b->cap) b->cap *= 2;
        b->d = xrealloc(b->d, b->cap);
    }
}

static void sb_addn(Sb *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->d + b->n, s, n);
    b->n += n;
    b->d[b->n] = 0;
}

static void sb_adds(Sb *b, const char *s) { sb_addn(b, s, strlen(s)); }
static void sb_addc(Sb *b, char c) { sb_addn(b, &c, 1); }

static void sb_addf(Sb *b, const char *fmt, ...)
{
    va_list ap, ap2;
    int n;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        sb_reserve(b, (size_t)n);
        vsnprintf(b->d + b->n, (size_t)n + 1, fmt, ap2);
        b->n += (size_t)n;
    }
    va_end(ap2);
}

/* ---- string vectors ---- */
typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

static void sv_init(StrVec *s) { s->v = NULL; s->n = s->cap = 0; }

static void sv_push_owned(StrVec *s, char *owned)
{
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 8;
        s->v = xrealloc(s->v, s->cap * sizeof *s->v);
    }
    s->v[s->n++] = owned;
}

static void sv_push(StrVec *s, const char *v) { sv_push_owned(s, xstrdup(v)); }

static int sv_contains(const StrVec *s, const char *v)
{
    size_t i;
    for (i = 0; i < s->n; i++)
        if (strcmp(s->v[i], v) == 0) return 1;
    return 0;
}

static void sv_copy(StrVec *dst, const StrVec *src)
{
    size_t i;
    sv_init(dst);
    for (i = 0; i < src->n; i++) sv_push(dst, src->v[i]);
}

static int cmp_cstr(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void sv_sort(StrVec *s)
{
    if (s->n > 1) qsort(s->v, s->n, sizeof *s->v, cmp_cstr);
}

static void sv_sort_uniq(StrVec *s)
{
    size_t i, w = 0;
    sv_sort(s);
    for (i = 0; i < s->n; i++) {
        if (w > 0 && strcmp(s->v[w - 1], s->v[i]) == 0) {
            free(s->v[i]);
        } else {
            s->v[w++] = s->v[i];
        }
    }
    s->n = w;
}

static void sv_free(StrVec *s)
{
    size_t i;
    for (i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    sv_init(s);
}

/* ---- ordered string map (Python dict insertion order) ---- */
typedef struct {
    char **keys;
    char **vals;
    size_t n, cap;
} Smap;

static void smap_init(Smap *m) { m->keys = m->vals = NULL; m->n = m->cap = 0; }

static void smap_set(Smap *m, const char *key, const char *val)
{
    size_t i;
    for (i = 0; i < m->n; i++) {
        if (strcmp(m->keys[i], key) == 0) {
            free(m->vals[i]);
            m->vals[i] = xstrdup(val);
            return;
        }
    }
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 8;
        m->keys = xrealloc(m->keys, m->cap * sizeof *m->keys);
        m->vals = xrealloc(m->vals, m->cap * sizeof *m->vals);
    }
    m->keys[m->n] = xstrdup(key);
    m->vals[m->n] = xstrdup(val);
    m->n++;
}

static const char *smap_get(const Smap *m, const char *key)
{
    size_t i;
    for (i = 0; i < m->n; i++)
        if (strcmp(m->keys[i], key) == 0) return m->vals[i];
    return NULL;
}

static Smap smap_clone(const Smap *m)
{
    Smap out;
    size_t i;
    smap_init(&out);
    for (i = 0; i < m->n; i++) smap_set(&out, m->keys[i], m->vals[i]);
    return out;
}

static void smap_free(Smap *m)
{
    size_t i;
    for (i = 0; i < m->n; i++) {
        free(m->keys[i]);
        free(m->vals[i]);
    }
    free(m->keys);
    free(m->vals);
    smap_init(m);
}

/* ---- string -> long hash map ---- */
typedef struct {
    char **keys;
    long *vals;
    size_t n, cap;
    long *slots;
    size_t mask;
} SLongMap;

static size_t hash_str(const char *s)
{
    size_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static void slmap_init(SLongMap *m)
{
    m->keys = NULL;
    m->vals = NULL;
    m->n = m->cap = 0;
    m->mask = 31;
    m->slots = xmalloc((m->mask + 1) * sizeof *m->slots);
    memset(m->slots, 0, (m->mask + 1) * sizeof *m->slots);
}

static void slmap_rehash(SLongMap *m)
{
    size_t old = m->mask + 1, i;
    long *olds = m->slots;
    m->mask = old * 2 - 1;
    m->slots = xmalloc((m->mask + 1) * sizeof *m->slots);
    memset(m->slots, 0, (m->mask + 1) * sizeof *m->slots);
    for (i = 0; i < old; i++) {
        if (olds[i]) {
            size_t pos = hash_str(m->keys[olds[i] - 1]) & m->mask;
            while (m->slots[pos]) pos = (pos + 1) & m->mask;
            m->slots[pos] = olds[i];
        }
    }
    free(olds);
}

static int slmap_get(const SLongMap *m, const char *key, long *out)
{
    size_t pos = hash_str(key) & m->mask;
    while (m->slots[pos]) {
        long idx = m->slots[pos] - 1;
        if (strcmp(m->keys[idx], key) == 0) {
            if (out) *out = m->vals[idx];
            return 1;
        }
        pos = (pos + 1) & m->mask;
    }
    return 0;
}

static void slmap_put(SLongMap *m, const char *key, long val)
{
    size_t pos;
    if ((m->n + 1) * 2 > m->mask + 1) slmap_rehash(m);
    pos = hash_str(key) & m->mask;
    while (m->slots[pos]) {
        long idx = m->slots[pos] - 1;
        if (strcmp(m->keys[idx], key) == 0) {
            m->vals[idx] = val;
            return;
        }
        pos = (pos + 1) & m->mask;
    }
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 16;
        m->keys = xrealloc(m->keys, m->cap * sizeof *m->keys);
        m->vals = xrealloc(m->vals, m->cap * sizeof *m->vals);
    }
    m->keys[m->n] = xstrdup(key);
    m->vals[m->n] = val;
    m->slots[pos] = (long)(m->n + 1);
    m->n++;
}

/* ---- path and file helpers ---- */
static int path_exists(const char *p) { return wc3_is_file(p) || wc3_is_dir(p); }

static int path_is_symlink(const char *p)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}

static void path_dirname(const char *p, char *out, size_t cap)
{
    const char *s = strrchr(p, '/');
#if defined(_WIN32)
    const char *q = strrchr(p, '\\');
    if (q && (!s || q > s)) s = q;
#endif
    if (!s) {
        snprintf(out, cap, ".");
    } else if (s == p) {
        snprintf(out, cap, "/");
    } else {
        size_t n = (size_t)(s - p);
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = 0;
    }
}

static char *path_join_dup(const char *a, const char *b)
{
    char out[PP_PATH];
    if (wc3_path_join(a, b, out, sizeof out) != 0)
        failf("path too long: %s / %s", a, b);
    return xstrdup(out);
}

static int path_is_abs(const char *p)
{
    if (!p || !*p) return 0;
    if (p[0] == '/' || p[0] == '\\') return 1;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') return 1;
    return 0;
}

/* Mirrors pathlib's `parent / child`: an absolute child replaces the parent. */
static char *path_join_base_dup(const char *parent, const char *child)
{
    if (path_is_abs(child)) return xstrdup(child);
    return path_join_dup(parent, child);
}

static char *path_resolve_dup(const char *input, const char *what)
{
    char out[PP_PATH];
    if (wc3_path_resolve(input, out, sizeof out) != 0)
        failf("%s: cannot resolve path: %s", what, input);
    return xstrdup(out);
}

static int list_dir_names(const char *dir, StrVec *out)
{
    sv_init(out);
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    char pat[PP_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (snprintf(pat, sizeof pat, "%s/*", dir) >= (int)sizeof pat) return -1;
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            continue;
        sv_push(out, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 0;
#else
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d) return -1;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        sv_push(out, de->d_name);
    }
    closedir(d);
    return 0;
#endif
}

static int write_bytes(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb"), *out;
    char buf[1 << 16];
    size_t n;
    if (!in) return -1;
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return -1;
        }
    }
    if (ferror(in)) {
        fclose(in);
        fclose(out);
        return -1;
    }
    fclose(in);
    return fclose(out) == 0 ? 0 : -1;
}

static int hardlink_or_copy(const char *src, const char *dst)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (CreateHardLinkA(dst, src, NULL)) return 0;
#else
    if (link(src, dst) == 0) return 0;
#endif
    return copy_file(src, dst);
}

static int move_replace(const char *src, const char *dst)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    return MoveFileExA(src, dst, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(src, dst);
#endif
}

static int rmdir_quiet(const char *path)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    return RemoveDirectoryA(path) ? 0 : -1;
#else
    return rmdir(path);
#endif
}

static char *read_file_req(const char *path, size_t *len, const char *what)
{
    size_t n = 0;
    char *data = wc3_read_file(path, &n);
    if (!data) failf("%s: cannot read %s", what, path);
    if (len) *len = n;
    return data;
}
/* ---- JSON value helpers ---- */
static int jv_truthy(const Jv *v)
{
    if (!v) return 0;
    switch (v->type) {
    case JV_NULL: return 0;
    case JV_BOOL: return v->boolean;
    case JV_INT: return v->integer != 0;
    case JV_DOUBLE: return v->dbl != 0.0;
    case JV_STR: return v->len != 0;
    case JV_ARR: return v->n != 0;
    case JV_OBJ: return v->on != 0;
    }
    return 0;
}

static int is_schema2(const Jv *v)
{
    if (!v) return 0;
    if (v->type == JV_INT) return v->integer == 2;
    if (v->type == JV_DOUBLE) return v->dbl == 2.0;
    return 0;
}

static char *fmt_double(double d)
{
    char num[64];
    int p;
    for (p = 1; p <= 17; p++) {
        char *end = NULL;
        snprintf(num, sizeof num, "%.*g", p, d);
        if (strtod(num, &end) == d && end && *end == 0) break;
    }
    if (!strchr(num, '.') && !strchr(num, 'e') && !strchr(num, 'E') &&
        strcmp(num, "nan") != 0 && strcmp(num, "inf") != 0 &&
        strcmp(num, "-inf") != 0) {
        size_t n = strlen(num);
        if (n + 2 < sizeof num) {
            num[n] = '.';
            num[n + 1] = '0';
            num[n + 2] = 0;
        }
    }
    return xstrdup(num);
}

static char *py_repr(const Jv *v);

static char *py_str(const Jv *v)
{
    if (!v) return xstrdup("None");
    switch (v->type) {
    case JV_NULL: return xstrdup("None");
    case JV_BOOL: return xstrdup(v->boolean ? "True" : "False");
    case JV_INT: return xfmta("%lld", v->integer);
    case JV_DOUBLE: return fmt_double(v->dbl);
    case JV_STR: return xstrdup(v->str);
    default: return py_repr(v);
    }
}

static char *py_repr(const Jv *v)
{
    if (!v) return xstrdup("None");
    switch (v->type) {
    case JV_NULL: return xstrdup("None");
    case JV_BOOL: return xstrdup(v->boolean ? "True" : "False");
    case JV_INT: return xfmta("%lld", v->integer);
    case JV_DOUBLE: return fmt_double(v->dbl);
    case JV_STR: {
        Sb b;
        size_t i;
        int has_sq = 0, has_dq = 0;
        for (i = 0; i < v->len; i++) {
            if (v->str[i] == '\'') has_sq = 1;
            else if (v->str[i] == '"') has_dq = 1;
        }
        char quote = (has_sq && !has_dq) ? '"' : '\'';
        sb_init(&b);
        sb_addc(&b, quote);
        for (i = 0; i < v->len; i++) {
            unsigned char c = (unsigned char)v->str[i];
            if (c == '\\' || c == (unsigned char)quote) {
                sb_addc(&b, '\\');
                sb_addc(&b, (char)c);
            } else if (c == '\n') sb_adds(&b, "\\n");
            else if (c == '\r') sb_adds(&b, "\\r");
            else if (c == '\t') sb_adds(&b, "\\t");
            else if (c < 0x20 || c == 0x7f) sb_addf(&b, "\\x%02x", c);
            else sb_addc(&b, (char)c);
        }
        sb_addc(&b, quote);
        return b.d;
    }
    case JV_ARR: {
        Sb b;
        size_t i;
        sb_init(&b);
        sb_addc(&b, '[');
        for (i = 0; i < v->n; i++) {
            char *r = py_repr(v->items[i]);
            if (i) sb_adds(&b, ", ");
            sb_adds(&b, r);
            free(r);
        }
        sb_addc(&b, ']');
        return b.d;
    }
    case JV_OBJ: {
        Sb b;
        size_t i;
        sb_init(&b);
        sb_addc(&b, '{');
        for (i = 0; i < v->on; i++) {
            Jv kt;
            char *kr, *vr;
            memset(&kt, 0, sizeof kt);
            kt.type = JV_STR;
            kt.str = v->keys[i];
            kt.len = strlen(v->keys[i]);
            kr = py_repr(&kt);
            vr = py_repr(v->vals[i]);
            if (i) sb_adds(&b, ", ");
            sb_adds(&b, kr);
            sb_adds(&b, ": ");
            sb_adds(&b, vr);
            free(kr);
            free(vr);
        }
        sb_addc(&b, '}');
        return b.d;
    }
    }
    return jv_dump(v, -1, 0);
}

static int is_hex_ascii(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int jv_equal(const Jv *a, const Jv *b)
{
    size_t i;
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->type == JV_INT && b->type == JV_DOUBLE)
        return (double)a->integer == b->dbl;
    if (a->type == JV_DOUBLE && b->type == JV_INT)
        return a->dbl == (double)b->integer;
    if (a->type != b->type) return 0;
    switch (a->type) {
    case JV_NULL: return 1;
    case JV_BOOL: return a->boolean == b->boolean;
    case JV_INT: return a->integer == b->integer;
    case JV_DOUBLE: return a->dbl == b->dbl;
    case JV_STR:
        return a->len == b->len && memcmp(a->str, b->str, a->len) == 0;
    case JV_ARR:
        if (a->n != b->n) return 0;
        for (i = 0; i < a->n; i++)
            if (!jv_equal(a->items[i], b->items[i])) return 0;
        return 1;
    case JV_OBJ:
        if (a->on != b->on) return 0;
        for (i = 0; i < a->on; i++) {
            const Jv *bv = jv_get(b, a->keys[i]);
            if (!bv || !jv_equal(a->vals[i], bv)) return 0;
        }
        return 1;
    }
    return 0;
}

static long long as_int_jv(const Jv *v, const char *what)
{
    if (v && v->type == JV_BOOL) failf("%s must be an integer", what);
    if (v && v->type == JV_INT) return v->integer;
    if (v && v->type == JV_DOUBLE) return (long long)v->dbl;
    if (v && v->type == JV_STR) {
        const char *s = v->str;
        char *end = NULL;
        long long val;
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) failf("%s must be an integer, got %s", what, py_repr(v));
        errno = 0;
        val = strtoll(s, &end, 10);
        if (errno != 0 || end == s)
            failf("%s must be an integer, got %s", what, py_repr(v));
        while (*end && isspace((unsigned char)*end)) end++;
        if (*end) failf("%s must be an integer, got %s", what, py_repr(v));
        return val;
    }
    if (!v) failf("%s must be an integer, got None", what);
    failf("%s must be an integer, got %s", what, py_repr(v));
    return 0;
}

static StrVec parse_str_list_strict(const Jv *v, const char *what)
{
    StrVec out;
    size_t i;
    sv_init(&out);
    if (!v || v->type != JV_ARR) failf("%s must be a list of strings", what);
    for (i = 0; i < v->n; i++) {
        const Jv *it = v->items[i];
        if (!it || it->type != JV_STR)
            failf("%s must be a list of strings", what);
        sv_push(&out, it->str);
    }
    return out;
}

static StrVec parse_str_list_nullable(const Jv *v, const char *what)
{
    StrVec out;
    sv_init(&out);
    if (!v || v->type == JV_NULL) return out;
    if (v->type != JV_ARR) failf("%s must be a list of strings", what);
    {
        size_t i;
        for (i = 0; i < v->n; i++) {
            const Jv *it = v->items[i];
            if (!it || it->type != JV_STR)
                failf("%s must be a list of strings", what);
            sv_push(&out, it->str);
        }
    }
    return out;
}

static int parse_bool_strict(const Jv *v, const char *what)
{
    if (!v || v->type != JV_BOOL) failf("%s must be a boolean", what);
    return v->boolean;
}

static char *norm_func_str(const char *value)
{
    const char *s = value;
    size_t len;
    char *buf, *out;
    size_t i, o = 0;
    while (*s && isspace((unsigned char)*s)) s++;
    len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    buf = xstrndup(s, len);
    if (strncmp(buf, "L_", 2) == 0) memmove(buf, buf + 2, strlen(buf + 2) + 1);
    if (strncmp(buf, "0x", 2) == 0 || strncmp(buf, "0X", 2) == 0)
        memmove(buf, buf + 2, strlen(buf + 2) + 1);
    if (!buf[0]) failf("invalid function VA/name: '%s'", value);
    for (i = 0; buf[i]; i++)
        if (!is_hex_ascii((unsigned char)buf[i]))
            failf("invalid function VA/name: '%s'", value);
    out = xmalloc(strlen(buf) + 3);
    out[o++] = 'L';
    out[o++] = '_';
    for (i = 0; buf[i]; i++) out[o++] = (char)toupper((unsigned char)buf[i]);
    out[o] = 0;
    free(buf);
    return out;
}

static char *norm_func_jv(const Jv *v)
{
    if (!v) failf("invalid function VA/name: None");
    if (v->type == JV_INT) {
        char tmp[64];
        snprintf(tmp, sizeof tmp, "%llX", (unsigned long long)v->integer);
        return norm_func_str(tmp);
    }
    if (v->type == JV_STR) return norm_func_str(v->str);
    {
        char *r = py_repr(v);
        failf("invalid function VA/name: %s", r);
        return NULL;
    }
}

/* ---- output directory retirement ---- */
static void rename_stale_dir(const char *path)
{
    char stamp[64], parent[PP_PATH], base[PP_PATH];
    char candidate[PP_PATH];
    time_t now = time(NULL);
    struct tm tmv;
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv);
    path_dirname(path, parent, sizeof parent);
    snprintf(base, sizeof base, "%s", wc3_path_basename(path));
    snprintf(candidate, sizeof candidate, "%s/%s.stale-%s", parent, base, stamp);
    {
        int suffix = 0;
        while (path_exists(candidate)) {
            suffix++;
            snprintf(candidate, sizeof candidate, "%s/%s.stale-%s-%d",
                     parent, base, stamp, suffix);
        }
    }
    if (move_replace(path, candidate) != 0)
        fprintf(stderr, "patch_pipeline: warning: could not retire %s: %s\n",
                path, strerror(errno));
}

static void prune_stale_siblings(const char *path)
{
    char parent[PP_PATH], prefix[PP_PATH];
    StrVec entries;
    size_t i;
    path_dirname(path, parent, sizeof parent);
    snprintf(prefix, sizeof prefix, "%s.stale-", wc3_path_basename(path));
    if (list_dir_names(parent, &entries) != 0) return;
    for (i = 0; i < entries.n; i++) {
        char candidate[PP_PATH];
        if (strncmp(entries.v[i], prefix, strlen(prefix)) != 0) continue;
        snprintf(candidate, sizeof candidate, "%s/%s", parent, entries.v[i]);
        if (strcmp(candidate, path) == 0 || path_is_symlink(candidate) ||
            !wc3_is_dir(candidate))
            continue;
        if (wc3_remove_tree(candidate) != 0)
            fprintf(stderr, "patch_pipeline: warning: could not remove %s: %s\n",
                    candidate, strerror(errno));
    }
    sv_free(&entries);
}

static int keep_stale_env(void)
{
    const char *e = getenv("WC3_KEEP_STALE_OVERLAY");
    char buf[32];
    size_t n;
    if (!e) return 0;
    while (*e && isspace((unsigned char)*e)) e++;
    n = strlen(e);
    while (n > 0 && isspace((unsigned char)e[n - 1])) n--;
    if (n >= sizeof buf) n = sizeof buf - 1;
    {
        size_t i;
        for (i = 0; i < n; i++) buf[i] = (char)tolower((unsigned char)e[i]);
        buf[n] = 0;
    }
    return strcmp(buf, "1") == 0 || strcmp(buf, "true") == 0 ||
           strcmp(buf, "yes") == 0 || strcmp(buf, "on") == 0;
}

static void retire_dir(const char *path, int keep)
{
    if (!path_exists(path)) return;
    if (path_is_symlink(path) || !wc3_is_dir(path)) {
        wc3_unlink(path);
        return;
    }
    prune_stale_siblings(path);
    if (keep || keep_stale_env()) {
        rename_stale_dir(path);
        return;
    }
    if (wc3_remove_tree(path) == 0) return;
    fprintf(stderr,
            "patch_pipeline: warning: could not delete %s: %s; "
            "retiring it instead\n", path, strerror(errno));
    rename_stale_dir(path);
}

/* ---- pipeline data structures ---- */
typedef struct {
    char *module, *kind, *func, *chunk;
} IndexEntry;

typedef struct {
    IndexEntry *e;
    size_t n, cap;
    long *slots;
    size_t mask;
} IndexMap;

typedef struct {
    char *func;
    long sites;
    StrVec profiles;
    char *module; /* NULL */
    char *kind;   /* NULL */
    char *why;
} Target;

typedef struct {
    char *id;
    int has_rev;
    long rev;
    long order;
    char *kind, *mode, *scope, *engine;
    char *module; /* NULL */
    StrVec profiles, after;
    Target *targets;
    size_t ntargets, tcap;
    const Jv *expect_sites; /* borrowed or NULL */
    Smap params;
    StrVec args, first_args, other_args, inputs_args, outputs;
    const Jv *assertions; /* borrowed or NULL */
    StrVec coverage;
    char *coverage_mode;
    char *output_layout;
    char *manifest_path;
    char manifest_sha[65];
    int enabled;
} Patch;

typedef struct {
    Patch *v;
    size_t n, cap;
} PatchVec;

static void pv_push(PatchVec *pv, Patch p)
{
    if (pv->n == pv->cap) {
        pv->cap = pv->cap ? pv->cap * 2 : 16;
        pv->v = xrealloc(pv->v, pv->cap * sizeof *pv->v);
    }
    pv->v[pv->n++] = p;
}

static void index_init(IndexMap *m)
{
    m->e = NULL;
    m->n = m->cap = 0;
    m->mask = 63;
    m->slots = xmalloc((m->mask + 1) * sizeof *m->slots);
    memset(m->slots, 0, (m->mask + 1) * sizeof *m->slots);
}

static size_t hash_tuple(const char *a, const char *b, const char *c)
{
    size_t h = 1469598103934665603ULL;
    const char *parts[3];
    int k;
    parts[0] = a;
    parts[1] = b;
    parts[2] = c;
    for (k = 0; k < 3; k++) {
        const char *s = parts[k];
        while (*s) {
            h ^= (unsigned char)*s++;
            h *= 1099511628211ULL;
        }
        h ^= 0xff;
        h *= 1099511628211ULL;
    }
    return h;
}

static void index_rehash(IndexMap *m)
{
    size_t old = m->mask + 1, i;
    long *olds = m->slots;
    m->mask = old * 2 - 1;
    m->slots = xmalloc((m->mask + 1) * sizeof *m->slots);
    memset(m->slots, 0, (m->mask + 1) * sizeof *m->slots);
    for (i = 0; i < old; i++) {
        if (olds[i]) {
            long idx = olds[i] - 1;
            IndexEntry *e = &m->e[idx];
            size_t pos = hash_tuple(e->module, e->kind, e->func) & m->mask;
            while (m->slots[pos]) pos = (pos + 1) & m->mask;
            m->slots[pos] = (long)(idx + 1);
        }
    }
    free(olds);
}

static long index_find(const IndexMap *m, const char *module,
                       const char *kind, const char *func)
{
    size_t pos = hash_tuple(module, kind, func) & m->mask;
    while (m->slots[pos]) {
        long idx = m->slots[pos] - 1;
        IndexEntry *e = &m->e[idx];
        if (strcmp(e->module, module) == 0 && strcmp(e->kind, kind) == 0 &&
            strcmp(e->func, func) == 0)
            return idx;
        pos = (pos + 1) & m->mask;
    }
    return -1;
}

/* Adds a new entry (caller has checked for duplicates). */
static long index_add(IndexMap *m, const char *module, const char *kind,
                      const char *func, const char *chunk)
{
    size_t pos;
    if ((m->n + 1) * 2 > m->mask + 1) index_rehash(m);
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 256;
        m->e = xrealloc(m->e, m->cap * sizeof *m->e);
    }
    pos = hash_tuple(module, kind, func) & m->mask;
    while (m->slots[pos]) pos = (pos + 1) & m->mask;
    m->e[m->n].module = xstrdup(module);
    m->e[m->n].kind = xstrdup(kind);
    m->e[m->n].func = xstrdup(func);
    m->e[m->n].chunk = xstrdup(chunk);
    m->slots[pos] = (long)(m->n + 1);
    return (long)m->n++;
}
/* ---- manifest loading ---- */
static Jv *load_json_doc(const char *path, char **raw_out, size_t *raw_len)
{
    size_t len = 0;
    char *raw;
    Jv *data;
    if (!wc3_is_file(path)) failf("manifest does not exist: %s", path);
    raw = wc3_read_file(path, &len);
    if (!raw) failf("%s: cannot read manifest", path);
    {
        char ebuf[512];
        data = jv_parse(raw, len, ebuf, sizeof ebuf);
        if (!data) failf("%s: invalid JSON: %s", path, ebuf);
    }
    if (!data || data->type != JV_OBJ)
        failf("%s: expected a JSON object", path);
    if (raw_out) *raw_out = raw;
    else free(raw);
    if (raw_len) *raw_len = len;
    return data;
}

static void sha256_bytes_hex(const void *data, size_t len, char out[65])
{
    sha256_ctx ctx;
    unsigned char digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
}

static void sha256_file_req(const char *path, char out[65], const char *what)
{
    if (sha256_file(path, out) != 0) failf("%s: cannot hash %s", what, path);
}

static const Jv *get_nullable_field(const Jv *item, const char *key)
{
    const Jv *v = jv_get(item, key);
    if (v && v->type == JV_NULL) return NULL;
    return v;
}

static Patch patch_object(const Jv *item, const char *path,
                          const char *digest, int enabled)
{
    Patch p;
    char what[512];
    const Jv *v, *schema, *pid, *engine, *kindv, *modev, *scopev, *command;
    const Jv *args, *first, *other, *inputs_args, *outputs, *params_raw;
    const Jv *targets_raw, *assertions_raw, *coverage_raw, *modulev, *revv;
    char *kind, *mode, *scope;
    memset(&p, 0, sizeof p);
    smap_init(&p.params);
    sv_init(&p.profiles);
    sv_init(&p.after);
    sv_init(&p.args);
    sv_init(&p.first_args);
    sv_init(&p.other_args);
    sv_init(&p.inputs_args);
    sv_init(&p.outputs);
    sv_init(&p.coverage);
    if (!item || item->type != JV_OBJ)
        failf("%s: stage is not an object", path);
    schema = jv_get(item, "schema");
    if (schema && schema->type != JV_NULL && !is_schema2(schema))
        failf("%s: expected schema %d", path, SCHEMA);
    pid = jv_get(item, "id");
    if (!pid || pid->type != JV_STR || !pid->str[0])
        failf("%s: stage id is missing", path);
    engine = jv_get(item, "engine");
    if (!engine || engine->type != JV_STR || !engine->str[0])
        failf("%s: %s: engine is missing", path, pid->str);
    kindv = jv_get(item, "kind");
    if (!kindv) kind = xstrdup("transform");
    else if (kindv->type != JV_STR) {
        char *r = py_repr(kindv);
        failf("%s: %s: unknown kind %s", path, pid->str, r);
        kind = NULL;
    } else kind = xstrdup(kindv->str);
    if (strcmp(kind, "transform") != 0 && strcmp(kind, "gate") != 0 &&
        strcmp(kind, "prepare") != 0 && strcmp(kind, "data") != 0 &&
        strcmp(kind, "link") != 0) {
        char *r = kindv->type == JV_STR ? py_repr(kindv) : py_str(kindv);
        failf("%s: %s: unknown kind %s", path, pid->str, r);
    }
    {
        int is_once_kind = strcmp(kind, "gate") == 0 ||
                           strcmp(kind, "prepare") == 0 ||
                           strcmp(kind, "data") == 0 ||
                           strcmp(kind, "link") == 0;
        modev = jv_get(item, "mode");
        if (!modev || modev->type == JV_NULL)
            mode = xstrdup(is_once_kind ? "once" : "per_chunk");
        else if (modev->type == JV_STR) mode = xstrdup(modev->str);
        else {
            char *r = py_repr(modev);
            failf("%s: %s: unknown mode %s", path, pid->str, r);
            mode = NULL;
        }
        if (strcmp(mode, "per_chunk") != 0 && strcmp(mode, "batch") != 0 &&
            strcmp(mode, "once") != 0) {
            char *r = py_repr(modev);
            failf("%s: %s: unknown mode %s", path, pid->str, r);
        }
        scopev = jv_get(item, "scope");
        if (!scopev || scopev->type == JV_NULL)
            scope = xstrdup(is_once_kind ? "once" : "targets");
        else if (scopev->type == JV_STR) scope = xstrdup(scopev->str);
        else {
            char *r = py_repr(scopev);
            failf("%s: %s: unknown scope %s", path, pid->str, r);
            scope = NULL;
        }
        if (strcmp(scope, "targets") != 0 && strcmp(scope, "all") != 0 &&
            strcmp(scope, "once") != 0) {
            char *r = py_repr(scopev);
            failf("%s: %s: unknown scope %s", path, pid->str, r);
        }
        if (strcmp(kind, "transform") == 0) {
            if (strcmp(mode, "per_chunk") != 0 && strcmp(mode, "batch") != 0)
                failf("%s: %s: transform needs per_chunk or batch", path, pid->str);
            if (strcmp(scope, "targets") != 0 && strcmp(scope, "all") != 0)
                failf("%s: %s: transform needs targets or all scope", path, pid->str);
        } else {
            if (strcmp(mode, "once") != 0 ||
                (strcmp(scope, "once") != 0 && strcmp(scope, "all") != 0))
                failf("%s: %s: %s stage runs once", path, pid->str, kind);
        }
    }
    command = jv_get(item, "command");
    if (!command || command->type != JV_OBJ)
        failf("%s: %s: command is missing", path, pid->str);
    args = jv_get(command, "args");
    snprintf(what, sizeof what, "%s: %s: command.args must be strings",
             path, pid->str);
    p.args = parse_str_list_strict(args, what);
    first = jv_get(command, "first_chunk_args");
    snprintf(what, sizeof what, "%s: %s: first_chunk_args must be strings",
             path, pid->str);
    if (!first) sv_init(&p.first_args);
    else p.first_args = parse_str_list_strict(first, what);
    other = jv_get(command, "other_chunk_args");
    snprintf(what, sizeof what, "%s: %s: other_chunk_args must be strings",
             path, pid->str);
    if (!other) sv_init(&p.other_args);
    else p.other_args = parse_str_list_strict(other, what);
    if (strcmp(mode, "per_chunk") != 0 &&
        (p.first_args.n || p.other_args.n))
        failf("%s: %s: chunk-specific args require per_chunk", path, pid->str);
    inputs_args = jv_get(command, "inputs_args");
    snprintf(what, sizeof what, "%s: %s: command.inputs_args must be strings",
             path, pid->str);
    if (!inputs_args) sv_init(&p.inputs_args);
    else p.inputs_args = parse_str_list_strict(inputs_args, what);
    if (p.inputs_args.n && strcmp(mode, "once") != 0)
        failf("%s: %s: inputs_args require once mode", path, pid->str);
    outputs = jv_get(command, "outputs");
    snprintf(what, sizeof what, "%s: %s: command.outputs must be strings",
             path, pid->str);
    if (!outputs) sv_init(&p.outputs);
    else p.outputs = parse_str_list_strict(outputs, what);
    if (strcmp(kind, "prepare") == 0 && p.outputs.n == 0)
        failf("%s: %s: prepare stage needs command.outputs", path, pid->str);
    params_raw = jv_get(item, "params");
    if (!params_raw) {
        /* default empty object */
    } else if (params_raw->type != JV_OBJ) {
        failf("%s: %s: params must be an object", path, pid->str);
    } else {
        size_t i;
        for (i = 0; i < params_raw->on; i++) {
            char *val = py_str(params_raw->vals[i]);
            smap_set(&p.params, params_raw->keys[i], val);
            free(val);
        }
    }
    targets_raw = jv_get(item, "targets");
    if (!targets_raw) {
        /* default empty list */
    } else if (targets_raw->type != JV_ARR) {
        failf("%s: %s: targets must be a list", path, pid->str);
    } else {
        size_t i;
        for (i = 0; i < targets_raw->n; i++) {
            const Jv *tr = targets_raw->items[i];
            const Jv *f, *sitesv, *profv;
            Target t;
            memset(&t, 0, sizeof t);
            if (!tr || tr->type != JV_OBJ)
                failf("%s: %s: target is not an object", path, pid->str);
            f = jv_get(tr, "function");
            if (!f)
                failf("%s: %s: target has no function", path, pid->str);
            snprintf(what, sizeof what, "%s: %s: target sites", path, pid->str);
            sitesv = jv_get(tr, "sites");
            if (!sitesv) t.sites = 1;
            else t.sites = (long)as_int_jv(sitesv, what);
            if (t.sites <= 0)
                failf("%s: %s: target sites must be positive", path, pid->str);
            t.func = norm_func_jv(f);
            {
                const Jv *mv = get_nullable_field(tr, "module");
                const Jv *kv = get_nullable_field(tr, "kind");
                const Jv *pv2 = jv_get(tr, "profiles");
                const Jv *wv = jv_get(tr, "why");
                if (mv && mv->type != JV_STR)
                    failf("%s: %s: target module must be string", path, pid->str);
                if (kv && kv->type != JV_STR)
                    failf("%s: %s: target kind must be string", path, pid->str);
                t.module = mv ? xstrdup(mv->str) : NULL;
                t.kind = kv ? xstrdup(kv->str) : NULL;
                snprintf(what, sizeof what, "%s: %s: target profiles",
                         path, pid->str);
                profv = pv2;
                t.profiles = parse_str_list_nullable(profv, what);
                t.why = wv ? py_str(wv) : xstrdup("");
            }
            if (p.ntargets == p.tcap) {
                p.tcap = p.tcap ? p.tcap * 2 : 8;
                p.targets = xrealloc(p.targets, p.tcap * sizeof *p.targets);
            }
            p.targets[p.ntargets++] = t;
        }
    }
    if (strcmp(scope, "targets") == 0 && p.ntargets == 0)
        failf("%s: %s: targets scope requires targets", path, pid->str);
    if (strcmp(scope, "all") == 0 && p.ntargets > 0)
        failf("%s: %s: all scope cannot carry targets; use assertions for "
              "expected counts", path, pid->str);
    v = jv_get(item, "expect_sites");
    if (v && v->type != JV_NULL) {
        if (v->type != JV_INT && v->type != JV_BOOL && v->type != JV_OBJ)
            failf("%s: %s: expect_sites must be int or object", path, pid->str);
        p.expect_sites = v;
    }
    assertions_raw = jv_get(item, "assertions");
    if (!assertions_raw) {
        p.assertions = NULL;
    } else {
        if (assertions_raw->type != JV_ARR)
            failf("%s: %s: assertions must be objects", path, pid->str);
        {
            size_t i;
            for (i = 0; i < assertions_raw->n; i++)
                if (!assertions_raw->items[i] ||
                    assertions_raw->items[i]->type != JV_OBJ)
                    failf("%s: %s: assertions must be objects", path, pid->str);
        }
        p.assertions = assertions_raw;
    }
    coverage_raw = jv_get(item, "coverage");
    if (!coverage_raw) {
        p.coverage_mode = xstrdup("args");
    } else if (coverage_raw->type == JV_ARR) {
        snprintf(what, sizeof what, "%s: %s: coverage", path, pid->str);
        p.coverage = parse_str_list_nullable(coverage_raw, what);
        p.coverage_mode = xstrdup("args");
    } else if (coverage_raw->type == JV_OBJ) {
        const Jv *cargs = jv_get(coverage_raw, "args");
        const Jv *creports = jv_get(coverage_raw, "reports");
        snprintf(what, sizeof what, "%s: %s: coverage.args", path, pid->str);
        p.coverage = parse_str_list_nullable(cargs, what);
        if (!creports) p.coverage_mode = xstrdup("args");
        else if (creports->type == JV_STR &&
                 (strcmp(creports->str, "args") == 0 ||
                  strcmp(creports->str, "manifest") == 0))
            p.coverage_mode = xstrdup(creports->str);
        else
            failf("%s: %s: coverage.reports must be args or manifest",
                  path, pid->str);
    } else {
        failf("%s: %s: coverage must be a list or object", path, pid->str);
    }
    v = jv_get(item, "output_layout");
    if (!v) p.output_layout = xstrdup("preserve");
    else if (v->type == JV_STR &&
             (strcmp(v->str, "preserve") == 0 || strcmp(v->str, "flat") == 0))
        p.output_layout = xstrdup(v->str);
    else {
        char *r = py_repr(v);
        failf("%s: %s: unknown output_layout %s", path, pid->str, r);
        p.output_layout = NULL;
    }
    modulev = get_nullable_field(item, "module");
    if (modulev && modulev->type != JV_STR)
        failf("%s: %s: module must be string", path, pid->str);
    p.module = modulev ? xstrdup(modulev->str) : NULL;
    revv = jv_get(item, "rev");
    if (revv && revv->type != JV_NULL) {
        snprintf(what, sizeof what, "%s: %s: rev", path, pid->str);
        p.rev = (long)as_int_jv(revv, what);
        p.has_rev = 1;
    }
    {
        const Jv *ordv = jv_get(item, "order");
        if (!ordv) p.order = 1000;
        else {
            snprintf(what, sizeof what, "%s: %s: order", path, pid->str);
            p.order = (long)as_int_jv(ordv, what);
        }
    }
    p.id = xstrdup(pid->str);
    p.kind = kind;
    p.mode = mode;
    p.scope = scope;
    p.engine = xstrdup(engine->str);
    snprintf(what, sizeof what, "%s: %s: profiles", path, pid->str);
    p.profiles = parse_str_list_nullable(jv_get(item, "profiles"), what);
    snprintf(what, sizeof what, "%s: %s: after", path, pid->str);
    p.after = parse_str_list_nullable(jv_get(item, "after"), what);
    p.manifest_path = xstrdup(path);
    snprintf(p.manifest_sha, sizeof p.manifest_sha, "%s", digest);
    p.enabled = enabled;
    return p;
}

static PatchVec load_manifest_files(const StrVec *paths)
{
    PatchVec out;
    StrVec seen;
    size_t pi;
    memset(&out, 0, sizeof out);
    sv_init(&seen);
    for (pi = 0; pi < paths->n; pi++) {
        const char *path = paths->v[pi];
        char *raw = NULL;
        size_t rawlen = 0;
        Jv *data = load_json_doc(path, &raw, &rawlen);
        const Jv *items;
        char digest[65];
        if (!is_schema2(jv_get(data, "schema")))
            failf("%s: expected schema %d", path, SCHEMA);
        sha256_bytes_hex(raw, rawlen, digest);
        items = jv_get(data, "patches");
        if (items && items->type != JV_NULL) {
            size_t i;
            if (items->type != JV_ARR || items->n == 0)
                failf("%s: no stages", path);
            for (i = 0; i < items->n; i++) {
                Patch p = patch_object(items->items[i], path, digest, 1);
                if (sv_contains(&seen, p.id))
                    failf("duplicate stage id: %s", p.id);
                sv_push(&seen, p.id);
                pv_push(&out, p);
            }
        } else {
            Patch p = patch_object(data, path, digest, 1);
            if (sv_contains(&seen, p.id))
                failf("duplicate stage id: %s", p.id);
            sv_push(&seen, p.id);
            pv_push(&out, p);
        }
    }
    sv_free(&seen);
    return out;
}

static PatchVec load_registry(const char *path, char out_sha[65], Jv **data_out)
{
    char *raw = NULL;
    size_t rawlen = 0;
    Jv *data = load_json_doc(path, &raw, &rawlen);
    const Jv *stages;
    PatchVec out;
    StrVec seen;
    char parent[PP_PATH];
    size_t i;
    memset(&out, 0, sizeof out);
    sv_init(&seen);
    if (!is_schema2(jv_get(data, "schema")))
        failf("%s: expected schema %d", path, SCHEMA);
    sha256_bytes_hex(raw, rawlen, out_sha);
    stages = jv_get(data, "stages");
    if (!stages || stages->type != JV_ARR || stages->n == 0)
        failf("%s: registry has no stages", path);
    path_dirname(path, parent, sizeof parent);
    for (i = 0; i < stages->n; i++) {
        const Jv *item = stages->items[i];
        char *manifest = NULL;
        int enabled = 1;
        const Jv *inline_item = NULL;
        if (item && item->type == JV_STR) {
            manifest = path_join_base_dup(parent, item->str);
        } else if (item && item->type == JV_OBJ) {
            const Jv *mv = jv_get(item, "manifest");
            if (mv) {
                char *ms = py_str(mv);
                manifest = path_join_base_dup(parent, ms);
                free(ms);
                {
                    const Jv *ev = jv_get(item, "enabled");
                    char what[512];
                    snprintf(what, sizeof what, "%s: stage enabled", path);
                    enabled = ev ? parse_bool_strict(ev, what) : 1;
                }
            } else if (jv_get(item, "id")) {
                manifest = xstrdup(path);
                {
                    const Jv *ev = jv_get(item, "enabled");
                    char what[512];
                    snprintf(what, sizeof what, "%s: stage enabled", path);
                    enabled = ev ? parse_bool_strict(ev, what) : 1;
                }
                inline_item = item;
            } else {
                failf("%s: stage needs manifest or id", path);
            }
        } else {
            failf("%s: stage entry is not an object", path);
        }
        if (inline_item) {
            char digest[65];
            Patch p;
            jv_canonical_sha256(inline_item, digest);
            p = patch_object(inline_item, path, digest, enabled);
            if (sv_contains(&seen, p.id)) failf("duplicate stage id: %s", p.id);
            sv_push(&seen, p.id);
            pv_push(&out, p);
            free(manifest);
            continue;
        }
        {
            char *mraw = NULL;
            size_t mlen = 0;
            Jv *fdata = load_json_doc(manifest, &mraw, &mlen);
            const Jv *items;
            char digest[65];
            if (!is_schema2(jv_get(fdata, "schema")))
                failf("%s: expected schema %d", manifest, SCHEMA);
            sha256_bytes_hex(mraw, mlen, digest);
            items = jv_get(fdata, "patches");
            if (items && items->type != JV_NULL) {
                size_t k;
                if (items->type != JV_ARR || items->n == 0)
                    failf("%s: no stages", manifest);
                for (k = 0; k < items->n; k++) {
                    Patch p = patch_object(items->items[k], manifest,
                                           digest, enabled);
                    if (sv_contains(&seen, p.id))
                        failf("duplicate stage id: %s", p.id);
                    sv_push(&seen, p.id);
                    pv_push(&out, p);
                }
            } else {
                Patch p = patch_object(fdata, manifest, digest, enabled);
                if (sv_contains(&seen, p.id))
                    failf("duplicate stage id: %s", p.id);
                sv_push(&seen, p.id);
                pv_push(&out, p);
            }
        }
        free(manifest);
    }
    sv_free(&seen);
    if (data_out) *data_out = data;
    return out;
}

/* ---- stage selection and params ---- */
typedef struct {
    Patch **v;
    size_t n, cap;
} PatchPtrVec;

static void ppv_push(PatchPtrVec *pv, Patch *p)
{
    if (pv->n == pv->cap) {
        pv->cap = pv->cap ? pv->cap * 2 : 16;
        pv->v = xrealloc(pv->v, pv->cap * sizeof *pv->v);
    }
    pv->v[pv->n++] = p;
}

static Patch *patch_by_id(PatchVec *patches, const char *id)
{
    size_t i;
    for (i = 0; i < patches->n; i++)
        if (strcmp(patches->v[i].id, id) == 0) return &patches->v[i];
    return NULL;
}

static void select_patches(PatchVec *patches, const StrVec *ids, int select_all,
                           int include_disabled, PatchPtrVec *ordered_out,
                           StrVec *external_out)
{
    PatchPtrVec selected, ordered;
    StrVec selected_ids, ext, cycle;
    size_t i, j;
    memset(&selected, 0, sizeof selected);
    memset(&ordered, 0, sizeof ordered);
    sv_init(&selected_ids);
    sv_init(&ext);
    sv_init(&cycle);
    if (select_all && ids->n)
        failf("use either --all or --patch, not both");
    if (!select_all && ids->n == 0)
        failf("select stages with --patch ID or --all");
    if (select_all) {
        for (i = 0; i < patches->n; i++)
            if (patches->v[i].enabled || include_disabled)
                ppv_push(&selected, &patches->v[i]);
    } else {
        StrVec missing;
        sv_init(&missing);
        for (i = 0; i < ids->n; i++) {
            Patch *p = patch_by_id(patches, ids->v[i]);
            if (!p) {
                sv_push(&missing, ids->v[i]);
            } else {
                ppv_push(&selected, p);
            }
        }
        if (missing.n) {
            sv_sort(&missing);
            Sb b;
            sb_init(&b);
            sb_adds(&b, "unknown stage id(s): ");
            for (i = 0; i < missing.n; i++) {
                if (i) sb_adds(&b, ", ");
                sb_adds(&b, missing.v[i]);
            }
            failf("%s", b.d);
        }
        sv_free(&missing);
    }
    if (selected.n == 0) failf("no stages selected");
    for (i = 0; i < selected.n; i++)
        if (!sv_contains(&selected_ids, selected.v[i]->id))
            sv_push(&selected_ids, selected.v[i]->id);
    {
        long *indegree = xmalloc((selected_ids.n ? selected_ids.n : 1) *
                                 sizeof *indegree);
        long *emitted = xmalloc((selected_ids.n ? selected_ids.n : 1) *
                                sizeof *emitted);
        StrVec ready;
        memset(indegree, 0, selected_ids.n * sizeof *indegree);
        memset(emitted, 0, selected_ids.n * sizeof *emitted);
        sv_init(&ready);
        for (i = 0; i < selected_ids.n; i++) indegree[i] = 0;
        for (i = 0; i < selected.n; i++) {
            Patch *p = selected.v[i];
            for (j = 0; j < p->after.n; j++) {
                const char *dep = p->after.v[j];
                if (sv_contains(&selected_ids, dep)) {
                    long di;
                    for (di = 0; di < (long)selected_ids.n; di++)
                        if (strcmp(selected_ids.v[di], p->id) == 0) {
                            indegree[di]++;
                            break;
                        }
                } else if (dep[0]) {
                    char *e = xfmta("%s->%s", p->id, dep);
                    sv_push_owned(&ext, e);
                }
            }
        }
        for (i = 0; i < selected_ids.n; i++)
            if (indegree[i] == 0) sv_push(&ready, selected_ids.v[i]);
        while (ready.n) {
            size_t best = 0;
            Patch *bestp = patch_by_id(patches, ready.v[0]);
            char *pid;
            for (i = 1; i < ready.n; i++) {
                Patch *pi = patch_by_id(patches, ready.v[i]);
                if (pi->order < bestp->order ||
                    (pi->order == bestp->order &&
                     strcmp(pi->id, bestp->id) < 0)) {
                    best = i;
                    bestp = pi;
                }
            }
            pid = xstrdup(ready.v[best]);
            free(ready.v[best]);
            memmove(&ready.v[best], &ready.v[best + 1],
                    (ready.n - best - 1) * sizeof *ready.v);
            ready.n--;
            for (i = 0; i < selected_ids.n; i++)
                if (strcmp(selected_ids.v[i], pid) == 0) {
                    emitted[i] = 1;
                    break;
                }
            ppv_push(&ordered, bestp);
            for (i = 0; i < selected.n; i++) {
                Patch *q = selected.v[i];
                long has = 0, qi = -1;
                for (j = 0; j < q->after.n; j++)
                    if (strcmp(q->after.v[j], pid) == 0) has++;
                if (!has) continue;
                for (j = 0; j < (size_t)selected_ids.n; j++)
                    if (strcmp(selected_ids.v[j], q->id) == 0) {
                        qi = (long)j;
                        break;
                    }
                if (qi < 0) continue;
                indegree[qi] -= has;
                if (indegree[qi] == 0 && !sv_contains(&ready, q->id))
                    sv_push(&ready, q->id);
            }
            free(pid);
        }
        if (ordered.n != selected_ids.n) {
            for (i = 0; i < selected_ids.n; i++)
                if (indegree[i]) sv_push(&cycle, selected_ids.v[i]);
            sv_sort(&cycle);
            {
                Sb b;
                sb_init(&b);
                for (i = 0; i < cycle.n; i++) {
                    if (i) sb_adds(&b, ", ");
                    sb_adds(&b, cycle.v[i]);
                }
                failf("stage dependency cycle: %s", b.d);
            }
        }
        free(indegree);
        free(emitted);
        sv_free(&ready);
    }
    sv_sort_uniq(&ext);
    *ordered_out = ordered;
    *external_out = ext;
    sv_free(&selected_ids);
    free(selected.v);
    sv_free(&cycle);
}

static Smap parse_params(const StrVec *items)
{
    Smap m;
    size_t i;
    smap_init(&m);
    for (i = 0; i < items->n; i++) {
        const char *it = items->v[i];
        const char *eq = strchr(it, '=');
        if (!eq) {
            char *r = py_repr(jv_str(it));
            failf("--param expects key=value, got %s", r);
        }
        if (eq == it) {
            char *r = py_repr(jv_str(it));
            failf("--param has an empty key: %s", r);
        }
        {
            char *key = xstrndup(it, (size_t)(eq - it));
            smap_set(&m, key, eq + 1);
            free(key);
        }
    }
    return m;
}

static Smap stage_params(const Patch *p, const Smap *global)
{
    Smap out = smap_clone(&p->params);
    size_t i;
    for (i = 0; i < global->n; i++)
        smap_set(&out, global->keys[i], global->vals[i]);
    return out;
}

static StrVec pipeline_patch_ids(const Jv *registry_data, const char *name)
{
    StrVec ids;
    const Jv *pipelines = jv_get(registry_data, "pipelines");
    const Jv *list;
    size_t i;
    sv_init(&ids);
    if (!pipelines || pipelines->type != JV_OBJ)
        failf("unknown pipeline: %s", name);
    list = jv_get(pipelines, name);
    if (!list) failf("unknown pipeline: %s", name);
    if (list->type != JV_ARR)
        failf("pipeline %s: expected a list of stage ids", name);
    for (i = 0; i < list->n; i++) {
        if (!list->items[i] || list->items[i]->type != JV_STR)
            failf("pipeline %s: expected a list of stage ids", name);
        sv_push(&ids, list->items[i]->str);
    }
    return ids;
}

static void index_chunks(const IndexMap *m, StrVec *out)
{
    size_t i;
    sv_init(out);
    for (i = 0; i < m->n; i++) sv_push(out, m->e[i].chunk);
    sv_sort_uniq(out);
}

static int ascii_alnum(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

static void infer_module_kind(const char *rel, char **module, char **kind)
{
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    *kind = xstrdup("");
    {
        /* ^([A-Za-z0-9]+)_(seed|closed)_\d+\.c$ */
        const char *u = strchr(base, '_');
        if (u && u > base) {
            size_t a;
            int ok = 1;
            for (a = 0; a < (size_t)(u - base); a++)
                if (!ascii_alnum((unsigned char)base[a])) { ok = 0; break; }
            if (ok) {
                const char *rest = u + 1;
                const char *kk = NULL;
                if (strncmp(rest, "seed_", 5) == 0) { kk = "seed"; rest += 5; }
                else if (strncmp(rest, "closed_", 7) == 0) { kk = "closed"; rest += 7; }
                if (kk) {
                    const char *p = rest;
                    while (*p >= '0' && *p <= '9') p++;
                    if (p > rest && strcmp(p, ".c") == 0) {
                        *module = xstrndup(base, (size_t)(u - base));
                        free(*kind);
                        *kind = xstrdup(kk);
                        return;
                    }
                }
            }
        }
    }
    {
        const char *slash = strrchr(rel, '/');
        if (!slash || slash == rel) {
            *module = xstrdup("");
        } else {
            const char *prev = slash;
            while (prev > rel && prev[-1] != '/') prev--;
            *module = xstrndup(prev, (size_t)(slash - prev));
        }
    }
}

typedef struct {
    const char *base;
    StrVec *files;
} BaseWalk;

static int base_walk_cb(const char *path, void *user)
{
    BaseWalk *bw = user;
    if (path_ends_with(path, ".c")) {
        const char *rel = path;
        size_t bl = strlen(bw->base);
        if (strncmp(rel, bw->base, bl) == 0 && rel[bl] == '/') rel += bl + 1;
        sv_push(bw->files, rel);
    }
    return 0;
}

static IndexMap build_index(const char *base)
{
    IndexMap im;
    StrVec files;
    BaseWalk bw;
    size_t fi;
    index_init(&im);
    if (!wc3_is_dir(base)) failf("base directory does not exist: %s", base);
    sv_init(&files);
    bw.base = base;
    bw.files = &files;
    dir_walk(base, base_walk_cb, &bw);
    sv_sort_uniq(&files);
    if (files.n == 0) failf("no .c chunks under %s", base);
    for (fi = 0; fi < files.n; fi++) {
        const char *rel = files.v[fi];
        char *full = path_join_dup(base, rel);
        size_t len = 0;
        char *data = wc3_read_file(full, &len);
        char *module = NULL, *kind = NULL;
        size_t pos = 0;
        free(full);
        if (!data) failf("cannot read %s/%s", base, rel);
        infer_module_kind(rel, &module, &kind);
        /* Mirrors re.M regex: ^void (L_[0-9A-Fa-f]+)\(CPU \*restrict c\) */
        while (pos < len) {
            size_t line_end = pos;
            while (line_end < len && data[line_end] != '\n') line_end++;
            if (line_end - pos >= 7 + 1 + 17 &&
                memcmp(data + pos, "void L_", 7) == 0) {
                size_t q = pos + 7;
                while (q < line_end && is_hex_ascii((unsigned char)data[q]))
                    q++;
                if (q > pos + 7 && q + 17 <= len &&
                    memcmp(data + q, "(CPU *restrict c)", 17) == 0) {
                    char *raw = xstrndup(data + pos + 5, q - (pos + 5));
                    char *func = norm_func_str(raw);
                    long existing = index_find(&im, module, kind, func);
                    if (existing >= 0)
                        failf("duplicate function definition %s in module '%s' "
                              "kind '%s': %s and %s", func, module, kind,
                              im.e[existing].chunk, rel);
                    index_add(&im, module, kind, func, rel);
                    free(raw);
                    free(func);
                }
            }
            pos = line_end < len ? line_end + 1 : len;
        }
        free(data);
        free(module);
        free(kind);
    }
    if (im.n == 0) failf("no lifted functions found under %s", base);
    sv_free(&files);
    return im;
}

static int cmp_index_entry(const void *a, const void *b)
{
    const IndexEntry *x = *(IndexEntry *const *)a;
    const IndexEntry *y = *(IndexEntry *const *)b;
    int c = strcmp(x->module, y->module);
    if (c) return c;
    c = strcmp(x->kind, y->kind);
    if (c) return c;
    return strcmp(x->func, y->func);
}

static void write_index(const IndexMap *im, const char *out)
{
    char parent[PP_PATH];
    Sb b;
    size_t i;
    IndexEntry **sorted;
    path_dirname(out, parent, sizeof parent);
    wc3_mkdir_p(parent);
    sorted = xmalloc((im->n ? im->n : 1) * sizeof *sorted);
    for (i = 0; i < im->n; i++) sorted[i] = &im->e[i];
    if (im->n > 1)
        qsort(sorted, im->n, sizeof *sorted, cmp_index_entry);
    sb_init(&b);
    sb_adds(&b, "func_va\tmodule\tkind\tchunk\n");
    for (i = 0; i < im->n; i++)
        sb_addf(&b, "%s\t%s\t%s\t%s\n", sorted[i]->func,
                sorted[i]->module, sorted[i]->kind, sorted[i]->chunk);
    if (write_bytes(out, b.d, b.n) != 0)
        failf("cannot write %s", out);
    free(sorted);
    free(b.d);
}

static IndexMap read_index(const char *path)
{
    IndexMap im;
    char *raw;
    size_t len = 0, pos = 0;
    long lineno = 0;
    index_init(&im);
    if (!wc3_is_file(path)) failf("chunk index does not exist: %s", path);
    raw = read_file_req(path, &len, "chunk index");
    while (pos < len) {
        size_t end = pos;
        char *line;
        size_t ll;
        lineno++;
        while (end < len && raw[end] != '\n' && raw[end] != '\r') end++;
        ll = end - pos;
        line = xstrndup(raw + pos, ll);
        if (end < len && raw[end] == '\r' && end + 1 < len &&
            raw[end + 1] == '\n')
            pos = end + 2;
        else if (end < len)
            pos = end + 1;
        else
            pos = end;
        if (ll == 0 || line[0] == '#') {
            free(line);
            continue;
        }
        {
            char *p1 = line, *p2 = strchr(p1, '\t');
            if (strcmp(p1, "func_va") == 0 ||
                (strncmp(p1, "func_va", 7) == 0 && p1[7] == '\t')) {
                free(line);
                continue;
            }
            if (!p2) failf("%s:%ld: expected 4 tab-separated columns",
                           path, lineno);
            {
                char *p3 = strchr(p2 + 1, '\t');
                char *p4 = p3 ? strchr(p3 + 1, '\t') : NULL;
                char *p5 = p4 ? strchr(p4 + 1, '\t') : NULL;
                char *module, *kind, *chunk, *func;
                long existing;
                if (!p3 || !p4 || p5)
                    failf("%s:%ld: expected 4 tab-separated columns",
                          path, lineno);
                *p2 = 0;
                *p3 = 0;
                *p4 = 0;
                module = p2 + 1;
                kind = p3 + 1;
                chunk = p4 + 1;
                func = norm_func_str(p1);
                existing = index_find(&im, module, kind, func);
                if (existing >= 0)
                    failf("%s:%ld: duplicate index entry %s/%s/%s",
                          path, lineno, module, kind, func);
                index_add(&im, module, kind, func, chunk);
                free(func);
            }
        }
        free(line);
    }
    free(raw);
    if (im.n == 0) failf("chunk index is empty: %s", path);
    return im;
}

static IndexEntry *lookup_entry(IndexMap *im, const Patch *p, const Target *t)
{
    const char *module = (t->module && t->module[0]) ? t->module : p->module;
    const char *kind = (t->kind && t->kind[0]) ? t->kind : NULL;
    size_t i, count = 0;
    IndexEntry *found = NULL;
    for (i = 0; i < im->n; i++) {
        IndexEntry *e = &im->e[i];
        if (strcmp(e->func, t->func) != 0) continue;
        if (module && strcmp(e->module, module) != 0) continue;
        if (kind && strcmp(e->kind, kind) != 0) continue;
        count++;
        found = e;
    }
    if (count == 0) {
        Sb b;
        sb_init(&b);
        sb_addf(&b, "stage %s: target %s not found", p->id, t->func);
        if (module || kind) {
            sb_adds(&b, " in ");
            if (module) sb_addf(&b, "module '%s'", module);
            if (module && kind) sb_adds(&b, ", ");
            if (kind) sb_addf(&b, "kind '%s'", kind);
        }
        failf("%s", b.d);
    }
    if (count > 1) {
        StrVec locs;
        Sb b;
        sv_init(&locs);
        for (i = 0; i < im->n; i++) {
            IndexEntry *e = &im->e[i];
            if (strcmp(e->func, t->func) != 0) continue;
            if (module && strcmp(e->module, module) != 0) continue;
            if (kind && strcmp(e->kind, kind) != 0) continue;
            sv_push_owned(&locs, xfmta("%s/%s:%s", e->module, e->kind, e->chunk));
        }
        sv_sort(&locs);
        sb_init(&b);
        sb_addf(&b, "stage %s: target %s is ambiguous: ", p->id, t->func);
        for (i = 0; i < locs.n; i++) {
            if (i) sb_adds(&b, ", ");
            sb_adds(&b, locs.v[i]);
        }
        sb_adds(&b, "; add module/kind to the target");
        failf("%s", b.d);
    }
    return found;
}
/* ---- plan resolution ---- */
typedef struct {
    Target *target;
    IndexEntry *entry;
} ResolvedTarget;

typedef struct {
    Patch *patch;
    char *chunk;
    ResolvedTarget *targets;
    size_t nt;
    long sites;
    int first;
} ResolvedChunk;

typedef struct {
    long sites;
    long chunk_count;
    ResolvedTarget *targets;
    size_t nt;
} Scope;

typedef struct {
    Patch *patch;
    ResolvedChunk *chunks;
    size_t nchunks;
    Scope scope;
} StageWork;

typedef struct {
    StageWork *v;
    size_t n, cap;
} StageVec;

static void stage_push(StageVec *sv, StageWork st)
{
    if (sv->n == sv->cap) {
        sv->cap = sv->cap ? sv->cap * 2 : 16;
        sv->v = xrealloc(sv->v, sv->cap * sizeof *sv->v);
    }
    sv->v[sv->n++] = st;
}

static void check_expect_sites(const Patch *p, long total, const char *profile)
{
    const Jv *e = p->expect_sites;
    long expected;
    char what[256];
    if (!e) return;
    if (e->type == JV_OBJ) {
        const Jv *v = jv_get(e, profile);
        if (!v)
            failf("stage %s: expect_sites has no profile '%s'", p->id, profile);
        snprintf(what, sizeof what, "stage %s: expect_sites", p->id);
        expected = (long)as_int_jv(v, what);
    } else {
        snprintf(what, sizeof what, "stage %s: expect_sites", p->id);
        expected = (long)as_int_jv(e, what);
    }
    if (total != expected)
        failf("stage %s: %ld target site(s), expect_sites is %ld",
              p->id, total, expected);
}

static void resolve_plan(PatchPtrVec *selected, IndexMap *im, Smap *params,
                         StageVec *plan, StrVec *all_chunks)
{
    size_t pi, ci;
    memset(plan, 0, sizeof *plan);
    index_chunks(im, all_chunks);
    for (pi = 0; pi < selected->n; pi++) {
        Patch *p = selected->v[pi];
        Smap eff = stage_params(p, params);
        const char *profile = smap_get(&eff, "profile");
        StageWork st;
        if (!profile) profile = "";
        if (p->profiles.n && !sv_contains(&p->profiles, profile)) {
            smap_free(&eff);
            failf("stage %s is not active for profile '%s'", p->id, profile);
        }
        memset(&st, 0, sizeof st);
        st.patch = p;
        if (strcmp(p->kind, "transform") != 0) {
            st.scope.sites = 0;
            st.scope.chunk_count = (long)all_chunks->n;
            smap_free(&eff);
            stage_push(plan, st);
            continue;
        }
        if (strcmp(p->scope, "all") == 0) {
            st.chunks = xmalloc((all_chunks->n ? all_chunks->n : 1) *
                                sizeof *st.chunks);
            st.nchunks = all_chunks->n;
            for (ci = 0; ci < all_chunks->n; ci++) {
                st.chunks[ci].patch = p;
                st.chunks[ci].chunk = all_chunks->v[ci];
                st.chunks[ci].targets = NULL;
                st.chunks[ci].nt = 0;
                st.chunks[ci].sites = 0;
                st.chunks[ci].first = ci == 0;
            }
            st.scope.sites = 0;
            st.scope.chunk_count = (long)all_chunks->n;
            st.scope.targets = NULL;
            st.scope.nt = 0;
            smap_free(&eff);
            stage_push(plan, st);
            continue;
        }
        {
            ResolvedTarget *resolved = NULL;
            size_t nr = 0, rcap = 0;
            StrVec seen;
            long total_sites = 0;
            struct Group {
                char *chunk;
                ResolvedTarget *items;
                size_t n, cap;
            } *groups = NULL;
            size_t ng = 0, gcap = 0, gi;
            sv_init(&seen);
            for (ci = 0; ci < p->ntargets; ci++) {
                Target *t = &p->targets[ci];
                IndexEntry *e;
                if (t->profiles.n && !sv_contains(&t->profiles, profile))
                    continue;
                if (sv_contains(&seen, t->func)) {
                    smap_free(&eff);
                    failf("stage %s: duplicate target %s", p->id, t->func);
                }
                sv_push(&seen, t->func);
                e = lookup_entry(im, p, t);
                if (nr == rcap) {
                    rcap = rcap ? rcap * 2 : 8;
                    resolved = xrealloc(resolved, rcap * sizeof *resolved);
                }
                resolved[nr].target = t;
                resolved[nr].entry = e;
                nr++;
                total_sites += t->sites;
            }
            sv_free(&seen);
            if (nr == 0) {
                smap_free(&eff);
                failf("stage %s: no targets for profile '%s'", p->id, profile);
            }
            check_expect_sites(p, total_sites, profile);
            for (ci = 0; ci < nr; ci++) {
                const char *chunk = resolved[ci].entry->chunk;
                for (gi = 0; gi < ng; gi++)
                    if (strcmp(groups[gi].chunk, chunk) == 0) break;
                if (gi == ng) {
                    if (ng == gcap) {
                        gcap = gcap ? gcap * 2 : 8;
                        groups = xrealloc(groups, gcap * sizeof *groups);
                    }
                    memset(&groups[ng], 0, sizeof groups[ng]);
                    groups[ng].chunk = xstrdup(chunk);
                    ng++;
                }
                if (groups[gi].n == groups[gi].cap) {
                    groups[gi].cap = groups[gi].cap ? groups[gi].cap * 2 : 4;
                    groups[gi].items = xrealloc(groups[gi].items,
                                                groups[gi].cap * sizeof(ResolvedTarget));
                }
                groups[gi].items[groups[gi].n++] = resolved[ci];
            }
            if (strcmp(p->mode, "batch") == 0 &&
                strcmp(p->output_layout, "flat") == 0) {
                size_t a, b;
                for (a = 0; a < ng; a++)
                    for (b = a + 1; b < ng; b++)
                        if (strcmp(wc3_path_basename(groups[a].chunk),
                                   wc3_path_basename(groups[b].chunk)) == 0) {
                            smap_free(&eff);
                            failf("stage %s: flat batch output has duplicate "
                                  "basenames", p->id);
                        }
            }
            /* sort groups by chunk name */
            if (ng > 1) {
                size_t a, b;
                for (a = 1; a < ng; a++) {
                    struct Group cur = groups[a];
                    b = a;
                    while (b > 0 && strcmp(groups[b - 1].chunk, cur.chunk) > 0) {
                        groups[b] = groups[b - 1];
                        b--;
                    }
                    groups[b] = cur;
                }
            }
            st.chunks = xmalloc((ng ? ng : 1) * sizeof *st.chunks);
            st.nchunks = ng;
            for (gi = 0; gi < ng; gi++) {
                size_t k;
                long sites = 0;
                for (k = 0; k < groups[gi].n; k++)
                    sites += groups[gi].items[k].target->sites;
                st.chunks[gi].patch = p;
                st.chunks[gi].chunk = groups[gi].chunk;
                st.chunks[gi].targets = groups[gi].items;
                st.chunks[gi].nt = groups[gi].n;
                st.chunks[gi].sites = sites;
                st.chunks[gi].first = gi == 0;
            }
            st.scope.sites = total_sites;
            st.scope.chunk_count = (long)ng;
            st.scope.targets = resolved;
            st.scope.nt = nr;
            free(groups);
            smap_free(&eff);
            stage_push(plan, st);
        }
    }
}

/* ---- engine execution and substitution ---- */
static char *engine_executable(const char *engine_dir, const char *name)
{
    char *cand;
    char p[PP_PATH];
    cand = xstrdup(name);
    if (wc3_path_join(engine_dir, cand, p, sizeof p) == 0 && wc3_is_file(p)) {
        free(cand);
        return xstrdup(p);
    }
    if (!path_ends_with(cand, ".exe")) {
        char *c2 = xfmta("%s.exe", cand);
        free(cand);
        cand = c2;
        if (wc3_path_join(engine_dir, cand, p, sizeof p) == 0 &&
            wc3_is_file(p)) {
            free(cand);
            return xstrdup(p);
        }
    }
    free(cand);
    failf("engine '%s' not found in %s; run tools/lift/build_tools.sh or "
          ".ps1 first", name, engine_dir);
    return NULL;
}

static char *substitute(const char *tpl, const Smap *ctx, const char *what)
{
    Sb b;
    size_t i = 0, n = strlen(tpl);
    sb_init(&b);
    while (i < n) {
        char c = tpl[i];
        if (c == '{') {
            if (i + 1 < n && tpl[i + 1] == '{') {
                sb_addc(&b, '{');
                i += 2;
                continue;
            }
            {
                size_t j = i + 1;
                char *name;
                const char *val;
                while (j < n && tpl[j] != '}' && tpl[j] != ':' && tpl[j] != '!')
                    j++;
                if (j >= n || tpl[j] != '}') {
                    free(b.d);
                    failf("%s: invalid placeholder in %s", what, tpl);
                }
                name = xstrndup(tpl + i + 1, j - (i + 1));
                val = smap_get(ctx, name);
                if (!val) {
                    failf("%s: unknown placeholder {%s}", what, name);
                }
                sb_adds(&b, val);
                free(name);
                i = j + 1;
            }
        } else if (c == '}') {
            if (i + 1 < n && tpl[i + 1] == '}') {
                sb_addc(&b, '}');
                i += 2;
            } else {
                free(b.d);
                failf("%s: single '}' in format string", what);
            }
        } else {
            sb_addc(&b, c);
            i++;
        }
    }
    return b.d;
}

static void shlex_join(const StrVec *cmd, Sb *b)
{
    size_t i, j;
    for (i = 0; i < cmd->n; i++) {
        const char *s = cmd->v[i];
        int safe = s[0] != 0;
        for (j = 0; s[j]; j++) {
            unsigned char c = (unsigned char)s[j];
            if (!(isalnum(c) || strchr("_@%+=:,./-", c))) {
                safe = 0;
                break;
            }
        }
        if (i) sb_addc(b, ' ');
        if (safe) {
            sb_adds(b, s);
        } else {
            sb_addc(b, '\'');
            for (j = 0; s[j]; j++) {
                if (s[j] == '\'') sb_adds(b, "'\"'\"'");
                else sb_addc(b, s[j]);
            }
            sb_addc(b, '\'');
        }
    }
}

static void run_engine(StrVec *cmd, const char *label)
{
    char **argv;
    char *so = NULL, *se = NULL;
    int rc, i;
    argv = xmalloc((cmd->n + 1) * sizeof *argv);
    for (i = 0; i < (int)cmd->n; i++) argv[i] = cmd->v[i];
    argv[cmd->n] = NULL;
    rc = wc3_run_capture(argv, &so, &se);
    free(argv);
    if (rc != 0) {
        Sb b;
        sb_init(&b);
        if (rc < 0) {
            sb_addf(&b, "%s: cannot execute %s: spawn failed", label, cmd->v[0]);
        } else {
            sb_addf(&b, "%s failed (rc=%d)\ncommand: ", label, rc);
            shlex_join(cmd, &b);
            sb_adds(&b, "\nstdout:\n");
            if (so) sb_adds(&b, so);
            sb_adds(&b, "\nstderr:\n");
            if (se) sb_adds(&b, se);
        }
        free(so);
        free(se);
        failf("%s", b.d);
    }
    free(so);
    free(se);
}

static Smap make_context(const Smap *params, const char *in_path,
                         const char *out_path, const char *report,
                         const char *inputs_file, const char *out_dir,
                         const char *base, const char *work_root,
                         const char *overlay, long sites, const char *chunk)
{
    Smap ctx = smap_clone(params);
    char num[64];
    char state[PP_PATH];
    snprintf(state, sizeof state, "%s/state", work_root);
    smap_set(&ctx, "base", base);
    smap_set(&ctx, "root", g_root);
    smap_set(&ctx, "work_root", work_root);
    smap_set(&ctx, "state", state);
    smap_set(&ctx, "overlay", overlay);
    snprintf(num, sizeof num, "%ld", sites);
    smap_set(&ctx, "sites", num);
    smap_set(&ctx, "chunk", chunk ? chunk : "");
    smap_set(&ctx, "chunk_count", "");
    if (in_path) smap_set(&ctx, "in", in_path);
    if (out_path) smap_set(&ctx, "out", out_path);
    if (report) smap_set(&ctx, "report", report);
    if (inputs_file) smap_set(&ctx, "inputs", inputs_file);
    if (out_dir) smap_set(&ctx, "out_dir", out_dir);
    return ctx;
}

static StrVec build_command(const char *engine, const StrVec *base_args,
                            const Smap *ctx, const char *what)
{
    StrVec cmd;
    size_t i;
    sv_init(&cmd);
    sv_push(&cmd, engine);
    for (i = 0; i < base_args->n; i++)
        sv_push_owned(&cmd, substitute(base_args->v[i], ctx, what));
    return cmd;
}

static void sv_free_all(StrVec *s)
{
    size_t i;
    for (i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    sv_init(s);
}
/* ---- assertions ---- */
static const Jv *json_path(const Jv *data, const char *path)
{
    const Jv *cur = data;
    size_t i = 0, n = strlen(path);
    if (!path || !path[0] || strcmp(path, ".") == 0 || strcmp(path, "/") == 0)
        return data;
    while (i < n) {
        if (path[i] == '.') {
            i++;
            continue;
        }
        if (path[i] == '[') {
            size_t j = i + 1;
            long idx = 0;
            if (j >= n || !isdigit((unsigned char)path[j]))
                failf("invalid report path: '%s'", path);
            while (j < n && isdigit((unsigned char)path[j])) {
                idx = idx * 10 + (path[j] - '0');
                j++;
            }
            if (j >= n || path[j] != ']')
                failf("invalid report path: '%s'", path);
            if (!cur || cur->type != JV_ARR)
                failf("report path '%s': expected list at %ld", path, idx);
            if ((size_t)idx >= cur->n)
                failf("report path '%s': index %ld out of range", path, idx);
            cur = cur->items[idx];
            i = j + 1;
        } else if (isalnum((unsigned char)path[i]) || path[i] == '_') {
            size_t j = i;
            char *key;
            const Jv *v;
            while (j < n && (isalnum((unsigned char)path[j]) || path[j] == '_'))
                j++;
            key = xstrndup(path + i, j - i);
            v = jv_get(cur, key);
            if (!v || !cur || cur->type != JV_OBJ)
                failf("report path '%s': missing key '%s'", path, key);
            cur = v;
            free(key);
            i = j;
        } else {
            failf("invalid report path: '%s'", path);
        }
    }
    return cur;
}

static int py_int_actual(const Jv *actual, long long *out)
{
    if (!actual) return 0;
    switch (actual->type) {
    case JV_BOOL: *out = actual->boolean ? 1 : 0; return 1;
    case JV_INT: *out = actual->integer; return 1;
    case JV_DOUBLE: *out = (long long)actual->dbl; return 1;
    case JV_STR: {
        const char *s = actual->str;
        char *end = NULL;
        long long v;
        while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) return 0;
        errno = 0;
        v = strtoll(s, &end, 10);
        if (errno || end == s) return 0;
        while (*end && isspace((unsigned char)*end)) end++;
        if (*end) return 0;
        *out = v;
        return 1;
    }
    default: return 0;
    }
}

static int compare_values(const Jv *actual, const Jv *expected)
{
    if (!expected) return 0;
    if (expected->type == JV_BOOL)
        return jv_truthy(actual) == expected->boolean;
    if (expected->type == JV_INT) {
        long long v;
        if (!py_int_actual(actual, &v)) return 0;
        return v == expected->integer;
    }
    {
        char *a = py_str(actual);
        char *e = py_str(expected);
        int eq = strcmp(a, e) == 0;
        free(a);
        free(e);
        return eq;
    }
}

static const Jv *expected_value(const Jv *assertion, const Smap *params,
                                const Scope *scope, int default_targets)
{
    const Jv *e = jv_get(assertion, "equals");
    if (e) return e;
    e = jv_get(assertion, "equals_param");
    if (e) {
        if (e->type != JV_STR)
            failf("assertion refers to missing param %s", py_repr(e));
        {
            const char *v = smap_get(params, e->str);
            if (!v) {
                char *r = py_repr(e);
                failf("assertion refers to missing param %s", r);
            }
            return jv_str(v);
        }
    }
    e = jv_get(assertion, "equals_targets");
    if (!e && default_targets) return jv_int(scope->sites);
    if (jv_truthy(e)) return jv_int(scope->sites);
    e = jv_get(assertion, "equals_chunk_count");
    if (jv_truthy(e)) return jv_int(scope->chunk_count);
    {
        const Jv *kind = jv_get(assertion, "kind");
        char *r = py_repr(kind);
        failf("assertion %s has no expected value", r);
    }
    return NULL;
}

static void assert_field(const Jv *data, const Jv *assertion,
                         const Smap *params, const Scope *scope,
                         int default_targets)
{
    const Jv *pv = jv_get(assertion, "path");
    const char *path;
    const Jv *actual, *expected;
    if (!pv || pv->type != JV_STR || !pv->str[0])
        failf("field_equals assertion has no path");
    path = pv->str;
    actual = json_path(data, path);
    expected = expected_value(assertion, params, scope, default_targets);
    if (!compare_values(actual, expected)) {
        char *ar = py_repr(actual);
        char *er = py_repr(expected);
        failf("report field '%s': got %s, expected %s", path, ar, er);
    }
}

static int status_in_applied(const Jv *status, const Jv *applied)
{
    size_t i;
    if (!applied) {
        return status && status->type == JV_STR &&
               (strcmp(status->str, "applied") == 0 ||
                strcmp(status->str, "already") == 0);
    }
    if (applied->type == JV_ARR) {
        for (i = 0; i < applied->n; i++)
            if (jv_equal(status, applied->items[i])) return 1;
        return 0;
    }
    if (applied->type == JV_STR && status && status->type == JV_STR &&
        status->len == 1 && strchr(applied->str, status->str[0]))
        return 1;
    return 0;
}

static void check_status_coverage(const Jv *data, const Jv *assertion,
                                  const Scope *scope)
{
    const Jv *pv = jv_get(assertion, "path");
    const Jv *sites, *ff, *sf, *applied, *absent;
    const char *function_field, *status_field;
    long *seen;
    size_t i;
    if (!pv || pv->type != JV_STR || !pv->str[0])
        failf("status_coverage assertion has no path");
    sites = json_path(data, pv->str);
    if (!sites || sites->type != JV_ARR)
        failf("report path '%s' is not a list", pv->str);
    ff = jv_get(assertion, "function");
    function_field = (ff && ff->type == JV_STR) ? ff->str : "function";
    sf = jv_get(assertion, "status");
    status_field = (sf && sf->type == JV_STR) ? sf->str : "status";
    applied = jv_get(assertion, "applied");
    absent = jv_get(assertion, "absent");
    if (absent && absent->type == JV_NULL) absent = NULL;
    if (scope->nt == 0)
        failf("status_coverage needs resolved targets");
    seen = calloc(scope->nt, sizeof *seen);
    for (i = 0; i < sites->n; i++) {
        const Jv *site = sites->items[i];
        const Jv *fv, *sv;
        char *func;
        long idx = -1;
        size_t k;
        if (!site || site->type != JV_OBJ)
            failf("site entry is not an object");
        fv = jv_get(site, function_field);
        sv = jv_get(site, status_field);
        if (!fv || !sv)
            failf("site entry has no function/status field");
        func = norm_func_jv(fv);
        for (k = 0; k < scope->nt; k++)
            if (strcmp(scope->targets[k].target->func, func) == 0) {
                idx = (long)k;
                break;
            }
        if (status_in_applied(sv, applied)) {
            if (idx < 0) failf("unexpected applied site in %s", func);
            seen[idx]++;
        } else if (absent && jv_equal(sv, absent)) {
            if (idx >= 0) failf("target site in %s is absent", func);
        } else {
            char *r = py_repr(sv);
            failf("unknown site status %s for %s", r, func);
        }
        free(func);
    }
    for (i = 0; i < scope->nt; i++) {
        long expected = scope->targets[i].target->sites;
        if (seen[i] != expected)
            failf("%s has %ld applied site(s), expected %ld",
                  scope->targets[i].target->func, seen[i], expected);
    }
    free(seen);
}

static void verify_assertions(const Patch *p, const char *report_path,
                              const Scope *scope, const Smap *params,
                              int allow_idempotent)
{
    Jv *data;
    char *raw;
    size_t rawlen;
    size_t ai;
    char ebuf[512];
    if (!p->assertions || p->assertions->n == 0) return;
    if (!wc3_is_file(report_path))
        failf("stage %s: report is missing: %s", p->id, report_path);
    raw = wc3_read_file(report_path, &rawlen);
    if (!raw) failf("%s: cannot read report", report_path);
    data = jv_parse(raw, rawlen, ebuf, sizeof ebuf);
    if (!data) failf("%s: cannot read report: %s", report_path, ebuf);
    for (ai = 0; ai < p->assertions->n; ai++) {
        const Jv *a = p->assertions->items[ai];
        const Jv *kv = jv_get(a, "kind");
        const char *kind = (kv && kv->type == JV_STR) ? kv->str : "";
        if (strcmp(kind, "marker_count") == 0 ||
            strcmp(kind, "marker_defined_once") == 0)
            continue;
        if (strcmp(kind, "report_pass") == 0) {
            const Jv *pv = jv_get(a, "path");
            const Jv *equals = jv_get(a, "equals");
            const Jv *actual = json_path(data, pv ? jv_cstr(pv) : "pass");
            const Jv *expected;
            if (equals) expected = equals;
            else {
                expected = jv_str(p->engine);
            }
            if (!compare_values(actual, expected)) {
                char *ar = py_repr(actual);
                char *er = py_repr(expected);
                failf("%s: %s is %s, expected %s", report_path,
                      pv ? jv_cstr(pv) : "pass", ar, er);
            }
        } else if (strcmp(kind, "field_equals") == 0 ||
                   strcmp(kind, "report_field") == 0) {
            assert_field(data, a, params, scope, 0);
        } else if (strcmp(kind, "site_count") == 0) {
            int has_targets = jv_get(a, "equals_targets") != NULL;
            assert_field(data, a, params, scope, !has_targets);
        } else if (strcmp(kind, "function_coverage") == 0) {
            const Jv *pv = jv_get(a, "path");
            const Jv *entries;
            const Jv *fv = jv_get(a, "field");
            const char *field = (fv && fv->type == JV_STR) ? fv->str : "function";
            StrVec reported, missing;
            size_t i;
            if (!pv || pv->type != JV_STR || !pv->str[0])
                failf("function_coverage assertion has no path");
            entries = json_path(data, pv->str);
            if (!entries || entries->type != JV_ARR)
                failf("report path '%s' is not a list", pv->str);
            sv_init(&reported);
            for (i = 0; i < entries->n; i++) {
                const Jv *e = entries->items[i];
                const Jv *v;
                char *fn;
                if (!e || e->type != JV_OBJ) {
                    failf("report path '%s': bad function entry", pv->str);
                }
                v = jv_get(e, field);
                if (!v) failf("report path '%s': bad function entry", pv->str);
                fn = norm_func_jv(v);
                if (!sv_contains(&reported, fn)) sv_push(&reported, fn);
                free(fn);
            }
            sv_init(&missing);
            for (i = 0; i < scope->nt; i++) {
                const char *fn = scope->targets[i].target->func;
                if (!sv_contains(&reported, fn) && !sv_contains(&missing, fn))
                    sv_push(&missing, fn);
            }
            if (missing.n) {
                Sb b;
                sv_sort(&missing);
                sb_init(&b);
                sb_adds(&b, "target function(s) missing from report: ");
                for (i = 0; i < missing.n; i++) {
                    if (i) sb_adds(&b, ", ");
                    sb_adds(&b, missing.v[i]);
                }
                failf("%s", b.d);
            }
            sv_free(&reported);
            sv_free(&missing);
        } else if (strcmp(kind, "status_coverage") == 0) {
            check_status_coverage(data, a, scope);
        } else if (strcmp(kind, "counts_sum") == 0) {
            const Jv *pv = jv_get(a, "path");
            const Jv *counts;
            long long total = 0;
            size_t i;
            char what[512];
            const Jv *expected;
            if (!pv || pv->type != JV_STR || !pv->str[0])
                failf("counts_sum assertion has no path");
            counts = json_path(data, pv->str);
            if (!counts || counts->type != JV_OBJ)
                failf("report path '%s' is not an object", pv->str);
            snprintf(what, sizeof what, "%s: counts", report_path);
            for (i = 0; i < counts->on; i++)
                total += as_int_jv(counts->vals[i], what);
            expected = expected_value(a, params, scope, 0);
            if (!compare_values(jv_int(total), expected)) {
                char *er = py_repr(expected);
                failf("%s: counts sum %lld, expected %s",
                      report_path, total, er);
            }
        } else if (strcmp(kind, "array_length") == 0) {
            const Jv *pv = jv_get(a, "path");
            const Jv *values, *expected;
            if (!pv || pv->type != JV_STR || !pv->str[0])
                failf("array_length assertion has no path");
            values = json_path(data, pv->str);
            if (!values || values->type != JV_ARR)
                failf("report path '%s' is not a list", pv->str);
            expected = expected_value(a, params, scope, 0);
            if (!compare_values(jv_int((long long)values->n), expected)) {
                char *er = py_repr(expected);
                failf("%s: %s length %zu, expected %s",
                      report_path, pv->str, values->n, er);
            }
        } else if (strcmp(kind, "output_changed") == 0) {
            if (!jv_truthy(jv_get(data, "applied")) && !allow_idempotent)
                failf("%s: stage was not applied; base chunk is already "
                      "patched (use --allow-idempotent for an explicit "
                      "idempotent check)", report_path);
        } else {
            char *r = py_repr(kv);
            failf("stage %s: unknown assertion %s", p->id, r);
        }
    }
}

static const char *run_coverage(const Patch *p, const StrVec *reports,
                                const Smap *params, const char *engine_dir)
{
    StrVec cmd;
    size_t i;
    char *engine;
    if (!p->coverage.n) return NULL;
    if (!reports || reports->n == 0)
        failf("stage %s: coverage has no reports", p->id);
    {
        char what[256];
        snprintf(what, sizeof what, "stage %s: coverage", p->id);
        sv_init(&cmd);
        engine = engine_executable(engine_dir, p->engine);
        sv_push_owned(&cmd, engine);
        for (i = 0; i < p->coverage.n; i++)
            sv_push_owned(&cmd, substitute(p->coverage.v[i], params, what));
    }
    if (strcmp(p->coverage_mode, "manifest") == 0) {
        char parent[PP_PATH];
        char *manifest;
        Sb b;
        path_dirname(reports->v[0], parent, sizeof parent);
        manifest = xfmta("%s/.coverage-%s.txt", parent, p->id);
        sb_init(&b);
        for (i = 0; i < reports->n; i++) {
            sb_adds(&b, reports->v[i]);
            sb_addc(&b, '\n');
        }
        if (write_bytes(manifest, b.d, b.n) != 0)
            failf("stage %s: cannot write coverage manifest %s",
                  p->id, manifest);
        free(b.d);
        {
            char *arg = xfmta("@%s", manifest);
            sv_push_owned(&cmd, arg);
        }
        free(manifest);
    } else {
        for (i = 0; i < reports->n; i++) sv_push(&cmd, reports->v[i]);
    }
    if (!sv_contains(&cmd, "--quiet")) sv_push(&cmd, "--quiet");
    {
        char *label = xfmta("coverage %s", p->id);
        run_engine(&cmd, label);
        free(label);
    }
    sv_free_all(&cmd);
    return "ok";
}

static size_t count_bytes(const char *hay, size_t hlen, const char *needle,
                          size_t nlen)
{
    size_t count = 0, i = 0;
    if (nlen == 0) return 0;
    while (i + nlen <= hlen) {
        if (memcmp(hay + i, needle, nlen) == 0) {
            count++;
            i += nlen;
        } else i++;
    }
    return count;
}

typedef struct {
    StrVec chunks;
    char **data;
    size_t *len;
    SLongMap idx;
} Texts;

static void check_markers(PatchPtrVec *selected, Texts *texts)
{
    size_t pi, ai, ti;
    for (pi = 0; pi < selected->n; pi++) {
        Patch *p = selected->v[pi];
        if (!p->assertions) continue;
        for (ai = 0; ai < p->assertions->n; ai++) {
            const Jv *a = p->assertions->items[ai];
            const Jv *kv = jv_get(a, "kind");
            const char *kind = (kv && kv->type == JV_STR) ? kv->str : "";
            if (strcmp(kind, "marker_count") == 0) {
                const Jv *sv = jv_get(a, "string");
                const Jv *ev = jv_get(a, "equals");
                char what[256];
                long long expected;
                size_t total = 0;
                if (!sv || sv->type != JV_STR || !sv->str[0])
                    failf("stage %s: marker_count needs string", p->id);
                snprintf(what, sizeof what, "stage %s: marker_count equals", p->id);
                expected = as_int_jv(ev, what);
                for (ti = 0; ti < texts->chunks.n; ti++)
                    total += count_bytes(texts->data[ti], texts->len[ti],
                                         sv->str, sv->len);
                if ((long long)total != expected)
                    failf("stage %s: %zu marker string(s), expected %lld",
                          p->id, total, expected);
            } else if (strcmp(kind, "marker_defined_once") == 0) {
                const Jv *sv = jv_get(a, "symbol");
                char *needle;
                size_t nlen, definitions = 0;
                if (!sv || sv->type != JV_STR || !sv->str[0])
                    failf("stage %s: marker_defined_once needs symbol", p->id);
                needle = xfmta("const char %s[]", sv->str);
                nlen = strlen(needle);
                for (ti = 0; ti < texts->chunks.n; ti++)
                    definitions += count_bytes(texts->data[ti], texts->len[ti],
                                               needle, nlen);
                free(needle);
                if (definitions != 1)
                    failf("stage %s: marker symbol is defined %zu time(s), "
                          "expected exactly once", p->id, definitions);
            }
        }
    }
}

typedef struct {
    const char *root;
    StrVec *names;
    StrVec *paths;
} ExpectWalk;

static int expect_walk_cb(const char *path, void *user)
{
    ExpectWalk *ew = user;
    sv_push(ew->names, wc3_path_basename(path));
    sv_push(ew->paths, path);
    return 0;
}

static int compare_expected(const char *expected_dir, const StrVec *chunks,
                            Texts *texts)
{
    StrVec names, paths;
    size_t i;
    int matched = 0;
    sv_init(&names);
    sv_init(&paths);
    {
        ExpectWalk ew;
        ew.root = expected_dir;
        ew.names = &names;
        ew.paths = &paths;
        dir_walk(expected_dir, expect_walk_cb, &ew);
    }
    for (i = 0; i < chunks->n; i++) {
        const char *chunk = chunks->v[i];
        const char *base = wc3_path_basename(chunk);
        char cand1[PP_PATH], cand2[PP_PATH];
        char *expected_path = NULL;
        char *want;
        size_t wlen = 0;
        long ti;
        snprintf(cand1, sizeof cand1, "%s/%s", expected_dir, chunk);
        snprintf(cand2, sizeof cand2, "%s/%s", expected_dir, base);
        if (wc3_is_file(cand1)) expected_path = xstrdup(cand1);
        else if (wc3_is_file(cand2)) expected_path = xstrdup(cand2);
        else {
            size_t k;
            /* Python by_name comprehension: later entries override earlier */
            for (k = 0; k < names.n; k++)
                if (strcmp(names.v[k], base) == 0) {
                    free(expected_path);
                    expected_path = xstrdup(paths.v[k]);
                }
        }
        if (!expected_path)
            failf("expected chunk not found for %s under %s",
                  chunk, expected_dir);
        want = read_file_req(expected_path, &wlen, "expected chunk");
        free(expected_path);
        if (!slmap_get(&texts->idx, chunk, &ti))
            failf("internal: missing text for %s", chunk);
        if (wlen != texts->len[ti] ||
            memcmp(want, texts->data[ti], wlen) != 0) {
            size_t off = 0, mn = wlen < texts->len[ti] ? wlen : texts->len[ti];
            while (off < mn && (unsigned char)want[off] ==
                                (unsigned char)texts->data[ti][off])
                off++;
            failf("overlay differs from expected: %s at byte %zu "
                  "(expected %zu bytes, got %zu)", chunk, off, wlen,
                  texts->len[ti]);
        }
        free(want);
        matched++;
    }
    sv_free(&names);
    sv_free(&paths);
    return matched;
}
/* ---- work tree and stage runners ---- */
typedef struct {
    char *root;
    char *base;
    StrVec chunks;
    SLongMap chunk_index;
    char **paths;
} WorkTree;

static void work_init(WorkTree *w, const char *root, const char *base,
                      const StrVec *chunks)
{
    size_t i;
    w->root = xstrdup(root);
    w->base = xstrdup(base);
    sv_copy(&w->chunks, chunks);
    slmap_init(&w->chunk_index);
    w->paths = xmalloc((chunks->n ? chunks->n : 1) * sizeof *w->paths);
    for (i = 0; i < chunks->n; i++) {
        const char *chunk = chunks->v[i];
        char *src = path_join_dup(base, chunk);
        char *dest = path_join_dup(root, chunk);
        char parent[PP_PATH];
        if (!wc3_is_file(src))
            failf("base chunk does not exist: %s", chunk);
        path_dirname(dest, parent, sizeof parent);
        if (wc3_mkdir_p(parent) != 0)
            failf("cannot create %s", parent);
        if (hardlink_or_copy(src, dest) != 0)
            failf("cannot copy %s to %s", src, dest);
        w->paths[i] = dest;
        slmap_put(&w->chunk_index, chunk, (long)i);
        free(src);
    }
}

static char *work_path(WorkTree *w, const char *chunk)
{
    long idx;
    if (!slmap_get(&w->chunk_index, chunk, &idx))
        failf("work tree has no chunk: %s", chunk);
    return w->paths[idx];
}

static void work_replace(WorkTree *w, const char *chunk, const char *src)
{
    char *dest = work_path(w, chunk);
    char *tmp = xfmta("%s.tmp", dest);
    if (copy_file(src, tmp) != 0) {
        free(tmp);
        failf("cannot copy %s to %s", src, dest);
    }
    if (move_replace(tmp, dest) != 0) {
        free(tmp);
        failf("cannot replace %s", dest);
    }
    free(tmp);
}

static void write_inputs_file(const char *path, const ResolvedChunk *chunks,
                              size_t n, WorkTree *w)
{
    char parent[PP_PATH];
    Sb b;
    size_t i;
    path_dirname(path, parent, sizeof parent);
    wc3_mkdir_p(parent);
    sb_init(&b);
    for (i = 0; i < n; i++) {
        char *p = work_path(w, chunks[i].chunk);
        sb_adds(&b, p);
        sb_addc(&b, '\n');
    }
    if (write_bytes(path, b.d, b.n) != 0) failf("cannot write %s", path);
    free(b.d);
}

static StrVec run_per_chunk(StageWork *stage, WorkTree *work,
                            const char *work_root, const char *report_dir,
                            const char *base, const char *overlay,
                            const Smap *global_params, const char *engine_dir,
                            int allow_idempotent, int quiet)
{
    Patch *p = stage->patch;
    Smap params = stage_params(p, global_params);
    StrVec reports;
    size_t ci;
    sv_init(&reports);
    for (ci = 0; ci < stage->nchunks; ci++) {
        ResolvedChunk *ch = &stage->chunks[ci];
        char *input_path = work_path(work, ch->chunk);
        char *output_path, *report;
        char parent[PP_PATH];
        Smap ctx;
        char what[256];
        StrVec cmd;
        char *engine;
        char *label;
        Scope sc;
        output_path = xfmta("%s/stages/%s/%s", work_root, p->id, ch->chunk);
        path_dirname(output_path, parent, sizeof parent);
        if (wc3_mkdir_p(parent) != 0)
            failf("cannot create %s", parent);
        report = xfmta("%s/%s.%s.json", report_dir, ch->chunk, p->id);
        path_dirname(report, parent, sizeof parent);
        if (wc3_mkdir_p(parent) != 0)
            failf("cannot create %s", parent);
        ctx = make_context(&params, input_path, output_path, report, NULL,
                           NULL, base, work_root, overlay, ch->sites, ch->chunk);
        {
            char num[64];
            snprintf(num, sizeof num, "%zu", stage->nchunks);
            smap_set(&ctx, "chunk_count", num);
        }
        snprintf(what, sizeof what, "stage %s: command", p->id);
        cmd = build_command("", &p->args, &ctx, what);
        snprintf(what, sizeof what, "stage %s: chunk args", p->id);
        {
            const StrVec *extra = ch->first ? &p->first_args : &p->other_args;
            size_t k;
            for (k = 0; k < extra->n; k++)
                sv_push_owned(&cmd,
                              substitute(extra->v[k], &ctx, what));
        }
        engine = engine_executable(engine_dir, p->engine);
        free(cmd.v[0]);
        cmd.v[0] = engine;
        if (!quiet) printf("patch_pipeline: %s %s\n", p->id, ch->chunk);
        label = xfmta("%s %s", p->id, ch->chunk);
        run_engine(&cmd, label);
        free(label);
        sv_free_all(&cmd);
        smap_free(&ctx);
        if (!wc3_is_file(output_path))
            failf("%s %s: engine wrote no output", p->id, ch->chunk);
        sc.sites = ch->sites;
        sc.chunk_count = 1;
        sc.targets = ch->targets;
        sc.nt = ch->nt;
        verify_assertions(p, report, &sc, &params, allow_idempotent);
        work_replace(work, ch->chunk, output_path);
        wc3_unlink(output_path);
        sv_push(&reports, report);
        free(output_path);
        free(report);
    }
    {
        char *sd = xfmta("%s/stages/%s", work_root, p->id);
        rmdir_quiet(sd);
        free(sd);
    }
    smap_free(&params);
    return reports;
}

static StrVec run_batch(StageWork *stage, WorkTree *work,
                        const char *work_root, const char *report_dir,
                        const char *base, const char *overlay,
                        const Smap *global_params, const char *engine_dir,
                        int allow_idempotent, int quiet)
{
    Patch *p = stage->patch;
    Smap params = stage_params(p, global_params);
    StrVec reports;
    char *stage_dir, *inputs_file, *out_dir, *report;
    char parent[PP_PATH];
    Smap ctx;
    char what[256];
    StrVec cmd;
    char *engine, *label;
    size_t i;
    sv_init(&reports);
    if (strcmp(p->id, "leaf_call") == 0) {
        const char *ch = smap_get(&params, "clean_helper");
        const char *scope = smap_get(&params, "clean_helper_scope");
        const char *out = smap_get(&params, "clean_helper_out");
        if (ch && strcmp(ch, "1") == 0 && scope &&
            strcmp(scope, "global") == 0 && (!out || !out[0])) {
            char *v = xfmta("%s/wc3_clean_helpers.c", overlay);
            smap_set(&params, "clean_helper_out", v);
            free(v);
        }
    }
    if (!smap_get(&params, "clean_hot")) smap_set(&params, "clean_hot", "");
    stage_dir = xfmta("%s/stages/%s", work_root, p->id);
    inputs_file = xfmta("%s/inputs.txt", stage_dir);
    out_dir = xfmta("%s/out", stage_dir);
    if (wc3_mkdir_p(out_dir) != 0) failf("cannot create %s", out_dir);
    write_inputs_file(inputs_file, stage->chunks, stage->nchunks, work);
    report = xfmta("%s/%s.json", report_dir, p->id);
    path_dirname(report, parent, sizeof parent);
    if (wc3_mkdir_p(parent) != 0) failf("cannot create %s", parent);
    ctx = make_context(&params, NULL, NULL, report, inputs_file, out_dir,
                       base, work_root, overlay, stage->scope.sites, "");
    {
        char num[64];
        snprintf(num, sizeof num, "%zu", stage->nchunks);
        smap_set(&ctx, "chunk_count", num);
    }
    snprintf(what, sizeof what, "stage %s: command", p->id);
    cmd = build_command("", &p->args, &ctx, what);
    engine = engine_executable(engine_dir, p->engine);
    free(cmd.v[0]);
    cmd.v[0] = engine;
    if (!quiet)
        printf("patch_pipeline: %s batch (%zu chunk(s))\n", p->id, stage->nchunks);
    label = xfmta("%s batch", p->id);
    run_engine(&cmd, label);
    free(label);
    sv_free_all(&cmd);
    smap_free(&ctx);
    verify_assertions(p, report, &stage->scope, &params, allow_idempotent);
    for (i = 0; i < stage->nchunks; i++) {
        ResolvedChunk *ch = &stage->chunks[i];
        char *candidate;
        if (strcmp(p->output_layout, "flat") == 0)
            candidate = xfmta("%s/%s", out_dir,
                              wc3_path_basename(ch->chunk));
        else
            candidate = xfmta("%s/%s", out_dir, ch->chunk);
        if (!wc3_is_file(candidate))
            failf("%s: batch output is missing for %s", p->id, ch->chunk);
        work_replace(work, ch->chunk, candidate);
        free(candidate);
    }
    retire_dir(stage_dir, 0);
    free(stage_dir);
    free(inputs_file);
    free(out_dir);
    sv_push(&reports, report);
    free(report);
    smap_free(&params);
    return reports;
}

static StrVec run_once(StageWork *stage, WorkTree *work,
                       const char *work_root, const char *report_dir,
                       const char *base, const char *overlay,
                       const Smap *global_params, const char *engine_dir,
                       int allow_idempotent, int quiet)
{
    Patch *p = stage->patch;
    Smap params = stage_params(p, global_params);
    StrVec reports;
    char *stage_dir, *inputs_file, *out_dir, *report;
    char parent[PP_PATH];
    Smap ctx;
    char what[256];
    StrVec cmd;
    char *engine, *label;
    ResolvedChunk *chunks;
    size_t nchunks = work->chunks.n, i;
    Scope sc;
    sv_init(&reports);
    if (strcmp(p->kind, "data") == 0 || strcmp(p->kind, "link") == 0) {
        smap_free(&params);
        failf("stage %s: kind '%s' is reserved but not implemented by this "
              "pipeline revision", p->id, p->kind);
    }
    stage_dir = xfmta("%s/stages/%s", work_root, p->id);
    inputs_file = xfmta("%s/inputs.txt", stage_dir);
    out_dir = xfmta("%s/out", stage_dir);
    if (wc3_mkdir_p(out_dir) != 0) failf("cannot create %s", out_dir);
    chunks = xmalloc((nchunks ? nchunks : 1) * sizeof *chunks);
    for (i = 0; i < nchunks; i++) {
        chunks[i].patch = p;
        chunks[i].chunk = work->chunks.v[i];
        chunks[i].targets = NULL;
        chunks[i].nt = 0;
        chunks[i].sites = 0;
        chunks[i].first = i == 0;
    }
    write_inputs_file(inputs_file, chunks, nchunks, work);
    report = xfmta("%s/%s.json", report_dir, p->id);
    path_dirname(report, parent, sizeof parent);
    if (wc3_mkdir_p(parent) != 0) failf("cannot create %s", parent);
    ctx = make_context(&params, NULL, NULL, report, inputs_file, out_dir,
                       base, work_root, overlay, stage->scope.sites, "");
    {
        char num[64];
        snprintf(num, sizeof num, "%zu", nchunks);
        smap_set(&ctx, "chunk_count", num);
    }
    snprintf(what, sizeof what, "stage %s: command", p->id);
    cmd = build_command("", &p->args, &ctx, what);
    for (i = 0; i < nchunks; i++) {
        size_t k;
        char iwhat[256];
        snprintf(iwhat, sizeof iwhat, "stage %s: inputs_args", p->id);
        for (k = 0; k < p->inputs_args.n; k++) {
            char *a = substitute(p->inputs_args.v[k], &ctx, iwhat);
            sv_push_owned(&cmd, a);
            sv_push(&cmd, work_path(work, chunks[i].chunk));
        }
    }
    engine = engine_executable(engine_dir, p->engine);
    free(cmd.v[0]);
    cmd.v[0] = engine;
    if (!quiet) printf("patch_pipeline: %s once\n", p->id);
    label = xfmta("%s once", p->id);
    run_engine(&cmd, label);
    free(label);
    sv_free_all(&cmd);
    snprintf(what, sizeof what, "stage %s: output", p->id);
    for (i = 0; i < p->outputs.n; i++) {
        char *outp = substitute(p->outputs.v[i], &ctx, what);
        if (!wc3_is_file(outp))
            failf("stage %s: declared output is missing: %s", p->id, outp);
        free(outp);
    }
    sc.sites = 0;
    sc.chunk_count = (long)nchunks;
    sc.targets = NULL;
    sc.nt = 0;
    verify_assertions(p, report, &sc, &params, allow_idempotent);
    smap_free(&ctx);
    smap_free(&params);
    free(chunks);
    free(stage_dir);
    free(inputs_file);
    free(out_dir);
    sv_push(&reports, report);
    free(report);
    return reports;
}

static int smap_equals_jv(const Smap *m, const Jv *obj)
{
    size_t i;
    if (!obj || obj->type != JV_OBJ) return 0;
    if (obj->on != m->n) return 0;
    for (i = 0; i < m->n; i++) {
        const Jv *v = jv_get(obj, m->keys[i]);
        if (!v || v->type != JV_STR || strcmp(v->str, m->vals[i]) != 0)
            return 0;
    }
    return 1;
}

static Jv *reusable_overlay(const char *out, const char *base,
                            const char *index_path, const char *patchset_sha,
                            const Smap *params, PatchPtrVec *selected,
                            const StrVec *all_chunks, int flat)
{
    char *manifest = xfmta("%s/overlay.json", out);
    char ebuf[512];
    char *raw;
    size_t rawlen;
    Jv *data;
    const Jv *v;
    if (!wc3_is_file(manifest)) {
        free(manifest);
        return NULL;
    }
    raw = wc3_read_file(manifest, &rawlen);
    free(manifest);
    if (!raw) return NULL;
    data = jv_parse(raw, rawlen, ebuf, sizeof ebuf);
    free(raw);
    if (!data || data->type != JV_OBJ) {
        jv_free(data);
        return NULL;
    }
    v = jv_get(data, "base");
    if (!v || v->type != JV_STR || strcmp(v->str, base) != 0) goto fail;
    {
        char hex[65];
        if (sha256_file(index_path, hex) != 0) goto fail;
        v = jv_get(data, "index_sha256");
        if (!v || v->type != JV_STR || strcmp(v->str, hex) != 0) goto fail;
    }
    v = jv_get(data, "patchset_sha256");
    if (!v || v->type != JV_STR || strcmp(v->str, patchset_sha) != 0)
        goto fail;
    if (!smap_equals_jv(params, jv_get(data, "params"))) goto fail;
    v = jv_get(data, "output_layout");
    if (!v || v->type != JV_STR ||
        strcmp(v->str, flat ? "flat" : "preserve") != 0)
        goto fail;
    {
        const Jv *stages = jv_get(data, "stages");
        size_t stages_n = 0;
        size_t i;
        if (stages) {
            if (stages->type != JV_ARR) goto fail;
            stages_n = stages->n;
        }
        if (stages_n != selected->n) goto fail;
        for (i = 0; i < selected->n; i++) {
            const Jv *id = jv_get(stages->items[i], "id");
            if (!id || id->type != JV_STR ||
                strcmp(id->str, selected->v[i]->id) != 0)
                goto fail;
        }
    }
    {
        const Jv *chunks = jv_get(data, "chunks");
        size_t chunks_n = 0;
        size_t i;
        if (chunks) {
            if (chunks->type != JV_ARR) goto fail;
            chunks_n = chunks->n;
        }
        if (chunks_n != all_chunks->n) goto fail;
        for (i = 0; i < all_chunks->n; i++) {
            const Jv *cv = jv_get(chunks->items[i], "chunk");
            if (!cv || cv->type != JV_STR ||
                strcmp(cv->str, all_chunks->v[i]) != 0)
                goto fail;
            {
                const Jv *ov = jv_get(chunks->items[i], "overlay_sha256");
                const Jv *bv = jv_get(chunks->items[i], "base_sha256");
                char pth[PP_PATH], hex[65];
                if (!ov || ov->type != JV_STR || !bv || bv->type != JV_STR)
                    goto fail;
                snprintf(pth, sizeof pth, "%s/%s", out, all_chunks->v[i]);
                if (!wc3_is_file(pth) || sha256_file(pth, hex) != 0 ||
                    strcmp(hex, ov->str) != 0)
                    goto fail;
                snprintf(pth, sizeof pth, "%s/%s", base, all_chunks->v[i]);
                if (sha256_file(pth, hex) != 0 || strcmp(hex, bv->str) != 0)
                    goto fail;
            }
        }
    }
    return data;
fail:
    jv_free(data);
    return NULL;
}
/* ---- overlay assembly and the apply command ---- */
typedef struct {
    const char *command;
    const char *base;
    const char *index;
    const char *out;
    const char *registry;
    StrVec manifest;
    StrVec patch;
    const char *pipeline;
    StrVec param;
    const char *expected_dir;
    const char *engine_dir;
    int all;
    int include_disabled;
    int force;
    int reuse;
    int keep_work;
    int allow_idempotent;
    int flat;
    int quiet;
} Args;

static Jv *jv_clone(const Jv *v)
{
    if (!v) return jv_null();
    switch (v->type) {
    case JV_NULL: return jv_null();
    case JV_BOOL: return jv_bool(v->boolean);
    case JV_INT: return jv_int(v->integer);
    case JV_DOUBLE: return jv_double(v->dbl);
    case JV_STR: return jv_strn(v->str, v->len);
    case JV_ARR: {
        Jv *a = jv_parse("[]", 2, NULL, 0);
        size_t i;
        for (i = 0; i < v->n; i++) jv_push(a, jv_clone(v->items[i]));
        return a;
    }
    case JV_OBJ: {
        Jv *o = jv_parse("{}", 2, NULL, 0);
        size_t i;
        for (i = 0; i < v->on; i++)
            jv_set(o, v->keys[i], jv_clone(v->vals[i]));
        return o;
    }
    }
    return jv_null();
}

static Jv *smap_to_jv(const Smap *m)
{
    Jv *o = jv_parse("{}", 2, NULL, 0);
    size_t i;
    for (i = 0; i < m->n; i++) jv_set_str(o, m->keys[i], m->vals[i]);
    return o;
}

static Jv *sv_to_jv(const StrVec *s)
{
    Jv *a = jv_parse("[]", 2, NULL, 0);
    size_t i;
    for (i = 0; i < s->n; i++) jv_push(a, jv_str(s->v[i]));
    return a;
}

static Jv *jv_rev_field(const Patch *p)
{
    return p->has_rev ? jv_int(p->rev) : jv_null();
}

static int is_under_or_equal(const char *out, const char *base)
{
    size_t n = strlen(base);
    if (strcmp(out, base) == 0) return 1;
    if (n == 0) return 0;
    if (n == 1 && base[0] == '/') return out[0] == '/';
    return strncmp(out, base, n) == 0 && out[n] == '/';
}

static int dir_nonempty(const char *dir)
{
    StrVec names;
    int ne;
    if (list_dir_names(dir, &names) != 0)
        failf("cannot list directory: %s", dir);
    ne = names.n > 0;
    sv_free(&names);
    return ne;
}

static long find_patch_index(PatchPtrVec *pv, const char *id)
{
    size_t i;
    for (i = 0; i < pv->n; i++)
        if (strcmp(pv->v[i]->id, id) == 0) return (long)i;
    return -1;
}

static void write_json_pretty(const char *path, const Jv *v)
{
    char *txt = jv_dump(v, 2, 0);
    size_t n = strlen(txt);
    char *buf = xmalloc(n + 2);
    memcpy(buf, txt, n);
    buf[n] = '\n';
    buf[n + 1] = 0;
    if (write_bytes(path, buf, n + 1) != 0)
        failf("cannot write %s", path);
    free(buf);
    free(txt);
}

static Jv *apply_pipeline_impl(Args *args)
{
    char *base = path_resolve_dup(args->base, "base");
    char *index_path = path_resolve_dup(args->index, "index");
    char *out = path_resolve_dup(args->out, "out");
    const char *engine_dir_arg = args->engine_dir ? args->engine_dir : NULL;
    char *engine_dir;
    PatchVec patches;
    const char *registry_sha = NULL;
    char registry_sha_buf[65];
    Jv *registry_data = NULL;
    PatchPtrVec selected;
    StrVec external;
    StrVec patch_ids;
    Smap params;
    IndexMap index;
    StageVec plan;
    StrVec all_chunks;
    char **engine_paths = NULL;
    char (*engine_sha)[65] = NULL;
    char patchset_sha[65];
    size_t i, pi;
    if (engine_dir_arg) {
        engine_dir = path_resolve_dup(engine_dir_arg, "engine dir");
    } else {
        char def[PP_PATH];
        if (wc3_path_join(g_root, "build/lift-tools", def, sizeof def) != 0)
            failf("engine dir path too long");
        engine_dir = path_resolve_dup(def, "engine dir");
    }
    if (is_under_or_equal(out, base))
        failf("overlay output must be outside the base directory");
    memset(&patches, 0, sizeof patches);
    if (args->manifest.n) {
        StrVec mpaths;
        sv_init(&mpaths);
        for (i = 0; i < args->manifest.n; i++)
            sv_push_owned(&mpaths,
                          path_resolve_dup(args->manifest.v[i], "manifest"));
        patches = load_manifest_files(&mpaths);
        sv_free(&mpaths);
    } else {
        char reg_def[PP_PATH];
        char *reg_path;
        if (args->registry) {
            reg_path = path_resolve_dup(args->registry, "registry");
        } else {
            if (wc3_path_join(g_root, "tools/lift/patches/registry.json",
                              reg_def, sizeof reg_def) != 0)
                failf("registry path too long");
            reg_path = path_resolve_dup(reg_def, "registry");
        }
        patches = load_registry(reg_path, registry_sha_buf, &registry_data);
        registry_sha = registry_sha_buf;
        free(reg_path);
    }
    sv_init(&patch_ids);
    memset(&selected, 0, sizeof selected);
    sv_init(&external);
    if (args->pipeline) {
        if (args->manifest.n)
            failf("--pipeline needs a registry, not --manifest");
        if (args->all || args->patch.n)
            failf("use either --pipeline or --patch/--all, not both");
        patch_ids = pipeline_patch_ids(registry_data, args->pipeline);
    } else {
        sv_copy(&patch_ids, &args->patch);
    }
    select_patches(&patches, &patch_ids, args->all, args->include_disabled,
                   &selected, &external);
    params = parse_params(&args->param);
    index = read_index(index_path);
    resolve_plan(&selected, &index, &params, &plan, &all_chunks);
    /* engine resolution and sha256 */
    engine_paths = xmalloc((selected.n ? selected.n : 1) *
                           sizeof *engine_paths);
    engine_sha = xmalloc((selected.n ? selected.n : 1) * sizeof *engine_sha);
    for (i = 0; i < selected.n; i++) {
        engine_paths[i] =
            engine_executable(engine_dir, selected.v[i]->engine);
        sha256_file_req(engine_paths[i], engine_sha[i], "engine");
    }
    {
        Jv *ps = jv_parse("{}", 2, NULL, 0);
        Jv *ps_patches = jv_parse("[]", 2, NULL, 0);
        Jv *eng = jv_parse("{}", 2, NULL, 0);
        jv_set_int(ps, "schema", SCHEMA);
        for (i = 0; i < selected.n; i++) {
            Patch *p = selected.v[i];
            Jv *po = jv_parse("{}", 2, NULL, 0);
            jv_set_str(po, "id", p->id);
            jv_set(po, "rev", jv_rev_field(p));
            jv_set_str(po, "kind", p->kind);
            jv_set_str(po, "mode", p->mode);
            jv_set_str(po, "scope", p->scope);
            jv_set_int(po, "order", p->order);
            jv_set(po, "after", sv_to_jv(&p->after));
            jv_set_str(po, "manifest_sha256", p->manifest_sha);
            jv_push(ps_patches, po);
            jv_set_str(eng, p->id, engine_sha[i]);
        }
        jv_set(ps, "patches", ps_patches);
        jv_set(ps, "params", smap_to_jv(&params));
        jv_set(ps, "engines", eng);
        jv_canonical_sha256(ps, patchset_sha);
        jv_free(ps);
    }
    if (path_exists(out)) {
        if (!wc3_is_dir(out))
            failf("output path is not a directory: %s", out);
        if (dir_nonempty(out)) {
            Jv *cached = NULL;
            if (args->reuse) {
                cached = reusable_overlay(out, base, index_path, patchset_sha,
                                          &params, &selected, &all_chunks,
                                          args->flat);
            }
            if (cached) {
                if (!args->keep_work) {
                    char *work_path = path_join_dup(out, ".work");
                    retire_dir(work_path, 0);
                    free(work_path);
                }
                printf("patch_pipeline: reused %s\n", out);
                return cached;
            }
            if (!args->force)
                failf("output directory is not empty: %s; use --force", out);
            retire_dir(out, 0);
        }
    }
    if (wc3_mkdir_p(out) != 0) failf("cannot create %s", out);
    {
        char *work_root_s = path_join_dup(out, ".work");
        char *report_dir = path_join_dup(out, "reports");
        char *state_dir;
        WorkTree work;
        StrVec *reports_by;
        StrVec *touched;
        char (*base_hashes)[65];
        SLongMap chunk_idx;
        Smap coverage;
        size_t nchunks = all_chunks.n;
        Jv *overlay_payload, *chunk_meta, *ov_sha_list;
        char *out_layout;
        long expected_matches = 0;
        char **texts_data;
        size_t *texts_len;
        char *work_root_copy;
        if (!args->keep_work) retire_dir(work_root_s, 0);
        if (wc3_mkdir_p(work_root_s) != 0)
            failf("cannot create %s", work_root_s);
        if (wc3_mkdir_p(report_dir) != 0)
            failf("cannot create %s", report_dir);
        state_dir = path_join_dup(work_root_s, "state");
        if (wc3_mkdir_p(state_dir) != 0)
            failf("cannot create %s", state_dir);
        free(state_dir);
        /* Keep a copy of the work root path for the rest of the function. */
        work_root_copy = xstrdup(work_root_s);
        work_init(&work, work_root_s, base, &all_chunks);
        reports_by = xmalloc((selected.n ? selected.n : 1) *
                             sizeof *reports_by);
        for (i = 0; i < selected.n; i++) sv_init(&reports_by[i]);
        touched = xmalloc((nchunks ? nchunks : 1) * sizeof *touched);
        for (i = 0; i < nchunks; i++) sv_init(&touched[i]);
        base_hashes = xmalloc((nchunks ? nchunks : 1) * sizeof *base_hashes);
        slmap_init(&chunk_idx);
        for (i = 0; i < nchunks; i++)
            slmap_put(&chunk_idx, all_chunks.v[i], (long)i);
        for (i = 0; i < nchunks; i++) {
            char *bp = path_join_dup(base, all_chunks.v[i]);
            sha256_file_req(bp, base_hashes[i], "base chunk");
            free(bp);
        }
        smap_init(&coverage);
        for (pi = 0; pi < plan.n; pi++) {
            StageWork *stage = &plan.v[pi];
            Patch *patch = stage->patch;
            long si = find_patch_index(&selected, patch->id);
            StrVec reports;
            const char *status;
            size_t ci;
            if (strcmp(patch->kind, "transform") == 0) {
                if (strcmp(patch->mode, "per_chunk") == 0)
                    reports = run_per_chunk(stage, &work, work_root_s,
                                            report_dir, base, out, &params,
                                            engine_dir, args->allow_idempotent,
                                            args->quiet);
                else
                    reports = run_batch(stage, &work, work_root_s, report_dir,
                                        base, out, &params, engine_dir,
                                        args->allow_idempotent, args->quiet);
            } else {
                reports = run_once(stage, &work, work_root_s, report_dir,
                                   base, out, &params, engine_dir,
                                   args->allow_idempotent, args->quiet);
            }
            if (si < 0) failf("internal: stage %s not in selected", patch->id);
            for (ci = 0; ci < reports.n; ci++)
                sv_push(&reports_by[si], reports.v[ci]);
            for (ci = 0; ci < stage->nchunks; ci++) {
                long idx;
                if (slmap_get(&chunk_idx, stage->chunks[ci].chunk, &idx))
                    sv_push(&touched[idx], patch->id);
            }
            {
                Smap sp = stage_params(patch, &params);
                status = run_coverage(patch, &reports_by[si], &sp,
                                      engine_dir);
                smap_free(&sp);
            }
            if (status) smap_set(&coverage, patch->id, status);
            sv_free(&reports);
        }
        texts_data = xmalloc((nchunks ? nchunks : 1) * sizeof *texts_data);
        texts_len = xmalloc((nchunks ? nchunks : 1) * sizeof *texts_len);
        chunk_meta = jv_parse("[]", 2, NULL, 0);
        ov_sha_list = jv_parse("[]", 2, NULL, 0);
        out_layout = xstrdup(args->flat ? "flat" : "preserve");
        for (i = 0; i < nchunks; i++) {
            const char *chunk = all_chunks.v[i];
            size_t len = 0;
            char *data = wc3_read_file(work.paths[i], &len);
            char *dest;
            char hex[65];
            Jv *cm, *stages_arr;
            if (!data) failf("cannot read work chunk %s", work.paths[i]);
            texts_data[i] = data;
            texts_len[i] = len;
            {
                const char *base_name = wc3_path_basename(chunk);
                if (args->flat)
                    dest = path_join_dup(out, base_name);
                else
                    dest = path_join_dup(out, chunk);
            }
            {
                char parent[PP_PATH];
                path_dirname(dest, parent, sizeof parent);
                if (wc3_mkdir_p(parent) != 0)
                    failf("cannot create %s", parent);
            }
            if (write_bytes(dest, data, len) != 0)
                failf("cannot write %s", dest);
            free(dest);
            sha256_bytes_hex(data, len, hex);
            cm = jv_parse("{}", 2, NULL, 0);
            jv_set_str(cm, "chunk", chunk);
            jv_set_str(cm, "base_sha256", base_hashes[i]);
            jv_set_str(cm, "overlay_sha256", hex);
            {
                StrVec sorted_ids;
                sv_copy(&sorted_ids, &touched[i]);
                sv_sort_uniq(&sorted_ids);
                stages_arr = sv_to_jv(&sorted_ids);
                sv_free(&sorted_ids);
            }
            jv_set(cm, "stages", stages_arr);
            jv_push(chunk_meta, cm);
            {
                Jv *os = jv_parse("{}", 2, NULL, 0);
                jv_set_str(os, "chunk", chunk);
                jv_set_str(os, "sha256", hex);
                jv_push(ov_sha_list, os);
            }
        }
        {
            Texts texts;
            memset(&texts, 0, sizeof texts);
            sv_copy(&texts.chunks, &all_chunks);
            texts.data = texts_data;
            texts.len = texts_len;
            slmap_init(&texts.idx);
            for (i = 0; i < nchunks; i++)
                slmap_put(&texts.idx, all_chunks.v[i], (long)i);
            check_markers(&selected, &texts);
            if (args->expected_dir) {
                char *exp_dir = path_resolve_dup(args->expected_dir,
                                                 "expected dir");
                expected_matches = compare_expected(exp_dir, &all_chunks,
                                                    &texts);
                free(exp_dir);
            }
            sv_free(&texts.chunks);
            free(texts.idx.keys);
            free(texts.idx.vals);
            free(texts.idx.slots);
        }
        {
            char ohash[65];
            Jv *ol = jv_parse("[]", 2, NULL, 0);
            for (i = 0; i < chunk_meta->n; i++) {
                const Jv *cm = chunk_meta->items[i];
                Jv *it = jv_parse("{}", 2, NULL, 0);
                jv_set_str(it, "chunk", jv_cstr(jv_get(cm, "chunk")));
                jv_set_str(it, "sha256",
                           jv_cstr(jv_get(cm, "overlay_sha256")));
                jv_push(ol, it);
            }
            jv_canonical_sha256(ol, ohash);
            jv_free(ol);
            overlay_payload = jv_parse("{}", 2, NULL, 0);
            jv_set_int(overlay_payload, "schema", SCHEMA);
            jv_set_str(overlay_payload, "mode", "detached");
            jv_set_str(overlay_payload, "base", base);
            if (registry_sha)
                jv_set_str(overlay_payload, "registry_sha256", registry_sha);
            else
                jv_set(overlay_payload, "registry_sha256", jv_null());
            if (registry_data && jv_get(registry_data, "id"))
                jv_set(overlay_payload, "registry_id",
                       jv_clone(jv_get(registry_data, "id")));
            else
                jv_set(overlay_payload, "registry_id", jv_null());
            {
                char isha[65];
                sha256_file_req(index_path, isha, "chunk index");
                jv_set_str(overlay_payload, "index_sha256", isha);
            }
            jv_set_str(overlay_payload, "patchset_sha256", patchset_sha);
            jv_set_str(overlay_payload, "overlay_sha256", ohash);
            jv_set(overlay_payload, "params", smap_to_jv(&params));
            {
                Jv *stages = jv_parse("[]", 2, NULL, 0);
                for (i = 0; i < selected.n; i++) {
                    Patch *p = selected.v[i];
                    Jv *so = jv_parse("{}", 2, NULL, 0);
                    Smap sp = stage_params(p, &params);
                    jv_set_str(so, "id", p->id);
                    jv_set(so, "rev", jv_rev_field(p));
                    jv_set_str(so, "kind", p->kind);
                    jv_set_str(so, "mode", p->mode);
                    jv_set_str(so, "scope", p->scope);
                    jv_set_int(so, "order", p->order);
                    jv_set(so, "after", sv_to_jv(&p->after));
                    jv_set_str(so, "engine", p->engine);
                    jv_set_str(so, "manifest_sha256", p->manifest_sha);
                    jv_set_str(so, "engine_sha256", engine_sha[i]);
                    jv_set(so, "params", smap_to_jv(&sp));
                    smap_free(&sp);
                    jv_set(so, "assertions",
                           p->assertions ? jv_clone(p->assertions)
                                         : jv_parse("[]", 2, NULL, 0));
                    jv_set(so, "outputs", sv_to_jv(&p->outputs));
                    jv_set(so, "coverage", sv_to_jv(&p->coverage));
                    jv_set_str(so, "coverage_mode", p->coverage_mode);
                    jv_set_str(so, "output_layout", p->output_layout);
                    jv_push(stages, so);
                }
                jv_set(overlay_payload, "stages", stages);
            }
            jv_set(overlay_payload, "chunks", chunk_meta);
            {
                long total_targets = 0, total_sites = 0, batches = 0,
                     gates = 0;
                Jv *totals = jv_parse("{}", 2, NULL, 0);
                for (pi = 0; pi < plan.n; pi++) {
                    size_t ci;
                    for (ci = 0; ci < plan.v[pi].nchunks; ci++) {
                        total_targets += (long)plan.v[pi].chunks[ci].nt;
                        total_sites += plan.v[pi].chunks[ci].sites;
                    }
                }
                for (i = 0; i < selected.n; i++) {
                    if (strcmp(selected.v[i]->mode, "batch") == 0) batches++;
                    if (strcmp(selected.v[i]->kind, "gate") == 0) gates++;
                }
                jv_set_int(totals, "stages", (long long)selected.n);
                jv_set_int(totals, "targets", total_targets);
                jv_set_int(totals, "sites", total_sites);
                jv_set_int(totals, "chunks", (long long)nchunks);
                jv_set_int(totals, "batches", batches);
                jv_set_int(totals, "gates", gates);
                jv_set(overlay_payload, "totals", totals);
            }
            jv_set(overlay_payload, "external_dependencies",
                   sv_to_jv(&external));
            jv_set(overlay_payload, "coverage", smap_to_jv(&coverage));
            jv_set_int(overlay_payload, "expected_matches", expected_matches);
            jv_set_str(overlay_payload, "output_layout", out_layout);
            {
                char *opath = path_join_dup(out, "overlay.json");
                write_json_pretty(opath, overlay_payload);
                free(opath);
            }
            {
                Jv *rp = jv_parse("{}", 2, NULL, 0);
                char *rp_path;
                char isha[65];
                sha256_file_req(index_path, isha, "chunk index");
                jv_set_int(rp, "schema", SCHEMA);
                jv_set_str(rp, "base", base);
                jv_set_str(rp, "index", index_path);
                jv_set_str(rp, "index_sha256", isha);
                jv_set(rp, "params", smap_to_jv(&params));
                {
                    Jv *stages = jv_parse("[]", 2, NULL, 0);
                    for (pi = 0; pi < plan.n; pi++) {
                        StageWork *stage = &plan.v[pi];
                        Jv *so = jv_parse("{}", 2, NULL, 0);
                        Jv *tgs = jv_parse("[]", 2, NULL, 0);
                        size_t ti;
                        jv_set_str(so, "id", stage->patch->id);
                        jv_set_str(so, "mode", stage->patch->mode);
                        jv_set_str(so, "scope", stage->patch->scope);
                        jv_set_int(so, "chunks",
                                   (long long)stage->nchunks);
                        jv_set_int(so, "sites", stage->scope.sites);
                        for (ti = 0; ti < stage->scope.nt; ti++) {
                            ResolvedTarget *rt = &stage->scope.targets[ti];
                            Jv *tj = jv_parse("{}", 2, NULL, 0);
                            jv_set_str(tj, "function", rt->target->func);
                            jv_set_int(tj, "sites", rt->target->sites);
                            jv_set_str(tj, "chunk", rt->entry->chunk);
                            jv_push(tgs, tj);
                        }
                        jv_set(so, "targets", tgs);
                        jv_push(stages, so);
                    }
                    jv_set(rp, "stages", stages);
                }
                rp_path = path_join_dup(out, "resolve.json");
                write_json_pretty(rp_path, rp);
                free(rp_path);
                jv_free(rp);
            }
        }
        if (!args->keep_work) retire_dir(work_root_s, 0);
        (void)ov_sha_list;
        (void)work_root_copy;
        return overlay_payload;
    }
}

static Jv *apply_pipeline(Args *args)
{
    char out[PP_PATH];
    jmp_buf jb;
    jmp_buf *prev = g_jmp;
    if (wc3_path_resolve(args->out, out, sizeof out) != 0)
        failf("cannot resolve output path: %s", args->out);
    if (setjmp(jb) == 0) {
        Jv *res;
        g_jmp = &jb;
        res = apply_pipeline_impl(args);
        g_jmp = prev;
        return res;
    }
    g_jmp = prev;
    if (!args->keep_work) {
        char work_path[PP_PATH];
        if (wc3_path_join(out, ".work", work_path, sizeof work_path) == 0)
            retire_dir(work_path, 0);
    }
    return NULL;
}
/* ---- commands ---- */
static int cmd_index(Args *a)
{
    char *base = path_resolve_dup(a->base, "base");
    IndexMap entries = build_index(base);
    StrVec chunks;
    write_index(&entries, a->out);
    index_chunks(&entries, &chunks);
    printf("patch_pipeline: indexed %zu function(s) in %zu chunk(s) -> %s\n",
           entries.n, chunks.n, a->out);
    sv_free(&chunks);
    free(base);
    return 0;
}

static long long jv_int_field(const Jv *obj, const char *key)
{
    const Jv *v = jv_get(obj, key);
    if (!v || (v->type != JV_INT && v->type != JV_DOUBLE))
        failf("internal: missing integer field %s", key);
    return v->type == JV_INT ? v->integer : (long long)v->dbl;
}

static int cmd_apply(Args *a)
{
    Jv *ov = apply_pipeline(a);
    const Jv *totals;
    long long stages, chunks, targets, sites, matches;
    const char *psha;
    if (!ov) {
        fprintf(stderr, "patch_pipeline: error: %s\n", g_err);
        return 2;
    }
    totals = jv_get(ov, "totals");
    stages = jv_int_field(totals, "stages");
    chunks = jv_int_field(totals, "chunks");
    targets = jv_int_field(totals, "targets");
    sites = jv_int_field(totals, "sites");
    psha = jv_cstr(jv_get(ov, "patchset_sha256"));
    printf("patch_pipeline: %lld stage(s), %lld chunk(s), %lld target(s), "
           "%lld site(s), patchset %.12s\n",
           stages, chunks, targets, sites, psha);
    matches = jv_int_field(ov, "expected_matches");
    if (matches)
        printf("patch_pipeline: %lld chunk(s) match the expected stage\n",
               matches);
    return 0;
}

static PatchVec load_for_introspection(Args *a)
{
    if (a->manifest.n) {
        StrVec mpaths;
        PatchVec pv;
        size_t i;
        sv_init(&mpaths);
        for (i = 0; i < a->manifest.n; i++)
            sv_push_owned(&mpaths,
                          path_resolve_dup(a->manifest.v[i], "manifest"));
        pv = load_manifest_files(&mpaths);
        sv_free(&mpaths);
        return pv;
    } else {
        char reg_def[PP_PATH];
        char *reg_path;
        char sha[65];
        Jv *data = NULL;
        PatchVec pv;
        if (a->registry) {
            reg_path = path_resolve_dup(a->registry, "registry");
        } else {
            if (wc3_path_join(g_root, "tools/lift/patches/registry.json",
                              reg_def, sizeof reg_def) != 0)
                failf("registry path too long");
            reg_path = path_resolve_dup(reg_def, "registry");
        }
        pv = load_registry(reg_path, sha, &data);
        free(reg_path);
        return pv;
    }
}

static char *jv_display(const Jv *v)
{
    return py_str(v);
}

static int cmd_list(Args *a)
{
    PatchVec patches = load_for_introspection(a);
    size_t i;
    for (i = 0; i < patches.n; i++) {
        Patch *p = &patches.v[i];
        const char *state = p->enabled ? "enabled" : "disabled";
        printf("%4ld %-24s %-9s %-9s %-8s %-8s %s\n",
               p->order, p->id, p->kind, p->mode, p->scope, state,
               p->engine);
    }
    if (!a->manifest.n) {
        char reg_def[PP_PATH];
        char *reg_path;
        if (a->registry) {
            reg_path = path_resolve_dup(a->registry, "registry");
        } else {
            if (wc3_path_join(g_root, "tools/lift/patches/registry.json",
                              reg_def, sizeof reg_def) != 0)
                failf("registry path too long");
            reg_path = path_resolve_dup(reg_def, "registry");
        }
        if (wc3_is_file(reg_path)) {
            Jv *data = load_json_doc(reg_path, NULL, NULL);
            const Jv *pipelines = jv_get(data, "pipelines");
            if (pipelines && pipelines->type == JV_OBJ) {
                size_t k;
                for (k = 0; k < pipelines->on; k++) {
                    const Jv *ids = pipelines->vals[k];
                    if (!ids || ids->type != JV_ARR)
                        failf("registry: pipeline %s: expected a list of "
                              "stage ids", pipelines->keys[k]);
                    printf("  pipeline: %s (%zu stage(s))\n",
                           pipelines->keys[k], ids->n);
                }
            }
            {
                const Jv *reserved = jv_get(data, "reserved");
                if (reserved && reserved->type == JV_ARR) {
                    size_t k;
                    for (k = 0; k < reserved->n; k++) {
                        const Jv *item = reserved->items[k];
                        if (item && item->type == JV_OBJ) {
                            const Jv *id = jv_get(item, "id");
                            const Jv *reason = jv_get(item, "reason");
                            char *ids = id ? jv_display(id) : xstrdup("?");
                            char *rs = reason ? jv_display(reason)
                                              : xstrdup("");
                            printf("  reserved: %s (%s)\n", ids, rs);
                            free(ids);
                            free(rs);
                        } else {
                            char *s = jv_display(item);
                            printf("  reserved: %s\n", s);
                            free(s);
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int cmd_graph(Args *a)
{
    PatchVec patches = load_for_introspection(a);
    size_t i, j;
    printf("digraph patches {\n");
    for (i = 0; i < patches.n; i++) {
        Patch *p = &patches.v[i];
        printf("  \"%s\" [label=\"%s\\n%s/%s/%s\"];\n",
               p->id, p->id, p->kind, p->mode, p->scope);
        for (j = 0; j < p->after.n; j++) {
            const char *dep = p->after.v[j];
            if (patch_by_id(&patches, dep))
                printf("  \"%s\" -> \"%s\";\n", dep, p->id);
        }
    }
    printf("}\n");
    return 0;
}

static int cmd_check(Args *a)
{
    PatchVec patches;
    Jv *registry_data = NULL;
    PatchPtrVec selected;
    StrVec external, patch_ids;
    Smap params;
    IndexMap index;
    StageVec plan;
    StrVec all_chunks;
    size_t i;
    if (a->manifest.n) {
        StrVec mpaths;
        sv_init(&mpaths);
        for (i = 0; i < a->manifest.n; i++)
            sv_push_owned(&mpaths,
                          path_resolve_dup(a->manifest.v[i], "manifest"));
        patches = load_manifest_files(&mpaths);
        sv_free(&mpaths);
    } else {
        char reg_def[PP_PATH];
        char *reg_path;
        char sha[65];
        if (a->registry) {
            reg_path = path_resolve_dup(a->registry, "registry");
        } else {
            if (wc3_path_join(g_root, "tools/lift/patches/registry.json",
                              reg_def, sizeof reg_def) != 0)
                failf("registry path too long");
            reg_path = path_resolve_dup(reg_def, "registry");
        }
        patches = load_registry(reg_path, sha, &registry_data);
        free(reg_path);
    }
    sv_init(&patch_ids);
    if (a->pipeline) {
        if (a->manifest.n)
            failf("--pipeline needs a registry, not --manifest");
        if (a->all || a->patch.n)
            failf("use either --pipeline or --patch/--all, not both");
        patch_ids = pipeline_patch_ids(registry_data, a->pipeline);
    } else {
        sv_copy(&patch_ids, &a->patch);
    }
    memset(&selected, 0, sizeof selected);
    sv_init(&external);
    select_patches(&patches, &patch_ids, a->all, a->include_disabled,
                   &selected, &external);
    params = parse_params(&a->param);
    {
        char *idx_path = path_resolve_dup(a->index, "index");
        index = read_index(idx_path);
        free(idx_path);
    }
    resolve_plan(&selected, &index, &params, &plan, &all_chunks);
    printf("patch_pipeline: check ok: %zu stage(s), %zu chunk(s), "
           "%zu external dep(s)\n",
           selected.n, all_chunks.n, external.n);
    for (i = 0; i < plan.n; i++) {
        StageWork *st = &plan.v[i];
        printf("  %s: %s/%s, chunks=%zu, sites=%ld\n",
               st->patch->id, st->patch->mode, st->patch->scope,
               st->nchunks, st->scope.sites);
    }
    return 0;
}

/* ---- command line parsing ---- */
static void print_usage(FILE *f)
{
    fprintf(f,
        "usage: patch_pipeline [-h] {index,apply,check,list,graph,self-test} ...\n");
}

static int option_allowed(const char *cmd, const char *name, int *takes_value)
{
    static const struct {
        const char *name;
        int value;
        int cmds; /* bitmask: 1 index, 2 apply, 4 check, 8 list, 16 graph */
    } opts[] = {
        {"--base", 1, 1 | 2},
        {"--out", 1, 1 | 2},
        {"--index", 1, 2 | 4},
        {"--engine-dir", 1, 2},
        {"--expected-dir", 1, 2},
        {"--registry", 1, 2 | 4 | 8 | 16},
        {"--manifest", 1, 2 | 4 | 8 | 16},
        {"--patch", 1, 2 | 4},
        {"--pipeline", 1, 2 | 4},
        {"--param", 1, 2 | 4},
        {"--all", 0, 2 | 4},
        {"--include-disabled", 0, 2 | 4},
        {"--force", 0, 2},
        {"--reuse", 0, 2},
        {"--keep-work", 0, 2},
        {"--allow-idempotent", 0, 2},
        {"--flat", 0, 2},
        {"--quiet", 0, 2},
    };
    int mask = 0;
    size_t i;
    if (strcmp(cmd, "index") == 0) mask = 1;
    else if (strcmp(cmd, "apply") == 0) mask = 2;
    else if (strcmp(cmd, "check") == 0) mask = 4;
    else if (strcmp(cmd, "list") == 0) mask = 8;
    else if (strcmp(cmd, "graph") == 0) mask = 16;
    else if (strcmp(cmd, "self-test") == 0) mask = 32;
    for (i = 0; i < sizeof opts / sizeof opts[0]; i++) {
        if (strcmp(opts[i].name, name) == 0) {
            if (!(opts[i].cmds & mask)) return -1;
            *takes_value = opts[i].value;
            return 1;
        }
    }
    return 0;
}

static int parse_args_real(int argc, char **argv, Args *a)
{
    int i;
    int bad = 0;
    memset(a, 0, sizeof *a);
    sv_init(&a->manifest);
    sv_init(&a->patch);
    sv_init(&a->param);
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_usage(stdout);
        return 1;
    }
    a->command = argv[1];
    if (strcmp(a->command, "index") && strcmp(a->command, "apply") &&
        strcmp(a->command, "check") && strcmp(a->command, "list") &&
        strcmp(a->command, "graph") && strcmp(a->command, "self-test")) {
        fprintf(stderr,
                "patch_pipeline: error: argument command: invalid choice: "
                "'%s'\n", a->command);
        return 2;
    }
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];
        char name[128];
        const char *val = NULL;
        const char *eq;
        int takes = 0, ok;
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 1;
        }
        if (strncmp(arg, "--", 2) != 0) {
            fprintf(stderr,
                    "patch_pipeline: error: unrecognized arguments: %s\n",
                    arg);
            return 2;
        }
        eq = strchr(arg, '=');
        if (eq) {
            size_t n = (size_t)(eq - arg);
            if (n >= sizeof name) n = sizeof name - 1;
            memcpy(name, arg, n);
            name[n] = 0;
            val = eq + 1;
        } else {
            snprintf(name, sizeof name, "%s", arg);
        }
        ok = option_allowed(a->command, name, &takes);
        if (ok <= 0) {
            fprintf(stderr,
                    "patch_pipeline: error: unrecognized arguments: %s\n",
                    arg);
            return 2;
        }
        if (takes) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr,
                            "patch_pipeline: error: argument %s: expected "
                            "one argument\n", name);
                    return 2;
                }
                val = argv[++i];
            }
        } else if (val) {
            fprintf(stderr,
                    "patch_pipeline: error: argument %s: ignored explicit "
                    "argument: %s\n", name, val);
            return 2;
        }
        if (strcmp(name, "--base") == 0) a->base = val;
        else if (strcmp(name, "--out") == 0) a->out = val;
        else if (strcmp(name, "--index") == 0) a->index = val;
        else if (strcmp(name, "--engine-dir") == 0) a->engine_dir = val;
        else if (strcmp(name, "--expected-dir") == 0) a->expected_dir = val;
        else if (strcmp(name, "--registry") == 0) a->registry = val;
        else if (strcmp(name, "--pipeline") == 0) a->pipeline = val;
        else if (strcmp(name, "--manifest") == 0) sv_push(&a->manifest, val);
        else if (strcmp(name, "--patch") == 0) sv_push(&a->patch, val);
        else if (strcmp(name, "--param") == 0) sv_push(&a->param, val);
        else if (strcmp(name, "--all") == 0) a->all = 1;
        else if (strcmp(name, "--include-disabled") == 0)
            a->include_disabled = 1;
        else if (strcmp(name, "--force") == 0) a->force = 1;
        else if (strcmp(name, "--reuse") == 0) a->reuse = 1;
        else if (strcmp(name, "--keep-work") == 0) a->keep_work = 1;
        else if (strcmp(name, "--allow-idempotent") == 0)
            a->allow_idempotent = 1;
        else if (strcmp(name, "--flat") == 0) a->flat = 1;
        else if (strcmp(name, "--quiet") == 0) a->quiet = 1;
    }
    if (strcmp(a->command, "index") == 0) {
        if (!a->base || !a->out) {
            fprintf(stderr, "patch_pipeline: error: the following arguments "
                            "are required: --base, --out\n");
            bad = 2;
        }
    } else if (strcmp(a->command, "apply") == 0) {
        if (!a->base || !a->index || !a->out) {
            fprintf(stderr, "patch_pipeline: error: the following arguments "
                            "are required: --base, --index, --out\n");
            bad = 2;
        }
    } else if (strcmp(a->command, "check") == 0) {
        if (!a->index) {
            fprintf(stderr, "patch_pipeline: error: the following arguments "
                            "are required: --index\n");
            bad = 2;
        }
    }
    return bad;
}
/* ---- synthetic self-test engines ---- */
static const char *arg_value(int argc, char **argv, const char *name,
                             const char *def)
{
    int i;
    for (i = 1; i < argc; i++)
        if (strcmp(argv[i], name) == 0)
            return (i + 1 < argc) ? argv[i + 1] : def;
    return def;
}

static int arg_has(int argc, char **argv, const char *name)
{
    int i;
    for (i = 1; i < argc; i++)
        if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

static void fake_write_json(const char *path, const Jv *v)
{
    char *txt = jv_dump(v, 2, 0);
    size_t n = strlen(txt);
    if (write_bytes(path, txt, n) != 0) {
        fprintf(stderr, "self-test engine: cannot write %s\n", path);
        exit(2);
    }
    free(txt);
}

static int fake_engine_main(int argc, char **argv)
{
    const char *lift = arg_value(argc, argv, "--lift", NULL);
    const char *out = arg_value(argc, argv, "--out", NULL);
    const char *report = arg_value(argc, argv, "--json", NULL);
    const char *tag = arg_value(argc, argv, "--tag", "?");
    const char *expect_s = arg_value(argc, argv, "--expect-sites", "-1");
    long expect = strtol(expect_s, NULL, 10);
    size_t len = 0;
    char *text;
    size_t sites;
    Sb b;
    StrVec funcs;
    Jv *rep, *files, *f0, *farr;
    size_t i;
    if (!lift || !out || !report) {
        fprintf(stderr, "fake_engine: missing path\n");
        return 2;
    }
    text = wc3_read_file(lift, &len);
    if (!text) {
        fprintf(stderr, "fake_engine: cannot read %s\n", lift);
        return 2;
    }
    sites = count_bytes(text, len, "SITE", 4);
    if ((long)sites != expect) {
        fprintf(stderr, "fake_engine: %zu site(s), expected %ld\n",
                sites, expect);
        return 3;
    }
    sb_init(&b);
    sb_addn(&b, text, len);
    sb_adds(&b, "\n/* ");
    sb_adds(&b, tag);
    sb_adds(&b, " */\n");
    if (arg_has(argc, argv, "--marker") &&
        count_bytes(b.d, b.n, "FAKE_MARKER", 11) == 0)
        sb_adds(&b, "\nconst char fake_marker[] = \"FAKE_MARKER\";\n");
    if (write_bytes(out, b.d, b.n) != 0) {
        fprintf(stderr, "fake_engine: cannot write %s\n", out);
        return 2;
    }
    sv_init(&funcs);
    i = 0;
    while (i + 7 <= b.n) {
        if (memcmp(b.d + i, "void L_", 7) == 0) {
            size_t q = i + 7;
            size_t start = i + 5;
            while (q < b.n &&
                   ((b.d[q] >= '0' && b.d[q] <= '9') ||
                    (b.d[q] >= 'A' && b.d[q] <= 'F')))
                q++;
            if (q > i + 7 && q + 17 <= b.n &&
                memcmp(b.d + q, "(CPU *restrict c)", 17) == 0) {
                sv_push_owned(&funcs, xstrndup(b.d + start, q - start));
                i = q + 17;
                continue;
            }
        }
        i++;
    }
    rep = jv_parse("{}", 2, NULL, 0);
    jv_set_str(rep, "pass", "fake_engine");
    jv_set_str(rep, "tag", tag);
    files = jv_parse("[]", 2, NULL, 0);
    f0 = jv_parse("{}", 2, NULL, 0);
    jv_set_int(f0, "sites", (long long)sites);
    jv_set(f0, "applied", jv_bool(1));
    farr = jv_parse("[]", 2, NULL, 0);
    for (i = 0; i < funcs.n; i++) {
        Jv *fo = jv_parse("{}", 2, NULL, 0);
        jv_set_str(fo, "function", funcs.v[i]);
        jv_push(farr, fo);
    }
    jv_set(f0, "functions", farr);
    jv_push(files, f0);
    jv_set(rep, "files", files);
    jv_set(rep, "applied", jv_bool(1));
    jv_set_int(rep, "marker_count",
               (long long)count_bytes(b.d, b.n, "FAKE_MARKER", 11));
    fake_write_json(report, rep);
    free(b.d);
    free(text);
    sv_free(&funcs);
    return 0;
}

static int fake_batch_main(int argc, char **argv)
{
    const char *inputs = arg_value(argc, argv, "--inputs", NULL);
    const char *out_dir = arg_value(argc, argv, "--out-dir", NULL);
    const char *report = arg_value(argc, argv, "--json", NULL);
    const char *tag = arg_value(argc, argv, "--tag", "BATCH");
    StrVec lines;
    size_t len = 0, pos = 0, i;
    char *raw;
    Jv *rep;
    if (!inputs || !out_dir || !report) {
        fprintf(stderr, "fake_batch: missing path\n");
        return 2;
    }
    raw = wc3_read_file(inputs, &len);
    if (!raw) {
        fprintf(stderr, "fake_batch: cannot read %s\n", inputs);
        return 2;
    }
    sv_init(&lines);
    while (pos <= len) {
        size_t end = pos, a, b;
        while (end < len && raw[end] != '\n') end++;
        a = pos;
        b = end;
        while (a < b && isspace((unsigned char)raw[a])) a++;
        while (b > a && isspace((unsigned char)raw[b - 1])) b--;
        if (b > a) sv_push_owned(&lines, xstrndup(raw + a, b - a));
        if (end >= len) break;
        pos = end + 1;
    }
    free(raw);
    for (i = 0; i < lines.n; i++) {
        const char *path = lines.v[i];
        size_t tlen = 0;
        char *text = wc3_read_file(path, &tlen);
        const char *name, *p;
        char *out_name;
        Sb b;
        if (!text) {
            fprintf(stderr, "fake_batch: cannot read %s\n", path);
            return 2;
        }
        name = path;
        for (p = path; *p; p++)
            if (*p == '/' || *p == '\\') name = p + 1;
        sb_init(&b);
        sb_addn(&b, text, tlen);
        sb_adds(&b, "\n/* ");
        sb_adds(&b, tag);
        sb_adds(&b, " */\n");
        out_name = xfmta("%s/%s", out_dir, name);
        if (write_bytes(out_name, b.d, b.n) != 0) {
            fprintf(stderr, "fake_batch: cannot write %s\n", out_name);
            return 2;
        }
        free(out_name);
        free(b.d);
        free(text);
    }
    rep = jv_parse("{}", 2, NULL, 0);
    jv_set_str(rep, "verdict", "pass");
    jv_set_int(rep, "inputs", (long long)lines.n);
    fake_write_json(report, rep);
    sv_free(&lines);
    return 0;
}

static int fake_prepare_main(int argc, char **argv)
{
    const char *out = arg_value(argc, argv, "--index-out", NULL);
    StrVec paths;
    int i;
    Sb b;
    if (!out) {
        fprintf(stderr, "fake_prepare: missing input\n");
        return 2;
    }
    sv_init(&paths);
    i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            sv_push(&paths, argv[i + 1]);
            i += 2;
        } else {
            i++;
        }
    }
    if (paths.n == 0) {
        fprintf(stderr, "fake_prepare: missing input\n");
        return 2;
    }
    sb_init(&b);
    sb_addf(&b, "%zu\n", paths.n);
    for (i = 0; i < (int)paths.n; i++) {
        sb_adds(&b, paths.v[i]);
        sb_addc(&b, '\n');
    }
    if (write_bytes(out, b.d, b.n) != 0) {
        fprintf(stderr, "fake_prepare: cannot write %s\n", out);
        return 2;
    }
    free(b.d);
    sv_free(&paths);
    return 0;
}

static int fake_gate_main(int argc, char **argv)
{
    const char *report = arg_value(argc, argv, "--json", NULL);
    StrVec files;
    Jv *rep;
    int i;
    if (!report) {
        fprintf(stderr, "fake_gate: missing input\n");
        return 2;
    }
    sv_init(&files);
    i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            sv_push(&files, argv[i + 1]);
            i += 2;
        } else {
            i++;
        }
    }
    if (files.n == 0) {
        fprintf(stderr, "fake_gate: missing input\n");
        return 2;
    }
    rep = jv_parse("{}", 2, NULL, 0);
    jv_set_str(rep, "verdict", "pass");
    jv_set_int(rep, "files", (long long)files.n);
    fake_write_json(report, rep);
    sv_free(&files);
    return 0;
}

/* ---- self-test ---- */
static Jv *st_obj(void) { return jv_parse("{}", 2, NULL, 0); }
static Jv *st_arr(void) { return jv_parse("[]", 2, NULL, 0); }

static void st_write(const char *path, const char *data, size_t n)
{
    if (write_bytes(path, data, n) != 0)
        failf("self-test: cannot write %s", path);
}

static Jv *st_assertion(const char *kind)
{
    Jv *o = st_obj();
    jv_set_str(o, "kind", kind);
    return o;
}

static Jv *st_stage_common(const char *id, const char *engine, int order)
{
    Jv *s = st_obj();
    jv_set_int(s, "schema", SCHEMA);
    jv_set_str(s, "id", id);
    jv_set_str(s, "engine", engine);
    jv_set_str(s, "kind", "transform");
    jv_set_str(s, "mode", "per_chunk");
    jv_set_str(s, "scope", "targets");
    jv_set_int(s, "order", order);
    jv_set(s, "after", st_arr());
    return s;
}

static Jv *st_engine_args(const char *tag)
{
    const char *parts[] = {
        "--lift", "{in}", "--out", "{out}", "--json", "{report}",
        "--expect-sites", "{sites}", "--tag", tag
    };
    Jv *a = st_arr();
    size_t i;
    for (i = 0; i < sizeof parts / sizeof parts[0]; i++)
        jv_push(a, jv_str(parts[i]));
    return a;
}

static Jv *st_targets1(const char *func)
{
    Jv *t = st_obj();
    Jv *arr = st_arr();
    jv_set_str(t, "function", func);
    jv_set_int(t, "sites", 1);
    jv_push(arr, t);
    return arr;
}

static Jv *st_assertions_basic(void)
{
    Jv *a = st_arr();
    Jv *x;
    x = st_assertion("report_pass");
    jv_push(a, x);
    x = st_assertion("site_count");
    jv_set_str(x, "path", "files[0].sites");
    jv_push(a, x);
    x = st_assertion("function_coverage");
    jv_set_str(x, "path", "files[0].functions");
    jv_push(a, x);
    x = st_assertion("output_changed");
    jv_push(a, x);
    return a;
}

static Jv *st_engine_c_stage(void)
{
    Jv *c = st_stage_common("C", "fake_batch", 30);
    Jv *after = st_arr();
    Jv *cmd = st_obj();
    Jv *args = st_arr();
    Jv *as = st_arr();
    jv_set_str(c, "kind", "transform");
    jv_set_str(c, "mode", "batch");
    jv_set_str(c, "scope", "all");
    jv_push(after, jv_str("B"));
    jv_set(c, "after", after);
    jv_set_str(c, "output_layout", "flat");
    jv_push(args, jv_str("--inputs"));
    jv_push(args, jv_str("{inputs}"));
    jv_push(args, jv_str("--out-dir"));
    jv_push(args, jv_str("{out_dir}"));
    jv_push(args, jv_str("--json"));
    jv_push(args, jv_str("{report}"));
    jv_push(args, jv_str("--tag"));
    jv_push(args, jv_str("BATCH"));
    jv_set(cmd, "args", args);
    jv_set(c, "command", cmd);
    {
        Jv *x = st_assertion("field_equals");
        jv_set_str(x, "path", "verdict");
        jv_set_str(x, "equals", "pass");
        jv_push(as, x);
        x = st_assertion("field_equals");
        jv_set_str(x, "path", "inputs");
        jv_set(x, "equals_chunk_count", jv_bool(1));
        jv_push(as, x);
    }
    jv_set(c, "assertions", as);
    return c;
}

static void self_test_body(void)
{
    const char *tmp = getenv("TMPDIR");
    char tmpdir[PP_PATH];
    char base[PP_PATH], engine_dir[PP_PATH];
    char chunk1[PP_PATH], chunk2[PP_PATH], cdir[PP_PATH];
    char manifest_path[PP_PATH], index_path[PP_PATH], overlay[PP_PATH];
    char exe[PP_PATH];
    char *eng_names[4] = {
        "fake_engine", "fake_batch", "fake_prepare", "fake_gate"
    };
    size_t ei;
    Jv *prep, *a, *b, *c, *gate, *manifest_nodes;
    Args aa, ba;
    Jv *ov;
    char *text1, *text2;
    size_t t1len = 0, t2len = 0;
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = getenv("TMP");
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(tmpdir, sizeof tmpdir, "%s/wc3_patch_pipeline_%ld", tmp,
             (long)PP_GETPID());
    if (path_exists(tmpdir)) {
        char alt[PP_PATH];
        int k;
        for (k = 1; k < 1000; k++) {
            snprintf(alt, sizeof alt, "%s-%d", tmpdir, k);
            if (!path_exists(alt)) {
                snprintf(tmpdir, sizeof tmpdir, "%s", alt);
                break;
            }
        }
    }
    if (PP_MKDIR(tmpdir) != 0)
        failf("self-test: cannot create %s", tmpdir);
    snprintf(base, sizeof base, "%s/base", tmpdir);
    snprintf(engine_dir, sizeof engine_dir, "%s/engine", tmpdir);
    if (wc3_mkdir_p(base) != 0 || wc3_mkdir_p(engine_dir) != 0)
        failf("self-test: cannot create working directories");
    snprintf(cdir, sizeof cdir, "%s/game/closed", base);
    if (wc3_mkdir_p(cdir) != 0)
        failf("self-test: cannot create %s", cdir);
    snprintf(chunk1, sizeof chunk1, "%s/game_closed_0001.c", cdir);
    snprintf(chunk2, sizeof chunk2, "%s/game_closed_0002.c", cdir);
    {
        const char *src1 =
            "#include \"cpu.h\"\n"
            "void L_00000001(CPU *restrict c)\n"
            "{\n    /* SITE */\n}\n";
        const char *src2 =
            "#include \"cpu.h\"\n"
            "void L_00000002(CPU *restrict c)\n"
            "{\n    /* SITE */\n}\n";
        st_write(chunk1, src1, strlen(src1));
        st_write(chunk2, src2, strlen(src2));
    }
    if (wc3_exe_path(g_argv0, exe, sizeof exe) != 0)
        failf("self-test: cannot locate own executable");
    for (ei = 0; ei < 4; ei++) {
        char dst[PP_PATH];
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
        snprintf(dst, sizeof dst, "%s/%s.exe", engine_dir, eng_names[ei]);
#else
        snprintf(dst, sizeof dst, "%s/%s", engine_dir, eng_names[ei]);
#endif
        if (copy_file(exe, dst) != 0){
            /* fall back to hardlink when copying a busy binary fails */
            if (hardlink_or_copy(exe, dst) != 0)
                failf("self-test: cannot install %s", dst);
        }
        PP_CHMOD(dst, 0755);
    }
    /* PREP stage */
    prep = st_stage_common("PREP", "fake_prepare", 1);
    jv_set_str(prep, "kind", "prepare");
    jv_set_str(prep, "mode", "once");
    jv_set_str(prep, "scope", "once");
    {
        Jv *cmd = st_obj();
        Jv *args = st_arr();
        Jv *iargs = st_arr();
        Jv *outs = st_arr();
        jv_push(args, jv_str("--index-out"));
        jv_push(args, jv_str("{state}/fake.index"));
        jv_push(iargs, jv_str("--input"));
        jv_push(outs, jv_str("{state}/fake.index"));
        jv_set(cmd, "args", args);
        jv_set(cmd, "inputs_args", iargs);
        jv_set(cmd, "outputs", outs);
        jv_set(prep, "command", cmd);
    }
    /* A stage */
    a = st_stage_common("A", "fake_engine", 10);
    jv_set(a, "targets", st_targets1("L_00000001"));
    jv_set_int(a, "expect_sites", 1);
    {
        Jv *cmd = st_obj();
        Jv *fca = st_arr();
        jv_set(cmd, "args", st_engine_args("A"));
        jv_push(fca, jv_str("--marker"));
        jv_set(cmd, "first_chunk_args", fca);
        jv_set(a, "command", cmd);
    }
    {
        Jv *as = st_assertions_basic();
        Jv *x = st_assertion("marker_count");
        jv_set_str(x, "string", "FAKE_MARKER");
        jv_set_int(x, "equals", 1);
        jv_push(as, x);
        x = st_assertion("marker_defined_once");
        jv_set_str(x, "symbol", "fake_marker");
        jv_push(as, x);
        jv_set(a, "assertions", as);
    }
    /* B stage */
    b = st_stage_common("B", "fake_engine", 20);
    {
        Jv *after = st_arr();
        Jv *tgs = st_arr();
        Jv *t1 = st_obj();
        Jv *t2 = st_obj();
        Jv *cmd = st_obj();
        jv_push(after, jv_str("A"));
        jv_set(b, "after", after);
        jv_set_str(t1, "function", "L_00000001");
        jv_set_int(t1, "sites", 1);
        jv_set_str(t2, "function", "L_00000002");
        jv_set_int(t2, "sites", 1);
        jv_push(tgs, t1);
        jv_push(tgs, t2);
        jv_set(b, "targets", tgs);
        jv_set_int(b, "expect_sites", 2);
        jv_set(cmd, "args", st_engine_args("B"));
        jv_set(cmd, "first_chunk_args", st_arr());
        jv_set(b, "command", cmd);
        jv_set(b, "assertions", st_assertions_basic());
    }
    /* C batch stage */
    c = st_engine_c_stage();
    /* GATE stage */
    gate = st_stage_common("GATE", "fake_gate", 40);
    jv_set_str(gate, "kind", "gate");
    jv_set_str(gate, "mode", "once");
    jv_set_str(gate, "scope", "once");
    {
        Jv *after = st_arr();
        Jv *cmd = st_obj();
        Jv *args = st_arr();
        Jv *iargs = st_arr();
        Jv *as = st_arr();
        Jv *x;
        jv_push(after, jv_str("C"));
        jv_set(gate, "after", after);
        jv_push(args, jv_str("--json"));
        jv_push(args, jv_str("{report}"));
        jv_push(iargs, jv_str("--file"));
        jv_set(cmd, "args", args);
        jv_set(cmd, "inputs_args", iargs);
        jv_set(gate, "command", cmd);
        x = st_assertion("field_equals");
        jv_set_str(x, "path", "verdict");
        jv_set_str(x, "equals", "pass");
        jv_push(as, x);
        x = st_assertion("field_equals");
        jv_set_str(x, "path", "files");
        jv_set(x, "equals_chunk_count", jv_bool(1));
        jv_push(as, x);
        jv_set(gate, "assertions", as);
    }
    snprintf(manifest_path, sizeof manifest_path, "%s/stages.json", tmpdir);
    manifest_nodes = st_obj();
    jv_set_int(manifest_nodes, "schema", SCHEMA);
    {
        Jv *patches = st_arr();
        jv_push(patches, prep);
        jv_push(patches, a);
        jv_push(patches, b);
        jv_push(patches, c);
        jv_push(patches, gate);
        jv_set(manifest_nodes, "patches", patches);
    }
    {
        char *mt = jv_dump(manifest_nodes, 2, 0);
        st_write(manifest_path, mt, strlen(mt));
        free(mt);
    }
    snprintf(index_path, sizeof index_path, "%s/index.tsv", tmpdir);
    {
        Args ia;
        IndexMap entries;
        memset(&ia, 0, sizeof ia);
        ia.base = base;
        ia.out = index_path;
        {
            char *base_res = path_resolve_dup(base, "base");
            char *out_res = path_resolve_dup(index_path, "out");
            cmd_index(&ia);
            free(base_res);
            free(out_res);
        }
        (void)entries;
    }
    snprintf(overlay, sizeof overlay, "%s/overlay", tmpdir);
    memset(&aa, 0, sizeof aa);
    sv_init(&aa.manifest);
    sv_push(&aa.manifest, manifest_path);
    aa.base = base;
    aa.index = index_path;
    aa.all = 1;
    aa.engine_dir = engine_dir;
    aa.out = overlay;
    aa.quiet = 1;
    ov = apply_pipeline(&aa);
    if (!ov) failf("self-test: %s", g_err);
    if (jv_int_field(jv_get(ov, "totals"), "stages") != 5)
        failf("self-test: bad stage count %lld",
              jv_int_field(jv_get(ov, "totals"), "stages"));
    {
        char p1[PP_PATH], p2[PP_PATH];
        snprintf(p1, sizeof p1, "%s/game/closed/game_closed_0001.c",
                 overlay);
        snprintf(p2, sizeof p2, "%s/game/closed/game_closed_0002.c",
                 overlay);
        text1 = wc3_read_file(p1, &t1len);
        text2 = wc3_read_file(p2, &t2len);
        if (!text1 || !text2)
            failf("self-test: overlay chunks missing");
        {
            const char *tags[] = {"/* A */", "/* B */", "/* BATCH */"};
            size_t ti;
            for (ti = 0; ti < 3; ti++)
                if (!strstr(text1, tags[ti]))
                    failf("self-test: %s missing from chunk 1", tags[ti]);
        }
        {
            const char *pa = strstr(text1, "/* A */");
            const char *pb = strstr(text1, "/* B */");
            if (pa > pb)
                failf("self-test: stage order was not preserved");
        }
        if (strstr(text2, "/* A */") || !strstr(text2, "/* B */"))
            failf("self-test: target chunk set is wrong");
        if (count_bytes(text1, strlen(text1), "FAKE_MARKER", 11) != 1)
            failf("self-test: marker was not emitted once");
    }
    {
        char bad_path[PP_PATH], bad_out[PP_PATH];
        const char *bad_json =
            "{\"schema\": 2, \"id\": \"bad\", \"engine\": \"fake_engine\", "
            "\"targets\": [{\"function\": \"L_DEADBEEF\"}], "
            "\"command\": {\"args\": [\"--lift\", \"{in}\", \"--out\", "
            "\"{out}\"]}}";
        snprintf(bad_path, sizeof bad_path, "%s/bad.json", tmpdir);
        st_write(bad_path, bad_json, strlen(bad_json));
        snprintf(bad_out, sizeof bad_out, "%s/bad_overlay", tmpdir);
        memset(&ba, 0, sizeof ba);
        sv_init(&ba.manifest);
        sv_push(&ba.manifest, bad_path);
        ba.base = base;
        ba.index = index_path;
        ba.all = 1;
        ba.engine_dir = engine_dir;
        ba.out = bad_out;
        ba.quiet = 1;
        if (apply_pipeline(&ba) != NULL)
            failf("self-test: missing target did not fail");
    }
    {
        char dup[PP_PATH], dupc[PP_PATH], f1[PP_PATH], f2[PP_PATH];
        const char *dup_src =
            "void L_00000003(CPU *restrict c)\n{\n}\n";
        snprintf(dup, sizeof dup, "%s/dup", tmpdir);
        snprintf(dupc, sizeof dupc, "%s/game/closed", dup);
        if (wc3_mkdir_p(dupc) != 0)
            failf("self-test: cannot create %s", dupc);
        snprintf(f1, sizeof f1, "%s/game_closed_0001.c", dupc);
        snprintf(f2, sizeof f2, "%s/game_closed_0002.c", dupc);
        st_write(f1, dup_src, strlen(dup_src));
        st_write(f2, dup_src, strlen(dup_src));
        {
            jmp_buf jb;
            jmp_buf *prev = g_jmp;
            if (setjmp(jb) == 0) {
                IndexMap dupi;
                g_jmp = &jb;
                dupi = build_index(dup);
                g_jmp = prev;
                (void)dupi;
                failf("self-test: duplicate function was accepted");
            }
            g_jmp = prev;
        }
    }
    (void)text1;
    (void)text2;
    (void)t1len;
    (void)t2len;
    wc3_remove_tree(tmpdir);
    printf("patch_pipeline self-test: ok\n");
}
/* ---- entry point ---- */
static int cmd_self_test(Args *a)
{
    (void)a;
    self_test_body();
    return 0;
}

static void strip_exe_suffix(const char *name, char *out, size_t cap)
{
    size_t n = strlen(name);
    if (n >= 4 && (strcmp(name + n - 4, ".exe") == 0 ||
                   strcmp(name + n - 4, ".EXE") == 0))
        n -= 4;
    if (n >= cap) n = cap - 1;
    memcpy(out, name, n);
    out[n] = 0;
}

int main(int argc, char **argv)
{
    static Args a;
    char base_name[128];
    char *base_s = base_name;
    int pr;
    if (argc > 0 && argv[0]) {
        snprintf(g_argv0, sizeof g_argv0, "%s", argv[0]);
        strip_exe_suffix(wc3_path_basename(argv[0]), base_name,
                         sizeof base_name);
        if (strcmp(base_s, "fake_engine") == 0)
            return fake_engine_main(argc, argv);
        if (strcmp(base_s, "fake_batch") == 0)
            return fake_batch_main(argc, argv);
        if (strcmp(base_s, "fake_prepare") == 0)
            return fake_prepare_main(argc, argv);
        if (strcmp(base_s, "fake_gate") == 0)
            return fake_gate_main(argc, argv);
        if (wc3_repo_root(argv[0], g_root, sizeof g_root) != 0) {
            if (wc3_exe_path(argv[0], g_root, sizeof g_root) != 0)
                snprintf(g_root, sizeof g_root, ".");
        }
    }
    pr = parse_args_real(argc, argv, &a);
    if (pr == 1) return 0;
    if (pr != 0) return 2;
    if (setjmp(g_main_jmp) != 0) {
        g_jmp = NULL;
        fprintf(stderr, "patch_pipeline: error: %s\n", g_err);
        return 2;
    }
    g_jmp = &g_main_jmp;
    if (strcmp(a.command, "index") == 0) {
        int rc = cmd_index(&a);
        g_jmp = NULL;
        return rc;
    }
    if (strcmp(a.command, "apply") == 0) {
        int rc = cmd_apply(&a);
        g_jmp = NULL;
        return rc;
    }
    if (strcmp(a.command, "check") == 0) {
        int rc = cmd_check(&a);
        g_jmp = NULL;
        return rc;
    }
    if (strcmp(a.command, "list") == 0) {
        int rc = cmd_list(&a);
        g_jmp = NULL;
        return rc;
    }
    if (strcmp(a.command, "graph") == 0) {
        int rc = cmd_graph(&a);
        g_jmp = NULL;
        return rc;
    }
    if (strcmp(a.command, "self-test") == 0) {
        int rc = cmd_self_test(&a);
        g_jmp = NULL;
        return rc;
    }
    g_jmp = NULL;
    return 2;
}

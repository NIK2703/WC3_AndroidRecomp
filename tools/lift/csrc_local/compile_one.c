/* Compile one preprocessed translation unit received over stdin.
 *
 * C port of tools/dist/compile_one.py.  Protocol:
 *   request  = u32 header_len | UTF-8 JSON header | u64 data_len | zlib(source)
 *   response = u32 header_len | UTF-8 JSON header | zlib(object)
 * The helper accepts only clang/clang++ binaries inside WC3_DIST_NDK_ROOT.
 */
#include "dist_common.h"
#include "jval.h"
#include "proc.h"
#include "tool_path.h"
#include "zmini.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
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
#include <fcntl.h>
#include <io.h>
#define CI_WINDOWS 1
#define CI_SEP '\\'
#define CI_MKDIR(p) _mkdir(p)
#define CI_READ _read
#define CI_WRITE _write
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define CI_WINDOWS 0
#define CI_SEP '/'
#define CI_MKDIR(p) mkdir((p), 0777)
#define CI_READ read
#define CI_WRITE write
#endif

#define MAX_HEADER (1u << 20)
#define MAX_SOURCE (512u << 20)

typedef struct {
    uint8_t *p;
    size_t n, cap;
} ByteBuf;

static void bb_need(ByteBuf *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->n + extra + 1) nc *= 2;
        b->p = realloc(b->p, nc);
        if (!b->p) exit(2);
        b->cap = nc;
    }
}

static void bb_append(ByteBuf *b, const void *data, size_t n)
{
    if (!n) return;
    bb_need(b, n);
    memcpy(b->p + b->n, data, n);
    b->n += n;
}

static void bb_puts(ByteBuf *b, const char *s)
{
    bb_append(b, s, strlen(s));
}

static char *xstrdup(const char *s)
{
    size_t n;
    char *d;
    if (!s) s = "";
    n = strlen(s);
    d = malloc(n + 1);
    if (!d) exit(2);
    memcpy(d, s, n + 1);
    return d;
}

static int set_err(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;
    if (err && cap) {
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return 0;
}

/* ---------- UTF-8 validation (strict, for the JSON header) ---------- */

static int utf8_valid(const uint8_t *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
        } else if (c >= 0xc2 && c <= 0xdf) {
            if (i + 1 >= len || (s[i + 1] & 0xc0) != 0x80) return 0;
            i += 2;
        } else if (c >= 0xe0 && c <= 0xef) {
            unsigned lo = (c == 0xe0) ? 0xa0 : 0x80;
            unsigned hi = (c == 0xed) ? 0x9f : 0xbf;
            if (i + 2 >= len) return 0;
            if (s[i + 1] < lo || s[i + 1] > hi) return 0;
            if ((s[i + 2] & 0xc0) != 0x80) return 0;
            i += 3;
        } else if (c >= 0xf0 && c <= 0xf4) {
            unsigned lo = (c == 0xf0) ? 0x90 : 0x80;
            unsigned hi = (c == 0xf4) ? 0x8f : 0xbf;
            if (i + 3 >= len) return 0;
            if (s[i + 1] < lo || s[i + 1] > hi) return 0;
            if ((s[i + 2] & 0xc0) != 0x80) return 0;
            if ((s[i + 3] & 0xc0) != 0x80) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

/* ---------- platform path helpers ---------- */

typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

static void sv_push_own(StrVec *v, char *s)
{
    if (!s) return;
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->v = realloc(v->v, v->cap * sizeof *v->v);
        if (!v->v) exit(2);
    }
    v->v[v->n++] = s;
}

static void sv_push_dup(StrVec *v, const char *s)
{
    sv_push_own(v, xstrdup(s));
}

static void sv_free(StrVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = v->cap = 0;
}

static char *slice_dup(const char *s, size_t n)
{
    char *d = malloc(n + 1);
    if (!d) exit(2);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

#if CI_WINDOWS
static char *normpath_dup(const char *input)
{
    const char *in = input ? input : "";
    size_t len = strlen(in);
    char *work = malloc(len + 1);
    char *prefix = NULL;
    int abs_prefix = 0;
    int unc = 0;
    size_t i = 0;
    StrVec comps;
    char *out;
    size_t olen = 0, ocap;
    memset(&comps, 0, sizeof comps);
    if (!work) exit(2);
    for (i = 0; i < len; i++) work[i] = in[i] == '/' ? '\\' : in[i];
    work[len] = 0;
    i = 0;
    if (isalpha((unsigned char)work[0]) && work[1] == ':') {
        prefix = slice_dup(work, 2);
        i = 2;
        if (work[i] == '\\') {
            abs_prefix = 1;
            i++;
            while (work[i] == '\\') i++;
        }
    } else if (work[0] == '\\' && work[1] == '\\' && work[2] != '\\' &&
               work[2] != 0) {
        unc = 1;
        prefix = slice_dup("\\\\", 2);
        abs_prefix = 1;
        i = 2;
        while (work[i] == '\\') i++;
    } else if (work[0] == '\\') {
        abs_prefix = 1;
        prefix = slice_dup("", 0);
        i = 1;
        while (work[i] == '\\') i++;
    } else {
        prefix = slice_dup("", 0);
    }
    while (work[i]) {
        size_t start = i;
        char *seg;
        while (work[i] && work[i] != '\\') i++;
        seg = slice_dup(work + start, i - start);
        if (work[i] == '\\') {
            i++;
            while (work[i] == '\\') i++;
        }
        if (seg[0] == 0 || strcmp(seg, ".") == 0) {
            free(seg);
            continue;
        }
        if (strcmp(seg, "..") == 0) {
            free(seg);
            if (comps.n > 0 &&
                strcmp(comps.v[comps.n - 1], "..") != 0 &&
                !(abs_prefix && comps.n == 0)) {
                free(comps.v[--comps.n]);
            } else if (!abs_prefix) {
                sv_push_dup(&comps, "..");
            }
            continue;
        }
        sv_push_own(&comps, seg);
    }
    ocap = strlen(prefix) + 2 + len + 16;
    out = malloc(ocap);
    if (!out) exit(2);
    out[0] = 0;
    olen = strlen(prefix);
    memcpy(out, prefix, olen);
    out[olen] = 0;
    if (unc) {
        if (comps.n == 0) {
            /* keep just \\ */
        } else {
            size_t k;
            for (k = 0; k < comps.n; k++) {
                if (olen + 1 >= ocap) break;
                out[olen++] = '\\';
                {
                    size_t sl = strlen(comps.v[k]);
                    if (olen + sl >= ocap) sl = ocap - olen - 1;
                    memcpy(out + olen, comps.v[k], sl);
                    olen += sl;
                }
            }
            out[olen] = 0;
        }
    } else {
        size_t k;
        if (abs_prefix) out[olen++] = '\\';
        if (comps.n == 0) {
            if (!abs_prefix) {
                if (prefix[0]) {
                    /* drive-relative with no components, e.g. C: */
                } else {
                    out[0] = '.';
                    out[1] = 0;
                    olen = 1;
                }
            }
        } else {
            for (k = 0; k < comps.n; k++) {
                size_t sl;
                if (k > 0) out[olen++] = '\\';
                sl = strlen(comps.v[k]);
                memcpy(out + olen, comps.v[k], sl);
                olen += sl;
            }
            out[olen] = 0;
        }
        out[olen] = 0;
    }
    free(work);
    free(prefix);
    sv_free(&comps);
    return out;
}

static char *normcase_dup(const char *s)
{
    char *d = xstrdup(s);
    char *p;
    for (p = d; *p; p++) {
        if (*p == '/') *p = '\\';
        *p = (char)tolower((unsigned char)*p);
    }
    return d;
}
#else
static char *normpath_dup(const char *input)
{
    const char *in = input ? input : "";
    size_t len = strlen(in);
    StrVec comps;
    int initial = 0;
    int abs_prefix;
    size_t i = 0;
    char *out;
    size_t olen = 0, cap;
    memset(&comps, 0, sizeof comps);
    while (in[i] == '/') {
        initial++;
        i++;
    }
    if (initial >= 2 && initial == 2) abs_prefix = 2;
    else abs_prefix = initial ? 1 : 0;
    while (in[i]) {
        size_t start = i;
        char *seg;
        while (in[i] && in[i] != '/') i++;
        seg = slice_dup(in + start, i - start);
        while (in[i] == '/') i++;
        if (seg[0] == 0 || strcmp(seg, ".") == 0) {
            free(seg);
            continue;
        }
        if (strcmp(seg, "..") == 0) {
            free(seg);
            if (comps.n > 0 && strcmp(comps.v[comps.n - 1], "..") != 0) {
                free(comps.v[--comps.n]);
            } else if (!abs_prefix) {
                sv_push_dup(&comps, "..");
            }
            continue;
        }
        sv_push_own(&comps, seg);
    }
    cap = len + 8;
    out = malloc(cap);
    if (!out) exit(2);
    out[0] = 0;
    if (abs_prefix == 2) {
        out[olen++] = '/';
        out[olen++] = '/';
    } else if (abs_prefix == 1) {
        out[olen++] = '/';
    }
    if (comps.n == 0) {
        if (!abs_prefix) {
            out[olen++] = '.';
        }
    } else {
        size_t k;
        for (k = 0; k < comps.n; k++) {
            size_t sl = strlen(comps.v[k]);
            if (k > 0) out[olen++] = '/';
            memcpy(out + olen, comps.v[k], sl);
            olen += sl;
        }
    }
    out[olen] = 0;
    sv_free(&comps);
    return out;
}

static char *normcase_dup(const char *s)
{
    return xstrdup(s);
}
#endif

static char *base_name_dup(const char *path)
{
    const char *p = path ? path : "";
    const char *last = NULL;
    const char *q;
    for (q = p; *q; q++) {
        if (*q == '/'
#if CI_WINDOWS
            || *q == '\\'
#endif
        )
            last = q;
    }
    return xstrdup(last ? last + 1 : p);
}

static char *path_join_dup(const char *a, const char *b)
{
    size_t la = a ? strlen(a) : 0;
    size_t lb = b ? strlen(b) : 0;
    char *out;
    size_t n = 0;
#if !CI_WINDOWS
    if (b && b[0] == '/') return xstrdup(b);
#else
    if (b && (b[0] == '\\' || b[0] == '/' ||
              (isalpha((unsigned char)b[0]) && b[1] == ':')))
        return xstrdup(b);
#endif
    out = malloc(la + lb + 2);
    if (!out) exit(2);
    if (la) {
        memcpy(out, a, la);
        n = la;
    }
    if (la && a[la - 1] != '/' && a[la - 1] != '\\') out[n++] = CI_SEP;
    if (lb) {
        memcpy(out + n, b, lb);
        n += lb;
    }
    out[n] = 0;
    return out;
}

typedef struct {
    char *prefix; /* normalized lower on Windows, "" or "/" on POSIX */
    int abs;
    StrVec comps;
} PathParts;

static void path_parts_free(PathParts *p)
{
    free(p->prefix);
    sv_free(&p->comps);
}

static int path_parts_parse(const char *norm, int lower, PathParts *out)
{
    char *s = lower ? normcase_dup(norm) : xstrdup(norm);
    size_t i = 0;
    memset(out, 0, sizeof *out);
    out->prefix = xstrdup("");
#if CI_WINDOWS
    if (isalpha((unsigned char)s[0]) && s[1] == ':') {
        free(out->prefix);
        out->prefix = slice_dup(s, 2);
        i = 2;
        if (s[i] == '\\') {
            out->abs = 1;
            i++;
            while (s[i] == '\\') i++;
        }
    } else if (s[0] == '\\' && s[1] == '\\') {
        free(out->prefix);
        out->prefix = xstrdup("\\\\");
        out->abs = 1;
        i = 2;
        while (s[i] == '\\') i++;
    } else if (s[0] == '\\') {
        out->abs = 1;
        i = 1;
        while (s[i] == '\\') i++;
    }
    while (s[i]) {
        size_t start = i;
        while (s[i] && s[i] != '\\') i++;
        if (i > start) sv_push_own(&out->comps, slice_dup(s + start, i - start));
        while (s[i] == '\\') i++;
    }
#else
    if (s[0] == '/') {
        free(out->prefix);
        if (s[1] == '/' && s[2] != '/') out->prefix = xstrdup("//");
        else out->prefix = xstrdup("/");
        out->abs = 1;
        i = 0;
        while (s[i] == '/') i++;
    }
    while (s[i]) {
        size_t start = i;
        while (s[i] && s[i] != '/') i++;
        if (i > start) sv_push_own(&out->comps, slice_dup(s + start, i - start));
        while (s[i] == '/') i++;
    }
#endif
    free(s);
    return 1;
}

/* commonpath([compiler, NDK_ROOT]) == NDK_ROOT */
static int inside_ndk(const char *compiler_norm, const char *ndk_root,
                      char *err, size_t errcap)
{
    char *root_norm = normpath_dup(ndk_root);
    PathParts cp, rp;
    int result = 0;
    path_parts_parse(compiler_norm, CI_WINDOWS, &cp);
    path_parts_parse(root_norm, CI_WINDOWS, &rp);
    if (cp.abs != rp.abs) {
        set_err(err, errcap, "Can't mix absolute and relative paths");
        goto done;
    }
    if (strcmp(cp.prefix, rp.prefix) != 0) {
        set_err(err, errcap, "Paths don't share a drive or UNC prefix");
        goto done;
    }
    if (rp.comps.n == 0) {
        result = rp.abs ? 1 : 0;
        if (!result)
            set_err(err, errcap, "compiler outside WC3_DIST_NDK_ROOT");
        goto done;
    }
    if (cp.comps.n < rp.comps.n) {
        result = 0;
        set_err(err, errcap, "compiler outside WC3_DIST_NDK_ROOT");
        goto done;
    }
    {
        size_t i;
        for (i = 0; i < rp.comps.n; i++) {
            if (strcmp(cp.comps.v[i], rp.comps.v[i]) != 0) {
                result = 0;
                set_err(err, errcap, "compiler outside WC3_DIST_NDK_ROOT");
                goto done;
            }
        }
    }
    result = 1;
done:
    path_parts_free(&cp);
    path_parts_free(&rp);
    free(root_norm);
    return result;
}

/* ---------- JSON value helpers ---------- */

static char *py_double_repr(double v)
{
    char buf[64];
    Jv *tmp = jv_double(v);
    char *dumped = jv_dump(tmp, -1, 0);
    snprintf(buf, sizeof buf, "%s", dumped ? dumped : "0.0");
    free(dumped);
    jv_free(tmp);
    return xstrdup(buf);
}

static char *py_str_dup(const Jv *v)
{
    if (!v) return xstrdup("None");
    switch (v->type) {
    case JV_STR:
        return slice_dup(v->str ? v->str : "", v->len);
    case JV_NULL:
        return xstrdup("None");
    case JV_BOOL:
        return xstrdup(v->boolean ? "True" : "False");
    case JV_INT: {
        char buf[64];
        snprintf(buf, sizeof buf, "%lld", v->integer);
        return xstrdup(buf);
    }
    case JV_DOUBLE:
        return py_double_repr(v->dbl);
    default: {
        char *dumped = jv_dump(v, -1, 0);
        char *r = xstrdup(dumped ? dumped : "");
        free(dumped);
        return r;
    }
    }
}

static int py_int_from_v(const Jv *v, long long *out)
{
    if (!v) {
        *out = 0;
        return 0;
    }
    switch (v->type) {
    case JV_INT:
        *out = v->integer;
        return 1;
    case JV_BOOL:
        *out = v->boolean ? 1 : 0;
        return 1;
    case JV_DOUBLE:
        if (v->dbl != v->dbl || v->dbl > 9.0e18 || v->dbl < -9.0e18)
            return 0;
        *out = (long long)v->dbl;
        return 1;
    case JV_STR: {
        const char *p = v->str ? v->str : "";
        char *end = NULL;
        long long n;
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) return 0;
        errno = 0;
        n = strtoll(p, &end, 10);
        if (end == p || errno == ERANGE) return 0;
        while (*end && isspace((unsigned char)*end)) end++;
        if (*end) return 0;
        *out = n;
        return 1;
    }
    default:
        return 0;
    }
}

/* ---------- output helpers ---------- */

static void append_json_string(ByteBuf *b, const uint8_t *data, size_t len)
{
    char *q = wc3_json_quote_ascii_dup((const char *)data, len);
    bb_puts(b, q);
    free(q);
}

static void append_elapsed(ByteBuf *b, double elapsed)
{
    char num[64];
    size_t len;
    if (elapsed < 0) elapsed = 0;
    snprintf(num, sizeof num, "%.3f", elapsed);
    len = strlen(num);
    {
        char *dot = strchr(num, '.');
        if (dot) {
            while (len >= 2 && num[len - 1] == '0' &&
                   num[len - 2] != '.') {
                num[--len] = 0;
            }
            if (num[len - 1] == '.') {
                num[len++] = '0';
                num[len] = 0;
            }
        }
    }
    bb_puts(b, num);
}

static void send_response(int rc, const uint8_t *stdout_b, size_t stdout_len,
                          const uint8_t *stderr_b, size_t stderr_len,
                          double elapsed, int elapsed_float,
                          const uint8_t *obj, size_t obj_len)
{
    ByteBuf header;
    uint8_t lenbuf[4];
    char numbuf[64];
    memset(&header, 0, sizeof header);
    bb_puts(&header, "{\"rc\":");
    snprintf(numbuf, sizeof numbuf, "%d", rc);
    bb_puts(&header, numbuf);
    bb_puts(&header, ",\"stdout\":");
    append_json_string(&header, stdout_b ? stdout_b : (const uint8_t *)"",
                       stdout_len);
    bb_puts(&header, ",\"stderr\":");
    append_json_string(&header, stderr_b ? stderr_b : (const uint8_t *)"",
                       stderr_len);
    bb_puts(&header, ",\"elapsed\":");
    if (elapsed_float) append_elapsed(&header, elapsed);
    else bb_puts(&header, "0");
    bb_puts(&header, "}");
    {
        uint32_t hl = (uint32_t)header.n;
        lenbuf[0] = (uint8_t)(hl >> 24);
        lenbuf[1] = (uint8_t)(hl >> 16);
        lenbuf[2] = (uint8_t)(hl >> 8);
        lenbuf[3] = (uint8_t)hl;
    }
    {
        size_t off = 0;
        while (off < 4) {
            long w = (long)CI_WRITE(1, lenbuf + off, 4 - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    {
        size_t off = 0;
        while (off < header.n) {
            long w = (long)CI_WRITE(1, header.p + off, header.n - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    if (obj && obj_len) {
        size_t off = 0;
        while (off < obj_len) {
            long w = (long)CI_WRITE(1, obj + off, obj_len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    free(header.p);
}

static void send_error(const char *msg)
{
    ByteBuf err;
    size_t elen;
    memset(&err, 0, sizeof err);
    bb_puts(&err, "wc3-dist helper: ");
    bb_puts(&err, msg ? msg : "error");
    bb_puts(&err, "\n");
    elen = err.n;
    send_response(125, (const uint8_t *)"", 0, err.p, elen, 0.0, 0, NULL, 0);
    free(err.p);
}

/* ---------- protocol input ---------- */

static int read_exact(uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        long r = (long)CI_READ(0, buf + got, (unsigned)(n - got));
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

/* ---------- compile ---------- */

typedef struct {
    int rc;
    uint8_t *out;
    size_t out_len;
    uint8_t *err;
    size_t err_len;
    double elapsed;
    uint8_t *obj;
    size_t obj_len;
} CompileResult;

static void compile_result_free(CompileResult *r)
{
    free(r->out);
    free(r->err);
    free(r->obj);
    memset(r, 0, sizeof *r);
}

static int make_temp_dir(const char *tmp_root, char **out_dir, char *err,
                         size_t errcap)
{
    char *tmpl;
    if (wc3_mkdir_p(tmp_root) != 0) {
        return set_err(err, errcap, "cannot create temporary directory '%s'",
                       tmp_root);
    }
#if !CI_WINDOWS
    {
        size_t n = strlen(tmp_root);
        size_t need = n + 1 + 11 + 7;
        tmpl = malloc(need);
        if (!tmpl) exit(2);
        if (n > 0 && tmp_root[n - 1] == '/')
            snprintf(tmpl, need, "%swc3dist-XXXXXX", tmp_root);
        else
            snprintf(tmpl, need, "%s/wc3dist-XXXXXX", tmp_root);
        if (!mkdtemp(tmpl)) {
            int e = errno;
            free(tmpl);
            return set_err(err, errcap, "[Errno %d] %s", e, strerror(e));
        }
        *out_dir = tmpl;
        return 1;
    }
#else
    {
        static unsigned long counter;
        int tries;
        for (tries = 0; tries < 1000; tries++) {
            char suffix[64];
            char *cand;
            snprintf(suffix, sizeof suffix, "wc3dist-%ld-%lu",
                     (long)GetCurrentProcessId(), ++counter);
            cand = path_join_dup(tmp_root, suffix);
            if (CI_MKDIR(cand) == 0) {
                *out_dir = cand;
                return 1;
            }
            free(cand);
        }
        return set_err(err, errcap, "cannot create temporary directory");
    }
#endif
}

static int ends_with_ci(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lf = strlen(suffix);
    size_t i;
    if (ls < lf) return 0;
    for (i = 0; i < lf; i++) {
        unsigned char a = (unsigned char)s[ls - lf + i];
        unsigned char b = (unsigned char)suffix[i];
        if (tolower(a) != tolower(b)) return 0;
    }
    return 1;
}

static int run_compile(const Jv *header, const uint8_t *source,
                       size_t source_len, const char *ndk_root_raw,
                       const char *tmp_root, CompileResult *out, char *err,
                       size_t errcap)
{
    char *compiler_raw = py_str_dup(jv_get(header, "compiler"));
    char *compiler = normpath_dup(compiler_raw);
    const Jv *args_v = jv_get(header, "args");
    const Jv *lang_v = jv_get(header, "lang");
    const Jv *timeout_v = jv_get(header, "timeout");
    const Jv *srcname_v = jv_get(header, "source_name");
    StrVec args;
    long long timeout = 900;
    const char *lang;
    const char *suffix;
    char *name = NULL;
    char *tmpdir = NULL;
    char *in_path = NULL;
    char *out_path = NULL;
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    int rc;
    double started, elapsed;
    size_t i;
    int ok = 0;

    memset(&args, 0, sizeof args);
    memset(out, 0, sizeof *out);
    memset(&res, 0, sizeof res);
    free(compiler_raw);

    if (!inside_ndk(compiler, ndk_root_raw, err, errcap)) {
        goto fail;
    }
    if (!wc3_is_file(compiler)) {
        set_err(err, errcap, "compiler not found: %s", compiler);
        goto fail;
    }
#if !CI_WINDOWS
    if (access(compiler, X_OK) != 0) {
        set_err(err, errcap, "[Errno %d] Permission denied: '%s'", errno,
                compiler);
        goto fail;
    }
#endif
    if (args_v) {
        if (!jv_is_arr(args_v)) {
            set_err(err, errcap, "'args' is not iterable");
            goto fail;
        }
        for (i = 0; i < args_v->n; i++) {
            char *s = py_str_dup(jv_at(args_v, i));
            if (strcmp(s, "-o") == 0 || strcmp(s, "-MF") == 0 ||
                strcmp(s, "-MT") == 0 || strcmp(s, "-MJ") == 0 ||
                strcmp(s, "-M") == 0 || strcmp(s, "-MM") == 0) {
                free(s);
                set_err(err, errcap, "client sent output/dependency flags");
                goto fail;
            }
            sv_push_own(&args, s);
        }
    }
    if (!lang_v || !jv_is_str(lang_v)) {
        set_err(err, errcap, "unsupported language");
        goto fail;
    }
    lang = lang_v->str;
    if (strcmp(lang, "cpp-output") != 0 &&
        strcmp(lang, "c++-cpp-output") != 0) {
        set_err(err, errcap, "unsupported language");
        goto fail;
    }
    if (timeout_v) {
        if (!py_int_from_v(timeout_v, &timeout)) {
            set_err(err, errcap, "invalid timeout");
            goto fail;
        }
    }
    if (timeout < 1) timeout = 1;
    if (timeout > 3600) timeout = 3600;
    suffix = strcmp(lang, "c++-cpp-output") == 0 ? ".ii" : ".i";
    {
        char *srcname;
        if (!srcname_v) {
            char *defname = malloc(strlen("input") + strlen(suffix) + 1);
            if (!defname) exit(2);
            sprintf(defname, "input%s", suffix);
            srcname = defname;
        } else {
            srcname = py_str_dup(srcname_v);
        }
        name = base_name_dup(srcname);
        free(srcname);
        if (!ends_with_ci(name, suffix)) {
            free(name);
            name = malloc(strlen("input") + strlen(suffix) + 1);
            if (!name) exit(2);
            sprintf(name, "input%s", suffix);
        }
    }
    if (!make_temp_dir(tmp_root, &tmpdir, err, errcap)) goto fail;
    in_path = path_join_dup(tmpdir, name);
    out_path = path_join_dup(tmpdir, "out.o");
    {
        FILE *fp = fopen(in_path, "wb");
        if (!fp) {
            set_err(err, errcap, "cannot write input file: %s", in_path);
            goto fail;
        }
        if (source_len && fwrite(source, 1, source_len, fp) != source_len) {
            fclose(fp);
            set_err(err, errcap, "short write: %s", in_path);
            goto fail;
        }
        if (fclose(fp) != 0) {
            set_err(err, errcap, "cannot close input file: %s", in_path);
            goto fail;
        }
    }
    {
        char **argv = malloc((args.n + 6) * sizeof *argv);
        char timeout_str[32];
        if (!argv) exit(2);
        argv[0] = compiler;
        for (i = 0; i < args.n; i++) argv[i + 1] = args.v[i];
        argv[1 + args.n] = (char *)"-o";
        argv[2 + args.n] = out_path;
        argv[3 + args.n] = in_path;
        argv[4 + args.n] = NULL;
        memset(&opt, 0, sizeof opt);
        opt.stdin_inherit = 1;
        opt.stdout_inherit = 0;
        opt.stderr_inherit = 0;
        opt.cwd = tmpdir;
        snprintf(timeout_str, sizeof timeout_str, "%lld", timeout);
        {
            /* timeout in seconds; timeout_ms fits int for <= 3600s */
            long long tms = timeout * 1000;
            opt.timeout_ms = (int)(tms > INT_MAX ? INT_MAX : tms);
        }
        (void)timeout_str;
        started = wc3_monotonic();
        rc = wc3_proc_run(argv, &opt, &res);
        elapsed = wc3_monotonic() - started;
        free(argv);
        if (res.spawn_failed && !res.timed_out) {
            set_err(err, errcap, "compiler launch failed");
            goto fail;
        }
    }
    out->rc = rc;
    out->elapsed = elapsed;
    out->out = (uint8_t *)res.out;
    out->out_len = res.out_len;
    res.out = NULL;
    if (res.timed_out) {
        static const char note[] = "\nremote compile timed out\n";
        size_t el = res.err_len;
        uint8_t *combined = malloc(el + sizeof note);
        if (!combined) exit(2);
        if (el && res.err) memcpy(combined, res.err, el);
        memcpy(combined + el, note, sizeof note);
        out->rc = 124;
        out->err = combined;
        out->err_len = el + sizeof note - 1;
        free(res.err);
        res.err = NULL;
    } else {
        out->err = (uint8_t *)res.err;
        out->err_len = res.err_len;
        res.err = NULL;
    }
    wc3_proc_result_free(&res);
    if (out->rc == 0) {
        size_t obj_len = 0;
        char *obj_raw = wc3_read_file(out_path, &obj_len);
        if (!obj_raw) {
            set_err(err, errcap, "object file missing: %s", out_path);
            goto fail;
        }
        {
            uint8_t *compressed = NULL;
            size_t compressed_len = 0;
            if (wc3_zlib_compress((const uint8_t *)obj_raw, obj_len,
                                  &compressed, &compressed_len) != 0) {
                free(obj_raw);
                set_err(err, errcap, "object compress failed");
                goto fail;
            }
            out->obj = compressed;
            out->obj_len = compressed_len;
        }
        free(obj_raw);
    }
    ok = 1;
fail:
    if (tmpdir) {
        wc3_remove_tree(tmpdir);
        free(tmpdir);
    }
    free(in_path);
    free(out_path);
    free(name);
    free(compiler);
    sv_free(&args);
    if (!ok) compile_result_free(out);
    return ok;
}

int main(void)
{
    uint8_t len4[4];
    uint8_t len8[8];
    uint32_t header_len;
    uint64_t data_len;
    uint8_t *header_bytes = NULL;
    Jv *header = NULL;
    uint8_t *compressed = NULL;
    uint8_t *source = NULL;
    size_t source_len = 0;
    const char *ndk_root_raw;
    const char *tmp_root_raw;
    char *tmp_root;
    CompileResult result;
    char err[2048];
    char jerr[256];

#if CI_WINDOWS
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    ndk_root_raw = getenv("WC3_DIST_NDK_ROOT");
    if (!ndk_root_raw) ndk_root_raw = "E:\\Android\\Sdk\\ndk\\29.0.14206865";
    tmp_root_raw = getenv("WC3_DIST_TMP");
    if (!tmp_root_raw) tmp_root_raw = "E:\\wc3-dist\\tmp";
    tmp_root = xstrdup(tmp_root_raw);
    err[0] = 0;
    jerr[0] = 0;
    memset(&result, 0, sizeof result);

    if (read_exact(len4, 4) != 0) {
        send_error("short read");
        free(tmp_root);
        return 0;
    }
    header_len = get_be32(len4);
    if (header_len == 0 || header_len > MAX_HEADER) {
        send_error("bad header length");
        free(tmp_root);
        return 0;
    }
    header_bytes = malloc((size_t)header_len + 1);
    if (!header_bytes) exit(2);
    if (read_exact(header_bytes, header_len) != 0) {
        send_error("short read");
        free(header_bytes);
        free(tmp_root);
        return 0;
    }
    header_bytes[header_len] = 0;
    if (!utf8_valid(header_bytes, header_len)) {
        send_error("'utf-8' codec can't decode header");
        free(header_bytes);
        free(tmp_root);
        return 0;
    }
    header = jv_parse((const char *)header_bytes, header_len, jerr,
                      sizeof jerr);
    if (!header) {
        char m[512];
        snprintf(m, sizeof m, "invalid JSON header: %s", jerr);
        send_error(m);
        free(header_bytes);
        free(tmp_root);
        return 0;
    }
    free(header_bytes);
    header_bytes = NULL;
    if (!jv_is_obj(header)) {
        send_error("header must be a JSON object");
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    if (read_exact(len8, 8) != 0) {
        send_error("short read");
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    data_len = get_be64(len8);
    if (data_len == 0 || data_len > MAX_SOURCE) {
        send_error("bad source length");
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    compressed = malloc((size_t)data_len);
    if (!compressed) exit(2);
    if (read_exact(compressed, (size_t)data_len) != 0) {
        send_error("short read");
        free(compressed);
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    if (wc3_zlib_decompress(compressed, (size_t)data_len, 0, &source,
                            &source_len) != 0) {
        send_error("zlib decompress failed");
        free(compressed);
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    free(compressed);
    compressed = NULL;
    if (!run_compile(header, source, source_len, ndk_root_raw, tmp_root,
                     &result, err, sizeof err)) {
        send_error(err[0] ? err : "compile failed");
        free(source);
        jv_free(header);
        free(tmp_root);
        return 0;
    }
    send_response(result.rc, result.out, result.out_len, result.err,
                  result.err_len, result.elapsed, 1, result.obj, result.obj_len);
    compile_result_free(&result);
    free(source);
    jv_free(header);
    free(tmp_root);
    return 0;
}

/* Text scanning and vertex-loop rewriting helpers for parallel_raycast.c.
 * Moved verbatim out of the pass to keep the pass source under R4.  The
 * including translation unit supplies ctype.h, stdarg.h, stdint.h,
 * stdio.h, stdlib.h, string.h and the VERTEX_ and CALL_ macros first. */
#ifndef WC3_LIFT_PARALLEL_RAYCAST_TEXT_H
#define WC3_LIFT_PARALLEL_RAYCAST_TEXT_H

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    char **p;
    size_t n;
    size_t cap;
} PathVec;

static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "parallel_raycast: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    exit(1);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    return q;
}

static void buf_reserve(Buf *b, size_t extra)
{
    size_t need = b->n + extra + 1u;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256u;
    while (cap < need) cap *= 2u;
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

static char *read_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *p;
    size_t n;
    if (!f) die("cannot open %s", path);
    if (fseek(f, 0, SEEK_END) != 0) die("cannot seek %s", path);
    sz = ftell(f);
    if (sz < 0) die("cannot tell %s", path);
    if (fseek(f, 0, SEEK_SET) != 0) die("cannot seek %s", path);
    n = (size_t)sz;
    p = (char *)xmalloc(n + 1u);
    if (n && fread(p, 1, n, f) != n) die("cannot read %s", path);
    if (fclose(f) != 0) die("cannot close %s", path);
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

static const char *path_base(const char *path)
{
    const char *p = path;
    const char *last = path;
    for (; *p; p++) {
        if (*p == '/' || *p == '\\') last = p + 1;
    }
    return last;
}

static char mask_blank(char c)
{
    return (c == '\n' || c == '\r') ? c : ' ';
}

/* Blank comments and literals byte for byte, preserving newlines. */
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

static size_t find_sub(const char *hay, size_t n, size_t start,
                       const char *needle)
{
    size_t len = strlen(needle);
    size_t i;
    if (!len || start > n || len > n - start) return (size_t)-1;
    for (i = start; i + len <= n; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, len) == 0)
            return i;
    }
    return (size_t)-1;
}

static size_t count_sub(const char *hay, size_t n, const char *needle)
{
    size_t count = 0, pos = 0;
    for (;;) {
        pos = find_sub(hay, n, pos, needle);
        if (pos == (size_t)-1) return count;
        count++;
        pos += strlen(needle);
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse the address in the generated spelling GVA(0x6FD53938).  `i` points at
 * the 'G'.  On success `*end` points just past the closing ')'. */
static int parse_gva(const char *s, size_t n, size_t i, uint32_t *out,
                     size_t *end)
{
    if (i + 4u > n || memcmp(s + i, "GVA(", 4u) != 0) return 0;
    size_t k = i + 4u;
    if (k + 2u > n || s[k] != '0' || (s[k + 1u] != 'x' &&
                                       s[k + 1u] != 'X'))
        return 0;
    k += 2u;
    uint32_t v = 0;
    unsigned digits = 0;
    for (; k < n; k++) {
        int d = hex_value(s[k]);
        if (d < 0) break;
        if (digits >= 8u) return 0;
        v = (v << 4) | (uint32_t)d;
        digits++;
    }
    if (!digits || k >= n || s[k] != ')') return 0;
    *out = v;
    *end = k + 1u;
    return 1;
}

static int find_function_body(const char *masked, size_t n, const char *sig,
                              size_t *open_out, size_t *close_out)
{
    size_t count = count_sub(masked, n, sig);
    if (count == 0) return 0;
    if (count != 1) return -1;
    size_t pos = find_sub(masked, n, 0, sig);
    if (pos == (size_t)-1) return -1;
    size_t open = pos + strlen(sig);
    while (open < n && (masked[open] == ' ' || masked[open] == '\t' ||
                        masked[open] == '\r' || masked[open] == '\n'))
        open++;
    if (open >= n || masked[open] != '{') return -1;
    int depth = 0;
    for (size_t i = open; i < n; i++) {
        if (masked[i] == '{') depth++;
        else if (masked[i] == '}') {
            depth--;
            if (depth == 0) {
                *open_out = open;
                *close_out = i;
                return 1;
            }
        }
    }
    return -1;
}

/* Replace only GVA(0x6FD53938..0x6FD53968) inside one function body.  The
 * generated text uses these addresses for every shared vertex global; no
 * local stack access has this form. */
static void replace_vertex_globals(const char *s, const char *mask,
                                   size_t begin, size_t end, Buf *out,
                                   unsigned *replaced)
{
    size_t last = begin;
    size_t i = begin;
    while (i < end) {
        uint32_t addr = 0;
        size_t after = 0;
        if (mask[i] == 'G' && parse_gva(mask, end, i, &addr, &after) &&
            addr >= VERTEX_GLOBAL_FIRST && addr <= VERTEX_GLOBAL_LAST) {
            buf_add(out, s + last, i - last);
            char tmp[64];
            snprintf(tmp, sizeof tmp, "wc3_vertex_global(c, 0x%08Xu)", addr);
            buf_str(out, tmp);
            (*replaced)++;
            i = after;
            last = after;
            continue;
        }
        i++;
    }
    buf_add(out, s + last, end - last);
}

static int insert_include(const char *text, size_t n, const char *include,
                          Buf *out, char *err, size_t errn)
{
    if (find_sub(text, n, 0, include) != (size_t)-1) {
        buf_add(out, text, n);
        return 1;
    }
    size_t anchor = find_sub(text, n, 0, RAY_INCLUDE);
    if (anchor == (size_t)-1)
        anchor = find_sub(text, n, 0, DIRECT_INCLUDE);
    if (anchor == (size_t)-1)
        anchor = find_sub(text, n, 0, CPU_INCLUDE);
    if (anchor == (size_t)-1) {
        snprintf(err, errn, "no %s, %s or %s include to anchor %s",
                 DIRECT_INCLUDE, RAY_INCLUDE, CPU_INCLUDE, include);
        return 0;
    }
    size_t at = anchor;
    while (at < n && text[at] != '\n') at++;
    if (at < n) at++;
    buf_add(out, text, at);
    if (at > 0 && text[at - 1u] != '\n') buf_str(out, "\n");
    buf_str(out, include);
    buf_str(out, "\n");
    buf_add(out, text + at, n - at);
    return 1;
}

static int insert_vertex_include(const char *text, size_t n, Buf *out,
                                 char *err, size_t errn)
{
    return insert_include(text, n, VERTEX_INCLUDE, out, err, errn);
}

/* Rewrite the two vertex loop bodies and add their entry guards.  Files with
 * neither function are copied unchanged.  A file with one of the two is
 * rejected: silently losing half of the optimization is worse than a build
 * failure. */
static int rewrite_vertex_text(const char *text, size_t n, Buf *out,
                               size_t *sites_out, char *err, size_t errn)
{
    char *masked = (char *)xmalloc(n + 1u);
    size_t copies, transforms;
    Buf with_include = {0};
    Buf final = {0};

    *sites_out = 0;
    mask_code(text, n, masked);
    copies = count_sub(masked, n, VERTEX_COPY_SIG);
    transforms = count_sub(masked, n, VERTEX_XFORM_SIG);
    if (copies == 0 && transforms == 0) {
        free(masked);
        buf_add(out, text, n);
        return 1;
    }
    if (copies != 1 || transforms != 1) {
        snprintf(err, errn,
                 "expected one copy and one transform loop, found %zu/%zu",
                 copies, transforms);
        free(masked);
        return 0;
    }
    if (count_sub(masked, n, "wc3_parallel_vertex_try") != 0) {
        snprintf(err, errn, "vertex guard already present");
        free(masked);
        return 0;
    }
    free(masked);

    if (!insert_vertex_include(text, n, &with_include, err, errn)) return 0;

    masked = (char *)xmalloc(with_include.n + 1u);
    mask_code(with_include.p ? with_include.p : "", with_include.n, masked);
    size_t open1 = 0, close1 = 0, open2 = 0, close2 = 0;
    if (find_function_body(masked, with_include.n, VERTEX_COPY_SIG,
                           &open1, &close1) != 1 ||
        find_function_body(masked, with_include.n, VERTEX_XFORM_SIG,
                           &open2, &close2) != 1) {
        snprintf(err, errn, "cannot delimit both vertex loop bodies");
        free(masked);
        free(with_include.p);
        return 0;
    }

    if (open1 >= open2) {
        snprintf(err, errn, "unexpected vertex loop order");
        free(masked);
        free(with_include.p);
        return 0;
    }

    size_t pos = 0;
    unsigned replaced = 0;
    for (unsigned body = 0; body < 2u; body++) {
        size_t open = body ? open2 : open1;
        size_t close = body ? close2 : close1;
        const char *guard = body ? VERTEX_GUARD_XFORM : VERTEX_GUARD_COPY;
        /* The transform function has an internal back-edge to
         * L_6F1417F0:, so its guard must be before that label.  Otherwise a
         * sequential call would re-enter the wrapper from inside its own
         * loop.  The copy function has no such label; keep its XMM declaration
         * in front of the guard when the later xmm_local pass provided one. */
        size_t guard_at = open + 1u;
        if (body) {
            size_t label = find_sub(masked, close, open + 1u,
                                    "L_6F1417F0:");
            if (label == (size_t)-1) {
                snprintf(err, errn, "transform loop label missing");
                free(final.p);
                free(masked);
                free(with_include.p);
                return 0;
            }
            guard_at = label;
        } else {
            size_t decl = find_sub(masked, close, open + 1u, "XMM ");
            if (decl != (size_t)-1) {
                size_t q = decl;
                while (q < close && with_include.p[q] != '\n') q++;
                if (q < close) guard_at = q + 1u;
            }
        }

        buf_add(&final, with_include.p + pos, guard_at - pos);
        buf_str(&final, guard);
        unsigned before = replaced;
        replace_vertex_globals(with_include.p, masked, guard_at, close,
                               &final, &replaced);
        if (replaced == before) {
            snprintf(err, errn, "vertex body %u has no shared-global access",
                     body);
            free(final.p);
            free(masked);
            free(with_include.p);
            return 0;
        }
        buf_add(&final, with_include.p + close, 1);
        pos = close + 1u;
    }
    buf_add(&final, with_include.p + pos, with_include.n - pos);
    free(masked);
    free(with_include.p);

    *out = final;
    *sites_out = 2;
    return 1;
}

/* Add the entry guard to the stride-3 triangle loop.  Files without the
 * function are copied unchanged; a file with more than one body is rejected
 * so a duplicated definition cannot silently skip the optimization. */

#endif /* WC3_LIFT_PARALLEL_RAYCAST_TEXT_H */

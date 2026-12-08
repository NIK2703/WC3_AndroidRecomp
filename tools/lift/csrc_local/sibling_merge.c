/* sibling_merge.c - merge proven sibling fragments into one host function.
 *
 * The closure pass lifts every direct jump target as a separate generated
 * function.  When a target is only reached by tail jumps from another lifted
 * function, that split costs a dispatcher round trip and repeats the same
 * guest instructions.  This pass merges an explicit, reviewed group of
 * fragments into its canonical entry and turns intra-group tail jumps into
 * gotos.
 *
 * The pass is deliberately conservative:
 *   - every merged fragment must be named on --allow;
 *   - the canonical entry is the lowest address in the group;
 *   - all fragments must live in one generated C file;
 *   - a non-canonical fragment is rejected if any function outside the group
 *     names its L_<va> symbol, dispatches to its VA, or jumps to it.
 *
 * It does not guess entry points and it does not run automatically in the
 * corpus loop.  A group is enabled only after the caller has checked that the
 * address is a fragment, not a real guest entry.
 *
 *   sibling_merge --in closed.c --out closed.merged.c \
 *       --allow 0x6F1BB6F0,0x6F1BB8C0,0x6F1BB8F0,0x6F1BB90B, \
 *               0x6F1BB92E,0x6F1BB971,0x6F1BB97E \
 *       --list corpus.list.h --list-out corpus.list.merged.h \
 *       --stats sibling_merge.json [--jobs N]
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#define MAX_JOBS 64

static size_t g_jobs;

static size_t default_jobs(void)
{
#if defined(_WIN32)
    SYSTEM_INFO si;
    size_t n;
    GetSystemInfo(&si);
    n = (size_t)si.dwNumberOfProcessors;
    if (n < 1) n = 1;
    if (n > MAX_JOBS) n = MAX_JOBS;
    return n;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > MAX_JOBS) n = MAX_JOBS;
    return (size_t)n;
#endif
}

static size_t jobs_default(void)
{
    if (!g_jobs)
        g_jobs = default_jobs();
    return g_jobs;
}

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    uint32_t va;
    size_t start;      /* first byte of "void" */
    size_t body;       /* first byte after '{' */
    size_t end;        /* position of '}' */
    size_t finish;     /* first byte after '}' */
    uint32_t min_va;   /* lowest guest address emitted in the body */
    uint32_t max_va;   /* highest guest address emitted in the body */
    int prologue;      /* starts with push ebp; mov ebp, esp */
} Fn;

typedef struct {
    Fn *v;
    int n;
    int cap;
    int *by_va;        /* indices into v, sorted by guest address */
} Fns;

typedef struct {
    uint32_t *v;
    int n;
    int cap;
} Vas;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("sibling_merge: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        die("out of memory (%zu bytes)", n);
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q)
        die("out of memory (%zu bytes)", n);
    return q;
}

static void buf_grow(Buf *b, size_t extra)
{
    size_t need = b->n + extra + 1;
    if (need <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need)
        cap *= 2;
    b->p = (char *)xrealloc(b->p, cap);
    b->cap = cap;
}

static void buf_add(Buf *b, const char *s, size_t n)
{
    buf_grow(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_puts(Buf *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

static void buf_addf(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        die("vsnprintf failed");
    buf_grow(b, (size_t)n);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->n += (size_t)n;
}

static void json_escape(Buf *b, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    for (; *p; p++) {
        switch (*p) {
        case '"':  buf_puts(b, "\\\""); break;
        case '\\': buf_puts(b, "\\\\"); break;
        case '\b': buf_puts(b, "\\b"); break;
        case '\f': buf_puts(b, "\\f"); break;
        case '\n': buf_puts(b, "\\n"); break;
        case '\r': buf_puts(b, "\\r"); break;
        case '\t': buf_puts(b, "\\t"); break;
        default:
            if (*p < 0x20)
                buf_addf(b, "\\u%04x", (unsigned)*p);
            else
                buf_add(b, (const char *)p, 1);
            break;
        }
    }
}

static char *read_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        die("cannot open %s: %s", path, strerror(errno));
    if (fseek(f, 0, SEEK_END) != 0)
        die("cannot seek %s", path);
    long len = ftell(f);
    if (len < 0)
        die("cannot tell %s", path);
    if (fseek(f, 0, SEEK_SET) != 0)
        die("cannot rewind %s", path);
    char *p = (char *)xmalloc((size_t)len + 1);
    if (len > 0 && fread(p, 1, (size_t)len, f) != (size_t)len)
        die("cannot read %s", path);
    fclose(f);
    p[len] = 0;
    if (out_n)
        *out_n = (size_t)len;
    return p;
}

static void write_file(const char *path, const char *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        die("cannot create %s: %s", path, strerror(errno));
    if (n && fwrite(p, 1, n, f) != n)
        die("cannot write %s", path);
    if (fclose(f) != 0)
        die("cannot close %s", path);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int parse_hex8(const char *s, size_t n, size_t at, uint32_t *out)
{
    if (at + 8 > n)
        return 0;
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) {
        int h = hexval((unsigned char)s[at + i]);
        if (h < 0)
            return 0;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return 1;
}

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno || end == s || v > 0xFFFFFFFFul)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static void vas_add(Vas *a, uint32_t v)
{
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->v = (uint32_t *)xrealloc(a->v, (size_t)a->cap * sizeof(*a->v));
    }
    a->v[a->n++] = v;
}

static int vas_has(const Vas *a, uint32_t v)
{
    for (int i = 0; i < a->n; i++)
        if (a->v[i] == v)
            return 1;
    return 0;
}

static int vas_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void vas_sort(Vas *a)
{
    if (a->n > 1)
        qsort(a->v, (size_t)a->n, sizeof(*a->v), vas_cmp);
}

static int fn_cmp(const void *a, const void *b)
{
    const Fn *x = (const Fn *)a;
    const Fn *y = (const Fn *)b;
    return (x->start > y->start) - (x->start < y->start);
}

static const Fns *g_by_va_fs;

static int fn_va_idx_cmp(const void *a, const void *b)
{
    int x = *(const int *)a;
    int y = *(const int *)b;
    uint32_t xv = g_by_va_fs->v[x].va;
    uint32_t yv = g_by_va_fs->v[y].va;
    return (xv > yv) - (xv < yv);
}

static void fns_add(Fns *a, Fn f)
{
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 64;
        a->v = (Fn *)xrealloc(a->v, (size_t)a->cap * sizeof(*a->v));
    }
    a->v[a->n++] = f;
}

static size_t skip_block_comment(const char *s, size_t n, size_t i)
{
    i += 2;
    while (i + 1 < n) {
        if (s[i] == '*' && s[i + 1] == '/')
            return i + 2;
        i++;
    }
    return n;
}

static size_t skip_line_comment(const char *s, size_t n, size_t i)
{
    while (i < n && s[i] != '\n')
        i++;
    return i;
}

static size_t skip_string(const char *s, size_t n, size_t i)
{
    char q = s[i++];
    while (i < n) {
        if (s[i] == '\\') {
            i += 2;
            continue;
        }
        if (s[i] == q)
            return i + 1;
        i++;
    }
    return n;
}

static size_t match_brace(const char *s, size_t n, size_t open)
{
    int depth = 1;
    for (size_t i = open + 1; i < n;) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            i = skip_block_comment(s, n, i);
            continue;
        }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            i = skip_line_comment(s, n, i);
            continue;
        }
        if (s[i] == '"' || s[i] == '\'') {
            i = skip_string(s, n, i);
            continue;
        }
        if (s[i] == '{')
            depth++;
        else if (s[i] == '}') {
            depth--;
            if (depth == 0)
                return i;
        }
        i++;
    }
    return n;
}

static int parse_functions(const char *s, size_t n, Fns *out)
{
    for (size_t i = 0; i + 7 < n;) {
        const char *p = strstr(s + i, "void L_");
        if (!p)
            break;
        size_t at = (size_t)(p - s);
        if (at > 0 && s[at - 1] != '\n' && s[at - 1] != '\r') {
            i = at + 1;
            continue;
        }
        uint32_t va;
        if (!parse_hex8(s, n, at + 7, &va)) {
            i = at + 1;
            continue;
        }
        size_t j = at + 15;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j >= n || s[j] != '(') {
            i = at + 1;
            continue;
        }
        size_t open = j;
        while (open < n && s[open] != '{' && s[open] != ';')
            open++;
        if (open >= n || s[open] == ';') {
            i = at + 1;
            continue;
        }
        size_t close = match_brace(s, n, open);
        if (close >= n)
            die("unterminated function at 0x%08X", va);
        Fn f;
        f.va = va;
        f.start = at;
        f.body = open + 1;
        f.end = close;
        f.finish = close + 1;
        f.min_va = va;
        f.max_va = va;
        f.prologue = 0;
        fns_add(out, f);
        i = close + 1;
    }
    if (out->n > 1)
        qsort(out->v, (size_t)out->n, sizeof(*out->v), fn_cmp);
    out->by_va = (int *)xmalloc((size_t)out->n * sizeof(*out->by_va));
    for (int i = 0; i < out->n; i++)
        out->by_va[i] = i;
    g_by_va_fs = out;
    if (out->n > 1)
        qsort(out->by_va, (size_t)out->n, sizeof(*out->by_va), fn_va_idx_cmp);
    return 1;
}

static int fn_index(const Fns *fs, uint32_t va)
{
    if (fs->by_va && fs->n > 0) {
        int lo = 0, hi = fs->n;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            uint32_t mv = fs->v[fs->by_va[mid]].va;
            if (mv < va)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < fs->n && fs->v[fs->by_va[lo]].va == va)
            return fs->by_va[lo];
        return -1;
    }
    for (int i = 0; i < fs->n; i++)
        if (fs->v[i].va == va)
            return i;
    return -1;
}

/* Index of the first function whose guest address is greater than hi. */
static int fn_next_after(const Fns *fs, uint32_t hi)
{
    if (!fs->by_va || fs->n <= 0)
        return -1;
    int lo = 0, h = fs->n;
    while (lo < h) {
        int mid = lo + (h - lo) / 2;
        uint32_t mv = fs->v[fs->by_va[mid]].va;
        if (mv <= hi)
            lo = mid + 1;
        else
            h = mid;
    }
    return lo < fs->n ? fs->by_va[lo] : -1;
}

static int range_has(const char *s, size_t a, size_t b, const char *needle)
{
    size_t nlen = strlen(needle);
    if (a > b || nlen == 0 || b - a < nlen)
        return 0;
    const char *p = s + a;
    const char *end = s + b - nlen;
    while (p <= end) {
        const char *q = (const char *)memchr(p, needle[0], (size_t)(end - p) + 1);
        if (!q)
            return 0;
        if (!memcmp(q, needle, nlen))
            return 1;
        p = q + 1;
    }
    return 0;
}

static int body_has_va_ref(const char *s, size_t a, size_t b, uint32_t va)
{
    char name[32];
    char hex[32];
    snprintf(name, sizeof name, "L_%08X", va);
    snprintf(hex, sizeof hex, "0x%08X", va);
    if (range_has(s, a, b, name))
        return 1;
    /* A raw VA is only a real reference when it follows dispatch/dispatch_jmp. */
    char pat[64];
    snprintf(pat, sizeof pat, "dispatch(c, %s", hex);
    if (range_has(s, a, b, pat))
        return 1;
    snprintf(pat, sizeof pat, "dispatch_jmp(c, %s", hex);
    if (range_has(s, a, b, pat))
        return 1;
    snprintf(pat, sizeof pat, "WC3_DIRECT_CALL");
    if (range_has(s, a, b, pat)) {
        /* The function-level L_<va> check above already catches direct calls. */
    }
    return 0;
}

static int external_refs_serial(const char *s, const Fns *fs, const Vas *group,
                                uint32_t va)
{
    int refs = 0;
    for (int i = 0; i < fs->n; i++) {
        if (vas_has(group, fs->v[i].va))
            continue;
        if (body_has_va_ref(s, fs->v[i].body, fs->v[i].end, va))
            refs++;
    }
    return refs;
}

#if defined(_WIN32)
typedef struct {
    const char *s;
    const Fns *fs;
    const Vas *group;
    uint32_t va;
    volatile LONG next;
    int *counts;
} RefPool;

typedef struct {
    RefPool *pool;
    size_t index;
} RefWorker;

static DWORD WINAPI ref_worker(LPVOID arg)
{
    RefWorker *w = (RefWorker *)arg;
    RefPool *pool = w->pool;
    for (;;) {
        LONG n = InterlockedIncrement(&pool->next) - 1;
        if (n < 0 || n >= pool->fs->n)
            break;
        const Fn *f = &pool->fs->v[(size_t)n];
        if (!vas_has(pool->group, f->va) &&
            body_has_va_ref(pool->s, f->body, f->end, pool->va))
            pool->counts[w->index]++;
    }
    return 0;
}
#endif

/* The external-reference check used to scan the whole corpus once per
 * fragment, serially.  A full game module is ~300 MB and has ~178k function
 * definitions, so this is the dominant cost of a merge.  Split the function
 * list across cores; each worker owns a private counter and the caller sums
 * them, so the scan itself stays read-only. */
static int external_refs(const char *s, const Fns *fs, const Vas *group,
                         uint32_t va)
{
    size_t jobs = jobs_default();
    if (jobs > (size_t)fs->n)
        jobs = (size_t)fs->n;
    if (jobs <= 1)
        return external_refs_serial(s, fs, group, va);

#if defined(_WIN32)
    RefPool pool;
    RefWorker *workers = (RefWorker *)xmalloc(jobs * sizeof(*workers));
    HANDLE *threads = (HANDLE *)xmalloc(jobs * sizeof(*threads));
    int *counts = (int *)calloc(jobs, sizeof(*counts));
    if (!counts)
        die("out of memory");

    memset(&pool, 0, sizeof(pool));
    pool.s = s;
    pool.fs = fs;
    pool.group = group;
    pool.va = va;
    pool.next = -1;
    pool.counts = counts;

    for (size_t i = 0; i < jobs; i++) {
        workers[i].pool = &pool;
        workers[i].index = i;
        threads[i] = CreateThread(NULL, 0, ref_worker, &workers[i], 0, NULL);
        if (!threads[i])
            die("cannot create worker thread");
    }
    WaitForMultipleObjects((DWORD)jobs, threads, TRUE, INFINITE);
    for (size_t i = 0; i < jobs; i++)
        CloseHandle(threads[i]);

    int refs = 0;
    for (size_t i = 0; i < jobs; i++)
        refs += counts[i];
    free(counts);
    free(workers);
    free(threads);
    return refs;
#else
    return external_refs_serial(s, fs, group, va);
#endif
}

/* Calls are not tail jumps: they need a fresh host frame and the callee's
 * prologue.  A fragment has no prologue, so a call to it must keep the
 * fragment as a real symbol. */
static int internal_calls(const char *s, const Fns *fs, const Vas *group,
                          uint32_t va)
{
    int calls = 0;
    for (int i = 0; i < fs->n; i++) {
        if (!vas_has(group, fs->v[i].va))
            continue;
        size_t a = fs->v[i].body;
        size_t b = fs->v[i].end;
        for (size_t j = a; j + 15 < b; j++) {
            uint32_t target = 0;
            if (!strncmp(s + j, "WC3_DIRECT_CALL", 15)) {
                target = 0;
                for (size_t k = j + 15; k + 10 < b && k < j + 120; k++) {
                    if (s[k] == 'L' && s[k + 1] == '_' &&
                        parse_hex8(s, b, k + 2, &target))
                        break;
                }
                if (target == va)
                    calls++;
            } else if (!strncmp(s + j, "dispatch(c, 0x", 14)) {
                if (parse_hex8(s, b, j + 14, &target) && target == va)
                    calls++;
            }
        }
    }
    return calls;
}

static int line_is_decl(const char *line, size_t len)
{
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        i++;
    if (i >= len || line[i] == '\n' || line[i] == '\r')
        return 0;
    const char *p = line + i;
    size_t n = len - i;
    if (n >= 16 && !strncmp(p, "uint32_t esp =", 14))
        return 1;
    if (n >= 22 && !strncmp(p, "XMM _wc3_xmm_local[", 19))
        return 1;
    if (n >= 27 && !strncmp(p, "double st[8]; int x87_base;", 27))
        return 1;
    if (n >= 18 && !strncmp(p, "uint16_t x87_tag;", 17))
        return 1;
    return 0;
}

static void strip_decls(const char *body, size_t len, Buf *out)
{
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && body[j] != '\n')
            j++;
        size_t line_len = j - i;
        int drop = line_is_decl(body + i, line_len);
        if (!drop)
            buf_add(out, body + i, line_len);
        if (j < len)
            buf_add(out, "\n", 1);
        i = j + 1;
    }
}

static int has_decl(const char *body, size_t len, const char *needle)
{
    return range_has(body, 0, len, needle);
}

/* Return the byte after a complete tail construct, or 0 when the construct at
 * `at` does not match the target we are rewriting. */
static size_t tail_end(const char *s, size_t n, size_t at, int is_dispatch,
                       uint32_t target, int *matched)
{
    *matched = 0;
    size_t i = at;
    if (is_dispatch) {
        i += strlen("dispatch_jmp(c, 0x");
        uint32_t v;
        if (!parse_hex8(s, n, i, &v) || v != target)
            return 0;
        i += 8;
        if (i < n && (s[i] == 'u' || s[i] == 'U'))
            i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != ')')
            return 0;
        i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != ';')
            return 0;
        i++;
    } else {
        i += strlen("WC3_DIRECT_TAIL");
        if (i < n && s[i] != '(')
            return 0;
        i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i + 2 > n || s[i] != 'L' || s[i + 1] != '_')
            return 0;
        uint32_t v;
        if (!parse_hex8(s, n, i + 2, &v) || v != target)
            return 0;
        i += 10;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != ',')
            return 0;
        i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != 'c')
            return 0;
        i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != ')')
            return 0;
        i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t'))
            i++;
        if (i >= n || s[i] != ';')
            return 0;
        i++;
    }
    size_t after_semi = i;
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i + 6 <= n && !strncmp(s + i, "return", 6)) {
        size_t j = i + 6;
        while (j < n && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j < n && s[j] == ';') {
            *matched = 1;
            return j + 1;
        }
    }
    /* A tail macro without `return` is still a transfer. */
    *matched = 1;
    return after_semi;
}

static int line_comment_info(const char *s, size_t a, size_t b, uint32_t *out,
                             size_t *text_at, size_t *text_n)
{
    for (size_t i = a; i + 11 < b; i++) {
        if (s[i] != '/' || s[i + 1] != '*')
            continue;
        size_t j = i + 2;
        while (j < b && (s[j] == ' ' || s[j] == '\t'))
            j++;
        if (j + 1 < b && s[j] == '0' && (s[j + 1] == 'x' || s[j + 1] == 'X'))
            j += 2;
        if (!parse_hex8(s, b, j, out))
            continue;
        size_t k = j + 8;
        while (k < b && (s[k] == ' ' || s[k] == '\t'))
            k++;
        if (k >= b || s[k] != ':')
            continue;
        k++;
        while (k < b && (s[k] == ' ' || s[k] == '\t'))
            k++;
        size_t e = k;
        while (e + 1 < b && !(s[e] == '*' && s[e + 1] == '/'))
            e++;
        if (e + 1 >= b)
            continue;
        while (e > k && (s[e - 1] == ' ' || s[e - 1] == '\t'))
            e--;
        if (text_at)
            *text_at = k;
        if (text_n)
            *text_n = e - k;
        return 1;
    }
    return 0;
}

static int line_comment_va(const char *s, size_t a, size_t b, uint32_t *out)
{
    return line_comment_info(s, a, b, out, NULL, NULL);
}

static int text_is(const char *s, size_t at, size_t n, const char *lit)
{
    size_t m = strlen(lit);
    return n == m && !memcmp(s + at, lit, m);
}

/* Fill the extent metadata used by the structural auto-merge.  The emitted C
 * carries the guest address of every instruction in its trailing comment, so
 * the highest and lowest emitted address are the decoded extent.  A canonical
 * entry is recognized by the same prologue the lifter emits for every real
 * frame-using function: push ebp followed by mov ebp, esp. */
static void annotate_functions(const char *s, Fns *fs)
{
    for (int fi = 0; fi < fs->n; fi++) {
        Fn *f = &fs->v[fi];
        f->min_va = 0xFFFFFFFFu;
        f->max_va = 0;
        f->prologue = 0;
        int first_push = 0;
        int saw_mov = 0;
        int comments = 0;
        size_t i = f->body;
        while (i < f->end) {
            size_t j = i;
            while (j < f->end && s[j] != '\n')
                j++;
            uint32_t va;
            size_t ta = 0, tn = 0;
            if (line_comment_info(s, i, j, &va, &ta, &tn)) {
                if (va < f->min_va)
                    f->min_va = va;
                if (va > f->max_va)
                    f->max_va = va;
                if (comments == 0 && text_is(s, ta, tn, "push ebp"))
                    first_push = 1;
                if (comments > 0 && comments < 4 && text_is(s, ta, tn, "mov ebp, esp"))
                    saw_mov = 1;
                comments++;
            }
            i = j < f->end ? j + 1 : j;
        }
        if (f->min_va == 0xFFFFFFFFu)
            f->min_va = f->max_va = f->va;
        if (first_push && saw_mov)
            f->prologue = 1;
    }
}

static void collect_tail_targets(const char *s, const Fns *fs, const Vas *group,
                                 Vas *targets)
{
    for (int i = 0; i < fs->n; i++) {
        if (!vas_has(group, fs->v[i].va))
            continue;
        size_t a = fs->v[i].body;
        size_t b = fs->v[i].end;
        for (size_t j = a; j + 18 < b; j++) {
            uint32_t v;
            if (!strncmp(s + j, "dispatch_jmp(c, 0x", 18) &&
                parse_hex8(s, b, j + 18, &v) && !vas_has(targets, v))
                vas_add(targets, v);
            if (!strncmp(s + j, "WC3_DIRECT_TAIL(", 16)) {
                size_t k = j + 16;
                while (k < b && (s[k] == ' ' || s[k] == '\t'))
                    k++;
                if (k + 10 <= b && s[k] == 'L' && s[k + 1] == '_' &&
                    parse_hex8(s, b, k + 2, &v) && !vas_has(targets, v))
                    vas_add(targets, v);
            }
        }
    }
}

/* Cache all direct tail targets once.  A group walk otherwise rescans the
 * same fragment bodies on every extension step. */
static Vas *build_tail_targets(const char *s, const Fns *fs)
{
    Vas *tails = (Vas *)xmalloc((size_t)fs->n * sizeof(*tails));
    memset(tails, 0, (size_t)fs->n * sizeof(*tails));
    for (int i = 0; i < fs->n; i++) {
        size_t a = fs->v[i].body;
        size_t b = fs->v[i].end;
        for (size_t j = a; j + 18 < b; j++) {
            uint32_t v;
            if (!strncmp(s + j, "dispatch_jmp(c, 0x", 18) &&
                parse_hex8(s, b, j + 18, &v) && !vas_has(&tails[i], v))
                vas_add(&tails[i], v);
            if (!strncmp(s + j, "WC3_DIRECT_TAIL(", 16)) {
                size_t k = j + 16;
                while (k < b && (s[k] == ' ' || s[k] == '\t'))
                    k++;
                if (k + 10 <= b && s[k] == 'L' && s[k + 1] == '_' &&
                    parse_hex8(s, b, k + 2, &v) && !vas_has(&tails[i], v))
                    vas_add(&tails[i], v);
            }
        }
    }
    return tails;
}

typedef struct {
    uint32_t target;
    int source;        /* -1 for an extra reference file such as seed.c */
    unsigned char call;
} Ref;

typedef struct {
    Ref *v;
    size_t n;
    size_t cap;
} Refs;

static void refs_add(Refs *r, uint32_t target, int source, int call)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 4096;
        r->v = (Ref *)xrealloc(r->v, r->cap * sizeof(*r->v));
    }
    r->v[r->n].target = target;
    r->v[r->n].source = source;
    r->v[r->n].call = (unsigned char)call;
    r->n++;
}

static void scan_ref_buffer(const char *s, size_t n, int source, Refs *r)
{
    for (size_t j = 0; j < n;) {
        if (j + 18 <= n && !strncmp(s + j, "dispatch_jmp(c, 0x", 18)) {
            uint32_t v;
            if (parse_hex8(s, n, j + 18, &v))
                refs_add(r, v, source, 0);
            j += 18;
            continue;
        }
        if (j + 14 <= n && !strncmp(s + j, "dispatch(c, 0x", 14)) {
            uint32_t v;
            if (parse_hex8(s, n, j + 14, &v))
                refs_add(r, v, source, 1);
            j += 14;
            continue;
        }
        if (j + 16 <= n && !strncmp(s + j, "WC3_DIRECT_TAIL(", 16)) {
            size_t k = j + 16;
            while (k < n && (s[k] == ' ' || s[k] == '\t'))
                k++;
            uint32_t v;
            if (k + 10 <= n && s[k] == 'L' && s[k + 1] == '_' &&
                parse_hex8(s, n, k + 2, &v))
                refs_add(r, v, source, 0);
            j += 16;
            continue;
        }
        if (j + 15 <= n && !strncmp(s + j, "WC3_DIRECT_CALL", 15)) {
            size_t lim = j + 120 < n ? j + 120 : n;
            size_t k = j + 15;
            while (k + 10 <= lim) {
                if (s[k] == 'L' && s[k + 1] == '_') {
                    uint32_t v;
                    if (parse_hex8(s, n, k + 2, &v))
                        refs_add(r, v, source, 1);
                    break;
                }
                k++;
            }
            j += 15;
            continue;
        }
        j++;
    }
}

static int ref_cmp(const void *a, const void *b)
{
    const Ref *x = (const Ref *)a;
    const Ref *y = (const Ref *)b;
    if (x->target != y->target)
        return (x->target > y->target) - (x->target < y->target);
    if (x->source != y->source)
        return (x->source > y->source) - (x->source < y->source);
    return (int)x->call - (int)y->call;
}

static size_t refs_lower_bound(const Refs *r, uint32_t target)
{
    size_t lo = 0, hi = r->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (r->v[mid].target < target)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void add_missing_labels(const char *body, size_t len, const Vas *targets,
                               Vas *labels, Buf *out)
{
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && body[j] != '\n')
            j++;
        size_t line_len = j - i;
        uint32_t va;
        if (line_comment_va(body, i, j, &va) &&
            vas_has(targets, va) && !vas_has(labels, va)) {
            buf_addf(out, "L_%08X:\n", va);
            vas_add(labels, va);
        }
        buf_add(out, body + i, line_len);
        if (j < len)
            buf_add(out, "\n", 1);
        i = j + 1;
    }
}

static void collect_labels(const char *s, const Fns *fs, const Vas *group,
                           Vas *labels)
{
    for (int i = 0; i < fs->n; i++) {
        if (!vas_has(group, fs->v[i].va))
            continue;
        size_t a = fs->v[i].body;
        size_t b = fs->v[i].end;
        for (size_t j = a; j + 11 <= b; j++) {
            if (s[j] != 'L' || s[j + 1] != '_')
                continue;
            uint32_t v;
            if (!parse_hex8(s, b, j + 2, &v))
                continue;
            size_t k = j + 10;
            while (k < b && (s[k] == ' ' || s[k] == '\t'))
                k++;
            if (k < b && s[k] == ':' && !vas_has(labels, v))
                vas_add(labels, v);
        }
    }
}

typedef struct {
    uint32_t va;
    Buf text;
} Unit;

typedef struct {
    Unit *v;
    int n;
    int cap;
} Units;

static Unit *units_find(Units *u, uint32_t va)
{
    for (int i = 0; i < u->n; i++)
        if (u->v[i].va == va)
            return &u->v[i];
    return NULL;
}

static Unit *units_add(Units *u, uint32_t va)
{
    Unit *p = units_find(u, va);
    if (p)
        return p;
    if (u->n == u->cap) {
        u->cap = u->cap ? u->cap * 2 : 64;
        u->v = (Unit *)xrealloc(u->v, (size_t)u->cap * sizeof(*u->v));
    }
    p = &u->v[u->n++];
    memset(p, 0, sizeof(*p));
    p->va = va;
    return p;
}

static int unit_cmp(const void *a, const void *b)
{
    const Unit *x = (const Unit *)a;
    const Unit *y = (const Unit *)b;
    return (x->va > y->va) - (x->va < y->va);
}

static void trim_buf(Buf *b)
{
    while (b->n > 0 && (b->p[b->n - 1] == '\n' || b->p[b->n - 1] == '\r' ||
                        b->p[b->n - 1] == ' ' || b->p[b->n - 1] == '\t'))
        b->n--;
    if (b->p)
        b->p[b->n] = 0;
}

static void collect_decls(const char *body, size_t len, Buf *decls)
{
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && body[j] != '\n')
            j++;
        size_t n = j - i;
        if (line_is_decl(body + i, n)) {
            size_t k = i;
            while (k < j && (body[k] == ' ' || body[k] == '\t'))
                k++;
            size_t m = j - k;
            char line[512];
            if (m >= sizeof line)
                die("declaration line is too long");
            memcpy(line, body + k, m);
            line[m] = 0;
            if (!decls->p || !strstr(decls->p, line)) {
                buf_add(decls, line, m);
                buf_add(decls, "\n", 1);
            }
        }
        i = j < len ? j + 1 : j;
    }
}

static int line_is_label(const char *s, size_t a, size_t b, uint32_t *va)
{
    size_t i = a;
    while (i < b && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i + 11 > b || s[i] != 'L' || s[i + 1] != '_' ||
        !parse_hex8(s, b, i + 2, va))
        return 0;
    size_t k = i + 10;
    while (k < b && (s[k] == ' ' || s[k] == '\t'))
        k++;
    return k < b && s[k] == ':';
}

static void parse_units(const char *body, size_t len, Units *units)
{
    Buf clean = {0};
    strip_decls(body, len, &clean);
    size_t i = 0;
    uint32_t current = 0;
    while (i < clean.n) {
        size_t j = i;
        while (j < clean.n && clean.p[j] != '\n')
            j++;
        size_t n = j - i;
        uint32_t va;
        if (line_is_label(clean.p, i, j, &va)) {
            current = 0;
            i = j < clean.n ? j + 1 : j;
            continue;
        }
        if (line_comment_va(clean.p, i, j, &va)) {
            current = va;
            Unit *u = units_add(units, va);
            buf_add(&u->text, clean.p + i, n);
            buf_add(&u->text, "\n", 1);
            i = j < clean.n ? j + 1 : j;
            continue;
        }
        if (current) {
            Unit *u = units_find(units, current);
            if (u) {
                buf_add(&u->text, clean.p + i, n);
                buf_add(&u->text, "\n", 1);
            }
        }
        i = j < clean.n ? j + 1 : j;
    }
    free(clean.p);
    for (int k = 0; k < units->n; k++)
        trim_buf(&units->v[k].text);
}

static int unit_first_comment(const char *s, size_t n, size_t *ta, size_t *tn)
{
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && s[j] != '\n')
            j++;
        uint32_t va;
        if (line_comment_info(s, i, j, &va, ta, tn))
            return 1;
        i = j < n ? j + 1 : j;
    }
    return 0;
}

static int unit_guest_equal(const char *a, const char *b)
{
    size_t an = strlen(a ? a : "");
    size_t bn = strlen(b ? b : "");
    size_t ata = 0, atn = 0, bta = 0, btn = 0;
    int af = unit_first_comment(a ? a : "", an, &ata, &atn);
    int bf = unit_first_comment(b ? b : "", bn, &bta, &btn);
    if (af != bf)
        return 0;
    if (!af)
        return !strcmp(a ? a : "", b ? b : "");
    return atn == btn && !memcmp((a ? a : "") + ata, (b ? b : "") + bta, atn);
}

static void merge_units(Units *dst, Units *src, int *conflict, uint32_t *conflict_va)
{
    for (int i = 0; i < src->n; i++) {
        Unit *s = &src->v[i];
        Unit *d = units_find(dst, s->va);
        if (!d) {
            d = units_add(dst, s->va);
            d->text = s->text;
            memset(&s->text, 0, sizeof(s->text));
        } else if (!unit_guest_equal(d->text.p, s->text.p)) {
            *conflict = 1;
            if (conflict_va)
                *conflict_va = s->va;
        }
    }
}

static void collect_refs(const char *s, const Fns *fs, const Vas *group, Vas *refs)
{
    for (int i = 0; i < fs->n; i++) {
        if (!vas_has(group, fs->v[i].va))
            continue;
        size_t a = fs->v[i].body;
        size_t b = fs->v[i].end;
        for (size_t j = a; j + 10 <= b; j++) {
            if (s[j] == 'L' && s[j + 1] == '_') {
                uint32_t v;
                if (parse_hex8(s, b, j + 2, &v) && !vas_has(refs, v))
                    vas_add(refs, v);
            }
        }
    }
    Vas targets = {0};
    collect_tail_targets(s, fs, group, &targets);
    for (int i = 0; i < targets.n; i++)
        if (!vas_has(refs, targets.v[i]))
            vas_add(refs, targets.v[i]);
    free(targets.v);
}

static void rewrite_body(const char *s, size_t a, size_t b,
                         const Vas *group, const Vas *locals,
                         uint32_t canonical, Buf *out);

static void build_union_body(const char *s, const Fns *fs, const Vas *group,
                             int canon_idx, Buf *out)
{
    Units units = {0};
    Buf decls = {0};
    Vas refs = {0};
    Vas unit_vas = {0};
    Vas empty = {0};
    int conflict = 0;
    uint32_t conflict_va = 0;

    for (int i = 0; i < group->n; i++) {
        int fi = fn_index(fs, group->v[i]);
        if (fi < 0)
            continue;
        collect_decls(s + fs->v[fi].body, fs->v[fi].end - fs->v[fi].body, &decls);
        Units local = {0};
        parse_units(s + fs->v[fi].body, fs->v[fi].end - fs->v[fi].body, &local);
        merge_units(&units, &local, &conflict, &conflict_va);
        for (int k = 0; k < local.n; k++)
            free(local.v[k].text.p);
        free(local.v);
    }
    qsort(units.v, (size_t)units.n, sizeof(*units.v), unit_cmp);

    collect_refs(s, fs, group, &refs);
    for (int i = 0; i < units.n; i++)
        vas_add(&unit_vas, units.v[i].va);
    if (conflict)
        die("group L_%08X: fragments disagree on guest instruction at 0x%08X",
            fs->v[canon_idx].va, conflict_va);

    buf_add(out, decls.p ? decls.p : "", decls.n);
    Buf rewritten = {0};
    for (int i = 0; i < units.n; i++) {
        Unit *u = &units.v[i];
        if (vas_has(&refs, u->va))
            buf_addf(out, "L_%08X:\n", u->va);
        rewritten.n = 0;
        if (rewritten.p)
            rewritten.p[0] = 0;
        rewrite_body(u->text.p, 0, u->text.n, &empty, &unit_vas, 0, &rewritten);
        buf_add(out, rewritten.p, rewritten.n);
        buf_add(out, "\n", 1);
    }
    free(rewritten.p);

    for (int i = 0; i < units.n; i++)
        free(units.v[i].text.p);
    free(units.v);
    free(decls.p);
    free(refs.v);
    free(unit_vas.v);
}

static void rewrite_body(const char *s, size_t a, size_t b,
                         const Vas *group, const Vas *locals,
                         uint32_t canonical, Buf *out)
{
    size_t i = a;
    while (i < b) {
        int matched = 0;
        size_t end = 0;
        uint32_t target = 0;
        size_t consume = 0;
        if (i + 18 <= b && !strncmp(s + i, "dispatch_jmp(c, 0x", 18)) {
            uint32_t v;
            if (parse_hex8(s, b, i + 18, &v)) {
                target = v;
                end = tail_end(s, b, i, 1, v, &matched);
                consume = end ? end - i : 0;
            }
        } else if (i + 15 <= b && !strncmp(s + i, "WC3_DIRECT_TAIL", 15)) {
            size_t j = i + 15;
            while (j < b && (s[j] == ' ' || s[j] == '\t'))
                j++;
            if (j < b && s[j] == '(') {
                j++;
                while (j < b && (s[j] == ' ' || s[j] == '\t'))
                    j++;
                uint32_t v;
                if (j + 2 <= b && s[j] == 'L' && s[j + 1] == '_' &&
                    parse_hex8(s, b, j + 2, &v)) {
                    target = v;
                    end = tail_end(s, b, i, 0, v, &matched);
                    consume = end ? end - i : 0;
                }
            }
        }
        if (matched && target != canonical &&
            (vas_has(group, target) || vas_has(locals, target))) {
            if (vas_has(group, target))
                buf_addf(out, "goto S_%08X;", target);
            else
                buf_addf(out, "goto L_%08X;", target);
            i += consume;
            continue;
        }
        buf_add(out, s + i, 1);
        i++;
    }
}

static void build_merged_body(const char *s, const Fns *fs, const Vas *group,
                              int canon_idx, Buf *out)
{
    const Fn *canon = &fs->v[canon_idx];
    Buf rewritten = {0};
    Buf stripped = {0};
    Buf canon_labeled = {0};
    Vas targets = {0};
    Vas labels = {0};
    int need_esp = 0;
    int need_xmm = 0;
    int need_x87 = 0;

    collect_tail_targets(s, fs, group, &targets);
    collect_labels(s, fs, group, &labels);
    add_missing_labels(s + canon->body, canon->end - canon->body,
                       &targets, &labels, &canon_labeled);
    rewrite_body(canon_labeled.p, 0, canon_labeled.n, group, &labels,
                 canon->va, &rewritten);

    if (!has_decl(rewritten.p, rewritten.n, "uint32_t esp"))
        for (int i = 0; i < group->n; i++) {
            int fi = fn_index(fs, group->v[i]);
            if (fi >= 0 && range_has(s, fs->v[fi].body, fs->v[fi].end, "esp"))
                need_esp = 1;
        }
    if (!has_decl(rewritten.p, rewritten.n, "_wc3_xmm_local"))
        for (int i = 0; i < group->n; i++) {
            int fi = fn_index(fs, group->v[i]);
            if (fi >= 0 && range_has(s, fs->v[fi].body, fs->v[fi].end,
                                     "_wc3_xmm_local"))
                need_xmm = 1;
        }
    if (!has_decl(rewritten.p, rewritten.n, "x87_base"))
        for (int i = 0; i < group->n; i++) {
            int fi = fn_index(fs, group->v[i]);
            if (fi >= 0 && range_has(s, fs->v[fi].body, fs->v[fi].end, "x87_"))
                need_x87 = 1;
        }

    if (need_esp)
        buf_puts(out, "\n    uint32_t esp = c->esp;");
    if (need_xmm)
        buf_puts(out, "\n    XMM _wc3_xmm_local[8];");
    if (need_x87)
        buf_puts(out, "\n    double st[8]; int x87_base; uint16_t x87_tag;");
    buf_add(out, rewritten.p, rewritten.n);

    for (int i = 0; i < group->n; i++) {
        int fi = fn_index(fs, group->v[i]);
        if (fi < 0 || fi == canon_idx)
            continue;
        const Fn *f = &fs->v[fi];
        Buf labeled = {0};
        Buf one = {0};
        add_missing_labels(s + f->body, f->end - f->body, &targets, &labels,
                           &labeled);
        strip_decls(labeled.p, labeled.n, &one);
        rewrite_body(one.p, 0, one.n, group, &labels, canon->va, &stripped);
        buf_addf(out, "\n\n/* merged fragment %08X */\nS_%08X:\n", f->va, f->va);
        buf_add(out, stripped.p, stripped.n);
        free(labeled.p);
        free(one.p);
        stripped.n = 0;
        if (stripped.p)
            stripped.p[0] = 0;
    }
    free(rewritten.p);
    free(stripped.p);
    free(canon_labeled.p);
    free(targets.v);
    free(labels.v);
}

typedef struct {
    int canon;
    Vas members;       /* indices into fs->v */
    uint32_t hi;
} Group;

typedef struct {
    Group *v;
    int n;
    int cap;
} Groups;

typedef struct {
    int candidate_groups;
    int merged_groups;
    int merged_fragments;
    int rejected_external;
    int rejected_calls;
} AutoStats;

static void groups_add(Groups *g, Group x)
{
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 64;
        g->v = (Group *)xrealloc(g->v, (size_t)g->cap * sizeof(*g->v));
    }
    g->v[g->n++] = x;
}

/* Grow one structural group from its canonical entry.
 *
 * A closure fragment can only extend the group when it is either already
 * inside the covered guest range, or it is the very next lifted function in
 * guest address order after that range.  There is no byte-radius threshold:
 * `fn_next_after` is an address-order successor, and padding is naturally
 * skipped because it contains no function definition.  Far direct tail calls
 * remain dispatch jumps and are never folded here. */
static void auto_build_group(const Fns *fs, const Vas *tails, int root,
                             const int *owner, uint8_t *in_group,
                             Vas *members, uint32_t *hi)
{
    uint32_t root_va = fs->v[root].va;
    vas_add(members, (uint32_t)root);
    in_group[root] = 1;
    *hi = fs->v[root].max_va;
    int changed = 1;
    while (changed) {
        changed = 0;
        int next_i = fn_next_after(fs, *hi);
        uint32_t next_va = next_i >= 0 ? fs->v[next_i].va : 0;
        for (int k = 0; k < members->n; k++) {
            int fi = (int)members->v[k];
            const Vas *tv = &tails[fi];
            for (int q = 0; q < tv->n; q++) {
                uint32_t t = tv->v[q];
                int j = fn_index(fs, t);
                if (j < 0 || in_group[j] || fs->v[j].prologue ||
                    t < root_va || owner[j] >= 0)
                    continue;
                if (t > *hi && !(next_i >= 0 && t == next_va))
                    continue;
                in_group[j] = 1;
                vas_add(members, (uint32_t)j);
                if (fs->v[j].max_va > *hi)
                    *hi = fs->v[j].max_va;
                changed = 1;
            }
        }
    }
}

static int auto_group_refs(const Fns *fs, const Refs *refs, const Vas *members,
                           int canon, const uint8_t *in_group,
                           int *out_external, int *out_calls)
{
    int external = 0;
    int calls = 0;
    for (int k = 0; k < members->n; k++) {
        int fi = (int)members->v[k];
        if (fi == canon)
            continue;
        uint32_t va = fs->v[fi].va;
        for (size_t r = refs_lower_bound(refs, va);
             r < refs->n && refs->v[r].target == va; r++) {
            if (refs->v[r].call) {
                calls++;
                continue;
            }
            if (refs->v[r].source < 0 ||
                !in_group[refs->v[r].source])
                external++;
        }
    }
    if (out_external)
        *out_external = external;
    if (out_calls)
        *out_calls = calls;
    return external || calls;
}

static int vas_has_sorted(const Vas *a, uint32_t v)
{
    int lo = 0, hi = a->n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (a->v[mid] < v)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < a->n && a->v[lo] == v;
}

static void update_list_removed(const char *in, size_t in_n, const char *out_path,
                                const Vas *removed)
{
    Buf out = {0};
    size_t i = 0;
    while (i < in_n) {
        size_t j = i;
        while (j < in_n && in[j] != '\n')
            j++;
        size_t line_len = j - i;
        int drop = 0;
        for (size_t k = i; k + 11 <= j; k++) {
            if (in[k] != 'X' || in[k + 1] != '(')
                continue;
            uint32_t va;
            if (parse_hex8(in, j, k + 2, &va) && vas_has_sorted(removed, va)) {
                drop = 1;
                break;
            }
        }
        if (!drop) {
            buf_add(&out, in + i, line_len);
            if (j < in_n)
                buf_add(&out, "\n", 1);
        }
        i = j + 1;
    }
    write_file(out_path, out.p, out.n);
    free(out.p);
}

static void write_removed(const char *path, const Vas *removed)
{
    Buf b = {0};
    for (int i = 0; i < removed->n; i++)
        buf_addf(&b, "%08X\n", removed->v[i]);
    write_file(path, b.p, b.n);
    free(b.p);
}

typedef struct {
    const char *s;
    const Fns *fs;
    const Group *groups;
    int ngroups;
    Buf *bodies;
#if defined(_WIN32)
    volatile LONG next;
#else
    int next;
#endif
} BodyCtx;

static void body_ctx_one(BodyCtx *c, int gi)
{
    Vas vgroup = {0};
    const Group *g = &c->groups[gi];
    for (int k = 0; k < g->members.n; k++)
        vas_add(&vgroup, c->fs->v[(int)g->members.v[k]].va);
    build_union_body(c->s, c->fs, &vgroup, g->canon, &c->bodies[gi]);
    free(vgroup.v);
}

#if defined(_WIN32)
static DWORD WINAPI body_worker(LPVOID arg)
{
    BodyCtx *c = (BodyCtx *)arg;
    for (;;) {
        LONG i = InterlockedIncrement(&c->next) - 1;
        if (i >= c->ngroups)
            break;
        body_ctx_one(c, (int)i);
    }
    return 0;
}
#endif

/* Merge every structurally proven group in one pass over the generated C. */
static void auto_merge(const char *s, size_t n, Fns *fs, const Refs *refs,
                       Buf *out, Vas *removed, AutoStats *st)
{
    Vas *tails = build_tail_targets(s, fs);
    int *owner = (int *)xmalloc((size_t)fs->n * sizeof(*owner));
    uint8_t *in_group = (uint8_t *)xmalloc((size_t)fs->n);
    memset(in_group, 0, (size_t)fs->n);
    for (int i = 0; i < fs->n; i++)
        owner[i] = -1;

    Groups groups = {0};
    for (int oi = 0; oi < fs->n; oi++) {
        int root = fs->by_va ? fs->by_va[oi] : oi;
        if (owner[root] >= 0 || !fs->v[root].prologue || tails[root].n == 0)
            continue;
        Vas members = {0};
        uint32_t hi = 0;
        auto_build_group(fs, tails, root, owner, in_group, &members, &hi);
        if (members.n < 2) {
            for (int k = 0; k < members.n; k++)
                in_group[(int)members.v[k]] = 0;
            free(members.v);
            continue;
        }
        st->candidate_groups++;
        int external = 0, calls = 0;
        int bad = auto_group_refs(fs, refs, &members, root, in_group,
                                  &external, &calls);
        for (int k = 0; k < members.n; k++)
            in_group[(int)members.v[k]] = 0;
        if (bad) {
            if (external)
                st->rejected_external++;
            if (calls)
                st->rejected_calls++;
            free(members.v);
            continue;
        }
        Group g;
        g.canon = root;
        g.members = members;
        g.hi = hi;
        int gi = groups.n;
        groups_add(&groups, g);
        for (int k = 0; k < members.n; k++)
            owner[(int)members.v[k]] = gi;
        st->merged_groups++;
        st->merged_fragments += members.n - 1;
    }

    for (int gi = 0; gi < groups.n; gi++)
        for (int k = 0; k < groups.v[gi].members.n; k++) {
            int fi = (int)groups.v[gi].members.v[k];
            if (fi != groups.v[gi].canon)
                vas_add(removed, fs->v[fi].va);
        }
    vas_sort(removed);

    /* Build all canonical bodies independently, then emit them in file order.
     * This is the expensive part of a corpus-wide run; it parallelizes without
     * touching the source or the group ownership map. */
    Buf *bodies = (Buf *)xmalloc((size_t)groups.n * sizeof(*bodies));
    memset(bodies, 0, (size_t)groups.n * sizeof(*bodies));
    BodyCtx bc;
    bc.s = s;
    bc.fs = fs;
    bc.groups = groups.v;
    bc.ngroups = groups.n;
    bc.bodies = bodies;
    bc.next = 0;
    size_t workers = jobs_default();
    if (workers > (size_t)groups.n)
        workers = (size_t)groups.n;
#if defined(_WIN32)
    if (workers > 1) {
        HANDLE *threads = (HANDLE *)xmalloc(workers * sizeof(*threads));
        size_t made = 0;
        for (size_t i = 0; i < workers; i++) {
            threads[i] = CreateThread(NULL, 0, body_worker, &bc, 0, NULL);
            if (!threads[i]) {
                for (size_t k = 0; k < made; k++)
                    CloseHandle(threads[k]);
                free(threads);
                die("cannot create body worker thread");
            }
            made++;
        }
        WaitForMultipleObjects((DWORD)workers, threads, TRUE, INFINITE);
        for (size_t i = 0; i < workers; i++)
            CloseHandle(threads[i]);
        free(threads);
    } else
#endif
    {
        for (int gi = 0; gi < groups.n; gi++)
            body_ctx_one(&bc, gi);
    }

    size_t cursor = 0;
    for (int fi = 0; fi < fs->n; fi++) {
        Fn *f = &fs->v[fi];
        if (f->start < cursor)
            die("overlapping functions at 0x%08X", f->va);
        buf_add(out, s + cursor, f->start - cursor);
        int gi = owner[fi];
        if (gi >= 0 && groups.v[gi].canon == fi) {
            Buf *body = &bodies[gi];
            buf_puts(out, "void L_");
            buf_addf(out, "%08X(CPU *restrict c)\n{\n", f->va);
            buf_add(out, body->p, body->n);
            buf_puts(out, "\n}\n");
        } else if (gi >= 0) {
            buf_addf(out, "/* merged fragment %08X -> L_%08X */\n",
                     f->va, fs->v[groups.v[gi].canon].va);
        } else {
            buf_add(out, s + f->start, f->finish - f->start);
        }
        cursor = f->finish;
    }
    buf_add(out, s + cursor, n - cursor);

    for (int gi = 0; gi < groups.n; gi++)
        free(bodies[gi].p);
    free(bodies);
    for (int gi = 0; gi < groups.n; gi++)
        free(groups.v[gi].members.v);
    free(groups.v);
    for (int i = 0; i < fs->n; i++)
        free(tails[i].v);
    free(tails);
    free(owner);
    free(in_group);
}

static void update_list(const char *in, size_t in_n, const char *out_path,
                        const Vas *group, uint32_t canonical)
{
    Buf out = {0};
    size_t i = 0;
    while (i < in_n) {
        size_t j = i;
        while (j < in_n && in[j] != '\n')
            j++;
        size_t line_len = j - i;
        int changed = 0;
        for (int k = 0; k < group->n; k++) {
            if (group->v[k] == canonical)
                continue;
            char token[32];
            snprintf(token, sizeof token, "X(%08X)", group->v[k]);
            /* Search only this line.  strstr() from every line would rescan
             * the rest of a multi-megabyte list and turn an O(n) update into
             * O(n^2). */
            if (range_has(in, i, i + line_len, token)) {
                changed = 1;
                break;
            }
        }
        if (!changed) {
            buf_add(&out, in + i, line_len);
            if (j < in_n)
                buf_add(&out, "\n", 1);
        }
        i = j + 1;
    }
    write_file(out_path, out.p, out.n);
    free(out.p);
}

static void usage(FILE *f)
{
    fprintf(f,
            "usage: sibling_merge --in FILE --out FILE --allow HEX[,HEX...]\\n"
            "                     [--list FILE --list-out FILE] [--stats FILE]\\n"
            "                     [--jobs N]\\n"
            "       sibling_merge --in FILE --out FILE --auto [--refs FILE ...]\\n"
            "                     [--list FILE --list-out FILE] [--stats FILE]\\n"
            "                     [--removed-out FILE] [--jobs N]\\n"
            "       sibling_merge --self-test\\n");
}

static int self_test(void)
{
    const char *src =
        "void L_10000000(CPU *restrict c)\n"
        "{\n"
        "    double st[8]; int x87_base; uint16_t x87_tag;\n"
        "    c->eax = 1; /* 10000000: mov eax, 1 */\n"
        "    dispatch_jmp(c, 0x10000020u); return; /* 10000005: jmp */\n"
        "}\n"
        "void L_10000020(CPU *restrict c)\n"
        "{\n"
        "L_10000020:\n"
        "    c->eax = 2; /* 10000020: mov eax, 2 */\n"
        "    dispatch_jmp(c, 0x10000000u); return;\n"
        "}\n";
    const char *bad =
        "void L_10000000(CPU *restrict c)\n{\n    c->eax = 1;\n}\n"
        "void L_10000020(CPU *restrict c)\n{\n    c->eax = 2;\n}\n"
        "void L_10000030(CPU *restrict c)\n{\n    dispatch(c, 0x10000020u);\n}\n";
    Vas allow = {0};
    vas_add(&allow, 0x10000000u);
    vas_add(&allow, 0x10000020u);
    int fails = 0;

    Fns fs = {0};
    parse_functions(src, strlen(src), &fs);
    if (fs.n != 2) {
        fprintf(stderr, "self-test: parsed %d functions\n", fs.n);
        fails++;
    } else {
        int ci = fn_index(&fs, 0x10000000u);
        if (ci < 0 || external_refs(src, &fs, &allow, 0x10000020u) != 0) {
            fprintf(stderr, "self-test: unexpected external ref\n");
            fails++;
        } else {
            Buf body = {0};
            build_union_body(src, &fs, &allow, ci, &body);
            if (!strstr(body.p, "L_10000020:") ||
                !strstr(body.p, "goto L_10000020;") ||
                strstr(body.p, "dispatch_jmp(c, 0x10000020u)")) {
                fprintf(stderr, "self-test: merge output is wrong\n%s\n", body.p);
                fails++;
            }
            free(body.p);
        }
    }
    free(fs.v);
    free(fs.by_va);

    Fns badfs = {0};
    parse_functions(bad, strlen(bad), &badfs);
    if (badfs.n != 3) {
        fprintf(stderr, "self-test: bad fixture parsed %d\n", badfs.n);
        fails++;
    } else if (external_refs(bad, &badfs, &allow, 0x10000020u) == 0) {
        fprintf(stderr, "self-test: external dispatch was not detected\n");
        fails++;
    }
    free(badfs.v);
    free(badfs.by_va);

    const char *adj =
        "void L_20000000(CPU *restrict c)\n"
        "{\n"
        "    push32(c, c->ebp); /* 20000000: push ebp */\n"
        "    c->ebp = c->esp; /* 20000001: mov ebp, esp */\n"
        "    dispatch_jmp(c, 0x20000010u); return; /* 20000003: jmp */\n"
        "}\n"
        "void L_20000010(CPU *restrict c)\n"
        "{\n"
        "    c->eax = 2; /* 20000010: mov eax, 2 */\n"
        "    return; /* 20000015: ret */\n"
        "}\n";
    Fns adjfs = {0};
    parse_functions(adj, strlen(adj), &adjfs);
    annotate_functions(adj, &adjfs);
    Refs refs = {0};
    for (int i = 0; i < adjfs.n; i++)
        scan_ref_buffer(adj + adjfs.v[i].body,
                        adjfs.v[i].end - adjfs.v[i].body, i, &refs);
    qsort(refs.v, refs.n, sizeof(*refs.v), ref_cmp);
    Buf adjout = {0};
    Vas removed = {0};
    AutoStats ast = {0};
    auto_merge(adj, strlen(adj), &adjfs, &refs, &adjout, &removed, &ast);
    if (ast.merged_groups != 1 || removed.n != 1 ||
        removed.v[0] != 0x20000010u ||
        !strstr(adjout.p, "void L_20000000") ||
        strstr(adjout.p, "void L_20000010") ||
        !strstr(adjout.p, "goto L_20000010;")) {
        fprintf(stderr, "self-test: auto merge is wrong\n%s\n", adjout.p);
        fails++;
    }
    free(adjout.p);
    free(removed.v);
    free(refs.v);
    free(adjfs.v);
    free(adjfs.by_va);

    const char *seedref = "dispatch(c, 0x20000010u);\n";
    Fns seedfs = {0};
    parse_functions(adj, strlen(adj), &seedfs);
    annotate_functions(adj, &seedfs);
    Refs seedrefs = {0};
    for (int i = 0; i < seedfs.n; i++)
        scan_ref_buffer(adj + seedfs.v[i].body,
                        seedfs.v[i].end - seedfs.v[i].body, i, &seedrefs);
    scan_ref_buffer(seedref, strlen(seedref), -1, &seedrefs);
    qsort(seedrefs.v, seedrefs.n, sizeof(*seedrefs.v), ref_cmp);
    Buf seedout = {0};
    Vas seedremoved = {0};
    AutoStats sst = {0};
    auto_merge(adj, strlen(adj), &seedfs, &seedrefs, &seedout, &seedremoved, &sst);
    if (sst.merged_groups != 0 || seedremoved.n != 0 ||
        !strstr(seedout.p, "void L_20000010")) {
        fprintf(stderr, "self-test: auto merge ignored an external seed ref\n");
        fails++;
    }
    free(seedout.p);
    free(seedremoved.v);
    free(seedrefs.v);
    free(seedfs.v);
    free(seedfs.by_va);
    free(allow.v);
    if (fails)
        return 1;
    puts("sibling_merge self-test: ok");
    return 0;
}

int main(int argc, char **argv)
{
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *list_path = NULL;
    const char *list_out = NULL;
    const char *stats_path = NULL;
    const char *removed_path = NULL;
    const char *allow_arg = NULL;
    const char *refs_paths[64];
    int refs_n = 0;
    int auto_mode = 0;
    long jobs_arg = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--self-test")) {
            return self_test();
        } else if (!strcmp(argv[i], "--in") && i + 1 < argc) {
            in_path = argv[++i];
        } else if (!strcmp(argv[i], "--out") && i + 1 < argc) {
            out_path = argv[++i];
        } else if (!strcmp(argv[i], "--list") && i + 1 < argc) {
            list_path = argv[++i];
        } else if (!strcmp(argv[i], "--list-out") && i + 1 < argc) {
            list_out = argv[++i];
        } else if (!strcmp(argv[i], "--stats") && i + 1 < argc) {
            stats_path = argv[++i];
        } else if (!strcmp(argv[i], "--removed-out") && i + 1 < argc) {
            removed_path = argv[++i];
        } else if (!strcmp(argv[i], "--refs") && i + 1 < argc) {
            if (refs_n >= (int)(sizeof refs_paths / sizeof refs_paths[0]))
                die("too many --refs files");
            refs_paths[refs_n++] = argv[++i];
        } else if (!strcmp(argv[i], "--allow") && i + 1 < argc) {
            allow_arg = argv[++i];
        } else if (!strcmp(argv[i], "--auto")) {
            auto_mode = 1;
        } else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) {
            char *end = NULL;
            long n = strtol(argv[++i], &end, 10);
            if (!end || *end != 0 || n < 0 || n > MAX_JOBS)
                die("--jobs must be an integer in 0..%d", MAX_JOBS);
            jobs_arg = n;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (!in_path || !out_path || (!auto_mode && !allow_arg)) {
        usage(stderr);
        return 2;
    }
    if (auto_mode && allow_arg)
        die("--auto and --allow are mutually exclusive");
    g_jobs = jobs_arg <= 0 ? default_jobs() : (size_t)jobs_arg;

    size_t n = 0;
    char *text = read_file(in_path, &n);
    Fns fs = {0};
    parse_functions(text, n, &fs);

    if (auto_mode) {
        annotate_functions(text, &fs);
        Refs refs = {0};
        for (int i = 0; i < fs.n; i++)
            scan_ref_buffer(text + fs.v[i].body,
                            fs.v[i].end - fs.v[i].body, i, &refs);
        for (int i = 0; i < refs_n; i++) {
            size_t rn = 0;
            char *extra = read_file(refs_paths[i], &rn);
            scan_ref_buffer(extra, rn, -1, &refs);
            free(extra);
        }
        if (refs.n > 1)
            qsort(refs.v, refs.n, sizeof(*refs.v), ref_cmp);

        Buf out = {0};
        Vas removed = {0};
        AutoStats st = {0};
        auto_merge(text, n, &fs, &refs, &out, &removed, &st);
        write_file(out_path, out.p, out.n);

        if (list_path) {
            if (!list_out)
                die("--list requires --list-out");
            size_t ln = 0;
            char *list = read_file(list_path, &ln);
            update_list_removed(list, ln, list_out, &removed);
            free(list);
        }
        if (removed_path)
            write_removed(removed_path, &removed);

        if (stats_path) {
            Buf sj = {0};
            buf_puts(&sj, "{\n");
            buf_puts(&sj, "  \"mode\": \"auto\",\n");
            buf_puts(&sj, "  \"input\": \"");
            json_escape(&sj, in_path);
            buf_puts(&sj, "\",\n");
            buf_puts(&sj, "  \"refs\": [");
            for (int i = 0; i < refs_n; i++) {
                if (i)
                    buf_puts(&sj, ", ");
                buf_puts(&sj, "\"");
                json_escape(&sj, refs_paths[i]);
                buf_puts(&sj, "\"");
            }
            buf_puts(&sj, "],\n");
            buf_addf(&sj, "  \"functions\": %d,\n", fs.n);
            buf_addf(&sj, "  \"candidate_groups\": %d,\n", st.candidate_groups);
            buf_addf(&sj, "  \"merged_groups\": %d,\n", st.merged_groups);
            buf_addf(&sj, "  \"merged_fragments\": %d,\n", st.merged_fragments);
            buf_addf(&sj, "  \"rejected_external\": %d,\n", st.rejected_external);
            buf_addf(&sj, "  \"rejected_calls\": %d,\n", st.rejected_calls);
            buf_addf(&sj, "  \"input_bytes\": %zu,\n", n);
            buf_addf(&sj, "  \"output_bytes\": %zu,\n", out.n);
            buf_addf(&sj, "  \"saved_bytes\": %lld,\n",
                     (long long)n - (long long)out.n);
            buf_addf(&sj, "  \"jobs\": %zu\n", g_jobs);
            buf_puts(&sj, "}\n");
            write_file(stats_path, sj.p, sj.n);
            free(sj.p);
        }

        printf("sibling_merge auto: merged %d fragment(s) in %d group(s) "
               "(%zu -> %zu bytes, saved %lld, %zu thread(s))\n",
               st.merged_fragments, st.merged_groups, n, out.n,
               (long long)n - (long long)out.n, g_jobs);

        free(out.p);
        free(removed.v);
        free(refs.v);
        free(text);
        free(fs.v);
        free(fs.by_va);
        return 0;
    }

    Vas allow = {0};
    {
        const char *p = allow_arg;
        while (*p) {
            while (*p == ',' || isspace((unsigned char)*p))
                p++;
            if (!*p)
                break;
            char *end = NULL;
            int base = (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) ? 0 : 16;
            unsigned long v = strtoul(p, &end, base);
            if (end == p || v > 0xFFFFFFFFul)
                die("bad --allow value near '%s'", p);
            vas_add(&allow, (uint32_t)v);
            p = end;
            if (*p && *p != ',')
                die("bad --allow separator near '%s'", p);
        }
    }
    if (allow.n < 2)
        die("--allow needs at least two addresses");
    vas_sort(&allow);
    if (fs.n < allow.n)
        die("only %d function definitions found, allowlist has %d", fs.n, allow.n);

    int canon_idx = -1;
    for (int i = 0; i < allow.n; i++) {
        int fi = fn_index(&fs, allow.v[i]);
        if (fi < 0)
            die("allowlist function L_%08X not found in %s", allow.v[i], in_path);
        if (canon_idx < 0 || fs.v[fi].va < fs.v[canon_idx].va)
            canon_idx = fi;
    }

    int rejected = 0;
    for (int i = 0; i < allow.n; i++) {
        if (allow.v[i] == fs.v[canon_idx].va)
            continue;
        int refs = external_refs(text, &fs, &allow, allow.v[i]);
        int calls = internal_calls(text, &fs, &allow, allow.v[i]);
        if (refs || calls) {
            fprintf(stderr,
                    "sibling_merge: refusing L_%08X: %d external reference(s), %d call(s)\n",
                    allow.v[i], refs, calls);
            rejected++;
        }
    }
    if (rejected)
        die("%d fragment(s) have external references", rejected);

    Buf merged = {0};
    build_union_body(text, &fs, &allow, canon_idx, &merged);

    Buf out = {0};
    size_t cursor = 0;
    for (int fi = 0; fi < fs.n; fi++) {
        Fn f = fs.v[fi];
        if (!vas_has(&allow, f.va))
            continue;
        if (f.start < cursor)
            die("overlapping functions at 0x%08X", f.va);
        buf_add(&out, text + cursor, f.start - cursor);
        if (fi == canon_idx) {
            buf_puts(&out, "void L_");
            buf_addf(&out, "%08X(CPU *restrict c)\n{\n", f.va);
            buf_add(&out, merged.p, merged.n);
            buf_puts(&out, "\n}\n");
        } else {
            buf_addf(&out, "/* merged fragment %08X -> L_%08X */\n",
                     f.va, fs.v[canon_idx].va);
        }
        cursor = f.finish;
    }
    buf_add(&out, text + cursor, n - cursor);
    write_file(out_path, out.p, out.n);

    if (list_path) {
        if (!list_out)
            die("--list requires --list-out");
        size_t ln = 0;
        char *list = read_file(list_path, &ln);
        update_list(list, ln, list_out, &allow, fs.v[canon_idx].va);
        free(list);
    }

    if (stats_path) {
        Buf st = {0};
        buf_puts(&st, "{\n");
        buf_puts(&st, "  \"input\": \"");
        json_escape(&st, in_path);
        buf_puts(&st, "\",\n");
        buf_addf(&st, "  \"canonical\": \"0x%08X\",\n", fs.v[canon_idx].va);
        buf_addf(&st, "  \"group\": %d,\n", allow.n);
        buf_addf(&st, "  \"input_bytes\": %zu,\n", n);
        buf_addf(&st, "  \"output_bytes\": %zu,\n", out.n);
        buf_addf(&st, "  \"saved_bytes\": %lld,\n",
                 (long long)n - (long long)out.n);
        buf_addf(&st, "  \"jobs\": %zu\n", g_jobs);
        buf_puts(&st, "}\n");
        write_file(stats_path, st.p, st.n);
        free(st.p);
    }

    printf("sibling_merge: merged %d fragment(s) into L_%08X "
           "(%zu -> %zu bytes, saved %lld, %zu thread(s))\n",
           allow.n, fs.v[canon_idx].va, n, out.n,
           (long long)n - (long long)out.n, g_jobs);

    free(merged.p);
    free(out.p);
    free(text);
    free(fs.v);
    free(fs.by_va);
    free(allow.v);
    return 0;
}

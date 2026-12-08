/* known.c - collect the set of lift entries that the build actually compiles.
 *
 *   known <dir> --list out.h [--funcs out.txt] [--prefix NAME] [--jobs N] [--quiet]
 *
 * Walks <dir> recursively, finds every `void L_XXXXXXXX(CPU` definition, and
 * writes the deduplicated address set in the two shapes the build needs:
 *
 *   --list    an X-macro header for the dispatcher (`LIFTED_FUNCS(X)`)
 *   --funcs   a `0x.. 16 name` catalog for seed/lift32
 *
 * The authoritative set has to come from the C sources, not from the *_list.h
 * headers: several lift files concatenate fragments whose addresses were never
 * added to a header, and a second definition of the same address breaks the
 * link.  Scanning the sources is the only safe answer.
 *
 * The scan is file-parallel: each worker owns a private address vector, and the
 * vectors are merged before the sort.  The default worker count is the number
 * of logical processors (capped at 64, the WaitForMultipleObjects limit);
 * --jobs 1 keeps the old serial path for debugging and small directories.
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define MAX_DEPTH 16
#define MAX_JOBS 64

typedef struct {
    unsigned *v;
    size_t n, cap;
} AddrVec;

typedef struct {
    char **v;
    size_t n, cap;
} PathVec;

static void die(const char *msg)
{
    fprintf(stderr, "[!] %s\n", msg);
    exit(1);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void addr_push(AddrVec *a, unsigned x)
{
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8192;
        a->v = (unsigned *)realloc(a->v, a->cap * sizeof(unsigned));
        if (!a->v) die("out of memory");
    }
    a->v[a->n++] = x;
}

static void path_push(PathVec *p, const char *path)
{
    if (p->n == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 64;
        p->v = (char **)realloc(p->v, p->cap * sizeof(char *));
        if (!p->v) die("out of memory");
    }
    p->v[p->n] = strdup(path);
    if (!p->v[p->n]) die("out of memory");
    p->n++;
}

static int cmp_u32(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* `void L_1234ABCD(CPU *c)` -> 0x1234ABCD.  The definition always starts at
 * column 0, so anchoring on "\nvoid L_" (plus the start of the buffer) is
 * enough and skips the thousands of `L_...` call sites in the body. */
static void scan_source(const char *path, AddrVec *out)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *buf, *p, *end;
    if (!f) { fprintf(stderr, "[!] cannot read %s\n", path); return; }
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)xmalloc((size_t)sz + 1);
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return; }
    buf[sz] = 0;
    fclose(f);

    end = buf + sz;
    p = buf;
    while (p < end) {
        char *hit = (char *)memchr(p, 'v', (size_t)(end - p));
        if (!hit) break;
        if ((hit == buf || hit[-1] == '\n') && end - hit > 15 &&
            !memcmp(hit, "void L_", 7) &&
            !memcmp(hit + 15, "(CPU", 4)) {
            unsigned v = 0;
            int k, ok = 1;
            for (k = 0; k < 8; k++) {
                int d = hexval((unsigned char)hit[7 + k]);
                if (d < 0) { ok = 0; break; }
                v = (v << 4) | (unsigned)d;
            }
            if (ok) addr_push(out, v);
        }
        p = hit + 1;
    }
    free(buf);
}

static int ends_with_ci(const char *s, const char *suf)
{
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return _stricmp(s + ls - lf, suf) == 0;
}

static void walk(const char *dir, int depth, PathVec *paths)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (depth > MAX_DEPTH) return;
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[!] cannot enumerate %s\n", dir);
        return;
    }
    do {
        char path[MAX_PATH * 2];
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!strcmp(fd.cFileName, ".git") || !strcmp(fd.cFileName, "__pycache__")) continue;
            walk(path, depth + 1, paths);
        } else if (ends_with_ci(fd.cFileName, ".c")) {
            path_push(paths, path);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

typedef struct {
    PathVec *paths;
    volatile LONG next;
    AddrVec *part;
} Pool;

typedef struct {
    Pool *pool;
    size_t index;
} Worker;

static size_t default_jobs(void)
{
    SYSTEM_INFO si;
    size_t n;
    GetSystemInfo(&si);
    n = (size_t)si.dwNumberOfProcessors;
    if (n < 1) n = 1;
    if (n > MAX_JOBS) n = MAX_JOBS;
    return n;
}

static DWORD WINAPI worker_main(LPVOID arg)
{
    Worker *w = (Worker *)arg;
    Pool *pool = w->pool;
    for (;;) {
        LONG n = InterlockedIncrement(&pool->next) - 1;
        if (n < 0 || (size_t)n >= pool->paths->n)
            break;
        scan_source(pool->paths->v[(size_t)n], &pool->part[w->index]);
    }
    return 0;
}

static void scan_all(PathVec *paths, AddrVec *all, size_t jobs)
{
    if (jobs > paths->n) jobs = paths->n;
    if (jobs <= 1) {
        for (size_t i = 0; i < paths->n; i++)
            scan_source(paths->v[i], all);
        return;
    }

    Pool pool;
    Worker *workers = (Worker *)xmalloc(jobs * sizeof(*workers));
    HANDLE *threads = (HANDLE *)xmalloc(jobs * sizeof(*threads));
    AddrVec *part = (AddrVec *)calloc(jobs, sizeof(*part));
    if (!part) die("out of memory");

    memset(&pool, 0, sizeof(pool));
    pool.paths = paths;
    pool.next = -1;
    pool.part = part;

    for (size_t i = 0; i < jobs; i++) {
        workers[i].pool = &pool;
        workers[i].index = i;
        threads[i] = CreateThread(NULL, 0, worker_main, &workers[i], 0, NULL);
        if (!threads[i]) die("cannot create worker thread");
    }
    WaitForMultipleObjects((DWORD)jobs, threads, TRUE, INFINITE);
    for (size_t i = 0; i < jobs; i++)
        CloseHandle(threads[i]);

    for (size_t i = 0; i < jobs; i++) {
        for (size_t k = 0; k < part[i].n; k++)
            addr_push(all, part[i].v[k]);
        free(part[i].v);
    }
    free(part);
    free(workers);
    free(threads);
}

int main(int argc, char **argv)
{
    const char *dir = NULL, *list_out = NULL, *funcs_out = NULL;
    const char *prefix = "known_";
    long jobs_arg = 0;
    int quiet = 0, i;
    size_t k, unique, jobs;
    AddrVec all = {0};
    PathVec paths = {0};

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--list") && i + 1 < argc) list_out = argv[++i];
        else if (!strcmp(argv[i], "--funcs") && i + 1 < argc) funcs_out = argv[++i];
        else if (!strcmp(argv[i], "--prefix") && i + 1 < argc) prefix = argv[++i];
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) {
            char *end = NULL;
            long n = strtol(argv[++i], &end, 10);
            if (!end || *end != 0 || n < 0 || n > MAX_JOBS) {
                fprintf(stderr, "[!] --jobs must be an integer in 0..%d\n", MAX_JOBS);
                return 2;
            }
            jobs_arg = n;
        }
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (argv[i][0] != '-' && !dir) dir = argv[i];
        else {
            fprintf(stderr, "usage: %s <dir> --list <out.h> [--funcs <out.txt>] "
                            "[--prefix known_] [--jobs N] [--quiet]\n", argv[0]);
            return 2;
        }
    }
    if (!dir || (!list_out && !funcs_out)) {
        fprintf(stderr, "usage: %s <dir> --list <out.h> [--funcs <out.txt>] "
                        "[--prefix known_] [--jobs N] [--quiet]\n", argv[0]);
        return 2;
    }

    jobs = jobs_arg <= 0 ? default_jobs() : (size_t)jobs_arg;
    walk(dir, 0, &paths);
    if (!paths.n) die("no C sources found");
    scan_all(&paths, &all, jobs);
    if (!all.n) die("no lift entries found");

    qsort(all.v, all.n, sizeof(unsigned), cmp_u32);
    unique = 0;
    for (k = 0; k < all.n; k++)
        if (!unique || all.v[unique - 1] != all.v[k]) all.v[unique++] = all.v[k];

    if (list_out) {
        FILE *f = fopen(list_out, "wb");
        if (!f) { fprintf(stderr, "[!] cannot write %s\n", list_out); return 1; }
        fputs("/* AUTO-GENERATED by lift32_cpu.py */\n#define LIFTED_FUNCS(X) \\\n", f);
        for (k = 0; k < unique; k++)
            fprintf(f, "    X(%08X)%s\n", all.v[k], k + 1 < unique ? " \\" : "");
        fclose(f);
    }
    if (funcs_out) {
        FILE *f = fopen(funcs_out, "wb");
        if (!f) { fprintf(stderr, "[!] cannot write %s\n", funcs_out); return 1; }
        for (k = 0; k < unique; k++)
            fprintf(f, "0x%08x 16 %s%08X\n", all.v[k], prefix, all.v[k]);
        fclose(f);
    }
    if (!quiet)
        fprintf(stderr, "%s: %zu entries (%zu definitions, %zu duplicates), "
                        "%zu file(s), %zu thread(s)\n",
                dir, unique, all.n, all.n - unique, paths.n,
                jobs > paths.n ? paths.n : jobs);
    for (size_t p = 0; p < paths.n; p++) free(paths.v[p]);
    free(paths.v);
    free(all.v);
    return 0;
}

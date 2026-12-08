/*
 * stack_flags.c - apply a pinned set of proven dead stack-flag rewrites.
 *
 * This pass runs after esp_local.  It never searches the corpus for new
 * candidates; every rewrite is keyed by function name and guest VA and must
 * match the exact generated-C shape:
 *
 *   esp = flags_sub(c, esp, IMM, 4);   ->   esp -= IMM;
 *   esp = flags_add(c, esp, IMM, 4);   ->   esp += IMM;
 *
 * The site list is produced by the C census and reviewed separately.  A
 * missing site, a duplicate match or a changed template is a hard failure, so
 * this stage cannot silently degrade into a broad heuristic rewrite.
 *
 * Chunks are independent.  The Windows-hosted tool processes them with a
 * bounded worker pool (default: one worker per logical CPU); each worker owns
 * one file and its own Stats slot.  Site usage is atomic so duplicate matches
 * still fail the run.  `--jobs 1` is the deterministic serial reference and
 * `--jobs 0` selects the default.
 */
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

typedef struct {
    char function[64];
    char address[9];
    char op;
    char imm[32];
} Site;

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Out;

typedef struct {
    size_t files;
    size_t files_rewritten;
    size_t functions;
    size_t applied;
    size_t sites;
} Stats;

static Site *sites;
static size_t nsites;
static size_t site_cap;
static _Atomic int *site_used;

static void die(const char *msg)
{
    fprintf(stderr, "stack_flags: %s\n", msg);
    exit(2);
}

static void out_init(Out *o)
{
    o->cap = 65536;
    o->n = 0;
    o->p = (char *)malloc(o->cap);
    if (!o->p) die("out of memory");
    o->p[0] = 0;
}

static void out_add(Out *o, const char *s, size_t n)
{
    if (o->n + n + 1 > o->cap) {
        while (o->n + n + 1 > o->cap) o->cap = o->cap * 2 + 4096;
        o->p = (char *)realloc(o->p, o->cap);
        if (!o->p) die("out of memory");
    }
    memcpy(o->p + o->n, s, n);
    o->n += n;
    o->p[o->n] = 0;
}

static void out_add_s(Out *o, const char *s)
{
    out_add(o, s, strlen(s));
}

static char *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    char *p;
    if (!f) {
        fprintf(stderr, "stack_flags: cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    p = (char *)malloc((size_t)sz + 1);
    if (!p) die("out of memory");
    if (sz && fread(p, 1, (size_t)sz, f) != (size_t)sz) {
        free(p);
        fclose(f);
        return NULL;
    }
    fclose(f);
    p[sz] = 0;
    *out_len = (size_t)sz;
    return p;
}

static void normalize_addr(char *addr)
{
    size_t i;
    for (i = 0; addr[i]; i++)
        addr[i] = (char)toupper((unsigned char)addr[i]);
}

static void add_site(const char *fn, const char *addr, char op, const char *imm)
{
    Site *s;
    size_t i;
    if (strlen(fn) >= sizeof(sites[0].function) ||
        strlen(addr) != 8 || strlen(imm) >= sizeof(sites[0].imm))
        die("invalid site row");
    for (i = 0; i < nsites; i++) {
        if (strcmp(sites[i].function, fn) == 0 &&
            strcmp(sites[i].address, addr) == 0)
            die("duplicate site");
    }
    if (nsites == site_cap) {
        site_cap = site_cap ? site_cap * 2 : 32;
        sites = (Site *)realloc(sites, site_cap * sizeof(*sites));
        if (!sites) die("out of memory");
    }
    s = &sites[nsites++];
    memset(s, 0, sizeof(*s));
    snprintf(s->function, sizeof(s->function), "%s", fn);
    snprintf(s->address, sizeof(s->address), "%s", addr);
    s->op = op;
    snprintf(s->imm, sizeof(s->imm), "%s", imm);
}

static void load_sites(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    if (!f) {
        fprintf(stderr, "stack_flags: cannot open sites %s\n", path);
        exit(2);
    }
    while (fgets(line, sizeof(line), f)) {
        char fn[64], addr[16], op, imm[32];
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p || *p == '#') continue;
        if (sscanf(p, "%63s %15s %c %31s", fn, addr, &op, imm) != 4)
            die("bad site row");
        if (op != '-' && op != '+')
            die("bad site op");
        normalize_addr(addr);
        add_site(fn, addr, op, imm);
    }
    fclose(f);
    if (!nsites)
        die("site list is empty");
}

static void init_site_usage(void)
{
    size_t i;
    site_used = (_Atomic int *)calloc(nsites, sizeof(*site_used));
    if (!site_used)
        die("out of memory");
    for (i = 0; i < nsites; i++)
        atomic_init(&site_used[i], 0);
}

static Site *find_site(const char *fn, const char *addr)
{
    size_t i;
    for (i = 0; i < nsites; i++)
        if (strcmp(sites[i].function, fn) == 0 &&
            strcmp(sites[i].address, addr) == 0)
            return &sites[i];
    return NULL;
}

static int parse_function(const char *line, size_t len, char *fn, size_t fn_sz)
{
    size_t p = 0, q;
    while (p < len && (line[p] == ' ' || line[p] == '\t')) p++;
    if (len - p < 5 || memcmp(line + p, "void ", 5) != 0) return 0;
    p += 5;
    if (len - p < 2 || line[p] != 'L' || line[p + 1] != '_') return 0;
    q = p;
    while (q < len && line[q] != '(' && line[q] != ' ' &&
           line[q] != '\t') q++;
    if (q == p || q - p + 1 > fn_sz) return 0;
    memcpy(fn, line + p, q - p);
    fn[q - p] = 0;
    return 1;
}

static int guest_addr(const char *line, size_t len, char *out)
{
    const char *p = strstr(line, "/*");
    size_t i;
    if (!p) return 0;
    p += 2;
    while (p < line + len && (*p == ' ' || *p == '\t')) p++;
    if (p + 9 > line + len) return 0;
    for (i = 0; i < 8; i++)
        if (!isxdigit((unsigned char)p[i])) return 0;
    if (p[8] != ':') return 0;
    memcpy(out, p, 8);
    out[8] = 0;
    normalize_addr(out);
    return 1;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n')) e--;
    *e = 0;
    return s;
}

/*
 * Try to rewrite one line.  Returns 1 when it appended a replacement, 0 when
 * the line is not one of the pinned sites.  A pinned address whose template
 * does not match is a build error, not a silent skip.
 */
static int rewrite_line(const char *line, size_t len, const char *fn,
                        size_t line_no, Out *out, Stats *st)
{
    char addr[9];
    Site *s;
    const char *p, *opstr, *lp, *rp, *semi;
    char op, args[128], imm[32];
    char *imm_trim;
    size_t prefix;

    if (!fn[0] || !strstr(line, "esp = flags_")) return 0;
    if (!guest_addr(line, len, addr)) return 0;
    s = find_site(fn, addr);
    if (!s) return 0;
    if (atomic_fetch_add_explicit(&site_used[(size_t)(s - sites)], 1,
                                  memory_order_relaxed) != 0) {
        fprintf(stderr, "stack_flags: duplicate site %s/%s at line %zu\n",
                fn, addr, line_no);
        exit(1);
    }

    p = strstr(line, "esp = flags_");
    if (!p) die("internal pattern mismatch");
    /* esp_local must have removed the c-> prefix.  Do not rewrite a raw
     * c->esp assignment by accident. */
    if (p > line && (p[-1] == '>' || isalnum((unsigned char)p[-1]))) {
        fprintf(stderr,
                "stack_flags: site %s/%s still has a c->esp template\n",
                fn, addr);
        exit(1);
    }
    opstr = p + strlen("esp = flags_");
    if (strncmp(opstr, "sub", 3) == 0) op = '-';
    else if (strncmp(opstr, "add", 3) == 0) op = '+';
    else {
        fprintf(stderr, "stack_flags: site %s/%s has unknown op\n", fn, addr);
        exit(1);
    }
    lp = strchr(opstr, '(');
    rp = lp ? strchr(lp + 1, ')') : NULL;
    if (!lp || !rp || (size_t)(rp - lp) >= sizeof(args)) {
        fprintf(stderr, "stack_flags: site %s/%s has no call args\n", fn, addr);
        exit(1);
    }
    memcpy(args, lp + 1, (size_t)(rp - lp - 1));
    args[rp - lp - 1] = 0;
    imm[0] = 0;
    if (sscanf(args, "c, esp, %31[^,], 4", imm) != 1) {
        fprintf(stderr, "stack_flags: site %s/%s has unexpected arguments\n",
                fn, addr);
        exit(1);
    }
    imm_trim = trim(imm);
    if (op != s->op || strcmp(imm_trim, s->imm) != 0) {
        fprintf(stderr,
                "stack_flags: site %s/%s mismatch: op=%c imm=%s expected op=%c imm=%s\n",
                fn, addr, op, imm_trim, s->op, s->imm);
        exit(1);
    }
    semi = strchr(rp, ';');
    if (!semi) {
        fprintf(stderr, "stack_flags: site %s/%s has no statement end\n",
                fn, addr);
        exit(1);
    }

    prefix = (size_t)(p - line);
    out_add(out, line, prefix);
    out_add_s(out, "esp ");
    {
        char opbuf[3] = { op, '=', 0 };
        out_add_s(out, opbuf);
    }
    out_add_s(out, " ");
    out_add_s(out, s->imm);
    out_add_s(out, ";");
    out_add(out, semi + 1, len - (size_t)(semi + 1 - line));
    st->applied++;
    return 1;
}

static const char *base_name(const char *path)
{
    const char *p = path;
    const char *base = path;
    for (; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static void process_file(const char *path, const char *out_dir, Stats *st)
{
    size_t len = 0, pos = 0, line_no = 0;
    char *text = read_file(path, &len);
    char fn[64];
    Out out;
    int changed = 0;
    char *out_path;
    size_t need;
    FILE *f;

    if (!text) exit(1);
    out_init(&out);
    fn[0] = 0;

    while (pos < len) {
        size_t le = pos;
        const char *line = text + pos;
        size_t ll;
        int did_rewrite;
        while (le < len && text[le] != '\n') le++;
        ll = le - pos;
        line_no++;
        {
            char new_fn[64];
            if (parse_function(line, ll, new_fn, sizeof(new_fn))) {
                snprintf(fn, sizeof(fn), "%s", new_fn);
                st->functions++;
            }
        }
        did_rewrite = rewrite_line(line, ll, fn, line_no, &out, st);
        if (did_rewrite) {
            changed = 1;
        } else {
            out_add(&out, line, ll);
        }
        if (le < len) out_add_s(&out, "\n");
        pos = (le < len) ? le + 1 : le;
    }

    need = strlen(out_dir) + strlen(base_name(path)) + 2;
    out_path = (char *)malloc(need);
    if (!out_path) die("out of memory");
    snprintf(out_path, need, "%s/%s", out_dir, base_name(path));
    f = fopen(out_path, "wb");
    if (!f) {
        fprintf(stderr, "stack_flags: cannot write %s\n", out_path);
        exit(1);
    }
    if (out.n && fwrite(out.p, 1, out.n, f) != out.n) {
        fprintf(stderr, "stack_flags: write failed for %s\n", out_path);
        exit(1);
    }
    fclose(f);
    free(out_path);
    free(out.p);
    free(text);
    st->files++;
    if (changed) st->files_rewritten++;
}

static void stats_merge(Stats *dst, const Stats *src)
{
    dst->files += src->files;
    dst->files_rewritten += src->files_rewritten;
    dst->functions += src->functions;
    dst->applied += src->applied;
}

#if defined(_WIN32)
typedef struct {
    char **paths;
    size_t count;
    const char *out_dir;
    volatile LONG next;
    Stats *stats;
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
    /* One worker per logical CPU.  The explicit --jobs option remains for
     * measurement, but the default follows the host's processor count. */
    if (n > 64)
        n = 64; /* WaitForMultipleObjects limit */
    return n;
}

static DWORD WINAPI worker_main(LPVOID arg)
{
    Worker *w = (Worker *)arg;
    Pool *pool = w->pool;
    for (;;) {
        LONG n = InterlockedIncrement(&pool->next) - 1;
        if (n < 0 || (size_t)n >= pool->count)
            break;
        process_file(pool->paths[(size_t)n], pool->out_dir,
                     &pool->stats[w->index]);
    }
    return 0;
}

static void run_jobs(char **paths, size_t count, const char *out_dir,
                     size_t jobs, Stats *st)
{
    Pool pool;
    Worker *workers;
    HANDLE *threads;
    size_t i;

    if (jobs <= 1) {
        for (i = 0; i < count; i++)
            process_file(paths[i], out_dir, st);
        return;
    }

    memset(&pool, 0, sizeof(pool));
    pool.paths = paths;
    pool.count = count;
    pool.out_dir = out_dir;
    pool.next = -1;
    pool.stats = (Stats *)calloc(jobs, sizeof(*pool.stats));
    workers = (Worker *)calloc(jobs, sizeof(*workers));
    threads = (HANDLE *)calloc(jobs, sizeof(*threads));
    if (!pool.stats || !workers || !threads)
        die("out of memory");

    for (i = 0; i < jobs; i++) {
        workers[i].pool = &pool;
        workers[i].index = i;
        threads[i] = CreateThread(NULL, 0, worker_main, &workers[i], 0, NULL);
        if (!threads[i])
            die("cannot create worker thread");
    }
    WaitForMultipleObjects((DWORD)jobs, threads, TRUE, INFINITE);
    for (i = 0; i < jobs; i++)
        CloseHandle(threads[i]);
    for (i = 0; i < jobs; i++)
        stats_merge(st, &pool.stats[i]);

    free(threads);
    free(workers);
    free(pool.stats);
}
#else
static size_t default_jobs(void)
{
    return 1;
}

static void run_jobs(char **paths, size_t count, const char *out_dir,
                     size_t jobs, Stats *st)
{
    size_t i;
    (void)jobs;
    for (i = 0; i < count; i++)
        process_file(paths[i], out_dir, st);
}
#endif

static void load_paths(const char *path, char ***out_paths, size_t *out_count)
{
    size_t len = 0;
    char *text = read_file(path, &len);
    char **v = NULL;
    size_t n = 0, cap = 0, pos = 0;
    if (!text) exit(1);
    while (pos < len) {
        size_t le = pos, a, b;
        while (le < len && text[le] != '\n') le++;
        a = pos;
        b = le;
        while (a < b && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r')) a++;
        while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t' ||
                         text[b - 1] == '\r')) b--;
        if (b > a) {
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                v = (char **)realloc(v, cap * sizeof(*v));
                if (!v) die("out of memory");
            }
            v[n] = (char *)malloc(b - a + 1);
            if (!v[n]) die("out of memory");
            memcpy(v[n], text + a, b - a);
            v[n][b - a] = 0;
            n++;
        }
        pos = (le < len) ? le + 1 : le;
    }
    free(text);
    *out_paths = v;
    *out_count = n;
}

static void write_report(const char *path, const Stats *st, size_t missing,
                         size_t jobs)
{
    FILE *f;
    if (!path) return;
    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "stack_flags: cannot write report %s\n", path);
        exit(1);
    }
    fprintf(f,
            "{\"verdict\":\"%s\",\"sites\":%zu,\"applied\":%zu,"
            "\"missing\":%zu,\"files\":%zu,\"files_rewritten\":%zu,"
            "\"functions\":%zu,\"jobs\":%zu}\n",
            missing ? "fail" : "pass", st->sites, st->applied, missing,
            st->files, st->files_rewritten, st->functions, jobs);
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *inputs = NULL, *out_dir = NULL, *site_file = NULL;
    const char *report = NULL;
    long jobs_arg = -1;
    size_t jobs;
    int quiet = 0;
    char **paths = NULL;
    size_t count = 0, i, missing = 0;
    Stats st;

    memset(&st, 0, sizeof(st));
    for (i = 1; i < (size_t)argc; i++) {
        if (!strcmp(argv[i], "--inputs") && i + 1 < (size_t)argc)
            inputs = argv[++i];
        else if (!strcmp(argv[i], "--out-dir") && i + 1 < (size_t)argc)
            out_dir = argv[++i];
        else if (!strcmp(argv[i], "--sites") && i + 1 < (size_t)argc)
            site_file = argv[++i];
        else if (!strcmp(argv[i], "--report") && i + 1 < (size_t)argc)
            report = argv[++i];
        else if (!strcmp(argv[i], "--jobs") && i + 1 < (size_t)argc) {
            char *end = NULL;
            long n = strtol(argv[++i], &end, 10);
            if (!end || *end != 0 || n < 0 || n > 64)
                die("--jobs must be an integer in 0..64");
            jobs_arg = n;
        } else if (!strcmp(argv[i], "--quiet"))
            quiet = 1;
        else if (!strcmp(argv[i], "--help")) {
            puts("stack_flags --inputs FILE --out-dir DIR --sites FILE "
                 "[--report JSON] [--jobs N] [--quiet]");
            return 0;
        } else {
            die("unknown argument");
        }
    }
    if (!inputs || !out_dir || !site_file)
        die("--inputs, --out-dir and --sites are required");

    load_sites(site_file);
    init_site_usage();
    st.sites = nsites;
    load_paths(inputs, &paths, &count);
    if (!count)
        die("no input chunks");
    jobs = jobs_arg <= 0 ? default_jobs() : (size_t)jobs_arg;
    if (jobs > count)
        jobs = count;
    if (jobs < 1)
        jobs = 1;
#if !defined(_WIN32)
    jobs = 1;
#endif
    run_jobs(paths, count, out_dir, jobs, &st);

    for (i = 0; i < nsites; i++) {
        if (atomic_load_explicit(&site_used[i], memory_order_relaxed) == 0) {
            fprintf(stderr, "stack_flags: missing site %s/%s\n",
                    sites[i].function, sites[i].address);
            missing++;
        }
    }
    if (missing) {
        write_report(report, &st, missing, jobs);
        return 1;
    }
    if (st.applied != nsites) {
        fprintf(stderr, "stack_flags: applied %zu of %zu sites\n",
                st.applied, nsites);
        write_report(report, &st, 1, jobs);
        return 1;
    }
    if (!quiet)
        fprintf(stderr,
                "stack_flags: %zu files, %zu rewritten, %zu sites applied, "
                "%zu job(s)\n",
                st.files, st.files_rewritten, st.applied, jobs);
    write_report(report, &st, 0, jobs);
    return 0;
}

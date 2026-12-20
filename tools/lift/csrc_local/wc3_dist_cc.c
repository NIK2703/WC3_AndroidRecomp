/* ccache prefix that distributes an NDK clang compile to a remote worker.
 *
 * C port of tools/dist/wc3_dist_cc.py.  Two transports are selectable with
 * WC3_DIST_TRANSPORT: distcc (default) and ssh (the length-prefixed helper
 * protocol handled by compile_one).  Any transport failure falls back to a
 * normal local compile, so a missing helper cannot break a build.
 */
#include "dist_common.h"
#include "jval.h"
#include "proc.h"
#include "tool_path.h"
#include "zmini.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#define DC_IS_WINDOWS 1
#define DC_MKDIR(p) _mkdir(p)
#define DC_OPEN_EXCL(p) _open((p), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE)
#define DC_CLOSE _close
#define DC_WRITE _write
#define DC_CHMOD(p, m) ((void)(p), (void)(m))
#define DC_PATHSEP ';'
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define DC_IS_WINDOWS 0
#define DC_MKDIR(p) mkdir((p), 0777)
#define DC_OPEN_EXCL(p) open((p), O_CREAT | O_EXCL | O_WRONLY, 0666)
#define DC_CLOSE close
#define DC_WRITE write
#define DC_CHMOD(p, m) chmod((p), (m))
#define DC_PATHSEP ':'
#endif

typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

static void sv_push_own(StrVec *v, char *s)
{
    if (!s) return;
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->v = realloc(v->v, v->cap * sizeof *v->v);
        if (!v->v) exit(2);
    }
    v->v[v->n++] = s;
}

static void sv_push_dup(StrVec *v, const char *s)
{
    size_t n;
    char *d;
    if (!s) return;
    n = strlen(s);
    d = malloc(n + 1);
    if (!d) exit(2);
    memcpy(d, s, n + 1);
    sv_push_own(v, d);
}

static void sv_free(StrVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = v->cap = 0;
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

static char *lower_dup(const char *s)
{
    char *d = xstrdup(s ? s : "");
    char *p;
    for (p = d; *p; p++) *p = (char)tolower((unsigned char)*p);
    return d;
}

static int starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static const char *path_base(const char *path)
{
    const char *p;
    if (!path) return "";
    p = strrchr(path, '/');
#if DC_IS_WINDOWS
    {
        const char *q = strrchr(path, '\\');
        if (q && (!p || q > p)) p = q;
    }
#endif
    return p ? p + 1 : path;
}

static char *path_dirname_dup(const char *path)
{
    const char *p = strrchr(path, '/');
#if DC_IS_WINDOWS
    const char *q = strrchr(path, '\\');
    if (q && (!p || q > p)) p = q;
#endif
    if (!p) return xstrdup("");
    if (p == path) return xstrdup("/");
    {
        size_t n = (size_t)(p - path);
        char *d = malloc(n + 1);
        if (!d) exit(2);
        memcpy(d, path, n);
        d[n] = 0;
        return d;
    }
}

static int parse_int_py(const char *raw, long long *out)
{
    const char *p = raw;
    char *end = NULL;
    long long v;
    if (!p) return 0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0;
    errno = 0;
    v = strtoll(p, &end, 10);
    if (end == p) return 0;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end) return 0;
    *out = v;
    return 1;
}

static double parse_float_py(const char *raw, int *ok)
{
    const char *p = raw;
    char *end = NULL;
    double v;
    if (ok) *ok = 0;
    if (!p) return 0.0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0.0;
    errno = 0;
    v = strtod(p, &end);
    if (end == p) return 0.0;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end) return 0.0;
    if (ok) *ok = 1;
    return v;
}

static char *temp_dir_dup(void)
{
    const char *names[3];
    int i;
#if DC_IS_WINDOWS
    names[0] = "TEMP";
    names[1] = "TMP";
    names[2] = NULL;
#else
    names[0] = "TMPDIR";
    names[1] = "TEMP";
    names[2] = "TMP";
#endif
    for (i = 0; i < 3 && names[i]; i++) {
        const char *v = getenv(names[i]);
        if (v && *v) return xstrdup(v);
    }
#if DC_IS_WINDOWS
    return xstrdup(".");
#else
    return xstrdup("/tmp");
#endif
}

static char *home_dir_dup(void)
{
    const char *h = getenv("HOME");
#if DC_IS_WINDOWS
    if (!h || !*h) h = getenv("USERPROFILE");
    if (!h || !*h) {
        const char *drive = getenv("HOMEDRIVE");
        const char *path = getenv("HOMEPATH");
        if (drive && path) {
            size_t n = strlen(drive) + strlen(path);
            char *r = malloc(n + 1);
            if (!r) exit(2);
            memcpy(r, drive, strlen(drive));
            memcpy(r + strlen(drive), path, strlen(path) + 1);
            return r;
        }
    }
#endif
    if (!h) h = "";
    return xstrdup(h);
}

static char *state_base_dup(void)
{
    const char *explicit = wc3_env("WC3_DIST_STATE_DIR", NULL);
    if (explicit) return xstrdup(explicit);
#if DC_IS_WINDOWS
    {
        const char *local = getenv("LOCALAPPDATA");
        char *base;
        if (!local || !*local) {
            char *tmp = temp_dir_dup();
            char *out = wc3_path_join_dup(tmp, "wc3-dist");
            free(tmp);
            return out;
        }
        base = xstrdup(local);
        {
            char *out = wc3_path_join_dup(base, "wc3-dist");
            free(base);
            return out;
        }
    }
#else
    {
        const char *xdg = wc3_env("XDG_STATE_HOME", NULL);
        char *base;
        char *out;
        if (xdg) {
            base = xstrdup(xdg);
        } else {
            char *home = home_dir_dup();
            char *a = wc3_path_join_dup(home, ".local");
            base = wc3_path_join_dup(a, "state");
            free(home);
            free(a);
        }
        out = wc3_path_join_dup(base, "wc3-dist");
        free(base);
        return out;
    }
#endif
}

static void log_msg(const char *fmt, ...)
{
    const char *dbg = getenv("WC3_DIST_DEBUG");
    time_t now;
    struct tm *tm;
    char stamp[64];
    char msg[4096];
    va_list ap;
    char *base, *file;
    FILE *fp;
    if (!dbg || strcmp(dbg, "1") != 0) return;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    base = state_base_dup();
    wc3_mkdir_p(base);
    file = wc3_path_join_dup(base, "client.log");
    now = time(NULL);
    tm = localtime(&now);
    if (tm) strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S", tm);
    else strcpy(stamp, "1970-01-01T00:00:00");
    fp = fopen(file, "ab");
    if (fp) {
        fprintf(fp, "%s pid=%ld %s\n", stamp, wc3_pid(), msg);
        fclose(fp);
    }
    free(file);
    free(base);
}

static char *g_local_slot;
static char *g_slot;

static int acquire_local_slot(void)
{
    long long count = 0;
    const char *raw;
    long long cpus = wc3_cpu_count();
    const char *wait_raw;
    char *base, *slots, path[4096];
    double wait_sec = 300.0;
    double deadline;
    int announced = 0;
    int okf = 0;
    if (cpus <= 0) cpus = 4;
    raw = wc3_env("WC3_DIST_LOCAL_SLOTS", NULL);
    if (!raw) {
        count = cpus;
    } else if (!parse_int_py(raw, &count)) {
        count = cpus;
    }
    if (count < 1) count = 1;
    wait_raw = wc3_env("WC3_DIST_LOCAL_WAIT", NULL);
    if (wait_raw) {
        double v = parse_float_py(wait_raw, &okf);
        if (okf) wait_sec = v;
    }
    base = state_base_dup();
    slots = wc3_path_join_dup(base, "local-slots");
    free(base);
    if (wc3_mkdir_p(slots) != 0) {
        log_msg("local slot error: cannot create %s", slots);
        free(slots);
        return 0;
    }
    deadline = wc3_monotonic() + wait_sec;
    for (;;) {
        long long index;
        for (index = 0; index < count; index++) {
            int fd;
            snprintf(path, sizeof path, "%s/slot%lld", slots, index);
            fd = DC_OPEN_EXCL(path);
            if (fd >= 0) {
                char nb[64];
                int n = snprintf(nb, sizeof nb, "%ld", wc3_pid());
                if (n > 0) {
                    ssize_t ignored = DC_WRITE(fd, nb, (unsigned)n);
                    (void)ignored;
                }
                DC_CLOSE(fd);
                g_local_slot = xstrdup(path);
                free(slots);
                return 1;
            }
            if (errno == EEXIST) {
                long long mt = 0;
                if (wc3_file_mtime_sec(path, &mt) == 0) {
                    if ((long long)time(NULL) - mt > 300) wc3_unlink(path);
                }
                continue;
            }
        }
        if (!announced) {
            log_msg("waiting for a local compile slot");
            announced = 1;
        }
        if (wc3_monotonic() >= deadline) {
            log_msg("local slot wait timed out; compiling anyway");
            free(slots);
            return 0;
        }
        wc3_sleep_ms(200);
    }
}

static void release_local_slot(void)
{
    if (g_local_slot) {
        wc3_unlink(g_local_slot);
        free(g_local_slot);
        g_local_slot = NULL;
    }
}

static int run_local(const char *compiler, char *const args[], size_t nargs)
{
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    StrVec argv;
    size_t i;
    int rc;
    log_msg("local compile: %s", compiler);
    acquire_local_slot();
    memset(&opt, 0, sizeof opt);
    opt.stdin_inherit = 1;
    opt.stdout_inherit = 1;
    opt.stderr_inherit = 1;
    memset(&argv, 0, sizeof argv);
    sv_push_dup(&argv, compiler);
    for (i = 0; i < nargs; i++) sv_push_dup(&argv, args[i]);
    sv_push_own(&argv, NULL);
    argv.n--; /* argv.v is still NULL-terminated because sv_push_own added it */
    rc = wc3_proc_run(argv.v, &opt, &res);
    wc3_proc_result_free(&res);
    sv_free(&argv);
    release_local_slot();
    return rc;
}

typedef struct {
    char *name;
    char *old;
    int had;
} EnvSave;

static void env_save(EnvSave *s, const char *name)
{
    const char *v = getenv(name);
    s->name = xstrdup(name);
    if (v) {
        s->old = xstrdup(v);
        s->had = 1;
    } else {
        s->old = NULL;
        s->had = 0;
    }
}

static void env_restore(EnvSave *s)
{
    if (!s->name) return;
    if (s->had) wc3_proc_set_env(s->name, s->old ? s->old : "");
    else wc3_proc_set_env(s->name, NULL);
    free(s->name);
    free(s->old);
    s->name = NULL;
    s->old = NULL;
}

static char *abspath_dup(const char *path)
{
    char buf[4096];
    if (wc3_path_resolve(path, buf, sizeof buf) == 0) return xstrdup(buf);
    return xstrdup(path);
}

static int write_file_raw(const char *path, const void *data, size_t len)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    if (len && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        return -1;
    }
    if (fclose(fp) != 0) return -1;
    return 0;
}

static char *read_file_raw(const char *path, size_t *len)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long sz;
    size_t got = 0;
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if ((size_t)sz > 0) got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = 0;
    if (len) *len = got;
    return buf;
}

static void ensure_local_shims(const char *compiler, EnvSave *path_env)
{
    const char *base_raw = path_base(compiler);
    char *base = xstrdup(base_raw);
    char *target;
    const char *shim_dir_env;
    char *directory;
    char *names[2];
    char *paths[2];
    int count = 0, i;
    size_t blen = strlen(base);
    if (blen > 4 && strcmp(base + blen - 4, ".exe") == 0) base[blen - 4] = 0;
    if (strcmp(base, "clang") != 0 && strcmp(base, "clang++") != 0) {
        free(base);
        return;
    }
    if (wc3_path_is_abs(compiler)) {
        target = abspath_dup(compiler);
    } else {
        char found[4096];
        if (wc3_which(compiler, found, sizeof found)) target = abspath_dup(found);
        else target = abspath_dup(compiler);
    }
    shim_dir_env = wc3_env("WC3_DIST_SHIM_DIR", NULL);
    if (shim_dir_env) {
        directory = xstrdup(shim_dir_env);
    } else {
        char *st = state_base_dup();
        directory = wc3_path_join_dup(st, "shims");
        free(st);
    }
    if (wc3_mkdir_p(directory) != 0) {
        log_msg("shim directory error: cannot create %s", directory);
        free(directory);
        free(target);
        free(base);
        return;
    }
    names[0] = xstrdup(base);
    paths[0] = xstrdup(target);
    count = 1;
    {
        char *dir = path_dirname_dup(target);
        const char *sib_name = strcmp(base, "clang") == 0 ? "clang++" : "clang";
        char *sibling = wc3_path_join_dup(dir, sib_name);
        if (wc3_is_file(sibling)) {
            names[count] = xstrdup(sib_name);
            paths[count] = xstrdup(sibling);
            count++;
        }
        free(sibling);
        free(dir);
    }
    for (i = 0; i < count; i++) {
        char *q = wc3_shlex_quote_dup(paths[i]);
        size_t clen = strlen("#!/bin/sh\nexec \n \"$@\"\n") + strlen(q ? q : "");
        char *content = malloc(clen + 1);
        char *shim = wc3_path_join_dup(directory, names[i]);
        size_t existing_len = 0;
        char *existing;
        if (content) {
            snprintf(content, clen + 1, "#!/bin/sh\nexec %s \"$@\"\n", q ? q : "");
        }
        existing = read_file_raw(shim, &existing_len);
        if (existing && content && existing_len == strlen(content) &&
            memcmp(existing, content, existing_len) == 0) {
            DC_CHMOD(shim, 0755);
            free(existing);
            free(content);
            free(q);
            free(shim);
            continue;
        }
        free(existing);
        if (content) {
            char tmpname[4096];
            snprintf(tmpname, sizeof tmpname, "%s/%s.%ld.tmp", directory,
                     names[i], wc3_pid());
            if (write_file_raw(tmpname, content, strlen(content)) == 0) {
                DC_CHMOD(tmpname, 0755);
                if (wc3_rename_replace(tmpname, shim) != 0) {
                    wc3_unlink(tmpname);
                    log_msg("shim write failed for %s: rename failed", shim);
                }
            } else {
                log_msg("shim write failed for %s: write failed", shim);
            }
        }
        free(content);
        free(q);
        free(shim);
    }
    {
        char *newpath;
        const char *oldpath = "";
        size_t need;
        if (path_env && path_env->old) oldpath = path_env->old;
        need = strlen(directory) + 1 + strlen(oldpath) + 1;
        newpath = malloc(need);
        if (newpath) {
            snprintf(newpath, need, "%s%c%s", directory, DC_PATHSEP, oldpath);
            wc3_proc_set_env("PATH", newpath);
            free(newpath);
        }
    }
    for (i = 0; i < count; i++) {
        free(names[i]);
        free(paths[i]);
    }
    free(directory);
    free(target);
    free(base);
}

static int in_list(const char *arg, const char *const *list, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (list[i] && strcmp(arg, list[i]) == 0) return 1;
    return 0;
}

static const char *const VALUE_FLAGS[] = {
    "-o", "-MF", "-MT", "-MJ", "-I", "-isystem", "-iquote", "-idirafter",
    "-include", "-imacros", "-D", "-U", "-F", "-iframework", "-iprefix",
    "-iwithprefix", "-iwithprefixbefore", "-isysroot", "-resource-dir",
    "--sysroot", "-x", "-target",
};
#define N_VALUE_FLAGS (sizeof VALUE_FLAGS / sizeof VALUE_FLAGS[0])

static const char *const DROP_FLAGS[] = {
    "-o", "-MF", "-MT", "-MJ", "-c", "-E", "-MD", "-MMD", "-M", "-MM",
    "-fdiagnostics-color",
};
#define N_DROP_FLAGS (sizeof DROP_FLAGS / sizeof DROP_FLAGS[0])

static const char *const SOURCE_EXTS[] = {
    ".c", ".cc", ".cpp", ".cxx", ".c++", ".cp",
};
static const char *const CPP_EXTS[] = {
    ".cc", ".cpp", ".cxx", ".c++", ".cp",
};

static const char *find_output(char *const args[], size_t nargs)
{
    size_t i;
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        if (strcmp(arg, "-o") == 0 && i + 1 < nargs) return args[i + 1];
        if (starts_with(arg, "-o") && strlen(arg) > 2 &&
            !starts_with(arg, "-Obj"))
            return arg + 2;
    }
    return NULL;
}

static char *ext_lower_dup(const char *path)
{
    const char *base = path_base(path);
    const char *dot = strrchr(base, '.');
    char *e;
    if (!dot || dot == base) return xstrdup("");
    e = xstrdup(dot);
    {
        char *p;
        for (p = e; *p; p++) *p = (char)tolower((unsigned char)*p);
    }
    return e;
}

static const char *find_input(char *const args[], size_t nargs)
{
    const char *found = NULL;
    int skip_next = 0;
    size_t i;
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        if (skip_next) {
            skip_next = 0;
            continue;
        }
        if (in_list(arg, VALUE_FLAGS, N_VALUE_FLAGS)) {
            skip_next = 1;
            continue;
        }
        if (arg[0] == '-') continue;
        {
            char *ext = ext_lower_dup(arg);
            if (in_list(ext, SOURCE_EXTS, sizeof SOURCE_EXTS / sizeof SOURCE_EXTS[0]))
                found = arg;
            free(ext);
        }
    }
    return found;
}

static const char *detect_language(const char *compiler, const char *source,
                                   char *const args[], size_t nargs)
{
    size_t i;
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        const char *value = NULL;
        char *lv = NULL;
        if (strcmp(arg, "-x") == 0 && i + 1 < nargs) {
            value = args[i + 1];
        } else if (starts_with(arg, "-x") && strlen(arg) > 2) {
            value = arg + 2;
        }
        if (value) {
            lv = lower_dup(value);
            if (strcmp(lv, "c") == 0 || strcmp(lv, "cpp-output") == 0) {
                free(lv);
                return "cpp-output";
            }
            if (strcmp(lv, "c++") == 0 || strcmp(lv, "c++-cpp-output") == 0) {
                free(lv);
                return "c++-cpp-output";
            }
            if (strcmp(lv, "objective-c") == 0 ||
                strcmp(lv, "objective-c++") == 0 ||
                strcmp(lv, "assembler") == 0 ||
                strcmp(lv, "assembler-with-cpp") == 0) {
                free(lv);
                return NULL;
            }
            free(lv);
        }
    }
    {
        char *base = lower_dup(path_base(compiler));
        int is_cpp = strstr(base, "++") != NULL;
        free(base);
        if (is_cpp) return "c++-cpp-output";
    }
    if (source) {
        char *ext = ext_lower_dup(source);
        if (in_list(ext, CPP_EXTS, sizeof CPP_EXTS / sizeof CPP_EXTS[0])) {
            free(ext);
            return "c++-cpp-output";
        }
        if (strcmp(ext, ".c") == 0) {
            free(ext);
            return "cpp-output";
        }
        free(ext);
    }
    return NULL;
}

static int debug_enabled(char *const args[], size_t nargs)
{
    int enabled = 0;
    size_t i;
    static const char *const prefixes[] = {
        "-ggdb", "-gdwarf-", "-gcodeview", "-gline-tables-only", "-gmodules",
        "-gsplit-dwarf", "-gstatement-frontiers",
    };
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        if (strcmp(arg, "-g0") == 0) {
            enabled = 0;
        } else if (strcmp(arg, "-g") == 0 ||
                   (starts_with(arg, "-g") && strlen(arg) == 3 &&
                    isdigit((unsigned char)arg[2]))) {
            enabled = 1;
        } else {
            size_t k;
            for (k = 0; k < sizeof prefixes / sizeof prefixes[0]; k++) {
                if (starts_with(arg, prefixes[k])) {
                    enabled = 1;
                    break;
                }
            }
        }
    }
    return enabled;
}

static const char *profile_mode(char *const args[], size_t nargs)
{
    int use = 0, generate = 0, other = 0;
    size_t i;
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        if (starts_with(arg, "-fprofile-instr-use") ||
            starts_with(arg, "-fprofile-use")) {
            use = 1;
        } else if (starts_with(arg, "-fprofile-instr-generate") ||
                   starts_with(arg, "-fprofile-generate") ||
                   starts_with(arg, "-fcs-profile-generate")) {
            generate = 1;
        } else if (starts_with(arg, "-fprofile") ||
                   starts_with(arg, "-fcs-profile") ||
                   starts_with(arg, "-fauto-profile")) {
            other = 1;
        }
    }
    if (use) return "use";
    if (generate) return "generate";
    if (other) return "other";
    return NULL;
}

static int eligible(const char *compiler, char *const args[], size_t nargs)
{
    const char *dist = getenv("WC3_DIST");
    char *base;
    char *norm;
    const char *ndk_root;
    int is_ndk = 0;
    int allow_lto, allow_pgo, profile_ready;
    const char *pgo;
    size_t i;
    if (!dist || strcmp(dist, "1") != 0) return 0;
    base = lower_dup(path_base(compiler));
    if (strcmp(base, "clang") != 0 && strcmp(base, "clang.exe") != 0 &&
        strcmp(base, "clang++") != 0 && strcmp(base, "clang++.exe") != 0) {
        free(base);
        return 0;
    }
    free(base);
    norm = lower_dup(compiler);
    {
        char *p;
        for (p = norm; *p; p++)
            if (*p == '\\') *p = '/';
    }
    if (strstr(norm, "/ndk/") || strstr(norm, "/android-ndk")) is_ndk = 1;
    ndk_root = wc3_env("WC3_DIST_NDK_ROOT", NULL);
    if (ndk_root) {
        char *pref = lower_dup(ndk_root);
        char *p;
        size_t len;
        for (p = pref; *p; p++)
            if (*p == '\\') *p = '/';
        len = strlen(pref);
        while (len > 0 && pref[len - 1] == '/') pref[--len] = 0;
        {
            char *with = malloc(len + 2);
            if (with) {
                memcpy(with, pref, len);
                with[len] = '/';
                with[len + 1] = 0;
                if (starts_with(norm, with)) is_ndk = 1;
                free(with);
            }
        }
        free(pref);
    }
    free(norm);
    if (!is_ndk) return 0;
    if (!in_list("-c", (const char *const *)args, nargs) &&
        !({ size_t k; int has = 0; for (k = 0; k < nargs; k++) if (strcmp(args[k], "-c") == 0) has = 1; has; }))
        return 0;
    if (!find_output(args, nargs)) return 0;
    for (i = 0; i < nargs; i++) {
        if (strcmp(args[i], "-E") == 0 || strcmp(args[i], "-S") == 0)
            return 0;
    }
    if (debug_enabled(args, nargs)) return 0;
    allow_lto = strcmp(wc3_env("WC3_DIST_ALLOW_LTO", ""), "1") == 0;
    allow_pgo = strcmp(wc3_env("WC3_DIST_ALLOW_PGO", ""), "1") == 0;
    profile_ready = strcmp(wc3_env("WC3_DIST_PGO_PROFILE_READY", ""), "1") == 0;
    for (i = 0; i < nargs; i++) {
        if (starts_with(args[i], "-flto") && !allow_lto) return 0;
    }
    pgo = profile_mode(args, nargs);
    if (pgo) {
        if (!allow_pgo) return 0;
        if (strcmp(pgo, "use") == 0 && !profile_ready) return 0;
        if (strcmp(pgo, "use") != 0 && strcmp(pgo, "generate") != 0)
            return 0;
    }
    for (i = 0; i < nargs; i++) {
        const char *arg = args[i];
        if (strcmp(arg, "--coverage") == 0 ||
            strcmp(arg, "-ftest-coverage") == 0 ||
            strcmp(arg, "-fprofile-arcs") == 0)
            return 0;
        if (starts_with(arg, "-MJ") || starts_with(arg, "-save-temps") ||
            starts_with(arg, "-include-pch") || starts_with(arg, "-fmodules") ||
            starts_with(arg, "-fmodule-") || starts_with(arg, "-fpass-plugin"))
            return 0;
        if (arg[0] == '@') return 0;
        if (strcmp(arg, "-Xclang") == 0 || strcmp(arg, "-load") == 0)
            return 0;
    }
    {
        const char *source = find_input(args, nargs);
        if (!source || !wc3_is_file(source)) return 0;
        if (!detect_language(compiler, source, args, nargs)) return 0;
    }
    return 1;
}

static int run_distcc(const char *compiler, char *const args[], size_t nargs,
                      int local_only)
{
    const char *distcc_env;
    char *distcc = NULL;
    char *distcc_compiler = NULL;
    char *tmpdir_alloc = NULL;
    EnvSave env_tmpdir, env_rewrite, env_uncached, env_hosts, env_path;
    StrVec argv;
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    char *tmpdir;
    int rc;
    memset(&env_tmpdir, 0, sizeof env_tmpdir);
    memset(&env_rewrite, 0, sizeof env_rewrite);
    memset(&env_uncached, 0, sizeof env_uncached);
    memset(&env_hosts, 0, sizeof env_hosts);
    memset(&env_path, 0, sizeof env_path);
    memset(&argv, 0, sizeof argv);
    if (DC_IS_WINDOWS) {
        distcc_env = wc3_env("WC3_DISTCC_EXE", "C:\\msys64\\usr\\bin\\distcc.exe");
        if (!wc3_is_file(distcc_env)) {
            log_msg("distcc not found: %s", distcc_env);
            return run_local(compiler, args, nargs);
        }
        distcc = xstrdup(distcc_env);
    } else {
        char found[4096];
        distcc_env = wc3_env("WC3_DISTCC_EXE", NULL);
        if (!distcc_env) {
            if (wc3_which("distcc", found, sizeof found))
                distcc = xstrdup(found);
            else
                distcc = xstrdup("");
        } else if (wc3_is_file(distcc_env) ||
                   wc3_which(distcc_env, found, sizeof found)) {
            distcc = xstrdup(distcc_env);
        } else {
            distcc = xstrdup("");
        }
        if (!distcc[0]) {
            log_msg("distcc not found: %s", distcc_env ? distcc_env : "");
            free(distcc);
            return run_local(compiler, args, nargs);
        }
    }
    /* os.environ.setdefault("TMPDIR", tempfile.gettempdir()) */
    env_save(&env_tmpdir, "TMPDIR");
    if (!env_tmpdir.had) {
        tmpdir_alloc = temp_dir_dup();
        wc3_proc_set_env("TMPDIR", tmpdir_alloc);
    }
    tmpdir = getenv("TMPDIR");
    if (tmpdir && *tmpdir && !wc3_is_dir(tmpdir)) {
        if (!tmpdir_alloc) tmpdir_alloc = temp_dir_dup();
        wc3_proc_set_env("TMPDIR", tmpdir_alloc);
    }
    {
        const char *state = wc3_env("DISTCC_DIR", NULL);
        if (state) wc3_mkdir_p(state);
    }
    env_save(&env_rewrite, "DISTCC_NO_REWRITE_CROSS");
    wc3_proc_set_env("DISTCC_NO_REWRITE_CROSS", "1");
    env_save(&env_uncached, "UNCACHED_ERR_FD");
    wc3_proc_set_env("UNCACHED_ERR_FD", NULL);
    if (local_only) {
        const char *raw = wc3_env("WC3_DIST_LOCAL_SLOTS", NULL);
        long long slots;
        char hosts[256];
        if (!raw || !parse_int_py(raw, &slots)) slots = wc3_cpu_count();
        if (slots < 1) slots = 1;
        env_save(&env_hosts, "DISTCC_HOSTS");
        snprintf(hosts, sizeof hosts,
                 "localhost/%lld --localslots=%lld --localslots_cpp=%lld",
                 slots, slots, slots);
        wc3_proc_set_env("DISTCC_HOSTS", hosts);
    }
    {
        const char *bm_env = wc3_env("WC3_DIST_REMOTE_BASENAME",
                                     DC_IS_WINDOWS ? "0" : "1");
        int basename_mode = strcmp(bm_env, "1") == 0;
        env_save(&env_path, "PATH");
        if (basename_mode) {
            const char *base = path_base(compiler);
            size_t bl = strlen(base);
            if (bl > 4 && strcmp(base + bl - 4, ".exe") == 0) bl -= 4;
            distcc_compiler = malloc(bl + 1);
            if (distcc_compiler) {
                memcpy(distcc_compiler, base, bl);
                distcc_compiler[bl] = 0;
            }
            ensure_local_shims(compiler, &env_path);
        } else if (DC_IS_WINDOWS) {
            char *p;
            distcc_compiler = xstrdup(compiler);
            for (p = distcc_compiler; *p; p++)
                if (*p == '/') *p = '\\';
        } else {
            distcc_compiler = xstrdup(compiler);
        }
    }
    log_msg("distcc%s: %s", local_only ? " local" : "", distcc_compiler);
    sv_push_dup(&argv, distcc);
    sv_push_dup(&argv, distcc_compiler);
    {
        size_t i;
        for (i = 0; i < nargs; i++) sv_push_dup(&argv, args[i]);
    }
    sv_push_own(&argv, NULL);
    argv.n--;
    memset(&opt, 0, sizeof opt);
    opt.stdin_inherit = 1;
    opt.stdout_inherit = 1;
    opt.stderr_inherit = 1;
    rc = wc3_proc_run(argv.v, &opt, &res);
    wc3_proc_result_free(&res);
    sv_free(&argv);
    env_restore(&env_path);
    env_restore(&env_hosts);
    env_restore(&env_uncached);
    env_restore(&env_rewrite);
    env_restore(&env_tmpdir);
    free(tmpdir_alloc);
    free(distcc);
    free(distcc_compiler);
    if (rc == -1) {
        log_msg("distcc launch failed");
        return run_local(compiler, args, nargs);
    }
    return rc;
}

static long long slot_limit(void)
{
    static const char *const names[3] = {
        "WC3_DIST_SLOTS", "WC3_DIST_JOBS", "CMAKE_BUILD_PARALLEL_LEVEL",
    };
    int i;
    for (i = 0; i < 3; i++) {
        const char *raw = wc3_env(names[i], NULL);
        long long value;
        if (!raw) continue;
        if (!parse_int_py(raw, &value)) continue;
        if (value > 0) return value;
    }
    {
        long long c = wc3_cpu_count();
        return c > 0 ? c : 1;
    }
}

static char *acquire_slot(void)
{
    long long count = slot_limit();
    char *base, *slots, path[4096];
    long long index;
    if (count <= 0) return NULL;
    base = state_base_dup();
    slots = wc3_path_join_dup(base, "slots");
    free(base);
    if (wc3_mkdir_p(slots) != 0) {
        log_msg("slot error: cannot create %s", slots);
        free(slots);
        return NULL;
    }
    for (index = 0; index < count; index++) {
        int fd;
        snprintf(path, sizeof path, "%s/slot%lld", slots, index);
        fd = DC_OPEN_EXCL(path);
        if (fd < 0) {
            if (errno == EEXIST) {
                long long mt = 0;
                if (wc3_file_mtime_sec(path, &mt) == 0) {
                    if ((long long)time(NULL) - mt > 1800) wc3_unlink(path);
                }
                continue;
            }
            continue;
        }
        {
            char nb[64];
            int n = snprintf(nb, sizeof nb, "%ld", wc3_pid());
            if (n > 0) {
                ssize_t ignored = DC_WRITE(fd, nb, (unsigned)n);
                (void)ignored;
            }
        }
        DC_CLOSE(fd);
        free(slots);
        return xstrdup(path);
    }
    free(slots);
    return NULL;
}

static void release_slot(void)
{
    if (g_slot) {
        wc3_unlink(g_slot);
        free(g_slot);
        g_slot = NULL;
    }
}

static char *resolve_host(void)
{
    const char *explicit = wc3_env("WC3_DIST_HOST", NULL);
    const char *script =
        "$ErrorActionPreference='SilentlyContinue';"
        "$a=(Resolve-DnsName ideapad -Type A | "
        "Where-Object {$_.IPAddress -match '^\\d+\\.'} | Select-Object -First 1).IPAddress;"
        "if(-not $a){$a=[System.Net.Dns]::GetHostAddresses('ideapad') | "
        "Where-Object {$_.AddressFamily -eq 'InterNetwork'} | Select-Object -First 1;"
        "$a=$a.IPAddressToString};"
        "$n=Get-NetNeighbor -IPAddress $a -AddressFamily IPv4 | Select-Object -First 1;"
        "if(-not $n){Test-Connection -ComputerName $a -Count 1 -Quiet|Out-Null;"
        "$n=Get-NetNeighbor -IPAddress $a -AddressFamily IPv4 | Select-Object -First 1};"
        "if($n){$v=Get-NetNeighbor -InterfaceIndex $n.InterfaceIndex -AddressFamily IPv6 | "
        "Where-Object {$_.IPAddress -like 'fe80::*' -and $_.LinkLayerAddress -eq $n.LinkLayerAddress} | "
        "Select-Object -First 1;"
        "if($v){Write-Output ('{0}%{1}' -f $v.IPAddress,$n.InterfaceIndex)}}";
    char *argv[5];
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    char *host = NULL;
    if (explicit) return xstrdup(explicit);
    argv[0] = (char *)"powershell";
    argv[1] = (char *)"-NoProfile";
    argv[2] = (char *)"-Command";
    argv[3] = (char *)script;
    argv[4] = NULL;
    memset(&opt, 0, sizeof opt);
    opt.stdin_inherit = 1;
    opt.stdout_inherit = 0;
    opt.stderr_inherit = 0;
    opt.timeout_ms = 20000;
    wc3_proc_run(argv, &opt, &res);
    if (res.spawn_failed || res.timed_out) {
        wc3_proc_result_free(&res);
        return xstrdup("");
    }
    if (res.out) {
        char *p = res.out;
        char *last = NULL;
        while (*p) {
            char *nl = strchr(p, '\n');
            char *end = nl ? nl : p + strlen(p);
            char *a = p, *b = end;
            while (a < b && isspace((unsigned char)*a)) a++;
            while (b > a && isspace((unsigned char)b[-1])) b--;
            if (b > a) {
                free(last);
                last = malloc((size_t)(b - a) + 1);
                if (last) {
                    memcpy(last, a, (size_t)(b - a));
                    last[b - a] = 0;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        if (last) {
            host = last;
        }
    }
    wc3_proc_result_free(&res);
    if (!host) host = xstrdup("");
    return host;
}

static Wc3ProcResult preprocess(const char *compiler, char *const args[],
                                size_t nargs, const char *output)
{
    StrVec cmd;
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    size_t i = 0;
    memset(&cmd, 0, sizeof cmd);
    while (i < nargs) {
        const char *arg = args[i];
        if (strcmp(arg, "-c") == 0) {
            sv_push_dup(&cmd, "-E");
            i++;
            continue;
        }
        if (strcmp(arg, "-o") == 0 && i + 1 < nargs) {
            sv_push_dup(&cmd, "-o");
            sv_push_dup(&cmd, output);
            i += 2;
            continue;
        }
        if (starts_with(arg, "-o") && strlen(arg) > 2 &&
            !starts_with(arg, "-Obj")) {
            sv_push_dup(&cmd, "-o");
            sv_push_dup(&cmd, output);
            i++;
            continue;
        }
        sv_push_dup(&cmd, arg);
        i++;
    }
    log_msg("preprocess: %s", compiler);
    {
        StrVec argv;
        size_t k;
        memset(&argv, 0, sizeof argv);
        sv_push_dup(&argv, compiler);
        for (k = 0; k < cmd.n; k++) sv_push_dup(&argv, cmd.v[k]);
        sv_push_own(&argv, NULL);
        argv.n--;
        memset(&opt, 0, sizeof opt);
        opt.stdin_inherit = 1;
        opt.stdout_inherit = 0;
        opt.stderr_inherit = 0;
        wc3_proc_run(argv.v, &opt, &res);
        sv_free(&argv);
    }
    sv_free(&cmd);
    return res;
}

static void remote_args(StrVec *result, char *const args[], size_t nargs,
                        const char *original_source, const char *language)
{
    static const char *const prefixes1[] = {
        "--sysroot=", "-isystem", "-iquote", "-idirafter", "-include",
        "-imacros", "-iprefix", "-iwithprefix", "-isysroot", "-resource-dir",
    };
    static const char *const prefixes2[] = {
        "-I", "-D", "-U", "-F", "-iframework", "-x",
    };
    size_t i = 0;
    while (i < nargs) {
        const char *arg = args[i];
        size_t k;
        if (strcmp(arg, original_source) == 0) {
            i++;
            continue;
        }
        if (strcmp(arg, "-o") == 0 || strcmp(arg, "-MF") == 0 ||
            strcmp(arg, "-MT") == 0 || strcmp(arg, "-MJ") == 0) {
            i += 2;
            continue;
        }
        if ((starts_with(arg, "-MF") || starts_with(arg, "-MT") ||
             starts_with(arg, "-MJ")) && strlen(arg) > 3) {
            i++;
            continue;
        }
        if (starts_with(arg, "-o") && strlen(arg) > 2 &&
            !starts_with(arg, "-Obj")) {
            i++;
            continue;
        }
        if (in_list(arg, DROP_FLAGS, N_DROP_FLAGS)) {
            i++;
            continue;
        }
        if (in_list(arg, VALUE_FLAGS, N_VALUE_FLAGS)) {
            i += 2;
            continue;
        }
        for (k = 0; k < sizeof prefixes1 / sizeof prefixes1[0]; k++) {
            if (starts_with(arg, prefixes1[k])) break;
        }
        if (k < sizeof prefixes1 / sizeof prefixes1[0]) {
            i++;
            continue;
        }
        for (k = 0; k < sizeof prefixes2 / sizeof prefixes2[0]; k++) {
            if (starts_with(arg, prefixes2[k])) break;
        }
        if (k < sizeof prefixes2 / sizeof prefixes2[0]) {
            i++;
            continue;
        }
        sv_push_dup(result, arg);
        i++;
    }
    sv_push_dup(result, "-c");
    sv_push_dup(result, "-x");
    sv_push_dup(result, language);
}

static void ssh_command(StrVec *command, const char *host)
{
    char ssh_default[1024];
    const char *ssh_env;
    char *ssh;
    const char *key_env;
    char *key;
    char key_default[1024];
    char *home;
    const char *script;
    const char *user;
    char target[1200];
    char remote[2048];
    if (DC_IS_WINDOWS) {
        ssh_env = wc3_env("WC3_DIST_SSH",
                          "C:\\Program Files\\Git\\usr\\bin\\ssh.exe");
        ssh = xstrdup(ssh_env);
        key_env = wc3_env("WC3_DIST_KEY", NULL);
        if (key_env) {
            key = xstrdup(key_env);
        } else {
            home = home_dir_dup();
            {
                char *a = wc3_path_join_dup(home, ".ssh");
                key = wc3_path_join_dup(a, "id_ideapad");
                free(a);
            }
            free(home);
        }
    } else {
        char found[4096];
        ssh_env = wc3_env("WC3_DIST_SSH", NULL);
        if (ssh_env) ssh = xstrdup(ssh_env);
        else if (wc3_which("ssh", found, sizeof found)) ssh = xstrdup(found);
        else ssh = xstrdup("ssh");
        (void)ssh_default;
        key_env = wc3_env("WC3_DIST_KEY", NULL);
        if (key_env) {
            key = xstrdup(key_env);
        } else {
            home = home_dir_dup();
            {
                char *a = wc3_path_join_dup(home, ".ssh");
                key = wc3_path_join_dup(a, "id_wc3_pc");
                free(a);
            }
            free(home);
        }
        (void)key_default;
    }
    script = wc3_env("WC3_DIST_REMOTE_SCRIPT", "E:/wc3-dist/compile_one.exe");
    user = wc3_env("WC3_DIST_USER", "nikita");
    sv_push_dup(command, ssh);
    sv_push_dup(command, "-T");
    sv_push_dup(command, "-i");
    sv_push_own(command, key);
    sv_push_dup(command, "-o");
    sv_push_dup(command, "BatchMode=yes");
    sv_push_dup(command, "-o");
    sv_push_dup(command, "ConnectTimeout=8");
    sv_push_dup(command, "-o");
    sv_push_dup(command, "StrictHostKeyChecking=accept-new");
    sv_push_dup(command, "-o");
    sv_push_dup(command, "HostKeyAlias=ideapad");
    sv_push_dup(command, "-o");
    sv_push_dup(command, "WarnWeakCrypto=no");
    sv_push_dup(command, "-o");
    sv_push_dup(command, "LogLevel=ERROR");
    snprintf(target, sizeof target, "%s@%s", user, host);
    sv_push_dup(command, target);
    snprintf(remote, sizeof remote, "\"%s\"", script);
    sv_push_dup(command, remote);
    free(ssh);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - i * 8));
}

static void log_suffix(const char *label, const char *data, size_t len)
{
    size_t start = len > 500 ? len - 500 : 0;
    char buf[512];
    size_t n = len - start;
    if (n > 500) n = 500;
    memcpy(buf, data + start, n);
    buf[n] = 0;
    log_msg("%s%s", label, buf);
}

static int remote_compile(const char *compiler, char *const args[],
                          size_t nargs, const char *original_source,
                          const char *source, const char *output,
                          const char *language)
{
    size_t source_len = 0;
    char *payload_source = read_file_raw(source, &source_len);
    Jv *header = NULL;
    StrVec rargs;
    char *raw_header = NULL;
    size_t raw_header_len;
    uint8_t *compressed = NULL;
    size_t compressed_len = 0;
    uint8_t *payload = NULL;
    size_t payload_len;
    char *host = NULL;
    StrVec command;
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    double started, elapsed = 0.0;
    const char *timeout_raw;
    long long timeout_sec = 900;
    int rc_out = -1;
    if (!payload_source) {
        log_msg("source read failed: %s", source);
        return -1;
    }
    memset(&rargs, 0, sizeof rargs);
    remote_args(&rargs, args, nargs, original_source, language);
    timeout_raw = wc3_env("WC3_DIST_TIMEOUT", "900");
    if (!parse_int_py(timeout_raw, &timeout_sec)) timeout_sec = 900;
    header = jv_parse("{}", 2, NULL, 0);
    if (!header) {
        free(payload_source);
        sv_free(&rargs);
        return -1;
    }
    {
        char *bs = xstrdup(compiler);
        char *p;
        Jv *arr = jv_parse("[]", 2, NULL, 0);
        size_t i;
        for (p = bs; *p; p++)
            if (*p == '\\') *p = '/';
        jv_set_str(header, "compiler", bs);
        free(bs);
        for (i = 0; i < rargs.n; i++)
            jv_push(arr, jv_str(rargs.v[i]));
        jv_set(header, "args", arr);
        jv_set_str(header, "lang", language);
        jv_set_str(header, "source_name", path_base(source));
        jv_set_int(header, "timeout", timeout_sec);
    }
    sv_free(&rargs);
    raw_header = jv_dump(header, -1, 0);
    jv_free(header);
    if (!raw_header) {
        free(payload_source);
        return -1;
    }
    raw_header_len = strlen(raw_header);
    if (wc3_zlib_compress((const uint8_t *)payload_source, source_len,
                          &compressed, &compressed_len) != 0) {
        free(raw_header);
        free(payload_source);
        return -1;
    }
    free(payload_source);
    payload_len = 4 + raw_header_len + 8 + compressed_len;
    payload = malloc(payload_len);
    if (!payload) exit(2);
    put_be32(payload, (uint32_t)raw_header_len);
    memcpy(payload + 4, raw_header, raw_header_len);
    put_be64(payload + 4 + raw_header_len, (uint64_t)compressed_len);
    memcpy(payload + 4 + raw_header_len + 8, compressed, compressed_len);
    free(raw_header);
    free(compressed);

    host = resolve_host();
    memset(&command, 0, sizeof command);
    ssh_command(&command, host);
    if (!wc3_is_file(command.v[0])) {
        log_msg("ssh not found: %s", command.v[0]);
        sv_free(&command);
        free(host);
        free(payload);
        return -1;
    }
    sv_push_own(&command, NULL);
    command.n--;
    started = wc3_monotonic();
    memset(&opt, 0, sizeof opt);
    opt.stdin_inherit = 0;
    opt.stdin_data = (const char *)payload;
    opt.stdin_len = payload_len;
    opt.stdout_inherit = 0;
    opt.stderr_inherit = 0;
    if (timeout_sec + 120 <= 0) {
        log_msg("ssh failed: timeout");
        sv_free(&command);
        free(host);
        free(payload);
        return -1;
    }
    opt.timeout_ms = (int)((timeout_sec + 120) * 1000LL > 2147483000LL
                               ? 2147483000LL
                               : (timeout_sec + 120) * 1000LL);
    wc3_proc_run(command.v, &opt, &res);
    elapsed = wc3_monotonic() - started;
    sv_free(&command);
    free(payload);
    if (res.timed_out) {
        log_msg("ssh failed: timed out");
        wc3_proc_result_free(&res);
        free(host);
        return -1;
    }
    if (res.rc != 0 || res.out_len < 4) {
        log_msg("transport rc=%d host=%s", res.rc, host);
        log_suffix("transport stderr=", res.err ? res.err : "", res.err_len);
        wc3_proc_result_free(&res);
        free(host);
        return -1;
    }
    {
        const uint8_t *out = (const uint8_t *)res.out;
        uint32_t header_len = get_be32(out);
        if (header_len == 0 || (size_t)header_len + 4 > res.out_len) {
            log_msg("bad response header");
            wc3_proc_result_free(&res);
            free(host);
            return -1;
        }
        {
            char *htext = malloc((size_t)header_len + 1);
            char err[256];
            Jv *result;
            const Jv *rcv;
            long long result_rc = 1;
            if (!htext) exit(2);
            memcpy(htext, out + 4, header_len);
            htext[header_len] = 0;
            err[0] = 0;
            result = jv_parse(htext, header_len, err, sizeof err);
            free(htext);
            if (!result) {
                log_msg("bad response json: %s", err);
                wc3_proc_result_free(&res);
                free(host);
                return -1;
            }
            rcv = jv_get(result, "rc");
            if (rcv && rcv->type == JV_INT) result_rc = rcv->integer;
            else if (rcv && rcv->type == JV_DOUBLE) result_rc = (long long)rcv->dbl;
            else if (rcv && rcv->type == JV_BOOL) result_rc = rcv->boolean ? 1 : 0;
            else if (rcv && rcv->type == JV_STR) {
                long long tmp;
                if (parse_int_py(rcv->str, &tmp)) result_rc = tmp;
            }
            if (result_rc == 125) {
                const Jv *sv = jv_get(result, "stderr");
                const char *s = sv && sv->type == JV_STR ? sv->str : "";
                log_suffix("helper error: ", s, strlen(s));
                jv_free(result);
                wc3_proc_result_free(&res);
                free(host);
                return -1;
            }
            if (result_rc != 0) {
                const Jv *sv = jv_get(result, "stderr");
                const char *s = sv && sv->type == JV_STR ? sv->str : "";
                if (*s) {
                    fputs(s, stderr);
                    fflush(stderr);
                }
                log_msg("remote compile rc=%lld host=%s %.1fs",
                        result_rc, host, elapsed);
                jv_free(result);
                wc3_proc_result_free(&res);
                free(host);
                return (int)result_rc;
            }
            jv_free(result);
            {
                const uint8_t *body = out + 4 + header_len;
                size_t body_len = res.out_len - 4 - header_len;
                uint8_t *obj = NULL;
                size_t obj_len = 0;
                if (body_len > 0) {
                    if (wc3_zlib_decompress(body, body_len, 0, &obj, &obj_len) != 0) {
                        log_msg("object decompress failed");
                        wc3_proc_result_free(&res);
                        free(host);
                        return -1;
                    }
                }
                {
                    char *abs = abspath_dup(output);
                    char *dir = path_dirname_dup(abs);
                    char temp[4096];
                    free(abs);
                    if (dir[0] && strcmp(dir, ".") != 0) wc3_mkdir_p(dir);
                    free(dir);
                    snprintf(temp, sizeof temp, "%s.dist.%ld.tmp", output, wc3_pid());
                    if (write_file_raw(temp, obj ? obj : (const uint8_t *)"",
                                       obj_len) != 0 ||
                        wc3_rename_replace(temp, output) != 0) {
                        wc3_unlink(temp);
                        free(obj);
                        log_msg("object write failed: %s", output);
                        wc3_proc_result_free(&res);
                        free(host);
                        return -1;
                    }
                    log_msg("remote compile rc=0 host=%s %.1fs bytes=%zu",
                            host, elapsed, obj_len);
                    free(obj);
                    rc_out = 0;
                }
            }
        }
    }
    wc3_proc_result_free(&res);
    free(host);
    return rc_out;
}

static int make_temp_input(const char *suffix, char **path_out)
{
#if DC_IS_WINDOWS
    static unsigned long counter;
#else
    static unsigned long counter;
#endif
    char *tmpdir = temp_dir_dup();
    int fd = -1;
    char path[4096];
    int tries;
    for (tries = 0; tries < 1000; tries++) {
        snprintf(path, sizeof path, "%s/wc3dist-%ld-%lu%s", tmpdir,
                 wc3_pid(), ++counter, suffix);
#if DC_IS_WINDOWS
        fd = _open(path, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                   _S_IREAD | _S_IWRITE);
#else
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
#endif
        if (fd >= 0) {
            DC_CLOSE(fd);
            free(tmpdir);
            *path_out = xstrdup(path);
            return 0;
        }
        if (errno != EEXIST) break;
    }
    free(tmpdir);
    return -1;
}

static void cleanup_exit(void)
{
    release_slot();
    release_local_slot();
}

int main(int argc, char **argv)
{
    const char *transport;
    const char *compiler;
    char *args_buf[1024];
    char **args;
    size_t nargs, i;
    atexit(cleanup_exit);
    if (argc == 2 && strcmp(argv[1], "--print-host") == 0) {
        char *host = resolve_host();
        printf("%s\n", host);
        free(host);
        return 0;
    }
    if (argc < 2) return 2;
    compiler = argv[1];
    nargs = (size_t)(argc - 2);
    args = args_buf;
    if (nargs > sizeof args_buf / sizeof args_buf[0]) {
        args = malloc(nargs * sizeof *args);
        if (!args) return 2;
    }
    for (i = 0; i < nargs; i++) args[i] = argv[2 + (int)i];
    transport = wc3_env("WC3_DIST_TRANSPORT", DC_IS_WINDOWS ? "ssh" : "distcc");
    if (strcmp(transport, "distcc") != 0 && strcmp(transport, "ssh") != 0) {
        log_msg("unknown transport '%s'", transport);
        i = (size_t)run_local(compiler, args, nargs);
        goto done;
    }
    if (strcmp(transport, "distcc") == 0) {
        if (!eligible(compiler, args, nargs)) {
            i = (size_t)run_local(compiler, args, nargs);
        } else {
            i = (size_t)run_distcc(compiler, args, nargs, 0);
        }
        goto done;
    }
    if (!eligible(compiler, args, nargs)) {
        i = (size_t)run_local(compiler, args, nargs);
        goto done;
    }
    {
        const char *source = find_input(args, nargs);
        const char *output = find_output(args, nargs);
        const char *language = detect_language(compiler, source, args, nargs);
        char *slot = acquire_slot();
        char *temp_input = NULL;
        const char *suffix;
        int result;
        if (!slot) {
            log_msg("no remote slot");
            i = (size_t)run_local(compiler, args, nargs);
            goto done;
        }
        g_slot = slot;
        suffix = strcmp(language, "c++-cpp-output") == 0 ? ".ii" : ".i";
        if (make_temp_input(suffix, &temp_input) != 0) {
            fprintf(stderr, "wc3_dist_cc: could not create temporary file\n");
            release_slot();
            i = 1;
            goto done;
        }
        {
            Wc3ProcResult processed = preprocess(compiler, args, nargs, temp_input);
            if (processed.rc != 0) {
                if (processed.err && processed.err_len)
                    fwrite(processed.err, 1, processed.err_len, stderr);
                fflush(stderr);
                i = (size_t)processed.rc;
                wc3_proc_result_free(&processed);
                wc3_unlink(temp_input);
                free(temp_input);
                release_slot();
                goto done;
            }
            wc3_proc_result_free(&processed);
        }
        result = remote_compile(compiler, args, nargs, source, temp_input,
                                output, language);
        if (result < 0) {
            log_msg("falling back to local compile");
            i = (size_t)run_local(compiler, args, nargs);
        } else {
            i = (size_t)result;
        }
        wc3_unlink(temp_input);
        free(temp_input);
        release_slot();
    }
done:
    if (args != args_buf) free(args);
    return (int)i;
}

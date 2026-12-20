/* tool_path.c - path helpers shared by host-side build tools. */
#include "tool_path.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#define TP_MKDIR(p) _mkdir(p)
#define TP_STAT _stat
#define TP_GETCWD _getcwd
#define TP_UNLINK _unlink
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define TP_MKDIR(p) mkdir((p), 0775)
#define TP_STAT stat
#define TP_GETCWD getcwd
#define TP_UNLINK unlink
#endif

static void normalize_slashes(char *p)
{
    char *q;
    for (q = p; *q; q++)
        if (*q == '\\') *q = '/';
}

/* Collapse '.', '..' and duplicate slashes in an absolute path, in place. */
static void collapse_path(char *p)
{
    char tmp[4096];
    size_t o = 0;
    const char *s = p;
    int absolute = (*s == '/');
    if (absolute) s++;
    while (*s) {
        const char *seg;
        size_t n;
        while (*s == '/') s++;
        if (!*s) break;
        seg = s;
        while (*s && *s != '/') s++;
        n = (size_t)(s - seg);
        if (n == 1 && seg[0] == '.') continue;
        if (n == 2 && seg[0] == '.' && seg[1] == '.') {
            /* pop previous segment from tmp */
            while (o > 0 && tmp[o - 1] != '/') o--;
            if (o > 0 && tmp[o - 1] == '/') o--;
            continue;
        }
        if (absolute && o == 0) tmp[o++] = '/';
        else if (o > 0 && tmp[o - 1] != '/') tmp[o++] = '/';
        if (o + n >= sizeof tmp) break;
        memcpy(tmp + o, seg, n);
        o += n;
    }
    if (o == 0) tmp[o++] = absolute ? '/' : '.';
    if (o >= sizeof tmp) o = sizeof tmp - 1;
    tmp[o] = 0;
    snprintf(p, 4096, "%s", tmp);
}

int wc3_path_resolve(const char *input, char *out, size_t cap)
{
    char buf[4096];
    char rp[4096];
    if (!input || !*input) return -1;
    if (input[0] == '/'
#if defined(_WIN32)
        || (strlen(input) > 2 && input[1] == ':')
#endif
    ) {
        snprintf(buf, sizeof buf, "%s", input);
    } else {
        char cwd[2048];
        if (!TP_GETCWD(cwd, sizeof cwd)) return -1;
        if (snprintf(buf, sizeof buf, "%s/%s", cwd, input) >= (int)sizeof buf)
            return -1;
    }
    normalize_slashes(buf);
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (_fullpath(rp, buf, sizeof rp)) {
        normalize_slashes(rp);
        collapse_path(rp);
        if (strlen(rp) >= cap) return -1;
        strcpy(out, rp);
        return 0;
    }
#else
    if (realpath(buf, rp)) {
        normalize_slashes(rp);
        if (strlen(rp) >= cap) return -1;
        strcpy(out, rp);
        return 0;
    }
#endif
    collapse_path(buf);
    if (strlen(buf) >= cap) return -1;
    strcpy(out, buf);
    return 0;
}

int wc3_exe_path(const char *argv0, char *out, size_t cap)
{
    char buf[4096];
    char rp[4096];
    if (!argv0 || !*argv0) return -1;
    if (!strchr(argv0, '/')
#if defined(_WIN32)
        && !strchr(argv0, '\\')
#endif
    ) {
        /* Search PATH for the invoked name. */
        const char *path = getenv("PATH");
        if (path) {
            const char *p = path;
            while (*p) {
                const char *e = strchr(p, ':');
                size_t n = e ? (size_t)(e - p) : strlen(p);
                if (n > 0 && n < sizeof buf - 2) {
                    char cand[4096];
                    memcpy(cand, p, n);
                    cand[n] = 0;
                    if (snprintf(buf, sizeof buf, "%s/%s", cand, argv0) <
                        (int)sizeof buf && wc3_is_file(buf)) {
                        if (wc3_path_resolve(buf, out, cap) == 0) return 0;
                    }
                }
                if (!e) break;
                p = e + 1;
            }
        }
    }
    snprintf(buf, sizeof buf, "%s", argv0);
    normalize_slashes(buf);
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (!_fullpath(rp, buf, sizeof rp)) return -1;
    normalize_slashes(rp);
#else
    if (!realpath(buf, rp)) {
        if (wc3_path_resolve(buf, rp, sizeof rp) != 0) return -1;
    }
#endif
    if (strlen(rp) >= cap) return -1;
    strcpy(out, rp);
    return 0;
}

int wc3_repo_root(const char *argv0, char *out, size_t cap)
{
    char exe[4096];
    char *p;
    int i;
    if (wc3_exe_path(argv0, exe, sizeof exe) != 0) return -1;
    for (i = 0; i < 3; i++) {
        p = strrchr(exe, '/');
        if (!p) return -1;
        *p = 0;
    }
    if (strlen(exe) >= cap) return -1;
    strcpy(out, exe[0] ? exe : "/");
    return 0;
}

int wc3_path_join(const char *a, const char *b, char *out, size_t cap)
{
    size_t la = strlen(a);
    int need_slash = la > 0 && a[la - 1] != '/';
    int n = snprintf(out, cap, "%s%s%s", a, need_slash ? "/" : "", b);
    return (n < 0 || n >= (int)cap) ? -1 : 0;
}

const char *wc3_path_basename(const char *path)
{
    const char *p = strrchr(path, '/');
#if defined(_WIN32)
    const char *q = strrchr(path, '\\');
    if (q && (!p || q > p)) p = q;
#endif
    return p ? p + 1 : path;
}

int wc3_is_file(const char *path)
{
    struct stat st;
    return TP_STAT(path, &st) == 0 && S_ISREG(st.st_mode);
}

int wc3_is_dir(const char *path)
{
    struct stat st;
    return TP_STAT(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int wc3_mkdir_p(const char *path)
{
    char tmp[4096];
    size_t i, n = strlen(path);
    struct stat st;
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    normalize_slashes(tmp);
    for (i = 1; i <= n; i++) {
        if (i == n || tmp[i] == '/') {
            char saved = tmp[i];
            tmp[i] = 0;
            if (tmp[0]) {
                if (TP_STAT(tmp, &st) != 0) {
                    if (TP_MKDIR(tmp) != 0 && errno != EEXIST) return -1;
                } else if (!S_ISDIR(st.st_mode)) {
                    return -1;
                }
            }
            tmp[i] = saved;
        }
    }
    return 0;
}

int wc3_unlink(const char *path)
{
    if (TP_UNLINK(path) == 0 || errno == ENOENT) return 0;
    return -1;
}

/* Internal recursive remove using stdio/opendir or FindFirstFile. */
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <windows.h>
static int remove_tree_impl(const char *path)
{
    DWORD attr = GetFileAttributesA(path);
    char pat[4096];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
        return DeleteFileA(path) ? 0 : -1;
    }
    if (snprintf(pat, sizeof pat, "%s/*", path) >= (int)sizeof pat) return -1;
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[4096];
            if (strcmp(fd.cFileName, ".") == 0 ||
                strcmp(fd.cFileName, "..") == 0)
                continue;
            if (snprintf(child, sizeof child, "%s/%s", path, fd.cFileName) >=
                (int)sizeof child) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree_impl(child);
            else {
                SetFileAttributesA(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileA(child);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryA(path) ? 0 : -1;
}
#else
#include <dirent.h>
static int remove_tree_impl(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return TP_UNLINK(path) == 0 ? 0 : -1;
    {
        DIR *d = opendir(path);
        struct dirent *de;
        if (d) {
            while ((de = readdir(d)) != NULL) {
                char child[4096];
                if (strcmp(de->d_name, ".") == 0 ||
                    strcmp(de->d_name, "..") == 0)
                    continue;
                if (snprintf(child, sizeof child, "%s/%s", path, de->d_name) >=
                    (int)sizeof child)
                    continue;
                remove_tree_impl(child);
            }
            closedir(d);
        }
    }
    if (rmdir(path) == 0) return 0;
    if (chmod(path, 0700) == 0 && rmdir(path) == 0) return 0;
    return -1;
}
#endif

int wc3_remove_tree(const char *path)
{
    return remove_tree_impl(path);
}

char *wc3_read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long size;
    size_t got;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        return NULL;
    }
    buf[got] = 0;
    if (len) *len = got;
    return buf;
}

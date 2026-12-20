/* subproc.c - portable child-process execution for host build tools. */
#include "subproc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void wc3_set_env(const char *name, const char *value)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (value) SetEnvironmentVariableA(name, value);
    else SetEnvironmentVariableA(name, NULL);
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>

static void append_quoted(char **buf, size_t *len, size_t *cap, const char *arg)
{
    size_t need = strlen(arg) * 2 + 8;
    const char *p;
    int quote = (*arg == 0 || strpbrk(arg, " \t\n\v\"") != NULL);
    if (*len + need + 1 > *cap) {
        *cap = (*len + need + 1) * 2;
        *buf = realloc(*buf, *cap);
    }
    if (*len) (*buf)[(*len)++] = ' ';
    if (!quote) {
        size_t n = strlen(arg);
        memcpy(*buf + *len, arg, n);
        *len += n;
        (*buf)[*len] = 0;
        return;
    }
    (*buf)[(*len)++] = '"';
    for (p = arg;; p++) {
        size_t backslashes = 0;
        while (*p == '\\') {
            backslashes++;
            p++;
        }
        if (*p == 0) {
            while (backslashes--) {
                (*buf)[(*len)++] = '\\';
                (*buf)[(*len)++] = '\\';
            }
            break;
        } else if (*p == '"') {
            while (backslashes--) {
                (*buf)[(*len)++] = '\\';
                (*buf)[(*len)++] = '\\';
            }
            (*buf)[(*len)++] = '\\';
            (*buf)[(*len)++] = '"';
        } else {
            while (backslashes--) (*buf)[(*len)++] = '\\';
            (*buf)[(*len)++] = *p;
        }
    }
    (*buf)[(*len)++] = '"';
    (*buf)[*len] = 0;
}

static char *build_cmdline(char *const argv[])
{
    size_t cap = 256, len = 0;
    char *buf = malloc(cap);
    int i;
    if (!buf) return NULL;
    buf[0] = 0;
    for (i = 0; argv[i]; i++) append_quoted(&buf, &len, &cap, argv[i]);
    return buf;
}

static char *read_handle_all(HANDLE h, size_t *outlen)
{
    LARGE_INTEGER zero;
    DWORD size, got, total = 0;
    char *buf;
    zero.QuadPart = 0;
    SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
    size = GetFileSize(h, NULL);
    if (size == INVALID_FILE_SIZE) size = 0;
    buf = malloc((size_t)size + 1);
    if (!buf) return NULL;
    while (total < size &&
           ReadFile(h, buf + total, size - total, &got, NULL) && got > 0)
        total += got;
    buf[total] = 0;
    if (outlen) *outlen = total;
    return buf;
}

static int run_win(char *const argv[], char **out_stdout, char **out_stderr)
{
    char *cmdline = build_cmdline(argv);
    PROCESS_INFORMATION pi;
    STARTUPINFOA si;
    BOOL ok;
    DWORD rc = 1;
    if (!cmdline) return -1;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    if (out_stdout || out_stderr) {
        SECURITY_ATTRIBUTES sa;
        char tmpbase[1024], outpath[1200], errpath[1200];
        HANDLE hout = INVALID_HANDLE_VALUE, herr = INVALID_HANDLE_VALUE;
        DWORD n = GetTempPathA(sizeof tmpbase, tmpbase);
        if (n == 0 || n >= sizeof tmpbase) {
            free(cmdline);
            return -1;
        }
        if (GetTempFileNameA(tmpbase, "wc3o", 0, outpath) == 0 ||
            GetTempFileNameA(tmpbase, "wc3e", 0, errpath) == 0) {
            free(cmdline);
            return -1;
        }
        memset(&sa, 0, sizeof sa);
        sa.nLength = sizeof sa;
        sa.bInheritHandle = TRUE;
        hout = CreateFileA(outpath, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
        herr = CreateFileA(errpath, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
        if (hout == INVALID_HANDLE_VALUE || herr == INVALID_HANDLE_VALUE) {
            if (hout != INVALID_HANDLE_VALUE) CloseHandle(hout);
            if (herr != INVALID_HANDLE_VALUE) CloseHandle(herr);
            DeleteFileA(outpath);
            DeleteFileA(errpath);
            free(cmdline);
            return -1;
        }
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = hout;
        si.hStdError = herr;
        ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL,
                            &si, &pi);
        if (ok) {
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            if (out_stdout) *out_stdout = read_handle_all(hout, NULL);
            if (out_stderr) *out_stderr = read_handle_all(herr, NULL);
        } else {
            rc = (DWORD)-1;
        }
        CloseHandle(hout);
        CloseHandle(herr);
        DeleteFileA(outpath);
        DeleteFileA(errpath);
        free(cmdline);
        return (int)rc;
    }
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si,
                        &pi);
    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        rc = (DWORD)-1;
    }
    free(cmdline);
    return (int)rc;
}

int wc3_run_inherit(char *const argv[])
{
    return run_win(argv, NULL, NULL);
}

int wc3_run_capture(char *const argv[], char **out_stdout, char **out_stderr)
{
    if (out_stdout) *out_stdout = NULL;
    if (out_stderr) *out_stderr = NULL;
    return run_win(argv, out_stdout, out_stderr);
}

#else

#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int wc3_run_inherit(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) return -1;
        }
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
        return 1;
    }
}

static void append_buf(char **buf, size_t *len, size_t *cap, const char *data,
                       size_t n)
{
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) *cap = (*cap ? *cap * 2 : 256) * 2;
        *buf = realloc(*buf, *cap);
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = 0;
}

int wc3_run_capture(char *const argv[], char **out_stdout, char **out_stderr)
{
    int outpipe[2], errpipe[2];
    pid_t pid;
    char *ob = NULL, *eb = NULL;
    size_t ol = 0, oc = 0, el = 0, ec = 0;
    struct pollfd fds[2];
    int open_fds = 0;
    int status = 0;
    if (out_stdout) *out_stdout = NULL;
    if (out_stderr) *out_stderr = NULL;
    if (pipe(outpipe) != 0) return -1;
    if (pipe(errpipe) != 0) {
        close(outpipe[0]);
        close(outpipe[1]);
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(outpipe[1], STDOUT_FILENO);
        dup2(errpipe[1], STDERR_FILENO);
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(outpipe[1]);
    close(errpipe[1]);
    fds[0].fd = outpipe[0];
    fds[0].events = POLLIN;
    fds[1].fd = errpipe[0];
    fds[1].events = POLLIN;
    open_fds = 2;
    while (open_fds > 0) {
        int n = poll(fds, 2, -1);
        int i;
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (i = 0; i < 2; i++) {
            if (fds[i].fd < 0) continue;
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                char tmp[4096];
                ssize_t got = read(fds[i].fd, tmp, sizeof tmp);
                if (got > 0) {
                    if (i == 0) append_buf(&ob, &ol, &oc, tmp, (size_t)got);
                    else append_buf(&eb, &el, &ec, tmp, (size_t)got);
                } else if (got == 0 || (got < 0 && errno != EINTR &&
                                        errno != EAGAIN)) {
                    close(fds[i].fd);
                    fds[i].fd = -1;
                    open_fds--;
                }
            }
        }
    }
    if (fds[0].fd >= 0) close(fds[0].fd);
    if (fds[1].fd >= 0) close(fds[1].fd);
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (!ob) {
        ob = malloc(1);
        if (ob) ob[0] = 0;
    }
    if (!eb) {
        eb = malloc(1);
        if (eb) eb[0] = 0;
    }
    if (out_stdout) *out_stdout = ob;
    else free(ob);
    if (out_stderr) *out_stderr = eb;
    else free(eb);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

#endif

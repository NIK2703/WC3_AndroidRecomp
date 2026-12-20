/* Portable child-process execution for the distribution helpers. */
#include "proc.h"
#include "dist_common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void wc3_proc_result_free(Wc3ProcResult *res)
{
    if (!res) return;
    free(res->out);
    free(res->err);
    memset(res, 0, sizeof *res);
}

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

void wc3_proc_set_env(const char *name, const char *value)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    SetEnvironmentVariableA(name, value);
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)

static void append_quoted(char **buf, size_t *len, size_t *cap,
                          const char *arg)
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

static char *read_handle(HANDLE h, size_t *outlen)
{
    LARGE_INTEGER zero;
    LARGE_INTEGER size;
    char *buf;
    DWORD got = 0;
    size_t total = 0;
    zero.QuadPart = 0;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) size.QuadPart = 0;
    SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
    buf = malloc((size_t)size.QuadPart + 1);
    if (!buf) return NULL;
    while (total < (size_t)size.QuadPart &&
           ReadFile(h, buf + total, (DWORD)((size_t)size.QuadPart - total),
                    &got, NULL) && got > 0)
        total += got;
    buf[total] = 0;
    if (outlen) *outlen = total;
    return buf;
}

static HANDLE make_temp_file(char *path, size_t pathcap)
{
    static unsigned long counter;
    char dir[1024];
    DWORD n = GetTempPathA(sizeof dir, dir);
    SECURITY_ATTRIBUTES sa;
    int tries;
    if (n == 0 || n >= sizeof dir) return INVALID_HANDLE_VALUE;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    for (tries = 0; tries < 100; tries++) {
        HANDLE h;
        snprintf(path, pathcap, "%swc3p_%lu_%lu.tmp", dir,
                 (unsigned long)GetCurrentProcessId(), ++counter);
        h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    path[0] = 0;
    return INVALID_HANDLE_VALUE;
}

int wc3_proc_run(char *const argv[], const Wc3ProcOptions *opt,
                 Wc3ProcResult *res)
{
    Wc3ProcOptions defaults;
    PROCESS_INFORMATION pi;
    STARTUPINFOA si;
    char *cmdline;
    BOOL ok;
    DWORD rc = 1;
    HANDLE hin = NULL, hout = NULL, herr = NULL;
    char pin[1200] = "", pout[1200] = "", perr[1200] = "";
    int made_in = 0, made_out = 0, made_err = 0;
    size_t written = 0;
    DWORD wrote = 0;

    memset(res, 0, sizeof *res);
    if (!opt) {
        memset(&defaults, 0, sizeof defaults);
        defaults.stdin_inherit = 1;
        defaults.stdout_inherit = 1;
        defaults.stderr_inherit = 1;
        opt = &defaults;
    }
    if (!opt->stdin_inherit) {
        hin = make_temp_file(pin, sizeof pin);
        if (hin == INVALID_HANDLE_VALUE) {
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
        made_in = 1;
        while (written < opt->stdin_len) {
            size_t chunk = opt->stdin_len - written;
            if (chunk > 0x40000000u) chunk = 0x40000000u;
            if (!WriteFile(hin, opt->stdin_data + written, (DWORD)chunk,
                           &wrote, NULL) || wrote == 0)
                break;
            written += wrote;
        }
        SetFilePointer(hin, 0, NULL, FILE_BEGIN);
    } else {
        hin = GetStdHandle(STD_INPUT_HANDLE);
    }
    if (!opt->stdout_inherit) {
        hout = make_temp_file(pout, sizeof pout);
        if (hout == INVALID_HANDLE_VALUE) {
            if (made_in) { CloseHandle(hin); DeleteFileA(pin); }
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
        made_out = 1;
    } else {
        hout = GetStdHandle(STD_OUTPUT_HANDLE);
    }
    if (!opt->stderr_inherit) {
        herr = make_temp_file(perr, sizeof perr);
        if (herr == INVALID_HANDLE_VALUE) {
            if (made_in) { CloseHandle(hin); DeleteFileA(pin); }
            if (made_out) { CloseHandle(hout); DeleteFileA(pout); }
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
        made_err = 1;
    } else {
        herr = GetStdHandle(STD_ERROR_HANDLE);
    }

    cmdline = build_cmdline(argv);
    if (!cmdline) {
        if (made_in) { CloseHandle(hin); DeleteFileA(pin); }
        if (made_out) { CloseHandle(hout); DeleteFileA(pout); }
        if (made_err) { CloseHandle(herr); DeleteFileA(perr); }
        res->rc = -1;
        res->spawn_failed = 1;
        return -1;
    }
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hin;
    si.hStdOutput = hout;
    si.hStdError = herr;
    if (hin != INVALID_HANDLE_VALUE && hin != NULL)
        SetHandleInformation(hin, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (hout != INVALID_HANDLE_VALUE && hout != NULL)
        SetHandleInformation(hout, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    if (herr != INVALID_HANDLE_VALUE && herr != NULL)
        SetHandleInformation(herr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    ok = CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL,
                        opt->cwd, &si, &pi);
    if (!ok) {
        res->rc = -1;
        res->spawn_failed = 1;
    } else {
        DWORD wait = WaitForSingleObject(pi.hProcess,
                                         opt->timeout_ms > 0 ?
                                         (DWORD)opt->timeout_ms : INFINITE);
        if (wait == WAIT_TIMEOUT) {
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, INFINITE);
            res->timed_out = 1;
            rc = 124;
        } else {
            GetExitCodeProcess(pi.hProcess, &rc);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res->rc = (int)rc;
    }
    free(cmdline);
    if (!opt->stdout_inherit && made_out) {
        res->out = read_handle(hout, &res->out_len);
        CloseHandle(hout);
        DeleteFileA(pout);
    } else if (made_out) {
        CloseHandle(hout);
        DeleteFileA(pout);
    }
    if (!opt->stderr_inherit && made_err) {
        res->err = read_handle(herr, &res->err_len);
        CloseHandle(herr);
        DeleteFileA(perr);
    } else if (made_err) {
        CloseHandle(herr);
        DeleteFileA(perr);
    }
    if (made_in) {
        CloseHandle(hin);
        DeleteFileA(pin);
    }
    if (!res->out && !opt->stdout_inherit) {
        res->out = calloc(1, 1);
        res->out_len = 0;
    }
    if (!res->err && !opt->stderr_inherit) {
        res->err = calloc(1, 1);
        res->err_len = 0;
    }
    return res->rc;
}

#else

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void append_buf(char **buf, size_t *len, size_t *cap,
                       const char *data, size_t n)
{
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap : 256;
        while (nc < *len + n + 1) nc *= 2;
        *buf = realloc(*buf, nc);
        *cap = nc;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = 0;
}

int wc3_proc_run(char *const argv[], const Wc3ProcOptions *opt,
                 Wc3ProcResult *res)
{
    Wc3ProcOptions defaults;
    int inpipe[2] = {-1, -1}, outpipe[2] = {-1, -1}, errpipe[2] = {-1, -1};
    pid_t pid;
    struct sigaction old_pipe, ign;
    struct sigaction old_quit;
    char *ob = NULL, *eb = NULL;
    size_t ol = 0, oc = 0, el = 0, ec = 0;
    size_t in_off = 0;
    int in_fd = -1, out_fd = -1, err_fd = -1;
    int child_done = 0, status = 0, timed_out = 0;
    double deadline = 0;
    int rc = 0;

    memset(res, 0, sizeof *res);
    if (!opt) {
        memset(&defaults, 0, sizeof defaults);
        defaults.stdin_inherit = 1;
        defaults.stdout_inherit = 1;
        defaults.stderr_inherit = 1;
        opt = &defaults;
    }
    if (!opt->stdin_inherit) {
        if (pipe(inpipe) != 0) {
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
    }
    if (!opt->stdout_inherit) {
        if (pipe(outpipe) != 0) {
            if (inpipe[0] >= 0) { close(inpipe[0]); close(inpipe[1]); }
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
    }
    if (!opt->stderr_inherit) {
        if (pipe(errpipe) != 0) {
            if (inpipe[0] >= 0) { close(inpipe[0]); close(inpipe[1]); }
            if (outpipe[0] >= 0) { close(outpipe[0]); close(outpipe[1]); }
            res->rc = -1;
            res->spawn_failed = 1;
            return -1;
        }
    }
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, &old_pipe);
    memset(&old_quit, 0, sizeof old_quit);
    if (opt->timeout_ms > 0) {
        struct sigaction iq;
        memset(&iq, 0, sizeof iq);
        iq.sa_handler = SIG_IGN;
        sigaction(SIGQUIT, &iq, &old_quit);
    }

    pid = fork();
    if (pid < 0) {
        sigaction(SIGPIPE, &old_pipe, NULL);
        if (opt->timeout_ms > 0) sigaction(SIGQUIT, &old_quit, NULL);
        if (inpipe[0] >= 0) { close(inpipe[0]); close(inpipe[1]); }
        if (outpipe[0] >= 0) { close(outpipe[0]); close(outpipe[1]); }
        if (errpipe[0] >= 0) { close(errpipe[0]); close(errpipe[1]); }
        res->rc = -1;
        res->spawn_failed = 1;
        return -1;
    }
    if (pid == 0) {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof dfl);
        dfl.sa_handler = SIG_DFL;
        sigaction(SIGPIPE, &dfl, NULL);
        sigaction(SIGQUIT, &dfl, NULL);
        if (opt->cwd && chdir(opt->cwd) != 0) _exit(127);
        if (inpipe[0] >= 0 && dup2(inpipe[0], STDIN_FILENO) < 0) _exit(127);
        if (outpipe[1] >= 0 && dup2(outpipe[1], STDOUT_FILENO) < 0) _exit(127);
        if (errpipe[1] >= 0 && dup2(errpipe[1], STDERR_FILENO) < 0) _exit(127);
        if (inpipe[0] >= 0 && inpipe[0] != STDIN_FILENO) close(inpipe[0]);
        if (inpipe[1] >= 0) close(inpipe[1]);
        if (outpipe[0] >= 0) close(outpipe[0]);
        if (outpipe[1] >= 0 && outpipe[1] != STDOUT_FILENO) close(outpipe[1]);
        if (errpipe[0] >= 0) close(errpipe[0]);
        if (errpipe[1] >= 0 && errpipe[1] != STDERR_FILENO) close(errpipe[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    if (inpipe[0] >= 0) close(inpipe[0]);
    if (outpipe[1] >= 0) close(outpipe[1]);
    if (errpipe[1] >= 0) close(errpipe[1]);
    if (inpipe[1] >= 0) {
        in_fd = inpipe[1];
        set_nonblock(in_fd);
        if (opt->stdin_len == 0) {
            close(in_fd);
            in_fd = -1;
        }
    }
    if (outpipe[0] >= 0) {
        out_fd = outpipe[0];
        set_nonblock(out_fd);
    }
    if (errpipe[0] >= 0) {
        err_fd = errpipe[0];
        set_nonblock(err_fd);
    }
    if (opt->timeout_ms > 0)
        deadline = wc3_monotonic() + (double)opt->timeout_ms / 1000.0;

    while (in_fd >= 0 || out_fd >= 0 || err_fd >= 0 || !child_done) {
        struct pollfd fds[3];
        int nf = 0, idx_in = -1, idx_out = -1, idx_err = -1;
        int timeout = 100;
        struct timespec now_ms;
        if (opt->timeout_ms > 0) {
            double left = deadline - wc3_monotonic();
            if (left <= 0) {
                timed_out = 1;
                break;
            }
            if (left < (double)timeout / 1000.0)
                timeout = (int)(left * 1000.0) + 1;
        }
        if (in_fd >= 0) {
            idx_in = nf;
            fds[nf].fd = in_fd;
            fds[nf].events = POLLOUT;
            fds[nf].revents = 0;
            nf++;
        }
        if (out_fd >= 0) {
            idx_out = nf;
            fds[nf].fd = out_fd;
            fds[nf].events = POLLIN;
            fds[nf].revents = 0;
            nf++;
        }
        if (err_fd >= 0) {
            idx_err = nf;
            fds[nf].fd = err_fd;
            fds[nf].events = POLLIN;
            fds[nf].revents = 0;
            nf++;
        }
        (void)now_ms;
        {
            int pr = poll(fds, nf, nf > 0 ? timeout : 10);
            if (pr < 0 && errno == EINTR) continue;
        }
        if (idx_in >= 0 &&
            (fds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = write(in_fd, opt->stdin_data + in_off,
                              opt->stdin_len - in_off);
            if (w > 0) {
                in_off += (size_t)w;
                if (in_off >= opt->stdin_len) {
                    close(in_fd);
                    in_fd = -1;
                }
            } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                       errno != EINTR) {
                close(in_fd);
                in_fd = -1;
            } else if (w == 0) {
                close(in_fd);
                in_fd = -1;
            }
        }
        if (idx_out >= 0 && (fds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[8192];
            ssize_t r;
            while ((r = read(out_fd, tmp, sizeof tmp)) > 0)
                append_buf(&ob, &ol, &oc, tmp, (size_t)r);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                           errno != EINTR)) {
                close(out_fd);
                out_fd = -1;
            }
        }
        if (idx_err >= 0 && (fds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[8192];
            ssize_t r;
            while ((r = read(err_fd, tmp, sizeof tmp)) > 0)
                append_buf(&eb, &el, &ec, tmp, (size_t)r);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                           errno != EINTR)) {
                close(err_fd);
                err_fd = -1;
            }
        }
        if (!child_done) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) child_done = 1;
        }
        if (nf == 0 && !child_done) wc3_sleep_ms(5);
    }
    if (timed_out) {
        kill(pid, SIGKILL);
    }
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    if (err_fd >= 0) close(err_fd);
    if (!child_done) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    sigaction(SIGPIPE, &old_pipe, NULL);
    if (opt->timeout_ms > 0) sigaction(SIGQUIT, &old_quit, NULL);
    if (timed_out) {
        rc = 124;
    } else if (WIFEXITED(status)) {
        rc = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        rc = -WTERMSIG(status);
    } else {
        rc = 1;
    }
    if (!opt->stdout_inherit) {
        if (!ob) { ob = calloc(1, 1); }
        res->out = ob;
        res->out_len = ol;
    } else {
        free(ob);
    }
    if (!opt->stderr_inherit) {
        if (!eb) { eb = calloc(1, 1); }
        res->err = eb;
        res->err_len = el;
    } else {
        free(eb);
    }
    res->rc = rc;
    res->timed_out = timed_out;
    return rc;
}

#endif

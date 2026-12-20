/* Shared small helpers for the host-side distribution tools. */
#include "dist_common.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <sys/stat.h>
#define DC_UNLINK _unlink
static int dc_strcasecmp(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}
#else
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define DC_UNLINK unlink
#endif

const char *wc3_env(const char *name, const char *def)
{
    const char *v = getenv(name);
    if (!v || !*v) return def;
    return v;
}

char *wc3_path_join_dup(const char *a, const char *b)
{
    size_t la = a ? strlen(a) : 0;
    int slash = la > 0 && a[la - 1] != '/' && a[la - 1] != '\\';
    size_t lb = b ? strlen(b) : 0;
    char *out = malloc(la + lb + 2);
    if (!out) return NULL;
    if (la) memcpy(out, a, la);
    if (slash) out[la++] = '/';
    if (lb) memcpy(out + la, b, lb);
    out[la + lb] = 0;
    return out;
}

void wc3_slashes(char *p)
{
    for (; *p; p++)
        if (*p == '\\') *p = '/';
}

int wc3_path_is_abs(const char *s)
{
    if (!s || !*s) return 0;
    if (s[0] == '/') return 1;
#if defined(_WIN32)
    if (s[0] == '\\') return 1;
    if (((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) &&
        s[1] == ':')
        return 1;
#endif
    return 0;
}

char *wc3_shlex_quote_dup(const char *s)
{
    size_t n = strlen(s), i, extra = 0;
    int safe = n > 0;
    char *out, *p;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '@' || c == '%' ||
              c == '+' || c == '=' || c == ':' || c == ',' || c == '.' ||
              c == '/' || c == '-')) {
            safe = 0;
            break;
        }
    }
    if (safe) {
        out = malloc(n + 1);
        if (out) memcpy(out, s, n + 1);
        return out;
    }
    for (i = 0; i < n; i++)
        if (s[i] == '\'') extra += 3;
    out = malloc(n + extra + 3);
    if (!out) return NULL;
    p = out;
    *p++ = '\'';
    for (i = 0; i < n; i++) {
        if (s[i] == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = s[i];
        }
    }
    *p++ = '\'';
    *p = 0;
    return out;
}

/* POSIX-mode shlex.split, returning just the first word.
 * Mirrors the state machine in Python's shlex.read_token closely enough for
 * shell-quoted state files (quotes, escapes, concatenated quoted segments). */
int wc3_shlex_first(const char *s, char *out, size_t cap)
{
    const char *p = s ? s : "";
    size_t o = 0;
    int quoted = 0;
    int state = 0; /* 0=whitespace, 1=word, 2=escape(outer), 3=double, 4=single, 5=escape(double) */
    if (!p) return 0;
    while (1) {
        unsigned char c = (unsigned char)*p;
        if (state == 0) {
            if (!c) return 0;
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                c == '\v' || c == '\f') {
                p++;
                continue;
            }
            if (c == '\\') {
                p++;
                if (!*p) return -1;
                if (o + 1 < cap) out[o++] = *p;
                p++;
                state = 1;
                continue;
            }
            if (c == '"') { state = 3; quoted = 1; p++; continue; }
            if (c == '\'') { state = 4; quoted = 1; p++; continue; }
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            state = 1;
            continue;
        }
        if (state == 1) {
            if (!c) break;
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                c == '\v' || c == '\f')
                break;
            if (c == '\\') { state = 2; p++; continue; }
            if (c == '"') { state = 3; quoted = 1; p++; continue; }
            if (c == '\'') { state = 4; quoted = 1; p++; continue; }
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            continue;
        }
        if (state == 2) {
            if (!c) return -1;
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            state = 1;
            continue;
        }
        if (state == 3) { /* double quote */
            if (!c) return -1;
            if (c == '"') { state = 1; p++; continue; }
            if (c == '\\') { state = 5; p++; continue; }
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            continue;
        }
        if (state == 4) { /* single quote */
            if (!c) return -1;
            if (c == '\'') { state = 1; p++; continue; }
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            continue;
        }
        if (state == 5) { /* escape inside double quote */
            if (!c) return -1;
            if (c != '\\' && c != '"') {
                if (o + 1 < cap) out[o++] = '\\';
            }
            if (o + 1 < cap) out[o++] = (char)c;
            p++;
            state = 3;
            continue;
        }
    }
    if (!quoted && o == 0) return 0;
    out[o] = 0;
    (void)quoted;
    return 1;
}

char *wc3_json_quote_dup(const char *s, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, need = 2;
    char *out, *p;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' ||
            c == '\r' || c == '\t') need += 2;
        else if (c < 0x20) need += 6;
        else need += 1;
    }
    out = malloc(need + 1);
    if (!out) return NULL;
    p = out;
    *p++ = '"';
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': *p++ = '\\'; *p++ = '"'; break;
        case '\\': *p++ = '\\'; *p++ = '\\'; break;
        case '\b': *p++ = '\\'; *p++ = 'b'; break;
        case '\f': *p++ = '\\'; *p++ = 'f'; break;
        case '\n': *p++ = '\\'; *p++ = 'n'; break;
        case '\r': *p++ = '\\'; *p++ = 'r'; break;
        case '\t': *p++ = '\\'; *p++ = 't'; break;
        default:
            if (c < 0x20) {
                *p++ = '\\'; *p++ = 'u'; *p++ = '0'; *p++ = '0';
                *p++ = hex[(c >> 4) & 15];
                *p++ = hex[c & 15];
            } else {
                *p++ = (char)c;
            }
        }
    }
    *p++ = '"';
    *p = 0;
    return out;
}

int wc3_which(const char *name, char *out, size_t cap)
{
    const char *path;
    char sep = ':';
    if (!name || !*name) return 0;
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    sep = ';';
#endif
    if (strchr(name, '/')
#if defined(_WIN32)
        || strchr(name, '\\')
#endif
    ) {
        if (snprintf(out, cap, "%s", name) < (int)cap &&
            access(name, 0) == 0)
            return 1;
        return 0;
    }
    path = getenv("PATH");
    if (!path) path = "";
    while (1) {
        const char *e = strchr(path, sep);
        size_t n = e ? (size_t)(e - path) : strlen(path);
        char cand[4096];
        if (n > 0 && n + strlen(name) + 8 < sizeof cand) {
            memcpy(cand, path, n);
            cand[n] = 0;
            snprintf(cand + n, sizeof cand - n, "/%s", name);
            if (access(cand, 0) == 0) {
                if (snprintf(out, cap, "%s", cand) < (int)cap) return 1;
            }
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
            {
                char *dot = strrchr(cand, '.');
                char *slash = strrchr(cand, '/');
                char *bslash = strrchr(cand, '\\');
                const char *last = slash;
                size_t base;
                if (bslash && (!last || bslash > last)) last = bslash;
                if (last && dot && dot < last) dot = NULL;
                base = dot ? (size_t)(dot - cand) : strlen(cand);
                if (base + 5 < sizeof cand &&
                    !(base >= 4 &&
                      dc_strcasecmp(cand + base - 4, ".exe") == 0)) {
                    memcpy(cand + base, ".exe", 5);
                    if (access(cand, 0) == 0 &&
                        snprintf(out, cap, "%s", cand) < (int)cap)
                        return 1;
                }
            }
#endif
        }
        if (!e) break;
        path = e + 1;
    }
    return 0;
}

double wc3_monotonic(void)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
#endif
}

void wc3_sleep_ms(int ms)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    if (ms <= 0) return;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
#endif
}

long wc3_pid(void)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    return (long)GetCurrentProcessId();
#else
    return (long)getpid();
#endif
}

int wc3_cpu_count(void)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 4;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 4;
#endif
}

int wc3_rename_replace(const char *src, const char *dst)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (MoveFileExA(src, dst, MOVEFILE_REPLACE_EXISTING)) return 0;
    return -1;
#else
    return rename(src, dst) == 0 ? 0 : -1;
#endif
}

int wc3_file_mtime_sec(const char *path, long long *mtime)
{
    struct stat st;
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (_stat(path, &st) != 0) return -1;
#else
    if (stat(path, &st) != 0) return -1;
#endif
    *mtime = (long long)st.st_mtime;
    return 0;
}

char *wc3_read_stdin_all(size_t *len)
{
    size_t cap = 4096, n = 0;
    char *buf = malloc(cap + 1);
    if (!buf) return NULL;
    while (1) {
        size_t got;
        if (n == cap) {
            cap *= 2;
            buf = realloc(buf, cap + 1);
            if (!buf) return NULL;
        }
        got = fread(buf + n, 1, cap - n, stdin);
        n += got;
        if (got == 0) {
            if (ferror(stdin)) {
                free(buf);
                return NULL;
            }
            break;
        }
    }
    buf[n] = 0;
    if (len) *len = n;
    return buf;
}

/* keep a reference so DC_UNLINK does not warn unused when not called */
void wc3_common_unused_unlink(const char *p);
void wc3_common_unused_unlink(const char *p) { (void)DC_UNLINK; (void)p; }

typedef struct {
    char *p;
    size_t n, cap;
} JOut;

static void jout_need(JOut *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        while (nc < b->n + extra + 1) nc *= 2;
        b->p = realloc(b->p, nc);
        if (!b->p) exit(2);
        b->cap = nc;
    }
}

static void jout_putc(JOut *b, char c)
{
    jout_need(b, 1);
    b->p[b->n++] = c;
    b->p[b->n] = 0;
}

static void jout_puts(JOut *b, const char *s)
{
    size_t n = strlen(s);
    jout_need(b, n);
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void jout_u(JOut *b, unsigned v, int digits)
{
    static const char hex[] = "0123456789abcdef";
    int i;
    jout_puts(b, "\\u");
    for (i = digits - 1; i >= 0; i--) jout_putc(b, hex[(v >> (4 * i)) & 15]);
}

static void jout_cp(JOut *b, unsigned cp)
{
    if (cp == '"') jout_puts(b, "\\\"");
    else if (cp == '\\') jout_puts(b, "\\\\");
    else if (cp == '\b') jout_puts(b, "\\b");
    else if (cp == '\f') jout_puts(b, "\\f");
    else if (cp == '\n') jout_puts(b, "\\n");
    else if (cp == '\r') jout_puts(b, "\\r");
    else if (cp == '\t') jout_puts(b, "\\t");
    else if (cp < 0x20 || cp == 0x7f) jout_u(b, cp, 4);
    else if (cp < 0x7f) jout_putc(b, (char)cp);
    else if (cp <= 0xffff) jout_u(b, cp, 4);
    else {
        unsigned v = cp - 0x10000;
        jout_u(b, 0xd800 + (v >> 10), 4);
        jout_u(b, 0xdc00 + (v & 0x3ff), 4);
    }
}

char *wc3_json_quote_ascii_dup(const char *data, size_t len)
{
    const unsigned char *s = (const unsigned char *)data;
    JOut b;
    size_t i = 0;
    memset(&b, 0, sizeof b);
    jout_putc(&b, '"');
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) {
            jout_cp(&b, c);
            i++;
            continue;
        }
        if (c >= 0xc2 && c <= 0xdf) {
            if (i + 1 < len && (s[i + 1] & 0xc0) == 0x80) {
                unsigned cp = ((unsigned)(c & 0x1f) << 6) | (s[i + 1] & 0x3f);
                jout_cp(&b, cp);
                i += 2;
            } else {
                jout_cp(&b, 0xfffd);
                i++;
            }
            continue;
        }
        if (c >= 0xe0 && c <= 0xef) {
            unsigned lo = 0x80, hi = 0xbf;
            if (c == 0xe0) lo = 0xa0;
            if (c == 0xed) hi = 0x9f;
            if (i + 1 < len && s[i + 1] >= lo && s[i + 1] <= hi) {
                if (i + 2 < len && (s[i + 2] & 0xc0) == 0x80) {
                    unsigned cp = ((unsigned)(c & 0x0f) << 12) |
                                  ((unsigned)(s[i + 1] & 0x3f) << 6) |
                                  (s[i + 2] & 0x3f);
                    jout_cp(&b, cp);
                    i += 3;
                } else {
                    jout_cp(&b, 0xfffd);
                    i += 2;
                }
            } else {
                jout_cp(&b, 0xfffd);
                i++;
            }
            continue;
        }
        if (c >= 0xf0 && c <= 0xf4) {
            unsigned lo = 0x80, hi = 0xbf;
            if (c == 0xf0) lo = 0x90;
            if (c == 0xf4) hi = 0x8f;
            if (i + 1 < len && s[i + 1] >= lo && s[i + 1] <= hi) {
                if (i + 2 < len && (s[i + 2] & 0xc0) == 0x80) {
                    if (i + 3 < len && (s[i + 3] & 0xc0) == 0x80) {
                        unsigned cp = ((unsigned)(c & 0x07) << 18) |
                                      ((unsigned)(s[i + 1] & 0x3f) << 12) |
                                      ((unsigned)(s[i + 2] & 0x3f) << 6) |
                                      (s[i + 3] & 0x3f);
                        jout_cp(&b, cp);
                        i += 4;
                    } else {
                        jout_cp(&b, 0xfffd);
                        i += 3;
                    }
                } else {
                    jout_cp(&b, 0xfffd);
                    i += 2;
                }
            } else {
                jout_cp(&b, 0xfffd);
                i++;
            }
            continue;
        }
        jout_cp(&b, 0xfffd);
        i++;
    }
    jout_putc(&b, '"');
    return b.p;
}

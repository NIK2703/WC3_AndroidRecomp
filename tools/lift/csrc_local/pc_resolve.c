/* Resolve a distcc worker without a fixed IP address.
 *
 * C port of tools/dist/pc_resolve.py: identify the worker by Ethernet MAC,
 * IPv6 link-local address, DNS name, cached address or pinned SSH host key.
 */
#include "dist_common.h"
#include "net_util.h"
#include "proc.h"
#include "tool_path.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define PR_IS_WINDOWS 1
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#define PR_IS_WINDOWS 0
#endif

#define DEFAULT_MAC "d0:37:45:3b:03:b4"
#define DEFAULT_IDEAPAD_MAC "5c:61:99:28:ea:27"

typedef struct {
    char **v;
    size_t n, cap;
} StrVec;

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

static int py_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\v' || c == '\f';
}

static int has_nonspace(const char *s)
{
    if (!s) return 0;
    while (*s) {
        if (!py_space((unsigned char)*s)) return 1;
        s++;
    }
    return 0;
}

static char *strip_dup(const char *s)
{
    const char *a = s ? s : "";
    const char *b;
    char *out;
    while (*a && py_space((unsigned char)*a)) a++;
    b = a + strlen(a);
    while (b > a && py_space((unsigned char)b[-1])) b--;
    out = malloc((size_t)(b - a) + 1);
    if (!out) exit(2);
    memcpy(out, a, (size_t)(b - a));
    out[b - a] = 0;
    return out;
}

/* Python str.split() (no args). */
static StrVec split_ws_dup(const char *text)
{
    StrVec out;
    const char *p = text ? text : "";
    memset(&out, 0, sizeof out);
    while (*p) {
        const char *start;
        size_t n;
        char *tok;
        while (*p && py_space((unsigned char)*p)) p++;
        if (!*p) break;
        start = p;
        while (*p && !py_space((unsigned char)*p)) p++;
        n = (size_t)(p - start);
        tok = malloc(n + 1);
        if (!tok) exit(2);
        memcpy(tok, start, n);
        tok[n] = 0;
        sv_push_own(&out, tok);
    }
    return out;
}

static char *next_line(char **cursor)
{
    char *start;
    char *nl;
    size_t len;
    if (!cursor || !*cursor || !**cursor) return NULL;
    start = *cursor;
    nl = strchr(start, '\n');
    if (nl) {
        *nl = 0;
        *cursor = nl + 1;
    } else {
        *cursor = start + strlen(start);
    }
    len = strlen(start);
    if (len > 0 && start[len - 1] == '\r') start[len - 1] = 0;
    return start;
}

static char *lower_dup(const char *s)
{
    char *d = xstrdup(s ? s : "");
    char *p;
    for (p = d; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    return d;
}

static int py_int(const char *raw, long long *out)
{
    const char *p = raw;
    char *end = NULL;
    long long v;
    if (!p) return 0;
    while (*p && py_space((unsigned char)*p)) p++;
    if (!*p) return 0;
    errno = 0;
    v = strtoll(p, &end, 10);
    if (end == p || errno == ERANGE) return 0;
    while (*end && py_space((unsigned char)*end)) end++;
    if (*end) return 0;
    *out = v;
    return 1;
}

static int py_float(const char *raw, double *out)
{
    const char *p = raw;
    char *end = NULL;
    double v;
    if (!p) return 0;
    while (*p && py_space((unsigned char)*p)) p++;
    if (!*p) return 0;
    errno = 0;
    v = strtod(p, &end);
    if (end == p) return 0;
    while (*end && py_space((unsigned char)*end)) end++;
    if (*end) return 0;
    *out = v;
    return 1;
}

static int norm_mac_into(const char *value, char out[18])
{
    char digits[13];
    size_t n = 0;
    const char *p;
    if (!value) return 0;
    for (p = value; *p; p++) {
        if (isxdigit((unsigned char)*p)) {
            if (n >= 12) return 0;
            digits[n++] = (char)tolower((unsigned char)*p);
        }
    }
    if (n != 12) return 0;
    for (n = 0; n < 6; n++) {
        out[n * 3] = digits[n * 2];
        out[n * 3 + 1] = digits[n * 2 + 1];
        out[n * 3 + 2] = n == 5 ? 0 : ':';
    }
    return 1;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static char *mac_to_eui64(const char *mac)
{
    int b[6], i;
    unsigned char eui[8];
    char out[64];
    for (i = 0; i < 6; i++) {
        const char *p = mac + i * 3;
        b[i] = (hexval(p[0]) << 4) | hexval(p[1]);
    }
    eui[0] = (unsigned char)(b[0] ^ 0x02);
    eui[1] = (unsigned char)b[1];
    eui[2] = (unsigned char)b[2];
    eui[3] = 0xFF;
    eui[4] = 0xFE;
    eui[5] = (unsigned char)b[3];
    eui[6] = (unsigned char)b[4];
    eui[7] = (unsigned char)b[5];
    snprintf(out, sizeof out, "fe80::%02x%02x:%02x%02x:%02x%02x:%02x%02x",
             eui[0], eui[1], eui[2], eui[3], eui[4], eui[5], eui[6], eui[7]);
    return xstrdup(out);
}

static StrVec cache_candidates(const char *path)
{
    StrVec out;
    char *data;
    size_t len = 0;
    char *cursor;
    char *line;
    memset(&out, 0, sizeof out);
    if (!path || !*path) return out;
    data = wc3_read_file(path, &len);
    if (!data) return out;
    (void)len;
    cursor = data;
    while ((line = next_line(&cursor)) != NULL) {
        const char *p = line;
        char *trimmed;
        while (*p && py_space((unsigned char)*p)) p++;
        if (!*p || *p == '#') continue;
        trimmed = strip_dup(line);
        if (trimmed[0]) sv_push_own(&out, trimmed);
        else free(trimmed);
    }
    free(data);
    return out;
}

static void remember_address(const char *path, const char *address)
{
    char absbuf[4096];
    char *parent;
    char *temporary;
    char *slash;
    FILE *fp;
    if (!path || !*path) return;
    if (wc3_path_resolve(path, absbuf, sizeof absbuf) != 0) return;
    parent = xstrdup(absbuf);
    slash = strrchr(parent, '/');
#if PR_IS_WINDOWS
    {
        char *bs = strrchr(parent, '\\');
        if (bs && (!slash || bs > slash)) slash = bs;
    }
#endif
    if (slash) {
        if (slash == parent) slash[1] = 0;
        else *slash = 0;
        if (parent[0]) wc3_mkdir_p(parent);
    }
    free(parent);
    temporary = malloc(strlen(path) + 5);
    if (!temporary) exit(2);
    sprintf(temporary, "%s.tmp", path);
    fp = fopen(temporary, "wb");
    if (fp) {
        fputs(address, fp);
        fputc('\n', fp);
        if (fclose(fp) != 0) {
            wc3_unlink(temporary);
            free(temporary);
            return;
        }
        if (wc3_rename_replace(temporary, path) != 0) {
            wc3_unlink(temporary);
        } else {
#if !PR_IS_WINDOWS
            chmod(path, 0600);
#endif
        }
    }
    free(temporary);
}

static int timeout_ms_from(double seconds)
{
    if (seconds <= 0) return 0;
    if (seconds > 2000000.0) return INT_MAX;
    {
        int ms = (int)(seconds * 1000.0);
        if (ms <= 0) ms = 1;
        return ms;
    }
}

static char *run_argv(char *const argv[], double timeout)
{
    Wc3ProcOptions opt;
    Wc3ProcResult res;
    char *out;
    memset(&opt, 0, sizeof opt);
    memset(&res, 0, sizeof res);
    opt.stdin_inherit = 1;
    opt.stdout_inherit = 0;
    opt.stderr_inherit = 0;
    opt.timeout_ms = timeout_ms_from(timeout);
    if (wc3_proc_run(argv, &opt, &res) == -1) {
        wc3_proc_result_free(&res);
        return xstrdup("");
    }
    if (res.rc == 0 && res.out) {
        out = res.out;
        res.out = NULL;
        wc3_proc_result_free(&res);
        return out;
    }
    wc3_proc_result_free(&res);
    return xstrdup("");
}

static char *run_cmdline(const char *command, double timeout)
{
    StrVec parts = split_ws_dup(command ? command : "");
    char **argv;
    char *out;
    size_t i;
    if (parts.n == 0) {
        sv_free(&parts);
        return xstrdup("");
    }
    argv = malloc((parts.n + 1) * sizeof *argv);
    if (!argv) exit(2);
    for (i = 0; i < parts.n; i++) argv[i] = parts.v[i];
    argv[parts.n] = NULL;
    out = run_argv(argv, timeout);
    free(argv);
    sv_free(&parts);
    return out;
}

static int su_state = -1;

static char *shell_quote_always(const char *text)
{
    size_t n = strlen(text), extra = 0, i;
    char *out, *p;
    for (i = 0; i < n; i++)
        if (text[i] == '\'') extra += 3;
    out = malloc(n + extra + 3);
    if (!out) exit(2);
    p = out;
    *p++ = '\'';
    for (i = 0; i < n; i++) {
        if (text[i] == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = text[i];
        }
    }
    *p++ = '\'';
    *p = 0;
    return out;
}

static char *run_private(const char *command, double timeout)
{
    char *direct;
    char *via;
    double direct_timeout = timeout < 3.0 ? timeout : 3.0;
    if (!command) command = "";
    direct = run_cmdline(command, direct_timeout);
    if (has_nonspace(direct)) return direct;
    free(direct);
    if (su_state == 0) return xstrdup("");
    if (su_state == -1) {
        char *probe_argv[4];
        char *probe_out;
        probe_argv[0] = (char *)"sh";
        probe_argv[1] = (char *)"-c";
        probe_argv[2] = (char *)"command -v su";
        probe_argv[3] = NULL;
        probe_out = run_argv(probe_argv, 2.0);
        su_state = has_nonspace(probe_out) ? 1 : 0;
        free(probe_out);
        if (su_state == 0) return xstrdup("");
    }
    {
        StrVec parts = split_ws_dup(command);
        size_t i, total = 1;
        char *quoted;
        char **argv;
        for (i = 0; i < parts.n; i++) total += strlen(parts.v[i]) + 4;
        quoted = malloc(total);
        if (!quoted) exit(2);
        quoted[0] = 0;
        for (i = 0; i < parts.n; i++) {
            char *q = shell_quote_always(parts.v[i]);
            if (i) strcat(quoted, " ");
            strcat(quoted, q);
            free(q);
        }
        argv = malloc(4 * sizeof *argv);
        if (!argv) exit(2);
        argv[0] = (char *)"su";
        argv[1] = (char *)"-c";
        argv[2] = quoted;
        argv[3] = NULL;
        via = run_argv(argv, timeout);
        free(argv);
        free(quoted);
        sv_free(&parts);
    }
    if (!has_nonspace(via) && su_state == 1) su_state = 0;
    return via;
}

static const char *ip_tool_path(void)
{
#if PR_IS_WINDOWS
    return "ip";
#else
    if (access("/system/bin/ip", F_OK) == 0) return "/system/bin/ip";
    return "ip";
#endif
}

static int name_in_strvec(const StrVec *v, const char *name)
{
    size_t i;
    for (i = 0; i < v->n; i++)
        if (strcmp(v->v[i], name) == 0) return 1;
    return 0;
}

static StrVec interfaces_list(void)
{
    StrVec names;
    char command[128];
    char *text;
    char *cursor;
    char *line;
    size_t i;
    memset(&names, 0, sizeof names);
    snprintf(command, sizeof command, "%s -o link show", ip_tool_path());
    text = run_private(command, 6.0);
    cursor = text;
    while ((line = next_line(&cursor)) != NULL) {
        const char *p = line;
        const char *start;
        size_t n;
        if (!isdigit((unsigned char)*p)) continue;
        while (isdigit((unsigned char)*p)) p++;
        if (*p != ':') continue;
        p++;
        if (!py_space((unsigned char)*p)) continue;
        while (py_space((unsigned char)*p)) p++;
        start = p;
        while (*p && !py_space((unsigned char)*p) && *p != ':' && *p != '@') p++;
        n = (size_t)(p - start);
        if (n == 0) continue;
        {
            char *name = malloc(n + 1);
            if (!name) exit(2);
            memcpy(name, start, n);
            name[n] = 0;
            if (!name_in_strvec(&names, name)) sv_push_own(&names, name);
            else free(name);
        }
    }
    free(text);
    if (names.n == 0) {
        char *if_argv[3];
        if_argv[0] = (char *)"ifconfig";
        if_argv[1] = (char *)"-a";
        if_argv[2] = NULL;
        text = run_argv(if_argv, 2.0);
        cursor = text;
        while ((line = next_line(&cursor)) != NULL) {
            const char *p = line;
            const char *start;
            while (*p && !py_space((unsigned char)*p) && *p != ':') p++;
            start = line;
            if (*p != ':' || p == start) continue;
            {
                const char *q = p + 1;
                const char *nm = start;
                size_t n = (size_t)(p - nm);
                if (!py_space((unsigned char)*q)) continue;
                while (py_space((unsigned char)*q)) q++;
                if (strncmp(q, "flags=", 6) != 0) continue;
                {
                    char *name = malloc(n + 1);
                    if (!name) exit(2);
                    memcpy(name, nm, n);
                    name[n] = 0;
                    if (!name_in_strvec(&names, name)) sv_push_own(&names, name);
                    else free(name);
                }
            }
        }
        free(text);
    }
    {
        StrVec ordered;
        memset(&ordered, 0, sizeof ordered);
        for (i = 0; i < names.n; i++)
            if (strncmp(names.v[i], "wlan", 4) == 0)
                sv_push_dup(&ordered, names.v[i]);
        for (i = 0; i < names.n; i++) {
            const char *n = names.v[i];
            if (strncmp(n, "wlan", 4) == 0) continue;
            if (strncmp(n, "lo", 2) == 0 || strncmp(n, "rmnet", 5) == 0 ||
                strncmp(n, "tun", 3) == 0 || strncmp(n, "dummy", 5) == 0 ||
                strncmp(n, "sit", 3) == 0)
                continue;
            sv_push_dup(&ordered, n);
        }
        sv_free(&names);
        names = ordered;
    }
    return names;
}

static int netmask_prefix(const char *mask)
{
    unsigned a, b, c, d;
    char tail;
    unsigned m;
    int prefix = 0;
    unsigned bit = 0x80000000u;
    if (sscanf(mask, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) return -1;
    if (a > 255 || b > 255 || c > 255 || d > 255) return -1;
    m = (a << 24) | (b << 16) | (c << 8) | d;
    while (prefix < 32 && (m & bit)) {
        prefix++;
        bit >>= 1;
    }
    if (prefix == 0) {
        if (m != 0) return -1;
    } else if (prefix < 32) {
        unsigned rem = m & ((1u << (32 - prefix)) - 1u);
        if (rem != 0) return -1;
    }
    return prefix;
}

/* Match Python: (?:inet\s+)(\d+\.\d+\.\d+\.\d+)(?:\s+netmask\s+(...))? */
static int parse_quad(const char **pp, char *out, size_t cap)
{
    const char *p = *pp;
    char buf[64];
    size_t o = 0;
    int group;
    for (group = 0; group < 4; group++) {
        const char *ds = p;
        if (!isdigit((unsigned char)*p)) return 0;
        while (isdigit((unsigned char)*p)) {
            if (o + 1 < sizeof buf) buf[o++] = *p;
            p++;
        }
        if (p == ds) return 0;
        if (group < 3) {
            if (*p != '.') return 0;
            if (o + 1 < sizeof buf) buf[o++] = '.';
            p++;
        }
    }
    buf[o] = 0;
    if (strlen(buf) + 1 > cap) return 0;
    strcpy(out, buf);
    *pp = p;
    return 1;
}

static int ifconfig_ipv4(const char *text, char *addr, size_t acap,
                         int *prefix_out)
{
    const char *q = text;
    while (q && (q = strstr(q, "inet")) != NULL) {
        const char *p = q + 4;
        char found[64];
        const char *after;
        int prefix = 24;
        if (py_space((unsigned char)*p)) {
            while (py_space((unsigned char)*p)) p++;
            after = p;
            if (parse_quad(&after, found, sizeof found)) {
                const char *n = after;
                if (py_space((unsigned char)*n)) {
                    while (py_space((unsigned char)*n)) n++;
                    if (strncmp(n, "netmask", 7) == 0 &&
                        py_space((unsigned char)n[7])) {
                        const char *mstart;
                        char mask[64];
                        const char *mend;
                        n += 7;
                        while (py_space((unsigned char)*n)) n++;
                        mstart = n;
                        if (parse_quad(&mend, mask, sizeof mask)) {
                            int pm = netmask_prefix(mask);
                            if (pm >= 0) prefix = pm;
                        }
                        (void)mstart;
                    }
                }
                strncpy(addr, found, acap);
                addr[acap - 1] = 0;
                *prefix_out = prefix;
                return 1;
            }
        }
        q++;
    }
    return 0;
}

typedef struct {
    char *address;
    int prefix;
} IfaceInfo;

static void iface_info_free(IfaceInfo *info)
{
    if (!info) return;
    free(info->address);
    free(info);
}

static IfaceInfo *iface_ipv4(const char *name)
{
    IfaceInfo *info = NULL;
#if !PR_IS_WINDOWS
    {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd >= 0) {
            struct ifreq ifr;
            char abuf[64], mbuf[64];
            int got_addr = 0;
            memset(&ifr, 0, sizeof ifr);
            strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
            if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
                struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
                if (inet_ntop(AF_INET, &sin->sin_addr, abuf,
                              sizeof abuf) != NULL)
                    got_addr = 1;
            }
            if (got_addr) {
                int got_mask = 0;
                memset(&ifr, 0, sizeof ifr);
                strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
                if (ioctl(fd, SIOCGIFNETMASK, &ifr) == 0) {
                    struct sockaddr_in *sin =
                        (struct sockaddr_in *)&ifr.ifr_netmask;
                    if (inet_ntop(AF_INET, &sin->sin_addr, mbuf,
                                  sizeof mbuf) != NULL)
                        got_mask = 1;
                }
                if (got_mask) {
                    int prefix = netmask_prefix(mbuf);
                    if (prefix >= 0) {
                        info = malloc(sizeof *info);
                        if (!info) exit(2);
                        info->address = xstrdup(abuf);
                        info->prefix = prefix;
                        close(fd);
                        return info;
                    }
                }
            }
            close(fd);
        }
    }
#endif
    {
        char *argv[3];
        char *text;
        char abuf[64];
        int prefix = 24;
        argv[0] = (char *)"ifconfig";
        argv[1] = (char *)name;
        argv[2] = NULL;
        text = run_argv(argv, 2.0);
        if (ifconfig_ipv4(text, abuf, sizeof abuf, &prefix)) {
            info = malloc(sizeof *info);
            if (!info) exit(2);
            info->address = xstrdup(abuf);
            info->prefix = prefix;
        }
        free(text);
    }
    return info;
}

static char *default_route_ipv4(void)
{
    const char *tools[2];
    char command[128];
    int t;
    tools[0] = ip_tool_path();
    tools[1] = ip_tool_path();
    for (t = 0; t < 2; t++) {
        char *text;
        char *cursor;
        char *line;
        if (t == 0) snprintf(command, sizeof command, "%s route", tools[t]);
        else snprintf(command, sizeof command, "%s -4 route", tools[t]);
        text = run_private(command, 6.0);
        cursor = text;
        while ((line = next_line(&cursor)) != NULL) {
            StrVec parts = split_ws_dup(line);
            if (parts.n > 0 && strcmp(parts.v[0], "default") == 0) {
                size_t i;
                for (i = 0; i < parts.n; i++) {
                    if (strcmp(parts.v[i], "dev") == 0) {
                        if (i + 1 < parts.n) {
                            char *found = xstrdup(parts.v[i + 1]);
                            sv_free(&parts);
                            free(text);
                            return found;
                        }
                    }
                }
            }
            sv_free(&parts);
        }
        free(text);
    }
    return NULL;
}

static char *choose_iface(const char *explicit_iface)
{
    char *route;
    StrVec names;
    size_t i;
    char *best = NULL;
    if (explicit_iface && *explicit_iface) return xstrdup(explicit_iface);
    route = default_route_ipv4();
    if (route) {
        if (!*route) {
            free(route);
        } else {
            return route;
        }
    }
    names = interfaces_list();
    for (i = 0; i < names.n; i++) {
        const char *name = names.v[i];
        IfaceInfo *info = iface_ipv4(name);
        if (!info) continue;
        if (strncmp(info->address, "127.", 4) != 0) {
            int is_wlan = strncmp(name, "wlan", 4) == 0;
            if (is_wlan) {
                iface_info_free(info);
                best = xstrdup(name);
                break;
            }
            if (!best) best = xstrdup(name);
        }
        iface_info_free(info);
    }
    sv_free(&names);
    return best;
}

typedef struct {
    char *address;
    char *mac;
} NeighEntry;

static void neigh_free(NeighEntry *entries, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        free(entries[i].address);
        free(entries[i].mac);
    }
}

static void neigh_push(NeighEntry **entries, size_t *n, size_t *cap,
                       const char *addr, const char *mac)
{
    size_t i;
    for (i = 0; i < *n; i++) {
        if (strcmp((*entries)[i].address, addr) == 0 &&
            strcmp((*entries)[i].mac, mac) == 0)
            return;
    }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *entries = realloc(*entries, *cap * sizeof **entries);
        if (!*entries) exit(2);
    }
    (*entries)[*n].address = xstrdup(addr);
    (*entries)[*n].mac = xstrdup(mac);
    (*n)++;
}

static void parse_neighbor_text(const char *text, NeighEntry **entries,
                                size_t *n, size_t *cap)
{
    char *copy = xstrdup(text ? text : "");
    char *cursor = copy;
    char *line;
    while ((line = next_line(&cursor)) != NULL) {
        StrVec parts = split_ws_dup(line);
        size_t i, ll = (size_t)-1;
        if (parts.n > 0) {
            for (i = 0; i < parts.n; i++) {
                if (strcmp(parts.v[i], "lladdr") == 0) {
                    ll = i;
                    break;
                }
            }
        }
        if (ll != (size_t)-1 && ll + 1 < parts.n) {
            char mac[18];
            if (norm_mac_into(parts.v[ll + 1], mac)) {
                char *addr = xstrdup(parts.v[0]);
                char *pct = strchr(addr, '%');
                if (pct) *pct = 0;
                neigh_push(entries, n, cap, addr, mac);
                free(addr);
            }
        }
        sv_free(&parts);
    }
    free(copy);
}

static NeighEntry *neighbor_table(const char *iface, size_t *count_out)
{
    NeighEntry *entries = NULL;
    size_t n = 0, cap = 0;
    char command[256];
    char *text;
    int round;
    for (round = 0; round < 2; round++) {
        if (round == 0)
            snprintf(command, sizeof command, "%s -6 neigh show%s%s",
                     ip_tool_path(), (iface && *iface) ? " dev " : "",
                     (iface && *iface) ? iface : "");
        else
            snprintf(command, sizeof command, "%s neigh show%s%s",
                     ip_tool_path(), (iface && *iface) ? " dev " : "",
                     (iface && *iface) ? iface : "");
        text = run_private(command, 6.0);
        if (text && *text) parse_neighbor_text(text, &entries, &n, &cap);
        free(text);
    }
    {
        size_t len = 0;
        char *arp = wc3_read_file("/proc/net/arp", &len);
        if (arp) {
            char *cursor = arp;
            char *line;
            int first = 1;
            (void)len;
            while ((line = next_line(&cursor)) != NULL) {
                StrVec parts;
                if (first) {
                    first = 0;
                    continue;
                }
                parts = split_ws_dup(line);
                if (parts.n >= 6 &&
                    strcmp(parts.v[3], "00:00:00:00:00:00") != 0) {
                    char mac[18];
                    if (norm_mac_into(parts.v[3], mac))
                        neigh_push(&entries, &n, &cap, parts.v[0], mac);
                }
                sv_free(&parts);
            }
            free(arp);
        }
    }
    if (count_out) *count_out = n;
    return entries;
}

static int is_link_local(const char *address)
{
    static const char pre[] = "fe80:";
    int i;
    if (!address) return 0;
    for (i = 0; i < 5; i++) {
        unsigned char c = (unsigned char)address[i];
        if (!c) return 0;
        if (tolower(c) != pre[i]) return 0;
    }
    return 1;
}

static StrVec scope_variants(const char *address, const char *iface)
{
    StrVec out;
    memset(&out, 0, sizeof out);
    if (strchr(address, '%') || !is_link_local(address)) {
        sv_push_dup(&out, address);
        return out;
    }
    if (iface && *iface) {
        size_t n = strlen(address) + strlen(iface) + 2;
        char *v = malloc(n);
        if (!v) exit(2);
        snprintf(v, n, "%s%%%s", address, iface);
        sv_push_own(&out, v);
#if !PR_IS_WINDOWS
        {
            unsigned idx = if_nametoindex(iface);
            if (idx > 0) {
                char tmp[64];
                snprintf(tmp, sizeof tmp, "%u", idx);
                n = strlen(address) + strlen(tmp) + 2;
                v = malloc(n);
                if (!v) exit(2);
                snprintf(v, n, "%s%%%s", address, tmp);
                sv_push_own(&out, v);
            }
        }
#endif
    }
    sv_push_dup(&out, address);
    return out;
}

static int is_numeric_address(const char *candidate)
{
    char buf[512];
    char *pct;
    unsigned char tmp[16];
    if (!candidate || strlen(candidate) >= sizeof buf) return 0;
    strcpy(buf, candidate);
    pct = strchr(buf, '%');
    if (pct) *pct = 0;
    if (inet_pton(AF_INET, buf, tmp) == 1) return 1;
    if (inet_pton(AF_INET6, buf, tmp) == 1) return 1;
    return 0;
}

static int probe_numeric(const char *candidate, int port, double timeout)
{
    if (wc3_net_probe_addr(candidate, port, timeout)) return 1;
    return 0;
}

static int probe_resolved(const char *host, int port, double timeout)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    int ok = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) return 0;
    for (ai = res; ai; ai = ai->ai_next) {
        char buf[128];
        if (ai->ai_family == AF_INET) {
            struct sockaddr_in *s = (struct sockaddr_in *)ai->ai_addr;
            if (!inet_ntop(AF_INET, &s->sin_addr, buf, sizeof buf)) continue;
        } else if (ai->ai_family == AF_INET6) {
            struct sockaddr_in6 *s = (struct sockaddr_in6 *)ai->ai_addr;
            char abuf[128];
            if (!inet_ntop(AF_INET6, &s->sin6_addr, abuf, sizeof abuf))
                continue;
            if (s->sin6_scope_id)
                snprintf(buf, sizeof buf, "%s%%%u", abuf,
                         (unsigned)s->sin6_scope_id);
            else
                snprintf(buf, sizeof buf, "%s", abuf);
        } else {
            continue;
        }
        if (wc3_net_probe_addr(buf, port, timeout)) {
            ok = 1;
            break;
        }
    }
    freeaddrinfo(res);
    return ok;
}

static char *probe(const char *address, int port, double timeout,
                   const char *iface)
{
    StrVec variants = scope_variants(address, iface);
    size_t i;
    for (i = 0; i < variants.n; i++) {
        const char *cand = variants.v[i];
        int ok;
        if (is_numeric_address(cand))
            ok = probe_numeric(cand, port, timeout);
        else
            ok = probe_resolved(cand, port, timeout);
        if (ok) {
            char *found = xstrdup(cand);
            sv_free(&variants);
            return found;
        }
    }
    sv_free(&variants);
    return NULL;
}

static StrVec dns_candidates(const char *name)
{
    StrVec out;
    const char *hosts[3];
    char *names[3];
    int h;
    memset(&out, 0, sizeof out);
    if (!name || !*name) return out;
    names[0] = xstrdup(name);
    names[1] = malloc(strlen(name) + 7);
    names[2] = malloc(strlen(name) + 5);
    if (!names[1] || !names[2]) exit(2);
    sprintf(names[1], "%s.local", name);
    sprintf(names[2], "%s.lan", name);
    for (h = 0; h < 3; h++) {
        struct addrinfo hints;
        struct addrinfo *res = NULL, *ai;
        hosts[h] = names[h];
        memset(&hints, 0, sizeof hints);
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_family = AF_UNSPEC;
        if (getaddrinfo(hosts[h], NULL, &hints, &res) != 0) continue;
        for (ai = res; ai; ai = ai->ai_next) {
            char buf[128];
            size_t i;
            int seen = 0;
            if (ai->ai_family == AF_INET) {
                struct sockaddr_in *s = (struct sockaddr_in *)ai->ai_addr;
                if (!inet_ntop(AF_INET, &s->sin_addr, buf, sizeof buf))
                    continue;
            } else if (ai->ai_family == AF_INET6) {
                struct sockaddr_in6 *s = (struct sockaddr_in6 *)ai->ai_addr;
                if (!inet_ntop(AF_INET6, &s->sin6_addr, buf, sizeof buf))
                    continue;
            } else {
                continue;
            }
            for (i = 0; i < out.n; i++)
                if (strcmp(out.v[i], buf) == 0) {
                    seen = 1;
                    break;
                }
            if (!seen) sv_push_dup(&out, buf);
        }
        freeaddrinfo(res);
    }
    for (h = 0; h < 3; h++) free(names[h]);
    return out;
}

typedef struct {
    char *type;
    StrVec values;
} KeySet;

typedef struct {
    KeySet *sets;
    size_t n, cap;
} KeyMap;

static void keymap_free(KeyMap *m)
{
    size_t i;
    for (i = 0; i < m->n; i++) {
        free(m->sets[i].type);
        sv_free(&m->sets[i].values);
    }
    free(m->sets);
    m->sets = NULL;
    m->n = m->cap = 0;
}

static KeySet *keymap_set(KeyMap *m, const char *type)
{
    size_t i;
    for (i = 0; i < m->n; i++)
        if (strcmp(m->sets[i].type, type) == 0) return &m->sets[i];
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 4;
        m->sets = realloc(m->sets, m->cap * sizeof *m->sets);
        if (!m->sets) exit(2);
    }
    memset(&m->sets[m->n], 0, sizeof m->sets[m->n]);
    m->sets[m->n].type = xstrdup(type);
    return &m->sets[m->n++];
}

static void keyset_add(KeySet *s, const char *value)
{
    size_t i;
    for (i = 0; i < s->values.n; i++)
        if (strcmp(s->values.v[i], value) == 0) return;
    sv_push_dup(&s->values, value);
}

static KeyMap known_host_keys(const char *alias)
{
    KeyMap map;
    char *home;
    char *path = NULL;
    char *data;
    size_t len = 0;
    char *cursor;
    char *line;
    memset(&map, 0, sizeof map);
    if (!alias || !*alias) return map;
    {
        const char *explicit = wc3_env("WC3_SSH_KNOWN_HOSTS", NULL);
        if (explicit) {
            path = xstrdup(explicit);
        } else {
#if PR_IS_WINDOWS
            const char *h = getenv("USERPROFILE");
            if (!h || !*h) h = getenv("HOME");
#else
            const char *h = getenv("HOME");
#endif
            if (!h) h = "";
            home = xstrdup(h);
            {
                char *sshdir = wc3_path_join_dup(home, ".ssh");
                path = wc3_path_join_dup(sshdir, "known_hosts");
                free(sshdir);
            }
            free(home);
        }
    }
    data = wc3_read_file(path, &len);
    free(path);
    if (!data) return map;
    (void)len;
    cursor = data;
    while ((line = next_line(&cursor)) != NULL) {
        StrVec parts = split_ws_dup(line);
        if (parts.n >= 3 && strncmp(parts.v[0], "|1|", 3) != 0) {
            int match = 0;
            {
                const char *p = parts.v[0];
                while (*p) {
                    const char *c = strchr(p, ',');
                    size_t n = c ? (size_t)(c - p) : strlen(p);
                    if (n == strlen(alias) && strncmp(p, alias, n) == 0) {
                        match = 1;
                        break;
                    }
                    if (!c) break;
                    p = c + 1;
                }
            }
            if (match) {
                KeySet *set = keymap_set(&map, parts.v[1]);
                char *val = xstrdup(parts.v[2]);
                size_t vl = strlen(val);
                while (vl > 0 && val[vl - 1] == ',') val[--vl] = 0;
                keyset_add(set, val);
                free(val);
            }
        }
        sv_free(&parts);
    }
    free(data);
    return map;
}

static int keys_find(const KeyMap *map, const char *type, const char *value)
{
    size_t i, j;
    for (i = 0; i < map->n; i++) {
        if (strcmp(map->sets[i].type, type) != 0) continue;
        for (j = 0; j < map->sets[i].values.n; j++)
            if (strcmp(map->sets[i].values.v[j], value) == 0) return 1;
    }
    return 0;
}

static int host_key_matches(const char *address, int port, const KeyMap *keys,
                            double timeout)
{
    char scanner[4096];
    StrVec argv;
    size_t *order;
    size_t i, j;
    char timeout_s[32], port_s[32];
    char *out;
    char *cursor, *line;
    int ok = 0;
    if (!keys || keys->n == 0) return 0;
    if (!wc3_which("ssh-keyscan", scanner, sizeof scanner)) return 0;
    memset(&argv, 0, sizeof argv);
    sv_push_dup(&argv, scanner);
    sv_push_dup(&argv, "-T");
    snprintf(timeout_s, sizeof timeout_s, "%d",
             (int)timeout > 1 ? (int)timeout : 1);
    sv_push_dup(&argv, timeout_s);
    sv_push_dup(&argv, "-p");
    snprintf(port_s, sizeof port_s, "%d", port);
    sv_push_dup(&argv, port_s);
    order = malloc(keys->n * sizeof *order);
    if (!order) exit(2);
    for (i = 0; i < keys->n; i++) order[i] = i;
    for (i = 1; i < keys->n; i++) {
        size_t cur = order[i];
        j = i;
        while (j > 0 &&
               strcmp(keys->sets[order[j - 1]].type, keys->sets[cur].type) > 0) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = cur;
    }
    for (i = 0; i < keys->n; i++) {
        sv_push_dup(&argv, "-t");
        sv_push_dup(&argv, keys->sets[order[i]].type);
    }
    free(order);
    sv_push_dup(&argv, address);
    {
        char **cargv = malloc((argv.n + 1) * sizeof *cargv);
        if (!cargv) exit(2);
        for (i = 0; i < argv.n; i++) cargv[i] = argv.v[i];
        cargv[argv.n] = NULL;
        out = run_argv(cargv, 2.0 * timeout + 4.0);
        /* run_argv only returns output on rc == 0; empty means failure. */
        free(cargv);
    }
    sv_free(&argv);
    cursor = out;
    while ((line = next_line(&cursor)) != NULL) {
        StrVec parts = split_ws_dup(line);
        if (parts.n >= 3 &&
            keys_find(keys, parts.v[1], parts.v[2])) {
            ok = 1;
            sv_free(&parts);
            break;
        }
        sv_free(&parts);
    }
    free(out);
    return ok;
}

typedef struct {
    int port;
    double timeout;
    int have_mac;
    char mac[18];
    StrVec found;
#if PR_IS_WINDOWS
    CRITICAL_SECTION lock;
#else
    pthread_mutex_t lock;
#endif
} ScanCtx;

typedef struct {
    ScanCtx *ctx;
    uint32_t host;
} ScanJob;

static void scan_record(ScanCtx *ctx, const char *ip)
{
#if PR_IS_WINDOWS
    EnterCriticalSection(&ctx->lock);
#else
    pthread_mutex_lock(&ctx->lock);
#endif
    sv_push_dup(&ctx->found, ip);
#if PR_IS_WINDOWS
    LeaveCriticalSection(&ctx->lock);
#else
    pthread_mutex_unlock(&ctx->lock);
#endif
}

static void scan_check_host(ScanCtx *ctx, uint32_t host)
{
    struct in_addr in;
    char ip[32];
    in.s_addr = htonl(host);
    if (!inet_ntop(AF_INET, &in, ip, sizeof ip)) return;
    if (wc3_net_probe_addr(ip, ctx->port, ctx->timeout))
        scan_record(ctx, ip);
}

#if PR_IS_WINDOWS
static DWORD WINAPI scan_thread(LPVOID arg)
{
    ScanJob *job = arg;
    scan_check_host(job->ctx, job->host);
    return 0;
}
#else
static void *scan_thread(void *arg)
{
    ScanJob *job = arg;
    scan_check_host(job->ctx, job->host);
    return NULL;
}
#endif

static StrVec scan_subnet(const char *iface, int port, double timeout,
                          int workers, const char *mac)
{
    StrVec empty;
    IfaceInfo *info;
    uint32_t own, addr, network, broadcast;
    int prefix;
    uint32_t *hostvals;
    size_t host_count = 0;
    int batch;
    size_t start;
    ScanCtx ctx;
    memset(&empty, 0, sizeof empty);
    info = iface_ipv4(iface);
    if (!info) return empty;
    {
        struct in_addr in;
        if (inet_pton(AF_INET, info->address, &in) != 1) {
            iface_info_free(info);
            return empty;
        }
        own = ntohl(in.s_addr);
    }
    prefix = info->prefix;
    iface_info_free(info);
    addr = own;
    if (prefix < 24) prefix = 24;
    if (prefix > 32) prefix = 32;
    {
        uint32_t mask;
        if (prefix == 0) mask = 0;
        else mask = 0xffffffffu << (32 - prefix);
        network = addr & mask;
        broadcast = network | ~mask;
    }
    hostvals = malloc(1024 * sizeof *hostvals);
    if (!hostvals) exit(2);
    if (prefix == 32) {
        hostvals[host_count++] = network;
    } else if (prefix == 31) {
        hostvals[host_count++] = network;
        hostvals[host_count++] = broadcast;
    } else {
        uint32_t h;
        for (h = network + 1; h < broadcast && host_count < 1022; h++)
            hostvals[host_count++] = h;
    }
    memset(&ctx, 0, sizeof ctx);
    ctx.port = port;
    ctx.timeout = timeout;
    if (mac && *mac) {
        ctx.have_mac = 1;
        strncpy(ctx.mac, mac, sizeof ctx.mac - 1);
        ctx.mac[sizeof ctx.mac - 1] = 0;
    }
#if PR_IS_WINDOWS
    InitializeCriticalSection(&ctx.lock);
#else
    pthread_mutex_init(&ctx.lock, NULL);
#endif
    batch = workers > 8 ? workers : 8;
    if (batch > 1024) batch = 1024;
    for (start = 0; start < host_count; start += (size_t)batch) {
        size_t count = host_count - start;
        size_t i;
        ScanJob *jobs;
        if (count > (size_t)batch) count = (size_t)batch;
        jobs = malloc(count * sizeof *jobs);
        if (!jobs) exit(2);
        for (i = 0; i < count; i++) {
            jobs[i].ctx = &ctx;
            jobs[i].host = hostvals[start + i];
        }
#if PR_IS_WINDOWS
        {
            HANDLE *threads = malloc(count * sizeof *threads);
            if (!threads) exit(2);
            for (i = 0; i < count; i++) {
                if (jobs[i].host == own) {
                    threads[i] = NULL;
                    continue;
                }
                threads[i] = CreateThread(NULL, 0, scan_thread, &jobs[i], 0,
                                          NULL);
            }
            for (i = 0; i < count; i++) {
                if (threads[i]) {
                    WaitForSingleObject(threads[i], INFINITE);
                    CloseHandle(threads[i]);
                }
            }
            free(threads);
        }
#else
        {
            pthread_t *threads = malloc(count * sizeof *threads);
            int *started = calloc(count, sizeof *started);
            if (!threads || !started) exit(2);
            for (i = 0; i < count; i++) {
                if (jobs[i].host == own) continue;
                if (pthread_create(&threads[i], NULL, scan_thread, &jobs[i]) ==
                    0)
                    started[i] = 1;
            }
            for (i = 0; i < count; i++) {
                if (started[i]) pthread_join(threads[i], NULL);
            }
            free(started);
            free(threads);
        }
#endif
        free(jobs);
        if (ctx.have_mac) {
            size_t en = 0, k;
            NeighEntry *entries = neighbor_table(iface, &en);
            int matched = 0;
            for (k = 0; k < en; k++) {
                if (strcmp(entries[k].mac, ctx.mac) == 0) {
                    matched = 1;
                    break;
                }
            }
            neigh_free(entries, en);
            free(entries);
            if (matched) break;
        }
    }
    free(hostvals);
#if PR_IS_WINDOWS
    DeleteCriticalSection(&ctx.lock);
#else
    pthread_mutex_destroy(&ctx.lock);
#endif
    return ctx.found;
}

typedef struct {
    const char *mac_raw; /* "" disables matching, NULL means invalid already */
    char mac[18];        /* normalized, valid when have_mac */
    int have_mac;
    const char *iface;
    const char *host;
    const char *ipv6;
    const char *ipv4;
    const char *name;
    const char *host_key_alias;
    const char *cache;
    int port;
    double timeout;
    const char *scan;
} ResolveArgs;

typedef struct {
    char *address;
    char *iface;
    char *mac;
    const char *source;
} ResolveResult;

static ResolveResult *make_found(const ResolveArgs *a, const char *iface,
                                 const char *address, const char *source)
{
    ResolveResult *r = calloc(1, sizeof *r);
    if (!r) exit(2);
    r->address = xstrdup(address);
    r->iface = xstrdup(iface);
    r->mac = xstrdup(a->have_mac ? a->mac : "");
    r->source = source;
    remember_address(a->cache, address);
    return r;
}

static int matches_mac(const ResolveArgs *a, const char *iface,
                       const char *address)
{
    size_t en = 0, i;
    NeighEntry *entries;
    char *bare;
    int ok = 0;
    if (!a->have_mac) return 1;
    bare = xstrdup(address);
    {
        char *pct = strchr(bare, '%');
        if (pct) *pct = 0;
        {
            char *p;
            for (p = bare; *p; p++)
                *p = (char)tolower((unsigned char)*p);
        }
    }
    entries = neighbor_table(iface, &en);
    for (i = 0; i < en; i++) {
        char *e = xstrdup(entries[i].address);
        char *pct = strchr(e, '%');
        char *p;
        if (pct) *pct = 0;
        for (p = e; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (strcmp(e, bare) == 0 && strcmp(entries[i].mac, a->mac) == 0)
            ok = 1;
        free(e);
        if (ok) break;
    }
    neigh_free(entries, en);
    free(entries);
    free(bare);
    return ok;
}

static StrVec neighbor_addresses(const ResolveArgs *a, const char *iface)
{
    StrVec out;
    NeighEntry *entries;
    size_t en = 0, i;
    memset(&out, 0, sizeof out);
    entries = neighbor_table(iface, &en);
    if (a->have_mac) {
        for (i = 0; i < en; i++)
            if (strcmp(entries[i].mac, a->mac) == 0)
                sv_push_dup(&out, entries[i].address);
    }
    neigh_free(entries, en);
    free(entries);
    /* stable sort by (not link-local, ':' not in address) */
    for (i = 1; i < out.n; i++) {
        char *cur = out.v[i];
        int c1 = !is_link_local(cur);
        int c2 = strchr(cur, ':') == NULL;
        size_t j = i;
        while (j > 0) {
            char *prev = out.v[j - 1];
            int p1 = !is_link_local(prev);
            int p2 = strchr(prev, ':') == NULL;
            int less = p1 < c1 || (p1 == c1 && p2 < c2);
            if (!less) break;
            out.v[j] = prev;
            j--;
        }
        out.v[j] = cur;
    }
    return out;
}

static int matches_identity(const ResolveArgs *a, const char *iface,
                            const KeyMap *keys, const char *address)
{
    if (matches_mac(a, iface, address)) return 1;
    return host_key_matches(address, a->port, keys, a->timeout);
}

static ResolveResult *resolve_target(const ResolveArgs *a, char *errbuf,
                                     size_t errcap)
{
    char *iface;
    char *mac_derived = NULL;
    KeyMap keys;
    ResolveResult *result = NULL;
    iface = choose_iface(a->iface);
    if (!iface) {
        snprintf(errbuf, errcap,
                 "pc_resolve: no local network interface with IPv4");
        return NULL;
    }
    memset(&keys, 0, sizeof keys);
    keys = known_host_keys(a->host_key_alias);
    if (a->have_mac) mac_derived = mac_to_eui64(a->mac);

    {
        const char *explicit[3];
        int ne = 0, i;
        if (a->host && *a->host) explicit[ne++] = a->host;
        if (a->ipv6 && *a->ipv6) explicit[ne++] = a->ipv6;
        if (a->ipv4 && *a->ipv4) explicit[ne++] = a->ipv4;
        for (i = 0; i < ne; i++) {
            char *hit = probe(explicit[i], a->port, a->timeout, iface);
            if (hit) {
                result = make_found(a, iface, hit, "override");
                free(hit);
                goto done;
            }
        }
    }
    {
        StrVec neigh = neighbor_addresses(a, iface);
        size_t i;
        for (i = 0; i < neigh.n; i++) {
            char *hit = probe(neigh.v[i], a->port, a->timeout, iface);
            if (hit) {
                result = make_found(a, iface, hit, "neighbour");
                free(hit);
                sv_free(&neigh);
                goto done;
            }
        }
        sv_free(&neigh);
    }
    {
        StrVec dns = dns_candidates(a->name);
        size_t i;
        for (i = 0; i < dns.n; i++) {
            char *hit = probe(dns.v[i], a->port, a->timeout, iface);
            if (!hit) continue;
            if (!a->have_mac || matches_mac(a, iface, hit)) {
                result = make_found(a, iface, hit,
                                    a->have_mac ? "name+neighbour" : "name");
                free(hit);
                sv_free(&dns);
                goto done;
            }
            if (matches_identity(a, iface, &keys, hit)) {
                result = make_found(a, iface, hit, "name+host-key");
                free(hit);
                sv_free(&dns);
                goto done;
            }
            free(hit);
        }
        sv_free(&dns);
    }
    if (a->have_mac) {
        char *hit = probe(mac_derived, a->port, a->timeout, iface);
        if (hit) {
            result = make_found(a, iface, hit, "mac-eui64");
            free(hit);
            goto done;
        }
    }
    {
        StrVec cache = cache_candidates(a->cache);
        size_t i;
        for (i = 0; i < cache.n; i++) {
            char *hit = probe(cache.v[i], a->port, a->timeout, iface);
            if (!hit) continue;
            if (!a->have_mac || matches_mac(a, iface, hit)) {
                result = make_found(a, iface, hit,
                                    a->have_mac ? "cache+neighbour" : "cache");
                free(hit);
                sv_free(&cache);
                goto done;
            }
            if (matches_identity(a, iface, &keys, hit)) {
                result = make_found(a, iface, hit, "cache+host-key");
                free(hit);
                sv_free(&cache);
                goto done;
            }
            free(hit);
        }
        sv_free(&cache);
    }
    {
        int scan_enabled = strcmp(a->scan ? a->scan : "auto", "never") != 0;
        double scan_timeout = a->timeout < 0.4 ? a->timeout : 0.4;
        if (a->have_mac && scan_enabled) {
            StrVec tmp = scan_subnet(iface, a->port, scan_timeout, 32,
                                     a->mac);
            sv_free(&tmp);
        }
        if (keys.n > 0 && scan_enabled) {
            StrVec found_addrs =
                scan_subnet(iface, a->port, scan_timeout, 32, NULL);
            size_t i;
            for (i = 0; i < found_addrs.n; i++) {
                if (host_key_matches(found_addrs.v[i], a->port, &keys,
                                     a->timeout)) {
                    result =
                        make_found(a, iface, found_addrs.v[i], "host-key-scan");
                    sv_free(&found_addrs);
                    goto done;
                }
            }
            sv_free(&found_addrs);
        }
        {
            StrVec neigh = neighbor_addresses(a, iface);
            size_t i;
            for (i = 0; i < neigh.n; i++) {
                char *hit = probe(neigh.v[i], a->port, a->timeout, iface);
                if (hit) {
                    const char *src =
                        (a->have_mac && scan_enabled) ? "scan" : "neighbour";
                    result = make_found(a, iface, hit, src);
                    free(hit);
                    sv_free(&neigh);
                    goto done;
                }
            }
            sv_free(&neigh);
        }
    }
done:
    if (result) {
        /* done */
    } else if (a->have_mac) {
        snprintf(errbuf, errcap,
                 "pc_resolve: no host with MAC %s answered on port %d (%s); "
                 "set WC3_PC_HOST, WC3_IDEAPAD_HOST or --host explicitly",
                 a->mac, a->port, iface);
    } else {
        snprintf(errbuf, errcap,
                 "pc_resolve: no host named %s or cached address answered on "
                 "port %d (%s); set WC3_PC_HOST, WC3_IDEAPAD_HOST or --host "
                 "explicitly",
                 a->name, a->port, iface);
    }
    keymap_free(&keys);
    free(mac_derived);
    free(iface);
    return result;
}

static void print_usage(FILE *fp)
{
    fprintf(fp,
            "usage: pc_resolve [--mac MAC] [--iface IFACE] [--host HOST]\n"
            "                  [--ipv6 ADDR] [--ipv4 ADDR] [--name NAME]\n"
            "                  [--host-key-alias ALIAS] [--cache FILE]\n"
            "                  [--port PORT] [--timeout SEC] [--scan auto|never|always]\n"
            "                  [--json]\n");
}

typedef struct {
    int set;
    char *value;
} OptVal;

static const char *opt_value(const OptVal *o)
{
    return o->set ? o->value : NULL;
}

static void opt_set(OptVal *o, const char *v)
{
    free(o->value);
    o->value = xstrdup(v ? v : "");
    o->set = 1;
}

int main(int argc, char **argv)
{
    OptVal mac = {0}, iface = {0}, host = {0}, ipv6 = {0}, ipv4 = {0};
    OptVal name = {0}, hka = {0}, cache = {0}, port_opt = {0};
    OptVal timeout_opt = {0}, scan_opt = {0};
    int json_out = 0;
    int i;
    long long port_ll = 22;
    double timeout_val = 2.0;
    const char *scan_val;
    ResolveResult *result;
    char errbuf[2048];
    ResolveArgs ra;

    wc3_net_startup();

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *eq;
        const char *val = NULL;
        char optname[64];
        if (strcmp(arg, "--json") == 0) {
            json_out = 1;
            continue;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strncmp(arg, "--", 2) != 0) {
            fprintf(stderr,
                    "pc_resolve: error: unrecognized arguments: %s\n", arg);
            return 2;
        }
        eq = strchr(arg, '=');
        if (eq) {
            size_t n = (size_t)(eq - arg);
            if (n >= sizeof optname) n = sizeof optname - 1;
            memcpy(optname, arg, n);
            optname[n] = 0;
            val = eq + 1;
        } else {
            strncpy(optname, arg, sizeof optname - 1);
            optname[sizeof optname - 1] = 0;
        }
#define NEED_VALUE()                                                          \
    do {                                                                      \
        if (!val) {                                                           \
            if (i + 1 >= argc) {                                              \
                fprintf(stderr,                                               \
                        "pc_resolve: error: argument %s expected one argument\n", \
                        optname);                                             \
                return 2;                                                     \
            }                                                                 \
            val = argv[++i];                                                  \
        }                                                                     \
    } while (0)
        if (strcmp(optname, "--mac") == 0) {
            NEED_VALUE();
            opt_set(&mac, val);
        } else if (strcmp(optname, "--iface") == 0) {
            NEED_VALUE();
            opt_set(&iface, val);
        } else if (strcmp(optname, "--host") == 0) {
            NEED_VALUE();
            opt_set(&host, val);
        } else if (strcmp(optname, "--ipv6") == 0) {
            NEED_VALUE();
            opt_set(&ipv6, val);
        } else if (strcmp(optname, "--ipv4") == 0) {
            NEED_VALUE();
            opt_set(&ipv4, val);
        } else if (strcmp(optname, "--name") == 0) {
            NEED_VALUE();
            opt_set(&name, val);
        } else if (strcmp(optname, "--host-key-alias") == 0) {
            NEED_VALUE();
            opt_set(&hka, val);
        } else if (strcmp(optname, "--cache") == 0) {
            NEED_VALUE();
            opt_set(&cache, val);
        } else if (strcmp(optname, "--port") == 0) {
            NEED_VALUE();
            opt_set(&port_opt, val);
        } else if (strcmp(optname, "--timeout") == 0) {
            NEED_VALUE();
            opt_set(&timeout_opt, val);
        } else if (strcmp(optname, "--scan") == 0) {
            NEED_VALUE();
            if (strcmp(val, "auto") != 0 && strcmp(val, "never") != 0 &&
                strcmp(val, "always") != 0) {
                fprintf(stderr,
                        "pc_resolve: error: argument --scan: invalid choice: "
                        "'%s' (choose from 'auto', 'never', 'always')\n",
                        val);
                return 2;
            }
            opt_set(&scan_opt, val);
        } else {
            fprintf(stderr,
                    "pc_resolve: error: unrecognized arguments: %s\n", arg);
            return 2;
        }
#undef NEED_VALUE
    }
    if (!name.set) {
        const char *envname = wc3_env("WC3_PC_NAME", "ideacentre");
        opt_set(&name, envname);
    }
    {
        const char *nm = name.value ? name.value : "";
        if (!mac.set) {
            const char *envmac = wc3_env("WC3_PC_MAC", NULL);
            if (!envmac) {
                char *lower = lower_dup(nm);
                if (strcmp(lower, "ideapad") == 0)
                    envmac = DEFAULT_IDEAPAD_MAC;
                else
                    envmac = DEFAULT_MAC;
                free(lower);
            }
            opt_set(&mac, envmac);
        }
        if (!iface.set) {
            const char *v = wc3_env("WC3_PC_IFACE", NULL);
            if (v) opt_set(&iface, v);
        }
        if (!host.set) {
            const char *v = wc3_env("WC3_PC_HOST", NULL);
            if (v) opt_set(&host, v);
        }
        if (!ipv6.set) {
            const char *v = wc3_env("WC3_PC_IPV6", NULL);
            if (v) opt_set(&ipv6, v);
        }
        if (!ipv4.set) {
            const char *v = wc3_env("WC3_PC_IPV4", NULL);
            if (v) opt_set(&ipv4, v);
        }
        if (!cache.set) {
            const char *v = wc3_env("WC3_PC_CACHE", NULL);
            if (v) opt_set(&cache, v);
        }
        if (!port_opt.set) {
            const char *v = wc3_env("WC3_PC_SSH_PORT", "22");
            if (!py_int(v, &port_ll)) {
                fprintf(stderr, "pc_resolve: invalid port: %s\n", v);
                return 1;
            }
        } else {
            if (!py_int(port_opt.value, &port_ll)) {
                fprintf(stderr,
                        "pc_resolve: error: argument --port: invalid int "
                        "value: '%s'\n",
                        port_opt.value);
                return 2;
            }
        }
        if (timeout_opt.set) {
            if (!py_float(timeout_opt.value, &timeout_val)) {
                fprintf(stderr,
                        "pc_resolve: error: argument --timeout: invalid float "
                        "value: '%s'\n",
                        timeout_opt.value);
                return 2;
            }
        }
        scan_val = scan_opt.set ? scan_opt.value
                                : wc3_env("WC3_PC_SCAN", "auto");
        if (!hka.set) {
            const char *v = wc3_env("WC3_PC_HOST_KEY_ALIAS", NULL);
            if (v) opt_set(&hka, v);
        }
        if (!hka.set) {
            char *lower = lower_dup(nm);
            opt_set(&hka, strcmp(lower, "ideapad") == 0 ? "wc3-ideapad"
                                                         : "wc3-pc");
            free(lower);
        }
        {
            char *lower = lower_dup(nm);
            if (strcmp(lower, "ideapad") == 0) {
                if (!iface.set || !iface.value || !*iface.value) {
                    const char *v = wc3_env("WC3_IDEAPAD_IFACE", NULL);
                    if (v) opt_set(&iface, v);
                }
                if (!host.set || !host.value || !*host.value) {
                    const char *v = wc3_env("WC3_IDEAPAD_HOST", NULL);
                    if (v) opt_set(&host, v);
                }
                if (!ipv6.set || !ipv6.value || !*ipv6.value) {
                    const char *v = wc3_env("WC3_IDEAPAD_IPV6", NULL);
                    if (v) opt_set(&ipv6, v);
                }
                if (!ipv4.set || !ipv4.value || !*ipv4.value) {
                    const char *v = wc3_env("WC3_IDEAPAD_IPV4", NULL);
                    if (v) opt_set(&ipv4, v);
                }
            }
            free(lower);
        }
    }
    memset(&ra, 0, sizeof ra);
    ra.mac_raw = opt_value(&mac);
    if (ra.mac_raw && *ra.mac_raw) {
        if (!norm_mac_into(ra.mac_raw, ra.mac)) {
            fprintf(stderr, "pc_resolve: invalid MAC address: %s\n",
                    ra.mac_raw);
            return 1;
        }
        ra.have_mac = 1;
    }
    ra.iface = opt_value(&iface);
    ra.host = opt_value(&host);
    ra.ipv6 = opt_value(&ipv6);
    ra.ipv4 = opt_value(&ipv4);
    ra.name = opt_value(&name);
    ra.host_key_alias = opt_value(&hka);
    ra.cache = opt_value(&cache);
    ra.port = (int)port_ll;
    ra.timeout = timeout_val;
    ra.scan = scan_val;
    result = resolve_target(&ra, errbuf, sizeof errbuf);
    if (!result) {
        fprintf(stderr, "%s\n", errbuf);
        return 1;
    }
    if (json_out) {
        char *ja = wc3_json_quote_ascii_dup(result->address,
                                            strlen(result->address));
        char *ji = wc3_json_quote_ascii_dup(result->iface,
                                            strlen(result->iface));
        char *jm = wc3_json_quote_ascii_dup(result->mac,
                                            strlen(result->mac));
        char *js = wc3_json_quote_ascii_dup(result->source,
                                            strlen(result->source));
        printf("{\"address\": %s, \"family\": \"%s\", \"iface\": %s, "
               "\"mac\": %s, \"source\": %s}\n",
               ja, strchr(result->address, ':') ? "ipv6" : "ipv4", ji, jm, js);
        free(ja);
        free(ji);
        free(jm);
        free(js);
    } else {
        printf("%s\n", result->address);
    }
    free(result->address);
    free(result->iface);
    free(result->mac);
    free(result);
    return 0;
}

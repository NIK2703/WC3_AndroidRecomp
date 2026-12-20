/* Minimal TCP probe/bind helpers for the host distribution tools. */
#include "net_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int wc3_socklen_t;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef socklen_t wc3_socklen_t;
#endif

#if defined(_WIN32)
static int wc3_net_ready;
void wc3_net_startup(void)
{
    if (!wc3_net_ready) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) wc3_net_ready = 1;
    }
}
#else
void wc3_net_startup(void) {}
#endif

static int parse_zone(const char *zone)
{
    char *end = NULL;
    long v;
    if (!zone || !*zone) return 0;
    v = strtol(zone, &end, 10);
    if (end && end != zone && *end == 0 && v >= 0) return (int)v;
#if !defined(_WIN32)
    {
        unsigned int idx = if_nametoindex(zone);
        if (idx != 0) return (int)idx;
    }
#endif
    return 0;
}

static int parse_address(const char *candidate, int port,
                         struct sockaddr_storage *ss, wc3_socklen_t *slen)
{
    char buf[512];
    char *zone;
    memset(ss, 0, sizeof *ss);
    if (!candidate || strlen(candidate) >= sizeof buf) return -1;
    strcpy(buf, candidate);
    zone = strchr(buf, '%');
    if (zone) *zone++ = 0;
    if (strchr(buf, ':')) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6;
        s6->sin6_port = htons((unsigned short)port);
        if (inet_pton(AF_INET6, buf, &s6->sin6_addr) != 1) return -1;
        s6->sin6_scope_id = zone ? (unsigned int)parse_zone(zone) : 0;
        *slen = (wc3_socklen_t)sizeof *s6;
        return 0;
    } else {
        struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
        s4->sin_family = AF_INET;
        s4->sin_port = htons((unsigned short)port);
        if (inet_pton(AF_INET, buf, &s4->sin_addr) != 1) return -1;
        *slen = (wc3_socklen_t)sizeof *s4;
        return 0;
    }
}

int wc3_net_probe_addr(const char *candidate, int port, double timeout_sec)
{
    struct sockaddr_storage ss;
    wc3_socklen_t slen = 0;
    int ok = 0;
#if defined(_WIN32)
    SOCKET fd;
#else
    int fd;
#endif
    if (parse_address(candidate, port, &ss, &slen) != 0) return 0;
    wc3_net_startup();
#if defined(_WIN32)
    if (!wc3_net_ready) return 0;
    fd = socket(ss.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return 0;
    {
        u_long nb = 1;
        ioctlsocket(fd, FIONBIO, &nb);
    }
    {
        int r = connect(fd, (struct sockaddr *)&ss, slen);
        if (r == 0) {
            ok = 1;
        } else {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS ||
                e == WSAEALREADY) {
                fd_set wfds;
                struct timeval tv;
                double t = timeout_sec > 0 ? timeout_sec : 0;
                int s;
                FD_ZERO(&wfds);
                FD_SET(fd, &wfds);
                tv.tv_sec = (long)t;
                tv.tv_usec = (long)((t - (double)tv.tv_sec) * 1000000.0);
                if (tv.tv_usec < 0) tv.tv_usec = 0;
                s = select(0, NULL, &wfds, NULL, &tv);
                if (s > 0 && FD_ISSET(fd, &wfds)) {
                    int err = 0, el = (int)sizeof err;
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                   (char *)&err, &el) == 0 && err == 0)
                        ok = 1;
                }
            }
        }
    }
    closesocket(fd);
#else
    fd = socket(ss.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    {
        int r = connect(fd, (struct sockaddr *)&ss, slen);
        if (r == 0) {
            ok = 1;
        } else if (errno == EINPROGRESS || errno == EINTR) {
            struct pollfd pfd;
            int ms = timeout_sec > 0 ? (int)(timeout_sec * 1000.0 + 0.999) : 0;
            int pr;
            if (ms < 1 && timeout_sec > 0) ms = 1;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            do {
                pr = poll(&pfd, 1, ms);
            } while (pr < 0 && errno == EINTR);
            if (pr > 0) {
                int err = 0;
                socklen_t el = sizeof err;
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 &&
                    err == 0)
                    ok = 1;
            }
        }
    }
    close(fd);
#endif
    return ok;
}

int wc3_net_probe_loopback(int port, double timeout_sec)
{
    return wc3_net_probe_addr("127.0.0.1", port, timeout_sec);
}

int wc3_net_free_loopback_port(int *port_out)
{
    int result = -1;
#if defined(_WIN32)
    SOCKET fd;
#else
    int fd;
#endif
    wc3_net_startup();
#if defined(_WIN32)
    if (!wc3_net_ready) return -1;
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return -1;
#else
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
#endif
    {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        if (bind(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
            wc3_socklen_t slen = (wc3_socklen_t)sizeof sa;
            if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
                int p = (int)ntohs(sa.sin_port);
                if (p > 0 && p <= 65535) {
                    if (port_out) *port_out = p;
                    result = 0;
                }
            }
        }
    }
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
    return result;
}

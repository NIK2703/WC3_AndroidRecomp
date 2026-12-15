/*
 * ws2_32_hle.c - winsock 1/2 guest surface for Warcraft III 1.27.
 *
 * The as-built winsock table only knew WSAStartup, htons/ntohs and the
 * htonl/ntohl helpers.  game.dll imports the real socket calls by WS2_32
 * ordinal and war3.exe imports WSOCK32 by ordinal; the as-built loader turns
 * an unresolved ordinal into a guessed-arity stub, which corrupts the guest
 * stack on the first call.  This module binds the exact arity before the
 * import walk and adds named rows for the three named WS2_32 imports
 * (WSAIoctl, getaddrinfo, freeaddrinfo).
 *
 * It also owns the two synthetic modules the 1.27 network layer loads at
 * runtime.  Windows has ws2_32.dll and mswsock.dll in System32; the Android
 * process has neither, so LoadLibraryA is chained here and returns a stable
 * pseudo-HMODULE.  GetProcAddress then resolves through the same registry.
 */
#include "ws2_32_hle.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "platform.h"
#include "wc3_debug.h"

#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
#include "ws2_32_debug_dump.h"
#endif
#include "ws2_32_core.h"
static int address_argument(CPU *c, unsigned addr_index, unsigned len_index,
                            uint32_t *addr, uint32_t *len)
{
    *addr = wc3_legacy_arg32(c, addr_index);
    *len = wc3_legacy_arg32(c, len_index);
    if (!*addr || *len < WSA_SOCKADDR_IN_SIZE || *len > WC3_NET_ADDR_MAX)
        return 0;
    return wc3_legacy_guest_ok(*addr, *len) ? 1 : 0;
}

static void h_bind(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t addr, len;
    if (!address_argument(c, 1, 2, &addr, &len)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    int r = g_net->bind(g_net->ctx, host, (const void *)(uintptr_t)guest_host_ptr(addr), len);
    if (r < 0) {
        c->eax = fail_net(r);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_NET
    uint32_t ip = 0;
    uint16_t port = 0;
    char text[32] = "?";
    if (read_sockaddr_in(addr, len, &ip, &port)) format_ipv4(ip, text, sizeof text);
    fprintf(stderr, "[net] bind %s:%u ok\n", text, (unsigned)bswap16(port));
#endif
    c->eax = 0;
}

static void h_connect(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t addr, len;
    if (!address_argument(c, 1, 2, &addr, &len)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    int r = g_net->connect(g_net->ctx, host,
                           (const void *)(uintptr_t)guest_host_ptr(addr), len);
#if WC3_DEBUG && WC3_DEBUG_NET
    uint32_t ip = 0;
    uint16_t port = 0;
    char text[32] = "?";
    if (read_sockaddr_in(addr, len, &ip, &port))
        format_ipv4(ip, text, sizeof text);
    const char *status = r < 0 ? "failed" : "ok";
    if (r == -WC3_NET_ERR_INPROGRESS) status = "pending";
    fprintf(stderr, "[net] connect %s:%u -> %s (%d)\n", text,
            (unsigned)bswap16(port), status, r);
    ws2_trace_note(wc3_legacy_arg32(c, 0), "connect", (uint32_t)(r < 0),
                   (uint32_t)r);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    uint32_t bnet_ip = 0;
    uint16_t bnet_port = 0;
    char bnet_text[32] = "?";
    if (read_sockaddr_in(addr, len, &bnet_ip, &bnet_port))
        format_ipv4(bnet_ip, bnet_text, sizeof bnet_text);
    const char *bnet_status = r < 0 ? "failed" : "ok";
    if (r == -WC3_NET_ERR_INPROGRESS) bnet_status = "pending";
    fprintf(stderr, "[bnet] connect %s:%u -> %s (%d)\n", bnet_text,
            (unsigned)bswap16(bnet_port), bnet_status, r);
#endif
    if (r == -WC3_NET_ERR_INPROGRESS) {
        /* A nonblocking Winsock connect returns WSAEWOULDBLOCK, not
         * WSAEINPROGRESS.  Warcraft treats the latter as a hard join
         * failure and closes the socket before the connection can finish. */
        c->eax = fail_wsa(WSAEWOULDBLOCK);
        return;
    }
    c->eax = r < 0 ? fail_net(r) : 0;
}

static void h_listen(CPU *c)
{
    Wc3NetSocket host = 0;
    uint32_t handle = wc3_legacy_arg32(c, 0);
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    int backlog = (int)wc3_legacy_arg32(c, 1);
    int r = g_net->listen(g_net->ctx, host, backlog);
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] listen handle=%08X backlog=%d -> %s\n",
            (unsigned)handle, backlog, r < 0 ? "failed" : "ok");
    ws2_trace_note(handle, "listen", (uint32_t)backlog, (uint32_t)(r < 0));
#endif
    if (r >= 0 && backlog == 0) {
        /* Warcraft parks the listener with listen(..., 0) when a join fails
         * and later creates a fresh accept pool.  Pending AcceptEx calls
         * belong to the old pool and must not consume the new pool's slots. */
        accept_cancel_listener(handle);
    }
    c->eax = r < 0 ? fail_net(r) : 0;
}

static void h_accept(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t addr = wc3_legacy_arg32(c, 1);
    uint32_t len_ptr = wc3_legacy_arg32(c, 2);
    if ((addr && !len_ptr) || (!addr && len_ptr)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t len = 0;
    uint32_t capacity = 0;
    if (len_ptr) {
        if (!guest_read(len_ptr, &len, 4u) ||
            len < WSA_SOCKADDR_IN_SIZE || len > WC3_NET_ADDR_MAX ||
            !wc3_legacy_guest_ok(addr, len)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        capacity = len;
    }

    Wc3NetSocket accepted = 0;
    int r = g_net->accept(g_net->ctx, host, &accepted,
                          addr ? (void *)(uintptr_t)guest_host_ptr(addr) : NULL,
                          len_ptr ? &len : NULL);
    if (r < 0) {
        c->eax = fail_net(r);
        return;
    }
    if (len > capacity) len = capacity;
    uint32_t guest = 0;
    if (!socket_alloc(accepted, &guest)) {
        (void)g_net->close(g_net->ctx, accepted);
        c->eax = fail_wsa(WSAENOBUFS);
        return;
    }
    if (len_ptr) guest_write(len_ptr, &len, 4u);
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] accept listener=%08X -> %08X\n",
            (unsigned)wc3_legacy_arg32(c, 0), (unsigned)guest);
    ws2_trace_note(guest, "accept", wc3_legacy_arg32(c, 0), 0u);
#endif
    c->eax = guest;
}

static void h_getpeername(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t addr = wc3_legacy_arg32(c, 1);
    uint32_t len_ptr = wc3_legacy_arg32(c, 2);
    if (!addr || !len_ptr) { c->eax = fail_wsa(WSAEFAULT); return; }
    uint32_t len = 0;
    if (!guest_read(len_ptr, &len, 4u) ||
        len < WSA_SOCKADDR_IN_SIZE || len > WC3_NET_ADDR_MAX ||
        !wc3_legacy_guest_ok(addr, len)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t capacity = len;
    int r = g_net->getpeername(g_net->ctx, host,
                               (void *)(uintptr_t)guest_host_ptr(addr), &len);
    if (r < 0) { c->eax = fail_net(r); return; }
    if (len > capacity) len = capacity;
    guest_write(len_ptr, &len, 4u);
    c->eax = 0;
}

static void h_getsockname(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t addr = wc3_legacy_arg32(c, 1);
    uint32_t len_ptr = wc3_legacy_arg32(c, 2);
    if (!addr || !len_ptr) { c->eax = fail_wsa(WSAEFAULT); return; }
    uint32_t len = 0;
    if (!guest_read(len_ptr, &len, 4u) ||
        len < WSA_SOCKADDR_IN_SIZE || len > WC3_NET_ADDR_MAX ||
        !wc3_legacy_guest_ok(addr, len)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t capacity = len;
    int r = g_net->getsockname(g_net->ctx, host,
                               (void *)(uintptr_t)guest_host_ptr(addr), &len);
    if (r < 0) { c->eax = fail_net(r); return; }
    if (len > capacity) len = capacity;
    guest_write(len_ptr, &len, 4u);
    c->eax = 0;
}

static void h_send(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t buf = wc3_legacy_arg32(c, 1);
    uint32_t len = wc3_legacy_arg32(c, 2);
    int flags = 0;
    if (!map_send_flags(wc3_legacy_arg32(c, 3), &flags)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    if (len && (!buf || !wc3_legacy_guest_ok(buf, len))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t sent = 0;
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    debug_dump_packet("send", wc3_legacy_arg32(c, 0),
                      (const void *)(uintptr_t)guest_host_ptr(buf), len);
#if WC3_DEBUG_NET
    ws2_trace_chain("send", wc3_legacy_arg32(c, 0), c, len, 0u);
#endif
#endif
    int r = g_net->send(g_net->ctx, host,
                        (const void *)(uintptr_t)guest_host_ptr(buf), len, flags, &sent);
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_SEND,
                   r < 0 ? (int32_t)net_error_result(r) : (int32_t)sent,
                   len, (uint32_t)sent);
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    fprintf(stderr, "[" WC3_PACKET_TAG "] send handle=%08X len=%u -> "
            "%s (%d) last=%d\n",
            (unsigned)wc3_legacy_arg32(c, 0), (unsigned)len,
            r < 0 ? "failed" : "ok", r,
            r < 0 ? net_error_result(r) : 0);
#endif
    c->eax = r < 0 ? fail_net(r) : sent;
}

static void h_recv(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t buf = wc3_legacy_arg32(c, 1);
    uint32_t len = wc3_legacy_arg32(c, 2);
    int flags = 0;
    if (!map_recv_flags(wc3_legacy_arg32(c, 3), 0, &flags)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    if (len && (!buf || !wc3_legacy_guest_ok(buf, len))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t received = 0;
    int r = g_net->recv(g_net->ctx, host, (void *)(uintptr_t)guest_host_ptr(buf), len,
                        flags, &received);
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_RECV,
                   r < 0 ? (int32_t)net_error_result(r) : (int32_t)received,
                   len, (uint32_t)received);
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    fprintf(stderr, "[" WC3_PACKET_TAG "] recv handle=%08X len=%u -> "
            "%s (%d) last=%d\n",
            (unsigned)wc3_legacy_arg32(c, 0), (unsigned)received,
            r < 0 ? "failed" : "ok", r,
            r < 0 ? net_error_result(r) : 0);
    if (r >= 0 && received) {
        if (received > len) received = len;
        debug_dump_packet("recv", wc3_legacy_arg32(c, 0),
                          (const void *)(uintptr_t)guest_host_ptr(buf), received);
    }
#if WC3_DEBUG_NET
    else if (r >= 0 && len) {
        /* Successful zero-byte read on a non-empty buffer: the peer sent FIN. */
        ws2_trace_peer_close(wc3_legacy_arg32(c, 0), len);
    }
    ws2_trace_chain("recv", wc3_legacy_arg32(c, 0), c, received, 0u);
#endif
#endif
    c->eax = r < 0 ? fail_net(r) : received;
}

static void h_sendto(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t buf = wc3_legacy_arg32(c, 1);
    uint32_t len = wc3_legacy_arg32(c, 2);
    int flags = 0;
    if (!map_send_flags(wc3_legacy_arg32(c, 3), &flags)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    uint32_t addr = wc3_legacy_arg32(c, 4);
    uint32_t addr_len = wc3_legacy_arg32(c, 5);
    if ((len && (!buf || !wc3_legacy_guest_ok(buf, len))) ||
        !addr || addr_len < WSA_SOCKADDR_IN_SIZE || addr_len > WC3_NET_ADDR_MAX ||
        !wc3_legacy_guest_ok(addr, addr_len)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t sent = 0;
    int r = g_net->sendto(g_net->ctx, host, (const void *)(uintptr_t)guest_host_ptr(buf),
                          len, flags, (const void *)(uintptr_t)guest_host_ptr(addr),
                          addr_len, &sent);
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_SENDTO,
                   r < 0 ? (int32_t)net_error_result(r) : (int32_t)sent,
                   len, (uint32_t)sent);
#if WC3_DEBUG && WC3_DEBUG_NET
    uint32_t ip = 0;
    uint16_t port = 0;
    char text[32] = "?";
    if (read_sockaddr_in(addr, addr_len, &ip, &port))
        format_ipv4(ip, text, sizeof text);
    fprintf(stderr, "[net] sendto handle=%08X %s:%u len=%u -> %s (%d)\n",
            (unsigned)wc3_legacy_arg32(c, 0), text, (unsigned)bswap16(port),
            (unsigned)len, r < 0 ? "failed" : "ok", r);
#endif
    c->eax = r < 0 ? fail_net(r) : sent;
}

static void h_recvfrom(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t buf = wc3_legacy_arg32(c, 1);
    uint32_t len = wc3_legacy_arg32(c, 2);
    int flags = 0;
    if (!map_recv_flags(wc3_legacy_arg32(c, 3), 0, &flags)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    uint32_t addr = wc3_legacy_arg32(c, 4);
    uint32_t addr_len_ptr = wc3_legacy_arg32(c, 5);
    if (len && (!buf || !wc3_legacy_guest_ok(buf, len))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    if ((addr && !addr_len_ptr) || (!addr && addr_len_ptr)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t addr_len = 0;
    uint32_t addr_capacity = 0;
    if (addr_len_ptr) {
        if (!guest_read(addr_len_ptr, &addr_len, 4u) ||
            addr_len > WC3_NET_ADDR_MAX ||
            (addr && !wc3_legacy_guest_ok(addr, addr_len))) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        addr_capacity = addr_len;
    }
    uint32_t received = 0;
    int r = g_net->recvfrom(g_net->ctx, host, (void *)(uintptr_t)guest_host_ptr(buf), len,
                            flags, addr ? (void *)(uintptr_t)guest_host_ptr(addr) : NULL,
                            addr_len_ptr ? &addr_len : NULL, &received);
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_RECVFROM,
                   r < 0 ? (int32_t)net_error_result(r) : (int32_t)received,
                   len, (uint32_t)received);
#if WC3_DEBUG && WC3_DEBUG_NET
    uint32_t ip = 0;
    uint16_t port = 0;
    char text[32] = "?";
    if (r >= 0 && addr && addr_len_ptr &&
        read_sockaddr_in(addr, addr_len, &ip, &port))
        format_ipv4(ip, text, sizeof text);
    fprintf(stderr, "[net] recvfrom handle=%08X %s:%u len=%u -> %s (%d)\n",
            (unsigned)wc3_legacy_arg32(c, 0), text, (unsigned)bswap16(port),
            (unsigned)received, r < 0 ? "failed" : "ok", r);
#endif
    if (r < 0) { c->eax = fail_net(r); return; }
    if (addr_len_ptr) {
        if (addr_len > addr_capacity) addr_len = addr_capacity;
        guest_write(addr_len_ptr, &addr_len, 4u);
    }
    c->eax = received;
}

static void h_shutdown(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    int r = g_net->shutdown(g_net->ctx, host, (int)wc3_legacy_arg32(c, 1));
    c->eax = r < 0 ? fail_net(r) : 0;
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_SHUTDOWN,
                   r < 0 ? (int32_t)net_error_result(r) : 0,
                   wc3_legacy_arg32(c, 1), 0u);
#if WC3_DEBUG && WC3_DEBUG_NET
    /* A deliberate shutdown(SD_SEND) is how a graceful exit starts; it has to
     * show up in the timeline before the FIN does. */
    ws2_trace_note(wc3_legacy_arg32(c, 0), "shutdown",
                   (uint32_t)wc3_legacy_arg32(c, 1), (uint32_t)(r < 0));
    ws2_trace_chain("shutdown", wc3_legacy_arg32(c, 0), c,
                    (uint32_t)wc3_legacy_arg32(c, 1), (uint32_t)(r < 0));
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] shutdown h=%08X how=%u -> %s (%d)\n",
            (unsigned)wc3_legacy_arg32(c, 0),
            (unsigned)wc3_legacy_arg32(c, 1),
            r < 0 ? "failed" : "ok", r);
#endif
}

/* ------------------------------------------------------------------ */
/* options, ioctls and select                                          */
/* ------------------------------------------------------------------ */

static int map_socket_option(uint32_t level, uint32_t option, int *mapped,
                             int *dont_linger)
{
    *dont_linger = 0;
    if (level == WSA_SOL_SOCKET) {
        switch (option) {
        case WSA_SO_REUSEADDR: *mapped = WC3_NET_OPT_REUSEADDR; return 1;
        case WSA_SO_KEEPALIVE: *mapped = WC3_NET_OPT_KEEPALIVE; return 1;
        case WSA_SO_DONTROUTE: *mapped = WC3_NET_OPT_DONTROUTE; return 1;
        case WSA_SO_BROADCAST: *mapped = WC3_NET_OPT_BROADCAST; return 1;
        case WSA_SO_LINGER: *mapped = WC3_NET_OPT_LINGER; return 1;
        case WSA_SO_OOBINLINE: *mapped = WC3_NET_OPT_OOBINLINE; return 1;
        case WSA_SO_SNDBUF: *mapped = WC3_NET_OPT_SNDBUF; return 1;
        case WSA_SO_RCVBUF: *mapped = WC3_NET_OPT_RCVBUF; return 1;
        case WSA_SO_SNDTIMEO: *mapped = WC3_NET_OPT_SNDTIMEO_MS; return 1;
        case WSA_SO_RCVTIMEO: *mapped = WC3_NET_OPT_RCVTIMEO_MS; return 1;
        case WSA_SO_ERROR: *mapped = WC3_NET_OPT_ERROR; return 1;
        case WSA_SO_TYPE: *mapped = WC3_NET_OPT_TYPE; return 1;
        case WSA_SO_EXCLUSIVEADDRUSE:
            *mapped = WC3_NET_OPT_EXCLUSIVEADDRUSE;
            return 1;
        case WSA_SO_DONTLINGER:
            *mapped = WC3_NET_OPT_LINGER;
            *dont_linger = 1;
            return 1;
        default: return 0;
        }
    }
    if (level == WSA_IPPROTO_TCP && option == WSA_TCP_NODELAY) {
        *mapped = WC3_NET_OPT_TCP_NODELAY;
        return 1;
    }
    return 0;
}

static void h_setsockopt(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t level = wc3_legacy_arg32(c, 1);
    uint32_t option = wc3_legacy_arg32(c, 2);
    uint32_t value = wc3_legacy_arg32(c, 3);
    uint32_t length = wc3_legacy_arg32(c, 4);
    if (level == WSA_SOL_SOCKET && option == WSA_SO_UPDATE_ACCEPT_CONTEXT) {
        if (!value || length < 4u || !wc3_legacy_guest_ok(value, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        uint32_t listener = wc3_legacy_rd32g(value);
        uint32_t expected = socket_accept_context(handle);
        if (!expected || expected != listener) {
            c->eax = fail_wsa(WSAEINVAL);
            return;
        }
        /* The accepted host socket already came from this listener, so its
         * accept context is correct.  No host setsockopt exists for it. */
        c->eax = 0;
        return;
    }
    int mapped, dont_linger;
    if (!map_socket_option(level, option, &mapped, &dont_linger)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    if (!value || length > WSA_IOCTL_MAX ||
        (length && !wc3_legacy_guest_ok(value, length))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint8_t linger[4] = { 0, 0, 0, 0 };
    const void *data = (const void *)(uintptr_t)guest_host_ptr(value);
    uint32_t data_len = length;
    if (dont_linger) {
        /* SO_DONTLINGER is the inverse of SO_LINGER: a nonzero BOOL disables
         * lingering.  Convert it to the two-field LINGER form the platform
         * table accepts instead of always clearing the option. */
        uint32_t disable = 0;
        if (length < 4u || !guest_read(value, &disable, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        linger[0] = disable ? 0u : 1u;
        data = linger;
        data_len = 4u;
    }
    int r = g_net->setsockopt(g_net->ctx, host, mapped, data, data_len);
    c->eax = r < 0 ? fail_net(r) : 0;
    WS2_TRACE_CALL(c, handle, WS2_CALL_SETSOCKOPT,
                   r < 0 ? (int32_t)net_error_result(r) : 0,
                   option, data_len);
}

static void h_getsockopt(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t level = wc3_legacy_arg32(c, 1);
    uint32_t option = wc3_legacy_arg32(c, 2);
    uint32_t value = wc3_legacy_arg32(c, 3);
    uint32_t len_ptr = wc3_legacy_arg32(c, 4);
    int mapped, dont_linger;
    if (!map_socket_option(level, option, &mapped, &dont_linger)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    uint32_t capacity = 0;
    if (!value || !len_ptr || !guest_read(len_ptr, &capacity, 4u)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    if (capacity > WSA_IOCTL_MAX) capacity = WSA_IOCTL_MAX;
    if (capacity < 4u || !wc3_legacy_guest_ok(value, capacity)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }

    uint32_t length = capacity;
    int r;
    if (dont_linger) {
        uint8_t raw[4] = { 0, 0, 0, 0 };
        length = 4u;
        r = g_net->getsockopt(g_net->ctx, host, WC3_NET_OPT_LINGER,
                              raw, &length);
        if (r >= 0) {
            uint32_t off = raw[0] ? 0u : 1u;
            uint32_t out_len = 4u;
            guest_write(value, &off, 4u);
            guest_write(len_ptr, &out_len, 4u);
            c->eax = 0;
            return;
        }
    } else {
        r = g_net->getsockopt(g_net->ctx, host, mapped,
                              (void *)(uintptr_t)guest_host_ptr(value), &length);
    }
    if (r < 0) { c->eax = fail_net(r); return; }
    if (length > capacity) length = capacity;
    if (mapped == WC3_NET_OPT_ERROR && length >= 4u) {
        uint32_t code = 0;
        if (guest_read(value, &code, 4u)) {
            uint32_t wsa = (uint32_t)net_error_result(-(int)code);
            (void)guest_write(value, &wsa, 4u);
            WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_GETSOCKOPT,
                           (int32_t)wsa, option, 0u);
        }
    }
    guest_write(len_ptr, &length, 4u);
    c->eax = 0;
}

static void h_ioctlsocket(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t command = wc3_legacy_arg32(c, 1);
    uint32_t argp = wc3_legacy_arg32(c, 2);
    if (!argp || !wc3_legacy_guest_ok(argp, 4u)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    if (command == WSA_FIONBIO) {
        uint32_t enable = wc3_legacy_rd32g(argp);
        int r = g_net->set_nonblocking(g_net->ctx, host, enable ? 1 : 0);
        c->eax = r < 0 ? fail_net(r) : 0;
        return;
    }
    if (command == WSA_FIONREAD) {
        uint32_t bytes = 0;
        int r = g_net->bytes_available(g_net->ctx, host, &bytes);
        if (r < 0) { c->eax = fail_net(r); return; }
        wc3_legacy_wr32g(argp, bytes);
        WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_IOCTLSOCKET,
                       (int32_t)bytes, command, 0u);
        c->eax = 0;
        return;
    }
    if (command == WSA_SIOCATMARK) {
        int mark = 0;
        int r = g_net->at_mark(g_net->ctx, host, &mark);
        if (r < 0) { c->eax = fail_net(r); return; }
        wc3_legacy_wr32g(argp, mark ? 1u : 0u);
        c->eax = 0;
        return;
    }
    c->eax = fail_wsa(WSAEINVAL);
}

static int fdset_from_guest(uint32_t guest, Wc3NetFdSet *out,
                            uint32_t *handles, int *present)
{
    *present = 0;
    if (!guest) return 0;
    uint32_t count = 0;
    if (!guest_read(guest, &count, 4u) || count > WSA_FD_SETSIZE ||
        !wc3_legacy_guest_ok(guest, 4u + count * 4u))
        return WSAEFAULT;
    out->count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t handle = wc3_legacy_rd32g(guest + 4u + i * 4u);
        Wc3NetSocket host = 0;
        if (!socket_lookup(handle, &host)) return WSAENOTSOCK;
        out->fd[i] = host;
        handles[i] = handle;
    }
    *present = 1;
    return 0;
}

/* select() needs the original guest handles to translate the ready host
 * values back.  Keep a small parallel snapshot per set. */
typedef struct WsaSelectSet {
    Wc3NetFdSet host;
    uint32_t guest[WSA_FD_SETSIZE];
    uint32_t guest_addr;
    int present;
} WsaSelectSet;

static void select_set_write(WsaSelectSet *set)
{
    if (!set || !set->present || !set->guest_addr) return;
    uint32_t count = set->host.count;
    if (count > WSA_FD_SETSIZE) count = WSA_FD_SETSIZE;
    wc3_legacy_wr32g(set->guest_addr, count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t guest_handle = 0;
        for (uint32_t j = 0; j < WSA_FD_SETSIZE; j++) {
            if (!set->guest[j]) continue;
            Wc3NetSocket host = 0;
            if (socket_lookup(set->guest[j], &host) &&
                host == set->host.fd[i]) {
                guest_handle = set->guest[j];
                break;
            }
        }
        wc3_legacy_wr32g(set->guest_addr + 4u + i * 4u, guest_handle);
    }
}

static void h_select(CPU *c)
{
    WsaSelectSet read_set, write_set, except_set;
    memset(&read_set, 0, sizeof read_set);
    memset(&write_set, 0, sizeof write_set);
    memset(&except_set, 0, sizeof except_set);
    read_set.guest_addr = wc3_legacy_arg32(c, 1);
    write_set.guest_addr = wc3_legacy_arg32(c, 2);
    except_set.guest_addr = wc3_legacy_arg32(c, 3);

    int r = fdset_from_guest(read_set.guest_addr, &read_set.host,
                             read_set.guest, &read_set.present);
    if (!r)
        r = fdset_from_guest(write_set.guest_addr, &write_set.host,
                             write_set.guest, &write_set.present);
    if (!r)
        r = fdset_from_guest(except_set.guest_addr, &except_set.host,
                             except_set.guest, &except_set.present);
    if (r) { c->eax = fail_wsa(r); return; }
    if (!read_set.present && !write_set.present && !except_set.present) {
        c->eax = fail_wsa(WSAEINVAL);
        return;
    }

    int64_t timeout_us = -1;
    uint32_t tv = wc3_legacy_arg32(c, 4);
    if (tv) {
        int32_t sec = 0, usec = 0;
        if (!guest_read(tv, &sec, 4u) || !guest_read(tv + 4u, &usec, 4u) ||
            sec < 0 || usec < 0 || usec >= 1000000) {
            c->eax = fail_wsa(WSAEINVAL);
            return;
        }
        timeout_us = (int64_t)sec * 1000000 + usec;
    }

    int ready = g_net->select(g_net->ctx,
                              read_set.present ? &read_set.host : NULL,
                              write_set.present ? &write_set.host : NULL,
                              except_set.present ? &except_set.host : NULL,
                              timeout_us);
    if (ready < 0) { c->eax = fail_net(ready); return; }
    WS2_TRACE_CALL(c, 0, WS2_CALL_SELECT, (int32_t)ready,
                   read_set.host.count,
                   (uint32_t)(timeout_us < 0 ? 0xFFFFFFFFu
                                            : (uint32_t)(timeout_us / 1000)));
    select_set_write(&read_set);
    select_set_write(&write_set);
    select_set_write(&except_set);
#if WC3_DEBUG && WC3_DEBUG_NET
    if (ready > 0)
        fprintf(stderr, "[net] select -> %d\n", ready);
#endif
    c->eax = (uint32_t)ready;
}

/* ------------------------------------------------------------------ */
/* byte order and address formatting                                   */
/* ------------------------------------------------------------------ */

static void h_htonl(CPU *c) { c->eax = bswap32(wc3_legacy_arg32(c, 0)); }
static void h_htons(CPU *c)
{
    c->eax = bswap16((uint16_t)(wc3_legacy_arg32(c, 0) & 0xFFFFu));
}
static void h_ntohl(CPU *c) { c->eax = bswap32(wc3_legacy_arg32(c, 0)); }
static void h_ntohs(CPU *c)
{
    c->eax = bswap16((uint16_t)(wc3_legacy_arg32(c, 0) & 0xFFFFu));
}

static void h_inet_addr(CPU *c)
{
    char text[64];
    uint32_t value = 0;
    if (!guest_cstr(wc3_legacy_arg32(c, 0), text, sizeof text) ||
        !parse_ipv4(text, &value)) {
        c->eax = 0xFFFFFFFFu;
        return;
    }
    c->eax = value;
}

static void h_inet_ntoa(CPU *c)
{
    static _Thread_local uint32_t cell;
    if (!cell) cell = wc3_legacy_guest_alloc0(32u);
    if (!cell) { c->eax = 0; return; }
    char text[32];
    if (!format_ipv4(wc3_legacy_arg32(c, 0), text, sizeof text)) {
        c->eax = 0;
        return;
    }
    guest_cstr_write(cell, text, 32u);
    c->eax = cell;
}

/* ------------------------------------------------------------------ */
/* name service                                                        */
/* ------------------------------------------------------------------ */

static void h_gethostname(CPU *c)
{
    uint32_t name = wc3_legacy_arg32(c, 0);
    uint32_t length = wc3_legacy_arg32(c, 1);
    if (!name || !length || !wc3_legacy_guest_ok(name, length)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    if (!g_net || !g_net->hostname) {
        c->eax = fail_wsa(WSASYSNOTREADY);
        return;
    }
    char host[256];
    host[0] = '\0';
    int r = g_net->hostname(g_net->ctx, host, sizeof host);
    if (r < 0) { c->eax = fail_net(r); return; }
    size_t n = strlen(host);
    if (n + 1u > length) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    if (!guest_cstr_write(name, host, length)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    c->eax = 0;
}

static void h_gethostbyname(CPU *c)
{
    char node[256];
    if (!guest_cstr(wc3_legacy_arg32(c, 0), node, sizeof node)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t addresses[32];
    uint32_t count = 0;
    if (!resolve_ipv4(node, addresses, 32u, &count) || !count) {
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        fprintf(stderr, "[bnet] dns \"%s\" -> not found\n", node);
#endif
        c->eax = 0;
        g_wsa_error = WSAHOST_NOT_FOUND;
        return;
    }
    char canonical[256];
    canonical[0] = '\0';
    if (g_net && g_net->hostname) g_net->hostname(g_net->ctx, canonical,
                                                  sizeof canonical);
    const char *name = node[0] ? node : canonical;
    uint32_t hostent = alloc_hostent(name, addresses, count);
    if (!hostent) {
        c->eax = 0;
        g_wsa_error = WSAENOBUFS;
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] gethostbyname(%s) -> %u addr(s)\n", node,
            (unsigned)count);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    for (uint32_t i = 0; i < count; i++) {
        char text[32] = "?";
        format_ipv4(addresses[i], text, sizeof text);
        fprintf(stderr, "[bnet] dns \"%s\" -> %s\n", node, text);
    }
#endif
    c->eax = hostent;
}

static void h_getaddrinfo(CPU *c)
{
    uint32_t node_ptr = wc3_legacy_arg32(c, 0);
    uint32_t service_ptr = wc3_legacy_arg32(c, 1);
    uint32_t hints_ptr = wc3_legacy_arg32(c, 2);
    uint32_t result_ptr = wc3_legacy_arg32(c, 3);
    char node[256], service[64];
    node[0] = '\0';
    service[0] = '\0';
    if (node_ptr && !guest_cstr(node_ptr, node, sizeof node)) {
        c->eax = WSAEINVAL;
        return;
    }
    if (service_ptr && !guest_cstr(service_ptr, service, sizeof service)) {
        c->eax = WSAEINVAL;
        return;
    }
    if (!result_ptr || !wc3_legacy_guest_ok(result_ptr, 4u)) {
        c->eax = WSAEINVAL;
        return;
    }
    wc3_legacy_wr32g(result_ptr, 0u);

    Wc3NetResolveHints hints;
    memset(&hints, 0, sizeof hints);
    uint32_t guest_flags = 0;
    if (hints_ptr) {
        uint32_t raw[4];
        if (!guest_read(hints_ptr, raw, sizeof raw)) {
            c->eax = WSAEINVAL;
            return;
        }
        guest_flags = raw[0];
        int family = WC3_NET_AF_UNSPEC;
        int socktype = 0;
        if (!map_family(raw[1], &family)) { c->eax = WSAEAFNOSUPPORT; return; }
        if (raw[2] && !map_socktype(raw[2], &socktype)) {
            c->eax = WSAEPROTONOSUPPORT;
            return;
        }
        hints.family = family;
        hints.socktype = socktype;
        hints.protocol = (int)raw[3];
        if (guest_flags & 0x1u) hints.flags |= WC3_NET_AI_PASSIVE;
        if (guest_flags & 0x2u) hints.flags |= WC3_NET_AI_CANONNAME;
        if (guest_flags & 0x4u) hints.flags |= WC3_NET_AI_NUMERICHOST;
        if (guest_flags & 0x8u) hints.flags |= WC3_NET_AI_NUMERICSERV;
    }
    if (!g_net || !g_net->resolve) {
        c->eax = WSANO_RECOVERY;
        return;
    }

    Wc3NetAddrInfo info[16];
    uint32_t count = 0;
    int r = g_net->resolve(g_net->ctx, node_ptr ? node : NULL,
                           service_ptr ? service : NULL, &hints, info, 16u,
                           &count);
    if (r < 0) {
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        fprintf(stderr, "[bnet] getaddrinfo(%s,%s) -> failed (%d)\n",
                node, service, r);
#endif
        c->eax = gai_error_code(r);
        return;
    }

    uint32_t head = 0, tail = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry = wc3_legacy_guest_alloc0(WSA_ADDRINFO_SIZE);
        uint32_t addr = wc3_legacy_guest_alloc0(info[i].addr_length);
        if (!entry || !addr) {
            if (entry) wc3_legacy_guest_free(entry);
            if (addr) wc3_legacy_guest_free(addr);
            free_guest_addrinfo(head);
            c->eax = WSAENOBUFS;
            return;
        }
        guest_write(addr, info[i].addr, info[i].addr_length);
        uint32_t canon = 0;
        if ((guest_flags & 0x2u) && info[i].canonname[0]) {
            size_t n = strlen(info[i].canonname);
            canon = wc3_legacy_guest_alloc0((uint32_t)n + 1u);
            if (canon) guest_cstr_write(canon, info[i].canonname,
                                        (uint32_t)n + 1u);
        }
        wc3_legacy_wr32g(entry + 0, guest_flags);
        wc3_legacy_wr32g(entry + 4, (uint32_t)(info[i].family ==
                                                       WC3_NET_AF_INET
                                                   ? WSA_AF_INET
                                                   : WSA_AF_INET6));
        wc3_legacy_wr32g(entry + 8, (uint32_t)info[i].socktype);
        wc3_legacy_wr32g(entry + 12, (uint32_t)info[i].protocol);
        wc3_legacy_wr32g(entry + 16, info[i].addr_length);
        wc3_legacy_wr32g(entry + 20, addr);
        wc3_legacy_wr32g(entry + 24, canon);
        wc3_legacy_wr32g(entry + 28, 0);
        if (!head) head = entry;
        else wc3_legacy_wr32g(tail + 28, entry);
        tail = entry;
    }
    if (!head) { c->eax = WSAHOST_NOT_FOUND; return; }
    wc3_legacy_wr32g(result_ptr, head);
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] getaddrinfo(%s,%s) -> %u\n", node, service,
            (unsigned)count);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] getaddrinfo(%s,%s) -> %u\n", node, service,
            (unsigned)count);
#endif
    c->eax = 0;
}

static void h_freeaddrinfo(CPU *c)
{
    free_guest_addrinfo(wc3_legacy_arg32(c, 0));
    c->eax = 0;
}

/* ------------------------------------------------------------------ */
/* WSAStartup / error state                                            */
/* ------------------------------------------------------------------ */

static void h_wsastartup(CPU *c)
{
    uint32_t version = wc3_legacy_arg32(c, 0);
    uint32_t data = wc3_legacy_arg32(c, 1);
    if (!data || !wc3_legacy_guest_ok(data, 400u)) {
        c->eax = WSAEFAULT;
        return;
    }
    /* MAKEWORD(major, minor): the low byte is the major version.  The
     * as-built tree had the halves reversed, which accepted 0.2 and rejected
     * 1.0.  Offer the highest version not above the requested one. */
    unsigned major = version & 0xFFu;
    unsigned minor = (version >> 8) & 0xFFu;
    uint16_t offered = 0;
    if (major == 1u && minor <= 1u)
        offered = minor ? 0x0101u : 0x0100u;
    else if (major == 2u && minor <= 2u)
        offered = minor == 0u ? 0x0200u : minor == 1u ? 0x0201u : 0x0202u;
    if (!offered) {
        c->eax = WSAVERNOTSUPPORTED;
        return;
    }
    if (!net_ready()) {
        c->eax = WSASYSNOTREADY;
        return;
    }
    if (g_net->startup) {
        int r = g_net->startup(g_net->ctx);
        if (r < 0) { c->eax = WSASYSNOTREADY; return; }
    }
    g_wsa_version = offered;
    wc3_legacy_guest_zero(data, 400u);
    wc3_legacy_wr16g(data + 0, offered);
    wc3_legacy_wr16g(data + 2, 0x0202u);
    guest_cstr_write(data + 4u,
                     offered >= 0x0200u ? "WinSock 2.0" : "WinSock 1.1",
                     257u);
    guest_cstr_write(data + 261u, "Running", 129u);
    wc3_legacy_wr16g(data + 390u, 0u);
    wc3_legacy_wr16g(data + 392u, 1472u);
    wc3_legacy_wr32g(data + 396u, 0u);
    g_wsa_error = 0;
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] WSAStartup(0x%04X) -> 0x%04X\n",
            (unsigned)version, (unsigned)g_wsa_version);
#endif
    c->eax = 0;
}

static void h_wsacleanup(CPU *c)
{
    c->eax = 0;
}

static void h_wsagetlasterror(CPU *c)
{
    c->eax = (uint32_t)g_wsa_error;
}

static void h_wsasetlasterror(CPU *c)
{
    g_wsa_error = (int)wc3_legacy_arg32(c, 0);
}

static void h_wsafdisset(CPU *c)
{
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t set = wc3_legacy_arg32(c, 1);
    uint32_t count = 0;
    if (!set || !guest_read(set, &count, 4u) || count > WSA_FD_SETSIZE ||
        !wc3_legacy_guest_ok(set, 4u + count * 4u)) {
        c->eax = 0;
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (wc3_legacy_rd32g(set + 4u + i * 4u) == handle) {
            c->eax = 1;
            return;
        }
    }
    c->eax = 0;
}

static void h_wsaasyncselect(CPU *c)
{
    /* The 1.27 network layer polls with select(); the as-built tree made the
     * same observation.  Returning success keeps the optional call from
     * turning into a startup failure. */
    (void)c;
    c->eax = 0;
}

static void h_wsarecvex(CPU *c)
{
    Wc3NetSocket host = 0;
    if (!socket_from_arg(c, 0, &host)) { c->eax = WSA_SOCKET_ERROR; return; }
    uint32_t buf = wc3_legacy_arg32(c, 1);
    uint32_t len = wc3_legacy_arg32(c, 2);
    uint32_t flags_ptr = wc3_legacy_arg32(c, 3);
    uint32_t guest_flags = 0;
    if (flags_ptr && !guest_read(flags_ptr, &guest_flags, 4u)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    int flags = 0;
    if (!map_recv_flags(guest_flags, 1, &flags)) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    if (len && (!buf || !wc3_legacy_guest_ok(buf, len))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }
    uint32_t received = 0;
    int r = g_net->recv(g_net->ctx, host, (void *)(uintptr_t)guest_host_ptr(buf), len,
                        flags, &received);
    WS2_TRACE_CALL(c, wc3_legacy_arg32(c, 0), WS2_CALL_WSARECV,
                   r < 0 ? (int32_t)net_error_result(r) : (int32_t)received,
                   len, (uint32_t)received);
    if (r < 0) { c->eax = fail_net(r); return; }
    if (flags_ptr) {
        uint32_t out = 0;
        guest_write(flags_ptr, &out, 4u);
    }
    c->eax = received;
}

/* ------------------------------------------------------------------ */
/* WSAIoctl                                                            */
/* ------------------------------------------------------------------ */

static int write_ioctl_bytes(uint32_t ptr, uint32_t value)
{
    if (!ptr) return 0;
    return guest_write(ptr, &value, 4u);
}

static int guid_equals(uint32_t guest, const uint8_t *guid)
{
    uint8_t raw[WSA_GUID_SIZE];
    return guest_read(guest, raw, sizeof raw) && !memcmp(raw, guid, sizeof raw);
}

static const uint8_t kWsaIdWSARecvEx[WSA_GUID_SIZE] = {
    0xC8, 0xD7, 0x89, 0xF6, 0x1F, 0x6F, 0xD2, 0x11,
    0x8B, 0x43, 0x00, 0xA0, 0xC9, 0x22, 0xE7, 0x07
};

/* WSAID_ACCEPTEX / WSAID_GETACCEPTEXSOCKADDRS.  The 1.27 listener may ask
 * mswsock for these through WSAIoctl rather than GetProcAddress. */
static const uint8_t kWsaIdAcceptEx[WSA_GUID_SIZE] = {
    0xF1, 0x7D, 0x36, 0xB5, 0xAC, 0xCB, 0xCF, 0x11,
    0x95, 0xCA, 0x00, 0x80, 0x5F, 0x48, 0xA1, 0x92
};

static const uint8_t kWsaIdGetAcceptExSockaddrs[WSA_GUID_SIZE] = {
    0xF2, 0x7D, 0x36, 0xB5, 0xAC, 0xCB, 0xCF, 0x11,
    0x95, 0xCA, 0x00, 0x80, 0x5F, 0x48, 0xA1, 0x92
};

static void h_wsaioctl(CPU *c)
{
    Wc3NetSocket host = 0;
    uint32_t handle = socket_from_arg(c, 0, &host);
    if (!handle) { c->eax = WSA_SOCKET_ERROR; return; }

    uint32_t command = wc3_legacy_arg32(c, 1);
    uint32_t inbuf = wc3_legacy_arg32(c, 2);
    uint32_t inlen = wc3_legacy_arg32(c, 3);
    uint32_t outbuf = wc3_legacy_arg32(c, 4);
    uint32_t outlen = wc3_legacy_arg32(c, 5);
    uint32_t bytes_ptr = wc3_legacy_arg32(c, 6);

    if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 0);
    if (inlen > WSA_IOCTL_MAX || outlen > WSA_IOCTL_MAX ||
        (inlen && (!inbuf || !wc3_legacy_guest_ok(inbuf, inlen))) ||
        (outlen && (!outbuf || !wc3_legacy_guest_ok(outbuf, outlen)))) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }

    if (command == WSA_SIO_SET_COMPATIBILITY_MODE) {
        if (inlen != 4u || !inbuf ||
            !wc3_legacy_guest_ok(inbuf, 4u)) {
            c->eax = fail_wsa(WSAEINVAL);
            return;
        }
        uint32_t mode = wc3_legacy_rd32g(inbuf);
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] WSAIoctl(compatibility mode=%u)\n",
                (unsigned)mode);
#else
        (void)mode;
#endif
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 0u);
        c->eax = 0;
        return;
    }
    if (command == WSA_FIONBIO) {
        uint32_t enable = 0;
        if (inlen < 4u || !guest_read(inbuf, &enable, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        int r = g_net->set_nonblocking(g_net->ctx, host, enable ? 1 : 0);
        c->eax = r < 0 ? fail_net(r) : 0;
        return;
    }
    if (command == WSA_FIONREAD) {
        uint32_t bytes = 0;
        int r = g_net->bytes_available(g_net->ctx, host, &bytes);
        if (r < 0) { c->eax = fail_net(r); return; }
        if (outlen < 4u || !guest_write(outbuf, &bytes, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 4u);
        c->eax = 0;
        return;
    }
    if (command == WSA_SIOCATMARK) {
        int mark = 0;
        int r = g_net->at_mark(g_net->ctx, host, &mark);
        if (r < 0) { c->eax = fail_net(r); return; }
        uint32_t value = mark ? 1u : 0u;
        if (outlen < 4u || !guest_write(outbuf, &value, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 4u);
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_GET_EXTENSION_FUNCTION_POINTER) {
        if (inlen < WSA_GUID_SIZE || outlen < 4u) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        const char *extension = NULL;
        if (guid_equals(inbuf, kWsaIdWSARecvEx))
            extension = "WSARecvEx";
        else if (guid_equals(inbuf, kWsaIdAcceptEx))
            extension = "AcceptEx";
        else if (guid_equals(inbuf, kWsaIdGetAcceptExSockaddrs))
            extension = "GetAcceptExSockaddrs";
        uint32_t thunk = extension
                             ? wc3_legacy_hle_thunk_of("mswsock.dll",
                                                       extension)
                             : 0;
        if (!thunk) {
            c->eax = fail_wsa(WSAEOPNOTSUPP);
            return;
        }
        if (!guest_write(outbuf, &thunk, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 4u);
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] WSAIoctl(extension %s) -> %08X\n", extension,
                (unsigned)thunk);
#endif
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_ADDRESS_LIST_QUERY) {
        Wc3NetInterface interfaces[32];
        uint32_t count = 0;
        if (!g_net->interfaces ||
            g_net->interfaces(g_net->ctx, interfaces, 32u, &count) < 0) {
            c->eax = fail_wsa(WSAENETDOWN);
            return;
        }
        uint32_t n = 0;
        for (uint32_t i = 0; i < count; i++)
            if (interfaces[i].flags & WC3_NET_IF_UP) n++;
        uint32_t required = 4u + n * 8u + n * WSA_SOCKADDR_IN_SIZE;
        if (!outbuf || outlen < required) {
            if (bytes_ptr) write_ioctl_bytes(bytes_ptr, required);
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        wc3_legacy_wr32g(outbuf, n);
        uint32_t addr_base = outbuf + 4u + n * 8u;
        uint32_t written = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (!(interfaces[i].flags & WC3_NET_IF_UP)) continue;
            uint32_t entry = outbuf + 4u + written * 8u;
            uint32_t addr = addr_base + written * WSA_SOCKADDR_IN_SIZE;
            wc3_legacy_wr32g(entry + 0, addr);
            wc3_legacy_wr32g(entry + 4, WSA_SOCKADDR_IN_SIZE);
            write_sockaddr_in(addr, interfaces[i].address, 0);
            written++;
        }
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, required);
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] WSAIoctl(address list) -> %u\n", (unsigned)n);
#endif
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_GET_BROADCAST_ADDRESS) {
        Wc3NetInterface interfaces[32];
        uint32_t count = 0;
        uint32_t address = 0xFFFFFFFFu;
        if (g_net->interfaces &&
            g_net->interfaces(g_net->ctx, interfaces, 32u, &count) >= 0) {
            for (uint32_t i = 0; i < count; i++) {
                if ((interfaces[i].flags & WC3_NET_IF_UP) &&
                    !(interfaces[i].flags & WC3_NET_IF_LOOPBACK) &&
                    interfaces[i].broadcast) {
                    address = interfaces[i].broadcast;
                    break;
                }
            }
        }
        if (outlen < WSA_SOCKADDR_IN_SIZE || !outbuf) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        write_sockaddr_in(outbuf, address, 0);
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, WSA_SOCKADDR_IN_SIZE);
#if WC3_DEBUG && WC3_DEBUG_NET
        char text[32] = "?";
        format_ipv4(address, text, sizeof text);
        fprintf(stderr, "[net] WSAIoctl(broadcast) -> %s\n", text);
#endif
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_ROUTING_INTERFACE_QUERY) {
        uint32_t destination = 0;
        if (inlen < WSA_SOCKADDR_IN_SIZE ||
            !read_sockaddr_in(inbuf, inlen, &destination, NULL)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        Wc3NetInterface interfaces[32];
        uint32_t count = 0;
        uint32_t source = 0;
        if (g_net->interfaces &&
            g_net->interfaces(g_net->ctx, interfaces, 32u, &count) >= 0) {
            for (uint32_t i = 0; i < count; i++) {
                if (!(interfaces[i].flags & WC3_NET_IF_UP) ||
                    (interfaces[i].flags & WC3_NET_IF_LOOPBACK))
                    continue;
                uint32_t mask = interfaces[i].netmask;
                if (mask && (destination & mask) ==
                                (interfaces[i].address & mask)) {
                    source = interfaces[i].address;
                    break;
                }
            }
            if (!source) {
                for (uint32_t i = 0; i < count; i++) {
                    if ((interfaces[i].flags & WC3_NET_IF_UP) &&
                        !(interfaces[i].flags & WC3_NET_IF_LOOPBACK)) {
                        source = interfaces[i].address;
                        break;
                    }
                }
            }
        }
        if (!source) { c->eax = fail_wsa(WSAENETUNREACH); return; }
        if (outlen < WSA_SOCKADDR_IN_SIZE || !outbuf) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        write_sockaddr_in(outbuf, source, 0);
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, WSA_SOCKADDR_IN_SIZE);
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_ADDRESS_LIST_CHANGE) {
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 0u);
        c->eax = 0;
        return;
    }
    if (command == WSA_SIO_BASE_HANDLE || command == WSA_SIO_BSP_HANDLE ||
        command == WSA_SIO_BSP_HANDLE_SELECT ||
        command == WSA_SIO_BSP_HANDLE_POLL) {
        if (outlen < 4u || !guest_write(outbuf, &handle, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        if (bytes_ptr) write_ioctl_bytes(bytes_ptr, 4u);
        c->eax = 0;
        return;
    }

    c->eax = fail_wsa(WSAEOPNOTSUPP);
}

/* ------------------------------------------------------------------ */
/* AcceptEx and the socket completion bridge                           */
/* ------------------------------------------------------------------ */

#if WC3_DEBUG && WC3_DEBUG_NET
#define ACCEPT_EX_REJECT(reason)                                             \
    fprintf(stderr,                                                          \
            "[net] AcceptEx listener=%08X accept=%08X recv=%u local=%u "     \
            "remote=%u ov=%08X -> %s\n",                                     \
            (unsigned)listener_guest, (unsigned)accept_guest,                \
            (unsigned)receive_length, (unsigned)local_length,                \
            (unsigned)remote_length, (unsigned)overlapped, reason)
#else
#define ACCEPT_EX_REJECT(reason) ((void)0)
#endif

static void h_accept_ex(CPU *c)
{
    uint32_t listener_guest = wc3_legacy_arg32(c, 0);
    uint32_t accept_guest = wc3_legacy_arg32(c, 1);
    uint32_t output = wc3_legacy_arg32(c, 2);
    uint32_t receive_length = wc3_legacy_arg32(c, 3);
    uint32_t local_length = wc3_legacy_arg32(c, 4);
    uint32_t remote_length = wc3_legacy_arg32(c, 5);
    uint32_t bytes_ptr = wc3_legacy_arg32(c, 6);
    uint32_t overlapped = wc3_legacy_arg32(c, 7);

#if WC3_DEBUG && WC3_DEBUG_NET
    uint32_t event = 0;
    if (overlapped && wc3_legacy_guest_ok(overlapped, 20u))
        event = wc3_legacy_rd32g(overlapped + 16u);
    fprintf(stderr,
            "[net] AcceptEx call listener=%08X accept=%08X recv=%u local=%u "
            "remote=%u ov=%08X event=%08X\n",
            (unsigned)listener_guest, (unsigned)accept_guest,
            (unsigned)receive_length, (unsigned)local_length,
            (unsigned)remote_length, (unsigned)overlapped, (unsigned)event);
#endif

    Wc3NetSocket listener_host = 0;
    Wc3NetSocket accept_host = 0;
    if (!socket_lookup(listener_guest, &listener_host) ||
        !socket_lookup(accept_guest, &accept_host)) {
        ACCEPT_EX_REJECT("bad socket");
        c->eax = fail_bool(WSAENOTSOCK);
        return;
    }
    if (receive_length != 0u) {
        /* The 1.27 listener starts AcceptEx with zero receive bytes.  A
         * nonzero value would require waiting for the first payload before
         * completion; keep that explicit instead of reporting a false
         * success. */
        ACCEPT_EX_REJECT("receive length unsupported");
        c->eax = fail_bool(WSAEOPNOTSUPP);
        return;
    }
    if (local_length < WSA_SOCKADDR_IN_SIZE + 16u ||
        remote_length < WSA_SOCKADDR_IN_SIZE + 16u ||
        local_length > WC3_NET_ADDR_MAX ||
        remote_length > WC3_NET_ADDR_MAX) {
        ACCEPT_EX_REJECT("bad sockaddr lengths");
        c->eax = fail_bool(WSAEINVAL);
        return;
    }
    uint64_t total = (uint64_t)receive_length + local_length + remote_length;
    if (total > 0xFFFFFFFFu || !output ||
        !wc3_legacy_guest_ok(output, (uint32_t)total)) {
        ACCEPT_EX_REJECT("bad output buffer");
        c->eax = fail_bool(WSAEFAULT);
        return;
    }
    if (bytes_ptr && !wc3_legacy_guest_ok(bytes_ptr, 4u)) {
        ACCEPT_EX_REJECT("bad bytes pointer");
        c->eax = fail_bool(WSAEFAULT);
        return;
    }
    if (!overlapped || !wc3_legacy_guest_ok(overlapped, 20u)) {
        ACCEPT_EX_REJECT("bad overlapped");
        c->eax = fail_bool(WSAEINVAL);
        return;
    }
    /* Completion through an OVERLAPPED event is deliberately not emulated;
     * the 1.27 listener uses a completion port and leaves hEvent zero. */
    if (wc3_legacy_rd32g(overlapped + 16u) != 0u) {
        ACCEPT_EX_REJECT("overlapped event unsupported");
        c->eax = fail_bool(WSAEOPNOTSUPP);
        return;
    }

    uint32_t port = 0, key = 0;
    if (!socket_get_iocp(listener_guest, &port, &key) || !port) {
        ACCEPT_EX_REJECT("listener has no completion port");
        c->eax = fail_bool(WSAEINVAL);
        return;
    }

    WsaPendingAccept *pending = NULL;
    pthread_mutex_lock(&g_accept_lock);
    for (unsigned i = 0; i < WSA_PENDING_ACCEPTS; i++) {
        if (!g_pending_accepts[i].used) {
            pending = &g_pending_accepts[i];
            memset(pending, 0, sizeof *pending);
            pending->used = 1;
            pending->listener_guest = listener_guest;
            pending->listener_host = listener_host;
            pending->accept_guest = accept_guest;
            pending->accept_host = accept_host;
            pending->output = output;
            pending->output_size = (uint32_t)total;
            pending->local_length = local_length;
            pending->remote_length = remote_length;
            pending->bytes_ptr = bytes_ptr;
            pending->overlapped = overlapped;
            pending->port = port;
            pending->key = key;
            break;
        }
    }
    pthread_mutex_unlock(&g_accept_lock);
    if (!pending) {
        ACCEPT_EX_REJECT("no free pending slot");
        c->eax = fail_bool(WSAENOBUFS);
        return;
    }
    if (!accept_start_thread(pending)) {
        accept_finish(pending);
        ACCEPT_EX_REJECT("accept thread creation failed");
        c->eax = fail_bool(WSAENOBUFS);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr,
            "[net] AcceptEx listener=%08X accept=%08X port=%08X -> pending\n",
            (unsigned)listener_guest, (unsigned)accept_guest,
            (unsigned)port);
#endif
    g_wsa_error = WSA_IO_PENDING;
    c->eax = 0;
}

#undef ACCEPT_EX_REJECT

static void accept_write_u32(uint32_t guest, uint32_t value)
{
    if (guest && wc3_legacy_guest_ok(guest, 4u))
        guest_write(guest, &value, 4u);
}

static uint32_t accept_sockaddr_length(uint32_t guest, uint32_t reserved)
{
    if (!guest || !wc3_legacy_guest_ok(guest, 2u)) return 0;
    uint16_t family = wc3_legacy_rd16g(guest);
    if (family == WSA_AF_INET)
        return reserved < WSA_SOCKADDR_IN_SIZE ? reserved
                                               : WSA_SOCKADDR_IN_SIZE;
    if (family == WSA_AF_INET6)
        return reserved < WSA_SOCKADDR_IN6_SIZE ? reserved
                                                : WSA_SOCKADDR_IN6_SIZE;
    return 0;
}

static void h_get_accept_ex_sockaddrs(CPU *c)
{
    uint32_t output = wc3_legacy_arg32(c, 0);
    uint32_t receive_length = wc3_legacy_arg32(c, 1);
    uint32_t local_length = wc3_legacy_arg32(c, 2);
    uint32_t remote_length = wc3_legacy_arg32(c, 3);
    uint32_t local_ptr_out = wc3_legacy_arg32(c, 4);
    uint32_t local_len_out = wc3_legacy_arg32(c, 5);
    uint32_t remote_ptr_out = wc3_legacy_arg32(c, 6);
    uint32_t remote_len_out = wc3_legacy_arg32(c, 7);

    uint64_t total = (uint64_t)receive_length + local_length + remote_length;
    if (!output || total > 0xFFFFFFFFu ||
        !wc3_legacy_guest_ok(output, (uint32_t)total)) {
        accept_write_u32(local_ptr_out, 0u);
        accept_write_u32(local_len_out, 0u);
        accept_write_u32(remote_ptr_out, 0u);
        accept_write_u32(remote_len_out, 0u);
        c->eax = 0;
        return;
    }

    uint32_t local = output + receive_length;
    uint32_t remote = local + local_length;
    uint32_t local_actual = accept_sockaddr_length(local, local_length);
    uint32_t remote_actual = accept_sockaddr_length(remote, remote_length);
    accept_write_u32(local_ptr_out, local);
    accept_write_u32(local_len_out, local_actual);
    accept_write_u32(remote_ptr_out, remote);
    accept_write_u32(remote_len_out, remote_actual);
    c->eax = 0;
}

static void h_create_iocp(CPU *c)
{
    uint32_t file = wc3_legacy_arg32(c, 0);
    uint32_t port = wc3_legacy_arg32(c, 1);
    uint32_t key = wc3_legacy_arg32(c, 2);
    Wc3NetSocket host = 0;
    if (file && socket_lookup(file, &host)) {
        (void)host;
        if (!port) {
            wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_PARAMETER);
            c->eax = 0;
            return;
        }
        if (!iocp_associate(port) || !socket_set_iocp(file, port, key)) {
            wc3_legacy_set_last_error(c, WSA_ERROR_NOT_ENOUGH_MEMORY);
            c->eax = 0;
            return;
        }
        wc3_legacy_set_last_error(c, 0);
        c->eax = port;
        return;
    }
    if (previous_create_iocp) previous_create_iocp(c);
    else {
        wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_HANDLE);
        c->eax = 0;
    }
    /* The game creates its network completion port during startup and starts
     * its IOCP worker threads before any socket is associated with it.  The
     * as-built port is a blocking queue; if the bridge does not own the port
     * yet, the first INFINITE GetQueuedCompletionStatus blocks in the as-built
     * queue and never observes a later socket completion.  Register every
     * created port up front; associating a socket later reuses this entry. */
    if (c->eax) (void)iocp_associate(c->eax);
}

static void completion_clear_outputs(CPU *c)
{
    uint32_t bytes = wc3_legacy_arg32(c, 1);
    uint32_t key = wc3_legacy_arg32(c, 2);
    uint32_t overlapped = wc3_legacy_arg32(c, 3);
    accept_write_u32(bytes, 0u);
    accept_write_u32(key, 0u);
    accept_write_u32(overlapped, 0u);
}

/* The as-built completion port is a real blocking queue.  A socket port also
 * carries our private AcceptEx completions, so an INFINITE wait delegated to
 * the as-built handler would never return to check this queue.  Poll the
 * inherited handler in bounded slices and restore the guest-visible argument
 * before returning. */
static void set_guest_arg32(CPU *c, unsigned index, uint32_t value)
{
    if (c) wc3_legacy_wr32g(c->esp + 4u + index * 4u, value);
}

static void completion_deliver(CPU *c, const WsaIocpEvent *event)
{
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] IOCP completion bytes=%u key=%08X ov=%08X %s\n",
            (unsigned)event->bytes, (unsigned)event->key,
            (unsigned)event->overlapped,
            event->success ? "ok" : "failed");
#endif
    accept_write_u32(wc3_legacy_arg32(c, 1), event->bytes);
    accept_write_u32(wc3_legacy_arg32(c, 2), event->key);
    accept_write_u32(wc3_legacy_arg32(c, 3), event->overlapped);
    if (event->success) {
        wc3_legacy_set_last_error(c, 0);
        c->eax = 1;
    } else {
        wc3_legacy_set_last_error(c, (uint32_t)event->error);
        c->eax = 0;
    }
}

static void h_get_queued_completion(CPU *c)
{
    uint32_t port = wc3_legacy_arg32(c, 0);
    uint32_t timeout = wc3_legacy_arg32(c, 4);
    if (!iocp_is_socket_port(port)) {
        if (previous_get_queued_completion)
            previous_get_queued_completion(c);
        else {
            completion_clear_outputs(c);
            wc3_legacy_set_last_error(c, WSA_WAIT_TIMEOUT);
            c->eax = 0;
        }
        return;
    }

    WsaIocpEvent event;
    if (iocp_pop(port, &event)) {
        completion_deliver(c, &event);
        WS2_TRACE_CALL(c, port, WS2_CALL_GETQUEUED, (int32_t)event.bytes,
                       timeout, (uint32_t)(event.success ? 0u : 1u));
        return;
    }

    uint64_t remaining = timeout == WSA_INFINITE ? UINT64_MAX : timeout;
    for (;;) {
        uint32_t slice = remaining > WSA_COMPLETION_SLICE_MS
                             ? WSA_COMPLETION_SLICE_MS
                             : (uint32_t)remaining;
        if (previous_get_queued_completion) {
            set_guest_arg32(c, 4, slice);
            previous_get_queued_completion(c);
            set_guest_arg32(c, 4, timeout);
        } else {
            completion_clear_outputs(c);
            wc3_legacy_set_last_error(c, WSA_WAIT_TIMEOUT);
            c->eax = 0;
        }
        if (c->eax != 0) return;
        uint32_t error = wc3_legacy_get_last_error(c);
        if (error != WSA_WAIT_TIMEOUT) return;
        if (iocp_pop(port, &event)) {
            completion_deliver(c, &event);
            WS2_TRACE_CALL(c, port, WS2_CALL_GETQUEUED, (int32_t)event.bytes,
                           timeout, (uint32_t)(event.success ? 0u : 1u));
            return;
        }
        if (timeout != WSA_INFINITE) {
            if (remaining <= slice) {
                completion_clear_outputs(c);
                wc3_legacy_set_last_error(c, WSA_WAIT_TIMEOUT);
                c->eax = 0;
                WS2_TRACE_CALL(c, port, WS2_CALL_GETQUEUED, 0, timeout, 2u);
                return;
            }
            remaining -= slice;
        }
    }
}

static void h_close_handle(CPU *c)
{
    uint32_t handle = wc3_legacy_arg32(c, 0);
    if (iocp_is_socket_port(handle)) {
        io_cancel_port(handle);
        iocp_close_port(handle);
        accept_cancel_port(handle);
    }
    if (previous_close_handle) previous_close_handle(c);
    else {
        wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_HANDLE);
        c->eax = 0;
    }
}

/* ------------------------------------------------------------------ */
/* synthetic modules                                                   */
/* ------------------------------------------------------------------ */

static const char *module_name_from_handle(uint32_t handle)
{
    if (handle == WSA_HMOD_WS2_32) return "ws2_32.dll";
    if (handle == WSA_HMOD_MSWSOCK) return "mswsock.dll";
    return NULL;
}

static uint32_t module_handle_from_name(const char *name)
{
    if (!name) return 0;
    const char *leaf = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/') leaf = p + 1;
    if (ascii_ieq(leaf, "ws2_32.dll") || ascii_ieq(leaf, "ws2_32"))
        return WSA_HMOD_WS2_32;
    if (ascii_ieq(leaf, "mswsock.dll") || ascii_ieq(leaf, "mswsock"))
        return WSA_HMOD_MSWSOCK;
    return 0;
}

static const char *ordinal_name(const WsaOrdinal *table, size_t count,
                                uint16_t ordinal)
{
    for (size_t i = 0; i < count; i++)
        if (table[i].ordinal == ordinal) return table[i].name;
    return NULL;
}

static void (*previous_load_library)(CPU *c);
static void (*previous_get_proc_address)(CPU *c);
static void (*previous_get_module_handle)(CPU *c);
static void (*previous_get_module_file_name)(CPU *c);

static void h_load_library_a(CPU *c)
{
    uint32_t name_ptr = wc3_legacy_arg32(c, 0);
    char name[128];
    if (guest_cstr(name_ptr, name, sizeof name)) {
        uint32_t module = module_handle_from_name(name);
        if (module) {
#if WC3_DEBUG && WC3_DEBUG_NET
            fprintf(stderr, "[net] LoadLibraryA(%s) -> synthetic %08X\n",
                    name, (unsigned)module);
#endif
            c->eax = module;
            return;
        }
    }
    if (previous_load_library) previous_load_library(c);
    else {
        wc3_legacy_set_last_error(c, 126);
        c->eax = 0;
    }
}

static void h_get_proc_address(CPU *c)
{
    uint32_t module = wc3_legacy_arg32(c, 0);
    uint32_t name_or_ordinal = wc3_legacy_arg32(c, 1);
    const char *dll = module_name_from_handle(module);
    if (!dll) {
        if (previous_get_proc_address) previous_get_proc_address(c);
        else {
            wc3_legacy_set_last_error(c, 127);
            c->eax = 0;
        }
        return;
    }

    const char *name = NULL;
    char name_buf[128];
    if (name_or_ordinal <= 0xFFFFu) {
        if (module == WSA_HMOD_WS2_32)
            name = ordinal_name(g_ws2_ordinals,
                                sizeof g_ws2_ordinals / sizeof g_ws2_ordinals[0],
                                (uint16_t)name_or_ordinal);
        if (!name) {
            wc3_legacy_set_last_error(c, 127);
            c->eax = 0;
            return;
        }
    } else {
        if (!guest_cstr(name_or_ordinal, name_buf, sizeof name_buf)) {
            wc3_legacy_set_last_error(c, 127);
            c->eax = 0;
            return;
        }
        name = name_buf;
    }

    uint32_t thunk = wc3_legacy_hle_thunk_of(dll, name);
    if (!thunk) {
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] GetProcAddress(%s,%s) -> not found\n", dll,
                name);
#endif
        wc3_legacy_set_last_error(c, 127);
        c->eax = 0;
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] GetProcAddress(%s,%s) -> %08X\n", dll, name,
            (unsigned)thunk);
#endif
    c->eax = thunk;
}

static void h_get_module_handle_a(CPU *c)
{
    uint32_t name_ptr = wc3_legacy_arg32(c, 0);
    char name[128];
    if (guest_cstr(name_ptr, name, sizeof name)) {
        uint32_t module = module_handle_from_name(name);
        if (module) {
            c->eax = module;
            return;
        }
    }
    if (previous_get_module_handle) previous_get_module_handle(c);
    else c->eax = 0;
}

static void h_get_module_file_name_a(CPU *c)
{
    uint32_t module = wc3_legacy_arg32(c, 0);
    uint32_t buffer = wc3_legacy_arg32(c, 1);
    uint32_t capacity = wc3_legacy_arg32(c, 2);
    const char *name = module_name_from_handle(module);
    if (!name) {
        if (previous_get_module_file_name) previous_get_module_file_name(c);
        else c->eax = 0;
        return;
    }
    size_t n = strlen(name);
    if (!buffer || !capacity) { c->eax = 0; return; }
    uint32_t copy = (uint32_t)n;
    if (copy >= capacity) copy = capacity - 1u;
    if (!wc3_legacy_guest_ok(buffer, copy + 1u)) {
        c->eax = 0;
        return;
    }
    if (copy) memcpy((void *)(uintptr_t)guest_host_ptr(buffer), name, copy);
    wc3_legacy_wr8g(buffer + copy, 0);
    c->eax = copy;
}

/* ------------------------------------------------------------------ */
/* install                                                             */
/* ------------------------------------------------------------------ */

static const WsaFunc *find_function(const char *name)
{
    for (size_t i = 0; i < sizeof g_common_functions /
                               sizeof g_common_functions[0]; i++)
        if (ascii_ieq(g_common_functions[i].name, name))
            return &g_common_functions[i];
    for (size_t i = 0; i < sizeof g_ws2_functions /
                               sizeof g_ws2_functions[0]; i++)
        if (ascii_ieq(g_ws2_functions[i].name, name))
            return &g_ws2_functions[i];
    for (size_t i = 0; i < sizeof g_mswsock_functions /
                               sizeof g_mswsock_functions[0]; i++)
        if (ascii_ieq(g_mswsock_functions[i].name, name))
            return &g_mswsock_functions[i];
    return NULL;
}

static int add_named(const char *dll, const WsaFunc *functions, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (wc3_legacy_hle_add(dll, functions[i].name, functions[i].argc, 0,
                               functions[i].fn) != 0)
            return -1;
    }
    return 0;
}

static int bind_ordinals(const char *dll, const WsaOrdinal *table, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const WsaFunc *fn = find_function(table[i].name);
        if (!fn) return -1;
        if (wc3_legacy_hle_bind_ordinal(dll, table[i].ordinal, fn->argc, 0,
                                        fn->fn) != 0)
            return -1;
    }
    return 0;
}

int wc3_hle_ws2_32_install(void)
{
    if (g_installed) return g_installed;

    const Wc3Platform *platform = wc3_platform();
    if (!platform) return -1;
    g_net = &platform->net;
    g_thread = &platform->thread;
    if (!net_ready() || !g_net->bind || !g_net->connect || !g_net->listen ||
        !g_net->accept || !g_net->shutdown || !g_net->getpeername ||
        !g_net->getsockname || !g_net->setsockopt || !g_net->getsockopt ||
        !g_net->set_nonblocking || !g_net->bytes_available ||
        !g_net->at_mark || !g_net->hostname || !g_net->resolve ||
        !g_net->interfaces || !g_thread->create)
        return -1;

    if (add_named("WS2_32.dll", g_common_functions,
                  sizeof g_common_functions / sizeof g_common_functions[0]) != 0)
        return -1;
    if (add_named("WS2_32.dll", g_ws2_functions,
                  sizeof g_ws2_functions / sizeof g_ws2_functions[0]) != 0)
        return -1;
    if (add_named("WSOCK32.dll", g_common_functions,
                  sizeof g_common_functions / sizeof g_common_functions[0]) != 0)
        return -1;
    if (add_named("mswsock.dll", g_mswsock_functions,
                  sizeof g_mswsock_functions /
                      sizeof g_mswsock_functions[0]) != 0)
        return -1;

    if (bind_ordinals("WS2_32.dll", g_ws2_ordinals,
                      sizeof g_ws2_ordinals / sizeof g_ws2_ordinals[0]) != 0)
        return -1;
    if (bind_ordinals("WSOCK32.dll", g_wsock32_ordinals,
                      sizeof g_wsock32_ordinals / sizeof g_wsock32_ordinals[0]) != 0)
        return -1;

    if (wc3_legacy_hle_chain("KERNEL32.dll", "LoadLibraryA",
                             h_load_library_a,
                             &previous_load_library) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "GetProcAddress",
                             h_get_proc_address,
                             &previous_get_proc_address) != 0)
        return -1;
    (void)wc3_legacy_hle_chain("KERNEL32.dll", "GetModuleHandleA",
                               h_get_module_handle_a,
                               &previous_get_module_handle);
    (void)wc3_legacy_hle_chain("KERNEL32.dll", "GetModuleFileNameA",
                               h_get_module_file_name_a,
                               &previous_get_module_file_name);

    /* The as-built completion ports are file-only.  Keep the port object and
     * its file queue there, and add the socket association and accept queue
     * at this boundary instead of duplicating the file path. */
    if (wc3_legacy_hle_chain("KERNEL32.dll", "CreateIoCompletionPort",
                             h_create_iocp, &previous_create_iocp) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "GetQueuedCompletionStatus",
                             h_get_queued_completion,
                             &previous_get_queued_completion) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "CloseHandle",
                             h_close_handle, &previous_close_handle) != 0)
        return -1;

    /* The server connection class uses overlapped ReadFile/WriteFile on its
     * accepted socket.  Chain both here so a socket handle reaches the same
     * pending-I/O worker; every other handle still goes to the as-built file
     * path unchanged. */
    if (wc3_legacy_hle_chain("KERNEL32.dll", "ReadFile",
                             h_read_file, &previous_read_file) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "WriteFile",
                             h_write_file, &previous_write_file) != 0)
        return -1;

    g_installed = (int)(sizeof g_common_functions /
                            sizeof g_common_functions[0] +
                        sizeof g_ws2_functions / sizeof g_ws2_functions[0] +
                        sizeof g_mswsock_functions /
                            sizeof g_mswsock_functions[0] +
                        sizeof g_ws2_ordinals / sizeof g_ws2_ordinals[0] +
                        sizeof g_wsock32_ordinals /
                            sizeof g_wsock32_ordinals[0] +
                        3u);
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] ws2_32 HLE installed (%d rows)\n", g_installed);
#endif
    return g_installed;
}

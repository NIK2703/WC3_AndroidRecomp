/* Socket, completion-port, file-IO and address helpers for ws2_32_hle.c.
 * Moved verbatim out of ws2_32_hle.c to keep its source under R4; include
 * it where the block used to sit. */
#ifndef WC3_HLE_WS2_32_CORE_H
#define WC3_HLE_WS2_32_CORE_H


/* WinSock 2 constants used by the guest. */
#define WSA_SOCKET_ERROR        0xFFFFFFFFu
#define WSA_INVALID_SOCKET      0xFFFFFFFFu
#define WSA_SOL_SOCKET          0xFFFFu
#define WSA_IPPROTO_TCP         6u
#define WSA_IPPROTO_UDP         17u

#define WSA_AF_INET             2u
#define WSA_AF_INET6            23u
#define WSA_SOCK_STREAM         1u
#define WSA_SOCK_DGRAM          2u

#define WSA_SO_REUSEADDR        0x0004u
#define WSA_SO_KEEPALIVE        0x0008u
#define WSA_SO_DONTROUTE        0x0010u
#define WSA_SO_BROADCAST        0x0020u
#define WSA_SO_LINGER           0x0080u
#define WSA_SO_OOBINLINE        0x0100u
#define WSA_SO_SNDBUF           0x1001u
#define WSA_SO_RCVBUF           0x1002u
#define WSA_SO_SNDTIMEO         0x1005u
#define WSA_SO_RCVTIMEO         0x1006u
#define WSA_SO_ERROR            0x1007u
#define WSA_SO_TYPE             0x1008u
#define WSA_SO_EXCLUSIVEADDRUSE 0xFFFFFFFBu
#define WSA_SO_DONTLINGER       0xFFFFFF7Fu
#define WSA_SO_UPDATE_ACCEPT_CONTEXT 0x700Bu
#define WSA_TCP_NODELAY         0x0001u

#define WSA_FIONBIO             0x8004667Eu
#define WSA_FIONREAD            0x4004667Fu
#define WSA_SIOCATMARK          0x40047307u

#define WSA_SIO_GET_BROADCAST_ADDRESS 0x48000005u
#define WSA_SIO_GET_EXTENSION_FUNCTION_POINTER 0xC8000006u
#define WSA_SIO_ROUTING_INTERFACE_QUERY 0xC8000014u
#define WSA_SIO_ADDRESS_LIST_QUERY 0x48000016u
#define WSA_SIO_ADDRESS_LIST_CHANGE 0x28000017u
#define WSA_SIO_BSP_HANDLE 0x4800001Bu
#define WSA_SIO_BSP_HANDLE_SELECT 0x4800001Cu
#define WSA_SIO_BSP_HANDLE_POLL 0x4800001Du
#define WSA_SIO_BASE_HANDLE 0x48000022u
#define WSA_SIO_SET_COMPATIBILITY_MODE 0x9800000Cu

#define WSA_MSG_OOB             0x1
#define WSA_MSG_PEEK            0x2
#define WSA_MSG_DONTROUTE       0x4
#define WSA_MSG_PARTIAL         0x8000

/* WinSock error codes. */
#define WSAEINTR                10004
#define WSAEACCES               10013
#define WSAEFAULT               10014
#define WSAEINVAL               10022
#define WSAEMFILE               10024
#define WSAEWOULDBLOCK          10035
#define WSAEINPROGRESS          10036
#define WSAEALREADY             10037
#define WSAENOTSOCK             10038
#define WSAEDESTADDRREQ         10039
#define WSAEMSGSIZE             10040
#define WSAEPROTONOSUPPORT      10043
#define WSAEOPNOTSUPP           10045
#define WSAEAFNOSUPPORT         10047
#define WSAEADDRINUSE           10048
#define WSAEADDRNOTAVAIL        10049
#define WSAENETDOWN             10050
#define WSAENETUNREACH          10051
#define WSAENETRESET            10052
#define WSAECONNABORTED         10053
#define WSAECONNRESET           10054
#define WSAENOBUFS              10055
#define WSAEISCONN              10056
#define WSAENOTCONN             10057
#define WSAESHUTDOWN            10058
#define WSAETIMEDOUT            10060
#define WSAECONNREFUSED         10061
#define WSAEHOSTUNREACH         10065
#define WSASYSNOTREADY          10091
#define WSAVERNOTSUPPORTED      10092
#define WSANOTINITIALISED       10093
#define WSAHOST_NOT_FOUND       11001
#define WSATRY_AGAIN            11002
#define WSANO_RECOVERY          11003
#define WSANO_DATA              11004

#define WSA_IO_PENDING           997
#define WSA_WAIT_TIMEOUT         258
#define WSA_ERROR_INVALID_HANDLE 6
#define WSA_ERROR_NOT_ENOUGH_MEMORY 8
#define WSA_ERROR_NOT_SUPPORTED 50
#define WSA_ERROR_INVALID_PARAMETER 87
#define WSA_ERROR_NO_DATA 232

#define WSA_INFINITE             0xFFFFFFFFu
#define WSA_COMPLETION_SLICE_MS  20u

#define WSA_HMOD_WS2_32         0x000A2000u
#define WSA_HMOD_MSWSOCK        0x000A2004u

/* Keep guest SOCKET values outside the as-built GHandle range
 * (0x00000100..0x00000900) so a file handle can never be mistaken for a
 * socket by the chained CreateIoCompletionPort/CloseHandle path. */
#define WSA_SOCKET_ID_BASE      0x0B000000u
#define WSA_SOCKET_SLOTS        256u
#define WSA_FD_SETSIZE          64u
#define WSA_HOSTENT_SIZE        16u
#define WSA_ADDRINFO_SIZE       32u
#define WSA_SOCKADDR_IN_SIZE    16u
#define WSA_SOCKADDR_IN6_SIZE   28u
#define WSA_GUID_SIZE           16u
#define WSA_IOCTL_MAX           1024u

typedef struct WsaSocketSlot {
    _Atomic uint32_t guest;
    _Atomic uintptr_t host;
    _Atomic uint32_t accept_context;
    _Atomic uint32_t iocp_port;
    _Atomic uint32_t iocp_key;
} WsaSocketSlot;

typedef struct WsaIocpEvent {
    uint32_t bytes;
    uint32_t key;
    uint32_t overlapped;
    int success;
    int error;
} WsaIocpEvent;

#define WSA_IOCP_PORTS        32u
#define WSA_IOCP_QUEUE_DEPTH  256u

typedef struct WsaIocpPort {
    uint32_t handle;
    int socket_associated;
    unsigned head;
    unsigned tail;
    unsigned count;
    WsaIocpEvent events[WSA_IOCP_QUEUE_DEPTH];
} WsaIocpPort;

#define WSA_PENDING_ACCEPTS   32u

typedef struct WsaPendingAccept {
    int used;
    int cancel;
    uint32_t listener_guest;
    Wc3NetSocket listener_host;
    uint32_t accept_guest;
    Wc3NetSocket accept_host;
    uint32_t output;
    uint32_t output_size;
    uint32_t local_length;
    uint32_t remote_length;
    uint32_t bytes_ptr;
    uint32_t overlapped;
    uint32_t port;
    uint32_t key;
} WsaPendingAccept;

/* Overlapped socket I/O.  The 1.27 LAN client resolves WSARecv/WSASend from
 * ws2_32.dll at runtime, while the accepted-connection class uses overlapped
 * ReadFile/WriteFile on its socket.  Both shapes share this worker; a missing
 * export or an unhandled file-shaped call ends the join a millisecond after
 * REQJOIN leaves the host. */
#define WSA_PENDING_IO        64u
#define WSA_IO_BUFFERS        4u
#define WSA_IO_MAX_BYTES      (1024u * 1024u)

typedef struct WsaPendingIo {
    int used;
    int cancel;
    int is_send;
    uint32_t socket_guest;
    Wc3NetSocket socket_host;
    uint32_t port;
    uint32_t key;
    uint32_t overlapped;
    uint32_t buffer_count;
    uint32_t total_length;
    uint32_t sent;
    int native_flags;
    uint32_t guest_buf[WSA_IO_BUFFERS];
    uint32_t guest_len[WSA_IO_BUFFERS];
    uint8_t *data;
    int data_owned;
} WsaPendingIo;

static WsaSocketSlot g_slots[WSA_SOCKET_SLOTS];
static _Atomic uint32_t g_next_generation;
static const Wc3NetApi *g_net;
static const Wc3ThreadApi *g_thread;
static int g_installed;
static _Thread_local int g_wsa_error;
static uint16_t g_wsa_version;

static pthread_mutex_t g_socket_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_iocp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_accept_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_io_start_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_io_cond = PTHREAD_COND_INITIALIZER;
static WsaIocpPort g_iocp_ports[WSA_IOCP_PORTS];
static WsaPendingAccept g_pending_accepts[WSA_PENDING_ACCEPTS];
static WsaPendingIo g_pending_ios[WSA_PENDING_IO];
static int g_io_worker_started;

static void (*previous_create_iocp)(CPU *c);
static void (*previous_get_queued_completion)(CPU *c);
static void (*previous_close_handle)(CPU *c);

typedef struct WsaFunc {
    const char *name;
    int argc;
    void (*fn)(CPU *c);
} WsaFunc;

typedef struct WsaOrdinal {
    uint16_t ordinal;
    const char *name;
} WsaOrdinal;

static void h_accept(CPU *c);
static void h_bind(CPU *c);
static void h_closesocket(CPU *c);
static void h_connect(CPU *c);
static void h_getpeername(CPU *c);
static void h_getsockname(CPU *c);
static void h_getsockopt(CPU *c);
static void h_htonl(CPU *c);
static void h_htons(CPU *c);
static void h_ioctlsocket(CPU *c);
static void h_inet_addr(CPU *c);
static void h_inet_ntoa(CPU *c);
static void h_listen(CPU *c);
static void h_ntohl(CPU *c);
static void h_ntohs(CPU *c);
static void h_recv(CPU *c);
static void h_recvfrom(CPU *c);
static void h_select(CPU *c);
static void h_send(CPU *c);
static void h_sendto(CPU *c);
static void h_setsockopt(CPU *c);
static void h_shutdown(CPU *c);
static void h_socket(CPU *c);
static void h_gethostbyname(CPU *c);
static void h_gethostname(CPU *c);
static void h_wsagetlasterror(CPU *c);
static void h_wsasetlasterror(CPU *c);
static void h_wsastartup(CPU *c);
static void h_wsacleanup(CPU *c);
static void h_wsafdisset(CPU *c);
static void h_wsaioctl(CPU *c);
static void h_getaddrinfo(CPU *c);
static void h_freeaddrinfo(CPU *c);
static void h_wsaasyncselect(CPU *c);
static void h_wsarecv(CPU *c);
static void h_wsasend(CPU *c);
static void h_wsarecvex(CPU *c);
static void h_accept_ex(CPU *c);
static void h_get_accept_ex_sockaddrs(CPU *c);
static void h_create_iocp(CPU *c);
static void h_get_queued_completion(CPU *c);
static void h_close_handle(CPU *c);

/* Names that both WS2_32 and WSOCK32 export (the 1.27 import set). */
static const WsaFunc g_common_functions[] = {
    { "accept", 3, h_accept },
    { "bind", 3, h_bind },
    { "closesocket", 1, h_closesocket },
    { "connect", 3, h_connect },
    { "getpeername", 3, h_getpeername },
    { "getsockname", 3, h_getsockname },
    { "getsockopt", 5, h_getsockopt },
    { "htonl", 1, h_htonl },
    { "htons", 1, h_htons },
    { "inet_addr", 1, h_inet_addr },
    { "inet_ntoa", 1, h_inet_ntoa },
    { "ioctlsocket", 3, h_ioctlsocket },
    { "listen", 2, h_listen },
    { "ntohl", 1, h_ntohl },
    { "ntohs", 1, h_ntohs },
    { "recv", 4, h_recv },
    { "recvfrom", 6, h_recvfrom },
    { "select", 5, h_select },
    { "send", 4, h_send },
    { "sendto", 6, h_sendto },
    { "setsockopt", 5, h_setsockopt },
    { "shutdown", 2, h_shutdown },
    { "socket", 3, h_socket },
    { "gethostbyname", 1, h_gethostbyname },
    { "gethostname", 2, h_gethostname },
    { "WSAGetLastError", 0, h_wsagetlasterror },
    { "WSASetLastError", 1, h_wsasetlasterror },
    { "WSAStartup", 2, h_wsastartup },
    { "WSACleanup", 0, h_wsacleanup },
    { "__WSAFDIsSet", 2, h_wsafdisset },
    { "WSAAsyncSelect", 4, h_wsaasyncselect },
};

/* WS2_32-only named exports. */
static const WsaFunc g_ws2_functions[] = {
    { "WSAIoctl", 9, h_wsaioctl },
    { "WSARecv", 7, h_wsarecv },
    { "WSASend", 7, h_wsasend },
    { "getaddrinfo", 4, h_getaddrinfo },
    { "freeaddrinfo", 1, h_freeaddrinfo },
};

static const WsaFunc g_mswsock_functions[] = {
    { "AcceptEx", 8, h_accept_ex },
    { "GetAcceptExSockaddrs", 8, h_get_accept_ex_sockaddrs },
    { "WSARecvEx", 4, h_wsarecvex },
};

/* WS2_32 and WSOCK32 disagree at 10/11/12 (ioctlsocket vs inet_addr vs
 * inet_ntoa).  Keeping two tables is the fix for the old-tree stack corruption
 * that happened when game.dll's WS2_32 ordinals were bound through WSOCK32. */
static const WsaOrdinal g_ws2_ordinals[] = {
    { 1, "accept" }, { 2, "bind" }, { 3, "closesocket" }, { 4, "connect" },
    { 5, "getpeername" }, { 6, "getsockname" }, { 7, "getsockopt" },
    { 8, "htonl" }, { 9, "htons" }, { 10, "ioctlsocket" },
    { 11, "inet_addr" }, { 12, "inet_ntoa" }, { 13, "listen" },
    { 14, "ntohl" }, { 15, "ntohs" }, { 16, "recv" }, { 17, "recvfrom" },
    { 18, "select" }, { 19, "send" }, { 20, "sendto" }, { 21, "setsockopt" },
    { 22, "shutdown" }, { 23, "socket" }, { 52, "gethostbyname" },
    { 57, "gethostname" }, { 111, "WSAGetLastError" },
    { 112, "WSASetLastError" }, { 115, "WSAStartup" },
    { 116, "WSACleanup" }, { 151, "__WSAFDIsSet" },
};

static const WsaOrdinal g_wsock32_ordinals[] = {
    { 1, "accept" }, { 2, "bind" }, { 3, "closesocket" }, { 4, "connect" },
    { 5, "getpeername" }, { 6, "getsockname" }, { 7, "getsockopt" },
    { 8, "htonl" }, { 9, "htons" }, { 10, "inet_addr" },
    { 11, "inet_ntoa" }, { 12, "ioctlsocket" }, { 13, "listen" },
    { 14, "ntohl" }, { 15, "ntohs" }, { 16, "recv" }, { 17, "recvfrom" },
    { 18, "select" }, { 19, "send" }, { 20, "sendto" }, { 21, "setsockopt" },
    { 22, "shutdown" }, { 23, "socket" }, { 52, "gethostbyname" },
    { 57, "gethostname" }, { 111, "WSAGetLastError" },
    { 112, "WSASetLastError" }, { 115, "WSAStartup" },
    { 116, "WSACleanup" }, { 151, "__WSAFDIsSet" },
};

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static int ascii_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned ac = (unsigned char)*a++;
        unsigned bc = (unsigned char)*b++;
        if (ac >= 'A' && ac <= 'Z') ac += 'a' - 'A';
        if (bc >= 'A' && bc <= 'Z') bc += 'a' - 'A';
        if (ac != bc) return 0;
    }
    return *a == *b;
}

static int guest_read(uint32_t addr, void *dst, uint32_t size)
{
    if (!size) return 1;
    if (!dst || !wc3_legacy_guest_ok(addr, size)) return 0;
    memcpy(dst, (const void *)(uintptr_t)guest_host_ptr(addr), size);
    return 1;
}

static int guest_write(uint32_t addr, const void *src, uint32_t size)
{
    if (!size) return 1;
    if (!src || !wc3_legacy_guest_ok(addr, size)) return 0;
    memcpy((void *)(uintptr_t)guest_host_ptr(addr), src, size);
    return 1;
}

static int guest_cstr(uint32_t addr, char *dst, uint32_t cap)
{
    if (!dst || cap == 0u || !addr) return 0;
    for (uint32_t i = 0; i + 1u < cap; i++) {
        if (!wc3_legacy_guest_ok(addr + i, 1)) return 0;
        char ch = (char)wc3_legacy_rd8g(addr + i);
        dst[i] = ch;
        if (!ch) return 1;
    }
    dst[cap - 1u] = '\0';
    return 0;
}

static int guest_cstr_write(uint32_t addr, const char *src, uint32_t cap)
{
    if (!src) src = "";
    size_t n = strlen(src);
    if (!addr || n + 1u > cap) return 0;
    if (!wc3_legacy_guest_ok(addr, (uint32_t)n + 1u)) return 0;
    memcpy((void *)(uintptr_t)guest_host_ptr(addr), src, n + 1u);
    return 1;
}

static uint32_t bswap32(uint32_t v)
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

static uint16_t bswap16(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

static int parse_ipv4(const char *text, uint32_t *out)
{
    if (!text || !out) return 0;
    uint32_t parts[4];
    unsigned n = 0;
    const char *p = text;
    while (*p == ' ' || *p == '\t') p++;
    while (n < 4u) {
        if (*p < '0' || *p > '9') return 0;
        uint32_t value = 0;
        unsigned digits = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10u + (uint32_t)(*p - '0');
            if (value > 255u) return 0;
            p++;
            digits++;
        }
        if (!digits) return 0;
        parts[n++] = value;
        if (n == 4u) break;
        if (*p != '.') return 0;
        p++;
    }
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '\0') return 0;
    *out = parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
    return 1;
}

static int format_ipv4(uint32_t value, char *out, uint32_t cap)
{
    if (!out || cap < 16u) return 0;
    int n = snprintf(out, cap, "%u.%u.%u.%u",
                     (unsigned)(value & 0xFFu),
                     (unsigned)((value >> 8) & 0xFFu),
                     (unsigned)((value >> 16) & 0xFFu),
                     (unsigned)((value >> 24) & 0xFFu));
    return n > 0 && (uint32_t)n < cap;
}

static int net_ready(void)
{
    return g_net && g_net->socket && g_net->close && g_net->select &&
           g_net->send && g_net->recv && g_net->sendto && g_net->recvfrom;
}

static int net_error_result(int result)
{
    if (result >= 0) return 0;
    switch (-result) {
    case WC3_NET_ERR_AGAIN:
    case WC3_NET_ERR_WOULDBLOCK: return WSAEWOULDBLOCK;
    case WC3_NET_ERR_INTR: return WSAEINTR;
    case WC3_NET_ERR_BADF:
    case WC3_NET_ERR_NOTSOCK: return WSAENOTSOCK;
    case WC3_NET_ERR_ACCES: return WSAEACCES;
    case WC3_NET_ERR_FAULT: return WSAEFAULT;
    case WC3_NET_ERR_INVAL: return WSAEINVAL;
    case WC3_NET_ERR_MFILE: return WSAEMFILE;
    case WC3_NET_ERR_NOMEM:
    case WC3_NET_ERR_NOBUFS: return WSAENOBUFS;
    case WC3_NET_ERR_CONNREFUSED: return WSAECONNREFUSED;
    case WC3_NET_ERR_CONNRESET: return WSAECONNRESET;
    case WC3_NET_ERR_CONNABORTED: return WSAECONNABORTED;
    case WC3_NET_ERR_HOSTUNREACH: return WSAEHOSTUNREACH;
    case WC3_NET_ERR_NETUNREACH: return WSAENETUNREACH;
    case WC3_NET_ERR_TIMEDOUT: return WSAETIMEDOUT;
    case WC3_NET_ERR_INPROGRESS: return WSAEINPROGRESS;
    case WC3_NET_ERR_ALREADY: return WSAEALREADY;
    case WC3_NET_ERR_MSGSIZE: return WSAEMSGSIZE;
    case WC3_NET_ERR_ADDRINUSE: return WSAEADDRINUSE;
    case WC3_NET_ERR_ADDRNOTAVAIL: return WSAEADDRNOTAVAIL;
    case WC3_NET_ERR_NETDOWN: return WSAENETDOWN;
    case WC3_NET_ERR_NOTCONN: return WSAENOTCONN;
    case WC3_NET_ERR_DESTADDRREQ: return WSAEDESTADDRREQ;
    case WC3_NET_ERR_AFNOSUPPORT: return WSAEAFNOSUPPORT;
    case WC3_NET_ERR_PROTONOSUPPORT: return WSAEPROTONOSUPPORT;
    case WC3_NET_ERR_OPNOTSUPP: return WSAEOPNOTSUPP;
    case WC3_NET_ERR_ISCONN: return WSAEISCONN;
    case WC3_NET_ERR_NODATA:
    case WC3_NET_ERR_NONAME: return WSAHOST_NOT_FOUND;
    case WC3_NET_ERR_PIPE: return WSAECONNABORTED;
    case WC3_NET_ERR_IO: return WSAECONNRESET;
    default: return WSAEINVAL;
    }
}

static uint32_t fail_net(int result)
{
    g_wsa_error = net_error_result(result);
    return WSA_SOCKET_ERROR;
}

static uint32_t fail_wsa(int code)
{
    g_wsa_error = code;
    return WSA_SOCKET_ERROR;
}

static uint32_t fail_bool(int code)
{
    g_wsa_error = code;
    return 0u;
}

static int map_send_flags(uint32_t guest, int *out)
{
    int flags = 0;
    if (guest & WSA_MSG_OOB) flags |= WC3_NET_MSG_OOB;
    if (guest & WSA_MSG_DONTROUTE) flags |= WC3_NET_MSG_DONTROUTE;
    if (guest & ~(WSA_MSG_OOB | WSA_MSG_DONTROUTE)) return 0;
    *out = flags;
    return 1;
}

static int map_recv_flags(uint32_t guest, int allow_partial, int *out)
{
    int flags = 0;
    if (guest & WSA_MSG_OOB) flags |= WC3_NET_MSG_OOB;
    if (guest & WSA_MSG_PEEK) flags |= WC3_NET_MSG_PEEK;
    uint32_t allowed = WSA_MSG_OOB | WSA_MSG_PEEK;
    if (allow_partial) allowed |= WSA_MSG_PARTIAL;
    if (guest & ~allowed) return 0;
    *out = flags;
    return 1;
}

/* ------------------------------------------------------------------ */
/* guest socket table                                                  */
/* ------------------------------------------------------------------ */

static WsaSocketSlot *socket_slot(uint32_t handle)
{
    if (!handle || handle == WSA_SOCKET_ERROR) return NULL;
    if ((handle & 0xFF000000u) != WSA_SOCKET_ID_BASE) return NULL;
    unsigned index = (unsigned)(handle & 0xFFu);
    if (!index) return NULL;
    index--;
    if (index >= WSA_SOCKET_SLOTS) return NULL;
    return &g_slots[index];
}

static int socket_lookup(uint32_t handle, Wc3NetSocket *host)
{
    WsaSocketSlot *slot = socket_slot(handle);
    if (!slot) return 0;
    if (atomic_load_explicit(&slot->guest, memory_order_acquire) != handle)
        return 0;
    *host = (Wc3NetSocket)atomic_load_explicit(&slot->host,
                                               memory_order_relaxed);
    return 1;
}

static int socket_alloc(Wc3NetSocket host, uint32_t *out)
{
    if (!out) return 0;
    pthread_mutex_lock(&g_socket_lock);
    for (unsigned i = 0; i < WSA_SOCKET_SLOTS; i++) {
        WsaSocketSlot *slot = &g_slots[i];
        if (atomic_load_explicit(&slot->guest, memory_order_relaxed) != 0)
            continue;
        uint32_t generation =
            atomic_fetch_add_explicit(&g_next_generation, 1,
                                      memory_order_relaxed) + 1u;
        generation &= 0xFFFFu;
        if (!generation) {
            generation = atomic_fetch_add_explicit(&g_next_generation, 1,
                                                   memory_order_relaxed) + 1u;
            generation &= 0xFFFFu;
        }
        uint32_t handle = WSA_SOCKET_ID_BASE | (generation << 8) | (i + 1u);
        if (handle == WSA_SOCKET_ERROR) continue;
        atomic_store_explicit(&slot->host, host, memory_order_relaxed);
        atomic_store_explicit(&slot->accept_context, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&slot->iocp_port, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->iocp_key, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->guest, handle, memory_order_release);
        *out = handle;
        pthread_mutex_unlock(&g_socket_lock);
        return 1;
    }
    pthread_mutex_unlock(&g_socket_lock);
    return 0;
}

static void socket_release(uint32_t handle)
{
    WsaSocketSlot *slot = socket_slot(handle);
    if (!slot) return;
    pthread_mutex_lock(&g_socket_lock);
    if (atomic_load_explicit(&slot->guest, memory_order_relaxed) != handle) {
        pthread_mutex_unlock(&g_socket_lock);
        return;
    }
    atomic_store_explicit(&slot->host, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->accept_context, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->iocp_port, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->iocp_key, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->guest, 0, memory_order_release);
    pthread_mutex_unlock(&g_socket_lock);
}

static int socket_install_accepted(uint32_t accept_guest,
                                   Wc3NetSocket old_host,
                                   Wc3NetSocket accepted,
                                   uint32_t listener_guest)
{
    WsaSocketSlot *slot = socket_slot(accept_guest);
    if (!slot) return 0;
    pthread_mutex_lock(&g_socket_lock);
    if (atomic_load_explicit(&slot->guest, memory_order_acquire) !=
            accept_guest ||
        (Wc3NetSocket)atomic_load_explicit(&slot->host,
                                           memory_order_relaxed) != old_host) {
        pthread_mutex_unlock(&g_socket_lock);
        return 0;
    }
    atomic_store_explicit(&slot->host, accepted, memory_order_relaxed);
    atomic_store_explicit(&slot->accept_context, listener_guest,
                          memory_order_release);
    pthread_mutex_unlock(&g_socket_lock);
    /* Windows reuses the socket object that AcceptEx was given.  Close the
     * placeholder host socket now that the real accepted connection owns the
     * guest handle. */
    if (old_host && old_host != accepted && g_net)
        (void)g_net->close(g_net->ctx, old_host);
    return 1;
}

static int socket_set_iocp(uint32_t handle, uint32_t port, uint32_t key)
{
    WsaSocketSlot *slot = socket_slot(handle);
    if (!slot) return 0;
    pthread_mutex_lock(&g_socket_lock);
    int ok = atomic_load_explicit(&slot->guest, memory_order_acquire) == handle;
    if (ok) {
        atomic_store_explicit(&slot->iocp_port, port, memory_order_relaxed);
        atomic_store_explicit(&slot->iocp_key, key, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_socket_lock);
    return ok;
}

static int socket_get_iocp(uint32_t handle, uint32_t *port, uint32_t *key)
{
    WsaSocketSlot *slot = socket_slot(handle);
    if (!slot ||
        atomic_load_explicit(&slot->guest, memory_order_acquire) != handle)
        return 0;
    if (port)
        *port = atomic_load_explicit(&slot->iocp_port,
                                     memory_order_relaxed);
    if (key)
        *key = atomic_load_explicit(&slot->iocp_key, memory_order_relaxed);
    return 1;
}

static uint32_t socket_accept_context(uint32_t handle)
{
    WsaSocketSlot *slot = socket_slot(handle);
    if (!slot ||
        atomic_load_explicit(&slot->guest, memory_order_acquire) != handle)
        return 0;
    return atomic_load_explicit(&slot->accept_context, memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/* completion-port bridge                                              */
/* ------------------------------------------------------------------ */

/* The as-built HLE owns the completion-port object and the file-I/O queues.
 * Sockets are not GHandle files, so its CreateIoCompletionPort association
 * rejects them.  This bridge keeps the socket-to-port mapping and a private
 * completion queue, and GetQueuedCompletionStatus checks that queue before
 * delegating the file-I/O wait to the as-built implementation. */
static WsaIocpPort *iocp_find_locked(uint32_t handle)
{
    if (!handle) return NULL;
    for (unsigned i = 0; i < WSA_IOCP_PORTS; i++)
        if (g_iocp_ports[i].handle == handle) return &g_iocp_ports[i];
    return NULL;
}

static int iocp_associate(uint32_t port)
{
    if (!port) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    if (!p) {
        for (unsigned i = 0; i < WSA_IOCP_PORTS; i++) {
            if (g_iocp_ports[i].handle == 0) {
                p = &g_iocp_ports[i];
                break;
            }
        }
    }
    if (!p) {
        pthread_mutex_unlock(&g_iocp_lock);
        return 0;
    }
    if (p->handle != port) {
        p->handle = port;
        p->head = p->tail = p->count = 0;
    }
    p->socket_associated = 1;
    pthread_mutex_unlock(&g_iocp_lock);
    return 1;
}

static int iocp_is_socket_port(uint32_t port)
{
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    int yes = p && p->socket_associated;
    pthread_mutex_unlock(&g_iocp_lock);
    return yes;
}

static int iocp_push(uint32_t port, uint32_t bytes, uint32_t key,
                     uint32_t overlapped, int success, int error)
{
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    if (!p || p->count >= WSA_IOCP_QUEUE_DEPTH) {
#if WC3_DEBUG && WC3_DEBUG_NET
        if (p)
            fprintf(stderr, "[net] IOCP queue full port=%08X ov=%08X\n",
                    (unsigned)port, (unsigned)overlapped);
#endif
        pthread_mutex_unlock(&g_iocp_lock);
        return 0;
    }
    WsaIocpEvent *e = &p->events[p->tail];
    e->bytes = bytes;
    e->key = key;
    e->overlapped = overlapped;
    e->success = success;
    e->error = error;
    p->tail = (p->tail + 1u) % WSA_IOCP_QUEUE_DEPTH;
    p->count++;
    pthread_mutex_unlock(&g_iocp_lock);
    return 1;
}

static int iocp_pop(uint32_t port, WsaIocpEvent *out)
{
    if (!out) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    if (!p || p->count == 0) {
        pthread_mutex_unlock(&g_iocp_lock);
        return 0;
    }
    *out = p->events[p->head];
    p->head = (p->head + 1u) % WSA_IOCP_QUEUE_DEPTH;
    p->count--;
    pthread_mutex_unlock(&g_iocp_lock);
    return 1;
}

static void iocp_close_port(uint32_t port)
{
    if (!port) return;
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    if (p) {
        p->handle = 0;
        p->socket_associated = 0;
        p->head = p->tail = p->count = 0;
    }
    pthread_mutex_unlock(&g_iocp_lock);
}

static void accept_cancel_listener(uint32_t listener)
{
    pthread_mutex_lock(&g_accept_lock);
    for (unsigned i = 0; i < WSA_PENDING_ACCEPTS; i++)
        if (g_pending_accepts[i].used &&
            g_pending_accepts[i].listener_guest == listener)
            g_pending_accepts[i].cancel = 1;
    pthread_mutex_unlock(&g_accept_lock);
}

/* Closing the socket that was passed to AcceptEx cancels the pending
 * operation just like closing the listener does.  The 1.27 host recreates its
 * accept pool each time it returns to the LAN screen; without this the old
 * accepts keep every slot occupied and the next pool is never armed. */
static void accept_cancel_accept(uint32_t accept)
{
    pthread_mutex_lock(&g_accept_lock);
    for (unsigned i = 0; i < WSA_PENDING_ACCEPTS; i++)
        if (g_pending_accepts[i].used &&
            g_pending_accepts[i].accept_guest == accept)
            g_pending_accepts[i].cancel = 1;
    pthread_mutex_unlock(&g_accept_lock);
}

static void accept_cancel_port(uint32_t port)
{
    pthread_mutex_lock(&g_accept_lock);
    for (unsigned i = 0; i < WSA_PENDING_ACCEPTS; i++)
        if (g_pending_accepts[i].used &&
            g_pending_accepts[i].port == port)
            g_pending_accepts[i].cancel = 1;
    pthread_mutex_unlock(&g_accept_lock);
}

static void accept_finish(WsaPendingAccept *e)
{
    pthread_mutex_lock(&g_accept_lock);
    e->used = 0;
    e->cancel = 0;
    pthread_mutex_unlock(&g_accept_lock);
}

static void accept_post_error(WsaPendingAccept *e, int error)
{
    if (e->overlapped &&
        wc3_legacy_guest_ok(e->overlapped, 20u)) {
        wc3_legacy_wr32g(e->overlapped, (uint32_t)error);
        wc3_legacy_wr32g(e->overlapped + 4u, 0u);
    }
    (void)iocp_push(e->port, 0u, e->key, e->overlapped, 0, error);
}

static int accept_thread_main(void *arg)
{
    WsaPendingAccept *e = (WsaPendingAccept *)arg;
    if (!e || !g_net) return 0;

    for (;;) {
        pthread_mutex_lock(&g_accept_lock);
        int cancel = e->cancel;
        Wc3NetSocket listener = e->listener_host;
        pthread_mutex_unlock(&g_accept_lock);
        if (cancel) break;

        Wc3NetFdSet set;
        memset(&set, 0, sizeof set);
        set.count = 1u;
        set.fd[0] = listener;
        int ready = g_net->select(g_net->ctx, &set, NULL, NULL, 200000);
        if (ready < 0) {
            if (ready == -WC3_NET_ERR_INTR) continue;
            pthread_mutex_lock(&g_accept_lock);
            cancel = e->cancel;
            pthread_mutex_unlock(&g_accept_lock);
            if (cancel) break;
            if (ready == -WC3_NET_ERR_BADF ||
                ready == -WC3_NET_ERR_NOTSOCK)
                break;
            accept_post_error(e, net_error_result(ready));
            break;
        }
        if (ready == 0) continue;

        Wc3NetSocket accepted = 0;
        int r = g_net->accept(g_net->ctx, listener, &accepted, NULL, NULL);
        if (r < 0) {
            if (r == -WC3_NET_ERR_AGAIN || r == -WC3_NET_ERR_INTR)
                continue;
            pthread_mutex_lock(&g_accept_lock);
            cancel = e->cancel;
            pthread_mutex_unlock(&g_accept_lock);
            if (cancel) break;
            accept_post_error(e, net_error_result(r));
            break;
        }

        pthread_mutex_lock(&g_accept_lock);
        cancel = e->cancel;
        pthread_mutex_unlock(&g_accept_lock);
        if (cancel) {
            (void)g_net->close(g_net->ctx, accepted);
            break;
        }

        uint8_t local[WC3_NET_ADDR_MAX];
        uint8_t remote[WC3_NET_ADDR_MAX];
        memset(local, 0, sizeof local);
        memset(remote, 0, sizeof remote);
        uint32_t local_length = e->local_length;
        uint32_t remote_length = e->remote_length;
        if (local_length > sizeof local) local_length = sizeof local;
        if (remote_length > sizeof remote) remote_length = sizeof remote;

        int lr = g_net->getsockname(g_net->ctx, accepted, local,
                                    &local_length);
        int rr = lr < 0 ? lr
                        : g_net->getpeername(g_net->ctx, accepted, remote,
                                             &remote_length);
        if (lr < 0 || rr < 0 || local_length > e->local_length ||
            remote_length > e->remote_length) {
            (void)g_net->close(g_net->ctx, accepted);
            accept_post_error(e, net_error_result(lr < 0 ? lr : rr));
            break;
        }

        if (!socket_install_accepted(e->accept_guest, e->accept_host,
                                     accepted, e->listener_guest)) {
            (void)g_net->close(g_net->ctx, accepted);
            accept_post_error(e, WSAENOTSOCK);
            break;
        }

        if (e->output && e->output_size &&
            wc3_legacy_guest_ok(e->output, e->output_size)) {
            wc3_legacy_guest_zero(e->output, e->output_size);
            if (local_length)
                guest_write(e->output, local, local_length);
            if (remote_length)
                guest_write(e->output + e->local_length, remote,
                            remote_length);
        }
        if (e->bytes_ptr && wc3_legacy_guest_ok(e->bytes_ptr, 4u))
            wc3_legacy_wr32g(e->bytes_ptr, 0u);
        if (e->overlapped &&
            wc3_legacy_guest_ok(e->overlapped, 20u)) {
            wc3_legacy_wr32g(e->overlapped, 0u);
            wc3_legacy_wr32g(e->overlapped + 4u, 0u);
        }
        (void)iocp_push(e->port, 0u, e->key, e->overlapped, 1, 0);
        break;
    }

    accept_finish(e);
    return 0;
}

static int accept_start_thread(WsaPendingAccept *e)
{
    if (!e || !g_thread || !g_thread->create) return 0;
    Wc3ThreadDesc desc;
    memset(&desc, 0, sizeof desc);
    desc.name = "wc3-net-accept";
    desc.entry = accept_thread_main;
    desc.arg = e;
    Wc3ThreadHandle handle = 0;
    int rc = g_thread->create(g_thread->ctx, &desc, &handle);
    if (rc != 0) return 0;
    if (g_thread->detach) (void)g_thread->detach(g_thread->ctx, handle);
    return 1;
}

/* ------------------------------------------------------------------ */
/* overlapped WSARecv / WSASend                                        */
/* ------------------------------------------------------------------ */

static int fdset_has(const Wc3NetFdSet *set, Wc3NetSocket fd)
{
    if (!set) return 0;
    uint32_t n = set->count;
    if (n > WC3_NET_FD_SETSIZE) n = WC3_NET_FD_SETSIZE;
    for (uint32_t i = 0; i < n; i++)
        if (set->fd[i] == fd) return 1;
    return 0;
}

static void io_discard_locked(WsaPendingIo *e)
{
    if (!e) return;
    if (e->data_owned) free(e->data);
    e->data = NULL;
    e->data_owned = 0;
    e->used = 0;
    e->cancel = 0;
}

static void io_scatter_locked(WsaPendingIo *e, uint32_t total)
{
    uint32_t offset = 0;
    for (uint32_t i = 0; i < e->buffer_count && offset < total; i++) {
        uint32_t n = e->guest_len[i];
        if (n > total - offset) n = total - offset;
        if (n)
            (void)guest_write(e->guest_buf[i], e->data + offset, n);
        offset += n;
    }
}

static void io_finish_locked(WsaPendingIo *e, uint32_t bytes, int success,
                             int error)
{
    if (!e) return;
    if (!e->cancel) {
        if (e->overlapped && wc3_legacy_guest_ok(e->overlapped, 20u)) {
            wc3_legacy_wr32g(e->overlapped, success ? 0u : (uint32_t)error);
            wc3_legacy_wr32g(e->overlapped + 4u, success ? bytes : 0u);
        }
        /* Do not touch lpNumberOfBytes* or lpFlags here.  The 1.27 client
         * passes addresses of StartReceive/StartSend stack locals; those are
         * dead once the pending call returns.  The byte count travels in the
         * IOCP completion and the OVERLAPPED result, which is what the game
         * reads. */
        (void)iocp_push(e->port, bytes, e->key, e->overlapped, success,
                        error);
    }
    io_discard_locked(e);
}

static void io_cancel_socket(uint32_t handle)
{
    int any = 0;
    pthread_mutex_lock(&g_io_lock);
    for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
        WsaPendingIo *e = &g_pending_ios[i];
        if (e->used && e->socket_guest == handle) {
            e->cancel = 1;
            any = 1;
        }
    }
    if (any) pthread_cond_broadcast(&g_io_cond);
    pthread_mutex_unlock(&g_io_lock);
}

static void io_cancel_port(uint32_t port)
{
    int any = 0;
    pthread_mutex_lock(&g_io_lock);
    for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
        WsaPendingIo *e = &g_pending_ios[i];
        if (e->used && e->port == port) {
            e->cancel = 1;
            any = 1;
        }
    }
    if (any) pthread_cond_broadcast(&g_io_cond);
    pthread_mutex_unlock(&g_io_lock);
}

/* One native worker owns every pending overlapped socket operation.  It
 * polls only sockets with outstanding work and then posts a completion with
 * the socket's completion key, matching the IOCP contract the 1.27 client
 * expects from WSARecv/WSASend. */
static int io_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        Wc3NetFdSet read_set;
        Wc3NetFdSet write_set;
        int active = 0;
#if WC3_DEBUG && WC3_DEBUG_NET
        /* The guest handle whose read was waiting when select() timed out: a
         * stall is only useful if it names the socket that went silent. */
        uint32_t pending_read_guest = WS2_TRACE_NO_HANDLE;
#endif
        memset(&read_set, 0, sizeof read_set);
        memset(&write_set, 0, sizeof write_set);

        pthread_mutex_lock(&g_io_lock);
        for (;;) {
            active = 0;
#if WC3_DEBUG && WC3_DEBUG_NET
            pending_read_guest = WS2_TRACE_NO_HANDLE;
#endif
            for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
                WsaPendingIo *e = &g_pending_ios[i];
                if (!e->used) continue;
                Wc3NetSocket current = 0;
                if (e->cancel || !socket_lookup(e->socket_guest, &current) ||
                    current != e->socket_host) {
                    io_discard_locked(e);
                    continue;
                }
                active++;
#if WC3_DEBUG && WC3_DEBUG_NET
                if (!e->is_send && pending_read_guest == WS2_TRACE_NO_HANDLE)
                    pending_read_guest = e->socket_guest;
#endif
                Wc3NetFdSet *set = e->is_send ? &write_set : &read_set;
                if (set->count < WC3_NET_FD_SETSIZE)
                    set->fd[set->count++] = e->socket_host;
            }
            if (active) break;
            memset(&read_set, 0, sizeof read_set);
            memset(&write_set, 0, sizeof write_set);
            pthread_cond_wait(&g_io_cond, &g_io_lock);
        }
        pthread_mutex_unlock(&g_io_lock);

        int ready = g_net->select(g_net->ctx,
                                  read_set.count ? &read_set : NULL,
                                  write_set.count ? &write_set : NULL,
                                  NULL, 20000);
        if (ready < 0) {
            if (ready == -WC3_NET_ERR_INTR) continue;
            pthread_mutex_lock(&g_io_lock);
            for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
                WsaPendingIo *e = &g_pending_ios[i];
                if (!e->used || e->cancel) continue;
                Wc3NetSocket current = 0;
                if (!socket_lookup(e->socket_guest, &current) ||
                    current != e->socket_host)
                    io_finish_locked(e, 0u, 0, WSAENOTSOCK);
                else
                    io_finish_locked(e, 0u, 0, net_error_result(ready));
            }
            pthread_mutex_unlock(&g_io_lock);
            continue;
        }
        if (ready == 0) {
            /* The worker polls with a 20 ms timeout (the value passed to the
             * platform select is microseconds), so a timeout is ordinary and
             * is not an idle signal; idle time is measured from the traffic in
             * ws2_trace_xfer instead. */
            continue;
        }

        unsigned char done[WSA_PENDING_IO];
        memset(done, 0, sizeof done);
        for (;;) {
            unsigned index = WSA_PENDING_IO;
            pthread_mutex_lock(&g_io_lock);
            for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
                WsaPendingIo *e = &g_pending_ios[i];
                if (!e->used || done[i]) continue;
                if (!fdset_has(e->is_send ? &write_set : &read_set,
                               e->socket_host))
                    continue;
                index = i;
                break;
            }
            if (index == WSA_PENDING_IO) {
                pthread_mutex_unlock(&g_io_lock);
                break;
            }
            done[index] = 1;
            WsaPendingIo *e = &g_pending_ios[index];
            if (e->cancel) {
                io_discard_locked(e);
                pthread_mutex_unlock(&g_io_lock);
                continue;
            }
            Wc3NetSocket current = 0;
            if (!socket_lookup(e->socket_guest, &current) ||
                current != e->socket_host) {
                io_finish_locked(e, 0u, 0, WSAENOTSOCK);
                pthread_mutex_unlock(&g_io_lock);
                continue;
            }

            int is_send = e->is_send;
            Wc3NetSocket host = e->socket_host;
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
            uint32_t guest_handle = e->socket_guest;
#endif
            uint8_t *data = e->data;
            uint32_t total = e->total_length;
            uint32_t sent = e->sent;
            int native_flags = e->native_flags;
            pthread_mutex_unlock(&g_io_lock);

            if (is_send) {
                uint32_t moved = 0;
                if (sent < total) {
                    int r = g_net->send(g_net->ctx, host, data + sent,
                                        total - sent, native_flags, &moved);
                    if (r < 0) {
                        if (r == -WC3_NET_ERR_AGAIN ||
                            r == -WC3_NET_ERR_WOULDBLOCK ||
                            r == -WC3_NET_ERR_INTR)
                            continue;
#if WC3_DEBUG && WC3_DEBUG_NET
                        ws2_trace_error(guest_handle, 0,
                                        net_error_result(r));
#endif
                        pthread_mutex_lock(&g_io_lock);
                        if (e->used)
                            io_finish_locked(e, 0u, 0, net_error_result(r));
                        pthread_mutex_unlock(&g_io_lock);
                        continue;
                    }
                    if (moved == 0) {
#if WC3_DEBUG && WC3_DEBUG_NET
                        ws2_trace_error(guest_handle, 0, WSAECONNRESET);
#endif
                        pthread_mutex_lock(&g_io_lock);
                        if (e->used)
                            io_finish_locked(e, 0u, 0, WSAECONNRESET);
                        pthread_mutex_unlock(&g_io_lock);
                        continue;
                    }
                    sent += moved;
                }
                pthread_mutex_lock(&g_io_lock);
                if (e->used) {
                    e->sent = sent;
                    if (sent >= total)
                        io_finish_locked(e, sent, 1, 0);
                }
                pthread_mutex_unlock(&g_io_lock);
            } else {
                uint32_t moved = 0;
                int r = g_net->recv(g_net->ctx, host, data, total,
                                    native_flags, &moved);
                if (r < 0) {
                    if (r == -WC3_NET_ERR_AGAIN ||
                        r == -WC3_NET_ERR_WOULDBLOCK ||
                        r == -WC3_NET_ERR_INTR)
                        continue;
#if WC3_DEBUG && WC3_DEBUG_NET
                    ws2_trace_error(guest_handle, 1, net_error_result(r));
#endif
                    pthread_mutex_lock(&g_io_lock);
                    if (e->used)
                        io_finish_locked(e, 0u, 0, net_error_result(r));
                    pthread_mutex_unlock(&g_io_lock);
                    continue;
                }
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
                if (moved > total) moved = total;
                if (moved)
                    debug_dump_packet("recv", guest_handle, data, moved);
#if WC3_DEBUG_NET
                /* A zero-byte completion on a non-empty request is Winsock's
                 * graceful-close signal (peer FIN), not "nothing arrived".
                 * Nothing in the build said which of the two it was. */
                else if (total)
                    ws2_trace_peer_close(guest_handle, total);
#endif
#endif
                pthread_mutex_lock(&g_io_lock);
                if (e->used) {
                    if (moved > total) moved = total;
                    /* A single WSABUF receives straight into guest memory;
                     * only a gathered multi-buffer request needs scattering. */
                    if (e->data_owned) io_scatter_locked(e, moved);
                    io_finish_locked(e, moved, 1, 0);
                }
                pthread_mutex_unlock(&g_io_lock);
            }
        }
    }
    return 0;
}

static int io_ensure_worker(void)
{
    if (!g_thread || !g_thread->create) return 0;
    pthread_mutex_lock(&g_io_start_lock);
    if (!g_io_worker_started) {
        Wc3ThreadDesc desc;
        memset(&desc, 0, sizeof desc);
        desc.name = "wc3-net-io";
        desc.entry = io_worker_main;
        desc.arg = NULL;
        Wc3ThreadHandle handle = 0;
        if (g_thread->create(g_thread->ctx, &desc, &handle) != 0) {
            pthread_mutex_unlock(&g_io_start_lock);
            return 0;
        }
        if (g_thread->detach) (void)g_thread->detach(g_thread->ctx, handle);
        g_io_worker_started = 1;
    }
    pthread_mutex_unlock(&g_io_start_lock);
    return 1;
}

static int io_parse_buffers(uint32_t buffers, uint32_t count,
                            WsaPendingIo *e, int *error)
{
    if (error) *error = WSAEFAULT;
    if (!e || !count || count > WSA_IO_BUFFERS) {
        if (error) *error = WSAEINVAL;
        return 0;
    }
    if (!buffers || !wc3_legacy_guest_ok(buffers, count * 8u)) return 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t desc = buffers + i * 8u;
        uint32_t len = 0;
        uint32_t ptr = 0;
        if (!guest_read(desc, &len, 4u) ||
            !guest_read(desc + 4u, &ptr, 4u))
            return 0;
        if (len) {
            if (!ptr || !wc3_legacy_guest_ok(ptr, len))
                return 0;
            if (len > WSA_IO_MAX_BYTES - total) {
                if (error) *error = WSAENOBUFS;
                return 0;
            }
            total += len;
        }
        e->guest_len[i] = len;
        e->guest_buf[i] = ptr;
    }
    e->buffer_count = count;
    e->total_length = total;
    return 1;
}

/* Arm a fully parsed request on the shared worker.  The caller owns
 * request->data until success.  Returns 1 when armed, 0 when the worker is
 * missing, -1 when all slots are busy. */
static int io_arm(const WsaPendingIo *request)
{
    if (!io_ensure_worker()) return 0;
    WsaPendingIo *e = NULL;
    pthread_mutex_lock(&g_io_lock);
    for (unsigned i = 0; i < WSA_PENDING_IO; i++) {
        if (!g_pending_ios[i].used) {
            e = &g_pending_ios[i];
            break;
        }
    }
    if (e) {
        *e = *request;
        e->used = 1;
        pthread_cond_broadcast(&g_io_cond);
    }
    pthread_mutex_unlock(&g_io_lock);
    return e ? 1 : -1;
}

static void io_submit(CPU *c, int is_send)
{
    uint32_t handle = wc3_legacy_arg32(c, 0);
    Wc3NetSocket host = 0;
    if (!socket_lookup(handle, &host)) {
        c->eax = fail_wsa(WSAENOTSOCK);
        return;
    }
    uint32_t buffers = wc3_legacy_arg32(c, 1);
    uint32_t count = wc3_legacy_arg32(c, 2);
    uint32_t bytes_ptr = wc3_legacy_arg32(c, 3);
    uint32_t flags_arg = wc3_legacy_arg32(c, 4);
    uint32_t overlapped = wc3_legacy_arg32(c, 5);
    uint32_t completion = wc3_legacy_arg32(c, 6);

    if (completion) {
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }
    if (!overlapped || !wc3_legacy_guest_ok(overlapped, 20u)) {
        c->eax = fail_wsa(WSAEINVAL);
        return;
    }
    if (bytes_ptr && !wc3_legacy_guest_ok(bytes_ptr, 4u)) {
        c->eax = fail_wsa(WSAEFAULT);
        return;
    }

    int native_flags = 0;
    if (is_send) {
        if (!map_send_flags(flags_arg, &native_flags)) {
            c->eax = fail_wsa(WSAEOPNOTSUPP);
            return;
        }
    } else {
        uint32_t guest_flags = 0;
        if (!flags_arg || !guest_read(flags_arg, &guest_flags, 4u)) {
            c->eax = fail_wsa(WSAEFAULT);
            return;
        }
        if (!map_recv_flags(guest_flags, 0, &native_flags)) {
            c->eax = fail_wsa(WSAEOPNOTSUPP);
            return;
        }
    }

    uint32_t port = 0;
    uint32_t key = 0;
    if (!socket_get_iocp(handle, &port, &key) || !port) {
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr,
                "[net] %s handle=%08X -> no completion port\n",
                is_send ? "WSASend" : "WSARecv", (unsigned)handle);
#endif
        c->eax = fail_wsa(WSAEOPNOTSUPP);
        return;
    }

    WsaPendingIo parsed;
    memset(&parsed, 0, sizeof parsed);
    int parse_error = WSAEFAULT;
    if (!io_parse_buffers(buffers, count, &parsed, &parse_error)) {
        c->eax = fail_wsa(parse_error);
        return;
    }

    /* The 1.27 network path uses one WSABUF.  Receive straight into guest
     * memory and send straight from it; only a gathered multi-buffer request
     * needs a temporary host buffer. */
    uint8_t *data = NULL;
    int data_owned = 0;
    if (parsed.buffer_count == 1u && parsed.total_length > 0u) {
        data = (uint8_t *)guest_host_ptr(parsed.guest_buf[0]);
    } else {
        uint32_t alloc = parsed.total_length ? parsed.total_length : 1u;
        data = (uint8_t *)malloc(alloc);
        if (!data) {
            c->eax = fail_wsa(WSAENOBUFS);
            return;
        }
        data_owned = 1;
        if (is_send) {
            uint32_t offset = 0;
            for (uint32_t i = 0; i < parsed.buffer_count; i++) {
                uint32_t len = parsed.guest_len[i];
                if (!len) continue;
                if (!guest_read(parsed.guest_buf[i], data + offset, len)) {
                    free(data);
                    c->eax = fail_wsa(WSAEFAULT);
                    return;
                }
                offset += len;
            }
        }
    }

#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    if (is_send && parsed.total_length)
        debug_dump_packet("send", handle, data, parsed.total_length);
#endif
#if WC3_DEBUG && WC3_DEBUG_NET
    /* Whose caller posted this I/O.  The completion runs on the io worker,
     * where the guest stack is gone, so the attribution has to be taken now. */
    ws2_trace_chain(is_send ? "wsasend" : "wsarecv", handle, c,
                    parsed.total_length, 0u);
#endif

    /* Publish the initial zeroes now, while the caller's stack frame is still
     * alive.  Completion must not write these in/out parameters again: the
     * 1.27 client points them at StartReceive/StartSend stack locals. */
    if (bytes_ptr) wc3_legacy_wr32g(bytes_ptr, 0u);
    if (!is_send) wc3_legacy_wr32g(flags_arg, 0u);

    WsaPendingIo request;
    memset(&request, 0, sizeof request);
    request.is_send = is_send;
    request.socket_guest = handle;
    request.socket_host = host;
    request.port = port;
    request.key = key;
    request.overlapped = overlapped;
    request.buffer_count = parsed.buffer_count;
    request.total_length = parsed.total_length;
    request.native_flags = native_flags;
    memcpy(request.guest_buf, parsed.guest_buf, sizeof request.guest_buf);
    memcpy(request.guest_len, parsed.guest_len, sizeof request.guest_len);
    request.data = data;
    request.data_owned = data_owned;

    int armed = io_arm(&request);
    if (armed != 1) {
        if (data_owned) free(data);
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] %s handle=%08X -> %s\n",
                is_send ? "WSASend" : "WSARecv", (unsigned)handle,
                armed == 0 ? "no io worker" : "no free slot");
#endif
        c->eax = fail_wsa(WSAENOBUFS);
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr,
            "[net] %s handle=%08X bufs=%u len=%u ov=%08X -> pending\n",
            is_send ? "WSASend" : "WSARecv", (unsigned)handle,
            (unsigned)count, (unsigned)parsed.total_length,
            (unsigned)overlapped);
    WS2_TRACE_CALL(c, handle, is_send ? WS2_CALL_WSASEND : WS2_CALL_WSARECV,
                   (int32_t)parsed.total_length, count, overlapped);
#endif
    g_wsa_error = WSA_IO_PENDING;
    c->eax = WSA_SOCKET_ERROR;
}

static void h_wsarecv(CPU *c) { io_submit(c, 0); }
static void h_wsasend(CPU *c) { io_submit(c, 1); }

/*
 * The accepted-connection class in 1.27 uses overlapped ReadFile/WriteFile on
 * its socket, while the client class resolves WSARecv/WSASend from ws2_32.dll.
 * The as-built KERNEL32 handler only knows the file-handle table, so a socket
 * handle here used to fail with ERROR_INVALID_HANDLE and the host closed the
 * PC connection before answering the join request.  Feed both shapes into the
 * same worker so the IOCP completion path is identical.
 */
static void (*previous_read_file)(CPU *c);
static void (*previous_write_file)(CPU *c);

static void socket_file_io(CPU *c, int is_send)
{
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t buffer = wc3_legacy_arg32(c, 1);
    uint32_t length = wc3_legacy_arg32(c, 2);
    uint32_t bytes_ptr = wc3_legacy_arg32(c, 3);
    uint32_t overlapped = wc3_legacy_arg32(c, 4);

    Wc3NetSocket host = 0;
    if (!socket_lookup(handle, &host)) {
        void (*previous)(CPU *) = is_send ? previous_write_file
                                          : previous_read_file;
        if (previous) previous(c);
        else {
            wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_HANDLE);
            c->eax = 0;
        }
        return;
    }

    if (bytes_ptr && !wc3_legacy_guest_ok(bytes_ptr, 4u)) {
        wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_PARAMETER);
        c->eax = 0;
        return;
    }
    if (length && (!buffer || !wc3_legacy_guest_ok(buffer, length))) {
        wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_PARAMETER);
        c->eax = 0;
        return;
    }
    if (length > WSA_IO_MAX_BYTES) {
        wc3_legacy_set_last_error(c, WSA_ERROR_NOT_ENOUGH_MEMORY);
        c->eax = 0;
        return;
    }

    if (!overlapped) {
        /* The LAN classes always pass an OVERLAPPED, but a socket can reach
         * the chained KERNEL32 row from other code.  Keep the synchronous
         * form real instead of pretending it succeeded. */
        if (is_send) {
            uint32_t total = 0;
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
            if (length)
                debug_dump_packet("send", handle,
                                  (const void *)(uintptr_t)guest_host_ptr(buffer), length);
#endif
            while (total < length) {
                uint32_t moved = 0;
                int r = g_net->send(g_net->ctx, host,
                                    (const uint8_t *)(uintptr_t)guest_host_ptr(buffer) + total,
                                    length - total, 0, &moved);
                if (r < 0) {
                    if (r == -WC3_NET_ERR_AGAIN ||
                        r == -WC3_NET_ERR_WOULDBLOCK ||
                        r == -WC3_NET_ERR_INTR) {
                        if (total) break;
                        wc3_legacy_set_last_error(c, WSA_ERROR_NO_DATA);
                    } else {
                        wc3_legacy_set_last_error(c,
                            (uint32_t)net_error_result(r));
                    }
                    c->eax = 0;
                    return;
                }
                if (!moved) {
                    wc3_legacy_set_last_error(c, WSA_ERROR_NO_DATA);
                    c->eax = 0;
                    return;
                }
                total += moved;
            }
            if (bytes_ptr) wc3_legacy_wr32g(bytes_ptr, total);
            c->eax = 1;
        } else {
            uint32_t moved = 0;
            uint8_t dummy = 0;
            void *dst = length ? (void *)(uintptr_t)guest_host_ptr(buffer) : (void *)&dummy;
            int r = g_net->recv(g_net->ctx, host, dst,
                                length, 0, &moved);
            if (r < 0) {
                if (r == -WC3_NET_ERR_AGAIN ||
                    r == -WC3_NET_ERR_WOULDBLOCK ||
                    r == -WC3_NET_ERR_INTR)
                    wc3_legacy_set_last_error(c, WSA_ERROR_NO_DATA);
                else
                    wc3_legacy_set_last_error(c, (uint32_t)net_error_result(r));
                c->eax = 0;
                return;
            }
            if (bytes_ptr) wc3_legacy_wr32g(bytes_ptr, moved);
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
            if (moved)
                debug_dump_packet("recv", handle,
                                  (const void *)(uintptr_t)guest_host_ptr(buffer), moved);
#endif
#if WC3_DEBUG && WC3_DEBUG_NET
            /* A successful zero-byte read into a non-empty buffer is FIN; the
             * overlapped path reports the same thing from the io worker. */
            if (!moved && length) ws2_trace_peer_close(handle, length);
#endif
            c->eax = 1;
        }
        return;
    }

    if (!wc3_legacy_guest_ok(overlapped, 20u)) {
        wc3_legacy_set_last_error(c, WSA_ERROR_INVALID_PARAMETER);
        c->eax = 0;
        return;
    }

    uint32_t port = 0;
    uint32_t key = 0;
    if (!socket_get_iocp(handle, &port, &key) || !port) {
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr,
                "[net] %s handle=%08X -> no completion port\n",
                is_send ? "WriteFile" : "ReadFile", (unsigned)handle);
#endif
        wc3_legacy_set_last_error(c, WSA_ERROR_NOT_SUPPORTED);
        c->eax = 0;
        return;
    }

    WsaPendingIo request;
    memset(&request, 0, sizeof request);
    request.is_send = is_send;
    request.socket_guest = handle;
    request.socket_host = host;
    request.port = port;
    request.key = key;
    request.overlapped = overlapped;
    request.buffer_count = 1u;
    request.total_length = length;
    request.native_flags = 0;
    request.guest_buf[0] = buffer;
    request.guest_len[0] = length;
    if (length) {
        request.data = (uint8_t *)(uintptr_t)guest_host_ptr(buffer);
    } else {
        request.data = (uint8_t *)malloc(1u);
        if (!request.data) {
            wc3_legacy_set_last_error(c, WSA_ERROR_NOT_ENOUGH_MEMORY);
            c->eax = 0;
            return;
        }
        request.data_owned = 1;
    }

#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    if (is_send && length)
        debug_dump_packet("send", handle,
                          (const void *)(uintptr_t)guest_host_ptr(buffer), length);
#endif

    /* Overlapped ReadFile/WriteFile do not use lpNumberOfBytes*.  The guest
     * passes NULL here, but zero a non-NULL slot before the frame dies. */
    if (bytes_ptr) wc3_legacy_wr32g(bytes_ptr, 0u);

    int armed = io_arm(&request);
    if (armed != 1) {
        if (request.data_owned) free(request.data);
#if WC3_DEBUG && WC3_DEBUG_NET
        fprintf(stderr, "[net] %s handle=%08X -> %s\n",
                is_send ? "WriteFile" : "ReadFile", (unsigned)handle,
                armed == 0 ? "no io worker" : "no free slot");
#endif
        wc3_legacy_set_last_error(c, WSA_ERROR_NOT_ENOUGH_MEMORY);
        c->eax = 0;
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] %s handle=%08X len=%u ov=%08X -> pending\n",
            is_send ? "WriteFile" : "ReadFile", (unsigned)handle,
            (unsigned)length, (unsigned)overlapped);
#endif
    wc3_legacy_set_last_error(c, WSA_IO_PENDING);
    c->eax = 0;
}

static void h_read_file(CPU *c) { socket_file_io(c, 0); }
static void h_write_file(CPU *c) { socket_file_io(c, 1); }

/* ------------------------------------------------------------------ */
/* guest sockaddr / hostent / addrinfo helpers                         */
/* ------------------------------------------------------------------ */

static void write_sockaddr_in(uint32_t guest, uint32_t address, uint16_t port)
{
    uint8_t raw[WSA_SOCKADDR_IN_SIZE];
    memset(raw, 0, sizeof raw);
    raw[0] = (uint8_t)(WSA_AF_INET & 0xFFu);
    raw[1] = (uint8_t)(WSA_AF_INET >> 8);
    raw[2] = (uint8_t)(port & 0xFFu);
    raw[3] = (uint8_t)(port >> 8);
    memcpy(raw + 4, &address, sizeof address);
    guest_write(guest, raw, sizeof raw);
}

static int read_sockaddr_in(uint32_t guest, uint32_t length,
                            uint32_t *address, uint16_t *port)
{
    if (!guest || length < WSA_SOCKADDR_IN_SIZE) return 0;
    uint8_t raw[WSA_SOCKADDR_IN_SIZE];
    if (!guest_read(guest, raw, sizeof raw)) return 0;
    uint16_t family = (uint16_t)(raw[0] | (raw[1] << 8));
    if (family != WSA_AF_INET) return 0;
    if (port) *port = (uint16_t)(raw[2] | (raw[3] << 8));
    if (address) memcpy(address, raw + 4, sizeof *address);
    return 1;
}

static uint32_t alloc_hostent(const char *name, const uint32_t *addresses,
                              uint32_t count)
{
    if (!name || !addresses || !count) return 0;

    uint32_t hostent = wc3_legacy_guest_alloc0(WSA_HOSTENT_SIZE);
    uint32_t name_copy = wc3_legacy_guest_alloc0((uint32_t)strlen(name) + 1u);
    uint32_t aliases = wc3_legacy_guest_alloc0(4u);
    uint32_t addr_list = wc3_legacy_guest_alloc0((count + 1u) * 4u);
    if (!hostent || !name_copy || !aliases || !addr_list) {
        if (hostent) wc3_legacy_guest_free(hostent);
        if (name_copy) wc3_legacy_guest_free(name_copy);
        if (aliases) wc3_legacy_guest_free(aliases);
        if (addr_list) wc3_legacy_guest_free(addr_list);
        return 0;
    }

    guest_cstr_write(name_copy, name, (uint32_t)strlen(name) + 1u);
    wc3_legacy_wr32g(hostent + 0, name_copy);
    wc3_legacy_wr32g(hostent + 4, aliases);
    wc3_legacy_wr16g(hostent + 8, (uint16_t)WSA_AF_INET);
    wc3_legacy_wr16g(hostent + 10, 4u);
    wc3_legacy_wr32g(hostent + 12, addr_list);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr = wc3_legacy_guest_alloc0(4u);
        if (!addr) {
            wc3_legacy_guest_free(hostent);
            wc3_legacy_guest_free(name_copy);
            wc3_legacy_guest_free(aliases);
            wc3_legacy_guest_free(addr_list);
            return 0;
        }
        wc3_legacy_wr32g(addr, addresses[i]);
        wc3_legacy_wr32g(addr_list + i * 4u, addr);
    }
    wc3_legacy_wr32g(addr_list + count * 4u, 0);
    return hostent;
}

static void free_guest_addrinfo(uint32_t head)
{
    uint32_t p = head;
    unsigned guard = 0;
    while (p && guard++ < 64u) {
        if (!wc3_legacy_guest_ok(p, WSA_ADDRINFO_SIZE)) break;
        uint32_t next = wc3_legacy_rd32g(p + 28);
        uint32_t canon = wc3_legacy_rd32g(p + 24);
        uint32_t addr = wc3_legacy_rd32g(p + 20);
        if (canon) wc3_legacy_guest_free(canon);
        if (addr) wc3_legacy_guest_free(addr);
        wc3_legacy_guest_free(p);
        p = next;
    }
}

static uint32_t gai_error_code(int net_result)
{
    if (net_result >= 0) return 0;
    switch (-net_result) {
    case WC3_NET_ERR_AGAIN: return WSATRY_AGAIN;
    case WC3_NET_ERR_NONAME:
    case WC3_NET_ERR_NODATA: return WSAHOST_NOT_FOUND;
    case WC3_NET_ERR_NOMEM:
    case WC3_NET_ERR_NOBUFS: return WSAENOBUFS;
    case WC3_NET_ERR_AFNOSUPPORT: return WSAEAFNOSUPPORT;
    case WC3_NET_ERR_PROTONOSUPPORT: return WSAEPROTONOSUPPORT;
    case WC3_NET_ERR_INVAL: return WSAEINVAL;
    default: return WSANO_RECOVERY;
    }
}

static int map_family(uint32_t guest_family, int *out)
{
    switch (guest_family) {
    case 0: *out = WC3_NET_AF_UNSPEC; return 1;
    case WSA_AF_INET: *out = WC3_NET_AF_INET; return 1;
    case WSA_AF_INET6: *out = WC3_NET_AF_INET6; return 1;
    default: return 0;
    }
}

static int map_socktype(uint32_t guest_type, int *out)
{
    if (guest_type == WSA_SOCK_STREAM) { *out = WC3_NET_SOCK_STREAM; return 1; }
    if (guest_type == WSA_SOCK_DGRAM) { *out = WC3_NET_SOCK_DGRAM; return 1; }
    return 0;
}

static int local_ipv4_addresses(uint32_t *addresses, uint32_t cap,
                                uint32_t *count)
{
    if (!g_net || !g_net->interfaces || !addresses || !count) return 0;
    Wc3NetInterface interfaces[32];
    uint32_t n = 0;
    int r = g_net->interfaces(g_net->ctx, interfaces, 32u, &n);
    if (r < 0) return 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < n && out < cap; i++) {
        if ((interfaces[i].flags & WC3_NET_IF_UP) &&
            !(interfaces[i].flags & WC3_NET_IF_LOOPBACK))
            addresses[out++] = interfaces[i].address;
    }
    for (uint32_t i = 0; i < n && out < cap; i++) {
        if (interfaces[i].flags & WC3_NET_IF_LOOPBACK)
            addresses[out++] = interfaces[i].address;
    }
    *count = out;
    return out > 0;
}

static int resolve_ipv4(const char *node, uint32_t *addresses, uint32_t cap,
                        uint32_t *count)
{
    *count = 0;
    if (!g_net || !g_net->resolve) return 0;

    char hostname[256];
    hostname[0] = '\0';
    if (g_net->hostname) g_net->hostname(g_net->ctx, hostname, sizeof hostname);

    if (!node || !node[0] || (hostname[0] && ascii_ieq(node, hostname))) {
        if (local_ipv4_addresses(addresses, cap, count)) return 1;
    }
    if (node && ascii_ieq(node, "localhost")) {
        if (cap) {
            addresses[0] = 0x0100007Fu; /* 127.0.0.1 in memory order */
            *count = 1;
            return 1;
        }
        return 0;
    }

    uint32_t numeric;
    if (node && parse_ipv4(node, &numeric)) {
        if (cap) {
            addresses[0] = numeric;
            *count = 1;
            return 1;
        }
        return 0;
    }

    Wc3NetResolveHints hints;
    memset(&hints, 0, sizeof hints);
    hints.family = WC3_NET_AF_INET;
    hints.socktype = WC3_NET_SOCK_STREAM;
    Wc3NetAddrInfo info[16];
    uint32_t n = 0;
    int r = g_net->resolve(g_net->ctx, node, NULL, &hints, info, 16u, &n);
    if (r < 0) return 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < n && out < cap; i++) {
        if (info[i].family != WC3_NET_AF_INET ||
            info[i].addr_length < WSA_SOCKADDR_IN_SIZE)
            continue;
        uint32_t addr = 0;
        memcpy(&addr, info[i].addr + 4, sizeof addr);
        addresses[out++] = addr;
    }
    *count = out;
    return out > 0;
}

/* ------------------------------------------------------------------ */
/* socket calls                                                        */
/* ------------------------------------------------------------------ */

static uint32_t socket_from_arg(CPU *c, unsigned index, Wc3NetSocket *host)
{
    uint32_t handle = wc3_legacy_arg32(c, index);
    if (!socket_lookup(handle, host)) {
        g_wsa_error = WSAENOTSOCK;
        return 0;
    }
    return handle;
}

static void h_socket(CPU *c)
{
    uint32_t family = wc3_legacy_arg32(c, 0);
    uint32_t type = wc3_legacy_arg32(c, 1);
    uint32_t protocol = wc3_legacy_arg32(c, 2);
    int nfamily, ntype;
    if (!map_family(family, &nfamily)) {
        c->eax = fail_wsa(WSAEAFNOSUPPORT);
        return;
    }
    if (nfamily == WC3_NET_AF_UNSPEC) {
        c->eax = fail_wsa(WSAEAFNOSUPPORT);
        return;
    }
    if (!map_socktype(type, &ntype)) {
        c->eax = fail_wsa(WSAEPROTONOSUPPORT);
        return;
    }
    if (!net_ready()) {
        c->eax = fail_wsa(WSASYSNOTREADY);
        return;
    }

    Wc3NetSocket host = 0;
    int r = g_net->socket(g_net->ctx, nfamily, ntype, (int)protocol, &host);
    if (r < 0) {
        c->eax = fail_net(r);
        return;
    }
    uint32_t guest = 0;
    if (!socket_alloc(host, &guest)) {
        (void)g_net->close(g_net->ctx, host);
        c->eax = fail_wsa(WSAENOBUFS);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_NET
    fprintf(stderr, "[net] socket(%u,%u,%u) -> %08X\n",
            (unsigned)family, (unsigned)type, (unsigned)protocol,
            (unsigned)guest);
    ws2_trace_note(guest, "socket", family, type);
    WS2_TRACE_CALL(c, guest, WS2_CALL_SOCKET, (int32_t)guest, family, type);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] socket family=%u type=%u proto=%u -> %08X\n",
            (unsigned)family, (unsigned)type, (unsigned)protocol,
            (unsigned)guest);
#endif
    c->eax = guest;
}

static void h_closesocket(CPU *c)
{
    Wc3NetSocket host = 0;
    uint32_t handle = socket_from_arg(c, 0, &host);
    if (!handle) {
        c->eax = WSA_SOCKET_ERROR;
        return;
    }
    accept_cancel_listener(handle);
    accept_cancel_accept(handle);
    io_cancel_socket(handle);
#if WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)
    uint32_t ra = wc3_legacy_rd32g(c->esp);
#endif
    int r = g_net ? g_net->close(g_net->ctx, host) : -WC3_NET_ERR_BADF;
    socket_release(handle);
    if (r < 0) c->eax = fail_net(r);
    else c->eax = 0;
#if WC3_DEBUG && WC3_DEBUG_NET
    WS2_TRACE_CALL(c, handle, WS2_CALL_CLOSE,
                   r < 0 ? (int32_t)net_error_result(r) : 0, (uint32_t)r, 0u);
    fprintf(stderr, "[net] closesocket handle=%08X -> %s last=%u ra=%08X\n",
            (unsigned)handle, r < 0 ? "failed" : "ok",
            (unsigned)wc3_legacy_get_last_error(c), (unsigned)ra);
    ws2_trace_close(c, handle, r < 0);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] closesocket handle=%08X -> %s last=%u ra=%08X\n",
            (unsigned)handle, r < 0 ? "failed" : "ok",
            (unsigned)wc3_legacy_get_last_error(c), (unsigned)ra);
#endif
}


#endif /* WC3_HLE_WS2_32_CORE_H */

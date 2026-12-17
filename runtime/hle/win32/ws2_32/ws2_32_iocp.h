/* Socket completion-port bridge helpers for ws2_32_core.h.
 * Split out to keep ws2_32_core.h under the R4 line limit; expects the
 * socket/IOCP types and g_iocp_lock/g_iocp_ports from ws2_32_core.h. */
#ifndef WC3_HLE_WS2_32_IOCP_H
#define WC3_HLE_WS2_32_IOCP_H

/* ------------------------------------------------------------------ */
/* completion-port bridge                                              */
/* ------------------------------------------------------------------ */

/* The as-built HLE owns the completion-port object and the file-I/O queues.
 * Sockets are not GHandle files, so its CreateIoCompletionPort association
 * rejects them.  This bridge keeps the socket-to-port mapping and a private
 * completion queue, and GetQueuedCompletionStatus checks that queue before
 * delegating the file-I/O wait to the as-built implementation. */
/* Lock-free bloom of live port handles, rebuilt under g_iocp_lock.  A missing
 * bit proves a handle is not a socket port; a collision falls through to the
 * exact lookup under the lock. */
static uint32_t iocp_port_hash(uint32_t handle)
{
    uint32_t h = handle * 0x9E3779B1u;
    return h ^ (h >> 15);
}

static void iocp_port_bloom_rebuild_locked(void)
{
    uint64_t bits = 0;
    for (unsigned i = 0; i < WSA_IOCP_PORTS; i++) {
        uint32_t handle = g_iocp_ports[i].handle;
        if (!handle) continue;
        uint32_t h = iocp_port_hash(handle);
        bits |= (UINT64_C(1) << (h & 63u)) |
                (UINT64_C(1) << ((h >> 6) & 63u));
    }
    __atomic_store_n(&g_iocp_port_bloom, bits, __ATOMIC_RELEASE);
}

static int iocp_port_possible(uint32_t handle)
{
    if (!handle) return 0;
    uint32_t h = iocp_port_hash(handle);
    uint64_t bits = __atomic_load_n(&g_iocp_port_bloom, __ATOMIC_ACQUIRE);
    return ((bits >> (h & 63u)) & UINT64_C(1)) != 0u &&
           ((bits >> ((h >> 6) & 63u)) & UINT64_C(1)) != 0u;
}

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
    iocp_port_bloom_rebuild_locked();
    pthread_mutex_unlock(&g_iocp_lock);
    return 1;
}

static int iocp_is_socket_port(uint32_t port)
{
    if (!iocp_port_possible(port)) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    int yes = p && p->socket_associated;
    pthread_mutex_unlock(&g_iocp_lock);
    return yes;
}

/* Classify the port and pop the first private completion under one lock.
 * A non-socket/unknown port leaves *is_socket_port at 0 so the caller
 * delegates to the as-built file-completion path. */
static int iocp_socket_port_pop(uint32_t port, WsaIocpEvent *out,
                                int *is_socket_port)
{
    int yes = 0, got = 0;
    if (is_socket_port) *is_socket_port = 0;
    if (!iocp_port_possible(port)) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    WsaIocpPort *p = iocp_find_locked(port);
    if (p && p->socket_associated) {
        yes = 1;
        if (out && p->count != 0) {
            *out = p->events[p->head];
            p->head = (p->head + 1u) % WSA_IOCP_QUEUE_DEPTH;
            p->count--;
            got = 1;
        }
    }
    pthread_mutex_unlock(&g_iocp_lock);
    if (is_socket_port) *is_socket_port = yes;
    return got;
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
        iocp_port_bloom_rebuild_locked();
    }
    pthread_mutex_unlock(&g_iocp_lock);
}

#endif /* WC3_HLE_WS2_32_IOCP_H */

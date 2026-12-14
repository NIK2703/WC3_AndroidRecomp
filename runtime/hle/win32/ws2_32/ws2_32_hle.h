/*
 * ws2_32_hle.h - winsock 1/2 imports over Wc3NetApi.
 *
 * Warcraft III 1.27 imports WS2_32 by ordinal from game.dll and WSOCK32 by
 * ordinal from war3.exe.  The two DLLs disagree at ordinals 10/11/12, so the
 * ordinal tables stay separate.  This module owns the guest SOCKET handle
 * table, fd_set/sockaddr/HOSTENT/ADDRINFO conversion and WinSock error codes;
 * runtime/platform/android/net_android.c owns the host socket calls.
 *
 * The module also supplies pseudo HMODULEs for ws2_32.dll and mswsock.dll.
 * The as-built LoadLibraryA path only knows its fixed system-module list, so
 * chaining that call is what makes the game's dynamic winsock probe succeed.
 */
#ifndef WC3_HLE_WIN32_WS2_32_H
#define WC3_HLE_WIN32_WS2_32_H

#include "cpu.h"
#include "wc3_debug.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Install named and ordinal rows, then chain LoadLibraryA/GetProcAddress.
 * Must run after hle_android_start() populated the as-built table and before
 * the first guest thread.  Returns the number of rows installed, or -1 when
 * Wc3NetApi or a mandatory as-built row is missing. */
int wc3_hle_ws2_32_install(void);

/* Decision attribution (plan DESYNC_NET_TRACE_PLAN §10.6).
 *
 * Called by the boot dispatcher for every guest entry, because the deciding
 * branch is reached through a vtable and its callers are tail jumps that leave
 * no return address on the guest stack.  The probe keeps a logical per-thread
 * chain indexed by CPU.disp_depth and records only entries that touch the net
 * module, so a 5-minute session fits in a fixed ring with no allocation and no
 * lock.  Compiled out of release: the guard below makes the call a no-op. */
#if WC3_DEBUG && WC3_DEBUG_NET
void wc3_net_call_probe(CPU *c, uint32_t target, int tail);
/* §11: the same seam for a drained tail that published a host pointer instead
 * of a VA (every rewritten dispatch_jmp in the product corpus).  One pointer
 * comparison against the net ladder; no lookup, no lock. */
void wc3_net_call_probe_fn(CPU *c, void (*fn)(CPU *), int tail);
/* ws2 call ring + object watch; the macro keeps each HLE site one line. */
void wc3_net_ws2_call(const CPU *c, uint32_t handle, unsigned call,
                      int32_t result, uint32_t a0, uint32_t a1);
enum {
    WS2_CALL_BIND = 0, WS2_CALL_CONNECT, WS2_CALL_LISTEN, WS2_CALL_ACCEPT,
    WS2_CALL_ACCEPTEX, WS2_CALL_SOCKET, WS2_CALL_CLOSE, WS2_CALL_SEND,
    WS2_CALL_RECV, WS2_CALL_SENDTO, WS2_CALL_RECVFROM, WS2_CALL_SHUTDOWN,
    WS2_CALL_SELECT, WS2_CALL_IOCTLSOCKET, WS2_CALL_GETSOCKOPT,
    WS2_CALL_SETSOCKOPT, WS2_CALL_WSASEND, WS2_CALL_WSARECV,
    WS2_CALL_READFILE, WS2_CALL_WRITEFILE, WS2_CALL_CREATEIOCP,
    WS2_CALL_GETQUEUED, WS2_CALL_MAX
};
#define WS2_TRACE_CALL(c_, h_, call_, res_, a0_, a1_) \
    wc3_net_ws2_call((c_), (h_), (call_), (res_), (a0_), (a1_))
#else
#define WS2_TRACE_CALL(c_, h_, call_, res_, a0_, a1_) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_WIN32_WS2_32_H */

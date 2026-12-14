/*
 * dispatch_boot.c - first executable dispatcher in the canonical tree.
 *
 * The generated corpus names one C function per guest VA (L_<va>).  This file
 * owns the mapping from a guest target to that function and the HLE window
 * check.  It deliberately has no dependency on the old host tree: the
 * generated inputs are boot_dispatch_list.h (the guest VA list) and, since
 * O-24, boot_dispatch_hash.h (the same open-addressing table as a constant).
 *
 * The boot list is generated from the active corpus manifest: the legacy
 * probe list in transitional mode, or the merged multi-module list when
 * WC3_RELIFTED_CORPUS_ROOT is set.  An unknown target is fatal instead of a
 * fabricated return value.
 */
#include "hle_bridge.h"
#include "dyn_x86.h"
#include "direct_call.h"
#include "convert_hle.h"
#include "crt_hle.h"
#include "crt_string_hle.h"
#include "file_hle.h"
#include "gdi_dc_hle.h"
#include "gdi_device_hle.h"
#include "gdi_obj_hle.h"
#include "gdi_palette_hle.h"
#include "stdio_hle.h"
#include "strerror_hle.h"
#include "crt_time_hle.h"
#include "display_hle.h"
#include "dragdrop_hle.h"
#include "dsound_hle.h"
#include "ole32_hle.h"
#include "heap_hle.h"
#include "imagelist_hle.h"
#include "kernel32_file_hle.h"
#include "math_hle.h"
#include "memory_hle.h"
#include "menu_hle.h"
#include "process_hle.h"
#include "rand_hle.h"
#include "registry_hle.h"
#include "resource_hle.h"
#include "scroll_hle.h"
#include "secure_hle.h"
#include "sort_hle.h"
#include "string_hle.h"
#include "system_hle.h"
#include "time_hle.h"
#include "user_object_hle.h"
#include "window_facts_hle.h"
#include "window_hle.h"
#include "mss_timer_hle.h"
#include "winmm_guard_hle.h"
#include "ws2_32_hle.h"

#include <stdio.h>
#include <stdlib.h>

#include "wc3_debug.h"
#include "wc3_perf_counters.h"

#if WC3_DEBUG && WC3_DEBUG_HLE
/* Temporary hang watchdog hook; see wc3_watch_dispatch() in hle_android.c. */
void wc3_watch_dispatch(CPU *c, uint32_t target);
#include "wc3_lock_trace.h"
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* Exact-address Battle.net probes.  Keep this separate from the HLE hang
 * watchdog: the dispatcher must call it even when WC3_DEBUG_HLE is off. */
void wc3_battle_net_dispatch(CPU *c, uint32_t target);
#endif

#define X(a) void L_##a(CPU *c);
#include "boot_dispatch_list.h"
LIFTED_FUNCS(X)
#undef X

uint32_t g_image_delta = 0;

typedef struct {
    uint32_t va;
    void (*fn)(CPU *);
} LiftEnt;

/* O-24/O-53: the dispatch map used to be rebuilt from a separate g_lift[]
 * table on every startup.  tools/lift/csrc_local/gen_boot_dispatch.c now publishes the same
 * open-addressing map as a constant, and each slot owns both the guest VA and
 * the lifted function pointer.  find_lifted() therefore makes one probe read
 * instead of reading g_lift_hash[e - 1] after g_lift[e - 1].  The Knuth
 * multiplier and linear probe order are unchanged.  No speed claim is made
 * until G-10/PM-19 measures cold_start. */
#include "boot_dispatch_hash.h"

void wc3_dispatch_init(void)
{
    /* M5 order H6.2: the first target HLE module replaces its as-built rows
     * before the dispatcher becomes visible to the guest.  A missing row is a
     * startup configuration error, not a fallback to the as-built handler.
     * The CRT heap subset is installed here because it shares the guest heap;
     * the math slice owns the x87/SSE2 return conventions, and the time slice
     * reads both clocks through Wc3TimeApi.  The rest of msvcr80 remains in
     * the as-built HLE for its later H6.2 step. */
#if WC3_DEBUG && WC3_DEBUG_HLE
#define WC3_INSTALL_STEP(fn) do { \
        int _r = (fn); \
        fprintf(stderr, "[hle] install %s -> %d\n", #fn, _r); \
        if (_r < 0) abort(); \
    } while (0)
#else
#define WC3_INSTALL_STEP(fn) do { \
        if ((fn) < 0) abort(); \
    } while (0)
#endif
    WC3_INSTALL_STEP(wc3_hle_kernel32_time_install());
    WC3_INSTALL_STEP(wc3_hle_comctl32_imagelist_install());
    WC3_INSTALL_STEP(wc3_hle_shell32_dragdrop_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_process_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_system_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_memory_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_file_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_resource_install());
    WC3_INSTALL_STEP(wc3_hle_kernel32_string_install());
    WC3_INSTALL_STEP(wc3_hle_advapi32_registry_install());
    WC3_INSTALL_STEP(wc3_hle_gdi32_dc_install());
    WC3_INSTALL_STEP(wc3_hle_gdi32_device_install());
    WC3_INSTALL_STEP(wc3_hle_gdi32_objects_install());
    WC3_INSTALL_STEP(wc3_hle_gdi32_palette_install());
    WC3_INSTALL_STEP(user32_display_install());
    WC3_INSTALL_STEP(wc3_hle_user32_menu_install());
    WC3_INSTALL_STEP(wc3_hle_user32_scroll_install());
    WC3_INSTALL_STEP(wc3_hle_user32_window_install());
    WC3_INSTALL_STEP(wc3_hle_user32_window_facts_install());
    WC3_INSTALL_STEP(wc3_hle_user32_user_object_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_heap_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_math_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_crt_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_file_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_stdio_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_rand_install());
    WC3_INSTALL_STEP(msvcr80_secure_install());
    WC3_INSTALL_STEP(msvcr80_error_install());
    WC3_INSTALL_STEP(msvcr80_sort_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_string_install());
    WC3_INSTALL_STEP(msvcr80_convert_install());
    WC3_INSTALL_STEP(wc3_hle_msvcr80_time_install());
    WC3_INSTALL_STEP(wc3_hle_ws2_32_install());
    /* Mss32's 50 ms mixer timer is USER32 SetTimer, not waveOut.  This owns
     * only the timer/message/wait seam; it produces no PCM. */
    WC3_INSTALL_STEP(wc3_hle_mss_timer_install());
    /* The frozen corpus still imports the eleven WINMM waveOut entry points.
     * Bind them to the explicit no-driver guard so no waveOut sink can be
     * selected.  There is no rollback trigger. */
    WC3_INSTALL_STEP(wc3_hle_winmm_guard_install());
    /* ADR-034 / DirectSound product path: the COM contract and the
     * synthetic DSOUND.DLL loader chain are installed in EVERY build.  Mss32
     * reaches these rows through KERNEL32!LoadLibraryA/GetProcAddress, so no
     * corpus re-lift is required. */
    WC3_INSTALL_STEP(wc3_hle_dsound_install());
    /* The campaign cinematics are DirectShow; the guest imports only the
     * three ole32 entry points, while the graph/event/control/video methods
     * are appended here and reach the Java MoviePlayer through
     * Wc3Platform.video. */
    WC3_INSTALL_STEP(wc3_hle_ole32_install());
#undef WC3_INSTALL_STEP

#if WC3_DEBUG && WC3_DEBUG_HLE
    /* Ownership tracing for the registry lock: a frozen guest can show its
     * waiters but not the thread that never released the lock. */
    wc3_lock_trace_start();
#endif

    /* O-24/O-53: g_lift_hash is a generated constant map; there is nothing to
     * build here.  Hash and probe semantics are unchanged from the loop that
     * used to run at this point. */
}

void wc3_dispatch_shutdown(void)
{
}

static inline void (*find_lifted(uint32_t va))(CPU *)
{
    uint32_t h = (va * 2654435761u) >> (32 - LIFT_HASH_BITS);
    for (unsigned n = 0; n < LIFT_HASH_SIZE; n++) {
        const LiftEnt *e = &g_lift_hash[h];
        if (!e->va)
            return NULL;
        if (e->va == va)
            return e->fn;
        h = (h + 1) & (LIFT_HASH_SIZE - 1);
    }
    return NULL;
}

static void dispatch_unknown(CPU *c, uint32_t target, int tail)
{
    /* The dump is diagnostic only.  Release keeps the fatal outcome above
     * all, but must not retain the target/stack formatter or its string
     * literals (BV-10, O-72). */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* Warden's lookup turns a map value into the next call target.  When that
     * target is not a lifted function and not a registered dynamic range, the
     * map object in ECX is the only place that still explains where the value
     * came from.  Print it before the abort ends the process. */
    wc3_va_trace_target(target, c->ecx);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    uint32_t *sp = NULL;
    if (c->esp && wc3_legacy_guest_ok(c->esp, 24))
        sp = (uint32_t *)guest_host_ptr(c->esp);
    fprintf(stderr,
            "[dispatch] %s unknown guest target %08X (eip=%08X esp=%08X ra=%08X %s)\n",
            tail ? "jmp" : "call", target, c->eip, c->esp,
            sp ? sp[0] : 0, wc3_legacy_hle_describe(c->eip));
    if (sp)
        fprintf(stderr, "[dispatch]   stk: %08X %08X %08X %08X %08X %08X\n",
                sp[0], sp[1], sp[2], sp[3], sp[4], sp[5]);
#else
    (void)c;
    (void)target;
    (void)tail;
#endif
    abort();
}

/* The dynamic-page and unknown-target outcomes are rare and both want the
 * target live across another call, so keep them out of the frame that every
 * ordinary dispatch pays. */
static __attribute__((noinline)) void dispatch_dynamic_or_unknown(
    CPU *c, uint32_t target, int tail)
{
    /* ver-IX86-3 compiles CheckRevision's equation into a guest page that
     * has no lifted C body.  Only ranges registered by VirtualAlloc with an
     * execute protection reach this path; everything else remains fatal. */
    if (wc3_dyn_x86_contains(target)) {
        WC3_PC(WC3_PC_DISP_DYN);
        wc3_dyn_x86_run(c, target);
        return;
    }
    dispatch_unknown(c, target, tail);
}

/* The generated map is open-addressed and almost every lookup hits its first
 * slot.  Empty and colliding slots are cold, so keep the loop and the
 * dynamic/unknown fallback out of the frame every ordinary dispatch pays. */
static __attribute__((noinline)) void dispatch_collision(
    CPU *c, uint32_t target, uint32_t h, uint32_t first_va, int tail)
{
    if (!first_va) {
        dispatch_dynamic_or_unknown(c, target, tail);
        return;
    }
    for (unsigned n = 1; n < LIFT_HASH_SIZE; n++) {
        h = (h + 1) & (LIFT_HASH_SIZE - 1);
        const LiftEnt *e = &g_lift_hash[h];
        if (!e->va) {
            dispatch_dynamic_or_unknown(c, target, tail);
            return;
        }
        if (e->va == target) {
            WC3_PC(WC3_PC_DISP_LIFTED);
            e->fn(c);
            return;
        }
    }
    dispatch_dynamic_or_unknown(c, target, tail);
}

/* Resolve and invoke one target.  A tail target deferred by dispatch_jmp()
 * enters through here too, so the HLE and lifted decisions stay in one
 * place.  It never loops: dispatch_drain() owns the chain. */
static void dispatch_target(CPU *c, uint32_t target, int tail)
{
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    wc3_battle_net_dispatch(c, target);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    wc3_watch_dispatch(c, target);
#endif
    if (target >= GUEST_HLE_BASE &&
        target < GUEST_HLE_BASE + WC3_LEGACY_HLE_MAX * WC3_LEGACY_HLE_STRIDE) {
        WC3_PC(WC3_PC_DISP_HLE);
        wc3_legacy_hle_call(target, c);
        return;
    }
    uint32_t h = (target * 2654435761u) >> (32 - LIFT_HASH_BITS);
    const LiftEnt *e = &g_lift_hash[h];
    uint32_t first_va = e->va;
    if (first_va && first_va == target) {
        WC3_PC(WC3_PC_DISP_LIFTED);
        e->fn(c);
        return;
    }
    dispatch_collision(c, target, h, first_va, tail);
}

/* W3: one call plus an out-of-line drain.  The old loop kept the current
 * target, the resolved function, the hash cursor and the HLE bound live
 * across fn(c), so every dispatch saved seven callee-saved registers.  Only c
 * survives the call now; a tail chain is the rare path and pays the drain
 * frame instead. */
static __attribute__((noinline)) unsigned dispatch_drain(CPU *c)
{
    unsigned calls = 0;
    for (;;) {
        c->disp_pending_valid = 0;
        if (c->disp_pending_kind == WC3_DISP_PENDING_FN) {
            wc3_lifted_fn fn = (wc3_lifted_fn)c->disp_pending_target;
#if WC3_DEBUG && WC3_DEBUG_NET
            /* §11: a rewritten tail carries a pointer, not a VA; the trace
             * names the six net-ladder entries by address and clears the
             * logical slot exactly as the plain probe did. */
            wc3_net_call_probe_fn(c, fn, 1);
#endif
            fn(c);
        } else {
            uint32_t target = (uint32_t)c->disp_pending_target;
#if WC3_DEBUG && WC3_DEBUG_NET
            wc3_net_call_probe(c, target, 1);
#endif
            dispatch_target(c, target, 1);
        }
        calls++;
        if (!c->disp_pending_valid)
            return calls;
    }
}

static void dispatch_common(CPU *c, uint32_t target, int tail,
                            wc3_lifted_fn resolved)
{
#if WC3_DEBUG
    /* Keep the guest register file visible to the crash handler even when the
     * faulting thread has not called an import yet. */
    wc3_legacy_note_cpu(c);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    uint32_t lt_op = 0, lt_lock = 0, lt_arg = 0;
    uint32_t lt_ra = 0, lt_caller = 0, lt_gid = 0;
    int lt_tracked = wc3_lock_trace_enter(c, target, &lt_op, &lt_lock,
                                          &lt_arg, &lt_ra, &lt_caller,
                                          &lt_gid);
#endif
    c->disp_depth++;
#if WC3_DEBUG && WC3_DEBUG_NET
    /* Decision attribution (DESYNC_NET_TRACE_PLAN §10.6).  The net module is
     * entered through dispatch_jmp tail chains, which leave no return address
     * on the guest stack, so the deciding function can only be named from
     * here.  One store plus two range checks; the clock read happens only for
     * the few entries that touch the net module. */
    wc3_net_call_probe(c, target, tail);
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    /* W0: chain length per dispatch_common() entry.  `iterations - 1` tail
     * targets were drained; four and above fold into CHAIN3P. */
    unsigned iterations = 1;
#endif
    /* P-1 invariant: every generated tail is followed by its own `return;`,
     * and every direct-call frame drains its slot before returning.  A
     * dispatch_common() entry therefore starts with an empty slot, so release
     * skips the store that used to clear it.  A debug build proves the
     * invariant instead of silently clearing a caller's target. */
#if WC3_DEBUG
    if (c->disp_pending_valid) abort();
#endif
    if (resolved)
        resolved(c);
    else
        dispatch_target(c, target, tail);
    if (c->disp_pending_valid) {
#if WC3_DEBUG && WC3_DEBUG_PERF
        iterations += dispatch_drain(c);
#else
        dispatch_drain(c);
#endif
    }
#if WC3_DEBUG && WC3_DEBUG_PERF
    wc3_pc_bump(iterations >= 4u
                    ? (unsigned)WC3_PC_DISP_CHAIN3P
                    : (unsigned)WC3_PC_DISP_CHAIN0 + (iterations - 1u),
                1ull);
#endif
    c->disp_depth--;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (lt_tracked)
        wc3_lock_trace_leave(lt_op, lt_lock, lt_arg, lt_ra, lt_caller,
                             lt_gid);
#endif
}

void dispatch(CPU *c, uint32_t target)
{
    dispatch_common(c, target, 0, NULL);
}

void dispatch_jmp(CPU *c, uint32_t target)
{
    if (c->disp_depth > 0) {
        WC3_PC(WC3_PC_DISP_PENDING);
        c->disp_pending_valid = 1u;
        c->disp_pending_kind = WC3_DISP_PENDING_VA;
        c->disp_pending_target = target;
        return;
    }
    dispatch_common(c, target, 1, NULL);
}

wc3_lifted_fn wc3_dispatch_resolve(uint32_t target)
{
    /* HLE thunks live outside the generated lift table, so find_lifted()
     * already returns NULL for them; this is the same fail-closed result as
     * the normal dispatcher path. */
    return target ? find_lifted(target) : NULL;
}

void wc3_dispatch_resolved(CPU *c, wc3_lifted_fn fn)
{
    /* A NULL target must be handled by the caller with dispatch(); silently
     * skipping a callback would change guest-visible completion semantics. */
    if (!c || !fn) abort();
    dispatch_common(c, 0u, 0, fn);
}

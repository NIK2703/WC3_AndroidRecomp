/*
 * hle_android.c - POSIX/Android HLE surface for the lifted WC3 1.27 launcher.
 *
 * Design rules (same as the Windows host):
 *
 *  - HLE replaces OS and CRT services only.  Game and library code is the
 *    lifted PE code and is never reimplemented here.
 *  - An import that is not implemented is reported, never silently invented.
 *    The generic stub logs the DLL, the symbol and the guest return address,
 *    so one run says exactly what the launcher still needs.
 *  - The Win32 ABI is honoured: stdcall imports pop their own arguments, cdecl
 *    imports leave that to the caller.  Getting this wrong shows up much later
 *    as a wild pointer, so every table entry carries an explicit arity.
 *
 * Memory model: the guest image, heap and stacks are mapped at fixed 32-bit
 * addresses (docs/ANDROID.md), so a guest VA is a host pointer and rd32g() is
 * a plain dereference.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>
#include <wchar.h>
#include <pthread.h>
#include <sched.h>

#include "host.h"
#include "guest_memory.h"
#include "hle_android.h"
#include "hle_android_mouse_private.h"
#include "direct_touch/hle_direct_touch.h"
#include "hle_input_state.h"
#include "hle_registry.h"
#include "cs_table.h"
#include "guest_heap.h"
#include "wc3_frame_count.h"
#include "dyn_x86.h"
#include "wc3_crash.h"
#include "wc3_trace.h"

#if WC3_DEBUG && WC3_DEBUG_HLE
#include "wc3_watch_state.h"
#endif

/* Product profile: rubattle.net is the default gateway.  The war3.exe
 * timestamp pin belongs to that profile only; pvpgn/off keep the host time. */
#ifndef WC3_W3L_GATEWAY_RUBATTLE
#define WC3_W3L_GATEWAY_RUBATTLE 0
#endif

#if WC3_DEBUG && WC3_DEBUG_RESOLUTION
#define RES_LOG(...) do { \
    fprintf(stderr, "[resolution] " __VA_ARGS__); \
    fputc('\n', stderr); \
} while (0)
#else
#define RES_LOG(...) do { } while (0)
#endif

/* Half-resolution / compositor scaling trace.  GRAPHICS is enabled in the
 * debug APK, so this answers "did the mode layer actually force half, and did
 * the target see it?" without turning on the much noisier RESOLUTION tag. */
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#include <android/log.h>
#define SCALE_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3present", __VA_ARGS__)
#else
#define SCALE_LOG(...) do { } while (0)
#endif

/* The APK front end (native_activity.c) installs the real soft-keyboard
 * bridge here.  The standalone shell links this file without that front end,
 * so the pointers stay NULL and the guest runs exactly as before.  A function
 * pointer also keeps the call out of the same translation unit as the empty
 * definition, which a compiler would otherwise be free to inline away. */
static void (*g_keyboard_show)(uint32_t field, const HleKeyboardRect *rect);
static void (*g_keyboard_hide)(void);

void hle_android_set_keyboard_bridge(void (*show)(uint32_t field,
                                                  const HleKeyboardRect *rect),
                                     void (*hide)(void))
{
    g_keyboard_show = show;
    g_keyboard_hide = hide;
}

/* Generated dispatcher: runs a lifted function address on a CPU. */
void dispatch(CPU *c, uint32_t target);

/* Guest argument/string helpers; defined below but used by the Miles trace
 * wrappers near the top of the file. */
uint32_t arg32(CPU *c, unsigned n);
static const char *gstr(uint32_t a);
static int guest_ok(uint32_t addr, uint32_t size);
static const char *mod_windows_path(uint32_t base);

/* ------------------------------------------------------------------ */
/* registry                                                            */
/* ------------------------------------------------------------------ */

#define HLE_RING 64

/* HleEnt, HLE_MAX and HLE_STRIDE come from hle_registry.h: hle_d3d9.cpp (the
 * guest Direct3D 9 COM surface, C++) is linked into this image and walks the
 * same table, so the layout may only be declared once. */

/* Not static: hle_d3d9.cpp indexes it with `e - g_hle`. */
HleEnt   g_hle[HLE_MAX];
unsigned g_hle_count;
/* Distinct imports that reached the generic stub, with call counts. */
#define MISS_MAX 96
static char     g_miss[MISS_MAX][104];
static unsigned g_miss_calls[MISS_MAX];
static int      g_miss_count;

/* Last imports that ran, so a fault can be attributed to one of them. */
static struct { uint32_t ra; const char *name; uint32_t esp; } g_ring[HLE_RING];
static unsigned g_ring_pos, g_ring_len;

/* The CPU that last entered a dispatch or an import on this thread.  A SIGSEGV
 * can land anywhere in lifted code, and the signal context is host state, so
 * this is the only handle the crash handler has on the guest frame that
 * faulted.  It is thread-local: a guest thread that only runs lifted code must
 * not lose its frame to a dispatch on another thread. */
static _Thread_local CPU *g_last_cpu;

/* One-shot post-renderer initialiser, registered by the boot probe.  Running
 * Mss32's DllMain before D3D9 CreateDevice wedges DXVK on this device; the
 * game does not touch Miles until after the device exists, so the probe
 * defers it until then. */
static void (*g_after_d3d9_cb)(void *);

void hle_android_set_after_d3d9(void (*cb)(void *))
{
    g_after_d3d9_cb = cb;
}

void hle_android_after_d3d9(void *cpu)
{
    if (g_after_d3d9_cb)
        g_after_d3d9_cb(cpu);
}

/* The game's first Miles call is AIL_startup.  Running Mss32's DllMain from
 * the D3D9 callback is normally early enough, but this wrapper makes the
 * ordering explicit: initialise Miles immediately before its own startup,
 * then jump into the real lifted export.  It is also a useful trace point for
 * distinguishing "DllMain too late" from "Miles cannot open a driver". */
static uint32_t g_real_ail_startup;
static uint32_t g_ail_hook_thunk;
static int g_in_ail_startup;

static void h_ail_startup(CPU *c)
{
    if (!g_real_ail_startup) {
        c->eax = 0;
        return;
    }
    if (!g_in_ail_startup) {
        g_in_ail_startup = 1;
        if (g_after_d3d9_cb)
            g_after_d3d9_cb(c);
#if WC3_DEBUG
        fprintf(stderr, "[mss] calling real AIL_startup %08X\n",
                g_real_ail_startup);
#endif
        dispatch(c, g_real_ail_startup);
#if WC3_DEBUG
        fprintf(stderr, "[mss] AIL_startup returned eax=%08X\n", c->eax);
#endif
        g_in_ail_startup = 0;
        return;
    }
    /* Re-entered from Miles itself; just run the real export. */
    dispatch(c, g_real_ail_startup);
}

uint32_t hle_mss_hook_ail_startup(uint32_t real)
{
    if (!g_ail_hook_thunk) {
        g_real_ail_startup = real;
        HleEnt *e = reg("mss32.dll", "AIL_startup", 0, h_ail_startup, 0, 0);
        g_ail_hook_thunk = GUEST_HLE_BASE +
                           (uint32_t)(e - g_hle) * HLE_STRIDE;
    }
    return g_ail_hook_thunk;
}

/* Diagnostic wrappers for the handful of Miles exports that decide whether a
 * digital/3D driver opens.  The game calls these through its IAT, so wrapping
 * the import is enough to see the real arguments and result without changing
 * Miles.  A wrapper keeps the guest's stdcall stack: it saves esp on entry and
 * restores it before returning, then hle_call removes the arguments once. */
typedef struct {
    const char *name;
    int argc;
    uint32_t real;
    uint32_t thunk;
} MssTrace;

static MssTrace g_mss_trace[] = {
    { "AIL_open_digital_driver", 4, 0, 0 },
    { "AIL_set_redist_directory", 1, 0, 0 },
    { "AIL_open_3D_provider", 1, 0, 0 },
    { "AIL_enumerate_3D_providers", 3, 0, 0 },
    { "AIL_open_3D_listener", 1, 0, 0 },
    { "AIL_close_digital_driver", 1, 0, 0 },
    { "AIL_last_error", 0, 0, 0 },
};

#if WC3_DEBUG
/* Last dispatch targets, filled by the generated dispatcher's trace hook.
 * The HLE ring alone cannot say which guest function was entered; this can. */
static uint32_t g_disp_ring[64];
static unsigned g_disp_pos, g_disp_len;
static int g_trace_mssfast_open;

/* Temporary sound-path probes.  The dispatcher can see a function's entry but
 * not its return, so arm the caller's resume address and report eax when that
 * exact address is dispatched again. */
static uint32_t g_mss_ret_watch;
static const char *g_mss_ret_name;
#endif

/* Guest thread state is defined later; the hang watchdog needs the current
 * thread before that definition is visible.  Release has no reader: Win32
 * last-error and TLS values live in CPU.hle_* instead of host emutls. */
struct GThread;
#if WC3_DEBUG
static __thread struct GThread *g_self_thread;
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
/* Hang watchdog: the last guest target and HLE wait state per thread.  This is
 * deliberately read-only and lock-free; it must never perturb a hung guest. */
static volatile uint32_t g_main_last_target, g_main_last_eip;
static volatile uint32_t g_main_last_esp, g_main_last_ebp;
static volatile uint32_t g_main_dispatch_count;
static volatile uint32_t g_main_wait_ra, g_main_wait_h0, g_main_wait_h1;
static volatile int g_main_wait_active;
static void watch_note_wait(uint32_t ra, uint32_t h0, uint32_t h1, int active);
static void hang_watch_start(void);
#endif

static void h_mss_trace(CPU *c)
{
    MssTrace *t = NULL;
    for (unsigned i = 0; i < sizeof g_mss_trace / sizeof g_mss_trace[0]; i++) {
        if (g_mss_trace[i].thunk == c->eip) {
            t = &g_mss_trace[i];
            break;
        }
    }
    if (!t || !t->real) {
        c->eax = 0;
        return;
    }

    uint32_t esp0 = c->esp;
#if WC3_DEBUG
    uint32_t enumerate_a0 = 0, enumerate_a1 = 0, enumerate_a2 = 0;
    if (!strcmp(t->name, "AIL_open_digital_driver")) {
        fprintf(stderr, "[mss] AIL_open_digital_driver(rate=%u bits=%u "
                        "channels=%u flags=%08X)\n",
                arg32(c, 0), arg32(c, 1), arg32(c, 2), arg32(c, 3));
    } else if (!strcmp(t->name, "AIL_set_redist_directory")) {
        fprintf(stderr, "[mss] AIL_set_redist_directory(\"%s\")\n",
                gstr(arg32(c, 0)));
    } else if (!strcmp(t->name, "AIL_open_3D_provider")) {
        uint32_t open_name = arg32(c, 0);
        fprintf(stderr, "[mss] AIL_open_3D_provider(arg=%08X \"%s\")\n",
                open_name, gstr(open_name));
        for (unsigned i = 0; i < 4; i++) {
            uint32_t slot = 0x6FCE5524u + i * 0x14u;
            uint32_t slot_name = rd32g(slot);
            uint32_t slot_val = rd32g(slot + 8u);
            fprintf(stderr, "[mss] provider_slot%u name=%08X \"%s\" "
                            "val=%08X\n",
                    i, slot_name, gstr(slot_name), slot_val);
        }
        fprintf(stderr, "[mss] provider_count_at_6fce5520=%08X\n",
                rd32g(0x6FCE5520u));
    } else if (!strcmp(t->name, "AIL_enumerate_3D_providers")) {
        enumerate_a0 = arg32(c, 0);
        enumerate_a1 = arg32(c, 1);
        enumerate_a2 = arg32(c, 2);
        fprintf(stderr, "[mss] AIL_enumerate_3D_providers(arg0=%08X "
                        "arg1=%08X arg2=%08X)\n",
                enumerate_a0, enumerate_a1, enumerate_a2);
    } else if (!strcmp(t->name, "AIL_open_3D_listener")) {
        fprintf(stderr, "[mss] AIL_open_3D_listener(0x%08X)\n",
                arg32(c, 0));
    } else if (!strcmp(t->name, "AIL_close_digital_driver")) {
        fprintf(stderr, "[mss] AIL_close_digital_driver(0x%08X)\n",
                arg32(c, 0));
    } else {
        fprintf(stderr, "[mss] %s\n", t->name);
    }
    fflush(stderr);

    if (!strcmp(t->name, "AIL_open_3D_provider"))
        g_trace_mssfast_open = 1;
#endif
    dispatch(c, t->real);
#if WC3_DEBUG
    if (!strcmp(t->name, "AIL_open_3D_provider"))
        g_trace_mssfast_open = 0;

    if (!strcmp(t->name, "AIL_last_error"))
        fprintf(stderr, "[mss] AIL_last_error -> %08X \"%s\"\n",
                c->eax, gstr(c->eax));
    else if (!strcmp(t->name, "AIL_open_3D_provider")) {
        char tail[512];
        int n = snprintf(tail, sizeof tail,
                         "[mss] AIL_open_3D_provider returned %08X tail:",
                         c->eax);
        unsigned want = g_disp_len < 24 ? g_disp_len : 24;
        for (unsigned i = g_disp_len - want; i < g_disp_len; i++) {
            unsigned p = (g_disp_pos + 64 - g_disp_len + i) % 64;
            n += snprintf(tail + n, sizeof tail - (size_t)n,
                          " %08X", g_disp_ring[p]);
        }
        fprintf(stderr, "%s\n", tail);
    } else if (!strcmp(t->name, "AIL_enumerate_3D_providers")) {
        uint32_t count = 0, name = 0, next = 0;
        if (enumerate_a0 && guest_ok(enumerate_a0, 4))
            count = rd32g(enumerate_a0);
        if (enumerate_a1 && guest_ok(enumerate_a1, 4))
            name = rd32g(enumerate_a1);
        if (enumerate_a2 && guest_ok(enumerate_a2, 4))
            next = rd32g(enumerate_a2);
        fprintf(stderr, "[mss] AIL_enumerate_3D_providers returned %08X "
                        "count=%u name=%08X \"%s\" next=%u\n",
                c->eax, count, name, gstr(name), next);
    } else
        fprintf(stderr, "[mss] %s returned %08X\n", t->name, c->eax);
    fflush(stderr);
#endif

    c->esp = esp0;   /* hle_call removes the stdcall arguments. */
}

uint32_t hle_mss_hook_trace(const char *name, uint32_t real)
{
    if (!name) return 0;
    for (unsigned i = 0; i < sizeof g_mss_trace / sizeof g_mss_trace[0]; i++) {
        MssTrace *t = &g_mss_trace[i];
        if (!strstr(name, t->name)) continue;
        if (!t->thunk) {
            t->real = real;
            HleEnt *e = reg("mss32.dll", t->name, 0, h_mss_trace,
                            t->argc, 0);
            t->thunk = GUEST_HLE_BASE +
                       (uint32_t)(e - g_hle) * HLE_STRIDE;
        }
        return t->thunk;
    }
    return 0;
}

static const char *g_exe_path = "war3.exe";
/* The same path in the form Windows would report it: "Z:\a\b\war3.exe". */
static char g_exe_path_win[512] = "war3.exe";
static char        g_exe_dir[512] = ".";
static uint32_t    g_cmdline_cell;
static uint32_t    g_cmdline_str;
static uint32_t    g_fmode_cell;
static uint32_t    g_commode_cell;
static uint32_t    g_adjust_fdiv_cell;
static int         g_stop_game_dll = 1;
static int         g_reached_game_dll;
/* Win32 keeps the last error per thread, and the engine's TLS wrapper reads it
 * immediately after TlsGetValue - a global here would let a worker thread's
 * error fail a lookup on the main thread. */
static uint32_t    g_tls[64];

/* The generated dispatcher references these even in a graphics-only debug
 * build, so they cannot live behind WC3_DEBUG. */
int g_dispatch_diag;
int g_stack_guard;

#if WC3_DEBUG
/* WC3_OBJ_WATCH=1 dumps every object that the generic `IUnknown::AddRef`
 * (0x6F06C390) hands back - see the dispatcher hook at the bottom of the file.
 * Declared here because hle_android_start() arms the per-dispatch hook. */
static int g_obj_watch;

/* WC3_FN=ADDR[,ADDR...] probes guest function *entries*.  A lifted `ret`
 * restores eip from the guest stack and never re-enters dispatch, so a
 * callee's return value is invisible to the dispatcher; what is visible is
 * the next call the caller makes, and at that instant eax still holds the
 * result (a caller between `call` and `call` only runs test/branch).  Hence
 * entry probes, and hence the register dump: for a __thiscall `ecx` is
 * `this`, for a __fastcall `ecx`/`edx` are the arguments, and `[esp+4..]`
 * are the stack ones.  Cheap, generic, and no rebuild of the corpus. */
static uint32_t g_fn_probe[16];
static unsigned g_fn_probe_n;
static unsigned g_fn_hits[16];

/* WC3_TEX=1 traces the team-colour texture resolver, which is the first
 * place the guest dereferences a NULL: L_6F3535D0 builds
 * "ReplaceableTextures\TeamColor\TeamColorNN", L_6F70DD90 appends ".tga"
 * then ".blp", and L_6F70D9B0 does the actual load.  It reports success
 * through eax but the caller only reads the out-struct, so a "successful"
 * load that wrote nothing is a NULL deref one instruction later - these
 * probes separate "the open failed" from "the open worked and the size
 * came back zero". */
static int g_tex_trace;

/* The BLP branch of L_6F70D9B0 has exactly one place that can fail after the
 * file was found: L_6F8E9660 (getMip) returns whatever its decoder returned,
 * and the caller only looks at eax.  A lifted `ret` does not re-enter
 * dispatch, so the decoder's result is visible only as `eax` at the *next*
 * call the decoder's caller makes - which is 0x6F092F70 at 6F8E96A7.  These
 * two states make that one value printable without touching the corpus:
 * 1 = getMip entered, 2 = decoder entered and its result still in eax. */
static int g_tex_mip;

/* Dimensions of the BLP decode currently between getMip and its return site.
 * The decoded buffer is the last point where the guest's alpha is still one
 * plain byte per pixel; the D3D upload path can then be compared against it. */
static uint32_t g_tex_mip_this, g_tex_mip_w, g_tex_mip_h, g_tex_mip_idx;
static uint32_t g_tex_mip_comp;
static unsigned g_tex_alpha_reports;

/* Trace selected imports: WC3_A_TRACE=name[,name...] or "all". */
static const char *g_trace;
static unsigned    g_trace_budget = 20000;
/* Bounded counter for the file-I/O trace: the archive open path is a handful
 * of seeks and reads, and an unbounded trace floods a 90 s run. */
static unsigned    g_io_trace;
#endif

/* ------------------------------------------------------------------ */
/* guest memory                                                        */
/* ------------------------------------------------------------------ */

/* Guest memory validation is owned by runtime/guest/guest_memory.c.  The HLE
 * surface used to keep a second arena table, a second dynamic range log and a
 * second page index; the target validator now serves both the HLE imports and
 * the thin D3D9 bridge.  guest_ok() stays as the local spelling so the many
 * import sites do not depend on the target symbol name. */
static int guest_ok(uint32_t addr, uint32_t size)
{
    /* W2: the static-arena hit is decided inline; every other case (size 0,
     * seams, dynamic ranges) still runs the canonical validator.  The answer
     * is identical because both use the same accept rule and page map. */
    return wc3_guest_ok_fast(addr, size);
}

/* The thin D3D9 COM bridge (runtime/hle/d3d9/d3d9_thin.cpp)
 * hands guest pointers straight to native DXVK COM methods.  It must reject
 * an unmapped pointer instead of letting the host fault, and it needs the
 * same validator the CRT imports use - including ranges committed after
 * startup (the staging arena).  Export it read-only. */
int hle_android_guest_ok(uint32_t addr, uint32_t size)
{
    return wc3_guest_ok_fast(addr, size);
}

/* Clamp `n` so that [a, a+n) stays inside one mapped arena.  guest_ok() is
 * all-or-nothing, and a caller that passes a 64 KB capacity for a 16-byte
 * buffer would otherwise be refused outright - which reads as "the write
 * happened nowhere", not as "the capacity was wrong". */
uint32_t guest_clamp(uint32_t a, uint32_t n)
{
    return wc3_guest_clamp(a, n);
}

/* Guest memory accessors.
 *
 * Not static: the D3D9 COM layer (runtime/host/hle_d3d9.cpp, C++) is linked
 * into this image and decodes guest arguments with the same helpers, so these
 * four plus arg32 are the ABI between the two translation units.  They stay
 * `static inline`-sized wrappers over a volatile load on purpose - a fault
 * here has to be attributable to the caller's address, not to a library. */
uint32_t rd32g(uint32_t a) { return guest_ld32(a); }
void wr32g(uint32_t a, uint32_t v) { guest_st32(a, v); }
static uint16_t rd16g(uint32_t a) { return *(volatile uint16_t *)(uintptr_t)guest_host_ptr(a); }
static void wr16g(uint32_t a, uint16_t v) { *(volatile uint16_t *)(uintptr_t)guest_host_ptr(a) = v; }
static uint8_t rd8g(uint32_t a) { return *(volatile uint8_t *)(uintptr_t)guest_host_ptr(a); }
static void wr8g(uint32_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)guest_host_ptr(a) = v; }

uint32_t arg32(CPU *c, unsigned n) { return rd32g(c->esp + 4 + n * 4); }

/* Guest C string.  Returns "" for an unmapped pointer so a bad argument
 * produces a report instead of a host fault inside the HLE. */
static const char *gstr(uint32_t a)
{
    if (!a || !guest_ok(a, 1)) return "";
    return (const char *)(uintptr_t)guest_host_ptr(a);
}

/* Clamp a chunked validation window to `remaining` elements and to the end of
 * the 32-bit guest address space.  A rejected window falls back to the
 * caller's original per-element check, so only the number of validator calls
 * changes; guest reads, writes and the accepted range stay identical. */
static uint32_t guest_validate_window(uint32_t at, uint32_t remaining)
{
    uint32_t chunk = remaining < 64u ? remaining : 64u;
    const uint64_t room = 0x100000000ull - (uint64_t)at;
    if ((uint64_t)chunk > room) chunk = (uint32_t)room;
    return chunk;
}

static void copy_guest_text(uint32_t a, char *out, size_t capacity)
{
    size_t i = 0;

    if (!out || !capacity)
        return;
    out[0] = '\0';
    if (!a || !guest_ok(a, 1))
        return;
    while (i + 1u < capacity) {
        if (i > UINT32_MAX || a > UINT32_MAX - (uint32_t)i) {
            /* Preserve the original wrap/truncation rule for capacities past
             * 32 bits; real callers use small host buffers. */
            if (a > UINT32_MAX - (uint32_t)i)
                break;
            if (!guest_ok(a + (uint32_t)i, 1))
                break;
            out[i] = (char)rd8g(a + (uint32_t)i);
            if (!out[i++])
                return;
            continue;
        }

        const uint32_t at = a + (uint32_t)i;
        const size_t avail = capacity - 1u - i;
        const uint32_t want = avail < 64u ? (uint32_t)avail : 64u;
        const uint32_t chunk = guest_validate_window(at, want);

        if (guest_ok(at, chunk)) {
            const volatile uint8_t *in =
                (const volatile uint8_t *)(uintptr_t)guest_host_ptr(at);
            for (uint32_t j = 0; j < chunk; j++) {
                const char ch = (char)in[j];
                out[i] = ch;
                if (!ch)
                    return;
                i++;
            }
        } else {
            int stop = 0;
            for (uint32_t j = 0; j < chunk; j++) {
                const uint32_t cur = at + j;
                if (!guest_ok(cur, 1)) {
                    stop = 1;
                    break;
                }
                const char ch = (char)rd8g(cur);
                out[i] = ch;
                if (!ch)
                    return;
                i++;
            }
            if (stop)
                break;
        }
    }
    out[i] = '\0';
}

/* ------------------------------------------------------------------ */
/* guest heap: arena ownership here, allocator in guest_heap.c         */
/* ------------------------------------------------------------------ */

#define HLE_HEAP_BASE GUEST_HLE_HEAP_BASE
#define HLE_HEAP_SIZE GUEST_HLE_HEAP_SIZE

static int g_heap_ready;

static void heap_init(void)
{
    static const Wc3GuestHeapPort port = { guest_ok };

    if (g_heap_ready) return;
    if (!guest_map(HLE_HEAP_BASE, HLE_HEAP_SIZE)) {
        fprintf(stderr, "[hle] cannot map the HLE heap\n");
        abort();
    }
    if (wc3_guest_heap_init(HLE_HEAP_BASE, HLE_HEAP_SIZE, &port) != 0) {
        fprintf(stderr, "[hle] cannot initialise the HLE heap\n");
        abort();
    }
    g_heap_ready = 1;
}

#if WC3_DEBUG && WC3_DEBUG_MEMORY
/* The guest's malloc/free are HLE (msvcr80/heap/heap_hle.c), so every game
 * allocation lands in the HLE heap.  guest_heap.c counts the steps each call
 * spends in its bins; the depth probe is O(1) (the free-block count) and is
 * sampled once per 256 presented frames, never on the allocation path. */
static unsigned long long g_hp_frames;
static unsigned long long g_hp_last_alloc, g_hp_last_free;
static unsigned long long g_hp_last_alloc_steps, g_hp_last_free_steps;
static unsigned long long g_hp_last_frames;

static void hp_report(void)
{
    const unsigned long long alloc = wc3_guest_heap_alloc_calls();
    const unsigned long long free_calls = wc3_guest_heap_free_calls();
    const unsigned long long alloc_steps = wc3_guest_heap_alloc_steps();
    const unsigned long long free_steps = wc3_guest_heap_free_steps();

    const unsigned long long da = alloc - g_hp_last_alloc;
    const unsigned long long df = free_calls - g_hp_last_free;
    const unsigned long long das = alloc_steps - g_hp_last_alloc_steps;
    const unsigned long long dfs = free_steps - g_hp_last_free_steps;
    const unsigned long long dts = g_hp_frames - g_hp_last_frames;

    g_hp_last_alloc = alloc;
    g_hp_last_free = free_calls;
    g_hp_last_alloc_steps = alloc_steps;
    g_hp_last_free_steps = free_steps;
    g_hp_last_frames = g_hp_frames;
    fprintf(stderr,
            "[heap] frames=%llu alloc=%llu free=%llu "
            "alloc/frame=%.1f steps/alloc=%.1f steps/free=%.1f "
            "depth=%u live=%u freebytes=%u largest=%u\n",
            dts, da, df,
            dts ? (double)da / (double)dts : 0.0,
            da ? (double)das / (double)da : 0.0,
            df ? (double)dfs / (double)df : 0.0,
            wc3_guest_heap_depth(), wc3_guest_heap_live(),
            wc3_guest_heap_free_bytes(), wc3_guest_heap_largest_free());
    if (!wc3_guest_heap_check())
        fprintf(stderr, "[heap] INVARIANT VIOLATION\n");
}
#endif

uint32_t hle_guest_alloc(uint32_t size)
{
    if (!g_heap_ready) heap_init();
    const uint32_t p = wc3_guest_heap_alloc(size);
    if (!p)
        fprintf(stderr, "[hle] guest heap exhausted (%u bytes live)\n",
                wc3_guest_heap_live());
    return p;
}

void hle_guest_free(uint32_t addr)
{
    wc3_guest_heap_free(addr);
}

uint32_t hle_guest_size(uint32_t addr)
{
    return wc3_guest_heap_size(addr);
}

static uint32_t hle_alloc0(uint32_t n)
{
    uint32_t p = hle_guest_alloc(n);
    if (p) memset((void *)(uintptr_t)guest_host_ptr(p), 0, n);
    return p;
}

uint32_t hle_guest_strdup(const char *s)
{
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    uint32_t p = hle_guest_alloc((uint32_t)n);
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), s, n);
    return p;
}

uint32_t hle_guest_strdup_w(const uint16_t *s)
{
    if (!s) s = (const uint16_t *)L"";
    size_t n = 0;
    while (s[n]) n++;
    uint32_t p = hle_guest_alloc((uint32_t)((n + 1) * 2));
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), s, (n + 1) * 2);
    return p;
}

/* ------------------------------------------------------------------ */
/* VirtualAlloc arena                                                  */
/* ------------------------------------------------------------------ */

static uint32_t g_va_next = GUEST_VA_BASE;
static uint32_t g_va2_next = GUEST_VA2_BASE;
static uint32_t g_va3_next = GUEST_VA3_BASE;
static uint32_t g_va4_next = GUEST_VA4_BASE;
static uint32_t g_va5_next = GUEST_VA5_BASE;
static uint32_t g_va6_next = GUEST_VA6_BASE;
static uint32_t g_va7_next = GUEST_VA7_BASE;
#if WC3_DEBUG
/* WC3_VA_TRACE=1: every reserve and release.  The interesting failure is a
 * guest write into an arena page that is no longer mapped, and the only way
 * to tell "we freed it while the guest still owned it" from "we never mapped
 * it" is the sequence of the two calls. */
static int g_va_trace;
#endif

/* A bump pointer alone is not enough.  WC3 reserves and releases 64 KB blocks
 * continuously while it loads a map, and a monotonic pointer exhausts the
 * 64 MB first arena within a minute - after which the second arena walks into
 * whatever is already mapped there and mmap fails with EEXIST.  The guest then
 * gets a NULL it treats as fatal, which is exactly the "error 4096, Object:
 * .?AVCGhostImage@@" report.  So released ranges go on a first-fit list and
 * are handed out again before the pointer moves. */
#define VA_FREE_MAX  512
#define VA_LIVE_MAX 4096
/* Every size in these tables must be the size that was actually *mapped*.
 * mmap() rounds a request up to a page, so rounding the bookkeeping to 64 KB
 * while mapping 0x10 bytes made a later MEM_RELEASE munmap() 64 KB: it took
 * the neighbours with it, and those neighbours were live blocks.  The guest
 * then wrote into pages the table still called "live" - the one crash shape
 * the report could not explain.  VA_PAGE is the only rounding that is safe. */
#define VA_PAGE 0x1000u
static uint32_t va_round(uint32_t n)
{
    return (n + VA_PAGE - 1u) & ~(VA_PAGE - 1u);
}
static struct { uint32_t addr, size; } g_va_free[VA_FREE_MAX];
static unsigned g_va_free_n;
static struct { uint32_t addr, size; } g_va_live[VA_LIVE_MAX];
static unsigned g_va_live_n;
/* Both tables are shared by every guest thread that imports VirtualAlloc, and
 * hle_call() runs the handler on the calling thread with no serialization.
 * The heap allocator serializes every call inside guest_heap.c for exactly
 * this reason; the VA tables
 * did not, so two concurrent allocations could pick the same empty slot in
 * va_live_add().  The loser's block stayed mapped but untracked, the next
 * MEM_COMMIT inside it was rejected as "not reserved", VirtualAlloc returned
 * NULL, Storm turned that into error 8 and the game raised the fatal "error
 * 4096" (the REQUEST object crash).  The window is a few instructions wide,
 * which is why the same build boots fine on the next run.
 *
 * Lock order is g_va_lock -> g_lock (guest window): guest_map/unmap take the
 * window lock inside this one, and no window entry point calls back here.
 * va_describe() stays lock-free on purpose - the crash report must work even
 * when the faulting thread died holding this lock. */
static pthread_mutex_t g_va_lock = PTHREAD_MUTEX_INITIALIZER;

/* Sorted view over g_va_live: slot indices ordered by addr.  g_va_live itself
 * stays in insertion order because va_describe() walks it without the lock -
 * a crash report must work even when the faulting thread died holding
 * g_va_lock.  Sorting the table in place would let that lock-free reader see
 * a block transiently disappear during a memmove; the separate index keeps
 * the reader exact and moves the cost to the locked path. */
static uint16_t g_va_order[VA_LIVE_MAX];
static unsigned g_va_order_n;
#define VA_ORDER_NONE ((unsigned)-1)

/* First position whose addr is greater than the key. */
static unsigned va_order_upper(uint32_t addr)
{
    unsigned lo = 0, hi = g_va_order_n;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2u;
        if (g_va_live[g_va_order[mid]].addr <= addr) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

/* Position of the entry whose addr is exactly the key, or VA_ORDER_NONE.
 * Live blocks never overlap (va_live_overlaps refuses that), so addr is a
 * unique key. */
static unsigned va_order_find(uint32_t addr)
{
    unsigned at = va_order_upper(addr);
    if (at && g_va_live[g_va_order[at - 1u]].addr == addr) return at - 1u;
    return VA_ORDER_NONE;
}

static void va_order_insert(unsigned slot)
{
    unsigned at = va_order_upper(g_va_live[slot].addr);
    memmove(&g_va_order[at + 1u], &g_va_order[at],
            (g_va_order_n - at) * sizeof g_va_order[0]);
    g_va_order[at] = (uint16_t)slot;
    g_va_order_n++;
}

/* Returns 0 when the table is full.  The caller must then give the block back:
 * a mapped but untracked range breaks the reservation model in exactly the
 * same way a lost entry does. */
static int va_live_add(uint32_t addr, uint32_t size)
{
    unsigned slot;
    for (slot = 0; slot < g_va_live_n; slot++)
        if (!g_va_live[slot].addr) break;
    if (slot == g_va_live_n) {
        if (g_va_live_n >= VA_LIVE_MAX) {
#if WC3_DEBUG && WC3_DEBUG_MEMORY
            static unsigned drops;
            if ((drops++ & 63u) == 0)
                fprintf(stderr,
                        "[va] live table full (%u slots), dropped %08X+%X\n",
                        (unsigned)VA_LIVE_MAX, addr, size);
#endif
            return 0;
        }
        g_va_live_n++;
    }
    g_va_live[slot].addr = addr;
    g_va_live[slot].size = size;
    va_order_insert(slot);
    return 1;
}

/* Does [addr, addr+size) touch a block we already own?  Two live entries for
 * one range is worse than a leak: the guest releases it once, the first entry
 * is taken, the range is unmapped, and the second entry goes on claiming
 * memory that is gone.  The crash report then says "live" about a page that
 * faults, which is the one contradiction that sends triage the wrong way.
 *
 * The arithmetic is 64-bit on purpose: a 32-bit `addr + size` wraps, and a
 * reservation that ends past 4 GB then looks like it fits.  That is exactly
 * how run 12 reserved 256 MB at 0xFBAD7000 and let the guest walk off the top
 * of its own address space. */
static int va_live_overlaps(uint32_t addr, uint32_t size)
{
    unsigned at;
    if (!size) return 0;
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    /* Live blocks never overlap, so only two neighbours can touch [lo, hi):
     * the last block starting at or below lo, and the first one above it. */
    at = va_order_upper(addr);
    if (at) {
        unsigned p = g_va_order[at - 1u];
        uint64_t elo = g_va_live[p].addr;
        if (g_va_live[p].size && lo < elo + g_va_live[p].size)
            return 1;
    }
    if (at < g_va_order_n) {
        unsigned s = g_va_order[at];
        if (g_va_live[s].size && (uint64_t)g_va_live[s].addr < hi)
            return 1;
    }
    return 0;
}

/* Is the whole range inside one live VirtualAlloc block?  A MEM_COMMIT is
 * only legal on pages that were reserved first, so this is the question
 * h_virtual_alloc has to ask instead of returning success unconditionally. */
static int va_live_covers(uint32_t addr, uint32_t size)
{
    unsigned at;
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    if (!size || hi > 0x100000000ull) return 0;
    /* A covering block must start at or below lo, so only the predecessor of
     * the insertion point can be the answer. */
    at = va_order_upper(addr);
    if (!at) return 0;
    {
        unsigned p = g_va_order[at - 1u];
        uint64_t elo = g_va_live[p].addr;
        if (!g_va_live[p].size) return 0;
        return lo >= elo && hi <= elo + g_va_live[p].size;
    }
}

/* Does the range fall inside one of the bump arenas?  A MEM_COMMIT there is
 * only legal after a reservation recorded in g_va_live; without that check the
 * guest can "commit" pages that were never reserved and then use them. */
static int va_arena_range(uint32_t addr, uint32_t size)
{
    static const struct { uint32_t base, size; } a[] = {
        { GUEST_VA_BASE,  GUEST_VA_SIZE  },
        { GUEST_VA2_BASE, GUEST_VA2_SIZE },
        { GUEST_VA3_BASE, GUEST_VA3_SIZE },
        { GUEST_VA4_BASE, GUEST_VA4_SIZE },
        { GUEST_VA5_BASE, GUEST_VA5_SIZE },
        { GUEST_VA6_BASE, GUEST_VA6_SIZE },
        { GUEST_VA7_BASE, GUEST_VA7_SIZE },
    };
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    for (unsigned i = 0; i < sizeof a / sizeof a[0]; i++) {
        uint64_t elo = a[i].base, ehi = elo + a[i].size;
        if (lo < ehi && elo < hi) return 1;
    }
    return 0;
}

/* Pages that are mapped for the lifetime of the process and are not part of
 * the VirtualAlloc arena.  Committing those is a no-op success. */
static int va_fixed_mapped(uint32_t addr, uint32_t size)
{
    return guest_ok(addr, size) && !va_arena_range(addr, size);
}

/* Like hle_android_guest_ok() but also refuses the reserved-but-not-committed
 * part of a VirtualAlloc arena.  Diagnostics that walk guest-owned lists must
 * use this: a stale link can point into a released block, and guest_ok() still
 * accepts it because the whole arena is in the layout table. */
int hle_android_guest_committed(uint32_t addr, uint32_t size)
{
    if (!size || !guest_ok(addr, size)) return 0;
    if (va_arena_range(addr, size)) {
        pthread_mutex_lock(&g_va_lock);
        int rc = va_live_covers(addr, size);
        pthread_mutex_unlock(&g_va_lock);
        return rc;
    }
    return 1;
}

/* Win32 requires dwSize == 0 for MEM_RELEASE, so the size has to come from the
 * table rather than from the call. */
static uint32_t va_live_take(uint32_t addr)
{
    unsigned at = va_order_find(addr);
    unsigned slot;
    uint32_t s;
    if (at == VA_ORDER_NONE) return 0;
    slot = g_va_order[at];
    s = g_va_live[slot].size;
    g_va_live[slot].addr = 0;
    memmove(&g_va_order[at], &g_va_order[at + 1u],
            (g_va_order_n - at - 1u) * sizeof g_va_order[0]);
    g_va_order_n--;
    return s;
}

static void va_release(uint32_t addr, uint32_t size)
{
    if (!addr || !size) return;
    /* Round the end, not the size, in 64 bits: rounding 0xFFFFFFF0 up to
     * 0x100000000 wraps to zero and would put a bogus entry on the free list. */
    uint64_t end = ((uint64_t)addr + size + VA_PAGE - 1u) & ~(uint64_t)(VA_PAGE - 1u);
    if (end > 0x100000000ull) {
        fprintf(stderr, "[va] release %08X+%X crosses 4 GB, ignored\n", addr, size);
        return;
    }
    size = (uint32_t)(end - addr);
#if WC3_DEBUG
    if (g_va_trace)
        fprintf(stderr, "[va] free %08X+%X (list=%u)\n", addr, size, g_va_free_n);
#endif
    /* Releasing a range that a live block covers would put memory on the free
     * list that the guest still owns.  With page-exact sizes this cannot
     * happen; keeping the check means a future size bug shows up as a
     * dropped release instead of as corruption. */
    if (va_live_overlaps(addr, size)) {
        fprintf(stderr, "[va] release %08X+%X overlaps a live block, ignored\n",
                addr, size);
        return;
    }
    /* Coalesce with a neighbour: a map unload releases a run of adjacent
     * blocks and handing them back one at a time fragments the list. */
    for (unsigned i = 0; i < g_va_free_n; i++) {
        if (g_va_free[i].addr == addr && g_va_free[i].size == size) return;  /* duplicate */
        if ((uint64_t)g_va_free[i].addr + g_va_free[i].size == addr) { g_va_free[i].size += size; return; }
        if ((uint64_t)addr + size == g_va_free[i].addr) { g_va_free[i].addr = addr; g_va_free[i].size += size; return; }
    }
    if (g_va_free_n < VA_FREE_MAX) {
        g_va_free[g_va_free_n].addr = addr;
        g_va_free[g_va_free_n].size = size;
        g_va_free_n++;
    }
    /* A full list is not an error: the block stays unmapped and the bump
     * pointer simply keeps moving. */
}

/* "Is this arena address supposed to be mapped?" - the one question a
 * use-after-free in the guest and a bookkeeping bug on our side answer
 * differently, and the answer has to be in the crash report. */
void va_describe(uint32_t a, char *out, size_t cap)
{
    for (unsigned i = 0; i < g_va_live_n; i++)
        if (g_va_live[i].addr &&
            (uint64_t)a >= g_va_live[i].addr &&
            (uint64_t)a < (uint64_t)g_va_live[i].addr + g_va_live[i].size) {
            snprintf(out, cap, "live %08X+%X", g_va_live[i].addr, g_va_live[i].size);
            return;
        }
    for (unsigned i = 0; i < g_va_free_n; i++)
        if ((uint64_t)a >= g_va_free[i].addr &&
            (uint64_t)a < (uint64_t)g_va_free[i].addr + g_va_free[i].size) {
            snprintf(out, cap, "FREED %08X+%X", g_va_free[i].addr, g_va_free[i].size);
            return;
        }
    snprintf(out, cap, "untracked");
}

static uint32_t va_take(uint32_t size)
{
    for (unsigned i = 0; i < g_va_free_n; i++) {
        if (g_va_free[i].size < size) continue;
        uint32_t p = g_va_free[i].addr;
        /* A free entry that a live block still covers is stale bookkeeping.
         * guest_commit() below would succeed on it (mprotect cannot tell) and
         * hand out memory the guest already owns. */
        if (va_live_overlaps(p, size)) {
#if WC3_DEBUG
            if (g_va_trace) fprintf(stderr, "[va] stale free %08X+%X skipped\n", p, size);
#endif
            continue;
        }
        /* The range may still be mapped (a release that only decommitted), so
         * a failed map is not a reason to skip the block - a failed mprotect
         * is. */
        if (!guest_map(p, size)) {
            /* A free entry is always unmapped, because h_virtual_free()
             * munmaps exactly what the live entry recorded.  So EEXIST here
             * means the tables disagree; taking the block would hand out
             * memory that is already in use.  Skip it instead. */
#if WC3_DEBUG
            if (g_va_trace) fprintf(stderr, "[va] free %08X+%X still mapped, skipped\n", p, size);
#endif
            continue;
        }
#if WC3_DEBUG
        if (g_va_trace) fprintf(stderr, "[va] reuse %08X+%X\n", p, size);
#endif
        g_va_free[i].addr += size;
        g_va_free[i].size -= size;
        if (!g_va_free[i].size) g_va_free[i] = g_va_free[--g_va_free_n];
        return p;
    }
    return 0;
}

static uint32_t va_alloc(uint32_t size)
{
    /* Round in 64 bits: a 32-bit `size + 0xFFFF` wraps to a tiny value for a
     * request near 4 GB, and the allocator then hands out far less than the
     * guest asked for. */
    uint64_t rounded = ((uint64_t)size + 0xFFFFu) & ~0xFFFFull;
    if (!size) rounded = 0x1000;
    if (rounded > 0xFFFFFFFFull) return 0;
    size = (uint32_t)rounded;

    uint32_t p = va_take(size);
    if (p) {
        if (va_live_add(p, size)) return p;
        /* The range is mapped but the live table is full.  Give it back
         * instead of handing the guest a block the next MEM_COMMIT cannot
         * validate; the release path is safe here because nothing covers it. */
        guest_unmap(p, size);
        va_release(p, size);
    }

    /* Every bound is 64-bit.  With 32-bit arithmetic `next + size` wrapped,
     * so an arena whose bump pointer sat near 4 GB accepted a 256 MB reserve
     * that ran past the end of the address space.  The guest then received
     * addresses that only exist after the wrap and faulted on the first
     * write (run 12: reserve at 0xFBAD7000, bucket array at 0xFFFFFF80). */
    static struct {
        uint32_t *next, base, size;
        const char *name;
    } arenas[] = {
        { &g_va_next,  GUEST_VA_BASE,  GUEST_VA_SIZE,  "bump"  },
        { &g_va2_next, GUEST_VA2_BASE, GUEST_VA2_SIZE, "bump2" },
        { &g_va3_next, GUEST_VA3_BASE, GUEST_VA3_SIZE, "bump3" },
        { &g_va4_next, GUEST_VA4_BASE, GUEST_VA4_SIZE, "bump4" },
        { &g_va5_next, GUEST_VA5_BASE, GUEST_VA5_SIZE, "bump5" },
        { &g_va6_next, GUEST_VA6_BASE, GUEST_VA6_SIZE, "bump6" },
        { &g_va7_next, GUEST_VA7_BASE, GUEST_VA7_SIZE, "bump7" },
    };

    /* Something else may own the range the bump pointer is sitting on.  Skip
     * forward instead of failing the allocation: a NULL here is fatal to the
     * guest, and the conflicting mapping is usually a few pages wide. */
    for (unsigned attempt = 0; attempt < 64; attempt++) {
        int skipped = 0;
        for (unsigned ai = 0; ai < sizeof arenas / sizeof arenas[0]; ai++) {
            uint32_t q = *arenas[ai].next;
            if ((uint64_t)q + size >
                (uint64_t)arenas[ai].base + arenas[ai].size)
                continue;
            *arenas[ai].next += size;
            if (guest_map(q, size)) {
                if (!va_live_add(q, size)) {
                    /* Same rule as the free-list path: a block the table
                     * cannot track is unusable, so unmap it and try the next
                     * arena.  The bump pointer has already moved past q. */
                    guest_unmap(q, size);
                    continue;
                }
#if WC3_DEBUG
                if (g_va_trace)
                    fprintf(stderr, "[va] %s %08X+%X\n", arenas[ai].name, q, size);
#endif
                return q;
            }
#if WC3_DEBUG
            if (g_va_trace)
                fprintf(stderr, "[va] %s %08X+%X BUSY\n", arenas[ai].name, q, size);
#endif
            skipped = 1;
        }
        if (!skipped) break;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* handles                                                             */
/* ------------------------------------------------------------------ */

#define GH_MAX 512
#define GH_BASE 0x00000100u
#define GH_INVALID 0xFFFFFFFFu

/* Events, mutexes and semaphores are handed out from their own range, because
 * the launcher's CRT creates one per lock object and a fixed table of 64 made
 * CreateEventA start returning GH_INVALID after the first ~60 objects - the
 * guest then retried 2000 times and the boot stalled.
 *
 * The range is split in three: real mutexes get their own range, stateless
 * objects (semaphores, thread handles) come next, real events last.  They must
 * not overlap, or a mutex handle would resolve to somebody's event. */
#define MUTEX_BASE 0x00080000u
#define MUTEX_END  0x00088000u
#define SYNC_BASE  0x00088000u
#define SYNC_MID   0x00090000u
#define SYNC_END   0x000A0000u
static uint32_t g_sync_next;

static uint32_t gh_new_sync(void)
{
    uint32_t n = (SYNC_MID - SYNC_BASE) / 4u;
    /* CP-3: several guest threads create events/semaphores at once; a plain
     * increment lost handles and could hand out the same slot twice. */
    uint32_t slot = __atomic_fetch_add(&g_sync_next, 1u, __ATOMIC_RELAXED);
    return SYNC_BASE + (slot % n) * 4u;
}

typedef struct {
    int  used;
    int  kind;          /* 0 free, 1 file, 2 dir, 3 event/mutex, 4 map */
    int  fd;
    DIR *dir;
    char pattern[256];
    char dirpath[512];
    uint32_t state;
    uint32_t file_map_base;
    uint32_t file_map_size;
    uint32_t iocp_port;      /* CreateIoCompletionPort association */
    uint32_t iocp_key;
    int      save_trace;     /* opened under Save/ or a .w3z/.w3v path */
    int      overlapped;     /* FILE_FLAG_OVERLAPPED: use OVERLAPPED offsets */
} GHandle;

static GHandle g_handles[GH_MAX];
static GHandle g_sync_dummy;
static uint32_t g_gh_hint;

static uint32_t gh_new(int kind)
{
    /* CP-3: claim the slot with a CAS so two guest threads creating files at
     * the same time cannot hand out the same handle, and start the scan at a
     * monotone hint so the common create/close wave does not walk all 512
     * entries every time.  Zeroing starts after `used` so the claim survives. */
    for (uint32_t n = 0; n < GH_MAX; n++) {
        uint32_t i = (g_gh_hint + n) % GH_MAX;
        GHandle *g = &g_handles[i];
        int expect = 0;
        if (!__atomic_compare_exchange_n(&g->used, &expect, 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        memset((char *)g + offsetof(GHandle, kind), 0,
               sizeof *g - offsetof(GHandle, kind));
        g->kind = kind;
        g->fd = -1;
        g_gh_hint = (i + 1u) % GH_MAX;
        return GH_BASE + i * 4u;
    }
    return GH_INVALID;
}

static GHandle *gh_get(uint32_t h)
{
    if (h >= SYNC_BASE && h < SYNC_END) {
        /* A stateless sync object: re-arm the dummy on every lookup so that a
         * CloseHandle() memset cannot leave it looking free. */
        memset(&g_sync_dummy, 0, sizeof g_sync_dummy);
        __atomic_store_n(&g_sync_dummy.used, 1, __ATOMIC_RELAXED);
        g_sync_dummy.kind = 3;
        g_sync_dummy.fd = -1;
        return &g_sync_dummy;
    }
    if (h < GH_BASE) return NULL;
    uint32_t i = (h - GH_BASE) / 4u;
    if (i >= GH_MAX || !__atomic_load_n(&g_handles[i].used, __ATOMIC_ACQUIRE))
        return NULL;
    return &g_handles[i];
}

/* ------------------------------------------------------------------ */
/* path translation                                                    */
/* ------------------------------------------------------------------ */

static void win_path(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    if (!in) { snprintf(out, cap, "."); return; }
    /* "Z:\a\b" -> "/a/b" (Z: is the fake drive for the POSIX root, so the
     * absolute path the game builds from GetModuleFileNameA still resolves);
     * "C:\foo" -> "foo"; "C:" -> "."; "\\server" -> "/server" */
    if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        if ((in[0] == 'Z' || in[0] == 'z') && (in[2] == '\\' || in[2] == '/'))
            out[o++] = '/';
        in += 2;
    }
    while (*in == '\\' || *in == '/') {
        /* a single leading slash is kept, a UNC prefix collapses */
        if (o == 0) { if (o + 1 < cap) out[o++] = '/'; }
        in++;
    }
    for (; *in && o + 1 < cap; in++) {
        char ch = *in;
        if (ch == '\\') ch = '/';
        out[o++] = ch;
    }
    out[o] = 0;
    if (o == 0) snprintf(out, cap, ".");
}

/* The inverse: "/data/x/war3.exe" -> "Z:\data\x\war3.exe".  Anything that hands
 * the guest an *absolute* path has to use this form.  The launcher takes the
 * directory of its own image by cutting at the last backslash, so a POSIX
 * string survives that cut whole and becomes "вЂ¦/war3.exe/War3.mpq". */
static void posix_to_win(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    if (!in) { snprintf(out, cap, "."); return; }
    if (in[0] == '/') { if (o + 2 < cap) { out[o++] = 'Z'; out[o++] = ':'; } }
    for (; *in && o + 1 < cap; in++)
        out[o++] = (*in == '/') ? '\\' : *in;
    out[o] = 0;
    if (o == 0) snprintf(out, cap, ".");
}

static uint32_t filetime_now(void){
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t t = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull +
                 (uint64_t)(ts.tv_nsec / 100);
    return (uint32_t)t;   /* low dword; callers write both halves */
}

static void wr_filetime(uint32_t dst, uint64_t t)
{
    wr32g(dst, (uint32_t)t);
    wr32g(dst + 4, (uint32_t)(t >> 32));
}

static uint64_t filetime_from_time_t(time_t t)
{
    return ((uint64_t)t + 11644473600ull) * 10000000ull;
}

static uint32_t st_attrs(const struct stat *st)
{
    if (S_ISDIR(st->st_mode)) return 0x10u;
    uint32_t a = 0x80u;
    if (!(st->st_mode & S_IWUSR)) a |= 0x01u;
    return a;
}

/* Original 1.27.1.7085 war3.exe FILETIME (2016-12-09T06:05:09.9369520Z).
 * rubattle's version string is "war3.exe <date> <time> <size>"; the Android
 * copy carries its install mtime, so pin the value the server expects. */
#define WAR3_EXE_PIN_FILETIME 0x01D251E232879030ull

static void pin_war3_exe_time(uint32_t dst, const char *name)
{
#if WC3_W3L_GATEWAY_RUBATTLE
    if (name && strcasecmp(name, "war3.exe") == 0) {
        wr_filetime(dst + 4, WAR3_EXE_PIN_FILETIME);
        wr_filetime(dst + 12, WAR3_EXE_PIN_FILETIME);
        wr_filetime(dst + 20, WAR3_EXE_PIN_FILETIME);
    }
#else
    (void)dst;
    (void)name;
#endif
}

static void fill_find_data(uint32_t dst, const char *name, const struct stat *st)
{
    memset((void *)(uintptr_t)guest_host_ptr(dst), 0, 318);
    wr32g(dst + 0, st ? st_attrs(st) : 0x80u);
    uint64_t ft = st ? filetime_from_time_t(st->st_mtime) : 0;
    wr_filetime(dst + 4, ft);
    wr_filetime(dst + 12, ft);
    wr_filetime(dst + 20, ft);
    uint64_t size = st ? (uint64_t)st->st_size : 0;
    wr32g(dst + 28, (uint32_t)(size >> 32));
    wr32g(dst + 32, (uint32_t)size);
    size_t n = strlen(name);
    if (n > 259) n = 259;
    memcpy((void *)(uintptr_t)guest_host_ptr(dst + 44), name, n);
    /* 8.3 alias: first six chars + '~' + extension, as the shell reports. */
    char alt[14]; memset(alt, 0, sizeof alt);
    size_t k = 0;
    for (size_t i = 0; i < n && k < 6 && name[i] != '.'; i++) alt[k++] = name[i];
    alt[k++] = '~'; alt[k++] = '1';
    const char *dot = strrchr(name, '.');
    if (dot && dot[1]) {
        alt[k++] = '.';
        for (size_t i = 1; dot[i] && k < 13; i++) alt[k++] = dot[i];
    }
    memcpy((void *)(uintptr_t)guest_host_ptr(dst + 304), alt, 13);
}

/* ------------------------------------------------------------------ */
/* misc helpers                                                        */
/* ------------------------------------------------------------------ */

static uint32_t g_fake_next = 0x00001000u;

static void report_begin(void);
static void report_end(void);
static int  g_in_report;

static void note_missing(const HleEnt *e)
{
    char buf[104];
    if (e->name[0]) snprintf(buf, sizeof buf, "%s!%s", e->dll, e->name);
    else            snprintf(buf, sizeof buf, "%s!#%u", e->dll, (unsigned)e->ord);
    for (int i = 0; i < g_miss_count; i++)
        if (!strcmp(g_miss[i], buf)) { g_miss_calls[i]++; return; }
    if (g_miss_count < MISS_MAX) {
        snprintf(g_miss[g_miss_count], sizeof g_miss[0], "%s", buf);
        g_miss_calls[g_miss_count] = 1;
        g_miss_count++;
    }
}

static void hle_stub(CPU *c)
{
    (void)c;
}

/* ------------------------------------------------------------------ */
/* KERNEL32                                                            */
/* ------------------------------------------------------------------ */

static void h_get_version(CPU *c) { c->eax = 0x0A280105u; } /* 5.1 build 2600, Win10 major/minor ignored */
static void h_is_processor_feature(CPU *c)
{
    /* PF_FLOATING_POINT_PRECISION_ERRATA == 0.  A CRT that is told "yes"
     * takes the slow path through every float comparison. */
    c->eax = arg32(c, 0) == 0 ? 0 : 1;
}
static void h_get_last_error(CPU *c) { c->eax = c->hle_last_error; }
static void h_set_last_error(CPU *c) { c->hle_last_error = arg32(c, 0); }
static void h_identity(CPU *c) { c->eax = arg32(c, 0); }
static void h_zero(CPU *c) { c->eax = 0; }
static void h_one(CPU *c) { c->eax = 1; }
static void h_noop(CPU *c) { (void)c; }

/* _calloc_crt(num, size): the CRT allocates its onexit table and the
 * __argv/__envp block through this.  Returning 0 leaves those tables null and
 * the CRT walks a null pointer later, so it must really allocate. */
static void h_calloc_crt(CPU *c)
{
    uint32_t n = arg32(c, 0), size = arg32(c, 1);
    uint32_t total = n * size;
    c->eax = hle_alloc0(total ? total : 1);
}

/* GetVersionExA.  dwOSVersionInfoSize is a promise about the caller's buffer,
 * and the caller means it: L_6F093120 does `sub esp, 0xA0` and puts an
 * OSVERSIONINFOEXA (0x9C) at [ebp-0xA0], so the stack cookie sits at [ebp-4],
 * exactly 156 bytes in.  The old stub always memset 276 bytes - the wide
 * OSVERSIONINFOEX layout - which ran 120 bytes past the buffer, through the
 * cookie, and every exit path of that function calls the cookie check
 * (0x6F78E855) first: `[lift] UNIMPLEMENTED 6F78F45A int 0x29` was
 * __report_gsfailure, not a feature probe.  Write exactly what was asked for. */
static void h_get_version_ex(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (!p || !guest_ok(p, 4)) { c->eax = 0; return; }
    uint32_t size = rd32g(p);
    if (size < 0x94u || size > 0x11Cu || !guest_ok(p, size)) { c->eax = 0; return; }
    memset((void *)(uintptr_t)guest_host_ptr(p), 0, size);
    wr32g(p + 0, size);
    wr32g(p + 4, 5);             /* dwMajorVersion: XP   */
    wr32g(p + 8, 1);             /* dwMinorVersion       */
    wr32g(p + 12, 2600);         /* dwBuildNumber        */
    wr32g(p + 16, 2);            /* VER_PLATFORM_WIN32_NT; szCSDVersion stays "" */
    if (size >= 0x9Cu) {         /* OSVERSIONINFOEXA only */
        wr16g(p + 148, 0);       /* wServicePackMajor */
        wr16g(p + 150, 0);       /* wServicePackMinor */
        wr16g(p + 152, 0);       /* wSuiteMask        */
        wr8g(p + 154, 1);        /* wProductType = VER_NT_WORKSTATION */
        wr8g(p + 155, 0);        /* wReserved         */
    }
    c->eax = 1;
}

static void h_get_system_info(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 36)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 36);
        wr16g(p + 0, 0);                 /* wProcessorArchitecture = x86 */
        wr32g(p + 4, 0x1000);            /* dwPageSize */
        wr32g(p + 8, 0x00400000);        /* lpMinimumApplicationAddress */
        wr32g(p + 12, 0x7FFEFFFF);       /* lpMaximumApplicationAddress */
        wr32g(p + 16, 3);                /* dwActiveProcessorMask */
        wr32g(p + 20, 4);                /* dwNumberOfProcessors */
        wr32g(p + 24, 1);                /* dwProcessorType = 586 */
        wr32g(p + 28, 0x10000);          /* dwAllocationGranularity */
        wr16g(p + 32, 6);                /* wProcessorLevel */
        wr16g(p + 34, 0x3A09);           /* wProcessorRevision */
    }
    c->eax = 0;
}

static void h_global_memory_status(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 32)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 32);
        wr32g(p + 0, 2048);          /* dwLength */
        wr32g(p + 4, 55);            /* dwMemoryLoad */
        wr32g(p + 8, 0x7FFFFFFF);    /* total phys */
        wr32g(p + 12, 0x3FFFFFFF);   /* avail phys */
        wr32g(p + 16, 0xFFFFFFFF);   /* total page file */
        wr32g(p + 20, 0x7FFFFFFF);   /* avail page file */
        wr32g(p + 24, 0x7FFFFFFF);   /* total virtual */
        wr32g(p + 28, 0x3FFFFFFF);   /* avail virtual */
    }
    c->eax = 0;
}

static void h_get_startup_info(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 68)) memset((void *)(uintptr_t)guest_host_ptr(p), 0, 68);
    c->eax = 0;
}

/* GetCommandLineA returns the string itself.  g_cmdline_cell is only the
 * one-word _acmdln data import and must not be handed to callers: Storm's
 * option parser reads this return value and otherwise sees a pointer's bytes
 * instead of "-classic"/"-loadfile". */
static void h_get_command_line(CPU *c) { c->eax = g_cmdline_str ? g_cmdline_str : g_cmdline_cell; }

static void h_get_module_file_name(CPU *c)
{
    uint32_t hmod = arg32(c, 0), buf = arg32(c, 1), n = arg32(c, 2);
    /* Windows form on purpose: the game takes the directory by cutting at the
     * last backslash, and a POSIX path has none - it then treats war3.exe as a
     * directory and looks for War3.mpq inside it.
     *
     * Miles calls this with its own hInstance while its DllMain runs.  The
     * returned directory is cached in MSS+0x51610 and later used to scan
     * redist\miles\*.m3d.  Returning an empty string for every non-war3
     * module made that scan start at the filesystem root and miss the
     * provider. */
    const char *path = g_exe_path_win;
    if (hmod && hmod != GUEST_IMAGE_WAR3) {
        const char *module_path = mod_windows_path(hmod);
        path = module_path ? module_path : "";
    }
    if (!buf || !n || !guest_ok(buf, n)) { c->eax = 0; return; }
    size_t len = strlen(path);
    if (len >= n) len = n - 1;
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), path, len);
    ((char *)(uintptr_t)guest_host_ptr(buf))[len] = 0;
    c->eax = (uint32_t)len;
}

static void h_get_windows_directory(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *d = "C:\\WINDOWS";
    size_t len = strlen(d);
    if (!buf || !n || !guest_ok(buf, n)) { c->eax = 0; return; }
    if (len >= n) len = n - 1;
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), d, len + 1);
    c->eax = (uint32_t)len;
}

static void h_get_system_directory(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *d = "C:\\WINDOWS\\SYSTEM32";
    size_t len = strlen(d);
    if (!buf || !n || !guest_ok(buf, n)) { c->eax = 0; return; }
    if (len >= n) len = n - 1;
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), d, len);
    ((char *)(uintptr_t)guest_host_ptr(buf))[len] = 0;
    c->eax = (uint32_t)len;
}

static void h_get_current_directory(CPU *c)
{
    uint32_t n = arg32(c, 0), buf = arg32(c, 1);
    char host[512];
    if (!getcwd(host, sizeof host)) host[0] = 0;
    /* Report it with the Z: drive that win_path() maps back to the POSIX
     * root.  A C: path would be stripped as relative and then resolved
     * against the work directory a second time. */
    char win[600];
    posix_to_win(host, win, sizeof win);
    size_t len = strlen(win);
    if (!buf || !n || !guest_ok(buf, n)) { c->eax = (uint32_t)len + 1; return; }
    if (len >= n) { c->eax = (uint32_t)len + 1; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), win, len + 1);
    c->eax = (uint32_t)len;
}

static void h_set_current_directory(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    int rc = chdir(host);
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[file] chdir \"%s\" -> %d\n", host, rc);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

/* GetTempPathA/W: the game asks for a writable directory right before it
 * opens a movie, appends the movie name to that buffer, and passes the result
 * to DirectShow.  The previous unbound import got argc 0, so hle_call() popped
 * four bytes instead of twelve and left the caller's stack eight bytes low on
 * every call; the handler also never wrote the buffer, so the game's static
 * path buffer kept growing ("IntroX.mpq" + "IntroX.mpq" + ...).  The guest is
 * already running with its working directory at the data/movie directory, and
 * that is the directory whose contents it expects here (the Windows build
 * extracted the movie there); prefer it over the app cache so appending the
 * movie name resolves to the file that actually exists.  TMPDIR remains the
 * fallback when cwd is not writable.  Both are resolved through the same Z:
 * mapping as every other absolute guest path. */
static int h_temp_path_win(char *out, size_t cap)
{
    char host[512];
    const char *tmp = getenv("TMPDIR");
    struct stat st;

    if (!getcwd(host, sizeof host) || access(host, W_OK) != 0) {
        if (!tmp || !tmp[0] || stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode) ||
            access(tmp, W_OK) != 0)
            return -1;
        snprintf(host, sizeof host, "%s", tmp);
    }

    posix_to_win(host, out, cap);
    size_t len = strlen(out);
    if (!len || len + 2 > cap) return -1;
    if (out[len - 1] != '\\') {
        out[len++] = '\\';
        out[len] = 0;
    }
    return (int)len;
}

static void h_get_temp_path_a(CPU *c)
{
    /* Win32 order is (nBufferLength, lpBuffer), not the other way round.  The
     * reversed read made the handler treat the size (260) as a guest pointer
     * and the buffer pointer as a size, so guest_ok() rejected the call and
     * the caller's path buffer kept its stale contents. */
    uint32_t n = arg32(c, 0), buf = arg32(c, 1);
    char win[600];
    int len = h_temp_path_win(win, sizeof win);
    if (len < 0) { c->eax = 0; return; }
    uint32_t need = (uint32_t)len + 1;
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[hle] GetTempPathA(n=%u, buf=%08X) -> \"%s\" (%d)\n",
            n, buf, win, len);
#endif
    if (!buf || !n || !guest_ok(buf, n) || n < need) {
        /* Windows returns the required size *including* the terminator when
         * the caller's buffer is too small. */
        c->eax = need;
        return;
    }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), win, (size_t)len + 1);
    c->eax = (uint32_t)len;
}

static void h_get_temp_path_w(CPU *c)
{
    uint32_t n = arg32(c, 0), buf = arg32(c, 1);
    char win[600];
    int len = h_temp_path_win(win, sizeof win);
    if (len < 0) { c->eax = 0; return; }
    uint32_t need = (uint32_t)len + 1;
    if (!buf || !n || n > 0x10000u || !guest_ok(buf, n * 2u) || n < need) {
        c->eax = need;
        return;
    }
    for (uint32_t i = 0; i <= (uint32_t)len; i++)
        wr16g(buf + i * 2u, (uint16_t)(unsigned char)win[i]);
    c->eax = (uint32_t)len;
}

static void h_get_full_path_name(CPU *c)
{
    uint32_t name = arg32(c, 0), n = arg32(c, 1), out = arg32(c, 2), last = arg32(c, 3);
    char host[512], full[1024];
    win_path(gstr(name), host, sizeof host);
    if (host[0] == '/') snprintf(full, sizeof full, "%s", host);
    else {
        char cwd[512];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(full, sizeof full, "%s/%s", cwd, host);
    }
    char win[1100];
    posix_to_win(full, win, sizeof win);
    size_t len = strlen(win);
    if (last && guest_ok(last, 4)) wr32g(last, out + (uint32_t)len);
    if (!out || !n || !guest_ok(out, n)) { c->eax = (uint32_t)len; return; }
    size_t copy = len < n - 1 ? len : n - 1;
    memcpy((void *)(uintptr_t)guest_host_ptr(out), win, copy);
    ((char *)(uintptr_t)guest_host_ptr(out))[copy] = 0;
    c->eax = (uint32_t)copy;
}

/* Windows paths are case-insensitive, Android's are not.  The launcher asks for
 * "War3.mpq" while the pushed file is "war3.mpq", so every open and stat has to
 * resolve the real spelling first.  Only the leaf is matched: a recursive
 * per-component search would cost a directory scan per level for no benefit
 * here, since the game's data files all sit in the working directory. */
static int ci_resolve(const char *path, char *out, size_t cap)
{
    if (access(path, F_OK) == 0) { snprintf(out, cap, "%s", path); return 0; }

    const char *slash = strrchr(path, '/');
    const char *leaf = slash ? slash + 1 : path;
    if (!*leaf) { snprintf(out, cap, "%s", path); return -1; }

    char dirbuf[512];
    const char *dir = ".";
    if (slash) {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dirbuf) n = sizeof dirbuf - 1;
        memcpy(dirbuf, path, n);
        dirbuf[n] = 0;
        dir = dirbuf;
    }
    DIR *d = opendir(dir);
    if (!d) { snprintf(out, cap, "%s", path); return -1; }

    struct dirent *e;
    int rc = -1;
    while ((e = readdir(d)) != NULL) {
        if (strcasecmp(e->d_name, leaf)) continue;
        /* +1 keeps the separator: `slash - path` stops *before* the '/', so a
         * plain "%.*s%s" glues the leaf onto the directory name
         * ("/a/b" + "c.mpq" -> "/a/bc.mpq"). */
        if (slash) snprintf(out, cap, "%.*s%s", (int)(slash - path) + 1, path, e->d_name);
        else snprintf(out, cap, "%s", e->d_name);
        rc = 0;
        break;
    }
    closedir(d);
    if (rc != 0) snprintf(out, cap, "%s", path);
    return rc;
}

/* Resolve a guest path to an absolute host path for a host-side consumer
 * (the movie player is a Java process component).  The guest path may be
 * relative to the current game directory, may use Windows separators, and may
 * differ in leaf case from the pushed file.  The returned path is not required
 * to exist: the caller reports the open failure with its own diagnostic. */
int hle_android_resolve_path(const char *guest, char *out, size_t cap)
{
    if (!guest || !out || cap == 0) return -1;

    char host[2048];
    win_path(guest, host, sizeof host);

    char resolved[2048];
    if (ci_resolve(host, resolved, sizeof resolved) != 0)
        snprintf(resolved, sizeof resolved, "%s", host);

    char real[2048];
    if (realpath(resolved, real) != NULL) {
        snprintf(out, cap, "%s", real);
        return 0;
    }

    if (resolved[0] == '/') {
        snprintf(out, cap, "%s", resolved);
        return 0;
    }

    char cwd[1024];
    if (getcwd(cwd, sizeof cwd) != NULL) {
        snprintf(out, cap, "%s/%s", cwd, resolved);
        return 0;
    }
    snprintf(out, cap, "%s", resolved);
    return 0;
}

/* ------------------------------------------------------------------ */
/* VERSION.dll: VS_VERSIONINFO from the PE resource section            */
/* ------------------------------------------------------------------ */
/*
 * ver-IX86-3.dll and Storm.dll both import VERSION.dll.  The version DLL's
 * CheckRevision reads the fixed file info of the file it checks, so returning
 * a fabricated block would change the value the client sends in the version
 * check.  Read the real RT_VERSION resource instead; the file is the licensed
 * game image already present in the data directory.
 */

typedef struct {
    uint32_t rva, vsize, raw, rawsize;
} VerSec;

typedef struct {
    VerSec   sec[32];
    int      nsec;
    uint32_t res_rva, res_size, res_off;
} VerPe;

static uint16_t ver16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint32_t ver32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint32_t ver_align4(uint32_t v) { return (v + 3u) & ~3u; }

static int ver_rva_to_off(const VerPe *pe, size_t n, uint32_t rva,
                          uint32_t need, uint32_t *out)
{
    for (int i = 0; i < pe->nsec; i++) {
        const VerSec *s = &pe->sec[i];
        uint32_t span = s->vsize > s->rawsize ? s->vsize : s->rawsize;
        if (rva < s->rva || rva - s->rva >= span) continue;
        uint32_t delta = rva - s->rva;
        if (delta + need > s->rawsize) return -1;
        uint64_t off = (uint64_t)s->raw + delta;
        if (off + need > n) return -1;
        *out = (uint32_t)off;
        return 0;
    }
    return -1;
}

static int ver_parse_pe(const uint8_t *d, size_t n, VerPe *pe)
{
    memset(pe, 0, sizeof *pe);
    if (n < 0x40) return -1;
    uint32_t nt = ver32(d + 0x3c);
    if ((uint64_t)nt + 24 > n || ver32(d + nt) != 0x00004550u) return -1;
    int nsec = ver16(d + nt + 6);
    uint16_t optsz = ver16(d + nt + 20);
    uint32_t opt = nt + 24;
    if (nsec <= 0 || nsec > (int)(sizeof pe->sec / sizeof pe->sec[0])) return -1;
    if ((uint64_t)opt + optsz > n || optsz < 96) return -1;
    uint16_t magic = ver16(d + opt);
    uint32_t dd = opt + (magic == 0x10b ? 96u : 112u);
    if (magic != 0x10b && magic != 0x20b) return -1;
    if (dd + 3u * 8u > opt + optsz) return -1;
    pe->res_rva  = ver32(d + dd + 2u * 8u);
    pe->res_size = ver32(d + dd + 2u * 8u + 4u);
    uint32_t st = opt + optsz;
    if ((uint64_t)st + (uint64_t)nsec * 40u > n) return -1;
    pe->nsec = nsec;
    for (int i = 0; i < nsec; i++) {
        const uint8_t *s = d + st + (uint32_t)i * 40u;
        pe->sec[i].vsize   = ver32(s + 8);
        pe->sec[i].rva     = ver32(s + 12);
        pe->sec[i].rawsize = ver32(s + 16);
        pe->sec[i].raw     = ver32(s + 20);
    }
    if (!pe->res_rva || !pe->res_size) return -1;
    if (ver_rva_to_off(pe, n, pe->res_rva, 16, &pe->res_off) != 0) return -1;
    if ((uint64_t)pe->res_off + pe->res_size > n) return -1;
    return 0;
}

/* Offsets inside a resource directory are relative to the resource section,
 * not to the image.  `rel' is such an offset; the caller already bounds it by
 * res_size. */
static int ver_res_find(const uint8_t *d, const VerPe *pe, uint32_t rel,
                        uint32_t id, int first, uint32_t *child)
{
    if (rel & 0x80000000u || rel + 16u > pe->res_size) return -1;
    uint64_t base = (uint64_t)pe->res_off + rel;
    if (base + 16u > pe->res_off + pe->res_size) return -1;
    const uint8_t *p = d + base;
    unsigned named = ver16(p + 12), ids = ver16(p + 14);
    unsigned total = named + ids;
    if ((uint64_t)rel + 16u + (uint64_t)total * 8u > pe->res_size) return -1;
    p += 16;
    for (unsigned i = 0; i < total; i++, p += 8) {
        uint32_t name = ver32(p);
        uint32_t off  = ver32(p + 4);
        if (first || (!(name & 0x80000000u) && name == id)) {
            *child = off & 0x7fffffffu;
            return 0;
        }
    }
    return -1;
}

#include "hle_android_part01.h"
#include "hle_android_part02.h"
#include "hle_android_part03.h"
#include "hle_android_part04.h"
#include "hle_android_part05.h"
#include "hle_android_part06.h"
#include "hle_android_part07.h"

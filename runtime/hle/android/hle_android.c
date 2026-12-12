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

/* Every range the guest may legally touch.  Built from the layout macros in
 * host.h rather than written out again: this table used to be a hand copy, and
 * a hand copy of a moved layout is a lie that only shows up as a refused
 * pointer much later.  The Android layout is different from the Windows one -
 * see host.h and docs/ANDROID_WSI.md section 10. */
static const struct { uint32_t lo, hi; } g_arenas[] = {
    { GUEST_IMAGE_WAR3,  0x01000000u },                              /* war3.exe + room */
    { GUEST_HEAP_BASE,   GUEST_HEAP_BASE + GUEST_HEAP_SIZE },        /* guest heap (Storm) */
    { GUEST_HLE_HEAP_BASE, GUEST_HLE_HEAP_BASE + GUEST_HLE_HEAP_SIZE }, /* HLE heap */
    { GUEST_VA_BASE,     GUEST_VA_BASE + GUEST_VA_SIZE },            /* VirtualAlloc arena 1 */
    { GUEST_IMAGE_STORM, GUEST_IMAGE_STORM + 0x00100000u },          /* Storm.dll */
    { GUEST_IMAGE_MSS,   GUEST_IMAGE_MSS + 0x00100000u },            /* Mss32.dll */
    { GUEST_IMAGE_MSSFAST, GUEST_IMAGE_MSSFAST + 0x00020000u },      /* Mssfast.m3d */
    { GUEST_IMAGE_MP3DEC, GUEST_IMAGE_MP3DEC + 0x00040000u },        /* Mp3dec.asi */
    { GUEST_IMAGE_VER,    GUEST_IMAGE_VER + 0x00010000u },           /* ver-IX86-3.dll */
    { GUEST_STACK_BASE,  GUEST_STACK_BASE + GUEST_STACK_SIZE },      /* main guest stack */
    { GUEST_THREAD_STACK_BASE, GUEST_THREAD_STACK_BASE +
      GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE },                  /* worker stacks */
    { GUEST_VA2_BASE,    GUEST_VA2_BASE + GUEST_VA2_SIZE },          /* VirtualAlloc arena 2 */
    { GUEST_VA3_BASE,    GUEST_VA3_BASE + GUEST_VA3_SIZE },          /* VirtualAlloc arena 3 */
    { GUEST_VA4_BASE,    GUEST_VA4_BASE + GUEST_VA4_SIZE },          /* VirtualAlloc arena 4 */
    { GUEST_VA5_BASE,    GUEST_VA5_BASE + GUEST_VA5_SIZE },          /* VirtualAlloc arena 5 */
    { GUEST_VA6_BASE,    GUEST_VA6_BASE + GUEST_VA6_SIZE },          /* VirtualAlloc arena 6 */
    { GUEST_VA7_BASE,    GUEST_VA7_BASE + GUEST_VA7_SIZE },          /* VirtualAlloc arena 7 */
    { GUEST_IMAGE_IJL,   GUEST_IMAGE_IJL + 0x00100000u },            /* ijl15.dll */
    { GUEST_IMAGE_GAME,  GUEST_IMAGE_GAME + 0x01000000u },           /* game.dll */
    { GUEST_TEB_BASE,    GUEST_TEB_BASE + 0x00010000u },             /* TEB page */
    { GUEST_HLE_BASE,    GUEST_HLE_BASE + 0x00100000u },             /* HLE thunks */
};

/* True when [base, base+size) overlaps any part of the static guest layout.
 * The allocator uses this before it asks the window registry for a mapping:
 * a static arena may not be mapped yet, so the registry alone cannot answer
 * the question.  Guard pages and worker TEBs are part of the layout even
 * though they are not in g_arenas (the validator intentionally treats only
 * the TEB data as guest-visible). */
int hle_android_static_guest_range(uint32_t base, uint32_t size)
{
    uint64_t lo = base, hi = (uint64_t)base + size;
    if (!size || hi > 0x100000000ull) return 1;
    for (unsigned i = 0; i < sizeof g_arenas / sizeof g_arenas[0]; i++) {
        if (lo < g_arenas[i].hi && g_arenas[i].lo < hi) return 1;
    }
    static const struct { uint32_t lo, hi; } extra[] = {
        { GUEST_THREAD_TEB_BASE,
          GUEST_THREAD_TEB_BASE + GUEST_THREAD_MAX * 0x00001000u },
        { GUEST_THREAD_STACK_BASE +
              GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE,
          GUEST_THREAD_STACK_BASE +
              GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE + 0x00001000u },
    };
    for (unsigned i = 0; i < sizeof extra / sizeof extra[0]; i++) {
        if (lo < extra[i].hi && extra[i].lo < hi) return 1;
    }
    return 0;
}

static int guest_ok(uint32_t addr, uint32_t size)
{
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    if (hi > 0x100000000ull) return 0;
    /* The layout table is seeded into guest_range_* at start, so the page
     * index answers the common case without walking all arenas. */
    if (guest_range_ok(addr, size)) return 1;
    /* Keep the exact layout check as the fallback if a partial page was not
     * marked by the index, or if seeding ever failed. */
    for (unsigned i = 0; i < sizeof g_arenas / sizeof g_arenas[0]; i++)
        if (lo >= g_arenas[i].lo && hi <= g_arenas[i].hi) return 1;
    return 0;
}

/* The thin D3D9 COM bridge (runtime/hle/d3d9/d3d9_thin.cpp)
 * hands guest pointers straight to native DXVK COM methods.  It must reject
 * an unmapped pointer instead of letting the host fault, and it needs the
 * same validator the CRT imports use - including the fallback for ranges
 * committed after startup (the staging arena).  Export it read-only. */
int hle_android_guest_ok(uint32_t addr, uint32_t size)
{
    return guest_ok(addr, size);
}

/* Clamp `n` so that [a, a+n) stays inside one mapped arena.  guest_ok() is
 * all-or-nothing, and a caller that passes a 64 KB capacity for a 16-byte
 * buffer would otherwise be refused outright - which reads as "the write
 * happened nowhere", not as "the capacity was wrong". */
uint32_t guest_clamp(uint32_t a, uint32_t n)
{
    for (unsigned i = 0; i < sizeof g_arenas / sizeof g_arenas[0]; i++) {
        if (a < g_arenas[i].lo || a >= g_arenas[i].hi) continue;
        uint32_t avail = g_arenas[i].hi - a;
        return n < avail ? n : avail;
    }
    if (guest_range_ok(a, 1)) return guest_range_clamp(a, n);
    return 0;
}

/* Guest memory accessors.
 *
 * Not static: the D3D9 COM layer (runtime/host/hle_d3d9.cpp, C++) is linked
 * into this image and decodes guest arguments with the same helpers, so these
 * four plus arg32 are the ABI between the two translation units.  They stay
 * `static inline`-sized wrappers over a volatile load on purpose - a fault
 * here has to be attributable to the caller's address, not to a library. */
uint32_t rd32g(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)guest_host_ptr(a); }
void wr32g(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)guest_host_ptr(a) = v; }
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

static void copy_guest_text(uint32_t a, char *out, size_t capacity)
{
    size_t i = 0;

    if (!out || !capacity)
        return;
    out[0] = '\0';
    if (!a || !guest_ok(a, 1))
        return;
    while (i + 1u < capacity) {
        if (a > UINT32_MAX - (uint32_t)i)
            break;
        if (!guest_ok(a + (uint32_t)i, 1))
            break;
        out[i] = (char)rd8g(a + (uint32_t)i);
        if (!out[i++])
            return;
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

/* Returns 0 when the table is full.  The caller must then give the block back:
 * a mapped but untracked range breaks the reservation model in exactly the
 * same way a lost entry does. */
static int va_live_add(uint32_t addr, uint32_t size)
{
    for (unsigned i = 0; i < g_va_live_n; i++)
        if (!g_va_live[i].addr) {
            g_va_live[i].addr = addr;
            g_va_live[i].size = size;
            return 1;
        }
    if (g_va_live_n < VA_LIVE_MAX) {
        g_va_live[g_va_live_n].addr = addr;
        g_va_live[g_va_live_n].size = size;
        g_va_live_n++;
        return 1;
    }
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    {
        static unsigned drops;
        if ((drops++ & 63u) == 0)
            fprintf(stderr, "[va] live table full (%u slots), dropped %08X+%X\n",
                    (unsigned)VA_LIVE_MAX, addr, size);
    }
#endif
    return 0;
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
    if (!size) return 0;
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    for (unsigned i = 0; i < g_va_live_n; i++) {
        if (!g_va_live[i].addr || !g_va_live[i].size) continue;
        uint64_t elo = g_va_live[i].addr;
        uint64_t ehi = elo + g_va_live[i].size;
        if (lo < ehi && elo < hi)
            return 1;
    }
    return 0;
}

/* Is the whole range inside one live VirtualAlloc block?  A MEM_COMMIT is
 * only legal on pages that were reserved first, so this is the question
 * h_virtual_alloc has to ask instead of returning success unconditionally. */
static int va_live_covers(uint32_t addr, uint32_t size)
{
    uint64_t lo = addr, hi = (uint64_t)addr + size;
    if (!size || hi > 0x100000000ull) return 0;
    for (unsigned i = 0; i < g_va_live_n; i++) {
        if (!g_va_live[i].addr || !g_va_live[i].size) continue;
        uint64_t elo = g_va_live[i].addr;
        uint64_t ehi = elo + g_va_live[i].size;
        if (lo >= elo && hi <= ehi) return 1;
    }
    return 0;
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
    for (unsigned i = 0; i < g_va_live_n; i++) {
        if (g_va_live[i].addr != addr) continue;
        uint32_t s = g_va_live[i].size;
        g_va_live[i].addr = 0;
        return s;
    }
    return 0;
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

static int ver_res_data(const uint8_t *d, size_t n, const VerPe *pe,
                        uint32_t rel, uint32_t *out_off, uint32_t *out_size)
{
    if (rel & 0x80000000u || rel + 16u > pe->res_size) return -1;
    uint64_t base = (uint64_t)pe->res_off + rel;
    if (base + 16u > (uint64_t)n) return -1;
    const uint8_t *p = d + base;
    uint32_t rva  = ver32(p);
    uint32_t size = ver32(p + 4);
    if (!size || ver_rva_to_off(pe, n, rva, size, out_off) != 0) return -1;
    *out_size = size;
    return 0;
}

static int ver_load_resource(const char *guest_path, uint8_t **out_file,
                             uint32_t *out_off, uint32_t *out_size)
{
    char host[512], real[520];
    win_path(guest_path, host, sizeof host);
    if (ci_resolve(host, real, sizeof real) != 0)
        snprintf(real, sizeof real, "%s", host);

    FILE *f = fopen(real, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long len = ftell(f);
    if (len <= 0) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    uint8_t *d = malloc((size_t)len);
    if (!d) { fclose(f); return -1; }
    if (fread(d, 1, (size_t)len, f) != (size_t)len) {
        free(d); fclose(f); return -1;
    }
    fclose(f);

    VerPe pe;
    if (ver_parse_pe(d, (size_t)len, &pe) != 0) { free(d); return -1; }
    uint32_t type_rel, name_rel, lang_rel;
    /* type -> name -> language; the language entry is already the
     * IMAGE_RESOURCE_DATA_ENTRY, not another directory.  Parsing it as a
     * directory reads OffsetToData as NamedEntries and always fails, which
     * made GetFileVersionInfoSizeA return 0 for every real executable. */
    if (ver_res_find(d, &pe, 0, 16, 0, &type_rel) != 0 ||
        ver_res_find(d, &pe, type_rel, 1, 0, &name_rel) != 0 ||
        ver_res_find(d, &pe, name_rel, 0, 1, &lang_rel) != 0 ||
        ver_res_data(d, (size_t)len, &pe, lang_rel, out_off, out_size) != 0) {
        free(d);
        return -1;
    }
    *out_file = d;
    return 0;
}

static int ver_guest_key(const uint8_t *p, uint32_t avail, const char *ascii)
{
    for (; *ascii; ascii++, p += 2) {
        if (avail < 2 || ver16(p) != (uint16_t)(unsigned char)*ascii) return 0;
        avail -= 2;
    }
    return avail >= 2 && ver16(p) == 0;
}

/* Locate the value of a VS_VERSIONINFO or StringFileInfo child.  `base' and
 * `len' describe the parent block, `key_off' is the offset of szKey. */
static int ver_find_child(const uint8_t *base, uint32_t len, uint32_t child_off,
                          const char *key, uint32_t *value_off, uint32_t *value_len,
                          uint32_t *block_len)
{
    uint32_t off = child_off;
    while (off + 6u <= len) {
        uint32_t wlen = ver16(base + off);
        uint32_t vlen = ver16(base + off + 2);
        if (wlen < 6u || off + wlen > len) return -1;
        uint32_t koff = off + 6u;
        if (ver_guest_key(base + koff, wlen - 6u, key)) {
            uint32_t n = 0;
            while (n + 2u <= wlen - 6u && ver16(base + koff + n) != 0) n += 2u;
            n += 2u;
            uint32_t voff = off + ver_align4(koff + n - off);
            if (voff > off + wlen || voff + vlen > off + wlen) return -1;
            *value_off = voff;
            *value_len = vlen;
            if (block_len) *block_len = wlen;
            return 0;
        }
        off += ver_align4(wlen);
    }
    return -1;
}

static void h_get_file_version_info_size_a(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t handle = arg32(c, 1);
    uint8_t *d = NULL;
    uint32_t off = 0, size = 0;
    uint32_t rc = 0;
    if (ver_load_resource(name, &d, &off, &size) == 0) {
        rc = size;
        free(d);
    }
    if (handle && guest_ok(handle, 4)) wr32g(handle, 0);
    c->hle_last_error = rc ? 0 : 1813; /* ERROR_RESOURCE_TYPE_NOT_FOUND */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] GetFileVersionInfoSizeA \"%s\" -> %u err=%u\n",
            name ? name : "(null)", (unsigned)rc, (unsigned)c->hle_last_error);
#endif
    c->eax = rc;
}

static void h_get_file_version_info_a(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t handle = arg32(c, 1), len = arg32(c, 2), buf = arg32(c, 3);
    (void)handle;
    uint8_t *d = NULL;
    uint32_t off = 0, size = 0;
    int ok = 0;
    if (ver_load_resource(name, &d, &off, &size) == 0 && buf && len >= size &&
        guest_ok(buf, len)) {
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), d + off, size);
        ok = 1;
    }
    free(d);
    c->hle_last_error = ok ? 0 : 1812; /* ERROR_RESOURCE_DATA_NOT_FOUND */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] GetFileVersionInfoA \"%s\" len=%u buf=%08X -> %d err=%u\n",
            name ? name : "(null)", (unsigned)len, (unsigned)buf, ok,
            (unsigned)c->hle_last_error);
#endif
    c->eax = (uint32_t)ok;
}

static void h_ver_query_value_a(CPU *c)
{
    uint32_t block = arg32(c, 0), subp = arg32(c, 1);
    uint32_t outp = arg32(c, 2), lenp = arg32(c, 3);
    const char *sub = gstr(subp);
    uint32_t value = 0, vlen = 0, rc = 0;

    if (block && guest_ok(block, 6)) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)guest_host_ptr(block);
        uint32_t wlen = ver16(b);
        uint32_t vlen_root = ver16(b + 2);
        if (wlen >= 6 && wlen <= 0x100000u && guest_ok(block, wlen) &&
            ver_guest_key(b + 6, wlen - 6, "VS_VERSION_INFO")) {
            uint32_t root_val = ver_align4(6u + 32u); /* 16 UTF-16 chars */
            if (root_val + vlen_root <= wlen) {
                if (!strcmp(sub, "\\")) {
                    value = block + root_val;
                    vlen = vlen_root;
                    rc = 1;
                } else if (!strncmp(sub, "\\VarFileInfo\\", 13)) {
                    uint32_t vo, vl, bl;
                    if (ver_find_child(b, wlen, ver_align4(root_val + vlen_root),
                                       "VarFileInfo", &vo, &vl, &bl) == 0 &&
                        vo + vl <= wlen) {
                        const char *key = sub + 13;
                        if (!strcmp(key, "Translation") &&
                            ver_find_child(b, wlen, vo, "Translation", &vo, &vl, NULL) == 0 &&
                            vo + vl <= wlen) {
                            value = block + vo;
                            vlen = vl;
                            rc = 1;
                        }
                    }
                    (void)bl;
                }
            }
        }
    }
    if (outp && guest_ok(outp, 4)) wr32g(outp, rc ? value : 0);
    if (lenp && guest_ok(lenp, 4)) wr32g(lenp, rc ? vlen : 0);
    c->eax = rc;
}

/* Save files live under .../Save or carry the .w3z/.w3v suffix.  They are
 * always logged: the normal open/read trace has a fixed budget that is long
 * exhausted by the time a player saves, which is exactly the interval this
 * probe has to cover. */
static int save_path(const char *p)
{
    if (!p) return 0;
    if (strstr(p, "/Save/") || strstr(p, "\\Save\\")) return 1;
    size_t n = strlen(p);
    if (n >= 4 && (strcasecmp(p + n - 4, ".w3z") == 0 ||
                   strcasecmp(p + n - 4, ".w3v") == 0))
        return 1;
    return 0;
}

static void h_create_file(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t access = arg32(c, 1), disp = arg32(c, 4), flags = arg32(c, 5);
    char host[512], real[512];
    win_path(name, host, sizeof host);
    ci_resolve(host, real, sizeof real);
    int is_save = save_path(real);
    int oflags = 0;
    int rd = (access & 0x80000000u) != 0, wr = (access & 0x40000000u) != 0;
    switch (disp) {
    case 1: oflags = O_CREAT | O_EXCL | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 2: oflags = O_CREAT | O_TRUNC | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 3: oflags = (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 4: oflags = O_CREAT | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 5: oflags = O_TRUNC | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    default: oflags = O_RDONLY; break;
    }
    int fd = open(real, oflags, 0666);
    if (fd < 0) {
        c->hle_last_error = (errno == ENOENT) ? 2u : (errno == EACCES ? 5u : 3u);
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (is_save)
            fprintf(stderr, "[save] create failed \"%s\" access=%08X disp=%u "
                            "flags=%08X errno=%d\n",
                    real, access, disp, flags, errno);
#endif
#if WC3_DEBUG
        if (g_trace) fprintf(stderr, "[file] open failed %s (%s) errno=%d\n", name, real, errno);
#endif
        c->eax = GH_INVALID;
        return;
    }
    uint32_t h = gh_new(1);
    GHandle *g = gh_get(h);
    if (!g) { close(fd); c->eax = GH_INVALID; return; }
    g->fd = fd;
    g->save_trace = is_save;
    g->overlapped = (flags & 0x40000000u) != 0;   /* FILE_FLAG_OVERLAPPED */
    c->hle_last_error = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (is_save)
        fprintf(stderr, "[save] create \"%s\" access=%08X disp=%u flags=%08X "
                        "-> h=%08X fd=%d\n", real, access, disp, flags, h, fd);
#endif
    /* The archive open path is the one place where "found" and "opened" differ,
     * so name the handle as well as the file.  Every other open is logged too
     * (bounded), because "was the file ever opened at all" is the question a
     * failing GetFileAttributesA-then-open sequence turns on. */
#if WC3_DEBUG
    {
        static unsigned opens;
        if (strstr(name, ".mpq") || strstr(name, ".MPQ") || opens < 120) {
            if (opens < 120) opens++;
            fprintf(stderr, "[file] open \"%s\" -> handle=%08X fd=%d ra=%08X\n",
                    real, h, fd, rd32g(c->esp));
        }
    }
#endif
    c->eax = h;
}

static int ev_close(uint32_t h);    /* defined with the sync objects below */
static int ev_close_if_used(uint32_t h);
static int mutex_close(uint32_t h);
static int iocp_close(uint32_t h);  /* defined with the completion ports below */
static void file_view_release(GHandle *m);

static void h_close_handle(CPU *c)
{
    uint32_t h = arg32(c, 0);
    if (mutex_close(h)) { c->eax = 1; return; }
    if (ev_close_if_used(h)) { c->eax = 1; return; }
    /* Completion ports are handed out from the stateless range too, but they
     * own a queue and blocked waiters; close has to wake those waiters before
     * the generic "nothing to free" branch below swallows the handle. */
    if (iocp_close(h)) { c->eax = 1; return; }
    /* Semaphore and thread handles share the stateless range and have no
     * state to free here. */
    if (h >= SYNC_BASE && h < SYNC_MID && ((h - SYNC_BASE) % 4u) == 0) {
        c->eax = 1;
        return;
    }
    GHandle *g = gh_get(h);
    if (!g) { c->eax = 0; return; }
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] close h=%08X fd=%d\n", h, g->fd);
#endif
    if (g->fd >= 0) close(g->fd);
    if (g->dir) closedir(g->dir);
    if (g->kind == 4) file_view_release(g);
    /* Clear the payload first, then publish the slot as free: a concurrent
     * gh_new() claims it with a CAS and must not see stale fields. */
    memset((char *)g + offsetof(GHandle, kind), 0,
           sizeof *g - offsetof(GHandle, kind));
    __atomic_store_n(&g->used, 0, __ATOMIC_RELEASE);
    c->eax = 1;
}

/* Defined with the completion-port block further down; ReadFile/WriteFile post
 * their completions through it so an overlapped caller is woken the same way a
 * real port would wake it. */
static void iocp_complete_file(uint32_t file, uint32_t bytes, uint32_t ov);

/* The guest opens save files with FILE_FLAG_OVERLAPPED and carries the file
 * position in OVERLAPPED.Offset/OffsetHigh, not in the host file pointer.
 * Honor it with pread/pwrite: the save writer lays out header at 0 and body at
 * 0x44, and a plain sequential write appends the header after the body. */
static int h_ov_offset(uint32_t ov, off_t *off)
{
    if (!ov || !guest_ok(ov, 0x14)) return 0;
    uint32_t lo = rd32g(ov + 8), hi = rd32g(ov + 0xc);
    if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) return 0;  /* current position */
    *off = (off_t)(((uint64_t)hi << 32) | (uint64_t)lo);
    return 1;
}

static void h_read_file(CPU *c)
{
    uint32_t h = arg32(c, 0), buf = arg32(c, 1), n = arg32(c, 2), got = arg32(c, 3);
    uint32_t ov = arg32(c, 4);
    GHandle *g = gh_get(h);
    if (got && guest_ok(got, 4)) wr32g(got, 0);
    if (!g || g->fd < 0 || !guest_ok(buf, n)) { c->hle_last_error = 6; c->eax = 0; return; }
    off_t off = -1;
    ssize_t r;
    if (g->overlapped && h_ov_offset(ov, &off))
        r = pread(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n, off);
    else
        r = read(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned save_reads;
    if (g->save_trace && save_reads++ < 400)
        fprintf(stderr, "[save] read h=%08X n=%u off=%lld -> %d errno=%d\n",
                h, n, (long long)off, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->hle_last_error = 3; c->eax = 0; return; }
    if (got && guest_ok(got, 4)) wr32g(got, (uint32_t)r);
#if WC3_DEBUG
    if (g_io_trace < 400) { g_io_trace++; fprintf(stderr, "[file] read h=%08X n=%u -> %d\n", h, n, (int)r); }
#endif
    /* Win32 queues a completion packet only for an overlapped request.  A
     * synchronous ReadFile on a port-associated handle completes in place and
     * must not put an unexpected key into the worker's queue. */
    if (ov) iocp_complete_file(h, (uint32_t)r, ov);
    c->eax = 1;
}

static void h_write_file(CPU *c)
{
    uint32_t h = arg32(c, 0), buf = arg32(c, 1), n = arg32(c, 2), put = arg32(c, 3);
    uint32_t ov = arg32(c, 4);
    GHandle *g = gh_get(h);
    if (put && guest_ok(put, 4)) wr32g(put, 0);
    if (!g || g->fd < 0 || !guest_ok(buf, n)) { c->eax = 0; return; }
    off_t off = -1;
    ssize_t r;
    if (g->overlapped && h_ov_offset(ov, &off))
        r = pwrite(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n, off);
    else
        r = write(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned save_writes;
    if (g->save_trace && save_writes++ < 400)
        fprintf(stderr, "[save] write h=%08X n=%u off=%lld -> %d errno=%d\n",
                h, n, (long long)off, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->eax = 0; return; }
    if (put && guest_ok(put, 4)) wr32g(put, (uint32_t)r);
    if (ov) iocp_complete_file(h, (uint32_t)r, ov);
    c->eax = 1;
}

static void h_flush_file_buffers(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    int rc = 0;
    if (g && g->fd >= 0) rc = fsync(g->fd);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g && g->save_trace)
        fprintf(stderr, "[save] flush h=%08X fd=%d -> %d errno=%d\n",
                arg32(c, 0), g->fd, rc, rc < 0 ? errno : 0);
#endif
    c->eax = 1;
}

static void h_set_file_pointer(CPU *c)
{
    uint32_t h = arg32(c, 0), lo = arg32(c, 1), hi = arg32(c, 2), method = arg32(c, 3);
    GHandle *g = gh_get(h);
    if (!g || g->fd < 0) { c->eax = GH_INVALID; return; }
    int whence = method == 0 ? SEEK_SET : (method == 1 ? SEEK_CUR : SEEK_END);
    uint32_t hin = (hi && guest_ok(hi, 4)) ? rd32g(hi) : 0;
    off_t off = (off_t)(int32_t)lo;
    off_t r = lseek(g->fd, off, whence);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] seek h=%08X lo=%d hi=%08X method=%u -> %d errno=%d\n",
                h, (int)(int32_t)lo, hin, method, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->eax = GH_INVALID; return; }
    if (hi && guest_ok(hi, 4)) wr32g(hi, (uint32_t)((uint64_t)r >> 32));
#if WC3_DEBUG
    if (g_io_trace < 400) { g_io_trace++; fprintf(stderr, "[file] seek h=%08X lo=%d hi=%08X method=%u -> %d\n",
                                                  h, (int)(int32_t)lo, hin, method, (int)r); }
#endif
    c->eax = (uint32_t)r;
}

static void h_get_file_size(CPU *c)
{
    uint32_t h = arg32(c, 0), hi = arg32(c, 1);
    GHandle *g = gh_get(h);
    if (!g || g->fd < 0) { c->eax = GH_INVALID; return; }
    struct stat st;
    if (fstat(g->fd, &st) != 0) { c->eax = GH_INVALID; return; }
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] size h=%08X -> %lld\n", h, (long long)st.st_size);
#endif
    if (hi && guest_ok(hi, 4)) wr32g(hi, (uint32_t)((uint64_t)st.st_size >> 32));
    c->eax = (uint32_t)st.st_size;
}

static void h_get_file_time(CPU *c)
{
    uint32_t h = arg32(c, 0);
    GHandle *g = gh_get(h);
    struct stat st;
    if (!g || g->fd < 0 || fstat(g->fd, &st) != 0) { c->eax = 0; return; }
    uint64_t ft = filetime_from_time_t(st.st_mtime);
    uint32_t cr = arg32(c, 1), ac = arg32(c, 2), wr = arg32(c, 3);
    if (cr && guest_ok(cr, 8)) wr_filetime(cr, ft);
    if (ac && guest_ok(ac, 8)) wr_filetime(ac, ft);
    if (wr && guest_ok(wr, 8)) wr_filetime(wr, ft);
    c->eax = 1;
}

static void h_set_file_time(CPU *c) { (void)c; c->eax = 1; }

static void h_set_end_of_file(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    if (!g || g->fd < 0) { c->eax = 0; return; }
    off_t cur = lseek(g->fd, 0, SEEK_CUR);
    int rc = ftruncate(g->fd, cur);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] truncate h=%08X at=%lld -> %d errno=%d\n",
                arg32(c, 0), (long long)cur, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_get_file_attributes(CPU *c)
{
    char host[512], real[512];
    struct stat st;
    const char *guest = gstr(arg32(c, 0));
    win_path(guest, host, sizeof host);
    ci_resolve(host, real, sizeof real);
    if (stat(real, &st) != 0) {
        /* The cwd is part of the answer: the guest resolves relative names
         * against its *current* directory, and game.dll calls
         * SetCurrentDirectoryA to its install path, so "the file is there but
         * not found" almost always means "it is there, in another directory". */
#if WC3_DEBUG
        char cwd[256];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        fprintf(stderr, "[file] attributes \"%s\" -> \"%s\": not found ra=%08X cwd=%s\n",
                guest, real, rd32g(c->esp), cwd);
#endif
        c->hle_last_error = 2;
        c->eax = GH_INVALID;
        return;
    }
    /* The guest return address is what identifies the caller: the archive
     * check in game.dll and Storm's own SFileOpenArchive both ask, and only
     * the address tells them apart. */
#if WC3_DEBUG
    fprintf(stderr, "[file] attributes \"%s\" -> \"%s\": found attr=%08X ra=%08X\n",
            guest, real, st_attrs(&st), rd32g(c->esp));
#endif
    c->eax = st_attrs(&st);
}

static void h_set_file_attributes(CPU *c) { (void)c; c->eax = 1; }

static void h_delete_file(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    int rc = unlink(host);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (save_path(host))
        fprintf(stderr, "[save] delete \"%s\" -> %d errno=%d\n",
                host, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_move_file(CPU *c)
{
    char a[512], b[512];
    win_path(gstr(arg32(c, 0)), a, sizeof a);
    win_path(gstr(arg32(c, 1)), b, sizeof b);
    int rc = rename(a, b);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (save_path(a) || save_path(b))
        fprintf(stderr, "[save] move \"%s\" -> \"%s\" = %d errno=%d\n",
                a, b, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_copy_file(CPU *c)
{
    char a[512], b[512];
    win_path(gstr(arg32(c, 0)), a, sizeof a);
    win_path(gstr(arg32(c, 1)), b, sizeof b);
    int in = open(a, O_RDONLY);
    if (in < 0) { c->eax = 0; return; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); c->eax = 0; return; }
    char buf[65536];
    ssize_t n;
    int ok = 1;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) { ok = 0; break; }
    close(in); close(out);
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[file] copy \"%s\" -> \"%s\" = %d\n", a, b, ok);
#endif
    c->eax = ok ? 1u : 0u;
}

static void h_create_directory(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    c->eax = mkdir(host, 0777) == 0 ? 1u : 0u;
}

static void h_remove_directory(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    c->eax = rmdir(host) == 0 ? 1u : 0u;
}

static void h_find_first_file(CPU *c)
{
    const char *pat = gstr(arg32(c, 0));
    uint32_t dst = arg32(c, 1);
    char host[512], dirpath[512];
    win_path(pat, host, sizeof host);
    char *slash = strrchr(host, '/');
    const char *mask;
    if (slash) {
        size_t n = (size_t)(slash - host);
        if (n >= sizeof dirpath) n = sizeof dirpath - 1;
        memcpy(dirpath, host, n);
        dirpath[n] = 0;
        if (!n) snprintf(dirpath, sizeof dirpath, "/");
        mask = slash + 1;
    } else {
        snprintf(dirpath, sizeof dirpath, ".");
        mask = host;
    }
    if (!*mask) mask = "*";
#if WC3_DEBUG
    fprintf(stderr, "[find] first \"%s\" -> dir=\"%s\" mask=\"%s\"\n",
            pat, dirpath, mask);
#endif
    DIR *d = opendir(dirpath);
    if (!d) {
        fprintf(stderr, "[find]   opendir failed: %s\n", strerror(errno));
        c->hle_last_error = 2;
        c->eax = GH_INVALID;
        return;
    }
    uint32_t h = gh_new(2);
    GHandle *g = gh_get(h);
    if (!g) { closedir(d); c->eax = GH_INVALID; return; }
    g->dir = d;
    snprintf(g->pattern, sizeof g->pattern, "%s", mask);
    snprintf(g->dirpath, sizeof g->dirpath, "%s", dirpath);
    /* first entry */
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (fnmatch(g->pattern, de->d_name, 0) != 0) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", dirpath, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (dst && guest_ok(dst, 318)) {
            fill_find_data(dst, de->d_name, &st);
            pin_war3_exe_time(dst, de->d_name);
        }
#if WC3_DEBUG
        fprintf(stderr, "[find]   match \"%s\"\n", de->d_name);
#endif
        c->eax = h;
        return;
    }
    closedir(d);
    memset(g, 0, sizeof *g);
#if WC3_DEBUG
    fprintf(stderr, "[find]   no match\n");
#endif
    c->hle_last_error = 2;
    c->eax = GH_INVALID;
}

static void h_find_next_file(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    uint32_t dst = arg32(c, 1);
    if (!g || !g->dir) { c->eax = 0; return; }
    struct dirent *de;
    while ((de = readdir(g->dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (fnmatch(g->pattern, de->d_name, 0) != 0) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s",
                 g->dirpath[0] ? g->dirpath : ".", de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) {
#if WC3_DEBUG
            fprintf(stderr, "[find] next pattern=\"%s\" skip \"%s\" "
                            "(stat failed)\n", g->pattern, de->d_name);
#endif
            continue;
        }
#if WC3_DEBUG
        fprintf(stderr, "[find] next pattern=\"%s\" match \"%s\"\n",
                g->pattern, de->d_name);
#endif
        if (dst && guest_ok(dst, 318)) {
            fill_find_data(dst, de->d_name, &st);
            pin_war3_exe_time(dst, de->d_name);
        }
        c->eax = 1;
        return;
    }
#if WC3_DEBUG
    fprintf(stderr, "[find] next pattern=\"%s\" done\n", g->pattern);
#endif
    c->eax = 0;
}

static void h_find_close(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    if (g && g->dir) { closedir(g->dir); memset(g, 0, sizeof *g); }
    c->eax = 1;
}

static void h_get_disk_free_space(CPU *c)
{
    uint32_t a = arg32(c, 1), b = arg32(c, 2), cc = arg32(c, 3), d = arg32(c, 4);
    if (a && guest_ok(a, 4)) wr32g(a, 512);
    if (b && guest_ok(b, 4)) wr32g(b, 0x00010000);
    if (cc && guest_ok(cc, 4)) wr32g(cc, 0x00040000);
    if (d && guest_ok(d, 4)) wr32g(d, 0x00100000);
    c->eax = 1;
}

/* 64-bit variant.  The profile-creation path asks this before it creates the
 * new profile directory; a failure here sends it down an error path that
 * formats an object it has not built yet and crashes.  Report the same volume
 * geometry as GetDiskFreeSpaceA so the two answers agree. */
static void h_get_disk_free_space_ex(CPU *c)
{
    uint32_t avail = arg32(c, 1), total = arg32(c, 2), freeb = arg32(c, 3);
    const uint64_t bytes_per_cluster = 512ull * 0x10000ull;
    const uint64_t free_bytes = bytes_per_cluster * 0x40000ull;
    const uint64_t total_bytes = bytes_per_cluster * 0x100000ull;

    if (avail && guest_ok(avail, 8)) {
        wr32g(avail, (uint32_t)free_bytes);
        wr32g(avail + 4, (uint32_t)(free_bytes >> 32));
    }
    if (total && guest_ok(total, 8)) {
        wr32g(total, (uint32_t)total_bytes);
        wr32g(total + 4, (uint32_t)(total_bytes >> 32));
    }
    if (freeb && guest_ok(freeb, 8)) {
        wr32g(freeb, (uint32_t)free_bytes);
        wr32g(freeb + 4, (uint32_t)(free_bytes >> 32));
    }
    c->eax = 1;
}

static void h_get_logical_drive_strings(CPU *c)
{
    uint32_t n = arg32(c, 0), buf = arg32(c, 1);
    const char *s = "C:\\";
    size_t len = strlen(s) + 2;
    if (buf && n >= len && guest_ok(buf, (uint32_t)len)) {
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, strlen(s) + 1);
        ((char *)(uintptr_t)guest_host_ptr(buf))[strlen(s) + 1] = 0;
    }
    c->eax = (uint32_t)len;
}

static void h_get_drive_type(CPU *c) { (void)c; c->eax = 3; }  /* DRIVE_FIXED */

/* The launcher identifies the install medium by volume label.  Reporting
 * success with the retail label is what a hard-disk install looks like; a
 * failure here makes 1.27 show "please insert the Warcraft III CD". */
static void h_get_volume_information(CPU *c)
{
    uint32_t name_buf = arg32(c, 1), name_len = arg32(c, 2);
    uint32_t serial = arg32(c, 3), maxcomp = arg32(c, 4), flags = arg32(c, 5);
    uint32_t fs_buf = arg32(c, 6), fs_len = arg32(c, 7);

    if (name_buf && name_len > 1 && guest_ok(name_buf, name_len)) {
        const char *label = "WARCRAFT3";
        size_t n = strlen(label) + 1;
        if (n > name_len) n = name_len;
        memcpy((void *)(uintptr_t)guest_host_ptr(name_buf), label, n);
        ((char *)(uintptr_t)guest_host_ptr(name_buf))[n - 1] = 0;
    }
    if (fs_buf && fs_len > 1 && guest_ok(fs_buf, fs_len)) {
        const char *fs = "FAT32";
        size_t n = strlen(fs) + 1;
        if (n > fs_len) n = fs_len;
        memcpy((void *)(uintptr_t)guest_host_ptr(fs_buf), fs, n);
        ((char *)(uintptr_t)guest_host_ptr(fs_buf))[n - 1] = 0;
    }
    if (serial && guest_ok(serial, 4)) wr32g(serial, 0x1A2B3C4Du);
    if (maxcomp && guest_ok(maxcomp, 4)) wr32g(maxcomp, 255);
    if (flags && guest_ok(flags, 4)) wr32g(flags, 0);
    c->eax = 1;
}

/* ---- memory ---- */
static void h_global_alloc(CPU *c)
{
    uint32_t flags = arg32(c, 0), size = arg32(c, 1);
    if (flags & 0x0040u) {                 /* GMEM_ZEROINIT */
        c->eax = hle_alloc0(size ? size : 1);
    } else {
        c->eax = hle_guest_alloc(size ? size : 1);
    }
}
static void h_global_free(CPU *c) { hle_guest_free(arg32(c, 0)); c->eax = 0; }
static void h_global_lock(CPU *c) { c->eax = arg32(c, 0); }
static void h_global_unlock(CPU *c) { (void)c; c->eax = 1; }
static void h_global_size(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (!p) { c->eax = 0; return; }
    uint32_t hdr = p - 8;
    if (!guest_ok(hdr, 8)) { c->eax = 0; return; }
    c->eax = rd32g(hdr);
}

/* A 16 MB-or-larger reserve is rare enough to log without a switch, and the
 * caller is the only way to tell a genuine game buffer from a stale live entry.
 * The guest stack still holds the return addresses of Storm's allocator and of
 * its caller at HLE entry, so print the code-looking words in the first 32
 * slots with a module label. */
#if WC3_DEBUG
static const char *va_module_name(uint32_t v)
{
    if (v >= 0x00400000u && v < 0x01000000u) return "war3";
    if (v >= GUEST_IMAGE_STORM && v < GUEST_IMAGE_MSS) return "storm";
    if (v >= GUEST_IMAGE_MSS && v < GUEST_IMAGE_MSSFAST) return "mss32";
    if (v >= GUEST_IMAGE_MSSFAST && v < GUEST_IMAGE_MSSFAST + 0x00100000u) return "mssfast";
    if (v >= GUEST_IMAGE_MP3DEC && v < GUEST_IMAGE_MP3DEC + 0x00040000u) return "mp3dec";
    if (v >= GUEST_IMAGE_VER && v < GUEST_IMAGE_VER + 0x00010000u) return "ver-IX86-3";
    if (v >= GUEST_IMAGE_GAME && v < GUEST_IMAGE_GAME + 0x01000000u) return "game";
    return NULL;
}

static void va_log_callers(CPU *c)
{
    uint32_t sp = c->esp;
    if (!guest_ok(sp, 32 * 4)) return;
    for (unsigned i = 0; i < 32; i++) {
        uint32_t v = rd32g(sp + i * 4);
        const char *m = va_module_name(v);
        if (m) fprintf(stderr, "[va]   stack[%u] %08X %s\n", i, v, m);
    }

    /* The raw stack scan above only finds return addresses that happened to
     * be spilled.  The EBP chain is the real call stack; the lifted Storm
     * allocator keeps frame pointers, so this names the game function that
     * asked for the huge block instead of stopping inside SMemAlloc. */
    uint32_t ebp = c->ebp;
    for (unsigned frame = 0; ebp && frame < 32 && guest_ok(ebp, 8); frame++) {
        uint32_t next = rd32g(ebp);
        uint32_t ret  = rd32g(ebp + 4);
        const char *m = va_module_name(ret);
        if (m || (ret >= 0x00400000u && ret < 0x10000000u))
            fprintf(stderr, "[va]   frame[%u] %08X %s\n",
                    frame, ret, m ? m : "?");
        if (next <= ebp || (uint64_t)next - ebp > 0x00100000u) break;
        ebp = next;
    }
}
#endif

/* ver-IX86-3 compiles the CheckRevision equation into a guest page and jumps
 * to it.  Only allocations with an execute protection can contain such code;
 * register those with the interpreter so the dispatcher can route them without
 * treating every unknown VA as executable memory. */
static void dyn_register_exec(uint32_t base, uint32_t size, uint32_t prot)
{
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* Log every request that can matter for dynamic code.  A request without
     * an execute bit is still interesting: Warden's loader allocates the
     * module PAGE_READWRITE and only some of its copies are protected later.
     * If a second copy is executed while still RW, this line says so. */
    if (base && size &&
        ((prot & 0x00F0u) ||
         (base >= GUEST_VA2_BASE &&
          (uint64_t)base < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE))) {
        fprintf(stderr, "[dyn] register-request base=%08X size=%08X prot=%08X exec=%d\n",
                base, size, prot, (prot & 0x00F0u) != 0);
    }
#endif
    if (base && size && (prot & 0x00F0u))
        wc3_dyn_x86_register(base, size);
}

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* guest_ok() also accepts the reserved-but-not-committed part of a VA arena,
 * because the host window maps the whole 32-bit range.  Reading such a page
 * faults inside the trace and hides the crash it was meant to explain.  Only
 * read pages that a VirtualAlloc block actually covers. */
static int va_trace_readable(uint32_t addr, unsigned n)
{
    return va_live_covers(addr, n) || va_fixed_mapped(addr, n);
}

static void va_trace_bytes(const char *tag, uint32_t addr, unsigned n)
{
    if (!va_trace_readable(addr, n)) {
        fprintf(stderr, "[va-trace] %s %08X not committed\n", tag, addr);
        return;
    }
    fprintf(stderr, "[va-trace] %s %08X:", tag, addr);
    for (unsigned i = 0; i < n; i++)
        fprintf(stderr, " %02X", rd8g(addr + i));
    fputc('\n', stderr);
}

/* The packed module is the only artifact that explains an unpacked export
 * entry pointing outside the image.  Keep one copy next to the private log so
 * it can be unpacked and inspected without another live session. */
static void warden_dump_source(uint32_t src, uint32_t size)
{
    if (!src || !size || !va_trace_readable(src, 1)) return;
    uint32_t avail = 0;
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint32_t a = g_va_live[i].addr, s = g_va_live[i].size;
        if (!a || !s || src < a || (uint64_t)src >= (uint64_t)a + s) continue;
        avail = (uint32_t)((uint64_t)a + s - src);
        break;
    }
    if (!avail) avail = size;
    if (size > avail) size = avail;
    FILE *f = fopen("/data/user/0/wc3.recomp.debug/files/warden_src.bin", "wb");
    if (!f) f = fopen("/storage/emulated/0/Download/wc3_warden_src.bin", "wb");
    if (!f) {
        fprintf(stderr, "[va-trace] warden source dump: open failed\n");
        return;
    }
    uint8_t buf[0x1000];
    uint32_t written = 0;
    while (written < size) {
        uint32_t n = size - written;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (!va_trace_readable(src + written, n)) break;
        for (uint32_t i = 0; i < n; i++) buf[i] = rd8g(src + written + i);
        if (fwrite(buf, 1, n, f) != n) break;
        written += n;
    }
    fclose(f);
    fprintf(stderr, "[va-trace] warden source dump %u bytes\n", written);
}

static void va_trace_slot(uint32_t obj, uint32_t off, const char *name)
{
    if (!va_trace_readable(obj + off, 4))
        return;
    uint32_t p = rd32g(obj + off);
    fprintf(stderr,
            "[va-trace] obj+%02X %-8s = %08X mapped=%d live=%d dyn=%d\n",
            off, name, p, p ? guest_ok(p, 1) : 0,
            p ? va_live_covers(p, 1) : 0,
            p ? wc3_dyn_x86_contains(p) : 0);
    if (!p || !va_trace_readable(p, 0x20)) return;
    /* The Warden slot object is a small base/count/value table.  Printing its
     * header separates a real map from a pointer that landed in code. */
    fprintf(stderr,
            "[va-trace]   hdr arr=%08X cnt=%08X first=%08X p+0x1C=%08X\n",
            rd32g(p + 0x10), rd32g(p + 0x14), rd32g(p + 0x18),
            rd32g(p + 0x1C));
    va_trace_bytes("slot", p, 0x20);
}

void wc3_va_trace_target(uint32_t target, uint32_t obj)
{
    int mapped = target ? guest_ok(target, 1) : 0;
    int in_va2 = target >= GUEST_VA2_BASE &&
                 (uint64_t)target < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE;
    fprintf(stderr,
            "[va-trace] target=%08X mapped=%d va2=%d dyn=%d live=%d arena=%d\n",
            target, mapped, in_va2,
            target ? wc3_dyn_x86_contains(target) : 0,
            target ? va_live_covers(target, 1) : 0,
            target ? va_arena_range(target, 1) : 0);

    int inside = 0;
    fprintf(stderr, "[va-trace] live=%u next2=%08X\n", g_va_live_n, g_va2_next);
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint32_t a = g_va_live[i].addr, s = g_va_live[i].size;
        if (!a || !s) continue;
        uint64_t e = (uint64_t)a + s;
        int hit = target >= a && (uint64_t)target < e;
        /* Near is one 1 MB step on either side; enough to show the allocation
         * that owns the page before/after the bogus target. */
        int near = !hit &&
                   a <= (uint64_t)target + 0x00100000u &&
                   e + 0x00100000u >= target;
        if (hit || near) {
            fprintf(stderr, "[va-trace]   live[%u] %08X+%X%s\n",
                    i, a, s, hit ? " <== TARGET" : "");
            if (hit) inside = 1;
        }
    }
    if (!inside)
        fprintf(stderr, "[va-trace]   no live block covers target\n");

    if (mapped) {
        uint32_t page = target & ~0x00000FFFu;
        va_trace_bytes("target-page", page, 0x40);
        va_trace_bytes("target", target, 0x20);
        if (target >= 0x10)
            va_trace_bytes("target-16", target - 0x10, 0x30);
    }

    if (obj && va_trace_readable(obj, 0x80)) {
        fprintf(stderr, "[va-trace] ecx obj %08X:\n", obj);
        for (unsigned i = 0; i < 0x20; i += 8) {
            fprintf(stderr, "[va-trace]  +%02X:", i * 4);
            for (unsigned j = 0; j < 8; j++)
                fprintf(stderr, " %08X", rd32g(obj + (i + j) * 4));
            fputc('\n', stderr);
        }
        /* L_6F9AE990 selects one of two inline slots with [obj+0x20], then
         * L_6F9AEFD0 reads the pointer stored in that slot.  Dump both slots
         * and the selected pointer.  This is the exact value that became the
         * unknown call target. */
        uint32_t sel = va_trace_readable(obj + 0x20, 4) ? rd32g(obj + 0x20) : 0;
        uint32_t slot = obj + (sel * 3u + 2u) * 4u;
        uint32_t selp = va_trace_readable(slot, 4) ? rd32g(slot) : 0;
        fprintf(stderr,
                "[va-trace] selector=%08X slot=%08X ptr=%08X mapped=%d "
                "live=%d dyn=%d\n",
                sel, slot, selp, selp ? guest_ok(selp, 1) : 0,
                selp ? va_live_covers(selp, 1) : 0,
                selp ? wc3_dyn_x86_contains(selp) : 0);
        va_trace_slot(obj, 0x08, "slot0");
        va_trace_slot(obj, 0x14, "slot1");
    }
    fflush(stderr);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* The Warden loader copies a PE image into a PAGE_READWRITE VirtualAlloc and
 * then calls VirtualProtect on each section.  The entry point is only known
 * after that copy, so this is the first point where the module can be dumped
 * for offline disassembly.  One dump per process; the image is small. */
static uint32_t g_warden_base, g_warden_size;
static int g_warden_dumped;

static void warden_dump_exec(uint32_t base, uint32_t size)
{
    if (g_warden_dumped || !g_warden_base || !g_warden_size) return;
    if (base < g_warden_base ||
        (uint64_t)base >= (uint64_t)g_warden_base + g_warden_size)
        return;
    g_warden_dumped = 1;
    fprintf(stderr, "[warden] image base=%08X size=%08X text=%08X+%08X\n",
            g_warden_base, g_warden_size, base, size);
    for (uint32_t off = 0; off < g_warden_size; off += 16) {
        fprintf(stderr, "[warden] %08X:", g_warden_base + off);
        for (unsigned i = 0; i < 16 && off + i < g_warden_size; i++)
            fprintf(stderr, " %02X", rd8(g_warden_base + off + i));
        fputc('\n', stderr);
    }
    fflush(stderr);
}
#endif

static void h_virtual_alloc_impl(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1), type = arg32(c, 2), prot = arg32(c, 3);
#if WC3_DEBUG
    if (size >= 0x01000000u) {
        fprintf(stderr, "[va] BIG alloc ra=%08X addr=%08X size=%u type=%08X\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, type);
        va_log_callers(c);
    }
#endif
    /* Win32 rejects a request whose range wraps, and a commit without a
     * reservation.  Returning an address for either is how run 12 walked off
     * the top of the address space: Storm committed 32 MB at 0xFFAD7000 inside
     * a 256 MB reserve that itself ended at 0x10BAD7000, and the heap's bump
     * pointer then wrapped to 0xFFFFFF80. */
    if (!size || (uint64_t)addr + size > 0x100000000ull) {
        fprintf(stderr, "[va] VirtualAlloc bad range addr=%08X size=%u type=%08X ra=%08X\n",
                addr, size, type, guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
        c->hle_last_error = 87;                 /* ERROR_INVALID_PARAMETER */
        c->eax = 0;
        return;
    }
    int want_reserve = (type & 0x2000u) != 0;  /* MEM_RESERVE */
    int want_commit  = (type & 0x1000u) != 0;  /* MEM_COMMIT */

    if (addr) {
        if (want_commit && !want_reserve) {
            /* Commit-only: the pages must already be reserved. */
            if (va_live_covers(addr, size) || va_fixed_mapped(addr, size)) {
                c->eax = addr;
                dyn_register_exec(addr, size, prot);
            } else {
#if WC3_DEBUG
                static int rejected;
                if (rejected++ < 32)
                    fprintf(stderr, "[va] commit reject %08X+%X type=%08X ra=%08X\n",
                            addr, size, type,
                            guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#endif
                c->hle_last_error = 487;        /* ERROR_INVALID_ADDRESS */
                c->eax = 0;
            }
            return;
        }
        /* A specific-address reserve: the range is already inside one of the
         * arenas, so hand it back mapped and remember the size - Win32 will
         * release it with dwSize 0.
         *
         * A failed map is normally EEXIST, i.e. the range is already mapped.
         * If it is also already *ours*, adding a second live entry is the bug
         * described at va_live_overlaps(): one release then unmaps a range
         * that another entry still owns.  Keep the existing entry instead. */
        if (guest_ok(addr, size)) {
            uint32_t rounded = va_round(size);
            if (va_live_overlaps(addr, rounded)) {
#if WC3_DEBUG
                if (g_va_trace)
                    fprintf(stderr, "[va] reserve %08X+%X already live, keeping it\n",
                            addr, rounded);
#endif
                c->eax = addr;
                if (want_commit) dyn_register_exec(addr, rounded, prot);
                return;
            }
            if (!guest_map(addr, rounded)) {
                /* The range belongs to someone else (the D3D9 bridge owns its
                 * staging arena).  Win32 reports failure and the guest is
                 * expected to retry elsewhere; recording it as live would hide
                 * the range from every later allocation. */
                fprintf(stderr, "[va] reserve %08X+%X FAILED\n", addr, rounded);
                c->eax = 0;
                return;
            }
            if (!va_live_add(addr, rounded)) {
                /* Same rule as the bump and free-list paths: a mapping the
                 * table cannot track must not reach the guest, because the
                 * next MEM_COMMIT in it would be rejected.  Give it back and
                 * report the allocation failure at the call that caused it. */
                guest_unmap(addr, rounded);
                c->eax = 0;
                return;
            }
#if WC3_DEBUG
            if (g_va_trace)
                fprintf(stderr, "[va] reserve %08X+%X\n", addr, rounded);
#endif
            c->eax = addr;
            if (want_commit) dyn_register_exec(addr, rounded, prot);
            return;
        }
    } else if (want_commit && !want_reserve) {
        /* Windows accepts VirtualAlloc(NULL, n, MEM_COMMIT, ...) and treats it
         * as a fresh reservation (measured on the Windows host: it returns a
         * usable address).  Storm's war3.mpq buffer allocator uses exactly
         * this form, so falling through to va_alloc is the faithful path. */
#if WC3_DEBUG
        if (g_va_trace)
            fprintf(stderr, "[va] commit %u without an address, reserving\n", size);
#endif
    }
    c->eax = va_alloc(size);
    if (c->eax && (want_commit || !want_reserve))
        dyn_register_exec(c->eax, size, prot);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* L_6F9AF000 allocates the Warden module image and stores the result in
     * the connection slot.  This is the exact allocation behind the login
     * crash: log the caller, the size and the returned base. */
    if (guest_ok(c->esp, 4) && rd32g(c->esp) == 0x6F9AF05Eu) {
        fprintf(stderr, "[warden] VirtualAlloc size=%08X type=%08X -> %08X\n",
                size, type, c->eax);
        if (c->eax) {
            g_warden_base = c->eax;
            g_warden_size = size;
        }
    }
#endif
    /* Storm's SMemAlloc turns a NULL here into SErrSetLastError(8), so every
     * failure has to be visible: the guest just returns 0 from the open. */
    if (!c->eax) {
        fprintf(stderr, "[va] VirtualAlloc(%08X, %u, %08X) FAILED "
                        "(arena1 %08X/%08X, arena2 %08X, arena3 %08X, "
                        "arena4 %08X, arena5 %08X, arena6 %08X, "
                        "arena7 %08X, live %u, free %u)\n",
                addr, size, type, g_va_next, GUEST_VA_BASE + GUEST_VA_SIZE,
                g_va2_next, g_va3_next, g_va4_next, g_va5_next,
                g_va6_next, g_va7_next, g_va_live_n, g_va_free_n);
        /* The sizes that matter are the few large blocks: a 480 MB live
         * reservation explains a failed 256 MB reserve much better than the
         * number of 64 KB Storm slots does. */
        for (unsigned i = 0; i < g_va_live_n; i++)
            if (g_va_live[i].addr && g_va_live[i].size >= 0x00100000u)
                fprintf(stderr, "[va]   live %08X+%X\n",
                        g_va_live[i].addr, g_va_live[i].size);
        for (unsigned i = 0; i < g_va_free_n; i++)
            if (g_va_free[i].size >= 0x00100000u)
                fprintf(stderr, "[va]   free %08X+%X\n",
                        g_va_free[i].addr, g_va_free[i].size);
    }
}

static void h_virtual_alloc(CPU *c)
{
    pthread_mutex_lock(&g_va_lock);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
    uint32_t req_addr = arg32(c, 0), req_size = arg32(c, 1);
    uint32_t req_type = arg32(c, 2), req_prot = arg32(c, 3);
#endif
    h_virtual_alloc_impl(c);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    uint32_t got = c->eax;
    int in_va2 = got >= GUEST_VA2_BASE &&
                 (uint64_t)got < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE;
    if (req_addr || (req_prot & 0x00F0u) || in_va2 || ra == 0x6F9AF05Eu) {
        fprintf(stderr,
                "[va-trace] VirtualAlloc ra=%08X addr=%08X size=%08X "
                "type=%08X prot=%08X -> %08X mapped=%d live=%d arena=%d dyn=%d\n",
                ra, req_addr, req_size, req_type, req_prot, got,
                got ? guest_ok(got, 1) : 0,
                got ? va_live_covers(got, 1) : 0,
                got ? va_arena_range(got, 1) : 0,
                got ? wc3_dyn_x86_contains(got) : 0);
    }
    if (ra == 0x6F9AF05Eu) {
        /* L_6F9AF000's destination is the inline slot at EDX/EDI; the source
         * module blob is still in ESI.  Print both: the export map inside the
         * copy is what produced the unknown target, so the raw source header
         * and the export entry have to be compared with it. */
        uint32_t src = c->esi, dst = c->edi;
        fprintf(stderr,
                "[va-trace] warden src=%08X slot=%08X src[0]=%08X "
                "slot_base=%08X slot_size=%08X\n",
                src, dst,
                src && va_trace_readable(src, 4) ? rd32g(src) : 0,
                dst && va_trace_readable(dst, 4) ? rd32g(dst) : 0,
                dst && va_trace_readable(dst + 4, 4) ? rd32g(dst + 4) : 0);
        if (src) warden_dump_source(src, 0x20000);
        if (src && va_trace_readable(src, 0x50)) {
            va_trace_bytes("warden-src", src, 0x50);
            uint32_t sections = rd32g(src + 0x24);
            if (sections > 8) sections = 8;
            for (uint32_t i = 0; i < sections; i++) {
                uint32_t e = src + 0x28 + i * 12;
                if (!va_trace_readable(e, 12)) break;
                fprintf(stderr,
                        "[va-trace] warden section[%u] %08X %08X %08X\n",
                        i, rd32g(e), rd32g(e + 4), rd32g(e + 8));
            }
            va_trace_bytes("warden-stream", src + 0x4C, 0x20);
        }
        if (got && va_trace_readable(got, 0x28))
            va_trace_bytes("warden-dst", got, 0x28);
        if (got && va_trace_readable(got + 0x3078, 0x10))
            va_trace_bytes("warden-dst+3078", got + 0x3078, 0x10);
    }
#endif
    pthread_mutex_unlock(&g_va_lock);
}

static void h_virtual_free(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1), type = arg32(c, 2);
    pthread_mutex_lock(&g_va_lock);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if (addr >= GUEST_VA2_BASE &&
        (uint64_t)addr < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE)
        fprintf(stderr,
                "[va-trace] VirtualFree ra=%08X addr=%08X size=%08X type=%08X\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, type);
#endif
    /* A released/decommitted range must stop being a dispatch fallback even if
     * the guest later reuses the same base for ordinary data. */
    wc3_dyn_x86_unregister(addr);
#if WC3_DEBUG
    if (g_va_trace || size >= 0x01000000u)
        fprintf(stderr, "[va] release req %08X+%X type=%08X ra=%08X\n",
                addr, size, type, guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#endif
    if (type & 0x8000u) {                  /* MEM_RELEASE */
        uint32_t n = va_live_take(addr);
        if (!n) n = va_round(size);
        if (n && (uint64_t)addr + n > 0x100000000ull) n = 0;
        if (addr && n) {
            guest_unmap(addr, n);
            va_release(addr, n);
        }
    }
    c->eax = 1;
    pthread_mutex_unlock(&g_va_lock);
}

/* The HLE keeps every guest page mapped for the life of the allocation; a
 * protection change never changes host permissions.  The one guest-visible
 * effect that matters for execution is the transition of a live dynamic
 * allocation to an executable protection.  Warden's loader allocates the
 * module PAGE_READWRITE, copies the image, then calls VirtualProtect per
 * section.  Without registering .text here the dispatcher has neither a
 * lifted body nor a dynamic range for the module entry, and the first call
 * into Warden is a fatal unknown target (the SIGABRT observed at
 * L_6F9AE990's `call eax` with eax=40042532). */
static void h_virtual_protect(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1);
    uint32_t prot = arg32(c, 2), oldp = arg32(c, 3);
    pthread_mutex_lock(&g_va_lock);

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if ((addr >= GUEST_VA2_BASE &&
         (uint64_t)addr < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE) ||
        (prot & 0x00F0u)) {
        fprintf(stderr,
                "[va-trace] VirtualProtect ra=%08X addr=%08X size=%08X "
                "prot=%08X oldp=%08X live=%d arena=%d mapped=%d\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, prot,
                oldp,
                addr ? va_live_covers(addr, size) : 0,
                addr ? va_arena_range(addr, size) : 0,
                addr ? guest_ok(addr, size) : 0);
    }
#endif

    if (addr && size && (prot & 0x00F0u) && va_live_covers(addr, size)) {
        wc3_dyn_x86_register(addr, size);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        fprintf(stderr, "[warden] VirtualProtect %08X+%08X prot=%08X\n",
                addr, size, prot);
        warden_dump_exec(addr, size);
#endif
    }

    /* Protection is not tracked per page: VirtualQuery already reports
     * PAGE_READWRITE for every live guest page.  Return that same value as the
     * previous protection, so a caller that restores it observes the model it
     * already got from VirtualQuery. */
    if (oldp && guest_ok(oldp, 4))
        wr32g(oldp, 0x04u);
    c->eax = 1;
    pthread_mutex_unlock(&g_va_lock);
}

/* MEMORY_BASIC_INFORMATION (32-bit) is 28 bytes: BaseAddress, AllocationBase,
 * AllocationProtect, RegionSize, State, Protect, Type.  The crash reporter and
 * the CRT use this to decide whether an address is readable; returning 0 made
 * them treat live guest memory as unmapped and then walk a bogus frame. */
static void h_virtual_query(CPU *c)
{
    uint32_t addr = arg32(c, 0), out = arg32(c, 1), len = arg32(c, 2);
    if (!addr || !out || len < 28 || !guest_ok(out, 28)) { c->eax = 0; return; }

    uint32_t base = addr & ~(VA_PAGE - 1u);
    uint32_t region = VA_PAGE;
    pthread_mutex_lock(&g_va_lock);
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint64_t lo = g_va_live[i].addr;
        uint64_t hi = lo + g_va_live[i].size;
        if (!lo || !g_va_live[i].size || addr < lo || addr >= hi) continue;
        base = g_va_live[i].addr;
        region = g_va_live[i].size;
        break;
    }
    pthread_mutex_unlock(&g_va_lock);
    if (!guest_ok(addr, 1) && region == VA_PAGE) { c->eax = 0; return; }

    memset((void *)(uintptr_t)guest_host_ptr(out), 0, 28);
    wr32g(out + 0, base);              /* BaseAddress */
    wr32g(out + 4, base);              /* AllocationBase */
    wr32g(out + 8, 0x04);              /* PAGE_READWRITE */
    wr32g(out + 12, region);           /* RegionSize */
    wr32g(out + 16, 0x1000);           /* MEM_COMMIT */
    wr32g(out + 20, 0x04);             /* PAGE_READWRITE */
    wr32g(out + 24, 0x20000);          /* MEM_PRIVATE */
    c->eax = 28;
}

/* IsBadReadPtr / IsBadWritePtr.  Deprecated on Windows and every real caller
 * uses SEH instead, but Storm's crash reporter still probes the stack with
 * them before it dumps it.  Returning 0 ("readable") made it walk a bogus
 * frame and then *call through a stack address*, which is the SIGABRT that
 * hid the real error report.  The question they actually ask is "is this
 * inside the guest's mapped space", and the arena table answers that. */
static void h_is_bad_ptr(CPU *c)
{
    uint32_t p = arg32(c, 0), n = arg32(c, 1);
    if (!p) { c->eax = 1; return; }
    if (!n) { c->eax = 0; return; }
    c->eax = guest_clamp(p, n) == n ? 0u : 1u;
}

/* OutputDebugStringA: the guest's only unfiltered channel for "what I think
 * went wrong".  Bounded, because a debug build in a loop can emit thousands. */
static void h_output_debug_string(CPU *c)
{
#if WC3_DEBUG
    static unsigned n;
    if (n++ < 40) fprintf(stderr, "[dbg] %s\n", gstr(arg32(c, 0)));
#endif
    c->eax = 0;
}

static void h_heap_create(CPU *c) { (void)c; c->eax = 0x00090000u + (g_fake_next += 4); }
static void h_heap_destroy(CPU *c) { (void)c; c->eax = 1; }
static void h_heap_alloc(CPU *c)
{
    uint32_t flags = arg32(c, 1), size = arg32(c, 2);
    c->eax = (flags & 8u) ? hle_alloc0(size ? size : 1)
                          : hle_guest_alloc(size ? size : 1);
}
static void h_heap_free(CPU *c) { hle_guest_free(arg32(c, 2)); c->eax = 1; }
static void h_heap_realloc(CPU *c)
{
    uint32_t p = arg32(c, 2), size = arg32(c, 3);
    if (!p) { c->eax = hle_guest_alloc(size ? size : 1); return; }
    uint32_t old = rd32g(p - 8);
    uint32_t q = hle_guest_alloc(size ? size : 1);
    if (!q) { c->eax = 0; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(q), (void *)(uintptr_t)guest_host_ptr(p), old < size ? old : size);
    hle_guest_free(p);
    c->eax = q;
}
static void h_heap_size(CPU *c)
{
    uint32_t p = arg32(c, 2);
    c->eax = p ? rd32g(p - 8) : 0;
}
static void h_get_process_heap(CPU *c) { c->eax = 0x00090000u; }
static void h_get_process_heaps(CPU *c)
{
    uint32_t n = arg32(c, 0), arr = arg32(c, 1);
    if (arr && n >= 4 && guest_ok(arr, 4)) wr32g(arr, 0x00090000u);
    c->eax = 1;
}

/* ---- wait clocks ---------------------------------------------------- */
/*
 * Every HLE wait object used to be created with the default condvar clock,
 * CLOCK_REALTIME.  Android steps the wall clock on its own (network time), and
 * a step makes a bounded wait end early or run past its deadline; Win32 waits
 * are relative timers, so the guest can observe either.  Create the condvars
 * on CLOCK_MONOTONIC where the C library supports it, remember which clock
 * each object got, and build every deadline from that same clock.  The flag
 * keeps a host without pthread_condattr_setclock() on the old path instead of
 * arming a deadline in the wrong clock.
 *
 * This also retires the 10 ms re-arm in the event wait.  Those slices existed
 * only to bound the damage of a wall-clock step; with a monotonic deadline the
 * wait is armed once and woken by the broadcast that SetEvent already does.
 */
static int hle_wait_cond_init(pthread_cond_t *cv)
{
    pthread_condattr_t attr;
    int mono = 0;

    if (pthread_condattr_init(&attr) != 0) {
        if (pthread_cond_init(cv, NULL) != 0) return -1;
        return 0;
    }
#if defined(__ANDROID__) || defined(__linux__)
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) mono = 1;
#endif
    if (pthread_cond_init(cv, &attr) != 0) {
        pthread_condattr_destroy(&attr);
        if (pthread_cond_init(cv, NULL) != 0) return -1;
        return 0;
    }
    pthread_condattr_destroy(&attr);
    return mono;
}

/* Absolute deadline for a relative millisecond timeout, in the clock the
 * condvar was created with. */
static void hle_wait_deadline(int mono, uint32_t ms, struct timespec *ts)
{
    clock_gettime(mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
    ts->tv_sec  += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/* ---- sync ----------------------------------------------------------- */
/*
 * The guest really runs worker threads (CreateThread -> pthread_create), so
 * events must carry state.  They used to be stateless dummies and
 * WaitForSingleObject returned WAIT_OBJECT_0 at once.  That broke every MPQ
 * file read in the guest:
 *
 *   SFileReadFile (0x150230E0)
 *     -> 0x1501F200   CreateEventA(NULL, TRUE, FALSE)   completion event
 *                     SetEvent(0x84054)                 wake the read-ahead thread
 *                     WaitForSingleObject(done, INFINITE)   <-- returned instantly
 *     -> 0x1503F040   memcpy(buf, sector, 0)            nothing had been read
 *     -> SErrSetLastError(38 = ERROR_HANDLE_EOF)        so the read "hit EOF"
 *     -> LoadFile returns 0
 *
 * With no bytes read, font\font.gid came back empty, L_6F330AB0 produced a
 * zero-entry font list, L_6F046CF0's loop found count == 0, and
 * L_6F046800 showed "Warcraft III was unable to initialize." - and
 * ui\startupstrings.txt failed the same way, which is why the dialog text was
 * empty too.  One stub, two symptoms.
 */
#define EV_MAX 8192
typedef struct {
    int used;
    int manual;
    int signalled;
    int closing;    /* CloseHandle seen: wake every waiter, never reuse early */
    int refs;       /* live HLE accesses; destroy only when closing && refs == 0 */
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t  cv;
} GEvent;

static GEvent g_events[EV_MAX];

/* One lock per object slot, hashed into SYNC_SHARDS buckets.  A single global
 * lock serialises every event and mutex HLE access in the process, and the
 * guest runs up to GUEST_THREAD_MAX threads that touch disjoint objects.  The
 * lifetime protocol is unchanged -- create, ref, unref and destroy all run
 * under the bucket lock that owns the slot -- so a slot can never be
 * reinitialised while another thread holds a reference.  That is also why the
 * refcount stays plain: a lock-free take can read used==1, lose the CPU, and
 * then increment a slot ev_new has already reused (ABA), so removing the lock
 * would have to tag handles with a generation, not just use atomics. */
#define SYNC_SHARDS 16u
_Static_assert((SYNC_SHARDS & (SYNC_SHARDS - 1u)) == 0u,
               "shard index masks with SYNC_SHARDS - 1");
static pthread_mutex_t g_ev_locks[SYNC_SHARDS];
static pthread_mutex_t g_mutex_locks[SYNC_SHARDS];
static pthread_once_t g_sync_shards_once = PTHREAD_ONCE_INIT;

static void sync_shards_init(void)
{
    for (uint32_t i = 0; i < SYNC_SHARDS; i++) {
        pthread_mutex_init(&g_ev_locks[i], NULL);
        pthread_mutex_init(&g_mutex_locks[i], NULL);
    }
}

static pthread_mutex_t *sync_shard(pthread_mutex_t *locks, uint32_t i)
{
    return &locks[i & (SYNC_SHARDS - 1u)];
}

/* Only the create paths need this.  Every other entry point first observes a
 * published slot (used == 1), and publishing happens after this call, so the
 * bucket lock it is about to take is already initialised. */
static void sync_shards_ready(void)
{
    pthread_once(&g_sync_shards_once, sync_shards_init);
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* M5: contention on the sync-object bucket locks.  P3 replaced the two global
 * locks with 16 buckets per table, so this counter now measures the residual
 * contention and confirms (or refutes) the sharding choice; it no longer gates
 * P3.  The block is absent from release and from the default debug tag set.
 * Build with WC3_DEBUG_TAGS=HLE_SYNC and set WC3_SYNC_M5=1 to print a window
 * every 8192 acquisitions. */
static unsigned long long g_m5_ev_locks;
static unsigned long long g_m5_ev_contended;
static unsigned long long g_m5_mutex_locks;
static unsigned long long g_m5_mutex_contended;
static int g_m5_ready;
static int g_m5_on;

static void m5_state(void)
{
    if (__atomic_load_n(&g_m5_ready, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_m5_on, getenv("WC3_SYNC_M5") != NULL,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_m5_ready, 1, __ATOMIC_RELEASE);
}

static void m5_dump(void)
{
    unsigned long long ev =
        __atomic_load_n(&g_m5_ev_locks, __ATOMIC_RELAXED);
    unsigned long long evc =
        __atomic_load_n(&g_m5_ev_contended, __ATOMIC_RELAXED);
    unsigned long long mx =
        __atomic_load_n(&g_m5_mutex_locks, __ATOMIC_RELAXED);
    unsigned long long mxc =
        __atomic_load_n(&g_m5_mutex_contended, __ATOMIC_RELAXED);
    double ev_pct = ev ? 100.0 * (double)evc / (double)ev : 0.0;
    double mx_pct = mx ? 100.0 * (double)mxc / (double)mx : 0.0;

    fprintf(stderr, "[hle-sync] m5 ev_lock=%llu ev_contended=%llu (%.2f%%) "
                    "mutex_lock=%llu mutex_contended=%llu (%.2f%%)\n",
            ev, evc, ev_pct, mx, mxc, mx_pct);
}

static void m5_lock(pthread_mutex_t *m, unsigned long long *locks,
                    unsigned long long *contended)
{
    int was_contended = 0;

    m5_state();
    if (!__atomic_load_n(&g_m5_on, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(m);
        return;
    }
    if (pthread_mutex_trylock(m) != 0) {
        was_contended = 1;
        pthread_mutex_lock(m);
    }
    if (was_contended) __atomic_fetch_add(contended, 1ull, __ATOMIC_RELAXED);
    unsigned long long n =
        __atomic_add_fetch(locks, 1ull, __ATOMIC_RELAXED);
    if ((n & 8191ull) == 0ull) m5_dump();
}

#define M5_EV_LOCK(lk) \
    m5_lock((lk), &g_m5_ev_locks, &g_m5_ev_contended)
#define M5_MUTEX_LOCK(lk) \
    m5_lock((lk), &g_m5_mutex_locks, &g_m5_mutex_contended)
#else
#define M5_EV_LOCK(lk) pthread_mutex_lock(lk)
#define M5_MUTEX_LOCK(lk) pthread_mutex_lock(lk)
#endif

#if WC3_DEBUG
static int g_wait_no_block;      /* WC3_WAIT_NOBLOCK=1: never block (debug only) */
static unsigned g_wait_many_log;
#endif
static unsigned g_wait_timeouts;
#if WC3_DEBUG
static unsigned g_wait_many_timeouts;
#endif

static uint32_t ev_new(int manual, int initial)
{
    sync_shards_ready();
    for (int i = 0; i < EV_MAX; i++) {
        if (__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE)) continue;
        pthread_mutex_t *lk = sync_shard(g_ev_locks, (uint32_t)i);
        M5_EV_LOCK(lk);
        GEvent *e = &g_events[i];
        if (__atomic_load_n(&e->used, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(lk);
            continue;           /* another creator claimed this slot */
        }
        pthread_mutex_init(&e->m, NULL);
        e->mono = hle_wait_cond_init(&e->cv) > 0;
        e->manual = manual;
        e->signalled = initial ? 1 : 0;
        e->closing = 0;
        e->refs = 0;
        __atomic_store_n(&e->used, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(lk);
        return SYNC_MID + (uint32_t)i * 4u;
    }
    fprintf(stderr, "[hle] event table exhausted (max %d)\n", EV_MAX);
    return gh_new_sync();
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Only the WC3_SYNC_TRACE probe classifies a handle by its object table. */
static GEvent *ev_get(uint32_t h)
{
    if (h < SYNC_MID || h >= SYNC_END) return NULL;
    uint32_t i = (h - SYNC_MID) / 4u;
    if (i >= EV_MAX ||
        !__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE))
        return NULL;
    return &g_events[i];
}
#endif

/*
 * A guest CloseHandle may race with another guest thread blocked in
 * WaitForSingleObject on the same event.  Destroying the pthread condvar under
 * that waiter corrupts the host stack and lets the guest continue into freed
 * game state.  Take a reference for every HLE access; CloseHandle marks the
 * object closing and broadcasts, and only the last reference destroys it.
 */
static GEvent *ev_ref(uint32_t h)
{
    if (h < SYNC_MID || h >= SYNC_END) return NULL;
    uint32_t i = (h - SYNC_MID) / 4u;
    if (i >= EV_MAX) return NULL;
    /* Unlocked publication check: it names a slot whose bucket lock was
     * initialised before ev_new published it, so the lock below is valid even
     * before the first event exists. */
    if (!__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE)) return NULL;
    pthread_mutex_t *lk = sync_shard(g_ev_locks, i);
    M5_EV_LOCK(lk);
    GEvent *e = &g_events[i];
    if (!__atomic_load_n(&e->used, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(lk);
        return NULL;
    }
    e->refs++;
    pthread_mutex_unlock(lk);
    return e;
}

static void ev_unref(GEvent *e)
{
    pthread_mutex_t *lk = sync_shard(g_ev_locks, (uint32_t)(e - g_events));
    M5_EV_LOCK(lk);
    if (--e->refs == 0 && e->closing) {
        pthread_mutex_destroy(&e->m);
        pthread_cond_destroy(&e->cv);
        e->manual = 0;
        e->signalled = 0;
        e->closing = 0;
        e->mono = 0;
        e->refs = 0;
        __atomic_store_n(&e->used, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(lk);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
static unsigned g_sync_close_log;
#endif

static int ev_close(uint32_t h)
{
    GEvent *e = ev_ref(h);
    if (!e) return 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_sync_close_log++ < 64)
        fprintf(stderr, "[hle] CloseHandle event h=%08X refs=%d closing=%d\n",
                h, e->refs, e->closing);
#endif
    pthread_mutex_lock(&e->m);
    e->closing = 1;
    e->signalled = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    ev_unref(e);
    return 1;
}

static int ev_close_if_used(uint32_t h)
{
    return ev_close(h);
}

/* ---- real guest mutexes ------------------------------------------------
 *
 * The guest uses WaitForSingleObject/ReleaseMutex to protect the Miles waveOut
 * buffer queue.  Treating every handle as an always-signalled dummy lets the
 * waveOut callback run concurrently with Miles' audio thread; the queue then
 * develops a cycle and the game's free-list grows without bound.  A Win32
 * mutex is recursive and owned by a thread, so keep exactly that state here.
 */
#define MUTEX_MAX ((MUTEX_END - MUTEX_BASE) / 4u)
typedef struct {
    int used;
    int owner_valid;
    pthread_t owner;
    int count;
    int closing;    /* CloseHandle seen: wake every waiter, never reuse early */
    int refs;       /* live HLE accesses; destroy only when closing && refs == 0 */
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t cv;
} GMutex;

static GMutex g_mutexes[MUTEX_MAX];

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Only the WC3_SYNC_TRACE probe classifies a handle by its object table. */
static GMutex *mutex_get(uint32_t h)
{
    if (h < MUTEX_BASE || h >= MUTEX_END) return NULL;
    uint32_t i = (h - MUTEX_BASE) / 4u;
    if (i >= MUTEX_MAX ||
        !__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE))
        return NULL;
    return &g_mutexes[i];
}
#endif

/* Same lifetime rule as ev_ref: a waiter may still be inside the mutex when
 * CloseHandle arrives, so destroy only after the last reference leaves. */
static GMutex *mutex_ref(uint32_t h)
{
    if (h < MUTEX_BASE || h >= MUTEX_END) return NULL;
    uint32_t i = (h - MUTEX_BASE) / 4u;
    if (i >= MUTEX_MAX) return NULL;
    if (!__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE)) return NULL;
    pthread_mutex_t *lk = sync_shard(g_mutex_locks, i);
    M5_MUTEX_LOCK(lk);
    GMutex *mx = &g_mutexes[i];
    if (!__atomic_load_n(&mx->used, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(lk);
        return NULL;
    }
    mx->refs++;
    pthread_mutex_unlock(lk);
    return mx;
}

static void mutex_unref(GMutex *mx)
{
    pthread_mutex_t *lk =
        sync_shard(g_mutex_locks, (uint32_t)(mx - g_mutexes));
    M5_MUTEX_LOCK(lk);
    if (--mx->refs == 0 && mx->closing) {
        pthread_mutex_destroy(&mx->m);
        pthread_cond_destroy(&mx->cv);
        mx->owner_valid = 0;
        mx->count = 0;
        mx->closing = 0;
        mx->mono = 0;
        mx->refs = 0;
        __atomic_store_n(&mx->used, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(lk);
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Temporary WC3_SYNC_TRACE probe.  Semaphore and thread handles share the
 * stateless range, so remember which allocation produced each handle; a wait
 * on an unknown stateless handle is exactly the defect this probe must expose.
 * This tag exists only for the HLE synchronization case; graphics tracing is
 * compiled under WC3_DEBUG_GRAPHICS and the two must not share a guard. */
#define SYNC_TRACE_SLOTS ((SYNC_MID - SYNC_BASE) / 4u)
#define SYNC_TRACE_LIMIT 4000u
#define SYNC_TID ((unsigned long)pthread_self())
enum {
    SYNC_TRACE_UNKNOWN,
    SYNC_TRACE_SEMAPHORE,
    SYNC_TRACE_THREAD,
    SYNC_TRACE_IOCP
};
static int g_sync_trace;
static unsigned g_sync_trace_log;
static unsigned char g_sync_trace_kind[SYNC_TRACE_SLOTS];
static uint32_t g_sync_trace_gid[SYNC_TRACE_SLOTS];

static void sync_trace_mark(uint32_t h, int kind, uint32_t gid)
{
    if (h < SYNC_BASE || h >= SYNC_MID) return;
    uint32_t i = (h - SYNC_BASE) / 4u;
    if (i < SYNC_TRACE_SLOTS) {
        g_sync_trace_kind[i] = (unsigned char)kind;
        g_sync_trace_gid[i] = gid;
    }
}

static uint32_t sync_trace_gid(uint32_t h)
{
    if (h < SYNC_BASE || h >= SYNC_MID) return 0;
    uint32_t i = (h - SYNC_BASE) / 4u;
    return i < SYNC_TRACE_SLOTS ? g_sync_trace_gid[i] : 0;
}

static const char *sync_trace_kind(uint32_t h)
{
    if (mutex_get(h)) return "mutex";
    if (ev_get(h)) return "event";
    if (h >= SYNC_BASE && h < SYNC_MID) {
        uint32_t i = (h - SYNC_BASE) / 4u;
        if (i < SYNC_TRACE_SLOTS) {
            switch (g_sync_trace_kind[i]) {
            case SYNC_TRACE_SEMAPHORE: return "semaphore";
            case SYNC_TRACE_THREAD:    return "thread";
            case SYNC_TRACE_IOCP:      return "iocp";
            }
        }
        return "stateless";
    }
    return "other";
}

#define SYNC_TRACE(...) do { \
    if (g_sync_trace && g_sync_trace_log < SYNC_TRACE_LIMIT) { \
        g_sync_trace_log++; \
        fprintf(stderr, "[sync] " __VA_ARGS__); \
    } \
} while (0)

static void sync_trace_wait1(uint32_t h, int32_t ms, uint32_t ra, uint32_t result)
{
    const char *kind = sync_trace_kind(h);
    /* Events and mutexes are the normal path and would flood the budget before
     * the credits screen.  Only semaphore/thread/unknown handles are evidence
     * for the case this probe exists to test. */
    if (!strcmp(kind, "event") || !strcmp(kind, "mutex")) return;
    SYNC_TRACE("WaitForSingleObject(h=%08X kind=%s gid=%u ms=%d ra=%08X) "
               "-> %08X tid=%lu\n",
               h, kind, sync_trace_gid(h), (int)ms, ra, result, SYNC_TID);
}
#endif

static uint32_t mutex_new(int initial_owner)
{
    sync_shards_ready();
    for (uint32_t i = 0; i < MUTEX_MAX; i++) {
        if (__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE)) continue;
        pthread_mutex_t *lk = sync_shard(g_mutex_locks, i);
        M5_MUTEX_LOCK(lk);
        GMutex *mx = &g_mutexes[i];
        if (__atomic_load_n(&mx->used, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(lk);
            continue;           /* another creator claimed this slot */
        }
        pthread_mutex_init(&mx->m, NULL);
        mx->mono = hle_wait_cond_init(&mx->cv) > 0;
        mx->closing = 0;
        mx->refs = 0;
        mx->count = 0;
        mx->owner_valid = 0;
        if (initial_owner) {
            mx->owner = pthread_self();
            mx->owner_valid = 1;
            mx->count = 1;
        }
        __atomic_store_n(&mx->used, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(lk);
        return MUTEX_BASE + i * 4u;
    }
    fprintf(stderr, "[hle] mutex table exhausted (max %u)\n", MUTEX_MAX);
    return GH_INVALID;
}

static int mutex_close(uint32_t h)
{
    GMutex *mx = mutex_ref(h);
    if (!mx) return 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_sync_close_log++ < 64)
        fprintf(stderr, "[hle] CloseHandle mutex h=%08X refs=%d owner=%d closing=%d\n",
                h, mx->refs, mx->owner_valid, mx->closing);
#endif
    pthread_mutex_lock(&mx->m);
    mx->closing = 1;
    pthread_cond_broadcast(&mx->cv);
    pthread_mutex_unlock(&mx->m);
    mutex_unref(mx);
    return 1;
}

static void h_create_event(CPU *c)
{
    c->eax = ev_new(arg32(c, 1) != 0, arg32(c, 2) != 0);
}
static void h_set_event(CPU *c)
{
    GEvent *e = ev_ref(arg32(c, 0));
    if (e) {
        pthread_mutex_lock(&e->m);
        e->signalled = 1;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
    }
    c->eax = 1;
}
static void h_reset_event(CPU *c)
{
    GEvent *e = ev_ref(arg32(c, 0));
    if (e) {
        pthread_mutex_lock(&e->m);
        e->signalled = 0;
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
    }
    c->eax = 1;
}
/* WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, WAIT_FAILED = 0xFFFFFFFF.
 *
 * INFINITE is capped: a worker that never signals must not hang the boot, so
 * the wait gives up after WAIT_CAP_MS and the timeout is counted.  After a few
 * of those the cap collapses to zero, which restores the old pass-through
 * behaviour for guests that use events only as decoration. */
#define WAIT_CAP_MS 3000
static uint32_t hle_now_ms(void);

/* Guest thread handles are real joinable host threads.  The object itself is
 * declared with the thread arena below; these forward declarations let the
 * wait paths distinguish a thread handle from an unmodelled handle before the
 * thread implementation is visible. */
struct GThread;
static struct GThread *guest_thread_get(uint32_t h);
static int guest_thread_is_done(struct GThread *t);
static int guest_thread_wait(struct GThread *t, int32_t ms);

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
/* Case-specific probe for Sleep(0), SwitchToThread and the INFINITE wait cap.
 * It is deliberately separate from WC3_DEBUG_HLE_SYNC: the two cases answer
 * different questions and must not share an umbrella tag.  Everything here is
 * absent unless WC3_DEBUG_HLE_SLEEP is defined, and printing is off unless
 * WC3_SLEEP_TRACE is set at runtime. */
#define SLEEP_TID ((unsigned long)pthread_self())
static int g_sleep_trace_ready;
static int g_sleep_trace;
static unsigned g_sleep_log;
static unsigned g_wait_cap_log;
static unsigned g_sleep_summary;
static unsigned long long g_sleep_calls;
static unsigned g_sleep_zero_calls;

static void sleep_trace_state(void)
{
    if (!g_sleep_trace_ready) {
        g_sleep_trace = getenv("WC3_SLEEP_TRACE") != NULL;
        g_sleep_trace_ready = 1;
    }
}

static void sleep_trace_wait_cap(const char *who, uint32_t h, int32_t ms,
                                 uint32_t ra, uint32_t esp)
{
    sleep_trace_state();
    if (!g_sleep_trace) return;
    if (ms < 0 || ms > WAIT_CAP_MS) {
        if (g_wait_cap_log++ < 8)
            fprintf(stderr, "[sleep] cap-call %s h=%08X ms=%d ra=%08X esp=%08X "
                            "tid=%lu\n", who, h, (int)ms, ra, esp, SLEEP_TID);
    }
}

#endif

static void h_wait_mutex(CPU *c, GMutex *mx, int32_t ms, uint32_t ra)
{
    pthread_t self = pthread_self();

#if WC3_DEBUG
    if (ms == 0 || g_wait_no_block) {
#else
    if (ms == 0) {
#endif
        pthread_mutex_lock(&mx->m);
        if (mx->closing) {
            pthread_mutex_unlock(&mx->m);
            c->eax = 0;
            return;
        }
        if (!mx->owner_valid) {
            mx->owner = self;
            mx->owner_valid = 1;
            mx->count = 1;
            c->eax = 0;
        } else if (pthread_equal(mx->owner, self)) {
            mx->count++;
            c->eax = 0;
        } else {
            c->eax = 258;
        }
        pthread_mutex_unlock(&mx->m);
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_wait_cap("mutex",
        MUTEX_BASE + (uint32_t)(mx - g_mutexes) * 4u, ms, ra, c->esp);
#endif
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;

    struct timespec end;
    hle_wait_deadline(mx->mono, (uint32_t)ms, &end);

    pthread_mutex_lock(&mx->m);
    while (mx->owner_valid && !pthread_equal(mx->owner, self)) {
        if (mx->closing) break;
        int rc = pthread_cond_timedwait(&mx->cv, &mx->m, &end);
        if (mx->closing) break;
        if (rc == ETIMEDOUT && mx->owner_valid &&
            !pthread_equal(mx->owner, self)) {
            pthread_mutex_unlock(&mx->m);
            if (g_wait_timeouts++ < 8)
                fprintf(stderr, "[hle] WaitForSingleObject(mutex %08X) timed out "
                                "after %d ms ra=%08X esp=%08X\n",
                        MUTEX_BASE + (uint32_t)(mx - g_mutexes) * 4u,
                        (int)ms, ra, c->esp);
            c->eax = 258;
            return;
        }
    }
    if (mx->closing) {
        pthread_mutex_unlock(&mx->m);
        c->eax = 0;
        return;
    }
    if (!mx->owner_valid) {
        mx->owner = self;
        mx->owner_valid = 1;
        mx->count = 1;
    } else {
        mx->count++;
    }
    pthread_mutex_unlock(&mx->m);
    c->eax = 0;
}

static void h_wait_one(CPU *c)
{
    uint32_t h = arg32(c, 0);
    int32_t  ms = (int32_t)arg32(c, 1);
    uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
    WC3_TRACE_SCOPE("wc3.wait.one");
#if WC3_DEBUG && WC3_DEBUG_HLE
    watch_note_wait(ra, h, 0, 1);
#endif
    GMutex *mx = mutex_ref(h);
    if (mx) {
        h_wait_mutex(c, mx, ms, ra);
        mutex_unref(mx);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    GEvent *e = ev_ref(h);
    if (!e) {
        /* A thread handle becomes signalled when the guest thread returns.
         * Returning WAIT_OBJECT_0 for every unknown handle made the save path
         * believe its worker had finished, so it released a mutex the worker
         * still owned and spun forever (the pause-menu freeze). */
        struct GThread *gt = guest_thread_get(h);
        if (gt) {
            int done = guest_thread_wait(gt, ms);
            c->eax = done ? 0u : 258u;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
            sync_trace_wait1(h, ms, ra, c->eax);
#endif
            return;
        }
        /* Unknown thread/semaphore handle: nothing to wait on. */
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, 0);
#endif
        c->eax = 0;
        return;
    }

#if WC3_DEBUG
    if (ms == 0 || g_wait_no_block) {
#else
    if (ms == 0) {
#endif
        pthread_mutex_lock(&e->m);
        int closed = e->closing;
        int sig = e->signalled;
        if (sig && !e->manual) e->signalled = 0;
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
        c->eax = closed ? 0u : (sig ? 0u : 258u);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_wait_cap("event", h, ms, ra, c->esp);
#endif
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;

    struct timespec deadline;
    hle_wait_deadline(e->mono, (uint32_t)ms, &deadline);
    uint64_t end_ms = (uint64_t)hle_now_ms() + (uint32_t)ms;

    int sig = 0;
    int closed = 0;
    pthread_mutex_lock(&e->m);
    for (;;) {
        if (e->closing) { closed = 1; break; }
        if (e->signalled) break;

        struct timespec slice;
        if (e->mono) {
            slice = deadline;
        } else {
            /* Realtime condvar: re-arm in 10 ms slices so a stepped wall clock
             * cannot stretch the wait.  Platforms with
             * pthread_condattr_setclock() never take this branch. */
            uint64_t now_ms = hle_now_ms();
            if (now_ms >= end_ms) break;
            uint64_t left = end_ms - now_ms;
            if (left > 10u) left = 10u;
            hle_wait_deadline(0, (uint32_t)left, &slice);
        }
        int rc = pthread_cond_timedwait(&e->cv, &e->m, &slice);
        if (rc == ETIMEDOUT && e->mono) break;   /* the absolute deadline */
        if (e->closing) { closed = 1; break; }
        if (e->signalled) break;
    }
    if (!closed) {
        sig = e->signalled;
        if (sig && !e->manual) e->signalled = 0;
    }
    pthread_mutex_unlock(&e->m);
    ev_unref(e);

    if (closed) {
        /* The guest closed the handle while this thread was waiting.  Win32
         * leaves this undefined; returning WAIT_OBJECT_0 lets the audio thread
         * leave the mixer loop instead of touching the destroyed object. */
        c->eax = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    if (!sig) {
        if (g_wait_timeouts++ < 8)
            fprintf(stderr, "[hle] WaitForSingleObject(%08X) timed out after %d ms "
                            "ra=%08X esp=%08X\n",
                    h, (int)ms, ra, c->esp);
        /* A timeout is a *result*, not a failure: the guest is expected to
         * handle it.  This used to flip every later wait to pass-through after
         * the third one, which is what turned Storm's read-ahead thread into a
         * use-after-free - the cache teardown no longer waited for the reader
         * that still owned the block (SIGSEGV at 0x120A0000, "arena ...
         * FREED").  WC3_WAIT_NOBLOCK=1 still forces the old behaviour. */
        c->eax = 258;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    c->eax = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_wait1(h, ms, ra, c->eax);
#endif
}
/* WaitForMultipleObjects: Miles' digital-driver output thread waits on
 * [shutdown/manual-reset event, mixer mutex] with bWaitAll = FALSE.  A stub
 * that returns 0 pretends the event is signalled, which is the thread's exit
 * condition, so the mixer never runs and no PCM is queued.  Track both object
 * kinds for real here.
 *
 * WAIT_OBJECT_0 + index is returned for the first signalled object; a mutex is
 * actually acquired (recursively, like Win32) before it is reported, because
 * the guest releases it after mixing.  Guest thread handles are signalled once
 * the worker has returned; other unsupported handles stay "always signalled",
 * matching h_wait_one's pass-through. */
enum { WK_EVENT, WK_MUTEX, WK_THREAD, WK_OTHER };

typedef struct {
    uint32_t h;
    int kind;
    GEvent *e;
    GMutex *mx;
    struct GThread *t;
} WaitItem;

static int wait_item_acquire(WaitItem *w)
{
    if (w->kind == WK_EVENT) {
        int sig;
        pthread_mutex_lock(&w->e->m);
        if (w->e->closing) {
            pthread_mutex_unlock(&w->e->m);
            return 1;          /* closed handle: report it as signalled */
        }
        sig = w->e->signalled;
        if (sig && !w->e->manual) w->e->signalled = 0;
        pthread_mutex_unlock(&w->e->m);
        return sig;
    }
    if (w->kind == WK_MUTEX) {
        int sig;
        pthread_mutex_lock(&w->mx->m);
        if (w->mx->closing) {
            pthread_mutex_unlock(&w->mx->m);
            return 1;          /* closed handle: let the waiter leave */
        }
        sig = !w->mx->owner_valid ||
              pthread_equal(w->mx->owner, pthread_self());
        if (sig) {
            w->mx->owner = pthread_self();
            w->mx->owner_valid = 1;
            w->mx->count++;
        }
        pthread_mutex_unlock(&w->mx->m);
        return sig;
    }
    if (w->kind == WK_THREAD)
        return guest_thread_is_done(w->t);
    return 1;
}

/* Undo a partial WaitAll acquisition.  Auto-reset events are reposted; mutex
 * recursion is unwound the same way ReleaseMutex does it. */
static void wait_item_release(WaitItem *w)
{
    if (w->kind == WK_EVENT) {
        pthread_mutex_lock(&w->e->m);
        if (!w->e->closing && !w->e->manual) w->e->signalled = 1;
        pthread_mutex_unlock(&w->e->m);
    } else if (w->kind == WK_MUTEX) {
        pthread_mutex_lock(&w->mx->m);
        if (!w->mx->closing && w->mx->owner_valid &&
            pthread_equal(w->mx->owner, pthread_self()) &&
            w->mx->count > 0) {
            if (--w->mx->count == 0) {
                w->mx->owner_valid = 0;
                pthread_cond_broadcast(&w->mx->cv);
            }
        }
        pthread_mutex_unlock(&w->mx->m);
    }
}

static void wait_items_unref(WaitItem *it, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (it[i].e) ev_unref(it[i].e);
        if (it[i].mx) mutex_unref(it[i].mx);
    }
}

static void h_wait_many(CPU *c)
{
    uint32_t n = arg32(c, 0);
    uint32_t hp = arg32(c, 1);
    int wait_all = arg32(c, 2) != 0;
    int32_t ms = (int32_t)arg32(c, 3);
    uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
    WC3_TRACE_SCOPE("wc3.wait.many");

    if (n == 0 || n > 64u || !guest_ok(hp, n * 4u)) {
#if WC3_DEBUG
        if (g_wait_many_log++ < 16)
            fprintf(stderr, "[hle] WaitForMultipleObjects bad args n=%u "
                            "handles=%08X all=%d ra=%08X\n",
                    n, hp, wait_all, ra);
#endif
        c->eax = 0xFFFFFFFFu;      /* WAIT_FAILED */
        return;
    }

    WaitItem it[64];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t h = rd32g(hp + i * 4u);
        it[i].h = h;
        it[i].e = ev_ref(h);
        it[i].mx = it[i].e ? NULL : mutex_ref(h);
        it[i].t = (it[i].e || it[i].mx) ? NULL : guest_thread_get(h);
        it[i].kind = it[i].e ? WK_EVENT :
                     (it[i].mx ? WK_MUTEX :
                      (it[i].t ? WK_THREAD : WK_OTHER));
    }

#if WC3_DEBUG && WC3_DEBUG_HLE
    watch_note_wait(ra, n > 0 ? it[0].h : 0, n > 1 ? it[1].h : 0, 1);
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    if (g_sync_trace && g_sync_trace_log < SYNC_TRACE_LIMIT) {
        int interesting = 0;
        for (uint32_t i = 0; i < n; i++) {
            const char *kind = sync_trace_kind(it[i].h);
            if (strcmp(kind, "event") && strcmp(kind, "mutex")) {
                interesting = 1;
                break;
            }
        }
        if (interesting) {
            g_sync_trace_log++;
            fprintf(stderr, "[sync] WaitForMultipleObjects n=%u all=%d ms=%d "
                            "ra=%08X tid=%lu", n, wait_all, (int)ms, ra, SYNC_TID);
            for (uint32_t i = 0; i < n; i++)
                fprintf(stderr, " h%u=%08X(kind=%s gid=%u)", i, it[i].h,
                        sync_trace_kind(it[i].h), sync_trace_gid(it[i].h));
            fputc('\n', stderr);
        }
    }
#endif

#if WC3_DEBUG
    int no_block = (ms == 0) || g_wait_no_block;
#else
    int no_block = (ms == 0);
#endif
    uint64_t deadline = 0;
    if (!no_block && ms > 0)
        deadline = (uint64_t)hle_now_ms() + (uint32_t)ms;

    /* Completed poll passes; the first few poll at 1 ms, later ones widen to
     * 4 ms (see the sleep at the bottom of the loop). */
    uint32_t passes = 0;

    for (;;) {
        if (!wait_all) {
            for (uint32_t i = 0; i < n; i++) {
                if (wait_item_acquire(&it[i])) {
#if WC3_DEBUG
                    if (g_wait_many_log++ < 16)
                        fprintf(stderr, "[hle] WaitForMultipleObjects n=%u "
                                        "all=0 -> %u h0=%08X h1=%08X ra=%08X\n",
                                n, i, n > 0 ? it[0].h : 0,
                                n > 1 ? it[1].h : 0, ra);
#endif
                    wait_items_unref(it, n);
                    c->eax = i;    /* WAIT_OBJECT_0 + index */
                    return;
                }
            }
        } else {
            uint32_t got = 0;
            while (got < n && wait_item_acquire(&it[got])) got++;
            if (got == n) {
#if WC3_DEBUG
                if (g_wait_many_log++ < 16)
                    fprintf(stderr, "[hle] WaitForMultipleObjects n=%u "
                                    "all=1 -> 0 ra=%08X\n", n, ra);
#endif
                wait_items_unref(it, n);
                c->eax = 0;        /* WAIT_OBJECT_0 */
                return;
            }
            while (got > 0) wait_item_release(&it[--got]);
        }

        if (no_block) {
            wait_items_unref(it, n);
            c->eax = 258;          /* WAIT_TIMEOUT */
            return;
        }

        if (deadline && (uint64_t)hle_now_ms() >= deadline) {
#if WC3_DEBUG
            if (g_wait_many_timeouts++ < 8)
                fprintf(stderr, "[hle] WaitForMultipleObjects n=%u all=%d "
                                "timed out after %d ms ra=%08X esp=%08X\n",
                        n, wait_all, (int)ms, ra, c->esp);
#endif
            wait_items_unref(it, n);
            c->eax = 258;
            return;
        }

        /* The service triple runs at the top of the next iteration, before
         * the wait is rechecked.  Running it here as well is redundant: it
         * adds up to three extra passes per sleep without changing the
         * completion -> timer -> completion order.
         *
         * The first passes stay at 1 ms so a signal that lands with the frame
         * is seen immediately.  A wait with a finite guest timeout then polls
         * at 4 ms: Mss32 asks for 250 ms and the save path for up to ~570 ms,
         * which otherwise costs hundreds of wakeups per call, and 4 ms is
         * still below Win32's own 15.6 ms timer resolution, so the guest
         * cannot observe it any more than it observes 1 ms.  An INFINITE wait
         * keeps 1 ms: there the guest asked for no deadline, and widening
         * would add latency to the signalling edge itself, not just to a
         * timeout the guest already requested.  The loop rechecks every
         * object and the deadline after each sleep, so this changes only the
         * sampling interval, never the result. */
        usleep(passes < 4u || !deadline ? 1000 : 4000);
        passes++;
    }
}
static void h_dup_handle(CPU *c)
{
    uint32_t out = arg32(c, 3);
    if (out && guest_ok(out, 4)) wr32g(out, arg32(c, 1));
    c->eax = 1;
}
static void h_release_sem(CPU *c)
{
    (void)c;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    uint32_t h = arg32(c, 0);
    SYNC_TRACE("ReleaseSemaphore(h=%08X kind=%s count=%u prev=%08X) "
               "-> 1 (stub) tid=%lu\n",
               h, sync_trace_kind(h), arg32(c, 1), arg32(c, 2), SYNC_TID);
#endif
    c->eax = 1;
}
static void h_create_mutex(CPU *c)
{
    c->eax = mutex_new(arg32(c, 1) != 0);
}
static void h_open_mutex(CPU *c)
{
    (void)c;
    c->eax = mutex_new(0);
}
static void h_release_mutex(CPU *c)
{
    GMutex *mx = mutex_ref(arg32(c, 0));
    if (!mx) { c->eax = 0; return; }
    pthread_mutex_lock(&mx->m);
    if (!mx->closing && mx->owner_valid &&
        pthread_equal(mx->owner, pthread_self())) {
        if (--mx->count == 0) {
            mx->owner_valid = 0;
            pthread_cond_broadcast(&mx->cv);
        }
        c->eax = 1;
    } else {
        c->eax = 0;
    }
    pthread_mutex_unlock(&mx->m);
    mutex_unref(mx);
}
static void h_create_semaphore(CPU *c)
{
    uint32_t h = gh_new_sync();
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_mark(h, SYNC_TRACE_SEMAPHORE, 0);
    SYNC_TRACE("CreateSemaphoreA(init=%d max=%d name=%08X) -> h=%08X "
               "tid=%lu\n", (int)arg32(c, 1), (int)arg32(c, 2), arg32(c, 3),
               h, SYNC_TID);
#endif
    c->eax = h;
}
/* Windows Sleep() runs the full interval and is not interrupted by signals.
 * usleep() takes 32 bits of microseconds, so any Sleep above ~71 minutes
 * wrapped and slept an arbitrary shorter interval; sleep from a timespec that
 * cannot wrap instead.  Sleep(0) is a different call: Windows yields the rest
 * of the slice to an equal-priority ready thread, while usleep(0) returns
 * without yielding.  kernel32's SleepEx already yields on zero
 * (win32/kernel32/process/process_hle.c); the two paths answer the same guest
 * behaviour and must agree. */
static void hle_sleep_ms(uint32_t ms)
{
    struct timespec req, rem;
    req.tv_sec  = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0) {
        if (errno != EINTR) return;   /* Sleep has no failure return value */
        req = rem;
    }
}

static void h_sleep(CPU *c)
{
    uint32_t ms = arg32(c, 0);
    WC3_TRACE_SCOPE("wc3.sleep");
#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_state();
    if (g_sleep_trace) {
        uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
        g_sleep_calls++;
        if (ms == 0) {
            g_sleep_zero_calls++;
            if (g_sleep_log++ < 256)
                fprintf(stderr, "[sleep] zero ra=%08X esp=%08X tid=%lu\n",
                        ra, c->esp, SLEEP_TID);
        }
        if ((g_sleep_calls & 4095u) == 0 && g_sleep_summary++ < 16)
            fprintf(stderr, "[sleep] calls=%llu zero=%u tid=%lu\n",
                    g_sleep_calls, g_sleep_zero_calls, SLEEP_TID);
    }
#endif
    if (ms == 0) {
        /* Sleep(0): give the rest of the slice to another ready thread. */
        sched_yield();
        return;
    }
    if (ms == 0xFFFFFFFFu) {
        /* INFINITE: with no APC queue this can only end when the process is
         * torn down.  Chunk it like SleepEx so no single timestep spans
         * centuries. */
        for (;;) hle_sleep_ms(3600u * 1000u);
    }
    hle_sleep_ms(ms);
}

static uint32_t hle_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                      (uint64_t)ts.tv_nsec / 1000000u);
}

/* Win32's InterlockedCompareExchange(dest, exchange, comparand): the second
 * stack argument is the value to store, the third is the value to compare.
 * CDataRecycler's lock-free lists depend on this exact order; swapping the
 * two makes its push a silent no-op and sends Free into an endless growth
 * loop.  Use real atomics because the guest runs more than one thread. */
static void h_interlocked_xchg(CPU *c)
{
    uint32_t p = arg32(c, 0), v = arg32(c, 1);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_exchange_n((uint32_t *)(uintptr_t)guest_host_ptr(p), v, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}
static void h_interlocked_cmp(CPU *c)
{
    uint32_t p = arg32(c, 0), x = arg32(c, 1), cmp = arg32(c, 2);
    if (p && guest_ok(p, 4)) {
        uint32_t old = __atomic_load_n((uint32_t *)(uintptr_t)guest_host_ptr(p), __ATOMIC_SEQ_CST);
        while (old == cmp) {
            if (__atomic_compare_exchange_n((uint32_t *)(uintptr_t)guest_host_ptr(p), &old, x, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                break;
        }
        c->eax = old;
    } else c->eax = 0;
}
static void h_interlocked_inc(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_add_fetch((uint32_t *)(uintptr_t)guest_host_ptr(p), 1, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}
static void h_interlocked_dec(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_sub_fetch((uint32_t *)(uintptr_t)guest_host_ptr(p), 1, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}

/* ---- time ---- */
static void h_get_tick_count(CPU *c)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    c->eax = (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#if WC3_DEBUG
    {
        static int tick_n;
        if (tick_n++ < 24) {
            uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
            fprintf(stderr, "[hle] tick n=%d val=%u ra=%08X\n",
                    tick_n, c->eax, ra);
        }
    }
#endif
}
static void h_time_get_time(CPU *c) { h_get_tick_count(c); }
/* Both QPC entry points take an out pointer.  Returning the value only in
 * edx:eax is not the Win32 contract: Miles stores the frequency with
 * QueryPerformanceFrequency(&g_freq) and then divides by that cell, so leaving
 * it zero makes L_351020D0 compute 0 ms on every call and the timer queue
 * never advances. */
static void h_query_perf_counter(CPU *c)
{
    uint32_t p = arg32(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t v = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)v);
        wr32g(p + 4, (uint32_t)(v >> 32));
    }
    c->eax = 1;
    c->edx = 0;
#if WC3_DEBUG
    {
        static int qpc_n;
        static uint64_t qpc_last;
        if (qpc_n++ < 24) {
            uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
            fprintf(stderr, "[hle] qpc n=%d p=%08X lo=%08X hi=%08X d=%llu ra=%08X\n",
                    qpc_n, p, (uint32_t)v, (uint32_t)(v >> 32),
                    (unsigned long long)(v - qpc_last), ra);
            qpc_last = v;
        }
    }
#endif
}
static void h_query_perf_freq(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 8)) {
        wr32g(p, 1000000000u);
        wr32g(p + 4, 0);
    }
    c->eax = 1;
    c->edx = 0;
}

static void h_get_system_time_as_file_time(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 8)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        wr_filetime(p, ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull +
                       (uint64_t)(ts.tv_nsec / 100));
    }
    c->eax = 0;
}

static void sys_time_from_tm(uint32_t p, const struct tm *tm)
{
    if (!p || !guest_ok(p, 16)) return;
    wr16g(p + 0, (uint16_t)(tm->tm_year + 1900));
    wr16g(p + 2, (uint16_t)(tm->tm_mon + 1));
    wr16g(p + 4, (uint16_t)tm->tm_mday);
    wr16g(p + 6, (uint16_t)tm->tm_hour);
    wr16g(p + 8, (uint16_t)tm->tm_min);
    wr16g(p + 10, (uint16_t)tm->tm_sec);
    wr16g(p + 12, (uint16_t)tm->tm_wday);
    wr16g(p + 14, (uint16_t)tm->tm_yday);
}

static void h_get_system_time(CPU *c)
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    sys_time_from_tm(arg32(c, 0), &tm);
    c->eax = 0;
}
static void h_get_local_time(CPU *c)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    sys_time_from_tm(arg32(c, 0), &tm);
    c->eax = 0;
}
static void h_get_time_zone_information(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 172)) memset((void *)(uintptr_t)guest_host_ptr(p), 0, 172);
    c->eax = 0;
}
static void h_filetime_to_system_time(CPU *c)
{
    uint32_t ft = arg32(c, 0), st = arg32(c, 1);
    if (!ft || !guest_ok(ft, 8)) { c->eax = 0; return; }
    uint64_t v = ((uint64_t)rd32g(ft + 4) << 32) | rd32g(ft);
    time_t t = (time_t)(v / 10000000ull) - 11644473600ll;
    struct tm tm;
    gmtime_r(&t, &tm);
    sys_time_from_tm(st, &tm);
    c->eax = 1;
}
static void h_filetime_to_local(CPU *c)
{
    uint32_t in = arg32(c, 0), out = arg32(c, 1);
    if (in && out && guest_ok(in, 8) && guest_ok(out, 8)) {
        wr32g(out, rd32g(in));
        wr32g(out + 4, rd32g(in + 4));
    }
    c->eax = 1;
}
static void h_systemtime_to_filetime(CPU *c)
{
    uint32_t st = arg32(c, 0), ft = arg32(c, 1);
    if (!st || !ft || !guest_ok(st, 16) || !guest_ok(ft, 8)) { c->eax = 0; return; }
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = rd16g(st + 0) - 1900;
    tm.tm_mon = rd16g(st + 2) - 1;
    tm.tm_mday = rd16g(st + 4);
    tm.tm_hour = rd16g(st + 6);
    tm.tm_min = rd16g(st + 8);
    tm.tm_sec = rd16g(st + 10);
    time_t t = timegm(&tm);
    wr_filetime(ft, filetime_from_time_t(t));
    c->eax = 1;
}
static void h_compare_filetime(CPU *c)
{
    uint32_t a = arg32(c, 0), b = arg32(c, 1);
    uint64_t va = ((uint64_t)rd32g(a + 4) << 32) | rd32g(a);
    uint64_t vb = ((uint64_t)rd32g(b + 4) << 32) | rd32g(b);
    c->eax = va < vb ? (uint32_t)-1 : (va > vb ? 1u : 0u);
}
static void h_get_date_format(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5);
    const char *s = "MM/dd/yyyy";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}
static void h_get_time_format(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5);
    const char *s = "HH:mm:ss";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}

/* ---- process / thread ---- */
static void h_get_current_process(CPU *c) { c->eax = 0xFFFFFFFFu; }
static void h_get_current_thread(CPU *c) { c->eax = 0xFFFFFFFEu; }
static void h_get_current_process_id(CPU *c) { c->eax = 1234; }
static void h_get_current_thread_id(CPU *c) { c->eax = 5678; }
static void h_is_debugger(CPU *c) { c->eax = 0; }

/* RaiseException(code, flags, nargs, args).
 *
 * The only raise on the audio path is the MSVC thread-naming exception
 * 0x406D1388: SetThreadName wraps it in __try/__except, so on a host without
 * a debugger the correct result is "continue after the call".  Returning
 * normally is that continuation, but the import must carry its real arity:
 * with argc=0 the stdcall cleanup popped only the return address, the SEH
 * epilogue then restored ebx/esi/edi from 16 bytes below their saves, and
 * the stream constructor returned 0 instead of its stream object. */
static void h_raise_exception(CPU *c)
{
    uint32_t code = arg32(c, 0);
#if WC3_DEBUG
    fprintf(stderr, "[hle] RaiseException code=%08X flags=%08X nargs=%u -> continue\n",
            code, arg32(c, 1), arg32(c, 2));
#endif
    (void)code;
    c->eax = 0;
}
static void h_unhandled_filter(CPU *c) { c->eax = 1; }
static void h_set_unhandled_filter(CPU *c) { c->eax = 0; }
static void h_terminate_process(CPU *c)
{
    const uint32_t code = arg32(c, 1);

    fprintf(stderr, "[hle] TerminateProcess(code=%u)\n", code);
    fflush(NULL);
    hle_android_report();
    fflush(NULL);
    wc3_crash_emit("TerminateProcess", code, NULL, 0);
    _exit(3);
}
static void h_terminate_thread(CPU *c) { (void)c; c->eax = 1; }
/* A lifted thread cannot be stopped safely at an arbitrary instruction, so
 * SuspendThread is reported as success without stopping it.  The only guest
 * that depends on this is Miles' waveOut completion callback, which uses it to
 * keep its buffer queue stable; the real guest mutex around that queue now
 * provides the actual serialisation.  Returning failure here made the callback
 * skip the queue update entirely, so Miles never got its buffers back. */
static void h_suspend_thread(CPU *c) { (void)c; c->eax = 0; }
static void h_resume_thread(CPU *c) { (void)c; c->eax = 0; }
static void h_set_thread_priority(CPU *c) { (void)c; c->eax = 1; }
static void h_get_thread_priority(CPU *c) { (void)c; c->eax = 0; }
static void h_create_process(CPU *c) { (void)c; c->hle_last_error = 2; c->eax = 0; }

/* The TLS calls carry an error-status contract the game *depends* on.
 * `0x6F096910` is the engine's own TlsGetValue wrapper and it reads:
 *
 *     esi = TlsGetValue(idx);
 *     if (GetLastError()) { report(0x57); return 0; }   // 0x57 = INVALID_PARAMETER
 *     return esi;
 *
 * so a stale non-zero last error left by *any* earlier import makes every TLS
 * lookup return 0.  The game then drops its per-thread array writes on the
 * floor (`0x6F06C1E0` is `blk = tls_get(i); if (blk) blk[i] = v;`) and later
 * dereferences a null slot.  Win32 documents the fix: these functions set
 * ERROR_SUCCESS on success and ERROR_INVALID_PARAMETER on a bad index. */
static void h_tls_alloc(CPU *c)
{
    for (int i = 0; i < 64; i++)
        if (!g_tls[i]) { g_tls[i] = 1; c->eax = (uint32_t)i; return; }
    c->hle_last_error = 259;                 /* ERROR_NO_MORE_ITEMS */
    c->eax = 0xFFFFFFFFu;
}
static void h_tls_free(CPU *c)
{
    uint32_t i = arg32(c, 0);
    if (i < 64 && g_tls[i]) { g_tls[i] = 0; c->hle_last_error = 0; c->eax = 1; return; }
    c->hle_last_error = 87;                  /* ERROR_INVALID_PARAMETER */
    c->eax = 0;
}
static void h_tls_set(CPU *c)
{
    uint32_t idx = arg32(c, 0);
    if (idx < 64 && g_tls[idx]) {
        c->hle_tls[idx] = arg32(c, 1);
        c->hle_last_error = 0;
        c->eax = 1;
        return;
    }
    c->hle_last_error = 87;
    c->eax = 0;
}
static void h_tls_get(CPU *c)
{
    uint32_t idx = arg32(c, 0);
    if (idx < 64 && g_tls[idx]) {
        c->eax = c->hle_tls[idx];
        c->hle_last_error = 0;
        return;
    }
    c->hle_last_error = 87;
    c->eax = 0;
}

/* ---- module ---- */

/* System modules the launcher resolves by name.  A pseudo-HMODULE is enough:
 * GetProcAddress turns the pair back into an HLE thunk, so a CRT that looks up
 * an optional entry point gets a real (if unimplemented) function instead of a
 * null pointer. */
static const char *const g_sys_modules[] = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
    "msvcrt.dll", "shell32.dll", "winmm.dll", "wsock32.dll",
    "comctl32.dll", "imm32.dll", "comdlg32.dll", "wininet.dll",
    "msvcr80.dll", "blizzard.ax", "d3d9.dll", "version.dll",
};
#define SYS_MOD_BASE 0x00080000u

static int sys_module_index(uint32_t h)
{
    if (h < SYS_MOD_BASE) return -1;
    uint32_t i = (h - SYS_MOD_BASE) / 4u;
    if (i >= sizeof g_sys_modules / sizeof g_sys_modules[0]) return -1;
    return (int)i;
}

static uint32_t sys_module_handle(const char *name)
{
    for (unsigned i = 0; i < sizeof g_sys_modules / sizeof g_sys_modules[0]; i++)
        if (!strcasecmp(name, g_sys_modules[i])) return SYS_MOD_BASE + i * 4u;
    /* LoadLibraryA("user32") without the extension is the same request as
     * LoadLibraryA("user32.dll"); the game makes both forms while it probes for
     * optional APIs, and answering only the long one logged a "not found" that
     * looked like a missing module. */
    if (!strchr(name, '.')) {
        char full[64];
        if (snprintf(full, sizeof full, "%s.dll", name) < (int)sizeof full) {
            for (unsigned i = 0; i < sizeof g_sys_modules / sizeof g_sys_modules[0]; i++)
                if (!strcasecmp(full, g_sys_modules[i])) return SYS_MOD_BASE + i * 4u;
        }
    }
    return 0;
}

/* Modules the probe mapped for real.  The PE image lives in boot_probe.c, so
 * this table only carries an opaque pointer back to it. */
#define HLE_MOD_MAX 16
typedef struct {
    char       name[32];
    char       path[512];
    uint32_t   base;
    const void *img;
} HleMod;
static HleMod g_mods[HLE_MOD_MAX];
static int    g_mod_count;
static hle_dll_loader g_dll_load;
static hle_dll_export g_dll_export;
/* Set when game.dll has been mapped and published by the Android boot probe.
 * Before that point its data addresses are not safe to write. */
static int    g_game_module_mapped;

static HleMod *mod_by_name(const char *name);

void hle_set_dll_hooks(hle_dll_loader load, hle_dll_export exp)
{
    g_dll_load = load;
    g_dll_export = exp;
}

void hle_register_module(const char *name, uint32_t base, const void *img)
{
    if (!name || !base) return;
    HleMod *m = mod_by_name(name);
    if (!m) {
        if (g_mod_count >= HLE_MOD_MAX) return;
        m = &g_mods[g_mod_count++];
        snprintf(m->name, sizeof m->name, "%s", name);
    }
    m->base = base;
    m->img = img;
    /* Keep the on-disk path alive: pe_image::path points at a caller-local
     * buffer and is gone by the time Miles asks for its own module name. */
    m->path[0] = 0;
    const pe_image *pi = (const pe_image *)img;
    if (pi && pi->path && pi->path[0]) {
        char host[1024];
        if (pi->path[0] == '/') {
            snprintf(host, sizeof host, "%s", pi->path);
        } else {
            char cwd[512];
            if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
            snprintf(host, sizeof host, "%s/%s", cwd, pi->path);
        }
        posix_to_win(host, m->path, sizeof m->path);
    }
    /* The 1.27 client-rectangle fix writes a cached rectangle inside game.dll.
     * Remember that the image is mapped so a change before LoadLibrary completes
     * cannot touch an unmapped address. */
    if (!strcasecmp(name, "game.dll"))
        g_game_module_mapped = 1;
}

static HleMod *mod_by_name(const char *name)
{
    for (int i = 0; i < g_mod_count; i++)
        if (!strcasecmp(name, g_mods[i].name)) return &g_mods[i];
    return NULL;
}

static HleMod *mod_by_base(uint32_t base)
{
    for (int i = 0; i < g_mod_count; i++)
        if (g_mods[i].base == base) return &g_mods[i];
    return NULL;
}

static const char *mod_windows_path(uint32_t base)
{
    HleMod *m = mod_by_base(base);
    return (m && m->path[0]) ? m->path : NULL;
}

static void h_get_module_handle(CPU *c)
{
    const char *n = gstr(arg32(c, 0));
    if (!n[0]) { c->eax = GUEST_IMAGE_WAR3; return; }
    HleMod *m = mod_by_name(n);
    if (m) { c->eax = m->base; return; }
    if (!strcasecmp(n, "war3.exe")) { c->eax = GUEST_IMAGE_WAR3; return; }
    uint32_t h = sys_module_handle(n);
    if (h) { c->eax = h; return; }
    c->eax = 0;
}

static void h_load_library(CPU *c)
{
    const char *n = gstr(arg32(c, 0));
#if WC3_DEBUG
    if (strstr(n, ".m3d") || strstr(n, "Mssfast"))
        fprintf(stderr, "[find] LoadLibraryA(\"%s\")\n", n);
#endif

    uint32_t h = sys_module_handle(n);
    if (h) { c->eax = h; return; }

    /* war3.exe is registered in the HLE module table but deliberately not in
     * the probe table (its image is boot-local), so do not send a request for
     * it through the PE loader just to fall back to the registry. */
    if (!strcasecmp(n, "war3.exe")) { c->eax = GUEST_IMAGE_WAR3; return; }

    /* Cheap mode: stop at the launcher's own request and report, so a
     * regression in the war3.exe boot is still a one-minute test. */
    if (!strcasecmp(n, "game.dll")) {
        g_reached_game_dll = 1;
        if (g_stop_game_dll) {
#if WC3_DEBUG
            fprintf(stderr, "[hle] LoadLibraryA(\"game.dll\") ret=%08X\n", rd32g(c->esp));
#endif
            hle_android_report();
#if WC3_DEBUG
            printf("android boot probe: reached LoadLibraryA(\"game.dll\")\n");
            fflush(stdout);
#endif
            wc3_crash_export_log();
            _exit(0);
        }
    }

    if (g_dll_load && strstr(n, ".")) {
        uint32_t base = 0;
        const void *img = NULL;
        /* Pass the importing thread's CPU: the loader runs the module's
         * DllMain on it.  Using a process-wide "main" CPU here races with the
         * main thread's render loop and corrupts its guest registers/stack. */
        if (g_dll_load(c, n, &base, &img) == 0) {
            /* The loader publishes the module before running DllMain; doing
             * it again here would race with a concurrent dynamic load. */
            c->eax = base;
            return;
        }
    }

    /* Fall back to the HLE registry for a module the probe did not map.  The
     * loader call above must come first: an image in ENTERING is already
     * named in that registry, and returning it here would bypass the waiter
     * that keeps DllMain serialized. */
    HleMod *known = mod_by_name(n);
    if (known) { c->eax = known->base; return; }

    fprintf(stderr, "[hle] LoadLibraryA(\"%s\") -> not found\n", n);
    c->hle_last_error = 126;
    c->eax = 0;
}

static void h_free_library(CPU *c) { (void)c; c->eax = 1; }

static void h_get_proc_address(CPU *c)
{
    uint32_t hmod = arg32(c, 0);
    const char *name = gstr(arg32(c, 1));

    HleMod *m = mod_by_base(hmod);
    if (m) {
        uint16_t ord = 0;
        if (((uintptr_t)arg32(c, 1) >> 16) == 0) ord = (uint16_t)arg32(c, 1);
        uint32_t va = 0;
        if (g_dll_export) va = g_dll_export(m->img, name, ord);
#if WC3_DEBUG
        if (va) {
            fprintf(stderr, "[hle] GetProcAddress(%s, \"%s\") -> %08X\n",
                    m->name, name, va);
        } else if (name[0]) {
            fprintf(stderr, "[hle] GetProcAddress(%s, \"%s\") -> not exported\n",
                    m->name, name);
        }
#endif
        c->eax = va;
        return;
    }

    int idx = sys_module_index(hmod);
    if (idx < 0 || !name[0]) { c->eax = 0; return; }
    uint32_t t = hle_thunk(g_sys_modules[idx], name, 0);
    c->eax = t;
}

/* ---- strings / locale ---- */

/* The guest's ANSI code page is 1251 (GetACP below), and the load-game menu
 * stores/reads save and map names as UTF-8.  h_widechar_to_multibyte has
 * always produced UTF-8; the old read side widened every byte on its own, so
 * a UTF-8 name such as "об" (D0 BE D0 B1) appeared as the Latin-1 mojibake
 * "Ð¾Ð±".  Decode UTF-8 for the code pages the guest actually uses and keep
 * CP1251 as the ANSI fallback for non-UTF-8 data (for example a save copied
 * from a Windows profile). */
static const uint16_t wc3_cp1251_high[128] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021,
    0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C, 0x040B, 0x040F,
    0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x0098, 0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F,
    0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7,
    0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407,
    0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7,
    0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457,
    0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
    0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F,
    0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
    0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
    0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
    0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
};

static const uint16_t wc3_cp1252_high[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

static uint16_t ansi_to_unicode(uint32_t cp, uint8_t b)
{
    if (b < 0x80u) return b;
    if (cp == 1252u)
        return b < 0xA0u ? wc3_cp1252_high[b - 0x80u] : b;
    if (cp == 0u || cp == 1251u)
        return wc3_cp1251_high[b - 0x80u];
    return b;
}

/* Decode one UTF-8 code point.  Returns 0 for a malformed sequence; the
 * caller decides whether that is an error or a replacement character. */
static int utf8_decode_one(const uint8_t *s, uint32_t len,
                           uint16_t out[2], uint32_t *units,
                           uint32_t *used)
{
    uint8_t b = s[0];
    uint32_t cp, need;
    if (b < 0x80u) {
        out[0] = b;
        *units = 1;
        *used = 1;
        return 1;
    }
    if (b >= 0xC2u && b <= 0xDFu) {
        need = 2;
        cp = b & 0x1Fu;
    } else if (b >= 0xE0u && b <= 0xEFu) {
        need = 3;
        cp = b & 0x0Fu;
    } else if (b >= 0xF0u && b <= 0xF4u) {
        need = 4;
        cp = b & 0x07u;
    } else {
        return 0;
    }
    if (len < need) return 0;
    for (uint32_t i = 1; i < need; i++) {
        if ((s[i] & 0xC0u) != 0x80u) return 0;
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    if (need == 2 && cp < 0x80u) return 0;
    if (need == 3 && (cp < 0x800u ||
                      (cp >= 0xD800u && cp <= 0xDFFFu))) return 0;
    if (need == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) return 0;
    if (cp >= 0x10000u) {
        uint32_t v = cp - 0x10000u;
        out[0] = (uint16_t)(0xD800u + (v >> 10));
        out[1] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        *units = 2;
    } else {
        out[0] = (uint16_t)cp;
        *units = 1;
    }
    *used = need;
    return 1;
}

static int utf8_valid(const uint8_t *s, uint32_t len)
{
    uint32_t i = 0;
    while (i < len) {
        uint16_t wc[2];
        uint32_t units, used;
        if (!utf8_decode_one(s + i, len - i, wc, &units, &used))
            return 0;
        i += used;
    }
    return 1;
}

static uint32_t mb_to_wide(uint32_t cp, uint32_t flags, const uint8_t *s,
                           uint32_t len, uint32_t dst, uint32_t cap)
{
    int utf8 = 0;
    if (cp == 65001u) {
        utf8 = 1;
        if (!utf8_valid(s, len) && (flags & 8u))
            return 0;
    } else if (cp == 0u || cp == 1251u) {
        utf8 = utf8_valid(s, len);
    }
    int write = dst != 0 && cap != 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < len; ) {
        uint16_t wc[2];
        uint32_t units = 1;
        uint32_t used = 1;
        if (utf8) {
            if (!utf8_decode_one(s + i, len - i, wc, &units, &used)) {
                wc[0] = 0xFFFDu;
                units = 1;
                used = 1;
            }
        } else {
            wc[0] = ansi_to_unicode(cp, s[i]);
        }
        if (write) {
            for (uint32_t k = 0; k < units && out < cap; k++)
                wr16g(dst + out++ * 2, wc[k]);
            if (out >= cap) break;
        } else {
            out += units;
        }
        i += used;
    }
    return out;
}

static void h_multibyte_to_widechar(CPU *c)
{
    /* MultiByteToWideChar(cp, flags, src, cbMultiByte, dst, cchWideChar).
     * The guest writes save and map names as UTF-8; read them back as UTF-8
     * instead of widening each byte.  CP1251 remains the fallback for
     * non-UTF-8 ANSI data, so a Windows save copied to the device still
     * decodes.
     *
     * cbMultiByte == -1 means the input is null-terminated and the terminator
     * is part of the conversion: the returned character count and the written
     * string both include it.  Treating it as strlen() returned one character
     * too few, so a caller that sized its buffer from the query wrote the
     * path without a terminator and RenderFile read uninitialised heap after
     * it. */
    uint32_t cp = arg32(c, 0), flags = arg32(c, 1), src = arg32(c, 2),
             n = arg32(c, 3), dst = arg32(c, 4), cap = arg32(c, 5);
    if (!src || !guest_ok(src, 1)) { c->eax = 0; return; }
    const uint8_t *s = (const uint8_t *)(uintptr_t)guest_host_ptr(src);
    size_t scan = 0;
    if (n == 0xFFFFFFFFu) {
        while (scan < 0x7FFFFFFFu && guest_ok(src + (uint32_t)scan, 1) &&
               s[scan] != 0)
            scan++;
        if (scan >= 0x7FFFFFFFu || !guest_ok(src + (uint32_t)scan, 1)) {
            c->eax = 0;
            return;
        }
    }
    uint32_t len = (n == 0xFFFFFFFFu) ? (uint32_t)scan + 1u : n;
    if (!len) { c->eax = 0; return; }
    if (!guest_ok(src, len)) { c->eax = 0; return; }
    if (cap > 0x7FFFFFFFu) { c->eax = 0; return; }

    /* Query first: Windows either writes the whole converted string or
     * nothing, and never truncates a too-small destination. */
    uint32_t need = mb_to_wide(cp, flags, s, len, 0, 0);
    if (!need) { c->eax = 0; return; }
    if (dst && cap) {
        if (need > cap || !guest_ok(dst, need * 2u)) {
            c->eax = 0;
            return;
        }
        uint32_t wrote = mb_to_wide(cp, flags, s, len, dst, cap);
        c->eax = wrote == need ? need : 0;
        return;
    }
    c->eax = need;
}

static uint32_t wide_utf8_count(uint32_t src, uint32_t len)
{
    uint32_t need = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t w = rd16g(src + i * 2u);
        if (w >= 0xD800u && w <= 0xDBFFu) {
            if (i + 1u < len) {
                uint16_t low = rd16g(src + (i + 1u) * 2u);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    need += 4u;
                    i++;
                    continue;
                }
            }
            need += 3u;                       /* U+FFFD */
        } else if (w >= 0xDC00u && w <= 0xDFFFu) {
            need += 3u;                       /* lone low surrogate */
        } else if (w < 0x80u) {
            need += 1u;
        } else if (w < 0x800u) {
            need += 2u;
        } else {
            need += 3u;
        }
    }
    return need;
}

static uint32_t wide_utf8_write(uint32_t src, uint32_t len, uint32_t dst,
                                uint32_t cap)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t w = rd16g(src + i * 2u);
        uint32_t cp = w;
        if (w >= 0xD800u && w <= 0xDBFFu) {
            if (i + 1u < len) {
                uint16_t low = rd16g(src + (i + 1u) * 2u);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    cp = 0x10000u + (((uint32_t)w - 0xD800u) << 10) +
                         ((uint32_t)low - 0xDC00u);
                    i++;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (w >= 0xDC00u && w <= 0xDFFFu) {
            cp = 0xFFFDu;
        }

        uint8_t b[4];
        uint32_t need;
        if (cp < 0x80u) {
            b[0] = (uint8_t)cp;
            need = 1;
        } else if (cp < 0x800u) {
            b[0] = (uint8_t)(0xC0u | (cp >> 6));
            b[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 2;
        } else if (cp < 0x10000u) {
            b[0] = (uint8_t)(0xE0u | (cp >> 12));
            b[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            b[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 3;
        } else {
            b[0] = (uint8_t)(0xF0u | (cp >> 18));
            b[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            b[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            b[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 4;
        }
        if (o + need > cap) return 0;
        for (uint32_t k = 0; k < need; k++) wr8g(dst + o + k, b[k]);
        o += need;
    }
    return o;
}

static void h_widechar_to_multibyte(CPU *c)
{
    /* WideCharToMultiByte(cp, flags, src, cchWideChar, dst, cbMultiByte,
     *                     defaultChar, usedDefaultChar) - src is argument 2,
     * not 3.  Reading one slot late made src land on cchWideChar, so every
     * conversion returned 0 and wrote nothing; the launcher's fatal-error
     * dialog then displayed an empty message.
     *
     * cchWideChar == -1 includes the terminating null in both the returned
     * byte count and the output, exactly as MultiByteToWideChar does for
     * cbMultiByte == -1.  The host console and the HLE file layer are UTF-8,
     * so anything above ASCII is encoded as UTF-8 rather than mapped to '?' -
     * that keeps Cyrillic error text readable.
     *
     * Two rules the caller depends on, and the old loop broke both:
     *
     *  - a character is written when it *fits*, not when the buffer is at
     *    least four bytes bigger than what has been written.  The old guard
     *    was `o + 3 < cap`, so every buffer of 1-3 bytes produced no output at
     *    all and returned 0 - which is also the failure value.  ijl15's static
     *    CRT sizes its environment block from a one-character probe:
     *    __crtGetEnvironmentStringsA (0x600497D0) measured 1, allocated 1 and
     *    converted into 1, got 0 back, took the error branch at 0x60049889 and
     *    returned NULL.  _environ ([0x60053DF0]) stayed NULL, and the CRT's
     *    own walk of it at 0x600494E4 (`mov al, byte ptr [esi]`) faulted at
     *    address 0 - which is the whole round-7 crash.
     *  - a supplied destination is all-or-nothing.  The returned count is the
     *    number of bytes required (including the terminator for -1) and 0
     *    means failure, never "there was nothing to copy". */
    uint32_t cp = arg32(c, 0), src = arg32(c, 2), n = arg32(c, 3),
             dst = arg32(c, 4), cap = arg32(c, 5);
    (void)cp;
    if (!src || !guest_ok(src, 2)) { c->eax = 0; return; }

    uint32_t len = 0;
    if (n == 0xFFFFFFFFu) {
        while (len < 0x3FFFFFFFu && guest_ok(src + len * 2u, 2u) &&
               rd16g(src + len * 2u))
            len++;
        if (len >= 0x3FFFFFFFu || !guest_ok(src + len * 2u, 2u)) {
            c->eax = 0;
            return;
        }
        len++;                                  /* include the terminator */
    } else {
        len = n;
    }
    if (!len) { c->eax = 0; return; }
    if (len > 0x3FFFFFFFu || !guest_ok(src, len * 2u)) {
        c->eax = 0;
        return;
    }

    /* Query first: Windows either writes the whole converted string or
     * nothing, and never truncates a too-small destination. */
    uint32_t need = wide_utf8_count(src, len);
    if (!need) { c->eax = 0; return; }
    if (dst && cap) {
        if (need > cap || !guest_ok(dst, need)) {
            c->eax = 0;
            return;
        }
        uint32_t wrote = wide_utf8_write(src, len, dst, cap);
        c->eax = wrote == need ? need : 0;
        return;
    }
    c->eax = need;
}

static void h_get_acp(CPU *c) { c->eax = 1251; }
static void h_get_user_default_lcid(CPU *c) { c->eax = 0x0419; }
static void h_get_system_default_langid(CPU *c) { c->eax = 0x0419; }
static void h_get_user_default_langid(CPU *c) { c->eax = 0x0419; }
/* Same LANGID as the lang-ID pair above: the desktop this recompilation is
 * checked against reports 0x0419.  The zero-arg ABI is what matters most - an
 * unbound import is treated as argc 0 and returns 0, which here is a valid
 * LANGID (neutral) and silently changes locale-dependent text. */
static void h_get_system_default_ui_language(CPU *c) { c->eax = 0x0419; }
static void h_get_user_default_ui_language(CPU *c) { c->eax = 0x0419; }

static void h_get_locale_info(CPU *c)
{
    uint32_t lcid = arg32(c, 0), type = arg32(c, 1), buf = arg32(c, 2), n = arg32(c, 3);
    (void)lcid;
    const char *s = "";
    switch (type & 0xFFFFu) {
    case 0x0002: s = "ru-RU"; break;      /* LOCALE_SLANGUAGE */
    case 0x0005: s = "Russian"; break;    /* LOCALE_SENGLANGUAGE */
    case 0x0059: s = "Russian"; break;    /* LOCALE_SNATIVELANGNAME */
    case 0x0001: s = "1251"; break;       /* LOCALE_SDECIMAL? keep simple */
    case 0x0003: s = ","; break;          /* LOCALE_SDECIMAL */
    case 0x000E: s = "."; break;          /* LOCALE_STHOUSAND */
    default: s = ""; break;
    }
    size_t len = strlen(s) + 1;
    if (buf && n && guest_ok(buf, n)) {
        size_t copy = len < n ? len : n;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, copy);
        if (copy) ((char *)(uintptr_t)guest_host_ptr(buf))[copy - 1] = 0;
    }
    c->eax = (uint32_t)len;
}

static void h_get_computer_name(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *s = "WC3ANDROID";
    size_t len = strlen(s);
    if (buf && n && guest_ok(buf, n)) {
        size_t copy = len < n - 1 ? len : n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, copy);
        ((char *)(uintptr_t)guest_host_ptr(buf))[copy] = 0;
        if (n >= 4) wr32g(n, (uint32_t)copy);
    }
    c->eax = 1;
}

static void h_format_message(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5), code = arg32(c, 0);
    char msg[128];
    snprintf(msg, sizeof msg, "error %u", code);
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(msg);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), msg, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}

/* ---- file mapping ----
 *
 * CreateFileMapping only records the file and the mapping length.  The view is
 * what owns guest VA, exactly as on Windows: MapViewOfFile allocates it (and
 * copies the requested range), UnmapViewOfFile gives it back, and CloseHandle
 * gives back a view that the guest forgot to unmap.  Both release paths go
 * through va_live_take so the recorded, page-rounded size is what is unmapped;
 * the old code either leaked the range (UnmapViewOfFile was a no-op) or
 * unmapped the bytes without returning them to the free list (CloseHandle). */
static GHandle *file_map_by_base(uint32_t base)
{
    if (!base) return NULL;
    for (int i = 0; i < GH_MAX; i++) {
        GHandle *m = &g_handles[i];
        if (m->used && m->kind == 4 && m->file_map_base == base) return m;
    }
    return NULL;
}

static void file_view_release(GHandle *m)
{
    if (!m || m->kind != 4 || !m->file_map_base) return;
    /* The view owns a VirtualAlloc block, so its release takes the same lock
     * as h_virtual_free(). */
    uint32_t n;
    pthread_mutex_lock(&g_va_lock);
    n = va_live_take(m->file_map_base);
    if (!n) n = va_round(m->file_map_size);
    if (n) {
        guest_unmap(m->file_map_base, n);
        va_release(m->file_map_base, n);
    }
    pthread_mutex_unlock(&g_va_lock);
#if WC3_DEBUG
    if (g_va_trace)
        fprintf(stderr, "[va] unmap view %08X+%X\n", m->file_map_base, n);
#endif
    m->file_map_base = 0;
    m->file_map_size = 0;
}

static void h_create_file_mapping(CPU *c)
{
    /* Win32 order: hFile, lpAttributes, flProtect, sizeHigh, sizeLow, lpName.
     * The old code read arg5 (lpName, usually NULL) as the file handle and
     * arg3 (sizeHigh, usually 0) as the length, so every mapping failed. */
    uint32_t hfile = arg32(c, 0);
    uint32_t prot = arg32(c, 2);
    uint32_t size_hi = arg32(c, 3), size_lo = arg32(c, 4);
    (void)prot;                     /* used by the BATTLE_NET trace only */
    GHandle *g = gh_get(hfile);
    if (!g || g->fd < 0) { c->hle_last_error = 6; c->eax = 0; return; }
    struct stat st;
    if (fstat(g->fd, &st) != 0) { c->eax = 0; return; }
    if (size_hi) { c->hle_last_error = 87; c->eax = 0; return; }
    uint32_t size = size_lo ? size_lo : (uint32_t)st.st_size;
    uint32_t h = gh_new(4);
    GHandle *m = gh_get(h);
    if (!m) { c->eax = 0; return; }
    /* The mapping outlives the file handle the guest passed in. */
    m->fd = dup(g->fd);
    if (m->fd < 0) { memset(m, 0, sizeof *m); c->eax = 0; return; }
    m->state = size;                /* mapping length, in bytes */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[file] CreateFileMapping h=%08X size=%u prot=%08X -> %08X\n",
            hfile, size, prot, h);
#endif
    c->eax = h;
}

static void h_map_view_of_file(CPU *c)
{
    GHandle *m = gh_get(arg32(c, 0));
    if (!m || m->kind != 4 || m->fd < 0) { c->hle_last_error = 6; c->eax = 0; return; }
    if (m->file_map_base) { c->eax = m->file_map_base; return; }   /* one view */
    uint32_t off_hi = arg32(c, 2), off_lo = arg32(c, 3), want = arg32(c, 4);
    if (off_hi) { c->hle_last_error = 87; c->eax = 0; return; }
    if (!want) {
        if (off_lo >= m->state) { c->hle_last_error = 87; c->eax = 0; return; }
        want = m->state - off_lo;
    }
    /* Take the lock only for the allocation itself: pread() below is I/O and
     * must not run under it.  The block is live between the two locked
     * sections, so no other allocation can claim it. */
    pthread_mutex_lock(&g_va_lock);
    uint32_t base = va_alloc(want);
    pthread_mutex_unlock(&g_va_lock);
    if (!base) { c->eax = 0; return; }
    ssize_t r = pread(m->fd, (void *)(uintptr_t)guest_host_ptr(base), want, (off_t)off_lo);
    if (r < 0) {
        pthread_mutex_lock(&g_va_lock);
        uint32_t n = va_live_take(base);
        if (!n) n = va_round(want);
        guest_unmap(base, n);
        va_release(base, n);
        pthread_mutex_unlock(&g_va_lock);
        c->eax = 0;
        return;
    }
    if ((uint32_t)r < want)
        memset((void *)(uintptr_t)guest_host_ptr(base + (uint32_t)r), 0, want - (uint32_t)r);
    m->file_map_base = base;
    m->file_map_size = want;
#if WC3_DEBUG
    if (g_va_trace)
        fprintf(stderr, "[va] map view %08X+%X off=%X\n", base, want, off_lo);
#endif
    c->eax = base;
}

static void h_unmap_view_of_file(CPU *c)
{
    file_view_release(file_map_by_base(arg32(c, 0)));
    c->eax = 1;
}

/* ---- IO completion: never used before the renderer ---- */
/* ---- I/O completion ports ----
 *
 * The engine runs its stream worker on a port.  `0x6F09FCC0(this, -1)` is that
 * worker's `wait()`: it calls GetQueuedCompletionStatus with INFINITE and then
 * uses the completion key **without re-checking the BOOL**, which is correct
 * Win32 behaviour only because the call really blocks until a packet arrives.
 * A stub that returns FALSE immediately therefore hands the worker an
 * uninitialised key, and it dereferences it (`mov eax, [ecx]` with ecx == -1).
 *
 * So the queue has to be real.  Our file I/O is synchronous, so the completion
 * is posted by ReadFile/WriteFile the moment the bytes are in the guest buffer,
 * which is exactly the packet an overlapped read would have produced.
 */
#define IOCP_MAX 8
#define IOCP_Q   1024

typedef struct { uint32_t bytes, key, ov; } IocpItem;

typedef struct {
    int used;
    int initialized;
    int closing;
    int refs;
    uint32_t handle;
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t cv;
    IocpItem q[IOCP_Q];
    unsigned head, tail, n;
} Iocp;

static Iocp g_iocp[IOCP_MAX];
static pthread_mutex_t g_iocp_lock = PTHREAD_MUTEX_INITIALIZER;

/* File handle -> port binding lives on the GHandle.  A side table keyed by the
 * guest handle value goes stale when the handle is closed and its slot is
 * reused: the completion then carries the previous file's key and the stream
 * worker dereferences a released object.  Keeping the association on the
 * handle also removes the 32-association ceiling.  With the old table full,
 * CreateIoCompletionPort still reported success, no completion was posted, and
 * the worker's Sleep(INFINITE) on the port never returned.
 *
 * A port outlives its guest handle while a worker is still inside
 * GetQueuedCompletionStatus.  The table lock protects lookup and the reference
 * count; the per-port mutex protects the queue.  CloseHandle marks the port
 * closing and broadcasts, but the slot is not reused until the last waiter has
 * dropped its reference. */
static Iocp *iocp_get(uint32_t handle)
{
    Iocp *found = NULL;
    Iocp *closing = NULL;
    pthread_mutex_lock(&g_iocp_lock);
    for (int i = 0; i < IOCP_MAX; i++) {
        Iocp *p = &g_iocp[i];
        if (!p->used || p->handle != handle) continue;
        if (!p->closing) { found = p; break; }
        if (!closing) closing = p;
    }
    if (!found) found = closing;
    if (found) found->refs++;
    pthread_mutex_unlock(&g_iocp_lock);
    return found;
}

static void iocp_put(Iocp *p)
{
    if (!p) return;
    pthread_mutex_lock(&g_iocp_lock);
    if (p->refs > 0) p->refs--;
    pthread_mutex_unlock(&g_iocp_lock);
}

/* Returns 1 when queued, 0 when the port is closing, -1 when the ring is full.
 * A completion is never silently dropped: the caller reports the full queue
 * and the stream worker's shutdown packet remains visible in the log. */
static int iocp_push(Iocp *p, uint32_t bytes, uint32_t key, uint32_t ov)
{
    int rc = 1;
    pthread_mutex_lock(&p->m);
    if (p->closing) {
        rc = 0;
    } else if (p->n >= IOCP_Q) {
        rc = -1;
    } else {
        p->q[p->tail].bytes = bytes;
        p->q[p->tail].key = key;
        p->q[p->tail].ov = ov;
        p->tail = (p->tail + 1) % IOCP_Q;
        p->n++;
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&p->m);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (rc < 0) {
        static unsigned full_trace;
        if (full_trace++ < 16)
            fprintf(stderr, "[iocp] queue full port=%08X\n", p->handle);
    }
#endif
    return rc;
}

/* Called from ReadFile/WriteFile: complete the overlapped operation the way an
 * associated port expects, if this handle is bound to one. */
static void iocp_complete_file(uint32_t file, uint32_t bytes, uint32_t ov)
{
    GHandle *g = gh_get(file);
    if (!g || !g->iocp_port) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        static unsigned no_port;
        if (g && g->save_trace && no_port++ < 32)
            fprintf(stderr, "[save] iocp complete file=%08X bytes=%u ov=%08X "
                            "-> no port\n", file, bytes, ov);
#endif
        return;
    }
    Iocp *p = iocp_get(g->iocp_port);
    if (!p) return;
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned push_trace;
    if (push_trace++ < 128)
        fprintf(stderr, "[iocp] push port=%08X key=%08X bytes=%u ov=%08X "
                        "save=%d\n", g->iocp_port, g->iocp_key, bytes, ov,
                g->save_trace);
#endif
    iocp_push(p, bytes, g->iocp_key, ov);
    iocp_put(p);
}

/* CloseHandle on a port wakes every blocked GetQueuedCompletionStatus so the
 * stream worker can leave its wait before the object that owns it is freed. */
static int iocp_close(uint32_t handle)
{
    Iocp *p = iocp_get(handle);
    if (!p) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    pthread_mutex_lock(&p->m);
    p->closing = 1;
    pthread_cond_broadcast(&p->cv);
#if WC3_DEBUG && WC3_DEBUG_HLE
    unsigned pending = p->n;
#endif
    pthread_mutex_unlock(&p->m);
    pthread_mutex_unlock(&g_iocp_lock);
    iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned close_trace;
    if (close_trace++ < 16)
        fprintf(stderr, "[iocp] close port=%08X pending=%u\n", handle, pending);
#endif
    return 1;
}

static void h_create_iocp(CPU *c)
{
    uint32_t file = arg32(c, 0), port = arg32(c, 1), key = arg32(c, 2);
    if (file && port) {                     /* associate a file with a port */
        GHandle *g = gh_get(file);
        if (!g || g->kind != 1) {
            c->hle_last_error = 6;               /* ERROR_INVALID_HANDLE */
            c->eax = 0;
            return;
        }
        g->iocp_port = port;
        g->iocp_key = key;
        c->hle_last_error = 0;
        c->eax = port;
#if WC3_DEBUG && WC3_DEBUG_HLE
        static unsigned assoc_trace;
        if (assoc_trace++ < 128)
            fprintf(stderr, "[iocp] assoc file=%08X port=%08X key=%08X\n",
                    file, port, key);
#endif
        return;
    }

    pthread_mutex_lock(&g_iocp_lock);
    Iocp *p = NULL;
    for (int i = 0; i < IOCP_MAX; i++) {
        Iocp *q = &g_iocp[i];
        if (!q->used || (q->closing && q->refs == 0)) { p = q; break; }
    }
    if (!p) {
        pthread_mutex_unlock(&g_iocp_lock);
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }
    if (!p->initialized) {
        pthread_mutex_init(&p->m, NULL);
        p->mono = hle_wait_cond_init(&p->cv) > 0;
        p->initialized = 1;
    } else {
        /* The old handle was closed and no waiter holds a reference. */
        p->head = p->tail = p->n = 0;
    }
    p->used = 1;
    p->closing = 0;
    p->refs = 0;
    p->handle = gh_new_sync();
    pthread_mutex_unlock(&g_iocp_lock);
    c->hle_last_error = 0;
    c->eax = p->handle;
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned create_trace;
    if (create_trace++ < 16)
        fprintf(stderr, "[iocp] create port=%08X slot=%d\n",
                p->handle, (int)(p - g_iocp));
#endif
}

/* The engine's stream worker calls GetQueuedCompletionStatus with a finite
 * timeout and then tests both the BOOL and the overlapped output.  Win32 leaves
 * the output slots unchanged on a timeout, but the guest stack slots holding
 * them are not initialised by the caller, so a stale overlapped pointer is
 * dereferenced when the call simply times out.  Zero the three outputs before
 * the wait: the success path overwrites them, and every FALSE return then
 * carries a safe value. */
static void iocp_clear_out(uint32_t pb, uint32_t pk, uint32_t pov)
{
    if (pb && guest_ok(pb, 4)) wr32g(pb, 0);
    if (pk && guest_ok(pk, 4)) wr32g(pk, 0);
    if (pov && guest_ok(pov, 4)) wr32g(pov, 0);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
/* One bounded line per failed wait is enough to tell the three FALSE returns
 * apart: a bad/closed port, a zero timeout, and a timed wait that expired. */
static void iocp_trace_false(uint32_t h, uint32_t ms, const char *why)
{
    static unsigned n;
    if (n++ < 24)
        fprintf(stderr, "[iocp] get port=%08X ms=%u -> FALSE (%s)\n", h, ms, why);
}
#endif

static void h_get_queued(CPU *c)
{
    uint32_t h = arg32(c, 0), pb = arg32(c, 1), pk = arg32(c, 2),
             pov = arg32(c, 3), ms = arg32(c, 4);
    iocp_clear_out(pb, pk, pov);
    Iocp *p = iocp_get(h);
    if (!p) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        iocp_trace_false(h, ms, "invalid");
#endif
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }

    pthread_mutex_lock(&p->m);
    while (p->n == 0 && !p->closing) {
        if (ms == 0) {
            pthread_mutex_unlock(&p->m);
            iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
            iocp_trace_false(h, ms, "timeout");
#endif
            c->hle_last_error = 258;             /* WAIT_TIMEOUT */
            c->eax = 0;
            return;
        }
        if (ms == 0xFFFFFFFFu) {            /* INFINITE: block, do not fake it */
            pthread_cond_wait(&p->cv, &p->m);
        } else {
            struct timespec ts;
            hle_wait_deadline(p->mono, ms, &ts);
            if (pthread_cond_timedwait(&p->cv, &p->m, &ts) == ETIMEDOUT && p->n == 0) {
                pthread_mutex_unlock(&p->m);
                iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
                iocp_trace_false(h, ms, "timeout");
#endif
                c->hle_last_error = 258;
                c->eax = 0;
                return;
            }
        }
    }
    if (p->closing) {
        pthread_mutex_unlock(&p->m);
        iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
        iocp_trace_false(h, ms, "closing");
#endif
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }
    IocpItem it = p->q[p->head];
    p->head = (p->head + 1) % IOCP_Q;
    p->n--;
    pthread_mutex_unlock(&p->m);
    iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned gets;
        if (gets++ < 256)
            fprintf(stderr, "[iocp] get ok port=%08X key=%08X bytes=%u ov=%08X "
                            "ms=%u\n", h, it.key, it.bytes, it.ov, ms);
    }
#endif

    if (pb && guest_ok(pb, 4)) wr32g(pb, it.bytes);
    if (pk && guest_ok(pk, 4)) wr32g(pk, it.key);
    if (pov && guest_ok(pov, 4)) wr32g(pov, it.ov);
    c->hle_last_error = 0;
    c->eax = 1;
}

static void h_post_queued(CPU *c)
{
    Iocp *p = iocp_get(arg32(c, 0));
    if (!p) { c->hle_last_error = 6; c->eax = 0; return; }
    int rc = iocp_push(p, arg32(c, 1), arg32(c, 2), arg32(c, 3));
    iocp_put(p);
    if (rc == 1) {
        c->hle_last_error = 0;
        c->eax = 1;
    } else {
        c->hle_last_error = rc == 0 ? 6 : 8;     /* invalid handle / no memory */
        c->eax = 0;
    }
}

/* ------------------------------------------------------------------ */
/* MSVCR80                                                             */
/* ------------------------------------------------------------------ */

static void cr_fprintf(CPU *c)
{
    /* fprintf(stream, fmt, ...) - only ever used for diagnostics by the
     * launcher's CRT; format the first string argument and stop. */
#if WC3_DEBUG
    uint32_t fmt = arg32(c, 1);
    fprintf(stderr, "[crt] fprintf(\"%s\")\n", gstr(fmt));
#endif
    c->eax = 0;
}

/* A host FILE* is 64 bits wide on aarch64, so it cannot travel through a guest
 * register: the low half alone is not a valid pointer.  Every guest stream is
 * a 32-byte record in guest memory holding a magic value and a slot index, and
 * the slot table keeps the real stream - the same scheme the Windows host uses.
 * The record itself is opaque to the guest; it only ever hands it back. */
#define CR_FILE_MAGIC 0x47465354u      /* 'GFST' */
#define CR_FILE_SLOTS 64
static FILE *g_cr_file[CR_FILE_SLOTS];
static pthread_mutex_t g_cr_file_lock = PTHREAD_MUTEX_INITIALIZER;

static FILE *cr_file(uint32_t rec)
{
    if (!rec || !guest_ok(rec, 8) || rd32g(rec) != CR_FILE_MAGIC) return NULL;
    unsigned slot = rd32g(rec + 4);
    return slot < CR_FILE_SLOTS ? g_cr_file[slot] : NULL;
}

/* Takes ownership of `f` on success and on failure alike. */
static uint32_t cr_file_new(FILE *f)
{
    if (!f) return 0;
    pthread_mutex_lock(&g_cr_file_lock);
    for (unsigned i = 3; i < CR_FILE_SLOTS; i++) {
        if (g_cr_file[i]) continue;
        uint32_t rec = hle_alloc0(0x20);
        if (!rec) break;
        wr32g(rec, CR_FILE_MAGIC);
        wr32g(rec + 4, i);
        g_cr_file[i] = f;
        pthread_mutex_unlock(&g_cr_file_lock);
        return rec;
    }
    pthread_mutex_unlock(&g_cr_file_lock);
    fclose(f);
    return 0;
}

static void cr_file_release(uint32_t rec, unsigned slot)
{
    pthread_mutex_lock(&g_cr_file_lock);
    if (slot < CR_FILE_SLOTS && g_cr_file[slot]) g_cr_file[slot] = NULL;
    pthread_mutex_unlock(&g_cr_file_lock);
    wr32g(rec, 0);
}

static void cr_fopen(CPU *c)
{
    const char *name = gstr(arg32(c, 0)), *mode = gstr(arg32(c, 1));
    char host[512];
    win_path(name, host, sizeof host);
    FILE *f = fopen(host, mode);
    uint32_t rec = cr_file_new(f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fopen(\"%s\", \"%s\") -> %s rec=%08X\n", name, mode,
            f ? "ok" : "null", rec);
#endif
    c->eax = rec;
}

static void cr_fclose(CPU *c)
{
    uint32_t rec = arg32(c, 0);
    FILE *f = cr_file(rec);
    if (!f) { c->eax = 0xFFFFFFFFu; return; }
    unsigned slot = rd32g(rec + 4);
    int r = fclose(f);
    cr_file_release(rec, slot);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fclose(%08X) -> %d\n", rec, r);
#endif
    c->eax = (uint32_t)r;
}

static void cr_fwrite(CPU *c)
{
    uint32_t buf = arg32(c, 0), size = arg32(c, 1), nmemb = arg32(c, 2);
    FILE *f = cr_file(arg32(c, 3));
    uint64_t total = (uint64_t)size * nmemb;
    size_t r = 0;
    if (f && size && nmemb && total <= 0x7FFFFFFFu && guest_ok(buf, (uint32_t)total))
        r = fwrite((const void *)(uintptr_t)guest_host_ptr(buf), size, nmemb, f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fwrite(buf=%08X size=%u n=%u rec=%08X) -> %u\n",
            buf, size, nmemb, arg32(c, 3), (unsigned)r);
#endif
    c->eax = (uint32_t)r;
}

static void cr_fread(CPU *c)
{
    uint32_t buf = arg32(c, 0), size = arg32(c, 1), nmemb = arg32(c, 2);
    FILE *f = cr_file(arg32(c, 3));
    uint64_t total = (uint64_t)size * nmemb;
    size_t r = 0;
    if (f && size && nmemb && total <= 0x7FFFFFFFu && guest_ok(buf, (uint32_t)total))
        r = fread((void *)(uintptr_t)guest_host_ptr(buf), size, nmemb, f);
    c->eax = (uint32_t)r;
}

static void cr_fseek(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)fseek(f, (long)(int32_t)arg32(c, 1), (int)arg32(c, 2))
               : 0xFFFFFFFFu;
}

static void cr_ftell(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)ftell(f) : 0xFFFFFFFFu;
}

static void cr_fflush(CPU *c)
{
    uint32_t rec = arg32(c, 0);
    if (!rec) { c->eax = (uint32_t)fflush(NULL); return; }
    FILE *f = cr_file(rec);
    c->eax = f ? (uint32_t)fflush(f) : 0xFFFFFFFFu;
}

static void cr_feof(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)feof(f) : 0;
}

static void cr_ferror(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)ferror(f) : 0;
}

/* fopen_s(FILE **pp, const char *name, const char *mode): same open, but the
 * result goes through an out-pointer and the return is an errno_t.  It also
 * has to be *bound*: an unknown import gets argc 0, so hle_call pops 4 bytes
 * instead of 16 and the caller's stack drifts on every call. */
static void cr_fopen_s(CPU *c)
{
    uint32_t pp = arg32(c, 0);
    const char *name = gstr(arg32(c, 1)), *mode = gstr(arg32(c, 2));
    char host[512];
    win_path(name, host, sizeof host);
    errno = 0;
    FILE *f = fopen(host, mode);
    int err = errno ? errno : 2;      /* 2 = ENOENT */
    uint32_t rec = cr_file_new(f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fopen_s(\"%s\", \"%s\") -> %s rec=%08X\n", name, mode,
            f ? "ok" : "null", rec);
#endif
    if (pp && guest_ok(pp, 4)) wr32g(pp, rec);
    c->eax = rec ? 0u : (uint32_t)err;
}

static void cr_setvbuf(CPU *c) { (void)c; c->eax = 0; }

/* _strupr(char *s): upper-cases in place and returns s.  Storm uses it on every
 * MPQ name it resolves, so an unbound import here (argc 0) leaks four bytes of
 * guest stack per call and the next epilogue returns into garbage. */
static void cr_strupr(CPU *c)
{
    uint32_t a = arg32(c, 0);
    uint32_t n = a ? guest_clamp(a, 0x100000u) : 0;
    for (uint32_t i = 0; i < n; i++) {
        char *p = (char *)(uintptr_t)guest_host_ptr(a + i);
        if (!*p) break;
        *p = (char)toupper((unsigned char)*p);
    }
    c->eax = a;
}

static void cr_strlwr(CPU *c)
{
    uint32_t a = arg32(c, 0);
    uint32_t n = a ? guest_clamp(a, 0x100000u) : 0;
    for (uint32_t i = 0; i < n; i++) {
        char *p = (char *)(uintptr_t)guest_host_ptr(a + i);
        if (!*p) break;
        *p = (char)tolower((unsigned char)*p);
    }
    c->eax = a;
}

/* strnlen(s, n): length of s, at most n.  The credits path measures a fixed
 * 0x104-byte map path with it; an unbound import returns 0, so the engine
 * treats every path as empty and the map never opens. */
static void cr_strnlen(CPU *c)
{
    uint32_t a = arg32(c, 0), max = arg32(c, 1), n = 0;
    uint32_t lim = a ? guest_clamp(a, max) : 0;
    for (; n < lim; n++) {
        const char *p = (const char *)(uintptr_t)guest_host_ptr(a + n);
        if (!*p) break;
    }
    c->eax = n;
}

/* The character classifiers return a non-zero flag, not the character, and the
 * guest compares against zero - so the exact value does not matter, but it
 * must not be 0 for a matching byte. */
static void cr_isdigit(CPU *c) { c->eax = isdigit((unsigned char)arg32(c, 0)) ? 1 : 0; }
static void cr_isalpha(CPU *c) { c->eax = isalpha((unsigned char)arg32(c, 0)) ? 1 : 0; }
static void cr_isspace(CPU *c) { c->eax = isspace((unsigned char)arg32(c, 0)) ? 1 : 0; }
/* iswspace takes a wide character (an int, not a byte).  The generic stub
 * answers 0, which reads as "this is not whitespace" for every input - a
 * plausible answer, and the wrong one exactly when the character is a space.
 * Reached from game.dll at 0x6F12C8C8 while it parses glue-screen text. */
static void cr_iswspace(CPU *c)
{
    uint32_t ch = arg32(c, 0);
    c->eax = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' ||
              ch == '\f' || ch == '\r') ? 1u : 0u;
}
static void cr_toupper(CPU *c) { c->eax = (uint32_t)toupper((int)(unsigned char)arg32(c, 0)); }
static void cr_tolower(CPU *c) { c->eax = (uint32_t)tolower((int)(unsigned char)arg32(c, 0)); }

/* Numeric conversions must not silently answer 0: the game uses atol on values
 * it just read from a file, and a 0 there turns into a bad index far away. */
static void cr_atol(CPU *c) { c->eax = (uint32_t)(int32_t)strtol(gstr(arg32(c, 0)), NULL, 10); }
/* MSVCR80's rand(), not the host's.  game.dll uses srand/rand as a
 * deterministic key generator, not as a random source: L_6F3325C0 does
 * srand(0x150B) and fills a 20-byte buffer with rand()-derived characters, and
 * L_6F332630/L_6F332A90 decode the file header with exactly that buffer.  The
 * two halves only agree if both see the same sequence, so bionic's rand()
 * (a completely different generator) makes the decoder reject every font file.
 * MSVC's is the classic LCG below; srand(1); rand() == 41. */
static uint32_t g_rand_state = 1;
static void cr_srand(CPU *c)
{
    g_rand_state = arg32(c, 0);
    c->eax = 0;
}
static void cr_rand(CPU *c)
{
    g_rand_state = g_rand_state * 214013u + 2531011u;
    c->eax = (g_rand_state >> 16) & 0x7FFFu;
}
static void cr_strtol(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    uint32_t endp = arg32(c, 1);
    int base = (int)arg32(c, 2);
    char *end = NULL;
    long v = strtol(s, &end, base ? base : 10);
    if (endp && guest_ok(endp, 4)) wr32g(endp, guest_host_va(end));
    c->eax = (uint32_t)(int32_t)v;
}

/* UTF-16 guest string -> host UTF-8.  %S and %ls carry wide strings and the
 * game builds resource paths with them; treating one as narrow reads every
 * other byte as NUL and yields a one-character name. */
static size_t fmt_wide(char *out, size_t cap, uint32_t p)
{
    size_t o = 0;
    if (cap) out[0] = 0;
    if (!p) return 0;
    for (unsigned i = 0; i < 4096; i++) {
        if (!guest_ok(p + i * 2, 2)) break;
        uint32_t ch = rd16g(p + i * 2);
        if (!ch) break;
        char tmp[4];
        size_t n;
        if (ch < 0x80) { tmp[0] = (char)ch; n = 1; }
        else if (ch < 0x800) {
            tmp[0] = (char)(0xC0 | (ch >> 6));
            tmp[1] = (char)(0x80 | (ch & 0x3F));
            n = 2;
        } else {
            tmp[0] = (char)(0xE0 | (ch >> 12));
            tmp[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
            tmp[2] = (char)(0x80 | (ch & 0x3F));
            n = 3;
        }
        if (o + n + 1 >= cap) break;
        memcpy(out + o, tmp, n);
        o += n;
    }
    if (cap) out[o] = 0;
    return o;
}

/* The one formatter behind sprintf / _vsnprintf / vsprintf / _snprintf.
 *
 * The varargs live on the guest stack (or behind a guest va_list) and %s
 * carries a *guest* pointer, so the host vsnprintf cannot be called with the
 * guest's list directly.  Guest memory is mapped 1:1, so only the *position*
 * of each argument has to be walked; the conversion itself is still the
 * host's.  `ap` is the guest address of the first vararg and is advanced as
 * arguments are consumed.
 *
 * Returns the length the whole string needs (snprintf semantics) and always
 * NUL-terminates when cap is non-zero.
 *
 * _vsnprintf used to copy the format string verbatim on the theory that "the
 * boot path only formats literals".  It does not: Storm's SStrPrintf is
 * MSVCR120!_vsnprintf with a va_list, so game.dll's team-colour table ended
 * up looked up under the literal name "%s%02u", the lookup returned NULL and
 * the caller dereferenced it (6F3537FD, `mov ecx, [eax]` with eax == 0). */
static size_t guest_format(char *out, size_t cap, const char *fmt, uint32_t ap)
{
    size_t o = 0;
    if (cap) out[0] = 0;

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { if (o + 1 < cap) out[o] = *p; o++; continue; }
        p++;
        if (*p == '%') { if (o + 1 < cap) out[o] = '%'; o++; continue; }

        char spec[28];
        size_t s = 0;
        int wide = 0, i64 = 0;
        spec[s++] = '%';
        while (*p && strchr("-+ #0", *p) && s < 10) spec[s++] = *p++;
        while (*p && isdigit((unsigned char)*p) && s < 14) spec[s++] = *p++;
        if (*p == '.') {
            spec[s++] = *p++;
            while (*p && isdigit((unsigned char)*p) && s < 18) spec[s++] = *p++;
        }
        /* Length modifiers.  `I64`/`L` take an 8-byte argument; `ll` is left
         * on the 4-byte path it has always used, because every caller that
         * relies on it is formatting a 32-bit value anyway. */
        for (;;) {
            if (*p == 'l') { wide = 1; p++; if (*p == 'l') p++; }
            else if (*p == 'h') { p++; if (*p == 'h') p++; }
            else if (*p == 'L') { i64 = 1; p++; }
            else if (*p == 'I' && p[1] == '6' && p[2] == '4') { i64 = 1; p += 3; }
            else if (*p == 'I' && p[1] == '3' && p[2] == '2') { p += 3; }
            else if (*p == 'z' || *p == 'I') { p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        if (conv == 'S') { conv = 's'; wide = 1; }

        char tmp[1024];
        tmp[0] = 0;
        switch (conv) {
        case 's':
            if (wide) {
                fmt_wide(tmp, sizeof tmp, rd32g(ap));
            } else {
                spec[s] = 's'; spec[s + 1] = 0;
                snprintf(tmp, sizeof tmp, spec, gstr(rd32g(ap)));
            }
            ap += 4;
            break;
        case 'c':
            spec[s] = 'c'; spec[s + 1] = 0;
            snprintf(tmp, sizeof tmp, spec, (int)rd32g(ap));
            ap += 4;
            break;
        case 'd': case 'i':
            spec[s] = 'l'; spec[s + 1] = 'l'; spec[s + 2] = 'd'; spec[s + 3] = 0;
            if (i64) {
                uint64_t v = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
                snprintf(tmp, sizeof tmp, spec, (long long)(int64_t)v);
                ap += 8;
            } else {
                snprintf(tmp, sizeof tmp, spec, (long long)(int32_t)rd32g(ap));
                ap += 4;
            }
            break;
        case 'u': case 'x': case 'X': case 'o':
            spec[s] = 'l'; spec[s + 1] = 'l'; spec[s + 2] = conv; spec[s + 3] = 0;
            if (i64) {
                uint64_t v = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
                snprintf(tmp, sizeof tmp, spec, (unsigned long long)v);
                ap += 8;
            } else {
                snprintf(tmp, sizeof tmp, spec, (unsigned long long)rd32g(ap));
                ap += 4;
            }
            break;
        case 'p':
            snprintf(tmp, sizeof tmp, "%08X", rd32g(ap));
            ap += 4;
            break;
        case 'f': case 'g': case 'e': case 'E': case 'G': {
            uint64_t bits = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
            double d;
            memcpy(&d, &bits, sizeof d);
            ap += 8;
            spec[s] = conv; spec[s + 1] = 0;
            snprintf(tmp, sizeof tmp, spec, d);
            break;
        }
        case 'n':
            ap += 4;
            continue;
        default:
            continue;
        }
        size_t tl = strlen(tmp);
        if (cap) {
            size_t room = (o + tl < cap) ? tl : (o < cap - 1 ? cap - 1 - o : 0);
            memcpy(out + o, tmp, room);
        }
        o += tl;
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
}

/* sprintf(char *dst, const char *fmt, ...).  cdecl, so the varargs start at
 * esp+12: return address, dst, fmt.  Without a real formatter the launcher's
 * own error text is empty and a failure reads as MessageBoxA(""). */
static void cr_sprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0);
    const char *fmt = gstr(arg32(c, 1));
    if (!dst || !fmt[0] || !guest_ok(dst, 1)) { c->eax = 0; return; }

    char out[4096];
    size_t n = guest_format(out, sizeof out, fmt, c->esp + 12);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

static void cr_strrchr(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    int ch = (int)arg32(c, 1);
    const char *p = strrchr(s, ch);
    c->eax = p ? guest_host_va(p) : 0;
}

static void cr_strstr(CPU *c)
{
    const char *hay = gstr(arg32(c, 0)), *needle = gstr(arg32(c, 1));
    if (!hay[0]) { c->eax = 0; return; }
    const char *p = strstr(hay, needle);
    c->eax = p ? guest_host_va(p) : 0;
}

/* strpbrk(s, accept).  Storm uses it to split a path on "\\/:" while it
 * formats a diagnostic (0x1501C28A).  An unimplemented import returned 0,
 * Storm stored that as the "next separator" and then read through it, which
 * is the `signal 11 at 0x21` crash - a NULL result here is not "no match" to
 * the caller, it is a pointer it will dereference. */
static void cr_strpbrk(CPU *c)
{
    const char *s = gstr(arg32(c, 0)), *accept = gstr(arg32(c, 1));
    if (!s[0] || !accept[0]) { c->eax = 0; return; }
    const char *p = strpbrk(s, accept);
    c->eax = p ? guest_host_va(p) : 0;
}

static void cr_strspn(CPU *c)
{
    c->eax = (uint32_t)strspn(gstr(arg32(c, 0)), gstr(arg32(c, 1)));
}

static void cr_strcspn(CPU *c)
{
    c->eax = (uint32_t)strcspn(gstr(arg32(c, 0)), gstr(arg32(c, 1)));
}

/* _malloc_crt/_calloc_crt: the CRT's own heap.  They must really allocate;
 * a null here is a null dereference inside the CRT a few instructions later. */
static void cr_malloc_crt(CPU *c)
{
    uint32_t n = arg32(c, 0);
    c->eax = hle_guest_alloc(n ? n : 1);
}

static void cr_fullpath(CPU *c)
{
    uint32_t buf = arg32(c, 0), path = arg32(c, 1), maxlen = arg32(c, 2);
    char host[512], posix[1024], full[1024];
    win_path(gstr(path), host, sizeof host);
    if (host[0] == '/') snprintf(posix, sizeof posix, "%s", host);
    else {
        char cwd[512];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(posix, sizeof posix, "%s/%s", cwd, host);
    }
    /* Windows semantics: the result is absolute and drive-qualified, and the
     * game cuts it at the last backslash to find its data directory. */
    posix_to_win(posix, full, sizeof full);
#if WC3_DEBUG
    fprintf(stderr, "[path] _fullpath(\"%s\") -> \"%s\" ra=%08X\n", gstr(path), full,
            rd32g(c->esp));
#endif
    size_t len = strlen(full);
    if (!buf || !maxlen || len + 1 > maxlen || !guest_ok(buf, maxlen)) {
        c->eax = 0;
        return;
    }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), full, len + 1);
    c->eax = buf;
}

static void cr_strcpy_s(CPU *c)
{
    uint32_t dst = arg32(c, 0), cap = arg32(c, 1), src = arg32(c, 2);
    const char *s = gstr(src);
    size_t len = strlen(s);
    if (!dst || cap <= len || !guest_ok(dst, (uint32_t)len + 1)) { c->eax = 22; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(dst), s, len + 1);
    c->eax = 0;
}

/* A refused range must not look like a completed copy: the guest checks the
 * return value, not the memory, so a silent skip is a data loss that surfaces
 * far away as "the mesh is empty".  Bounded, so a systematic refusal names its
 * caller in the first few lines instead of flooding the log. */
static void cr_refuse(CPU *c, const char *fn, uint32_t dst, uint32_t src,
                      uint32_t n)
{
    static int reps;
    if (reps >= 8) return;
    reps++;
    fprintf(stderr, "[hle] %s refused dst=%08X src=%08X n=%u ra=%08X\n",
            fn, dst, src, n, rd32g(c->esp));
}

static void cr_memmove(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && src && n && guest_ok(dst, n) && guest_ok(src, n))
        memmove((void *)(uintptr_t)guest_host_ptr(dst), (void *)(uintptr_t)guest_host_ptr(src), n);
    else if (n)
        cr_refuse(c, "memmove", dst, src, n);
    c->eax = dst;
}

static void cr_memcpy(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && src && n && guest_ok(dst, n) && guest_ok(src, n))
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), (void *)(uintptr_t)guest_host_ptr(src), n);
    else if (n)
        cr_refuse(c, "memcpy", dst, src, n);
    c->eax = dst;
}

static void cr_memset(CPU *c)
{
    uint32_t dst = arg32(c, 0), v = arg32(c, 1), n = arg32(c, 2);
    if (dst && n && guest_ok(dst, n)) memset((void *)(uintptr_t)guest_host_ptr(dst), (int)v, n);
    else if (n)
        cr_refuse(c, "memset", dst, 0, n);
    c->eax = dst;
}

static void cr_qsort(CPU *c)
{
    uint32_t base = arg32(c, 0), n = arg32(c, 1), width = arg32(c, 2), cmp = arg32(c, 3);
    if (!base || n < 2 || !width || width > 256 || !guest_ok(base, n * width)) { c->eax = 0; return; }
    /* The comparator is lifted guest code, so every pointer handed to it has to
     * be a *guest* address.  `tmp` used to be a host stack array and the low 32
     * bits of its host address are not mapped in the guest: the comparator read
     * `[arg1]` and died at 0xdd482870.  One 256-byte guest scratch per thread,
     * owned by the CPU struct rather than a host TLS slot. */
    uint32_t tmp_guest = c->hle_tmp_guest;
    if (!tmp_guest) {
        tmp_guest = hle_alloc0(256);
        if (!tmp_guest) { c->eax = 0; return; }
        c->hle_tmp_guest = tmp_guest;
    }
    uint8_t *a = (uint8_t *)(uintptr_t)guest_host_ptr(base);
    uint8_t *tmp = (uint8_t *)(uintptr_t)guest_host_ptr(tmp_guest);
    for (uint32_t i = 1; i < n; i++) {
        memcpy(tmp, a + i * width, width);
        uint32_t j = i;
        while (j > 0) {
            uint32_t saved = c->esp;
            /* cdecl order: the last argument first, the return address last.
             * Pushing the filler first instead handed the comparator
             * (arg2, filler) and it dereferenced 0x7EFFFFF1 as a pointer. */
            push32(c, guest_host_va(a + (j - 1) * width));
            push32(c, tmp_guest);
            push32(c, 0x7EFFFFF1u);      /* return slot; never jumped to */
            dispatch(c, cmp);
            c->esp = saved;
            int32_t r = (int32_t)c->eax;
            if (r <= 0) break;
            memcpy(a + j * width, a + (j - 1) * width, width);
            j--;
        }
        memcpy(a + j * width, tmp, width);
    }
    c->eax = 0;
}

static void cr_atof(CPU *c) { c->eax = 0; c->edx = 0; }
static void cr_strtoul(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    uint32_t endp = arg32(c, 1);
    char *end = NULL;
    unsigned long v = strtoul(s, &end, (int)arg32(c, 2));
    if (endp && guest_ok(endp, 4)) wr32g(endp, guest_host_va(end));
    c->eax = (uint32_t)v;
}
static void cr_atoi(CPU *c) { c->eax = (uint32_t)atoi(gstr(arg32(c, 0))); }

/* _itoa(value, buffer, radix).  The old missing binding returned 0 without
 * touching the caller's buffer; the caller then strcat-ed uninitialized stack
 * over the profile name and corrupted the object the next call walked. */
static void cr_itoa(CPU *c)
{
    int32_t v = (int32_t)arg32(c, 0);
    uint32_t buf = arg32(c, 1);
    int radix = (int)arg32(c, 2);
    char tmp[40];
    if (radix < 2 || radix > 36 || !buf) { c->eax = 0; return; }
    char *p = tmp + sizeof tmp;
    *--p = 0;
    uint32_t mag = v < 0 ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
    do {
        int d = (int)(mag % (uint32_t)radix);
        *--p = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        mag /= (uint32_t)radix;
    } while (mag);
    if (v < 0) *--p = '-';
    size_t n = strlen(p) + 1;
    if (!guest_ok(buf, (uint32_t)n)) { c->eax = 0; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), p, n);
    c->eax = buf;
}

/* _vsnprintf(dst, cap, fmt, va).  The fourth argument is the guest address of
 * the first vararg - which is exactly what a 32-bit va_list *is* - so it can
 * be handed to guest_format() unchanged.  Storm calls this on every formatted
 * string it builds (6856 calls in one boot), so it has to be a real
 * formatter: see guest_format(). */
static void cr_vsnprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0), cap = arg32(c, 1), fmt = arg32(c, 2), va = arg32(c, 3);
    const char *f = gstr(fmt);
    if (!dst || !cap || !f[0]) { c->eax = 0; return; }

    char out[8192];
    size_t n = guest_format(out, sizeof out, f, va);
    uint32_t room = guest_clamp(dst, cap);
    if (room) {
        size_t w = (n < (size_t)room) ? n : (size_t)room - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, w);
        ((char *)(uintptr_t)guest_host_ptr(dst))[w] = 0;
    }
    /* _vsnprintf returns the length the string *needs*, and Storm's caller
     * branches on `ret < size` to decide whether it was truncated. */
    c->eax = (uint32_t)n;
}

static void cr_getmainargs(CPU *c)
{
    uint32_t pargc = arg32(c, 0), pargv = arg32(c, 1), penvp = arg32(c, 2);
    /* The launcher reads its command line through __argv, not only through
     * GetCommandLineA.  Passing just argv[0] makes it ignore switches such as
     * -loadfile, so the map never starts. */
    const char *cl = g_cmdline_str ? gstr(g_cmdline_str) : "";
    const char *rest = cl;
    size_t exe_len = strlen(g_exe_path_win);
    if (*rest == '"') {
        /* Windows quotes an executable path that contains spaces.  Skip the
         * quoted argv[0]; otherwise the launcher's scanner stops at the space
         * in "Warcraft 3" before it reaches any switch. */
        const char *q = strchr(rest + 1, '"');
        rest = q ? q + 1 : rest + strlen(rest);
    } else if (exe_len && !strncmp(rest, g_exe_path_win, exe_len)) {
        rest += exe_len;
    } else {
        const char *sp = strchr(rest, ' ');
        rest = sp ? sp : rest + strlen(rest);
    }
    while (*rest == ' ' || *rest == '\t') rest++;

    char args[1024];
    snprintf(args, sizeof args, "%s", rest);
    char *tok[32];
    int ntok = 0;
    for (char *p = args; *p && ntok < (int)(sizeof tok / sizeof tok[0]); ) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char *start;
        if (*p == '"') {
            start = ++p;
            while (*p && *p != '"') p++;
        } else {
            start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        }
        if (*p) *p++ = 0;
        tok[ntok++] = start;
    }

    uint32_t argv = hle_alloc0((uint32_t)(ntok + 2) * 4);
    /* __argv[0] must be the Windows form too: the launcher derives its data
     * directory by cutting argv[0] at the last backslash, and a POSIX path
     * makes the whole string the "directory" ("/data/.../war3.exe/War3.mpq"). */
    wr32g(argv, hle_guest_strdup(g_exe_path_win));
    for (int i = 0; i < ntok; i++)
        wr32g(argv + (uint32_t)(i + 1) * 4, hle_guest_strdup(tok[i]));
    wr32g(argv + (uint32_t)(ntok + 1) * 4, 0);
    if (pargc && guest_ok(pargc, 4)) wr32g(pargc, (uint32_t)(ntok + 1));
    if (pargv && guest_ok(pargv, 4)) wr32g(pargv, argv);
    if (penvp && guest_ok(penvp, 4)) wr32g(penvp, 0);
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    fprintf(stderr, "[cmdline] __getmainargs: %s (argc=%d)\n", cl, ntok + 1);
    for (int i = 0; i < ntok; i++)
        fprintf(stderr, "[cmdline] argv[%d]=%s\n", i + 1, tok[i]);
#endif
    c->eax = 0;
}

static void cr_time64(CPU *c)
{
    uint32_t p = arg32(c, 0);
    time_t t = time(NULL);
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)t);
        wr32g(p + 4, (uint32_t)((uint64_t)t >> 32));
    }
    c->eax = (uint32_t)t;
    c->edx = (uint32_t)((uint64_t)t >> 32);
}

static void cr_ctime64(CPU *c)
{
    uint32_t p = arg32(c, 0);
    time_t t = 0;
    if (p && guest_ok(p, 8)) t = (time_t)(((uint64_t)rd32g(p + 4) << 32) | rd32g(p));
    else t = time(NULL);
    char buf[32];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%a %b %d %H:%M:%S %Y\n", &tm);
    c->eax = hle_guest_strdup(buf);
}

/* ---- guest threads -------------------------------------------------- */
/*
 * game.dll starts worker threads during GameMain, and the launcher treats a
 * NULL handle as a fatal error, so this cannot stay a stub.  Each guest thread
 * gets its own CPU, stack and TEB from the fixed arenas in host.h and runs the
 * lifted code through the same dispatcher as the main thread.
 */

typedef struct GThread {
    int          used;
    uint32_t     guest_id;
    uint32_t     handle;          /* Win32 thread handle returned by CreateThread */
    uint32_t     teb, stack_base, stack_size;
    uint32_t     start, arg;
    pthread_t    host;
    volatile int running;
    uint32_t     exit_code;
#if WC3_DEBUG && WC3_DEBUG_HLE
    CPU             *cpu;
    volatile uint32_t last_target, last_eip, last_esp, last_ebp;
    volatile uint32_t dispatch_count;
    volatile uint32_t wait_ra, wait_h0, wait_h1;
    volatile int wait_active;
#endif
} GThread;

static GThread g_threads[GUEST_THREAD_MAX];
static pthread_mutex_t g_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_next_thread_id = 0x1000;

/* Thread handles are looked up by the Win32 handle stored in the arena slot.
 * A slot stays reserved after the thread exits (used is never cleared), so the
 * pointer cannot be recycled underneath a waiter. */
static struct GThread *guest_thread_get(uint32_t h)
{
    struct GThread *found = NULL;
    if (!h) return NULL;
    pthread_mutex_lock(&g_thread_lock);
    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        GThread *t = &g_threads[i];
        if (t->used && __atomic_load_n(&t->handle, __ATOMIC_ACQUIRE) == h) {
            found = t;
            break;
        }
    }
    pthread_mutex_unlock(&g_thread_lock);
    return found;
}

static int guest_thread_is_done(struct GThread *t)
{
    if (!t) return 1;
    return !__atomic_load_n(&t->running, __ATOMIC_ACQUIRE);
}

/* WaitForSingleObject on a thread handle.  The handle is signalled when the
 * guest thread returns, so this must actually wait instead of reporting every
 * unknown handle as WAIT_OBJECT_0.  INFINITE is capped like the other waits.
 *
 * The wait used to poll the flag with usleep(1000), which is up to
 * WAIT_CAP_MS worth of syscalls per wait and reports completion up to 1 ms
 * late.  One condition variable broadcast by the exiting thread under the same
 * lock the waiter holds while re-checking wakes it exactly; exits are rare, so
 * a single global wake is cheaper than per-thread plumbing. */
static pthread_mutex_t g_thread_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_thread_wait_cv;
static pthread_once_t  g_thread_wait_once = PTHREAD_ONCE_INIT;
static int             g_thread_wait_mono;

static void thread_wait_init(void)
{
    g_thread_wait_mono = hle_wait_cond_init(&g_thread_wait_cv) > 0;
}

/* Publish the exit and wake every waiter while holding the same lock, so a
 * waiter that already checked the flag cannot miss the transition. */
static void guest_thread_signal_exit(struct GThread *t)
{
    pthread_once(&g_thread_wait_once, thread_wait_init);
    pthread_mutex_lock(&g_thread_wait_lock);
    __atomic_store_n(&t->running, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_thread_wait_cv);
    pthread_mutex_unlock(&g_thread_wait_lock);
}

static int guest_thread_wait(struct GThread *t, int32_t ms)
{
    if (!t) return 1;
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;
    if (guest_thread_is_done(t)) return 1;
    if (ms == 0) return 0;

    pthread_once(&g_thread_wait_once, thread_wait_init);
    struct timespec deadline;
    hle_wait_deadline(g_thread_wait_mono, (uint32_t)ms, &deadline);
    pthread_mutex_lock(&g_thread_wait_lock);
    while (!guest_thread_is_done(t)) {
        if (pthread_cond_timedwait(&g_thread_wait_cv, &g_thread_wait_lock,
                                   &deadline) == ETIMEDOUT)
            break;
    }
    int done = guest_thread_is_done(t);
    pthread_mutex_unlock(&g_thread_wait_lock);
    return done;
}

static void teb_init_local(CPU *c, uint32_t teb, uint32_t stack_base,
                           uint32_t stack_size, uint32_t tid)
{
    memset((void *)(uintptr_t)guest_host_ptr(teb), 0, 0x1000);
    wr32g(teb + 0x00, 0xFFFFFFFFu);              /* SEH chain end */
    wr32g(teb + 0x04, stack_base + stack_size);  /* StackBase */
    wr32g(teb + 0x08, stack_base);               /* StackLimit */
    wr32g(teb + 0x18, teb);                      /* self */
    wr32g(teb + 0x20, 1234);                     /* process id */
    wr32g(teb + 0x24, tid);                      /* thread id */
    wr32g(teb + 0x34, 0);                        /* LastErrorValue */
    c->fs_base = teb;
    c->fs = 0x53;
    c->ds = c->es = c->ss = 0x2B;
    c->cs = 0x23;
}

#if WC3_DEBUG && WC3_DEBUG_HLE
/* Live CPU state is published as plain scalars for the watchdog.  Keeping a
 * global `CPU *` here and dereferencing it from the watchdog thread would
 * break the `restrict` contract of the lifted functions. */

/* Called by the active boot dispatcher for every guest target.  Keep this
 * separate from wc3_dispatch_watch(), whose old-tree probes are far too heavy
 * to run on every dispatch. */
void wc3_watch_dispatch(CPU *c, uint32_t target)
{
    if (g_self_thread) {
        g_self_thread->cpu = c;
        /* A new dispatch means the thread left whatever HLE wait it was in;
         * the next wait will set this again. */
        g_self_thread->wait_active = 0;
        g_self_thread->last_target = target;
        g_self_thread->last_eip = c->eip;
        g_self_thread->last_esp = c->esp;
        g_self_thread->last_ebp = c->ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_wait_active = 0;
        g_main_last_target = target;
        g_main_last_eip = c->eip;
        g_main_last_esp = c->esp;
        g_main_last_ebp = c->ebp;
        g_main_dispatch_count++;
    }
}

static void watch_note_wait(uint32_t ra, uint32_t h0, uint32_t h1, int active)
{
    if (g_self_thread) {
        g_self_thread->wait_ra = ra;
        g_self_thread->wait_h0 = h0;
        g_self_thread->wait_h1 = h1;
        g_self_thread->wait_active = active;
    } else {
        g_main_wait_ra = ra;
        g_main_wait_h0 = h0;
        g_main_wait_h1 = h1;
        g_main_wait_active = active;
    }
}

int wc3_watch_state_get(uint32_t gid, Wc3WatchState *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    out->gid = gid;

    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        GThread *t = &g_threads[i];
        if (!t->used || t->guest_id != gid) continue;
        out->valid = 1;
        out->running = t->running;
        out->exit_code = t->exit_code;
        out->last_target = t->last_target;
        out->last_eip = t->last_eip;
        out->last_esp = t->last_esp;
        out->last_ebp = t->last_ebp;
        out->dispatch_count = t->dispatch_count;
        out->wait_active = t->wait_active;
        out->wait_ra = t->wait_ra;
        out->wait_h0 = t->wait_h0;
        out->wait_h1 = t->wait_h1;
        return 1;
    }

    /* The main guest thread has no GThread slot; boot_probe.c assigns it TEB
     * id 5678 and the watchdog keeps its state in the g_main_* globals. */
    if (gid == 5678u) {
        out->valid = 1;
        out->main_thread = 1;
        out->running = 1;
        out->last_target = g_main_last_target;
        out->last_eip = g_main_last_eip;
        out->last_esp = g_main_last_esp;
        out->last_ebp = g_main_last_ebp;
        out->dispatch_count = g_main_dispatch_count;
        out->wait_active = g_main_wait_active;
        out->wait_ra = g_main_wait_ra;
        out->wait_h0 = g_main_wait_h0;
        out->wait_h1 = g_main_wait_h1;
        return 1;
    }
    return 0;
}

static int hang_watch_enabled(void)
{
    if (getenv("WC3_HANG_WATCH")) return 1;
    const char *dir = getenv("WC3_DATA_DIR");
    char trigger[1200];
    snprintf(trigger, sizeof trigger, "%s/hang_watch_on",
             (dir && *dir) ? dir : ".");
    return access(trigger, F_OK) == 0;
}

/* The last 64 HLE entries are a global ring, so a stall dump shows which host
 * calls the guest made immediately before it stopped dispatching.  This is
 * cheaper than hle_android_report() and does not reset the call counters. */
static void hle_dump_ring(const char *why)
{
    fprintf(stderr, "[hle] ring %s len=%u\n", why, g_ring_len);
    for (unsigned i = 0; i < g_ring_len; i++) {
        unsigned p = (g_ring_pos + HLE_RING - g_ring_len + i) % HLE_RING;
        fprintf(stderr, "[hle]   %s ra=%08X esp=%08X\n",
                g_ring[p].name, g_ring[p].ra, g_ring[p].esp);
    }
}

static void *hang_watch_proc(void *arg)
{
    (void)arg;
    /* 30 minutes at 2 s.  The previous 3-minute window expired before the
     * player reached the save dialog, leaving the hang with no state at all. */
    uint32_t prev_main_n = 0;
    int stalled = 0;
    for (int i = 0; i < 900; i++) {
        usleep(2000000);
        uint32_t mn = __atomic_load_n(&g_main_dispatch_count, __ATOMIC_RELAXED);
        if (mn == prev_main_n) stalled++; else { stalled = 0; prev_main_n = mn; }
        const char *mn_name = hle_describe(g_main_last_target);
        if (stalled == 5 && !g_main_wait_active) {
            fprintf(stderr, "[watch] STALL t=%u n=%u pc=%08X last=%08X(%s) "
                            "esp=%08X ebp=%08X\n",
                    hle_now_ms(), mn, g_main_last_eip, g_main_last_target,
                    mn_name[0] ? mn_name : "-", g_main_last_esp, g_main_last_ebp);
            hle_dump_ring("main stall");
        }
        fprintf(stderr, "[watch] t=%u main last=%08X(%s) pc=%08X eip=%08X esp=%08X "
                        "ebp=%08X n=%u wait=%d ra=%08X h0=%08X h1=%08X stall=%d\n",
                hle_now_ms(), g_main_last_target, mn_name[0] ? mn_name : "-",
                g_main_last_eip,
                g_main_last_eip, g_main_last_esp, g_main_last_ebp, mn,
                g_main_wait_active, g_main_wait_ra, g_main_wait_h0,
                g_main_wait_h1, stalled);
        for (int j = 0; j < GUEST_THREAD_MAX; j++) {
            GThread *t = &g_threads[j];
            if (!t->used) continue;
            const char *tn = hle_describe(t->last_target);
            fprintf(stderr, "[watch] gid=%u run=%d last=%08X(%s) pc=%08X eip=%08X "
                            "esp=%08X ebp=%08X n=%u wait=%d ra=%08X "
                            "h0=%08X h1=%08X\n",
                    t->guest_id, t->running, t->last_target, tn[0] ? tn : "-",
                    t->last_eip,
                    t->last_eip, t->last_esp, t->last_ebp, t->dispatch_count,
                    t->wait_active, t->wait_ra, t->wait_h0, t->wait_h1);
        }
    }
    return NULL;
}

static void hang_watch_start(void)
{
    static int started;
    if (started || !hang_watch_enabled()) return;
    started = 1;
    /* The generated dispatcher only calls wc3_dispatch_watch() when this is
     * set.  Without it the watchdog cannot see a guest EIP at all. */
    g_dispatch_diag = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, hang_watch_proc, NULL) == 0)
        pthread_detach(th);
}
#endif

static void *guest_thread_proc(void *p)
{
    GThread *t = (GThread *)p;
#if WC3_DEBUG
    g_self_thread = t;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    /* Guest threads have no Win32 name, so the profiler would otherwise show
     * every one of them as Thread-8.  Keep the numeric guest id in the name:
     * it survives the 15-byte kernel limit and can be matched with the
     * CreateThread diagnostics when an address alone is ambiguous. */
    char trace_name[16];
    snprintf(trace_name, sizeof trace_name, "wc3-guest-%u", t->guest_id);
    WC3_TRACE_THREAD_NAME(trace_name);
#endif

    CPU c;
    memset(&c, 0, sizeof c);
    /* Lifted functions take `CPU *restrict c`.  Guest memory occupies one
     * host window; the host CPU object must stay outside it, otherwise a guest
     * write could alias the CPU state and the restrict promise would be false.
     * This is a startup invariant, not a hint. */
    if (guest_host_contains(&c)) abort();
    cpu_x87_init_thread(&c);
    c.esp = t->stack_base + t->stack_size - 0x100;
    teb_init_local(&c, t->teb, t->stack_base, t->stack_size, t->guest_id);
#if WC3_DEBUG && WC3_DEBUG_HLE
    t->cpu = &c;
#endif

    /* `call start(arg)`: the argument goes first, then the return address. */
    push32(&c, t->arg);
    push32(&c, 0x7EFFFFF0u);
    dispatch(&c, t->start);
    t->exit_code = c.eax;
    guest_thread_signal_exit(t);
#if WC3_DEBUG && WC3_DEBUG_HLE
    t->cpu = NULL;
#endif
#if WC3_DEBUG
    g_self_thread = NULL;
#endif
    return NULL;
}

/* Shared by CreateThread and _beginthreadex.  Returns a guest handle, or 0 on
 * failure, which is the Win32 failure value for both. */
static uint32_t guest_thread_spawn(uint32_t start, uint32_t arg, uint32_t flags,
                                   uint32_t thrdaddr, const char *who)
{
    (void)flags;   /* CREATE_SUSPENDED is not modelled; the thread starts now */

    GThread *t = NULL;
    pthread_mutex_lock(&g_thread_lock);
    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        if (!g_threads[i].used) {
            t = &g_threads[i];
            memset(t, 0, sizeof *t);
            t->used = 1;
            t->guest_id = g_next_thread_id;
            g_next_thread_id += 4;
            t->teb = GUEST_THREAD_TEB_BASE + (uint32_t)i * 0x1000u;
            t->stack_base = GUEST_THREAD_STACK_BASE +
                            (uint32_t)i * GUEST_THREAD_STACK_SIZE;
            t->stack_size = GUEST_THREAD_STACK_SIZE;
            t->start = start;
            t->arg = arg;
            t->exit_code = 0x103u;   /* STILL_ACTIVE */
            __atomic_store_n(&t->running, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_thread_lock);

    if (!t) {
        fprintf(stderr, "[hle] %s: thread arena exhausted\n", who);
        return 0;
    }
    if (!guest_map(t->teb, 0x1000) ||
        !guest_map(t->stack_base, t->stack_size)) {
        fprintf(stderr, "[hle] %s: cannot map the thread arena\n", who);
        t->used = 0;
        return 0;
    }
    if (pthread_create(&t->host, NULL, guest_thread_proc, t) != 0) {
        fprintf(stderr, "[hle] %s: pthread_create failed\n", who);
        t->used = 0;
        return 0;
    }
    if (thrdaddr && guest_ok(thrdaddr, 4)) wr32g(thrdaddr, t->guest_id);

    uint32_t h = gh_new_sync();
    __atomic_store_n(&t->handle, h, __ATOMIC_RELEASE);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_mark(h, SYNC_TRACE_THREAD, t->guest_id);
    SYNC_TRACE("CreateThread(%s start=%08X arg=%08X) -> h=%08X gid=%u "
               "tid=%lu\n", who, start, arg, h, t->guest_id, SYNC_TID);
#endif
#if WC3_DEBUG
    fprintf(stderr, "[hle] %s(start=%08X arg=%08X) -> h=%08X gid=%u tid=%lu\n",
            who, start, arg, h, t->guest_id, (unsigned long)t->host);
#endif
    return h;
}

static void h_create_thread(CPU *c)
{
    c->eax = guest_thread_spawn(arg32(c, 2), arg32(c, 3), arg32(c, 4),
                                arg32(c, 5), "CreateThread");
}

/* ---- critical sections ---------------------------------------------- */
/*
 * With real worker threads a no-op lock lets them corrupt shared state, so the
 * guest's CRITICAL_SECTION address is mapped to a recursive pthread mutex.
 * The mapping is kept in a side table rather than in the guest's 24 bytes: the
 * guest owns that memory and writing a host pointer into it would break as
 * soon as the CRT initialises the structure itself.
 *
 * CP-3: the table itself lives in cs_table.c — direct-mapped, lock-free on the
 * lookup path, so Enter/Leave no longer take a global lock or scan.
 */
static void h_init_cs(CPU *c) { (void)wc3_cs_get(arg32(c, 0), 1); c->eax = 0; }
static void h_delete_cs(CPU *c)
{
    /* The address keeps its mutex: entries are never removed, so a racing
     * lookup cannot touch freed memory.  Windows only releases the object's
     * resources here; the next InitializeCriticalSection on the same address
     * reuses the (unlocked) mutex. */
    (void)c;
}
static void h_enter_cs(CPU *c)
{
    pthread_mutex_t *m = wc3_cs_get(arg32(c, 0), 1);
    if (m) pthread_mutex_lock(m);
}
static void h_leave_cs(CPU *c)
{
    pthread_mutex_t *m = wc3_cs_get(arg32(c, 0), 0);
    if (m) pthread_mutex_unlock(m);
}

static void cr_beginthreadex(CPU *c)
{
    c->eax = guest_thread_spawn(arg32(c, 2), arg32(c, 3), arg32(c, 4),
                                arg32(c, 5), "_beginthreadex");
}

static void cr_initterm(CPU *c)
{
    uint32_t first = arg32(c, 0), last = arg32(c, 1);
    extern void dispatch(CPU *c, uint32_t target);
#if WC3_DEBUG
    unsigned n = 0;
#endif
    for (uint32_t p = first; p < last; p += 4) {
        uint32_t fn = rd32g(p);
        if (!fn) continue;
        uint32_t saved = c->esp;
        push32(c, 0x7EFFFFF0u);
        dispatch(c, fn);
        c->esp = saved;
#if WC3_DEBUG
        n++;
#endif
    }
#if WC3_DEBUG
    fprintf(stderr, "[hle] _initterm(%08X..%08X): %u initialisers\n", first, last, n);
#endif
    c->eax = 0;
}

static void cr_exit(CPU *c)
{
    fprintf(stderr, "[hle] exit(%d)\n", (int)arg32(c, 0));
    hle_android_report();
    /* The CRT exit is the normal path after the game shuts down.  Paths that
     * call wc3_crash_emit() already include the log in their report. */
    wc3_crash_export_log();
    _exit(0);
}

static void cr_cexit(CPU *c) { (void)c; }

static void cr_xcpt_filter(CPU *c) { c->eax = 1; }
static void cr_amsg_exit(CPU *c)
{
    fprintf(stderr, "[hle] _amsg_exit(%u)\n", arg32(c, 0));
    hle_android_report();
    wc3_crash_export_log();
    _exit(4);
}
static void cr_purecall(CPU *c)
{
    fprintf(stderr, "[hle] _purecall at ra=%08X\n", rd32g(c->esp));
    abort();
}
static void cr_invoke_watson(CPU *c)
{
    fprintf(stderr, "[hle] _invoke_watson at ra=%08X\n", rd32g(c->esp));
    hle_android_report();
    wc3_crash_export_log();
    _exit(5);
}

static void cr_controlfp(CPU *c) { c->eax = 0x0008001Fu; }
static void cr_controlfp_s(CPU *c)
{
    uint32_t cur = arg32(c, 0);
    if (cur && guest_ok(cur, 4)) wr32g(cur, 0x0008001Fu);
    c->eax = 0;
}
static void cr_clearfp(CPU *c) { c->eax = 0; }

/* Pop an x87 value and view it as a host double.  The x87 slot stores the
 * native double directly. */
static double fpop_f64(CPU *c)
{
    return fpop(c);
}

static void cr_cisqrt(CPU *c)
{
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(sqrt(x)));
}
static void cr_cilog10(CPU *c)
{
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(log10(x)));
}
static void cr_cipow(CPU *c)
{
    double y = fpop_f64(c);
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(pow(x, y)));
}
/* _CIfmod is the compiler's internal fmod: both operands come off the x87
 * stack and the result goes back onto it, so a stub that only sets eax leaves
 * ST(0) holding whatever the previous calculation left there - the same
 * failure mode as ceil() at line 3071.  game.dll calls it from 0x6F1BEEBF. */
static void cr_cifmod(CPU *c)
{
    double y = fpop_f64(c);
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(fmod(x, y)));
}
/* _CIatan2 is the compiler's x87 atan2, not a cdecl function: the caller
 * leaves y in ST(1) and x in ST(0), and fpatan replaces them with
 * atan2(ST(1), ST(0)).  Reading stack arguments here returns whatever the
 * caller happened to leave above the return address and leaves the two x87
 * inputs on the stack, which corrupts every later slerp that uses it. */
static void cr_ciatan2(CPU *c)
{
    double x = fpop_f64(c);
    double y = fpop_f64(c);
    fpush(c, x87_from_f64(atan2(y, x)));
}

/* MSVCR80's ordinary math functions take their arguments on the *stack*
 * (cdecl, 8 bytes each) and return the result on the x87 stack, not in eax.
 * The generic stub answers "0 in eax" and leaves ST(0) holding whatever the
 * previous calculation left there, and that is not harmless: game.dll calls
 * ceil() while formatting a movie path, and the garbage it got back made it
 * hand Storm the bare format "%sMovies\%s.mpg" as a file name. */
static double cr_arg_f64(CPU *c, unsigned n)
{
    uint64_t bits = (uint64_t)rd32g(c->esp + 4 + n * 8)
                  | ((uint64_t)rd32g(c->esp + 8 + n * 8) << 32);
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

#define CR_MATH1(fn, expr)                                              \
    static void cr_f64_##fn(CPU *c)                                     \
    {                                                                   \
        double x = cr_arg_f64(c, 0);                                    \
        fpush(c, x87_from_f64(expr));                                   \
    }
#define CR_MATH2(fn, expr)                                              \
    static void cr_f64_##fn(CPU *c)                                     \
    {                                                                   \
        double x = cr_arg_f64(c, 0), y = cr_arg_f64(c, 1);              \
        fpush(c, x87_from_f64(expr));                                   \
    }

CR_MATH1(ceil,  ceil(x))
CR_MATH1(floor, floor(x))
CR_MATH1(fabs,  fabs(x))
CR_MATH1(sqrt,  sqrt(x))
CR_MATH1(sin,   sin(x))
CR_MATH1(cos,   cos(x))
CR_MATH1(tan,   tan(x))
CR_MATH1(asin,  asin(x))
CR_MATH1(acos,  acos(x))
CR_MATH1(atan,  atan(x))
CR_MATH1(exp,   exp(x))
CR_MATH1(log,   log(x))
CR_MATH1(log10, log10(x))
CR_MATH2(pow,   pow(x, y))
CR_MATH2(fmod,  fmod(x, y))
CR_MATH2(atan2, atan2(x, y))

static void cr_ismbblead(CPU *c) { (void)c; c->eax = 0; }

/* --- CRT pieces reached on only a few paths, but reached hard --- */

/* malloc: 13 916 calls in one probe run, every one of them returning 0.  The
 * game's own allocator is the CRT statically linked into game.dll; only a few
 * internal paths import this one, and a null from it becomes a null
 * dereference or a "failed to allocate" dialog immediately. */
static void cr_malloc(CPU *c)
{
    uint32_t n = arg32(c, 0);
    c->eax = hle_guest_alloc(n ? n : 1);
}
static void cr_free(CPU *c) { hle_guest_free(arg32(c, 0)); c->eax = 0; }
static void cr_realloc(CPU *c)
{
    uint32_t old = arg32(c, 0), n = arg32(c, 1);
    if (!old) { c->eax = hle_guest_alloc(n ? n : 1); return; }
    if (!n) { hle_guest_free(old); c->eax = 0; return; }
    /* The heap header sits 8 bytes below the payload, so the old capacity is
     * readable - copying `n` bytes blind would walk off the block. */
    uint32_t oldsz = guest_ok(old - 8, 8) ? rd32g(old - 8) : 0;
    if (oldsz > HLE_HEAP_SIZE) oldsz = 0;
    uint32_t p = hle_guest_alloc(n);
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), (void *)(uintptr_t)guest_host_ptr(old),
                  oldsz < n ? oldsz : n);
    hle_guest_free(old);
    c->eax = p;
}
static void cr_strncpy(CPU *c)
{
    uint32_t d = arg32(c, 0), s = arg32(c, 1), n = arg32(c, 2);
    for (uint32_t i = 0; i < n; i++) {
        if (!guest_ok(d + i, 1)) break;
        uint8_t ch = guest_ok(s + i, 1) ? rd8g(s + i) : 0;
        wr8g(d + i, ch);
        if (!ch) break;
    }
    c->eax = d;
}
static void cr_calloc(CPU *c)
{
    uint32_t n = arg32(c, 0) * arg32(c, 1);
    c->eax = hle_alloc0(n ? n : 1);
}

/* strncmp/_strnicmp: a stub returns 0, i.e. "these strings are equal", which
 * is the worst possible default for a case-insensitive compare - 435 calls in
 * one run were silently reporting every pair of names as identical. */
static void cr_strnicmp(CPU *c)
{
    const char *a = gstr(arg32(c, 0)), *b = gstr(arg32(c, 1));
    int n = (int)arg32(c, 2), r = 0;
    while (n-- > 0) {
        int ca = toupper((unsigned char)*a++), cb = toupper((unsigned char)*b++);
        if (ca != cb) { r = ca - cb; break; }
        if (!ca) break;
    }
    c->eax = (uint32_t)r;
}
static void cr_strncmp(CPU *c)
{
    c->eax = (uint32_t)strncmp(gstr(arg32(c, 0)), gstr(arg32(c, 1)),
                               (size_t)arg32(c, 2));
}

/* _libm_sse2_sqrt_precise: double in xmm0, result in xmm0.  The x87 _CIsqrt
 * above is a different ABI (it pops the FPU stack) and cannot be reused. */
static void cr_sqrt_sse2(CPU *c)
{
    c->xmm[0].f64[0] = sqrt(c->xmm[0].f64[0]);
}

static void cr_tan_sse2(CPU *c)
{
    c->xmm[0].f64[0] = tan(c->xmm[0].f64[0]);
}

/* The rest of the SSE2 libm family.  Same ABI as _libm_sse2_sqrt_precise -
 * argument in xmm0 (xmm1 for the binary ones), result in xmm0 - and they were
 * registered as null stubs, which returns 0.0 where the guest expects a real
 * number.  game.dll asks for pow() while it builds a movie path; with 0.0 back
 * it passed Storm the bare format "%sMovies\%s.mpg" as a file name and then
 * died on the object it got. */
#define CR_SSE2_1(fn, expr)                                             \
    static void cr_##fn##_sse2(CPU *c)                                  \
    {                                                                   \
        double x = c->xmm[0].f64[0];                                    \
        c->xmm[0].f64[0] = (expr);                                      \
    }
#define CR_SSE2_2(fn, expr)                                             \
    static void cr_##fn##_sse2(CPU *c)                                  \
    {                                                                   \
        double x = c->xmm[0].f64[0], y = c->xmm[1].f64[0];              \
        c->xmm[0].f64[0] = (expr);                                      \
    }

CR_SSE2_1(log10, log10(x))
CR_SSE2_1(log,   log(x))
CR_SSE2_1(exp,   exp(x))
CR_SSE2_1(sin,   sin(x))
CR_SSE2_1(cos,   cos(x))
CR_SSE2_1(atan,  atan(x))
CR_SSE2_1(asin,  asin(x))
CR_SSE2_1(acos,  acos(x))
CR_SSE2_2(pow,   pow(x, y))
CR_SSE2_2(atan2, atan2(x, y))

/* vsprintf(dst, fmt, va) - cdecl and unbounded.  Same va_list-as-pointer
 * convention as _vsnprintf above; the old body copied the format string
 * verbatim, which is fine for a diagnostic but wrong for every caller that
 * formats a path. */
static void cr_vsprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0), fmt = arg32(c, 1), va = arg32(c, 2);
    const char *f = gstr(fmt);
    if (!dst || !f[0]) { c->eax = 0; return; }

    char out[8192];
    size_t n = guest_format(out, sizeof out, f, va);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

/* _snprintf(dst, cap, fmt, ...) and _snprintf_s(dst, cap, count, fmt, ...):
 * the same body with the varargs one word further along.  Storm and game.dll
 * both import them and neither was bound, so a call became a null stub that
 * returned 0 and left the destination holding whatever was there - the exact
 * shape of a "the name is a stale format string" failure. */
static void snprintf_common(CPU *c, unsigned argbase, uint32_t dst, uint32_t cap,
                            const char *f)
{
    if (!dst || !cap || !f[0]) { c->eax = 0; return; }
    char out[8192];
    size_t n = guest_format(out, sizeof out, f, c->esp + 4 + argbase * 4);
    uint32_t room = guest_clamp(dst, cap);
    if (room) {
        size_t w = (n < (size_t)room) ? n : (size_t)room - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, w);
        ((char *)(uintptr_t)guest_host_ptr(dst))[w] = 0;
    }
    c->eax = (uint32_t)n;
}

static void cr_snprintf(CPU *c)
{
    snprintf_common(c, 3, arg32(c, 0), arg32(c, 1), gstr(arg32(c, 2)));
}

static void cr_snprintf_s(CPU *c)
{
    snprintf_common(c, 4, arg32(c, 0), arg32(c, 1), gstr(arg32(c, 3)));
}

/* The CRT's logger.  stderr is `__iob_func() + 2 * sizeof(FILE)`, so a null
 * return makes every diagnostic - including _invalid_parameter's own report -
 * dereference 0 and fast-fail through __report_gsfailure.  Hand out a real
 * three-entry array of zeroed FILE structs (MSVCR80's FILE is 32 bytes);
 * vfprintf stays a stub, so nothing is written, but nothing dies either. */
static void cr_iob_func(CPU *c)
{
    static uint32_t iob;
    if (!iob) {
        iob = hle_alloc0(3 * 32);
        if (iob) {
            pthread_mutex_lock(&g_cr_file_lock);
            g_cr_file[0] = stdin;
            g_cr_file[1] = stdout;
            g_cr_file[2] = stderr;
            pthread_mutex_unlock(&g_cr_file_lock);
            for (uint32_t i = 0; i < 3; i++) {
                wr32g(iob + i * 32, CR_FILE_MAGIC);
                wr32g(iob + i * 32 + 4, i);
            }
        }
    }
    c->eax = iob;
}

static void cr_strerror(CPU *c)
{
    static uint32_t msg;
    if (!msg) {
        msg = hle_alloc0(32);
        if (msg) strcpy((char *)(uintptr_t)guest_host_ptr(msg), "error");
    }
    c->eax = msg;
}

/* The game is trying to *tell us* something when it calls this.  The varargs
 * cannot be formatted without the guest's va_list, but the literal text of the
 * format string is usually the whole message. */
static void cr_vfprintf(CPU *c)
{
    const char *fmt = gstr(arg32(c, 1));
#if WC3_DEBUG
    fprintf(stderr, "[crt] vfprintf: %s", fmt);
#endif
    c->eax = (uint32_t)strlen(fmt);
}

static void h_get_std_handle(CPU *c)
{
    c->eax = 0x00000010u + arg32(c, 0) * 4u;   /* pseudo-handles, nonzero */
}
static void h_get_file_type(CPU *c) { (void)c; c->eax = 1; }   /* FILE_TYPE_DISK */

/* The main window's procedure is what turns a queued WM_LBUTTONDOWN into a
 * menu selection.  The class registration carries it, so remember it here;
 * CreateWindowExA below remembers the handle the game will pass back to
 * GetMessage/PeekMessage/DispatchMessage. */
static uint32_t g_wndproc;
/* The Android input thread reads the target while the guest thread creates,
 * activates or destroys windows, so the handles it reads are volatile. */
static volatile uint32_t g_main_hwnd;
static uint32_t g_main_userdata;
/* The guest only has fake handles.  Track the ones it explicitly activates or
 * focuses so GetActiveWindow/GetFocus can answer with the same value instead
 * of a hard-coded handle that never matches g_main_hwnd. */
static volatile uint32_t g_active_hwnd, g_focus_hwnd;
/* Main-window handle that already received the activation/focus a real first
 * click implies.  Tracked per handle because a campaign mission creates a
 * replacement top-level window; the first native input posted to that window
 * must carry WM_ACTIVATEAPP/WM_ACTIVATE/WM_SETFOCUS ahead of the mouse
 * messages. */
static volatile uint32_t g_input_activated_hwnd;

/* Win32 dispatches a message to the procedure registered by the window's
 * class, not to one global procedure.  The engine registers "Warcraft III"
 * for the game window and "BlizPlay" for the campaign movie window; the movie
 * graph is created from BlizPlay's WM_CREATE and torn down from its
 * WM_DESTROY.  Keep the small class and window tables the guest actually
 * uses.  The main window stays on g_wndproc so the existing input path is
 * unchanged. */
#define HLE_CLASS_MAX  16
#define HLE_WINDOW_MAX 32

typedef struct {
    char name[64];
    uint32_t proc;
} HleClassEntry;

typedef struct {
    uint32_t hwnd;
    uint32_t proc;
    uint32_t userdata;
} HleWindowEntry;

static HleClassEntry g_classes[HLE_CLASS_MAX];
static int g_class_count;
static HleWindowEntry g_windows[HLE_WINDOW_MAX];
static int g_window_count;
/* Name of the game's top-level window class.  The engine destroys and
 * re-creates that window when a campaign mission starts, and the new window
 * must take over g_main_hwnd; otherwise GetForegroundWindow/GetActiveWindow
 * keep reporting the old handle and the rebuilt window procedure cannot find
 * its UI object through GWL_USERDATA. */
static char g_main_class[64];
/* Set once the first top-level window exists.  A later main-class window must
 * still receive WM_CREATE even when the old main was destroyed first; only the
 * very first window uses the legacy "no WM_CREATE" path. */
static int g_main_seen;
/* The Android input thread resolves its target through hle_window_proc()
 * while a guest thread binds or unbinds the movie window.  The critical
 * sections copy or scan a few words and never call into the guest. */
static pthread_mutex_t g_window_lock = PTHREAD_MUTEX_INITIALIZER;

static void hle_class_add(const char *name, uint32_t proc)
{
    if (!name || !name[0] || !proc) return;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_class_count; i++) {
        if (strcasecmp(g_classes[i].name, name) == 0) {
            g_classes[i].proc = proc;
            pthread_mutex_unlock(&g_window_lock);
            return;
        }
    }
    if (g_class_count < HLE_CLASS_MAX) {
        snprintf(g_classes[g_class_count].name,
                 sizeof g_classes[g_class_count].name, "%s", name);
        g_classes[g_class_count].proc = proc;
        g_class_count++;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static uint32_t hle_class_proc(const char *name)
{
    if (!name || !name[0]) return 0;
    uint32_t proc = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_class_count; i++) {
        if (strcasecmp(g_classes[i].name, name) == 0) {
            proc = g_classes[i].proc;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return proc;
}

static void hle_window_bind(uint32_t hwnd, uint32_t proc, uint32_t userdata)
{
    if (!hwnd || !proc) return;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            g_windows[i].proc = proc;
            g_windows[i].userdata = userdata;
            pthread_mutex_unlock(&g_window_lock);
            return;
        }
    }
    if (g_window_count < HLE_WINDOW_MAX) {
        g_windows[g_window_count].hwnd = hwnd;
        g_windows[g_window_count].proc = proc;
        g_windows[g_window_count].userdata = userdata;
        g_window_count++;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static uint32_t hle_window_proc(uint32_t hwnd)
{
    uint32_t proc = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            proc = g_windows[i].proc;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return proc;
}

/* GWL_USERDATA belongs to the window, not to the process.  The engine
 * re-creates its top-level window when a campaign mission starts and the new
 * window procedure stores a different UI object in that slot; a single global
 * slot leaves every message on the rebuilt window without its object. */
static int hle_window_userdata(uint32_t hwnd, uint32_t *value)
{
    int found = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            if (value) *value = g_windows[i].userdata;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return found;
}

static int hle_window_set_userdata(uint32_t hwnd, uint32_t value,
                                   uint32_t *old)
{
    int found = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            if (old) *old = g_windows[i].userdata;
            g_windows[i].userdata = value;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return found;
}

static void hle_window_unbind(uint32_t hwnd)
{
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd != hwnd) continue;
        g_windows[i] = g_windows[--g_window_count];
        break;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static void h_register_class_ex(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 48)) {
        const char *name = gstr(rd32g(p + 40));
        g_wndproc = rd32g(p + 8);
        hle_class_add(name, g_wndproc);
#if WC3_DEBUG
        fprintf(stderr, "[ui] RegisterClassExA(\"%s\") wndproc=%08X\n",
                name, g_wndproc);
#endif
    } else {
        fprintf(stderr, "[ui] RegisterClassExA(%08X): bad pointer\n", p);
    }
    c->eax = 0x0000C001u;
}

/* _strdup: a stub returns 0, and the caller then walks a null string. */
static void cr_strdup(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    size_t n = strlen(s) + 1;
    uint32_t p = hle_guest_alloc((uint32_t)n);
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), s, n);
    c->eax = p;
}

/* Toolhelp process enumeration (L_6F01B5F0): the game walks the process list
 * looking for another instance of itself.  Returning INVALID_HANDLE_VALUE ends
 * the walk at once - but the *arg count* is what matters here.  An unknown
 * import is registered with argc 0, so hle_call pops 4 bytes instead of 12 and
 * esp drifts 8 bytes lower on every call; one run ended with esp=2FFFFFFC,
 * i.e. below the whole guest stack.  Bind the arity, not just the answer. */
static void h_toolhelp_snapshot(CPU *c) { (void)c; c->eax = 0xFFFFFFFFu; }
static void h_process32_next(CPU *c) { (void)c; c->eax = 0; }

/* GetWindowInfo(HWND, PWINDOWINFO): WINDOWINFO is 60 bytes and the game reads
 * it straight back, so leaving it untouched hands it stack garbage. */
static void h_get_window_info(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 60)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 60);
        wr32g(p + 0, 60);        /* cbSize */
        wr32g(p + 36, 0x04CF0000u); /* dwStyle: WS_OVERLAPPEDWINDOW-ish */
        wr32g(p + 40, 0x00000100u); /* dwExStyle: WS_EX_WINDOWEDGE */
    }
    c->eax = 1;
}

/* SHGetFolderPathA(hwnd, csidl, hToken, dwFlags, pszPath): five arguments, and
 * the arity is the point - see the toolhelp note above.  Failing cleanly lets
 * the game fall back to its own directory. */
static void h_sh_get_folder_path(CPU *c)
{
    uint32_t buf = arg32(c, 4);
    if (buf && guest_ok(buf, 260)) wr8g(buf, 0);
    c->eax = 0x80004005u;        /* E_FAIL */
}

/* strchr: a stub returns NULL, i.e. "this character is not in the string",
 * which silently changes the control flow of every parser that uses it. */
static void cr_strchr(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    const char *p = strchr(s, (int)(arg32(c, 1) & 0xFFu));
    c->eax = p ? guest_host_va(p) : 0;
}

/* sscanf.  The game parses config and data text with it, so "return 0 and write
 * nothing" is not survivable - and an unbound import is also a stack imbalance,
 * because argc comes from the decorated name and an undecorated one gets 0.
 * Handles the subset that appears in practice: %d %i %u %x %s %c %f %lf, with
 * field widths, the `h` modifier, and `*` suppression. */
static void cr_sscanf(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    const char *f = gstr(arg32(c, 1));
    unsigned ai = 2, got = 0;
    char *end;

    while (*f) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*s)) s++;
            f++;
            continue;
        }
        if (*f != '%') { if (*s != *f) break; s++; f++; continue; }
        f++;
        if (*f == '%') { if (*s != '%') break; s++; f++; continue; }
        int suppress = 0;
        if (*f == '*') { suppress = 1; f++; }
        unsigned width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10u + (unsigned)(*f++ - '0');
        int lng = 0, shrt = 0;
        if (*f == 'l') { lng = 1; f++; }
        else if (*f == 'h') { shrt = 1; f++; }
        char conv = *f ? *f++ : 0;
        (void)lng;
        if (conv != 'c') while (isspace((unsigned char)*s)) s++;
        if (!*s) break;

        uint32_t p = suppress ? 0 : arg32(c, ai);
        if (conv == 's') {
            char tmp[256];
            unsigned n = 0;
            while (*s && !isspace((unsigned char)*s) && (!width || n < width)) {
                if (n + 1 < sizeof tmp) tmp[n] = *s;
                n++; s++;
            }
            unsigned k = n < sizeof tmp - 1 ? n : sizeof tmp - 1;
            tmp[k] = 0;
            if (!suppress && guest_ok(p, k + 1)) memcpy((void *)(uintptr_t)guest_host_ptr(p), tmp, k + 1);
        } else if (conv == 'c') {
            if (!suppress && guest_ok(p, 1)) wr8g(p, (uint8_t)*s);
            s++;
        } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X') {
            long v = (conv == 'x' || conv == 'X') ? strtol(s, &end, 16)
                   : (conv == 'i') ? strtol(s, &end, 0)
                                   : strtol(s, &end, 10);
            if (end == s) break;
            s = end;
            if (!suppress) {
                if (shrt) { if (guest_ok(p, 2)) wr16g(p, (uint16_t)v); }
                else if (guest_ok(p, 4)) wr32g(p, (uint32_t)v);
            }
        } else if (conv == 'f' || conv == 'e' || conv == 'g') {
            double d = strtod(s, &end);
            if (end == s) break;
            s = end;
            if (!suppress) {
                if (lng) {
                    if (guest_ok(p, 8)) {
                        memcpy((void *)(uintptr_t)guest_host_ptr(p), &d, 8);
                    }
                } else {
                    float fv = (float)d;
                    if (guest_ok(p, 4)) memcpy((void *)(uintptr_t)guest_host_ptr(p), &fv, 4);
                }
            }
        } else {
            break;
        }
        if (!suppress) { ai++; got++; }
    }
    c->eax = got;
}

/* WS2_32 imports are ordinal-only, so they cannot be matched by name.  The one
 * that matters here is 115 = WSAStartup(0x0202, &WSADATA): the CRT calls it
 * from L_6F79F440 with a 0x190-byte stack buffer and checks the cookie at
 * [esp+0x190] on the way out.  A stub registered with argc == 0 leaves esp 8
 * bytes high, so the cookie read lands on the wrong slot and the epilogue
 * fast-fails through __report_gsfailure - which looks exactly like a stack
 * smash in the caller. */
/* The byte-order helpers are ordinary functions, not socket calls, so they can
 * be answered exactly.  9 = htons is reached from L_6F0A2590 in game.dll,
 * which fills a sockaddr_in: it writes 2 (AF_INET) to +0, calls htons(port) and
 * stores the 16-bit result at +2.  With argc 0 the four bytes of argument stay
 * on the guest stack and the epilogue returns into garbage. */
static void h_htons(CPU *c) { uint32_t v = arg32(c, 0) & 0xFFFFu;
                              c->eax = ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu); }
static void h_ntohs(CPU *c) { h_htons(c); }
static void h_htonl(CPU *c) { uint32_t v = arg32(c, 0);
                              c->eax = (v << 24) | ((v & 0xFF00u) << 8) |
                                       ((v >> 8) & 0xFF00u) | (v >> 24); }
static void h_ntohl(CPU *c) { h_htonl(c); }

static void h_wsa_startup(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 0x190)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 0x190);
        wr16g(p + 0, 0x0202);      /* wVersion     */
        wr16g(p + 2, 0x0202);      /* wHighVersion */
    }
    c->eax = 0;
}

/* ------------------------------------------------------------------ */
/* USER32 / GDI32 / ADVAPI32 / SHELL32 / others                        */
/* ------------------------------------------------------------------ */

static void u_message_box(CPU *c)
{
    const uint32_t text_ptr = arg32(c, 1);
    const uint32_t caption_ptr = arg32(c, 2);
    const uint32_t type = arg32(c, 3);
    char message[1024];
    char caption[256];

    copy_guest_text(text_ptr, message, sizeof message);
    copy_guest_text(caption_ptr, caption, sizeof caption);
    wc3_crash_note_message_box(message, caption, type,
                               guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#if WC3_DEBUG
    fprintf(stderr, "[ui] MessageBoxA(hwnd=%08X, text=%08X \"%s\", caption=%08X \"%s\", type=%u) ra=%08X\n",
            arg32(c, 0), text_ptr, gstr(text_ptr), caption_ptr, gstr(caption_ptr),
            type, rd32g(c->esp));
    /* A pointer that is valid but whose first byte is 0 usually means the
     * producer wrote nothing; dump the head so an empty message can be told
     * apart from a message built somewhere else. */
    if (text_ptr && guest_ok(text_ptr, 32)) {
        fprintf(stderr, "[ui]   text bytes:");
        for (int i = 0; i < 32; i++)
            fprintf(stderr, " %02X", rd8g(text_ptr + (uint32_t)i));
        fprintf(stderr, "\n");
    }
    /* The caller chain is the only way to tell which check failed: the text
     * buffer is empty, so the message itself names nothing. */
    {
        uint32_t ebp = c->ebp;
        fprintf(stderr, "[ui]   callers:");
        for (int i = 0; i < 12 && ebp && guest_ok(ebp, 8); i++) {
            uint32_t ret = rd32g(ebp + 4), next = rd32g(ebp);
            if (!ret || ret < 0x00400000u) break;
            fprintf(stderr, " %08X", ret);
            if (next <= ebp) break;
            ebp = next;
        }
        fprintf(stderr, "\n");
    }
    uint32_t sp = c->esp + 4;
    /* The two globals the fatal path decides on: 0x6FCD52F4 caches "which
     * archive index is usable" (-1 = none) and 0x6FD3C650 is the per-archive
     * flag array it is derived from. */
    fprintf(stderr, "[ui]   archive-pick: cache=%08X flags=%08X %08X\n",
            rd32g(0x6FCD52F4u), rd32g(0x6FD3C650u), rd32g(0x6FD3C654u));
    /* The body of the message is a global, not the caller's buffer: 6F08B3B0
     * copies [0x6FD3D3E0] into the caption slot, so an empty `text` above only
     * means the caller passed nothing.  Read the global too before concluding
     * the message is lost. */
    fprintf(stderr, "[ui]   text global [6FD3D3E0]=%08X \"%s\"\n",
            rd32g(0x6FD3D3E0u), gstr(rd32g(0x6FD3D3E0u)));
    /* The last 48 dispatches are the only record of *how* the check failed. */
    fprintf(stderr, "[ui]   last dispatches:");
    for (unsigned i = 0; i < 48 && i < g_disp_len; i++) {
        unsigned p = (g_disp_pos + 64 - g_disp_len + i) % 64;
        fprintf(stderr, " %08X", g_disp_ring[p]);
    }
    fprintf(stderr, "\n");
    if (guest_ok(sp, 4 * 24)) {
        fprintf(stderr, "[ui]   stack:");
        for (int i = 0; i < 24; i++) {
            uint32_t v = rd32g(sp + (uint32_t)i * 4);
            fprintf(stderr, " %08X", v);
        }
        fprintf(stderr, "\n");
    }
#endif
    c->eax = 1;   /* IDOK */
}

/* The launcher's error text is a STRINGTABLE entry, so without this every
 * failure reads as MessageBoxA("") and the actual complaint is invisible. */
static void u_load_string(CPU *c)
{
    uint32_t hmod = arg32(c, 0), id = arg32(c, 1);
    uint32_t buf = arg32(c, 2), n = arg32(c, 3);
    char tmp[1024];
    int len = 0;
    HleMod *m = mod_by_base(hmod);
    if (m && m->img) len = pe_string_resource((const pe_image *)m->img, id, tmp, sizeof tmp);

    if (buf && n > 0 && guest_ok(buf, n)) {
        size_t k = (size_t)len < (size_t)n - 1 ? (size_t)len : (size_t)n - 1;
        if (k) memcpy((void *)(uintptr_t)guest_host_ptr(buf), tmp, k);
        ((char *)(uintptr_t)guest_host_ptr(buf))[k] = 0;
    }
#if WC3_DEBUG
    fprintf(stderr, "[ui] LoadStringA(%08X, %u) -> %d \"%s\"\n",
            hmod, id, len, len ? tmp : "");
#endif
    c->eax = len;
}

/* wsprintfA is USER32's variadic sprintf: cdecl, no destination size, and the
 * same format language as the CRT for every conversion the game uses.  It
 * shares guest_format() so a width or zero-pad specifier is honoured - the old
 * body stripped "-+ #0" and reformatted with a bare "%d", which turned
 * "TeamColor%02u" into "TeamColor7" and made every generated resource name
 * miss its lookup. */
static void u_wsprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0);
    const char *f = gstr(arg32(c, 1));
    if (!dst || !guest_ok(dst, 1) || !f[0]) { c->eax = 0; return; }

    char out[2048];
    size_t n = guest_format(out, sizeof out, f, c->esp + 12);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

static void u_register_class(CPU *c)
{
    uint32_t p = arg32(c, 0);
    uint32_t proc = (p && guest_ok(p, 40)) ? rd32g(p + 4) : 0;
    const char *name = (p && guest_ok(p, 40)) ? gstr(rd32g(p + 36)) : "";
#if WC3_DEBUG
    fprintf(stderr, "[ui] RegisterClassA(\"%s\") wndproc=%08X\n", name, proc);
#endif
    hle_class_add(name, proc);
    if (proc && (!g_wndproc || strstr(name, "Warcraft")))
        g_wndproc = proc;
    c->eax = 1;
}

/* ---- window messages ----------------------------------------------------
 * The engine takes clicks from its window procedure, not from polling
 * GetKeyState: a run with touch input shows GetCursorPos() being polled but
 * no GetKeyState() calls at all.  Touch therefore has to become real
 * WM_LBUTTONDOWN/WM_LBUTTONUP messages.  The queue is small and shared with
 * the input thread, so every operation takes g_uq_lock. */
#define UMSG_MAX 64
#define WM_ACTIVATE    0x0006u
#define WM_SETFOCUS    0x0007u
#define WM_ACTIVATEAPP 0x001Cu
#define WM_KEYDOWN     0x0100u
#define WM_KEYUP       0x0101u
#define WM_CHAR        0x0102u
#define WM_SYSKEYDOWN  0x0104u
#define WM_SYSKEYUP    0x0105u
#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u
#define WM_MBUTTONDOWN 0x0207u
#define WM_MBUTTONUP   0x0208u
#define WM_MOUSEWHEEL  0x020Au

/* The game calls ImmGetContext() from inside the window procedure when a
 * click focuses one of its edit fields.  Arm this for the duration of a left
 * button press: if ImmGetContext arrives, the click was a text field and the
 * soft keyboard stays up; otherwise the click was a button and it hides. */
static volatile int g_ime_click_pending;
/* Host-side session bit: set when we request a show, cleared when we request
 * a hide.  Platform visible=false must not clear it: the callback can be
 * missed after a Back dismissal, and a delayed false can arrive while the IME
 * is still usable.  Leaving it set at worst causes one redundant hide on the
 * next non-text click; clearing it early can leave the IME on screen after a
 * button click. */
static volatile int g_ime_shown;
/* The window rect the renderer asked for.  SetWindowPos is the call that sets
 * it, and GetClientRect/GetWindowRect must agree with it or the game sizes its
 * back buffer from a rectangle it did not choose.  The message dispatcher also
 * needs the client size to hit-test the active edit field. */
static int32_t  g_win_x, g_win_y;
static uint32_t g_win_w = 800, g_win_h = 600;

/* Defined next to the virtual mouse below; the dispatcher needs them earlier. */
static volatile int32_t g_mouse_x = 400, g_mouse_y = 300;
/* g_mouse_down is the logical left-button alias of g_mouse_buttons bit 0;
 * g_mouse_dispatched_down is set only while the guest handles a real
 * WM_LBUTTONDOWN.  Single definitions: the dispatcher below needs them
 * declared here, the virtual-mouse helpers are further down. */
static volatile int g_mouse_down, g_mouse_dispatched_down;
/* bit 0=left, bit 1=middle, bit 2=right.  g_mouse_down stays the left-button
 * alias used by the one-finger path and the wait hook. */
static volatile int g_mouse_buttons;
/* Updated only when WM_KEYDOWN/WM_KEYUP is dispatched, never at enqueue. */
static HleKeyState g_key_state;
/* The game can ask for the IME context just after DispatchMessage returns,
 * not inside the window procedure.  Remember when the last click happened so
 * ImmGetContext can still recognise it as a text-field focus. */
static volatile uint32_t g_ime_click_ms;
/* One show request per new left click.  A click number is enough here: the
 * visibility hint can lie, but the click stream cannot. */
static volatile uint32_t g_ime_click_seq;
static volatile uint32_t g_ime_focus_seq;
static volatile int g_ime_hide_pending;
/* Last CEditBox that asked for the IME.  The guest calls ImmGetContext when a
 * field gains focus, not when an already-focused field is tapped again, so the
 * dispatcher keeps this pointer to recognise a repeat tap against the field's
 * current CLayoutFrame.  The pointer survives a keyboard hide because hiding
 * does not blur the guest control; every use validates the exact CEditBox
 * vtable, the click-path style bit and the current rectangle first. */
static volatile uint32_t g_ime_field;
/* ImmAssociateContext(hwnd, NULL) is the guest's own "this window has no IME
 * context" signal.  CEditBox::OnKillFocus (0x6F103900) sends it before
 * CControl::SetFocus installs the next control, and CEditBox's destructor
 * sends it when the field goes away.  It is the exact opposite of the focus
 * acquisition reported through ImmGetContext, so a later acquisition must
 * open the keyboard even when it happens to repeat the same field and the
 * same last click (the Enter-opened in-game chat does exactly that).  The
 * marker survives until a field is actually shown. */
static volatile int g_ime_blurred;
/* Field whose OnSetFocus just associated an IME context through
 * ImmAssociateContext(hwnd, himc != 0).  The guest always follows that call
 * with the OnClick ImmGetContext, but the click that first opened the field
 * may be long gone; this marker proves the acquisition is new and must win
 * over the duplicate-click suppression.  A new button press, a blur, or a
 * completed show clears it. */
static volatile uint32_t g_ime_associate_field;
/* Deferred fallback for a tap inside g_ime_field when ImmGetContext does not
 * arrive for that click sequence. */
static volatile int g_ime_reopen_pending;
static volatile uint32_t g_ime_reopen_seq;
static volatile uint32_t g_ime_reopen_field;

typedef struct {
    uint32_t hwnd, msg, wp, lp, time;
    int32_t x, y;
} UMsg;

static UMsg g_uq[UMSG_MAX];
static int g_uq_head, g_uq_count;
static pthread_mutex_t g_uq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_uq_cond = PTHREAD_COND_INITIALIZER;
/* The pump waits on CLOCK_MONOTONIC: a wall-clock step must not turn the
 * idle wait into a spin (step back) or into a long sleep (step forward).
 * pthread_condattr_setclock is not available on every host, so a failed call
 * keeps the default clock and the wait falls back to CLOCK_REALTIME. */
static pthread_once_t g_uq_once = PTHREAD_ONCE_INIT;
static int g_uq_monotonic;

static void uq_init_cond(void)
{
    pthread_condattr_t attr;

    if (pthread_condattr_init(&attr) != 0) return;
    g_uq_monotonic = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0;
    pthread_cond_init(&g_uq_cond, &attr);
    pthread_condattr_destroy(&attr);
}

static void uq_cond_ready(void)
{
    pthread_once(&g_uq_once, uq_init_cond);
}
/* Monotonic user-input epoch.  It advances in the same g_uq_lock critical
 * section that queues a command-starting input, so a deferred click that
 * checks it under the same lock has a strict order against that input.
 * Unsigned wrap is harmless: consumers only compare for inequality. */
static uint32_t g_input_epoch;
/* 256-bit set of keys whose down transition was already reported.  A held
 * key that auto-repeats must not keep cancelling a deferred click; the bit is
 * cleared on key-up and by hle_android_release_all(). */
static uint32_t g_key_down_bits[8];
/* GetMessageA blocks, as it does on Windows.  The Mss32 mixer timer is pumped
 * from the same guest thread, so the wait loop calls this hook between slices;
 * the winmm module installs it. */
static void (*g_msg_wait_tick)(CPU *c);
/* Milliseconds until the next timer this thread owns is due (0 = due now,
 * UINT32_MAX = none).  Mss32 installs it so the pump sleeps until the 50 ms
 * mixer tick instead of re-checking every 10 ms. */
static uint32_t (*g_msg_wait_slice)(CPU *c);

void hle_android_set_message_wait_tick(void (*fn)(CPU *c))
{
    g_msg_wait_tick = fn;
}

void hle_android_set_message_wait_slice(uint32_t (*fn)(CPU *c))
{
    g_msg_wait_slice = fn;
}

/* Remove one queued message by ring index.  The caller holds g_uq_lock. */
static void u_msg_remove_locked(int index)
{
    if (index < 0 || index >= g_uq_count) return;
    for (int i = index; i < g_uq_count - 1; i++) {
        g_uq[(g_uq_head + i) % UMSG_MAX] =
            g_uq[(g_uq_head + i + 1) % UMSG_MAX];
    }
    g_uq_count--;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Debug probe: publish the HLE's own message ring next to the guest ring.
 * Never called with g_uq_lock held. */
static void u_probe_queue(const char *why)
{
    if (!wc3_hle_direct_touch_probe_active())
        return;

    UMsg copy[8];
    int head;
    int count;
    int n;

    pthread_mutex_lock(&g_uq_lock);
    head = g_uq_head;
    count = g_uq_count;
    n = count > (int)(sizeof copy / sizeof copy[0])
            ? (int)(sizeof copy / sizeof copy[0]) : count;
    for (int i = 0; i < n; i++)
        copy[i] = g_uq[(head + i) % UMSG_MAX];
    pthread_mutex_unlock(&g_uq_lock);

    wc3_hle_direct_touch_tracef("probe native-q %s head=%d count=%d",
                                why, head, count);
    for (int i = 0; i < n; i++)
        wc3_hle_direct_touch_tracef(
            "probe native-q[%d] msg=%04X hwnd=%08X wp=%08X lp=%08X",
            i, copy[i].msg, copy[i].hwnd, copy[i].wp, copy[i].lp);
}
#define U_PROBE_QUEUE(why) u_probe_queue(why)
#endif

/* Result of one queue push.  Only the debug probe distinguishes the cases;
 * callers that post a pair of messages ignore the result. */
enum {
    U_MSG_PUSHED = 0,
    U_MSG_COALESCED = 1,
    U_MSG_DROPPED = 2
};

/* Queue body.  The caller holds g_uq_lock.  Coalescing and eviction belong to
 * the queue itself so the epoch-checked click post below reuses exactly the
 * same ordering as an ordinary post. */
static int u_msg_push_locked(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp)
{
    uq_cond_ready();
    int32_t x = (int16_t)(lp & 0xFFFF);
    int32_t y = (int16_t)((lp >> 16) & 0xFFFF);
    int dropped = 0;
    /* Coalesce only a move that is still at the tail.  Replacing an earlier
     * move could jump it over a click and make the wndproc see the button
     * press at the wrong position. */
    if (msg == WM_MOUSEMOVE && g_uq_count > 0) {
        UMsg *tail = &g_uq[(g_uq_head + g_uq_count - 1) % UMSG_MAX];
        if (tail->msg == WM_MOUSEMOVE && tail->hwnd == hwnd) {
            tail->wp = wp;
            tail->lp = lp;
            tail->x = x;
            tail->y = y;
            tail->time = hle_now_ms();
            return U_MSG_COALESCED;
        }
    }
    if (g_uq_count == UMSG_MAX) {
        /* A move burst must not evict a button transition.  Losing a move is
         * harmless because the next move or the button message carries the
         * position; losing WM_LBUTTONUP leaves the native minimap/camera drag
         * latched.  Drop the oldest move, and only fall back to the oldest
         * message when the queue holds no move at all. */
        int victim = -1;
        for (int i = 0; i < g_uq_count; i++) {
            if (g_uq[(g_uq_head + i) % UMSG_MAX].msg == WM_MOUSEMOVE) {
                victim = i;
                break;
            }
        }
        dropped = 1;
        u_msg_remove_locked(victim >= 0 ? victim : 0);
    }
    UMsg *m = &g_uq[(g_uq_head + g_uq_count) % UMSG_MAX];
    m->hwnd = hwnd;
    m->msg = msg;
    m->wp = wp;
    m->lp = lp;
    m->time = hle_now_ms();
    m->x = x;
    m->y = y;
    g_uq_count++;
    pthread_cond_broadcast(&g_uq_cond);
    return dropped ? U_MSG_DROPPED : U_MSG_PUSHED;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Never called with g_uq_lock held. */
static void u_msg_probe_post(int status, uint32_t msg, uint32_t lp)
{
    switch (status) {
    case U_MSG_COALESCED:
        U_PROBE_QUEUE("post-move-coalesced");
        wc3_hle_direct_touch_probe_mark("uq-post-move-coalesced", msg, lp);
        break;
    case U_MSG_DROPPED:
        U_PROBE_QUEUE("post-dropped");
        wc3_hle_direct_touch_probe_mark("uq-post-dropped", msg, lp);
        break;
    default:
        U_PROBE_QUEUE("post");
        wc3_hle_direct_touch_probe_mark("uq-post", msg, lp);
        break;
    }
}
#define U_MSG_PROBE_POST(status, msg, lp) u_msg_probe_post(status, msg, lp)
#else
#define U_MSG_PROBE_POST(status, msg, lp) ((void)0)
#endif

static void u_msg_post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
    pthread_mutex_lock(&g_uq_lock);
    const int status = u_msg_push_locked(hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(status, msg, lp);
}

/* User input post.  When new_input is set, the input epoch advances in the
 * same critical section as the queue push.  A deferred click that checks the
 * epoch under this lock therefore either wins before the input or loses after
 * it; there is no gap between "epoch changed" and "message queued". */
static void u_msg_post_input(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp, int new_input)
{
    pthread_mutex_lock(&g_uq_lock);
    if (new_input)
        __atomic_add_fetch(&g_input_epoch, 1u, __ATOMIC_RELEASE);
    const int status = u_msg_push_locked(hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(status, msg, lp);
}

uint32_t hle_android_input_epoch(void)
{
    return __atomic_load_n(&g_input_epoch, __ATOMIC_ACQUIRE);
}

void hle_android_input_epoch_bump(void)
{
    pthread_mutex_lock(&g_uq_lock);
    __atomic_add_fetch(&g_input_epoch, 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_uq_lock);
}

/* PUBLIC: post a Win32 message into the guest queue.  The DirectShow movie
 * bridge runs its completion callback on the Java UI thread and uses this
 * entry point; u_msg_post already owns the queue lock and is safe there. */
void hle_android_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                              uint32_t lp)
{
    u_msg_post(hwnd, msg, wp, lp);
}

/* Native Input Gateway state.  The guest refreshes its hot control only in
 * the idle GetCursorPos pass, so every native press is armed here and
 * published from that pass after its move was dispatched.  One action shape
 * serves the camera triplet and the universal press; mutual exclusion is
 * enforced when arming, so a single slot is enough. */
typedef enum {
    WC3_PENDING_NONE = 0,
    WC3_PENDING_CAMERA,
    WC3_PENDING_PRESS
} Wc3PendingKind;

/* Maximum sequence: DOWN + UP, or the camera triplet with its LEFT UP cleanup. */
#define WC3_PENDING_MSG_MAX 4

typedef struct {
    Wc3PendingKind kind;
    int button;             /* -1 for the camera triplet */
    uint32_t hwnd;
    uint32_t lp;
    uint32_t msg[WC3_PENDING_MSG_MAX];
    uint32_t wp[WC3_PENDING_MSG_MAX];
    uint32_t raise_mask;    /* logical button bits raised at flush time */
    int count;
    int raise_index;        /* raise_mask is set before posting msg[raise_index] */
    int move_dispatched;    /* WM_MOUSEMOVE ran through the guest wndproc */
    int move_ready;         /* guest had an idle GetCursorPos pass after it */
    pthread_t thread;
    int thread_valid;
} Wc3PendingAction;

static pthread_mutex_t g_pending_lock = PTHREAD_MUTEX_INITIALIZER;
/* Native Input Gateway.  There is no synchronous press path: every press is
 * published from the guest's idle GetCursorPos pass, after the move has been
 * dispatched.  This is the architectural reason a stale hot control or a
 * live CDragScrollManager+0xA0 can never swallow the first press of a gesture.
 * No flag, no caller decision, no exceptional path. */
static Wc3PendingAction g_pending_action;

static void pending_clear_locked(Wc3PendingAction *a)
{
    memset(a, 0, sizeof *a);
    a->kind = WC3_PENDING_NONE;
    a->button = -1;
}

static int pending_cancel_locked(Wc3PendingAction *a)
{
    const int was = a->kind != WC3_PENDING_NONE;
    if (was) pending_clear_locked(a);
    return was;
}

/* The gateway owns exactly one pending sequence.  Arming a new one replaces
 * the old (a new gesture supersedes the previous), and cancelling is atomic. */
static int pending_cancel_active(void)
{
    int was;
    pthread_mutex_lock(&g_pending_lock);
    was = pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (was)
        wc3_hle_direct_touch_tracef("probe native-down-cancel");
#endif
    return was;
}

static int pending_active(void)
{
    int active;
    pthread_mutex_lock(&g_pending_lock);
    active = g_pending_action.kind != WC3_PENDING_NONE;
    pthread_mutex_unlock(&g_pending_lock);
    return active;
}

/* An armed press that is still waiting for its hover pass is not in the
 * queue yet.  It must not close the applied-input barrier, or a modal loop
 * without GetCursorPos would never read the matching pointer release and
 * could never publish the press. */
static int pending_ready(void)
{
    int ready;
    pthread_mutex_lock(&g_pending_lock);
    ready = g_pending_action.kind != WC3_PENDING_NONE &&
            g_pending_action.move_ready;
    pthread_mutex_unlock(&g_pending_lock);
    return ready;
}

/* A release that resolved to a native UI click arms its DOWN at release
 * time.  The direct-touch pump uses this query to know whether that DOWN is
 * still waiting for the idle hover pass or has already been published; a
 * camera triplet is a different owner and is not a press. */
int hle_android_mouse_press_pending(void)
{
    int pending;
    pthread_mutex_lock(&g_pending_lock);
    pending = g_pending_action.kind == WC3_PENDING_PRESS;
    pthread_mutex_unlock(&g_pending_lock);
    return pending;
}

/* A move posted by this thread replaces the pending sequence position.  A move
 * from another input path (the legacy overlay) must not drag it away from the
 * direct-touch point. */
static void pending_note_move_post(uint32_t lp)
{
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        g_pending_action.thread_valid &&
        pthread_equal(pthread_self(), g_pending_action.thread)) {
        g_pending_action.lp = lp;
        g_pending_action.move_dispatched = 0;
        g_pending_action.move_ready = 0;
    }
    pthread_mutex_unlock(&g_pending_lock);
}

/* Called after the guest window procedure returns from WM_MOUSEMOVE.  This
 * only records that the move ran: readiness belongs to the following idle
 * GetCursorPos pass, where the guest has actually refreshed its hot control.
 * A message-pump fallback must not publish the press before that pass. */
static void pending_note_move_dispatched(uint32_t lp)
{
    int dispatched = 0;
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        lp == g_pending_action.lp) {
        g_pending_action.move_dispatched = 1;
        dispatched = 1;
    }
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (dispatched)
        wc3_hle_direct_touch_tracef("probe native-down-move lp=%08X", lp);
#else
    (void)dispatched;
#endif
}

static void pending_arm_locked(Wc3PendingAction *a, Wc3PendingKind kind,
                               int button, uint32_t hwnd, uint32_t lp,
                               const uint32_t *msgs, const uint32_t *wps,
                               int count, uint32_t raise_mask, int raise_index)
{
    pending_clear_locked(a);
    a->kind = kind;
    a->button = button;
    a->hwnd = hwnd;
    a->lp = lp;
    a->count = count;
    a->raise_mask = raise_mask;
    a->raise_index = raise_index;
    for (int i = 0; i < count; i++) {
        a->msg[i] = msgs[i];
        a->wp[i] = wps[i];
    }
    a->thread = pthread_self();
    a->thread_valid = 1;
}

/* Take and clear the armed sequence.  require_ready gates the idle pass;
 * require_thread keeps a GetCursorPos on another guest thread from posting a
 * press before the owning thread refreshed its hover. */
static int pending_take_locked(Wc3PendingAction *a, int button,
                               int require_ready, int require_thread,
                               Wc3PendingAction *out)
{
    if (a->kind == WC3_PENDING_NONE) return 0;
    if (button >= 0 && button != a->button) return 0;
    if (require_ready && !a->move_ready) return 0;
    if (require_thread &&
        !(a->thread_valid && pthread_equal(pthread_self(), a->thread)))
        return 0;
    *out = *a;
    pending_clear_locked(a);
    return 1;
}

static void pending_post(const Wc3PendingAction *a)
{
    for (int i = 0; i < a->count; i++) {
        /* Raise the logical button at post time, exactly like mouse_button_ex:
         * a poll between this post and the guest's dispatch of the DOWN must
         * observe a held button. */
        if (i == a->raise_index) g_mouse_buttons |= a->raise_mask;
        if (a->msg[i] == WM_LBUTTONDOWN) g_mouse_down = 1;
        u_msg_post(a->hwnd, a->msg[i], a->wp[i], a->lp);
    }
}

/* The guest polls the cursor in its idle pass before refreshing its hot
 * control.  Publishing the sequence here puts every button message behind
 * that refresh, so the first press of a gesture is never hit-tested against a
 * control from the previous contact.  GetCursorPos is the normal call site;
 * the direct-touch pump also calls this as a fallback because modal loops
 * (building placement) can stop polling the cursor entirely.  Without the
 * fallback an armed press would block the service forever. */
int hle_android_mouse_flush_pending_ready(void)
{
    Wc3PendingAction taken;
    memset(&taken, 0, sizeof taken);
    pthread_mutex_lock(&g_pending_lock);
    const int have = pending_take_locked(&g_pending_action, -1, 1, 1, &taken);
    pthread_mutex_unlock(&g_pending_lock);
    if (!have) return 0;

    pending_post(&taken);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (taken.kind == WC3_PENDING_CAMERA) {
        wc3_hle_direct_touch_tracef(
            "probe camera-start-flush at=%d,%d lp=%08X",
            (int)(int16_t)(taken.lp & 0xFFFF),
            (int)(int16_t)((taken.lp >> 16) & 0xFFFF), taken.lp);
    } else {
        wc3_hle_direct_touch_tracef(
            "probe barrier-flush msg=%04X at=%d,%d lp=%08X",
            taken.msg[0], (int)(int16_t)(taken.lp & 0xFFFF),
            (int)(int16_t)((taken.lp >> 16) & 0xFFFF), taken.lp);
    }
#endif
    return 1;
}

/* Queue lookup with g_uq_lock already held.  GetMessageA needs the atomic
 * "try then wait" pair, so the lock stays in the caller. */
static int u_msg_take_locked(uint32_t out, uint32_t hwnd_filter, uint32_t lo,
                             uint32_t hi, int remove)
{
    if (!out) return 0;
    int found = -1;
    for (int i = 0; i < g_uq_count; i++) {
        UMsg *m = &g_uq[(g_uq_head + i) % UMSG_MAX];
        if (hwnd_filter && m->hwnd != hwnd_filter) continue;
        if ((lo || hi) && (m->msg < lo || m->msg > hi)) continue;
        found = i;
        break;
    }
    if (found < 0) return 0;

    UMsg m = g_uq[(g_uq_head + found) % UMSG_MAX];
    if (remove) u_msg_remove_locked(found);

    wr32g(out + 0, m.hwnd);
    wr32g(out + 4, m.msg);
    wr32g(out + 8, m.wp);
    wr32g(out + 12, m.lp);
    wr32g(out + 16, m.time);
    wr32g(out + 20, (uint32_t)m.x);
    wr32g(out + 24, (uint32_t)m.y);
    return 1;
}

static int u_msg_take(uint32_t out, uint32_t hwnd_filter, uint32_t lo,
                      uint32_t hi, int remove)
{
    if (!out) return 0;
    pthread_mutex_lock(&g_uq_lock);
    int found = u_msg_take_locked(out, hwnd_filter, lo, hi, remove);
    pthread_mutex_unlock(&g_uq_lock);
    return found;
}

static uint32_t u_call_guest(CPU *c, uint32_t fn, int argc, const uint32_t *args);

static void u_create_window(CPU *c)
{
    uint32_t hwnd = 0x00020000u + (g_fake_next += 4);
    uint32_t param = arg32(c, 11);
    uint32_t class_ptr = arg32(c, 1);
    const char *class_name = gstr(class_ptr);
    uint32_t class_proc = hle_class_proc(class_name);
#if WC3_DEBUG
    fprintf(stderr, "[ui] CreateWindowExA(\"%s\", \"%s\", lp=%08X) -> %08X\n",
            class_name, gstr(arg32(c, 2)), param, hwnd);
#endif
    const int first_main = !g_main_seen;
    /* The engine re-creates its top-level "Warcraft III" window when a
     * campaign mission starts.  That window is the new input target and owns a
     * new UI object in GWL_USERDATA.  Treat a second window of the recorded
     * main class as the replacement main window; "BlizPlay" has a different
     * class and stays a normal secondary window. */
    const int new_main = !first_main && class_name && class_name[0] &&
        g_main_class[0] && strcasecmp(class_name, g_main_class) == 0 &&
        class_proc && (!g_wndproc || class_proc == g_wndproc);
    int main_window = first_main || new_main;
    uint32_t old_main = g_main_hwnd;
    uint32_t old_userdata = g_main_userdata;
    uint32_t old_active = g_active_hwnd;
    uint32_t old_focus = g_focus_hwnd;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (new_main)
        fprintf(stderr, "[ui] main window replaced %08X -> %08X class=\"%s\"\n",
                old_main, hwnd, class_name);
#endif

    if (main_window) {
        g_main_hwnd = hwnd;
        g_main_userdata = param;
        if (first_main) {
            snprintf(g_main_class, sizeof g_main_class, "%s", class_name);
            g_main_seen = 1;
        } else {
            /* The replacement main window takes over host input now: its
             * procedure receives WM_CREATE below, and anything queued during
             * creation must already target the new window rather than the
             * old main or the movie window. */
            g_active_hwnd = hwnd;
            g_focus_hwnd = hwnd;
        }
        if (class_proc)
            hle_window_bind(hwnd, class_proc, first_main ? param : 0);
    } else if (class_proc) {
        hle_window_bind(hwnd, class_proc, 0);
    }

    if (!first_main && class_proc) {
        /* The campaign movie is a top-level "BlizPlay" window.  Its WM_CREATE
         * builds the DirectShow graph and calls Run; the matching WM_DESTROY
         * (sent by DestroyWindow below) is what lets the movie pump return.
         * The replacement main window also needs WM_CREATE: that is where its
         * procedure stores the new UI object as GWL_USERDATA.  Deliver the real
         * Win32 notification with a real CREATESTRUCTA. */
        uint32_t cs = hle_guest_alloc(48);
        if (!cs) {
            /* Without CREATESTRUCTA the movie window cannot build its graph,
             * and its pump would block forever on an empty queue.  Fail the
             * creation instead of returning a half-built window. */
            hle_window_unbind(hwnd);
            if (main_window) {
                g_main_hwnd = old_main;
                g_main_userdata = old_userdata;
                g_active_hwnd = old_active;
                g_focus_hwnd = old_focus;
            }
            c->eax = 0;
            return;
        }
        memset((void *)(uintptr_t)guest_host_ptr(cs), 0, 48);
        wr32g(cs + 0, param);            /* lpCreateParams */
        wr32g(cs + 4, arg32(c, 10));     /* hInstance */
        wr32g(cs + 8, arg32(c, 9));      /* hMenu */
        wr32g(cs + 12, arg32(c, 8));     /* hwndParent */
        wr32g(cs + 16, arg32(c, 7));     /* cy */
        wr32g(cs + 20, arg32(c, 6));     /* cx */
        wr32g(cs + 24, arg32(c, 5));     /* y */
        wr32g(cs + 28, arg32(c, 4));     /* x */
        wr32g(cs + 32, arg32(c, 3));     /* style */
        wr32g(cs + 36, arg32(c, 2));     /* lpszName */
        wr32g(cs + 40, class_ptr);       /* lpszClass */
        wr32g(cs + 44, arg32(c, 0));     /* dwExStyle */
        uint32_t args[4] = { hwnd, 1u /* WM_CREATE */, 0u, cs };
        int32_t r = (int32_t)u_call_guest(c, class_proc, 4, args);
        hle_guest_free(cs);
        if (r == -1) {
            /* The window procedure rejected the window. */
            hle_window_unbind(hwnd);
            if (main_window) {
                g_main_hwnd = old_main;
                g_main_userdata = old_userdata;
                g_active_hwnd = old_active;
                g_focus_hwnd = old_focus;
            }
            c->eax = 0;
            return;
        }
    }
    if (new_main) {
        /* Real USER32 starts GWL_USERDATA at zero and WM_CREATE stores the
         * object from CREATESTRUCT.lpCreateParams.  If this procedure does not
         * do that, fall back to the creation parameter so the rebuilt window
         * still has the UI object its message handler expects. */
        uint32_t ud = 0;
        if (hle_window_userdata(hwnd, &ud) && !ud) {
            hle_window_set_userdata(hwnd, param, NULL);
            g_main_userdata = param;
#if WC3_DEBUG && WC3_DEBUG_INPUT
            fprintf(stderr, "[ui] main window %08X had no GWL_USERDATA; using lp=%08X\n",
                    hwnd, param);
#endif
        }
    }
    if (new_main && old_main && old_main != hwnd) {
        /* The replacement is live.  The old top-level window is no longer the
         * input target; drop its binding so a later DestroyWindow on it keeps
         * the pre-existing "no WM_DESTROY for the game window" behaviour. */
        hle_window_unbind(old_main);
    }
    c->eax = hwnd;
}

/* Call a guest function from an HLE import, preserving the caller's CPU
 * state.  The return slot is a sentinel: dispatch() returns control here, it
 * is never jumped to. */
static uint32_t u_call_guest(CPU *c, uint32_t fn, int argc, const uint32_t *args)
{
    uint32_t sbx = c->ebx, ssi = c->esi, sdi = c->edi, sbp = c->ebp;
    uint32_t sesp = c->esp;
    for (int i = argc - 1; i >= 0; i--) push32(c, args[i]);
    push32(c, 0x7EFFFFF6u);
    dispatch(c, fn);
    uint32_t r = c->eax;
    c->ebx = sbx;
    c->esi = ssi;
    c->edi = sdi;
    c->ebp = sbp;
    c->esp = sesp;
    return r;
}

/* Same contract as u_call_guest(), exported for the direct-touch executor
 * that lives in its own translation unit.  The caller must be at the message
 * pump boundary and must set ecx immediately before a __thiscall. */
uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args)
{
    return u_call_guest(c, fn, argc, args);
}

/* The game writes its preference store only when the options dialog is
 * applied or when it exits through its own quit path.  Android can pause or
 * finish the activity without either path, so the host asks for one save at
 * the next message-pump boundary.  The guest is already inside this thread
 * when the request is serviced; u_call_guest keeps the nested call from
 * corrupting the outer import's stack. */
static volatile int g_settings_save_requested;

/* Defined in the registry HLE module.  The save writes all 79 preference
 * values, so bracket it and let the registry rewrite the file once. */
void wc3_hle_registry_begin_batch(void);
void wc3_hle_registry_end_batch(void);

void wc3_android_request_settings_save(void)
{
    g_settings_save_requested = 1;
}

/* The producer has already published a direct-touch event.  Wake a blocking
 * GetMessageA so the next iteration reaches the service before the idle
 * timeout; the queue remains the source of truth, so a lost broadcast is only
 * an extra ten milliseconds of latency, not a lost event. */
void wc3_android_request_direct_touch(void)
{
    uq_cond_ready();
    pthread_mutex_lock(&g_uq_lock);
    pthread_cond_broadcast(&g_uq_cond);
    pthread_mutex_unlock(&g_uq_lock);
}

static void service_settings_save(CPU *c)
{
    if (!g_settings_save_requested) return;

    /* The activity can be paused before the guest has loaded its preference
     * store.  Saving then would write a fresh default map over the player's
     * file.  The game loads the store before it registers its window class,
     * so g_wndproc is a safe "preferences are live" boundary. */
    if (!g_wndproc) return;

    /* game.dll 1.27, image base 0x6f000000.  CPreferencesWar3::Get() returns
     * the in-memory preference map; CPreferencesWar3::Save(0x50) walks every
     * known value and writes it through Storm/ADVAPI32.  Keep the addresses
     * here rather than in the host: this is the same pinned game image the
     * rest of the legacy path already targets. */
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_edx = c->edx;
    const uint32_t prefs = u_call_guest(c, 0x6f040ed0u, 0, NULL);
    if (prefs) {
        uint32_t all = 0x50u;
        c->ecx = prefs;
        wc3_hle_registry_begin_batch();
        (void)u_call_guest(c, 0x6f042620u, 1, &all);
        wc3_hle_registry_end_batch();
        g_settings_save_requested = 0;
#if WC3_DEBUG
        fprintf(stderr, "[settings] saved in-memory preferences via game.dll\n");
#endif
    }
    c->ecx = saved_ecx;
    c->edx = saved_edx;
}

static void keyboard_service(void);
static int  keyboard_field_contains(uint32_t field, int x, int y);
static int  keyboard_field_valid(uint32_t field);
static void keyboard_show_field(uint32_t field);

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6 reports one pump per frame, but the two pump entry points differ in
 * exactly the way that can cap a frame: u_get_message() waits on the queue
 * with a timeout when it is empty, u_peek_message() returns at once.  Counted
 * apart so the wait is visible instead of hidden in the combined number. */
static unsigned long long g_pump_get_calls, g_pump_peek_calls;
#endif

static void u_get_message(CPU *c)
{
    uint32_t out = arg32(c, 0);
    uint32_t hwnd = arg32(c, 1), lo = arg32(c, 2), hi = arg32(c, 3);
    uq_cond_ready();
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_pump_get_calls++;
#endif
    WC3_TRACE_SCOPE("wc3.msg.get");
    if (!out) { c->eax = 0xFFFFFFFFu; return; }

    for (;;) {
        service_settings_save(c);
        wc3_hle_direct_touch_service(c, g_win_w, g_win_h);
        keyboard_service();

        int got;
        pthread_mutex_lock(&g_uq_lock);
        got = u_msg_take_locked(out, hwnd, lo, hi, 1);
        if (!got && (wc3_direct_touch_pending() == 0 ||
                     !wc3_hle_direct_touch_can_service())) {
            /* Real GetMessage blocks until a message arrives.  The movie
             * window's own pump depends on that: a zero return means WM_QUIT,
             * and returning it for an empty queue made the pump exit before
             * the graph had played a frame.  Host input and the movie
             * completion wake the wait immediately through g_uq_cond.
             *
             * The slice is the time to the next timer this thread owns (the
             * Mss32 mixer ticks every 50 ms), capped at 100 ms as a liveness
             * net for services that have no timer.  A timer that is already
             * due ticks at once instead of sleeping. */
            uint32_t slice = g_msg_wait_slice ? g_msg_wait_slice(c) : 100u;
            if (slice != 0u) {
                struct timespec ts;
                if (slice > 100u) slice = 100u;
                clock_gettime(g_uq_monotonic ? CLOCK_MONOTONIC
                                             : CLOCK_REALTIME, &ts);
                ts.tv_sec += (time_t)(slice / 1000u);
                ts.tv_nsec += (long)(slice % 1000u) * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&g_uq_cond, &g_uq_lock, &ts);
            }
        }
        pthread_mutex_unlock(&g_uq_lock);

        if (got) {
            c->eax = rd32g(out + 4) == 0x0012u ? 0 : 1;   /* WM_QUIT */
#if WC3_DEBUG && WC3_DEBUG_INPUT
            U_PROBE_QUEUE("take");
            if (out && guest_ok(out, 28))
                wc3_hle_direct_touch_probe_mark("uq-take", rd32g(out + 4),
                                                rd32g(out + 12));
#endif
#if WC3_DEBUG
            {
                static unsigned n;
                if (n++ < 16)
                    fprintf(stderr, "[input] GetMessage -> %04X hwnd=%08X at %d,%d\n",
                            rd32g(out + 4), hwnd,
                            (int)(int16_t)(rd32g(out + 12) & 0xFFFF),
                            (int)(int16_t)((rd32g(out + 12) >> 16) & 0xFFFF));
            }
#endif
            return;
        }
        if (g_msg_wait_tick) g_msg_wait_tick(c);
    }
}

static void u_peek_message(CPU *c)
{
    uint32_t out = arg32(c, 0);
    uint32_t hwnd = arg32(c, 1), lo = arg32(c, 2), hi = arg32(c, 3);
    int remove = (arg32(c, 4) & 1) != 0;             /* PM_REMOVE */
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_pump_peek_calls++;
#endif
    WC3_TRACE_SCOPE("wc3.msg.peek");
    service_settings_save(c);
    wc3_hle_direct_touch_service(c, g_win_w, g_win_h);
    keyboard_service();
    c->eax = (uint32_t)u_msg_take(out, hwnd, lo, hi, remove);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (c->eax && remove && out && guest_ok(out, 28)) {
        U_PROBE_QUEUE("take");
        wc3_hle_direct_touch_probe_mark("uq-take", rd32g(out + 4),
                                        rd32g(out + 12));
    }
#endif
#if WC3_DEBUG
    {
        static unsigned n;
        if (!c->eax && n++ < 12)
            fprintf(stderr, "[input] PeekMessage call hwnd=%08X range=%u..%u remove=%d empty\n",
                    hwnd, lo, hi, remove);
        else if (c->eax)
            fprintf(stderr, "[input] PeekMessage -> %04X hwnd=%08X at %d,%d\n",
                    rd32g(out + 4), hwnd,
                    (int)(int16_t)(rd32g(out + 12) & 0xFFFF),
                    (int)(int16_t)((rd32g(out + 12) >> 16) & 0xFFFF));
    }
#endif
}

static void u_dispatch_message(CPU *c)
{
    uint32_t p = arg32(c, 0);
    WC3_TRACE_SCOPE("wc3.msg.dispatch");
    if (!p || !guest_ok(p, 28) || !g_wndproc) { c->eax = 0; return; }

    uint32_t hwnd = rd32g(p), msg = rd32g(p + 4);
    uint32_t wp = rd32g(p + 8), lp = rd32g(p + 12);
    uint32_t click_seq = 0;

    /* Only the messages this HLE itself produces are dispatched.  Injecting
     * the game's own posted messages here changed startup behaviour, so the
     * queue is deliberately mouse, key, activation/focus, soft-keyboard chars,
     * the synthetic movie click and the DirectShow completion notification
     * only. */
    if (msg != WM_MOUSEMOVE && msg != WM_LBUTTONDOWN && msg != WM_LBUTTONUP &&
        msg != WM_RBUTTONDOWN && msg != WM_RBUTTONUP &&
        msg != WM_MBUTTONDOWN && msg != WM_MBUTTONUP && msg != WM_MOUSEWHEEL &&
        msg != WM_KEYDOWN && msg != WM_KEYUP &&
        msg != WM_SYSKEYDOWN && msg != WM_SYSKEYUP && msg != WM_CHAR &&
        msg != WM_ACTIVATE && msg != WM_ACTIVATEAPP && msg != WM_SETFOCUS &&
        msg != 0x8001u /* WMU_CALL: DirectShow graph notification */) {
        c->eax = 0;
        return;
    }
    if (!hwnd) {
        hwnd = g_main_hwnd;
        /* The engine may destroy the old top-level window before it creates
         * the replacement.  There is no window to dispatch an input message
         * to in that gap; drop it instead of calling g_wndproc with hwnd 0. */
        if (!hwnd) { c->eax = 0; return; }
    }

    /* The movie is a separate top-level "BlizPlay" window with its own
     * window procedure.  Its WMU_CALL handler reads the DirectShow event and
     * posts the 0x202 that destroys the window; the main game procedure must
     * not receive either message.  A message addressed to any other window
     * that has already been destroyed is dropped, as USER32 drops messages
     * for invalid windows: the shared queue can still hold a tap or a graph
     * notification that lost the race with DestroyWindow. */
    uint32_t wndproc = hle_window_proc(hwnd);
    if (!wndproc) {
        if (hwnd != g_main_hwnd) {
            c->eax = 0;
            return;
        }
        wndproc = g_wndproc;
    }

    /* The button and key state belongs to the message being dispatched, not
     * to the moment the finger was queued.  A tap can enqueue DOWN and UP in
     * the same game tick; if UP clears the state at enqueue time, the window
     * procedure sees the button already released while handling DOWN and
     * GetKeyState(VK_LBUTTON) returns 0.  Switching here makes the state the
     * guest observes match the message it is handling. */
    if (msg == WM_LBUTTONDOWN) {
        g_mouse_buttons |= 0x1;
        g_mouse_down = 1;
        g_mouse_dispatched_down = 1;
        g_ime_click_pending = 1;
        g_ime_click_ms = hle_now_ms();
        click_seq = ++g_ime_click_seq;
        g_ime_hide_pending = 0;
        g_ime_associate_field = 0;

        /* The guest asks IMM for a context when a field gains focus.  Tapping
         * the same field again after the platform dismissed the IME does not
         * change focus, so it may never call ImmGetContext.  Remember a tap
         * inside the last field's current layout rectangle; if the window
         * procedure does not claim the click, show that field again below. */
        g_ime_reopen_pending = 0;
        const int click_x = (int)(int16_t)(lp & 0xFFFF);
        const int click_y = (int)(int16_t)((lp >> 16) & 0xFFFF);
        if (g_ime_field &&
            keyboard_field_contains(g_ime_field, click_x, click_y)) {
            g_ime_reopen_pending = 1;
            g_ime_reopen_seq = click_seq;
            g_ime_reopen_field = g_ime_field;
        }
    } else if (msg == WM_LBUTTONUP) {
        g_mouse_buttons &= ~0x1;
        g_mouse_down = 0;
        g_mouse_dispatched_down = 0;
    } else if (msg == WM_MBUTTONDOWN) {
        g_mouse_buttons |= 0x2;
    } else if (msg == WM_MBUTTONUP) {
        g_mouse_buttons &= ~0x2;
    } else if (msg == WM_RBUTTONDOWN) {
        g_mouse_buttons |= 0x4;
    } else if (msg == WM_RBUTTONUP) {
        g_mouse_buttons &= ~0x4;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN ||
        msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        int key_down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        hle_key_state_set_message(&g_key_state, (int)wp, lp, key_down);
        /* TranslateMessage produces WM_CHAR for printable key presses.  The
         * guest never sees the HLE's WM_KEYDOWN unless it goes through this
         * dispatcher, so generate the character here, after the key state is
         * current.  Without this the overlay's 1..8 buttons are hotkeys only
         * and cannot type into a focused edit field. */
        if (key_down) {
            uint16_t ch = hle_key_char_for_state(&g_key_state, (int)wp);
            if (ch)
                u_msg_post(hwnd, WM_CHAR, ch, 1u);
        }
    }
    if (msg == WM_MOUSEMOVE ||
        msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
        g_mouse_x = (int32_t)(int16_t)(lp & 0xFFFF);
        g_mouse_y = (int32_t)(int16_t)((lp >> 16) & 0xFFFF);
    }

    RES_LOG("dispatch msg=%04X hwnd=%08X wndproc=%08X at=%d,%d buttons=%d",
            msg, hwnd, wndproc, g_mouse_x, g_mouse_y, g_mouse_buttons);

    /* Two lines per click, and they answer the only question a synthetic
     * click raises: did the guest's window procedure ever see it? */
#if WC3_DEBUG
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP)
        fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X wp=%08X at %d,%d\n",
                wndproc, hwnd, msg, wp,
                (int)(int16_t)(lp & 0xFFFF),
                (int)(int16_t)((lp >> 16) & 0xFFFF));
    else if (msg == WM_ACTIVATE || msg == WM_ACTIVATEAPP ||
             msg == WM_SETFOCUS)
        fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X wp=%08X\n",
                wndproc, hwnd, msg, wp);
    else if (msg == WM_KEYDOWN || msg == WM_KEYUP ||
             msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X vk=%02X lp=%08X\n",
                    wndproc, hwnd, msg, wp, lp);
    } else {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] wndproc %08X hwnd=%08X move at %d,%d\n",
                    wndproc, hwnd,
                    (int)(int16_t)(lp & 0xFFFF),
                    (int)(int16_t)((lp >> 16) & 0xFFFF));
    }
#endif

    uint32_t args[4] = { hwnd, msg, wp, lp };
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("uq-dispatch-pre", msg, lp);
#endif
    c->eax = u_call_guest(c, wndproc, 4, args);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("uq-dispatch-post", msg, c->eax);
#endif
    /* The move has now run through the guest's window procedure.  A deferred
     * menu press may be released by the next GetCursorPos, which runs in the
     * idle pass after this dispatch and refreshes the hot control first. */
    if (msg == WM_MOUSEMOVE)
        pending_note_move_dispatched(lp);
#if WC3_DEBUG
    fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X returned\n",
            wndproc, hwnd, msg);
#endif
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP)
        RES_LOG("dispatch msg=%04X returned eax=%08X buttons=%d",
                msg, c->eax, g_mouse_buttons);

    /* A left click that did not reach ImmGetContext inside the window
     * procedure can still do so just after DispatchMessage returns.  Do not
     * hide here: mark the click as possibly-a-button and let keyboard_service
     * hide only if no ImmGetContext arrives shortly afterwards.  A click that
     * hit the last active text field is different: CEditBox does not ask for
     * an IME context again on a repeat tap, so show it directly. */
    if (msg == WM_LBUTTONDOWN) {
        if (g_ime_click_pending) {
            g_ime_click_pending = 0;
            if (g_ime_reopen_pending &&
                g_ime_reopen_seq == click_seq &&
                g_ime_reopen_field == g_ime_field) {
                g_ime_reopen_pending = 0;
                g_ime_hide_pending = 0;
                g_ime_focus_seq = click_seq;
                keyboard_show_field(g_ime_field);
#if WC3_DEBUG && WC3_DEBUG_INPUT
                fprintf(stderr,
                        "[input] repeat tap in field %08X; keyboard shown\n",
                        g_ime_field);
#endif
            } else {
                g_ime_hide_pending = 1;
            }
        } else {
            /* ImmGetContext handled this click and already showed the field.
             * Its request is authoritative, including a switch to another
             * field inside the same window procedure. */
            g_ime_reopen_pending = 0;
        }
    }
}

/* Hide the soft keyboard a little after a click that did not turn out to be
 * a text-field focus.  The game sometimes calls ImmGetContext immediately
 * after DispatchMessage returns, so hiding inside the dispatch would race
 * with the show. */
static void keyboard_service(void)
{
    if (!g_ime_hide_pending) return;
    if ((uint32_t)(hle_now_ms() - g_ime_click_ms) < 300u) return;
    g_ime_hide_pending = 0;
    /* Keep g_ime_field: hiding the keyboard does not blur the guest's edit
     * control, so the game does not call ImmGetContext() again when the player
     * taps the same field.  keyboard_field_contains() validates the CEditBox
     * vtable, its style bit and its current CLayoutFrame before the remembered
     * pointer is used, so a destroyed field normally fails validation. */
    g_ime_reopen_pending = 0;
    if (g_ime_shown) {
        g_ime_shown = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        fprintf(stderr, "[input] click was not a text field; keyboard hidden\n");
#endif
        if (g_keyboard_hide) g_keyboard_hide();
    }
}

/* Called by the Android front end when the IME window appears or disappears.
 * visible=true arms the deferred hide if the platform opened the IME on its
 * own.  visible=false is ignored for the input lifetime: the callback can be
 * missed after a Back dismissal and can also be delayed while the IME is still
 * usable, so it must not drive either the show request or the input lifetime.
 * Showing is driven per text-field click. */
void hle_android_set_keyboard_visible(int visible)
{
    if (visible) g_ime_shown = 1;
}

static void u_translate_message(CPU *c) { (void)c; c->eax = 0; }
static void u_def_window_proc(CPU *c) { (void)c; c->eax = 0; }
static void u_post_message(CPU *c)
{
    /* The movie event handler posts WM_LBUTTONUP (0x202) to the movie window
     * when DirectShow reports EC_COMPLETE/EC_USERABORT.  This used to return
     * success without enqueueing anything, so the synthetic click that leaves
     * the movie was lost.  Queue only that click: the engine posts other
     * internal messages as well, and returning them through the HLE queue
     * changed message-pump behaviour before the movie path existed. */
    uint32_t msg = arg32(c, 1);
    if (msg == WM_LBUTTONUP)
        u_msg_post(arg32(c, 0), msg, arg32(c, 2), arg32(c, 3));
    c->eax = 1;
}
static void u_send_message(CPU *c) { (void)c; c->eax = 0; }
static void u_get_dc(CPU *c) { c->eax = 0x00030000u + (g_fake_next += 4); }
static void u_release_dc(CPU *c) { (void)c; c->eax = 1; }
/* ---- virtual mouse -------------------------------------------------------
 * The game imports no DirectInput and does not get a real Windows cursor on
 * Android, so touch has to become the polled Win32 state the engine reads:
 * GetCursorPos() for the position and GetKeyState(VK_LBUTTON) for the button.
 * The activity's input thread writes these from AInputQueue.  Coordinates are
 * normalised to the client area, which keeps them independent of the surface
 * size and of letterboxing by the compositor.
 *
 * A tap is usually shorter than one game tick.  The message queue carries
 * the click even if no poll happens in between, so the logical button state
 * follows the finger exactly: it is down while WM_LBUTTONDOWN is dispatched
 * and up when WM_LBUTTONUP is.  A deferred release would make the window
 * procedure see the button still held while handling the release. */
#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_MBUTTON 0x04

/* bit 0=left, bit 1=middle, bit 2=right */
static int mouse_button_bit(int button)
{
    return button == 0 ? 0x1 : button == 1 ? 0x2 : button == 2 ? 0x4 : 0;
}

int hle_android_mouse_is_down(int button)
{
    const int bit = mouse_button_bit(button);
    return bit && (g_mouse_buttons & bit) != 0;
}

int hle_android_native_button_pending(void)
{
    int pending = 0;
    /* A press that must wait for the idle hover pass is not in the queue
     * yet.  It does not close the applied-input barrier: in a modal loop
     * without GetCursorPos the service has to reach the pointer release,
     * which publishes the armed sequence itself.  Once ready, the press is
     * owned by the queue and the barrier applies as before. */
    if (pending_ready()) return 1;
    pthread_mutex_lock(&g_uq_lock);
    for (int i = 0; i < g_uq_count; i++) {
        const uint32_t msg = g_uq[(g_uq_head + i) % UMSG_MAX].msg;
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
            msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
            msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
            pending = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_uq_lock);
    return pending;
}

static uint32_t mouse_button_mk(int button)
{
    return button == 0 ? 0x0001u : button == 1 ? 0x0010u : button == 2 ? 0x0002u : 0u;
}

static uint32_t mouse_mk(void)
{
    uint32_t mk = 0;
    if (g_mouse_buttons & 0x1) mk |= 0x0001u;  /* MK_LBUTTON */
    if (g_mouse_buttons & 0x2) mk |= 0x0010u;  /* MK_MBUTTON */
    if (g_mouse_buttons & 0x4) mk |= 0x0002u;  /* MK_RBUTTON */
    return mk;
}

/* Host input follows the foreground window.  Before the movie path existed
 * every event targeted g_main_hwnd; the campaign cinematic is a separate
 * top-level "BlizPlay" window, and clicks/keys must reach it or the movie
 * cannot be skipped.  A handle only becomes a target once ShowWindow or the
 * guest activated it, and only while its class procedure is known. */
static uint32_t input_target(void)
{
    uint32_t active = g_active_hwnd;
    if (active &&
        (active == g_main_hwnd || hle_window_proc(active)))
        return active;
    return g_main_hwnd;
}

/* A real click on an inactive window activates and focuses it before the
 * button message arrives.  The guest gates some of its input on that state;
 * without it it consumes the first synthetic click after the map window is
 * shown.  Post the activation once per main-window handle, ahead of the first
 * mouse message.  The queue preserves order, so the guest pump dispatches
 * activation before the click without calling guest code from the input
 * thread.  The movie window is not activated here: its own DirectShow path
 * owns the focus. */
static void input_activate_main(void)
{
    uint32_t hwnd = g_main_hwnd;
    if (!hwnd || hwnd != input_target()) return;
    if (g_input_activated_hwnd == hwnd) return;
    g_input_activated_hwnd = hwnd;
    u_msg_post(hwnd, WM_ACTIVATEAPP, 1u, 0u);
    u_msg_post(hwnd, WM_ACTIVATE, 1u, 0u);
    u_msg_post(hwnd, WM_SETFOCUS, 0u, 0u);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[input] activate main hwnd=%08X\n", hwnd);
#endif
}

static void mouse_poll(void)
{
    /* The message queue is authoritative; nothing to expire here.  Kept as a
     * single place for GetCursorPos/GetKeyState to observe the state. */
}

/* nx,ny are surface-normalised touch coordinates.  The game image fills the
 * physical surface (DXVK scales the selected back-buffer mode up to it), so
 * the same fraction maps directly onto the guest client rectangle. */
static void mouse_client_point(float nx, float ny, int32_t *x, int32_t *y,
                               uint32_t *w, uint32_t *h)
{
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    *w = g_win_w > 1 ? g_win_w : 800;
    *h = g_win_h > 1 ? g_win_h : 600;
    *x = (int32_t)(nx * (float)(*w - 1) + 0.5f);
    *y = (int32_t)(ny * (float)(*h - 1) + 0.5f);
}

void hle_android_mouse_position(int *x, int *y, int *w, int *h)
{
    if (x) *x = g_mouse_x;
    if (y) *y = g_mouse_y;
    if (w) *w = (int)g_win_w;
    if (h) *h = (int)g_win_h;
}

void hle_android_mouse_move(float nx, float ny)
{
    input_activate_main();
    int32_t x = 400, y = 300;
    uint32_t w = 800, h = 600;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    g_mouse_x = x;
    g_mouse_y = y;
    uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    pending_note_move_post(lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe mouse-move %d,%d win=%ux%u mk=%08X buttons=%08X",
            g_mouse_x, g_mouse_y, w, h, mouse_mk(), g_mouse_buttons);
#endif
    u_msg_post(input_target(), WM_MOUSEMOVE, mouse_mk(), lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] move %.3f,%.3f -> %d,%d win=%ux%u\n",
                    nx, ny, g_mouse_x, g_mouse_y, w, h);
    }
#endif
    RES_LOG("move norm=%.4f,%.4f win=%d,%d %ux%u -> %d,%d buttons=%d",
            nx, ny, g_win_x, g_win_y, w, h, g_mouse_x, g_mouse_y,
            g_mouse_buttons);
}

static uint32_t mouse_button_down_msg(int button)
{
    return button == 0 ? WM_LBUTTONDOWN :
           button == 1 ? WM_MBUTTONDOWN : WM_RBUTTONDOWN;
}

static uint32_t mouse_button_up_msg(int button)
{
    return button == 0 ? WM_LBUTTONUP :
           button == 1 ? WM_MBUTTONUP : WM_RBUTTONUP;
}

/* Menu/HUD press whose DOWN waits for the guest's idle hover pass.  The move
 * is armed before it is posted, so a WM_MOUSEMOVE that is dispatched
 * immediately can mark the press ready instead of racing the arm.  See the
 * pending-down block near u_msg_post for the full contract. */
/* Universal native press.  The caller supplies only the gesture-level fact
 * (button and whether this is a whole click pair).  There is no synchronous
 * path: the move is always posted here first, and the press sequence is
 * published by the idle GetCursorPos pass after that move is dispatched.
 * Consequently no caller can ever produce a press that is hit-tested against
 * a hot control from a previous contact — the ordering is a property of the
 * gateway, not a convention at each call site. */
void hle_android_mouse_press(float nx, float ny, int button, int release)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    const uint32_t down_wp = mouse_mk() | (uint32_t)mouse_button_mk(button);
    const uint32_t up_wp = mouse_mk() & ~(uint32_t)mouse_button_mk(button);

    uint32_t msgs[WC3_PENDING_MSG_MAX];
    uint32_t wps[WC3_PENDING_MSG_MAX];
    int count = 0;
    /* No LEFT UP cleanup here.  Sent at the new cursor position it is read
     * by the menu as the end of a drag, so the button only highlights and
     * the following DOWN is not activated.  The camera triplet keeps its
     * own cleanup; a normal contact already ends with its matching UP. */
    const int raise_index = 0;
    msgs[count] = mouse_button_down_msg(button);
    wps[count++] = down_wp;
    if (release) {
        msgs[count] = mouse_button_up_msg(button);
        wps[count++] = up_wp;
    }

    pthread_mutex_lock(&g_pending_lock);
    (void)pending_cancel_locked(&g_pending_action);
    pending_arm_locked(&g_pending_action, WC3_PENDING_PRESS, button,
                       input_target(), lp, msgs, wps, count,
                       (uint32_t)bit, raise_index);
    pthread_mutex_unlock(&g_pending_lock);
    hle_android_mouse_move(nx, ny);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef(
        "probe barrier-defer msg=%04X at=%d,%d lp=%08X",
        msgs[0], x, y, lp);
#endif
}

int hle_android_mouse_cancel_pending_press(void)
{
    int was;
    pthread_mutex_lock(&g_pending_lock);
    was = pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);
    return was;
}

/* Guest-thread replay boundary for a click the arbiter has already resolved
 * (field release → target, command-target drag confirmation).  HEAD posted
 * this pair synchronously; routing it through the deferred slot broke
 * building placement because the modal loop stops polling GetCursorPos.  All
 * posting still happens here, so direct touch has no raw button API. */
void hle_android_mouse_press_replay(float nx, float ny, int button)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;

    pthread_mutex_lock(&g_pending_lock);
    (void)pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);

    hle_android_mouse_move(nx, ny);
    g_mouse_buttons |= (uint32_t)bit;
    if (button == 0) g_mouse_down = 1;
    u_msg_post(input_target(), mouse_button_down_msg(button), mouse_mk(), lp);
    u_msg_post(input_target(), mouse_button_up_msg(button),
               mouse_mk() & ~(uint32_t)mouse_button_mk(button), lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef("probe replay-click button=%d at=%d,%d "
                                "lp=%08X", button, x, y, lp);
#endif
}

/* Deferred-click confirmation.  The epoch check and both button messages
 * share one g_uq_lock critical section, so a new input that wins the lock
 * first cancels the click, while a click that wins is queued before that
 * input.  The move is posted before the lock: motion is not a command and
 * must not hold the queue.  The armed native press is cancelled first, as in
 * the ordinary replay, so a stale DOWN cannot precede the confirmation. */
int hle_android_mouse_click_if_epoch(float nx, float ny, int button,
                                     uint32_t expected_epoch)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return 0;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;

    pthread_mutex_lock(&g_pending_lock);
    (void)pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);

    hle_android_mouse_move(nx, ny);

    pthread_mutex_lock(&g_uq_lock);
    if (__atomic_load_n(&g_input_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
        pthread_mutex_unlock(&g_uq_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_tracef(
            "probe field-click-post-race button=%d at=%d,%d lp=%08X",
            button, x, y, lp);
#endif
        return 0;
    }
    g_mouse_buttons |= (uint32_t)bit;
    if (button == 0) g_mouse_down = 1;
    const int down_status =
        u_msg_push_locked(input_target(), mouse_button_down_msg(button),
                          mouse_mk(), lp);
    const int up_status =
        u_msg_push_locked(input_target(), mouse_button_up_msg(button),
                          mouse_mk() & ~(uint32_t)mouse_button_mk(button), lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(down_status, mouse_button_down_msg(button), lp);
    U_MSG_PROBE_POST(up_status, mouse_button_up_msg(button), lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef(
        "probe click-if-epoch button=%d at=%d,%d lp=%08X epoch=%08X",
        button, x, y, lp, expected_epoch);
#endif
    return 1;
}

/* Same contract as the deferred press: arm first, post the move second, so a
 * move dispatched immediately can already mark the sequence ready.  The
 * caller must not post a second move or the old immediate release/down pair. */
void hle_android_mouse_move_defer_camera_begin(float nx, float ny)
{
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    const uint32_t hwnd = input_target();
    const uint32_t wp = mouse_mk() | mouse_button_mk(1);
    const uint32_t left_bit = mouse_button_bit(0);
    const uint32_t middle_bit = mouse_button_bit(1);
    const uint32_t msgs[3] = { WM_LBUTTONUP, WM_MBUTTONUP, WM_MBUTTONDOWN };
    const uint32_t wps[3] = { wp & ~left_bit & ~middle_bit,
                              wp & ~middle_bit, wp };
    int replaced;
    pthread_mutex_lock(&g_pending_lock);
    replaced = g_pending_action.kind != WC3_PENDING_NONE;
    /* Arming replaces any previous sequence: a new gesture supersedes it. */
    pending_arm_locked(&g_pending_action, WC3_PENDING_CAMERA, -1, hwnd, lp,
                       msgs, wps, 3, middle_bit, 2);
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (replaced)
        wc3_hle_direct_touch_tracef(
            "probe camera-start-defer-replaced at=%d,%d lp=%08X", x, y, lp);
    else
        wc3_hle_direct_touch_tracef(
            "probe camera-start-defer at=%d,%d lp=%08X", x, y, lp);
#else
    (void)replaced;
#endif
    hle_android_mouse_move(nx, ny);
}

void hle_android_mouse_flush_pending_down(void)
{
    /* A release arriving before the idle pass must publish the armed sequence
     * now, or its DOWN would be lost. */
    Wc3PendingAction taken;
    memset(&taken, 0, sizeof taken);
    pthread_mutex_lock(&g_pending_lock);
    const int have = pending_take_locked(&g_pending_action, -1, 0, 0, &taken);
    pthread_mutex_unlock(&g_pending_lock);
    if (have) pending_post(&taken);
}

int hle_android_mouse_cancel_pending_down(void)
{
    /* A context change that drops a menu press must also drop an armed
     * camera start and any universal press sequence waiting for its idle
     * pass. */
    return pending_cancel_active();
}

int hle_android_mouse_cancel_pending_camera(void)
{
    return pending_cancel_active();
}

static void mouse_button_ex(int button, int down, int force)
{
    int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();

    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe button pre button=%d down=%d force=%d at=%d,%d "
            "logical=%08X down=%d",
            button, down, force, g_mouse_x, g_mouse_y, g_mouse_buttons,
            g_mouse_down);
#endif
    if (down) {
        const int was_down = (g_mouse_buttons & bit) != 0;
        if (was_down && !force) return;
        /* Logical state is raised at press time so a poll between the press
         * and its dispatch still observes a held button.  The release is
         * different: it must not clear the state until the UP message is
         * actually dispatched, otherwise a short tap can make the window
         * procedure see "button already up" while handling DOWN. */
        g_mouse_buttons |= bit;
        if (button == 0) g_mouse_down = 1;
        /* A real up->down transition starts a command; a forced re-post of an
         * already held button does not.  Synthetic replay does not pass
         * through here, so it never advances the epoch. */
        u_msg_post_input(input_target(), mouse_button_down_msg(button),
                         mouse_mk(), lp, !was_down);
    } else {
        if (!(g_mouse_buttons & bit) && !force) return;
        uint32_t wp = mouse_mk() & ~mouse_button_mk(button);
        u_msg_post_input(input_target(), mouse_button_up_msg(button), wp, lp,
                         0);
    }
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 24)
            fprintf(stderr, "[input] button %d %s at %d,%d\n",
                    button, down ? "down" : "up", g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("button %d %s at %d,%d win=%d,%d %ux%u",
            button, down ? "down" : "up", g_mouse_x, g_mouse_y,
            g_win_x, g_win_y, g_win_w, g_win_h);
}

/* Only the legacy guest-import boundary may post a button without the touch
 * barrier: the guest asked for the message itself, so the hot-control hazard
 * belongs to that guest code. */
void hle_android_guest_mouse_button(int button, int down)
{
    mouse_button_ex(button, down, 0);
}

void hle_android_mouse_button_up_force(int button)
{
    mouse_button_ex(button, 0, 1);
}

void hle_android_mouse_button(int down)
{
    mouse_button_ex(0, down, 0);
}

void hle_android_mouse_move_delta(int dx, int dy)
{
    input_activate_main();
    int32_t w = g_win_w > 1 ? (int32_t)g_win_w : 800;
    int32_t h = g_win_h > 1 ? (int32_t)g_win_h : 600;
    int32_t x = g_mouse_x + dx;
    int32_t y = g_mouse_y + dy;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    g_mouse_x = x;
    g_mouse_y = y;
    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
    u_msg_post(input_target(), WM_MOUSEMOVE, mouse_mk(), lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] move delta %d,%d -> %d,%d\n",
                    dx, dy, g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("move delta %d,%d -> %d,%d buttons=%d",
            dx, dy, g_mouse_x, g_mouse_y, g_mouse_buttons);
}

void hle_android_mouse_wheel(int delta)
{
    if (delta == 0) return;
    uint32_t wp = ((uint32_t)(uint16_t)delta << 16) | mouse_mk();
    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
    u_msg_post(input_target(), WM_MOUSEWHEEL, wp, lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] wheel %d at %d,%d\n",
                    delta, g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("wheel %d at %d,%d", delta, g_mouse_x, g_mouse_y);
}

static void key_event_post(int vk, int down, int user_input)
{
    if (!vk) return;
    int msg_vk = hle_key_message_vk(vk);
    uint32_t msg = msg_vk == HLE_VK_MENU
        ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP)
        : (down ? WM_KEYDOWN : WM_KEYUP);

    /* A key-down transition of a non-modifier starts a command and advances
     * the input epoch; auto-repeat and key-up do not.  The bitmap is atomic
     * because the legacy overlay and the Android input thread can both post
     * keys.  The epoch itself is advanced inside u_msg_post_input under
     * g_uq_lock, in the same critical section as the message push.  A
     * synthetic key is part of an already-started command: it posts the same
     * messages but must not advance the epoch or the physical bitmap. */
    int new_input = 0;
    if (user_input && vk > 0 && vk < 256) {
        const uint32_t mask = 1u << ((uint32_t)vk & 31u);
        uint32_t *bits = &g_key_down_bits[(uint32_t)vk >> 5];
        if (down) {
            const uint32_t previous =
                __atomic_fetch_or(bits, mask, __ATOMIC_ACQ_REL);
            new_input = (previous & mask) == 0u && !hle_key_is_modifier(vk);
        } else {
            __atomic_fetch_and(bits, ~mask, __ATOMIC_ACQ_REL);
        }
    }
    u_msg_post_input(input_target(), msg, (uint32_t)msg_vk,
                     hle_key_lparam(vk, down), new_input);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 32)
            fprintf(stderr, "[input] key vk=%02X %s%s\n",
                    vk, down ? "down" : "up", user_input ? "" : " synthetic");
    }
#endif
    RES_LOG("key vk=%02X %s%s", vk, down ? "down" : "up",
            user_input ? "" : " synthetic");
}

void hle_android_key_event(int vk, int down)
{
    key_event_post(vk, down, 1);
}

void hle_android_key_event_synthetic(int vk, int down)
{
    key_event_post(vk, down, 0);
}

void wc3_hle_set_modifier_state(int vk, int down)
{
    if (!vk) return;
    hle_key_state_set(&g_key_state, vk, down);
    RES_LOG("modifier-state vk=%02X %s", vk, down ? "down" : "up");
}

static int is_specific_modifier(int vk)
{
    return vk == HLE_VK_LCONTROL || vk == HLE_VK_RCONTROL ||
           vk == HLE_VK_LSHIFT || vk == HLE_VK_RSHIFT ||
           vk == HLE_VK_LMENU || vk == HLE_VK_RMENU;
}

void hle_android_release_all(void)
{
    /* A press that never reached the guest must not survive a surface stop or
     * an overlay release.  The direct-touch layer also cancels it on a context
     * change; this covers the paths that only call the HLE. */
    (void)pending_cancel_active();
    for (int b = 0; b < 3; b++) {
        if (g_mouse_buttons & mouse_button_bit(b))
            mouse_button_ex(b, 0, 0);
    }
    g_mouse_buttons = 0;
    g_mouse_down = 0;
    g_mouse_dispatched_down = 0;
    /* A key-down may have been queued without being dispatched, so the
     * key-state loop below would not send its UP.  Clear the transition
     * bitmap unconditionally; a later key-down must count as new input. */
    for (int i = 0; i < 8; i++)
        __atomic_store_n(&g_key_down_bits[i], 0u, __ATOMIC_RELEASE);

    static const int modifiers[] = {
        HLE_VK_LCONTROL, HLE_VK_RCONTROL,
        HLE_VK_LSHIFT, HLE_VK_RSHIFT,
        HLE_VK_LMENU, HLE_VK_RMENU,
    };
    for (size_t i = 0; i < sizeof(modifiers) / sizeof(modifiers[0]); i++) {
        if (g_key_state.down[modifiers[i]])
            hle_android_key_event(modifiers[i], 0);
    }
    for (int vk = 0; vk < 256; vk++) {
        if (is_specific_modifier(vk)) continue;
        if (vk == HLE_VK_CONTROL || vk == HLE_VK_SHIFT || vk == HLE_VK_MENU)
            continue;
        if (g_key_state.down[vk])
            hle_android_key_event(vk, 0);
    }
    hle_key_state_reset(&g_key_state);
}

/* 10 ms polling is coarse enough to stay off the game thread and fine enough
 * that the tap hook does not add a noticeable delay.  The timeout is a hard
 * cap, not the expected wait: at 60 fps a dispatch normally lands in <20 ms. */
int hle_android_wait_mouse(int down, int timeout_ms)
{
    if (timeout_ms <= 0) timeout_ms = 2000;
    uint32_t start = hle_now_ms();
    int want = down ? 1 : 0;
    while ((g_mouse_dispatched_down ? 1 : 0) != want) {
        if ((uint32_t)(hle_now_ms() - start) >= (uint32_t)timeout_ms)
            return 0;
        usleep(10000);
    }
    return 1;
}

/* ---- soft keyboard messages ---------------------------------------------
 * The Java EditText commits text, not key events.  Translate each edit into
 * the Win32 message the game's edit fields already understand.  WM_CHAR is
 * the one that inserts a character; WM_KEYDOWN/WM_KEYUP are added for the
 * editing keys so the field can also handle Backspace and Return. */
void hle_android_post_char(uint32_t ch)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_CHAR, ch & 0xFFFFu, 1u);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 32)
            fprintf(stderr, "[input] WM_CHAR %04X\n", ch & 0xFFFFu);
    }
#endif
}

void hle_android_post_backspace(void)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_KEYDOWN, 0x08u, 1u);
    u_msg_post(input_target(), WM_CHAR, 0x08u, 1u);
    u_msg_post(input_target(), WM_KEYUP, 0x08u, 0xC0000001u);
#if WC3_DEBUG
    fprintf(stderr, "[input] WM_CHAR backspace\n");
#endif
}

void hle_android_post_enter(void)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_KEYDOWN, 0x0Du, 1u);
    u_msg_post(input_target(), WM_CHAR, 0x0Du, 1u);
    u_msg_post(input_target(), WM_KEYUP, 0x0Du, 0xC0000001u);
#if WC3_DEBUG
    fprintf(stderr, "[input] WM_CHAR enter\n");
#endif
}

/* SetWindowPos(hwnd, after, x, y, cx, cy, flags) - seven arguments.  The arity
 * matters more than the answer here: registered with argc 0 the stub popped
 * four bytes instead of 28, the caller's frame drifted by 24, and the `ret`
 * after the call jumped to the window handle (`signal 11 at 0x21008`). */
static void u_set_window_pos(CPU *c)
{
    uint32_t x = arg32(c, 2), y = arg32(c, 3), cx = arg32(c, 4), cy = arg32(c, 5);
    RES_LOG("SetWindowPos(%d,%d %ux%u flags=%08x) old=%d,%d %ux%u",
            (int32_t)x, (int32_t)y, cx, cy, arg32(c, 6),
            g_win_x, g_win_y, g_win_w, g_win_h);
    if ((int32_t)cx > 0 && (int32_t)cy > 0) { g_win_w = cx; g_win_h = cy; }
    g_win_x = (int32_t)x;
    g_win_y = (int32_t)y;
    c->eax = 1;
}

static void u_get_client_rect(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 16)) {
        wr32g(p, (uint32_t)g_win_x);
        wr32g(p + 4, (uint32_t)g_win_y);
        wr32g(p + 8, g_win_w);
        wr32g(p + 12, g_win_h);
    }
#if WC3_DEBUG && WC3_DEBUG_RESOLUTION
    {
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        static uint32_t lw, lh;
        if (g_win_x != lx || g_win_y != ly || g_win_w != lw || g_win_h != lh) {
            RES_LOG("GetClientRect -> %d,%d %ux%u", g_win_x, g_win_y,
                    g_win_w, g_win_h);
            lx = g_win_x; ly = g_win_y; lw = g_win_w; lh = g_win_h;
        }
    }
#endif
    c->eax = 1;
}
static void u_get_window_rect(CPU *c) { u_get_client_rect(c); }
static void u_get_sys_color(CPU *c) { c->eax = 0x00FFFFFFu; }
static void u_get_sys_color_brush(CPU *c) { c->eax = 0x00040000u + (g_fake_next += 4); }

/* ---- cursor probes -------------------------------------------------------
 * The UI changes the mouse cursor over a text field to the I-beam.  That is
 * a usable signal for showing the Android soft keyboard, because WC3 does not
 * use Win32 carets or a child edit control: it draws the field itself.  Keep
 * the mapping from the fake handles this HLE returns to the resource id the
 * guest asked for, so SetCursor can be decoded. */
#define U_CURSOR_MAX 32
static struct { uint32_t handle, id; } g_u_cursors[U_CURSOR_MAX];
static int g_u_cursor_count;
static uint32_t g_u_cursor_id;

static uint32_t u_cursor_lookup(uint32_t handle)
{
    for (int i = 0; i < g_u_cursor_count; i++)
        if (g_u_cursors[i].handle == handle)
            return g_u_cursors[i].id;
    return 0;
}

static void u_load_cursor(CPU *c)
{
    uint32_t hinst = arg32(c, 0);
    uint32_t name  = arg32(c, 1);
    uint32_t id    = name < 0x10000u ? name : 0;   /* MAKEINTRESOURCE */
    uint32_t handle = 0x00050000u + (g_fake_next += 4);
    if (g_u_cursor_count < U_CURSOR_MAX) {
        g_u_cursors[g_u_cursor_count].handle = handle;
        g_u_cursors[g_u_cursor_count].id = id;
        g_u_cursor_count++;
    }
#if WC3_DEBUG
    fprintf(stderr, "[input] LoadCursorA(%08X, %08X) id=%u -> %08X\n",
            hinst, name, id, handle);
#endif
    c->eax = handle;
}

static void u_set_cursor(CPU *c)
{
    uint32_t handle = arg32(c, 0);
    uint32_t id = handle < 0x10000u ? handle : u_cursor_lookup(handle);
    if (id != g_u_cursor_id) {
        g_u_cursor_id = id;
#if WC3_DEBUG
        fprintf(stderr, "[input] SetCursor(%08X) id=%u\n", handle, id);
#endif
    }
    c->eax = 0;   /* the previous cursor handle; unused by the menu */
}

/* ---- IME probes ----------------------------------------------------------
 * WC3 imports the IMM32 entry points even though this port answers them with
 * stubs.  The calls still tell us when the game enters or leaves one of its
 * own text fields, which is exactly the point where Android has to show or
 * hide the soft keyboard. */

/* Main vtables of the engine edit-box classes in the frozen 1.27.1.7085
 * image.  CGlueEditBoxWar3 and CSlashChatBox derive from CEditBox;
 * CChatEditBox and CBattleNetChatEditBox derive from CSlashChatBox.  All of
 * them keep the inherited CEditBox fields and the CLayoutFrame subobject at
 * the same offsets, so the rectangle reads below are valid for every entry.
 * The pointer kept by the ImmGetContext wrapper is also used from the message
 * dispatcher, after the dialog may already have destroyed the field; the
 * vtable check rejects a freed or reused object before any CEditBox offset is
 * read. */
#define CEDITBOX_VTABLE                  0x6FA8C62Cu
#define CGLUE_EDITBOX_WAR3_VTABLE        0x6FAA40B4u
#define CSLASH_CHATBOX_VTABLE            0x6FAA5238u
#define CBATTLENET_CHAT_EDITBOX_VTABLE   0x6FAABF88u
#define CCHAT_EDITBOX_VTABLE             0x6FABD4B8u

/* CEditBox::OnClick (0x6F104E80) is the only focus path that asks IMM for a
 * context.  Its call through the IAT thunk at 0x6F104EB3 returns to
 * 0x6F104EB8.  The other ImmGetContext call sites belong to composition and
 * candidate-list handling (return addresses 0x6F1032E7, 0x6F103BAD and
 * 0x6F1044E5); they read an already-associated context and must never open
 * the keyboard.  The return address is exact for this frozen image and does
 * not depend on a time-of-last-click guess. */
#define CEDITBOX_ONCLICK_IMM_RA          0x6F104EB8u

static int keyboard_field_valid(uint32_t field)
{
    if (field < 0x10000u || !hle_android_guest_ok(field, 4u))
        return 0;
    switch (rd32g(field)) {
    case CEDITBOX_VTABLE:
    case CGLUE_EDITBOX_WAR3_VTABLE:
    case CSLASH_CHATBOX_VTABLE:
    case CBATTLENET_CHAT_EDITBOX_VTABLE:
    case CCHAT_EDITBOX_VTABLE:
        return 1;
    default:
        return 0;
    }
}

/* CEditBox embeds its CLayoutFrame at +0xB4; the frame's CRect is at +0x44
 * and its valid flag at +0x54, so the field's absolute rectangle is at
 * CEditBox+0xF8 and the flag at CEditBox+0x108.  CLayoutFrame::GetRect
 * (0x6F110B70) copies the 16-byte CRect only after checking the flag, and
 * CFrame::CalculateRect (0x6F0F5360) fills it with the absolute DDC
 * rectangle.  CRect stores minY, minX, maxY, maxX. */
static int keyboard_field_rect(uint32_t field, HleKeyboardRect *out)
{
    if (!out || !keyboard_field_valid(field) ||
        (uint64_t)field + 0x10Cu > 0x100000000ull)
        return 0;
    if (!hle_android_guest_ok(field + 0xF8u, 16u) ||
        !hle_android_guest_ok(field + 0x108u, 4u))
        return 0;
    if (rd32g(field + 0x108u) == 0)
        return 0;

    float min_y = (float)rdf32(field + 0xF8u);
    float min_x = (float)rdf32(field + 0xFCu);
    float max_y = (float)rdf32(field + 0x100u);
    float max_x = (float)rdf32(field + 0x104u);
    return hle_keyboard_rect_from_ddc(min_y, min_x, max_y, max_x, out);
}

/* `x`/`y` are client pixels, the same space as WM_LBUTTONDOWN.  The field
 * rectangle is in surface fractions, and the client area covers the same
 * viewport, so the hit test is a direct normalization. */
static int keyboard_field_contains(uint32_t field, int x, int y)
{
    /* A blurred field is no longer owned by the guest.  Do not touch its
     * memory: the dialog may already have destroyed it and unmapped the
     * page.  The next ImmGetContext publishes a fresh field. */
    if (!field || g_ime_blurred || g_win_w == 0 || g_win_h == 0)
        return 0;
    if (x < 0 || y < 0 || (uint32_t)x > g_win_w || (uint32_t)y > g_win_h)
        return 0;

    /* CEditBox::OnClick (0x6F104E80) enters its IME wrapper only when
     * 0x6F1120C0(this, 1) reports [field+0x1D4] & 1.  A repeat tap must not
     * revive an input that the guest itself would reject at that entry. */
    if ((uint64_t)field + 0x1D8u > 0x100000000ull ||
        !hle_android_guest_ok(field + 0x1D4u, 4u) ||
        (rd32g(field + 0x1D4u) & 1u) == 0)
        return 0;

    HleKeyboardRect rect;
    if (!keyboard_field_rect(field, &rect))
        return 0;
    const float nx = (float)x / (float)g_win_w;
    const float ny = (float)y / (float)g_win_h;
    return nx >= rect.left && nx <= rect.right &&
           ny >= rect.top && ny <= rect.bottom;
}

static void keyboard_show_field(uint32_t field)
{
    HleKeyboardRect rect;
    const int has_rect = keyboard_field_rect(field, &rect);

    if (g_keyboard_show)
        g_keyboard_show(field, has_rect ? &rect : NULL);

    __atomic_store_n(&g_ime_field, field, __ATOMIC_RELEASE);
    g_ime_shown = 1;
    g_ime_blurred = 0;
    g_ime_associate_field = 0;
    g_ime_reopen_pending = 0;

#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr,
            "[input] keyboard show field=%08X rect=%s vtable=%08X\n",
            field, has_rect ? "yes" : "no",
            (field >= 0x10000u && hle_android_guest_ok(field, 4u))
                ? rd32g(field) : 0u);
    if (has_rect)
        fprintf(stderr,
                "[input] field %08X surface rect %.4f,%.4f..%.4f,%.4f\n",
                field, rect.left, rect.top, rect.right, rect.bottom);
#endif
}

static void u_imm_get_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    const uint32_t ra = rd32g(c->esp);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmGetContext(%08X) from %08X field=%08X\n",
            hwnd, ra, c->esi);
#endif
    /* The game asks for an IME context when a click focuses one of its edit
     * fields.  It can do that inside the window procedure or immediately
     * after DispatchMessage returns, so accept either the in-dispatch flag or
     * a click from the last second.
     *
     * Request the show once per click instead of latching on g_ime_shown.  A
     * keyboard dismissed with Back does not always produce a visibility
     * callback, so a cached "shown" bit can stay set forever and swallow the
     * next text-field tap.  A repeat tap on the same field is handled by the
     * dispatcher's hit test, because CEditBox does not ask for a new context
     * when focus has not changed.
     *
     * Only the OnClick focus site opens the keyboard.  Composition and
     * candidate-list calls may arrive while a non-text click is pending and
     * must not make that click look like a text-field focus.  The CEditBox
     * `this` pointer is passed in ESI at the OnClick wrapper; the host editor
     * itself starts empty on every show. */
    const uint32_t now = hle_now_ms();
    const int recent_click = g_ime_click_ms != 0 &&
                             (uint32_t)(now - g_ime_click_ms) < 1000u;
    const uint32_t click_seq = g_ime_click_seq;
    const uint32_t field = c->esi;
    const int click_live = g_ime_click_pending || recent_click;
    const int same_click = click_live && click_seq != 0 &&
                           click_seq == g_ime_focus_seq;
    const int same_field = field != 0 && field == g_ime_field;
    const int just_associated = field != 0 && field == g_ime_associate_field;

    if (ra == CEDITBOX_ONCLICK_IMM_RA && keyboard_field_valid(field)) {
        g_ime_click_pending = 0;
        g_ime_hide_pending = 0;
        /* A deferred ImmGetContext can arrive after the dispatcher already
         * showed the repeat-tapped field.  Suppress only that duplicate: a
         * different field, a fresh click, an expired click window, a
         * guest-visible blur (OnKillFocus), or an IME context just associated
         * by OnSetFocus is a real focus acquisition and must show the
         * keyboard.  Without these checks an Enter-opened chat repeats the
         * previous click sequence and field, and the show would be
         * swallowed. */
        if (g_ime_blurred || just_associated ||
            !same_click || !same_field) {
            g_ime_focus_seq = click_seq;
            keyboard_show_field(field);
        }
    }
    c->eax = 0;
}

static void u_imm_associate_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0), himc = arg32(c, 1);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmAssociateContext(%08X, %08X)\n", hwnd, himc);
#endif
    /* A non-NULL association installs a context and is followed by the
     * OnClick ImmGetContext that opens the keyboard.  NULL is the guest's
     * blur signal: CEditBox::OnKillFocus (0x6F103900) detaches the context
     * before CControl::SetFocus installs the next control, and field
     * destruction detaches it as well.  Mark the next acquisition as new and
     * request the same deferred hide a non-text click uses, so a focus
     * transfer inside one call stack can show the next field without racing
     * the hide. */
    if (himc == 0) {
        /* NULL is the guest's blur/field-destruction signal.  Drop the cached
         * CEditBox with it: keeping the pointer lets the next click hit-test a
         * freed object, whose heap page may already be unmapped.  A repeat
         * tap on the same still-focused field does not come through here; the
         * next ImmGetContext republishes the field through keyboard_show_field. */
        __atomic_store_n(&g_ime_field, 0u, __ATOMIC_RELEASE);
        g_ime_reopen_pending = 0;
        g_ime_reopen_field = 0;

        g_ime_blurred = 1;
        g_ime_associate_field = 0;
        g_ime_focus_seq = 0;
        g_ime_hide_pending = 1;
    } else if (keyboard_field_valid(c->esi)) {
        /* CEditBox::OnSetFocus (0x6F103880) keeps `this` in ESI across the
         * wrapper call, so this is the field that just gained focus.  The
         * following OnClick ImmGetContext is the show request; remember that
         * this acquisition is new so a stale click cannot suppress it. */
        g_ime_associate_field = c->esi;
    }
    c->eax = 0;
}

static void u_imm_release_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0), himc = arg32(c, 1);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmReleaseContext(%08X, %08X)\n", hwnd, himc);
#endif
    /* Called after the game has read a composition string, not when the
     * field loses focus.  The deferred click check hides the keyboard. */
    c->eax = 1;
}
static void u_load_image(CPU *c) { c->eax = 0; }
static void u_get_desktop_window(CPU *c) { c->eax = 0x00010000u; }
/* The first CreateWindowExA handle is g_main_hwnd; acting as if the foreground
 * window were a different constant makes the guest's own focus checks fail,
 * even though mouse messages are delivered to the right procedure. */
static void u_get_foreground_window(CPU *c)
{
    c->eax = g_main_hwnd ? g_main_hwnd : 0x00020000u;
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetForegroundWindow -> %08X (main=%08X)",
                c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_get_active_window(CPU *c)
{
    c->eax = g_active_hwnd ? g_active_hwnd :
             (g_main_hwnd ? g_main_hwnd : 0x00020000u);
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetActiveWindow -> %08X (main=%08X)",
                c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_get_focus(CPU *c)
{
    c->eax = g_focus_hwnd ? g_focus_hwnd :
             (g_main_hwnd ? g_main_hwnd : 0x00020000u);
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetFocus -> %08X (main=%08X)", c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_set_foreground_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_active_hwnd = hwnd;
    /* Making a window foreground activates it now.  Deliver the guest's
     * activation state here, not in front of the first synthetic click:
     * the engine treats the click that follows activation in the same input
     * batch as the click that raised the window and does not act on it. */
    input_activate_main();
    c->eax = 1;
}
static void u_set_active_window(CPU *c)
{
    uint32_t old = g_active_hwnd;
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_active_hwnd = hwnd;
    c->eax = old ? old : (g_main_hwnd ? g_main_hwnd : 0x00020000u);
}
static void u_set_focus(CPU *c)
{
    uint32_t old = g_focus_hwnd;
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_focus_hwnd = hwnd;
    c->eax = old ? old : (g_main_hwnd ? g_main_hwnd : 0x00020000u);
}
static void u_enable_window(CPU *c) { (void)c; c->eax = 1; }
/* DestroyWindow delivers WM_DESTROY synchronously.  The movie window uses it
 * to set the flag its own message pump checks before returning, so a stub here
 * leaves the pump spinning and the graph alive. */
static void u_destroy_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int was_main = hwnd && hwnd == g_main_hwnd;
    uint32_t proc = hle_window_proc(hwnd);
    /* The main window keeps the old procedure-only dispatch path: sending it
     * WM_DESTROY here would add a shutdown notification the previous HLE never
     * delivered.  Secondary windows (the movie) need it to end their pump. */
    if (proc && !was_main) {
        uint32_t args[4] = { hwnd, 2u /* WM_DESTROY */, 0u, 0u };
        u_call_guest(c, proc, 4, args);
    }
    hle_window_unbind(hwnd);
    if (was_main) {
        /* The engine may destroy the old top-level window before it creates
         * the replacement.  Clear the main slot so the next CreateWindowExA
         * of the main class becomes the main window and the input target is
         * never a dead handle. */
        g_main_hwnd = 0;
        g_main_userdata = 0;
        /* Keep g_main_class and g_main_seen: if the engine creates the
         * replacement window after destroying the old one, that window must
         * still receive WM_CREATE (g_main_seen is set) and must be recognized
         * by its class name. */
        if (g_active_hwnd == hwnd) g_active_hwnd = 0;
        if (g_focus_hwnd == hwnd) g_focus_hwnd = 0;
    } else {
        if (g_active_hwnd == hwnd) g_active_hwnd = g_main_hwnd;
        if (g_focus_hwnd == hwnd) g_focus_hwnd = g_main_hwnd;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[ui] DestroyWindow(%08X) was_main=%d main=%08X\n",
            hwnd, was_main, g_main_hwnd);
#endif
    c->eax = 1;
}
/* ShowWindow makes a top-level window the foreground one.  Only windows with a
 * known class procedure can own host input; the main window keeps its existing
 * path. */
static void u_show_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    uint32_t cmd = arg32(c, 1);
    if (cmd != 0 /* SW_HIDE */ && hle_window_proc(hwnd)) {
        g_active_hwnd = hwnd;
        /* Win32 activates and focuses a newly shown foreground window before
         * it pumps any input.  The guest uses that state to tell a click that
         * raised the window from a normal click, so post it here instead of
         * lazily ahead of the first synthetic mouse message: otherwise the
         * first menu tap shares a batch with activation and is discarded. */
        input_activate_main();
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[ui] ShowWindow(%08X, %u) active=%08X main=%08X\n",
            hwnd, cmd, g_active_hwnd, g_main_hwnd);
#endif
    c->eax = 1;
}
static void u_update_window(CPU *c) { (void)c; c->eax = 1; }
static void u_begin_paint(CPU *c) { c->eax = 0x00030000u + (g_fake_next += 4); }
static void u_end_paint(CPU *c) { (void)c; c->eax = 1; }
static void u_fill_rect(CPU *c) { (void)c; c->eax = 1; }
static void u_draw_text(CPU *c) { (void)c; c->eax = 1; }
static void u_get_text_extent(CPU *c)
{
    uint32_t p = arg32(c, 2);
    if (p && guest_ok(p, 8)) { wr32g(p, 8); wr32g(p + 4, 16); }
    c->eax = 1;
}
static void u_get_key_state(CPU *c)
{
    uint32_t vk = arg32(c, 0) & 0xFF;
    mouse_poll();
    /* Win32 reports a pressed mouse button with the high bit set.  The engine
     * tests it as a signed short, so 0x8000 (not 1) is the value that means
     * "down".  Keyboard state is changed only by dispatched messages, so the
     * window procedure sees DOWN inside WM_KEYDOWN and UP inside WM_KEYUP. */
    uint16_t state;
    switch (vk) {
    case VK_LBUTTON:
        state = (g_mouse_buttons & 0x1) ? 0x8000u : 0u;
        break;
    case VK_RBUTTON:
        state = (g_mouse_buttons & 0x4) ? 0x8000u : 0u;
        break;
    case VK_MBUTTON:
        state = (g_mouse_buttons & 0x2) ? 0x8000u : 0u;
        break;
    default:
        state = hle_key_state_get(&g_key_state, (int)vk);
        break;
    }
    c->eax = state;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (vk == VK_LBUTTON && wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe GetKeyState(VK_LBUTTON) -> %04X logical=%08X down=%d",
            state, g_mouse_buttons, g_mouse_down);
#endif
#if WC3_DEBUG
    if (vk == VK_LBUTTON) {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] GetKeyState(VK_LBUTTON) -> %08X\n", c->eax);
    }
#endif
}
static void u_get_cursor_pos(CPU *c)
{
    uint32_t p = arg32(c, 0);
    mouse_poll();
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)g_mouse_x);
        wr32g(p + 4, (uint32_t)g_mouse_y);
    }
    c->eax = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe GetCursorPos -> %d,%d logical=%08X down=%d",
            g_mouse_x, g_mouse_y, g_mouse_buttons, g_mouse_down);
#endif
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] GetCursorPos -> %d,%d buttons=%d\n",
                    g_mouse_x, g_mouse_y, g_mouse_buttons);
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_RESOLUTION
    {
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (g_mouse_x != lx || g_mouse_y != ly) {
            RES_LOG("GetCursorPos -> %d,%d win=%d,%d %ux%u",
                    g_mouse_x, g_mouse_y, g_win_x, g_win_y, g_win_w, g_win_h);
            lx = g_mouse_x; ly = g_mouse_y;
        }
    }
#endif
    /* The guest refreshes its hot control only in this idle pass.  Only a
     * GetCursorPos after the move has run through the wndproc may arm the
     * sequence; a message-pump fallback would otherwise publish the press
     * before the hot control points at the touched control. */
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        g_pending_action.move_dispatched)
        g_pending_action.move_ready = 1;
    pthread_mutex_unlock(&g_pending_lock);
    hle_android_mouse_flush_pending_ready();
}
static void u_set_cursor_pos(CPU *c)
{
    int32_t x = (int32_t)arg32(c, 0), y = (int32_t)arg32(c, 1);
    /* Apply the guest's own warps, but never while a finger is down or a
     * native press is still waiting for its idle hover pass: the engine must
     * not pull the cursor back from under a touch drag or a deferred press. */
    if (!g_mouse_buttons && !pending_active() &&
        !hle_android_native_button_pending()) {
        g_mouse_x = x; g_mouse_y = y;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe SetCursorPos %d,%d -> %d,%d logical=%08X down=%d",
            x, y, g_mouse_x, g_mouse_y, g_mouse_buttons, g_mouse_down);
#endif
    c->eax = 1;
}
/* GetCursorPos already answers in client coordinates and Win32
 * ScreenToClient/ClientToScreen are no-ops here, so the pair stays
 * self-consistent.  Log the guest point to show whether that assumption still
 * holds when the window origin is not zero. */
static void u_screen_to_client(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 8)) {
        int32_t x = (int32_t)rd32g(p), y = (int32_t)rd32g(p + 4);
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (x != lx || y != ly) {
            RES_LOG("ScreenToClient(%d,%d) -> %d,%d (win origin %d,%d)",
                    x, y, x, y, g_win_x, g_win_y);
            lx = x; ly = y;
        }
    }
    c->eax = 1;
}
static void u_client_to_screen(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 8)) {
        int32_t x = (int32_t)rd32g(p), y = (int32_t)rd32g(p + 4);
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (x != lx || y != ly) {
            RES_LOG("ClientToScreen(%d,%d) -> %d,%d (win origin %d,%d)",
                    x, y, x, y, g_win_x, g_win_y);
            lx = x; ly = y;
        }
    }
    c->eax = 1;
}
static void u_get_window_long(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int32_t index = (int32_t)arg32(c, 1);
    /* GWL_USERDATA / GWLP_USERDATA are -21 (0xFFFFFFEB).  The window
     * procedure reads it on every message to find its UI object.  The engine
     * creates a second main-class window when a campaign mission starts, and
     * that window has its own object; answer from the per-window table, with
     * the process-wide main slot only for hwnd 0. */
    uint32_t value = 0;
    if (index == -21) {
        if (!hwnd) {
            value = g_main_userdata;
        } else if (!hle_window_userdata(hwnd, &value) &&
                   hwnd == g_main_hwnd) {
            value = g_main_userdata;
        }
    }
    c->eax = value;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (index == -21 && hwnd && !value) {
        static unsigned n;
        if (n++ < 8)
            fprintf(stderr, "[ui] GWL_USERDATA(%08X) -> 0 main=%08X\n",
                    hwnd, g_main_hwnd);
    }
#endif
}
static void u_set_window_long(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int32_t index = (int32_t)arg32(c, 1);
    uint32_t value = arg32(c, 2);
    uint32_t old = 0;
    if (index == -21) {
        if (!hwnd) {
            old = g_main_userdata;
            g_main_userdata = value;
        } else {
            uint32_t prev = 0;
            if (hle_window_set_userdata(hwnd, value, &prev)) {
                old = prev;
                if (hwnd == g_main_hwnd) g_main_userdata = value;
            } else if (hwnd == g_main_hwnd) {
                old = g_main_userdata;
                g_main_userdata = value;
            }
        }
    }
    c->eax = old;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (index == -21)
        fprintf(stderr, "[ui] SetWindowLongA(%08X, -21, %08X) old=%08X\n",
                hwnd, value, old);
#endif
}
/* Class-long values belong to the real window class, which this host does not
 * have.  They must not share the window-long path: GWL_USERDATA is index -21,
 * so a SetClassLongA carrying that index would overwrite the object pointer the
 * window procedure reads on every message.  Real Windows rejects the index and
 * leaves the window data alone, and so does this. */
static void u_get_class_long(CPU *c) { (void)c; c->eax = 0; }
static void u_set_class_long(CPU *c) { (void)c; c->eax = 0; }
static void u_get_window_text(CPU *c)
{
    uint32_t buf = arg32(c, 1), n = arg32(c, 2);
    if (buf && n && guest_ok(buf, n)) ((char *)(uintptr_t)guest_host_ptr(buf))[0] = 0;
    c->eax = 0;
}
static void u_get_window_text_length(CPU *c) { (void)c; c->eax = 0; }
static void u_set_window_text(CPU *c) { (void)c; c->eax = 1; }
static void u_message_beep(CPU *c) { (void)c; c->eax = 1; }
static void u_is_window_visible(CPU *c) { (void)c; c->eax = 1; }
static void u_is_window_enabled(CPU *c) { (void)c; c->eax = 1; }

/* --- display modes -------------------------------------------------------
 * The game treats the display as a desktop with a list of modes, while the
 * Android app has one surface whose size is the device screen.  Keep one
 * table, in this file, and let both the USER32 HLE and the D3D9 adapter read
 * it.  The table is deliberately device-relative rather than a list of PC
 * resolutions: heights start at 360 pixels and grow in 180-pixel steps to the
 * native surface height, with the width chosen so the aspect ratio always
 * matches the window.  The native height is always the final entry.
 *
 * Offsets below are those of DEVMODEA on 32-bit Windows: dmSize 36, dmFields
 * 40, dmBitsPerPel 104, dmPelsWidth 108, dmPelsHeight 112,
 * dmDisplayFrequency 120. */
#define DISPLAY_MODE_MIN_HEIGHT 360u
#define DISPLAY_MODE_HEIGHT_STEP 180u
#define DISP_CHANGE_BADMODE 0xFFFFFFFEu

static uint32_t g_screen_w = 800, g_screen_h = 600;
static int      g_screen_known;
static uint32_t g_display_generation = 1;
static uint32_t g_display_w = 800, g_display_h = 600;
static int      g_display_known;
static int      g_guest_started;
/* Half-resolution grid rendering (present_scale = half).  The mode table keeps
 * the full device list plus the exact half extent, because a runtime choice of
 * any other mode is the documented way to leave the grid.  The half flag only
 * changes the default mode and which present path runs. */
static int      g_half_resolution;
/* Set after the guest's first successful Present.  Before that, startup mode
 * requests keep the forced half; after it, a different mode is a user choice. */
static int      g_guest_presented;
#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6 denominator: see wc3_frame_count.h. */
static unsigned long long g_present_frames;
#endif
static hle_android_grid_disabled_fn g_grid_disabled_cb;

/* 1.27-only fixup, implemented by the widescreen wrapper object.  The weak
 * reference stays zero on the 1.26 image, so that build is untouched. */
#if defined(__GNUC__)
extern void hle_widescreen127_client_size_changed(void) __attribute__((weak));
#endif

#define DM_BITSPERPEL        0x00040000u
#define DM_PELSWIDTH         0x00080000u
#define DM_PELSHEIGHT        0x00100000u
#define DM_DISPLAYFREQUENCY  0x00400000u

static void ensure_screen_known(void)
{
    if (!g_screen_known) {
        /* The shell can reach enumeration before native_activity gets a
         * surface; use the same 800x600 the old fixed window used. */
        g_screen_w = 800;
        g_screen_h = 600;
        g_screen_known = 1;
    }
}

static uint32_t display_mode_count_for_screen(void)
{
    uint32_t native = g_screen_h ? g_screen_h : 600u;
    if (native <= DISPLAY_MODE_MIN_HEIGHT) return 1u;
    uint32_t count = 1u + (native - DISPLAY_MODE_MIN_HEIGHT +
                           DISPLAY_MODE_HEIGHT_STEP - 1u) /
                              DISPLAY_MODE_HEIGHT_STEP;
    if (count > HLE_ANDROID_DISPLAY_MODE_MAX)
        count = HLE_ANDROID_DISPLAY_MODE_MAX;
    return count;
}

/* The full device mode table.  Kept separate from the public enumerator so a
 * half-resolution run can append the exact half extent when the step table
 * does not already contain it, without losing the table it was derived from. */
static int display_mode_full_for_index(uint32_t index, uint32_t *w,
                                       uint32_t *h)
{
    ensure_screen_known();
    uint32_t count = display_mode_count_for_screen();
    if (index >= count) return 0;
    uint32_t hh = DISPLAY_MODE_MIN_HEIGHT + index * DISPLAY_MODE_HEIGHT_STEP;
    /* The final entry is the native height even when it is not on the step
     * grid (for example 600 on an 800x600 shell window). */
    if (hh > g_screen_h || index + 1u == count) hh = g_screen_h;
    uint64_t ww = ((uint64_t)hh * (uint64_t)g_screen_w) /
                  (g_screen_h ? (uint64_t)g_screen_h : 1u);
    if (!ww) ww = 1;
    if (w) *w = (uint32_t)ww;
    if (h) *h = hh;
    return 1;
}

static int display_mode_full_has(uint32_t width, uint32_t height)
{
    uint32_t count = display_mode_count_for_screen();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (display_mode_full_for_index(i, &w, &h) && w == width &&
            h == height)
            return 1;
    }
    return 0;
}

/* The half-resolution grid mode.  Nearest 2x is exact only when the guest
 * extent is exactly half the surface on both axes, so an even surface halves
 * directly: 2400x1080 -> 1200x540, 1600x900 -> 800x450.  That is better than
 * the 180-pixel table step, which would pick 640x360 for a 900-line screen and
 * leave a 2.5x compositor scale.  An odd surface has no exact half; the largest
 * table entry at or below half is used and the present plan sends it to the
 * compositor. */
static int half_display_mode(uint32_t *w, uint32_t *h)
{
    ensure_screen_known();
    if ((g_screen_w % 2u) == 0u && (g_screen_h % 2u) == 0u) {
        uint32_t hw = g_screen_w / 2u;
        uint32_t hh = g_screen_h / 2u;
        if (hh >= DISPLAY_MODE_MIN_HEIGHT) {
            if (w) *w = hw;
            if (h) *h = hh;
            return 1;
        }
    }

    uint32_t count = display_mode_count_for_screen();
    uint32_t target_h = g_screen_h / 2u;
    for (uint32_t i = count; i-- > 0u;) {
        uint32_t mw, mh;
        if (display_mode_full_for_index(i, &mw, &mh) && mh <= target_h) {
            if (w) *w = mw;
            if (h) *h = mh;
            return 1;
        }
    }
    return display_mode_full_for_index(count - 1u, w, h);
}

void hle_android_set_screen_size(uint32_t width, uint32_t height)
{
    if (!width || !height) return;
    int changed = !g_screen_known || width != g_screen_w || height != g_screen_h;
    g_screen_w = width;
    g_screen_h = height;
    g_screen_known = 1;
    if (changed) g_display_generation++;
    if (changed || !g_display_known) {
        uint32_t dw, dh;
        hle_android_default_display_mode(&dw, &dh);
        hle_android_select_display_mode(dw, dh);
    }
    SCALE_LOG("hle: screen=%ux%u gen=%u current=%ux%u half=%d changed=%d",
              g_screen_w, g_screen_h, g_display_generation, g_display_w,
              g_display_h, g_half_resolution, changed);
    RES_LOG("screen %ux%u gen=%u current=%ux%u", g_screen_w, g_screen_h,
            g_display_generation, g_display_w, g_display_h);
}

uint32_t hle_android_display_generation(void) { return g_display_generation; }

uint32_t hle_android_display_mode_count(void)
{
    ensure_screen_known();
    uint32_t full = display_mode_count_for_screen();
    if (!g_half_resolution) return full;
    uint32_t hw = 0, hh = 0;
    if (!half_display_mode(&hw, &hh)) return full;
    if (display_mode_full_has(hw, hh)) return full;
    return full < HLE_ANDROID_DISPLAY_MODE_MAX ? full + 1u : full;
}

uint32_t hle_android_display_refresh_rate(void) { return 60u; }

void hle_android_set_half_resolution(int enabled)
{
    SCALE_LOG("hle: half_resolution=%d screen=%ux%u known=%d presented=%d",
              enabled ? 1 : 0, g_screen_w, g_screen_h, g_screen_known,
              g_guest_presented);
    g_half_resolution = enabled ? 1 : 0;
    /* A new half-resolution launch starts a fresh contract.  Leaving the
     * previous session's "a frame was presented" bit set would let a stale
     * native restart mode win over the forced half before the first frame. */
    if (enabled) g_guest_presented = 0;
}

int hle_android_half_resolution(void) { return g_half_resolution; }

#if WC3_DEBUG && WC3_DEBUG_PERF
/* P0.1: frame-time histogram.  Present is the one frame boundary shared by
 * the device and swapchain paths, so the probe sits beside the existing
 * present counter.  Buckets are 0.1 ms; a pause longer than 1 s drops the
 * partial window, so a level load cannot stretch p99 or FPS.  One line every
 * 512 frames.  Release has neither the state nor the call (BV-5.1). */
#define HLE_PERF_BUCKETS 1000u
#define HLE_PERF_WINDOW  512u

static unsigned long long g_perf_last_ns;
static unsigned long long g_perf_window_ns;
static unsigned long long g_perf_hist[HLE_PERF_BUCKETS];
static unsigned long long g_perf_frames;

static unsigned long long perf_now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (unsigned long long)now.tv_sec * 1000000000ull +
           (unsigned long long)now.tv_nsec;
}

static unsigned perf_bucket(unsigned long long total, unsigned pct)
{
    unsigned long long want = (total * pct + 99ull) / 100ull;
    unsigned long long seen = 0ull;

    if (!want) want = 1ull;
    for (unsigned i = 0; i < HLE_PERF_BUCKETS; ++i) {
        seen += g_perf_hist[i];
        if (seen >= want) return i;
    }
    return HLE_PERF_BUCKETS - 1u;
}

static void perf_dump(unsigned long long now_ns)
{
    unsigned long long elapsed = now_ns - g_perf_window_ns;
    unsigned p50 = perf_bucket(g_perf_frames, 50);
    unsigned p95 = perf_bucket(g_perf_frames, 95);
    unsigned p99 = perf_bucket(g_perf_frames, 99);
    unsigned last = HLE_PERF_BUCKETS - 1u;

    while (last > 0 && g_perf_hist[last] == 0) --last;
    fprintf(stderr,
            "[perf] frames=%llu fps=%.2f p50=%.1f p95=%.1f p99=%.1f "
            "max=%.1f\n",
            g_perf_frames,
            elapsed ? (double)g_perf_frames * 1e9 / (double)elapsed : 0.0,
            (double)p50 * 0.1, (double)p95 * 0.1, (double)p99 * 0.1,
            (double)last * 0.1);

    memset(g_perf_hist, 0, sizeof g_perf_hist);
    g_perf_frames = 0;
    g_perf_window_ns = now_ns;
}

static void perf_note_present(void)
{
    unsigned long long now = perf_now_ns();

    if (g_perf_last_ns && now - g_perf_last_ns < 1000000000ull) {
        unsigned long long dt = now - g_perf_last_ns;
        unsigned idx = (unsigned)(dt / 100000ull);

        if (idx >= HLE_PERF_BUCKETS) idx = HLE_PERF_BUCKETS - 1u;
        if (g_perf_frames == 0) g_perf_window_ns = g_perf_last_ns;
        ++g_perf_hist[idx];
        if (++g_perf_frames >= HLE_PERF_WINDOW) perf_dump(now);
    } else {
        /* Pause: drop the partial window instead of counting the gap. */
        memset(g_perf_hist, 0, sizeof g_perf_hist);
        g_perf_frames = 0;
    }
    g_perf_last_ns = now;
}
#endif

void hle_android_note_present(void)
{
    g_guest_presented = 1;
#if WC3_DEBUG && WC3_DEBUG_PERF
    perf_note_present();
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++g_present_frames;
#endif
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    /* Sampling on the frame boundary is what makes the heap numbers
     * comparable with the frame counters the other CP probes print. */
    if ((++g_hp_frames & 255ull) == 0ull) hp_report();
#endif
}
int hle_android_guest_presented(void) { return g_guest_presented; }

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6: frames are the denominator of the direct-touch measurement, so the
 * counter lives where Present already reports (device and swapchain both call
 * hle_android_note_present).  Release has neither the counter nor the
 * accessor. */
unsigned long long wc3_present_frames(void) { return g_present_frames; }

void wc3_pump_counts(unsigned long long *get_calls,
                     unsigned long long *peek_calls)
{
    if (get_calls) *get_calls = g_pump_get_calls;
    if (peek_calls) *peek_calls = g_pump_peek_calls;
}
#endif

void hle_android_set_grid_disabled_callback(hle_android_grid_disabled_fn fn)
{
    g_grid_disabled_cb = fn;
}

/* User-visible escape hatch: the game's Video options won a resolution change.
 * Turn the half contract off before the new mode is applied; otherwise the
 * present pass would keep nearest-scaling the old half extent into the new
 * one.  retire() only unpublishes -- DXVK may still own a swap chain on the
 * retired reader -- and DXVK rebuilds its presenter on the real window at the
 * next Present.  The host hides the grid layer and persists the option off. */
static void hle_android_disable_half_resolution(uint32_t width, uint32_t height)
{
    if (!g_half_resolution) return;
    g_half_resolution = 0;
    wc3_present_target_set_half_grid(0);
    wc3_present_target_retire();
    SCALE_LOG("hle: half grid disabled at %ux%u; target retired", width, height);
    RES_LOG("half grid disabled at runtime; returning to system scaling");
    if (g_grid_disabled_cb) g_grid_disabled_cb(width, height);
}

int hle_android_display_mode(uint32_t index, uint32_t *width, uint32_t *height)
{
    ensure_screen_known();
    uint32_t full = display_mode_count_for_screen();
    if (!g_half_resolution)
        return display_mode_full_for_index(index, width, height);

    uint32_t hw = 0, hh = 0;
    if (!half_display_mode(&hw, &hh))
        return display_mode_full_for_index(index, width, height);
    if (display_mode_full_has(hw, hh))
        return display_mode_full_for_index(index, width, height);
    if (index == full && full < HLE_ANDROID_DISPLAY_MODE_MAX) {
        if (width) *width = hw;
        if (height) *height = hh;
        return 1;
    }
    return display_mode_full_for_index(index, width, height);
}

int hle_android_default_display_mode(uint32_t *width, uint32_t *height)
{
    if (g_half_resolution) return half_display_mode(width, height);
    uint32_t count = display_mode_count_for_screen();
    return display_mode_full_for_index(count - 1u, width, height);
}

int hle_android_current_display_mode(uint32_t *width, uint32_t *height)
{
    if (g_display_known) {
        if (width) *width = g_display_w;
        if (height) *height = g_display_h;
        return 1;
    }
    return hle_android_default_display_mode(width, height);
}

int hle_android_display_mode_supported(uint32_t width, uint32_t height)
{
    uint32_t count = hle_android_display_mode_count();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (hle_android_display_mode(i, &w, &h) && w == width && h == height)
            return 1;
    }
    return 0;
}

int hle_android_select_display_mode(uint32_t width, uint32_t height)
{
    int index = -1;
    uint32_t count = hle_android_display_mode_count();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (hle_android_display_mode(i, &w, &h) && w == width && h == height) {
            index = (int)i;
            break;
        }
    }
    int changed = !g_display_known || g_display_w != width ||
                  g_display_h != height || g_win_w != width || g_win_h != height;
    if (changed) g_display_generation++;
    g_display_w = width;
    g_display_h = height;
    g_display_known = 1;
    /* The guest-visible client rectangle follows the selected mode even when
     * the game never calls SetWindowPos (the Android window has no real frame).
     * With the present pass active this is also the extent DXVK's producer
     * surface follows, so DXVK's swap chain follows the mode and its blitter
     * copies the back buffer 1:1 instead of rescaling it.  Boot owns the first
     * target (app_boot resolves the launch override before DXVK starts), so
     * only runtime changes are applied here. */
    g_win_w = width;
    g_win_h = height;
    SCALE_LOG("hle: select %ux%u -> %ux%u index=%d changed=%d started=%d "
              "half=%d screen=%ux%u",
              width, height, g_display_w, g_display_h, index, changed,
              g_guest_started, g_half_resolution, g_screen_w, g_screen_h);
    if (g_guest_started)
        wc3_present_target_ensure(width, height, g_screen_w, g_screen_h);
    if (changed && g_guest_started && g_game_module_mapped) {
#if defined(__GNUC__)
        if (hle_widescreen127_client_size_changed)
            hle_widescreen127_client_size_changed();
#endif
    }
    if (index >= 0) {
        RES_LOG("select %ux%u -> mode %d (height %u/%u)", width, height, index,
                height, g_screen_h);
        return 1;
    }
    RES_LOG("select %ux%u -> not in device mode table", width, height);
    return 0;
}

int hle_android_request_display_mode(uint32_t width, uint32_t height)
{
    SCALE_LOG("hle: request %ux%u half=%d presented=%d current=%ux%u",
              width, height, g_half_resolution, g_guest_presented, g_display_w,
              g_display_h);
    if (!hle_android_display_mode_supported(width, height)) {
        RES_LOG("request %ux%u -> not in device mode table", width, height);
        SCALE_LOG("hle: request %ux%u rejected by mode table", width, height);
        return 0;
    }

    if (g_half_resolution) {
        uint32_t hw = 0, hh = 0;
        if (half_display_mode(&hw, &hh) &&
            (width != hw || height != hh)) {
            if (!g_guest_presented) {
                /* The game has not shown a frame yet: a saved native mode or a
                 * hardcoded fallback must not steal the launch from the grid.
                 * Keep half and report success so the caller does not enter a
                 * fallback loop. */
                RES_LOG("startup mode %ux%u -> keep half %ux%u", width, height,
                        hw, hh);
                SCALE_LOG("hle: startup request %ux%u -> keep half %ux%u",
                          width, height, hw, hh);
                return hle_android_select_display_mode(hw, hh);
            }
            /* In-game Video options won: the grid and the exact 2x path turn
             * off, and the selected mode is then presented through the normal
             * compositor scale (smoothing included). */
            RES_LOG("runtime mode %ux%u -> disable half grid", width, height);
            SCALE_LOG("hle: runtime request %ux%u -> disable half", width,
                      height);
            hle_android_disable_half_resolution(width, height);
        }
    }

    return hle_android_select_display_mode(width, height);
}

static void u_get_system_metrics(CPU *c)
{
    uint32_t index = arg32(c, 0);
    uint32_t w, h;
    if (!hle_android_current_display_mode(&w, &h)) { w = 800; h = 600; }
    switch (index) {
    case 0:  /* SM_CXSCREEN */
    case 61: /* SM_CXMAXIMIZED */
    case 78: /* SM_CXVIRTUALSCREEN */
        c->eax = w;
        break;
    case 1:  /* SM_CYSCREEN */
    case 62: /* SM_CYMAXIMIZED */
    case 79: /* SM_CYVIRTUALSCREEN */
        c->eax = h;
        break;
    case 80: /* SM_CMONITORS */
        c->eax = 1;
        break;
    default:
        /* The old HLE answered 800 to every metric.  Keep that for the
         * unrelated metrics so this change only affects screen geometry. */
        c->eax = 800;
        break;
    }
    RES_LOG("GetSystemMetrics(%u) -> %u (screen %ux%u)", index, c->eax, w, h);
}

static void u_enum_display_settings(CPU *c)
{
    uint32_t num = arg32(c, 1), dm = arg32(c, 2);
    uint32_t w = 0, h = 0, hz = hle_android_display_refresh_rate();
    if (!dm || !guest_ok(dm, 156)) { c->hle_last_error = 0; c->eax = 0; return; }
    if (num == 0xFFFFFFFFu || num == 0xFFFFFFFEu) {
        /* ENUM_CURRENT_SETTINGS and ENUM_REGISTRY_SETTINGS.  The game reads
         * ENUM_CURRENT_SETTINGS before its hardcoded fallback table; returning
         * false there leaves uninitialised stack values in its mode globals. */
        if (!hle_android_current_display_mode(&w, &h)) {
            hle_android_default_display_mode(&w, &h);
        }
    } else if (!hle_android_display_mode(num, &w, &h)) {
        c->hle_last_error = 0;
        c->eax = 0;
        RES_LOG("EnumDisplaySettingsA(%u) -> none", num);
        return;
    }
    memset((void *)(uintptr_t)guest_host_ptr(dm), 0, 156);
    wr16g(dm + 36, 156);
    wr32g(dm + 40, DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY);
    wr32g(dm + 104, 32);
    wr32g(dm + 108, w);
    wr32g(dm + 112, h);
    wr32g(dm + 120, hz);
    c->eax = 1;
    RES_LOG("EnumDisplaySettingsA(%u) -> %ux%u@%u", num, w, h, hz);
}

static void u_enum_display_devices(CPU *c)
{
    uint32_t num = arg32(c, 1), dev = arg32(c, 2);
    if (num != 0 || !dev || !guest_ok(dev, 32)) { c->eax = 0; return; }
    memset((void *)(uintptr_t)guest_host_ptr(dev), 0, 32);
    memcpy((void *)(uintptr_t)guest_host_ptr(dev), "\\\\.\\DISPLAY1", 13);
    c->eax = 1;
}

static void u_change_display_settings(CPU *c)
{
    uint32_t dm = arg32(c, 0);
    uint32_t flags = arg32(c, 1);
    if (!dm) {
        /* ChangeDisplaySettings(NULL, 0) means "back to the desktop".  There
         * is no separate desktop on Android, so keep the selected mode. */
        RES_LOG("ChangeDisplaySettings(NULL, %u) -> keep %ux%u",
                flags, g_display_w, g_display_h);
        c->eax = 0;
        return;
    }
    if (!guest_ok(dm, 156)) { c->eax = DISP_CHANGE_BADMODE; return; }
    uint32_t w = rd32g(dm + 108), h = rd32g(dm + 112);
    if (!w || !h) { c->eax = 0; return; }
    int supported = hle_android_display_mode_supported(w, h);
    if (!supported) {
        /* The game's hardcoded fallback table is 800x600 and 640x480.  Those
         * must fail here, otherwise the fallback replaces the device-relative
         * mode that EnumDisplaySettings(ENUM_CURRENT_SETTINGS) just returned. */
        c->eax = DISP_CHANGE_BADMODE;
        RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> BADMODE", w, h, flags);
        return;
    }
    if (!(flags & 0x00000002u)) { /* CDS_TEST */
        if (!hle_android_request_display_mode(w, h)) {
            c->eax = DISP_CHANGE_BADMODE;
            RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> apply failed",
                    w, h, flags);
            return;
        }
    }
    c->eax = 0;
    RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> ok%s", w, h, flags,
            (flags & 0x00000002u) ? " (test)" : "");
}

static void u_system_parameters_info(CPU *c) { (void)c; c->eax = 1; }
static void u_get_menu(CPU *c) { c->eax = 0; }
static void u_create_menu(CPU *c) { c->eax = 0x00060000u + (g_fake_next += 4); }
static void u_destroy_menu(CPU *c) { (void)c; c->eax = 1; }
static void u_get_menu_item_count(CPU *c) { (void)c; c->eax = 0; }
static void u_open_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_close_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_empty_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_get_clipboard_data(CPU *c) { (void)c; c->eax = 0; }
static void u_set_clipboard_data(CPU *c) { (void)c; c->eax = 1; }
static void u_set_capture(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef("probe SetCapture logical=%08X down=%d",
                                    g_mouse_buttons, g_mouse_down);
#endif
    (void)c;
    c->eax = 0;
}
static void u_release_capture(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef("probe ReleaseCapture logical=%08X down=%d",
                                    g_mouse_buttons, g_mouse_down);
#endif
    (void)c;
    c->eax = 1;
}
static void u_window_from_point(CPU *c) { (void)c; c->eax = 0; }

static void g_create_solid_brush(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_get_stock_object(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_select_object(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_delete_object(CPU *c) { (void)c; c->eax = 1; }
static void g_set_bk_mode(CPU *c) { (void)c; c->eax = 1; }
static void g_set_text_color(CPU *c) { (void)c; c->eax = 1; }
static void g_get_text_extent(CPU *c) { u_get_text_extent(c); }

/* --- registry -----------------------------------------------------------
 * A flat in-memory store.  The launcher opens its settings key and reads the
 * values it wrote last time; when every open fails it silently falls back to
 * defaults, and at least one of those defaults leaves the archive-selection
 * table empty (0x6FD3C650), which is fatal.  Keys therefore have to open and
 * values have to round-trip. */
#define REG_MAX 64
typedef struct {
    char key[96];
    char name[64];
    uint32_t type;
    uint32_t len;
    unsigned char data[512];
    int used;
} RegVal;
static RegVal g_reg[REG_MAX];

static RegVal *reg_find(const char *key, const char *name)
{
    for (int i = 0; i < REG_MAX; i++)
        if (g_reg[i].used && !strcasecmp(g_reg[i].key, key) && !strcasecmp(g_reg[i].name, name))
            return &g_reg[i];
    return NULL;
}

static RegVal *reg_slot(const char *key, const char *name)
{
    RegVal *v = reg_find(key, name);
    if (v) return v;
    for (int i = 0; i < REG_MAX; i++) {
        if (!g_reg[i].used) {
            g_reg[i].used = 1;
            snprintf(g_reg[i].key, sizeof g_reg[i].key, "%s", key);
            snprintf(g_reg[i].name, sizeof g_reg[i].name, "%s", name);
            g_reg[i].type = 1;
            g_reg[i].len = 0;
            return &g_reg[i];
        }
    }
    return NULL;
}

/* The handle encodes the index into g_reg of the *key*, not of a value, so a
 * key handle stays valid while values are added. */
#define REG_HKEY_BASE 0x00030000u
/* The subkey most recently opened.  Queries and writes resolve against it, so
 * "Video\reswidth" and "Misc\reswidth" stay distinct. */
static char g_reg_key[96] = "Software\\Blizzard Entertainment\\Warcraft III";

/* Only the game's own subtree exists.  Answering "open" for every key would
 * also turn off the launcher's first-run detection for unrelated keys, which
 * decides whether it writes its defaults. */
static int reg_is_ours(const char *sub)
{
    if (!sub) return 0;
    while (*sub == '\\') sub++;
    return !strncasecmp(sub, "Software\\Blizzard Entertainment\\Warcraft III",
                        strlen("Software\\Blizzard Entertainment\\Warcraft III"));
}

static void a_reg_open_key(CPU *c)
{
    const char *sub = gstr(arg32(c, 1));
    uint32_t out = arg32(c, 4);
    if (!reg_is_ours(sub)) {
#if WC3_DEBUG
        fprintf(stderr, "[reg] RegOpenKeyExA(\"%s\") -> not ours\n", sub);
#endif
        c->hle_last_error = 2;
        c->eax = 2;
        return;
    }
    snprintf(g_reg_key, sizeof g_reg_key, "%s", sub);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegOpenKeyExA(\"%s\")\n", g_reg_key);
#endif
    if (out && guest_ok(out, 4)) wr32g(out, REG_HKEY_BASE);
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_query_value(CPU *c)
{
    const char *name = gstr(arg32(c, 1));
    uint32_t ptype = arg32(c, 3), buf = arg32(c, 4), plen = arg32(c, 5);
    RegVal *v = reg_find(g_reg_key, name);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegQueryValueExA(\"%s\") -> %s\n", name, v ? "found" : "missing");
#endif
    if (!v) { c->hle_last_error = 2; c->eax = 2; return; }
    if (ptype && guest_ok(ptype, 4)) wr32g(ptype, v->type);
    if (!buf || !plen || !guest_ok(plen, 4)) { c->eax = 0; return; }
    uint32_t cap = rd32g(plen);
    uint32_t n = v->len < cap ? v->len : cap;
    if (guest_ok(buf, n)) memcpy((void *)(uintptr_t)guest_host_ptr(buf), v->data, n);
    wr32g(plen, v->len);
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_set_value(CPU *c)
{
    const char *name = gstr(arg32(c, 1));
    uint32_t type = arg32(c, 2), data = arg32(c, 4), len = arg32(c, 5);
    RegVal *v = reg_slot(g_reg_key, name);
    if (!v) { c->hle_last_error = 8; c->eax = 8; return; }
    v->type = type;
    v->len = len > sizeof v->data ? (uint32_t)sizeof v->data : len;
    if (data && guest_ok(data, v->len)) memcpy(v->data, guest_host_ptr(data), v->len);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegSetValueExA(\"%s\") len=%u\n", name, len);
#endif
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_create_key(CPU *c)
{
    const char *sub = gstr(arg32(c, 1));
    uint32_t disp = arg32(c, 3), out = arg32(c, 4);
    (void)disp;
    if (sub && *sub) snprintf(g_reg_key, sizeof g_reg_key, "%s", sub);
    if (out && guest_ok(out, 4)) wr32g(out, REG_HKEY_BASE);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegCreateKeyExA(\"%s\")\n", g_reg_key);
#endif
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_close_key(CPU *c) { (void)c; c->hle_last_error = 0; c->eax = 0; }

/* A fresh Windows install has the game's Sound key populated by the
 * installer/first run.  The Android registry starts empty, so every setting
 * read would otherwise look "missing" and the game would use its silent
 * defaults.  Seed the same sane defaults a normal user has: music and effects
 * on, positional/environmental audio on, both volumes at 100%.  Do not seed
 * "nosoundwarn": the sound path is real now, so the game's own failure panel
 * must be allowed to appear if initialization ever regresses.  The one
 * exception is the product sound switch below: with sound turned off there is
 * no device on purpose, and the panel must not park the game. */
static void reg_seed_sound_defaults(void)
{
    static const struct { const char *name; uint32_t value; } d[] = {
        { "music",         1 },
        { "musicvolume",   100 },
        { "sfx",           1 },
        { "sfxvolume",     100 },
        { "ambient",       1 },
        { "movement",      1 },
        { "unit",          1 },
        { "positional",    1 },
        { "environmental", 1 },
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             d[i].name);
        if (!v) continue;
        v->type = 4;             /* REG_DWORD */
        v->len = 4;
        memset(v->data, 0, sizeof v->data);
        v->data[0] = d[i].value;
    }
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    /* WC3_NOSOUND=1 is the diagnostic companion to the -nosound command-line
     * switch above.  It does not pretend sound succeeded; it only suppresses
     * the game's own failure panel so a map-load investigation is not parked
     * on a modal dialog when Miles cannot open a device. */
    const char *ns = getenv("WC3_NOSOUND");
    if (ns && *ns && strcmp(ns, "0")) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             "nosoundwarn");
        if (v) {
            v->type = 4;         /* REG_DWORD */
            v->len = 4;
            memset(v->data, 0, sizeof v->data);
            v->data[0] = 1;
        }
    }
#endif
    /* The launch settings can turn sound off.  The guest then has no audio
     * device at all, so Miles cannot open one: seed the game's own
     * "nosoundwarn" flag, otherwise the missing device parks the game on its
     * sound failure panel.  This is a product decision and not a diagnostic,
     * so it is compiled into every build. */
    const char *product_sound = getenv("WC3_SOUND");
    if (product_sound && *product_sound && strcmp(product_sound, "0") == 0) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             "nosoundwarn");
        if (v) {
            v->type = 4;         /* REG_DWORD */
            v->len = 4;
            memset(v->data, 0, sizeof v->data);
            v->data[0] = 1;
        }
    }
}

/* The Android registry is in memory and starts empty.  Without a Video key
 * the launcher falls back to 800x600 before it ever asks D3D9, so seed the
 * mode app_boot selected (the launcher override or the native surface) plus
 * the colour/refresh fields a normal Windows install has.  The game's own
 * resolution menu overwrites these at run time; only the initial value
 * matters here.
 *
 * lockfb is a DWORD on the Windows reference install and is 0 there.  The
 * Android backend has to present the same value before the launcher reads
 * the Video key; otherwise the missing value takes the launcher down its
 * default path. */
static void reg_seed_resolution_defaults(void)
{
    uint32_t w = 0, h = 0;
    /* app_boot selects an explicit launch mode before this seed runs.  Use the
     * selected mode so the guest does not immediately change back to native. */
    if (!hle_android_current_display_mode(&w, &h) &&
        !hle_android_default_display_mode(&w, &h)) return;
    static const struct { const char *name; uint32_t value; } d[] = {
        { "reswidth",     0 },
        { "resheight",    0 },
        { "colordepth",   32 },
        { "refreshrate",  60 },
        { "adapter",      0 },
        { "lockfb",       0 },
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) {
        uint32_t value = d[i].value;
        if (!strcmp(d[i].name, "reswidth")) value = w;
        if (!strcmp(d[i].name, "resheight")) value = h;
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Video",
                             d[i].name);
        if (!v) continue;
        v->type = 4;             /* REG_DWORD */
        v->len = 4;
        memset(v->data, 0, sizeof v->data);
        memcpy(v->data, &value, 4);
    }
    RES_LOG("registry video default %ux%u colour=32 refresh=60", w, h);
}

static void a_get_user_name(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *s = "player";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        if (n >= 4) wr32g(n, (uint32_t)len + 1);
    }
    c->eax = 1;
}

static void s_shell_execute(CPU *c)
{
#if WC3_DEBUG
    fprintf(stderr, "[sh] ShellExecuteA(\"%s\")\n", gstr(arg32(c, 2)));
#endif
    c->eax = 0;
}

/* ------------------------------------------------------------------ */
/* Direct3D 9                                                          */
/* ------------------------------------------------------------------ */
/* game.dll does not import d3d9: it calls LoadLibraryA("d3d9.dll") at
 * 6F13FD6D and resolves Direct3DCreate9 with GetProcAddress, so the whole API
 * arrives through the HLE thunk window.  The object model is the host's
 * (runtime/host/hle_d3d9.cpp): one guest vtable per interface, every slot an
 * HLE thunk, `this` in argument 0, __stdcall throughout.
 *
 * What is implemented here is the *null* backend.  It answers the API and
 * reports one fixed adapter so the boot can be followed past DirectX init, and
 * returns D3D_OK for anything that would draw.  The Vulkan backend replaces the
 * bodies, not the plumbing - see docs/ANDROID.md plan step 3. */

#include "d3d9_tables.h"

#define D3D_OK              0x00000000u
#define D3DERR_INVALIDCALL  0x8876086Cu
#define D3DERR_NOTAVAILABLE 0x8876086Au

#define D3D9_KIND_D3D9   0
#define D3D9_KIND_DEVICE 1
#define D3D9_KIND_RES    2

/* Object header, same four dwords the host's make_obj() lays down. */
#define OBJ_VT     0
#define OBJ_KIND   4
#define OBJ_PARENT 8

enum {
    /* 0 means "this thunk is not a d3d9 method slot", so the default op must
     * not be 0 - d3d9_entry uses the table as its validity flag too. */
    OP_NOP = 1,          /* D3D_OK, no output                      */
    OP_QI,               /* hand back the object itself            */
    OP_ADDREF,
    OP_RELEASE,
    OP_ADAPTER_COUNT,
    OP_ADAPTER_IDENT,
    OP_DISPLAY_MODE,
    OP_ADAPTER_MODE_COUNT,
    OP_ENUM_MODES,
    OP_CAPS,
    OP_CREATE_DEVICE,
    OP_TEXTURE_MEM,
    OP_NEWOBJ,           /* write a fresh object of a given iface  */
    OP_SINGLETON,        /* write the d3d9 or the device object    */
    OP_LOCK_RECT,        /* fill D3DLOCKED_RECT with real memory   */
    OP_LOCK_BUFFER       /* fill void **ppbData for Lock()         */
};

static uint32_t g_d3d9_vt[D3D9_IFACE_COUNT];
static uint32_t g_d3d9_d3d_obj, g_d3d9_device_obj;
static int      g_d3d9_ready;
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
static int      g_d3d9_trace;
#endif
static uint8_t  g_d3d9_op[HLE_MAX];
static uint8_t  g_d3d9_iface[HLE_MAX];    /* which interface the slot belongs to */
static uint8_t  g_d3d9_out[HLE_MAX];      /* argument index of the out-pointer */
static uint8_t  g_d3d9_outif[HLE_MAX];    /* interface that argument receives   */

static HleEnt *reg_ent(const char *dll, const char *name, uint16_t ord,
                       HleFn fn, int argc, int cdecl_abi);      /* defined below */
const char *hle_describe(uint32_t thunk);                       /* defined below */

static uint32_t d3d9_obj(uint32_t iface, uint32_t kind, uint32_t parent)
{
    uint32_t o = hle_alloc0(0x10);
    if (!o) return 0;
    wr32g(o + OBJ_VT, g_d3d9_vt[iface]);
    wr32g(o + OBJ_KIND, kind);
    wr32g(o + OBJ_PARENT, parent);
    return o;
}

/* Which interface a Create/Get method hands back, and in which argument
 * (0-based, excluding `this`).  Everything else defaults to D3D_OK. */
static const struct { const char *m; uint8_t iface; uint8_t out; } g_d3d9_outs[] = {
    { "CreateTexture",               D3D9_IFACE_IDirect3DTexture9,        6 },
    { "CreateVolumeTexture",         D3D9_IFACE_IDirect3DVolumeTexture9,  7 },
    { "CreateCubeTexture",           D3D9_IFACE_IDirect3DCubeTexture9,    5 },
    { "CreateVertexBuffer",          D3D9_IFACE_IDirect3DVertexBuffer9,   4 },
    { "CreateIndexBuffer",           D3D9_IFACE_IDirect3DIndexBuffer9,    4 },
    { "CreateRenderTarget",          D3D9_IFACE_IDirect3DSurface9,        6 },
    { "CreateDepthStencilSurface",   D3D9_IFACE_IDirect3DSurface9,        6 },
    { "CreateOffscreenPlainSurface", D3D9_IFACE_IDirect3DSurface9,        4 },
    { "GetBackBuffer",               D3D9_IFACE_IDirect3DSurface9,        3 },
    { "GetRenderTarget",             D3D9_IFACE_IDirect3DSurface9,        1 },
    { "GetDepthStencilSurface",      D3D9_IFACE_IDirect3DSurface9,        0 },
    { "GetSurfaceLevel",             D3D9_IFACE_IDirect3DSurface9,        1 },
    { "GetCubeMapSurface",           D3D9_IFACE_IDirect3DSurface9,        2 },
    { "GetVolumeLevel",              D3D9_IFACE_IDirect3DVolume9,         1 },
    { "CreateStateBlock",            D3D9_IFACE_IDirect3DStateBlock9,     1 },
    { "CreateQuery",                 D3D9_IFACE_IDirect3DQuery9,          1 },
    { "CreateVertexDeclaration",     D3D9_IFACE_IDirect3DVertexDeclaration9, 1 },
    { "CreateVertexShader",          D3D9_IFACE_IDirect3DVertexShader9,   1 },
    { "CreatePixelShader",           D3D9_IFACE_IDirect3DPixelShader9,    1 },
    { "CreateAdditionalSwapChain",   D3D9_IFACE_IDirect3DSwapChain9,      1 },
    { "GetSwapChain",                D3D9_IFACE_IDirect3DSwapChain9,      1 },
    { "GetContainer",                D3D9_IFACE_IDirect3DResource9,       1 },
    { "GetDirect3D",                 D3D9_IFACE_IDirect3D9,               0 },
    { "GetDevice",                   D3D9_IFACE_IDirect3DDevice9,         0 },
};

/* D3DCAPS9 field offsets, so the game's capability checks see a coherent
 * device instead of a zeroed struct (a zero MaxTextureWidth makes it reject
 * the adapter outright). */
#define CAPS_MAXTEXW      88
#define CAPS_MAXTEXH      92
#define CAPS_MAXPRIM     180
#define CAPS_MAXVINDEX   184
#define CAPS_MAXSTREAMS  188
#define CAPS_VSHADER     196
#define CAPS_MAXVCONST   200
#define CAPS_PSHADER     204
#define CAPS_SIZE        212

static void d3d9_fill_caps(uint32_t p)
{
    if (!p || !guest_ok(p, CAPS_SIZE)) return;
    memset((void *)(uintptr_t)guest_host_ptr(p), 0, CAPS_SIZE);
    wr32g(p + 8,  0x00020000u);        /* Caps: D3DCAPS_READ_SCANLINE-ish  */
    wr32g(p + 28, 0x00000020u);        /* DevCaps: D3DDEVCAPS_HWTRANSFORMANDLIGHT */
    wr32g(p + CAPS_MAXTEXW,    2048);
    wr32g(p + CAPS_MAXTEXH,    2048);
    wr32g(p + 96,              256);    /* MaxVolumeExtent */
    wr32g(p + 100,             2048);   /* MaxTextureRepeat */
    wr32g(p + 104,             2048);   /* MaxTextureAspectRatio */
    wr32g(p + 108,             4);      /* MaxAnisotropy */
    wr32g(p + 148,             8);      /* MaxTextureBlendStages */
    wr32g(p + 152,             8);      /* MaxSimultaneousTextures */
    wr32g(p + 156,             0x40u);  /* VertexProcessingCaps */
    wr32g(p + 160,             8);      /* MaxActiveLights */
    wr32g(p + CAPS_MAXPRIM,    0xFFFF);
    wr32g(p + CAPS_MAXVINDEX,  0xFFFF);
    wr32g(p + CAPS_MAXSTREAMS, 16);
    wr32g(p + 192,             256);    /* MaxStreamStride */
    wr32g(p + CAPS_VSHADER,    0xFFFE0101u);  /* vs_1_1, software */
    wr32g(p + CAPS_MAXVCONST,  96);
    wr32g(p + CAPS_PSHADER,    0xFFFFFFFFu);  /* no pixel shaders */
}

static void d3d9_fill_mode(uint32_t p, uint32_t w, uint32_t h)
{
    if (!p || !guest_ok(p, 16)) return;
    wr32g(p + 0, w);
    wr32g(p + 4, h);
    wr32g(p + 8, 60);      /* RefreshRate */
    wr32g(p + 12, 22);     /* D3DFMT_X8R8G8B8 */
}

/* The game enumerates adapter modes with
 * `for (i = 0; EnumAdapterModes(a, fmt, i, &m) == D3D_OK; i++)`, so always
 * returning D3D_OK is an infinite loop: the first run reached mode 0x530C and
 * 21 261 calls before the probe was killed.  A real list with a real end is the
 * whole fix. */
static const struct { uint16_t w, h; } g_d3d9_modes[] = {
    {  640,  480 }, {  800,  600 }, { 1024,  768 }, { 1152,  864 },
    { 1280,  720 }, { 1280,  960 }, { 1280, 1024 }, { 1440,  900 },
    { 1600, 1200 }, { 1920, 1080 },
};
#define D3D9_MODE_COUNT ((unsigned)(sizeof g_d3d9_modes / sizeof g_d3d9_modes[0]))

static void d3d9_fill_ident(uint32_t p)
{
    if (!p || !guest_ok(p, 1100)) return;
    memset((void *)(uintptr_t)guest_host_ptr(p), 0, 1100);
    strcpy((char *)(uintptr_t)guest_host_ptr(p), "wc3-recomp");
    strcpy((char *)(uintptr_t)guest_host_ptr(p + 512), "Android null adapter");
    strcpy((char *)(uintptr_t)guest_host_ptr(p + 1024), "\\\\.\\DISPLAY1");
    wr32g(p + 1064, 0x1414);   /* VendorId */
    wr32g(p + 1068, 0x0001);   /* DeviceId */
}

/* LockRect hands the game a writable pointer, so a null backend still needs
 * real memory behind it: the engine uploads texture data through
 * `D3DLOCKED_RECT.pBits`, and leaving the struct untouched makes it write
 * through whatever was on the caller's stack (round 4: address 1).  One
 * scratch surface is enough - the contents are discarded, and every lock is
 * followed by an unlock before the next one. */
#define D3D9_LOCK_W 1024
#define D3D9_LOCK_H 768
#define D3D9_LOCK_PITCH (D3D9_LOCK_W * 4)
static uint32_t g_d3d9_lock_bits;
/* Vertex/index buffers are locked through void **ppbData, not a D3DLOCKED_RECT.
 * The null backend still has to return writable guest memory: the engine fills
 * every mesh it creates, and leaving the out-pointer untouched writes through
 * whatever was on the stack.  16 MiB covers the meshes loaded during boot. */
#define D3D9_BUFFER_BYTES (16u * 1024u * 1024u)
static uint32_t g_d3d9_buffer_bits;

static void d3d9_entry(CPU *c)
{
    unsigned h = (unsigned)((c->eip - GUEST_HLE_BASE) / HLE_STRIDE);
    if (h >= HLE_MAX || !g_d3d9_op[h]) {
        c->eax = D3DERR_INVALIDCALL;
        return;
    }
    uint32_t self = arg32(c, 0);
    unsigned f = g_d3d9_iface[h];
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if (g_d3d9_trace)
        fprintf(stderr, "[d3d9] %-46s this=%08X a=%08X %08X %08X\n",
                hle_describe(c->eip), self,
                arg32(c, 1), arg32(c, 2), arg32(c, 3));
#endif

    switch (g_d3d9_op[h]) {
    case OP_QI:      c->eax = self ? self : D3DERR_INVALIDCALL; return;
    case OP_ADDREF:  c->eax = 1; return;
    case OP_RELEASE: c->eax = 1; return;
    case OP_ADAPTER_COUNT:     c->eax = 1; return;
    case OP_ADAPTER_MODE_COUNT: c->eax = D3D9_MODE_COUNT; return;
    case OP_TEXTURE_MEM:       c->eax = 256u * 1024u * 1024u; return;
    /* arg32(c, n) counts `this` as n == 0, so parameter k is arg32(c, k + 1).
     * The first cut of this file used the parameter index directly and wrote
     * every out-pointer one slot low: GetDeviceCaps filled address 1,
     * GetAdapterIdentifier filled Flags, and CreateDevice wrote the device into
     * the D3DPRESENT_PARAMETERS struct, leaving *ppDevice null - the game then
     * dereferenced it at 6F142CD4 and died at 0x0. */
    case OP_ADAPTER_IDENT:
        d3d9_fill_ident(arg32(c, 3));            /* GetAdapterIdentifier(a, flags, p) */
        c->eax = D3D_OK; return;
    case OP_DISPLAY_MODE:
        d3d9_fill_mode(arg32(c, f == D3D9_IFACE_IDirect3D9 ? 2 : 1), 1024, 768);
        c->eax = D3D_OK; return;
    case OP_ENUM_MODES: {
        uint32_t i = arg32(c, 3);
        if (i >= D3D9_MODE_COUNT) { c->eax = D3DERR_INVALIDCALL; return; }
        d3d9_fill_mode(arg32(c, 4), g_d3d9_modes[i].w, g_d3d9_modes[i].h);
        c->eax = D3D_OK;
        return;
    }
    case OP_CAPS:
        d3d9_fill_caps(arg32(c, f == D3D9_IFACE_IDirect3D9 ? 3 : 2));
        c->eax = D3D_OK; return;
    case OP_CREATE_DEVICE: {
        uint32_t pp = arg32(c, 6);               /* ppReturnedDeviceInterface */
        if (!g_d3d9_device_obj)
            g_d3d9_device_obj = d3d9_obj(D3D9_IFACE_IDirect3DDevice9, D3D9_KIND_DEVICE, 0);
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        fprintf(stderr, "[d3d9] CreateDevice(adapter=%u type=%u hwnd=%08X flags=%08X) -> %08X\n",
                arg32(c, 1), arg32(c, 2), arg32(c, 3), arg32(c, 4),
                g_d3d9_device_obj);
#endif
        if (pp && guest_ok(pp, 4)) wr32g(pp, g_d3d9_device_obj);
        c->eax = D3D_OK;
        return;
    }
    case OP_SINGLETON: {
        uint32_t pp = arg32(c, g_d3d9_out[h] + 1);
        uint32_t o = (g_d3d9_outif[h] == D3D9_IFACE_IDirect3D9)
                   ? g_d3d9_d3d_obj : g_d3d9_device_obj;
        if (pp && guest_ok(pp, 4)) wr32g(pp, o);
        c->eax = D3D_OK;
        return;
    }
    case OP_NEWOBJ: {
        uint32_t pp = arg32(c, g_d3d9_out[h] + 1);
        uint32_t o = d3d9_obj(g_d3d9_outif[h], D3D9_KIND_RES, g_d3d9_device_obj);
        if (pp && guest_ok(pp, 4)) wr32g(pp, o);
        c->eax = D3D_OK;
        return;
    }
    case OP_LOCK_RECT: {
        /* LockRect(D3DLOCKED_RECT *pLocked, const RECT *pRect, DWORD flags) */
        uint32_t pl = arg32(c, 1);
        if (!g_d3d9_lock_bits)
            g_d3d9_lock_bits = hle_alloc0(D3D9_LOCK_PITCH * D3D9_LOCK_H);
        if (pl && guest_ok(pl, 8)) {
            wr32g(pl, D3D9_LOCK_PITCH);
            wr32g(pl + 4, g_d3d9_lock_bits);
        }
        c->eax = D3D_OK;
        return;
    }
    case OP_LOCK_BUFFER: {
        /* Lock(offset, size, void **ppbData, flags) */
        uint32_t offset = arg32(c, 1);
        uint32_t pp = arg32(c, 3);
        if (!g_d3d9_buffer_bits)
            g_d3d9_buffer_bits = hle_alloc0(D3D9_BUFFER_BYTES);
        if (offset >= D3D9_BUFFER_BYTES)
            offset = 0;
        if (pp && guest_ok(pp, 4))
            wr32g(pp, g_d3d9_buffer_bits + offset);
        c->eax = D3D_OK;
        return;
    }
    default:
        c->eax = D3D_OK;
        return;
    }
}

static void d3d9_build(void)
{
    if (g_d3d9_ready) return;
    g_d3d9_ready = 1;

    for (unsigned f = 0; f < D3D9_IFACE_COUNT; f++) {
        const D3D9Iface *iface = &g_d3d9_ifaces[f];
        uint32_t vt = hle_alloc0(iface->count * 4u);
        g_d3d9_vt[f] = vt;
        for (unsigned i = 0; i < iface->count; i++) {
            const char *mn = iface->methods[i].name;
            char name[96];
            snprintf(name, sizeof name, "%s::%s", iface->name, mn);
            HleEnt *e = reg_ent("d3d9.dll", name, 0, d3d9_entry,
                                iface->methods[i].argc + 1, 0);
            unsigned h = (unsigned)(e - g_hle);

            /* Every object has QueryInterface/AddRef/Release at 0/1/2, and
             * every other slot defaults to "succeed, change nothing". */
            uint8_t op = OP_NOP;
            if (!strcmp(mn, "QueryInterface")) op = OP_QI;
            else if (!strcmp(mn, "AddRef"))    op = OP_ADDREF;
            else if (!strcmp(mn, "Release"))   op = OP_RELEASE;
            else if (!strcmp(mn, "GetAdapterCount")) op = OP_ADAPTER_COUNT;
            else if (!strcmp(mn, "GetAdapterModeCount")) op = OP_ADAPTER_MODE_COUNT;
            else if (!strcmp(mn, "GetAvailableTextureMem")) op = OP_TEXTURE_MEM;
            else if (!strcmp(mn, "GetAdapterIdentifier")) op = OP_ADAPTER_IDENT;
            else if (!strcmp(mn, "GetAdapterDisplayMode") ||
                     !strcmp(mn, "GetDisplayMode")) op = OP_DISPLAY_MODE;
            else if (!strcmp(mn, "EnumAdapterModes")) op = OP_ENUM_MODES;
            else if (!strcmp(mn, "GetDeviceCaps")) op = OP_CAPS;
            else if (!strcmp(mn, "CreateDevice")) op = OP_CREATE_DEVICE;
            else if (!strcmp(mn, "LockRect")) op = OP_LOCK_RECT;
            else if (!strcmp(mn, "Lock") &&
                     (f == D3D9_IFACE_IDirect3DVertexBuffer9 ||
                      f == D3D9_IFACE_IDirect3DIndexBuffer9)) op = OP_LOCK_BUFFER;
            else {
                for (unsigned k = 0; k < sizeof g_d3d9_outs / sizeof g_d3d9_outs[0]; k++) {
                    if (strcmp(mn, g_d3d9_outs[k].m)) continue;
                    g_d3d9_out[h]   = g_d3d9_outs[k].out;
                    g_d3d9_outif[h] = g_d3d9_outs[k].iface;
                    op = (g_d3d9_outs[k].iface == D3D9_IFACE_IDirect3D9 ||
                          g_d3d9_outs[k].iface == D3D9_IFACE_IDirect3DDevice9)
                       ? OP_SINGLETON : OP_NEWOBJ;
                    break;
                }
            }
            g_d3d9_iface[h] = (uint8_t)f;
            g_d3d9_op[h] = op;
            wr32g(vt + i * 4u, GUEST_HLE_BASE + h * HLE_STRIDE);
        }
    }
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    fprintf(stderr, "[d3d9] guest vtables built: %u interfaces\n", D3D9_IFACE_COUNT);
#endif
}

/* ------------------------------------------------------------------ */
/* backend selection: null vs DXVK                                     */
/* ------------------------------------------------------------------ */

/* The *real* guest Direct3D 9 COM surface is runtime/host/hle_d3d9.cpp - the
 * same file the Windows host links, 324 method slots over 16 interfaces - and
 * on Android it is backed by DXVK (hle_d3d9_dxvk.cpp), which picks 3.1.1 or
 * 1.10.3 when the device is created.  It is compiled
 * into the image only when build_boot_probe.ps1 is given -D3D9, and used only
 * when WC3_D3D9=dxvk is set: the null backend above stays the default, so a
 * DXVK regression can never take the boot milestone down with it.
 *
 * Weak on purpose.  Without -D3D9 the symbol does not exist at all, and the
 * check below is what keeps that a supported build instead of a link error. */
extern void hle_register_d3d9(void) __attribute__((weak));

static int g_d3d9_dxvk = -1;

static int d3d9_want_dxvk(void)
{
    if (g_d3d9_dxvk < 0) {
        const char *e = getenv("WC3_D3D9");
        int want = e && strcmp(e, "dxvk") == 0;
        if (want && !hle_register_d3d9) {
            fprintf(stderr, "[d3d9] WC3_D3D9=dxvk but this image has no DXVK "
                            "layer; rebuild with -D3D9.  Using the null backend.\n");
            want = 0;
        }
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        if (want) fprintf(stderr, "[d3d9] backend: DXVK\n");
#endif
        g_d3d9_dxvk = want;
    }
    return g_d3d9_dxvk;
}

static void h_create_d3d9(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if (!g_d3d9_trace) {
        const char *tr = getenv("WC3_D3D9_TRACE");
        g_d3d9_trace = tr && *tr ? atoi(tr) : 0;
    }
#endif
    d3d9_build();
    if (!g_d3d9_d3d_obj)
        g_d3d9_d3d_obj = d3d9_obj(D3D9_IFACE_IDirect3D9, D3D9_KIND_D3D9, 0);
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    fprintf(stderr, "[d3d9] Direct3DCreate9(%u) -> guest=%08X (null backend)\n",
            arg32(c, 0), g_d3d9_d3d_obj);
#endif
    c->eax = g_d3d9_d3d_obj;
}

/* ------------------------------------------------------------------ */
/* ijl15.dll's static CRT                                              */
/* ------------------------------------------------------------------ */

/* ijl15.dll is the Intel JPEG Library.  It is not a thin Win32 wrapper: it
 * links a *static* MSVC 8 CRT, so its entry point is __crtDllMain, which
 * builds _environ, installs the stdio handle table and runs the C
 * initialisers before DllMain ever sees DLL_PROCESS_ATTACH.  Those steps call
 * KERNEL32 directly, and a stub that returns 0 there does not merely lose a
 * value - the CRT carries on with a NULL _environ / a bogus codepage and
 * faults several frames below the guest, where the crash handler can only see
 * ijlInit as "the last import entered".
 *
 * runtime/host/hle.c already answers these for the Windows host ("They are
 * pure OS services"); these are the POSIX versions.  Where Windows has no
 * POSIX equivalent (the locale NLS entry points) the answer is a clean
 * failure rather than a plausible-looking table: returning 0 makes MSVCR80
 * fall back to its built-in C-locale tables, which is the correct behaviour,
 * whereas returning success with a zeroed buffer would give it a character
 * classification table in which no character is a letter or a digit.
 *
 * Order matters as much as the answers: every entry below is bound before
 * ijl15's entry runs (boot_probe.c calls it immediately after mapping). */

static uint32_t g_env_a, g_env_w;

/* The CRT walks the block as NAME=VALUE\0 ... \0 and stops at the empty
 * string, so an empty block is a legal (if minimal) environment.  ijl15 reads
 * no variable; it only requires _environ to be a valid NULL-terminated
 * array.  The block is cached because Windows keeps it alive for the life of
 * the process and the CRT may hold the pointer. */
static void h_get_environment_a(CPU *c)
{
    if (!g_env_a) {
        g_env_a = hle_guest_alloc(2);
        if (g_env_a) { wr8g(g_env_a, 0); wr8g(g_env_a + 1, 0); }
    }
    c->eax = g_env_a;
}
static void h_get_environment_w(CPU *c)
{
    if (!g_env_w) {
        g_env_w = hle_guest_alloc(4);
        if (g_env_w) { wr16g(g_env_w, 0); wr16g(g_env_w + 2, 0); }
    }
    c->eax = g_env_w;
}
static void h_free_environment(CPU *c)
{
    /* Same as the Windows host: the block is a cached guest copy that lives
     * until the process exits, so releasing it here is a no-op. */
    (void)c;
    c->eax = 1;
}
static void h_get_environment_variable_a(CPU *c)
{
    /* Nothing is set, so every lookup is "not found".  ERROR_ENVVAR_NOT_FOUND
     * is what the CRT checks for; a 0 return with a stale last-error would
     * make it treat the variable as present-but-empty. */
    (void)c;
    c->hle_last_error = 203;
    c->eax = 0;
}
/* win.ini profile queries: Miles asks for MSS/MSSDebug and uses the default
 * when the key is absent, which is what this host returns.  The output buffer
 * must be terminated even when the default is empty; leaving it untouched
 * makes Miles read stale guest bytes. */
static uint32_t copy_profile_default(CPU *c)
{
    const char *def = gstr(arg32(c, 2));
    uint32_t out = arg32(c, 3), n = arg32(c, 4);
    if (!out || !n || !guest_ok(out, n)) return 0;
    size_t len = def ? strlen(def) : 0;
    if (len >= n) len = n - 1;
    if (len) memcpy((void *)(uintptr_t)guest_host_ptr(out), def, len);
    ((char *)(uintptr_t)guest_host_ptr(out))[len] = 0;
    return (uint32_t)len;
}
static void h_get_profile_string_a(CPU *c) { c->eax = copy_profile_default(c); }
static void h_get_profile_int_a(CPU *c)
{
    const char *def = gstr(arg32(c, 2));
    c->eax = def ? (uint32_t)atoi(def) : 0;
}
static void h_set_error_mode(CPU *c) { (void)c; c->eax = 0; }
static void h_get_error_mode(CPU *c) { (void)c; c->eax = 0x8000; }
static void h_set_std_handle(CPU *c) { (void)c; c->eax = 1; }
static void h_set_handle_count(CPU *c) { c->eax = arg32(c, 0); }
static void h_lstrlen_a(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    c->eax = s ? (uint32_t)strlen(s) : 0;
}
static void h_lstrcpyn_a(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && n && guest_ok(dst, n)) {
        const char *s = gstr(src);
        uint32_t i = 0;
        while (i + 1 < n && s[i]) { wr8g(dst + i, (uint8_t)s[i]); i++; }
        wr8g(dst + i, 0);
    }
    c->eax = dst;
}

/* CPINFO is 20 bytes: MaxCharSize, DefaultChar[2], LeadByte[12].  The CRT
 * reads MaxCharSize to size its multibyte buffer and copies LeadByte into
 * _mbctype; a zeroed struct makes MaxCharSize 0 and _mbclen() returns 0 for
 * every byte, so the CRT stops consuming its input.  GetACP() is 1251 here
 * (h_get_acp), a single-byte codepage, so MaxCharSize 1 and no lead bytes is
 * the truthful answer for it. */
static void h_get_cp_info(CPU *c)
{
    uint32_t cp = arg32(c, 0), out = arg32(c, 1);
    if (!out || !guest_ok(out, 20)) { c->eax = 0; return; }
    memset((void *)(uintptr_t)guest_host_ptr(out), 0, 20);
    uint32_t maxch = (cp == 65001u) ? 4u : (cp == 1200u || cp == 1201u) ? 2u : 1u;
    wr32g(out, maxch);
    wr8g(out + 4, '?');                 /* DefaultChar[0] */
    c->eax = 1;
}

static void h_get_string_type_a(CPU *c) { (void)c; c->eax = 0; }
static void h_get_string_type_w(CPU *c) { (void)c; c->eax = 0; }
static void h_lcmap_string_a(CPU *c) { (void)c; c->eax = 0; }
static void h_lcmap_string_w(CPU *c) { (void)c; c->eax = 0; }

static void h_rtl_unwind(CPU *c)
{
    /* Same reasoning as the Windows host: the guest runs on the host C stack,
     * so there are no guest SEH frames to unwind.  Reaching this means a guest
     * exception was raised; fail loudly instead of pretending it was handled. */
    fprintf(stderr, "[hle] RtlUnwind(target=%08X ip=%08X rec=%08X) reached\n",
            arg32(c, 0), arg32(c, 1), arg32(c, 2));
    hle_android_report();
    abort();
}

static void h_exit_process(CPU *c)
{
    const uint32_t code = arg32(c, 0);

    fprintf(stderr, "[hle] ExitProcess(%u)\n", code);
    fflush(NULL);
    hle_android_report();
    fflush(NULL);
    if (code)
        wc3_crash_emit("ExitProcess", code, NULL, 0);
    else
        wc3_crash_export_log();
    _exit((int)code);
}

/* ------------------------------------------------------------------ */
/* registry table                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *dll;
    const char *name;
    HleFn       fn;
    uint16_t    argc;
    uint8_t     cdecl_abi;
    uint16_t    ord;        /* ordinal-only imports match on this, not the name */
} HleDef;

#define K(n, fn, argc)  { "KERNEL32.dll", n, fn, argc, 0 }
#define KC(n, fn, argc) { "KERNEL32.dll", n, fn, argc, 1 }
#define CR(n, fn, argc) { "MSVCR80.dll", n, fn, argc, 1 }
#define U(n, fn, argc)  { "USER32.dll", n, fn, argc, 0 }
#define UC(n, fn, argc) { "USER32.dll", n, fn, argc, 1 }
#define V(n, fn, argc)  { "VERSION.dll", n, fn, argc, 0 }
#define G(n, fn, argc)  { "GDI32.dll", n, fn, argc, 0 }
#define A(n, fn, argc)  { "ADVAPI32.dll", n, fn, argc, 0 }
#define S(n, fn, argc)  { "SHELL32.dll", n, fn, argc, 0 }
#define I(n, fn, argc)  { "IMM32.dll", n, fn, argc, 0 }
#define W(n, fn, argc)  { "WINMM.dll", n, fn, argc, 0 }

static const HleDef g_defs[] = {
    /* ---- d3d9: reached only through LoadLibraryA + GetProcAddress ---- */
    { "d3d9.dll", "Direct3DCreate9", h_create_d3d9, 1, 0 },
    /* ---- KERNEL32: process / module / strings ---- */
    K("GetVersion", h_get_version, 0),
    K("GetVersionExA", h_get_version_ex, 1),
    /* Everything a 2006-era CPU reports is available here; PF_FLOATING_POINT_
     * PRECISION_ERRATA (0) is the one a CRT must answer "no" to. */
    K("IsProcessorFeaturePresent", h_is_processor_feature, 1),
    K("DisableThreadLibraryCalls", h_one, 1),
    K("GetLastError", h_get_last_error, 0),
    K("SetLastError", h_set_last_error, 1),
    K("EncodePointer", h_identity, 1),
    K("DecodePointer", h_identity, 1),
    K("GetSystemInfo", h_get_system_info, 1),
    /* Same layout; a stub that returns without filling it leaves the caller
     * memcpy-ing a garbage length (one run died at 0x1F87C6C1). */
    K("GetNativeSystemInfo", h_get_system_info, 1),
    K("CreateToolhelp32Snapshot", h_toolhelp_snapshot, 2),
    K("GetProcessId", h_zero, 1),
    K("Process32First", h_process32_next, 2),
    K("Process32Next", h_process32_next, 2),
    K("GlobalMemoryStatus", h_global_memory_status, 1),
    K("GetStartupInfoA", h_get_startup_info, 1),
    K("GetCommandLineA", h_get_command_line, 0),
    K("GetProfileStringA", h_get_profile_string_a, 5),
    K("GetProfileIntA", h_get_profile_int_a, 3),
    K("SetErrorMode", h_set_error_mode, 1),
    K("GetErrorMode", h_get_error_mode, 0),
    K("GetModuleFileNameA", h_get_module_file_name, 3),
    K("GetWindowsDirectoryA", h_get_windows_directory, 2),
    K("GetSystemDirectoryA", h_get_system_directory, 2),
    K("GetCurrentDirectoryA", h_get_current_directory, 2),
    K("SetCurrentDirectoryA", h_set_current_directory, 1),
    K("GetTempPathA", h_get_temp_path_a, 2),
    K("GetTempPathW", h_get_temp_path_w, 2),
    K("GetFullPathNameA", h_get_full_path_name, 4),
    K("GetModuleHandleA", h_get_module_handle, 1),
    K("LoadLibraryA", h_load_library, 1),
    K("FreeLibrary", h_free_library, 1),
    K("GetProcAddress", h_get_proc_address, 2),
    K("GetACP", h_get_acp, 0),
    K("MultiByteToWideChar", h_multibyte_to_widechar, 6),
    /* Eight parameters, not six: CodePage, dwFlags, lpWideCharStr,
     * cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar,
     * lpUsedDefaultChar.  With argc 6, hle_call() popped 24 bytes instead of
     * 32 and left esp 8 bytes low, so every caller that read a local straight
     * after the call read the wrong slot.  Nothing did until ijl15's static CRT
     * converted its environment block and stored the result as _environ: it
     * read 1 instead of a pointer and then walked it (docs/ANDROID.md round 7).
     * runtime/host/hle.c has always registered 8. */
    K("WideCharToMultiByte", h_widechar_to_multibyte, 8),
    K("GetLocaleInfoA", h_get_locale_info, 4),
    K("GetUserDefaultLCID", h_get_user_default_lcid, 0),
    K("GetSystemDefaultLangID", h_get_system_default_langid, 0),
    K("GetUserDefaultLangID", h_get_user_default_langid, 0),
    K("GetSystemDefaultUILanguage", h_get_system_default_ui_language, 0),
    K("GetUserDefaultUILanguage", h_get_user_default_ui_language, 0),
    K("GetComputerNameA", h_get_computer_name, 2),
    K("FormatMessageA", h_format_message, 7),
    K("GetDateFormatA", h_get_date_format, 6),
    K("GetTimeFormatA", h_get_time_format, 6),

    /* ---- KERNEL32: files ---- */
    K("CreateFileA", h_create_file, 7),
    K("CloseHandle", h_close_handle, 1),
    K("ReadFile", h_read_file, 5),
    K("WriteFile", h_write_file, 5),
    K("FlushFileBuffers", h_flush_file_buffers, 1),
    K("SetFilePointer", h_set_file_pointer, 4),
    K("GetFileSize", h_get_file_size, 2),
    K("GetFileTime", h_get_file_time, 4),
    K("SetFileTime", h_set_file_time, 4),
    K("SetEndOfFile", h_set_end_of_file, 1),
    K("GetFileAttributesA", h_get_file_attributes, 1),
    K("SetFileAttributesA", h_set_file_attributes, 2),
    K("DeleteFileA", h_delete_file, 1),
    K("MoveFileA", h_move_file, 2),
    K("CopyFileA", h_copy_file, 3),
    K("CreateDirectoryA", h_create_directory, 2),
    K("RemoveDirectoryA", h_remove_directory, 1),
    K("FindFirstFileA", h_find_first_file, 2),
    K("FindNextFileA", h_find_next_file, 2),
    K("FindClose", h_find_close, 1),
    K("GetDiskFreeSpaceA", h_get_disk_free_space, 5),
    K("GetDiskFreeSpaceExA", h_get_disk_free_space_ex, 4),
    K("GetLogicalDriveStringsA", h_get_logical_drive_strings, 2),
    K("GetDriveTypeA", h_get_drive_type, 1),
    K("GetVolumeInformationA", h_get_volume_information, 8),
    K("CreateFileMappingA", h_create_file_mapping, 6),
    K("MapViewOfFile", h_map_view_of_file, 5),
    K("UnmapViewOfFile", h_unmap_view_of_file, 1),

    /* ---- KERNEL32: memory ---- */
    K("GlobalAlloc", h_global_alloc, 2),
    K("GlobalFree", h_global_free, 1),
    K("GlobalLock", h_global_lock, 1),
    K("GlobalUnlock", h_global_unlock, 1),
    K("GlobalSize", h_global_size, 1),
    K("LocalAlloc", h_global_alloc, 2),
    K("LocalFree", h_global_free, 1),
    K("VirtualAlloc", h_virtual_alloc, 4),
    K("VirtualFree", h_virtual_free, 3),
    K("VirtualProtect", h_virtual_protect, 4),
    K("VirtualQuery", h_virtual_query, 3),
    K("IsBadReadPtr", h_is_bad_ptr, 2),
    K("IsBadWritePtr", h_is_bad_ptr, 2),
    K("HeapCreate", h_heap_create, 3),
    K("HeapDestroy", h_heap_destroy, 1),
    K("HeapAlloc", h_heap_alloc, 3),
    K("HeapFree", h_heap_free, 3),
    K("HeapReAlloc", h_heap_realloc, 4),
    K("HeapSize", h_heap_size, 3),
    K("HeapLock", h_noop, 1),
    K("HeapUnlock", h_noop, 1),
    K("HeapWalk", h_zero, 2),
    K("GetProcessHeap", h_get_process_heap, 0),
    K("GetProcessHeaps", h_get_process_heaps, 2),

    /* ---- KERNEL32: sync / threads ---- */
    K("CreateEventA", h_create_event, 4),
    K("CreateEventW", h_create_event, 4),
    K("SetEvent", h_set_event, 1),
    K("ResetEvent", h_reset_event, 1),
    K("WaitForSingleObject", h_wait_one, 2),
    K("WaitForMultipleObjects", h_wait_many, 4),
    K("DuplicateHandle", h_dup_handle, 7),
    K("ReleaseSemaphore", h_release_sem, 3),
    K("CreateMutexA", h_create_mutex, 3),
    K("OpenMutexA", h_open_mutex, 3),
    K("ReleaseMutex", h_release_mutex, 1),
    K("CreateSemaphoreA", h_create_semaphore, 4),
    K("CreateThread", h_create_thread, 6),
    K("InitializeCriticalSection", h_init_cs, 1),
    K("DeleteCriticalSection", h_delete_cs, 1),
    K("EnterCriticalSection", h_enter_cs, 1),
    K("LeaveCriticalSection", h_leave_cs, 1),
    K("Sleep", h_sleep, 1),
    K("InterlockedExchange", h_interlocked_xchg, 2),
    K("InterlockedCompareExchange", h_interlocked_cmp, 3),
    K("InterlockedIncrement", h_interlocked_inc, 1),
    K("InterlockedDecrement", h_interlocked_dec, 1),
    K("TlsAlloc", h_tls_alloc, 0),
    K("TlsFree", h_tls_free, 1),
    K("TlsSetValue", h_tls_set, 2),
    K("TlsGetValue", h_tls_get, 1),
    K("GetCurrentProcess", h_get_current_process, 0),
    K("GetCurrentThread", h_get_current_thread, 0),
    K("GetCurrentProcessId", h_get_current_process_id, 0),
    K("GetCurrentThreadId", h_get_current_thread_id, 0),
    K("TerminateProcess", h_terminate_process, 2),
    K("TerminateThread", h_terminate_thread, 2),
    K("SuspendThread", h_suspend_thread, 1),
    K("ResumeThread", h_resume_thread, 1),
    K("SetThreadPriority", h_set_thread_priority, 2),
    K("GetThreadPriority", h_get_thread_priority, 1),
    K("CreateProcessA", h_create_process, 10),
    K("IsDebuggerPresent", h_is_debugger, 0),
    K("RaiseException", h_raise_exception, 4),
    K("OutputDebugStringA", h_output_debug_string, 1),
    K("UnhandledExceptionFilter", h_unhandled_filter, 1),
    K("SetUnhandledExceptionFilter", h_set_unhandled_filter, 1),
    K("CreateIoCompletionPort", h_create_iocp, 4),
    K("GetQueuedCompletionStatus", h_get_queued, 5),
    K("PostQueuedCompletionStatus", h_post_queued, 4),

    /* ---- KERNEL32: time ---- */
    K("GetTickCount", h_get_tick_count, 0),
    K("QueryPerformanceCounter", h_query_perf_counter, 1),
    K("QueryPerformanceFrequency", h_query_perf_freq, 1),
    K("GetSystemTimeAsFileTime", h_get_system_time_as_file_time, 1),
    K("GetSystemTime", h_get_system_time, 1),
    K("GetLocalTime", h_get_local_time, 1),
    K("GetTimeZoneInformation", h_get_time_zone_information, 1),
    K("FileTimeToSystemTime", h_filetime_to_system_time, 2),
    K("FileTimeToLocalFileTime", h_filetime_to_local, 2),
    K("SystemTimeToFileTime", h_systemtime_to_filetime, 2),
    K("CompareFileTime", h_compare_filetime, 2),


    /* ---- KERNEL32: ijl15.dll's static CRT ----
     * Bound arity, not just an answer: an unknown import is registered with
     * argc 0, so hle_call() pops 4 bytes instead of the real count and the
     * caller's frame drifts.  Inside __crtDllMain that shows up as a cookie
     * failure much later.  See the block above the registry table. */
    K("GetEnvironmentStrings", h_get_environment_a, 0),
    K("GetEnvironmentStringsW", h_get_environment_w, 0),
    K("FreeEnvironmentStringsA", h_free_environment, 1),
    K("FreeEnvironmentStringsW", h_free_environment, 1),
    K("GetEnvironmentVariableA", h_get_environment_variable_a, 3),
    K("SetStdHandle", h_set_std_handle, 2),
    K("SetHandleCount", h_set_handle_count, 1),
    K("lstrlenA", h_lstrlen_a, 1),
    K("lstrcpynA", h_lstrcpyn_a, 3),
    K("GetCPInfo", h_get_cp_info, 2),
    K("GetStringTypeA", h_get_string_type_a, 5),
    K("GetStringTypeW", h_get_string_type_w, 4),
    K("LCMapStringA", h_lcmap_string_a, 6),
    K("LCMapStringW", h_lcmap_string_w, 6),
    K("RtlUnwind", h_rtl_unwind, 4),
    K("ExitProcess", h_exit_process, 1),

    /* ---- MSVCR80 ---- */
    CR("fprintf", cr_fprintf, 2),
    CR("fopen", cr_fopen, 2),
    CR("fopen_s", cr_fopen_s, 3),
    S("SHGetFolderPathA", h_sh_get_folder_path, 5),
    CR("fclose", cr_fclose, 1),
    CR("fwrite", cr_fwrite, 4),
    CR("fread", cr_fread, 4),
    CR("fseek", cr_fseek, 3),
    CR("ftell", cr_ftell, 1),
    CR("fflush", cr_fflush, 1),
    CR("feof", cr_feof, 1),
    CR("ferror", cr_ferror, 1),
    CR("setvbuf", cr_setvbuf, 4),
    CR("_strupr", cr_strupr, 1),
    CR("_strlwr", cr_strlwr, 1),
    CR("strnlen", cr_strnlen, 2),
    CR("strrchr", cr_strrchr, 2),
    CR("strstr", cr_strstr, 2),
    CR("strpbrk", cr_strpbrk, 2),
    CR("strspn", cr_strspn, 2),
    CR("strcspn", cr_strcspn, 2),
    CR("_malloc_crt", cr_malloc_crt, 1),
    CR("_fullpath", cr_fullpath, 3),
    CR("strcpy_s", cr_strcpy_s, 3),
    CR("memmove", cr_memmove, 3),
    CR("memcpy", cr_memcpy, 3),
    CR("memset", cr_memset, 3),
    CR("qsort", cr_qsort, 4),
    CR("atof", cr_atof, 1),
    CR("strtoul", cr_strtoul, 3),
    CR("atoi", cr_atoi, 1),
    CR("_itoa", cr_itoa, 3),
    CR("_vsnprintf", cr_vsnprintf, 4),
    CR("__getmainargs", cr_getmainargs, 5),
    CR("_time64", cr_time64, 1),
    CR("_ctime64", cr_ctime64, 1),
    CR("_beginthreadex", cr_beginthreadex, 6),
    CR("_initterm", cr_initterm, 2),
    CR("_initterm_e", cr_initterm, 2),
    CR("exit", cr_exit, 1),
    CR("_exit", cr_exit, 1),
    CR("_cexit", cr_cexit, 0),
    CR("_XcptFilter", cr_xcpt_filter, 2),
    CR("_amsg_exit", cr_amsg_exit, 1),
    CR("_purecall", cr_purecall, 0),
    CR("_invoke_watson", cr_invoke_watson, 4),
    CR("_control87", cr_controlfp, 2),
    CR("_controlfp_s", cr_controlfp_s, 3),
    CR("_clearfp", cr_clearfp, 0),
    CR("_CIsqrt", cr_cisqrt, 0),
    CR("_CIlog10", cr_cilog10, 0),
    CR("_CIpow", cr_cipow, 0),
    CR("_CIfmod", cr_cifmod, 0),
    /* x87-returning math; see cr_arg_f64.  argc is the stack bytes for the
     * reader's benefit only - these are cdecl, so the caller pops them. */
    CR("ceil", cr_f64_ceil, 2),
    CR("floor", cr_f64_floor, 2),
    CR("fabs", cr_f64_fabs, 2),
    CR("sqrt", cr_f64_sqrt, 2),
    CR("sin", cr_f64_sin, 2),
    CR("cos", cr_f64_cos, 2),
    CR("tan", cr_f64_tan, 2),
    CR("asin", cr_f64_asin, 2),
    CR("acos", cr_f64_acos, 2),
    CR("atan", cr_f64_atan, 2),
    CR("exp", cr_f64_exp, 2),
    CR("log", cr_f64_log, 2),
    CR("log10", cr_f64_log10, 2),
    CR("pow", cr_f64_pow, 4),
    CR("fmod", cr_f64_fmod, 4),
    CR("atan2", cr_f64_atan2, 4),
    /* _CIatan2 is the same x87 atan2 under the name MSVCR80 uses
     * internally; game.dll's 3D math imports it directly.  Unlike atan2, its
     * arguments live on the x87 stack, so it must not use cr_f64_atan2. */
    CR("_CIatan2", cr_ciatan2, 0),
    CR("_ismbblead", cr_ismbblead, 1),
    CR("malloc", cr_malloc, 1),
    CR("free", cr_free, 1),
    CR("realloc", cr_realloc, 2),
    CR("calloc", cr_calloc, 2),
    CR("strncpy", cr_strncpy, 3),
    CR("_strdup", cr_strdup, 1),
    CR("strchr", cr_strchr, 2),
    CR("sscanf", cr_sscanf, 2),
    CR("strncmp", cr_strncmp, 3),
    CR("_strnicmp", cr_strnicmp, 3),
    CR("_libm_sse2_sqrt_precise", cr_sqrt_sse2, 0),
    CR("_libm_sse2_tan_precise", cr_tan_sse2, 0),
    CR("_libm_sse2_pow_precise", cr_pow_sse2, 0),
    CR("_libm_sse2_log10_precise", cr_log10_sse2, 0),
    CR("_libm_sse2_log_precise", cr_log_sse2, 0),
    CR("_libm_sse2_exp_precise", cr_exp_sse2, 0),
    CR("_libm_sse2_sin_precise", cr_sin_sse2, 0),
    CR("_libm_sse2_cos_precise", cr_cos_sse2, 0),
    CR("_libm_sse2_atan_precise", cr_atan_sse2, 0),
    CR("_libm_sse2_atan2_precise", cr_atan2_sse2, 0),
    CR("_libm_sse2_asin_precise", cr_asin_sse2, 0),
    CR("_libm_sse2_acos_precise", cr_acos_sse2, 0),
    CR("vsprintf", cr_vsprintf, 3),
    CR("__iob_func", cr_iob_func, 0),
    CR("strerror", cr_strerror, 1),
    CR("vfprintf", cr_vfprintf, 3),
    K("GetStdHandle", h_get_std_handle, 1),
    K("GetFileType", h_get_file_type, 1),
    U("RegisterClassExA", h_register_class_ex, 1),
    U("ClipCursor", h_one, 1),
    U("GetWindowInfo", h_get_window_info, 2),
    K("OpenEventA", h_zero, 3),
    CR("_ismbcspace", h_zero, 1),
    { "WS2_32.dll", "", h_wsa_startup, 2, 0, 115 },   /* WSAStartup */
    { "WS2_32.dll", "", h_htons, 1, 0, 9 },           /* htons */
    { "WS2_32.dll", "", h_ntohs, 1, 0, 15 },          /* ntohs */
    { "WS2_32.dll", "", h_htonl, 1, 0, 8 },           /* htonl */
    { "WS2_32.dll", "", h_ntohl, 1, 0, 14 },          /* ntohl */
    CR("_configthreadlocale", h_zero, 1),
    CR("__set_app_type", h_noop, 1),
    CR("__setusermatherr", h_noop, 1),
    CR("_crt_debugger_hook", h_noop, 0),
    CR("_lock", h_zero, 1),
    CR("_unlock", h_zero, 1),
    CR("_encode_pointer", h_identity, 1),
    CR("_decode_pointer", h_identity, 1),
    CR("_except_handler4_common", h_noop, 5),
    CR("__CxxFrameHandler3", h_noop, 4),
    CR("?terminate@@YAXXZ", h_noop, 0),
    CR("_onexit", h_zero, 1),
    CR("__dllonexit", h_zero, 3),
    CR("isdigit", cr_isdigit, 1),
    CR("isalpha", cr_isalpha, 1),
    CR("isspace", cr_isspace, 1),
    CR("iswspace", cr_iswspace, 1),
    CR("toupper", cr_toupper, 1),
    CR("tolower", cr_tolower, 1),
    CR("atol", cr_atol, 1),
    CR("srand", cr_srand, 1),
    CR("rand", cr_rand, 0),
    CR("atoi", cr_atoi, 1),
    CR("strtol", cr_strtol, 3),
    CR("strtoul", cr_strtoul, 3),
    CR("sprintf", cr_sprintf, 0),
    CR("_snprintf", cr_snprintf, 3),
    CR("_snprintf_s", cr_snprintf_s, 4),
    CR("?_type_info_dtor_internal_method@type_info@@QAEXXZ", h_noop, 1),
    /* The CRT's own entry points.  Each needs its real arity: an understated
     * argc leaves arguments on the guest stack and every later epilogue pops
     * one slot too low, which surfaces as a wild pointer far away. */
    CR("_calloc_crt", h_calloc_crt, 2),
    CR("__crtGetShowWindowMode", h_zero, 0),
    CR("__crtSetUnhandledExceptionFilter", h_noop, 1),
    CR("__crtTerminateProcess", h_noop, 1),
    CR("__crtUnhandledException", h_noop, 1),
    CR("_crt_debugger_hook", h_noop, 1),
    CR("_except1", h_noop, 3),

    /* ---- USER32 ---- */
    U("MessageBoxA", u_message_box, 4),
    U("LoadStringA", u_load_string, 4),
    UC("wsprintfA", u_wsprintf, 2),
    U("CreateWindowExA", u_create_window, 12),
    U("RegisterClassA", u_register_class, 1),
    U("GetMessageA", u_get_message, 4),
    U("PeekMessageA", u_peek_message, 5),
    U("DispatchMessageA", u_dispatch_message, 1),
    U("TranslateMessage", u_translate_message, 1),
    U("DefWindowProcA", u_def_window_proc, 4),
    U("CallWindowProcA", u_def_window_proc, 5),
    U("PostMessageA", u_post_message, 4),
    U("SendMessageA", u_send_message, 4),
    U("GetDC", u_get_dc, 1),
    U("GetDCEx", u_get_dc, 3),
    U("ReleaseDC", u_release_dc, 2),
    U("BeginPaint", u_begin_paint, 2),
    U("EndPaint", u_end_paint, 2),
    U("FillRect", u_fill_rect, 3),
    U("DrawTextA", u_draw_text, 5),
    U("GetClientRect", u_get_client_rect, 2),
    U("GetWindowRect", u_get_window_rect, 2),
    U("SetWindowPos", u_set_window_pos, 7),
    U("GetSysColor", u_get_sys_color, 1),
    U("GetSysColorBrush", u_get_sys_color_brush, 1),
    U("LoadCursorA", u_load_cursor, 2),
    U("LoadImageA", u_load_image, 6),
    U("GetDesktopWindow", u_get_desktop_window, 0),
    U("GetForegroundWindow", u_get_foreground_window, 0),
    U("SetForegroundWindow", u_set_foreground_window, 1),
    U("ShowWindow", u_show_window, 2),
    U("UpdateWindow", u_update_window, 1),
    U("InvalidateRect", u_fill_rect, 3),
    U("GetKeyState", u_get_key_state, 1),
    U("GetCursorPos", u_get_cursor_pos, 1),
    U("ScreenToClient", u_screen_to_client, 2),
    U("ClientToScreen", u_client_to_screen, 2),
    U("GetWindowLongA", u_get_window_long, 2),
    U("SetWindowLongA", u_set_window_long, 3),
    U("GetClassLongA", u_get_class_long, 2),
    U("SetClassLongA", u_set_class_long, 3),
    U("GetWindowTextA", u_get_window_text, 3),
    U("GetWindowTextLengthA", u_get_window_text_length, 1),
    U("SetWindowTextA", u_set_window_text, 2),
    U("MessageBeep", u_message_beep, 1),
    U("IsWindowVisible", u_is_window_visible, 1),
    U("IsWindowEnabled", u_is_window_enabled, 1),
    U("GetSystemMetrics", u_get_system_metrics, 1),
    U("EnumDisplaySettingsA", u_enum_display_settings, 3),
    U("EnumDisplaySettingsExA", u_enum_display_settings, 4),
    U("EnumDisplayDevicesA", u_enum_display_devices, 4),
    U("ChangeDisplaySettingsA", u_change_display_settings, 2),
    U("ChangeDisplaySettingsExA", u_change_display_settings, 5),
    U("SystemParametersInfoA", u_system_parameters_info, 4),
    U("GetMenu", u_get_menu, 1),
    U("CreateMenu", u_create_menu, 0),
    U("CreatePopupMenu", u_create_menu, 0),
    U("DestroyMenu", u_destroy_menu, 1),
    U("GetMenuItemCount", u_get_menu_item_count, 1),
    U("OpenClipboard", u_open_clipboard, 1),
    U("CloseClipboard", u_close_clipboard, 0),
    U("EmptyClipboard", u_empty_clipboard, 0),
    U("GetClipboardData", u_get_clipboard_data, 1),
    U("SetClipboardData", u_set_clipboard_data, 2),
    U("SetCapture", u_set_capture, 1),
    U("ReleaseCapture", u_release_capture, 0),
    U("WindowFromPoint", u_window_from_point, 2),
    U("GetParent", u_get_menu, 1),
    U("GetFocus", u_get_focus, 0),
    U("GetActiveWindow", u_get_active_window, 0),
    U("SetActiveWindow", u_set_active_window, 1),
    U("SetFocus", u_set_focus, 1),
    U("EnableWindow", u_enable_window, 2),
    U("DestroyWindow", u_destroy_window, 1),
    U("GetWindow", u_get_menu, 2),
    U("ShowCursor", h_one, 1),
    U("SetCursor", u_set_cursor, 1),
    U("SetCursorPos", u_set_cursor_pos, 2),

    /* ---- VERSION.dll: real RT_VERSION resource reads ----
     * ver-IX86-3!CheckRevision obtains the checked file's version through
     * these three.  All are stdcall and all write only through their out
     * pointers, so the arities are the whole ABI. */
    V("GetFileVersionInfoSizeA", h_get_file_version_info_size_a, 2),
    V("GetFileVersionInfoA", h_get_file_version_info_a, 4),
    V("VerQueryValueA", h_ver_query_value_a, 4),

    /* ---- GDI32 ---- */
    G("CreateSolidBrush", g_create_solid_brush, 1),
    G("GetStockObject", g_get_stock_object, 1),
    G("SelectObject", g_select_object, 2),
    G("DeleteObject", g_delete_object, 1),
    G("SetBkMode", g_set_bk_mode, 2),
    G("SetTextColor", g_set_text_color, 2),
    G("GetTextExtentPoint32A", g_get_text_extent, 4),

    /* ---- IMM32: there is no IME, and the honest answers are the ones a window
     * with no input context gives: no previous context (0), and "associated"
     * for the Ex form so the caller does not think IME setup failed.  Both are
     * real arities - 2 and 3 - because a 4-byte pop would drift the caller's
     * frame and surface as a stack-cookie failure far away. ---- */
    I("ImmAssociateContext", u_imm_associate_context, 2),
    I("ImmAssociateContextEx", h_one, 3),
    I("ImmGetContext", u_imm_get_context, 1),
    I("ImmReleaseContext", u_imm_release_context, 2),

    /* ---- ADVAPI32 / SHELL32 ---- */
    A("RegOpenKeyExA", a_reg_open_key, 5),
    A("RegQueryValueExA", a_reg_query_value, 6),
    A("RegSetValueExA", a_reg_set_value, 6),
    A("RegCreateKeyExA", a_reg_create_key, 9),
    A("RegCloseKey", a_reg_close_key, 1),
    A("GetUserNameA", a_get_user_name, 2),
    /* Storm's SFileAuthenticateArchive resolves these CryptoAPI entry points
     * dynamically through LoadLibraryA("advapi32.dll") + GetProcAddress.  A
     * name that is absent from this table becomes a zero-argument stub in
     * hle_thunk(), and the HLE bridge then removes only the return address.
     * The guest frame drifts by the real argument bytes, so the caller's
     * epilogue later pops an argument instead of its saved register; the
     * observed symptom was ebx = "Microsoft Base Cryptographic Provider v1.0"
     * after SFileAuthenticateArchive.  The platform has no CryptoAPI store, so
     * these are exact-arity, honest failures rather than invented success. */
    A("CryptAcquireContextA", h_zero, 5),
    A("CryptCreateHash", h_zero, 5),
    A("CryptDestroyHash", h_zero, 1),
    A("CryptDestroyKey", h_zero, 1),
    A("CryptHashData", h_zero, 4),
    A("CryptImportKey", h_zero, 6),
    A("CryptReleaseContext", h_zero, 2),
    A("CryptSignHashA", h_zero, 6),
    A("CryptVerifySignatureA", h_zero, 6),
    S("ShellExecuteA", s_shell_execute, 6),
    /* Code-signing surface, answered exactly as the Windows host answers it:
     * game.dll statically imports WINTRUST/CRYPT32 for its "is this binary
     * tampered with" check.  There is no Authenticode store in a recompiled
     * host and the trust decision is policy, not translation, so the verdict is
     * "trusted" and the certificate queries report "nothing". */
    { "WINTRUST.dll", "WinVerifyTrust", h_zero, 3, 0 },
    { "CRYPT32.dll", "CryptQueryObject", h_zero, 11, 0 },
    { "CRYPT32.dll", "CryptMsgGetParam", h_zero, 5, 0 },
    { "CRYPT32.dll", "CryptMsgClose", h_one, 1, 0 },
    { "CRYPT32.dll", "CertFindCertificateInStore", h_zero, 6, 0 },
    { "CRYPT32.dll", "CertGetNameStringW", h_zero, 6, 0 },
    { "CRYPT32.dll", "CertFreeCertificateContext", h_one, 1, 0 },
    { "CRYPT32.dll", "CertCloseStore", h_one, 2, 0 },
    /* blizzard.ax is the DirectShow filter the launcher registers before it
     * loads game.dll.  There is no COM registry here, and the filter is only
     * used by the campaign movies, so registration succeeds with no side
     * effects - the same answer the Windows host gives. */
    { "blizzard.ax", "DllRegisterServer", h_zero, 0, 0 },
    { "blizzard.ax", "DllUnregisterServer", h_zero, 0, 0 },
};

/* ------------------------------------------------------------------ */
/* thunk allocation and call                                           */
/* ------------------------------------------------------------------ */

static HleEnt *find_ent(const char *dll, const char *name, uint16_t ord)
{
    for (unsigned i = 0; i < g_hle_count; i++) {
        HleEnt *e = &g_hle[i];
        if (strcasecmp(e->dll, dll) != 0) continue;
        if (name) {
            if (e->name[0] && strcasecmp(e->name, name) == 0) return e;
        } else if (e->ord == ord && !e->name[0]) {
            return e;
        }
    }
    return NULL;
}

static HleEnt *reg_ent(const char *dll, const char *name, uint16_t ord,
                       HleFn fn, int argc, int cdecl_abi)
{
    if (g_hle_count >= HLE_MAX) {
        fprintf(stderr, "[hle] import table full\n");
        abort();
    }
    HleEnt *e = &g_hle[g_hle_count++];
    memset(e, 0, sizeof *e);
    snprintf(e->dll, sizeof e->dll, "%s", dll);
    if (name) snprintf(e->name, sizeof e->name, "%s", name);
    e->ord = ord;
    e->fn = fn ? fn : hle_stub;
    e->argc = (uint16_t)argc;
    e->cdecl_abi = (uint8_t)cdecl_abi;
    e->used = 1;
    return e;
}

/* The three entry points hle_d3d9.cpp needs (hle_registry.h).  `reg` is the
 * name the Windows host uses for the same operation, so the D3D9 layer needs
 * no #ifdef of its own: it registers its 324 COM slots here and reads them
 * back by thunk address. */
HleEnt *reg(const char *dll, const char *name, uint16_t ord, HleFn fn,
            int argc, int cdecl_abi)
{
    return reg_ent(dll, name, ord, fn, argc, cdecl_abi);
}

HleEnt *hle_entry(uint32_t thunk)
{
    if (thunk < GUEST_HLE_BASE) return NULL;
    uint32_t idx = (thunk - GUEST_HLE_BASE) / HLE_STRIDE;
    if (idx >= g_hle_count) return NULL;
    return &g_hle[idx];
}

uint32_t g_alloc0(uint32_t size)
{
    return hle_alloc0(size);
}

/* The presentation window stand-in (see hle_internal.h).  game.dll tests
 * hFocusWindow for null before it creates its device, and DXVK's offscreen
 * presenter never dereferences it, so a stable non-null value is the whole
 * contract. */
void *hle_host_hwnd(void)
{
    return (void *)(uintptr_t)1;
}

/* ------------------------------------------------------------------ */
/* virtual-user harness (host.h)                                       */
/* ------------------------------------------------------------------ */

/* The Windows host drives its own presentation window with synthetic mouse and
 * keyboard messages - that is what WC3_CLICK_AT / WC3_CLICK_SEC / WC3_KEY_AT
 * do, and it is how the unattended menu tests work.  An `adb shell` process
 * has no window, no message queue and no input device, so these are no-ops:
 * the environment variables are inert here instead of pretending a click
 * happened.  Delivering real touches through the app process is a separate
 * step, and it will replace these bodies rather than add to them. */
void vu_host_pump(void) {}
void vu_host_move(int x, int y) { (void)x; (void)y; }
void vu_host_press(void) {}
void vu_host_release(void) {}
void vu_host_key_down(unsigned vk) { (void)vk; }
void vu_host_key_up(unsigned vk) { (void)vk; }
/* The Android click path calls the same helper from its first native move.
 * Keep the host.h contract real for any virtual-user caller: the first click
 * must not be the message that discovers the window is not active. */
void vu_host_activate(void) { input_activate_main(); }
void vu_host_client_size(int *w, int *h) { if (w) *w = 0; if (h) *h = 0; }
void vu_host_input_stats(unsigned *moves, unsigned *downs, unsigned *ups,
                         unsigned *dropped)
{
    if (moves) *moves = 0;
    if (downs) *downs = 0;
    if (ups) *ups = 0;
    if (dropped) *dropped = 0;
}

/* Argument bytes of a decorated __stdcall name ("Foo@12" -> 3 dwords). */
static int decorated_argc(const char *name)
{
    if (!name) return 0;
    const char *at = strrchr(name, '@');
    if (!at || !at[1]) return 0;
    char *end = NULL;
    long n = strtol(at + 1, &end, 10);
    if (end && !*end && n > 0 && n <= 1024 && (n & 3) == 0) return (int)(n / 4);
    return 0;
}

void hle_android_start(const char *exe_path, const char *cmdline)
{
    /* Turn the fixed layout into exact ranges plus page marks once.  Adjacent
     * arenas may coalesce in the range table, but every byte in the resulting
     * intervals is still backed by a fixed layout entry.  Doing it here keeps
     * later probes on the page path instead of walking all arenas. */
    static int layout_seeded;
    if (!layout_seeded) {
        layout_seeded = 1;
        for (unsigned i = 0; i < sizeof g_arenas / sizeof g_arenas[0]; i++)
            guest_range_add(g_arenas[i].lo, g_arenas[i].hi - g_arenas[i].lo);
    }

    wc3_hle_direct_touch_start();

    if (exe_path && *exe_path) g_exe_path = exe_path;
    /* The launcher takes its data directory from its own image path, so that
     * path has to be absolute before it is handed back as "Z:\...".  The caller
     * may pass a bare "war3.exe" (that is what the probe's argv[1] is), and a
     * bare name makes the game look for "war3.exe\War3.mpq" - i.e. treat the
     * executable as a directory. */
    {
        static char g_exe_abs[1024];
        char abs[1024];
        if (realpath(g_exe_path, abs)) {
            snprintf(g_exe_abs, sizeof g_exe_abs, "%s", abs);
            g_exe_path = g_exe_abs;
        }
    }
    posix_to_win(g_exe_path, g_exe_path_win, sizeof g_exe_path_win);
#if WC3_DEBUG
    g_trace = getenv("WC3_A_TRACE");
    g_va_trace = getenv("WC3_VA_TRACE") != NULL;
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    g_sync_trace = getenv("WC3_SYNC_TRACE") != NULL;
#endif
#if WC3_DEBUG
    g_wait_no_block = getenv("WC3_WAIT_NOBLOCK") != NULL;
#endif
#if WC3_DEBUG
    /* The object watch rides on the same per-dispatch hook as the tree trace,
     * so asking for it has to arm the hook too. */
    g_obj_watch = getenv("WC3_OBJ_WATCH") != NULL;
    g_tex_trace = getenv("WC3_TEX") != NULL;
    {
        const char *fl = getenv("WC3_FN");
        if (fl && *fl) {
            const char *p = fl;
            while (*p && g_fn_probe_n < 16) {
                while (*p == ',' || *p == ' ') p++;
                if (!*p) break;
                char *end = NULL;
                unsigned long v = strtoul(p, &end, 16);
                if (end == p) break;
                g_fn_probe[g_fn_probe_n++] = (uint32_t)v;
                p = end;
            }
        }
    }
    g_dispatch_diag = getenv("WC3_TREE") != NULL || g_obj_watch ||
                      g_tex_trace || g_fn_probe_n != 0;
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* The Battle.net probes need EAX at the next block entry, which is exactly
     * the dispatch hook.  The tag is debug-only; release never sets this. */
    g_dispatch_diag = 1;
#endif
#endif
    heap_init();
#if WC3_DEBUG && WC3_DEBUG_HLE
    hang_watch_start();
#endif
    if (!g_screen_known) {
        uint32_t sw = 800, sh = 600;
        const char *ew = getenv("WC3_DXVK_WIDTH");
        const char *eh = getenv("WC3_DXVK_HEIGHT");
        if (ew && atoi(ew) > 0) sw = (uint32_t)atoi(ew);
        if (eh && atoi(eh) > 0) sh = (uint32_t)atoi(eh);
        hle_android_set_screen_size(sw, sh);
    }
    reg_seed_sound_defaults();
    reg_seed_resolution_defaults();

    /* CRT data imports: the IAT slot holds the address of a pointer cell. */
    g_cmdline_cell = hle_alloc0(4);
    /* argv[0] is what the game uses to find its data directory, and it cuts at
     * the last backslash, so it has to be the Windows form as well. */
    const char *cl = (cmdline && *cmdline) ? cmdline : g_exe_path;
    if (!strcmp(cl, g_exe_path)) cl = g_exe_path_win;
    /* WC3_ARGS forwards real war3.exe switches from the Android front end.
     * It is how a test run starts straight in a map (-loadfile ...) instead of
     * navigating the menus, and it costs nothing for a normal launch.  Quote
     * the executable path because it contains a space: the guest's own
     * scanner stops at the first space otherwise. */
    char args_cmdline[1400];
    const char *extra_args = getenv("WC3_ARGS");
    if (extra_args && *extra_args) {
        if (cl == g_exe_path_win)
            snprintf(args_cmdline, sizeof args_cmdline, "\"%s\" %s",
                     g_exe_path_win, extra_args);
        else
            snprintf(args_cmdline, sizeof args_cmdline, "%s %s", cl, extra_args);
        cl = args_cmdline;
    }
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    /* WC3_NOSOUND=1: the map-load path can park on the game's own sound
     * failure panel when Miles cannot initialize its device.  The game has a
     * -nosound switch, but the Android front end has no command line of its
     * own, so append it here.  This is a diagnostic switch, not a release
     * default. */
    char ns_cmdline[1500];
    const char *ns = getenv("WC3_NOSOUND");
    if (ns && *ns && strcmp(ns, "0")) {
        snprintf(ns_cmdline, sizeof ns_cmdline, "%s -nosound", cl);
        cl = ns_cmdline;
    }
#endif
    g_cmdline_str = hle_guest_strdup(cl);
    wr32g(g_cmdline_cell, g_cmdline_str);

    g_fmode_cell = hle_alloc0(4);
    wr32g(g_fmode_cell, 0x4000);
    g_commode_cell = hle_alloc0(4);
    wr32g(g_commode_cell, 0);
    g_adjust_fdiv_cell = hle_alloc0(4);
    wr32g(g_adjust_fdiv_cell, 0);

    for (unsigned i = 0; i < sizeof g_defs / sizeof g_defs[0]; i++) {
        /* With DXVK the whole d3d9.dll surface, Direct3DCreate9 included, is
         * registered by hle_register_d3d9() below.  Registering the null
         * backend's entry as well would win: find_ent() returns the first
         * match, and this table is walked before that call. */
        if (d3d9_want_dxvk() && strcmp(g_defs[i].dll, "d3d9.dll") == 0) continue;
        reg_ent(g_defs[i].dll, g_defs[i].name, g_defs[i].ord, g_defs[i].fn,
                g_defs[i].argc, g_defs[i].cdecl_abi);
    }

    if (d3d9_want_dxvk()) hle_register_d3d9();

    /* The CRT resolves the SSE2 libm entry points lazily, so they used to be
     * registered here as null stubs.  Every one of them now has a real handler
     * in g_defs (see cr_*_sse2): a stub returns 0.0, not "nothing", and the
     * guest believes it. */

    /* Guest memory is mapped and the image is ready; only now can the 1.27
     * client-rectangle cache be invalidated safely. */
    g_guest_started = 1;
}

uint32_t hle_thunk(const char *dll, const char *name, uint16_t ordinal)
{
    if (!dll) dll = "?";
    if (!strcasecmp(dll, "MSVCR120.dll")) dll = "MSVCR80.dll";

    if (name && !strcasecmp(dll, "MSVCR80.dll")) {
        if (!strcmp(name, "_acmdln")) return g_cmdline_cell;
        if (!strcmp(name, "_p__fmode") || !strcmp(name, "_fmode")) return g_fmode_cell;
        if (!strcmp(name, "_p__commode") || !strcmp(name, "_commode")) return g_commode_cell;
        if (!strcmp(name, "_adjust_fdiv")) return g_adjust_fdiv_cell;
        if (!strcmp(name, "_HUGE")) {
            static uint32_t huge;
            if (!huge) {
                huge = hle_alloc0(8);
                wr32g(huge + 4, 0x7FF00000u);
            }
            return huge;
        }
    }

    HleEnt *e = find_ent(dll, name, ordinal);
    if (!e) {
        e = reg_ent(dll, name, ordinal, NULL, decorated_argc(name), 0);
        if (e->argc == 0 && name) e->argc = decorated_argc(name);
    }
    return GUEST_HLE_BASE + (uint32_t)(e - g_hle) * HLE_STRIDE;
}

/* The fast HLE path bypasses hle_call(), so the crash handler would otherwise
 * lose the guest register file on a fault that follows an import. */
void hle_android_note_cpu(CPU *c)
{
    g_last_cpu = c;
}

void hle_call(uint32_t thunk, CPU *c)
{
    unsigned idx = (unsigned)((thunk - GUEST_HLE_BASE) / HLE_STRIDE);
    if (idx >= g_hle_count) {
        fprintf(stderr, "[hle] bad thunk %08X\n", thunk);
        abort();
    }
    HleEnt *e = &g_hle[idx];
    e->calls++;
    g_last_cpu = c;

    /* The ring is debug evidence.  Release does not pay its stores on every
     * import and leaves the ring empty; a missing import still reads ra for
     * the one-shot diagnostic below. */
    uint32_t ra = 0;
#if WC3_DEBUG
    ra = rd32g(c->esp);
    g_ring[g_ring_pos].ra = ra;
    g_ring[g_ring_pos].name = e->name[0] ? e->name : e->dll;
    g_ring[g_ring_pos].esp = c->esp;
    g_ring_pos = (g_ring_pos + 1) % HLE_RING;
    if (g_ring_len < HLE_RING) g_ring_len++;
#endif

    if (e->fn == hle_stub) {
        note_missing(e);
        if (!ra) ra = rd32g(c->esp);
        if (e->calls <= 3) {
            fprintf(stderr, "[hle] missing %s!%s ord=%u ra=%08X argc=%u"
                            " stk=%08X %08X %08X %08X %08X %08X -> 0\n",
                    e->dll, e->name[0] ? e->name : "?", (unsigned)e->ord, ra,
                    e->argc, rd32g(c->esp + 4), rd32g(c->esp + 8),
                    rd32g(c->esp + 12), rd32g(c->esp + 16),
                    rd32g(c->esp + 20), rd32g(c->esp + 24));
        }
    }
#if WC3_DEBUG
    else if (g_trace) {
        /* "game" restricts the trace to calls made from game.dll (6F......):
         * the boot path spends its first 20 000 imports inside Storm and the
         * CRT, which is exactly the noise that hides the interesting tail. */
        int want = !strcmp(g_trace, "all") ||
                   (!strcmp(g_trace, "game") && ra >= 0x6F000000u && ra < 0x70000000u) ||
                   strstr(g_trace, e->name) != NULL;
        if (want && g_trace_budget) {
            g_trace_budget--;
            fprintf(stderr, "[hle] %s!%s ra=%08X a=%08X %08X %08X %08X\n",
                    e->dll, e->name, ra, arg32(c, 0), arg32(c, 1),
                    arg32(c, 2), arg32(c, 3));
        }
    }
#endif

    c->eip = thunk;
    uint32_t sbx = c->ebx, ssi = c->esi, sdi = c->edi, sbp = c->ebp;
    uint32_t esp_in = c->esp;
    e->fn(c);
    c->ebx = sbx; c->esi = ssi; c->edi = sdi; c->ebp = sbp;

    /* The cleanup below is a *promise* about the handler, not about the guest:
     * a handler may push onto the guest stack to call back into lifted code,
     * and if it does not restore esp the whole caller chain runs one frame
     * low.  The symptom is never here - it is a `__security_check_cookie`
     * failure thousands of imports later that names nothing - so check the
     * promise at the only place that can still attribute it. */
    uint32_t want = e->cdecl_abi ? 4u : 4u + (uint32_t)e->argc * 4u;
    if (c->esp != esp_in) {
        static unsigned reported;
        if (reported < 24) {
            reported++;
            fprintf(stderr, "[hle] STACK %s!%s argc=%u cdecl=%u moved=%+d\n",
                    e->dll, e->name[0] ? e->name : "?", e->argc, e->cdecl_abi,
                    (int)(c->esp - esp_in));
        }
    }
    /* Forced rather than incremented: a handler that leaves esp moved has
     * already broken the guest's frame, and adding the cleanup on top of the
     * wrong base compounds it. */
    c->esp = esp_in + want;
}

const char *hle_describe(uint32_t thunk)
{
    unsigned idx = (unsigned)((thunk - GUEST_HLE_BASE) / HLE_STRIDE);
    if (idx >= g_hle_count) return "";
    HleEnt *e = &g_hle[idx];
    return e->name[0] ? e->name : e->dll;
}

int hle_missing_count(void) { return g_miss_count; }
const char *hle_missing_at(int i)
{
    return (i >= 0 && i < g_miss_count) ? g_miss[i] : "";
}
unsigned hle_missing_calls(int i)
{
    return (i >= 0 && i < g_miss_count) ? g_miss_calls[i] : 0;
}
void hle_stop_on_game_dll(int on) { g_stop_game_dll = on; }
int hle_reached_game_dll(void) { return g_reached_game_dll; }

/* ------------------------------------------------------------------ */
/* report + crash handling                                             */
/* ------------------------------------------------------------------ */

static char g_report[8192];

static void report_begin(void)
{
    if (g_in_report) return;
    g_in_report = 1;
}

static void report_end(void)
{
    ssize_t ignored = write(2, g_report, strlen(g_report));
    (void)ignored;
    g_in_report = 0;
}

void hle_android_report(void)
{
    report_begin();
    size_t o = 0;
#define OUT(...) do { if (o < sizeof g_report - 1) \
        o += (size_t)snprintf(g_report + o, sizeof g_report - o, __VA_ARGS__); } while (0)
    OUT("\n===== android hle report =====\n");
    OUT("imports bound: %u   guest heap live=%u peak=%u\n",
        g_hle_count, wc3_guest_heap_live(), wc3_guest_heap_peak());
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    OUT("guest heap calls: alloc=%llu free=%llu steps/alloc=%.1f\n",
        wc3_guest_heap_alloc_calls(), wc3_guest_heap_free_calls(),
        wc3_guest_heap_alloc_calls()
            ? (double)wc3_guest_heap_alloc_steps() /
                  (double)wc3_guest_heap_alloc_calls()
            : 0.0);
#endif
    OUT("last calls (oldest first):\n");
    for (unsigned i = 0; i < g_ring_len; i++) {
        unsigned p = (g_ring_pos + HLE_RING - g_ring_len + i) % HLE_RING;
        OUT("  %s ra=%08X esp=%08X\n", g_ring[p].name, g_ring[p].ra, g_ring[p].esp);
    }
#if WC3_DEBUG
    /* The ring holds the newest 64; printing from index 0 printed the *oldest*
     * 48 of them, i.e. everything except the tail that explains the crash. */
    {
        unsigned want = g_disp_len < 48 ? g_disp_len : 48;
        OUT("last %u dispatch targets (oldest first):\n", want);
        for (unsigned i = g_disp_len - want; i < g_disp_len; i++) {
            unsigned p = (g_disp_pos + 64 - g_disp_len + i) % 64;
            OUT("  %08X\n", g_disp_ring[p]);
        }
    }
#endif
    OUT("unimplemented imports: %d distinct\n", g_miss_count);
    for (int i = 0; i < g_miss_count && i < 32; i++)
        OUT("  %-40s calls=%u\n", g_miss[i], g_miss_calls[i]);
    OUT("busiest imports:\n");
    for (int k = 0; k < 40; k++) {
        HleEnt *best = NULL;
        for (unsigned i = 0; i < g_hle_count; i++) {
            HleEnt *e = &g_hle[i];
            if (!e->calls) continue;
            if (!best || e->calls > best->calls) best = e;
        }
        if (!best) break;
        OUT("  %-24s %-34s %u\n", best->dll, best->name, best->calls);
        best->calls = 0;
    }
    OUT("==============================\n");
#undef OUT
    report_end();
}

/* guest_ok() validates a pointer against the layout, but the VirtualAlloc
 * arenas are mapped on demand: a range inside arena 2 is not readable until a
 * live block covers it.  Dereferencing an unmapped arena address inside the
 * crash handler killed the handler itself and truncated the report, so every
 * diagnostic read asks the live-block table first. */
static int crash_readable(uint32_t a, uint32_t n)
{
    uint64_t lo = a, hi = (uint64_t)a + n;
    if (hi > 0x100000000ull || !guest_ok(a, n)) return 0;
    static const struct { uint32_t lo, hi; } va[] = {
        { GUEST_VA_BASE,  GUEST_VA_BASE  + GUEST_VA_SIZE  },
        { GUEST_VA2_BASE, GUEST_VA2_BASE + GUEST_VA2_SIZE },
        { GUEST_VA3_BASE, GUEST_VA3_BASE + GUEST_VA3_SIZE },
        { GUEST_VA4_BASE, GUEST_VA4_BASE + GUEST_VA4_SIZE },
        { GUEST_VA5_BASE, GUEST_VA5_BASE + GUEST_VA5_SIZE },
        { GUEST_VA6_BASE, GUEST_VA6_BASE + GUEST_VA6_SIZE },
        { GUEST_VA7_BASE, GUEST_VA7_BASE + GUEST_VA7_SIZE },
    };
    for (unsigned i = 0; i < sizeof va / sizeof va[0]; i++) {
        if (lo < va[i].lo || hi > va[i].hi) continue;
        for (unsigned j = 0; j < g_va_live_n; j++) {
            uint64_t elo = g_va_live[j].addr;
            uint64_t ehi = elo + g_va_live[j].size;
            if (elo && lo >= elo && hi <= ehi) return 1;
        }
        return 0;
    }
    return 1;
}

/* A guest object whose [0] is zero is this port's dominant failure: the guest
 * either stored an HLE return value where it expected a vtable, or a
 * constructor never ran.  Eight dwords are enough to tell those apart, and the
 * crash handler runs before anything can move the object. */
static void crash_dump(const char *tag, uint32_t a, int ndw)
{
    char buf[256];
    if (!a || !crash_readable(a, (uint32_t)ndw * 4)) return;
    int n = snprintf(buf, sizeof buf, "[crash] %s %08X:", tag, a);
    ssize_t ig = write(2, buf, (size_t)n);
    (void)ig;
    for (int i = 0; i < ndw; i++) {
        n = snprintf(buf, sizeof buf, " %08X", rd32g(a + (uint32_t)i * 4));
        ig = write(2, buf, (size_t)n);
    }
    ig = write(2, "\n", 1);
    (void)ig;
}

/* Name a host address.  Every lifted function is an exported symbol
 * (`L_<guest VA>`), so one line says both "where" and "which guest function".
 * `off` is from the symbol when there is one, else from the image base, so a
 * host-side `llvm-nm` binary search can always finish the job. */
static void crash_sym(const char *tag, uintptr_t a)
{
    char buf[256];
    Dl_info di;
    const char *sym = "?";
    uintptr_t off = 0, base = 0;
    if (a && dladdr((void *)a, &di)) {
        base = (uintptr_t)di.dli_fbase;
        if (di.dli_sname && di.dli_saddr) {
            sym = di.dli_sname;
            off = a - (uintptr_t)di.dli_saddr;
        } else {
            off = a - base;
        }
    }
    int n = snprintf(buf, sizeof buf, "[crash] %s %llX %s+%llX base=%llX\n", tag,
                     (unsigned long long)a, sym, (unsigned long long)off,
                     (unsigned long long)base);
    ssize_t ig = write(2, buf, (size_t)n);
    (void)ig;
}

typedef struct {
    void **frames;
    int   count;
    int   max;
} BtState;

static _Unwind_Reason_Code bt_cb(struct _Unwind_Context *ctx, void *arg)
{
    BtState *s = (BtState *)arg;
    uintptr_t ip = (uintptr_t)_Unwind_GetIP(ctx);
    if (ip && s->count < s->max)
        s->frames[s->count++] = (void *)ip;
    return _URC_NO_REASON;
}

static void crash_handler(int sig, siginfo_t *si, void *ucv)
{
    char buf[2048];
    int n = snprintf(buf, sizeof buf,
                     "\n[crash] signal %d at %p (code %d)\n",
                     sig, si ? si->si_addr : 0, si ? si->si_code : 0);
    ssize_t ignored = write(2, buf, (size_t)n);
    (void)ignored;

    /* SIGABRT comes from libc's FORTIFY check, not from a bad guest address.
     * The native stack is the only way to see which DXVK lock was touched
     * after it had been destroyed. */
    if (sig == SIGABRT || sig == SIGSEGV || sig == SIGBUS) {
        void *frames[48];
        BtState st = { frames, 0, 48 };
        _Unwind_Backtrace(bt_cb, &st);
        for (int i = 0; i < st.count; i++) {
            n = snprintf(buf, sizeof buf, "[crash] bt %d %p\n",
                         i, frames[i]);
            ignored = write(2, buf, (size_t)n);
            crash_sym("  bt", (uintptr_t)frames[i]);
        }
    }

    /* The arm64 `pc` in the ucontext is the only address that names the
     * faulting instruction.  c->eip below is *not* it: hle_call() leaves it on
     * the last import thunk, so for a crash inside a lifted function that
     * happened after an import returned, c->eip points into our own HLE code.
     * LR is the return address of the function that was executing, which for a
     * fault inside a `static inline` helper (wr32, push32, ...) names the
     * *caller* - exactly the lifted function the guest address belongs to. */
    if (ucv) {
        const ucontext_t *uc = (const ucontext_t *)ucv;
#if defined(__aarch64__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
        uintptr_t lr = (uintptr_t)uc->uc_mcontext.regs[30];
#elif defined(__arm__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.arm_pc;
        uintptr_t lr = (uintptr_t)uc->uc_mcontext.arm_lr;
#elif defined(__x86_64__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        uintptr_t lr = 0;
#else
        uintptr_t pc = 0, lr = 0;
#endif
        crash_sym("host pc", pc);
        if (lr) crash_sym("host lr", lr);
#if WC3_DEBUG && WC3_DEBUG_HLE
        /* wc3_watch_dispatch() saves the CPU state at every dispatch entry,
         * including the pending VA target that dispatch_jmp() chains into.
         * Unlike the CPU struct itself these fields are not touched while the
         * lifted body runs, so they name the exact entry frame. */
        if (g_self_thread) {
            n = snprintf(buf, sizeof buf,
                         "[crash] dispatch entry target=%08X eip=%08X esp=%08X ebp=%08X\n",
                         g_self_thread->last_target, g_self_thread->last_eip,
                         g_self_thread->last_esp, g_self_thread->last_ebp);
            ignored = write(2, buf, (size_t)n);
        }
#endif
#if WC3_DEBUG
#if defined(__aarch64__)
        /* A lifted function keeps the per-thread CPU pointer in x0 while it
         * executes an inlined wr32/wrss: the helper reads its base from x0.
         * g_last_cpu is refreshed only at dispatch/import entry, so after a
         * long lifted body its fields are stale.  x0 is safe to dereference
         * exactly when it still names the same CPU struct as g_last_cpu. */
        {
            uintptr_t x0 = (uintptr_t)uc->uc_mcontext.regs[0];
            if (x0 && x0 == (uintptr_t)g_last_cpu) {
                CPU *exact = (CPU *)x0;
                n = snprintf(buf, sizeof buf,
                             "[crash] exact eip=%08X esp=%08X ebp=%08X eax=%08X "
                             "ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                             exact->eip, exact->esp, exact->ebp, exact->eax,
                             exact->ebx, exact->ecx, exact->edx, exact->esi,
                             exact->edi);
                ignored = write(2, buf, (size_t)n);
                uint32_t fp = exact->ebp;
                if (fp && crash_readable(fp, 0x20)) {
                    n = snprintf(buf, sizeof buf,
                                 "[crash] exact frame [%08X..]:", fp);
                    ignored = write(2, buf, (size_t)n);
                    for (int i = 0; i < 8; i++) {
                        n = snprintf(buf, sizeof buf, " %08X", rd32g(fp + (uint32_t)i * 4));
                        ignored = write(2, buf, (size_t)n);
                    }
                    ignored = write(2, "\n", 1);
                }
            }
        }
#endif
        /* g_last_cpu is a pointer to the live per-thread CPU and is refreshed
         * on every dispatch and import, so its general registers are the ones
         * at the fault.  arm64 x0 is *not* a reliable CPU pointer here: at an
         * arbitrary instruction inside a lifted function the compiler may
         * have reused it.  Reading the thread-local pointer avoids a second
         * fault inside the handler. */
        CPU *live = g_last_cpu;
        Dl_info di;
        if (live && dladdr((void *)pc, &di) && di.dli_sname &&
            di.dli_sname[0] == 'L') {
            n = snprintf(buf, sizeof buf,
                         "[crash] live eip=%08X esp=%08X ebp=%08X eax=%08X "
                         "ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                         live->eip, live->esp, live->ebp, live->eax,
                         live->ebx, live->ecx, live->edx, live->esi, live->edi);
            ignored = write(2, buf, (size_t)n);
            if (live->ebx && crash_readable(live->ebx, 24)) {
                n = snprintf(buf, sizeof buf, "[crash] live slot %08X:", live->ebx);
                ignored = write(2, buf, (size_t)n);
                for (int i = 0; i < 6; i++) {
                    n = snprintf(buf, sizeof buf, " %08X", rd32g(live->ebx + (uint32_t)i * 4));
                    ignored = write(2, buf, (size_t)n);
                }
                ignored = write(2, "\n", 1);
            }
        }
#endif
    }

    /* The fault address alone is not actionable: a guest read at base-0x1C can
     * come from a hundred places.  The last CPU that entered an import is the
     * one that was running, and its esp/ebp identify the frame. */
    CPU *c = g_last_cpu;
    if (c) {
        n = snprintf(buf, sizeof buf,
                     "[crash] eip=%08X esp=%08X ebp=%08X eax=%08X ebx=%08X "
                     "ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                     c->eip, c->esp, c->ebp, c->eax, c->ebx,
                     c->ecx, c->edx, c->esi, c->edi);
        ignored = write(2, buf, (size_t)n);

        uint32_t sp = c->esp & ~3u;
        if (crash_readable(sp, 4 * 20)) {
            n = snprintf(buf, sizeof buf, "[crash] stack:");
            ignored = write(2, buf, (size_t)n);
            for (int i = 0; i < 20; i++) {
                n = snprintf(buf, sizeof buf, " %08X", rd32g(sp + i * 4));
                ignored = write(2, buf, (size_t)n);
            }
            ignored = write(2, "\n", 1);
        }
#if WC3_DEBUG
        n = snprintf(buf, sizeof buf, "[crash] last dispatch %08X\n",
                     g_disp_len ? g_disp_ring[(g_disp_pos + 63) % 64] : 0);
        ignored = write(2, buf, (size_t)n);
#endif

        /* The guest EBP chain is the only call stack the crash has: the host
         * stack is C frames of the interpreter, not the guest's.  Every lifted
         * function keeps ebp as the guest does, so [ebp] -> caller's ebp and
         * [ebp+4] -> the return address into the caller. */
        {
            uint32_t fp = c->ebp;
            for (int i = 0; i < 12 && fp && guest_ok(fp, 8); i++) {
                uint32_t next = rd32g(fp), ra = rd32g(fp + 4);
                n = snprintf(buf, sizeof buf, "[crash] frame %d ebp=%08X ra=%08X\n",
                             i, fp, ra);
                ignored = write(2, buf, (size_t)n);
                if (next <= fp) break;
                fp = next;
            }
        }

        /* A `__security_check_cookie` failure has two very different causes and
         * the frame alone cannot tell them apart: the per-frame copy at
         * [ebp-4] can be clobbered (a bad write or a wrong ebp), or the global
         * cookie itself can be (a wild write anywhere earlier).  WC3_COOKIE
         * names the global so the report can compare the two. */
        {
            const char *cv = getenv("WC3_COOKIE");
            if (cv && *cv) {
                uint32_t ga = (uint32_t)strtoul(cv, NULL, 16);
                uint32_t gv = guest_ok(ga, 4) ? rd32g(ga) : 0;
                uint32_t fv = (c->ebp && guest_ok(c->ebp - 4, 4)) ? rd32g(c->ebp - 4) : 0;
                n = snprintf(buf, sizeof buf,
                             "[crash] cookie global[%08X]=%08X frame[ebp-4]=%08X\n",
                             ga, gv, fv);
                ignored = write(2, buf, (size_t)n);
            }
        }

#if WC3_DEBUG
        /* The last dispatches, newest last.  A stack cookie failure is
         * diagnosed by the call path, and this ring is the only record of it
         * that survives: the guest EBP chain above is already walking a frame
         * that may be the corrupt one. */
        {
            unsigned cnt = g_disp_len < 64 ? g_disp_len : 64;
            n = snprintf(buf, sizeof buf, "[crash] dispatch:");
            ignored = write(2, buf, (size_t)n);
            for (unsigned i = cnt; i > 0; i--) {
                uint32_t t = g_disp_ring[(g_disp_pos - i) & 63];
                n = snprintf(buf, sizeof buf, " %08X", t);
                ignored = write(2, buf, (size_t)n);
            }
            ignored = write(2, "\n", 1);
        }
#endif

        /* hle_call() sets c->eip to the thunk before running the handler and
         * never restores it, so an eip inside the thunk window means only that
         * an import was the last thing *entered* - it is the faulting import
         * while a handler is still running, and a stale address for a crash in
         * a lifted function that happens after one returned.  Hence "last". */
        if (c->eip >= GUEST_HLE_BASE &&
            c->eip < GUEST_HLE_BASE + (uint32_t)HLE_MAX * HLE_STRIDE) {
            unsigned i = (unsigned)((c->eip - GUEST_HLE_BASE) / HLE_STRIDE);
            if (i < g_hle_count) {
                n = snprintf(buf, sizeof buf, "[crash] last import %s!%s argc=%u\n",
                             g_hle[i].dll, g_hle[i].name[0] ? g_hle[i].name : "?",
                             g_hle[i].argc);
                ignored = write(2, buf, (size_t)n);
            }
        }

        /* The object the guest was about to call through.  `eax == ecx == this`
         * is the shape of a __thiscall that just returned `this` (AddRef), so
         * dumping both is free and usually names the culprit outright. */
        crash_dump("eax obj", c->eax, 8);
        if (c->ecx != c->eax) crash_dump("ecx obj", c->ecx, 8);
    }

    /* A fault inside one of the VirtualAlloc arenas is either the guest
     * touching a block it already released, or us handing out a range we
     * never mapped.  The tables say which. */
    if (si && guest_host_contains(si->si_addr)) {
        uint32_t a = guest_host_va(si->si_addr);
        if (a >= GUEST_VA_BASE) {
            char d[64];
            va_describe(a, d, sizeof d);
            n = snprintf(buf, sizeof buf, "[crash] arena %08X: %s\n", a, d);
            ignored = write(2, buf, (size_t)n);
        }
    }

    {
        const char *od = getenv("WC3_OBJ_DUMP");
        if (od && *od) crash_dump("WC3_OBJ_DUMP", (uint32_t)strtoul(od, NULL, 16), 16);
    }

    hle_android_report();
    fflush(NULL);
    wc3_crash_emit("signal", 139, NULL, 1);
    _exit(139);
}

void hle_install_crash_handler(void)
{
    static char altstack[65536];
    stack_t ss;
    ss.ss_sp = altstack;
    ss.ss_size = sizeof altstack;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    /* The generated dispatcher calls abort() on an unknown guest target; the
     * report has to survive that or the run says nothing about what led to
     * it.  SIGABRT is not a memory fault, so it needs its own registration. */
    sigaction(SIGABRT, &sa, NULL);
}

/* ------------------------------------------------------------------ */
/* dispatcher diagnostics required by the generated table              */
/* ------------------------------------------------------------------ */

#if WC3_DEBUG
/* Argument trace for the handful of guest functions that decide a question the
 * HLE cannot answer from its own side.  Called from the generated dispatcher
 * for *every* dispatch, so the gate has to be a few compares.
 *
 * The archive check (docs/ANDROID.md) is decided by Storm #289.  Its result is
 * in eax, which no host hook can see - but `dispatch_jmp` to L_1501F84B is how
 * the callee reports success, and that *is* a dispatch, so a window over the
 * call tree names the branch that was taken. */
static unsigned g_watch_n;
static int g_tree_left;
/* Set while a watched callee is running: `esp` is the value at its entry, so
 * any later dispatch with a *higher* esp means the call has returned and eax
 * still holds its result (the caller only runs test/branch before the next
 * call).  This is the one way a host hook can read a guest return value. */
static int g_rw_on;
static uint32_t g_rw_esp;
static unsigned g_lf_n;
static unsigned g_open_n;
static unsigned g_err_n;
/* Only the thread that entered the watched call is interesting.  Storm runs an
 * async-I/O thread that polls GetTickCount/WaitForSingleObject in a tight loop
 * (0x1501EB20 -> 0x1501F050 -> ...); left unfiltered it consumes the whole
 * window in a few microseconds and the trace says nothing about the caller.
 * Every guest thread gets its own stack out of GUEST_THREAD_STACK_BASE and the
 * main thread keeps GUEST_STACK_BASE, so the stack address identifies which
 * one is running. */
static uint32_t g_tree_stack;

/* WC3_OBJ_WATCH=1 dumps every object that the generic `IUnknown::AddRef`
 * (0x6F06C390) hands back.  The round-3 crash was a `this` with [0] == 0 - an
 * object that exists and is reference counted but has no vtable - and the only
 * thing that can say *who* produced it is the AddRef's return address.  A zero
 * vtable is printed every time (capped), a healthy one only a few times. */
static unsigned g_obj_watch_zero;
static unsigned g_obj_watch_ok;
#endif

#if WC3_DEBUG
static void watch_dispatch(uint32_t target, uint32_t esp, uint32_t ebp)
{
    if (g_tree_left > 0 && (esp & 0xFF000000u) == g_tree_stack) {
        const char *nm = target >= 0x7F000000u && target < 0x7F100000u
                       ? hle_describe(target) : NULL;
        /* toupper is called once per character per hash pass - 300+ lines of
         * noise that says nothing.  Everything else stays. */
        if (!nm || strcmp(nm, "toupper") != 0) {
            g_tree_left--;
            if (nm)
                fprintf(stderr, "[tree] %08X %-28s ra=%08X stk=%08X %08X %08X\n",
                        target, nm, rd32g(esp), rd32g(esp + 4), rd32g(esp + 8),
                        rd32g(esp + 12));
            else
                fprintf(stderr, "[tree] %08X ra=%08X stk=%08X %08X %08X\n", target,
                        rd32g(esp), rd32g(esp + 4), rd32g(esp + 8), rd32g(esp + 12));
        }
    }
    if (g_watch_n >= 80) return;
    switch (target) {
    case 0x15022170u:      /* Storm #289: SFileOpenArchive(name, priority, flags) */
        g_watch_n++;
        g_tree_left = 700;
        g_tree_stack = esp & 0xFF000000u;
        fprintf(stderr, "[disp] #289(hArc=%08X, \"%s\", scope=%u) ra=%08X\n",
                rd32g(esp + 4), gstr(rd32g(esp + 8)), rd32g(esp + 12),
                rd32g(esp));
        break;
    case 0x6F330AB0u:      /* font table loader: ecx/edx carry the vector and buffer */
        g_watch_n++;
        g_tree_left = 900;
        g_tree_stack = esp & 0xFF000000u;
        fprintf(stderr, "[disp] fontlist(out=%08X) ra=%08X\n",
                rd32g(esp + 4), rd32g(esp));
        break;
    /* Storm #279, the "read a whole file into a malloc'd buffer" helper that
     * 0x6F330C40 uses for font\font.gid.  It returns 0 for font.gid, which is
     * the whole reason the font list is empty and the game shows "unable to
     * initialize".  Arm the tree window here so the trace shows the branch it
     * takes inside. */
    case 0x150224E0u: {    /* Storm #279: read a whole file into a buffer */
        const char *nm = gstr(rd32g(esp + 4));
        if (g_lf_n++ < 24)
            fprintf(stderr, "[disp] LoadFile(\"%s\") &buf=%08X &size=%08X ra=%08X\n",
                    nm, rd32g(esp + 8), rd32g(esp + 12), rd32g(esp));
        if (strstr(nm, "font.")) {
            g_watch_n++;
            g_tree_left = 4000;
            g_tree_stack = esp & 0xFF000000u;
            fprintf(stderr, "[disp]   ^ arming tree window\n");
        }
        break;
    }
    /* The open-by-name step inside LoadFile.  Its name argument is the only
     * thing that decides whether the MPQ hash probe can hit at all. */
    case 0x15022BA0u:
        if (g_open_n++ < 12)
            fprintf(stderr, "[disp]   open(\"%s\", scope=%u) ra=%08X\n",
                    gstr(rd32g(esp + 8)), rd32g(esp + 12), rd32g(esp));
        break;
    /* 0x6F046CF0's loop calls #289 through this thunk, and its frame is intact
     * at that moment: [ebp-0x60] is the count 0x6F330AB0 produced, [ebp-0x64]
     * the entry array.  Reading it here is the only way to see the value - it
     * is a stack local of a function that has already returned by the time the
     * dialog is up. */
    case 0x6F07C792u:
        g_watch_n++;
        fprintf(stderr, "[disp] check-loop: count=%u array=%08X vec.count=%u\n",
                rd32g(ebp - 0x60), rd32g(ebp - 0x64), rd32g(ebp - 0x68));
        break;
    /* The two tails of the MPQ open path: 0x1501F84B is "the hash probe found
     * a block", 0x1501F817 is "the path resolved to a file on disk".  Printing
     * them unconditionally answers "did the lookup succeed" for every name,
     * even when the tree window has already been used up. */
    case 0x1501F84Bu:
        g_watch_n++;
        fprintf(stderr, "[disp]   hash HIT\n");
        break;
    case 0x1501F817u:
        g_watch_n++;
        fprintf(stderr, "[disp]   disk FOUND\n");
        break;
    default:
        break;
    }
}
#endif

#if WC3_DEBUG
void wc3_trace_dispatch(uint32_t target, uint32_t esp, uint32_t ebp){
    g_disp_ring[g_disp_pos++ & 63] = target;
    if (g_disp_len < 64) g_disp_len++;

#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_self_thread) {
        g_self_thread->last_target = target;
        g_self_thread->last_esp = esp;
        g_self_thread->last_ebp = ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_last_target = target;
        g_main_last_esp = esp;
        g_main_last_ebp = ebp;
        g_main_dispatch_count++;
    }
#endif

#if WC3_DEBUG
    /* Temporary stream-start diagnostics.  The game's sound object methods are
     * 0x6F0AD5A0 (open) and 0x6F0AFEF0 (play).  Watching them together with the
     * Mss32 exports tells us which object owns which handle and whether the
     * MP3 open succeeded. */
    if (target == 0x6F0AD5A0u || target == 0x6F0AFEF0u ||
        target == 0x3510B340u || target == 0x3510AD60u ||
        target == 0x3510AE30u || target == 0x3510A9F0u ||
        target == 0x3511CDD0u)
        g_dispatch_diag = 1;
#endif

#if WC3_DEBUG
    /* Temporary sound-path trace: these are the Mss32 exports the game must
     * call to load and start a sample or stream.  Seeing which ones never
     * arrive separates "the game never asked for music" from "Miles failed to
     * decode/mix it".  Keep the count small; this runs on every dispatch. */
    {
        static unsigned mss_api_log;
        if (mss_api_log < 512) {
            uint32_t a0 = guest_ok(esp + 4, 4) ? rd32g(esp + 4) : 0;
            uint32_t a1 = guest_ok(esp + 8, 4) ? rd32g(esp + 8) : 0;
            uint32_t a2 = guest_ok(esp + 12, 4) ? rd32g(esp + 12) : 0;
            uint32_t a3 = guest_ok(esp + 16, 4) ? rd32g(esp + 16) : 0;
            uint32_t a4 = guest_ok(esp + 20, 4) ? rd32g(esp + 20) : 0;
            int hit = 1;
#define MSS_WATCH_RET(name_) do { \
                g_mss_ret_watch = guest_ok(esp, 4) ? rd32g(esp) : 0; \
                g_mss_ret_name = (name_); \
                g_dispatch_diag = 1; \
            } while (0)
            switch (target) {
            case 0x35102A80u:
                fprintf(stderr, "[mss-api] set_preference(%u, %d)\n",
                        a0, (int32_t)a1); break;
            case 0x351041D0u:
                fprintf(stderr, "[mss-api] allocate_sample_handle(dig=%08X)\n", a0); break;
            case 0x351043E0u:
                fprintf(stderr, "[mss-api] release_sample_handle(%08X)\n", a0); break;
            case 0x351044B0u:
                fprintf(stderr, "[mss-api] init_sample(%08X)\n", a0); break;
            case 0x35104580u:
                fprintf(stderr, "[mss-api] set_sample_file(%08X image=%08X block=%u)\n",
                        a0, a1, a2); MSS_WATCH_RET("set_sample_file"); break;
            case 0x35104690u:
                fprintf(stderr, "[mss-api] set_named_sample_file(%08X \"%s\" image=%08X size=%u block=%u)\n",
                        a0, gstr(a1), a2, a3, a4); MSS_WATCH_RET("set_named_sample_file"); break;
            case 0x35104E80u:
                fprintf(stderr, "[mss-api] start_sample(%08X)\n", a0);
                MSS_WATCH_RET("start_sample"); break;
            case 0x351050F0u:
                fprintf(stderr, "[mss-api] end_sample(%08X)\n", a0); break;
            case 0x3510A9F0u: {
                uint32_t cb0 = rd32g(0x3514E504u), cb1 = rd32g(0x3514E508u);
                uint32_t cb2 = rd32g(0x3514E50Cu), cb3 = rd32g(0x3514E510u);
                fprintf(stderr, "[mss-api] open_stream(dig=%08X \"%s\" mem=%u) "
                                "ra=%08X callbacks=%08X/%08X/%08X/%08X\n",
                        a0, gstr(a1), a2,
                        guest_ok(esp, 4) ? rd32g(esp) : 0, cb0, cb1, cb2, cb3);
                MSS_WATCH_RET("open_stream");
                break;
            }
            case 0x3511B670u:
                fprintf(stderr, "[mss-api] set_file_callbacks(%08X,%08X,%08X,%08X)\n",
                        a0, a1, a2, a3); break;
            case 0x3511B5A0u:
                fprintf(stderr, "[mss-api] set_file_async_callbacks(%08X,%08X,%08X,%08X,%08X)\n",
                        a0, a1, a2, a3, a4); break;
            case 0x3510AB00u:
                fprintf(stderr, "[mss-api] close_stream(%08X)\n", a0); break;
            case 0x3510AC90u:
                fprintf(stderr, "[mss-api] start_stream(%08X) ra=%08X\n", a0,
                        guest_ok(esp, 4) ? rd32g(esp) : 0);
                MSS_WATCH_RET("start_stream"); break;
            case 0x3510AD60u:
                fprintf(stderr, "[mss-api] pause_stream(%08X onoff=%d)\n",
                        a0, (int32_t)a1);
                g_dispatch_diag = 1; break;
            case 0x3510B340u:
                fprintf(stderr, "[mss-api] set_stream_loop_count(%08X loop=%d)\n",
                        a0, (int32_t)a1);
                g_dispatch_diag = 1; break;
            case 0x3510AE30u:
                fprintf(stderr, "[mss-api] set_stream_volume(%08X vol=%d) ra=%08X\n",
                        a0, (int32_t)a1,
                        guest_ok(esp, 4) ? rd32g(esp) : 0);
                g_dispatch_diag = 1; break;
            case 0x3510D020u:
                fprintf(stderr, "[mss-api] primary_digital_driver(flags=%08X)\n", a0); break;
            case 0x35102C30u:
                fprintf(stderr, "[mss-api] set_error(\"%s\")\n", gstr(a0)); break;
            case 0x3511CDD0u:
                fprintf(stderr, "[mss-api] stream_init\n"); break;
            case 0x351047B0u:
                fprintf(stderr, "[mss-api] set_sample_processor(sample=%08X index=%u provider=%08X)\n",
                        a0, a1, a2); break;
            case 0x35125C40u:
                fprintf(stderr, "[mss-api] RIB_register_interface(%08X)\n", a0); break;
            case 0x35126360u:
                fprintf(stderr, "[mss-api] RIB_unregister_interface(%08X)\n", a0); break;
            case 0x6F080E80u:
                fprintf(stderr, "[mss-file] open(\"%s\")\n", gstr(a0)); break;
            case 0x6F07E940u:
                fprintf(stderr, "[mss-file] close(handle=%08X)\n", a0); break;
            case 0x6F081580u:
                fprintf(stderr, "[mss-file] seek(handle=%08X off=%d whence=%u)\n",
                        a0, (int32_t)a1, a2); break;
            case 0x6F0810C0u:
                fprintf(stderr, "[mss-file] read(handle=%08X buf=%08X len=%u)\n",
                        a0, a1, a2); break;
            default:
                hit = 0;
                break;
            }
            if (hit) mss_api_log++;
        }
    }

    if (g_trace_mssfast_open &&
        target >= GUEST_IMAGE_MSSFAST &&
        target < GUEST_IMAGE_MSSFAST + 0x00020000u)
        fprintf(stderr, "[mss] mssfast dispatch %08X esp=%08X\n",
                target, esp);
#endif

#if WC3_DEBUG
    {
        static unsigned asi_log;
        if (target == 0x3510A9F0u) asi_log = 0;
        if (target >= GUEST_IMAGE_MP3DEC &&
            target < GUEST_IMAGE_MP3DEC + 0x0002A000u &&
            asi_log < 600) {
            uint32_t a0 = guest_ok(esp + 4, 4) ? rd32g(esp + 4) : 0;
            uint32_t a1 = guest_ok(esp + 8, 4) ? rd32g(esp + 8) : 0;
            uint32_t a2 = guest_ok(esp + 12, 4) ? rd32g(esp + 12) : 0;
            uint32_t a3 = guest_ok(esp + 16, 4) ? rd32g(esp + 16) : 0;
            fprintf(stderr, "[asi] %08X a0=%08X a1=%08X a2=%08X a3=%08X\n",
                    target, a0, a1, a2, a3);
            asi_log++;
        }
    }
#endif

#if WC3_DEBUG
    if (target >= GUEST_IMAGE_STORM) watch_dispatch(target, esp, ebp);
#endif
}
#endif

#if WC3_DEBUG
void wc3_host_stack_guard(uint32_t target, uint32_t esp)
{
    (void)target; (void)esp;
}
#endif

#if WC3_DEBUG
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* Battle.net login flow probes.  The generated dispatcher calls this hook
 * before every lifted block, so the guest EAX at a target is still the return
 * value of the preceding call.  That is the only host-visible way to read
 * SFileOpenArchive/SFileAuthenticateArchive results: Storm and Game.dll are
 * lifted guest code, not HLE.
 *
 * Keep the switch to exact addresses and exact block entries.  A match prints
 * one line; the caps stop a failed login from filling the log every frame. */
static unsigned g_bnet_probe_n;
static unsigned g_bnet_prepatch_n;
static uint32_t g_bnet_last_conn;
static uint32_t g_bnet_last_state = 0xFFFFFFFFu;

/* Warden module-cache probes.  The login crash reads a module pointer from
 * `connection + 0x10 + 0x20` (the two-slot cache) and dereferences it.  Print
 * the connection, the index and both slot pointers at the three points where
 * that cache is entered, so a garbage index and a garbage slot value can be
 * told apart without guessing from the fault address. */
static unsigned g_warden_probe_n;

static void warden_dispatch_probe(CPU *c, uint32_t target)
{
    if (g_warden_probe_n >= 200u) return;

    switch (target) {
    case 0x6F9AEA60u:
        fprintf(stderr,
                "[warden] enqueue this=%08X a1=%08X a2=%08X a3=%08X\n",
                c->ecx,
                crash_readable(c->esp + 4u, 4) ? rd32g(c->esp + 4u) : 0,
                crash_readable(c->esp + 8u, 4) ? rd32g(c->esp + 8u) : 0,
                crash_readable(c->esp + 12u, 4) ? rd32g(c->esp + 12u) : 0);
        g_warden_probe_n++;
        break;
    case 0x6F8E3FA0u: {
        uint32_t conn = c->ecx;
        uint32_t idx = crash_readable(conn + 0x30u, 4) ? rd32g(conn + 0x30u)
                                                 : 0xFFFFFFFFu;
        fprintf(stderr, "[warden] send conn=%08X idx=%08X s0=%08X s1=%08X\n",
                conn, idx,
                crash_readable(conn + 0x18u, 4) ? rd32g(conn + 0x18u) : 0,
                crash_readable(conn + 0x24u, 4) ? rd32g(conn + 0x24u) : 0);
        g_warden_probe_n++;
        break;
    }
    case 0x6F9AEAFEu: {
        uint32_t thisp = crash_readable(c->ebp - 0x114u, 4)
                       ? rd32g(c->ebp - 0x114u) : 0;
        uint32_t idx = (thisp && crash_readable(thisp + 0x20u, 4))
                     ? rd32g(thisp + 0x20u) : 0xFFFFFFFFu;
        fprintf(stderr,
                "[warden] build this=%08X idx=%08X s0=%08X s1=%08X ebp=%08X\n",
                thisp, idx,
                (thisp && crash_readable(thisp + 0x8u, 4))
                    ? rd32g(thisp + 0x8u) : 0,
                (thisp && crash_readable(thisp + 0x14u, 4))
                    ? rd32g(thisp + 0x14u) : 0,
                c->ebp);
        g_warden_probe_n++;
        break;
    }
    case 0x6F9AEFD0u: {
        uint32_t thisp = crash_readable(c->ebp - 0x114u, 4)
                       ? rd32g(c->ebp - 0x114u) : 0;
        uint32_t idx = (thisp && crash_readable(thisp + 0x20u, 4))
                     ? rd32g(thisp + 0x20u) : 0xFFFFFFFFu;
        fprintf(stderr,
                "[warden] lookup this=%08X idx=%08X ebx=%08X "
                "s0=%08X s1=%08X\n",
                thisp, idx, c->ebx,
                (thisp && crash_readable(thisp + 0x8u, 4))
                    ? rd32g(thisp + 0x8u) : 0,
                (thisp && crash_readable(thisp + 0x14u, 4))
                    ? rd32g(thisp + 0x14u) : 0);
        g_warden_probe_n++;
        break;
    }
    default:
        break;
    }
}

static uint32_t bnet_login_conn(CPU *c)
{
    if (!guest_ok(c->edi + 0x5F8u, 4)) return 0;
    return rd32g(c->edi + 0x5F8u);
}

static uint32_t bnet_login_state(uint32_t conn)
{
    if (!conn || !guest_ok(conn + 0x16Cu, 4)) return 0xFFFFFFFFu;
    return rd32g(conn + 0x16Cu);
}

static void battle_net_dispatch_probe(CPU *c, uint32_t target)
{
    warden_dispatch_probe(c, target);
    if (g_bnet_probe_n >= 400u) return;

    switch (target) {
    case 0x6F0942D0u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F094308u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check body path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094364u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check archive-open path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094780u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F094807u: {
        uint32_t status = guest_ok(c->ebp - 0x12Cu, 4)
                        ? rd32g(c->ebp - 0x12Cu) : 0xFFFFFFFFu;
        uint32_t archive = guest_ok(c->ebp - 0x10Cu, 4)
                        ? rd32g(c->ebp - 0x10Cu) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] checkrev auth status=%08X archive=%08X "
                    "path=\"%s\"\n", status, archive, gstr(c->ebx));
        break;
    }
    case 0x6F09483Bu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev extract path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F0948ECu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev cleanup result=%u\n", c->esi);
        break;
    case 0x6F094930u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F09497Fu: {
        uint32_t status = guest_ok(c->ebp - 0x114u, 4)
                        ? rd32g(c->ebp - 0x114u) : 0xFFFFFFFFu;
        uint32_t archive = guest_ok(c->ebp - 0x10Cu, 4)
                        ? rd32g(c->ebp - 0x10Cu) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] extrawork auth status=%08X archive=%08X "
                    "path=\"%s\"\n", status, archive, gstr(c->ebx));
        break;
    }
    case 0x6F0949B3u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork extract path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094A50u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork cleanup result=%u\n", c->esi);
        break;
    case 0x6F07C6A2u: {
        uint32_t ra = rd32g(c->esp);
        if (ra != 0x6F094375u && ra != 0x6F0947EDu &&
            ra != 0x6F094967u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileOpenArchive path=\"%s\" ra=%08X\n",
                    gstr(rd32g(c->esp + 4u)), ra);
        break;
    }
    case 0x6F8B5DAEu: {
        uint32_t ra = rd32g(c->esp);
        if (ra != 0x6F09438Fu && ra != 0x6F094822u &&
            ra != 0x6F09499Au) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileAuthenticateArchive archive=%08X "
                    "status_out=%08X ra=%08X\n",
                    rd32g(c->esp + 4u), rd32g(c->esp + 8u), ra);
        break;
    }
    case 0x6F07C6BAu: {
        uint32_t ra = rd32g(c->esp);
        if ((ra & 0xFFFFF000u) != 0x6F094000u) break;
        if (g_bnet_prepatch_n++ >= 24u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileOpenFileEx archive=%08X name=\"%s\" "
                    "ra=%08X\n",
                    rd32g(c->esp + 4u), gstr(rd32g(c->esp + 8u)), ra);
        break;
    }
    case 0x6F07C684u:
        if ((rd32g(c->esp) & 0xFFFFF000u) != 0x6F094000u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] call SFileCloseArchive archive=%08X ra=%08X\n",
                    rd32g(c->esp + 4u), rd32g(c->esp));
        break;
    case 0x6F094739u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check AUTH-REJECT status=%08X path=\"%s\"\n",
                    c->eax, gstr(c->ebx));
        break;
    case 0x6F094744u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check ARCHIVE-OPEN-FAILED eax=%08X path=\"%s\"\n",
                    c->eax, gstr(c->ebx));
        break;
    case 0x6F094641u: {
        if (g_bnet_prepatch_n++ >= 12u) break;
        uint32_t archive = guest_ok(c->ebp - 0x710u, 4)
                         ? rd32g(c->ebp - 0x710u) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check NO-PREPATCH archive=%08X path=\"%s\"\n",
                    archive, gstr(c->ebx));
        break;
    }
    case 0x6F09475Au:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check BNUPDATE-FAILED path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F2EBAB0u: {
        uint32_t conn = c->ecx;
        uint32_t state = bnet_login_state(conn);
        if (conn != g_bnet_last_conn || state != g_bnet_last_state) {
            g_bnet_last_conn = conn;
            g_bnet_last_state = state;
            if (++g_bnet_probe_n <= 400u)
                fprintf(stderr, "[bnet] state tick conn=%08X state=%u\n",
                        conn, state);
        }
        break;
    }
    case 0x6F2EBB4Au: {
        uint32_t conn = bnet_login_conn(c);
        uint32_t cached = guest_ok(0x6FCD52F0u, 4)
                        ? rd32g(GVA(0x6FCD52F0u)) : 0xFFFFFFFFu;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] state 2 patch-check conn=%08X state=%u cached=%08X\n",
                    conn, bnet_login_state(conn), cached);
        break;
    }
    case 0x6F8BE5A0u:
        if (rd32g(c->esp) != 0x6F2EBBC2u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check query path=\"%s\" key=%08X\n",
                    gstr(c->edx), c->ecx);
        break;
    case 0x6F2EBB6Fu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check dispatch eax=%08X (cached result/flag)\n",
                    c->eax);
        break;
    case 0x6F2EBBF3u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check mapped result 0x26 (success)\n");
        break;
    case 0x6F2EBBE7u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check mapped result 0x27 "
                    "(ERROR_ID_UPGRADEFAILED)\n");
        break;
    case 0x6F2EBBFDu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check mapped result 5 "
                    "(ERROR_ID_NOTINITIALIZED)\n");
        break;
    case 0x6F2EBC14u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] state 1 cleanup\n");
        break;
    case 0x6F2EBC26u: {
        uint32_t conn = bnet_login_conn(c);
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] cleanup conn=%08X state=%u eax=%08X ebx=%08X\n",
                    conn, bnet_login_state(conn), c->eax, c->ebx);
        break;
    }
    case 0x6F2EBC97u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] return success eax=%08X\n", c->eax);
        break;
    default:
        break;
    }
}
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
void wc3_battle_net_dispatch(CPU *c, uint32_t target)
{
    battle_net_dispatch_probe(c, target);
}
#endif

void wc3_dispatch_watch(CPU *c, uint32_t target)
{
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    battle_net_dispatch_probe(c, target);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_self_thread) {
        g_self_thread->last_target = target;
        g_self_thread->last_eip = c->eip;
        g_self_thread->last_esp = c->esp;
        g_self_thread->last_ebp = c->ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_last_target = target;
        g_main_last_eip = c->eip;
        g_main_last_esp = c->esp;
        g_main_last_ebp = c->ebp;
        g_main_dispatch_count++;
    }
#endif
#if WC3_DEBUG
    if (g_mss_ret_watch && target == g_mss_ret_watch) {
        fprintf(stderr, "[mss-api] %s returned eax=%08X\n",
                g_mss_ret_name ? g_mss_ret_name : "?", c->eax);
        g_mss_ret_watch = 0;
        g_mss_ret_name = NULL;
    }

#if WC3_DEBUG
    if (target == 0x6F0AD5A0u || target == 0x6F0AFEF0u) {
        uint32_t obj = c->ecx;
        uint32_t pathp = guest_ok(obj + 0x34, 4) ? rd32g(obj + 0x34) : 0;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] %s obj=%08X handle=%08X path=\"%s\"\n",
                target == 0x6F0AD5A0u ? "open" : "play", obj, h,
                pathp ? gstr(pathp) : "?");
    }
    if (target == 0x3510A9F0u) {
        uint32_t obj = c->esi;
        uint32_t pathp = guest_ok(obj + 0x34, 4) ? rd32g(obj + 0x34) : 0;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] open_stream-entry obj=%08X oldhandle=%08X path=\"%s\"\n",
                obj, h, pathp ? gstr(pathp) : "?");
    }
    if (target == 0x3510B340u || target == 0x3510AD60u) {
        uint32_t obj = c->esi;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] %s-entry obj=%08X handle=%08X eax=%08X\n",
                target == 0x3510B340u ? "loop" : "pause", obj, h, c->eax);
        if (target == 0x3510B340u) {
            uint32_t list = guest_ok(0x3515483Cu, 4) ? rd32g(0x3515483Cu) : 0;
            unsigned n;
            for (n = 0; n < 8 && list; n++) {
                uint32_t next = guest_ok(list + 0x104u, 4) ? rd32g(list + 0x104u) : 0;
                uint32_t state = guest_ok(list + 0x108u, 4) ? rd32g(list + 0x108u) : 0;
                uint32_t vol = guest_ok(list + 0x64u, 4) ? rd32g(list + 0x64u) : 0;
                uint32_t inner = guest_ok(list + 0xCu, 4) ? rd32g(list + 0xCu) : 0;
                fprintf(stderr, "[mss-list] node=%08X inner=%08X state=%u vol=%d next=%08X\n",
                        list, inner, state, (int32_t)vol, next);
                list = next;
            }
        }
    }
    if (target == 0x6F0AC120u) {
        uint32_t obj = c->esi;
        int32_t in = (int32_t)c->ecx;
        uint32_t flag = guest_ok(0x6FD463FCu, 4) ? rd32g(GVA(0x6FD463FCu)) : 0xFFFFFFFFu;
        uint32_t idx = (uint32_t)in > 127u ? 127u : (uint32_t)in;
        uint32_t tbl = guest_ok(0x6FD461E8u + idx * 4u, 4)
            ? rd32g(GVA(0x6FD461E8u) + idx * 4u) : 0;
        int32_t f15c = guest_ok(obj + 0x15Cu, 4) ? (int32_t)rd32g(obj + 0x15Cu) : 0;
        int32_t f178 = guest_ok(obj + 0x178u, 4) ? (int32_t)rd32g(obj + 0x178u) : 0;
        int32_t f174 = guest_ok(obj + 0x174u, 4) ? (int32_t)rd32g(obj + 0x174u) : 0;
        uint32_t h164 = guest_ok(obj + 0x164u, 4) ? rd32g(obj + 0x164u) : 0;
        uint32_t h168 = guest_ok(obj + 0x168u, 4) ? rd32g(obj + 0x168u) : 0;
        uint32_t maxb = guest_ok(obj + 0x1BCu, 4) ? rd32g(obj + 0x1BCu) : 0;
        float maxd, spos[3], lpos[3];
        memcpy(&maxd, &maxb, 4);
        for (unsigned i = 0; i < 3; i++) {
            uint32_t s = guest_ok(obj + 0x1C4u + i * 4u, 4)
                ? rd32g(obj + 0x1C4u + i * 4u) : 0;
            uint32_t l = guest_ok(0x6FD3D310u + i * 4u, 4)
                ? rd32g(GVA(0x6FD3D310u) + i * 4u) : 0;
            memcpy(&spos[i], &s, 4);
            memcpy(&lpos[i], &l, 4);
        }
        fprintf(stderr, "[mss-3d] in=%d flag=%u idx=%u tbl=%d esi=%08X f15C=%d f178=%d f174=%d h164=%08X h168=%08X max=%g spos=(%g,%g,%g) lpos=(%g,%g,%g)\n",
                in, flag, idx, (int32_t)tbl, obj, f15c, f178, f174, h164, h168,
                maxd, spos[0], spos[1], spos[2], lpos[0], lpos[1], lpos[2]);
        static int table_dumped;
        if (!table_dumped) {
            static const unsigned picks[] = {0,1,2,4,8,16,24,32,48,64,80,96,112,120,126,127};
            table_dumped = 1;
            fprintf(stderr, "[mss-3d] table");
            for (unsigned k = 0; k < sizeof picks / sizeof picks[0]; k++) {
                uint32_t a = 0x6FD461E8u + picks[k] * 4u;
                fprintf(stderr, " %u=%d", picks[k],
                        guest_ok(a, 4) ? (int32_t)rd32g(GVA(a)) : 0);
            }
            fprintf(stderr, "\n");
        }
    }
    if (target == 0x3510AE30u) {
        uint32_t flag = guest_ok(0x6FD463FCu, 4) ? rd32g(GVA(0x6FD463FCu)) : 0xFFFFFFFFu;
        int32_t vol = (int32_t)(guest_ok(c->esp + 8, 4) ? rd32g(c->esp + 8) : 0);
        int32_t idx = vol < 0 ? 0 : (vol > 127 ? 127 : vol);
        uint32_t curve = guest_ok(0x6FD461E8u + (uint32_t)idx * 4, 4)
            ? rd32g(GVA(0x6FD461E8u) + (uint32_t)idx * 4) : 0;
        fprintf(stderr, "[mss-vol] raw=%d bypass=%u idx=%d curve=%d delta=%08X\n",
                vol, flag, idx, (int32_t)curve, g_image_delta);
    }
    if (target == 0x6F0AD5CDu) {
        uint32_t h = guest_ok(c->esi + 0x164u, 4) ? rd32g(c->esi + 0x164u) : 0;
        fprintf(stderr, "[mss-game] open_stream ret eax=%08X obj=%08X handle=%08X\n",
                c->eax, c->esi, h);
    }
    if (target == 0x6F0AFEF8u) {
        fprintf(stderr, "[mss-game] play open ret eax=%08X obj=%08X handle=%08X\n",
                c->eax, c->esi,
                guest_ok(c->esi + 0x164u, 4) ? rd32g(c->esi + 0x164u) : 0);
    }
    if (target == 0x6F0AFEFCu)
        fprintf(stderr, "[mss-game] play early-return 5 obj=%08X\n", c->esi);
    if (target == 0x6F0AFF03u)
        fprintf(stderr, "[mss-game] play continue obj=%08X\n", c->esi);
    if (target == 0x3511D154u) {
        uint32_t fsz = guest_ok(c->esi + 0xB4u, 4) ? rd32g(c->esi + 0xB4u) : 0;
        uint32_t pay = guest_ok(c->esi + 0x94u, 4) ? rd32g(c->esi + 0x94u) : 0;
        fprintf(stderr, "[mss-str] provider read path file_size=%u payload=%u\n", fsz, pay);
    }
    if (target == 0x3511D08Du)
        fprintf(stderr, "[mss-str] id3 fallback path\n");
    if (target == 0x3511D194u)
        fprintf(stderr, "[mss-str] set_sample_address ret eax=%08X\n", c->eax);
    if (target == 0x3511D1A0u) {
        uint32_t smp = guest_ok(c->esi + 0x0Cu, 4) ? rd32g(c->esi + 0x0Cu) : 0;
        uint32_t st = guest_ok(smp + 0x1A8u, 4) ? rd32g(smp + 0x1A8u) : 0;
        fprintf(stderr, "[mss-str] set_sample_processor ret eax=%08X sample=%08X state=%08X\n",
                c->eax, smp, st);
    }
    if (target == 0x3511D1BEu)
        fprintf(stderr, "[mss-str] query +0x40 ret eax=%08X\n", c->eax);
    if (target == 0x3511D2ADu)
        fprintf(stderr, "[mss-str] processor-empty fallback marker=%u\n",
                (unsigned)(guest_ok(c->ebp - 0x10u, 4) ? rd32g(c->ebp - 0x10u) : 0));
    if (target == 0x3511D2B8u)
        fprintf(stderr, "[mss-str] stream_init FAIL\n");
#endif

    /* 0x6F046CF0 re-enters the #289 thunk once per archive, and between two
     * entries it only runs `test eax,eax` and a compare - neither touches eax.
     * So at the second entry, eax still holds the previous #289 result.  This
     * is the only place the value is reachable: the lifted callee returns into
     * the caller's C frame, not through anything the dispatcher sees.
     *
     * WC3_TREE=1 arms this; without it g_dispatch_diag stays 0 and the
     * dispatcher never calls here. */
    if (target == 0x6F07C792u)
        fprintf(stderr, "[disp] check-loop entry: previous #289 eax=%08X\n", c->eax);

    /* WC3_FN entry probes.  Placed first so a probe fires even for a target
     * that the tree window or the object watch would otherwise swallow. */
    for (unsigned i = 0; i < g_fn_probe_n; i++) {
        if (target != g_fn_probe[i]) continue;
        if (g_fn_hits[i]++ < 48) {
            uint32_t sp = c->esp;
            int ok = guest_ok(sp, 16);
            fprintf(stderr, "[fn] %08X eax=%08X ecx=%08X edx=%08X esp=%08X "
                            "stk=%08X %08X %08X %08X\n",
                    target, c->eax, c->ecx, c->edx, sp,
                    ok ? rd32g(sp) : 0, ok ? rd32g(sp + 4) : 0,
                    ok ? rd32g(sp + 8) : 0, ok ? rd32g(sp + 12) : 0);
        }
        break;
    }

    if (g_tex_trace) {
        /* The decoder returns into L_6F8E9660 at 6F8E96A5, which then calls
         * 0x6F092F70 at 6F8E96A7 with nothing in between: at *that* dispatch
         * eax is still the decoder's result, and it is also what getMip will
         * hand back.  Waiting for the exact target matters - 6F8E8C10 is a
         * lifted function that dispatches internally, so "the next dispatch"
         * would be one of its own callees, not the return site. */
        if (g_tex_mip && target == 0x6F092F70u) {
            uint32_t buf = c->eax;
            unsigned mw = g_tex_mip_w >> (g_tex_mip_idx & 31u);
            unsigned mh = g_tex_mip_h >> (g_tex_mip_idx & 31u);
            if (!mw) mw = 1;
            if (!mh) mh = 1;
            uint32_t bytes = mw * mh * 4u;
            if (g_tex_alpha_reports < 64 && g_tex_mip_w >= 64 && g_tex_mip_h >= 64 &&
                buf && guest_ok(buf, bytes)) {
                unsigned a0 = 0, a255 = 0, nz = 0, amin = 255, amax = 0;
                unsigned long long sum = 0;
                unsigned n = mw * mh;
                for (unsigned i = 0; i < n; i++) {
                    unsigned a = rd8g(buf + i * 4u + 3u);
                    if (a == 0) a0++;
                    if (a == 255) a255++;
                    if (a) nz++;
                    if (a < amin) amin = a;
                    if (a > amax) amax = a;
                    sum += a;
                }
                fprintf(stderr,
                        "[texa] this=%08X mip=%u %ux%u comp=%u buf=%08X "
                        "a0=%u a255=%u nz=%u amin=%u amax=%u mean=%u px0=%08X\n",
                        g_tex_mip_this, g_tex_mip_idx, mw, mh, g_tex_mip_comp,
                        buf, a0, a255, nz, amin, amax,
                        (unsigned)(sum / (n ? n : 1)), rd32g(buf));
                g_tex_alpha_reports++;
            }
            fprintf(stderr, "[tex]       decode -> eax=%08X (getMip returns this)\n",
                    c->eax);
            g_tex_mip = 0;
        }
        /* The resolver's arguments are all strings or structs we can name. */
        if (target == 0x6F70DD90u) {
            fprintf(stderr, "[tex] resolve \"%s\"\n", gstr(c->ecx));
        } else if (target == 0x6F70D9B0u) {
            fprintf(stderr, "[tex]   try \"%s\" out=%08X/%08X\n", gstr(c->ecx),
                    rd32g(c->esp + 4), rd32g(c->esp + 8));
        } else if (target == 0x6F0B3CB0u) {
            fprintf(stderr, "[tex]   open \"%s\"\n", gstr(rd32g(c->esp + 4)));
        } else if (target == 0x6F0B3B80u) {
            fprintf(stderr, "[tex]     tga-open -> eax=%08X\n", c->eax);
        } else if (target == 0x6F8E9790u) {
            fprintf(stderr, "[tex]   blp-open \"%s\"\n", gstr(rd32g(c->esp + 4)));
        } else if (target == 0x6F8E9660u) {
            /* getMip(this=ecx, arg1=[esp+4], mip=[esp+8], &a, &b).  It fails
             * for exactly two reasons - `[this+0x20] == 0 && mip != 0`, or
             * `mip >= [this+0x4b8]` - and otherwise returns whatever the
             * decoder returned.  Printing the object fields separates the
             * three: a mip count of 0 means the header copy or the mip-count
             * helper is wrong, a mip count of 4 with a zero decoder result
             * means the pixel path is. */
            uint32_t th = c->ecx, ok = guest_ok(th, 0x4C0) ? 1u : 0u;
            fprintf(stderr, "[tex]     getMip this=%08X arg1=%u mip=%u "
                            "psub=%u mips=%u base=%08X w=%u h=%u comp=%u\n",
                    th, rd32g(c->esp + 4), rd32g(c->esp + 8),
                    ok ? rd32g(th + 0x20) : 0xDEADu, ok ? rd32g(th + 0x4B8) : 0xDEADu,
                    ok ? rd32g(th + 0x4A4) : 0xDEADu, ok ? rd32g(th + 0x14) : 0xDEADu,
                    ok ? rd32g(th + 0x18) : 0xDEADu, ok ? rd32g(th + 0xC) : 0xDEADu);
            g_tex_mip_this = th;
            g_tex_mip_w = ok ? rd32g(th + 0x14) : 0;
            g_tex_mip_h = ok ? rd32g(th + 0x18) : 0;
            g_tex_mip_comp = ok ? rd32g(th + 0xC) : 0;
            g_tex_mip_idx = rd32g(c->esp + 8);
            g_tex_mip = 1;
        } else if (target == 0x6F8E8C10u) {
            if (g_tex_mip) {
                /* Six arguments, pushed at 6F8E968C..6F8E969B:
                 *   a6 [ebp+0x14]          a5 [this+0x4A4] + [this+mip*4+0x24]
                 *   a4 [ecx+mip*4+0x64]    a3 [ebp+0x10]
                 *   a2 edx (the mip)       a1 2 (a format selector, cmp'd with 2)
                 * so with the return address at esp, a1 is esp+4 and the fields
                 * are one slot *later* than a naive reading suggests.  The old
                 * labels were shifted by one, which made an 8x8 mip print
                 * "size=813690660" - that value is a3, and the real size is a4.
                 * Verified against the file: TeamColor00.blp mip 0 is 47 bytes
                 * at offset 0x49C, and this prints size=47 with
                 * src = 11285DF8 + 0x49C.  a3's meaning is not established, so
                 * it is printed under its slot number rather than a guess. */
                fprintf(stderr, "[tex]       decode mip=%u size=%u src=%08X a3=%08X\n",
                        rd32g(c->esp + 8), rd32g(c->esp + 16),
                        rd32g(c->esp + 20), rd32g(c->esp + 12));
                g_tex_mip = 2;
            }
        } else if (target == 0x6F133E40u) {
            /* CArray::SetSize(this=ecx, n=[esp+4]): capacity, count, data.
             * A zero size here returns without allocating, which is exactly
             * how the out-struct ends up with a NULL pixel pointer. */
            uint32_t n = guest_ok(c->esp, 8) ? rd32g(c->esp + 4) : 0;
            uint32_t cap = guest_ok(c->ecx, 12) ? rd32g(c->ecx) : 0;
            uint32_t cnt = guest_ok(c->ecx, 12) ? rd32g(c->ecx + 4) : 0;
            uint32_t dat = guest_ok(c->ecx, 12) ? rd32g(c->ecx + 8) : 0;
            fprintf(stderr, "[tex]     set-size this=%08X n=%u cap=%u cnt=%u data=%08X\n",
                    c->ecx, n, cap, cnt, dat);
        }
    }
    if (g_obj_watch && target == 0x6F06C390u) {
        uint32_t obj = c->ecx;
        uint32_t v0 = (obj && guest_ok(obj, 4)) ? rd32g(obj) : 0;
        if (!v0) {
            if (g_obj_watch_zero++ < 24)
                fprintf(stderr, "[obj] AddRef this=%08X vtbl=00000000 ra=%08X "
                                "stk=%08X %08X %08X\n",
                        obj, rd32g(c->esp), rd32g(c->esp + 4),
                        rd32g(c->esp + 8), rd32g(c->esp + 12));
        } else if (g_obj_watch_ok++ < 6) {
            fprintf(stderr, "[obj] AddRef this=%08X vtbl=%08X [4]=%08X ra=%08X\n",
                    obj, v0, guest_ok(obj, 8) ? rd32g(obj + 4) : 0, rd32g(c->esp));
        }
    }
    if (g_rw_on && target != 0x15022BA0u && c->esp > g_rw_esp) {
        g_rw_on = 0;
        fprintf(stderr, "[disp]   open -> eax=%08X (next call %08X)\n",
                c->eax, target);
    }
    /* 0x15020790 is the MPQ hash probe: ecx = SFile, edx = the name it will
     * hash, and it returns the block index or -1.  Its inputs are the whole
     * question - a name that has been prefixed with the archive's own path, or
     * an SFile whose hash table was never loaded, both produce a silent miss. */
    if (target == 0x15022BA0u) {
        g_rw_on = 1;
        g_rw_esp = c->esp;
    }
    /* 0x1502B6D0 is SErrSetLastError(err, file, line): the only place Storm
     * says *why* an open failed.  arg1 is the Win32 error, arg2 the source
     * file it was raised from, arg3 the line.  Without this the failure is
     * invisible - SFileOpenFileEx just returns 0. */
    else if (target == 0x1502B6D0u) {
        if (g_err_n++ < 40)
            fprintf(stderr, "[disp] Storm error %u at %s:%u (ra=%08X)\n",
                    rd32g(c->esp + 4), gstr(rd32g(c->esp + 8)),
                    rd32g(c->esp + 12), rd32g(c->esp));
    }
    else if (target == 0x15020790u) {
        static unsigned probes;
        uint32_t ht = guest_ok(c->ecx, 0x148) ? rd32g(c->ecx + 0x138) : 0;
        if (probes++ < 40)
            fprintf(stderr, "[disp] hash-probe arc=%08X name=\"%s\" namepath=\"%s\" "
                            "hash=%08X block=%08X count=%u\n",
                    c->ecx, gstr(c->edx), gstr(c->ecx + 0x154), ht,
                    rd32g(c->ecx + 0x140),
                    (ht && guest_ok(ht, 0x1C)) ? rd32g(ht + 0x18) : 0);
    }
    /* 0x1503F040 is the memcpy wrapper the MPQ sector path goes through
     * (SFileReadFile -> 0x15023449 -> 0x1503F040 -> memcpy).  With the event
     * stubs in place it was called with n == 0 for every file, which is what
     * "the read returned nothing" looks like from the outside.  Now that it
     * carries bytes, the interesting question is *which* bytes: SFile::LoadFile
     * returns `*(uint32_t *)buf != 0`, so a zero first dword makes it report
     * failure even though the read succeeded.  Dump small payloads. */
    if (target == 0x1503F040u) {
        static unsigned mc;
        uint32_t n = rd32g(c->esp + 12), ra = rd32g(c->esp);
        if (ra == 0x15023449u && n && n <= 512 && mc++ < 8) {
            uint32_t dst = rd32g(c->esp + 4), src = rd32g(c->esp + 8);
            fprintf(stderr, "[disp] sector memcpy(dst=%08X src=%08X n=%u)\n", dst, src, n);
            if (guest_ok(src, n)) {
                fprintf(stderr, "[disp]   src =");
                for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %02X", rd8g(src + i));
                fprintf(stderr, "\n");
            }
        }
    }
    /* 0x6F330A80 is the second gate in L_6F330C40: it is only reached when
     * Storm's LoadFile reported success, and it fails when strlen(name) does
     * not fit inside the loaded data.  Seeing it (or not) separates "the read
     * failed" from "the read worked but the content gate rejected it". */
    if (target == 0x6F330A80u) {
        fprintf(stderr, "[disp] font gate2(buf=%08X size=%08X name=\"%s\") ra=%08X\n",
                c->ecx, c->edx, gstr(rd32g(c->esp + 4)), rd32g(c->esp));
    }
    /* The fatal dialog's body is line #N of ui\startupstrings.txt:
     * L_6F0448A0 opens the file (0x6F07C74A), reads N lines with the "\n\r"
     * tokenizer (0x6F07C73E), and falls back to the built-in
     * "Warcraft III was unable to initialize." when the buffer is empty.
     * On the device the caption is right and the body is empty, so print both
     * ends of the handoff: what the file reader produced, and what
     * L_6F08EC60 (the ANSI/UTF-16 pair rebuilder) was handed. */
    if (target == 0x6F0448A0u)
        fprintf(stderr, "[disp] startup-strings line #%u\n", c->ecx);
    if (target == 0x6F07C74Au)
        fprintf(stderr, "[disp]   open \"%s\"\n", gstr(rd32g(c->esp + 4)));
    if (target == 0x6F07C73Eu) {
        static unsigned lc;
        if (lc++ < 10)
            fprintf(stderr, "[disp]   readline cur=%08X buf=%08X n=%u\n",
                    rd32g(c->esp + 4), rd32g(c->esp + 8), rd32g(c->esp + 12));
    }
    if (target == 0x6F08EC60u) {
        static unsigned sc;
        if (sc++ < 12) {
            fprintf(stderr, "[disp] setmsg src=%08X ansi=\"%s\"\n", c->ecx, gstr(c->ecx));
            if (guest_ok(c->ecx, 32)) {
                fprintf(stderr, "[disp]   raw =");
                for (unsigned i = 0; i < 32; i++) fprintf(stderr, " %02X", rd8g(c->ecx + i));
                fprintf(stderr, "\n");
            }
        }
    }
    if (target == 0x6F08B3B0u) {
        fprintf(stderr, "[disp] fatal dialog hwnd=%08X text=%08X caption=%08X\n",
                c->ecx, rd32g(c->esp + 4), rd32g(c->esp + 8));
        fprintf(stderr, "[disp]   text=\"%s\" caption=\"%s\"\n",
                gstr(rd32g(c->esp + 4)), gstr(rd32g(c->esp + 8)));
    }
#endif
}
#endif

#if WC3_DEBUG
void wc3_stack_balance(uint32_t target, uint32_t a, uint32_t b)
{
    (void)target; (void)a; (void)b;
}
#else
/* The generated dispatcher is built with its debug hooks even when the HLE
 * side is a graphics-only debug build.  These are the same no-op fallbacks the
 * Windows host supplies; without them dlopen cannot resolve the shared object
 * and the whole APK dies before the first frame. */
void wc3_trace_dispatch(uint32_t target, uint32_t esp, uint32_t ebp)
{
    (void)target; (void)esp; (void)ebp;
}
void wc3_stack_balance(uint32_t target, uint32_t a, uint32_t b)
{
    (void)target; (void)a; (void)b;
}
void wc3_host_stack_guard(uint32_t target, uint32_t esp)
{
    (void)target; (void)esp;
}
void wc3_dispatch_watch(CPU *c, uint32_t target)
{
    (void)c; (void)target;
}
#endif

void wc3_lift_todo(unsigned va, const char *text, unsigned eip, unsigned esp,
                   unsigned ebp, unsigned eax)
{
    fprintf(stderr, "[lift] UNIMPLEMENTED %08X %s eip=%08X esp=%08X ebp=%08X eax=%08X\n",
            va, text ? text : "?", eip, esp, ebp, eax);
    hle_android_report();
    wc3_crash_export_log();
    _exit(6);
}

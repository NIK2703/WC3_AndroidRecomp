/*
 * hle_android.h - POSIX HLE surface for the lifted WC3 modules on Android.
 *
 * The Windows host keeps its Win32/CRT surface in hle.c.  This is the Android
 * counterpart: same idea (only OS and CRT services are replaced, every game
 * address still comes from the original PE and runs as lifted code), but it
 * implements the POSIX side of the services the launcher needs and reports
 * anything it does not implement instead of pretending it worked.
 */
#ifndef WC3_HLE_ANDROID_H
#define WC3_HLE_ANDROID_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One-time setup: records the executable path used by GetModuleFileNameA and
 * GetCommandLineA, and allocates the CRT data cells (_acmdln, _p__fmode, ...)
 * in guest memory.  Must run after the guest arenas are mapped and before the
 * first import is bound. */
void hle_android_start(const char *exe_path, const char *cmdline);

/* Device-relative display modes.  Heights start at 360 pixels and grow in
 * 180-pixel steps up to the native surface height (1080 gives 360, 540, 720,
 * 900, 1080); each width is derived from the surface aspect ratio.  The
 * native height is always the last entry, even when it is not an exact
 * multiple of the step.  `set_screen_size` must be called before the guest
 * enumerates modes; the activity calls it as soon as the native window exists,
 * and the shell falls back to WC3_DXVK_WIDTH/HEIGHT (or 800x600).
 *
 * In half-resolution grid mode the exact half extent is appended when the
 * step table does not already contain it, so the game's Video options can
 * select either the half mode or any normal mode.  Selecting a normal mode at
 * runtime disables the grid and returns to compositor scaling.
 *
 * The current mode is what GetSystemMetrics, EnumDisplaySettings(-1) and
 * D3D9's GetAdapterDisplayMode report.  `select` applies an enumerated entry
 * only, so the guest's hardcoded fallback modes (800x600/640x480) cannot
 * silently replace the device-relative choice. */
#define HLE_ANDROID_DISPLAY_MODE_MAX 32
void     hle_android_set_screen_size(uint32_t width, uint32_t height);
uint32_t hle_android_display_generation(void);
uint32_t hle_android_display_mode_count(void);
int      hle_android_display_mode(uint32_t index, uint32_t *width, uint32_t *height);
int      hle_android_current_display_mode(uint32_t *width, uint32_t *height);
int      hle_android_default_display_mode(uint32_t *width, uint32_t *height);
int      hle_android_select_display_mode(uint32_t width, uint32_t height);
int      hle_android_display_mode_supported(uint32_t width, uint32_t height);
uint32_t hle_android_display_refresh_rate(void);

/* Half-resolution grid rendering (present_scale = half): the default guest
 * mode becomes half of the native extent on both axes, so the present pass can
 * upscale it by exactly 2 with nearest sampling.  The exact half is appended to
 * the device mode list when the 180-pixel table does not already contain it;
 * choosing any other mode at runtime disables the grid and returns to the
 * normal compositor path.  Must be called before hle_android_set_screen_size
 * picks a default mode. */
void     hle_android_set_half_resolution(int enabled);
int      hle_android_half_resolution(void);

/* Runtime resolution change from the guest (ChangeDisplaySettings/Reset).  When
 * half mode is active and the guest is already presenting, a request for any
 * other mode disables the grid, retires the present target and applies the
 * requested mode; before the first presented frame the half mode is kept and
 * the request is reported as accepted.  Returns 1 when the mode was applied,
 * 0 when it is not in the device table. */
int      hle_android_request_display_mode(uint32_t width, uint32_t height);

/* Set once the guest has presented a frame.  Before that, a stale native mode
 * or a hardcoded fallback must not turn the launch half mode off. */
void     hle_android_note_present(void);
int      hle_android_guest_presented(void);

/* Host notification for an in-game resolution change that disabled the grid.
 * Called on the guest thread with the newly selected guest extent; the host
 * marshals UI and preference work to its own thread.  The native half mode is
 * already disabled when this runs. */
typedef void (*hle_android_grid_disabled_fn)(uint32_t width, uint32_t height);
void     hle_android_set_grid_disabled_callback(hle_android_grid_disabled_fn fn);

/* Platform layer: set the physical Android buffer geometry and publish the
 * same present size to DXVK's Win32 shim.  This must be the native surface
 * size, not the guest display mode: DXVK keeps the swap chain at this extent
 * and its blitter scales the guest back buffer to fill it.  Returns 0 on
 * success, or the negative errno from ANativeWindow_setBuffersGeometry.  A
 * windowless shell updates only the published size and returns 0. */
int wc3_android_set_surface_size(uint32_t width, uint32_t height);

/* Present pass: publish the new guest extent to the producer surface DXVK
 * presents into, so its swap chain is recreated at the new size on the next
 * Present.  Returns 0 when applied or when no target is active. */
int wc3_present_target_set_extent(uint32_t width, uint32_t height);

/* Present pass: follow a runtime display-mode change.  Starts the producer
 * when the guest extent differs from the surface, retires it when the mode
 * returns to native, and resizes it while it stays active.  Returns 0 on
 * success (including "not needed"), -errno on failure. */
int wc3_present_target_ensure(uint32_t guest_w, uint32_t guest_h,
                              uint32_t surface_w, uint32_t surface_h);
void wc3_present_target_retire(void);
void wc3_present_target_set_half_grid(int enabled);

/* Print the import report: resolved/unimplemented imports, call counts, and
 * the last calls that ran.  Safe to call from the crash handler (it only
 * formats into a local buffer and write(2)s it). */
void hle_android_report(void);

/* Remember the CPU that entered the latest import for the crash report.  The
 * fast HLE path does not go through hle_call(), which used to be the only
 * writer of that diagnostic pointer. */
void hle_android_note_cpu(CPU *c);

/* True when [addr, addr+size) is mapped guest memory (static arenas plus
 * ranges committed after startup).  Used by the thin D3D9 COM bridge before
 * a native COM method reads a guest pointer. */
int hle_android_guest_ok(uint32_t addr, uint32_t size);

/* Stronger form for guest-list walkers: hle_android_guest_ok() accepts the
 * reserved part of a VirtualAlloc arena, but a stale list link can point at a
 * released block.  This one requires a live block for arena addresses. */
int hle_android_guest_committed(uint32_t addr, uint32_t size);

/* Guest-heap helpers shared with the boot harness. */
uint32_t hle_guest_alloc(uint32_t size);
void     hle_guest_free(uint32_t addr);
uint32_t hle_guest_size(uint32_t addr);
uint32_t hle_guest_strdup(const char *s);
uint32_t hle_guest_strdup_w(const uint16_t *s);

/* Call a guest function from a message-pump-boundary service.  This is the
 * same contract as the private u_call_guest(): it preserves the caller's
 * ebx/esi/edi/ebp/esp, sets the return slot, and returns eax.  It does not
 * preserve ecx/edx/xmm, so a __thiscall caller must set c->ecx immediately
 * before each call.  Only call it where caller-saved registers are dead. */
uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args);

/* Wake a blocking GetMessageA when the Android input thread has published a
 * direct-touch event.  Safe to call with no locks held. */
void wc3_android_request_direct_touch(void);

/* Number of distinct imports that fell through to the generic stub. */
int         hle_missing_count(void);
const char *hle_missing_at(int i);
unsigned    hle_missing_calls(int i);

/* Boot milestone: when the guest asks for game.dll the probe has done its job.
 * Set to 0 to keep going instead (the caller then gets a NULL module). */
void hle_stop_on_game_dll(int on);
int  hle_reached_game_dll(void);

/* Real module loading.  hle_android.c does not own a PE mapper, so the probe
 * installs one: `load` maps the DLL, binds its imports, calls its DllMain and
 * returns 0 on success with the base and image filled in.  `export` resolves a
 * name or ordinal inside a previously loaded module.
 *
 * Without these, LoadLibraryA of anything but a system DLL fails and
 * GetProcAddress only answers for the HLE thunks - which is fine for the
 * launcher-only milestone but not for running game.dll.
 *
 * `cpu` is the guest thread that called LoadLibraryA.  DllMain must run on
 * that thread's CPU and stack, exactly as the Windows loader does; a loader
 * that stashes one "main" CPU and reuses it from a worker thread corrupts the
 * main thread's register file and guest stack while it renders. */
typedef int      (*hle_dll_loader)(CPU *cpu, const char *name,
                                   uint32_t *out_base, const void **out_img);
typedef uint32_t (*hle_dll_export)(const void *img, const char *name,
                                   uint16_t ordinal);
void hle_set_dll_hooks(hle_dll_loader load, hle_dll_export exp);

/* Android-only one-shot hook.  The boot probe maps Mss32 before the game and
 * used to run its DllMain immediately; doing that before the D3D9 device is
 * created corrupts the Vulkan/DXVK init on this device.  The probe registers
 * a callback here and the D3D9 HLE calls it once after CreateDevice succeeds;
 * Mss32 has to be initialised before the game reaches AIL_startup, which
 * happens after the renderer is up.  `cpu` is the guest CPU that entered the
 * D3D9 import; the callback saves and restores its register state. */
void hle_android_set_after_d3d9(void (*cb)(void *cpu));
void hle_android_after_d3d9(void *cpu);

/* Wrap game.dll's AIL_startup import so the deferred Mss32 DllMain has run
 * before Miles is asked to start.  Returns the guest thunk; the thunk calls
 * `real` (the Mss32 export) and preserves Miles' stdcall convention. */
uint32_t hle_mss_hook_ail_startup(uint32_t real);

/* Diagnostic wrappers for the Miles exports the game calls.  Returns a guest
 * thunk when `name` is one of the traced exports, otherwise 0.  The wrapper
 * logs the stdcall arguments and the real export's return value. */
uint32_t hle_mss_hook_trace(const char *name, uint32_t real);

/* Native Input Gateway: the only mouse surface direct touch may use.
 * Raw/legacy button posting is deliberately not declared here. */
#include "native_input_gateway.h"

/* vk may be a specific left/right modifier VK; the HLE maps it to the generic
 * WM_KEYDOWN/WM_SYSKEYDOWN wParam and keeps GetKeyState coherent. */
void hle_android_key_event(int vk, int down);

/* A key the game itself must see as part of an already-started command, not a
 * new user input (the A of attack-move).  It posts the same key messages but
 * does not advance the input epoch and does not touch the physical key
 * bitmap, so it cannot cancel the deferred click that it belongs to. */
void hle_android_key_event_synthetic(int vk, int down);

/* Monotonic user-input epoch.  It advances once per new command-starting
 * input (touch contact, non-modifier key-down transition, mouse button-down
 * transition).  Win32 input advances it in the same g_uq_lock critical
 * section that queues the message; direct-touch input advances it atomically
 * (release) before publishing its event into the SPSC queue, and the
 * service's applied-input barrier keeps a click accepted before that bump
 * ahead of the queued event.  A deferred synthetic click records the epoch
 * when it is armed and may post only while the epoch is unchanged; a newer
 * input therefore cancels it deterministically, without a timeout.  Reads
 * are lock-free; the counter is never reset and unsigned wrap is safe
 * because callers compare !=. */
uint32_t hle_android_input_epoch(void);
void hle_android_input_epoch_bump(void);

/* Direct overlay key signals need the same modifier state GetKeyState() would
 * see after a real key message, but must not post that message.  This updates
 * only the HLE key state (including the generic SHIFT/CONTROL/MENU bits). */
void wc3_hle_set_modifier_state(int vk, int down);

/* Post UP messages and clear state for every synthetic key/button still down. */
void hle_android_release_all(void);
/* Wait until the guest's message loop has dispatched the requested button
 * state.  Returns 1 on success, 0 on timeout.  Used by the tap test hook so
 * it never sends UP before the game saw DOWN. */
int hle_android_wait_mouse(int down, int timeout_ms);

/* Focused edit field rectangle in surface fractions: (0,0) is the top-left
 * corner and (1,1) the bottom-right.  The HLE converts it from the absolute
 * DDC rectangle stored in the guest CEditBox.  The front end uses it to pan
 * the game surface only when the IME would cover the field. */
typedef struct HleKeyboardRect {
    float left;
    float top;
    float right;
    float bottom;
} HleKeyboardRect;

/* Convert an absolute UI rectangle from 1.27b's fixed 0.8 x 0.6 DDC space
 * into surface fractions.  The UI renderer builds its orthographic projection
 * over 0..0.8 x 0..0.6 (function 0x6F193532; the extents are written at
 * 0x6F193542 and 0x6F193552), so no aspect-dependent scale applies.
 * Full-screen UI frames such as the esc menu use that same virtual screen
 * (0x6F39D8B4 and 0x6F39D8CA).  CLayoutFrame stores a CRect as minY, minX,
 * maxY, maxX; UI Y grows upwards from the bottom of the root frame, so the
 * screen top comes from maxY.  Returns 0 for an empty or non-finite
 * rectangle. */
static inline int hle_keyboard_rect_from_ddc(float min_y, float min_x,
                                             float max_y, float max_x,
                                             HleKeyboardRect *out)
{
    if (!out)
        return 0;
    if (!isfinite(min_y) || !isfinite(min_x) ||
        !isfinite(max_y) || !isfinite(max_x))
        return 0;
    if (!(min_y < max_y) || !(min_x < max_x))
        return 0;

    float left = min_x / 0.8f;
    float right = max_x / 0.8f;
    float top = 1.0f - max_y / 0.6f;
    float bottom = 1.0f - min_y / 0.6f;
    if (left < 0.0f) left = 0.0f;
    if (top < 0.0f) top = 0.0f;
    if (right > 1.0f) right = 1.0f;
    if (bottom > 1.0f) bottom = 1.0f;
    if (!(left < right) || !(top < bottom))
        return 0;

    out->left = left;
    out->top = top;
    out->right = right;
    out->bottom = bottom;
    return 1;
}

/* Soft-keyboard bridge.  The Java activity owns the platform IME; the HLE
 * shows/hides it from the guest's IMM calls and turns its edits into
 * WM_CHAR/WM_KEYDOWN messages in the same queue the mouse uses.  The APK
 * front end installs the callbacks; the shell leaves them NULL.  show()
 * receives the guest CEditBox identity and, when the layout is valid, the
 * field's surface-space rectangle.  The host does not mirror guest text: the
 * editor starts empty for every show and only edits typed through the bridge
 * are delivered to the guest. */
void hle_android_set_keyboard_bridge(void (*show)(uint32_t field,
                                                  const HleKeyboardRect *rect),
                                     void (*hide)(void));
/* Advisory platform IME visibility.  visible=true arms the deferred-hide path
 * if the platform opened the IME by itself.  visible=false is ignored for the
 * input lifetime: Back dismissals can miss the callback and delayed false
 * values can arrive while the IME is still usable.  Showing is driven per
 * text-field click instead. */
void hle_android_set_keyboard_visible(int visible);
void wc3_android_show_keyboard(void);
void wc3_android_hide_keyboard(void);
void hle_android_post_char(uint32_t ch);
void hle_android_post_backspace(void);
void hle_android_post_enter(void);

/* Queue an arbitrary Win32 message from a host thread.  The movie completion
 * callback uses this to deliver WMU_CALL after the Java MoviePlayer has
 * reached end of stream. */
void hle_android_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                              uint32_t lp);

/* Idle hook for the blocking GetMessageA path.  The winmm timer module
 * registers its mixer tick here; it runs on the waiting guest thread with no
 * HLE lock held.  Passing NULL clears it. */
void hle_android_set_message_wait_tick(void (*fn)(CPU *c));

/* Companion hook: milliseconds until the next timer the calling guest thread
 * owns is due (0 = due now, UINT32_MAX = none).  The pump uses it as its wait
 * slice so a 50 ms mixer timer is not re-checked every 10 ms. */
void hle_android_set_message_wait_slice(uint32_t (*fn)(CPU *c));

/* Translate a guest path into an absolute POSIX path.  The lookup applies the
 * same Z:/backslash/cwd rules as every file import and resolves the leaf case
 * when the pushed file differs from the spelling the guest used. */
int hle_android_resolve_path(const char *guest, char *out, size_t cap);

/* Register a module the probe mapped itself (war3.exe, Storm.dll) so that
 * GetModuleHandleA and GetProcAddress see it. */
void hle_register_module(const char *name, uint32_t base, const void *img);

#if WC3_DEBUG
/* Same flag the generated dispatcher reads. */
extern int g_dispatch_diag;
extern int g_stack_guard;
#endif

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_ANDROID_H */

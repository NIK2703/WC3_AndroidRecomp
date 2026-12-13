/*
 * hle_bridge.h - the shared registry surface for target HLE modules.
 *
 * The as-built sources live under runtime/hle/android as normal target code.
 * New translation units use this stable surface instead of reaching into the
 * as-built headers directly.  hle_bridge.c includes those headers and pins the
 * few values that target code needs (HLE window size and thunk stride).
 */
#ifndef WC3_HLE_BRIDGE_H
#define WC3_HLE_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "guest_layout.h"

/* hle_registry.h owns the real registry limit.  Keep the number here in one
 * place and let hle_bridge.c's static assertions catch drift at build time. */
#define WC3_LEGACY_HLE_MAX 4096u
#define WC3_LEGACY_HLE_STRIDE GUEST_HLE_STRIDE

#ifdef __cplusplus
extern "C" {
#endif

/* dispatch_boot.c: enter an HLE thunk and name an address for diagnostics. */
void        wc3_legacy_hle_call(uint32_t thunk, CPU *c);
const char *wc3_legacy_hle_describe(uint32_t thunk);

/* Record the CPU at every guest dispatch, not only at an HLE import.  A fault
 * in lifted code on a guest thread that never called an import otherwise has
 * no register file in the crash report.  Release compiles this to a no-op. */
void        wc3_legacy_note_cpu(CPU *c);

/* Debug-only target trace for an unknown dispatch.  Implemented by the
 * as-built Android HLE when WC3_DEBUG && WC3_DEBUG_BATTLE_NET is on; the
 * dispatcher only calls it under the same condition.  It reports the live
 * VirtualAlloc range, the dynamic-exec range table, the bytes at the target,
 * and the object passed in ECX (Warden's module/map object). */
void        wc3_va_trace_target(uint32_t target, uint32_t obj);

/* M5 strangler seam (H6.2/H6.3).  A target module installs its own handler over
 * an as-built table row while the as-built implementation is still linked.
 * The as-built row keeps argc and call convention, so the replacement must
 * match them.  Must run before the first guest thread; returns 0 on success,
 * -1 when the row does not exist. */
int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c));

/* Bind an existing as-built row to the fast HLE bridge without replacing its
 * handler.  `argc` and `cdecl_abi` come from the as-built HleEnt, so the
 * frozen stack-cleanup formula is unchanged and the as-built row itself is not
 * modified.  Must run before the first guest thread; returns 0 on success,
 * -1 when the row is absent or has no handler. */
int wc3_legacy_hle_fast_bind(const char *dll, const char *name);

/* Install a target handler and return the as-built handler it replaced.  The
 * wrapper may call the previous handler and then extend the observable state;
 * this is the strangler seam for calls whose side effects still live in the
 * as-built HLE (window creation and the input message pump). */
int wc3_legacy_hle_chain(const char *dll, const char *name,
                         void (*impl)(CPU *c),
                         void (**previous)(CPU *c));

/* Win32 last-error lives in CPU.hle_last_error, so target handlers can report
 * an error without a host TLS lookup or a fabricated guest stack. */
void wc3_legacy_set_last_error(CPU *c, uint32_t code);
uint32_t wc3_legacy_get_last_error(CPU *c);

/* Register an import row the as-built table did not define.  The resolver
 * creates a guessed-arity stub for an unknown import; this replaces that stub
 * (or appends a row when the import has not been bound yet) during bootstrap.
 * `cdecl_abi` selects the caller-pops convention, so a cdecl CRT import must
 * pass 1 even when `argc` is known.  Must run before the first guest thread;
 * returns 0 on success, -1 for a bad argument or a full registry. */
int wc3_legacy_hle_add(const char *dll, const char *name, int argc,
                       int cdecl_abi, void (*impl)(CPU *c));

/* Bind an ordinal-only import row.  The as-built loader creates such a row
 * with an empty name when the PE import has no name, then binds it by ordinal.
 * A target module cannot address that row through wc3_legacy_hle_add(), whose
 * key is the name; this call finds the existing empty-name row (or appends one
 * before the import walk) and pins the handler and arity in place.  It is the
 * ordinal counterpart of wc3_legacy_hle_override and must run before the first
 * guest thread.  Returns 0 on success, -1 on a bad argument or a full registry. */
int wc3_legacy_hle_bind_ordinal(const char *dll, uint16_t ordinal, int argc,
                                int cdecl_abi, void (*impl)(CPU *c));

/* Guest VA of a registry row, or 0 when the row is absent.  A row can be used
 * as a guest thread start address: dispatch() recognises the HLE window and
 * calls the registered handler with that thread's own CPU. */
uint32_t wc3_legacy_hle_thunk_of(const char *dll, const char *name);

/* Guest memory and argument accessors, served by the as-built HLE until the
 * guest layer moves into the target tree.  They keep one range table: a target
 * module must not link a second copy of runtime/guest during the migration. */
int      wc3_legacy_guest_ok(uint32_t addr, uint32_t size);
uint8_t  wc3_legacy_rd8g(uint32_t addr);
uint16_t wc3_legacy_rd16g(uint32_t addr);
uint32_t wc3_legacy_rd32g(uint32_t addr);
void     wc3_legacy_wr8g(uint32_t addr, uint8_t value);
void     wc3_legacy_wr16g(uint32_t addr, uint16_t value);
void     wc3_legacy_wr32g(uint32_t addr, uint32_t value);
uint32_t wc3_legacy_arg32(const CPU *cpu, unsigned index);

/* Guest heap boundary (kernel32/memory).  The as-built heap already owns a
 * block header before every payload; these wrappers keep the header format in
 * one place instead of leaking `addr - 8` into target modules. */
uint32_t wc3_legacy_guest_alloc(uint32_t size);
uint32_t wc3_legacy_guest_alloc0(uint32_t size);
void     wc3_legacy_guest_free(uint32_t addr);
uint32_t wc3_legacy_guest_size(uint32_t addr);
void     wc3_legacy_guest_copy(uint32_t dst, uint32_t src, uint32_t size);
void     wc3_legacy_guest_move(uint32_t dst, uint32_t src, uint32_t size);

#if defined(WC3_DEBUG) && WC3_DEBUG && \
    defined(WC3_DEBUG_MEMORY) && WC3_DEBUG_MEMORY
/* P-4 step 1: rejected-copy counters (docs/research/PGO_PROFILE_BOOT_MENU_2026-12-12.md
 * §P-4).  Only the MEMORY tag builds them; a caller that wants the numbers
 * uses the accessor, and copy_report prints the same values periodically.
 * No wc3_debug.h include: the header must stay usable by T0 tests, which
 * compile a module with a minimal include list and no tag registry. */
void wc3_legacy_copy_stats(unsigned long long *calls, unsigned long long *ok,
                           unsigned long long *reject_size0,
                           unsigned long long *reject_dst,
                           unsigned long long *reject_src);
void wc3_legacy_copy_report(void);
#endif
void     wc3_legacy_guest_fill(uint32_t dst, uint8_t value, uint32_t size);
void     wc3_legacy_guest_zero(uint32_t dst, uint32_t size);

/* app_boot.c: device-relative display-mode selection. */
void wc3_legacy_set_screen_size(uint32_t width, uint32_t height);
int  wc3_legacy_current_display_mode(uint32_t *width, uint32_t *height);
int  wc3_legacy_default_display_mode(uint32_t *width, uint32_t *height);
int  wc3_legacy_select_display_mode(uint32_t width, uint32_t height);
/* Half-aware USER32 change path: a non-half mode chosen at runtime disables
 * the grid and retires the half present target before the mode is applied. */
int  wc3_legacy_request_display_mode(uint32_t width, uint32_t height);
/* Half-resolution grid rendering: call before set_screen_size so the default
 * guest mode is half of the native one. */
void wc3_legacy_set_half_resolution(int enabled);
int  wc3_legacy_half_resolution(void);

/* The guest changed resolution in its own Video options while the half grid
 * was active.  The HLE has already retired the present target and turned the
 * half flag off; the host callback receives the new guest extent, hides the
 * grid layer and persists the option off.  It runs on the guest thread. */
void wc3_legacy_set_grid_disabled_callback(void (*cb)(uint32_t width,
                                                      uint32_t height));

/* The as-built mode table, for USER32 display enumeration.  `display_mode_at`
 * returns the width/height of one entry; `display_mode_supported` says whether
 * a pair is in the same table; refresh is the fixed panel rate the guest sees. */
int      display_mode_at(uint32_t index, uint32_t *width, uint32_t *height);
int      display_mode_supported(uint32_t width, uint32_t height);
uint32_t display_refresh_hz(void);

/* host_shell.c and runtime/app/overlay_actions_legacy.c: the virtual cursor
 * and keyboard consumed by the guest.  These are the only entry points for
 * host-side input; overlay code never includes an as-built header. */
/* Ask the guest thread to make the game write its in-memory preferences to
 * the registry.  Safe from any host thread; the save itself runs on the guest
 * thread at the next PeekMessage/GetMessage boundary. */
void wc3_android_request_settings_save(void);

/* Queue a Win32 message from any host thread.  DirectShow graph notifications
 * use the same guest message queue as host input, but arrive from the Java
 * media callback rather than the input thread. */
void wc3_legacy_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp);

/* Register the idle hook run while a guest thread blocks in GetMessageA.
 * The winmm timer module uses it to keep the Mss32 mixer ticking; passing NULL
 * clears it.  Called once during registry bootstrap. */
void wc3_legacy_set_message_wait_tick(void (*fn)(CPU *c));

/* Milliseconds to the next timer this guest thread owns, used as the pump's
 * wait slice; 0 means a timer is due now, UINT32_MAX means none. */
void wc3_legacy_set_message_wait_slice(uint32_t (*fn)(CPU *c));

/* Resolve a guest path to an absolute host path for a platform consumer. */
int wc3_legacy_resolve_path(const char *guest, char *out, size_t cap);

void wc3_legacy_mouse_move(float nx, float ny);
void wc3_legacy_mouse_move_delta(int dx, int dy);
/* Current guest cursor and client size.  The host uses this once when pointer
 * capture starts so a relative stream continues from the cursor the game was
 * already showing instead of jumping to the surface centre. */
void wc3_legacy_mouse_position(int *x, int *y, int *w, int *h);
void wc3_legacy_mouse_button(int down);
void wc3_legacy_mouse_button_ex(int button, int down);
void wc3_legacy_mouse_wheel(int delta);
void wc3_legacy_key_event(int vk, int down);
void wc3_legacy_release_all(void);

/*
 * Soft-keyboard/text-field bridge.  The HLE turns IMM focus into show/hide
 * callbacks and turns GameActivity text-state edits into guest
 * WM_CHAR/WM_KEYDOWN messages.  The host installs the callbacks and forwards
 * the platform's IME events; it never reaches into runtime/hle/android directly.
 *
 * `rect` is the focused field's rectangle in surface fractions: (0,0) top-left,
 * (1,1) bottom-right.  It is NULL when the guest layout is not valid.  The
 * platform editor starts empty for every show: the host does not mirror guest
 * text, so the guest field remains the only copy of pre-existing contents.
 */
typedef struct Wc3LegacyKeyboardRect {
    float left;
    float top;
    float right;
    float bottom;
} Wc3LegacyKeyboardRect;

void wc3_legacy_set_keyboard_bridge(void (*show)(uint32_t field,
                                                 const Wc3LegacyKeyboardRect *rect),
                                    void (*hide)(void));
/* Smallest upward translation that keeps the field's bottom edge above the
 * IME, or 0 when the field is already visible.  `ime_inset_bottom` and
 * `surface_height` are physical pixels from the same window. */
float wc3_legacy_keyboard_pan_px(const Wc3LegacyKeyboardRect *rect,
                                 int ime_inset_bottom,
                                 uint32_t surface_height);
void wc3_legacy_set_keyboard_visible(int visible);
void wc3_legacy_post_char(uint32_t ch);
void wc3_legacy_post_backspace(void);
void wc3_legacy_post_enter(void);

/* One decoded UTF-16 unit of Java modified UTF-8.  Returns consumed bytes. */
int wc3_legacy_mutf8_next(const char *text, int length, int offset,
                          uint16_t *unit);

typedef struct {
    int old_start;
    int new_start;
    int removed;
    int added;
} Wc3LegacyTextDiff;

/* Same suffix-diff rule as the as-built hidden EditText bridge. */
void wc3_legacy_text_diff(const char *old_text, int old_length,
                          const char *new_text, int new_length,
                          Wc3LegacyTextDiff *diff);

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_BRIDGE_H */

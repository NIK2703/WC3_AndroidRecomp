/*
 * hle_bridge.c - shared registry bridge implementation.
 *
 * This is the only target-tree translation unit that includes the as-built
 * Android HLE headers.  Everything else consumes hle_bridge.h.
 */
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle_registry.h"
#include "hle_android.h"
#include "hle_android_mouse_private.h"
#include "hle_input_state.h"
#include "hle_fast.h"
#include "guest_memory.h"

#include "hle_bridge.h"

_Static_assert(HLE_MAX == WC3_LEGACY_HLE_MAX,
               "as-built HLE registry size changed; update hle_bridge.h");
_Static_assert(HLE_STRIDE == WC3_LEGACY_HLE_STRIDE,
               "as-built HLE thunk stride changed; update hle_bridge.h");

#if !WC3_DEBUG
/* O-46: release keeps one thunk -> slot conversion for the whole call.  A slot
 * that is not overridden by a target HLE module is still an as-built handler,
 * so preserve hle_call()'s callee-saved register and stack-cleanup contract.
 * The call ring, the per-import counter and g_last_cpu belong to diagnostics;
 * they stay on the debug path, where hle_call() remains the source of truth.
 * Missing-import logging is likewise diagnostic and is intentionally absent
 * from release. */
/* Keep the as-built call out of wc3_legacy_hle_call()'s frame.  Inlined, its
 * save/restore set (x22/x23 and the adjacent edi/ebp pair) inflated the
 * prologue/epilogue of every target-module HLE call that returns from the
 * fast slot above it.  With its own frame the fast path saves only the three
 * registers it needs and the legacy path pays its own call only when taken. */
static __attribute__((noinline)) void legacy_call_direct(uint32_t slot,
                                                         uint32_t thunk,
                                                         CPU *c)
{
    HleEnt *e = &g_hle[slot];
    if (!e->fn) return;

    c->eip = thunk;
    uint32_t sbx = c->ebx, ssi = c->esi, sdi = c->edi, sbp = c->ebp;
    uint32_t esp_in = c->esp;
    e->fn(c);
    c->ebx = sbx;
    c->esi = ssi;
    c->edi = sdi;
    c->ebp = sbp;
    c->esp = esp_in + (e->cdecl_abi ? 4u : 4u + (uint32_t)e->argc * 4u);
}
#endif

/* Keep the HLE bridge out of the dispatcher's stack frame.  LTO inlined this
 * into dispatch_common(), making every nested lifted call pay the full HLE
 * register save area (0x40 instead of 0x10 bytes on arm64). */
__attribute__((noinline)) void wc3_legacy_hle_call(uint32_t thunk, CPU *c)
{
#if !WC3_DEBUG
    if (c && thunk >= GUEST_HLE_BASE) {
        uint32_t off = thunk - GUEST_HLE_BASE;
        if ((off % HLE_STRIDE) == 0u) {
            uint32_t slot = off / HLE_STRIDE;
            /* The fast table is the authority for module-overridden slots and
             * also covers slots above g_hle_count, so it is consulted once,
             * before the as-built table.  This branch used to stop at
             * slot < g_hle_count and then run the fast lookup a second time
             * at the tail, recomputing the same slot and reloading the same
             * two tables for a guaranteed miss. */
            if (wc3_hle_fast_call_slot(slot, thunk, c)) return;
            if (slot < g_hle_count && g_hle[slot].fn) {
                legacy_call_direct(slot, thunk, c);
                return;
            }
        }
    }
    hle_call(thunk, c);
#else
    /* Debug keeps the as-built path, including its per-call ring, trace and
     * missing-import/stack diagnostics.  The CPU note is Android-only: the
     * host T0 bridge test links this file without the Android HLE. */
#if defined(__ANDROID__)
    hle_android_note_cpu(c);
#endif
    if (wc3_hle_fast_call(thunk, c)) return;
    hle_call(thunk, c);
#endif
}

void wc3_legacy_note_cpu(CPU *c)
{
#if WC3_DEBUG && defined(__ANDROID__)
    hle_android_note_cpu(c);
#else
    (void)c;
#endif
}

const char *wc3_legacy_hle_describe(uint32_t thunk)
{
    return hle_describe(thunk);
}

static int ascii_equal_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned ca = (unsigned char)*a++;
        unsigned cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

/* O-57: startup override matching used to scan up to HLE_MAX rows for every
 * wc3_legacy_hle_override/chain/add call.  The registry is append-only and its
 * names do not change after registration, so a case-folded open-addressed
 * index is enough.  g_hle_index_count records how many rows the table covers;
 * if the as-built HLE appends directly, the next lookup sees the mismatch and
 * rebuilds once.  This is startup-only; the registry has no hot-path lock. */
#define HLE_INDEX_CAP (1u << 13)
_Static_assert(HLE_MAX <= HLE_INDEX_CAP, "HLE index too small");
_Static_assert((HLE_INDEX_CAP & (HLE_INDEX_CAP - 1u)) == 0u,
               "HLE index must be a power of two");
_Static_assert(HLE_MAX <= 0xFFFF, "HLE row does not fit in index");

static uint16_t g_hle_index[HLE_INDEX_CAP];
static unsigned g_hle_index_count;

static uint32_t hle_name_hash(const char *dll, const char *name)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)dll; *p; p++) {
        unsigned c = *p;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        h = (h ^ c) * 16777619u;
    }
    h = (h ^ 0xFFu) * 16777619u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        unsigned c = *p;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        h = (h ^ c) * 16777619u;
    }
    return h;
}

static void hle_index_insert(unsigned row)
{
    uint32_t h = hle_name_hash(g_hle[row].dll, g_hle[row].name);
    for (unsigned probe = 0; probe < HLE_INDEX_CAP; probe++) {
        uint16_t *slot = &g_hle_index[(h + probe) & (HLE_INDEX_CAP - 1u)];
        if (*slot == 0u) {
            *slot = (uint16_t)(row + 1u);
            return;
        }
    }
}

static void hle_index_ensure(void)
{
    if (g_hle_index_count == g_hle_count) return;
    memset(g_hle_index, 0, sizeof g_hle_index);
    for (unsigned i = 0; i < g_hle_count; i++) hle_index_insert(i);
    g_hle_index_count = g_hle_count;
}

static int find_hle_row(const char *dll, const char *name)
{
    if (!dll || !name) return -1;
    hle_index_ensure();
    uint32_t h = hle_name_hash(dll, name);
    for (unsigned probe = 0; probe < HLE_INDEX_CAP; probe++) {
        uint16_t v = g_hle_index[(h + probe) & (HLE_INDEX_CAP - 1u)];
        if (v == 0u) return -1;
        unsigned row = (unsigned)v - 1u;
        if (row >= g_hle_count) continue;
        HleEnt *e = &g_hle[row];
        if (ascii_equal_ci(e->dll, dll) && ascii_equal_ci(e->name, name))
            return (int)row;
    }
    return -1;
}

void wc3_legacy_bind_row(HleEnt *e)
{
    if (!e || !e->fn) return;
    wc3_hle_fast_bind((uint32_t)(e - &g_hle[0]), e->fn, e->argc,
                      e->cdecl_abi);
}

static void bind_fast_slot(HleEnt *e)
{
    wc3_legacy_bind_row(e);
}

int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c))
{
    if (!dll || !name || !impl) return -1;
    int row = find_hle_row(dll, name);
    if (row < 0) return -1;
    HleEnt *e = &g_hle[row];
    e->fn = impl;
    bind_fast_slot(e);
    return 0;
}

int wc3_legacy_hle_fast_bind(const char *dll, const char *name)
{
    if (!dll || !name) return -1;
    int row = find_hle_row(dll, name);
    if (row < 0) return -1;
    HleEnt *e = &g_hle[row];
    if (!e->fn) return -1;
    bind_fast_slot(e);
    return 0;
}

int wc3_legacy_hle_chain(const char *dll, const char *name,
                         void (*impl)(CPU *c),
                         void (**previous)(CPU *c))
{
    if (!dll || !name || !impl || !previous) return -1;
    int row = find_hle_row(dll, name);
    if (row < 0) return -1;
    HleEnt *e = &g_hle[row];
    if (!e->fn) return -1;
    *previous = e->fn;
    e->fn = impl;
    bind_fast_slot(e);
    return 0;
}

uint32_t wc3_legacy_hle_thunk_of(const char *dll, const char *name)
{
    int row = find_hle_row(dll, name);
    if (row < 0) return 0u;
    return GUEST_HLE_BASE + (uint32_t)row * (uint32_t)HLE_STRIDE;
}

/* Win32 last-error is per guest thread.  Every new HLE handler already receives
 * that thread's CPU, so read and write the field directly instead of
 * fabricating a stack, allocating guest memory, and dispatching through the
 * as-built import table. */
void wc3_legacy_set_last_error(CPU *c, uint32_t code)
{
    if (c) c->hle_last_error = code;
}

uint32_t wc3_legacy_get_last_error(CPU *c)
{
    return c ? c->hle_last_error : 0u;
}

static void copy_bounded(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int wc3_legacy_hle_add(const char *dll, const char *name, int argc,
                       int cdecl_abi, void (*impl)(CPU *c))
{
    if (!dll || !name || !impl || argc < 0 || argc > 0xFFFF) return -1;

    int row = find_hle_row(dll, name);
    if (row >= 0) {
        HleEnt *e = &g_hle[row];
        e->fn = impl;
        e->argc = (uint16_t)argc;
        e->cdecl_abi = cdecl_abi ? 1u : 0u;
        bind_fast_slot(e);
        return 0;
    }

    if (g_hle_count >= HLE_MAX) return -1;
    unsigned old_count = g_hle_count;
    HleEnt *e = &g_hle[g_hle_count++];
    memset(e, 0, sizeof *e);
    copy_bounded(e->dll, sizeof e->dll, dll);
    copy_bounded(e->name, sizeof e->name, name);
    e->fn = impl;
    e->argc = (uint16_t)argc;
    e->cdecl_abi = cdecl_abi ? 1u : 0u;
    e->used = 1;
    if (g_hle_index_count == old_count) {
        hle_index_insert(old_count);
        g_hle_index_count = g_hle_count;
    }
    bind_fast_slot(e);
    return 0;
}

int wc3_legacy_hle_bind_ordinal(const char *dll, uint16_t ordinal, int argc,
                                int cdecl_abi, void (*impl)(CPU *c))
{
    if (!dll || !dll[0] || !impl || argc < 0 || argc > 0xFFFF) return -1;

    HleEnt *e = NULL;
    for (unsigned i = 0; i < g_hle_count; i++) {
        HleEnt *candidate = &g_hle[i];
        if (candidate->ord != ordinal || candidate->name[0]) continue;
        if (ascii_equal_ci(candidate->dll, dll)) {
            e = candidate;
            break;
        }
    }

    if (!e) {
        if (g_hle_count >= HLE_MAX) return -1;
        e = &g_hle[g_hle_count++];
        memset(e, 0, sizeof *e);
        copy_bounded(e->dll, sizeof e->dll, dll);
        e->used = 1;
        /* The name index deliberately does not cover ordinal rows.  Leave its
         * count untouched so the next name lookup sees the mismatch and
         * rebuilds once. */
    }

    e->ord = ordinal;
    e->fn = impl;
    e->argc = (uint16_t)argc;
    e->cdecl_abi = cdecl_abi ? 1u : 0u;
    bind_fast_slot(e);
    return 0;
}

int wc3_legacy_guest_ok(uint32_t addr, uint32_t size)
{
    /* A-1: the target validator is the only owner of the static page map and
     * the dynamic range log.  Every producer publishes there, so there is no
     * second HLE table to fall back to.  W2: the frozen-name wrapper inlines
     * the static-arena hit, so the many import sites that come through here do
     * not pay a second host call for the common case. */
    return wc3_guest_ok_fast(addr, size);
}

uint8_t wc3_legacy_rd8g(uint32_t addr)
{
    return *(volatile uint8_t *)(uintptr_t)guest_host_ptr(addr);
}

uint16_t wc3_legacy_rd16g(uint32_t addr)
{
    return *(volatile uint16_t *)(uintptr_t)guest_host_ptr(addr);
}

uint32_t wc3_legacy_rd32g(uint32_t addr)
{
    return guest_ld32(addr);
}

void wc3_legacy_wr8g(uint32_t addr, uint8_t value)
{
    *(volatile uint8_t *)(uintptr_t)guest_host_ptr(addr) = value;
}

void wc3_legacy_wr16g(uint32_t addr, uint16_t value)
{
    *(volatile uint16_t *)(uintptr_t)guest_host_ptr(addr) = value;
}

/* The frozen guest-ABI name for the same store wr32g() performs.  The
 * forwarding call cost one extra frame on 180.6M stores in the boot/menu
 * profile (1.34% of all blocks); the 8/16-bit siblings below never had
 * it.  Guest-visible behaviour is the single volatile store. */
void wc3_legacy_wr32g(uint32_t addr, uint32_t value)
{
    guest_st32(addr, value);
}

uint32_t wc3_legacy_arg32(const CPU *cpu, unsigned index)
{
    if (!cpu) return 0;
    return guest_ld32(cpu->esp + 4u + index * 4u);
}

uint32_t wc3_legacy_guest_alloc(uint32_t size)
{
    return hle_guest_alloc(size);
}

uint32_t wc3_legacy_guest_alloc0(uint32_t size)
{
    uint32_t n = size ? size : 1u;
    uint32_t p = hle_guest_alloc(n);
    if (p) memset((void *)(uintptr_t)guest_host_ptr(p), 0, n);
    return p;
}

void wc3_legacy_guest_free(uint32_t addr)
{
    hle_guest_free(addr);
}

uint32_t wc3_legacy_guest_size(uint32_t addr)
{
    /* The block header and its free flag are private to the allocator behind
     * hle_guest_size(); the bridge only needs the Win32-visible payload size
     * of a live block.  A freed or foreign pointer yields 0. */
    return hle_guest_size(addr);
}

#if WC3_DEBUG && WC3_DEBUG_MEMORY
/* P-4 step 1 (docs/research/PGO_PROFILE_BOOT_MENU_2026-12-12.md §P-4).
 * wc3_legacy_guest_ok() is entered 125.8M times from 62.9M copies, but the
 * lifted counters cannot say how many copies the validator rejected: LLVM
 * merges the validator blocks, so "memcpy path 1.99M" and "entry 62.9M" are
 * not a ratio.  These counters are the missing denominator, split by the
 * first failing test.  A rejected copy is a behavioural fact (the game asked
 * to copy a range the validator refuses), not only a perf datum, so the
 * report prints absolute totals and the ratio.  Release compiles all of it
 * out: the counters and the report live only under the MEMORY tag. */
static unsigned long long g_copy_calls, g_copy_ok;
static unsigned long long g_copy_reject_size0, g_copy_reject_dst,
                          g_copy_reject_src;

static void copy_report(void)
{
    fprintf(stderr,
            "[copy] calls=%llu ok=%llu reject: size0=%llu dst=%llu src=%llu "
            "ok%%=%.2f\n",
            g_copy_calls, g_copy_ok, g_copy_reject_size0, g_copy_reject_dst,
            g_copy_reject_src,
            g_copy_calls ? 100.0 * (double)g_copy_ok / (double)g_copy_calls
                         : 0.0);
}

void wc3_legacy_copy_stats(unsigned long long *calls, unsigned long long *ok,
                           unsigned long long *reject_size0,
                           unsigned long long *reject_dst,
                           unsigned long long *reject_src)
{
    if (calls) *calls = g_copy_calls;
    if (ok) *ok = g_copy_ok;
    if (reject_size0) *reject_size0 = g_copy_reject_size0;
    if (reject_dst) *reject_dst = g_copy_reject_dst;
    if (reject_src) *reject_src = g_copy_reject_src;
}

void wc3_legacy_copy_report(void) { copy_report(); }
#endif

void wc3_legacy_guest_copy(uint32_t dst, uint32_t src, uint32_t size)
{
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    /* Same order and the same two validator calls as the release path; only
     * the counter increments are added.  Sampling is per 2^24 copies, so the
     * print never lands in a per-copy steady state. */
    ++g_copy_calls;
    if (!size) { ++g_copy_reject_size0; return; }
    if (!wc3_legacy_guest_ok(dst, size)) { ++g_copy_reject_dst; return; }
    if (!wc3_legacy_guest_ok(src, size)) { ++g_copy_reject_src; return; }
    ++g_copy_ok;
    memcpy((void *)(uintptr_t)guest_host_ptr(dst), (const void *)(uintptr_t)guest_host_ptr(src), size);
    if ((g_copy_calls & 0xFFFFFFull) == 0ull) copy_report();
#else
    /* Both sides go through the single target validator.  Calling it
     * directly instead of through the frozen-name wrapper removes two
     * call frames per copy: the boot/menu run made 62.9M copies and the
     * wrapper's own 1-block body ran 125.8M times for them (0.94% of all
     * blocks).  The validator, its order and its result are unchanged.
     * W2: the inline form decides the static-arena hit here and defers
     * everything else to the same function. */
    if (!size || !wc3_guest_ok_fast(dst, size) || !wc3_guest_ok_fast(src, size))
        return;
    memcpy((void *)(uintptr_t)guest_host_ptr(dst), (const void *)(uintptr_t)guest_host_ptr(src), size);
#endif
}

void wc3_legacy_guest_move(uint32_t dst, uint32_t src, uint32_t size)
{
    /* Same shape as the copy path: the wrapper is a one-block body, so calling
     * it from inside this file added a host call frame per move without
     * changing the validator.  h_qsort() moves every block through here. */
    if (!size || !wc3_guest_ok_fast(dst, size) ||
        !wc3_guest_ok_fast(src, size))
        return;
    memmove((void *)(uintptr_t)guest_host_ptr(dst), (const void *)(uintptr_t)guest_host_ptr(src), size);
}

void wc3_legacy_guest_fill(uint32_t dst, uint8_t value, uint32_t size)
{
    if (!size || !wc3_guest_ok_fast(dst, size)) return;
    memset((void *)(uintptr_t)guest_host_ptr(dst), (int)value, size);
}

void wc3_legacy_guest_zero(uint32_t dst, uint32_t size)
{
    if (!size || !wc3_guest_ok_fast(dst, size)) return;
    memset((void *)(uintptr_t)guest_host_ptr(dst), 0, size);
}

void wc3_legacy_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp)
{
    hle_android_post_message(hwnd, msg, wp, lp);
}

void wc3_legacy_set_message_wait_tick(void (*fn)(CPU *c))
{
    hle_android_set_message_wait_tick(fn);
}

void wc3_legacy_set_message_wait_slice(uint32_t (*fn)(CPU *c))
{
    hle_android_set_message_wait_slice(fn);
}

int wc3_legacy_resolve_path(const char *guest, char *out, size_t cap)
{
    return hle_android_resolve_path(guest, out, cap);
}

void wc3_legacy_set_screen_size(uint32_t width, uint32_t height)
{
    hle_android_set_screen_size(width, height);
}

int wc3_legacy_current_display_mode(uint32_t *width, uint32_t *height)
{
    return hle_android_current_display_mode(width, height);
}

int wc3_legacy_default_display_mode(uint32_t *width, uint32_t *height)
{
    return hle_android_default_display_mode(width, height);
}

int wc3_legacy_select_display_mode(uint32_t width, uint32_t height)
{
    return hle_android_select_display_mode(width, height);
}

int wc3_legacy_request_display_mode(uint32_t width, uint32_t height)
{
    return hle_android_request_display_mode(width, height);
}

void wc3_legacy_set_half_resolution(int enabled)
{
    hle_android_set_half_resolution(enabled);
}

int wc3_legacy_half_resolution(void)
{
    return hle_android_half_resolution();
}

void wc3_legacy_set_grid_disabled_callback(void (*cb)(uint32_t width,
                                                      uint32_t height))
{
    hle_android_set_grid_disabled_callback(cb);
}

int display_mode_at(uint32_t index, uint32_t *width, uint32_t *height)
{
    return hle_android_display_mode(index, width, height);
}

int display_mode_supported(uint32_t width, uint32_t height)
{
    return hle_android_display_mode_supported(width, height);
}

uint32_t display_refresh_hz(void)
{
    return hle_android_display_refresh_rate();
}

void wc3_legacy_mouse_move(float nx, float ny)
{
    hle_android_mouse_move(nx, ny);
}

void wc3_legacy_mouse_move_delta(int dx, int dy)
{
    hle_android_mouse_move_delta(dx, dy);
}

void wc3_legacy_mouse_position(int *x, int *y, int *w, int *h)
{
    hle_android_mouse_position(x, y, w, h);
}

void wc3_legacy_mouse_button(int down)
{
    hle_android_mouse_button(down);
}

void wc3_legacy_mouse_button_ex(int button, int down)
{
    hle_android_guest_mouse_button(button, down);
}

void wc3_legacy_mouse_wheel(int delta)
{
    hle_android_mouse_wheel(delta);
}

void wc3_legacy_key_event(int vk, int down)
{
    hle_android_key_event(vk, down);
}

void wc3_legacy_release_all(void)
{
    hle_android_release_all();
}

static void (*g_keyboard_show)(uint32_t field,
                               const Wc3LegacyKeyboardRect *rect);

static void keyboard_show_adapter(uint32_t field, const HleKeyboardRect *rect)
{
    if (!g_keyboard_show)
        return;
    if (!rect) {
        g_keyboard_show(field, NULL);
        return;
    }
    Wc3LegacyKeyboardRect out;
    out.left = rect->left;
    out.top = rect->top;
    out.right = rect->right;
    out.bottom = rect->bottom;
    g_keyboard_show(field, &out);
}

void wc3_legacy_set_keyboard_bridge(void (*show)(uint32_t field,
                                                 const Wc3LegacyKeyboardRect *rect),
                                    void (*hide)(void))
{
    g_keyboard_show = show;
    hle_android_set_keyboard_bridge(show ? keyboard_show_adapter : NULL, hide);
}

float wc3_legacy_keyboard_pan_px(const Wc3LegacyKeyboardRect *rect,
                                 int ime_inset_bottom,
                                 uint32_t surface_height)
{
    if (!rect || ime_inset_bottom <= 0 || surface_height == 0)
        return 0.0f;

    float bottom_fraction = rect->bottom;
    if (!(bottom_fraction > 0.0f))
        return 0.0f;
    if (bottom_fraction > 1.0f)
        bottom_fraction = 1.0f;

    const float height = (float)surface_height;
    float ime_top = height - (float)ime_inset_bottom;
    if (ime_top < 0.0f)
        ime_top = 0.0f;

    const float field_bottom = bottom_fraction * height;
    return field_bottom > ime_top ? field_bottom - ime_top : 0.0f;
}

void wc3_legacy_set_keyboard_visible(int visible)
{
    hle_android_set_keyboard_visible(visible);
}

void wc3_legacy_post_char(uint32_t ch)
{
    hle_android_post_char(ch);
}

void wc3_legacy_post_backspace(void)
{
    hle_android_post_backspace();
}

void wc3_legacy_post_enter(void)
{
    hle_android_post_enter();
}

int wc3_legacy_mutf8_next(const char *text, int length, int offset,
                          uint16_t *unit)
{
    return hle_mutf8_next(text, length, offset, unit);
}

void wc3_legacy_text_diff(const char *old_text, int old_length,
                          const char *new_text, int new_length,
                          Wc3LegacyTextDiff *diff)
{
    if (!diff) return;
    HleTextDiff legacy;
    hle_text_diff(old_text, old_length, new_text, new_length, &legacy);
    diff->old_start = legacy.old_start;
    diff->new_start = legacy.new_start;
    diff->removed = legacy.removed;
    diff->added = legacy.added;
}

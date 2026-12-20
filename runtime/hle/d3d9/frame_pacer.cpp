/*
 * frame_pacer.cpp - guest frame-rate cap owned by the D3D9 Present bridge.
 *
 * One thread-local pacer per guest thread: WC3 presents from its main thread,
 * so no lock is taken and the lock invariant holds across the sleep.  The
 * deadline is absolute (`next_ns`); sleep jitter and an early wake do not
 * accumulate, a late frame within one interval shortens the next wait, and a
 * frame later than a whole interval restarts the schedule from now so a
 * stall or load pause never produces a burst of catch-up frames.
 */
#include "frame_pacer.h"

#include "game_state.h"
#include "overlay_mode.h"
#include "platform.h"

#include <stdlib.h>
#include <string.h>

static const uint64_t FRAME_PACE_NS_PER_SEC = 1000000000ull;

void wc3_frame_pace_init(Wc3FramePacer *p, uint32_t fps)
{
    if (!p) return;
    if (fps > WC3_FRAME_PACE_MAX_FPS)
        fps = WC3_FRAME_PACE_DEFAULT_FPS;
    p->fps = fps;
    p->rem_acc = 0;
    p->next_ns = 0;
    if (fps == 0) {
        p->whole_ns = 0;
        p->rem_num = 0;
    } else {
        p->whole_ns = FRAME_PACE_NS_PER_SEC / fps;
        p->rem_num = (uint32_t)(FRAME_PACE_NS_PER_SEC % fps);
    }
}

void wc3_frame_pace_set_fps(Wc3FramePacer *p, uint32_t fps)
{
    if (!p) return;
    if (fps > WC3_FRAME_PACE_MAX_FPS)
        fps = WC3_FRAME_PACE_DEFAULT_FPS;
    if (p->fps == fps) return;
    /* A changed cap starts a fresh cadence: the old deadline belongs to the
     * old rate, so keeping it would either stall a faster state or let a
     * slower one present at the old fast slot. */
    wc3_frame_pace_init(p, fps);
}

void wc3_frame_pace_reset(Wc3FramePacer *p)
{
    if (!p) return;
    p->rem_acc = 0;
    p->next_ns = 0;
}

uint32_t wc3_frame_pace_parse_fps(const char *value)
{
    if (!value) return WC3_FRAME_PACE_DEFAULT_FPS;
    while (*value == ' ' || *value == '\t') value++;
    if (*value < '0' || *value > '9')
        return WC3_FRAME_PACE_DEFAULT_FPS;
    uint64_t parsed = 0;
    while (*value >= '0' && *value <= '9') {
        parsed = parsed * 10u + (uint64_t)(*value - '0');
        if (parsed > WC3_FRAME_PACE_MAX_FPS)
            return WC3_FRAME_PACE_DEFAULT_FPS;
        value++;
    }
    while (*value == ' ' || *value == '\t') value++;
    if (*value != '\0')
        return WC3_FRAME_PACE_DEFAULT_FPS;
    return (uint32_t)parsed;
}

uint32_t wc3_frame_pace_parse_background_fps(const char *value)
{
    uint32_t fps = wc3_frame_pace_parse_fps(value);
    if (fps < WC3_FRAME_PACE_BACKGROUND_MIN_FPS ||
        fps > WC3_FRAME_PACE_BACKGROUND_MAX_FPS)
        return WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS;
    return fps;
}

uint32_t wc3_frame_pace_fps_for_state(uint32_t gameplay_fps,
                                      uint32_t menu_fps,
                                      uint32_t state_bits)
{
    Wc3OverlayMode mode = wc3_overlay_mode_for_state(state_bits);
    return wc3_overlay_mode_is_gameplay(mode) ? gameplay_fps : menu_fps;
}

uint64_t wc3_frame_pace_interval(Wc3FramePacer *p)
{
    if (!p || p->fps == 0) return 0;
    uint64_t interval = p->whole_ns;
    p->rem_acc += p->rem_num;
    if (p->rem_acc >= p->fps) {
        p->rem_acc -= p->fps;
        interval++;
    }
    return interval;
}

void wc3_frame_pace_wait(Wc3FramePacer *p, const Wc3FramePaceOps *ops)
{
    if (!p || !ops || !ops->now_ns || !ops->sleep_ns || p->fps == 0)
        return;
    uint64_t now = ops->now_ns(ops->ctx);
    if (p->next_ns == 0) {
        /* First Present has no wait: start the cadence from now. */
        p->next_ns = now + wc3_frame_pace_interval(p);
        return;
    }
    if (now < p->next_ns) {
        while (now < p->next_ns) {
            uint64_t remaining = p->next_ns - now;
            if (ops->sleep_ns(ops->ctx, remaining) != 0)
                break; /* fail open: never wedge the guest on a failed sleep */
            now = ops->now_ns(ops->ctx);
        }
        if (now < p->next_ns)
            now = p->next_ns;
    }
    uint64_t step = wc3_frame_pace_interval(p);
    uint64_t next = p->next_ns + step;
    if (next < now)
        next = now + step; /* stalled past a whole slot: no catch-up burst */
    p->next_ns = next;
}

static uint64_t platform_now_ns(void *ctx)
{
    const Wc3Platform *p = (const Wc3Platform *)ctx;
    return p->time.monotonic_ns(p->time.ctx);
}

static int platform_sleep_ns(void *ctx, uint64_t ns)
{
    const Wc3Platform *p = (const Wc3Platform *)ctx;
    return p->thread.sleep_ns(p->thread.ctx, ns);
}

void wc3_frame_pace_present(void)
{
    /* Static TLS lives in this translation unit, never in a header. */
    static _Thread_local Wc3FramePacer pacer;
    static _Thread_local uint32_t gameplay_fps;
    static _Thread_local uint32_t menu_fps;
    static _Thread_local uint32_t background_fps;
    static _Thread_local int ready;

    const Wc3Platform *p = wc3_platform();
    if (!p || !p->time.monotonic_ns || !p->thread.sleep_ns)
        return;
    if (!ready) {
        gameplay_fps = wc3_frame_pace_parse_fps(getenv("WC3_MAX_FPS"));
        const char *menu_value = getenv("WC3_MENU_MAX_FPS");
        /* Diagnostics and old launches only set WC3_MAX_FPS.  Preserve their
         * cap in every state instead of introducing a second default. */
        menu_fps = menu_value
                       ? wc3_frame_pace_parse_fps(menu_value)
                       : gameplay_fps;
        background_fps = wc3_frame_pace_parse_background_fps(
            getenv("WC3_BACKGROUND_MAX_FPS"));
        ready = 1;
    }
    uint32_t fps = wc3_game_state_is_background()
                       ? background_fps
                       : wc3_frame_pace_fps_for_state(gameplay_fps, menu_fps,
                                                      wc3_game_state_get());
    wc3_frame_pace_set_fps(&pacer, fps);
    if (pacer.fps != 0) {
        Wc3FramePaceOps ops;
        ops.ctx = (void *)p;
        ops.now_ns = platform_now_ns;
        ops.sleep_ns = platform_sleep_ns;
        wc3_frame_pace_wait(&pacer, &ops);
    }
}

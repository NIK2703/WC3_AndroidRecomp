/*
 * frame_pacer.h - guest frame-rate cap owned by the D3D9 Present bridge.
 *
 * The guest calls Present once per rendered frame on its main thread and does
 * not start the next frame until Present returns.  Waiting for the next slot
 * here therefore limits the game's frame rate directly, without the DXVK
 * frame-rate limiter (`d3d9.maxFrameRate`/`dxvk.maxFrameRate` are forced off).
 *
 * The pure core takes its clock and sleep from `Wc3FramePaceOps` so the T0
 * test can drive it with a fake clock.  The runtime wrapper reads `WC3_MAX_FPS`
 * once per thread (default 60, `0` disables the cap) and uses `Wc3TimeApi` /
 * `Wc3ThreadApi` from the platform table.
 */
#ifndef WC3_HLE_D3D9_FRAME_PACER_H
#define WC3_HLE_D3D9_FRAME_PACER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WC3_FRAME_PACE_DEFAULT_FPS 60u
#define WC3_FRAME_PACE_MIN_FPS 0u
#define WC3_FRAME_PACE_MAX_FPS 1000u

typedef struct Wc3FramePaceOps {
    void *ctx;
    uint64_t (*now_ns)(void *ctx);
    int (*sleep_ns)(void *ctx, uint64_t ns);
} Wc3FramePaceOps;

typedef struct Wc3FramePacer {
    uint32_t fps;       /* 0 disables the cap */
    uint32_t rem_num;   /* 1e9 % fps */
    uint32_t rem_acc;   /* carried fractional remainder, < fps */
    uint64_t whole_ns;  /* 1e9 / fps */
    uint64_t next_ns;   /* absolute deadline of the next frame; 0 = unset */
} Wc3FramePacer;

/* Runtime entry: call once per guest Present before the native Present. */
void wc3_frame_pace_present(void);

/* Pure core (T0-tested). */
void wc3_frame_pace_init(Wc3FramePacer *p, uint32_t fps);
void wc3_frame_pace_reset(Wc3FramePacer *p);
uint32_t wc3_frame_pace_parse_fps(const char *value);
uint64_t wc3_frame_pace_interval(Wc3FramePacer *p);
void wc3_frame_pace_wait(Wc3FramePacer *p, const Wc3FramePaceOps *ops);

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_D3D9_FRAME_PACER_H */

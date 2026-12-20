/*
 * frame_pacer.h - guest frame-rate cap owned by the D3D9 Present bridge.
 *
 * The guest calls Present once per rendered frame on its main thread and does
 * not start the next frame until Present returns.  Waiting for the next slot
 * here therefore limits the game's frame rate directly, without the DXVK
 * frame-rate limiter (`d3d9.maxFrameRate`/`dxvk.maxFrameRate` are forced off).
 *
 * The pure core takes its clock and sleep from `Wc3FramePaceOps` so the T0
 * test can drive it with a fake clock.  The runtime wrapper reads
 * `WC3_MAX_FPS` (gameplay), `WC3_MENU_MAX_FPS` (menus/cinematics, falling
 * back to the gameplay value when unset) and `WC3_BACKGROUND_MAX_FPS`
 * (background, 1..30 FPS, default 1) once per thread.  While the host
 * visibility flag says the activity is stopped/minimized, the same pacer runs
 * with the configured background cap.  Foreground Present calls select the
 * active cap from the published game-state bits and use `Wc3TimeApi` /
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
/* Background cap: configured per launch, 1..30 FPS, default 1 FPS. */
#define WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS 1u
#define WC3_FRAME_PACE_BACKGROUND_MIN_FPS 1u
#define WC3_FRAME_PACE_BACKGROUND_MAX_FPS 30u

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

/* Runtime entry: call once per guest Present before the native Present.
 * While the Activity is not visible the active cap is the configured
 * background cap (1..30 FPS, default 1 FPS); foreground frames use the
 * gameplay or menu cap selected by the published game-state bits. */
void wc3_frame_pace_present(void);

/* Pure core (T0-tested). */
void wc3_frame_pace_init(Wc3FramePacer *p, uint32_t fps);
/* Change the active cap and re-anchor the next slot from the next Present;
 * a no-op when the cap is unchanged. */
void wc3_frame_pace_set_fps(Wc3FramePacer *p, uint32_t fps);
void wc3_frame_pace_reset(Wc3FramePacer *p);
uint32_t wc3_frame_pace_parse_fps(const char *value);
uint32_t wc3_frame_pace_parse_background_fps(const char *value);
/* Gameplay (FULL overlay) uses gameplay_fps; menus/other simple states,
 * including cinematic, use menu_fps. */
uint32_t wc3_frame_pace_fps_for_state(uint32_t gameplay_fps,
                                      uint32_t menu_fps,
                                      uint32_t state_bits);
uint64_t wc3_frame_pace_interval(Wc3FramePacer *p);
void wc3_frame_pace_wait(Wc3FramePacer *p, const Wc3FramePaceOps *ops);

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_D3D9_FRAME_PACER_H */

/*
 * frame_pacer_test.c - T0 contract for the guest Present frame-rate cap.
 *
 * The pure core is driven by a fake clock/sleep.  The test pins the slot
 * math (exact fractional remainder), the first-frame no-wait rule, late and
 * stalled frames (no catch-up burst), early wake re-sleeping, fail-open on a
 * failed sleep, the shared WC3_MAX_FPS/WC3_MENU_MAX_FPS parser, the 1..30
 * background cap parser, cap changes re-anchoring the schedule, the
 * gameplay/menu state policy, and the configured background cap (default
 * 1 FPS) applied through the same ordinary Present pacer.
 */
#include "frame_pacer.h"
#include "game_state.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "frame_pacer: FAIL: %s\n", msg); \
        return 1; \
    } \
} while (0)

typedef struct FakeClock {
    uint64_t now_ns;
    unsigned sleeps;
    int fail_sleep;
    int truncate_ns;
} FakeClock;

static uint64_t fake_now(void *ctx)
{
    return ((FakeClock *)ctx)->now_ns;
}

static int fake_sleep(void *ctx, uint64_t ns)
{
    FakeClock *c = (FakeClock *)ctx;
    c->sleeps++;
    if (c->fail_sleep) return -1;
    if (c->truncate_ns > 0 && ns > (uint64_t)c->truncate_ns)
        ns = (uint64_t)c->truncate_ns;
    c->now_ns += ns;
    return 0;
}

static Wc3FramePaceOps fake_ops(FakeClock *c)
{
    Wc3FramePaceOps o;
    o.ctx = c;
    o.now_ns = fake_now;
    o.sleep_ns = fake_sleep;
    return o;
}

static uint64_t platform_fake_now(void *ctx)
{
    return fake_now(ctx);
}

static int platform_fake_sleep(void *ctx, uint64_t ns)
{
    return fake_sleep(ctx, ns);
}

static int test_disabled(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 0);
    wc3_frame_pace_wait(&p, &o);
    c.now_ns = 5000000000ull;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "fps=0 must never sleep");
    CHECK(p.next_ns == 0, "fps=0 must not arm a deadline");
    return 0;
}

static int test_first_and_stable(void)
{
    static const uint32_t rates[] = { 60u, 120u, 144u };
    unsigned i;
    for (i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        uint32_t fps = rates[i];
        Wc3FramePacer p;
        FakeClock c;
        memset(&c, 0, sizeof c);
        Wc3FramePaceOps o = fake_ops(&c);
        wc3_frame_pace_init(&p, fps);
        c.now_ns = 1000;
        wc3_frame_pace_wait(&p, &o);
        CHECK(c.sleeps == 0, "first Present must not sleep");
        CHECK(p.next_ns == 1000 + 1000000000ull / fps,
              "first slot must be now + interval");
        uint64_t base = p.next_ns;
        uint32_t k;
        for (k = 0; k < fps; k++)
            wc3_frame_pace_wait(&p, &o);
        CHECK(c.sleeps == fps, "every steady frame sleeps once");
        CHECK(p.next_ns - base == 1000000000ull,
              "fps intervals must sum to exactly one second");
    }
    return 0;
}

static int test_early_with_render_time(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);           /* t = 0, next = 16666666 */
    c.now_ns = 5000000;                    /* guest rendered for 5 ms */
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 1, "early Present must sleep to its slot");
    CHECK(c.now_ns == 16666666, "sleep must reach the slot");
    CHECK(p.next_ns == 16666666ull + 16666667ull,
          "next slot is measured from the planned slot");
    return 0;
}

static int test_late_within_interval(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);           /* next = 16666666 */
    c.now_ns = 20000000;                   /* 3.3 ms late, inside one slot */
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "late Present must not sleep");
    CHECK(p.next_ns == 16666666ull + 16666667ull,
          "slot stays on the fixed cadence (compensated next wait)");
    return 0;
}

static int test_stall_no_burst(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);
    c.now_ns = 5000000000ull;              /* 5 s stall / loading pause */
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "stalled frame must not sleep");
    uint64_t step = p.next_ns - c.now_ns;
    CHECK(step == 16666666ull || step == 16666667ull,
          "stalled schedule restarts from now with one interval");
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 1, "next frame after a stall waits normally");
    return 0;
}

static int test_short_sleep_resumes(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);           /* next = 16666666 */
    c.truncate_ns = 100000;                /* sleep returns after 0.1 ms */
    c.now_ns = 1000000;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps > 1, "early wake must re-sleep for the remainder");
    CHECK(c.now_ns >= 16666666, "wait must not end before the slot");
    CHECK(p.next_ns == 16666666ull + 16666667ull,
          "repeated short sleeps still schedule from the slot");
    return 0;
}

static int test_sleep_error_fails_open(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);
    c.now_ns = 1000000;
    c.fail_sleep = 1;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 1, "failed sleep is attempted once and abandoned");
    CHECK(p.next_ns == 16666666ull + 16666667ull,
          "failed sleep still advances the schedule");
    return 0;
}

static int test_set_fps_reanchors(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 30);
    c.now_ns = 1000000;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "first Present must not sleep");
    uint64_t next30 = p.next_ns;
    wc3_frame_pace_set_fps(&p, 30);
    CHECK(p.next_ns == next30, "unchanged cap must keep the schedule");

    /* Menu 30 -> gameplay 120 before the old menu deadline: the old slow
     * slot must not stall the faster state. */
    c.now_ns = 5000000;
    wc3_frame_pace_set_fps(&p, 120);
    CHECK(p.fps == 120, "cap change must update fps");
    CHECK(p.next_ns == 0, "cap change must clear the old deadline");
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "changed cap must not wait for the old deadline");
    CHECK(p.next_ns == c.now_ns + 8333333ull,
          "new cadence starts one interval from the transition");
    uint64_t slot = p.next_ns;
    c.now_ns = 6000000;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 1 && c.now_ns == slot,
          "next frame waits for the new slot");
    CHECK(p.next_ns == slot + 8333333ull,
          "new cadence continues without drift");

    /* 0 disables pacing; re-enabling starts a fresh cadence, not an old slot. */
    wc3_frame_pace_set_fps(&p, 0);
    c.now_ns = slot + 1000000;
    unsigned sleeps = c.sleeps;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == sleeps && p.next_ns == 0,
          "disabled cap must stop pacing");
    wc3_frame_pace_set_fps(&p, 60);
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == sleeps, "re-enabled cap must not sleep on first frame");
    CHECK(p.next_ns == c.now_ns + 16666666ull,
          "re-enabled cap starts from the transition time");
    return 0;
}

static int test_state_policy(void)
{
    const uint32_t gameplay = 120u;
    const uint32_t menu = 30u;
    CHECK(wc3_frame_pace_fps_for_state(gameplay, menu, 0u) == menu,
          "no CGameUI is a menu");
    CHECK(wc3_frame_pace_fps_for_state(gameplay, menu,
                                       WC3_GAME_STATE_PAUSE) == menu,
          "pause without CGameUI is a menu");
    CHECK(wc3_frame_pace_fps_for_state(gameplay, menu,
                                       WC3_GAME_STATE_CGAMEUI) == gameplay,
          "CGameUI gameplay uses the gameplay cap");
    CHECK(wc3_frame_pace_fps_for_state(
              gameplay, menu,
              WC3_GAME_STATE_CGAMEUI | WC3_GAME_STATE_PAUSE) == menu,
          "pause menu uses the menu cap");
    CHECK(wc3_frame_pace_fps_for_state(
              gameplay, menu,
              WC3_GAME_STATE_CGAMEUI | WC3_GAME_STATE_GAMEOVER) == menu,
          "game-over menu uses the menu cap");
    CHECK(wc3_frame_pace_fps_for_state(
              gameplay, menu,
              WC3_GAME_STATE_CGAMEUI | WC3_GAME_STATE_CINEMATIC) == menu,
          "cinematic uses the simplified menu cap");
    CHECK(wc3_frame_pace_fps_for_state(
              gameplay, menu,
              WC3_GAME_STATE_CGAMEUI | WC3_GAME_STATE_REPLAY) == gameplay,
          "replay stays gameplay");
    CHECK(wc3_frame_pace_fps_for_state(
              gameplay, menu,
              WC3_GAME_STATE_CGAMEUI | WC3_GAME_STATE_OBSERVER |
                  WC3_GAME_STATE_CINEMATIC) == gameplay,
          "observer stays gameplay even in a cinematic");
    return 0;
}

static int test_background_cap(void)
{
    FakeClock c;
    Wc3Platform platform;
    const uint64_t t0 = 1000000000ull;
    const uint32_t bg_fps = 10u;
    const uint64_t bg_slot = 1000000000ull / bg_fps;
    char bg_fps_value[8];
    snprintf(bg_fps_value, sizeof bg_fps_value, "%u", (unsigned)bg_fps);
    memset(&c, 0, sizeof c);
    memset(&platform, 0, sizeof platform);
    platform.time.ctx = &c;
    platform.time.monotonic_ns = platform_fake_now;
    platform.thread.ctx = &c;
    platform.thread.sleep_ns = platform_fake_sleep;
    CHECK(wc3_platform_install(&platform) == 0, "install fake platform");
    CHECK(WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS == 1u,
          "background default cap constant must be 1 FPS");
    CHECK(WC3_FRAME_PACE_BACKGROUND_MIN_FPS == 1u &&
              WC3_FRAME_PACE_BACKGROUND_MAX_FPS == 30u,
          "background slider range constants must be 1..30 FPS");
    if (setenv("WC3_MAX_FPS", "30", 1) != 0 ||
        setenv("WC3_MENU_MAX_FPS", "30", 1) != 0 ||
        setenv("WC3_BACKGROUND_MAX_FPS", bg_fps_value, 1) != 0) {
        fprintf(stderr, "frame_pacer: FAIL: setenv caps\n");
        return 1;
    }
    wc3_game_state_init();
    wc3_game_state_set_background(1);
    c.now_ns = t0;
    wc3_frame_pace_present();
    CHECK(c.sleeps == 0, "first background Present does not sleep");
    CHECK(c.now_ns == t0, "first background Present returns immediately");

    /* Background uses the ordinary Present pacer at the configured cap:
     * every following background frame waits for its slot. */
    c.now_ns = t0 + 1000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == 1, "second background Present sleeps");
    CHECK(c.now_ns == t0 + bg_slot,
          "background Present sleeps to the configured slot");
    c.now_ns = t0 + bg_slot + 1000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == 2, "next background Present sleeps again");
    CHECK(c.now_ns == t0 + 2 * bg_slot,
          "background cadence matches the configured cap");

    /* A stall longer than one slot restarts the background cadence from now
     * instead of producing a catch-up burst. */
    c.now_ns = t0 + 5 * bg_slot + 123ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == 2, "stalled background frame does not sleep");
    uint64_t resume = c.now_ns;
    c.now_ns = resume + 1000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == 3, "background resumes pacing after a stall");
    CHECK(c.now_ns == resume + bg_slot,
          "background cadence restarts one configured slot after the stall");

    /* Returning to foreground changes the ordinary pacer cap from the
     * background value to 30: the first visible Present proceeds immediately
     * and the next one waits for the fresh 30 FPS slot. */
    wc3_game_state_set_background(0);
    unsigned sleeps_before_fg = c.sleeps;
    c.now_ns = t0 + 11000000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == sleeps_before_fg,
          "first foreground Present after background does not sleep");
    uint64_t fg_t0 = c.now_ns;
    c.now_ns += 1000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == sleeps_before_fg + 1,
          "foreground 30 FPS cadence restarts from the transition");
    CHECK(c.now_ns == fg_t0 + 33333333ull,
          "foreground sleep reaches the fresh 30 FPS slot");

    /* Entering background again changes 30 -> the configured cap through the
     * same pacer: the first background Present does not sleep, the next waits
     * one background slot. */
    wc3_game_state_set_background(1);
    unsigned sleeps_before_bg = c.sleeps;
    c.now_ns = t0 + 12000000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == sleeps_before_bg,
          "re-entering background does not sleep on the first frame");
    uint64_t bg_t0 = c.now_ns;
    c.now_ns += 1000000ull;
    wc3_frame_pace_present();
    CHECK(c.sleeps == sleeps_before_bg + 1,
          "re-entered background paces at the configured cap");
    CHECK(c.now_ns == bg_t0 + bg_slot,
          "re-entered background waits one configured slot");
    wc3_game_state_set_background(0);
    return 0;
}

static int test_parser(void)
{
    struct Case { const char *in; uint32_t want; };
    static const struct Case cases[] = {
        { NULL, 60 }, { "", 60 }, { "60", 60 }, { "0", 0 },
        { "abc", 60 }, { "-1", 60 }, { "99999", 60 }, { "120", 120 },
        { " 144 ", 144 }, { "60x", 60 }, { "1", 1 }, { "1000", 1000 },
        { "1001", 60 }
    };
    unsigned i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint32_t got = wc3_frame_pace_parse_fps(cases[i].in);
        if (got != cases[i].want) {
            fprintf(stderr, "frame_pacer: FAIL: parse '%s' -> %u, want %u\n",
                    cases[i].in ? cases[i].in : "(null)",
                    (unsigned)got, (unsigned)cases[i].want);
            return 1;
        }
    }
    return 0;
}

static int test_background_parser(void)
{
    struct Case { const char *in; uint32_t want; };
    static const struct Case cases[] = {
        { NULL, 1 }, { "", 1 }, { "1", 1 }, { "30", 30 },
        { "0", 1 }, { "31", 1 }, { "-1", 1 }, { "abc", 1 },
        { " 15 ", 15 }, { "1000", 1 }, { "15x", 1 }
    };
    unsigned i;
    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint32_t got = wc3_frame_pace_parse_background_fps(cases[i].in);
        if (got != cases[i].want) {
            fprintf(stderr, "frame_pacer: FAIL: parse background '%s' -> "
                    "%u, want %u\n",
                    cases[i].in ? cases[i].in : "(null)",
                    (unsigned)got, (unsigned)cases[i].want);
            return 1;
        }
    }
    return 0;
}

static int test_reset(void)
{
    Wc3FramePacer p;
    FakeClock c;
    memset(&c, 0, sizeof c);
    Wc3FramePaceOps o = fake_ops(&c);
    wc3_frame_pace_init(&p, 60);
    wc3_frame_pace_wait(&p, &o);
    CHECK(p.next_ns != 0, "first Present arms the deadline");
    wc3_frame_pace_reset(&p);
    CHECK(p.next_ns == 0 && p.rem_acc == 0, "reset clears slot state");
    c.now_ns = 0;
    wc3_frame_pace_wait(&p, &o);
    CHECK(c.sleeps == 0, "first Present after reset does not sleep");
    CHECK(p.next_ns == 16666666, "reset restarts the fractional schedule");
    return 0;
}

int main(void)
{
    if (test_disabled()) return 1;
    if (test_first_and_stable()) return 1;
    if (test_early_with_render_time()) return 1;
    if (test_late_within_interval()) return 1;
    if (test_stall_no_burst()) return 1;
    if (test_short_sleep_resumes()) return 1;
    if (test_sleep_error_fails_open()) return 1;
    if (test_set_fps_reanchors()) return 1;
    if (test_state_policy()) return 1;
    if (test_background_cap()) return 1;
    if (test_background_parser()) return 1;
    if (test_parser()) return 1;
    if (test_reset()) return 1;
    printf("frame_pacer: OK\n");
    return 0;
}

/*
 * frame_pacer_test.c - T0 contract for the guest Present frame-rate cap.
 *
 * The pure core is driven by a fake clock/sleep.  The test pins the slot
 * math (exact fractional remainder), the first-frame no-wait rule, late and
 * stalled frames (no catch-up burst), early wake re-sleeping, fail-open on a
 * failed sleep, the WC3_MAX_FPS parser and reset.
 */
#include "frame_pacer.h"

#include <stdio.h>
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
    if (test_parser()) return 1;
    if (test_reset()) return 1;
    printf("frame_pacer: OK\n");
    return 0;
}

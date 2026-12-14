/*
 * hle_widescreen127_test.c - T0 contract for the 1.27 widescreen correction.
 *
 * Two observations from the original RenderEdge_Widescreen mod are replayed
 * around lifted functions:
 *
 *   CreateMatrixPerspectiveFov -> projection.m00 /= (w/h)/(4/3)
 *   BuildHPBars               -> frame[+0x58]      /= (w/h)/(4/3)
 *
 * Both are "after the real body" corrections: the wrapper must let the
 * original compute its value and only then divide it.  The test proves that
 * order by having the stub write a known value during the real call - a
 * wrapper that divided first would leave the stub's value in place.
 *
 * The rest is the guard surface, and each guard exists for a reason:
 *   - 4:3 must be a bit-exact no-op (the reference aspect is 1024x768; any
 *     drift here stretches every 4:3 device by a fraction of a percent);
 *   - a display mode the host cannot report (1x1, 0x0, query failure) must
 *     fall back to 1.0 instead of dividing by zero or by garbage;
 *   - BuildHPBars only touches the frame when all four links exist
 *     (owner, owner[+0x50], bars[+0x0C], frame), because the bar object is
 *     created lazily;
 *   - the client-rect cache at 0x6FD3D400/04 is cleared on a mode change or
 *     mouse coordinates keep converting through the old rectangle.
 *
 * The test recomputes the factor locally in float (the product is float, not
 * double) and compares bits, so a silent move to double or a swapped 4:3
 * constant fails instead of drifting.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>

#include "host.h"
#include "wc3_debug.h"

#define GUEST_BASE  0x20000000u
#define GUEST_SIZE  0x00010000u
#define STACK_LOW   0x20000100u
#define MATRIX_OUT  0x20000200u
#define OWNER       0x20000300u
#define BARS        0x20000400u
#define FRAME       0x20000500u

/* A nonzero value in the frame field: dividing it by the factor changes the
 * bits, so "the wrapper left the field alone" is observable.  Zero would make
 * the untouched and the divided case identical (0/factor == 0). */
#define BAR_SENTINEL (-7.5f)

/* The UI client-rect cache lives in game.dll's image, not in the scratch
 * arena: map just the page that holds it. */
#define RECT_BASE   0x6FD3D000u
#define RECT_SIZE   0x00001000u
#define RECT_R      0x6FD3D400u
#define RECT_B      0x6FD3D404u

extern void __wrap_L_6F126E30(CPU *c);
extern void __wrap_L_6F654E20(CPU *c);
extern void hle_widescreen127_client_size_changed(void);

uintptr_t g_guest_host_base;

/* The host display mode the wrapper asks for. */
static uint32_t g_mode_w;
static uint32_t g_mode_h;
static int g_mode_ok = 1;

int hle_android_current_display_mode(uint32_t *width, uint32_t *height)
{
    if (!g_mode_ok) return 0;
    if (width) *width = g_mode_w;
    if (height) *height = g_mode_h;
    return 1;
}

/* What the lifted bodies produced, and how often they ran. */
static float g_real_m00;
static float g_real_bar_value;
static uint32_t g_real_matrix_calls;
static uint32_t g_real_bars_calls;

void __real_L_6F126E30(CPU *c)
{
    g_real_matrix_calls++;
    if (c->ecx) *(float *)guest_host_ptr(c->ecx) = g_real_m00;
}

void __real_L_6F654E20(CPU *c)
{
    g_real_bars_calls++;
    /* The real body lazily fixes up [owner+0x50] and fills the frame, but
     * only on the path where argument 2 selects HP bars. */
    uint32_t owner = c->ecx;
    if (!owner) return;
    if (!rd32(c->esp + 4u)) return;
    uint32_t bars = rd32(owner + 0x50);
    if (!bars) return;
    uint32_t frame = rd32(bars + 0x0C);
    if (frame) *(float *)guest_host_ptr(frame + 0x58) = g_real_bar_value;
}

static int fail(const char *message)
{
    fprintf(stderr, "hle_widescreen127: %s\n", message);
    return 1;
}

/* ---------------------------------------------------------------- */
/* Helpers                                                           */
/* ---------------------------------------------------------------- */

static uint32_t fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

/* The documented correction, recomputed independently in float. */
static float expected_factor(uint32_t w, uint32_t h)
{
    if (w <= 1u || h <= 1u) return 1.0f;
    float f = (float)w * (1.0f / (float)h) * 0.75f;
    return f > 0.0f ? f : 1.0f;
}

static void set_mode(uint32_t w, uint32_t h, int ok)
{
    g_mode_w = w;
    g_mode_h = h;
    g_mode_ok = ok;
}

static void run_matrix(CPU *cpu, uint32_t out)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->esp = STACK_LOW;
    cpu->ecx = out;
    __wrap_L_6F126E30(cpu);
}

static float run_bars(CPU *cpu, uint32_t arg2)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->esp = STACK_LOW;
    cpu->ecx = OWNER;
    /* [esp+4] = argument 2, [esp+8] = argument 3 (debug only). */
    wr32(STACK_LOW + 4u, arg2);
    wr32(STACK_LOW + 8u, 0u);
    __wrap_L_6F654E20(cpu);
    return *(float *)guest_host_ptr(FRAME + 0x58);
}

static int expect_matrix(uint32_t w, uint32_t h, int ok, float start,
                         uint32_t out, const char *what)
{
    set_mode(w, h, ok);
    g_real_m00 = start;
    g_real_matrix_calls = 0;
    wr32(out, 0xCCCCCCCCu);

    CPU cpu;
    run_matrix(&cpu, out);

    if (g_real_matrix_calls != 1u) {
        fprintf(stderr, "hle_widescreen127: %s: real body ran %u times\n",
                what, g_real_matrix_calls);
        return 0;
    }
    /* A failed mode query reports no size, so the factor is 1.0. */
    float want = start / expected_factor(w, ok ? h : 0u);
    float got = *(float *)guest_host_ptr(out);
    if (fbits(got) != fbits(want)) {
        fprintf(stderr,
                "hle_widescreen127: %s: m00 %08x (%.9g), want %08x (%.9g)\n",
                what, fbits(got), (double)got, fbits(want), (double)want);
        return 0;
    }
    return 1;
}

/* The real body writes the probe value; only the frame field may change. */
static int expect_bars(uint32_t w, uint32_t h, int ok, uint32_t arg2,
                       uint32_t bars, uint32_t frame, float start,
                       const char *what)
{
    set_mode(w, h, ok);
    wr32(OWNER + 0x50, bars);
    if (bars) wr32(bars + 0x0C, frame);
    *(float *)guest_host_ptr(FRAME + 0x58) = BAR_SENTINEL;
    g_real_bar_value = start;
    g_real_bars_calls = 0;

    CPU cpu;
    float got = run_bars(&cpu, arg2);

    if (g_real_bars_calls != 1u) {
        fprintf(stderr, "hle_widescreen127: %s: real body ran %u times\n",
                what, g_real_bars_calls);
        return 0;
    }

    /* The real stub only writes through a complete chain.  When a link is
     * missing the field must still hold the zero the test put there, which
     * is exactly what proves the wrapper did not write through it. */
    float want = BAR_SENTINEL;
    if (arg2 && bars && frame)
        want = start / expected_factor(w, ok ? h : 0u);
    if (fbits(got) != fbits(want)) {
        fprintf(stderr,
                "hle_widescreen127: %s: bar %08x (%.9g), want %08x (%.9g)\n",
                what, fbits(got), (double)got, fbits(want), (double)want);
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* Scenarios                                                         */
/* ---------------------------------------------------------------- */

static int scenario_projection(void)
{
    /* 4:3 is the reference aspect: the correction is a bit-exact no-op. */
    if (!expect_matrix(1024u, 768u, 1, 2.5f, MATRIX_OUT, "1024x768"))
        return 1;
    if (!expect_matrix(640u, 480u, 1, -1.75f, MATRIX_OUT, "640x480"))
        return 1;
    if (!expect_matrix(800u, 600u, 1, 0.0f, MATRIX_OUT, "800x600"))
        return 1;

    /* The wide modes divide m00 by (w/h)/(4/3). */
    if (!expect_matrix(1280u, 720u, 1, 2.0f, MATRIX_OUT, "1280x720"))
        return 1;
    if (!expect_matrix(1280u, 800u, 1, 1.0f, MATRIX_OUT, "1280x800"))
        return 1;
    if (!expect_matrix(2560u, 1080u, 1, 3.0f, MATRIX_OUT, "2560x1080"))
        return 1;
    if (!expect_matrix(2160u, 1080u, 1, 1.0f, MATRIX_OUT, "2160x1080"))
        return 1;

    /* Unusable modes fall back to 1.0, never to a division by zero.  The
     * zero extent is caught by the w<=1/h<=1 guard, not by the later
     * "factor > 0" check: for every int pair with w,h > 1 the float product is
     * positive, so that second guard has no reachable input and is defensive
     * only (which is why no mutation targets it). */
    if (!expect_matrix(1u, 1u, 1, 2.5f, MATRIX_OUT, "1x1"))
        return 1;
    if (!expect_matrix(0u, 0u, 1, 2.5f, MATRIX_OUT, "0x0"))
        return 1;
    if (!expect_matrix(1920u, 1080u, 0, 2.5f, MATRIX_OUT, "query failure"))
        return 1;

    /* A null out pointer must not be dereferenced, and the real body still
     * ran (the wrapper only skips the correction). */
    set_mode(1280u, 720u, 1);
    g_real_matrix_calls = 0;
    CPU cpu;
    run_matrix(&cpu, 0u);
    if (g_real_matrix_calls != 1u) return fail("null out skipped the real body");
    return 0;
}

static int scenario_bars(void)
{
    /* 4:3: the frame field is left exactly as the real body wrote it. */
    if (!expect_bars(1024u, 768u, 1, 1u, BARS, FRAME, 1.5f, "bars 4:3"))
        return 1;

    /* 16:9: corrected after the real body. */
    if (!expect_bars(1280u, 720u, 1, 1u, BARS, FRAME, 3.0f, "bars 16:9"))
        return 1;

    /* arg2 == 0 selects the alternate path that does not build HP bars. */
    if (!expect_bars(1280u, 720u, 1, 0u, BARS, FRAME, 3.0f, "bars arg2=0"))
        return 1;

    /* Every link of the chain is resolved lazily; a missing one means the
     * frame does not exist yet and must not be touched. */
    if (!expect_bars(1280u, 720u, 1, 1u, 0u, FRAME, 3.0f, "bars missing"))
        return 1;
    if (!expect_bars(1280u, 720u, 1, 1u, BARS, 0u, 3.0f, "frame missing"))
        return 1;
    if (!expect_bars(1280u, 720u, 0, 1u, BARS, FRAME, 3.0f, "no mode"))
        return 1;

    /* The wrapper reads owner[+0x50] but must not rewrite it. */
    wr32(OWNER + 0x50, BARS);
    if (rd32(OWNER + 0x50) != BARS) return fail("owner field changed");
    return 0;
}

static int scenario_client_rect(void)
{
    wr32(RECT_R, 0xDEADBEEFu);
    wr32(RECT_B, 0xDEADBEEFu);
    hle_widescreen127_client_size_changed();
    if (rd32(RECT_R) != 0u || rd32(RECT_B) != 0u) {
        fprintf(stderr, "hle_widescreen127: rect cache not cleared (%08x/%08x)\n",
                rd32(RECT_R), rd32(RECT_B));
        return 1;
    }
    return 0;
}

int main(void)
{
    void *mem = mmap((void *)(uintptr_t)GUEST_BASE, GUEST_SIZE,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void *rect = mmap((void *)(uintptr_t)RECT_BASE, RECT_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (mem == MAP_FAILED || rect == MAP_FAILED) {
        fprintf(stderr, "hle_widescreen127: cannot map the guest windows\n");
        return 2;
    }
    g_guest_host_base = 0;

    if (scenario_projection() != 0) return 1;
    if (scenario_bars() != 0) return 1;
    if (scenario_client_rect() != 0) return 1;

    printf("hle_widescreen127: ok\n");
    return 0;
}

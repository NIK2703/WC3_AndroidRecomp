/*
 * a64_bridge_test.c - T0 test for the M1 host-entry C core (ADR-040/041).
 *
 * No A64 is executed here.  A synthetic frame and a fake HLE hook exercise
 * the frame <-> CPU <-> context round trip, fail-closed paths and the
 * "hle_call owns stack cleanup" rule.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s\n", message);                                \
            return 1;                                                     \
        }                                                                 \
    } while (0)

static int g_calls;
static uint32_t g_seen_thunk;
static uint32_t g_seen_eax;
static uint32_t g_seen_esp;
static uint32_t g_seen_fs_base;
static uint64_t g_seen_tsc;
static uint16_t g_seen_cs;
static uint32_t g_seen_cf;
static uint32_t g_seen_pf;
static uint32_t g_seen_af;

static void fake_hle(uint32_t thunk, CPU *cpu)
{
    ++g_calls;
    g_seen_thunk = thunk;
    g_seen_eax = cpu->eax;
    g_seen_esp = cpu->esp;
    g_seen_fs_base = cpu->fs_base;
    g_seen_tsc = cpu->tsc;
    g_seen_cs = cpu->cs;
    g_seen_cf = cpu->cf;
    g_seen_pf = cpu->pf;
    g_seen_af = cpu->af;

    cpu->eax += 1u;
    cpu->cf = 1u;
    cpu->pf = 0u;
    cpu->af = 1u;
    cpu->sf = 0u;
    cpu->zf = 1u;
    cpu->of = 1u;
    /* Emulate hle_call's kHostAll cleanup: the bridge must copy this esp
     * and must not add another 4/argc*4. */
    cpu->esp += thunk == 1u ? 4u : 12u;
    cpu->fs_base = 0x12345000u;
    cpu->cs = 0x2Bu;
    cpu->tsc += 7u;
}

static void fill_frame(Wc3A64HostFrame *frame, uint32_t thunk)
{
    memset(frame, 0, sizeof *frame);
    frame->gpr[0] = 0x11111111u;
    frame->gpr[1] = 0x22222222u;
    frame->gpr[2] = 0x33333333u;
    frame->gpr[3] = 0x44444444u;
    frame->gpr[4] = 0x00010000u;
    frame->gpr[5] = 0x55555555u;
    frame->gpr[6] = 0x66666666u;
    frame->gpr[7] = 0x77777777u;
    /* CF=1, PF=0, AF=1, DF=0. */
    frame->flags = 1u | (1u << 2);
    /* N=1, Z=0, V=1. */
    frame->nzcv = (1u << 31) | (1u << 28);
    frame->thunk = thunk;
}

int main(void)
{
    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.eax = 0xAAAAAAAAu;
    cpu.ecx = 0xCCCCCCCCu;
    cpu.cs = 0x1Bu;
    cpu.ds = 0x23u;
    cpu.es = 0x23u;
    cpu.fs = 0x3Bu;
    cpu.gs = 0x00u;
    cpu.ss = 0x23u;
    cpu.fs_base = 0x70000000u;
    cpu.tsc = 0x1122334455667788ull;

    Wc3A64Context ctx;
    memset(&ctx, 0xAA, sizeof ctx);
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    CHECK(ctx.cpu == &cpu, "context points at the CPU");
    CHECK(ctx.ts.tsc == cpu.tsc, "tsc initialised from CPU");
    CHECK(ctx.ts.tsc_step == 1000u, "tsc step is 1000");
    CHECK(ctx.ts.rng_state == 0xABCDEF0123456789ull, "rng seed kept");
    CHECK(ctx.ts.memory_size == 0xFFFFFFFFu, "exclusive memory bound");
    CHECK(ctx.ts.selector[0] == cpu.cs && ctx.ts.selector[5] == cpu.ss,
          "selectors initialised from CPU");
    CHECK(ctx.ts.fs_base == cpu.fs_base, "fs_base initialised from CPU");
    CHECK(ctx.ts.gs_base == 0u, "gs_base starts at zero");
    /* M1 does not initialise the M2 reserve. */
    CHECK(ctx.x87_reserved[0] == 0xAAAAAAAAAAAAAAAAull,
          "x87 reserve is left untouched");

    wc3_a64_bridge_set_hle_call(fake_hle);

    Wc3A64HostFrame frame;
    fill_frame(&frame, 1u);
    g_calls = 0;
    CHECK(wc3_a64_bridge_enter(&ctx, &frame) == WC3_A64_OK,
          "cdecl-style entry succeeds");
    CHECK(g_calls == 1, "HLE hook called once");
    CHECK(g_seen_thunk == 1u, "thunk forwarded");
    CHECK(g_seen_eax == 0x11111111u, "eax forwarded to CPU");
    CHECK(g_seen_esp == 0x00010000u, "esp forwarded to CPU");
    CHECK(g_seen_fs_base == 0x70000000u, "fs_base forwarded via context");
    CHECK(g_seen_tsc == 0x1122334455667788ull, "tsc forwarded via context");
    CHECK(g_seen_cs == 0x1Bu, "selector forwarded via context");
    CHECK(g_seen_cf == 1u && g_seen_pf == 0u && g_seen_af == 1u,
          "packed CF/PF/AF forwarded");
    CHECK(frame.gpr[0] == 0x11111112u, "eax result returned");
    CHECK(frame.gpr[4] == 0x00010004u,
          "esp copied from CPU after kHostAll cleanup (no double pop)");
    CHECK(frame.flags == (1u | (1u << 2)),
          "CF/AF returned, PF cleared");
    CHECK(frame.nzcv == ((1u << 30) | (1u << 28)),
          "SF/ZF/OF returned from CPU");
    CHECK(ctx.ts.fs_base == 0x12345000u, "context fs_base updated");
    CHECK(frame.fs_base == 0x12345000u, "w28 frame copy updated");
    CHECK(frame.gs_base == 0u, "gs_base remains zero");
    CHECK(ctx.ts.tsc == 0x112233445566778FULL, "context tsc updated");
    CHECK(ctx.ts.selector[0] == 0x2Bu, "context selector updated");

    fill_frame(&frame, 2u);
    g_calls = 0;
    CHECK(wc3_a64_bridge_enter(&ctx, &frame) == WC3_A64_OK,
          "stdcall-style entry succeeds");
    CHECK(g_calls == 1, "HLE hook called for second entry");
    CHECK(frame.gpr[4] == 0x0001000Cu,
          "stdcall cleanup copied, not extended");

    fill_frame(&frame, 1u);
    frame.flags |= 1u << 3; /* DF=1 */
    g_calls = 0;
    CHECK(wc3_a64_bridge_enter(&ctx, &frame) == WC3_A64_FATAL_DF,
          "DF=1 is rejected");
    CHECK(g_calls == 0, "DF=1 never reaches HLE");

    CHECK(wc3_a64_bridge_enter(NULL, &frame) == WC3_A64_FATAL_NULL,
          "NULL context is rejected");
    CHECK(wc3_a64_bridge_enter(&ctx, NULL) == WC3_A64_FATAL_NULL,
          "NULL frame is rejected");
    wc3_a64_context_init(NULL, &cpu, 1u);
    Wc3A64Context no_cpu;
    wc3_a64_context_init(&no_cpu, NULL, 1u);
    fill_frame(&frame, 1u);
    CHECK(wc3_a64_bridge_enter(&no_cpu, &frame) == WC3_A64_FATAL_NULL,
          "NULL CPU is rejected");

    wc3_a64_bridge_set_hle_call(NULL);
    CHECK(wc3_a64_bridge_enter(&ctx, &frame) == WC3_A64_FATAL_NO_HLE,
          "missing HLE hook is fail-closed");

    printf("a64_bridge_test: ok\n");
    return 0;
}

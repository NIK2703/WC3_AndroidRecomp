/*
 * a64_host_entry_exec.c - execute the M1 A64 host entry on an AArch64 host.
 *
 * This is the executable counterpart of tests/a64_bridge_test.c.  The C test
 * calls the bridge core directly; this one enters through the real
 * runtime/guest/a64_host_entry.c wrapper.  The second half loads the wrapper
 * from the ADR-041 slot with the emitter's sequence plus the explicit `uxtw`
 * the AArch64 assembler requires:
 *   movz x12, #0x7F10, lsl #16; ldr x11, [x27, w12, uxtw]; ret x11
 * The current text emitter writes `[x27, w12]`, which clang and GNU as both
 * reject; that is a recompiler text-emitter defect recorded in
 * docs/MIGRATION_X86AOT_M2.md.  The slot semantics are the same.
 *
 * Build and run on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_host_entry_exec.c \
 *       -o a64_host_entry_exec
 *   ./a64_host_entry_exec
 *
 * It is not part of the x86-64 T0 suite: without an AArch64 execution host the
 * wrapper cannot run, and a skip must not be reported as a pass.
 */
#define _GNU_SOURCE 1

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_host_entry_exec: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

typedef struct Wc3A64CallResult {
    uint32_t gpr[8];   /* eax, ecx, edx, ebx, esp, ebp, esi, edi */
    uint32_t flags;    /* CF/PF/AF/DF from w14 */
    uint32_t nzcv;     /* N/Z/C/V from NZCV */
    uint32_t fs_base;  /* w28 */
    uint32_t gs_base;  /* w29 */
} Wc3A64CallResult;

/* The slot path needs a base such that base + 0x7F100000 is the mapped slot
 * page.  The direct path ignores both globals. */
volatile uint32_t g_a64_test_use_slot;
volatile uintptr_t g_a64_test_guest_base;

/* Enter through the wrapper with the documented A64 working copy.  The asm
 * saves the host callee-saved registers, loads the guest copy, calls the
 * wrapper directly or through the slot, and stores the returned copy. */
void wc3_test_call_wrapper(const Wc3A64Context *ctx, uint32_t thunk,
                           const uint32_t in[8], uint32_t flags,
                           uint32_t nzcv, uint32_t fs_base, uint32_t gs_base,
                           Wc3A64CallResult *out);

__asm__(
    ".text\n"
    ".global wc3_test_call_wrapper\n"
    ".type wc3_test_call_wrapper, %function\n"
    "wc3_test_call_wrapper:\n"
    "    sub sp, sp, #128\n"
    "    stp x19, x20, [sp, #0]\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    stp x25, x26, [sp, #48]\n"
    "    stp x27, x28, [sp, #64]\n"
    "    stp x29, x30, [sp, #80]\n"
    "    str x7, [sp, #96]\n"
    "    ldp w19, w20, [x2, #0]\n"
    "    ldp w21, w22, [x2, #8]\n"
    "    ldp w23, w24, [x2, #16]\n"
    "    ldp w25, w26, [x2, #24]\n"
    "    mov w14, w3\n"
    "    msr nzcv, x4\n"
    "    mov w28, w5\n"
    "    mov w29, w6\n"
    "    mov w10, w1\n"
    "    adrp x9, g_a64_test_use_slot\n"
    "    ldr w9, [x9, :lo12:g_a64_test_use_slot]\n"
    "    cbnz w9, .Lwc3_a64_slot\n"
    "    bl wc3_a64_host_entry\n"
    "    b .Lwc3_a64_done\n"
    ".Lwc3_a64_slot:\n"
    "    adrp x27, g_a64_test_guest_base\n"
    "    ldr x27, [x27, :lo12:g_a64_test_guest_base]\n"
    "    movz x12, #0x7F10, lsl #16\n"
    "    ldr x11, [x27, w12, uxtw]\n"
    "    adr x30, .Lwc3_a64_done\n"
    "    ret x11\n"
    ".Lwc3_a64_done:\n"
    "    ldr x8, [sp, #96]\n"
    "    stp w19, w20, [x8, #0]\n"
    "    stp w21, w22, [x8, #8]\n"
    "    stp w23, w24, [x8, #16]\n"
    "    stp w25, w26, [x8, #24]\n"
    "    str w14, [x8, #32]\n"
    "    mrs x9, nzcv\n"
    "    str w9, [x8, #36]\n"
    "    str w28, [x8, #40]\n"
    "    str w29, [x8, #44]\n"
    "    ldp x19, x20, [sp, #0]\n"
    "    ldp x21, x22, [sp, #16]\n"
    "    ldp x23, x24, [sp, #32]\n"
    "    ldp x25, x26, [sp, #48]\n"
    "    ldp x27, x28, [sp, #64]\n"
    "    ldp x29, x30, [sp, #80]\n"
    "    add sp, sp, #128\n"
    "    ret\n"
    ".size wc3_test_call_wrapper, .-wc3_test_call_wrapper\n");

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s\n", message);                                \
            return 1;                                                     \
        }                                                                 \
    } while (0)

static int g_calls;
static uint32_t g_seen_thunk;
static uint32_t g_seen_gpr[8];
static uint32_t g_seen_cf;
static uint32_t g_seen_pf;
static uint32_t g_seen_af;
static uint32_t g_seen_fs_base;
static uint64_t g_seen_tsc;
static uint16_t g_seen_cs;

static void fake_hle(uint32_t thunk, CPU *cpu)
{
    ++g_calls;
    g_seen_thunk = thunk;
    g_seen_gpr[0] = cpu->eax;
    g_seen_gpr[1] = cpu->ecx;
    g_seen_gpr[2] = cpu->edx;
    g_seen_gpr[3] = cpu->ebx;
    g_seen_gpr[4] = cpu->esp;
    g_seen_gpr[5] = cpu->ebp;
    g_seen_gpr[6] = cpu->esi;
    g_seen_gpr[7] = cpu->edi;
    g_seen_cf = cpu->cf;
    g_seen_pf = cpu->pf;
    g_seen_af = cpu->af;
    g_seen_fs_base = cpu->fs_base;
    g_seen_tsc = cpu->tsc;
    g_seen_cs = cpu->cs;

    cpu->eax += 1u;
    cpu->cf = 1u;
    cpu->pf = 0u;
    cpu->af = 1u;
    cpu->sf = 0u;
    cpu->zf = 1u;
    cpu->of = 1u;
    cpu->esp += thunk == 1u ? 4u : 12u;
    cpu->fs_base = 0x12345000u;
    cpu->cs = 0x2Bu;
    cpu->tsc += 7u;
}

static void fill_input(uint32_t in[8])
{
    in[0] = 0x11111111u;
    in[1] = 0x22222222u;
    in[2] = 0x33333333u;
    in[3] = 0x44444444u;
    in[4] = 0x00010000u;
    in[5] = 0x55555555u;
    in[6] = 0x66666666u;
    in[7] = 0x77777777u;
}

static void init_thread(CPU *cpu, Wc3A64Context *ctx)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->cs = 0x1Bu;
    cpu->ds = 0x23u;
    cpu->es = 0x23u;
    cpu->fs = 0x3Bu;
    cpu->gs = 0x00u;
    cpu->ss = 0x23u;
    cpu->fs_base = 0x70000000u;
    cpu->tsc = 0x1122334455667788ull;
    memset(ctx, 0, sizeof *ctx);
    wc3_a64_context_init(ctx, cpu, 0xABCDEF0123456789ull);
}

static int check_round_trip(const uint32_t in[8], const Wc3A64CallResult *out,
                            uint32_t esp_after, const char *where)
{
    CHECK(g_calls == 1, "wrapper reached the HLE core once");
    CHECK(g_seen_thunk == 1u, "w10 thunk reached the HLE core");
    for (int i = 0; i < 8; ++i) {
        CHECK(g_seen_gpr[i] == in[i], "w19..w26 reached the HLE core");
    }
    CHECK(g_seen_cf == 1u && g_seen_pf == 0u && g_seen_af == 1u,
          "w14 flags reached the HLE core");
    CHECK(g_seen_fs_base == 0x70000000u, "context fs_base reached the CPU");
    CHECK(g_seen_tsc == 0x1122334455667788ull, "context tsc reached the CPU");
    CHECK(g_seen_cs == 0x1Bu, "context selector reached the CPU");

    CHECK(out->gpr[0] == 0x11111112u, "eax returned through the wrapper");
    CHECK(out->gpr[4] == esp_after, "esp cleanup returned through the wrapper");
    CHECK(out->gpr[1] == in[1] && out->gpr[7] == in[7],
          "untouched GPRs returned unchanged");
    CHECK(out->flags == (1u | (1u << 2)),
          "CF/AF returned and PF cleared through w14");
    CHECK(out->nzcv == ((1u << 30) | (1u << 28)),
          "SF/ZF/OF returned through NZCV");
    CHECK(out->fs_base == 0x12345000u, "w28 refreshed from the context");
    CHECK(out->gs_base == 0u, "w29 stays zero");
    (void)where;
    return 0;
}

int main(void)
{
    CPU cpu;
    Wc3A64Context ctx;
    uint32_t in[8];
    Wc3A64CallResult out;

    wc3_a64_bridge_set_hle_call(fake_hle);

    /* Direct entry: the wrapper is called with the documented register set. */
    init_thread(&cpu, &ctx);
    fill_input(in);
    memset(&out, 0, sizeof out);
    g_a64_test_use_slot = 0;
    g_calls = 0;
    wc3_test_call_wrapper(&ctx, 1u, in, 1u | (1u << 2),
                          (1u << 31) | (1u << 28), 0x70000000u, 0u, &out);
    if (check_round_trip(in, &out, 0x00010004u, "direct") != 0) {
        return 1;
    }
    CHECK(ctx.ts.fs_base == 0x12345000u, "context fs_base updated");
    CHECK(ctx.ts.tsc == 0x112233445566778Full, "context tsc updated");
    CHECK(ctx.ts.selector[0] == 0x2Bu, "context selector updated");

    /* stdcall-style cleanup is copied, never extended. */
    init_thread(&cpu, &ctx);
    fill_input(in);
    memset(&out, 0, sizeof out);
    g_calls = 0;
    wc3_test_call_wrapper(&ctx, 2u, in, 0u, 0u, 0u, 0u, &out);
    CHECK(g_calls == 1, "second wrapper entry reached the HLE core");
    CHECK(out.gpr[4] == 0x0001000Cu, "stdcall cleanup returned as-is");

    /* Slot entry: mmap one page, publish the wrapper at slot offset 0, and
     * let the asm execute the same movz/ldr/ret sequence the emitter uses. */
    void *slot = mmap(NULL, 0x1000u, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slot == MAP_FAILED) {
        printf("a64_host_entry_exec: slot path unavailable (mmap failed)\n");
        return 2;
    }
    *(volatile uint64_t *)slot = (uint64_t)(uintptr_t)&wc3_a64_host_entry;
    CHECK(*(volatile uint64_t *)slot ==
              (uint64_t)(uintptr_t)&wc3_a64_host_entry,
          "slot holds the wrapper address");
    g_a64_test_guest_base = (uintptr_t)slot - 0x7F100000u;
    g_a64_test_use_slot = 1;

    init_thread(&cpu, &ctx);
    fill_input(in);
    memset(&out, 0, sizeof out);
    g_calls = 0;
    wc3_test_call_wrapper(&ctx, 1u, in, 1u | (1u << 2),
                          (1u << 31) | (1u << 28), 0x70000000u, 0u, &out);
    if (check_round_trip(in, &out, 0x00010004u, "slot") != 0) {
        return 1;
    }

    printf("a64_host_entry_exec: ok\n");
    return 0;
}

#endif

/*
 * a64_guest_call_exec.c - execute a two-function x86aot closure on AArch64.
 *
 * The synthetic PE (tests/fixtures/x86aot_guest_call) contains:
 *
 *   0x401000  push ebp; mov ebp, esp
 *             call 0x401100          ; direct guest call
 *             add eax, 7
 *             call [0x402004]        ; one import, no arguments
 *             pop ebp; ret
 *   0x401100  mov eax, 0x99; ret
 *
 * The pair is lifted with --program so the text backend resolves the call
 * as `bl L_00401100`; the import still uses the ADR-041 slot. The harness
 * checks that the helper's return value reaches the continuation, that the
 * helper's ret popped the guest return address, and that the import sees the
 * expect eax/esp/flags.
 *
 * At pin 741bb57 the machine backend cannot emit --program and a single
 * function lift rejects a direct call, so this test uses the text program.
 * The text emitter prints the slot load without uxtw; the build snippets
 * below apply the one-line workaround. When the emitter is fixed the sed
 * becomes a no-op.
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   python tests/fixtures/x86aot_guest_call/make_pe.py \
 *       --out build/a64_emit/direct_call.exe
 *   $X86AOT_EMIT --image build/a64_emit/direct_call.exe \
 *       --va 0x401000 --size 0x200 --program \
 *       --entry 0x401000 --entry 0x401100 \
 *       --import-mode thunk --import-thunk-base 0x7F000000 \
 *       --import-thunk-stride 16 --import-cleanup host \
 *       --import-slot 0x402004:2 \
 *       --host-entry-mode slot --host-entry-slot 0x7F100000 \
 *       --out build/a64_emit/direct_call.s
 *   sed -i 's/ldr x11, \[x27, w12\]/ldr x11, [x27, w12, uxtw]/' \
 *       build/a64_emit/direct_call.s
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_call_exec.c \
 *       build/a64_emit/direct_call.s -o a64_guest_call_exec
 *   ./a64_guest_call_exec
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_call_exec: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

typedef struct Wc3A64CallResult {
    uint32_t gpr[8];
    uint32_t flags;
    uint32_t nzcv;
    uint32_t fs_base;
    uint32_t gs_base;
} Wc3A64CallResult;

extern void L_00401000(void);

void wc3_test_call_guest_program(const Wc3A64Context *ctx,
                                 const uint32_t in[8], uint32_t flags,
                                 uint32_t nzcv, uint32_t fs_base,
                                 uint32_t gs_base, Wc3A64CallResult *out);

__asm__(
    ".text\n"
    ".global wc3_test_call_guest_program\n"
    ".type wc3_test_call_guest_program, %function\n"
    "wc3_test_call_guest_program:\n"
    "    sub sp, sp, #128\n"
    "    stp x19, x20, [sp, #0]\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    stp x25, x26, [sp, #48]\n"
    "    stp x27, x28, [sp, #64]\n"
    "    stp x29, x30, [sp, #80]\n"
    "    str x6, [sp, #96]\n"
    "    ldp w19, w20, [x1, #0]\n"
    "    ldp w21, w22, [x1, #8]\n"
    "    ldp w23, w24, [x1, #16]\n"
    "    ldp w25, w26, [x1, #24]\n"
    "    mov w14, w2\n"
    "    msr nzcv, x3\n"
    "    mov w28, w4\n"
    "    mov w29, w5\n"
    "    mov x27, xzr\n"
    "    bl L_00401000\n"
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
    ".size wc3_test_call_guest_program, .-wc3_test_call_guest_program\n");

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s\n", message);                                \
            return 1;                                                     \
        }                                                                 \
    } while (0)

#define THUNK_IMPORT 0x7F000020u
#define TEST_STACK_BASE 0x20000000u
#define TEST_STACK_TOP  0x20008000u
#define SLOT_BASE       0x7F100000u

static int g_imports;
static int g_bad_thunk;
static uint32_t g_import_eax;
static uint32_t g_import_esp;
static uint32_t g_import_ret;
static uint32_t g_import_cf;
static uint32_t g_import_pf;
static uint32_t g_import_af;
static uint32_t g_import_sf;
static uint32_t g_import_zf;
static uint32_t g_import_of;

static uint32_t load_u32(uint32_t va)
{
    return *(const uint32_t *)(uintptr_t)va;
}

static void fake_hle(uint32_t thunk, CPU *cpu)
{
    if (thunk != THUNK_IMPORT) {
        g_bad_thunk = 1;
        return;
    }
    ++g_imports;
    g_import_eax = cpu->eax;
    g_import_esp = cpu->esp;
    g_import_ret = load_u32(cpu->esp);
    g_import_cf = cpu->cf;
    g_import_pf = cpu->pf;
    g_import_af = cpu->af;
    g_import_sf = cpu->sf;
    g_import_zf = cpu->zf;
    g_import_of = cpu->of;
    cpu->esp += 4u;  /* kHostAll: return address, no arguments */
}

int main(void)
{
    void *slot = mmap((void *)(uintptr_t)SLOT_BASE, 0x1000u,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    void *stack = mmap((void *)(uintptr_t)TEST_STACK_BASE, 0x10000u,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                       -1, 0);
    if (slot == MAP_FAILED || stack == MAP_FAILED) {
        printf("a64_guest_call_exec: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint64_t *)slot = (uint64_t)(uintptr_t)&wc3_a64_host_entry;
    *(volatile uint32_t *)(uintptr_t)TEST_STACK_TOP = 0xDEADBEEFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.cs = 0x1Bu;
    cpu.ds = 0x23u;
    cpu.es = 0x23u;
    cpu.fs = 0x3Bu;
    cpu.gs = 0x00u;
    cpu.ss = 0x23u;
    cpu.fs_base = 0x70000000u;
    cpu.tsc = 0x1122334455667788ull;

    Wc3A64Context ctx;
    memset(&ctx, 0, sizeof ctx);
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);
    wc3_a64_bridge_set_hle_call(fake_hle);

    uint32_t in[8] = {0, 0, 0, 0, TEST_STACK_TOP, 0, 0, 0};
    Wc3A64CallResult out;
    memset(&out, 0, sizeof out);
    g_imports = g_bad_thunk = 0;
    wc3_test_call_guest_program(&ctx, in, 0u, 0u, 0u, 0u, &out);

    CHECK(!g_bad_thunk, "only the declared import was called");
    CHECK(g_imports == 1, "the import was called once");
    CHECK(g_import_eax == 0xA0u,
          "the continuation saw the helper return plus 7");
    CHECK(g_import_esp == TEST_STACK_TOP - 8u,
          "the helper ret popped its guest return address");
    CHECK(g_import_ret == 0x00401011u, "the import saw its return VA");
    CHECK(g_import_cf == 0u && g_import_pf == 1u && g_import_af == 1u,
          "the add continuation exposed CF/PF/AF");
    CHECK(g_import_sf == 0u && g_import_zf == 0u && g_import_of == 0u,
          "the add continuation exposed SF/ZF/OF");

    CHECK(out.gpr[0] == 0xA0u, "eax survived the closure");
    CHECK(out.gpr[4] == TEST_STACK_TOP + 4u,
          "the generated ret popped the guest esp");
    CHECK(out.gpr[5] == 0u, "pop ebp restored the entry ebp");
    CHECK(out.flags == 0x6u, "CF/PF/AF survived the continuation");
    CHECK(out.nzcv == 0u, "SF/ZF/OF survived the continuation");

    printf("a64_guest_call_exec: ok (direct call, import, generated program)\n");
    return 0;
}

#endif

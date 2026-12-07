/*
 * a64_guest_fn_exec.c - execute an x86aot-emitted A64 function on AArch64.
 *
 * The x86 input is a synthetic PE32 function (build/a64_emit/import_call.exe):
 *
 *   push ebp; mov ebp, esp; push 0x2A; call [IAT1]; add eax, 7;
 *   call [IAT2]; pop ebp; ret
 *
 * x86aot lifts it with --host-entry-mode slot and emits the machine object.
 * The harness maps the ADR-041 slot page and a guest stack in the low 4 GiB,
 * publishes the slot with wc3_a64_bridge_publish_entry(), enters the generated
 * function with the documented A64 working copy, and checks that the first
 * import sees the argument, that the continuation sees the first return value,
 * and that the second import sees the add's flags.
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   llvm-objcopy --add-symbol wc3_a64_guest_fn=.text:0,function,global \
 *       fn.o fn_sym.o
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_fn_exec.c fn_sym.o \
 *       -o a64_guest_fn_exec
 *   ./a64_guest_fn_exec
 *
 * The generated object comes from the recompiler at the pin recorded in
 * tools/recompiler; it is a test input, not part of the product.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_fn_exec: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

typedef struct Wc3A64GuestResult {
    uint32_t gpr[8];
    uint32_t flags;
    uint32_t nzcv;
    uint32_t fs_base;
    uint32_t gs_base;
} Wc3A64GuestResult;

extern void wc3_a64_guest_fn(void);

void wc3_test_call_guest_fn(const Wc3A64Context *ctx, const uint32_t in[8],
                            uint32_t flags, uint32_t nzcv, uint32_t fs_base,
                            uint32_t gs_base, Wc3A64GuestResult *out);

__asm__(
    ".text\n"
    ".global wc3_test_call_guest_fn\n"
    ".type wc3_test_call_guest_fn, %function\n"
    "wc3_test_call_guest_fn:\n"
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
    "    bl wc3_a64_guest_fn\n"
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
    ".size wc3_test_call_guest_fn, .-wc3_test_call_guest_fn\n");

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s\n", message);                                \
            return 1;                                                     \
        }                                                                 \
    } while (0)

#define THUNK_FIRST  0x7F000010u
#define THUNK_SECOND 0x7F000020u
#define TEST_STACK_BASE 0x20000000u
#define TEST_STACK_TOP  0x20008000u
#define SLOT_BASE    0x7F100000u

static int g_first;
static int g_second;
static int g_bad_thunk;
static uint32_t g_first_eax;
static uint32_t g_first_arg;
static uint32_t g_first_ret;
static uint32_t g_second_eax;
static uint32_t g_second_ret;
static uint32_t g_second_esp;
static uint32_t g_second_cf;
static uint32_t g_second_pf;
static uint32_t g_second_af;
static uint32_t g_second_sf;
static uint32_t g_second_zf;
static uint32_t g_second_of;

static uint32_t load_u32(uint32_t va)
{
    return *(const uint32_t *)(uintptr_t)va;
}

static void fake_hle(uint32_t thunk, CPU *cpu)
{
    if (thunk == THUNK_FIRST) {
        ++g_first;
        g_first_eax = cpu->eax;
        g_first_ret = load_u32(cpu->esp);
        g_first_arg = load_u32(cpu->esp + 4u);
        cpu->eax = 0x99u;
        cpu->cf = 1u;
        cpu->pf = 0u;
        cpu->af = 1u;
        cpu->esp += 8u;  /* kHostAll: return address + one cdecl argument */
    } else if (thunk == THUNK_SECOND) {
        ++g_second;
        g_second_eax = cpu->eax;
        g_second_esp = cpu->esp;
        g_second_ret = load_u32(cpu->esp);
        g_second_cf = cpu->cf;
        g_second_pf = cpu->pf;
        g_second_af = cpu->af;
        g_second_sf = cpu->sf;
        g_second_zf = cpu->zf;
        g_second_of = cpu->of;
        cpu->esp += 4u;  /* kHostAll: return address, no arguments */
    } else {
        g_bad_thunk = 1;
    }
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
        printf("a64_guest_fn_exec: unavailable (fixed mmap failed)\n");
        return 2;
    }
    CHECK(wc3_a64_bridge_publish_entry() == 0,
          "the ADR-041 slot publisher succeeded");
    CHECK(*(volatile uint64_t *)slot == (uint64_t)(uintptr_t)&wc3_a64_host_entry,
          "the publisher wrote &wc3_a64_host_entry");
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
    Wc3A64GuestResult out;
    memset(&out, 0, sizeof out);
    g_first = g_second = g_bad_thunk = 0;
    wc3_test_call_guest_fn(&ctx, in, 0u, 0u, 0u, 0u, &out);

    CHECK(!g_bad_thunk, "only the two declared imports were called");
    CHECK(g_first == 1, "the first import was called once");
    CHECK(g_second == 1, "the second import was called once");

    CHECK(g_first_eax == 0u, "the first import saw the entry eax");
    CHECK(g_first_ret == 0x0040100Bu, "the first import saw its return VA");
    CHECK(g_first_arg == 0x2Au, "the first import saw its stack argument");

    CHECK(g_second_eax == 0xA0u, "the continuation saw the first return value");
    CHECK(g_second_ret == 0x00401014u, "the second import saw its return VA");
    CHECK(g_second_esp == TEST_STACK_TOP - 8u,
          "the first kHostAll cleanup moved esp as expected");
    CHECK(g_second_cf == 0u && g_second_pf == 1u && g_second_af == 1u,
          "the add continuation exposed CF/PF/AF");
    CHECK(g_second_sf == 0u && g_second_zf == 0u && g_second_of == 0u,
          "the add continuation exposed SF/ZF/OF");

    CHECK(out.gpr[0] == 0xA0u, "eax survived the whole generated function");
    CHECK(out.gpr[4] == TEST_STACK_TOP + 4u, "the generated ret popped the guest esp");
    CHECK(out.gpr[5] == 0u, "pop ebp restored the entry ebp");
    CHECK(out.flags == 0x6u, "CF/PF/AF survived the continuation");
    CHECK(out.nzcv == 0u, "SF/ZF/OF survived the continuation");

    printf("a64_guest_fn_exec: ok (imports, continuation, generated object)\n");
    return 0;
}

#endif

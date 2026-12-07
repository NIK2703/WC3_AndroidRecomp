/*
 * a64_guest_war3_generated.c - run the generated slice table end to end.
 *
 * This is the same real war3.exe pair as a64_guest_war3_dispatch.c, but the
 * VA -> function table is produced by tools/x86aot_s1/slice_table.py rather
 * than written by hand.  The test proves the build-time chain:
 *
 *   x86aot_s1emit --program -> <name>.s
 *                            -> <name>_table.c (wc3_a64_slice_install)
 *                            -> wc3_a64_dispatch_step
 *
 * Generate on the host (the licensed war3.exe stays local):
 *
 *   python tools/x86aot_s1/slice_table.py \
 *       --image <war3.exe> --emit <x86aot_s1emit> \
 *       --entry 0x4146B0:3 --entry 0x4146D0:0x11 \
 *       --out-dir build/a64_emit/generated --name war3_pair
 *
 * The generated table has no imports, so it assembles without the text
 * `uxtw` workaround.  Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_generated.c \
 *       build/a64_emit/generated/war3_pair.s \
 *       build/a64_emit/generated/war3_pair_table.c \
 *       -o a64_guest_war3_generated
 *   ./a64_guest_war3_generated
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_generated: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define TEST_STACK  0x20001000u
#define PAGE_SIZE   0x2000u

/* Defined by the generated <name>_table.c. */
extern int wc3_a64_slice_install(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_generated: FAIL: %s\n", message);      \
            return 1;                                                     \
        }                                                                 \
    } while (0)

int main(void)
{
    void *page = mmap((void *)(uintptr_t)OBJECT_BASE, PAGE_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (page == MAP_FAILED) {
        printf("a64_guest_war3_generated: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0x10u;
    *(volatile uint32_t *)(uintptr_t)TEST_STACK = 0xDEADBEEFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.ecx = OBJECT_BASE;
    cpu.esp = TEST_STACK;
    cpu.ebp = 0x12345678u;

    CHECK(wc3_a64_slice_install() == 0,
          "the generated table installed");
    CHECK(wc3_a64_dispatch_contains(0x004146D0u) == 1,
          "contains() sees the generated caller");
    CHECK(wc3_a64_dispatch_contains(0x004146B0u) == 1,
          "contains() sees the generated leaf");
    CHECK(wc3_a64_dispatch_contains(0x00401000u) == 0,
          "contains() rejects an unknown target");

    /* The product dispatcher reaches the bridge through this helper, not
     * through a stack context. */
    Wc3A64Context *ctx = wc3_a64_context_for(&cpu);
    CHECK(ctx != NULL, "the per-host-thread context exists");
    CHECK(ctx->cpu == &cpu, "the context is bound to the dispatching CPU");
    CHECK(wc3_a64_context_for(&cpu) == ctx,
          "a host thread reuses one context");
    CHECK(wc3_a64_dispatch_step(&cpu, 0x00401000u) == 0,
          "an unregistered target falls back to the interpreter");
    CHECK(wc3_a64_dispatch_step(NULL, 0x004146D0u) == -1,
          "a null dispatching CPU is fatal");

    /* ecx != 0: jne, call the emitted leaf, inc [eax+4], ret. */
    CHECK(wc3_a64_dispatch_step(&cpu, 0x004146D0u) == 1,
          "the product hook handles the caller VA");
    CHECK(cpu.eax == OBJECT_BASE, "eax is the ecx passthrough");
    CHECK(cpu.ecx == OBJECT_BASE, "ecx is preserved");
    CHECK(cpu.ebp == 0x12345678u, "ebp is preserved");
    CHECK(cpu.esp == TEST_STACK + 4u, "the guest esp advanced by four");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x11u,
          "inc dword [eax+4] updated guest memory");
    CHECK(*(volatile uint32_t *)(uintptr_t)(TEST_STACK - 4u) == 0x004146DCu,
          "the generated call pushed the real return VA");
    CHECK(cpu.cf == 0u && cpu.pf == 1u && cpu.af == 0u,
          "the bridge mapped CF/PF/AF back to CPU");
    CHECK(cpu.sf == 0u && cpu.zf == 0u && cpu.of == 0u,
          "the bridge mapped SF/ZF/OF back to CPU");

    /* The callee is also in the emitted closure and is registered. */
    cpu.eax = 0u;
    cpu.ecx = OBJECT_BASE;
    cpu.esp = TEST_STACK;
    cpu.cf = cpu.pf = cpu.af = cpu.sf = cpu.zf = cpu.of = 0u;
    CHECK(wc3_a64_dispatch_step(&cpu, 0x004146B0u) == 1,
          "the emitted leaf is registered too");
    CHECK(cpu.eax == OBJECT_BASE, "the leaf returns its ecx argument");
    CHECK(cpu.esp == TEST_STACK + 4u, "the leaf ret pops esp");
    CHECK(cpu.cf == 0u && cpu.zf == 0u && cpu.of == 0u,
          "the leaf leaves the input flags unchanged");

    /* ecx == 0: test sets ZF, xor eax,eax, ret; no call, no memory. */
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0x10u;
    cpu.ecx = 0u;
    cpu.esp = TEST_STACK;
    cpu.eax = 0xFFFFFFFFu;
    cpu.cf = cpu.pf = cpu.af = cpu.sf = cpu.zf = cpu.of = 0u;
    CHECK(wc3_a64_dispatch_step(&cpu, 0x004146D0u) == 1,
          "the zero branch is handled through the generated table");
    CHECK(cpu.eax == 0u, "zero path returns eax = 0");
    CHECK(cpu.esp == TEST_STACK + 4u, "zero path ret pops esp");
    CHECK(cpu.zf == 1u && cpu.pf == 1u,
          "zero path exposes ZF/PF through CPU");
    CHECK(cpu.cf == 0u && cpu.sf == 0u && cpu.of == 0u,
          "zero path clears CF/SF/OF");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x10u,
          "zero path did not touch the object");

    printf("a64_guest_war3_generated: ok "
           "(generated 0x004146D0 -> 0x004146B0 table)\n");
    return 0;
}

#endif

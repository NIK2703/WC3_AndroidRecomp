/*
 * a64_guest_war3_pair.c - execute a real two-function war3.exe closure.
 *
 * war3.exe 0x004146D0 is a real integer function:
 *
 *   85 c9           test ecx, ecx
 *   75 03           jne 0x4146d7
 *   33 c0           xor eax, eax
 *   c3              ret
 *   4146d7:
 *   e8 d4 ff ff ff  call 0x4146b0
 *   ff 40 04        inc dword ptr [eax+4]
 *   c3              ret
 *
 * 0x004146B0 is a leaf:
 *
 *   8b c1           mov eax, ecx
 *   c3              ret
 *
 * The pair has no imports, no x87/MMX and no SSE. The call is resolved by
 * the text program as `bl L_004146B0`, and the caller's return address is
 * pushed to guest memory. This is the first real closed closure: conditional
 * branch, direct guest call, guest return address and a memory RMW.
 *
 * Emit on the host (the licensed war3.exe stays local):
 *
 *   x86aot_s1emit.exe --image <war3.exe> \
 *       --va 0x4146B0 --size 0x30 --program \
 *       --entry 0x4146B0 --entry 0x4146D0 \
 *       --out build/a64_emit/war3_pair.s
 *
 * This program has no import slot, so it assembles without the uxtw
 * workaround. Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_pair.c \
 *       build/a64_emit/war3_pair.s -o a64_guest_war3_pair
 *   ./a64_guest_war3_pair
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_pair: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define TEST_STACK  0x20001000u
#define PAGE_SIZE   0x2000u

extern void L_004146D0(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_pair: FAIL: %s\n", message);           \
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
        printf("a64_guest_war3_pair: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0x10u;
    *(volatile uint32_t *)(uintptr_t)TEST_STACK = 0xDEADBEEFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    Wc3A64Context ctx;
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    /* ecx == 0: test sets ZF, xor eax,eax, ret; no call, no memory. */
    Wc3A64GuestCall call;
    memset(&call, 0, sizeof call);
    call.entry = (uint64_t)(uintptr_t)&L_004146D0;
    call.gpr[1] = 0;
    call.gpr[4] = TEST_STACK;
    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the zero path ran through the shell");
    CHECK(call.gpr[0] == 0u, "zero path returns eax = 0");
    CHECK(call.gpr[4] == TEST_STACK + 4u,
          "zero path ret pops the guest esp");
    CHECK(call.flags == 0x2u, "zero path leaves CF=0, PF=1, AF=0");
    CHECK(call.nzcv == 0x40000000u, "zero path leaves ZF set");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x10u,
          "zero path did not touch the object");

    /* ecx != 0: jne, call the leaf, inc [eax+4], ret. */
    memset(&call, 0, sizeof call);
    call.entry = (uint64_t)(uintptr_t)&L_004146D0;
    call.gpr[1] = OBJECT_BASE;
    call.gpr[4] = TEST_STACK;
    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the call path ran through the shell");
    CHECK(call.gpr[0] == OBJECT_BASE, "eax is the ecx passthrough");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x11u,
          "inc dword [eax+4] updated guest memory");
    CHECK(*(volatile uint32_t *)(uintptr_t)(TEST_STACK - 4u) == 0x004146DCu,
          "the generated call pushed the real return VA");
    CHECK(call.gpr[4] == TEST_STACK + 4u,
          "call/ret returned to the caller esp");
    CHECK(call.flags == 0x2u, "inc leaves CF=0, PF=1, AF=0");
    CHECK(call.nzcv == 0u, "inc leaves SF=0, ZF=0, OF=0");

    printf("a64_guest_war3_pair: ok (war3.exe 0x004146D0 -> 0x004146B0)\n");
    return 0;
}

#endif

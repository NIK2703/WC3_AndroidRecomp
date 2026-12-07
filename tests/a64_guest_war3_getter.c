/*
 * a64_guest_war3_getter.c - execute a real 1.27.1.7085 war3.exe leaf on AArch64.
 *
 * war3.exe 0x00445B60 is a four-byte thiscall getter:
 *
 *   8b 41 04   mov eax, [ecx+4]
 *   c3         ret
 *
 * It is a known function start (int3 padding, listed in the as-built
 * LIFTED_FUNCS) with no calls, imports, x87/MMX or SSE.  It is the first
 * real integer leaf, not a synthetic PE.
 *
 * Emit on the host (the licensed war3.exe stays local):
 *
 *   x86aot_s1emit.exe --image <war3.exe> --va 0x445B60 --size 4 \
 *       --symbol wc3_a64_war3_getter --machine \
 *       --obj-out build/a64_emit/war3_getter.o \
 *       --manifest-out build/a64_emit/war3_getter.json
 *   llvm-objcopy --add-symbol \
 *       wc3_a64_war3_getter=.text:0,function,global \
 *       build/a64_emit/war3_getter.o build/a64_emit/war3_getter_sym.o
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_getter.c \
 *       build/a64_emit/war3_getter_sym.o -o a64_guest_war3_getter
 *   ./a64_guest_war3_getter
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_getter: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define OBJECT_SIZE 0x1000u
#define ESP_BASE 0x20000800u

extern void wc3_a64_war3_getter(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_getter: FAIL: %s\n", message);         \
            return 1;                                                     \
        }                                                                 \
    } while (0)

int main(void)
{
    void *page = mmap((void *)(uintptr_t)OBJECT_BASE, OBJECT_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (page == MAP_FAILED) {
        printf("a64_guest_war3_getter: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0xDEADBEEFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    Wc3A64Context ctx;
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    Wc3A64GuestCall call;
    memset(&call, 0, sizeof call);
    call.entry = (uint64_t)(uintptr_t)&wc3_a64_war3_getter;
    call.gpr[1] = OBJECT_BASE;   /* ecx = this */
    call.gpr[4] = ESP_BASE;      /* ret only increments esp */

    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the A64 guest-call shell ran");
    CHECK(call.gpr[0] == 0xDEADBEEFu,
          "eax is the field at this+4");
    CHECK(call.gpr[4] == ESP_BASE + 4u,
          "the guest ret popped one return address");

    printf("a64_guest_war3_getter: ok (war3.exe 0x00445B60)\n");
    return 0;
}

#endif

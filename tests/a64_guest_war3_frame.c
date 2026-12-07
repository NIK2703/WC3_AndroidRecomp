/*
 * a64_guest_war3_frame.c - execute a real framed war3.exe leaf on AArch64.
 *
 * war3.exe 0x0044B960 is a 19-byte stdcall leaf:
 *
 *   55              push ebp
 *   8b ec           mov ebp, esp
 *   8b 45 08        mov eax, [ebp+8]
 *   8d 14 40        lea edx, [eax+eax*2]
 *   8b 41 08        mov eax, [ecx+8]
 *   8d 04 90        lea eax, [eax+edx*4]
 *   5d              pop ebp
 *   c2 04 00        ret 4
 *
 * It computes `this->field + 12*arg` and exercises the guest stack frame,
 * [ebp+8], pop and the 4-byte ret cleanup.  No calls, imports, x87/MMX or SSE.
 *
 * Emit on the host (the licensed war3.exe stays local):
 *
 *   x86aot_s1emit.exe --image <war3.exe> --va 0x44B960 --size 0x13 \
 *       --symbol wc3_a64_war3_frame --machine \
 *       --obj-out build/a64_emit/war3_frame.o \
 *       --manifest-out build/a64_emit/war3_frame.json
 *   llvm-objcopy --add-symbol \
 *       wc3_a64_war3_frame=.text:0,function,global \
 *       build/a64_emit/war3_frame.o build/a64_emit/war3_frame_sym.o
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_frame.c \
 *       build/a64_emit/war3_frame_sym.o -o a64_guest_war3_frame
 *   ./a64_guest_war3_frame
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_frame: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define TEST_STACK_BASE 0x20001000u
#define PAGE_SIZE 0x2000u

extern void wc3_a64_war3_frame(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_frame: FAIL: %s\n", message);          \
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
        printf("a64_guest_war3_frame: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 8u) = 0x100u;
    *(volatile uint32_t *)(uintptr_t)(TEST_STACK_BASE + 4u) = 3u;
    *(volatile uint32_t *)(uintptr_t)TEST_STACK_BASE = 0xFFFFFFFFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    Wc3A64Context ctx;
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    Wc3A64GuestCall call;
    memset(&call, 0, sizeof call);
    call.entry = (uint64_t)(uintptr_t)&wc3_a64_war3_frame;
    call.gpr[1] = OBJECT_BASE;   /* ecx = this */
    call.gpr[4] = TEST_STACK_BASE;    /* esp; push ebp lands at -4 */
    call.gpr[5] = 0x12345678u;   /* incoming ebp, saved and restored */

    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the A64 guest-call shell ran");
    CHECK(call.gpr[0] == 0x124u,
          "eax = this->field + 12*arg");
    CHECK(call.gpr[4] == TEST_STACK_BASE + 8u,
          "push/pop/ret 4 leave esp at entry+8");
    CHECK(call.gpr[5] == 0x12345678u,
          "pop ebp restored the incoming frame pointer");

    printf("a64_guest_war3_frame: ok (war3.exe 0x0044B960)\n");
    return 0;
}

#endif

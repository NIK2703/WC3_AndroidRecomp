/*
 * a64_guest_war3_dispatch.c - drive a real war3.exe pair through the
 * product-facing CPU -> A64 dispatch bridge.
 *
 * The emitted program is the real closure from tests/a64_guest_war3_pair.c:
 *
 *   0x004146D0  test ecx,ecx; jne 0x4146D7; xor eax,eax; ret
 *   0x004146D7  call 0x4146B0; inc dword [eax+4]; ret
 *   0x004146B0  mov eax,ecx; ret
 *
 * Instead of entering wc3_a64_call_guest() by hand, this test installs the
 * immutable VA -> function table and calls wc3_a64_try_dispatch(). The
 * bridge must map CPU to the shell payload, let the generated `call` push
 * the guest return VA, run the leaf, apply inc [eax+4], and map the result
 * back to CPU (GPR, flags, esp, eip, fs/tsc).
 *
 * Emit on the host:
 *
 *   x86aot_s1emit.exe --image <war3.exe> \
 *       --va 0x4146B0 --size 0x30 --program \
 *       --entry 0x4146B0 --entry 0x4146D0 \
 *       --out build/a64_emit/war3_pair.s
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_dispatch.c \
 *       build/a64_emit/war3_pair.s -o a64_guest_war3_dispatch
 *   ./a64_guest_war3_dispatch
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_dispatch: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define TEST_STACK  0x20001000u
#define PAGE_SIZE   0x2000u

extern void L_004146B0(void);
extern void L_004146D0(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_dispatch: FAIL: %s\n", message);       \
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
        printf("a64_guest_war3_dispatch: unavailable (fixed mmap failed)\n");
        return 2;
    }
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0x10u;
    *(volatile uint32_t *)(uintptr_t)TEST_STACK = 0xDEADBEEFu;

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.ecx = OBJECT_BASE;
    cpu.esp = TEST_STACK;
    cpu.ebp = 0x12345678u;

    Wc3A64Context ctx;
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    CHECK(wc3_a64_slice_install() == 0,
          "a build without a generated table uses the weak default");
    CHECK(wc3_a64_dispatch_contains(0x004146D0u) == 0,
          "the empty table contains nothing");
    Wc3A64Entry entries[] = {
        { 0x004146B0u, &L_004146B0 },
        { 0x004146D0u, &L_004146D0 },
    };
    CHECK(wc3_a64_dispatch_set_entries(entries, 2) == 0,
          "the immutable dispatch table was installed");
    CHECK(wc3_a64_dispatch_contains(0x004146D0u) == 1,
          "contains() sees the installed caller");
    CHECK(wc3_a64_dispatch_contains(0x004146B0u) == 1,
          "contains() sees the installed leaf");
    CHECK(wc3_a64_dispatch_contains(0x00401000u) == 0,
          "contains() rejects an unknown target");
    CHECK(wc3_a64_try_dispatch(NULL, 0x004146D0u) == -1,
          "a null context is fatal");
    CHECK(wc3_a64_try_dispatch(&ctx, 0x00401000u) == 0,
          "an unregistered target falls back to the interpreter");

    /* ecx != 0: jne, call leaf, inc [eax+4], ret. */
    CHECK(wc3_a64_try_dispatch(&ctx, 0x004146D0u) == 1,
          "the caller VA is handled by the bridge");
    CHECK(cpu.eax == OBJECT_BASE, "eax is the ecx passthrough");
    CHECK(cpu.ecx == OBJECT_BASE, "ecx is preserved");
    CHECK(cpu.ebp == 0x12345678u, "ebp is preserved");
    CHECK(cpu.esp == TEST_STACK + 4u, "the guest esp advanced by four");
    CHECK(cpu.eip == 0u, "the bridge leaves eip to the dispatcher");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x11u,
          "inc dword [eax+4] updated guest memory");
    CHECK(*(volatile uint32_t *)(uintptr_t)(TEST_STACK - 4u) == 0x004146DCu,
          "the generated call pushed the real return VA");
    CHECK(cpu.cf == 0u && cpu.pf == 1u && cpu.af == 0u,
          "the bridge mapped CF/PF/AF back to CPU");
    CHECK(cpu.sf == 0u && cpu.zf == 0u && cpu.of == 0u,
          "the bridge mapped SF/ZF/OF back to CPU");

    /* ecx == 0: test sets ZF, xor eax,eax, ret; no call, no memory. */
    *(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) = 0x10u;
    cpu.ecx = 0u;
    cpu.esp = TEST_STACK;
    cpu.eax = 0xFFFFFFFFu;
    cpu.cf = cpu.pf = cpu.af = cpu.sf = cpu.zf = cpu.of = 0u;
    CHECK(wc3_a64_try_dispatch(&ctx, 0x004146D0u) == 1,
          "the zero branch is handled by the bridge");
    CHECK(cpu.eax == 0u, "zero path returns eax = 0");
    CHECK(cpu.esp == TEST_STACK + 4u, "zero path ret pops esp");
    CHECK(cpu.zf == 1u && cpu.pf == 1u,
          "zero path exposes ZF/PF through CPU");
    CHECK(cpu.cf == 0u && cpu.sf == 0u && cpu.of == 0u,
          "zero path clears CF/SF/OF");
    CHECK(*(volatile uint32_t *)(uintptr_t)(OBJECT_BASE + 4u) == 0x10u,
          "zero path did not touch the object");

    printf("a64_guest_war3_dispatch: ok (0x004146D0 via the CPU bridge)\n");
    return 0;
}

#endif

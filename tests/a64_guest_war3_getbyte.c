/*
 * a64_guest_war3_getbyte.c - execute a larger real war3.exe closure.
 *
 * war3.exe 0x0040C240 is a real integer function with a stack frame:
 *
 *   55              push ebp
 *   8b ec           mov ebp, esp
 *   53 56 57        push ebx/esi/edi
 *   8b d9           mov ebx, ecx
 *   e8 03 fe ff ff  call 0x40c050        ; read one byte from the stream
 *   0f b6 f8        movzx edi, al
 *   8b f7           mov esi, edi
 *   83 e6 3f        and esi, 0x3f
 *   f6 c4 40        test al, 0x40
 *   74 0f           je 0x40c268
 *   8b cb           mov ecx, ebx
 *   e8 f1 fd ff ff  call 0x40c050        ; a second byte
 *   0f b6 c0        movzx eax, al
 *   c1 e0 08        shl eax, 8
 *   0b f0           or esi, eax
 *   8b 45 08        mov eax, [ebp+8]     ; optional output pointer
 *   85 c0           test eax, eax
 *   74 05           je 0x40c274
 *   c1 ef 07        shr edi, 7
 *   89 38           mov [eax], edi
 *   5f              pop edi
 *   8d 46 01        lea eax, [esi+1]
 *   5e 5b 5d        pop esi/ebx/ebp
 *   c2 04 00        ret 4
 *
 * 0x0040C050 is a clean leaf:
 *
 *   8b 51 08        mov edx, [ecx+8]
 *   8b 41 10        mov eax, [ecx+0x10]
 *   8a 04 02        mov al, [edx+eax]
 *   42              inc edx
 *   89 51 08        mov [ecx+8], edx
 *   c3              ret
 *
 * Neither function imports anything, neither uses x87/MMX/SSE, and the two
 * calls are direct. The closure exercises a frame, [ebp+8], ret 4, a
 * conditional second call, bit tests, a shift and a store through a guest
 * pointer.
 *
 * Emit on the host (the licensed war3.exe stays local):
 *
 *   x86aot_s1emit.exe --image <war3.exe> \
 *       --va 0x40C050 --size 0x22E --program \
 *       --entry 0x40C050 --entry 0x40C240 \
 *       --out build/a64_emit/getbyte/war3_getbyte.s
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_getbyte.c \
 *       build/a64_emit/getbyte/war3_getbyte.s -o a64_guest_war3_getbyte
 *   ./a64_guest_war3_getbyte
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_getbyte: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define DATA1       (OBJECT_BASE + 0x100u)
#define DATA2       (OBJECT_BASE + 0x110u)
#define OUT         (OBJECT_BASE + 0x200u)
#define TEST_STACK  0x20001000u
#define PAGE_SIZE   0x2000u

#define SENTINEL_EBX 0x11111111u
#define SENTINEL_EBP 0x55555555u
#define SENTINEL_ESI 0x66666666u
#define SENTINEL_EDI 0x77777777u
#define RETURN_SLOT  0x99999999u

extern void L_0040C240(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_getbyte: FAIL: %s\n", message);        \
            return 1;                                                     \
        }                                                                 \
    } while (0)

static void set_u32(uint32_t va, uint32_t value)
{
    *(volatile uint32_t *)(uintptr_t)va = value;
}

static void set_u8(uint32_t va, uint8_t value)
{
    *(volatile uint8_t *)(uintptr_t)va = value;
}

static uint32_t get_u32(uint32_t va)
{
    return *(volatile uint32_t *)(uintptr_t)va;
}

static void init_stream(uint32_t data, uint32_t index)
{
    set_u32(OBJECT_BASE + 0x8u, data);
    set_u32(OBJECT_BASE + 0x10u, index);
}

static void init_call(Wc3A64GuestCall *call, uint32_t arg)
{
    memset(call, 0, sizeof *call);
    call->entry = (uint64_t)(uintptr_t)&L_0040C240;
    call->gpr[1] = OBJECT_BASE;   /* ecx: the stream object */
    call->gpr[3] = SENTINEL_EBX;
    call->gpr[4] = TEST_STACK;
    call->gpr[5] = SENTINEL_EBP;
    call->gpr[6] = SENTINEL_ESI;
    call->gpr[7] = SENTINEL_EDI;
    /* The shell enters the function directly; [esp] is the guest return
     * slot and [esp+4] is the stdcall argument at [ebp+8]. */
    set_u32(TEST_STACK, RETURN_SLOT);
    set_u32(TEST_STACK + 4u, arg);
}

int main(void)
{
    void *page = mmap((void *)(uintptr_t)OBJECT_BASE, PAGE_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (page == MAP_FAILED) {
        printf("a64_guest_war3_getbyte: unavailable (fixed mmap failed)\n");
        return 2;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    Wc3A64Context ctx;
    wc3_a64_context_init(&ctx, &cpu, 0xABCDEF0123456789ull);

    Wc3A64GuestCall call;

    /* First byte 0x05: bit 6 clear, one read, no output store. */
    init_stream(DATA1, 0u);
    set_u8(DATA1, 0x05u);
    set_u32(OUT, 0xDEADBEEFu);
    init_call(&call, 0u);
    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the one-byte path ran through the shell");
    CHECK(call.gpr[0] == 6u, "one-byte path returns (first & 0x3f) + 1");
    CHECK(call.gpr[1] == OBJECT_BASE, "ecx stays the stream object");
    CHECK(call.gpr[3] == SENTINEL_EBX, "ebx is preserved");
    CHECK(call.gpr[4] == TEST_STACK + 8u, "ret 4 pops the return slot and arg");
    CHECK(call.gpr[5] == SENTINEL_EBP, "ebp is preserved");
    CHECK(call.gpr[6] == SENTINEL_ESI, "esi is preserved");
    CHECK(call.gpr[7] == SENTINEL_EDI, "edi is preserved");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA1 + 1u,
          "the leaf advanced the stream pointer once");
    CHECK(get_u32(OBJECT_BASE + 0x10u) == 0u, "the stream index is unchanged");
    CHECK(get_u32(OUT) == 0xDEADBEEFu, "a null argument does not store");
    CHECK(get_u32(TEST_STACK - 20u) == 0x0040C24Du,
          "the generated first call pushed its real return VA");

    /* 0xC5 | 0x02: bit 6 set, two reads, output = first >> 7. */
    init_stream(DATA2, 0u);
    set_u8(DATA2, 0xC5u);
    set_u8(DATA2 + 1u, 0x02u);
    set_u32(OUT, 0xDEADBEEFu);
    init_call(&call, OUT);
    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the two-byte path ran through the shell");
    CHECK(call.gpr[0] == 0x206u, "two-byte path combines the second byte");
    CHECK(call.gpr[4] == TEST_STACK + 8u, "ret 4 pops the return slot and arg");
    CHECK(call.gpr[3] == SENTINEL_EBX, "ebx is preserved (two-byte path)");
    CHECK(call.gpr[5] == SENTINEL_EBP, "ebp is preserved (two-byte path)");
    CHECK(call.gpr[6] == SENTINEL_ESI, "esi is preserved (two-byte path)");
    CHECK(call.gpr[7] == SENTINEL_EDI, "edi is preserved (two-byte path)");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA2 + 2u,
          "the leaf advanced the stream pointer twice");
    CHECK(get_u32(OBJECT_BASE + 0x10u) == 0u, "the stream index is unchanged");
    CHECK(get_u32(OUT) == 1u, "the output pointer receives first >> 7");
    CHECK(get_u32(TEST_STACK - 20u) == 0x0040C260u,
          "the generated second call pushed its real return VA");

    /* 0x80: bit 6 clear, one read, output = 1, result = 1. */
    init_stream(DATA1, 0u);
    set_u8(DATA1, 0x80u);
    set_u32(OUT, 0xDEADBEEFu);
    init_call(&call, OUT);
    CHECK(wc3_a64_call_guest(&ctx, &call) == 0,
          "the top-bit path ran through the shell");
    CHECK(call.gpr[0] == 1u, "top-bit path returns (0 & 0x3f) + 1");
    CHECK(call.gpr[4] == TEST_STACK + 8u, "ret 4 pops the return slot and arg");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA1 + 1u,
          "the top-bit path read exactly one byte");
    CHECK(get_u32(OUT) == 1u, "the top-bit path stores first >> 7");

    printf("a64_guest_war3_getbyte: ok "
           "(war3.exe 0x0040C240 -> 0x0040C050, frame + ret 4)\n");
    return 0;
}

#endif

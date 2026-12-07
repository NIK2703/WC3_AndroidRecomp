/*
 * a64_guest_war3_getbyte_generated.c - run the larger generated slice table.
 *
 * The same real war3.exe closure as a64_guest_war3_getbyte.c, but the
 * VA -> function table is produced by tools/x86aot_s1/slice_table.py and
 * installed through the product hook:
 *
 *   x86aot_s1emit --program -> <name>.s
 *                            -> <name>_table.c (wc3_a64_slice_install)
 *                            -> wc3_a64_dispatch_step
 *
 * Generate on the host (the licensed war3.exe stays local):
 *
 *   python tools/x86aot_s1/slice_table.py \
 *       --image <war3.exe> --emit <x86aot_s1emit> \
 *       --entry 0x40C050:0xE --entry 0x40C240:0x3E \
 *       --out-dir build/a64_emit/getbyte --name war3_getbyte
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_getbyte_generated.c \
 *       build/a64_emit/getbyte/war3_getbyte.s \
 *       build/a64_emit/getbyte/war3_getbyte_table.c \
 *       -o a64_guest_war3_getbyte_generated
 *   ./a64_guest_war3_getbyte_generated
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_getbyte_generated: unavailable "
           "(AArch64 host required)\n");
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

/* Defined by the generated <name>_table.c. */
extern int wc3_a64_slice_install(void);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_getbyte_generated: FAIL: %s\n",        \
                   message);                                              \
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

static void init_cpu(CPU *cpu, uint32_t arg)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->ecx = OBJECT_BASE;
    cpu->ebx = SENTINEL_EBX;
    cpu->esp = TEST_STACK;
    cpu->ebp = SENTINEL_EBP;
    cpu->esi = SENTINEL_ESI;
    cpu->edi = SENTINEL_EDI;
    /* [esp] is the guest return slot; [esp+4] is the stdcall argument at
     * [ebp+8] because the bridge enters the function directly. */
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
        printf("a64_guest_war3_getbyte_generated: unavailable "
               "(fixed mmap failed)\n");
        return 2;
    }

    CHECK(wc3_a64_slice_install() == 0,
          "the generated table installed");
    CHECK(wc3_a64_dispatch_contains(0x0040C240u) == 1,
          "contains() sees the generated caller");
    CHECK(wc3_a64_dispatch_contains(0x0040C050u) == 1,
          "contains() sees the generated leaf");
    CHECK(wc3_a64_dispatch_contains(0x00401000u) == 0,
          "contains() rejects an unknown target");

    CPU cpu;
    init_cpu(&cpu, 0u);
    Wc3A64Context *ctx = wc3_a64_context_for(&cpu);
    CHECK(ctx != NULL, "the per-host-thread context exists");
    CHECK(ctx->cpu == &cpu, "the context is bound to the dispatching CPU");
    CHECK(wc3_a64_context_for(&cpu) == ctx,
          "a host thread reuses one context");
    CHECK(wc3_a64_dispatch_step(NULL, 0x0040C240u) == -1,
          "a null dispatching CPU is fatal");
    CHECK(wc3_a64_dispatch_step(&cpu, 0x00401000u) == 0,
          "an unregistered target falls back to the interpreter");

    /* First byte 0x05: bit 6 clear, one read, no output store. */
    init_stream(DATA1, 0u);
    set_u8(DATA1, 0x05u);
    set_u32(OUT, 0xDEADBEEFu);
    init_cpu(&cpu, 0u);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C240u) == 1,
          "the product hook handles the one-byte caller");
    CHECK(cpu.eax == 6u, "one-byte path returns (first & 0x3f) + 1");
    CHECK(cpu.ecx == OBJECT_BASE, "ecx stays the stream object");
    CHECK(cpu.ebx == SENTINEL_EBX, "ebx is preserved");
    CHECK(cpu.esp == TEST_STACK + 8u,
          "ret 4 pops the return slot and the argument");
    CHECK(cpu.ebp == SENTINEL_EBP, "ebp is preserved");
    CHECK(cpu.esi == SENTINEL_ESI, "esi is preserved");
    CHECK(cpu.edi == SENTINEL_EDI, "edi is preserved");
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
    init_cpu(&cpu, OUT);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C240u) == 1,
          "the product hook handles the two-byte caller");
    CHECK(cpu.eax == 0x206u, "two-byte path combines the second byte");
    CHECK(cpu.esp == TEST_STACK + 8u,
          "ret 4 pops the return slot and the argument");
    CHECK(cpu.ebx == SENTINEL_EBX, "ebx is preserved (two-byte path)");
    CHECK(cpu.ebp == SENTINEL_EBP, "ebp is preserved (two-byte path)");
    CHECK(cpu.esi == SENTINEL_ESI, "esi is preserved (two-byte path)");
    CHECK(cpu.edi == SENTINEL_EDI, "edi is preserved (two-byte path)");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA2 + 2u,
          "the leaf advanced the stream pointer twice");
    CHECK(get_u32(OBJECT_BASE + 0x10u) == 0u, "the stream index is unchanged");
    CHECK(get_u32(OUT) == 1u, "the output pointer receives first >> 7");
    CHECK(get_u32(TEST_STACK - 20u) == 0x0040C260u,
          "the generated second call pushed its real return VA");

    /* The leaf is registered too: read one byte directly through the hook. */
    init_stream(DATA1, 0u);
    set_u8(DATA1, 0x7Eu);
    init_cpu(&cpu, 0u);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C050u) == 1,
          "the emitted leaf is registered too");
    CHECK(cpu.eax == 0x7Eu, "the leaf returns the stream byte");
    CHECK(cpu.esp == TEST_STACK + 4u, "the leaf ret pops the return slot");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA1 + 1u,
          "the leaf advanced the stream pointer once");
    CHECK(get_u32(OBJECT_BASE + 0x10u) == 0u, "the stream index is unchanged");

    printf("a64_guest_war3_getbyte_generated: ok "
           "(generated 0x0040C240 -> 0x0040C050 table)\n");
    return 0;
}

#endif

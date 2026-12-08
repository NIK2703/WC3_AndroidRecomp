/*
 * a64_guest_war3_wide.c - run a wider generated integer slice.
 *
 * The table covers eleven real war3.exe functions from one generated closure:
 *
 *   0x0040C050  getbyte: byte = [this+8][this+0x10], this+8 += 1
 *   0x0040C060  the same getbyte body
 *   0x0040C070  frame: eax = this+8 + this+0x10; this+8 += arg; ret 4
 *   0x0040C240  getbyte with the bit-6 second-byte path; calls 0x40C050
 *   0x0040C280  the same getbyte body
 *   0x0040C290  dword = [this+8][this+0x10], this+8 += 4
 *   0x0040C2E0  the same dword load
 *   0x0040C2F0  word = [this+8][this+0x10], this+8 += 2
 *   0x0040C310  the same word load
 *   0x004146B0  leaf: eax = ecx
 *   0x004146D0  test ecx; branch; call 0x4146B0; inc [eax+4]
 *
 * The set has no imports, x87/MMX or SSE and only direct calls.  The pair is
 * in a different image region from the getbyte cluster, so the same table also
 * exercises multi-region dispatch, a real return VA and a memory RMW.  It
 * broadens the M2 integer evidence from two functions to eleven and checks the
 * generated table through the product dispatcher.
 *
 * Generate on the host (the licensed war3.exe stays local):
 *
 *   python tools/x86aot_s1/slice_table.py \
 *       --image <war3.exe> --emit <x86aot_s1emit> \
 *       --entry 0x40C050:0xE --entry 0x40C060:0xE \
 *       --entry 0x40C070:0x16 --entry 0x40C240:0x3E \
 *       --entry 0x40C280:0xE --entry 0x40C290:0x10 \
 *       --entry 0x40C2E0:0x10 --entry 0x40C2F0:0x11 \
 *       --entry 0x40C310:0x11 \
 *       --entry 0x4146B0:0x3 --entry 0x4146D0:0x10 \
 *       --out-dir build/a64_emit/wide11 --name war3_wide11
 *
 * Build on an AArch64 Linux host (Termux is enough):
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_wide.c \
 *       build/a64_emit/wide11/war3_wide11.s \
 *       build/a64_emit/wide11/war3_wide11_table.c \
 *       -o a64_guest_war3_wide
 *   ./a64_guest_war3_wide
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_wide: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define MAP_SIZE    0x02000000u
#define DATA        (OBJECT_BASE + 0x100u)
#define OUT         (OBJECT_BASE + 0x200u)
#define TEST_STACK  (OBJECT_BASE + 0x1000u)
#define HIGH_INDEX  0x01000000u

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
            printf("a64_guest_war3_wide: FAIL: %s\n", message);           \
            return 1;                                                     \
        }                                                                 \
    } while (0)

static void set_u8(uint32_t va, uint8_t value)
{
    *(volatile uint8_t *)(uintptr_t)va = value;
}

static void set_u16(uint32_t va, uint16_t value)
{
    *(volatile uint16_t *)(uintptr_t)va = value;
}

static void set_u32(uint32_t va, uint32_t value)
{
    *(volatile uint32_t *)(uintptr_t)va = value;
}

static uint32_t get_u32(uint32_t va)
{
    return *(volatile uint32_t *)(uintptr_t)va;
}

static void init_stream(uint32_t pointer, uint32_t index)
{
    set_u32(OBJECT_BASE + 0x8u, pointer);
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
    /* [esp] is the guest return slot; [esp+4] becomes [ebp+8]. */
    set_u32(TEST_STACK, RETURN_SLOT);
    set_u32(TEST_STACK + 4u, arg);
}

int main(void)
{
    static const uint32_t getbyte_vas[] = {
        0x0040C050u, 0x0040C060u, 0x0040C280u
    };
    static const uint32_t dword_vas[] = {
        0x0040C290u, 0x0040C2E0u
    };
    static const uint32_t word_vas[] = {
        0x0040C2F0u, 0x0040C310u
    };
    static const uint32_t all_vas[] = {
        0x0040C050u, 0x0040C060u, 0x0040C070u, 0x0040C240u,
        0x0040C280u, 0x0040C290u, 0x0040C2E0u, 0x0040C2F0u,
        0x0040C310u, 0x004146B0u, 0x004146D0u
    };

    void *page = mmap((void *)(uintptr_t)OBJECT_BASE, MAP_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (page == MAP_FAILED) {
        printf("a64_guest_war3_wide: unavailable (fixed mmap failed)\n");
        return 2;
    }

    CHECK(wc3_a64_slice_install() == 0, "the generated table installed");
    for (size_t i = 0; i < sizeof all_vas / sizeof all_vas[0]; ++i) {
        CHECK(wc3_a64_dispatch_contains(all_vas[i]) == 1,
              "contains() sees every generated function");
    }
    CHECK(wc3_a64_dispatch_contains(0x00401000u) == 0,
          "contains() rejects an unknown target");

    CPU cpu;
    Wc3A64Context *ctx = wc3_a64_context_for(&cpu);
    CHECK(ctx != NULL, "the per-host-thread context exists");
    CHECK(ctx->cpu == &cpu, "the context is bound to the dispatching CPU");
    CHECK(wc3_a64_context_for(&cpu) == ctx,
          "a host thread reuses one context");
    CHECK(wc3_a64_dispatch_step(NULL, 0x0040C050u) == -1,
          "a null dispatching CPU is fatal");
    CHECK(wc3_a64_dispatch_step(&cpu, 0x00401000u) == 0,
          "an unregistered target falls back to the interpreter");

    /* The three identical getbyte leaves must preserve the upper 24 bits of
     * eax: the x86 body loads eax from [this+0x10] and overwrites only al. */
    for (size_t i = 0; i < sizeof getbyte_vas / sizeof getbyte_vas[0]; ++i) {
        init_stream(DATA, 0u);
        set_u8(DATA, 0x7Eu);
        init_cpu(&cpu, 0u);
        CHECK(wc3_a64_dispatch_step(&cpu, getbyte_vas[i]) == 1,
              "the product hook handles a getbyte leaf");
        CHECK(cpu.eax == 0x7Eu, "getbyte returns the stream byte");
        CHECK(cpu.ecx == OBJECT_BASE, "getbyte preserves ecx");
        CHECK(cpu.esp == TEST_STACK + 4u, "getbyte ret pops one slot");
        CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 1u,
              "getbyte advances the stream pointer once");
        CHECK(get_u32(OBJECT_BASE + 0x10u) == 0u,
              "getbyte leaves the stream index alone");

        init_stream(DATA, HIGH_INDEX);
        set_u8(DATA + HIGH_INDEX, 0xA5u);
        init_cpu(&cpu, 0u);
        CHECK(wc3_a64_dispatch_step(&cpu, getbyte_vas[i]) == 1,
              "the product hook handles a high-index getbyte leaf");
        CHECK(cpu.eax == (HIGH_INDEX | 0xA5u),
              "getbyte preserves eax[31:8] from the stream index");
        CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 1u,
              "the high index is not added to the stream pointer");
    }

    /* Frame leaf: eax is the 32-bit sum of the two fields, the argument is
     * added to the stream pointer, and stdcall ret 4 pops slot and argument. */
    init_stream(DATA, 0x10u);
    init_cpu(&cpu, 0x20u);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C070u) == 1,
          "the product hook handles the frame leaf");
    CHECK(cpu.eax == DATA + 0x10u, "the frame leaf returns field+pointer");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 0x20u,
          "the frame leaf adds the argument to the stream pointer");
    CHECK(cpu.esp == TEST_STACK + 8u, "ret 4 pops slot and argument");
    CHECK(cpu.ebx == SENTINEL_EBX, "the frame leaf preserves ebx");
    CHECK(cpu.ebp == SENTINEL_EBP, "the frame leaf preserves ebp");
    CHECK(cpu.esi == SENTINEL_ESI, "the frame leaf preserves esi");
    CHECK(cpu.edi == SENTINEL_EDI, "the frame leaf preserves edi");

    /* Two identical dword loads. */
    for (size_t i = 0; i < sizeof dword_vas / sizeof dword_vas[0]; ++i) {
        init_stream(DATA, 4u);
        set_u32(DATA + 4u, 0xDEADBEEFu);
        init_cpu(&cpu, 0u);
        CHECK(wc3_a64_dispatch_step(&cpu, dword_vas[i]) == 1,
              "the product hook handles a dword load");
        CHECK(cpu.eax == 0xDEADBEEFu, "the dword load returns four bytes");
        CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 4u,
              "the dword load advances the stream pointer by four");
        CHECK(get_u32(OBJECT_BASE + 0x10u) == 4u,
              "the dword load leaves the stream index alone");
        CHECK(cpu.esp == TEST_STACK + 4u, "the dword load ret pops one slot");
    }

    /* Two identical zero-extending word loads. */
    for (size_t i = 0; i < sizeof word_vas / sizeof word_vas[0]; ++i) {
        init_stream(DATA, 2u);
        set_u16(DATA + 2u, 0xBEEFu);
        init_cpu(&cpu, 0u);
        CHECK(wc3_a64_dispatch_step(&cpu, word_vas[i]) == 1,
              "the product hook handles a word load");
        CHECK(cpu.eax == 0xBEEFu, "the word load zero-extends");
        CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 2u,
              "the word load advances the stream pointer by two");
        CHECK(get_u32(OBJECT_BASE + 0x10u) == 2u,
              "the word load leaves the stream index alone");
        CHECK(cpu.esp == TEST_STACK + 4u, "the word load ret pops one slot");
    }

    /* The caller with the conditional second-byte path is in this table too. */
    init_stream(DATA, 0u);
    set_u8(DATA, 0x05u);
    set_u32(OUT, 0xDEADBEEFu);
    init_cpu(&cpu, 0u);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C240u) == 1,
          "the product hook handles the one-byte caller");
    CHECK(cpu.eax == 6u, "one-byte path returns (first & 0x3f) + 1");
    CHECK(cpu.esp == TEST_STACK + 8u, "the caller ret 4 pops slot and arg");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 1u,
          "the caller advanced the stream pointer once");
    CHECK(get_u32(OUT) == 0xDEADBEEFu, "a null argument does not store");

    init_stream(DATA, 0u);
    set_u8(DATA, 0xC5u);
    set_u8(DATA + 1u, 0x02u);
    set_u32(OUT, 0xDEADBEEFu);
    init_cpu(&cpu, OUT);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x0040C240u) == 1,
          "the product hook handles the two-byte caller");
    CHECK(cpu.eax == 0x206u, "two-byte path combines the second byte");
    CHECK(cpu.esp == TEST_STACK + 8u, "the caller ret 4 pops slot and arg");
    CHECK(get_u32(OBJECT_BASE + 0x8u) == DATA + 2u,
          "the caller advanced the stream pointer twice");
    CHECK(get_u32(OUT) == 1u, "the caller stores first >> 7");

    /* The pair is in a different image region of the same table.  The zero
     * path takes the early ret; the call path pushes the real 0x4146DC return
     * VA, enters the leaf through the table and increments [eax+4]. */
    set_u32(OBJECT_BASE + 4u, 0x10u);
    init_cpu(&cpu, 0u);
    cpu.ecx = 0u;
    set_u32(TEST_STACK - 4u, 0xCCCCCCCCu);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x004146D0u) == 1,
          "the product hook handles the pair zero path");
    CHECK(cpu.eax == 0u, "pair zero path returns eax = 0");
    CHECK(cpu.esp == TEST_STACK + 4u, "pair zero path ret pops one slot");
    CHECK(get_u32(OBJECT_BASE + 4u) == 0x10u,
          "pair zero path leaves the object alone");

    set_u32(OBJECT_BASE + 4u, 0x10u);
    init_cpu(&cpu, 0u);
    set_u32(TEST_STACK - 4u, 0xCCCCCCCCu);
    CHECK(wc3_a64_dispatch_step(&cpu, 0x004146D0u) == 1,
          "the product hook handles the pair call path");
    CHECK(cpu.eax == OBJECT_BASE, "pair call path returns the ecx passthrough");
    CHECK(get_u32(OBJECT_BASE + 4u) == 0x11u,
          "pair call path increments [eax+4]");
    CHECK(get_u32(TEST_STACK - 4u) == 0x004146DCu,
          "pair call path pushes the real return VA");
    CHECK(cpu.esp == TEST_STACK + 4u,
          "pair call path returns to the caller esp");

    printf("a64_guest_war3_wide: ok "
           "(generated 11-function integer closure through the product table)\n");
    return 0;
}

#endif

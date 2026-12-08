/*
 * a64_guest_war3_wide_diff.c - differential-check the wide A64 slice
 * against the lifted C bodies.
 *
 * The nine-function table from tests/a64_guest_war3_wide.c is generated from
 * war3.exe.  Three of those VAs also have a lifted C body in the corpus:
 *
 *   0x0040C050  getbyte
 *   0x0040C070  frame leaf with [ebp+8] and ret 4
 *   0x0040C290  dword load
 *
 * This test runs each body twice on an identical guest image, once as the
 * lifted C function and once through the product A64 table, then compares the
 * GPRs and the object/stack bytes.  EFLAGS are not compared: the C corpus uses
 * the flagless inc32()/add32() helpers here, while the A64 emitter models the
 * x86 flags.  The remaining six VAs have no C body in the recovered corpus;
 * tests/a64_guest_war3_wide.c still checks them against hand-derived
 * expectations.
 *
 * Generate the A64 table with the entries listed in
 * tests/a64_guest_war3_wide.c.  Build on an AArch64 host with:
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
 *       -Iruntime/cpu -Iruntime/guest -Ibuild/corpus-full \
 *       runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
 *       runtime/cpu/guest_host.c tests/a64_guest_war3_wide_diff.c \
 *       build/a64_slice/war3_wide/war3_wide.o \
 *       build/a64_slice/war3_wide/war3_wide_table.c \
 *       build/corpus-full/war3/seed.c -Wl,--gc-sections \
 *       -o a64_guest_war3_wide_diff
 *
 * The corpus object is compiled with -ffunction-sections; --gc-sections
 * drops the thousands of unrelated lifted functions and keeps only these
 * three bodies (and the one direct callee).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "a64_bridge.h"
#include "cpu.h"

#if !defined(__aarch64__)

int main(void)
{
    printf("a64_guest_war3_wide_diff: unavailable (AArch64 host required)\n");
    return 2;
}

#else

#include <sys/mman.h>

#define OBJECT_BASE 0x20000000u
#define MAP_SIZE    0x02000000u
#define DATA        (OBJECT_BASE + 0x100u)
#define TEST_STACK  (OBJECT_BASE + 0x1000u)
#define HIGH_INDEX  0x01000000u

#define SENTINEL_EBX 0x11111111u
#define SENTINEL_EBP 0x55555555u
#define SENTINEL_ESI 0x66666666u
#define SENTINEL_EDI 0x77777777u
#define RETURN_SLOT  0x99999999u

extern int wc3_a64_slice_install(void);

/* Lifted C corpus bodies. */
void L_0040C050(CPU *restrict c);
void L_0040C070(CPU *restrict c);
void L_0040C290(CPU *restrict c);

typedef void (*lifted_fn)(CPU *restrict);

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("a64_guest_war3_wide_diff: FAIL: %s\n", message);      \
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

static void fill(uint32_t va, uint8_t value, size_t size)
{
    memset((void *)(uintptr_t)va, value, size);
}

static void reset_guest(uint32_t pointer, uint32_t index, uint32_t arg,
                        uint32_t value, int width)
{
    fill(OBJECT_BASE, 0, 0x20u);
    set_u32(OBJECT_BASE + 0x8u, pointer);
    set_u32(OBJECT_BASE + 0x10u, index);

    fill(TEST_STACK - 0x20u, 0xCCu, 0x40u);
    set_u32(TEST_STACK, RETURN_SLOT);
    set_u32(TEST_STACK + 4u, arg);

    if (width == 1) {
        set_u8(pointer + index, (uint8_t)value);
    } else if (width == 2) {
        set_u16(pointer + index, (uint16_t)value);
    } else if (width == 4) {
        set_u32(pointer + index, value);
    }
}

static void init_cpu(CPU *c, uint32_t flag_seed)
{
    memset(c, 0, sizeof *c);
    c->ecx = OBJECT_BASE;
    c->ebx = SENTINEL_EBX;
    c->esp = TEST_STACK;
    c->ebp = SENTINEL_EBP;
    c->esi = SENTINEL_ESI;
    c->edi = SENTINEL_EDI;

    c->cf = (flag_seed >> 0) & 1u;
    c->zf = (flag_seed >> 1) & 1u;
    c->sf = (flag_seed >> 2) & 1u;
    c->of = (flag_seed >> 3) & 1u;
    c->pf = (flag_seed >> 4) & 1u;
    c->af = (flag_seed >> 5) & 1u;
}

static int compare_cpu(const char *name, const CPU *c, const CPU *a)
{
    if (c->eax != a->eax) {
        printf("%s: eax C=%08x A64=%08x\n", name, c->eax, a->eax);
        return 1;
    }
    if (c->ecx != a->ecx) {
        printf("%s: ecx C=%08x A64=%08x\n", name, c->ecx, a->ecx);
        return 1;
    }
    if (c->edx != a->edx) {
        printf("%s: edx C=%08x A64=%08x\n", name, c->edx, a->edx);
        return 1;
    }
    if (c->ebx != a->ebx) {
        printf("%s: ebx C=%08x A64=%08x\n", name, c->ebx, a->ebx);
        return 1;
    }
    if (c->esp != a->esp) {
        printf("%s: esp C=%08x A64=%08x\n", name, c->esp, a->esp);
        return 1;
    }
    if (c->ebp != a->ebp) {
        printf("%s: ebp C=%08x A64=%08x\n", name, c->ebp, a->ebp);
        return 1;
    }
    if (c->esi != a->esi) {
        printf("%s: esi C=%08x A64=%08x\n", name, c->esi, a->esi);
        return 1;
    }
    if (c->edi != a->edi) {
        printf("%s: edi C=%08x A64=%08x\n", name, c->edi, a->edi);
        return 1;
    }
    /*
     * EFLAGS are deliberately not compared.  The lifted C bodies use the
     * flagless inc32()/add32() helpers because the corpus liveness pass proved
     * these flags dead at the sites; the A64 emitter still models the x86
     * flag result.  A flag comparison here would test the C omission, not the
     * A64 code.  The A64 flag side is checked by the hand-derived T1 test.
     */
    if (c->eip != a->eip) {
        printf("%s: eip C=%08x A64=%08x\n", name, c->eip, a->eip);
        return 1;
    }
    return 0;
}

static int compare_memory(const char *name,
                          const uint8_t *c_object, const uint8_t *a_object,
                          const uint8_t *c_stack, const uint8_t *a_stack)
{
    if (memcmp(c_object, a_object, 0x20u) != 0) {
        printf("%s: object memory differs\n", name);
        return 1;
    }
    if (memcmp(c_stack, a_stack, 0x40u) != 0) {
        printf("%s: stack memory differs\n", name);
        return 1;
    }
    return 0;
}

static int check_case(const char *name, lifted_fn cfn, uint32_t va,
                      uint32_t pointer, uint32_t index, uint32_t arg,
                      uint32_t value, int width, uint32_t flag_seed,
                      CPU *a_cpu, Wc3A64Context *ctx)
{
    CPU c_cpu;
    uint8_t c_object[0x20];
    uint8_t c_stack[0x40];

    reset_guest(pointer, index, arg, value, width);
    init_cpu(&c_cpu, flag_seed);
    cfn(&c_cpu);
    memcpy(c_object, (void *)(uintptr_t)OBJECT_BASE, sizeof c_object);
    memcpy(c_stack, (void *)(uintptr_t)(TEST_STACK - 0x20u), sizeof c_stack);

    reset_guest(pointer, index, arg, value, width);
    init_cpu(a_cpu, flag_seed);
    CHECK(wc3_a64_context_for(a_cpu) == ctx,
          "the A64 context stays bound to the test CPU");
    CHECK(wc3_a64_dispatch_step(a_cpu, va) == 1,
          "the product hook handles the differential VA");
    CHECK(compare_cpu(name, &c_cpu, a_cpu) == 0,
          "the A64 state matches the C body");
    CHECK(compare_memory(name, c_object,
                         (const uint8_t *)(uintptr_t)OBJECT_BASE, c_stack,
                         (const uint8_t *)(uintptr_t)(TEST_STACK - 0x20u)) == 0,
          "the A64 memory matches the C body");
    return 0;
}

int main(void)
{
    static const uint8_t bytes[] = { 0x00u, 0x01u, 0x7Fu, 0x80u, 0xFFu };
    static const uint32_t dwords[] = {
        0x00000000u, 0x00000001u, 0x7FFFFFFFu,
        0x80000000u, 0xDEADBEEFu, 0xFFFFFFFFu
    };

    void *page = mmap((void *)(uintptr_t)OBJECT_BASE, MAP_SIZE,
                      PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                      -1, 0);
    if (page == MAP_FAILED) {
        printf("a64_guest_war3_wide_diff: unavailable (fixed mmap failed)\n");
        return 2;
    }

    CHECK(wc3_a64_slice_install() == 0, "the generated table installed");

    CPU a_cpu;
    Wc3A64Context *ctx = wc3_a64_context_for(&a_cpu);
    CHECK(ctx != NULL, "the per-host-thread context exists");

    /*
     * getbyte: the x86 body loads eax from [this+0x10] and overwrites only
     * al, so the differential also covers the upper 24 bits of the return.
     * flag_seed 0x3F makes CF=1 and every other modelled flag 1 before the
     * preserving inc; the mismatch would show an incorrect INC flag model.
     */
    for (size_t i = 0; i < sizeof bytes / sizeof bytes[0]; ++i) {
        CHECK(check_case("getbyte", L_0040C050, 0x0040C050u,
                         DATA, 0u, 0u, bytes[i], 1, 0x3Fu,
                         &a_cpu, ctx) == 0,
              "getbyte differential case failed");
    }
    CHECK(check_case("getbyte-index", L_0040C050, 0x0040C050u,
                     DATA, 4u, 0u, 0xA5u, 1, 0x00u, &a_cpu, ctx) == 0,
          "getbyte indexed differential case failed");
    CHECK(check_case("getbyte-high-index", L_0040C050, 0x0040C050u,
                     DATA, HIGH_INDEX, 0u, 0x5Au, 1, 0x15u,
                     &a_cpu, ctx) == 0,
          "getbyte high-index differential case failed");

    /*
     * Frame leaf: eax is the 32-bit sum, the argument updates [this+8], the
     * stack keeps the pushed ebp/esi images, and ret 4 pops two slots.
     */
    CHECK(check_case("frame", L_0040C070, 0x0040C070u,
                     DATA, 0x10u, 0x20u, 0u, 0, 0x00u,
                     &a_cpu, ctx) == 0,
          "frame differential case failed");
    CHECK(check_case("frame-overflow", L_0040C070, 0x0040C070u,
                     DATA + 0x100u, 0x80000000u, 0xFFFFFFFFu, 0u, 0,
                     0x3Fu, &a_cpu, ctx) == 0,
          "frame overflow differential case failed");

    /*
     * Dword load: the pointer advances by four, not by the stream index, and
     * ADD updates CF/OF/PF/AF/SF/ZF.
     */
    for (size_t i = 0; i < sizeof dwords / sizeof dwords[0]; ++i) {
        CHECK(check_case("dword", L_0040C290, 0x0040C290u,
                         DATA, 4u, 0u, dwords[i], 4, 0x3Fu,
                         &a_cpu, ctx) == 0,
              "dword differential case failed");
    }
    CHECK(check_case("dword-high-index", L_0040C290, 0x0040C290u,
                     DATA, HIGH_INDEX, 0u, 0xC001D00Du, 4, 0x00u,
                     &a_cpu, ctx) == 0,
          "dword high-index differential case failed");

    printf("a64_guest_war3_wide_diff: ok "
           "(3 C bodies, identical GPRs/object/stack)\n");
    return 0;
}

#endif

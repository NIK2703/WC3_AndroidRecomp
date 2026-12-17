/*
 * msvcr80_sort_test.c - T0 contract test for the MSVCR80 qsort slice.
 *
 * The fake dispatcher reads the cdecl frame that qsort builds on the guest
 * stack and compares the records the way the game's comparator does.  The test
 * checks the comparison sequence, element movement for a wider record,
 * argument rejection, that the per-call scratch block is released, and - for
 * W1b - that the gated merge emits exactly the array the insertion loop
 * emits: on fixed grids, on run boundaries and on a randomised differential
 * sweep.  The second width-4 comparator stays out of the merge by gate, and
 * the test pins that too.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "direct_call.h"
#include "hle_bridge.h"
#include "sort_hle.h"

#define MAX_ROWS 4u
#define GUEST_BASE 0x20000u
#define GUEST_SIZE 0x20000u
#define ARRAY_ADDR (GUEST_BASE + 0x2000u)
#define RECORD_ADDR (GUEST_BASE + 0x8000u)
#define SCRATCH_ADDR (GUEST_BASE + 0x10000u)
#define STACK_TOP (GUEST_BASE + 0x1C000u)
/* CMP_VA and CMP_FALLBACK_VA stand for "some other comparator": they are not
 * in sort_hle.c's verified table, so they sort with the insertion loop.
 * CMP_GAME_VA is the real address of the hot comparator, which IS in the
 * table; CMP_PRED_VA is the real address of the binary's other width-4
 * comparator (0x6F18AF80, a normalised predicate), which must stay out of it
 * - see the divergence comment in sort_hle.c and the gate test in main(). */
#define CMP_VA 0x12345678u
#define CMP_FALLBACK_VA 0x12345679u
#define CMP_GAME_VA 0x6F18AFA0u
#define CMP_PRED_VA 0x6F18AF80u

typedef struct Row {
    const char *dll;
    const char *name;
    void (*impl)(CPU *c);
} Row;

static Row g_rows[MAX_ROWS];
static unsigned g_row_count;
static uint32_t g_args[8];
_Alignas(16) static uint8_t g_mem[GUEST_SIZE];
uintptr_t g_guest_host_base = (uintptr_t)g_mem - GUEST_BASE;
static int g_failures;
static unsigned g_dispatch_count;
static unsigned g_resolved_count;
static unsigned g_fallback_count;
static unsigned g_free_count;
static unsigned g_copy_count;
static unsigned g_move_count;
static unsigned g_frame_ok_calls;
static unsigned g_bad_frame;
static uint32_t g_scratch_next = SCRATCH_ADDR;
/* Largest block the stub hands out.  The tests lower it to force the
 * insertion fallback without touching the production limit. */
static uint32_t g_alloc_max = 0x3000u;
/* Every block carries a guard tail; a sort that writes past the block it
 * asked for is otherwise invisible, because the overrun lands in the arena. */
#define GUARD_BYTES 64u
#define GUARD_FILL 0xA5u
static uint32_t g_alloc_addr;
static uint32_t g_alloc_size;
static unsigned g_guard_hits;
static unsigned g_cmps_merge;
static unsigned g_cmps_insert;
static unsigned g_n_merge;

static void *guest_ptr(uint32_t addr, uint32_t size)
{
    if (addr < GUEST_BASE) return NULL;
    const uint32_t off = addr - GUEST_BASE;
    if (off > GUEST_SIZE || size > GUEST_SIZE - off) return NULL;
    return g_mem + off;
}

int wc3_legacy_guest_ok(uint32_t addr, uint32_t size)
{
    if (addr == STACK_TOP - 12u && size == 12u) g_frame_ok_calls++;
    return guest_ptr(addr, size) != NULL;
}

/* Production target modules call wc3_guest_ok_fast() inline.  This host
 * fixture does not link guest_memory.c; keep the page map unbuilt so the
 * inline fast path always defers to this out-of-line scan over the same
 * fixture range validator. */
typedef struct { uint32_t lo, hi; } Wc3GuestArenaStub;
uint8_t wc3_guest_page_map[1u << 20];
int wc3_guest_page_map_ready = 0;
const Wc3GuestArenaStub wc3_guest_arenas[1] = { { 0u, 0u } };
const unsigned wc3_guest_arena_count = 0u;

int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    return wc3_legacy_guest_ok(addr, size);
}

uint32_t wc3_legacy_rd32g(uint32_t addr)
{
    uint32_t value = 0;
    const void *p = guest_ptr(addr, 4);
    if (p) memcpy(&value, p, 4);
    return value;
}

void wc3_legacy_wr32g(uint32_t addr, uint32_t value)
{
    void *p = guest_ptr(addr, 4);
    if (p) memcpy(p, &value, 4);
}

uint32_t wc3_legacy_arg32(const CPU *cpu, unsigned index)
{
    (void)cpu;
    return index < sizeof g_args / sizeof g_args[0] ? g_args[index] : 0u;
}

uint32_t wc3_legacy_guest_alloc0(uint32_t size)
{
    if (!size || size > g_alloc_max) return 0;
    const uint32_t p = g_scratch_next;
    if (p < SCRATCH_ADDR || size + GUARD_BYTES > 0x1C000u + GUEST_BASE - p)
        return 0;
    g_scratch_next += (size + GUARD_BYTES + 7u) & ~7u;
    memset(guest_ptr(p, size), 0, size);
    memset(guest_ptr(p + size, GUARD_BYTES), GUARD_FILL, GUARD_BYTES);
    g_alloc_addr = p;
    g_alloc_size = size;
    return p;
}

void wc3_legacy_guest_free(uint32_t addr)
{
    (void)addr;
    g_free_count++;
    if (addr == g_alloc_addr) {
        const uint8_t *tail = guest_ptr(addr + g_alloc_size, GUARD_BYTES);
        for (unsigned i = 0; i < GUARD_BYTES; i++)
            if (tail[i] != GUARD_FILL) {
                g_guard_hits++;
                break;
            }
    }
    /* One block is live per sort call, so a LIFO reset keeps the arena flat. */
    g_scratch_next = SCRATCH_ADDR;
}

void wc3_legacy_guest_copy(uint32_t dst, uint32_t src, uint32_t size)
{
    g_copy_count++;
    void *d = guest_ptr(dst, size);
    const void *s = guest_ptr(src, size);
    if (d && s) memmove(d, s, size);
}

void wc3_legacy_guest_move(uint32_t dst, uint32_t src, uint32_t size)
{
    g_move_count++;
    void *d = guest_ptr(dst, size);
    const void *s = guest_ptr(src, size);
    if (d && s) memmove(d, s, size);
}

static void fake_compare_body(CPU *c)
{
    if (wc3_legacy_rd32g(c->esp) != 0x7EFFFFF1u) g_bad_frame++;
    const uint32_t first = wc3_legacy_rd32g(c->esp + 4u);
    const uint32_t second = wc3_legacy_rd32g(c->esp + 8u);
    if (!wc3_legacy_guest_ok(first, 4) ||
        !wc3_legacy_guest_ok(second, 4)) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    const int32_t a = (int32_t)wc3_legacy_rd32g(first);
    const int32_t b = (int32_t)wc3_legacy_rd32g(second);
    c->eax = (uint32_t)((a > b) - (a < b));
    g_dispatch_count++;
}

/* The real comparator, 0x6F18AFA0, as the corpus lifts it: the array holds
 * OBJECT POINTERS (width 4), the pointer is dereferenced, [obj+4] is an
 * integer key and [obj+8] is a float depth.  It returns +1 or -1 only:
 *   keys differ          -> +1 when a.key > b.key, else -1
 *   keys equal           -> -1 when a.depth >= b.depth, else +1
 * so two records with the same key AND the same depth get -1 in BOTH
 * directions.  That is not an antisymmetric comparator, and both the
 * insertion loop and the merge have to make the same decision on such twins.
 * The depth branch mirrors `comiss` + `setae`: unordered (a NaN depth) clears
 * CF, so `setae` answers 0 and the comparator returns +1 in both directions,
 * which is why the test writes `a.depth >= b.depth` rather than `<`.  NaN is
 * not exercised - the game stores real depths in [obj+8] - but the stub keeps
 * the exact answer instead of the "obvious" one. */
static void fake_game_compare_body(CPU *c)
{
    if (wc3_legacy_rd32g(c->esp) != 0x7EFFFFF1u) g_bad_frame++;
    const uint32_t arg1 = wc3_legacy_rd32g(c->esp + 4u);
    const uint32_t arg2 = wc3_legacy_rd32g(c->esp + 8u);
    if (!wc3_legacy_guest_ok(arg1, 4) || !wc3_legacy_guest_ok(arg2, 4)) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    const uint32_t a = wc3_legacy_rd32g(arg1);
    const uint32_t b = wc3_legacy_rd32g(arg2);
    if (!wc3_legacy_guest_ok(a, 12) || !wc3_legacy_guest_ok(b, 12)) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    const int32_t ak = (int32_t)wc3_legacy_rd32g(a + 4u);
    const int32_t bk = (int32_t)wc3_legacy_rd32g(b + 4u);
    if (ak != bk) {
        c->eax = ak > bk ? 1u : 0xFFFFFFFFu;
    } else {
        const uint32_t abits = wc3_legacy_rd32g(a + 8u);
        const uint32_t bbits = wc3_legacy_rd32g(b + 8u);
        float af, bf;
        memcpy(&af, &abits, 4);
        memcpy(&bf, &bbits, 4);
        c->eax = af >= bf ? 0xFFFFFFFFu : 1u;   /* NaN -> +1, like setae */
    }
    g_dispatch_count++;
}

/* The second comparator in the binary, 0x6F18AF80, wraps the predicate
 * 0x6F18B420 and normalises it the other way round: +1 when the predicate
 * answers 0, -1 otherwise.  As a comparator that is a boolean test, not an
 * ordering, so it cannot order anything — but it is what the call site at
 * 0x6F18B7BE passes, and the order it produces is whatever the sort does.
 * This stub answers the predicate on the key field, which is enough: the
 * shape (a boolean normalised to +1/-1) is what makes a merge diverge.
 * Modelling it here keeps the third possible tie answer (+1) covered: the
 * first stub answers 0, the game comparator answers -1. */
static void fake_pred_compare_body(CPU *c)
{
    if (wc3_legacy_rd32g(c->esp) != 0x7EFFFFF1u) g_bad_frame++;
    const uint32_t arg1 = wc3_legacy_rd32g(c->esp + 4u);
    const uint32_t arg2 = wc3_legacy_rd32g(c->esp + 8u);
    if (!wc3_legacy_guest_ok(arg1, 4) || !wc3_legacy_guest_ok(arg2, 4)) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    const uint32_t a = wc3_legacy_rd32g(arg1);
    const uint32_t b = wc3_legacy_rd32g(arg2);
    if (!wc3_legacy_guest_ok(a, 8) || !wc3_legacy_guest_ok(b, 8)) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    const int32_t ak = (int32_t)wc3_legacy_rd32g(a + 4u);
    const int32_t bk = (int32_t)wc3_legacy_rd32g(b + 4u);
    c->eax = ak == bk ? 1u : 0xFFFFFFFFu;
    g_dispatch_count++;
}

void dispatch(CPU *c, uint32_t target)
{
    if (target == CMP_GAME_VA) {
        g_fallback_count++;
        fake_game_compare_body(c);
        return;
    }
    if (target == CMP_PRED_VA) {
        g_fallback_count++;
        fake_pred_compare_body(c);
        return;
    }
    if (target != CMP_VA && target != CMP_FALLBACK_VA) {
        g_bad_frame++;
        c->eax = 0;
        return;
    }
    g_fallback_count++;
    fake_compare_body(c);
}

static void fake_compare(CPU *c)
{
    g_resolved_count++;
    fake_compare_body(c);
}

static void fake_game_compare(CPU *c)
{
    g_resolved_count++;
    fake_game_compare_body(c);
}

static void fake_pred_compare(CPU *c)
{
    g_resolved_count++;
    fake_pred_compare_body(c);
}

wc3_lifted_fn wc3_dispatch_resolve(uint32_t target)
{
    if (target == CMP_GAME_VA) return fake_game_compare;
    if (target == CMP_PRED_VA) return fake_pred_compare;
    return target == CMP_VA ? fake_compare : NULL;
}

void wc3_dispatch_resolved(CPU *c, wc3_lifted_fn fn)
{
    if (!fn) {
        g_bad_frame++;
        return;
    }
    fn(c);
}

int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c))
{
    if (!dll || !name || !impl || g_row_count >= MAX_ROWS) return -1;
    g_rows[g_row_count].dll = dll;
    g_rows[g_row_count].name = name;
    g_rows[g_row_count].impl = impl;
    g_row_count++;
    return 0;
}

static void check(int condition, const char *message)
{
    if (!condition) {
        printf("FAIL: %s\n", message);
        g_failures++;
    }
}

static void (*find_impl(const char *name))(CPU *c)
{
    for (unsigned i = 0; i < g_row_count; i++)
        if (strcmp(g_rows[i].name, name) == 0) return g_rows[i].impl;
    return NULL;
}

static void put_bytes(uint32_t addr, const void *data, uint32_t size)
{
    memcpy(guest_ptr(addr, size), data, size);
}

static void get_bytes(uint32_t addr, void *data, uint32_t size)
{
    memcpy(data, guest_ptr(addr, size), size);
}

static uint32_t call_qsort_at(uint32_t base, uint32_t count, uint32_t width,
                              uint32_t compare, uint32_t esp)
{
    void (*impl)(CPU *c) = find_impl("qsort");
    if (!impl) {
        check(0, "missing qsort");
        return 0xFFFFFFFFu;
    }
    memset(g_args, 0, sizeof g_args);
    g_args[0] = base;
    g_args[1] = count;
    g_args[2] = width;
    g_args[3] = compare;
    CPU c;
    memset(&c, 0, sizeof c);
    c.esp = esp;
    impl(&c);
    check(c.esp == esp, "qsort did not restore esp");
    return c.eax;
}

static uint32_t call_qsort(uint32_t base, uint32_t count, uint32_t width,
                           uint32_t compare)
{
    return call_qsort_at(base, count, width, compare, STACK_TOP);
}

/* --- the real call shape: pointer array + 24-byte records -----------------
 * Sort `n` pointers through `compare`, leaving the result in `out`.  The
 * records are rewritten first, because the insertion path may have moved
 * pointers around but never touches the records themselves. */
#define GAME_MAX 256u
static uint32_t g_game_input[GAME_MAX];

static void build_game_input(unsigned n, unsigned nkeys, unsigned ndepths)
{
    for (unsigned i = 0; i < n; i++) {
        uint8_t rec[24];
        const int32_t key = (int32_t)((i * 5u) % nkeys);
        const float depth = (float)((i * 3u) % ndepths);
        uint32_t bits;
        memset(rec, 0, sizeof rec);
        memcpy(&bits, &depth, 4);
        rec[0] = (uint8_t)(i % 6u);              /* tag */
        memcpy(rec + 4u, &key, 4);
        memcpy(rec + 8u, &bits, 4);
        rec[12] = (uint8_t)i;                    /* payload, not compared */
        put_bytes(RECORD_ADDR + i * 24u, rec, sizeof rec);
        g_game_input[i] = RECORD_ADDR + i * 24u;
    }
}

static void sort_game(unsigned n, uint32_t cmp, uint32_t *out,
                      uint32_t alloc_max)
{
    g_alloc_max = alloc_max;   /* 4 forces the insertion fallback */
    put_bytes(ARRAY_ADDR, g_game_input, n * 4u);
    check(call_qsort(ARRAY_ADDR, n, 4, cmp) == 0u, "qsort game comparator");
    get_bytes(ARRAY_ADDR, out, n * 4u);
    g_alloc_max = 0x3000u;
}

/* Deterministic xorshift32: the randomised sweep has to be the same on every
 * host, and rand() is not (MSVC and glibc disagree). */
static uint32_t next_rand(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/* Random records (keys 0..nkeys-1, depth in 0..ndepths-1, tag 0..5) and a
 * random pointer order.  The input order is half of what the two paths must
 * agree on, so it cannot stay the identity. */
static void build_game_input_random(unsigned n, unsigned nkeys,
                                    unsigned ndepths, uint32_t *state)
{
    for (unsigned i = 0; i < n; i++) {
        uint8_t rec[24];
        const int32_t key = (int32_t)(next_rand(state) % nkeys);
        const float depth = (float)(next_rand(state) % ndepths);
        uint32_t bits;
        memset(rec, 0, sizeof rec);
        memcpy(&bits, &depth, 4);
        rec[0] = (uint8_t)(next_rand(state) % 6u);   /* tag */
        memcpy(rec + 4u, &key, 4);
        memcpy(rec + 8u, &bits, 4);
        rec[12] = (uint8_t)i;                        /* payload, not compared */
        put_bytes(RECORD_ADDR + i * 24u, rec, sizeof rec);
        g_game_input[i] = RECORD_ADDR + i * 24u;
    }
    for (unsigned i = n; i > 1u; i--) {              /* Fisher-Yates */
        const unsigned j = next_rand(state) % i;
        const uint32_t t = g_game_input[i - 1u];
        g_game_input[i - 1u] = g_game_input[j];
        g_game_input[j] = t;
    }
}

/* Records with the keys given, all at depth 0, so a comparator that only
 * looks at [obj+4] sees exactly the key sequence. */
static void build_game_keys(const int32_t *keys, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        uint8_t rec[24];
        memset(rec, 0, sizeof rec);
        memcpy(rec + 4u, &keys[i], 4);
        put_bytes(RECORD_ADDR + i * 24u, rec, sizeof rec);
        g_game_input[i] = RECORD_ADDR + i * 24u;
    }
}

static void read_game_keys(const uint32_t *ptrs, unsigned n, int32_t *out)
{
    for (unsigned i = 0; i < n; i++) {
        const uint32_t rec = ptrs[i];
        if (!wc3_legacy_guest_ok(rec + 8u, 4u)) {
            g_bad_frame++;
            out[i] = -1;
            continue;
        }
        out[i] = (int32_t)wc3_legacy_rd32g(rec + 4u);
    }
}

int main(void)
{
    const int installed = msvcr80_sort_install();
    check(installed == 1, "install count");
    check(g_row_count == 1u, "row count");
    check(strcmp(g_rows[0].dll, "MSVCR80.dll") == 0, "DLL name");
    check(find_impl("qsort") != NULL, "qsort row");

    {
        const int32_t input[] = { 5, 1, 4, 2, 3 };
        int32_t output[5];
        const unsigned copies_before = g_copy_count;
        const unsigned moves_before = g_move_count;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 5, 4, CMP_VA) == 0u, "qsort int");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        static const int32_t expected[] = { 1, 2, 3, 4, 5 };
        check(memcmp(output, expected, sizeof expected) == 0,
              "qsort int order");
        check(g_dispatch_count == 9u, "qsort int comparisons");
        check(g_resolved_count == 9u, "qsort int resolved comparator");
        check(g_bad_frame == 0u, "qsort int frame");
        check(g_copy_count == copies_before,
              "qsort int uses direct word moves");
        check(g_move_count == moves_before,
              "qsort int short shifts stay in the word loop");
        check(g_free_count == 1u, "qsort int scratch release");
    }

    {
        /* A comparator that is not a lifted function (for example an HLE
         * thunk) must fall back to dispatch() with the same result. */
        const uint32_t before = g_dispatch_count;
        const uint32_t before_fallback = g_fallback_count;
        const int32_t input[] = { 2, 1 };
        int32_t output[2];
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 2, 4, CMP_FALLBACK_VA) == 0u,
              "qsort fallback");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(output[0] == 1 && output[1] == 2, "qsort fallback order");
        check(g_dispatch_count == before + 1u, "qsort fallback comparisons");
        check(g_fallback_count == before_fallback + 1u,
              "qsort fallback uses dispatch");
        check(g_bad_frame == 0u, "qsort fallback frame");
    }

    {
        typedef struct Item {
            int32_t key;
            int32_t payload;
        } Item;
        const Item input[] = {
            { 3, 0x33 },
            { 1, 0x11 },
            { 2, 0x22 },
        };
        Item output[3];
        const unsigned copies_before = g_copy_count;
        const unsigned moves_before = g_move_count;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 3, sizeof(Item), CMP_VA) == 0u,
              "qsort record");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(output[0].key == 1 && output[0].payload == 0x11,
              "qsort record first");
        check(output[1].key == 2 && output[1].payload == 0x22,
              "qsort record second");
        check(output[2].key == 3 && output[2].payload == 0x33,
              "qsort record third");
        check(g_copy_count > copies_before,
              "qsort record copies the scratch element");
        check(g_move_count > moves_before,
              "qsort record shifts with one block move");
        check(g_free_count == 3u, "qsort record scratch release");
    }

    {
        typedef struct BigItem {
            int32_t key;
            uint8_t payload[548];
        } BigItem;
        BigItem input[2];
        BigItem output[2];
        const unsigned copies_before = g_copy_count;
        const unsigned moves_before = g_move_count;
        memset(input, 0, sizeof input);
        input[0].key = 2;
        input[0].payload[0] = 0x22;
        input[0].payload[547] = 0x02;
        input[1].key = 1;
        input[1].payload[0] = 0x11;
        input[1].payload[547] = 0x01;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 2, sizeof(BigItem), CMP_VA) == 0u,
              "qsort wide record");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(output[0].key == 1 && output[0].payload[0] == 0x11 &&
                  output[0].payload[547] == 0x01,
              "qsort wide record first");
        check(output[1].key == 2 && output[1].payload[0] == 0x22 &&
                  output[1].payload[547] == 0x02,
              "qsort wide record second");
        check(g_copy_count > copies_before,
              "qsort wide record copies the scratch element");
        check(g_move_count > moves_before,
              "qsort wide record shifts with one block move");
        check(g_free_count == 4u, "qsort wide record scratch release");
    }

    {
        const uint32_t before = g_dispatch_count;
        const int32_t input[] = { 7, 6 };
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 1, 4, CMP_VA) == 0u, "qsort count one");
        check(call_qsort(ARRAY_ADDR, 0, 4, CMP_VA) == 0u, "qsort count zero");
        check(g_dispatch_count == before, "qsort short arrays do not compare");
        check(g_free_count == 4u, "qsort short arrays do not allocate");
    }

    {
        const uint32_t before = g_dispatch_count;
        const uint32_t before_free = g_free_count;
        check(call_qsort(ARRAY_ADDR, 2, 0, CMP_VA) == 0u, "qsort width zero");
        check(call_qsort(ARRAY_ADDR, 2, 0xFFFFFFFFu, CMP_VA) == 0u,
              "qsort width overflow");
        check(call_qsort(0, 2, 4, CMP_VA) == 0u, "qsort null base");
        check(call_qsort(GUEST_BASE + GUEST_SIZE - 4u, 2, 4, CMP_VA) == 0u,
              "qsort short array");
        check(call_qsort(ARRAY_ADDR, 0x40000000u, 8, CMP_VA) == 0u,
              "qsort size overflow");
        check(g_dispatch_count == before, "qsort rejected calls do not compare");
        check(g_free_count == before_free,
              "qsort rejected calls do not allocate");
    }

    {
        /* width == 4, unverified comparator, 64 elements: the merge is gated
         * on the comparator, so this is the insertion loop, and its long
         * shifts must take the single overlapping block move rather than one
         * call per element. */
        enum { N = 64 };
        int32_t input[N];
        int32_t output[N];
        const unsigned moves_before = g_move_count;
        for (unsigned i = 0; i < N; i++)
            input[i] = (int32_t)(N - i);
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, N, sizeof(int32_t), CMP_VA) == 0u,
              "qsort long int");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        unsigned bad = 0;
        for (unsigned i = 0; i < N; i++)
            if (output[i] != (int32_t)(i + 1u)) bad++;
        check(bad == 0, "qsort long int order");
        check(g_move_count > moves_before,
              "qsort long int shifts with one block move");
        check(g_alloc_size == sizeof(int32_t),
              "qsort long int never asks for a merge buffer");
    }

    {
        /* A block move must preserve the input order of equal keys, exactly
         * like the old shift-as-you-go loop. */
        typedef struct Item {
            int32_t key;
            int32_t payload;
        } Item;
        const Item input[] = {
            { 3, 0x33 },
            { 1, 0x11a },
            { 2, 0x22 },
            { 1, 0x11b },
        };
        Item output[4];
        const unsigned moves_before = g_move_count;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 4, sizeof(Item), CMP_VA) == 0u,
              "qsort duplicate keys");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(output[0].key == 1 && output[0].payload == 0x11a &&
                  output[1].key == 1 && output[1].payload == 0x11b,
              "qsort duplicate keys keep input order");
        check(output[2].key == 2 && output[2].payload == 0x22 &&
                  output[3].key == 3 && output[3].payload == 0x33,
              "qsort duplicate keys order");
        check(g_move_count > moves_before,
              "qsort duplicate keys shift with one block move");
    }

    {
        /* W1b on the verified call shape: 200 pointers, width 4, comparator
         * 0x6F18AFA0.  The merge must emit the insertion array and compare
         * far less; the two counts feed the summary line. */
        enum { N = 200 };
        static uint32_t merged[GAME_MAX];
        static uint32_t inserted[GAME_MAX];
        build_game_input(N, 5u, 3u);

        unsigned before = g_dispatch_count;
        sort_game(N, CMP_GAME_VA, inserted, 4u);       /* insertion only */
        const unsigned cmps_insert = g_dispatch_count - before;

        before = g_dispatch_count;
        sort_game(N, CMP_GAME_VA, merged, 0x3000u);    /* merge */
        const unsigned cmps_merge = g_dispatch_count - before;

        check(memcmp(merged, inserted, N * 4u) == 0,
              "game comparator: merge and insertion emit the same array");
        check(cmps_merge * 3u < cmps_insert,
              "merge compares far less than the insertion loop");
        check(g_alloc_size == ((N + 1u) / 2u) * 4u,
              "verified comparator takes the count/2 buffer");
        check(g_bad_frame == 0u, "merge comparator frames");
        g_cmps_merge = cmps_merge;
        g_cmps_insert = cmps_insert;
        g_n_merge = N;
    }

    {
        /* Run boundaries: every size near a power of two pairs runs of
         * different lengths, which is where an off-by-one in the merge would
         * drop or duplicate an element. */
        static const unsigned sizes[] = { 17, 18, 31, 32, 33, 63, 64, 65,
                                          100, 127 };
        static uint32_t merged[GAME_MAX];
        static uint32_t inserted[GAME_MAX];
        unsigned bad = 0;
        for (unsigned s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
            const unsigned n = sizes[s];
            build_game_input(n, 1u + (s % 4u), 1u + (s % 3u));
            sort_game(n, CMP_GAME_VA, merged, 0x3000u);
            sort_game(n, CMP_GAME_VA, inserted, 4u);
            if (memcmp(merged, inserted, n * 4u) != 0) bad++;
        }
        check(bad == 0, "merge equals insertion at every run boundary");
        check(g_bad_frame == 0u, "boundary sweep comparator frames");
    }

    {
        /* Randomised differential sweep on the verified call shape: the two
         * paths must emit the same permutation for arbitrary input, not only
         * for the fixed grids above.  Twin density is spread deliberately
         * (1..5 keys over 17..256 records, 1..3 depths), because twins are
         * where the comparator stops being antisymmetric and where a stable
         * rule would silently differ.  The game caps the hot call at 10 000
         * elements; GAME_MAX keeps this sweep at 256. */
        static uint32_t merged[GAME_MAX];
        static uint32_t inserted[GAME_MAX];
        uint32_t state = 0x1D2E3F4Au;
        unsigned bad = 0, cases = 0, twins = 0;
        for (unsigned c = 0; c < 240u; c++) {
            const unsigned n = 17u + next_rand(&state) % (GAME_MAX - 16u);
            const unsigned nkeys = 1u + next_rand(&state) % 5u;
            const unsigned ndepths = 1u + next_rand(&state) % 3u;
            build_game_input_random(n, nkeys, ndepths, &state);
            sort_game(n, CMP_GAME_VA, merged, 0x3000u);
            sort_game(n, CMP_GAME_VA, inserted, 4u);
            cases++;
            /* A case with fewer key/depth pairs than records must contain a
             * twin; the count is asserted below so the generator cannot
             * degenerate into inputs that never reach the tie branch. */
            if (nkeys * ndepths < n) twins++;
            if (memcmp(merged, inserted, n * 4u) != 0) bad++;
        }
        check(cases == 240u, "random sweep ran every case");
        check(bad == 0, "random sweep: merge and insertion agree on every input");
        /* 17 records and at most 5*3 = 15 (key, depth) pairs, so every case
         * has at least one twin - the tie branch is always exercised. */
        check(twins == 240u, "random sweep: every case carries equal keys");
        check(g_bad_frame == 0u, "random sweep comparator frames");
    }

    {
        /* The gate itself, and the reason it exists.
         *
         * 0x6F18AF80 is the binary's other width-4 comparator.  It calls the
         * predicate 0x6F18B420 and normalises it to +1/-1: +1 when the
         * predicate answers 0, -1 otherwise.  That cannot order anything, and
         * it is not antisymmetric in the direction the merge needs, so a
         * merge and the insertion loop produce different arrays for the same
         * input - for the key sequence below, insertion emits
         * [2,2,1,1,1,1,0,0,0]
         * while a merge with the same decision rule emits
         * [0,0,2,2,1,1,1,1,0] (computed from the algorithm, not from this
         * build: nine elements never reach a merge).  So the comparator stays
         * out of the table and long arrays it sorts keep the insertion
         * permutation.
         *
         * The next two checks pin that: with the merge buffer available the
         * result equals the forced-insertion run, and the merge buffer is
         * never even requested. */
        static const int32_t keys[9] = { 0, 1, 2, 1, 1, 1, 2, 0, 0 };
        static const int32_t expected[9] = { 2, 2, 1, 1, 1, 1, 0, 0, 0 };
        enum { N = 200 };
        static uint32_t gated[GAME_MAX];
        static uint32_t forced[GAME_MAX];
        int32_t got[9];

        build_game_keys(keys, 9u);
        sort_game(9u, CMP_PRED_VA, forced, 4u);
        read_game_keys(forced, 9u, got);
        check(memcmp(got, expected, sizeof expected) == 0,
              "predicate comparator: insertion emits its own permutation");

        build_game_input(N, 3u, 2u);
        sort_game(N, CMP_PRED_VA, forced, 4u);
        sort_game(N, CMP_PRED_VA, gated, 0x3000u);
        check(memcmp(gated, forced, N * 4u) == 0,
              "unverified comparator keeps the insertion permutation");
        check(g_alloc_size == 4u,
              "unverified comparator never allocates the merge buffer");
        check(g_bad_frame == 0u, "predicate comparator frames");
    }

    check(g_guard_hits == 0u, "no sort wrote past its guest block");

    {
        /* The real call shape, from the lifted corpus: the game sorts the
         * pointer array at 0x6FD5E2C0 (width 4, count capped at 10 000) with
         * comparator 0x6F18AFA0, which reads [*arg+4] as an integer key and
         * [*arg+8] as a float depth and returns +1/-1 only.  Two records
         * with the same key AND the same depth therefore get -1 in BOTH
         * directions: the comparator is not antisymmetric, "the stable
         * order" does not exist, and the merge has to reproduce the
         * insertion loop's decision rather than a notion of stability.
         *
         * The sweep crosses array sizes that split unevenly with duplicate
         * densities from "one key, one depth" (every element a twin) to
         * "seven keys, five depths" (few twins). */
        static const unsigned sizes[] = { 17, 18, 33, 64, 129 };
        static const unsigned key_counts[] = { 1, 2, 3, 7 };
        static const unsigned depth_counts[] = { 1, 2, 5 };
        static uint32_t merged[GAME_MAX];
        static uint32_t inserted[GAME_MAX];
        unsigned bad = 0, cases = 0;

        for (unsigned s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
            for (unsigned k = 0;
                 k < sizeof key_counts / sizeof key_counts[0]; k++) {
                for (unsigned d = 0;
                     d < sizeof depth_counts / sizeof depth_counts[0]; d++) {
                    const unsigned n = sizes[s];
                    build_game_input(n, key_counts[k], depth_counts[d]);
                    sort_game(n, CMP_GAME_VA, merged, 0x3000u);
                    sort_game(n, CMP_GAME_VA, inserted, 4u);
                    if (memcmp(merged, inserted, n * 4u) != 0) bad++;
                    cases++;
                }
            }
        }
        check(bad == 0, "game comparator: merge and insertion agree");
        check(cases == 60u, "game comparator sweep ran every case");

        /* Prove the data really exercises the twin case: every element is a
         * twin here, and insertion puts each arrival in front of the ones
         * already placed, so the output must be the reverse of the input.
         * A merge that keeps the left run on ties ("cmp <= 0") fails this. */
        {
            enum { N = 200 };
            static uint32_t input[N];
            static uint32_t reversed[N];
            build_game_input(N, 1u, 1u);
            memcpy(input, g_game_input, sizeof input);
            sort_game(N, CMP_GAME_VA, reversed, 4u);
            unsigned bad_rev = 0;
            for (unsigned i = 0; i < N; i++)
                if (reversed[i] != input[N - 1u - i]) bad_rev++;
            check(bad_rev == 0,
                  "twin-only input: insertion emits the reverse of the input");
            sort_game(N, CMP_GAME_VA, merged, 0x3000u);
            check(memcmp(merged, reversed, N * 4u) == 0,
                  "twin-only input: merge matches that reversal");
        }
        check(g_bad_frame == 0u, "game comparator frames");
    }

    {
        /* The comparator frame address is established once per sort call:
         * every comparison in this call reuses the accepted frame. */
        const int32_t input[] = { 5, 1, 4, 2, 3 };
        const int32_t expected[] = { 1, 2, 3, 4, 5 };
        int32_t output[5];
        const unsigned frame_ok_before = g_frame_ok_calls;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort(ARRAY_ADDR, 5, 4, CMP_VA) == 0u,
              "qsort frame cache call");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(memcmp(output, expected, sizeof expected) == 0,
              "qsort frame cache order");
        check(g_frame_ok_calls == frame_ok_before + 1u,
              "qsort validates one comparator frame per call");
    }

    {
        /* An unmapped comparator frame is rejected on the first comparison
         * before any comparator runs or either array word moves. */
        const int32_t input[] = { 2, 1 };
        int32_t output[2];
        const unsigned before_dispatch = g_dispatch_count;
        const unsigned before_free = g_free_count;
        const unsigned before_frame = g_frame_ok_calls;
        put_bytes(ARRAY_ADDR, input, sizeof input);
        check(call_qsort_at(ARRAY_ADDR, 2, 4, CMP_VA, GUEST_BASE - 12u) == 0u,
              "qsort rejects unmapped comparator frame");
        get_bytes(ARRAY_ADDR, output, sizeof output);
        check(output[0] == 2 && output[1] == 1,
              "qsort unmapped frame leaves array unchanged");
        check(g_dispatch_count == before_dispatch,
              "qsort unmapped frame runs no comparator");
        check(g_free_count == before_free + 1u,
              "qsort unmapped frame releases scratch");
        check(g_frame_ok_calls == before_frame,
              "qsort unmapped frame never becomes accepted");
    }

    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("msvcr80 sort OK (%d handler; n=%u: merge %u vs insertion %u "
           "comparisons)\n", installed, g_n_merge, g_cmps_merge,
           g_cmps_insert);
    return 0;
}

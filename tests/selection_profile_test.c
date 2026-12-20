/*
 * selection_profile_test.c - T0 tests for the lazy selection profile.
 *
 * The generated WC3_SELECTION_DUAL wrappers run the exact OFF body until a
 * world is ready and commits.  This test drives the state machine with
 * synthetic bodies and controlled guest memory: no _sel before READY, ORIG
 * stays exact and never aborts, SEL only for a solo cap-24/40 world after
 * READY, a rejected/network world stays ORIG, and a new world resets the
 * per-session decision.
 *
 * Guest memory is mapped at low fixed addresses so the hard-coded 1.27.1
 * world pointer 0x6FD687A8 is a valid host pointer, like the real runtime.
 */
#define _GNU_SOURCE
#include "selection_profile.h"
#include "selection.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest_memory.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define TEST_ARENA      0x6FC00000u
#define TEST_ARENA_SIZE 0x00180000u
#define WORLD_PTR_VA    0x6FD687A8u
#define MANAGER_PTR_VA  0x6FD53A48u
#define OWNER_PTR_VA    0x6FD3C82Cu
#define GAME_VA         0x6FD10000u
#define MANAGER_VA      0x6FD18000u
#define NEW_MANAGER_VA  0x6FD1A000u
#define SLOT_VA_BASE    0x6FD20000u
#define SLOT_VA_STRIDE  0x400u
#define STREAM_VA       0x6FD30000u
#define STREAM_DATA_VA  0x6FD31000u
#define OWNER_VA        0x6FD3C000u
#define STACK_TOP       0x6FD7F000u
#define TEB_VA          0x6FD40000u
#define COOKIE_VA       0x6FCE689Cu

#define POOL_INIT_VA 0x6F06A270u
#define POOL_INIT_RET_VA 0x6F157A3Bu
#define BANNED_MANAGER_RECREATE_VA 0x6F053110u
#define BANNED_WORLD_TEARDOWN_VA 0x6F053194u
#define BANNED_MANAGER_TAIL_VA 0x6F05320Eu
#define BANNED_MANAGER_ALLOC_VA 0x6F04EEC0u
#define BANNED_MANAGER_CTOR_VA 0x6F157610u
#define MANAGER_STRIDE_OFF  0x108u
#define MANAGER_STRIDE_SEL  0x2C8u
#define MANAGER_POOL_OFF    0x638u
#define MANAGER_STRIDE_AT   0x638u
#define MANAGER_COUNT_AT    0x63Cu
#define MANAGER_BLOCKS_AT   0x640u
#define MANAGER_BLOCKLIST_AT 0x644u
#define MANAGER_NEXT_AT     0x648u
#define MANAGER_FREELIST_AT 0x64Cu
#define MANAGER_ACTIVE_AT   0x650u
#define MANAGER_TOTAL_AT    0x654u
#define MANAGER_COUNT       0x40u

static int failures;

static void fail(const char *what)
{
    fprintf(stderr, "selection_profile_test: FAIL: %s\n", what);
    failures++;
}

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond))                                                          \
            fail(msg);                                                        \
    } while (0)

static void *map_fixed(uint32_t addr, size_t size)
{
#ifdef _WIN32
    return VirtualAlloc((void *)(uintptr_t)addr, size,
                        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

/* Guest validator stubs: the test arena is the only accepted range. */
uintptr_t g_guest_host_base;
uint8_t wc3_guest_page_map[WC3_GUEST_PAGE_COUNT];
int wc3_guest_page_map_ready;
const Wc3GuestArena wc3_guest_arenas[] = {{TEST_ARENA, TEST_ARENA + TEST_ARENA_SIZE}};
const unsigned wc3_guest_arena_count = 0;

int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    if (size == 0u)
        return addr == TEST_ARENA + TEST_ARENA_SIZE;
    return addr >= TEST_ARENA && size <= TEST_ARENA_SIZE &&
           addr - TEST_ARENA <= TEST_ARENA_SIZE - size;
}

/* Simulate the layout-neutral pool-header initializer L_6F06A270:
 * ecx=pool, entry stack [ret][stride][cap], stdcall ret 8.  It rewrites
 * stride/cap and clears +0x08/+0x0c/+0x10, leaves +0x14/+0x18/+0x1c alone,
 * and must never be replaced by the manager-wide teardown/constructor. */
static int g_pool_calls;
static uint32_t g_pool_last_ret;
static uint32_t g_pool_last_stride;
static uint32_t g_pool_last_cap;
static uint32_t g_pool_last_ecx;
static int g_pool_bad_call;
static int g_pool_wrong_target;
static int g_pool_post_mode; /* 0 normal, 1 no write, 2 move manager,
                                3 dirty +0x14, 4 wrong cap, 5 move owner */

void dispatch(CPU *c, uint32_t target)
{
    uint32_t ecx;

    if (target != POOL_INIT_VA) {
        if (target == BANNED_MANAGER_RECREATE_VA ||
            target == BANNED_WORLD_TEARDOWN_VA ||
            target == BANNED_MANAGER_TAIL_VA ||
            target == BANNED_MANAGER_ALLOC_VA ||
            target == BANNED_MANAGER_CTOR_VA)
            g_pool_wrong_target = 1;
        return;
    }
    if (c == NULL || !wc3_guest_ok_fast(c->esp, 12u)) {
        g_pool_bad_call = 1;
        return;
    }
    g_pool_calls++;
    g_pool_last_ret = rd32(c->esp);
    g_pool_last_stride = rd32(c->esp + 4u);
    g_pool_last_cap = rd32(c->esp + 8u);
    ecx = c->ecx;
    g_pool_last_ecx = ecx;
    if (ecx != MANAGER_VA + MANAGER_POOL_OFF ||
        g_pool_last_ret != POOL_INIT_RET_VA ||
        g_pool_last_stride < 4u || g_pool_last_cap < 1u)
        g_pool_bad_call = 1;

    if (g_pool_post_mode == 0) {
        wr32(ecx, g_pool_last_stride);
        wr32(ecx + 4u, g_pool_last_cap);
        wr32(ecx + 8u, 0u);
        wr32(ecx + 0x0cu, 0u);
        wr32(ecx + 0x10u, 0u);
    } else if (g_pool_post_mode == 1) {
        /* leave the header unchanged */
    } else if (g_pool_post_mode == 2) {
        wr32(MANAGER_PTR_VA, NEW_MANAGER_VA);
    } else if (g_pool_post_mode == 3) {
        wr32(ecx, g_pool_last_stride);
        wr32(ecx + 4u, g_pool_last_cap);
        wr32(ecx + 8u, 0u);
        wr32(ecx + 0x0cu, 0u);
        wr32(ecx + 0x10u, 0u);
        wr32(ecx + 0x14u, 1u);
    } else if (g_pool_post_mode == 4) {
        wr32(ecx, g_pool_last_stride);
        wr32(ecx + 4u, 0x3Fu);
        wr32(ecx + 8u, 0u);
        wr32(ecx + 0x0cu, 0u);
        wr32(ecx + 0x10u, 0u);
    } else if (g_pool_post_mode == 5) {
        wr32(OWNER_PTR_VA, 0u);
    }

    /* Clobber every field the wrapper promises to restore. */
    c->eax = 0xA1A2A3A4u;
    c->ecx = 0xB1B2B3B4u;
    c->edx = 0xC1C2C3C4u;
    c->ebx = 0xD1D2D3D4u;
    c->esp = 0xE1E2E3E4u;
    c->ebp = 0xF1F2F3F4u;
    c->esi = 0x11223344u;
    c->edi = 0x55667788u;
    c->eip = 0x99AABBCCu;
    c->cf = 1u;
    c->zf = 1u;
    c->sf = 1u;
    c->of = 1u;
    c->pf = 1u;
    c->af = 1u;
}

/* wc3_sel_cap() is owned by selection.c in the product; the test controls it
 * directly instead of linking the full ON helper module. */
static uint32_t g_fake_cap = 24u;
uint32_t wc3_sel_cap(void)
{
    return g_fake_cap;
}

static CPU g_cpu;

static void cpu_init(CPU *c)
{
    memset(c, 0, sizeof *c);
    c->esp = STACK_TOP;
    c->fs_base = TEB_VA;
    wr32(TEB_VA, 0x11112222u);
}

static void set_state(uint32_t value)
{
    atomic_store_explicit(&wc3_sel_state, value, memory_order_release);
}

static uint32_t get_state(void)
{
    return atomic_load_explicit(&wc3_sel_state, memory_order_acquire);
}

static void setup_world(void)
{
    uint32_t i;

    memset((void *)(uintptr_t)TEST_ARENA, 0, TEST_ARENA_SIZE);
    wr32(TEB_VA, 0x11112222u);
    wr32(COOKIE_VA, 0x5A5A1234u);
    wr32(WORLD_PTR_VA, GAME_VA);
    /* The selection owner, manager and its layout-dependent embedded pool.
     * Every pool field is zero except the OFF stride and 0x40 capacity. */
    wr32(OWNER_PTR_VA, OWNER_VA);
    wr32(MANAGER_PTR_VA, MANAGER_VA);
    for (i = 0u; i < 8u; ++i)
        wr32(MANAGER_VA + MANAGER_POOL_OFF + i * 4u, 0u);
    wr32(MANAGER_VA + MANAGER_STRIDE_AT, MANAGER_STRIDE_OFF);
    wr32(MANAGER_VA + MANAGER_COUNT_AT, MANAGER_COUNT);
    wr32(NEW_MANAGER_VA + MANAGER_STRIDE_AT, MANAGER_STRIDE_OFF);
    wr32(NEW_MANAGER_VA + MANAGER_COUNT_AT, MANAGER_COUNT);
    g_pool_bad_call = 0;
    g_pool_wrong_target = 0;
    g_pool_post_mode = 0;
    wr32(GAME_VA + 0x2BCu, 0x0Cu);       /* counter == 12 */
    wr32(GAME_VA + 0x54u, 12u);          /* total >= 12 */
    wr16(GAME_VA + 0x28u, 0u);           /* local slot index */
    for (i = 0u; i < 12u; ++i) {
        uint32_t slot = SLOT_VA_BASE + i * SLOT_VA_STRIDE;
        wr32(GAME_VA + 0x58u + i * 4u, slot);
        /* +0x268 is a dword controller (0 human, 1..5 non-human). */
        wr32(slot + 0x268u, i == 0u ? 0u : 1u); /* exactly one human */
        wr32(slot + 0x270u, i == 0u ? 1u : (i & 1u) ? 2u : 0u);
    }
}

static void setup_stream(uint32_t marker, int readable)
{
    memset((void *)(uintptr_t)STREAM_VA, 0, 0x4000);
    wr32(STREAM_VA + 0x04u, STREAM_DATA_VA);
    wr32(STREAM_VA + 0x08u, 0u);
    wr32(STREAM_VA + 0x0Cu, readable ? 0x100u : 0x10u);
    wr32(STREAM_VA + 0x10u, readable ? 0x100u : 0x10u);
    wr32(STREAM_VA + 0x14u, 0u);
    wr32(STREAM_DATA_VA + 0x34u, marker);
}

/* Provider object vtables from the lifted corpus. */
#define VT_LOOP 0x6FBDAB2Cu
#define VT_BNET 0x6FBDAC28u
#define VT_TCPN 0x6FBDACFCu
#define PROVIDER_VA 0x6FD35000u

static void set_provider_vtable(uint32_t vt)
{
    wr32(PROVIDER_VA, vt);
    {
        CPU c;
        cpu_init(&c);
        c.esi = PROVIDER_VA;
        wc3_sel_profile_provider_set(&c);
    }
}

/* Synthetic bodies with the exact generated wrapper protocol. */
static int g_orig_calls;
static int g_sel_calls;

static __attribute__((noinline)) void wc3_sd_orig_TEST(CPU *restrict c)
{
    (void)c;
    g_orig_calls++;
}

static __attribute__((noinline)) void wc3_sd_sel_TEST(CPU *restrict c)
{
    (void)c;
    g_sel_calls++;
}

static void L_TEST(CPU *restrict c)
{
    uint32_t s = atomic_load_explicit(&wc3_sel_state, memory_order_acquire);
    uint32_t p = s & WC3_SD_PROFILE_MASK;

    if (__builtin_expect(p == WC3_SD_ORIG, 1)) {
        wc3_sd_orig_TEST(c);
        return;
    }
    if (__builtin_expect(p == WC3_SD_SEL, 0)) {
        wc3_sd_sel_TEST(c);
        return;
    }
    if (__builtin_expect((s & WC3_SD_READY_BIT) != 0u, 0))
        p = wc3_sel_profile_commit(c);
    if (p == WC3_SD_SEL)
        wc3_sd_sel_TEST(c);
    else
        wc3_sd_orig_TEST(c);
}

static void reset_case(void)
{
    CPU c;

    setup_world();
    setup_stream(0u, 1);
    set_provider_vtable(VT_LOOP);
    cpu_init(&c);
    wc3_sel_profile_session_reset(&c);
    /* session_reset keeps the sticky NET_BIT by design.  Tests that need a
     * fresh process-level state write the word directly. */
    set_state(WC3_SD_PROVISIONAL);
    g_orig_calls = 0;
    g_sel_calls = 0;
}

static void test_boot_and_reset(void)
{
    CPU c;

    cpu_init(&c);
    setenv("WC3_SELECTION_CAP", "24", 1);
    g_fake_cap = 24u;
    wc3_sel_profile_boot_check();
    wc3_sel_profile_boot_check(); /* idempotent latch */
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_PROVISIONAL,
          "boot leaves profile provisional");
    reset_case();

    /* Start a committed SEL world so session_reset really has to tear down
     * the 40-entry structures and rebuild them under OFF. */
    wc3_sel_profile_slots_success();
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "session_reset setup commits SEL");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "session_reset setup has SEL layout");
    set_state(WC3_SD_SEL | WC3_SD_READY_BIT | WC3_SD_NET_BIT);
    wc3_sel_profile_mark_replay();
    wc3_sel_profile_mark_replay(); /* repeated marker skips the store */
    wc3_sel_profile_session_reset(&c);
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_PROVISIONAL,
          "session_reset clears profile bits");
    CHECK((get_state() & WC3_SD_READY_BIT) == 0u,
          "session_reset clears READY_BIT");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u,
          "session_reset keeps sticky NET_BIT");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "session_reset rebuilds structures under OFF layout");
    /* Replay flag is internal; an ORIG commit candidate must see it cleared. */
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    wc3_sel_profile_provider_clear();
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "session_reset clears replay_seen");

    /* Nothing to clear: the fast path keeps the state and sticky NET_BIT. */
    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_NET_BIT);
    {
        uint32_t before = get_state();

        wc3_sel_profile_session_reset(&c);
        CHECK(get_state() == before,
              "session_reset with nothing to clear leaves state unchanged");
    }
}

static void test_ready_and_simple_dispatch(void)
{
    CPU c;
    CPU snap;

    memset(&c, 0x5A, sizeof c);
    c.esp = STACK_TOP;
    c.fs_base = TEB_VA;
    wr32(TEB_VA, 0x11112222u);
    memcpy(&snap, &c, sizeof c);

    /* PROVISIONAL without READY runs the exact ORIG body and does not latch. */
    reset_case();
    L_TEST(&c);
    CHECK(g_orig_calls == 1 && g_sel_calls == 0,
          "PROVISIONAL without READY dispatches ORIG");
    CHECK(get_state() == WC3_SD_PROVISIONAL,
          "PROVISIONAL without READY stays provisional");
    CHECK(memcmp(&c, &snap, sizeof c) == 0, "ORIG dispatch preserves CPU");

    /* READY + valid solo world commits SEL once, later calls stay committed. */
    reset_case();
    wc3_sel_profile_slots_success();
    CHECK((get_state() & WC3_SD_READY_BIT) != 0u, "slots_success sets READY");
    {
        uint32_t state = get_state();

        wc3_sel_profile_slots_success();
        CHECK(get_state() == state,
              "repeated slots_success leaves state unchanged");
    }
    L_TEST(&c);
    CHECK(g_sel_calls == 1 && g_orig_calls == 0,
          "READY + valid solo world dispatches SEL");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_SEL,
          "READY + valid solo world commits SEL");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "SEL commit rebuilds structures under 40 layout");
    L_TEST(&c);
    CHECK(g_sel_calls == 2 && g_orig_calls == 0,
          "committed SEL takes the fast path");
    CHECK(memcmp(&c, &snap, sizeof c) == 0, "SEL dispatch preserves CPU");

    /* Explicit ORIG is sticky for the session and never calls commit. */
    set_state(WC3_SD_ORIG | WC3_SD_READY_BIT);
    L_TEST(&c);
    CHECK(g_orig_calls == 1 && g_sel_calls == 2,
          "committed ORIG dispatches ORIG");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
          "ORIG remains ORIG");
    CHECK(memcmp(&c, &snap, sizeof c) == 0, "ORIG final preserves CPU");

    /* Explicit SEL without READY still dispatches SEL (already committed). */
    set_state(WC3_SD_SEL);
    L_TEST(&c);
    CHECK(g_sel_calls == 3 && g_orig_calls == 1,
          "explicit SEL dispatches SEL");
}

static void test_save_ready(void)
{
    CPU c;

    cpu_init(&c);
    reset_case();
    wc3_sel_profile_save_ready();
    CHECK((get_state() & WC3_SD_READY_BIT) != 0u, "save_ready sets READY");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_PROVISIONAL,
          "save_ready leaves profile provisional");
    {
        uint32_t state = get_state();

        wc3_sel_profile_save_ready();
        CHECK(get_state() == state,
              "repeated save_ready leaves state unchanged");
    }
    /* Save restore publishes READY through L_6F29DFB0 instead of
     * slots_success; the first affected call can still commit SEL. */
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "save_ready + valid solo world commits SEL");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "save_ready commit rebuilds structures under 40 layout");
    wc3_sel_profile_session_reset(&c);
    CHECK((get_state() & WC3_SD_READY_BIT) == 0u,
          "session_reset clears READY set by save_ready");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "save_ready session reset restores OFF layout");
}

static void test_no_sel_before_ready_and_no_abort(void)
{
    CPU c;

    cpu_init(&c);
    reset_case();
    /* cap 24/40 alone never enables ON bodies before READY. */
    L_TEST(&c);
    CHECK(g_orig_calls == 1 && g_sel_calls == 0,
          "cap 24/40 pre-READY stays on exact OFF body");
    CHECK(get_state() == WC3_SD_PROVISIONAL,
          "pre-READY call does not latch a profile");

    /* A network veto after READY is a clean ORIG, not an abort. */
    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT | WC3_SD_NET_BIT);
    L_TEST(&c);
    CHECK(g_orig_calls == 1 && g_sel_calls == 0,
          "network veto runs exact OFF body without abort");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
          "network veto commits ORIG");
    L_TEST(&c);
    CHECK(g_orig_calls == 2 && g_sel_calls == 0,
          "network veto ORIG is sticky");
}

static void check_orig_veto(const char *why)
{
    CPU c;

    cpu_init(&c);
    c.ecx = 0x12345678u;
    if (wc3_sel_profile_commit(&c) != WC3_SD_ORIG ||
        (get_state() & WC3_SD_PROFILE_MASK) != WC3_SD_ORIG) {
        fprintf(stderr, "selection_profile_test: veto case failed: %s\n", why);
        failures++;
    }
}

static void test_commit_veto_matrix(void)
{
    uint32_t i;

    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT | WC3_SD_NET_BIT);
    check_orig_veto("net");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u, "net bit persists");

    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    wc3_sel_profile_mark_replay();
    check_orig_veto("replay");

    reset_case();
    set_provider_vtable(VT_BNET);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("provider BNET");
    reset_case();
    set_provider_vtable(VT_TCPN);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("provider TCPN");
    reset_case();
    set_provider_vtable(0xDEADBEEFu);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("provider UNKNOWN");
    reset_case();
    set_provider_vtable(VT_BNET);
    set_provider_vtable(VT_BNET); /* same kind skips the release store */
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("repeated provider BNET");
    reset_case();
    set_provider_vtable(VT_BNET);
    wc3_sel_profile_provider_clear();
    wc3_sel_profile_provider_clear(); /* already NONE skips the store */
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "repeated provider_clear leaves NONE");

    reset_case();
    wc3_sel_profile_provider_clear();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "NONE provider allows SEL");

    reset_case();
    {
        CPU c;
        cpu_init(&c);
        c.ecx = 0x4C4F4F50u; /* LOOP */
        wc3_sel_profile_provider_request(&c);
        CHECK((get_state() & WC3_SD_NET_BIT) == 0u,
              "LOOP provider_request does not set NET_BIT");
        c.ecx = 0x4E4F4E45u; /* NONE */
        wc3_sel_profile_provider_request(&c);
        CHECK((get_state() & WC3_SD_NET_BIT) == 0u,
              "NONE provider_request does not set NET_BIT");
        c.ecx = 0x424E4554u; /* BNET */
        wc3_sel_profile_provider_request(&c);
        CHECK((get_state() & WC3_SD_NET_BIT) != 0u,
              "BNET provider_request sets NET_BIT");
        {
            uint32_t before = get_state();

            c.ecx = 0x5443504Eu; /* TCPN */
            wc3_sel_profile_provider_request(&c);
            CHECK(get_state() == before,
                  "repeated provider_request after NET_BIT leaves state "
                  "unchanged");
        }
    }

    reset_case();
    wr32(WORLD_PTR_VA, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("null world");
    reset_case();
    wr32(WORLD_PTR_VA, 0x70000000u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("unmapped world");
    reset_case();
    wr32(GAME_VA + 0x2BCu, 0x0Bu);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("counter != 12");
    reset_case();
    wr32(GAME_VA + 0x54u, 11u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("total < 12");
    reset_case();
    wr32(GAME_VA + 0x58u + 3u * 4u, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("null slot");

    reset_case();
    wr32(SLOT_VA_BASE + 5u * SLOT_VA_STRIDE + 0x270u, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "non-local inactive slot does not veto solo map");
    reset_case();
    wr32(SLOT_VA_BASE + 5u * SLOT_VA_STRIDE + 0x270u, 2u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "non-local removed slot does not veto solo map");
    reset_case();
    wr32(SLOT_VA_BASE + 0x270u, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("local active 0");
    reset_case();
    wr32(SLOT_VA_BASE + 0x270u, 2u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("local active 2");
    reset_case();
    wr16(GAME_VA + 0x28u, 12u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("local index 12");
    reset_case();
    wr32(SLOT_VA_BASE + 0x268u, 1u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("local slot state != 0");
    reset_case();
    wr32(SLOT_VA_BASE + 1u * SLOT_VA_STRIDE + 0x268u, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("two humans");
    reset_case();
    wr32(SLOT_VA_BASE + 0x268u, 1u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("zero humans");

    /* Controller is a dword: a zero low byte alone must not make a slot
     * human.  This covers save-restored and externally set controllers such
     * as 0x100, which rd8() used to misclassify. */
    reset_case();
    wr32(SLOT_VA_BASE + 1u * SLOT_VA_STRIDE + 0x268u, 0x100u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "non-human dword with zero low byte does not add a human");
    reset_case();
    wr32(SLOT_VA_BASE + 0x268u, 0x100u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    check_orig_veto("local dword controller 0x100 is not human");

    reset_case();
    for (i = 0u; i < 12u; ++i) {
        uint32_t active = i == 0u ? 1u : (i & 1u) ? 2u : 0u;
        if (rd32(SLOT_VA_BASE + i * SLOT_VA_STRIDE + 0x270u) != active)
            fail("active fixture mismatch");
    }
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "baseline world allows SEL");

    reset_case();
    wr16(GAME_VA + 0x28u, 7u);
    wr32(SLOT_VA_BASE + 7u * SLOT_VA_STRIDE + 0x268u, 0u);
    wr32(SLOT_VA_BASE + 7u * SLOT_VA_STRIDE + 0x270u, 1u);
    wr32(SLOT_VA_BASE + 0x268u, 1u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&g_cpu) == WC3_SD_SEL,
          "non-zero valid local slot allows SEL");
}

static void test_net_protocol(void)
{
    CPU c;
    uint32_t state;

    cpu_init(&c);
    reset_case();
    set_state(WC3_SD_PROVISIONAL);
    CHECK(wc3_sel_profile_net_enter(&c, "socket") == 0,
          "socket with unknown profile is not refused");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u, "socket sets NET_BIT");
    state = get_state();
    CHECK(wc3_sel_profile_net_enter(&c, "send") == 0,
          "socket with PROVISIONAL+NET_BIT is not refused");
    CHECK(wc3_sel_profile_net_enter(&c, "recv") == 0,
          "repeated socket with PROVISIONAL+NET_BIT is not refused");
    CHECK(get_state() == state,
          "repeated socket after NET_BIT leaves state unchanged");
    wc3_sel_profile_slots_success();
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "NET_BIT forces ORIG commit");

    reset_case();
    set_state(WC3_SD_SEL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_net_enter(&c, "send") == 1,
          "socket on committed SEL is refused");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u,
          "refused socket still records NET_BIT");
    state = get_state();
    CHECK(wc3_sel_profile_net_enter(&c, "recv") == 1,
          "repeated socket on committed SEL is refused");
    CHECK(get_state() == state,
          "repeated refused socket leaves state unchanged");

    reset_case();
    set_state(WC3_SD_ORIG | WC3_SD_NET_BIT);
    state = get_state();
    CHECK(wc3_sel_profile_net_enter(&c, "send") == 0,
          "committed ORIG with NET_BIT is not refused");
    CHECK(get_state() == state,
          "ORIG+NET_BIT socket leaves state unchanged");
    reset_case();
    wc3_sel_profile_provider_clear();
}

struct race_ctx {
    int commit_result;
    int net_result;
};

#ifndef _WIN32
static pthread_barrier_t g_race_barrier;

static void *race_commit_thread(void *arg)
{
    struct race_ctx *ctx = arg;

    pthread_barrier_wait(&g_race_barrier);
    ctx->commit_result = (int)wc3_sel_profile_commit(&g_cpu);
    return NULL;
}

static void *race_net_thread(void *arg)
{
    struct race_ctx *ctx = arg;

    pthread_barrier_wait(&g_race_barrier);
    ctx->net_result = wc3_sel_profile_net_enter(NULL, "race");
    return NULL;
}
#endif

static void test_net_commit_race(void)
{
#ifdef _WIN32
    printf("selection_profile_test: race skipped on Windows\n");
#else
    int iter;

    reset_case();
    wc3_sel_profile_provider_clear();
    pthread_barrier_init(&g_race_barrier, NULL, 3);
    for (iter = 0; iter < 2000; ++iter) {
        struct race_ctx ctx = {-1, -1};
        pthread_t ta;
        pthread_t tb;
        uint32_t st;

        set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
        if (pthread_create(&ta, NULL, race_commit_thread, &ctx) != 0 ||
            pthread_create(&tb, NULL, race_net_thread, &ctx) != 0) {
            fail("race thread create failed");
            break;
        }
        pthread_barrier_wait(&g_race_barrier);
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        st = get_state();
        if ((st & WC3_SD_PROFILE_MASK) == WC3_SD_SEL) {
            if (ctx.commit_result != (int)WC3_SD_SEL ||
                ctx.net_result != 1) {
                fprintf(stderr,
                        "selection_profile_test: race iter %d: SEL outcome "
                        "commit=%d net=%d state=%08X\n",
                        iter, ctx.commit_result, ctx.net_result,
                        (unsigned)st);
                failures++;
                break;
            }
        } else if ((st & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG) {
            if (ctx.commit_result != (int)WC3_SD_ORIG ||
                (st & WC3_SD_NET_BIT) == 0u) {
                fprintf(stderr,
                        "selection_profile_test: race iter %d: ORIG without "
                        "NET_BIT commit=%d net=%d state=%08X\n",
                        iter, ctx.commit_result, ctx.net_result,
                        (unsigned)st);
                failures++;
                break;
            }
        } else {
            fprintf(stderr,
                    "selection_profile_test: race iter %d left state=%08X\n",
                    iter, (unsigned)st);
            failures++;
            break;
        }
    }
    pthread_barrier_destroy(&g_race_barrier);
#endif
}

static const uint32_t g_pool_busy_offsets[] = {
    MANAGER_BLOCKS_AT, MANAGER_BLOCKLIST_AT, MANAGER_NEXT_AT,
    MANAGER_FREELIST_AT, MANAGER_ACTIVE_AT, MANAGER_TOTAL_AT
};

static void check_pool_empty(uint32_t manager, const char *msg)
{
    size_t i;

    for (i = 0u; i < sizeof(g_pool_busy_offsets) /
                           sizeof(g_pool_busy_offsets[0]); ++i) {
        if (rd32(manager + g_pool_busy_offsets[i]) != 0u)
            fail(msg);
    }
}

static void test_rebuild_contract(void)
{
    CPU c;
    int before;
    unsigned i;

    cpu_init(&c);
    c.eax = 0x01020304u;
    c.ecx = 0x11121314u;
    c.edx = 0x21222324u;
    c.ebx = 0x31323334u;
    c.ebp = 0x41424344u;
    c.esi = 0x51525354u;
    c.edi = 0x61626364u;
    c.eip = 0x71727374u;
    c.zf = 1u;
    c.cf = 0u;
    reset_case();
    before = g_pool_calls;
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    {
        CPU snap;
        memcpy(&snap, &c, sizeof c);
        CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
              "rebuild: solo commit reaches SEL");
        CHECK(memcmp(&c, &snap, sizeof c) == 0,
              "rebuild: SEL commit preserves CPU state");
    }
    CHECK(g_pool_calls == before + 1,
          "rebuild: SEL commit enters L_6F06A270 once");
    CHECK(g_pool_bad_call == 0,
          "rebuild: pool init call frame/ecx match L_6F06A270 contract");
    CHECK(g_pool_wrong_target == 0,
          "rebuild: never enters manager teardown/constructor");
    CHECK(g_pool_last_ecx == MANAGER_VA + MANAGER_POOL_OFF,
          "rebuild: pool initializer receives manager+0x638 in ecx");
    CHECK(g_pool_last_stride == MANAGER_STRIDE_SEL,
          "rebuild: SEL initializer receives stride 0x2C8");
    CHECK(g_pool_last_cap == MANAGER_COUNT,
          "rebuild: initializer receives capacity 0x40");
    CHECK(g_pool_last_ret == POOL_INIT_RET_VA,
          "rebuild: stdcall return slot is the L_6F157610 call site");
    CHECK(rd32(MANAGER_PTR_VA) == MANAGER_VA,
          "rebuild: the live manager is kept in place");
    CHECK(rd32(OWNER_PTR_VA) == OWNER_VA,
          "rebuild: the selection owner is unchanged");
    CHECK(rd32(MANAGER_VA + MANAGER_STRIDE_AT) == MANAGER_STRIDE_SEL,
          "rebuild: pool header stride becomes 0x2C8");
    CHECK(rd32(MANAGER_VA + MANAGER_COUNT_AT) == MANAGER_COUNT,
          "rebuild: pool header capacity stays 0x40");
    check_pool_empty(MANAGER_VA, "rebuild: pool stays empty after SEL init");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "rebuild: layout published only after header verified");
    CHECK(rd32(TEB_VA) == 0x11112222u,
          "rebuild: fs:[0] is untouched by the pool initializer");

    before = g_pool_calls;
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "rebuild: committed SEL fast path repeats");
    CHECK(g_pool_calls == before,
          "rebuild: matching SEL header needs no guest call");

    {
        CPU snap;
        memcpy(&snap, &c, sizeof c);
        wc3_sel_profile_session_reset(&c);
        CHECK(memcmp(&c, &snap, sizeof c) == 0,
              "rebuild: session reset preserves CPU state");
    }
    CHECK(g_pool_calls == before + 1,
          "rebuild: session reset reinitialises the pool under OFF once");
    CHECK(g_pool_bad_call == 0,
          "rebuild: session reset uses the same L_6F06A270 contract");
    CHECK(g_pool_wrong_target == 0,
          "rebuild: session reset never tears down the manager/world");
    CHECK(g_pool_last_ecx == MANAGER_VA + MANAGER_POOL_OFF,
          "rebuild: session reset passes the same embedded pool");
    CHECK(g_pool_last_stride == MANAGER_STRIDE_OFF,
          "rebuild: session reset passes OFF stride 0x108");
    CHECK(g_pool_last_cap == MANAGER_COUNT,
          "rebuild: session reset passes capacity 0x40");
    CHECK(rd32(MANAGER_PTR_VA) == MANAGER_VA,
          "rebuild: session reset keeps the manager in place");
    CHECK(rd32(MANAGER_VA + MANAGER_STRIDE_AT) == MANAGER_STRIDE_OFF,
          "rebuild: pool header stride returns to 0x108");
    CHECK(rd32(MANAGER_VA + MANAGER_COUNT_AT) == MANAGER_COUNT,
          "rebuild: OFF pool capacity stays 0x40");
    check_pool_empty(MANAGER_VA, "rebuild: pool stays empty after OFF init");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild: session reset publishes OFF after header check");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_PROVISIONAL,
          "rebuild: session reset leaves profile provisional");
    CHECK(rd32(TEB_VA) == 0x11112222u,
          "rebuild: session reset leaves fs:[0] intact");

    /* A manager already gone at session reset means there is nothing built
     * in the old layout: publish OFF without a guest call. */
    reset_case();
    before = g_pool_calls;
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "rebuild: setup SEL before manager disappearance");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "rebuild: setup layout SEL");
    wr32(MANAGER_PTR_VA, 0u);
    before = g_pool_calls;
    wc3_sel_profile_session_reset(&c);
    CHECK(g_pool_calls == before,
          "rebuild: null manager needs no pool call");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild: null manager allows publishing OFF layout");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_PROVISIONAL,
          "rebuild: null manager reset leaves provisional");

    /* Every non-zero pool field blocks the in-place header rewrite: the
     * commit must fall back to ORIG without any guest call or layout change. */
    for (i = 0u; i < sizeof(g_pool_busy_offsets) /
                           sizeof(g_pool_busy_offsets[0]); ++i) {
        reset_case();
        before = g_pool_calls;
        wr32(MANAGER_VA + g_pool_busy_offsets[i],
             g_pool_busy_offsets[i] == MANAGER_FREELIST_AT
                 ? 0x6FD7F000u
                 : 1u);
        set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
        CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
              "rebuild failure: non-empty pool refuses SEL commit");
        CHECK(g_pool_calls == before,
              "rebuild failure: non-empty pool makes no guest call");
        CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
              "rebuild failure: non-empty pool keeps layout OFF");
        CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
              "rebuild failure: non-empty pool latches ORIG");
    }

    /* If returning from SEL to OFF finds live/free pool elements, layout is
     * not published and the session latches ORIG while preserving NET_BIT. */
    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "rebuild: setup SEL before busy-pool OFF reset");
    set_state(WC3_SD_SEL | WC3_SD_READY_BIT | WC3_SD_NET_BIT);
    wr32(MANAGER_VA + MANAGER_FREELIST_AT, 0x6FD7F000u);
    before = g_pool_calls;
    wc3_sel_profile_session_reset(&c);
    CHECK(g_pool_calls == before,
          "rebuild: busy-pool OFF reset issues no guest call");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "rebuild: failed OFF reset does not publish OFF");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
          "rebuild: failed OFF reset latches ORIG");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u,
          "rebuild: failed OFF reset preserves sticky NET_BIT");

    /* Invalid owner/manager at SEL commit fall back to ORIG without a call. */
    reset_case();
    before = g_pool_calls;
    wr32(OWNER_PTR_VA, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "rebuild failure: missing owner falls back to ORIG");
    CHECK(g_pool_calls == before,
          "rebuild failure: no guest call with a null owner");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild failure: missing owner keeps layout OFF");

    reset_case();
    before = g_pool_calls;
    wr32(MANAGER_PTR_VA, 0u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "rebuild failure: missing manager falls back to ORIG");
    CHECK(g_pool_calls == before,
          "rebuild failure: no guest call with a null manager");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild failure: missing manager keeps layout OFF");

    reset_case();
    before = g_pool_calls;
    wr32(MANAGER_PTR_VA, 0x70000000u);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "rebuild failure: unmapped manager falls back to ORIG");
    CHECK(g_pool_calls == before,
          "rebuild failure: no guest call with an unmapped manager");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild failure: unmapped manager keeps layout OFF");

    /* A stack that cannot hold the 12-byte call frame must not run a guest
     * call; the commit falls back to ORIG and leaves the layout OFF. */
    reset_case();
    before = g_pool_calls;
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    c.esp = 0x80u;
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "rebuild failure: shallow stack falls back to ORIG");
    CHECK(g_pool_calls == before,
          "rebuild failure: shallow stack issues no guest call");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild failure: shallow stack leaves layout OFF");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
          "rebuild failure: shallow stack latches ORIG");
    c.esp = STACK_TOP;
    reset_case();
    before = g_pool_calls;
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    c.esp = TEST_ARENA;
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
          "rebuild failure: call frame below guest arena falls back to ORIG");
    CHECK(g_pool_calls == before,
          "rebuild failure: frame below guest arena issues no guest call");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
          "rebuild failure: frame below guest arena leaves layout OFF");
    c.esp = STACK_TOP;

    /* A stale pool capacity header is repaired through L_6F06A270 without
     * replacing the manager. */
    reset_case();
    before = g_pool_calls;
    wr32(MANAGER_VA + MANAGER_COUNT_AT, 0x3Fu);
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "rebuild: empty manager with stale capacity is reinitialised");
    CHECK(g_pool_calls == before + 1,
          "rebuild: stale capacity forces real pool init");
    CHECK(g_pool_last_stride == MANAGER_STRIDE_SEL &&
              g_pool_last_cap == MANAGER_COUNT,
          "rebuild: stale capacity is replaced by 0x2C8/0x40");
    CHECK(rd32(MANAGER_PTR_VA) == MANAGER_VA,
          "rebuild: stale header repair keeps the manager");

    /* Unexpected post-call state must not publish the new layout. */
    for (i = 1u; i <= 5u; ++i) {
        reset_case();
        before = g_pool_calls;
        g_pool_post_mode = (int)i;
        set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
        CHECK(wc3_sel_profile_commit(&c) == WC3_SD_ORIG,
              "rebuild failure: post-call anomaly falls back to ORIG");
        CHECK(g_pool_calls == before + 1,
              "rebuild failure: post-call anomaly did invoke pool init");
        CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_OFF,
              "rebuild failure: post-call anomaly keeps layout OFF");
        g_pool_post_mode = 0;
    }

    /* The same anomaly on the SEL->OFF reset keeps layout SEL and latches
     * ORIG, preserving NET_BIT. */
    reset_case();
    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    CHECK(wc3_sel_profile_commit(&c) == WC3_SD_SEL,
          "rebuild: setup SEL before post-call anomaly reset");
    set_state(WC3_SD_SEL | WC3_SD_READY_BIT | WC3_SD_NET_BIT);
    g_pool_post_mode = 3;
    before = g_pool_calls;
    wc3_sel_profile_session_reset(&c);
    g_pool_post_mode = 0;
    CHECK(g_pool_calls == before + 1,
          "rebuild: anomalous OFF reset still invoked pool init");
    CHECK(wc3_sel_profile_layout() == WC3_SD_LAYOUT_SEL,
          "rebuild: anomalous OFF reset does not publish OFF");
    CHECK((get_state() & WC3_SD_PROFILE_MASK) == WC3_SD_ORIG,
          "rebuild: anomalous OFF reset latches ORIG");
    CHECK((get_state() & WC3_SD_NET_BIT) != 0u,
          "rebuild: anomalous OFF reset preserves NET_BIT");
}

static void test_save_marker(void)
{
    CPU c;

    cpu_init(&c);
    CHECK(wc3_sel_profile_marker_is_sel(0x57430018u) == 1, "marker 24");
    CHECK(wc3_sel_profile_marker_is_sel(0x57430028u) == 1, "marker 40");
    CHECK(wc3_sel_profile_marker_is_sel(0x5743000Cu) == 0, "marker 12");
    CHECK(wc3_sel_profile_marker_is_sel(0x57430118u) == 0, "marker bad tag");
    CHECK(wc3_sel_profile_marker_is_sel(0x57440018u) == 0, "marker bad high");
    CHECK(wc3_sel_profile_marker_is_sel(0u) == 0, "marker zero");

    setup_stream(0x57430018u, 1);
    CHECK(wc3_sel_profile_peek_save_marker(STREAM_VA) ==
              WC3_SD_MARKER_PRESENT, "peek present");
    CHECK(rd32(STREAM_VA + 0x14u) == 0u, "peek does not advance cursor");
    setup_stream(0u, 1);
    CHECK(wc3_sel_profile_peek_save_marker(STREAM_VA) ==
              WC3_SD_MARKER_ABSENT, "peek absent");
    setup_stream(0x57430018u, 0);
    CHECK(wc3_sel_profile_peek_save_marker(STREAM_VA) ==
              WC3_SD_MARKER_UNKNOWN, "peek unknown outside window");

    set_state(WC3_SD_SEL | WC3_SD_READY_BIT);
    setup_stream(0x57430018u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_ALLOW,
          "SEL+present allow");
    setup_stream(0u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_REFUSE,
          "SEL+absent refuse");
    setup_stream(0x57430018u, 0);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_REFUSE,
          "SEL+unknown refuse");

    set_state(WC3_SD_ORIG | WC3_SD_READY_BIT);
    setup_stream(0x57430028u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_REFUSE,
          "ORIG+present refuse");
    setup_stream(0u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_ALLOW,
          "ORIG+absent allow");
    setup_stream(0x57430028u, 0);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_DEFER,
          "ORIG+unknown defer");

    set_state(WC3_SD_PROVISIONAL | WC3_SD_READY_BIT);
    setup_stream(0x57430028u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_REFUSE,
          "PROVISIONAL+present refuse");
    setup_stream(0u, 1);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_ALLOW,
          "PROVISIONAL+absent allow orig");
    setup_stream(0x57430028u, 0);
    CHECK(wc3_sel_profile_check_save_marker(STREAM_VA) == WC3_SD_SAVE_DEFER,
          "PROVISIONAL+unknown defer");
}

static void test_hooks_leave_cpu_untouched(void)
{
    CPU c;
    CPU snap;

    memset(&c, 0x3C, sizeof c);
    c.ecx = 0x424E4554u;
    c.esi = PROVIDER_VA;
    c.esp = 0x1000u;
    memcpy(&snap, &c, sizeof c);

    reset_case();
    wc3_sel_profile_provider_request(&c);
    wc3_sel_profile_provider_set(&c);
    wc3_sel_profile_provider_clear();
    wc3_sel_profile_mark_replay();
    wc3_sel_profile_slots_success();
    wc3_sel_profile_save_ready();
    wc3_sel_profile_session_reset(&c);
    (void)wc3_sel_profile_net_enter(&c, "send");
    (void)wc3_sel_profile_commit(&c);
    (void)wc3_sel_profile_check_save_marker(STREAM_VA);
    (void)wc3_sel_profile_peek_save_marker(STREAM_VA);
    CHECK(memcmp(&c, &snap, sizeof c) == 0,
          "hooks and commit do not modify CPU state");
}

#ifndef _WIN32
static int orig_cap_child(const char *self_exe, const char *mode)
{
    pid_t pid;
    int status = 0;

    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "selection_profile_test: child fork failed\n");
        failures++;
        return -1;
    }
    if (pid == 0) {
        if (strcmp(mode, "unset") == 0)
            unsetenv("WC3_SELECTION_CAP");
        else
            setenv("WC3_SELECTION_CAP", mode, 1);
        execl(self_exe, self_exe, "--orig-cap-child", (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) {
        fprintf(stderr, "selection_profile_test: child waitpid failed\n");
        failures++;
        return -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr,
                "selection_profile_test: boot with cap=%s did not commit "
                "ORIG cleanly (status=%d)\n", mode, status);
        failures++;
    }
    return 0;
}

static int run_orig_cap_child(void)
{
    void *arena;
    CPU c;

    arena = map_fixed(TEST_ARENA, TEST_ARENA_SIZE);
    if (!arena)
        return 2;
    wc3_guest_page_map_ready = 0;
    g_guest_host_base = 0;
    g_fake_cap = 12u;
    wc3_sel_profile_boot_check();
    if ((get_state() & WC3_SD_PROFILE_MASK) != WC3_SD_ORIG)
        return 3;
    cpu_init(&c);
    g_orig_calls = 0;
    g_sel_calls = 0;
    L_TEST(&c);
    if (g_orig_calls != 1 || g_sel_calls != 0)
        return 3;
    reset_case();
    wc3_sel_profile_slots_success();
    if (wc3_sel_profile_commit(&c) != WC3_SD_ORIG)
        return 4;
    if ((get_state() & WC3_SD_PROFILE_MASK) != WC3_SD_ORIG)
        return 5;
    /* Default/absent/12/invalid is a complete opt-out: the guest selection
     * structures keep their OFF layout and the profile never rebuilds them. */
    if (wc3_sel_profile_layout() != WC3_SD_LAYOUT_OFF ||
        rd32(MANAGER_VA + MANAGER_STRIDE_AT) != MANAGER_STRIDE_OFF)
        return 6;
    return 0;
}

#endif

int main(int argc, char **argv)
{
    void *arena;

    if (argc > 1 && strcmp(argv[1], "--orig-cap-child") == 0) {
#ifndef _WIN32
        return run_orig_cap_child();
#else
        return 0;
#endif
    }

    arena = map_fixed(TEST_ARENA, TEST_ARENA_SIZE);
    if (!arena) {
        fprintf(stderr, "selection_profile_test: unavailable: fixed mapping\n");
        return 2;
    }
    wc3_guest_page_map_ready = 0;
    g_guest_host_base = 0;
    cpu_init(&g_cpu);

    test_boot_and_reset();
    test_ready_and_simple_dispatch();
    test_save_ready();
    test_no_sel_before_ready_and_no_abort();
    test_commit_veto_matrix();
    test_net_protocol();
    test_net_commit_race();
    test_rebuild_contract();
    test_save_marker();
    test_hooks_leave_cpu_untouched();

#ifndef _WIN32
    orig_cap_child(argv[0], "unset");
    orig_cap_child(argv[0], "");
    orig_cap_child(argv[0], "12");
    orig_cap_child(argv[0], "invalid");
#endif

    if (failures) {
        fprintf(stderr, "selection_profile_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("selection_profile_test: ok\n");
    return 0;
}

/*
 * winmm_guard_timer_test.c - T0 contract for the two WINMM seams that survive
 * the DirectSound cutover.
 *
 * The product no longer has a waveOut transport: every frozen WINMM import is
 * bound to winmm_guard_hle.c and must return "no driver"/"invalid handle".
 * Mss32 still owns a USER32 timer, so mss_timer_hle.c must install and run that
 * timer without opening an audio stream or producing PCM.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "direct_call.h"
#include "hle_bridge.h"
#include "platform.h"
#include "mss_timer_hle.h"
#include "winmm_guard_hle.h"

#define MAX_ROWS 64u

typedef struct {
    char dll[32];
    char name[64];
    void (*impl)(CPU *);
} Row;

static Row g_rows[MAX_ROWS];
static unsigned g_row_count;
static uint32_t g_args[8];
static uint32_t g_caps;
static int g_failures;
static uint32_t g_gid;
static uint64_t g_now_ns;
static uint32_t g_writes;
static uint32_t g_prev_wait_arg;
static uint64_t g_clock_calls;
static void (*g_wait_tick)(CPU *c);
static uint32_t (*g_wait_slice)(CPU *c);
static unsigned g_prev_wait_calls;

#define TEST_TEB_BASE 0x20000u
#define TEST_GID_ADDR (TEST_TEB_BASE + 0x24u)
#define TEST_ARENA_MIN 0x1000u
#define TEST_ARENA_SIZE (TEST_TEB_BASE + 0x100u - TEST_ARENA_MIN)

static uint8_t g_arena[TEST_ARENA_SIZE];
uintptr_t g_guest_host_base = (uintptr_t)g_arena - TEST_ARENA_MIN;

static void test_set_gid(uint32_t gid)
{
    g_gid = gid;
    memcpy(g_arena + (TEST_GID_ADDR - TEST_ARENA_MIN), &gid, sizeof gid);
}

static int check(int condition, const char *what)
{
    if (!condition) {
        fprintf(stderr, "winmm guard/timer: %s\n", what);
        g_failures++;
    }
    return condition;
}

static void no_op(CPU *c)
{
    (void)c;
}

static uint64_t fake_monotonic_ns(void *ctx)
{
    (void)ctx;
    g_clock_calls++;
    return g_now_ns;
}

static Wc3Platform g_platform;

const Wc3Platform *wc3_platform(void)
{
    return &g_platform;
}

uint32_t wc3_legacy_arg32(const CPU *c, unsigned index)
{
    (void)c;
    return index < 8u ? g_args[index] : 0u;
}

int wc3_legacy_guest_ok(uint32_t addr, uint32_t size)
{
    (void)addr;
    (void)size;
    return 1;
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

uint8_t wc3_legacy_rd8g(uint32_t addr)
{
    (void)addr;
    return 0u;
}

uint32_t wc3_legacy_rd32g(uint32_t addr)
{
    if (addr == TEST_GID_ADDR) return g_gid;
    return 0u;
}

void wc3_legacy_wr32g(uint32_t addr, uint32_t value)
{
    g_writes++;
    if (addr == 0x1000u) g_caps = value;
}

int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c))
{
    for (unsigned i = 0; i < g_row_count; i++) {
        if (!strcmp(g_rows[i].dll, dll) && !strcmp(g_rows[i].name, name)) {
            g_rows[i].impl = impl;
            return 0;
        }
    }
    return -1;
}

int wc3_legacy_hle_chain(const char *dll, const char *name,
                         void (*impl)(CPU *c), void (**previous)(CPU *c))
{
    for (unsigned i = 0; i < g_row_count; i++) {
        if (!strcmp(g_rows[i].dll, dll) && !strcmp(g_rows[i].name, name)) {
            if (previous) *previous = g_rows[i].impl;
            g_rows[i].impl = impl;
            return 0;
        }
    }
    return -1;
}

void wc3_legacy_set_last_error(CPU *c, uint32_t code)
{
    (void)c;
    (void)code;
}

uint32_t wc3_legacy_get_last_error(CPU *c)
{
    (void)c;
    return 0u;
}

wc3_lifted_fn wc3_dispatch_resolve(uint32_t target)
{
    (void)target;
    return NULL;
}

void wc3_dispatch_resolved(CPU *c, wc3_lifted_fn fn)
{
    (void)c;
    (void)fn;
}

void dispatch(CPU *c, uint32_t target)
{
    (void)c;
    (void)target;
}

void dispatch_jmp(CPU *c, uint32_t target)
{
    (void)c;
    (void)target;
}

static int add_row(const char *dll, const char *name)
{
    if (g_row_count >= MAX_ROWS) return -1;
    Row *r = &g_rows[g_row_count++];
    snprintf(r->dll, sizeof r->dll, "%s", dll);
    snprintf(r->name, sizeof r->name, "%s", name);
    r->impl = no_op;
    return 0;
}

static Row *find_row(const char *dll, const char *name)
{
    for (unsigned i = 0; i < g_row_count; i++)
        if (!strcmp(g_rows[i].dll, dll) && !strcmp(g_rows[i].name, name))
            return &g_rows[i];
    return NULL;
}

/* The timer module registers its pump hooks through the bridge; this test
 * links the module without the real bridge, so it owns the two setters. */
void wc3_legacy_set_message_wait_tick(void (*fn)(CPU *c))
{
    g_wait_tick = fn;
}

void wc3_legacy_set_message_wait_slice(uint32_t (*fn)(CPU *c))
{
    g_wait_slice = fn;
}

int wc3_legacy_hle_add(const char *dll, const char *name, int argc,
                       int cdecl_abi, void (*impl)(CPU *c))
{
    (void)argc;
    (void)cdecl_abi;
    Row *r = find_row(dll, name);
    if (r) {
        r->impl = impl;
        return 0;
    }
    if (add_row(dll, name) != 0)
        return -1;
    g_rows[g_row_count - 1].impl = impl;
    return 0;
}

static void fake_prev_wait(CPU *c)
{
    g_prev_wait_calls++;
    const uint32_t arg_addr = c->esp + 4u + 1u * 4u;
    memcpy(&g_prev_wait_arg, g_arena + (arg_addr - TEST_ARENA_MIN),
           sizeof g_prev_wait_arg);
    c->eax = 0u;
}

static uint32_t call_row(Row *r)
{
    if (!r || !r->impl) return 0xFFFFFFFFu;
    CPU c;
    memset(&c, 0, sizeof c);
    c.esp = 0x1000u;
    c.fs_base = TEST_TEB_BASE;
    r->impl(&c);
    return c.eax;
}

static void install_rows(void)
{
    static const char *const wave_rows[] = {
        "waveOutGetNumDevs", "waveOutGetDevCapsA", "waveOutOpen",
        "waveOutClose", "waveOutPrepareHeader", "waveOutUnprepareHeader",
        "waveOutWrite", "waveOutReset", "waveOutGetID", "waveOutGetVolume",
        "waveOutSetVolume",
    };
    for (unsigned i = 0; i < sizeof wave_rows / sizeof wave_rows[0]; i++)
        (void)add_row("WINMM.dll", wave_rows[i]);
    (void)add_row("USER32.dll", "SetTimer");
    (void)add_row("USER32.dll", "KillTimer");
    (void)add_row("USER32.dll", "GetMessageA");
    (void)add_row("USER32.dll", "PeekMessageA");
    (void)add_row("KERNEL32.dll", "WaitForSingleObject");
    (void)add_row("KERNEL32.dll", "WaitForMultipleObjects");
}

static void test_guard(void)
{
    if (!check(wc3_hle_winmm_guard_install() == 11,
               "guard install did not replace all 11 WINMM rows"))
        return;
    Row *num = find_row("WINMM.dll", "waveOutGetNumDevs");
    Row *open = find_row("WINMM.dll", "waveOutOpen");
    Row *write = find_row("WINMM.dll", "waveOutWrite");
    check(num && call_row(num) == 0u, "waveOutGetNumDevs must be zero");
    check(open && call_row(open) == 6u, "waveOutOpen must return NODRIVER");
    check(write && call_row(write) == 5u,
          "waveOutWrite must return INVALIDHANDLE");
}

static void test_timer(void)
{
    Row *wait_row = find_row("KERNEL32.dll", "WaitForSingleObject");
    if (wait_row) wait_row->impl = fake_prev_wait;
    if (!check(wc3_hle_mss_timer_install() == 6,
               "timer install did not install all six rows"))
        return;
    check(wc3_hle_mss_timer_install() == 6, "timer install is not idempotent");
    Row *set = find_row("USER32.dll", "SetTimer");
    Row *kill = find_row("USER32.dll", "KillTimer");
    if (!set || !kill || set->impl == no_op || kill->impl == no_op) {
        check(0, "timer rows were not overridden");
        return;
    }
    check(g_wait_slice != NULL, "timer install did not expose the wait slice");

    memset(g_args, 0, sizeof g_args);
    g_args[2] = 50u; /* elapse; callback 0 keeps the guest out of the test */
    uint32_t id = call_row(set);
    check(id != 0u, "SetTimer returned no timer id");

    memset(g_args, 0, sizeof g_args);
    g_args[1] = id;
    check(call_row(kill) == 1u, "KillTimer did not find the timer");
}

static void test_timer_owner_bloom(void)
{
    Row *set = find_row("USER32.dll", "SetTimer");
    Row *kill = find_row("USER32.dll", "KillTimer");
    Row *wait_row = find_row("KERNEL32.dll", "WaitForSingleObject");
    if (!set || !kill || !wait_row || !g_wait_slice) {
        check(0, "timer owner test missing rows");
        return;
    }

    const uint32_t owner = 0x1234u;
    const uint32_t other = 0x5678u;
    g_now_ns = 100ULL * 1000000ULL;
    test_set_gid(owner);
    memset(g_args, 0, sizeof g_args);
    g_args[2] = 50u;
    g_args[3] = 0x00400000u; /* non-zero callback: a firing timer */
    uint32_t id = call_row(set);
    check(id != 0u, "callback SetTimer returned no timer id");

    CPU c;
    memset(&c, 0, sizeof c);
    c.esp = 0x1000u;
    c.fs_base = TEST_TEB_BASE;
    check(g_wait_slice(&c) == 50u, "owner next-due time is wrong");
    test_set_gid(other);
    g_clock_calls = 0;
    check(g_wait_slice(&c) == 0xFFFFFFFFu,
          "unowned gid must not see the owner timer");
    check(g_clock_calls == 0,
          "unowned gid must not read the clock for next-due");
    Row *peek = find_row("USER32.dll", "PeekMessageA");
    g_clock_calls = 0;
    if (peek) (void)call_row(peek);
    check(peek && g_clock_calls == 0,
          "unowned pump must not read the clock");

    memset(g_args, 0, sizeof g_args);
    g_args[1] = 100u;
    g_writes = 0u;
    g_prev_wait_calls = 0u;
    check(call_row(wait_row) == 0u && g_prev_wait_calls == 1u &&
          g_writes == 0u, "unowned wait must pass through unsliced");

    test_set_gid(owner);
    memset(g_args, 0, sizeof g_args);
    g_args[1] = 100u;
    g_writes = 0u;
    g_prev_wait_calls = 0u;
    g_prev_wait_arg = 0u;
    check(call_row(wait_row) == 0u && g_prev_wait_calls == 1u &&
          g_prev_wait_arg == 10u,
          "owned wait must splice the timeout argument");
    uint32_t restored = 0u;
    memcpy(&restored, g_arena + (0x1008u - TEST_ARENA_MIN), sizeof restored);
    check(restored == 100u, "owned wait must restore the timeout argument");

    test_set_gid(owner);
    memset(g_args, 0, sizeof g_args);
    g_args[1] = id;
    check(call_row(kill) == 1u, "KillTimer(callback) failed");
    check(g_wait_slice(&c) == 0xFFFFFFFFu,
          "killed timer still claims its owner gid");
    g_writes = 0u;
    g_prev_wait_calls = 0u;
    memset(g_args, 0, sizeof g_args);
    g_args[1] = 100u;
    check(call_row(wait_row) == 0u && g_prev_wait_calls == 1u &&
          g_writes == 0u, "wait after KillTimer must pass through");

    /* A same-id SetTimer with a NULL callback replaces the firing timer with
     * a message-only channel and must drop the owner from the summary too. */
    test_set_gid(owner);
    memset(g_args, 0, sizeof g_args);
    g_args[2] = 50u;
    g_args[3] = 0x00400000u;
    uint32_t id2 = call_row(set);
    check(id2 != 0u, "second callback SetTimer returned no timer id");
    memset(g_args, 0, sizeof g_args);
    g_args[1] = id2;
    g_args[2] = 50u;
    g_args[3] = 0u;
    uint32_t id3 = call_row(set);
    check(id3 == id2, "same-id message-only SetTimer changed the id");
    check(g_wait_slice(&c) == 0xFFFFFFFFu,
          "message-only replacement left the owner in the summary");
    memset(g_args, 0, sizeof g_args);
    g_args[1] = id3;
    check(call_row(kill) == 1u,
          "KillTimer(message-only replacement) failed");
}

int main(void)
{
    memset(&g_platform, 0, sizeof g_platform);
    g_platform.time.monotonic_ns = fake_monotonic_ns;
    install_rows();
    test_guard();
    test_timer();
    test_timer_owner_bloom();
    if (g_failures) {
        fprintf(stderr, "winmm guard/timer: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("winmm guard/timer: PASS\n");
    return 0;
}

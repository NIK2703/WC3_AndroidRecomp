/*
 * T0: the dispatch state machine, built twice from one scenario set.
 *
 *   default                    -> tools/gen_dispatch.py, the ABI-3.4 reference
 *   -DWC3_DISPATCH_PRODUCT=1   -> runtime/boot/dispatch_boot.c, what ships
 *
 * The reference file defines the frozen ABI (GUEST_ABI.md ABI-3.4); the product
 * file implements it.  Before this, only the reference was executed and the
 * product copy was syntax-checked (`boot_dispatch_compile`), so a change to the
 * product's hot path could alter chain, HLE or depth behaviour while every gate
 * stayed green.  Now both copies answer the same assertions, and drift on
 * either side turns one of the two builds red.
 *
 * Not a duplicate of tests/boot_dispatch_runtime_test.c: that one is a
 * product-only smoke test whose fixture VAs deliberately collide, so it covers
 * the open-addressing walk on the product table.  This file covers the ABI
 * contract on both implementations and the chain shapes a collision cannot
 * reach (five hops, a nested dispatch, a tail published from HLE, depth and
 * deferral).
 *
 * The product-only pieces are the dynamic-page fallback and the bridge entry
 * point: the reference has neither concept, so those cases and their stubs are
 * compiled out of the reference build.  The product build runs in both
 * preprocessor configurations: release is what ships, and debug executes the
 * W3b invariant (dispatch_common() aborts when it is entered with a non-empty
 * pending slot) on every scenario below.
 */
#ifndef WC3_DISPATCH_PRODUCT
#define WC3_DISPATCH_PRODUCT 0
#endif

#include "cpu.h"
#include "direct_call.h"
#include "guest_layout.h"

#if !WC3_DISPATCH_PRODUCT
#include "hle_abi.h"
#endif

#if WC3_DEBUG
/* dispatch_common() calls this so the crash handler can see the register file.
 * Off Android the shipped implementation is the same no-op, so the stub does not
 * weaken the configuration under test. */
void wc3_legacy_note_cpu(CPU *c);
void wc3_legacy_note_cpu(CPU *c) { (void)c; }
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void dispatch(CPU *c, uint32_t target);
void dispatch_jmp(CPU *c, uint32_t target);
wc3_lifted_fn wc3_dispatch_resolve(uint32_t target);
void wc3_dispatch_resolved(CPU *c, wc3_lifted_fn fn);
void wc3_dispatch_shutdown(void);
#if !WC3_DISPATCH_PRODUCT
void wc3_dispatch_init(HleRegistry *registry);
#else
void wc3_legacy_hle_call(uint32_t thunk, CPU *c);
int wc3_dyn_x86_contains(uint32_t va);
void wc3_dyn_x86_run(CPU *c, uint32_t start);
#endif

/* Fixtures.  Every address must be listed in the generator input for the build
 * that is running: tests/fixtures/lifted_list.h for the reference,
 * build/host/dispatch_product/funcs.h for the product. */
void L_00401000(CPU *c);
void L_00401010(CPU *c);
void L_00401200(CPU *c);
void L_00401210(CPU *c);
void L_00401220(CPU *c);
void L_00401230(CPU *c);
void L_00401240(CPU *c);
void L_00401300(CPU *c);
void L_00401310(CPU *c);
void L_00401320(CPU *c);
void L_00401400(CPU *c);
void L_00401600(CPU *c);
void L_00401610(CPU *c);
void L_00401620(CPU *c);
void L_00401700(CPU *c);
void L_00401800(CPU *c);
void L_00401810(CPU *c);
void L_00401820(CPU *c);

#define DYN_VA 0x00500000u
#define HLE_PLAIN GUEST_HLE_BASE
#define HLE_TAIL (GUEST_HLE_BASE + GUEST_HLE_STRIDE)

static uint32_t g_trace[16];
static unsigned g_trace_n;
static uint32_t g_hle_seen;
static int g_dyn_hit;
static uint32_t g_depth_seen;

static void note(uint32_t tag)
{
    if (g_trace_n < sizeof g_trace / sizeof g_trace[0])
        g_trace[g_trace_n++] = tag;
}

static void reset(void)
{
    g_trace_n = 0;
    g_hle_seen = 0;
    g_dyn_hit = 0;
    g_depth_seen = 0;
}

void L_00401000(CPU *c)
{
    note(0x1000u);
    c->eax = 0x11111111u;
    dispatch_jmp(c, 0x00401010u);
}

void L_00401010(CPU *c)
{
    note(0x1010u);
    c->eax = 0x22222222u;
}

/* Five-hop chain: the head is entered from dispatch(), every later hop from
 * the drain.  An implementation that only honours one tail stops at hop two. */
void L_00401200(CPU *c)
{
    note(0x1200u);
    dispatch_jmp(c, 0x00401210u);
}

void L_00401210(CPU *c)
{
    note(0x1210u);
    dispatch_jmp(c, 0x00401220u);
}

void L_00401220(CPU *c)
{
    note(0x1220u);
    dispatch_jmp(c, 0x00401230u);
}

void L_00401230(CPU *c)
{
    note(0x1230u);
    dispatch_jmp(c, 0x00401240u);
}

void L_00401240(CPU *c)
{
    note(0x1240u);
    c->eax = 0xA5A5A5A5u;
}

/* A non-tail dispatch from inside a lifted body.  The callee publishes a tail,
 * which must be drained before the caller's next statement runs, and the
 * caller's own transition state must come back untouched. */
void L_00401300(CPU *c)
{
    note(0x1300u);
    dispatch(c, 0x00401310u);
    note(0x1301u);
}

void L_00401310(CPU *c)
{
    note(0x1310u);
    dispatch_jmp(c, 0x00401320u);
}

void L_00401320(CPU *c)
{
    note(0x1320u);
    c->eax = 0x33330000u;
}

/* Target of the tail an HLE callback publishes below. */
void L_00401400(CPU *c)
{
    note(0x1400u);
    dispatch_jmp(c, 0x00401010u);
}

/* Depth seen by the outermost frame, by a frame one dispatch deeper, and by a
 * frame two dispatches deeper.  The fixtures note on the way out, so the trace
 * is 3, 2, 1. */
void L_00401600(CPU *c)
{
    g_depth_seen = c->disp_depth;
    dispatch(c, 0x00401610u);
    note(g_depth_seen);
}

void L_00401610(CPU *c)
{
    dispatch(c, 0x00401620u);
    note(c->disp_depth);
}

void L_00401620(CPU *c)
{
    note(c->disp_depth);
    c->eax = 0x16161616u;
}

/* A tail target must observe the depth of the frame that published it: the
 * chain runs inside that one frame.  Dispatching the tail immediately instead
 * would show depth + 1 here and would recurse once per hop. */
void L_00401800(CPU *c)
{
    note(c->disp_depth);
    dispatch_jmp(c, 0x00401810u);
}

void L_00401810(CPU *c)
{
    note(c->disp_depth);
    c->eax = 0x18181818u;
}

/* Direct call from a frame that the dispatcher is draining.  wc3_guest_enter()
 * runs the callee at the caller's depth + 1; wc3_guest_leave() restores the
 * caller's depth and drains the callee's slot.  A VA tail is re-dispatched by
 * wc3_guest_drain(), so the target runs at the publisher's depth, not at the
 * caller's: the seam does not flatten the chain.  This is also the seam W3b
 * leans on, because dispatch_common() now trusts an empty slot on entry and
 * only this enter/leave pair keeps a direct call from carrying one in.  Until
 * now the seam was tested with stubs (direct_call_test) and the dispatcher was
 * tested without direct calls, so neither side saw the other. */
void L_00401700(CPU *c)
{
    note(c->disp_depth);
    WC3_DIRECT_CALL(L_00401820, c);
    note(c->disp_depth);
    c->eax = 0x17171717u;
}

void L_00401820(CPU *c)
{
    note(c->disp_depth);
    dispatch_jmp(c, 0x00401810u);
}

/* One HLE callback body for both builds: index 0 returns a value, index 1
 * hands control back to the guest as a tail. */
static void hle_body(unsigned index, CPU *c)
{
    if (index == 0u) {
        note(0x4001u);
        c->eax = 0x33333333u;
        return;
    }
    if (index == 1u) {
        note(0x4002u);
        dispatch_jmp(c, 0x00401400u);
        return;
    }
    abort();
}

#if WC3_DISPATCH_PRODUCT
void wc3_legacy_hle_call(uint32_t thunk, CPU *c)
{
    g_hle_seen = thunk;
    if (thunk == HLE_PLAIN) hle_body(0u, c);
    else if (thunk == HLE_TAIL) hle_body(1u, c);
    else abort();
}

int wc3_dyn_x86_contains(uint32_t va)
{
    return va == DYN_VA;
}

void wc3_dyn_x86_run(CPU *c, uint32_t start)
{
    (void)start;
    g_dyn_hit = 1;
    note(0x5000u);
    c->eax = 0x5A5A5A5A;
}
#else
static HleRegistry g_registry;

static void hle_plain(CPU *c)
{
    g_hle_seen = HLE_PLAIN;
    hle_body(0u, c);
}

static void hle_tail(CPU *c)
{
    g_hle_seen = HLE_TAIL;
    hle_body(1u, c);
}
#endif

static int fail(const char *what)
{
    fprintf(stderr, "FAIL %s\n", what);
    return 1;
}

static int state_clean(const CPU *c)
{
    return c->disp_depth == 0u && c->disp_pending_valid == 0u &&
           c->disp_draining == 0u;
}

static int trace_eq(const uint32_t *want, unsigned n)
{
    unsigned i = 0;
    if (g_trace_n == n) {
        while (i < n && g_trace[i] == want[i]) i++;
        if (i == n) return 1;
    }
    /* A failing trace must say what it saw, otherwise the gate only reports
     * "order" and the reader has to rebuild it by hand. */
    fprintf(stderr, "  trace:");
    for (i = 0; i < g_trace_n; i++) fprintf(stderr, " %u", g_trace[i]);
    fprintf(stderr, " (want %u:", n);
    for (i = 0; i < n; i++) fprintf(stderr, " %u", want[i]);
    fprintf(stderr, ")\n");
    return 0;
}

#define TRACE_is(...)                                                       \
    trace_eq((const uint32_t[]){__VA_ARGS__},                               \
             (unsigned)(sizeof((const uint32_t[]){__VA_ARGS__}) /            \
                        sizeof(uint32_t)))

int main(void)
{
    CPU cpu;

#if WC3_DISPATCH_PRODUCT
    /* The product table is a compile-time constant, so there is no init step;
     * the install chain it would run is out of this unit (--gc-sections). */
#else
    hle_registry_init(&g_registry);
    hle_register(&g_registry, "KERNEL32.dll", "TestPlain", 0, hle_plain, 0, 0);
    hle_register(&g_registry, "KERNEL32.dll", "TestTail", 0, hle_tail, 0, 0);
    wc3_dispatch_init(&g_registry);
#endif

    if (wc3_dispatch_resolve(0x00401000u) == NULL)
        return fail("fixture missing from the lift table");

    /* Two hops: the entry call, then one drained tail. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401000u);
    if (cpu.eax != 0x22222222u) return fail("two-hop chain result");
    if (!TRACE_is(0x1000u, 0x1010u)) return fail("two-hop chain order");
    if (!state_clean(&cpu)) return fail("state after a two-hop chain");

    /* Five hops: every drain iteration must re-arm on the new tail. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401200u);
    if (cpu.eax != 0xA5A5A5A5u) return fail("five-hop chain result");
    if (!TRACE_is(0x1200u, 0x1210u, 0x1220u, 0x1230u, 0x1240u))
        return fail("five-hop chain order");
    if (!state_clean(&cpu)) return fail("state after a five-hop chain");

    /* dispatch_jmp at depth zero is immediate, not deferred. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch_jmp(&cpu, 0x00401010u);
    if (cpu.eax != 0x22222222u) return fail("top-level jump result");
    if (!state_clean(&cpu)) return fail("state after a top-level jump");

    /* Nested dispatch: the callee's tail is drained before the caller's next
     * statement, and the caller keeps its own frame. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401300u);
    if (!TRACE_is(0x1300u, 0x1310u, 0x1320u, 0x1301u))
        return fail("nested dispatch drains the callee tail first");
    if (cpu.eax != 0x33330000u) return fail("nested dispatch result");
    if (!state_clean(&cpu)) return fail("state after a nested dispatch");

    /* HLE window: decided before the lift lookup. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, HLE_PLAIN);
    if (g_hle_seen != HLE_PLAIN) return fail("HLE thunk not routed to the bridge");
    if (cpu.eax != 0x33333333u) return fail("HLE call result");
    if (!state_clean(&cpu)) return fail("state after an HLE call");
#if !WC3_DISPATCH_PRODUCT
    /* The reference dispatcher pops the return address itself.  In the product
     * that is wc3_legacy_hle_call's job, which this test replaces with a stub. */
    if (cpu.esp != 4u) return fail("HLE stack cleanup");
#endif

    /* An HLE callback that publishes a tail: the chain continues, including the
     * second hop that the guest target publishes itself. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, HLE_TAIL);
    if (!TRACE_is(0x4002u, 0x1400u, 0x1010u))
        return fail("HLE-published tail not drained");
    if (cpu.eax != 0x22222222u) return fail("HLE-published tail result");
    if (!state_clean(&cpu)) return fail("state after an HLE-published tail");

#if WC3_DISPATCH_PRODUCT
    /* A target outside the lift table and inside a registered dynamic page is
     * executed there.  The reference has no dynamic-page concept, so this is a
     * product-extension case. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, DYN_VA);
    if (!g_dyn_hit) return fail("dynamic page not reached");
    if (cpu.eax != 0x5A5A5A5A) return fail("dynamic page result");
    if (!state_clean(&cpu)) return fail("state after a dynamic page call");
#endif

    /* Resolve path: HLE thunks live outside the lift table, lifted targets
     * inside, and a resolved call keeps the same chain semantics. */
    if (wc3_dispatch_resolve(GUEST_HLE_BASE) != NULL)
        return fail("HLE thunk resolved from the lift table");
    if (wc3_dispatch_resolve(0u) != NULL) return fail("null target resolved");
    wc3_lifted_fn fn = wc3_dispatch_resolve(0x00401000u);
    if (fn == NULL) return fail("lifted target did not resolve");
    reset();
    memset(&cpu, 0, sizeof cpu);
    wc3_dispatch_resolved(&cpu, fn);
    if (cpu.eax != 0x22222222u) return fail("resolved chain result");
    if (!TRACE_is(0x1000u, 0x1010u)) return fail("resolved chain order");
    if (!state_clean(&cpu)) return fail("state after a resolved chain");

    /* Depth contract: 1 at the outermost frame, +1 per nested dispatch, all
     * restored on the way out. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401600u);
    if (g_depth_seen != 1u) return fail("outer frame did not see depth 1");
    if (!TRACE_is(3u, 2u, 1u)) return fail("nested depth contract");
    if (!state_clean(&cpu)) return fail("state after the depth probe");

    /* Deferral contract: a tail target runs inside the publisher's frame. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401800u);
    if (!TRACE_is(1u, 1u)) return fail("tail target saw a different frame");
    if (cpu.eax != 0x18181818u) return fail("deferred tail result");
    if (!state_clean(&cpu)) return fail("state after a deferred tail");

    /* Direct-call seam: depth 1 in the caller, 2 in the callee.  The callee's
     * VA tail target runs at 2 as well - the publisher's depth, the same
     * deferral contract as above - and wc3_guest_leave() then restores the
     * caller, which continues at 1 with an empty slot. */
    reset();
    memset(&cpu, 0, sizeof cpu);
    dispatch(&cpu, 0x00401700u);
    if (!TRACE_is(1u, 2u, 2u, 1u)) return fail("direct-call seam depth");
    if (cpu.eax != 0x17171717u) return fail("direct-call seam result");
    if (!state_clean(&cpu)) return fail("state after a direct call");

    wc3_dispatch_shutdown();
    puts("dispatch OK");
    return 0;
}

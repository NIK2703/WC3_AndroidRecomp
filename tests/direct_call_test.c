/*
 * direct_call_test.c - verifies the P0-1 devirtualization contract.
 *
 * Builds standalone (no game assets, no Android):
 *   gcc -std=c11 -O2 -Wall -Wextra -Werror \
 *       -I runtime/guest tests/direct_call_test.c -o direct_call_test
 *
 * The fake CPU mirrors the ABI-4 fields owned by the real CPU.  The real
 * header is intentionally usable without the rest of cpu.h so the test can
 * stay asset-free and compile with one include path.
 */
#include <stdint.h>
#include <stdio.h>

#define WC3_CPU_DEFINED 1
#define WC3_DISP_PENDING_VA 0u
#define WC3_DISP_PENDING_FN 1u

typedef struct CPU {
    uint32_t disp_depth;
    uint32_t disp_pending_valid;
    uint32_t disp_pending_kind;
    uintptr_t disp_pending_target;
    uint32_t disp_draining;
    int log[64];
    int n;
    long hops;
    uint32_t esp;
} CPU;

#include "direct_call.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

static int g_va_target;
static int g_va_hits;

/* Only VA pendings use the legacy dispatcher.  The test records the target
 * instead of pulling in the full boot dispatcher. */
void dispatch(CPU *c, uint32_t target)
{
    (void)c;
    g_va_target = (int)target;
    g_va_hits++;
}

static void note(CPU *c, int v) {
    if (c->n < 64) c->log[c->n++] = v;
}

static void f_c(CPU *c) { note(c, 3); }
static void f_b(CPU *c) { note(c, 2); WC3_DIRECT_TAIL(f_c, c); return; }
static void f_a(CPU *c) { note(c, 1); WC3_DIRECT_TAIL(f_b, c); return; }

/* A clean-frame callee that publishes nothing: the pending-valid fast path
 * must skip the drain, leave the caller's slot empty and restore draining. */
static uint32_t g_clean_probe_depth;
static uint32_t g_clean_probe_draining;
static uint32_t g_clean_probe_pending;
static void clean_probe(CPU *c)
{
    g_clean_probe_depth = c->disp_depth;
    g_clean_probe_draining = c->disp_draining;
    g_clean_probe_pending = c->disp_pending_valid;
    note(c, 20);
}

static void g_caller(CPU *c) {
    note(c, 0);
    WC3_DIRECT_CALL(f_a, c);
    /* Must run only AFTER the tail chain f_b -> f_c has been drained. */
    note(c, 9);
}

static void inner(CPU *c) { note(c, 5); }
static void middle(CPU *c) {
    note(c, 4);
    WC3_DIRECT_CALL(inner, c);
    note(c, 6);
}

/* A nested direct call inside a drain target must drain its own tail before
 * returning to the target that made the call (TA-13 / ABI-5.3). */
static void nested_leaf(CPU *c) { note(c, 8); }
static void nested_tail(CPU *c) {
    note(c, 7);
    WC3_DIRECT_TAIL(nested_leaf, c);
    return;
}
static void nested_caller(CPU *c) {
    note(c, 6);
    WC3_DIRECT_CALL(nested_tail, c);
    note(c, 9);
}

static void chain(CPU *c) {
    c->hops++;
    if (c->hops < 100000L) WC3_DIRECT_TAIL(chain, c);
    return;
}

static uint32_t g_leaf_depth;
static void leaf_probe(CPU *c) {
    g_leaf_depth = c->disp_depth;
    note(c, 10);
}

static void leaf_caller(CPU *c) {
    WC3_DIRECT_CALL_LEAF(leaf_probe, c);
}

/* The stronger leaf proof removes even the depth counter.  The callee must
 * observe the caller's depth unchanged and leave it unchanged on return. */
static uint32_t g_bare_depth;
static void bare_probe(CPU *c) {
    g_bare_depth = c->disp_depth;
    note(c, 16);
}

static void bare_caller(CPU *c) {
    WC3_DIRECT_CALL_BARE(bare_probe, c);
}

static void bare_tail_caller(CPU *c) {
    WC3_DIRECT_TAIL_BARE(bare_probe, c);
    return;
}

/* D4e: a tail to a tail-free, transitively depth-safe non-leaf.  The callee
 * must observe the caller's depth unchanged and may make nested direct calls
 * without publishing a pending target. */
static uint32_t g_tail_depth_seen;
static void tail_depth_target(CPU *c) {
    g_tail_depth_seen = c->disp_depth;
    note(c, 18);
    WC3_DIRECT_CALL(inner, c);
    note(c, 19);
}
static void tail_depth_caller(CPU *c) {
    note(c, 17);
    WC3_DIRECT_TAIL_DEPTH(tail_depth_target, c);
    return;
}

/* A tail-free non-leaf may contain a nested direct call; the nested frame owns
 * and drains its own tail.  The depth-only frame only has to restore depth. */
static void depth_nested(CPU *c) {
    note(c, 11);
    WC3_DIRECT_CALL(nested_tail, c);
    note(c, 12);
}

/* D4c: a tail to a proven leaf is a direct host call.  It must not publish a
 * pending target and must not disturb the caller's transition state. */
static void tail_leaf_target(CPU *c) {
    note(c, 14);
}

static void tail_leaf_caller(CPU *c) {
    note(c, 13);
    WC3_DIRECT_TAIL_LEAF(tail_leaf_target, c);
    return;
}

/* A real lifted leaf ends with `ret`, modelled here as esp += 4.  The direct
 * tail must leave that pop to the leaf: the current frame only returns. */
static void leaf_ret_target(CPU *c) {
    c->esp += 4u;
    note(c, 15);
}

static void leaf_ret_caller(CPU *c) {
    WC3_DIRECT_TAIL_LEAF(leaf_ret_target, c);
    return;
}

/* Q3: an L_6F78EA10-shaped register-only wrapper publishes the real target.
 * The collapsed form must call that target at the caller's depth, with the
 * same dispatch fields the clean frame's drain would produce. */
static uint32_t g_q3_depth, g_q3_draining, g_q3_pending;
static void q3_leaf(CPU *c) { note(c, 22); }
static void q3_target(CPU *c) {
    g_q3_depth = c->disp_depth;
    g_q3_draining = c->disp_draining;
    g_q3_pending = c->disp_pending_valid;
    note(c, 21);
    WC3_DIRECT_TAIL(q3_leaf, c);
    return;
}
static void q3_wrapper(CPU *c) {
    WC3_DIRECT_TAIL(q3_target, c);
    return;
}

/* D4g: the shared generic helper owns the same clean frame as the direct
 * form.  The generated helper file defines this body once; the test keeps a
 * local copy to check the contract. */
__attribute__((noinline)) WC3_CLEAN_HIDDEN
void wc3_clean_call(wc3_lifted_fn fn, CPU *c)
{
    WC3_DIRECT_CALL_CLEAN(fn, c);
}

__attribute__((noinline)) WC3_CLEAN_HIDDEN
void wc3_clean_call_always(wc3_lifted_fn fn, CPU *c)
{
    WC3_DIRECT_CALL_CLEAN_ALWAYS(fn, c);
}

int main(void)
{
    CPU c = { .n = 0, .hops = 0 };

    /* 1. tail chain must be drained before the caller continues */
    WC3_DIRECT_CALL(g_caller, &c);
    CHECK(c.n == 5);
    CHECK(c.log[0] == 0 && c.log[1] == 1 && c.log[2] == 2 &&
          c.log[3] == 3 && c.log[4] == 9);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 2. nested direct calls keep their order and depth returns to zero */
    c.n = 0;
    WC3_DIRECT_CALL(middle, &c);
    CHECK(c.n == 3);
    CHECK(c.log[0] == 4 && c.log[1] == 5 && c.log[2] == 6);
    CHECK(wc3_guest_depth_get(&c) == 0u);

    /* 3. a leaf call keeps depth and the caller's pending slot intact */
    c.n = 0;
    g_leaf_depth = 0;
    WC3_DIRECT_CALL_LEAF(leaf_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 10);
    CHECK(g_leaf_depth == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 4. a leaf call inside a direct call sees depth 2 and restores depth 1 */
    c.n = 0;
    g_leaf_depth = 0;
    WC3_DIRECT_CALL(leaf_caller, &c);
    CHECK(c.n == 1 && c.log[0] == 10);
    CHECK(g_leaf_depth == 2u);
    CHECK(wc3_guest_depth_get(&c) == 0u);

    /* 5. a nested tail target is drained before the nested caller resumes */
    c.n = 0;
    WC3_DIRECT_CALL(nested_caller, &c);
    CHECK(c.n == 4);
    CHECK(c.log[0] == 6 && c.log[1] == 7 && c.log[2] == 8 && c.log[3] == 9);
    CHECK(wc3_guest_depth_get(&c) == 0u);

    /* 6. a long tail chain must be a loop, not host-stack recursion */
    c.hops = 0;
    WC3_DIRECT_CALL(chain, &c);
    CHECK(c.hops == 100000L);
    CHECK(wc3_guest_depth_get(&c) == 0u);

    /* 7. top-level drain resolves a legacy VA pending through dispatch() */
    g_va_hits = 0;
    c.disp_pending_valid = 1u;
    c.disp_pending_kind = WC3_DISP_PENDING_VA;
    c.disp_pending_target = 0x1234u;
    WC3_GUEST_DRAIN(&c);
    CHECK(g_va_hits == 1);
    CHECK(g_va_target == 0x1234);
    CHECK(c.disp_pending_valid == 0u);

    /* 8. top-level drain is idempotent */
    WC3_GUEST_DRAIN(&c);
    CHECK(c.disp_pending_valid == 0u);

    /* 9. depth-only frame: a nested full call drains its own tail */
    c.n = 0;
    WC3_DIRECT_CALL_DEPTH(depth_nested, &c);
    CHECK(c.n == 4);
    CHECK(c.log[0] == 11 && c.log[1] == 7 && c.log[2] == 8 &&
          c.log[3] == 12);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 10. leaf tail: direct host call, no pending write, depth restored */
    c.n = 0;
    c.disp_draining = 0u;
    WC3_DIRECT_CALL(tail_leaf_caller, &c);
    CHECK(c.n == 2);
    CHECK(c.log[0] == 13 && c.log[1] == 14);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 11. the leaf own ret pops the caller return address; the tail adds no
     * extra esp adjustment of its own. */
    c.n = 0;
    c.esp = 0x100u;
    WC3_DIRECT_CALL(leaf_ret_caller, &c);
    CHECK(c.n == 1 && c.log[0] == 15);
    CHECK(c.esp == 0x104u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 12. clean frame: drain a tailful callee, restore the caller's draining */
    c.n = 0;
    c.disp_draining = 1u;
    WC3_DIRECT_CALL_CLEAN(f_a, &c);
    CHECK(c.n == 3);
    CHECK(c.log[0] == 1 && c.log[1] == 2 && c.log[2] == 3);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 12b. generic clean helper: same frame and pending-drain contract. */
    c.n = 0;
    c.disp_draining = 1u;
    WC3_CLEAN_CALL_GENERIC(f_a, &c);
    CHECK(c.n == 3);
    CHECK(c.log[0] == 1 && c.log[1] == 2 && c.log[2] == 3);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 12c. clean frame with no published tail: the callee sees depth + 1 and
     * a fresh draining flag, then the caller's depth/draining are restored.
     * This is the pending-empty fast path. */
    c.n = 0;
    c.disp_draining = 1u;
    g_clean_probe_depth = 0xFFFFFFFFu;
    g_clean_probe_draining = 0xFFFFFFFFu;
    g_clean_probe_pending = 0xFFFFFFFFu;
    WC3_DIRECT_CALL_CLEAN(clean_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 20);
    CHECK(g_clean_probe_depth == 1u);
    CHECK(g_clean_probe_draining == 0u);
    CHECK(g_clean_probe_pending == 0u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 12d. the generic helper has the same empty-pending path. */
    c.n = 0;
    c.disp_draining = 1u;
    g_clean_probe_depth = 0xFFFFFFFFu;
    g_clean_probe_draining = 0xFFFFFFFFu;
    g_clean_probe_pending = 0xFFFFFFFFu;
    WC3_CLEAN_CALL_GENERIC(clean_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 20);
    CHECK(g_clean_probe_depth == 1u);
    CHECK(g_clean_probe_draining == 0u);
    CHECK(g_clean_probe_pending == 0u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 12e. always-publishes form: no pending check, but the exact same drain
     * and frame.  f_a publishes a chain; clean_probe proves an incorrect
     * summary still drains an empty slot correctly. */
    c.n = 0;
    c.disp_draining = 1u;
    WC3_DIRECT_CALL_CLEAN_ALWAYS(f_a, &c);
    CHECK(c.n == 3);
    CHECK(c.log[0] == 1 && c.log[1] == 2 && c.log[2] == 3);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.n = 0;
    g_clean_probe_depth = 0xFFFFFFFFu;
    WC3_DIRECT_CALL_CLEAN_ALWAYS(clean_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 20);
    CHECK(g_clean_probe_depth == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 12f. generic always helper: same frame as 12e, with the pending check
     * removed.  It must still restore depth/draining and drain an empty slot. */
    c.n = 0;
    c.disp_draining = 1u;
    WC3_CLEAN_CALL_GENERIC_ALWAYS(f_a, &c);
    CHECK(c.n == 3);
    CHECK(c.log[0] == 1 && c.log[1] == 2 && c.log[2] == 3);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.n = 0;
    g_clean_probe_depth = 0xFFFFFFFFu;
    WC3_CLEAN_CALL_GENERIC_ALWAYS(clean_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 20);
    CHECK(g_clean_probe_depth == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);
    CHECK(c.disp_draining == 1u);
    c.disp_draining = 0u;

    /* 13. bare leaf: no depth increment at the call boundary */
    c.n = 0;
    g_bare_depth = 0xFFFFFFFFu;
    WC3_DIRECT_CALL_BARE(bare_probe, &c);
    CHECK(c.n == 1 && c.log[0] == 16);
    CHECK(g_bare_depth == 0u);
    CHECK(wc3_guest_depth_get(&c) == 0u);

    c.n = 0;
    g_bare_depth = 0xFFFFFFFFu;
    WC3_DIRECT_CALL(bare_caller, &c);
    CHECK(c.n == 1 && c.log[0] == 16);
    CHECK(g_bare_depth == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    c.n = 0;
    g_bare_depth = 0xFFFFFFFFu;
    WC3_DIRECT_CALL(bare_tail_caller, &c);
    CHECK(c.n == 1 && c.log[0] == 16);
    CHECK(g_bare_depth == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 14. depth-safe tail: no depth frame, target sees the caller's depth,
     * and its nested direct call still drains normally. */
    c.n = 0;
    g_tail_depth_seen = 0xFFFFFFFFu;
    WC3_DIRECT_CALL(tail_depth_caller, &c);
    CHECK(c.n == 4);
    CHECK(c.log[0] == 17 && c.log[1] == 18 && c.log[2] == 5 &&
          c.log[3] == 19);
    CHECK(g_tail_depth_seen == 1u);
    CHECK(wc3_guest_depth_get(&c) == 0u);
    CHECK(c.disp_pending_valid == 0u);

    /* 15. Q3 collapsed wrapper: compare the original clean-always wrapper with
     * the direct pending-target form.  Both must call the target at depth 0,
     * while a drain is active, with an empty pending slot, and restore the
     * caller's draining flag after the target's own tail drains. */
    c.n = 0;
    c.disp_draining = 1u;
    c.disp_depth = 5u;
    g_q3_depth = g_q3_draining = g_q3_pending = 0xFFFFFFFFu;
    WC3_DIRECT_CALL_CLEAN_ALWAYS(q3_wrapper, &c);
    {
        int ref_n = c.n;
        int ref_log0 = c.log[0], ref_log1 = c.log[1];
        uint32_t ref_depth = g_q3_depth;
        uint32_t ref_draining = g_q3_draining;
        uint32_t ref_pending = g_q3_pending;
        CHECK(ref_n == 2 && ref_log0 == 21 && ref_log1 == 22);
        CHECK(ref_depth == 5u);
        CHECK(ref_draining == 1u);
        CHECK(ref_pending == 0u);
        CHECK(c.disp_pending_valid == 0u);
        CHECK(c.disp_draining == 1u);
        CHECK(c.disp_depth == 5u);

        c.n = 0;
        g_q3_depth = g_q3_draining = g_q3_pending = 0xFFFFFFFFu;
        WC3_DIRECT_CALL_COLLAPSED_TAIL(q3_target, &c);
        CHECK(c.n == ref_n &&
              c.log[0] == ref_log0 && c.log[1] == ref_log1);
        CHECK(g_q3_depth == ref_depth);
        CHECK(g_q3_draining == ref_draining);
        CHECK(g_q3_pending == ref_pending);
        CHECK(c.disp_pending_valid == 0u);
        CHECK(c.disp_draining == 1u);
        CHECK(wc3_guest_depth_get(&c) == 5u);
    }
    c.disp_draining = 0u;
    c.disp_depth = 0u;

    printf("direct_call_test: OK (tail chain, nesting, depth/bare/clean/leaf-tail "
           "frames, empty-pending fast path, always-publish form, collapsed Q3 "
           "wrapper, depth-safe "
           "tail, return-address pop, 100000 hops)\n");
    return 0;
}

/*
 * sort_hle.c - target-side MSVCR80 qsort.
 *
 * The guest comparator is a lifted cdecl function.  It receives two guest
 * pointers and returns a signed integer in eax; the return address pushed
 * below them is the dispatcher sentinel the as-built HLE has always used.
 *
 * The as-built implementation kept a thread-local 256-byte guest scratch
 * block, which silently refused every element wider than 256 bytes.  game.dll's
 * qsort call site at 0x6F039AEA pushes width 0x228 (552), so that was a real
 * skipped sort, not a theoretical edge case.  Here the block comes from the
 * shim's guest heap for the duration of one call, so the element size is not
 * capped and two guest threads sorting at the same time cannot overwrite each
 * other's pivot element.
 *
 * The as-built insertion loop shifted the previous element only when the
 * comparator returned a positive value.  A standard qsort comparator returns
 * negative when the first argument sorts before the second, so that loop
 * produced descending order (and dropped elements on the first comparison).
 * This slice follows the CRT contract: compare the pending element against its
 * predecessor, shift while the predecessor sorts after it, and stop at the
 * first predecessor that does not.
 *
 * CP-0 / W1a (docs/research/CP0_PROFILE_PERF_2026-12-13.md §11.4): the same
 * comparison sequence and the same final array, but the per-comparison
 * overhead is cut without changing the resulting order.  game.dll sorts up to
 * 10 000 pointers per call (0x6F18B8E0), so the old per-comparison dispatcher
 * hash probe, three stack-range validations and two guest_copy validations per
 * shift dominated the call.  Now:
 *
 *   - the comparator is resolved once; wc3_dispatch_resolved() keeps the
 *     CPU.disp_depth/pending contract but skips the HLE-window check and the
 *     lift hash probe on every comparison;
 *   - the 12-byte cdecl frame is validated once, not once per push;
 *   - the scan only compares; the shift happens after it.  A short width == 4
 *     tail (<= 8 elements) uses the rd32/wr32 loop, a longer one uses one
 *     overlapping wc3_legacy_guest_move for the whole [j, i) block.  The
 *     comparator always sees the untouched prefix, so its inputs and the
 *     final array (including equal-key order) stay identical.
 */
#include "sort_hle.h"

#include <stdint.h>

#include "cpu.h"
#include "direct_call.h"
#include "hle_bridge.h"
#include "wc3_perf_counters.h"

#define DISPATCH_RETURN 0x7EFFFFF1u

/* Invoke the guest comparator with a cdecl frame:
 *   [esp + 0]  dispatcher sentinel
 *   [esp + 4]  pending element (first argument)
 *   [esp + 8]  predecessor (second argument)
 * One range check covers the whole frame.  Returns 0 when the frame cannot be
 * written (the caller then aborts the sort without touching CPU.eax). */
static int sort_compare(CPU *c, uint32_t compare, wc3_lifted_fn compare_fn,
                        uint32_t pending, uint32_t predecessor,
                        int32_t *result)
{
    const uint32_t saved = c->esp;
    if (saved < 12u || !wc3_legacy_guest_ok(saved - 12u, 12u)) return 0;
    const uint32_t frame = saved - 12u;
    wc3_legacy_wr32g(frame + 0u, DISPATCH_RETURN);
    wc3_legacy_wr32g(frame + 4u, pending);
    wc3_legacy_wr32g(frame + 8u, predecessor);
    c->esp = frame;
    if (compare_fn)
        wc3_dispatch_resolved(c, compare_fn);
    else
        dispatch(c, compare);
    c->esp = saved;
    *result = (int32_t)c->eax;
    return 1;
}

/* Move [j, i) one element right.  This is exactly the set of words the old
 * shift-as-you-go loop had already moved when a comparison failed, so even
 * the failure path leaves the array in the same state. */
static void sort_shift(uint32_t base, uint32_t i, uint32_t j,
                       uint32_t width, int word_elements)
{
    const uint32_t tail = i - j;
    if (!tail) return;
    if (word_elements && tail <= 8u) {
        for (uint32_t k = i; k > j; k--)
            wc3_legacy_wr32g(base + k * 4u,
                             wc3_legacy_rd32g(base + (k - 1u) * 4u));
    } else {
        wc3_legacy_guest_move(base + (j + 1u) * width,
                              base + j * width, tail * width);
    }
}

static void h_qsort(CPU *c)
{
    const uint32_t base = wc3_legacy_arg32(c, 0);
    const uint32_t count = wc3_legacy_arg32(c, 1);
    const uint32_t width = wc3_legacy_arg32(c, 2);
    const uint32_t compare = wc3_legacy_arg32(c, 3);

    if (!base || count < 2u || !width ||
        count > UINT32_MAX / width ||
        !wc3_legacy_guest_ok(base, count * width)) {
        c->eax = 0;
        return;
    }

    /* Resolve the comparator once.  A NULL result means the target is an HLE
     * thunk or an unknown VA; those keep the full dispatch() path per
     * comparison, so the change cannot alter behaviour for such callers. */
    const wc3_lifted_fn compare_fn =
        compare ? wc3_dispatch_resolve(compare) : NULL;

    const uint32_t scratch = wc3_legacy_guest_alloc0(width);
    if (!scratch) {
        c->eax = 0;
        return;
    }

    /* The whole [base, base + count*width) array was accepted above, so the
     * shifts below are inside a range the validator already accepted.  The
     * scratch pivot lives in the guest heap and is valid for this call. */
    const int word_elements = width == sizeof(uint32_t);

    /* W0: calls that actually sort and the elements they move.  A rejected
     * call returns above, so the ratio `elems / calls` is not skewed by it. */
    WC3_PC(WC3_PC_QSORT_CALLS);
    WC3_PC_ADD(WC3_PC_QSORT_ELEMS, (unsigned long long)count);

    for (uint32_t i = 1; i < count; i++) {
        if (word_elements) {
            wc3_legacy_wr32g(scratch, wc3_legacy_rd32g(base + i * 4u));
        } else {
            wc3_legacy_guest_copy(scratch, base + i * width, width);
        }
        uint32_t j = i;
        while (j > 0) {
            int32_t cmp = 0;
            WC3_PC(WC3_PC_QSORT_CMPS);
            if (!sort_compare(c, compare, compare_fn, scratch,
                              base + (j - 1u) * width, &cmp)) {
                sort_shift(base, i, j, width, word_elements);
                wc3_legacy_guest_free(scratch);
                c->eax = 0;
                return;
            }
            if (cmp >= 0) break;
            j--;
        }
        sort_shift(base, i, j, width, word_elements);
        if (word_elements)
            wc3_legacy_wr32g(base + j * 4u, wc3_legacy_rd32g(scratch));
        else
            wc3_legacy_guest_copy(base + j * width, scratch, width);
    }

    wc3_legacy_guest_free(scratch);
    c->eax = 0;
}

typedef struct SortOverride {
    const char *name;
    void (*impl)(CPU *c);
} SortOverride;

static const SortOverride g_overrides[] = {
    { "qsort", h_qsort },
};

int msvcr80_sort_install(void)
{
    for (unsigned i = 0; i < sizeof g_overrides / sizeof g_overrides[0]; i++) {
        if (wc3_legacy_hle_override("MSVCR80.dll", g_overrides[i].name,
                                    g_overrides[i].impl) != 0)
            return -1;
    }
    return (int)(sizeof g_overrides / sizeof g_overrides[0]);
}

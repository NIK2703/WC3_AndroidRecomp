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
 *
 * CP-0 / W1b (same document): the loop above is a stable insertion sort only
 * when the comparator answers 0 on ties - it stops at the first predecessor
 * that does not sort after the pending element.  The comparator at the hot
 * call never answers 0 (it returns -1 in both directions for two records with
 * the same key and depth), so the loop REVERSES such twins instead of keeping
 * their order.  The permutation this build ships is therefore neither
 * MSVCR80's nor "stable": the CRT qsort is an unstable quicksort
 * (tools/msvcr80_qsort_oracle.py runs the real bytes and shows five equal keys
 * coming out as 1 2 3 4 0), and W1b has to reproduce the loop below, not the
 * CRT's tie order.  T1 is the arbiter for both, and W1b does not change it.
 *
 * So the target is the insertion loop's permutation, not "stability".  For a
 * comparator that is a consistent total preorder the two coincide and a
 * merge emits the same bytes with ~n*log2(n) comparisons instead of ~n^2/4
 * (at n = 300 that is 3 400 against 22 500).  But the comparator at the hot
 * call is not consistent in that sense: 0x6F18AFA0 answers -1 in BOTH
 * directions for two records with the same key and depth, so insertion
 * reverses such twins and a merge that "keeps the left on ties" would not.
 * The merge therefore compares (arriving, placed) and keeps the left on
 * >= 0, which is the insertion decision; and because a comparator that is
 * not a preorder at all can still make the two algorithms diverge (the
 * binary's other width-4 comparator, 0x6F18AF80, does so from n = 9), the
 * merge is enabled per established comparator (sort_merge_verified below),
 * not in general.  The rest of the call sites run the insertion loop and
 * keep the permutation they had before W1b.
 */
#include "sort_hle.h"

#include <stdint.h>

#include "cpu.h"
#include "direct_call.h"
#include "hle_bridge.h"
#include "guest_memory.h"
#include "wc3_perf_counters.h"

#define DISPATCH_RETURN 0x7EFFFFF1u

/* W1b: below this the insertion loop is already a single pass over a run the
 * merge would split anyway, so it keeps the smaller call frame. */
#define SORT_INSERTION_MAX 16u

/* The merge rebuffers half the array in one guest block, so 1 MiB covers a
 * half of 262 144 four-byte elements - an array of up to 524 288.  A longer
 * array, or a failed allocation, falls back to the insertion loop, which
 * produces the same array. */
#define SORT_MERGE_MAX_BYTES (1u << 20)

/* Leaves of the recursion sort in place: below nine elements the merge
 * would split runs the insertion loop already orders in one pass. */
#define SORT_MERGE_LEAF 8u

/* CP-0/W1b: which comparators may take the merge path.
 *
 * A merge can only promise the insertion loop's permutation when the
 * comparator is a total preorder.  That is not true of every comparator in
 * this binary, and T0 keeps the counter-example: 0x6F18AF80 wraps the
 * predicate 0x6F18B420 and normalises it to +1 when the predicate answers 0
 * and -1 otherwise, and with that comparator a merge and the insertion loop
 * already disagree at n = 9
 * ([0,1,2,1,1,1,2,0,0] -> [2,2,1,1,1,1,0,0,0] against
 * [0,0,2,2,1,1,1,1,0]).  Both orders are "correct" for a comparator that
 * cannot order anything, but only one of them is what this build ships, and
 * the sort feeds a draw list.
 *
 * So the merge is enabled per established comparator, not in general:
 *
 *   0x6F18AFA0 - the hot call.  L_6F18B8E0 pushes
 *     (0x6FD5E2C0, min([0x6FD54654], 0x2710), 4, 0x6F18AFA0) at 0x6F18B914,
 *     and 65,95 % of h_qsort's inclusive samples in the 2026-12-13 capture
 *     come from that caller (simpleperf caller tree, base 5,61 % of all
 *     samples).  It reads [obj+4] (int) and [obj+8] (float), answers +1/-1
 *     only, and returns -1 in BOTH directions for two records equal in both
 *     fields; the merge's "compare (arriving, placed), keep the left on
 *     >= 0" rule reproduces that, including the twin reversal.
 *
 * The other 22 qsort call sites in the corpus keep the insertion loop, so
 * their permutation is bit-identical to the build before W1b.  They carry
 * seven other widths (8, 0x10, 0x18, 0x1c, 0x104, 0x108, 0x228) and the
 * other fourteen comparators, one of which is read from a register in two
 * of the sites.  Adding one here requires its tie answer established from
 * the corpus and its layout added to T0; that is the gate, not a preference.
 *
 * The address is a corpus VA and the corpus bases are frozen, but a future
 * relift with a different base would stop matching: the check then fails
 * closed - the call takes the insertion path and keeps the old permutation.
 * The failure mode is a missed optimisation, never a different array. */
static int sort_merge_verified(uint32_t compare)
{
    return compare == 0x6F18AFA0u;
}

/* The comparator frame address is validated once per qsort call: sort_compare()
 * restores c->esp after each dispatch and the guest stack mapping cannot
 * change under the sort any more than the already-accepted array range can,
 * so every comparison in one call uses the same 12-byte frame.  If c->esp ever
 * changes, sort_compare() validates the new address before using it.  The
 * host address of the accepted frame is cached alongside it: g_guest_host_base
 * is fixed before guest code starts, so recomputing frame = base + saved on
 * each comparison only reloads the global and adds the same offset. */
typedef struct {
    uint32_t saved;
    int checked;
    volatile uint32_t *frame_words;
} SortFrame;

/* Invoke the guest comparator with a cdecl frame:
 *   [esp + 0]  dispatcher sentinel
 *   [esp + 4]  pending element (first argument)
 *   [esp + 8]  predecessor (second argument)
 * One range check covers the whole frame.  Returns 0 when the frame cannot be
 * written (the caller then aborts the sort without touching CPU.eax). */
static int sort_compare(CPU *c, SortFrame *frame_ok, uint32_t compare,
                        wc3_lifted_fn compare_fn,
                        uint32_t pending, uint32_t predecessor,
                        int32_t *result)
{
    const uint32_t saved = c->esp;
    if (!frame_ok->checked || frame_ok->saved != saved) {
        if (saved < 12u || !wc3_guest_ok_fast(saved - 12u, 12u)) return 0;
        frame_ok->saved = saved;
        frame_ok->checked = 1;
        frame_ok->frame_words =
            (volatile uint32_t *)(uintptr_t)guest_host_ptr(saved - 12u);
    }
    const uint32_t frame = saved - 12u;
    volatile uint32_t *words = frame_ok->frame_words;
    words[0] = DISPATCH_RETURN;
    words[1] = pending;
    words[2] = predecessor;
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
        volatile uint32_t *array =
            (volatile uint32_t *)(uintptr_t)guest_host_ptr(base);
        for (uint32_t k = i; k > j; k--) array[k] = array[k - 1u];
    } else {
        wc3_legacy_guest_move(base + (j + 1u) * width,
                              base + j * width, tail * width);
    }
}

/* Stable insertion sort of [lo, lo + count), used for short arrays and for
 * the leaves of the merge.  `scratch` is one element wide.  Returns 0 when
 * the comparator frame cannot be written (broken guest stack); the prefix
 * already shifted then matches what the old shift-as-you-go loop had moved. */
static int sort_insertion_range(CPU *c, SortFrame *frame_ok,
                                uint32_t base, uint32_t lo,
                                uint32_t count, uint32_t width,
                                uint32_t compare, wc3_lifted_fn compare_fn,
                                uint32_t scratch, int word_elements)
{
    for (uint32_t i = 1u; i < count; i++) {
        const uint32_t src = base + (lo + i) * width;
        if (word_elements) {
            *(volatile uint32_t *)(uintptr_t)guest_host_ptr(scratch) =
                *(const volatile uint32_t *)(uintptr_t)guest_host_ptr(src);
        } else {
            wc3_legacy_guest_copy(scratch, src, width);
        }
        uint32_t j = i;
        while (j > 0u) {
            int32_t cmp = 0;
            WC3_PC(WC3_PC_QSORT_CMPS);
            if (!sort_compare(c, frame_ok, compare, compare_fn, scratch,
                              base + (lo + j - 1u) * width, &cmp)) {
                sort_shift(base + lo * width, i, j, width, word_elements);
                return 0;
            }
            if (cmp >= 0) break;
            j--;
        }
        sort_shift(base + lo * width, i, j, width, word_elements);
        if (word_elements)
            *(volatile uint32_t *)(uintptr_t)guest_host_ptr(
                base + (lo + j) * width) =
                *(const volatile uint32_t *)(uintptr_t)guest_host_ptr(
                    scratch);
        else
            wc3_legacy_guest_copy(base + (lo + j) * width, scratch, width);
    }
    return 1;
}

/* W1b: merge sort that reproduces the insertion loop's decisions.
 *
 * The framing that looks obvious ("both are stable, a stable order is
 * unique") is wrong for the comparator this runs with, and the corpus says
 * why: 0x6F18AFA0 compares [obj+4] as an integer and [obj+8] as a float and
 * returns only +1 or -1 - never 0.  For two records equal in both fields it
 * returns -1 in BOTH directions, so it is not antisymmetric and there is no
 * "stable order" to preserve: the order is whatever the algorithm does.  The
 * shipped insertion loop puts each arriving twin in front of those already
 * placed, i.e. it reverses them.
 *
 * The merge therefore makes the SAME decision instead of being "stable": it
 * compares (arriving right head, placed left head) and keeps the left slot
 * when the answer is >= 0.  For a consistent comparator that is exactly the
 * stable rule; for 0x6F18AFA0 it also reproduces the twin reversal.  A
 * different rule (the stable "keep the left on cmp <= 0") produces the same
 * array on a consistent comparator and a different one here.
 *
 * Only that comparator is admitted (sort_merge_verified above) and only with
 * width 4, which is the shape the verified call site uses; the copy is then
 * one rd32/wr32 per element and no guest_move.
 *
 * The split is top-down and always at count/2, so the rebuffered left run
 * never exceeds the count/2-element block allocated by h_qsort().  A bottom-up
 * pass cannot make that promise: it pairs runs of step elements, and the
 * largest step below count is up to count-1, so `count = 100` would rebuffer
 * 64 elements into a 50-element block.  The write cursor never passes the read
 * cursor: d = lo + l + (r - mid), so d < r while the right run is still read.
 *
 * Leaves of SORT_MERGE_LEAF elements use the insertion loop, which takes the
 * same decision; `buf` is one element wide there.
 *
 * Both helpers return 0 when the comparator frame cannot be written (broken
 * guest stack); the array then holds every input element but is only
 * partially ordered.
 *
 * sort_merge_runs() merges the two adjacent sorted runs [lo, mid) and
 * [mid, hi); the left run is rebuffered, so the result can be written from
 * `lo` onwards. */
static int sort_merge_runs(CPU *c, SortFrame *frame_ok,
                           uint32_t base, uint32_t lo, uint32_t mid,
                           uint32_t hi, uint32_t compare,
                           wc3_lifted_fn compare_fn, uint32_t buf)
{
    const uint32_t left = mid - lo;
    volatile uint32_t *array =
        (volatile uint32_t *)(uintptr_t)guest_host_ptr(base);
    volatile uint32_t *tmp =
        (volatile uint32_t *)(uintptr_t)guest_host_ptr(buf);
    for (uint32_t k = 0u; k < left; k++) tmp[k] = array[lo + k];

    uint32_t l = 0u, r = mid, d = lo;
    while (l < left && r < hi) {
        int32_t cmp = 0;
        WC3_PC(WC3_PC_QSORT_CMPS);
        /* Ask the question the insertion loop asks: does the ARRIVING
         * element sort before the one already in place?  Insertion moves the
         * arriving element left only while cmp < 0, so "cmp >= 0" means
         * "leave it" and the left run keeps the slot.  The argument order is
         * not cosmetic: 0x6F18AFA0 answers -1 both ways for twins, and
         * passing (placed, arriving) would put them in the opposite order. */
        if (!sort_compare(c, frame_ok, compare, compare_fn,
                          base + r * 4u, buf + l * 4u, &cmp))
            return 0;
        if (cmp >= 0) {
            array[d] = tmp[l];
            l++;
        } else {
            if (d != r) array[d] = array[r];
            r++;
        }
        d++;
    }
    while (l < left) {   /* the right run is already in place */
        array[d] = tmp[l];
        l++;
        d++;
    }
    return 1;
}

static int sort_merge(CPU *c, SortFrame *frame_ok,
                      uint32_t base, uint32_t lo, uint32_t count,
                      uint32_t compare, wc3_lifted_fn compare_fn,
                      uint32_t buf)
{
    if (count < 2u) return 1;
    if (count <= SORT_MERGE_LEAF)
        return sort_insertion_range(c, frame_ok, base, lo, count, 4u,
                                    compare, compare_fn, buf, 1);
    const uint32_t half = count / 2u;
    if (!sort_merge(c, frame_ok, base, lo, half, compare, compare_fn, buf))
        return 0;
    if (!sort_merge(c, frame_ok, base, lo + half, count - half, compare,
                    compare_fn, buf))
        return 0;
    return sort_merge_runs(c, frame_ok, base, lo, lo + half, lo + count,
                           compare, compare_fn, buf);
}

static void h_qsort(CPU *c)
{
    const uint32_t base = wc3_legacy_arg32(c, 0);
    const uint32_t count = wc3_legacy_arg32(c, 1);
    const uint32_t width = wc3_legacy_arg32(c, 2);
    const uint32_t compare = wc3_legacy_arg32(c, 3);

    if (!base || count < 2u || !width ||
        count > UINT32_MAX / width ||
        !wc3_guest_ok_fast(base, count * width)) {
        c->eax = 0;
        return;
    }

    /* Resolve the comparator once.  A NULL result means the target is an HLE
     * thunk or an unknown VA; those keep the full dispatch() path per
     * comparison, so the change cannot alter behaviour for such callers. */
    const wc3_lifted_fn compare_fn =
        compare ? wc3_dispatch_resolve(compare) : NULL;

    /* The whole [base, base + count*width) array was accepted above, so the
     * moves below are inside a range the validator already accepted. */
    const int word_elements = width == sizeof(uint32_t);
    SortFrame frame_ok = { 0u, 0, NULL };

    /* W0: calls that actually sort and the elements they move.  A rejected
     * call returns above, so the ratio `elems / calls` is not skewed by it. */
    WC3_PC(WC3_PC_QSORT_CALLS);
    WC3_PC_ADD(WC3_PC_QSORT_ELEMS, (unsigned long long)count);

    /* W1b: the merge runs only for the comparator whose tie behaviour was
     * established from the corpus, and only for the width that call site
     * uses.  Everything else takes the insertion loop below, so its
     * permutation is bit-identical to the build before W1b. */
    if (count > SORT_INSERTION_MAX && word_elements &&
        sort_merge_verified(compare)) {
        const uint32_t half = (count + 1u) / 2u;
        if (half <= SORT_MERGE_MAX_BYTES / sizeof(uint32_t)) {
            const uint32_t buf = wc3_legacy_guest_alloc0(half * sizeof(uint32_t));
            if (buf) {
                /* W0/W1b split: this call is on the merge path even if the
                 * guest comparator later aborts it mid-way, which is what the
                 * reader needs to know (a gate that never fires and a merge
                 * that is not faster look identical in the totals). */
                WC3_PC(WC3_PC_QSORT_MERGE);
                WC3_PC_ADD(WC3_PC_QSORT_MERGE_ELEMS, (unsigned long long)count);
                (void)sort_merge(c, &frame_ok, base, 0u, count, compare,
                                 compare_fn, buf);
                wc3_legacy_guest_free(buf);
                c->eax = 0;
                return;
            }
        }
    }

    const uint32_t scratch = wc3_legacy_guest_alloc0(width);
    if (!scratch) {
        c->eax = 0;
        return;
    }

    /* The pivot scratch lives in the guest heap and is valid for this call. */
    (void)sort_insertion_range(c, &frame_ok, base, 0u, count, width, compare,
                               compare_fn, scratch, word_elements);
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

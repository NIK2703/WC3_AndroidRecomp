/*
 * selection_profile.c - lazy, per-world selector for the WC3_SELECTION_DUAL
 * corpus.
 *
 * One hidden atomic word carries the per-session decision and two markers:
 *
 *   bits 0..1  PROVISIONAL (0), ORIG (1), SEL (2)
 *   bit  4     READY_BIT, set only after the world's slots are ready
 *              (L_6F2A01D0 success or save restore L_6F29DFB0 success)
 *   bit  5     NET_BIT, sticky network veto for the process lifetime
 *
 * A separate atomic word records the layout of the persistent structures
 * currently built in guest memory.  The wrappers never use it to pick a body:
 * before the commit they always run the exact OFF body, which is the layout
 * those structures were built with.  When a solo world commits SEL, the
 * persistent selection structures are rebuilt into the 40-entry layout
 * *before* the first ON body runs, and the layout word changes only after the
 * rebuild succeeds.  On the next world the old structures are torn down under
 * the old layout and rebuilt under OFF before any affected call runs.
 *
 * There is no fail-closed abort: a rejected world simply stays on ORIG, and a
 * socket racing a commit either forces ORIG or is refused after SEL.
 *
 * This unit is compiled in the adaptive WC3_SELECTION_DUAL product build.
 * It takes no locks, keeps no TLS and emits no diagnostics unless both
 * WC3_DEBUG and WC3_DEBUG_SELECTION are enabled.
 */
#include "selection_profile.h"
#include "selection.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "guest_memory.h"
#include "wc3_debug.h"

#if WC3_DEBUG && WC3_DEBUG_SELECTION
#include <stdio.h>
#define SD_DEBUG(...)                                                         \
    do {                                                                      \
        fprintf(stderr, "[select24] " __VA_ARGS__);                           \
        fflush(stderr);                                                       \
    } while (0)
#else
#define SD_DEBUG(...) ((void)0)
#endif

/* Fixed guest-state addresses used by the lazy commit (1.27.1.7085). */
#define SD_WORLD_PTR_VA       0x6FD687A8u
#define SD_WORLD_FIELD_COUNTER 0x2BCu
#define SD_WORLD_FIELD_TOTAL   0x54u
#define SD_WORLD_FIELD_SLOTS   0x58u
#define SD_WORLD_FIELD_LOCAL   0x28u
#define SD_SLOT_FIELD_STATE    0x268u
#define SD_SLOT_FIELD_ACTIVE   0x270u
#define SD_WORLD_MIN_SIZE      0x2C4u
#define SD_SLOT_MIN_SIZE       0x274u
#define SD_SLOTS               12u

/* Guest state of the selection manager.  The manager is a fixed global and
 * its PrClGen pool lives at +0x638; the pool's element stride changes from
 * 0x108 (OFF) to 0x2C8 (SEL) and its block capacity is 0x40 in both
 * layouts.  None of the other fields of the 0x978-byte manager differ
 * between the OFF and SEL constructor bodies: L_6F157610 differs only in
 * the stride constant pushed to L_6F06A270 for this pool.
 *
 * L_6F157610 and the stock teardown/recreate path (L_6F053110/L_6F05320E/
 * L_6F04EEC0) must not be called on a live manager: the full constructor
 * resets built subobjects, and the teardown tail frees the Storm arenas that
 * still back the loaded world and its descriptor cache.  The layout switch
 * therefore reinitialises only the embedded pool header in place with the
 * layout-neutral L_6F06A270(ecx=pool, stride, cap; stdcall ret 8), and only
 * when every pool field is empty so no old-stride block or element can be
 * lost, reused with the wrong stride, or leaked while still referenced. */
#define SD_SEL_MANAGER_VA      0x6FD53A48u
#define SD_SEL_OWNER_VA        0x6FD3C82Cu
#define SD_SEL_OWNER_SIZE      0x8Cu
#define SD_SEL_MANAGER_SIZE    0x978u
#define SD_SEL_POOL_STRIDE_OFF 0x108u
#define SD_SEL_POOL_STRIDE_SEL 0x2C8u
#define SD_SEL_MANAGER_POOL    0x638u
#define SD_SEL_POOL_STRIDE_AT  0x638u /* pool+0x00: element stride */
#define SD_SEL_POOL_COUNT_AT   0x63Cu /* pool+0x04: block capacity */
#define SD_SEL_POOL_COUNT      0x40u
#define SD_SEL_POOL_BLOCKS_AT  0x640u /* pool+0x08: allocated block count */
#define SD_SEL_POOL_BLOCKLIST_AT 0x644u /* pool+0x0c: block list head */
#define SD_SEL_POOL_NEXT_AT    0x648u /* pool+0x10: free chain in block */
#define SD_SEL_POOL_FREELIST_AT 0x64Cu /* pool+0x14: returned elements */
#define SD_SEL_POOL_ACTIVE_AT  0x650u /* pool+0x18: live elements */
#define SD_SEL_POOL_TOTAL_AT   0x654u /* pool+0x1c: constructed elements */
#define SD_SEL_POOL_HEADER_SIZE 0x20u

/* L_6F06A270 initialises the pool header at ecx: stride=max(arg1,4),
 * cap=max(arg2,1), and zeroes +0x08/+0x0c/+0x10.  It leaves +0x14/+0x18/
 * +0x1c alone, which is why the caller requires the whole header empty. */
#define SD_SEL_POOL_INIT       0x6F06A270u
#define SD_SEL_POOL_INIT_RET   0x6F157A3Bu /* real call site inside L_6F157610 */
#define SD_SEL_POOL_INIT_STACK 12u        /* return address + two dwords */

/* Save-stream width marker lives in the third dword of slot 0. */
#define SD_STREAM_MARKER       0x57430000u
#define SD_STREAM_MARKER_MASK  0xFFFFFF00u
#define SD_STREAM_MARKER_OFF   0x34u
#define SD_STREAM_HDR_SIZE     0x18u
#define SD_STREAM_FIELD_BASE   0x04u
#define SD_STREAM_FIELD_WINST  0x08u
#define SD_STREAM_FIELD_WINSZ  0x0Cu
#define SD_STREAM_FIELD_TOTAL  0x10u
#define SD_STREAM_FIELD_CURSOR 0x14u

/* Provider tags are the big-endian numeric ASCII constants used by the
 * lifted guest code. */
#define SD_TAG_LOOP 0x4C4F4F50u
#define SD_TAG_BNET 0x424E4554u
#define SD_TAG_TCPN 0x5443504Eu
#define SD_TAG_NONE 0x4E4F4E45u

/* Slot 0xE provider object vtables (confirmed from the lifted corpus). */
#define SD_VT_LOOP  0x6FBDAB2Cu
#define SD_VT_BNET  0x6FBDAC28u
#define SD_VT_TCPN  0x6FBDACFCu

/* One hidden word in .bss.  The generated wrappers reference this symbol
 * directly; no accessor call sits on the already-committed fast path. */
#if defined(__GNUC__)
__attribute__((visibility("hidden"), aligned(64)))
#endif
_Atomic uint32_t wc3_sel_state;

static _Atomic uint32_t g_provider_kind;
static _Atomic uint32_t g_replay_seen;
static _Atomic uint32_t g_layout;
static uint32_t g_profile_cap;

static uint32_t sd_parse_cap_env(const char *value)
{
    if (value == NULL || value[0] == '\0')
        return 0u;
    if (value[0] == '1' && value[1] == '2' && value[2] == '\0')
        return 12u;
    if (value[0] == '2' && value[1] == '4' && value[2] == '\0')
        return 24u;
    if (value[0] == '4' && value[1] == '0' && value[2] == '\0')
        return 40u;
    return 0u;
}

void wc3_sel_profile_boot_check(void)
{
    const char *value;
    uint32_t cap;

    if (g_profile_cap != 0u)
        return;
    value = getenv("WC3_SELECTION_CAP");
    cap = sd_parse_cap_env(value);
    if (cap != 24u && cap != 40u) {
        /* Absent (default 12), explicit 12 or invalid: commit ORIG without
         * consulting wc3_sel_cap(), whose contract refuses anything but
         * 24/40. */
        g_profile_cap = 12u;
        atomic_store_explicit(&wc3_sel_state, WC3_SD_ORIG,
                              memory_order_release);
        SD_DEBUG("boot: cap=%s -> ORIG\n", value ? value : "unset");
        return;
    }
    g_profile_cap = cap;
    atomic_store_explicit(&wc3_sel_state, WC3_SD_PROVISIONAL,
                          memory_order_release);
    SD_DEBUG("boot: cap=%u -> provisional (lazy world commit)\n",
             (unsigned)cap);
}

/* Integer register/flag state of the affected caller.  Only the integer
 * state is preserved across the rebuild call; x87/XMM are caller-saved at
 * every patch point in the lifted corpus. */
typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi, eip;
    uint32_t cf, zf, sf, of, pf, af;
} SdCpuState;

static void sd_save_cpu(CPU *c, SdCpuState *s)
{
    s->eax = c->eax;
    s->ecx = c->ecx;
    s->edx = c->edx;
    s->ebx = c->ebx;
    s->esp = c->esp;
    s->ebp = c->ebp;
    s->esi = c->esi;
    s->edi = c->edi;
    s->eip = c->eip;
    s->cf = c->cf;
    s->zf = c->zf;
    s->sf = c->sf;
    s->of = c->of;
    s->pf = c->pf;
    s->af = c->af;
}

static void sd_restore_cpu(CPU *c, const SdCpuState *s)
{
    c->eax = s->eax;
    c->ecx = s->ecx;
    c->edx = s->edx;
    c->ebx = s->ebx;
    c->esp = s->esp;
    c->ebp = s->ebp;
    c->esi = s->esi;
    c->edi = s->edi;
    c->eip = s->eip;
    c->cf = s->cf;
    c->zf = s->zf;
    c->sf = s->sf;
    c->of = s->of;
    c->pf = s->pf;
    c->af = s->af;
}

/*
 * Call L_6F06A270 through the guest dispatcher to reinitialise the embedded
 * pool header, preserving the caller's integer state.  The callee is stdcall
 * (ret 8): the stack is [ret][stride][cap] at entry, with ecx = pool.  The
 * caller has already verified that the pool is empty and that the whole
 * three-dword call frame lies in mapped guest stack memory.
 */
static int sd_dispatch_pool_init(CPU *c, uint32_t pool, uint32_t stride,
                                 uint32_t cap)
{
    SdCpuState saved;

    if (c->esp < SD_SEL_POOL_INIT_STACK)
        return 0;
    if (!wc3_guest_ok_fast(c->esp - SD_SEL_POOL_INIT_STACK,
                           SD_SEL_POOL_INIT_STACK))
        return 0;
    if (!wc3_guest_ok_fast(pool, 8u))
        return 0;

    sd_save_cpu(c, &saved);
    c->ecx = pool;
    push32(c, cap);
    push32(c, stride);
    push32(c, SD_SEL_POOL_INIT_RET);
    dispatch(c, SD_SEL_POOL_INIT);
    sd_restore_cpu(c, &saved);
    return 1;
}

static int sd_manager_valid(uint32_t owner, uint32_t manager)
{
    return owner != 0u && wc3_guest_ok_fast(owner, SD_SEL_OWNER_SIZE) &&
           manager != 0u &&
           wc3_guest_ok_fast(manager, SD_SEL_MANAGER_SIZE);
}

/* The pool is embedded at manager+0x638: its first dword is the element
 * stride (0x108 OFF / 0x2C8 SEL) and its second dword is the 0x40-element
 * block capacity written by L_6F06A270.  Verify the whole pool header is
 * readable before trusting either word. */
static int sd_manager_pool_ok(uint32_t manager, uint32_t want)
{
    if (!wc3_guest_ok_fast(manager, SD_SEL_MANAGER_SIZE))
        return 0;
    if (!wc3_guest_ok_fast(manager + SD_SEL_MANAGER_POOL, 8u))
        return 0;
    return rd32(manager + SD_SEL_POOL_STRIDE_AT) == want &&
           rd32(manager + SD_SEL_POOL_COUNT_AT) == SD_SEL_POOL_COUNT;
}

/* True only when the pool has never held or currently holds any block or
 * element.  L_6F06A270 rewrites stride/cap and clears +0x08/+0x0c/+0x10 but
 * does not touch +0x14/+0x18/+0x1c; any non-zero field means old-stride
 * blocks, a free list, or live elements remain, so reinitialising the header
 * would corrupt or lose them. */
static int sd_manager_pool_empty(uint32_t manager)
{
    if (!wc3_guest_ok_fast(manager, SD_SEL_MANAGER_SIZE))
        return 0;
    if (!wc3_guest_ok_fast(manager + SD_SEL_MANAGER_POOL,
                           SD_SEL_POOL_HEADER_SIZE))
        return 0;
    return rd32(manager + SD_SEL_POOL_BLOCKS_AT) == 0u &&
           rd32(manager + SD_SEL_POOL_BLOCKLIST_AT) == 0u &&
           rd32(manager + SD_SEL_POOL_NEXT_AT) == 0u &&
           rd32(manager + SD_SEL_POOL_FREELIST_AT) == 0u &&
           rd32(manager + SD_SEL_POOL_ACTIVE_AT) == 0u &&
           rd32(manager + SD_SEL_POOL_TOTAL_AT) == 0u;
}

static void sd_latch_orig(void)
{
    uint32_t cur = atomic_load_explicit(&wc3_sel_state, memory_order_acquire);

    for (;;) {
        uint32_t upd = (cur & ~WC3_SD_PROFILE_MASK) | WC3_SD_ORIG;

        if (atomic_compare_exchange_weak_explicit(
                &wc3_sel_state, &cur, upd, memory_order_acq_rel,
                memory_order_acquire))
            return;
    }
}

/*
 * Switch the embedded selection pool to `layout` in place and publish the
 * layout only after the guest call returns with the manager/owner unchanged
 * and the pool header verified.  No manager-wide constructor or teardown
 * runs: those free the loaded world's arenas or reset live subobjects.
 */
static int sd_rebuild_layout(CPU *c, uint32_t layout)
{
    uint32_t owner;
    uint32_t manager;
    uint32_t want;
    uint32_t old_layout;

    want = layout == WC3_SD_LAYOUT_SEL ? SD_SEL_POOL_STRIDE_SEL
                                       : SD_SEL_POOL_STRIDE_OFF;
    old_layout = atomic_load_explicit(&g_layout, memory_order_acquire);

    if (!wc3_guest_ok_fast(GVA(SD_SEL_MANAGER_VA), 4u) ||
        !wc3_guest_ok_fast(GVA(SD_SEL_OWNER_VA), 4u))
        return 0;
    owner = rd32(GVA(SD_SEL_OWNER_VA));
    manager = rd32(GVA(SD_SEL_MANAGER_VA));

    if (old_layout == layout && sd_manager_valid(owner, manager) &&
        sd_manager_pool_ok(manager, want))
        return 1;

    /* No live manager means there is nothing built in the old layout to tear
     * down; the next construction under the current profile builds the
     * requested layout.  Returning to OFF can therefore be published without
     * a guest call. */
    if (manager == 0u && layout == WC3_SD_LAYOUT_OFF) {
        atomic_store_explicit(&g_layout, layout, memory_order_release);
        SD_DEBUG("layout rebuild: %s manager=0\n",
                 layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF");
        return 1;
    }
    if (c == NULL || !sd_manager_valid(owner, manager))
        return 0;
    if (!sd_manager_pool_empty(manager)) {
        SD_DEBUG("layout rebuild: %s manager=%08X pool not empty "
                 "blocks=%u/%08X/%08X free=%08X active=%u total=%u -> fail\n",
                 layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF",
                 (unsigned)manager,
                 (unsigned)rd32(manager + SD_SEL_POOL_BLOCKS_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_BLOCKLIST_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_NEXT_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_FREELIST_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_ACTIVE_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_TOTAL_AT));
        return 0;
    }
    SD_DEBUG("layout rebuild: %s manager=%08X pool empty, "
             "L_6F06A270 stride=%08X cap=%u\n",
             layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF",
             (unsigned)manager, (unsigned)want,
             (unsigned)SD_SEL_POOL_COUNT);
    if (!sd_dispatch_pool_init(c, manager + SD_SEL_MANAGER_POOL, want,
                               SD_SEL_POOL_COUNT))
        return 0;

    /* L_6F06A270 is layout-neutral, but any unexpected side effect on the
     * published objects or pool header must prevent publishing the new
     * layout.  The caller turns the failure into sticky ORIG. */
    if (!wc3_guest_ok_fast(GVA(SD_SEL_MANAGER_VA), 4u) ||
        rd32(GVA(SD_SEL_MANAGER_VA)) != manager ||
        !wc3_guest_ok_fast(GVA(SD_SEL_OWNER_VA), 4u) ||
        rd32(GVA(SD_SEL_OWNER_VA)) != owner) {
        SD_DEBUG("layout rebuild: %s manager=%08X/owner=%08X changed -> fail\n",
                 layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF",
                 (unsigned)manager, (unsigned)owner);
        return 0;
    }
    if (!sd_manager_valid(owner, manager) ||
        !sd_manager_pool_ok(manager, want) ||
        !sd_manager_pool_empty(manager)) {
        SD_DEBUG("layout rebuild: %s manager=%08X stride=%08X count=%08X != "
                 "%08X/40 or non-empty -> fail\n",
                 layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF",
                 (unsigned)manager,
                 (unsigned)rd32(manager + SD_SEL_POOL_STRIDE_AT),
                 (unsigned)rd32(manager + SD_SEL_POOL_COUNT_AT),
                 (unsigned)want);
        return 0;
    }
    atomic_store_explicit(&g_layout, layout, memory_order_release);
    SD_DEBUG("layout rebuild: %s manager=%08X stride=%08X cap=%u\n",
             layout == WC3_SD_LAYOUT_SEL ? "OFF->SEL" : "SEL->OFF",
             (unsigned)manager, (unsigned)want,
             (unsigned)SD_SEL_POOL_COUNT);
    return 1;
}

void wc3_sel_profile_session_reset(CPU *c)
{
    uint32_t old = atomic_load_explicit(&wc3_sel_state,
                                        memory_order_relaxed);

    if ((old & (WC3_SD_PROFILE_MASK | WC3_SD_READY_BIT)) != 0u)
        old = atomic_fetch_and_explicit(&wc3_sel_state,
                                        ~(WC3_SD_PROFILE_MASK |
                                          WC3_SD_READY_BIT),
                                        memory_order_acq_rel);
    /* A fresh provisional state has nothing to clear; avoid both RMWs. */
    if (atomic_load_explicit(&g_replay_seen, memory_order_relaxed) != 0u)
        atomic_store_explicit(&g_replay_seen, 0u, memory_order_release);
    /* The old world is torn down under its own layout before this hook is
     * reached.  Rebuild the persistent structures under OFF for the new
     * provisional world; the next commit may switch them back to SEL.  If
     * the OFF rebuild cannot be verified, latch ORIG so this session never
     * exposes an ON body, while preserving the sticky NET_BIT. */
    if (atomic_load_explicit(&g_layout, memory_order_acquire) !=
        WC3_SD_LAYOUT_OFF) {
        if (!sd_rebuild_layout(c, WC3_SD_LAYOUT_OFF)) {
            sd_latch_orig();
            SD_DEBUG("session reset: OFF rebuild failed -> ORIG\n");
        }
    }
    SD_DEBUG("session reset: state=%08X -> %08X layout=%u\n", (unsigned)old,
             (unsigned)atomic_load_explicit(&wc3_sel_state,
                                            memory_order_acquire),
             (unsigned)atomic_load_explicit(&g_layout, memory_order_acquire));
}

void wc3_sel_profile_slots_success(void)
{
    uint32_t state = atomic_load_explicit(&wc3_sel_state,
                                          memory_order_relaxed);

    /* READY_BIT is set once per world; repeated success notices only test
     * the bit and avoid an RMW while the first still publishes it with a
     * release RMW. */
    if ((state & WC3_SD_READY_BIT) == 0u)
        state = atomic_fetch_or_explicit(&wc3_sel_state, WC3_SD_READY_BIT,
                                         memory_order_release) |
                WC3_SD_READY_BIT;
    SD_DEBUG("slots-success: READY set, state=%08X\n", (unsigned)state);
}

void wc3_sel_profile_save_ready(void)
{
    uint32_t state = atomic_load_explicit(&wc3_sel_state,
                                          memory_order_relaxed);

    /* Save/load restores the slots through L_6F29DFB0 instead of
     * L_6F2A01D0.  Publish READY_BIT with the same one-time release RMW. */
    if ((state & WC3_SD_READY_BIT) == 0u)
        state = atomic_fetch_or_explicit(&wc3_sel_state, WC3_SD_READY_BIT,
                                         memory_order_release) |
                WC3_SD_READY_BIT;
    SD_DEBUG("save-ready: READY set, state=%08X\n", (unsigned)state);
}

void wc3_sel_profile_provider_request(CPU *c)
{
    uint32_t tag = c->ecx;
    uint32_t state;

    if (tag == SD_TAG_LOOP || tag == SD_TAG_NONE) {
        SD_DEBUG("provider request: %08X (local)\n", (unsigned)tag);
        return;
    }
    /* NET_BIT is monotonic; only the first remote request needs an RMW.
     * The repeat check only reads the already-published bit. */
    state = atomic_load_explicit(&wc3_sel_state, memory_order_relaxed);
    if ((state & WC3_SD_NET_BIT) == 0u)
        state = atomic_fetch_or_explicit(&wc3_sel_state, WC3_SD_NET_BIT,
                                         memory_order_acq_rel) |
                WC3_SD_NET_BIT;
    SD_DEBUG("provider request: %08X -> NET_BIT, state=%08X\n",
             (unsigned)tag, (unsigned)state);
}

void wc3_sel_profile_provider_set(CPU *c)
{
    uint32_t vt = 0u;
    uint32_t kind = WC3_SD_PROVIDER_UNKNOWN;

    if (wc3_guest_ok_fast(c->esi, 4u)) {
        vt = rd32(c->esi);
        if (vt == SD_VT_LOOP)
            kind = WC3_SD_PROVIDER_LOOP;
        else if (vt == SD_VT_BNET)
            kind = WC3_SD_PROVIDER_BNET;
        else if (vt == SD_VT_TCPN)
            kind = WC3_SD_PROVIDER_TCPN;
    }
    if (atomic_load_explicit(&g_provider_kind, memory_order_relaxed) != kind)
        atomic_store_explicit(&g_provider_kind, kind, memory_order_release);
    SD_DEBUG("provider set: esi=%08X vt=%08X kind=%u\n", (unsigned)c->esi,
             (unsigned)vt, (unsigned)kind);
}

void wc3_sel_profile_provider_clear(void)
{
    if (atomic_load_explicit(&g_provider_kind, memory_order_relaxed) !=
        WC3_SD_PROVIDER_NONE)
        atomic_store_explicit(&g_provider_kind, WC3_SD_PROVIDER_NONE,
                              memory_order_release);
    SD_DEBUG("provider clear\n");
}

void wc3_sel_profile_mark_replay(void)
{
    /* Sticky within a world: repeated replay markers skip the release store. */
    if (atomic_load_explicit(&g_replay_seen, memory_order_relaxed) == 0u)
        atomic_store_explicit(&g_replay_seen, 1u, memory_order_release);
    SD_DEBUG("replay marker\n");
}

/* The slot controller is a dword in the 1.27.1 world: 0 is human, 1..5 are
 * computer/neutral/empty and are written as dwords by L_6F2A0313, L_6F2AD2C0,
 * L_6F29E090 and L_6F2D8690.  Reading only the low byte would classify a
 * controller such as 0x100 as human, so both the count and the local-slot
 * check must use the full dword. */
static int sd_slot_human(uint32_t slot)
{
    return rd32(slot + SD_SLOT_FIELD_STATE) == 0u;
}

/* Evaluate every single-player condition shared with the lazy commit.  The
 * WC3_SELECTION_CAP check stays in sd_commit_allows_sel: the background-pause
 * trigger needs the same solo/network classification at the default 12-unit
 * cap where the profile remains ORIG. */
static int sd_session_is_single_player(uint32_t state, const char **reason)
{
    uint32_t game;
    uint32_t local;
    uint32_t i;
    unsigned humans = 0;
    uint32_t local_slot = 0u;

    *reason = "ok";
    if ((state & WC3_SD_NET_BIT) != 0u) {
        *reason = "net";
        return 0;
    }
    if (atomic_load_explicit(&g_replay_seen, memory_order_acquire) != 0u) {
        *reason = "replay";
        return 0;
    }
    {
        uint32_t kind = atomic_load_explicit(&g_provider_kind,
                                              memory_order_acquire);
        if (kind == WC3_SD_PROVIDER_BNET || kind == WC3_SD_PROVIDER_TCPN ||
            kind == WC3_SD_PROVIDER_UNKNOWN) {
            *reason = "provider";
            return 0;
        }
    }
    if (!wc3_guest_ok_fast(GVA(SD_WORLD_PTR_VA), 4u)) {
        *reason = "world-va";
        return 0;
    }
    game = rd32(GVA(SD_WORLD_PTR_VA));
    if (game == 0u || !wc3_guest_ok_fast(game, SD_WORLD_MIN_SIZE)) {
        *reason = "world";
        return 0;
    }
    if (rd32(game + SD_WORLD_FIELD_COUNTER) != 0x0Cu) {
        *reason = "counter";
        return 0;
    }
    if (rd32(game + SD_WORLD_FIELD_TOTAL) < SD_SLOTS) {
        *reason = "total";
        return 0;
    }
    for (i = 0u; i < SD_SLOTS; ++i) {
        uint32_t slot = rd32(game + SD_WORLD_FIELD_SLOTS + i * 4u);

        if (slot == 0u || !wc3_guest_ok_fast(slot, SD_SLOT_MIN_SIZE)) {
            *reason = "slot-null";
            return 0;
        }
        /* +0x270 is an activity state (0 inactive, 1 active, 2 removed),
         * not a human/computer rank.  Only state==0 counts as a human. */
        if (sd_slot_human(slot))
            ++humans;
    }
    local = rd16(game + SD_WORLD_FIELD_LOCAL);
    if (local >= SD_SLOTS) {
        *reason = "local-index";
        return 0;
    }
    local_slot = rd32(game + SD_WORLD_FIELD_SLOTS + local * 4u);
    if (local_slot == 0u || !wc3_guest_ok_fast(local_slot,
                                                 SD_SLOT_MIN_SIZE) ||
        !sd_slot_human(local_slot)) {
        *reason = "local-state";
        return 0;
    }
    if (rd32(local_slot + SD_SLOT_FIELD_ACTIVE) != 1u) {
        *reason = "local-active";
        return 0;
    }
    if (humans != 1u) {
        *reason = "humans";
        return 0;
    }
    return 1;
}

/* Evaluate every condition of the lazy commit.  Returns 1 only when the
 * adaptive profile may run the 24/40 corpus; every ambiguity is ORIG. */
static int sd_commit_allows_sel(uint32_t state, const char **reason)
{
    *reason = "ok";
    if (g_profile_cap != 24u && g_profile_cap != 40u) {
        *reason = "cap";
        return 0;
    }
    return sd_session_is_single_player(state, reason);
}

int wc3_sel_profile_is_single_player(void)
{
    const uint32_t state = atomic_load_explicit(&wc3_sel_state,
                                                memory_order_acquire);
    const char *reason = "ok";

    return sd_session_is_single_player(state, &reason);
}

uint32_t wc3_sel_profile_commit(CPU *c)
{
    uint32_t state;
    const char *reason = "ok";

    state = atomic_load_explicit(&wc3_sel_state, memory_order_acquire);
    for (;;) {
        uint32_t profile = state & WC3_SD_PROFILE_MASK;
        uint32_t next;
        int allow;

        if (profile != WC3_SD_PROVISIONAL)
            return profile;
        if ((state & WC3_SD_READY_BIT) == 0u) {
            /* Never commit before the slots are ready: run the exact OFF
             * body this time without latching a decision. */
            return WC3_SD_ORIG;
        }

        allow = sd_commit_allows_sel(state, &reason);
        next = (state & ~WC3_SD_PROFILE_MASK) |
               (allow ? WC3_SD_SEL : WC3_SD_ORIG);
        if (atomic_compare_exchange_weak_explicit(
                &wc3_sel_state, &state, next,
                memory_order_acq_rel, memory_order_acquire)) {
            if (allow) {
                /* Rebuild before the caller executes its first ON body.  If
                 * the guest structures are unusable, fall back to ORIG: the
                 * caller still runs exact OFF code for the rest of the
                 * session and no mixed layout is ever exposed. */
                if (!sd_rebuild_layout(c, WC3_SD_LAYOUT_SEL)) {
                    /* Latch ORIG without clearing a NET_BIT that another
                     * thread may set while the rebuild call ran. */
                    sd_latch_orig();
                    SD_DEBUG("commit: rebuild failed -> ORIG\n");
                    return WC3_SD_ORIG;
                }
                SD_DEBUG("commit: SEL cap=%u\n", (unsigned)g_profile_cap);
                return WC3_SD_SEL;
            }
            SD_DEBUG("commit: ORIG veto=%s cap=%u state=%08X\n",
                     reason, (unsigned)g_profile_cap, (unsigned)state);
            return WC3_SD_ORIG;
        }
    }
}

uint32_t wc3_sel_profile_layout(void)
{
    return atomic_load_explicit(&g_layout, memory_order_acquire);
}

int wc3_sel_profile_net_enter(CPU *c, const char *call)
{
    uint32_t state;
    uint32_t old;

    (void)c;
    (void)call;
    /* NET_BIT is sticky and never cleared by session_reset, so repeated
     * sockets after the first one can decide from a plain acquire load. */
    state = atomic_load_explicit(&wc3_sel_state, memory_order_acquire);
    if ((state & WC3_SD_NET_BIT) != 0u) {
        if ((state & WC3_SD_PROFILE_MASK) == WC3_SD_SEL) {
            SD_DEBUG("network blocked: %s refused (profile SEL)\n",
                     call ? call : "?");
            return 1;
        }
        return 0;
    }
    /* All writers of this word are RMW operations after the boot store, so
     * acq_rel suffices to order this bit against the commit CAS. */
    old = atomic_fetch_or_explicit(&wc3_sel_state, WC3_SD_NET_BIT,
                                   memory_order_acq_rel);
    if ((old & WC3_SD_PROFILE_MASK) == WC3_SD_SEL) {
        SD_DEBUG("network blocked: %s refused (profile SEL)\n",
                 call ? call : "?");
        return 1;
    }
    return 0;
}

/* Peek a dword at byte offset `off` from the current stream cursor without
 * advancing or modifying the guest stream and without invoking the refill
 * callback. */
static int sd_stream_peek32(uint32_t stream, uint32_t off, uint32_t *out)
{
    uint32_t base;
    uint32_t win_start;
    uint32_t win_size;
    uint32_t total;
    uint32_t cursor;
    uint64_t pos;
    uint64_t win_end;
    uint64_t addr;

    if (!wc3_guest_ok_fast(stream, SD_STREAM_HDR_SIZE))
        return 0;
    base = rd32(stream + SD_STREAM_FIELD_BASE);
    win_start = rd32(stream + SD_STREAM_FIELD_WINST);
    win_size = rd32(stream + SD_STREAM_FIELD_WINSZ);
    total = rd32(stream + SD_STREAM_FIELD_TOTAL);
    cursor = rd32(stream + SD_STREAM_FIELD_CURSOR);

    pos = (uint64_t)cursor + (uint64_t)off;
    if (pos + 4u > (uint64_t)total)
        return 0;
    win_end = (uint64_t)win_start + (uint64_t)win_size;
    if (pos < (uint64_t)win_start || pos + 4u > win_end)
        return 0;
    addr = (uint64_t)base + (pos - (uint64_t)win_start);
    if (addr > 0xFFFFFFFFu || addr + 4u > 0x100000000ull)
        return 0;
    if (!wc3_guest_ok_fast((uint32_t)addr, 4u))
        return 0;
    *out = rd32((uint32_t)addr);
    return 1;
}

int wc3_sel_profile_marker_is_sel(uint32_t marker)
{
    uint32_t cap = marker & 0xFFu;

    return ((marker & SD_STREAM_MARKER_MASK) == SD_STREAM_MARKER) &&
                    (cap == 24u || cap == 40u)
                ? 1
                : 0;
}

uint32_t wc3_sel_profile_peek_save_marker(uint32_t stream)
{
    uint32_t marker = 0u;

    if (!sd_stream_peek32(stream, SD_STREAM_MARKER_OFF, &marker))
        return WC3_SD_MARKER_UNKNOWN;
    return wc3_sel_profile_marker_is_sel(marker) ? WC3_SD_MARKER_PRESENT
                                                  : WC3_SD_MARKER_ABSENT;
}

uint32_t wc3_sel_profile_check_save_marker(uint32_t stream)
{
    uint32_t state = atomic_load_explicit(&wc3_sel_state,
                                          memory_order_acquire);
    uint32_t profile = state & WC3_SD_PROFILE_MASK;
    uint32_t marker = wc3_sel_profile_peek_save_marker(stream);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    const char *name = marker == WC3_SD_MARKER_PRESENT ? "present"
                      : marker == WC3_SD_MARKER_ABSENT  ? "absent"
                                                        : "unknown";
#endif

    if (profile == WC3_SD_SEL) {
        /* The 40-entry layout expects the 24/40 marker. */
        if (marker == WC3_SD_MARKER_PRESENT) {
            SD_DEBUG("save load: profile=SEL marker=present -> allow\n");
            return WC3_SD_SAVE_ALLOW;
        }
        SD_DEBUG("save load: profile=SEL marker=%s -> refuse\n", name);
        return WC3_SD_SAVE_REFUSE;
    }

    /* PROVISIONAL and ORIG both run the exact OFF body: an unmarked stream
     * is allowed, a marked SEL stream is refused before any mutation. */
    if (marker == WC3_SD_MARKER_PRESENT) {
        SD_DEBUG("save load: profile=%u marker=present -> refuse\n",
                 (unsigned)profile);
        return WC3_SD_SAVE_REFUSE;
    }
    if (marker == WC3_SD_MARKER_ABSENT) {
        SD_DEBUG("save load: profile=%u marker=absent -> allow orig\n",
                 (unsigned)profile);
        return WC3_SD_SAVE_ALLOW;
    }
    SD_DEBUG("save load: profile=%u marker=unknown -> defer orig\n",
             (unsigned)profile);
    return WC3_SD_SAVE_DEFER;
}

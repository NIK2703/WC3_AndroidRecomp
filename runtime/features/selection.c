/*
 * selection.c - 12/24/40-unit selection and adaptive 6x2 / 8x3 / 10x4 panel.
 *
 * The lifted CInfoPanelGroup and CSelectionWar3 code stays in the generated
 * corpus.  This module supplies the host helpers that the
 * tools/lift/csrc_local/selection.c pass calls from the addresses listed in
 * docs/research/SELECTION_24_ANALYSIS.md.  The formation helpers
 * wc3_sel_workspace_init/wc3_sel_workspace_sort operate on guest memory directly; they do
 * not call guest code.
 *
 * Guest code is called through push32 + dispatch, never through a host call.
 * Each helper saves and restores the caller's integer registers, esp, eip and
 * flags so the generated caller sees exactly the state it expects.  x87/SSE
 * registers are caller-saved at every patch point and are not preserved here;
 * the original code at those points does not keep live values in them either.
 *
 * This is gameplay/UI code, not HLE.  No host locks, no static TLS and no
 * untagged diagnostics.
 */
#include "selection.h"
#include "wc3_debug.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The corpus always carries the 40-entry structural layout.  The runtime
 * WC3_SELECTION_CAP can only choose 24 or 40; 12 cannot undo the structural
 * layout and is refused by sel_refuse_cap(). */
#define SEL_STRUCT_CAP 40u

/* Debug-only trace.  Every diagnostic write below is inside an explicit
 * WC3_DEBUG && WC3_DEBUG_SELECTION guard; the tag names the observed
 * subsystem and release code contains no logging call at all. */
#if WC3_DEBUG && WC3_DEBUG_SELECTION
#include <stdio.h>
#ifdef __ANDROID__
/*
 * Debug-only selection log.  run.txt mixes the HLE, DXVK and crash
 * diagnostics into one huge stream; this pass has its own file in the
 * app-private state directory so the events that lead to a crash can be read
 * without filtering run.txt.  It is opened once, truncated per process, line
 * buffered and falls back to stderr when WC3_DATA_DIR is unavailable.
 */
#include <pthread.h>
#include <sys/mman.h>
static FILE *g_sel_log;
static pthread_once_t g_sel_log_once = PTHREAD_ONCE_INIT;

static void sel_open_log(void)
{
    const char *dir = getenv("WC3_DATA_DIR");
    char path[1024];

    if (dir && *dir)
        snprintf(path, sizeof(path), "%s/sel_trace.txt", dir);
    else
        snprintf(path, sizeof(path), "sel_trace.txt");
    g_sel_log = fopen(path, "w");
    if (!g_sel_log)
        return;
    setvbuf(g_sel_log, NULL, _IOLBF, 0);
    fprintf(g_sel_log, "[select24] trace start\n");
}

static FILE *sel_log(void)
{
    pthread_once(&g_sel_log_once, sel_open_log);
    return g_sel_log ? g_sel_log : stderr;
}

#define SEL_OUT sel_log()
#else
#define SEL_OUT stderr
#endif
#endif /* WC3_DEBUG && WC3_DEBUG_SELECTION */

#if WC3_DEBUG && WC3_DEBUG_SELECTION
/*
 * The event-birth/event-release, per-unit order and sort-workspace traces are
 * opt-in.  They describe paths that are already ruled out for the 12-unit
 * cluster failure and cost tens of megabytes during a save load: the first
 * debug run produced a 164 MB trace and stalled the guest.  The targeted
 * order/cluster/list/formation records stay enabled.  Set
 * WC3_SEL_VERBOSE=1 in the launch environment to bring the detailed
 * records back for a future investigation.
 */
static int sel_verbose_trace(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *value = getenv("WC3_SEL_VERBOSE");

        enabled = (value && value[0] == '1' && value[1] == '\0') ? 1 : 0;
    }
    return enabled;
}
#endif

/* One definition in the helper library: the product build links this module
 * whenever the selection profile is ON, so the marker is present exactly
 * once. */
#if defined(__GNUC__)
__attribute__((used))
#endif
const char wc3_selection_build_marker[] = "WC3_SELECTION";

/* Runtime 24/40 cap for the explicit debug-only lab profile.  Zero means
 * "not latched yet"; every limit site and the panel helper read the same
 * value for the process lifetime.  The selection corpus is structurally
 * different from the original 12-unit game (fixed 40-entry layout, replaced
 * helpers, order/stream changes), so a runtime cap of 12 cannot restore the
 * original behavior.  The default runtime selection is 12: the adaptive dual
 * profile treats absent/12/invalid WC3_SELECTION_CAP as ORIG (the exact OFF
 * body), and only an explicit 24/40 opts into the 40-entry layout.  In the
 * strict non-dual profile wc3_sel_cap() refuses anything but 24/40. */
static _Atomic uint32_t g_sel_cap;

static uint32_t sel_parse_cap(const char *value)
{
    if (value && value[0] == '2' && value[1] == '4' && value[2] == '\0')
        return 24u;
    if (value && value[0] == '4' && value[1] == '0' && value[2] == '\0')
        return 40u;
    return 0u;
}

static void sel_refuse_cap(const char *value)
{
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(stderr,
            "[select24] refusing to start: WC3_SELECTION_CAP='%s' is not "
            "supported by the selection corpus; use 24 or 40, and use the "
            "unpatched WC3_SELECTION=OFF build for standard 12-unit play\n",
            value ? value : "");
    fflush(stderr);
#else
    (void)value;
#endif
    abort();
}

uint32_t wc3_sel_cap(void)
{
    uint32_t cap = atomic_load_explicit(&g_sel_cap, memory_order_relaxed);

    /* The boot check latches the cap before guest threads run.  Keep the
     * lazy parser out of the limit/helper hot path without duplicating the
     * accessor on every call site. */
    if (__builtin_expect(cap != 0u, 1))
        return cap;
    {
        const char *value = getenv("WC3_SELECTION_CAP");

        cap = sel_parse_cap(value);
        if (cap == 0u)
            sel_refuse_cap(value);
        if (cap > SEL_STRUCT_CAP)
            sel_refuse_cap(value);
        atomic_store_explicit(&g_sel_cap, cap, memory_order_relaxed);
    }
    return cap;
}

void wc3_selection_boot_check(void)
{
    (void)wc3_sel_cap();
}

/* The third dword of every PrClGen slot is initialised to zero and is not
 * used by the order path.  Slot 0 uses it as the save-stream width marker:
 * 0x57430000 | cap.  A legacy stream has zero there, so the reader keeps the
 * pre-40 24-slot default.  The marker is stored in the stream only; the
 * writer never modifies the live object, and the reader clears the field
 * after consuming it. */
#define SEL_STREAM_MARKER      0x57430000u
#define SEL_STREAM_MARKER_MASK 0xFFFFFF00u
#define SEL_STREAM_LEGACY_CAP  24u
#define SEL_STREAM_SLOT0_SERIAL_AT 0x20u
#define SEL_STREAM_SLOT0_THIRD_AT  0x24u
/* The legacy save-stream default remains 24 because the pre-40 selection
 * builds wrote 24 slots; the current profile only runs at 24/40. */
#define SEL_STREAM_BOOLS_AT        0x1FCu

uint32_t wc3_sel_stream_default_cap(void)
{
    return SEL_STREAM_LEGACY_CAP;
}

uint32_t wc3_sel_stream_slot_write(uint32_t self, uint32_t slot_ptr,
                                     uint32_t value)
{
    if (slot_ptr == self + SEL_STREAM_SLOT0_THIRD_AT)
        return SEL_STREAM_MARKER | (wc3_sel_cap() & 0xFFu);
    return value;
}

void wc3_sel_stream_slot_read(uint32_t slot_serial, uint32_t bool_base,
                                uint32_t cap_addr)
{
    uint32_t marker;
    uint32_t cap;

    /* The helper is emitted at every slot read.  Only slot 0 carries the
     * marker; bool_base is the slot-valid array at self+0x1FC. */
    if (slot_serial != bool_base - (SEL_STREAM_BOOLS_AT -
                                    SEL_STREAM_SLOT0_SERIAL_AT))
        return;
    marker = rd32(slot_serial + 4u);
    if ((marker & SEL_STREAM_MARKER_MASK) != SEL_STREAM_MARKER)
        return;
    cap = marker & 0xFFu;
    if (cap != 24u && cap != 40u)
        return;
    if (cap > SEL_STRUCT_CAP)
        return; /* keep the read within the fixed 40-entry layout */
    wr32(cap_addr, cap);
    wr32(slot_serial + 4u, 0u);
}

/*
 * CPrCluster member vector at cluster+0x1C:
 *
 *   +0x00  vtable 0x6FA90D5C
 *   +0x0C  data base (element array)
 *   +0x14  growth chunk in elements (zero means fixed size)
 *   +0x18  capacity in elements
 *   +0x1C  count in elements
 *
 * The member vector is originally a fixed 12-slot vector: the constructor at
 * 0x6F14FC40 writes capacity 12 (or the runtime 24 cap) and growth chunk zero.
 * Live 24-profile runs still see 12-capacity clusters from the pool, so the
 * insertion at 0x6F16C077 returns zero from 0x6F16C0AA once twelve members are
 * present.  The caller 0x6F16B7B0 ignores that result and unlinks the unit from
 * PrClGen, which is the "only the first twelve units obey" failure for a
 * ground/formation order.  Giving the vector the original 12-element growth
 * chunk activates the game's own grow path: 0x6F16C077 computes the new size,
 * 0x6F1C5130 reallocates and frees the old block, and 0x6F16C0B3 installs the
 * new capacity/count and copies the new members.  A 12-capacity cluster grows
 * 12 -> 24 on the first overflow; a larger vector keeps growing by another 12
 * when it already holds members, so a cluster reused across orders can still
 * accept a full 40-unit selection within the fixed 40-entry structure.
 *
 * Only the CPrCluster member vector is touched.  Both its vtable and the vtable
 * of the owning cluster are checked, because 0x6F16C077 is the generic insert
 * for this 0x2C-byte element type and other fixed vectors must not become
 * growable.  The baseline 12-unit profile returns before reading memory.
 */
#define SEL_CLUSTER_VECTOR_AT   0x1Cu
#define SEL_CLUSTER_VECTOR_VT   0x6FA90D5Cu
#define SEL_CLUSTER_VT          0x6FA90D64u
#define SEL_CLUSTER_VT_EMBEDDED 0x6FA91964u

/* CPrCluster/PrClGen tail in the compiled structural layout.  The cap only
 * limits how many of the available slots the game fills. */
#define SEL_CLUSTER_PTRS  0x1FCu
#define SEL_CLUSTER_TAIL  0x29Cu
#define SEL_CLUSTER_FLAGS 0x2C0u
#define SEL_VECTOR_GROW         0x14u
#define SEL_VECTOR_GROW_CHUNK   12u

void wc3_sel_cluster_prepare(uint32_t vector)
{
    uint32_t owner_vtable;

    if (wc3_sel_cap() < 24u || vector < SEL_CLUSTER_VECTOR_AT)
        return;
    if (rd32(vector) != GVA(SEL_CLUSTER_VECTOR_VT))
        return;
    owner_vtable = rd32(vector - SEL_CLUSTER_VECTOR_AT);
    if (owner_vtable != GVA(SEL_CLUSTER_VT) &&
        owner_vtable != GVA(SEL_CLUSTER_VT_EMBEDDED))
        return;
    if (rd32(vector + SEL_VECTOR_GROW) == 0u)
        wr32(vector + SEL_VECTOR_GROW, SEL_VECTOR_GROW_CHUNK);
}

/* CInfoPanelGroup fields added by the selection profile.  The extra 10x4
 * child exists in the fixed 40-entry allocation. */
#define SEL_GROUP_GRID12   0x130u
#define SEL_GROUP_GRID24   0x134u
#define SEL_GROUP_ACTIVE   0x138u
#define SEL_GROUP_INIT     0x13Cu
#define SEL_GROUP_TOTAL    0x140u
#define SEL_GROUP_GRID40   0x144u

/* Selection-group entry: count +0, index[40] +4, pair[40] +pair_base
 * (key/value dwords), tail after the pair array. */
#define SEL_GROUP_ENTRY_SIZE 0x1F4u
#define SEL_GROUP_PAIR       0xA4u
#define SEL_GROUP_TAIL       0x1E4u
#define SEL_GROUP_INDEX      0x4u

/* CSelectionWar3 field with the total number of selected units. */
#define SEL_SELECTION_TOTAL 0x1F8u
/* Head of the selection's unit list.  Every node is {next, prev, object}; the
 * object keeps the unit handle at +0x0C and the unit serial at +0x10. */
#define SEL_SELECTION_HEAD 0x1F4u

/* CSimpleGrid / CSimpleFrame fields used by the original code. */
#define SEL_GRID_ROWS      0x124u
#define SEL_GRID_COLS      0x128u
#define SEL_GRID_SCALE     0x060u
#define SEL_GRID_VISIBLE   0x090u
#define SEL_GRID_ROWS_AT   0x154u
#define SEL_FRAME_VISIBLE  0x090u
#define SEL_FRAME_REGISTERED 0x094u

/* Row descriptor: 0x10 bytes, button array pointer at +8, button stride 4. */
#define SEL_ROW_STRIDE     0x010u
#define SEL_ROW_BUTTONS    0x008u

#define SEL_BUTTON_VISIBLE 0x090u

/* Size of the widened CInfoPanelGroup allocation. */
#define SEL_GROUP_SIZE     0x150u

#define SEL_GRID_SIZE      0x15Cu
#define SEL_GRID_LINE      0x024u
#define SEL_BUTTON_SIZE    0x140u
#define SEL_BUTTON_LINE    0x076u
#define SEL_ALLOC_FILE     0x6FABF9F8u

/* Original grid12 geometry and the scaled 8x3 / 10x4 grids.  grid24 keeps the
 * committed 0.80 scale and screen footprint.  grid40 keeps its local 10x4
 * extents and uses 0.67 instead of the committed 0.65, so only the 40-unit
 * icons are enlarged; 0.67 keeps the 0.209375-wide screen footprint well
 * inside the bottom panel.  The grid anchor's local +Y points up, so grid40
 * gets -0.006 local (-0.00402 screen) to move the top row down into the free
 * space at the bottom of the black panel.  grid24 stays anchored
 * bottom-centre (7/7) with no Y offset.  The X offset preserves the original
 * -0.0015625 screen-space centre correction at the selected scale. */
#define SEL_GRID12_WIDTH   0x3E3E6666u
#define SEL_GRID12_HEIGHT  0x3DD00000u
#define SEL_GRID24_WIDTH   0x3E7DDDDDu
#define SEL_GRID24_HEIGHT  0x3E0AAAABu
#define SEL_GRID24_OFFSET_X 0xBB000000u /* -0.0015625 / 0.80 */
#define SEL_GRID24_OFFSET_Y 0x00000000u
#define SEL_GRID24_SCALE   0x3F4CCCCDu /* 0.80f */
#define SEL_GRID40_WIDTH   0x3EA00000u /* 0.3125f */
#define SEL_GRID40_HEIGHT  0x3E3C6A7Fu /* 0.184f */
#define SEL_GRID40_OFFSET_X 0xBB18D5F8u /* -0.0015625 / 0.67 */
#define SEL_GRID40_OFFSET_Y 0xBBC49BA6u /* -0.006 local = -0.00402 screen (down) */
#define SEL_GRID40_SCALE   0x3F2B851Fu /* 0.67f */

#define SEL_GRID24_ROWS    3u
#define SEL_GRID24_COLS    8u
#define SEL_GRID40_ROWS    4u
#define SEL_GRID40_COLS    10u
#define SEL_GRID12_ROWS    2u
#define SEL_GRID12_COLS    6u

/* Guest entry points.  All are regular lifted functions. */
#define SEL_ALLOC          0x6F07C6D2u
#define SEL_GRID_CTOR      0x6F10E230u
#define SEL_GRID_RESIZE    0x6F10EE50u
#define SEL_GRID_INSERT    0x6F10E490u
#define SEL_GRID_WIDTH     0x6F1116C0u
#define SEL_GRID_HEIGHT    0x6F111520u
#define SEL_GRID_ANCHOR    0x6F111600u
#define SEL_BUTTON_CTOR    0x6F39EDC0u
#define SEL_FILL_CELL      0x6F3DA470u
#define SEL_FRAME_HIDE     0x6F10D410u
#define SEL_FRAME_SHOW     0x6F10DE60u

/* Real return addresses from the corresponding original call sites. */
#define SEL_RET_GRID_ALLOC 0x6F39ED29u
#define SEL_RET_BUTTON_ALLOC 0x6F3B91F5u
#define SEL_RET_GRID_CTOR  0x6F39ED3Fu
#define SEL_RET_WIDTH      0x6F39ED5Cu
#define SEL_RET_HEIGHT     0x6F39ED6Fu
#define SEL_RET_ANCHOR     0x6F39ED93u
#define SEL_RET_RESIZE     0x6F39EDA2u
#define SEL_RET_BUTTON     0x6F3B9213u
#define SEL_RET_INSERT     0x6F3B922Eu
#define SEL_RET_FILL       0x6F3C7E99u
#define SEL_RET_HIDE       0x6F3ACCE2u
#define SEL_RET_SHOW       0x6F10DEC4u

/* The group is allocated without zeroing, so the marker is a magic value.
 * A fresh object is initialised once; the marker prevents a second grid24
 * from being created (or a failed allocation from being retried) if the tail
 * is reached twice. */
#define SEL_INIT_MAGIC     0x53454C32u /* "SEL2" */

/* Vtable slots of CSimpleFrame. */
#define SEL_VT_HIDE        0x064u
#define SEL_VT_SHOW        0x068u

typedef struct {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi, eip;
    uint32_t cf, zf, sf, of, pf, af;
} Sel24CpuState;

static void sel_save_state(CPU *c, Sel24CpuState *s)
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

static void sel_restore_state(CPU *c, const Sel24CpuState *s)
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

#if WC3_DEBUG && WC3_DEBUG_SELECTION
#include "selection_trace.h"

#endif

/*
 * Call one lifted guest function.  args[] is in C order (leftmost first) and
 * is pushed right-to-left.  The return value is c->eax after the call.  The
 * caller's full integer state is restored, including esp, so a callee that
 * cleans its arguments (stdcall) and one that does not (cdecl) behave the
 * same way here.
 */
static uint32_t sel_invoke(CPU *c, uint32_t target, uint32_t ecx,
                             uint32_t ret, const uint32_t *args,
                             unsigned count)
{
    Sel24CpuState saved;
    uint32_t result;
    unsigned i;

    sel_save_state(c, &saved);
    c->ecx = ecx;
    for (i = count; i > 0u; --i) {
        push32(c, args[i - 1u]);
    }
    push32(c, ret);
    dispatch(c, target);
    result = c->eax;
    sel_restore_state(c, &saved);
    return result;
}

static uint32_t sel_alloc(CPU *c, uint32_t size, uint32_t line,
                            uint32_t ret)
{
    uint32_t args[4];

    args[0] = size;
    args[1] = SEL_ALLOC_FILE;
    args[2] = line;
    args[3] = 0u;
    return sel_invoke(c, SEL_ALLOC, 0u, ret, args, 4u);
}

static void sel_grid_ctor(CPU *c, uint32_t grid, uint32_t parent)
{
    uint32_t args[1];

    args[0] = parent;
    (void)sel_invoke(c, SEL_GRID_CTOR, grid, SEL_RET_GRID_CTOR,
                       args, 1u);
}

static void sel_grid_resize(CPU *c, uint32_t grid, uint32_t rows,
                              uint32_t cols)
{
    uint32_t args[2];

    args[0] = rows;
    args[1] = cols;
    (void)sel_invoke(c, SEL_GRID_RESIZE, grid, SEL_RET_RESIZE,
                       args, 2u);
}

static void sel_grid_insert(CPU *c, uint32_t grid, uint32_t col,
                              uint32_t row, uint32_t button)
{
    uint32_t args[4];

    args[0] = col;
    args[1] = row;
    args[2] = button;
    args[3] = 1u; /* flag: SetParent was already done by the button ctor */
    (void)sel_invoke(c, SEL_GRID_INSERT, grid, SEL_RET_INSERT,
                       args, 4u);
}

static void sel_grid_width(CPU *c, uint32_t grid, uint32_t value)
{
    uint32_t args[1];

    args[0] = value;
    (void)sel_invoke(c, SEL_GRID_WIDTH, grid, SEL_RET_WIDTH, args, 1u);
}

static void sel_grid_height(CPU *c, uint32_t grid, uint32_t value)
{
    uint32_t args[1];

    args[0] = value;
    (void)sel_invoke(c, SEL_GRID_HEIGHT, grid, SEL_RET_HEIGHT,
                       args, 1u);
}

static void sel_grid_anchor(CPU *c, uint32_t grid, uint32_t child_anchor,
                              uint32_t parent, uint32_t parent_anchor,
                              uint32_t x, uint32_t y, uint32_t flag)
{
    uint32_t args[6];

    args[0] = child_anchor;
    args[1] = parent;
    args[2] = parent_anchor;
    args[3] = x;
    args[4] = y;
    args[5] = flag;
    (void)sel_invoke(c, SEL_GRID_ANCHOR, grid, SEL_RET_ANCHOR,
                       args, 6u);
}

static void sel_button_ctor(CPU *c, uint32_t button, uint32_t grid)
{
    uint32_t args[1];

    args[0] = grid;
    (void)sel_invoke(c, SEL_BUTTON_CTOR, button, SEL_RET_BUTTON,
                       args, 1u);
}

static void sel_fill_cell(CPU *c, uint32_t group, uint32_t col,
                            uint32_t row, uint32_t unit, uint32_t flag)
{
    uint32_t args[4];

    args[0] = col;
    args[1] = row;
    args[2] = unit;
    args[3] = flag;
    (void)sel_invoke(c, SEL_FILL_CELL, group, SEL_RET_FILL, args, 4u);
}

static void sel_frame_method(CPU *c, uint32_t frame, uint32_t slot,
                               uint32_t ret, uint32_t visible)
{
    uint32_t vtable;
    uint32_t method;

    if (!frame) {
        return;
    }
    wr32(frame + SEL_FRAME_VISIBLE, visible);
    vtable = rd32(frame);
    if (!vtable) {
        return;
    }
    method = rd32(vtable + slot);
    if (method) {
        (void)sel_invoke(c, method, frame, ret, NULL, 0u);
    }
}

static uint32_t sel_valid_grid(uint32_t group)
{
    uint32_t grid12;
    uint32_t grid24;
    uint32_t active;
    uint32_t grid40;

    if (!group) {
        return 0u;
    }
    /* Before init the added fields are outside the original 0x134 allocation
     * and may contain garbage; the original grid12 pointer is still valid. */
    if (rd32(group + SEL_GROUP_INIT) != SEL_INIT_MAGIC) {
        return rd32(group + SEL_GROUP_GRID12);
    }
    grid12 = rd32(group + SEL_GROUP_GRID12);
    active = rd32(group + SEL_GROUP_ACTIVE);
    /* The 6x2 grid is the common case; defer the wider-grid reads until the
     * active pointer is not grid12. */
    if (active == grid12) {
        return active;
    }
    grid24 = rd32(group + SEL_GROUP_GRID24);
    if (grid24 && active == grid24) {
        return active;
    }
    grid40 = rd32(group + SEL_GROUP_GRID40);
    if (grid40 && active == grid40) {
        return active;
    }
    return grid12;
}

/*
 * Hide every real button of one grid without touching the grid frame.  The
 * original group hide-all assumes all 12 cells exist; the 24-cell grid can
 * contain null cells after a partial allocation, so every level is checked.
 */
static void sel_hide_grid(CPU *c, uint32_t grid)
{
    uint32_t rows;
    uint32_t cols;
    uint32_t row_array;
    uint32_t row;
    uint32_t col;

    if (!grid) {
        return;
    }
    rows = rd32(grid + SEL_GRID_ROWS);
    cols = rd32(grid + SEL_GRID_COLS);
    row_array = rd32(grid + SEL_GRID_ROWS_AT);
    if (!row_array || rows == 0u || cols == 0u || rows > 64u || cols > 64u) {
        return;
    }

    for (row = 0u; row < rows; ++row) {
        uint32_t row_desc = row_array + row * SEL_ROW_STRIDE;
        uint32_t buttons = rd32(row_desc + SEL_ROW_BUTTONS);
        if (!buttons) {
            continue;
        }
        for (col = 0u; col < cols; ++col) {
            uint32_t button = rd32(buttons + col * 4u);
            if (button) {
                sel_frame_method(c, button, SEL_VT_HIDE, SEL_RET_HIDE,
                                   0u);
            }
        }
    }
}

/*
 * Make sure the active grid frame is registered again after a parent
 * HideAll/ShowAll cycle.  Buttons are re-hidden first: ShowAll recurses into
 * children that have their own visible flag set, and stale buttons must not
 * survive an update that only fills part of the grid.
 */
static void sel_ensure_visible(CPU *c, uint32_t grid)
{
    if (!grid) {
        return;
    }
    if (rd32(grid + SEL_FRAME_VISIBLE) == 0u ||
        rd32(grid + SEL_FRAME_REGISTERED) == 0u) {
        sel_hide_grid(c, grid);
        sel_frame_method(c, grid, SEL_VT_SHOW, SEL_RET_SHOW, 1u);
    }
}

/*
 * Check that the resize really produced the requested rows/cols and that
 * every row has a button array.  This keeps the helper fail-closed when the
 * grid or a row array could not be allocated.
 */
static int sel_grid_ready(uint32_t grid, uint32_t rows, uint32_t cols)
{
    uint32_t row_array;
    uint32_t row;

    if (!grid) {
        return 0;
    }
    if (rd32(grid + SEL_GRID_ROWS) != rows ||
        rd32(grid + SEL_GRID_COLS) != cols) {
        return 0;
    }
    row_array = rd32(grid + SEL_GRID_ROWS_AT);
    if (!row_array) {
        return 0;
    }
    for (row = 0u; row < rows; ++row) {
        uint32_t row_desc = row_array + row * SEL_ROW_STRIDE;
        if (!rd32(row_desc + SEL_ROW_BUTTONS)) {
            return 0;
        }
    }
    return 1;
}

/*
 * Allocate, initialise and populate one extra panel grid.  Returns zero when
 * the grid, a row array or a button could not be allocated; the partial grid
 * is then hidden and left as a dormant child of the group, so the 6x2 path
 * stays intact.  A successful grid is also hidden: it is only shown when the
 * update selects it.
 */
static uint32_t sel_create_grid(CPU *c, uint32_t group, uint32_t rows,
                                  uint32_t cols, uint32_t scale,
                                  uint32_t width, uint32_t height,
                                  uint32_t offset_x, uint32_t offset_y)
{
    uint32_t grid;
    uint32_t row;
    uint32_t col;

    grid = sel_alloc(c, SEL_GRID_SIZE, SEL_GRID_LINE,
                       SEL_RET_GRID_ALLOC);
    if (!grid) {
        return 0u;
    }
    sel_grid_ctor(c, grid, group);
    wr32(grid + SEL_GRID_SCALE, scale);
    sel_grid_width(c, grid, width);
    sel_grid_height(c, grid, height);
    sel_grid_anchor(c, grid, 7u, group, 7u, offset_x, offset_y, 1u);
    sel_grid_resize(c, grid, rows, cols);
    if (!sel_grid_ready(grid, rows, cols)) {
        wr32(grid + SEL_GRID_VISIBLE, 0u);
        sel_frame_method(c, grid, SEL_VT_HIDE, SEL_RET_HIDE, 0u);
        sel_hide_grid(c, grid);
        return 0u;
    }
    for (row = 0u; row < rows; ++row) {
        for (col = 0u; col < cols; ++col) {
            uint32_t button = sel_alloc(c, SEL_BUTTON_SIZE,
                                          SEL_BUTTON_LINE,
                                          SEL_RET_BUTTON_ALLOC);

            if (!button) {
                wr32(grid + SEL_GRID_VISIBLE, 0u);
                sel_frame_method(c, grid, SEL_VT_HIDE, SEL_RET_HIDE,
                                   0u);
                sel_hide_grid(c, grid);
                return 0u;
            }
            sel_button_ctor(c, button, grid);
            sel_grid_insert(c, grid, col, row, button);
        }
    }
    wr32(grid + SEL_GRID_VISIBLE, 0u);
    sel_frame_method(c, grid, SEL_VT_HIDE, SEL_RET_HIDE, 0u);
    sel_hide_grid(c, grid);
    return grid;
}

void wc3_sel_grid_init(CPU *c, uint32_t group)
{
    uint32_t cap;
    uint32_t grid12;
    uint32_t grid24 = 0u;
    uint32_t grid40 = 0u;

    if (!group) {
        return;
    }
    if (rd32(group + SEL_GROUP_INIT) == SEL_INIT_MAGIC) {
        return;
    }

    grid12 = rd32(group + SEL_GROUP_GRID12);
    wr32(group + SEL_GROUP_INIT, SEL_INIT_MAGIC);
    wr32(group + SEL_GROUP_GRID24, 0u);
    wr32(group + SEL_GROUP_GRID40, 0u);
    wr32(group + SEL_GROUP_ACTIVE, grid12);
    wr32(group + SEL_GROUP_TOTAL, 0u);
    cap = wc3_sel_cap();
    if (cap < 24u) {
        /* Runtime switch is off: keep the original 6x2 path and do not
         * allocate the extra grid.  The marker is already set, so note/select/
         * fill resolve to grid12 without touching the missing +0x134 slot. */
#if WC3_DEBUG && WC3_DEBUG_SELECTION
        fprintf(SEL_OUT, "[select24] init group=%08X grid12=%08X mode=12\n",
                group, grid12);
#endif
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] init group=%08X grid12=%08X marker=%08X cap=%u\n",
            group, grid12, (unsigned)SEL_INIT_MAGIC, cap);
#endif
    if (!grid12) {
        return;
    }

    grid24 = sel_create_grid(c, group, SEL_GRID24_ROWS, SEL_GRID24_COLS,
                               SEL_GRID24_SCALE, SEL_GRID24_WIDTH,
                               SEL_GRID24_HEIGHT, SEL_GRID24_OFFSET_X,
                               SEL_GRID24_OFFSET_Y);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT, "[select24] init group=%08X grid24=%08X\n",
            group, grid24);
#endif
    wr32(group + SEL_GROUP_GRID24, grid24);

    if (cap >= 40u) {
        grid40 = sel_create_grid(c, group, SEL_GRID40_ROWS,
                                   SEL_GRID40_COLS, SEL_GRID40_SCALE,
                                   SEL_GRID40_WIDTH, SEL_GRID40_HEIGHT,
                                   SEL_GRID40_OFFSET_X,
                                   SEL_GRID40_OFFSET_Y);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
        fprintf(SEL_OUT, "[select24] init group=%08X grid40=%08X\n",
                group, grid40);
#endif
        wr32(group + SEL_GROUP_GRID40, grid40);
    }

    wr32(group + SEL_GROUP_ACTIVE, grid12);
    wr32(grid12 + SEL_GRID_VISIBLE, 1u);
}

/*
 * A CInfoPanelGroup created while the dual profile was still provisional -
 * the chapter HUD exists before a loaded campaign save restores the slots -
 * ran the OFF constructor and therefore missed the SEL-only
 * wc3_sel_grid_init call.  The widened fields (+0x134..+0x144) are then still
 * zero when the profile commits SEL, and the active-grid fill body
 * L_6F3DA470 reads [group+0x138] as a grid pointer.  Initialise the group
 * lazily on first SEL use.  wc3_sel_grid_init writes the marker and the
 * grid12 active fallback before it allocates anything, so even a failed
 * allocation leaves +0x138 = grid12 instead of null.
 */
static void sel_group_ensure(CPU *c, uint32_t group)
{
    if (!group || rd32(group + SEL_GROUP_INIT) == SEL_INIT_MAGIC) {
        return;
    }
    wc3_sel_grid_init(c, group);
}

/*
 * Called from the update prologue with the CSelectionWar3 object.  The full
 * update function and the split entry fragments share the same stack frame,
 * but only the prologue has the selection pointer.  Keep the total count in
 * the group object so the mode choice works in every fragment.
 */
void wc3_sel_panel_note(CPU *c, uint32_t group, uint32_t selection)
{
    uint32_t total = 0u;

    if (!group) {
        return;
    }
    sel_group_ensure(c, group);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] note group=%08X marker=%08X grid12=%08X "
            "selection=%08X\n",
            group, rd32(group + SEL_GROUP_INIT),
            rd32(group + SEL_GROUP_GRID12), selection);
#endif
    if (rd32(group + SEL_GROUP_INIT) != SEL_INIT_MAGIC) {
        return;
    }
    /* init only writes the marker after it has seen a real grid12; requiring
     * the same pointer here keeps a chance marker match on a short allocation
     * from turning into an out-of-bounds write at +0x140. */
    if (!rd32(group + SEL_GROUP_GRID12)) {
        return;
    }
    if (selection) {
        total = rd32(selection + SEL_SELECTION_TOTAL);
    }
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] note group=%08X selection=%08X total=%u stored=%u "
            "cap=%u\n",
            group, selection, total, (unsigned)SEL_SELECTION_TOTAL,
            wc3_sel_cap());
    /* The selection entries live in a doubly linked list rooted at
     * selection+0x1F4: +0 is the next link, +4 the previous link (a
     * self-relative offset for the first node, an absolute pointer otherwise)
     * and +8 the refcounted value; 0x6F28F0D8 rewrites the neighbours in
     * exactly that layout.  The head can already point at a node whose memory
     * was released - that is the stale-entry defect this profile guards
     * against - so a linear walk dereferences a freed first word; the build
     * before this change faulted at 0x1A that way.  Report the root entry only
     * and range-check every field; per-unit data comes from the order batch
     * trace, which sees every selected unit by construction. */
    if (selection) {
        uint32_t root = rd32(selection + SEL_SELECTION_HEAD);

        if (!sel_in_range(root, SEL_GUEST_HEAP_LO, 0x70000000u) ||
            (root & 3u) != 0u) {
            fprintf(SEL_OUT,
                    "[select24] seldump root=%08X bad-root total=%u\n", root,
                    total);
        } else {
            uint32_t obj = rd32(root + 8u);

            if (!sel_in_range(obj, SEL_GUEST_HEAP_LO, 0x70000000u) ||
                (obj & 3u) != 0u) {
                fprintf(SEL_OUT,
                        "[select24] seldump root=%08X obj=%08X bad-object "
                        "total=%u\n",
                        root, obj, total);
            } else {
                uint32_t handle = rd32(obj + 0x0Cu);
                uint32_t serial = rd32(obj + 0x10u);
                char probe[160];
                int ok = 0;

                sel_describe_handle(handle, serial, probe, sizeof(probe),
                                      &ok);
                fprintf(SEL_OUT,
                        "[select24] seldump root=%08X obj=%08X handle=%08X "
                        "serial=%u total=%u %s\n",
                        root, obj, handle, serial, total, probe);
            }
        }
    }
#endif
    wr32(group + SEL_GROUP_TOTAL, total);
}

void wc3_sel_panel_select(CPU *c, uint32_t group, uint32_t subgroup_units)
{
    uint32_t cap;
    uint32_t grid12;
    uint32_t grid24;
    uint32_t grid40 = 0u;
    uint32_t desired;
    uint32_t old;
    uint32_t total;

    if (!group) {
        return;
    }
    sel_group_ensure(c, group);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] select group=%08X marker=%08X subgroup=%u\n",
            group, rd32(group + SEL_GROUP_INIT), subgroup_units);
#endif
    if (rd32(group + SEL_GROUP_INIT) != SEL_INIT_MAGIC) {
        return;
    }
    grid12 = rd32(group + SEL_GROUP_GRID12);
    if (!grid12) {
        return;
    }
    cap = wc3_sel_cap();
    total = rd32(group + SEL_GROUP_TOTAL);
    if (total == 0u || total > SEL_STRUCT_CAP) {
        /* The split-entry fragment may run without the update prologue.  The
         * current subgroup's unit count is a safe lower bound: it never asks
         * for more cells than this fragment can fill. */
        total = subgroup_units;
    }
    old = rd32(group + SEL_GROUP_ACTIVE);
    /* A <=12-unit selection always selects grid12.  When grid12 is already
     * active, neither wider pointer can change the decision, so avoid reading
     * them.  The 40-entry layout initialises the wider slots to zero, so a
     * narrower cap can also skip reading grids it cannot select. */
    if (total > SEL_GRID12_ROWS * SEL_GRID12_COLS || old != grid12) {
        grid24 = cap >= 24u ? rd32(group + SEL_GROUP_GRID24) : 0u;
        grid40 = cap >= 40u ? rd32(group + SEL_GROUP_GRID40) : 0u;
    }
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    if (total <= SEL_GRID12_ROWS * SEL_GRID12_COLS && old == grid12) {
        grid24 = cap >= 24u ? rd32(group + SEL_GROUP_GRID24) : 0u;
        grid40 = cap >= 40u ? rd32(group + SEL_GROUP_GRID40) : 0u;
    }
#endif

    if (cap >= 40u && grid40 &&
        total > SEL_GRID12_ROWS * SEL_GRID12_COLS &&
        (total > SEL_GRID24_ROWS * SEL_GRID24_COLS || !grid24)) {
        desired = grid40;
    } else if (cap >= 24u &&
               total > SEL_GRID12_ROWS * SEL_GRID12_COLS && grid24) {
        desired = grid24;
    } else {
        desired = grid12;
    }

    if (old != grid12 && (grid24 == 0u || old != grid24) &&
        (grid40 == 0u || old != grid40)) {
        old = grid12;
        wr32(group + SEL_GROUP_ACTIVE, old);
    }
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] select group=%08X subgroup=%u total=%u grid12=%08X "
            "grid24=%08X grid40=%08X active=%08X desired=%08X\n",
            group, subgroup_units, total, grid12, grid24, grid40, old,
            desired);
#endif
    if (desired == old) {
        /* A parent HideAll can unregister the active grid; ShowAll would not
         * restore it because its own visible flag is zero. */
        sel_ensure_visible(c, desired);
        return;
    }

    /* Remove stale buttons from the target grid first, then swap frames.
     * The fill path that follows shows only the buttons it actually fills. */
    sel_hide_grid(c, desired);
    sel_frame_method(c, old, SEL_VT_HIDE, SEL_RET_HIDE, 0u);
    sel_frame_method(c, desired, SEL_VT_SHOW, SEL_RET_SHOW, 1u);
    wr32(group + SEL_GROUP_ACTIVE, desired);
}

void wc3_sel_panel_hide(CPU *c, uint32_t group)
{
    uint32_t grid;

    if (!group) {
        return;
    }
    sel_group_ensure(c, group);
    grid = sel_valid_grid(group);

#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT, "[select24] hide group=%08X grid=%08X\n",
            group, grid);
#endif
    if (grid) {
        sel_hide_grid(c, grid);
    }
}

void wc3_sel_panel_fill(CPU *c, uint32_t group, uint32_t index,
                    uint32_t unit, uint32_t flag)
{
    uint32_t grid;
    uint32_t rows;
    uint32_t cols;
    uint32_t row_array;
    uint32_t row;
    uint32_t col;
    uint32_t row_desc;
    uint32_t buttons;
    uint32_t button;

    if (!group) {
        return;
    }
    sel_group_ensure(c, group);
    grid = sel_valid_grid(group);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT, "[select24] fill group=%08X index=%u grid=%08X\n",
            group, index, grid);
#endif
    if (!grid) {
        return;
    }
    rows = rd32(grid + SEL_GRID_ROWS);
    cols = rd32(grid + SEL_GRID_COLS);
    if (rows == 0u || cols == 0u || rows > 64u || cols > 64u) {
        return;
    }
    if (index >= rows * cols) {
        return;
    }

    row = index / cols;
    col = index - row * cols; /* one division for the cell coordinates */
    row_array = rd32(grid + SEL_GRID_ROWS_AT);
    if (!row_array) {
        return;
    }
    row_desc = row_array + row * SEL_ROW_STRIDE;
    buttons = rd32(row_desc + SEL_ROW_BUTTONS);
    if (!buttons) {
        return;
    }
    button = rd32(buttons + col * 4u);
    if (!button) {
#if WC3_DEBUG && WC3_DEBUG_SELECTION
        fprintf(SEL_OUT,
                "[select24] fill group=%08X index=%u button=0\n",
                group, index);
#endif
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] fill group=%08X index=%u unit=%08X flag=%u grid=%08X "
            "rows=%u cols=%u row=%u col=%u button=%08X\n",
            group, index, unit, flag, grid, rows, cols, row, col, button);
#endif
    sel_fill_cell(c, group, col, row, unit, flag);
}

/*
 * 40-entry ground-order formation workspace.
 *
 * wc3_sel_workspace_init replaces the L_6F169300 -> L_6F169310 zeroing sequence for
 * the widened solver frame: the original zeroes 12 pairs (2 * 0x30 bytes),
 * this one zeroes 40 pairs at count+0xA4.
 */
void wc3_sel_workspace_init(uint32_t pair_base)
{
    /* The 40 pairs are one contiguous 320-byte block; one zeroing call is
     * cheaper than 80 individual guest stores on every group initialise. */
    memset(guest_host_ptr(pair_base), 0, SEL_STRUCT_CAP * 8u);
}

/*
 * Selection-group entry snapshot.  The entry is 0x1F4 bytes: count +0,
 * index[40] +4, pair[40] +0xA4 and tail +0x1E4.  The trace deliberately
 * prints the tail on every call and the full index/pair arrays only when the
 * count exceeds the old twelve-entry capacity, so a normal 12-unit order
 * stays one summary line while the failing 14-unit case leaves a complete
 * before/after record.
 */
#if WC3_DEBUG && WC3_DEBUG_SELECTION
static void sel_trace_group_snapshot(const char *stage, uint32_t group)
{
    uint32_t cap = wc3_sel_cap();
    uint32_t count = rd32(group);
    uint32_t n = count < SEL_STRUCT_CAP ? count : SEL_STRUCT_CAP;
    uint32_t chk = count ^ 0x9E3779B9u;
    uint32_t tail[4];
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        uint32_t idx = rd32(group + SEL_GROUP_INDEX + i * 4u);
        uint32_t key = rd32(group + SEL_GROUP_PAIR + i * 8u);
        uint32_t val = rd32(group + SEL_GROUP_PAIR + i * 8u + 4u);

        chk += idx * 0x85EBCA6Bu ^ key * 0xC2B23AE3u ^ val;
        if (count > 12u)
            fprintf(SEL_OUT,
                    "[select24] group %s i=%u idx=%08X key=%08X val=%08X\n",
                    stage, i, idx, key, val);
    }
    for (i = 0u; i < 4u; ++i) {
        tail[i] = rd32(group + SEL_GROUP_TAIL + i * 4u);
        chk += tail[i];
    }
    fprintf(SEL_OUT,
            "[select24] group %s seq=%u ptr=%08X count=%u cap=%u%s "
            "tail=%08X,%08X,%08X,%08X chk=%08X\n",
            stage, g_sel_order_seq, group, count, cap,
            count > cap ? " OVER" : "",
            tail[0], tail[1], tail[2], tail[3], chk);
}
#endif

/*
 * Called by the LiftPass at 0x6F16A612 for each of the sixteen selection
 * groups.  The snapshot is taken before zeroing, so a reused entry shows the
 * tail left behind by an earlier order; the sort snapshots then show whether
 * D270/CB80 installed a fresh one and whether the sort preserved it.
 */
void wc3_sel_group_init(uint32_t pair_base)
{
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    if (pair_base >= SEL_GROUP_PAIR)
        sel_trace_group_snapshot("init", pair_base - SEL_GROUP_PAIR);
#else
    (void)pair_base;
#endif
    wc3_sel_workspace_init(pair_base);
    /* The original L_6F169300 zeroed only the pair array (12 entries); the
     * count at group+0 was left on the stack. On a fresh frame that is
     * zero, but a reused frame (loading a save with >12 selected units)
     * leaves garbage, and L_6F16A6E0 then feeds an uninitialized group to
     * wc3_sel_workspace_sort, which walks the pair array with a huge count and
     * faults. Zero the count so empty groups stay empty. The fill writer
     * (L_6F16CB80) overwrites it for the groups that actually carry units. */
    if (pair_base >= SEL_GROUP_PAIR)
        wr32(pair_base - SEL_GROUP_PAIR, 0u);
}

/*
 * The former formation-cursor carry was removed in PASS_REV 52.  It kept a
 * process-global X coordinate between unrelated orders and let one cluster's
 * point become another unit's move target.  The original base constant and
 * per-cluster local are used again; no global formation state exists here.
 */

/*
 * Formation row length for the selection-group order path.
 *
 * L_6F16D270 (and its split copies L_6F16D286 / L_6F16D2D3) computes
 * index = 13 * flag + count and reads a 32-bit table word; the value becomes
 * min(count, word) and is stored at group+0x12C.  L_6F16A6E0 then passes that
 * value as the batch step of the order loop.  The 1.27 table has four blocks
 * of 13 entries:
 *
 *   A 0x6FA91D20: 0 1 2 3 2 3 3 3 3 3 4 4 4
 *   B 0x6FA91D54: 0 1 2 3 2 3 3 3 3 3 3 3 3
 *   C 0x6FA91D88: 0 1 2 3 4 3 3 4 4 4 4 4 4
 *   D 0x6FA91DBC: 0 1 2 3 3 3 3 3 3 3 3 3 3
 *
 * Base 0x6FA91D20 selects A (flag 0) or B (flag 1); base 0x6FA91D88 selects
 * C or D.  The table was sized for the 12-unit cap, so count 13 with flag 0
 * reads B[0] and count 13 with flag 1 reads C[0]; both are zero.  A zero row
 * length makes the order loop spin forever because its index never advances
 * (observed with a 13-unit group after the Rev 58 shift fix).
 *
 * The table ends at 0x6FA91DF0, immediately before the list-object vtable at
 * 0x6FA91DF4, so it cannot be extended in place.  This helper keeps the
 * original read for count <= 12 (bit-exact baseline) and defines the 13..40
 * range used by the 24/40-unit profile:
 *
 *   flag 1 (B/D, compact mode) -> 4 for 13..24, 5 for 25..40
 *   flag 0 (A/C, grid mode)    -> ceil(count / 3) for 13..24
 *                              -> ceil(count / 4) for 25..40
 *
 * The compact bands are the ready grids 3x4 / 4x6 / 5x8: the original table
 * already returns 3 columns from count 6 on, so 12 -> 3x4, 24 -> 4x6 and
 * 40 -> 5x8, with the intermediate counts filling the last row partially.
 * The former constant 3 stood a 40-unit group 3 wide and 14 deep; the band
 * rule keeps the formation close to the 3:4 shape at every count.
 *
 * The grid rule continues the table's own three-row shape: 13..15 -> 5,
 * 16..18 -> 6, 19..21 -> 7, 22..24 -> 8, which also matches the 8x3 panel
 * grid used for 24 units, and the four-row shape 25..28 -> 7, 29..32 -> 8,
 * 33..36 -> 9, 37..40 -> 10, which matches the 10x4 panel grid.  Any value
 * >= 1 makes the loop advance; the loop clamps the step to the number of
 * units that are left.
 */
uint32_t wc3_sel_formation_columns(uint32_t index, uint32_t count,
                                     uint32_t pair)
{
    uint32_t flag;
    uint32_t value;

    if (count <= 12u)
        return rd32(index * 4u +
                    GVA(pair ? 0x6FA91D88u : 0x6FA91D20u));

    flag = (index - count) / 13u;
    if (flag != 0u)
        value = (count <= 24u) ? 4u : 5u;
    else if (count <= 24u)
        value = (count + 2u) / 3u;
    else
        value = (count + 3u) / 4u;
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    fprintf(SEL_OUT,
            "[select24] formation columns idx=%u count=%u pair=%u value=%u\n",
            index, count, pair, value);
#endif
    return value;
}

/* Bit-exact float load for the sort comparison. */
static float sel_f32(uint32_t bits)
{
    union {
        uint32_t u;
        float f;
    } v;

    v.u = bits;
    return v.f;
}

/*
 * wc3_sel_workspace_sort is a transliteration of L_6F16DFD0 with the 40-entry
 * workspace layout: count at count_ptr+0, index at count_ptr+4 (40 dwords)
 * and pair at count_ptr+0xA4 (40 pairs, second dword at +0xA8).  The control
 * flow, comparisons, swap/rotate and index updates are the lifted ones; only
 * the two pair-base displacements differ from the original 12-entry sort.
 * L_6F16DFD0 itself is left in place for reference; the solver calls sort24
 * directly and the selection group goes through wc3_sel_group_sort().
 */
#if WC3_DEBUG && WC3_DEBUG_SELECTION
/*
 * Read-only dump of the formation sort workspace.  The count is the first
 * value the solver reads; a count above the runtime cap explains a hang even
 * before the insertion-sort loop is entered.  The index and pair arrays are
 * printed in workspace order, not sorted order, so the caller can see what
 * the solver received and what it produced.
 */
static void sel_trace_sort_workspace(const char *stage, uint32_t count_ptr,
                                       uint32_t count)
{
    uint32_t cap = wc3_sel_cap();
    uint32_t i;

    if (!sel_verbose_trace())
        return;
    (void)count_ptr;
    fprintf(SEL_OUT,
            "[select24] sort %s seq=%u ptr=%08X count=%u cap=%u%s\n",
            stage, g_sel_order_seq, count_ptr, count, cap,
            count > cap ? " OVER" : "");
    for (i = 0u; i < count && i < cap; ++i)
        fprintf(SEL_OUT,
                "[select24] sort %s i=%u idx=%u pair=%08X key=%08X\n",
                stage, i, sel_rd(count_ptr, SEL_GROUP_INDEX + i * 4u),
                sel_rd(count_ptr, SEL_GROUP_PAIR + i * 8u),
                sel_rd(count_ptr, SEL_GROUP_PAIR + i * 8u + 4u));
}
#endif

void wc3_sel_workspace_sort(uint32_t count_ptr)
{
    uint32_t count;
    uint32_t pair_end;
    uint32_t index_end;
    uint32_t saved_index;
    uint32_t saved_pair;
    uint32_t key_orig;
    uint32_t key_bits;
    uint32_t ebx;
    uint32_t edx;
    uint32_t ebp_edi;
    uint32_t esi;
    uint32_t eax;
    uint32_t ecx;

    count = rd32(count_ptr);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    sel_trace_sort_workspace("begin", count_ptr, count);
#endif
    if (count <= 1u)
        return;

    pair_end = count_ptr + SEL_GROUP_PAIR + count * 8u;
    index_end = count_ptr + 4u + count * 4u;
    ebp_edi = count;

    for (;;) {
        pair_end -= 8u;
        index_end -= 4u;
        ebp_edi -= 1u;
        saved_index = index_end;
        saved_pair = pair_end;
        ebx = ebp_edi;
        edx = ebp_edi;
        key_orig = rd32(pair_end);
        key_bits = key_orig;

        if (ebp_edi != 0u) {
            esi = pair_end;
            for (;;) {
                esi -= 8u;
                edx -= 1u;
                if (!(sel_f32(key_bits) > rdss(esi)))
                    break;
                ebx = edx;
                key_bits = rd32(esi);
                if (edx == 0u)
                    break;
            }

            if (ebx != ebp_edi) {
                /* saved_index and saved_pair are the guest slot addresses
                 * themselves ([ebp-8]/[ebp-4] in the lifted body), not
                 * pointers to those addresses. */
                eax = saved_index;
                ecx = count_ptr;
                esi = rd32(eax);
                edx = rd32(ecx + ebx * 4u + 4u);
                eax = saved_pair;
                ecx = saved_index;
                eax = rd32(eax + 4u);
                wr32(ecx, edx);
                ecx = count_ptr;
                edx = rd32(ecx + ebx * 8u + SEL_GROUP_PAIR);
                ecx = saved_pair;
                wr32(ecx, edx);
                edx = rd32(count_ptr + ebx * 8u + SEL_GROUP_PAIR + 4u);
                wr32(ecx + 4u, edx);
                edx = count_ptr;
                ecx = key_orig;
                wr32(edx + ebx * 4u + 4u, esi);
                wr32(edx + ebx * 8u + SEL_GROUP_PAIR, ecx);
                wr32(edx + ebx * 8u + SEL_GROUP_PAIR + 4u, eax);
            }
        }

        if (ebp_edi <= 1u)
            break;
    }
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    sel_trace_sort_workspace("end", count_ptr, count);
#endif
}

/*
 * Called by the LiftPass at 0x6F16A6EF instead of the 12-entry sort.  The
 * pre/post snapshots are the regression witness: if the old pair stride had
 * remained, pair 12/13 would land on +0x94/+0x9C and the post tail/checksum
 * would differ from the pre record.  With the 0x1F4 layout the tail is at
 * +0x1E4..+0x1F0 and must survive unchanged.
 */
void wc3_sel_group_sort(uint32_t group)
{
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    sel_trace_group_snapshot("sort-pre", group);
#else
    (void)group;
#endif
    wc3_sel_workspace_sort(group);
#if WC3_DEBUG && WC3_DEBUG_SELECTION
    sel_trace_group_snapshot("sort-post", group);
#endif
}

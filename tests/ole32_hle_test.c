/*
 * ole32_hle_test.c - T0 contract for the DirectShow facade behind cinematics.
 *
 * The game imports three ole32 entry points and drives a fixed slice of
 * DirectShow: CoCreateInstance(CLSID_FilterGraph, IID_IGraphBuilder) followed
 * by QueryInterface to IMediaEventEx / IMediaControl / IVideoWindow,
 * RenderFile, Run, SetNotifyWindow/GetEvent/FreeEventParams and Stop.  None of
 * that runs in a menu-only smoke test: a broken contract here first shows up
 * as a dead intro cinematic or a stuck "press any key" prompt.
 *
 * The module is linked against a fake KERNEL32-style registry, a mapped guest
 * window and a stub Wc3Platform.video, so the COM state machine can be driven
 * synchronously:
 *   - the synthetic CoCreateInstance/CoInitialize rows and their error codes;
 *   - the guest object layout (magic, kind, vtable in the HLE window) and the
 *     QueryInterface graph the game actually walks;
 *   - refcount arithmetic of the shared counter;
 *   - RenderFile's UTF-16 to host-path conversion, both branches;
 *   - Run/Stop against the host player, including the failure path;
 *   - completion reporting: WMU_CALL is posted once per pending event, the
 *     event codes match DirectShow, and GetEvent drains exactly once.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "platform.h"
#include "ole32_hle.h"

#define GUEST_BASE   0x20000000u
#define GUEST_SIZE   0x00100000u
#define HEAP_BASE    0x20010000u
#define HEAP_END     0x200E0000u
#define ARGS_BASE    0x200F0000u

/* Guest scratch: the GUIDs the module compares against, copied word for word
 * from the guest's .rdata representation (four little-endian dwords). */
#define G_CLSID_FG   0x20001000u
#define G_IID_UNK    0x20001020u
#define G_IID_GRAPH  0x20001040u
#define G_IID_FGRAPH 0x20001060u
#define G_IID_EVENT  0x20001080u
#define G_IID_EVNTEX 0x200010A0u
#define G_IID_CTRL   0x200010C0u
#define G_IID_VIDEO  0x200010E0u
#define G_PPV        0x20001100u
#define G_FAKE       0x20001120u
#define G_CODE       0x20001110u
#define G_P1         0x20001114u
#define G_P2         0x20001118u
#define G_PATH       0x20001200u

#define HLE_BASE     0x7F000000u
#define HLE_END      0x7F010000u

#define DS_S_OK                 0x00000000u
#define DS_E_NOTIMPL            0x80004001u
#define DS_E_NOINTERFACE        0x80004002u
#define DS_E_POINTER            0x80004003u
#define DS_E_OUTOFMEMORY        0x8007000Eu
#define DS_REGDB_E_CLASSNOTREG  0x80040154u
#define DS_CLASS_E_NOAGGREGATION 0x80040110u
#define DS_VFW_E_NO_EVENTS      0x8004020Au

#define EC_COMPLETE             1u
#define EC_USERABORT            2u
#define EC_ERRORABORT           3u

#define WMU_CALL                0x8001u
#define TEST_HWND               0x000A1234u

#define MAX_ROWS 128u

typedef struct {
    char dll[32];
    char name[64];
    void (*impl)(CPU *);
    uint32_t thunk;
} FakeRow;

static FakeRow g_rows[MAX_ROWS];
static unsigned g_row_count;
static int g_installed;

static uint8_t *g_mem;
uintptr_t g_guest_host_base;
static uint32_t g_base;
static uint32_t g_heap = HEAP_BASE;

/* Post-message recorder: hwnd, message and the call count. */
static uint32_t g_post_calls;
static uint32_t g_post_hwnd;
static uint32_t g_post_msg;

static char g_play_path[512];
static unsigned g_play_calls;
static unsigned g_stop_calls;
static int g_play_result;
static char g_resolve_prefix[64] = "resolved:";

static Wc3Platform g_platform;

static int fail(const char *message)
{
    fprintf(stderr, "ole32 hle: %s\n", message);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Guest window and the bridge the module calls into                  */
/* ------------------------------------------------------------------ */

static void *guest_ptr(uint32_t addr, uint32_t size)
{
    if (addr < g_base) return NULL;
    uint64_t off = (uint64_t)addr - g_base;
    if (off + size > GUEST_SIZE) return NULL;
    return g_mem + off;
}

int wc3_legacy_guest_ok(uint32_t addr, uint32_t size)
{
    if (addr < g_base) return 0;
    uint64_t off = (uint64_t)addr - g_base;
    return off <= GUEST_SIZE && (uint64_t)size <= GUEST_SIZE - off;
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
    uint8_t *p = guest_ptr(addr, 1u);
    return p ? *p : 0u;
}

uint16_t wc3_legacy_rd16g(uint32_t addr)
{
    uint8_t *p = guest_ptr(addr, 2u);
    uint16_t v = 0u;
    if (p) memcpy(&v, p, sizeof v);
    return v;
}

uint32_t wc3_legacy_rd32g(uint32_t addr)
{
    uint8_t *p = guest_ptr(addr, 4u);
    uint32_t v = 0u;
    if (p) memcpy(&v, p, sizeof v);
    return v;
}

void wc3_legacy_wr16g(uint32_t addr, uint16_t value)
{
    uint8_t *p = guest_ptr(addr, 2u);
    if (p) memcpy(p, &value, sizeof value);
}

void wc3_legacy_wr32g(uint32_t addr, uint32_t value)
{
    uint8_t *p = guest_ptr(addr, 4u);
    if (p) memcpy(p, &value, sizeof value);
}

uint32_t wc3_legacy_arg32(const CPU *cpu, unsigned index)
{
    if (!cpu) return 0u;
    return wc3_legacy_rd32g(cpu->esp + 4u + index * 4u);
}

uint32_t wc3_legacy_guest_alloc0(uint32_t size)
{
    uint32_t addr = (g_heap + 15u) & ~15u;
    if (size > HEAP_END - addr) return 0u;
    g_heap = addr + size;
    memset(guest_ptr(addr, size), 0, size);
    return addr;
}

void wc3_legacy_guest_free(uint32_t addr)
{
    (void)addr;
}

int wc3_legacy_hle_add(const char *dll, const char *name, int argc,
                       int cdecl_abi, void (*impl)(CPU *c))
{
    (void)argc;
    (void)cdecl_abi;
    if (!dll || !name || !impl) return -1;
    if (g_row_count >= MAX_ROWS) return -1;
    if (strlen(dll) >= sizeof g_rows[0].dll ||
        strlen(name) >= sizeof g_rows[0].name)
        return -1;
    FakeRow *r = &g_rows[g_row_count];
    strcpy(r->dll, dll);
    strcpy(r->name, name);
    r->impl = impl;
    r->thunk = HLE_BASE + g_row_count * 16u;
    g_row_count++;
    return 0;
}

int wc3_legacy_hle_bind_ordinal(const char *dll, uint16_t ordinal, int argc,
                                int cdecl_abi, void (*impl)(CPU *c))
{
    (void)dll; (void)ordinal; (void)argc; (void)cdecl_abi; (void)impl;
    return 0;
}

uint32_t wc3_legacy_hle_thunk_of(const char *dll, const char *name)
{
    if (!dll || !name) return 0u;
    for (unsigned i = 0; i < g_row_count; i++)
        if (!strcmp(g_rows[i].dll, dll) && !strcmp(g_rows[i].name, name))
            return g_rows[i].thunk;
    return 0u;
}

int wc3_legacy_hle_chain(const char *dll, const char *name,
                         void (*impl)(CPU *c),
                         void (**previous)(CPU *c))
{
    (void)dll;
    (void)name;
    (void)impl;
    if (previous) *previous = NULL;
    return 0;
}

void wc3_legacy_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp)
{
    (void)wp;
    (void)lp;
    g_post_calls++;
    g_post_hwnd = hwnd;
    g_post_msg = msg;
}

int wc3_legacy_resolve_path(const char *guest, char *out, size_t cap)
{
    if (!guest || !out || !cap) return 1;
    /* "Z:" is the sentinel for "the asset layer cannot map this path", so the
     * module's raw-guest fallback branch is reachable from the test. */
    if (guest[0] == 'Z' && guest[1] == ':') return 1;
    int n = snprintf(out, cap, "%s%s", g_resolve_prefix, guest);
    return (n > 0 && (size_t)n < cap) ? 0 : 1;
}

void dispatch(CPU *c, uint32_t target)
{
    (void)target;
    c->eax = 0u;
}

void dispatch_jmp(CPU *c, uint32_t target)
{
    (void)c;
    (void)target;
}

const Wc3Platform *wc3_platform(void)
{
    return &g_platform;
}

/* ------------------------------------------------------------------ */
/* Stub host player                                                   */
/* ------------------------------------------------------------------ */

static int fake_play(void *ctx, const char *path)
{
    (void)ctx;
    g_play_calls++;
    snprintf(g_play_path, sizeof g_play_path, "%s", path ? path : "(null)");
    return g_play_result;
}

static void fake_stop(void *ctx)
{
    (void)ctx;
    g_stop_calls++;
}

/* ------------------------------------------------------------------ */
/* Call helpers                                                       */
/* ------------------------------------------------------------------ */

static void put_guid(uint32_t at, uint32_t a, uint32_t b, uint32_t c,
                     uint32_t d)
{
    wc3_legacy_wr32g(at + 0u, a);
    wc3_legacy_wr32g(at + 4u, b);
    wc3_legacy_wr32g(at + 8u, c);
    wc3_legacy_wr32g(at + 12u, d);
}

static void put_wide(uint32_t at, const char *ascii)
{
    for (unsigned i = 0; ascii[i]; i++)
        wc3_legacy_wr16g(at + i * 2u, (uint16_t)(unsigned char)ascii[i]);
    wc3_legacy_wr16g(at + (uint32_t)strlen(ascii) * 2u, 0u);
}

static int invoke(const char *name, unsigned nargs, const uint32_t *args)
{
    FakeRow *row = NULL;
    for (unsigned i = 0; i < g_row_count; i++)
        if (!strcmp(g_rows[i].dll, "ole32.dll") &&
            !strcmp(g_rows[i].name, name)) {
            row = &g_rows[i];
            break;
        }
    if (!row) {
        fprintf(stderr, "ole32 hle: no row %s\n", name);
        return -1;
    }
    for (unsigned i = 0; i < nargs; i++)
        wc3_legacy_wr32g(ARGS_BASE + 4u + i * 4u, args[i]);
    CPU cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.esp = ARGS_BASE;
    row->impl(&cpu);
    return (int)cpu.eax;
}

static int call0(const char *name)
{
    return invoke(name, 0, NULL);
}

static int call1(const char *name, uint32_t a)
{
    uint32_t args[1] = { a };
    return invoke(name, 1, args);
}

static int call2(const char *name, uint32_t a, uint32_t b)
{
    uint32_t args[2] = { a, b };
    return invoke(name, 2, args);
}

static int call3x(const char *name, uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t args[3] = { a, b, c };
    return invoke(name, 3, args);
}

static int call4x(const char *name, uint32_t a, uint32_t b, uint32_t c,
                  uint32_t d)
{
    uint32_t args[4] = { a, b, c, d };
    return invoke(name, 4, args);
}

static int call5x(const char *name, uint32_t a, uint32_t b, uint32_t c,
                  uint32_t d, uint32_t e)
{
    uint32_t args[5] = { a, b, c, d, e };
    return invoke(name, 5, args);
}

/* CoCreateInstance(rclsid, outer, clsctx, riid, ppv) */
static int create_graph(void)
{
    wc3_legacy_wr32g(G_PPV, 0xDEADBEEFu);
    int hr = call5x("CoCreateInstance", G_CLSID_FG, 0u, 1u, G_IID_GRAPH, G_PPV);
    return hr;
}

/* A fresh facade: drop the previous movie, then create a new graph.  The
 * module resets its notify window, event and refcount in CoCreateInstance. */
static uint32_t fresh_graph(int *hr_out)
{
    if (g_installed) call0("CoUninitialize");
    int hr = create_graph();
    if (hr_out) *hr_out = hr;
    return wc3_legacy_rd32g(G_PPV);
}

static int expect_post(unsigned count, const char *what)
{
    if (g_post_calls != count) {
        fprintf(stderr, "ole32 hle: %s: %u post(s), want %u\n",
                what, g_post_calls, count);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Scenarios                                                          */
/* ------------------------------------------------------------------ */

static int scenario_install(void)
{
    if (wc3_hle_ole32_install() != 0) return fail("install failed");
    if (wc3_hle_ole32_install() != 0) return fail("second install failed");

    static const char *const rows[] = {
        "CoInitialize", "CoUninitialize", "CoCreateInstance",
        "DShow_QI", "DShow_AddRef", "DShow_Release",
        "DShow_RenderFile", "DShow_GetEvent", "DShow_FreeEventParams",
        "DShow_SetNotifyWindow", "DShow_Run", "DShow_Stop",
        "DShow_put_WindowStyle", "DShow_put_Owner", "DShow_put_MessageDrain",
        "DShow_SetWindowPosition",
    };
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        uint32_t thunk = wc3_legacy_hle_thunk_of("ole32.dll", rows[i]);
        if (!thunk) {
            fprintf(stderr, "ole32 hle: row %s missing\n", rows[i]);
            return 1;
        }
        if (thunk < HLE_BASE || thunk >= HLE_END)
            return fail("thunk outside the HLE window");
    }
    /* Idempotent install must not duplicate rows: every name resolves to the
     * first registration. */
    unsigned count = 0;
    for (unsigned i = 0; i < g_row_count; i++)
        if (!strcmp(g_rows[i].dll, "ole32.dll") &&
            !strcmp(g_rows[i].name, "CoCreateInstance"))
            count++;
    if (count != 1) return fail("install duplicated the CoCreateInstance row");
    return 0;
}

static int scenario_create_errors(void)
{
    uint32_t obj;

    int hr = call5x("CoCreateInstance", G_CLSID_FG, 0u, 1u, G_IID_GRAPH, 0u);
    if (hr != (int)DS_E_POINTER) return fail("null ppv must be E_POINTER");

    wc3_legacy_wr32g(G_PPV, 0xDEADBEEFu);
    hr = call5x("CoCreateInstance", G_CLSID_FG, 0x11110000u, 1u, G_IID_GRAPH,
                G_PPV);
    if (hr != (int)DS_CLASS_E_NOAGGREGATION)
        return fail("non-null outer must be CLASS_E_NOAGGREGATION");
    if (wc3_legacy_rd32g(G_PPV) != 0u)
        return fail("failed CoCreateInstance must clear ppv");

    /* A different CLSID: the module must not hand out its graph. */
    put_guid(G_CLSID_FG + 16u, 0x12345678u, 0u, 0u, 0u);
    hr = call5x("CoCreateInstance", G_CLSID_FG + 16u, 0u, 1u, G_IID_GRAPH,
                G_PPV);
    if (hr != (int)DS_REGDB_E_CLASSNOTREG)
        return fail("unknown CLSID must be REGDB_E_CLASSNOTREG");
    if (wc3_legacy_rd32g(G_PPV) != 0u) return fail("unknown CLSID wrote ppv");

    /* Right CLSID, wrong IID: no interface, ppv untouched at zero. */
    hr = call5x("CoCreateInstance", G_CLSID_FG, 0u, 1u, G_IID_VIDEO, G_PPV);
    if (hr != (int)DS_E_NOINTERFACE)
        return fail("IVideoWindow on the class factory must be E_NOINTERFACE");
    if (wc3_legacy_rd32g(G_PPV) != 0u)
        return fail("E_NOINTERFACE must leave ppv zero");

    hr = create_graph();
    if (hr != (int)DS_S_OK) return fail("CoCreateInstance(IGraphBuilder) failed");
    obj = wc3_legacy_rd32g(G_PPV);
    if (!obj) return fail("CoCreateInstance returned a null object");
    if (wc3_legacy_rd32g(obj + 4u) != 0x44535631u)
        return fail("guest object magic is not DSV1");
    if (wc3_legacy_rd32g(obj + 8u) != 0u) return fail("graph kind is not 0");
    uint32_t vtbl = wc3_legacy_rd32g(obj);
    if (vtbl < g_base || vtbl >= g_base + GUEST_SIZE)
        return fail("vtable is not in guest memory");
    if (wc3_legacy_rd32g(vtbl + 0u) !=
        wc3_legacy_hle_thunk_of("ole32.dll", "DShow_QI"))
        return fail("vtable slot 0 is not DShow_QI");
    /* Slot 7 on the graph is a method the module does not supply.  It must
     * stay zero: the explicit-failure rule, not a silent success. */
    if (wc3_legacy_rd32g(vtbl + 7u * 4u) != 0u)
        return fail("unused vtable slot is not zero");
    return 0;
}

static int qi(uint32_t self, uint32_t riid, uint32_t *out_hr)
{
    wc3_legacy_wr32g(G_PPV, 0xDEADBEEFu);
    int hr = call3x("DShow_QI", self, riid, G_PPV);
    if (out_hr) *out_hr = (uint32_t)hr;
    return (int)wc3_legacy_rd32g(G_PPV);
}

static int scenario_query_interface(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (hr != (int)DS_S_OK || !graph) return fail("graph create failed");

    uint32_t same = (uint32_t)qi(graph, G_IID_UNK, (uint32_t *)&hr);
    if (hr != DS_S_OK || same != graph)
        return fail("IUnknown on the graph must return the graph itself");

    struct { uint32_t iid; uint32_t kind; const char *name; } want[] = {
        { G_IID_GRAPH,  0u, "IGraphBuilder" },
        { G_IID_FGRAPH, 0u, "IFilterGraph" },
        { G_IID_EVENT,  1u, "IMediaEvent" },
        { G_IID_EVNTEX, 1u, "IMediaEventEx" },
        { G_IID_CTRL,   2u, "IMediaControl" },
        { G_IID_VIDEO,  3u, "IVideoWindow" },
    };
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
        uint32_t obj = (uint32_t)qi(graph, want[i].iid, (uint32_t *)&hr);
        if (hr != DS_S_OK || !obj) {
            fprintf(stderr, "ole32 hle: QI(%s) failed\n", want[i].name);
            return 1;
        }
        if (wc3_legacy_rd32g(obj + 8u) != want[i].kind) {
            fprintf(stderr, "ole32 hle: QI(%s) returned kind %u\n",
                    want[i].name, wc3_legacy_rd32g(obj + 8u));
            return 1;
        }
        /* Every handed-out interface must QI back to IUnknown. */
        uint32_t back = (uint32_t)qi(obj, G_IID_UNK, (uint32_t *)&hr);
        if (hr != DS_S_OK || back != obj)
            return fail("IUnknown did not round-trip");
    }

    uint32_t control = (uint32_t)qi(graph, G_IID_CTRL, (uint32_t *)&hr);
    if (!control) return fail("control object missing");
    uint32_t other = (uint32_t)qi(control, G_IID_GRAPH, (uint32_t *)&hr);
    if ((uint32_t)hr != DS_E_NOINTERFACE || other != 0u)
        return fail("IGraphBuilder on IMediaControl must be E_NOINTERFACE");

    /* A stale or forged pointer must be rejected, not dereferenced.  Use a
     * scratch object: the facade caches its own guest objects and never
     * repairs them, so damaging a live one here would carry into the next
     * scenario (and that is a test bug, not a module bug). */
    wc3_legacy_wr32g(G_FAKE + 0u, 0u);
    wc3_legacy_wr32g(G_FAKE + 4u, 0x44535631u);   /* magic ok */
    wc3_legacy_wr32g(G_FAKE + 8u, 99u);           /* kind out of range */
    other = (uint32_t)qi(G_FAKE, G_IID_UNK, (uint32_t *)&hr);
    if ((uint32_t)hr != DS_E_POINTER || other != 0u)
        return fail("object with an unknown kind must be E_POINTER");

    wc3_legacy_wr32g(G_FAKE + 4u, 0u);            /* magic damaged */
    wc3_legacy_wr32g(G_FAKE + 8u, 0u);
    other = (uint32_t)qi(G_FAKE, G_IID_UNK, (uint32_t *)&hr);
    if ((uint32_t)hr != DS_E_POINTER || other != 0u)
        return fail("object with a bad magic must be E_POINTER");

    other = (uint32_t)qi(graph, 0x20001000u, (uint32_t *)&hr);  /* CLSID */
    if ((uint32_t)hr != DS_E_NOINTERFACE || other != 0u)
        return fail("a non-IID GUID must be E_NOINTERFACE");
    return 0;
}

/* Refcount numbers are worth printing on failure: an off-by-one here is the
 * difference between "the facade leaks" and "the facade tears down early". */
static int expect_ref(const char *what, const char *method, uint32_t self,
                      int want)
{
    int got = call1(method, self);
    if (got != want) {
        fprintf(stderr, "ole32 hle: %s: %s returned %d, want %d\n",
                what, method, got, want);
        return 0;
    }
    return 1;
}

static int scenario_refcount(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (!graph) return fail("graph create failed");

    if (!expect_ref("after create", "DShow_AddRef", graph, 2)) return 1;
    if (!expect_ref("second AddRef", "DShow_AddRef", graph, 3)) return 1;
    if (!expect_ref("first Release", "DShow_Release", graph, 2)) return 1;
    if (!expect_ref("second Release", "DShow_Release", graph, 1)) return 1;
    if (!expect_ref("final Release", "DShow_Release", graph, 0)) return 1;
    if (!expect_ref("below zero", "DShow_Release", graph, 0)) return 1;

    /* QI takes its own reference; that is what the guest expects when it
     * stores the returned pointer. */
    graph = fresh_graph(&hr);
    if (!expect_ref("second movie", "DShow_AddRef", graph, 2)) return 1;
    (void)qi(graph, G_IID_CTRL, NULL);
    if (!expect_ref("after QI", "DShow_Release", graph, 2)) return 1;
    return 0;
}

static int scenario_render_and_run(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (!graph) return fail("graph create failed");

    g_play_calls = 0;
    g_play_result = 0;
    put_wide(G_PATH, "Movies\\Intro.avi");

    /* Run before RenderFile: no path, so the player must not be asked and the
     * guest gets an error event instead of a silent success. */
    g_post_calls = 0;
    if (call1("DShow_Run", graph) != (int)DS_S_OK)
        return fail("Run must return S_OK even with no file");
    if (g_play_calls != 0) return fail("Run without RenderFile called play");

    /* The failure path must leave the player stopped, so a later Stop is not
     * a second stop of a player that never started. */
    g_stop_calls = 0;
    if (call1("DShow_Stop", graph) != (int)DS_S_OK)
        return fail("Stop after a failed Run");
    if (g_stop_calls != 0) return fail("Stop of a never-started player");

    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed");
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run failed");
    if (g_play_calls != 1) return fail("Run did not ask the player exactly once");
    if (strcmp(g_play_path, "resolved:Movies\\Intro.avi") != 0) {
        fprintf(stderr, "ole32 hle: play path is '%s'\n", g_play_path);
        return 1;
    }

    /* A path the asset layer cannot resolve keeps the raw guest string,
     * which is what the host player receives. */
    put_wide(G_PATH, "Z:\\Missing\\Intro.avi");
    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed on the unresolved path");
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run failed");
    if (g_play_calls != 2) return fail("second Run did not reach the player");
    if (strcmp(g_play_path, "Z:\\Missing\\Intro.avi") != 0) {
        fprintf(stderr, "ole32 hle: fallback path is '%s'\n", g_play_path);
        return 1;
    }

    /* A path longer than the 32-UTF-16-unit validation window exercises
     * multiple windows and preserves the full converted path. */
    char long_path[160];
    memset(long_path, 'x', sizeof long_path - 1u);
    long_path[0] = 'Z';
    long_path[1] = ':';
    long_path[2] = '\\';
    long_path[sizeof long_path - 1u] = '\0';
    put_wide(G_PATH, long_path);
    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed on the long path");
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run failed");
    if (g_play_calls != 3) return fail("long-path Run did not reach the player");
    if (strcmp(g_play_path, long_path) != 0) {
        fprintf(stderr, "ole32 hle: long path is '%s'\n", g_play_path);
        return 1;
    }

    /* A player that refuses the file must produce EC_ERRORABORT, and the
     * facade must not stay "running". */
    g_play_result = -1;
    g_post_calls = 0;
    if (call3x("DShow_SetNotifyWindow", graph, TEST_HWND, WMU_CALL) !=
        (int)DS_S_OK)
        return fail("SetNotifyWindow failed");
    if (call1("DShow_Run", graph) != (int)DS_S_OK)
        return fail("Run with a refusing player");
    if (g_play_calls != 4) return fail("refusing player was not called");
    if (!expect_post(1u, "failed start")) return 1;
    int code = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (code != (int)DS_S_OK) return fail("GetEvent after a failed start");
    if (wc3_legacy_rd32g(G_CODE) != EC_ERRORABORT)
        return fail("failed start must report EC_ERRORABORT");

    g_stop_calls = 0;
    if (call1("DShow_Stop", graph) != (int)DS_S_OK)
        return fail("Stop after a failed start");
    if (g_stop_calls != 0)
        return fail("Stop touched the player after a failed start");
    return 0;
}

static int scenario_completion(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (!graph) return fail("graph create failed");

    g_play_calls = 0;
    g_play_result = 0;
    g_post_calls = 0;
    put_wide(G_PATH, "Movies\\End.avi");
    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed");

    /* Completion before the window is registered: the event is kept and the
     * post happens when the game registers, exactly as the real graph does. */
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(0u, "completion without a window")) return 1;
    if (call3x("DShow_SetNotifyWindow", graph, TEST_HWND, WMU_CALL) !=
        (int)DS_S_OK)
        return fail("SetNotifyWindow failed");
    if (!expect_post(1u, "registration after completion")) return 1;
    if (g_post_hwnd != TEST_HWND || g_post_msg != WMU_CALL)
        return fail("WMU_CALL went to the wrong window or message");

    /* Registering the same window again must not queue a second wakeup for
     * the same unread event. */
    if (call3x("DShow_SetNotifyWindow", graph, TEST_HWND, WMU_CALL) !=
        (int)DS_S_OK)
        return fail("repeated SetNotifyWindow failed");
    if (!expect_post(1u, "repeated SetNotifyWindow")) return 1;

    /* The host may report the same completion twice (ended + a late state
     * change).  One unread event is one wakeup: a second WMU_CALL for an event
     * the guest has not consumed yet would make its WndProc believe a second
     * movie finished. */
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(1u, "repeated completion")) return 1;

    int rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_S_OK) return fail("GetEvent after completion");
    if (wc3_legacy_rd32g(G_CODE) != EC_COMPLETE) return fail("EC_COMPLETE");
    if (wc3_legacy_rd32g(G_P1) != 0u || wc3_legacy_rd32g(G_P2) != 0u)
        return fail("completion params must be zero");

    wc3_legacy_wr32g(G_CODE, 0xAAAA5555u);
    rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_VFW_E_NO_EVENTS)
        return fail("GetEvent must drain exactly once");
    if (wc3_legacy_rd32g(G_CODE) != 0xAAAA5555u)
        return fail("GetEvent wrote through an empty queue");

    if (call4x("DShow_FreeEventParams", graph, EC_COMPLETE, 0u, 0u) !=
        (int)DS_S_OK)
        return fail("FreeEventParams failed");

    /* After the guest consumed the event, a new completion is a new event. */
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(2u, "completion after GetEvent")) return 1;
    rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_S_OK) return fail("second GetEvent");
    if (wc3_legacy_rd32g(G_CODE) != EC_COMPLETE) return fail("second EC_COMPLETE");

    /* The other two status codes the host can report. */
    wc3_hle_ole32_video_finished(2);
    rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_S_OK || wc3_legacy_rd32g(G_CODE) != EC_USERABORT)
        return fail("status 2 must be EC_USERABORT");
    wc3_hle_ole32_video_finished(7);
    rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_S_OK || wc3_legacy_rd32g(G_CODE) != EC_ERRORABORT)
        return fail("status 7 must be EC_ERRORABORT");
    return 0;
}

static int scenario_stop(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (!graph) return fail("graph create failed");

    g_play_calls = 0;
    g_stop_calls = 0;
    g_post_calls = 0;
    g_play_result = 0;
    put_wide(G_PATH, "Movies\\Abort.avi");
    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed");
    if (call3x("DShow_SetNotifyWindow", graph, TEST_HWND, WMU_CALL) !=
        (int)DS_S_OK)
        return fail("SetNotifyWindow failed");
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run failed");
    if (g_play_calls != 1) return fail("Run did not start the player");

    if (call1("DShow_Stop", graph) != (int)DS_S_OK) return fail("Stop failed");
    if (g_stop_calls != 1) return fail("Stop did not stop the player");
    if (call1("DShow_Stop", graph) != (int)DS_S_OK) return fail("second Stop");
    if (g_stop_calls != 1) return fail("second Stop stopped the player again");

    /* A completion that arrives after an explicit stop is stale: the guest
     * already left the movie, so it must not get a wakeup for it. */
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(0u, "completion after Stop")) return 1;
    int rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_VFW_E_NO_EVENTS)
        return fail("Stop must clear the pending event");

    /* A later movie still works: Run clears the cancellation. */
    g_post_calls = 0;
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run after Stop");
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(1u, "completion after restart")) return 1;
    return 0;
}

/* CoUninitialize must drop the pending event and stop the player, and the
 * next CoCreateInstance must start from a clean facade. */
static int scenario_uninitialize(void)
{
    int hr;
    uint32_t graph = fresh_graph(&hr);
    if (!graph) return fail("graph create failed");

    g_post_calls = 0;
    g_stop_calls = 0;
    g_play_result = 0;
    put_wide(G_PATH, "Movies\\Exit.avi");
    if (call2("DShow_RenderFile", graph, G_PATH) != (int)DS_S_OK)
        return fail("RenderFile failed");
    if (call3x("DShow_SetNotifyWindow", graph, TEST_HWND, WMU_CALL) !=
        (int)DS_S_OK)
        return fail("SetNotifyWindow failed");
    if (call1("DShow_Run", graph) != (int)DS_S_OK) return fail("Run failed");

    if (call0("CoUninitialize") != (int)DS_S_OK)
        return fail("CoUninitialize failed");
    if (g_stop_calls != 1) return fail("CoUninitialize left the player running");

    /* The notify window is gone, so a late completion cannot post. */
    g_post_calls = 0;
    wc3_hle_ole32_video_finished(0);
    if (!expect_post(0u, "completion after CoUninitialize")) return 1;

    graph = fresh_graph(&hr);
    if (hr != (int)DS_S_OK || !graph)
        return fail("graph create after CoUninitialize failed");
    int rc = call5x("DShow_GetEvent", graph, G_CODE, G_P1, G_P2, 0u);
    if (rc != (int)DS_VFW_E_NO_EVENTS)
        return fail("the new facade inherited an event");
    return 0;
}

int main(void)
{
    g_mem = mmap((void *)(uintptr_t)GUEST_BASE, GUEST_SIZE,
                 PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (g_mem == MAP_FAILED) {
        fprintf(stderr, "ole32 hle: cannot map the guest window\n");
        return 2;
    }
    g_base = GUEST_BASE;

    g_platform.video.play = fake_play;
    g_platform.video.stop = fake_stop;

    put_guid(G_CLSID_FG, 0xE436EBB3u, 0x11CE524Fu, 0x2000539Fu, 0x70A70BAFu);
    put_guid(G_IID_UNK, 0x00000000u, 0x00000000u, 0x000000C0u, 0x46000000u);
    put_guid(G_IID_GRAPH, 0x56A868A9u, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);
    put_guid(G_IID_FGRAPH, 0x56A8689Fu, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);
    put_guid(G_IID_EVENT, 0x56A868B6u, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);
    put_guid(G_IID_EVNTEX, 0x56A868C0u, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);
    put_guid(G_IID_CTRL, 0x56A868B1u, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);
    put_guid(G_IID_VIDEO, 0x56A868B4u, 0x11CE0AD4u, 0x20003AB0u, 0x70A70BAFu);

    if (scenario_install() != 0) return 1;
    g_installed = 1;

    if (scenario_create_errors() != 0) return 1;
    if (scenario_query_interface() != 0) return 1;
    if (scenario_refcount() != 0) return 1;
    if (scenario_render_and_run() != 0) return 1;
    if (scenario_completion() != 0) return 1;
    if (scenario_stop() != 0) return 1;
    if (scenario_uninitialize() != 0) return 1;

    printf("ole32 hle: ok\n");
    return 0;
}

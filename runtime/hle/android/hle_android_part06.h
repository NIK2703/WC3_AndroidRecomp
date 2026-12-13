int hle_android_request_display_mode(uint32_t width, uint32_t height)
{
    SCALE_LOG("hle: request %ux%u half=%d presented=%d current=%ux%u",
              width, height, g_half_resolution, g_guest_presented, g_display_w,
              g_display_h);
    if (!hle_android_display_mode_supported(width, height)) {
        RES_LOG("request %ux%u -> not in device mode table", width, height);
        SCALE_LOG("hle: request %ux%u rejected by mode table", width, height);
        return 0;
    }

    if (g_half_resolution) {
        uint32_t hw = 0, hh = 0;
        if (half_display_mode(&hw, &hh) &&
            (width != hw || height != hh)) {
            if (!g_guest_presented) {
                /* The game has not shown a frame yet: a saved native mode or a
                 * hardcoded fallback must not steal the launch from the grid.
                 * Keep half and report success so the caller does not enter a
                 * fallback loop. */
                RES_LOG("startup mode %ux%u -> keep half %ux%u", width, height,
                        hw, hh);
                SCALE_LOG("hle: startup request %ux%u -> keep half %ux%u",
                          width, height, hw, hh);
                return hle_android_select_display_mode(hw, hh);
            }
            /* In-game Video options won: the grid and the exact 2x path turn
             * off, and the selected mode is then presented through the normal
             * compositor scale (smoothing included). */
            RES_LOG("runtime mode %ux%u -> disable half grid", width, height);
            SCALE_LOG("hle: runtime request %ux%u -> disable half", width,
                      height);
            hle_android_disable_half_resolution(width, height);
        }
    }

    return hle_android_select_display_mode(width, height);
}

static void u_get_system_metrics(CPU *c)
{
    uint32_t index = arg32(c, 0);
    uint32_t w, h;
    if (!hle_android_current_display_mode(&w, &h)) { w = 800; h = 600; }
    switch (index) {
    case 0:  /* SM_CXSCREEN */
    case 61: /* SM_CXMAXIMIZED */
    case 78: /* SM_CXVIRTUALSCREEN */
        c->eax = w;
        break;
    case 1:  /* SM_CYSCREEN */
    case 62: /* SM_CYMAXIMIZED */
    case 79: /* SM_CYVIRTUALSCREEN */
        c->eax = h;
        break;
    case 80: /* SM_CMONITORS */
        c->eax = 1;
        break;
    default:
        /* The old HLE answered 800 to every metric.  Keep that for the
         * unrelated metrics so this change only affects screen geometry. */
        c->eax = 800;
        break;
    }
    RES_LOG("GetSystemMetrics(%u) -> %u (screen %ux%u)", index, c->eax, w, h);
}

static void u_enum_display_settings(CPU *c)
{
    uint32_t num = arg32(c, 1), dm = arg32(c, 2);
    uint32_t w = 0, h = 0, hz = hle_android_display_refresh_rate();
    if (!dm || !guest_ok(dm, 156)) { c->hle_last_error = 0; c->eax = 0; return; }
    if (num == 0xFFFFFFFFu || num == 0xFFFFFFFEu) {
        /* ENUM_CURRENT_SETTINGS and ENUM_REGISTRY_SETTINGS.  The game reads
         * ENUM_CURRENT_SETTINGS before its hardcoded fallback table; returning
         * false there leaves uninitialised stack values in its mode globals. */
        if (!hle_android_current_display_mode(&w, &h)) {
            hle_android_default_display_mode(&w, &h);
        }
    } else if (!hle_android_display_mode(num, &w, &h)) {
        c->hle_last_error = 0;
        c->eax = 0;
        RES_LOG("EnumDisplaySettingsA(%u) -> none", num);
        return;
    }
    memset((void *)(uintptr_t)guest_host_ptr(dm), 0, 156);
    wr16g(dm + 36, 156);
    wr32g(dm + 40, DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY);
    wr32g(dm + 104, 32);
    wr32g(dm + 108, w);
    wr32g(dm + 112, h);
    wr32g(dm + 120, hz);
    c->eax = 1;
    RES_LOG("EnumDisplaySettingsA(%u) -> %ux%u@%u", num, w, h, hz);
}

static void u_enum_display_devices(CPU *c)
{
    uint32_t num = arg32(c, 1), dev = arg32(c, 2);
    if (num != 0 || !dev || !guest_ok(dev, 32)) { c->eax = 0; return; }
    memset((void *)(uintptr_t)guest_host_ptr(dev), 0, 32);
    memcpy((void *)(uintptr_t)guest_host_ptr(dev), "\\\\.\\DISPLAY1", 13);
    c->eax = 1;
}

static void u_change_display_settings(CPU *c)
{
    uint32_t dm = arg32(c, 0);
    uint32_t flags = arg32(c, 1);
    if (!dm) {
        /* ChangeDisplaySettings(NULL, 0) means "back to the desktop".  There
         * is no separate desktop on Android, so keep the selected mode. */
        RES_LOG("ChangeDisplaySettings(NULL, %u) -> keep %ux%u",
                flags, g_display_w, g_display_h);
        c->eax = 0;
        return;
    }
    if (!guest_ok(dm, 156)) { c->eax = DISP_CHANGE_BADMODE; return; }
    uint32_t w = rd32g(dm + 108), h = rd32g(dm + 112);
    if (!w || !h) { c->eax = 0; return; }
    int supported = hle_android_display_mode_supported(w, h);
    if (!supported) {
        /* The game's hardcoded fallback table is 800x600 and 640x480.  Those
         * must fail here, otherwise the fallback replaces the device-relative
         * mode that EnumDisplaySettings(ENUM_CURRENT_SETTINGS) just returned. */
        c->eax = DISP_CHANGE_BADMODE;
        RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> BADMODE", w, h, flags);
        return;
    }
    if (!(flags & 0x00000002u)) { /* CDS_TEST */
        if (!hle_android_request_display_mode(w, h)) {
            c->eax = DISP_CHANGE_BADMODE;
            RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> apply failed",
                    w, h, flags);
            return;
        }
    }
    c->eax = 0;
    RES_LOG("ChangeDisplaySettings(%ux%u, flags=%u) -> ok%s", w, h, flags,
            (flags & 0x00000002u) ? " (test)" : "");
}

static void u_system_parameters_info(CPU *c) { (void)c; c->eax = 1; }
static void u_get_menu(CPU *c) { c->eax = 0; }
static void u_create_menu(CPU *c) { c->eax = 0x00060000u + (g_fake_next += 4); }
static void u_destroy_menu(CPU *c) { (void)c; c->eax = 1; }
static void u_get_menu_item_count(CPU *c) { (void)c; c->eax = 0; }
static void u_open_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_close_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_empty_clipboard(CPU *c) { (void)c; c->eax = 1; }
static void u_get_clipboard_data(CPU *c) { (void)c; c->eax = 0; }
static void u_set_clipboard_data(CPU *c) { (void)c; c->eax = 1; }
static void u_set_capture(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef("probe SetCapture logical=%08X down=%d",
                                    g_mouse_buttons, g_mouse_down);
#endif
    (void)c;
    c->eax = 0;
}
static void u_release_capture(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef("probe ReleaseCapture logical=%08X down=%d",
                                    g_mouse_buttons, g_mouse_down);
#endif
    (void)c;
    c->eax = 1;
}
static void u_window_from_point(CPU *c) { (void)c; c->eax = 0; }

static void g_create_solid_brush(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_get_stock_object(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_select_object(CPU *c) { c->eax = 0x00070000u + (g_fake_next += 4); }
static void g_delete_object(CPU *c) { (void)c; c->eax = 1; }
static void g_set_bk_mode(CPU *c) { (void)c; c->eax = 1; }
static void g_set_text_color(CPU *c) { (void)c; c->eax = 1; }
static void g_get_text_extent(CPU *c) { u_get_text_extent(c); }

/* --- registry -----------------------------------------------------------
 * A flat in-memory store.  The launcher opens its settings key and reads the
 * values it wrote last time; when every open fails it silently falls back to
 * defaults, and at least one of those defaults leaves the archive-selection
 * table empty (0x6FD3C650), which is fatal.  Keys therefore have to open and
 * values have to round-trip. */
#define REG_MAX 64
typedef struct {
    char key[96];
    char name[64];
    uint32_t type;
    uint32_t len;
    unsigned char data[512];
    int used;
} RegVal;
static RegVal g_reg[REG_MAX];

static RegVal *reg_find(const char *key, const char *name)
{
    for (int i = 0; i < REG_MAX; i++)
        if (g_reg[i].used && !strcasecmp(g_reg[i].key, key) && !strcasecmp(g_reg[i].name, name))
            return &g_reg[i];
    return NULL;
}

static RegVal *reg_slot(const char *key, const char *name)
{
    RegVal *v = reg_find(key, name);
    if (v) return v;
    for (int i = 0; i < REG_MAX; i++) {
        if (!g_reg[i].used) {
            g_reg[i].used = 1;
            snprintf(g_reg[i].key, sizeof g_reg[i].key, "%s", key);
            snprintf(g_reg[i].name, sizeof g_reg[i].name, "%s", name);
            g_reg[i].type = 1;
            g_reg[i].len = 0;
            return &g_reg[i];
        }
    }
    return NULL;
}

/* The handle encodes the index into g_reg of the *key*, not of a value, so a
 * key handle stays valid while values are added. */
#define REG_HKEY_BASE 0x00030000u
/* The subkey most recently opened.  Queries and writes resolve against it, so
 * "Video\reswidth" and "Misc\reswidth" stay distinct. */
static char g_reg_key[96] = "Software\\Blizzard Entertainment\\Warcraft III";

/* Only the game's own subtree exists.  Answering "open" for every key would
 * also turn off the launcher's first-run detection for unrelated keys, which
 * decides whether it writes its defaults. */
static int reg_is_ours(const char *sub)
{
    if (!sub) return 0;
    while (*sub == '\\') sub++;
    return !strncasecmp(sub, "Software\\Blizzard Entertainment\\Warcraft III",
                        strlen("Software\\Blizzard Entertainment\\Warcraft III"));
}

static void a_reg_open_key(CPU *c)
{
    const char *sub = gstr(arg32(c, 1));
    uint32_t out = arg32(c, 4);
    if (!reg_is_ours(sub)) {
#if WC3_DEBUG
        fprintf(stderr, "[reg] RegOpenKeyExA(\"%s\") -> not ours\n", sub);
#endif
        c->hle_last_error = 2;
        c->eax = 2;
        return;
    }
    snprintf(g_reg_key, sizeof g_reg_key, "%s", sub);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegOpenKeyExA(\"%s\")\n", g_reg_key);
#endif
    if (out && guest_ok(out, 4)) wr32g(out, REG_HKEY_BASE);
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_query_value(CPU *c)
{
    const char *name = gstr(arg32(c, 1));
    uint32_t ptype = arg32(c, 3), buf = arg32(c, 4), plen = arg32(c, 5);
    RegVal *v = reg_find(g_reg_key, name);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegQueryValueExA(\"%s\") -> %s\n", name, v ? "found" : "missing");
#endif
    if (!v) { c->hle_last_error = 2; c->eax = 2; return; }
    if (ptype && guest_ok(ptype, 4)) wr32g(ptype, v->type);
    if (!buf || !plen || !guest_ok(plen, 4)) { c->eax = 0; return; }
    uint32_t cap = rd32g(plen);
    uint32_t n = v->len < cap ? v->len : cap;
    if (guest_ok(buf, n)) memcpy((void *)(uintptr_t)guest_host_ptr(buf), v->data, n);
    wr32g(plen, v->len);
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_set_value(CPU *c)
{
    const char *name = gstr(arg32(c, 1));
    uint32_t type = arg32(c, 2), data = arg32(c, 4), len = arg32(c, 5);
    RegVal *v = reg_slot(g_reg_key, name);
    if (!v) { c->hle_last_error = 8; c->eax = 8; return; }
    v->type = type;
    v->len = len > sizeof v->data ? (uint32_t)sizeof v->data : len;
    if (data && guest_ok(data, v->len)) memcpy(v->data, guest_host_ptr(data), v->len);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegSetValueExA(\"%s\") len=%u\n", name, len);
#endif
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_create_key(CPU *c)
{
    const char *sub = gstr(arg32(c, 1));
    uint32_t disp = arg32(c, 3), out = arg32(c, 4);
    (void)disp;
    if (sub && *sub) snprintf(g_reg_key, sizeof g_reg_key, "%s", sub);
    if (out && guest_ok(out, 4)) wr32g(out, REG_HKEY_BASE);
#if WC3_DEBUG
    fprintf(stderr, "[reg] RegCreateKeyExA(\"%s\")\n", g_reg_key);
#endif
    c->hle_last_error = 0;
    c->eax = 0;
}

static void a_reg_close_key(CPU *c) { (void)c; c->hle_last_error = 0; c->eax = 0; }

/* A fresh Windows install has the game's Sound key populated by the
 * installer/first run.  The Android registry starts empty, so every setting
 * read would otherwise look "missing" and the game would use its silent
 * defaults.  Seed the same sane defaults a normal user has: music and effects
 * on, positional/environmental audio on, both volumes at 100%.  Do not seed
 * "nosoundwarn": the sound path is real now, so the game's own failure panel
 * must be allowed to appear if initialization ever regresses.  The one
 * exception is the product sound switch below: with sound turned off there is
 * no device on purpose, and the panel must not park the game. */
static void reg_seed_sound_defaults(void)
{
    static const struct { const char *name; uint32_t value; } d[] = {
        { "music",         1 },
        { "musicvolume",   100 },
        { "sfx",           1 },
        { "sfxvolume",     100 },
        { "ambient",       1 },
        { "movement",      1 },
        { "unit",          1 },
        { "positional",    1 },
        { "environmental", 1 },
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             d[i].name);
        if (!v) continue;
        v->type = 4;             /* REG_DWORD */
        v->len = 4;
        memset(v->data, 0, sizeof v->data);
        v->data[0] = d[i].value;
    }
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    /* WC3_NOSOUND=1 is the diagnostic companion to the -nosound command-line
     * switch above.  It does not pretend sound succeeded; it only suppresses
     * the game's own failure panel so a map-load investigation is not parked
     * on a modal dialog when Miles cannot open a device. */
    const char *ns = getenv("WC3_NOSOUND");
    if (ns && *ns && strcmp(ns, "0")) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             "nosoundwarn");
        if (v) {
            v->type = 4;         /* REG_DWORD */
            v->len = 4;
            memset(v->data, 0, sizeof v->data);
            v->data[0] = 1;
        }
    }
#endif
    /* The launch settings can turn sound off.  The guest then has no audio
     * device at all, so Miles cannot open one: seed the game's own
     * "nosoundwarn" flag, otherwise the missing device parks the game on its
     * sound failure panel.  This is a product decision and not a diagnostic,
     * so it is compiled into every build. */
    const char *product_sound = getenv("WC3_SOUND");
    if (product_sound && *product_sound && strcmp(product_sound, "0") == 0) {
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Sound",
                             "nosoundwarn");
        if (v) {
            v->type = 4;         /* REG_DWORD */
            v->len = 4;
            memset(v->data, 0, sizeof v->data);
            v->data[0] = 1;
        }
    }
}

/* The Android registry is in memory and starts empty.  Without a Video key
 * the launcher falls back to 800x600 before it ever asks D3D9, so seed the
 * mode app_boot selected (the launcher override or the native surface) plus
 * the colour/refresh fields a normal Windows install has.  The game's own
 * resolution menu overwrites these at run time; only the initial value
 * matters here.
 *
 * lockfb is a DWORD on the Windows reference install and is 0 there.  The
 * Android backend has to present the same value before the launcher reads
 * the Video key; otherwise the missing value takes the launcher down its
 * default path. */
static void reg_seed_resolution_defaults(void)
{
    uint32_t w = 0, h = 0;
    /* app_boot selects an explicit launch mode before this seed runs.  Use the
     * selected mode so the guest does not immediately change back to native. */
    if (!hle_android_current_display_mode(&w, &h) &&
        !hle_android_default_display_mode(&w, &h)) return;
    static const struct { const char *name; uint32_t value; } d[] = {
        { "reswidth",     0 },
        { "resheight",    0 },
        { "colordepth",   32 },
        { "refreshrate",  60 },
        { "adapter",      0 },
        { "lockfb",       0 },
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) {
        uint32_t value = d[i].value;
        if (!strcmp(d[i].name, "reswidth")) value = w;
        if (!strcmp(d[i].name, "resheight")) value = h;
        RegVal *v = reg_slot("Software\\Blizzard Entertainment\\Warcraft III\\Video",
                             d[i].name);
        if (!v) continue;
        v->type = 4;             /* REG_DWORD */
        v->len = 4;
        memset(v->data, 0, sizeof v->data);
        memcpy(v->data, &value, 4);
    }
    RES_LOG("registry video default %ux%u colour=32 refresh=60", w, h);
}

static void a_get_user_name(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *s = "player";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        if (n >= 4) wr32g(n, (uint32_t)len + 1);
    }
    c->eax = 1;
}

static void s_shell_execute(CPU *c)
{
#if WC3_DEBUG
    fprintf(stderr, "[sh] ShellExecuteA(\"%s\")\n", gstr(arg32(c, 2)));
#endif
    c->eax = 0;
}

/* ------------------------------------------------------------------ */
/* Direct3D 9                                                          */
/* ------------------------------------------------------------------ */
/* game.dll does not import d3d9: it calls LoadLibraryA("d3d9.dll") at
 * 6F13FD6D and resolves Direct3DCreate9 with GetProcAddress, so the whole API
 * arrives through the HLE thunk window.  The object model is the host's
 * (runtime/host/hle_d3d9.cpp): one guest vtable per interface, every slot an
 * HLE thunk, `this` in argument 0, __stdcall throughout.
 *
 * What is implemented here is the *null* backend.  It answers the API and
 * reports one fixed adapter so the boot can be followed past DirectX init, and
 * returns D3D_OK for anything that would draw.  The Vulkan backend replaces the
 * bodies, not the plumbing - see docs/ANDROID.md plan step 3. */

#include "d3d9_tables.h"

#define D3D_OK              0x00000000u
#define D3DERR_INVALIDCALL  0x8876086Cu
#define D3DERR_NOTAVAILABLE 0x8876086Au

#define D3D9_KIND_D3D9   0
#define D3D9_KIND_DEVICE 1
#define D3D9_KIND_RES    2

/* Object header, same four dwords the host's make_obj() lays down. */
#define OBJ_VT     0
#define OBJ_KIND   4
#define OBJ_PARENT 8

enum {
    /* 0 means "this thunk is not a d3d9 method slot", so the default op must
     * not be 0 - d3d9_entry uses the table as its validity flag too. */
    OP_NOP = 1,          /* D3D_OK, no output                      */
    OP_QI,               /* hand back the object itself            */
    OP_ADDREF,
    OP_RELEASE,
    OP_ADAPTER_COUNT,
    OP_ADAPTER_IDENT,
    OP_DISPLAY_MODE,
    OP_ADAPTER_MODE_COUNT,
    OP_ENUM_MODES,
    OP_CAPS,
    OP_CREATE_DEVICE,
    OP_TEXTURE_MEM,
    OP_NEWOBJ,           /* write a fresh object of a given iface  */
    OP_SINGLETON,        /* write the d3d9 or the device object    */
    OP_LOCK_RECT,        /* fill D3DLOCKED_RECT with real memory   */
    OP_LOCK_BUFFER       /* fill void **ppbData for Lock()         */
};

static uint32_t g_d3d9_vt[D3D9_IFACE_COUNT];
static uint32_t g_d3d9_d3d_obj, g_d3d9_device_obj;
static int      g_d3d9_ready;
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
static int      g_d3d9_trace;
#endif
static uint8_t  g_d3d9_op[HLE_MAX];
static uint8_t  g_d3d9_iface[HLE_MAX];    /* which interface the slot belongs to */
static uint8_t  g_d3d9_out[HLE_MAX];      /* argument index of the out-pointer */
static uint8_t  g_d3d9_outif[HLE_MAX];    /* interface that argument receives   */

static HleEnt *reg_ent(const char *dll, const char *name, uint16_t ord,
                       HleFn fn, int argc, int cdecl_abi);      /* defined below */
const char *hle_describe(uint32_t thunk);                       /* defined below */

static uint32_t d3d9_obj(uint32_t iface, uint32_t kind, uint32_t parent)
{
    uint32_t o = hle_alloc0(0x10);
    if (!o) return 0;
    wr32g(o + OBJ_VT, g_d3d9_vt[iface]);
    wr32g(o + OBJ_KIND, kind);
    wr32g(o + OBJ_PARENT, parent);
    return o;
}

/* Which interface a Create/Get method hands back, and in which argument
 * (0-based, excluding `this`).  Everything else defaults to D3D_OK. */
static const struct { const char *m; uint8_t iface; uint8_t out; } g_d3d9_outs[] = {
    { "CreateTexture",               D3D9_IFACE_IDirect3DTexture9,        6 },
    { "CreateVolumeTexture",         D3D9_IFACE_IDirect3DVolumeTexture9,  7 },
    { "CreateCubeTexture",           D3D9_IFACE_IDirect3DCubeTexture9,    5 },
    { "CreateVertexBuffer",          D3D9_IFACE_IDirect3DVertexBuffer9,   4 },
    { "CreateIndexBuffer",           D3D9_IFACE_IDirect3DIndexBuffer9,    4 },
    { "CreateRenderTarget",          D3D9_IFACE_IDirect3DSurface9,        6 },
    { "CreateDepthStencilSurface",   D3D9_IFACE_IDirect3DSurface9,        6 },
    { "CreateOffscreenPlainSurface", D3D9_IFACE_IDirect3DSurface9,        4 },
    { "GetBackBuffer",               D3D9_IFACE_IDirect3DSurface9,        3 },
    { "GetRenderTarget",             D3D9_IFACE_IDirect3DSurface9,        1 },
    { "GetDepthStencilSurface",      D3D9_IFACE_IDirect3DSurface9,        0 },
    { "GetSurfaceLevel",             D3D9_IFACE_IDirect3DSurface9,        1 },
    { "GetCubeMapSurface",           D3D9_IFACE_IDirect3DSurface9,        2 },
    { "GetVolumeLevel",              D3D9_IFACE_IDirect3DVolume9,         1 },
    { "CreateStateBlock",            D3D9_IFACE_IDirect3DStateBlock9,     1 },
    { "CreateQuery",                 D3D9_IFACE_IDirect3DQuery9,          1 },
    { "CreateVertexDeclaration",     D3D9_IFACE_IDirect3DVertexDeclaration9, 1 },
    { "CreateVertexShader",          D3D9_IFACE_IDirect3DVertexShader9,   1 },
    { "CreatePixelShader",           D3D9_IFACE_IDirect3DPixelShader9,    1 },
    { "CreateAdditionalSwapChain",   D3D9_IFACE_IDirect3DSwapChain9,      1 },
    { "GetSwapChain",                D3D9_IFACE_IDirect3DSwapChain9,      1 },
    { "GetContainer",                D3D9_IFACE_IDirect3DResource9,       1 },
    { "GetDirect3D",                 D3D9_IFACE_IDirect3D9,               0 },
    { "GetDevice",                   D3D9_IFACE_IDirect3DDevice9,         0 },
};

/* D3DCAPS9 field offsets, so the game's capability checks see a coherent
 * device instead of a zeroed struct (a zero MaxTextureWidth makes it reject
 * the adapter outright). */
#define CAPS_MAXTEXW      88
#define CAPS_MAXTEXH      92
#define CAPS_MAXPRIM     180
#define CAPS_MAXVINDEX   184
#define CAPS_MAXSTREAMS  188
#define CAPS_VSHADER     196
#define CAPS_MAXVCONST   200
#define CAPS_PSHADER     204
#define CAPS_SIZE        212

static void d3d9_fill_caps(uint32_t p)
{
    if (!p || !guest_ok(p, CAPS_SIZE)) return;
    memset((void *)(uintptr_t)guest_host_ptr(p), 0, CAPS_SIZE);
    wr32g(p + 8,  0x00020000u);        /* Caps: D3DCAPS_READ_SCANLINE-ish  */
    wr32g(p + 28, 0x00000020u);        /* DevCaps: D3DDEVCAPS_HWTRANSFORMANDLIGHT */
    wr32g(p + CAPS_MAXTEXW,    2048);
    wr32g(p + CAPS_MAXTEXH,    2048);
    wr32g(p + 96,              256);    /* MaxVolumeExtent */
    wr32g(p + 100,             2048);   /* MaxTextureRepeat */
    wr32g(p + 104,             2048);   /* MaxTextureAspectRatio */
    wr32g(p + 108,             4);      /* MaxAnisotropy */
    wr32g(p + 148,             8);      /* MaxTextureBlendStages */
    wr32g(p + 152,             8);      /* MaxSimultaneousTextures */
    wr32g(p + 156,             0x40u);  /* VertexProcessingCaps */
    wr32g(p + 160,             8);      /* MaxActiveLights */
    wr32g(p + CAPS_MAXPRIM,    0xFFFF);
    wr32g(p + CAPS_MAXVINDEX,  0xFFFF);
    wr32g(p + CAPS_MAXSTREAMS, 16);
    wr32g(p + 192,             256);    /* MaxStreamStride */
    wr32g(p + CAPS_VSHADER,    0xFFFE0101u);  /* vs_1_1, software */
    wr32g(p + CAPS_MAXVCONST,  96);
    wr32g(p + CAPS_PSHADER,    0xFFFFFFFFu);  /* no pixel shaders */
}

static void d3d9_fill_mode(uint32_t p, uint32_t w, uint32_t h)
{
    if (!p || !guest_ok(p, 16)) return;
    wr32g(p + 0, w);
    wr32g(p + 4, h);
    wr32g(p + 8, 60);      /* RefreshRate */
    wr32g(p + 12, 22);     /* D3DFMT_X8R8G8B8 */
}

/* The game enumerates adapter modes with
 * `for (i = 0; EnumAdapterModes(a, fmt, i, &m) == D3D_OK; i++)`, so always
 * returning D3D_OK is an infinite loop: the first run reached mode 0x530C and
 * 21 261 calls before the probe was killed.  A real list with a real end is the
 * whole fix. */
static const struct { uint16_t w, h; } g_d3d9_modes[] = {
    {  640,  480 }, {  800,  600 }, { 1024,  768 }, { 1152,  864 },
    { 1280,  720 }, { 1280,  960 }, { 1280, 1024 }, { 1440,  900 },
    { 1600, 1200 }, { 1920, 1080 },
};
#define D3D9_MODE_COUNT ((unsigned)(sizeof g_d3d9_modes / sizeof g_d3d9_modes[0]))

static void d3d9_fill_ident(uint32_t p)
{
    if (!p || !guest_ok(p, 1100)) return;
    memset((void *)(uintptr_t)guest_host_ptr(p), 0, 1100);
    strcpy((char *)(uintptr_t)guest_host_ptr(p), "wc3-recomp");
    strcpy((char *)(uintptr_t)guest_host_ptr(p + 512), "Android null adapter");
    strcpy((char *)(uintptr_t)guest_host_ptr(p + 1024), "\\\\.\\DISPLAY1");
    wr32g(p + 1064, 0x1414);   /* VendorId */
    wr32g(p + 1068, 0x0001);   /* DeviceId */
}

/* LockRect hands the game a writable pointer, so a null backend still needs
 * real memory behind it: the engine uploads texture data through
 * `D3DLOCKED_RECT.pBits`, and leaving the struct untouched makes it write
 * through whatever was on the caller's stack (round 4: address 1).  One
 * scratch surface is enough - the contents are discarded, and every lock is
 * followed by an unlock before the next one. */
#define D3D9_LOCK_W 1024
#define D3D9_LOCK_H 768
#define D3D9_LOCK_PITCH (D3D9_LOCK_W * 4)
static uint32_t g_d3d9_lock_bits;
/* Vertex/index buffers are locked through void **ppbData, not a D3DLOCKED_RECT.
 * The null backend still has to return writable guest memory: the engine fills
 * every mesh it creates, and leaving the out-pointer untouched writes through
 * whatever was on the stack.  16 MiB covers the meshes loaded during boot. */
#define D3D9_BUFFER_BYTES (16u * 1024u * 1024u)
static uint32_t g_d3d9_buffer_bits;

static void d3d9_entry(CPU *c)
{
    unsigned h = (unsigned)((c->eip - GUEST_HLE_BASE) / HLE_STRIDE);
    if (h >= HLE_MAX || !g_d3d9_op[h]) {
        c->eax = D3DERR_INVALIDCALL;
        return;
    }
    uint32_t self = arg32(c, 0);
    unsigned f = g_d3d9_iface[h];
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if (g_d3d9_trace)
        fprintf(stderr, "[d3d9] %-46s this=%08X a=%08X %08X %08X\n",
                hle_describe(c->eip), self,
                arg32(c, 1), arg32(c, 2), arg32(c, 3));
#endif

    switch (g_d3d9_op[h]) {
    case OP_QI:      c->eax = self ? self : D3DERR_INVALIDCALL; return;
    case OP_ADDREF:  c->eax = 1; return;
    case OP_RELEASE: c->eax = 1; return;
    case OP_ADAPTER_COUNT:     c->eax = 1; return;
    case OP_ADAPTER_MODE_COUNT: c->eax = D3D9_MODE_COUNT; return;
    case OP_TEXTURE_MEM:       c->eax = 256u * 1024u * 1024u; return;
    /* arg32(c, n) counts `this` as n == 0, so parameter k is arg32(c, k + 1).
     * The first cut of this file used the parameter index directly and wrote
     * every out-pointer one slot low: GetDeviceCaps filled address 1,
     * GetAdapterIdentifier filled Flags, and CreateDevice wrote the device into
     * the D3DPRESENT_PARAMETERS struct, leaving *ppDevice null - the game then
     * dereferenced it at 6F142CD4 and died at 0x0. */
    case OP_ADAPTER_IDENT:
        d3d9_fill_ident(arg32(c, 3));            /* GetAdapterIdentifier(a, flags, p) */
        c->eax = D3D_OK; return;
    case OP_DISPLAY_MODE:
        d3d9_fill_mode(arg32(c, f == D3D9_IFACE_IDirect3D9 ? 2 : 1), 1024, 768);
        c->eax = D3D_OK; return;
    case OP_ENUM_MODES: {
        uint32_t i = arg32(c, 3);
        if (i >= D3D9_MODE_COUNT) { c->eax = D3DERR_INVALIDCALL; return; }
        d3d9_fill_mode(arg32(c, 4), g_d3d9_modes[i].w, g_d3d9_modes[i].h);
        c->eax = D3D_OK;
        return;
    }
    case OP_CAPS:
        d3d9_fill_caps(arg32(c, f == D3D9_IFACE_IDirect3D9 ? 3 : 2));
        c->eax = D3D_OK; return;
    case OP_CREATE_DEVICE: {
        uint32_t pp = arg32(c, 6);               /* ppReturnedDeviceInterface */
        if (!g_d3d9_device_obj)
            g_d3d9_device_obj = d3d9_obj(D3D9_IFACE_IDirect3DDevice9, D3D9_KIND_DEVICE, 0);
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        fprintf(stderr, "[d3d9] CreateDevice(adapter=%u type=%u hwnd=%08X flags=%08X) -> %08X\n",
                arg32(c, 1), arg32(c, 2), arg32(c, 3), arg32(c, 4),
                g_d3d9_device_obj);
#endif
        if (pp && guest_ok(pp, 4)) wr32g(pp, g_d3d9_device_obj);
        c->eax = D3D_OK;
        return;
    }
    case OP_SINGLETON: {
        uint32_t pp = arg32(c, g_d3d9_out[h] + 1);
        uint32_t o = (g_d3d9_outif[h] == D3D9_IFACE_IDirect3D9)
                   ? g_d3d9_d3d_obj : g_d3d9_device_obj;
        if (pp && guest_ok(pp, 4)) wr32g(pp, o);
        c->eax = D3D_OK;
        return;
    }
    case OP_NEWOBJ: {
        uint32_t pp = arg32(c, g_d3d9_out[h] + 1);
        uint32_t o = d3d9_obj(g_d3d9_outif[h], D3D9_KIND_RES, g_d3d9_device_obj);
        if (pp && guest_ok(pp, 4)) wr32g(pp, o);
        c->eax = D3D_OK;
        return;
    }
    case OP_LOCK_RECT: {
        /* LockRect(D3DLOCKED_RECT *pLocked, const RECT *pRect, DWORD flags) */
        uint32_t pl = arg32(c, 1);
        if (!g_d3d9_lock_bits)
            g_d3d9_lock_bits = hle_alloc0(D3D9_LOCK_PITCH * D3D9_LOCK_H);
        if (pl && guest_ok(pl, 8)) {
            wr32g(pl, D3D9_LOCK_PITCH);
            wr32g(pl + 4, g_d3d9_lock_bits);
        }
        c->eax = D3D_OK;
        return;
    }
    case OP_LOCK_BUFFER: {
        /* Lock(offset, size, void **ppbData, flags) */
        uint32_t offset = arg32(c, 1);
        uint32_t pp = arg32(c, 3);
        if (!g_d3d9_buffer_bits)
            g_d3d9_buffer_bits = hle_alloc0(D3D9_BUFFER_BYTES);
        if (offset >= D3D9_BUFFER_BYTES)
            offset = 0;
        if (pp && guest_ok(pp, 4))
            wr32g(pp, g_d3d9_buffer_bits + offset);
        c->eax = D3D_OK;
        return;
    }
    default:
        c->eax = D3D_OK;
        return;
    }
}

static void d3d9_build(void)
{
    if (g_d3d9_ready) return;
    g_d3d9_ready = 1;

    for (unsigned f = 0; f < D3D9_IFACE_COUNT; f++) {
        const D3D9Iface *iface = &g_d3d9_ifaces[f];
        uint32_t vt = hle_alloc0(iface->count * 4u);
        g_d3d9_vt[f] = vt;
        for (unsigned i = 0; i < iface->count; i++) {
            const char *mn = iface->methods[i].name;
            char name[96];
            snprintf(name, sizeof name, "%s::%s", iface->name, mn);
            HleEnt *e = reg_ent("d3d9.dll", name, 0, d3d9_entry,
                                iface->methods[i].argc + 1, 0);
            unsigned h = (unsigned)(e - g_hle);

            /* Every object has QueryInterface/AddRef/Release at 0/1/2, and
             * every other slot defaults to "succeed, change nothing". */
            uint8_t op = OP_NOP;
            if (!strcmp(mn, "QueryInterface")) op = OP_QI;
            else if (!strcmp(mn, "AddRef"))    op = OP_ADDREF;
            else if (!strcmp(mn, "Release"))   op = OP_RELEASE;
            else if (!strcmp(mn, "GetAdapterCount")) op = OP_ADAPTER_COUNT;
            else if (!strcmp(mn, "GetAdapterModeCount")) op = OP_ADAPTER_MODE_COUNT;
            else if (!strcmp(mn, "GetAvailableTextureMem")) op = OP_TEXTURE_MEM;
            else if (!strcmp(mn, "GetAdapterIdentifier")) op = OP_ADAPTER_IDENT;
            else if (!strcmp(mn, "GetAdapterDisplayMode") ||
                     !strcmp(mn, "GetDisplayMode")) op = OP_DISPLAY_MODE;
            else if (!strcmp(mn, "EnumAdapterModes")) op = OP_ENUM_MODES;
            else if (!strcmp(mn, "GetDeviceCaps")) op = OP_CAPS;
            else if (!strcmp(mn, "CreateDevice")) op = OP_CREATE_DEVICE;
            else if (!strcmp(mn, "LockRect")) op = OP_LOCK_RECT;
            else if (!strcmp(mn, "Lock") &&
                     (f == D3D9_IFACE_IDirect3DVertexBuffer9 ||
                      f == D3D9_IFACE_IDirect3DIndexBuffer9)) op = OP_LOCK_BUFFER;
            else {
                for (unsigned k = 0; k < sizeof g_d3d9_outs / sizeof g_d3d9_outs[0]; k++) {
                    if (strcmp(mn, g_d3d9_outs[k].m)) continue;
                    g_d3d9_out[h]   = g_d3d9_outs[k].out;
                    g_d3d9_outif[h] = g_d3d9_outs[k].iface;
                    op = (g_d3d9_outs[k].iface == D3D9_IFACE_IDirect3D9 ||
                          g_d3d9_outs[k].iface == D3D9_IFACE_IDirect3DDevice9)
                       ? OP_SINGLETON : OP_NEWOBJ;
                    break;
                }
            }
            g_d3d9_iface[h] = (uint8_t)f;
            g_d3d9_op[h] = op;
            wr32g(vt + i * 4u, GUEST_HLE_BASE + h * HLE_STRIDE);
        }
    }
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    fprintf(stderr, "[d3d9] guest vtables built: %u interfaces\n", D3D9_IFACE_COUNT);
#endif
}

/* ------------------------------------------------------------------ */
/* backend selection: null vs DXVK                                     */
/* ------------------------------------------------------------------ */

/* The *real* guest Direct3D 9 COM surface is runtime/host/hle_d3d9.cpp - the
 * same file the Windows host links, 324 method slots over 16 interfaces - and
 * on Android it is backed by DXVK (hle_d3d9_dxvk.cpp), which picks 3.1.1 or
 * 1.10.3 when the device is created.  It is compiled
 * into the image only when build_boot_probe.ps1 is given -D3D9, and used only
 * when WC3_D3D9=dxvk is set: the null backend above stays the default, so a
 * DXVK regression can never take the boot milestone down with it.
 *
 * Weak on purpose.  Without -D3D9 the symbol does not exist at all, and the
 * check below is what keeps that a supported build instead of a link error. */
extern void hle_register_d3d9(void) __attribute__((weak));

static int g_d3d9_dxvk = -1;

static int d3d9_want_dxvk(void)
{
    if (g_d3d9_dxvk < 0) {
        const char *e = getenv("WC3_D3D9");
        int want = e && strcmp(e, "dxvk") == 0;
        if (want && !hle_register_d3d9) {
            fprintf(stderr, "[d3d9] WC3_D3D9=dxvk but this image has no DXVK "
                            "layer; rebuild with -D3D9.  Using the null backend.\n");
            want = 0;
        }
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        if (want) fprintf(stderr, "[d3d9] backend: DXVK\n");
#endif
        g_d3d9_dxvk = want;
    }
    return g_d3d9_dxvk;
}

static void h_create_d3d9(CPU *c)
{
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if (!g_d3d9_trace) {
        const char *tr = getenv("WC3_D3D9_TRACE");
        g_d3d9_trace = tr && *tr ? atoi(tr) : 0;
    }
#endif
    d3d9_build();
    if (!g_d3d9_d3d_obj)
        g_d3d9_d3d_obj = d3d9_obj(D3D9_IFACE_IDirect3D9, D3D9_KIND_D3D9, 0);
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    fprintf(stderr, "[d3d9] Direct3DCreate9(%u) -> guest=%08X (null backend)\n",
            arg32(c, 0), g_d3d9_d3d_obj);
#endif
    c->eax = g_d3d9_d3d_obj;
}

/* ------------------------------------------------------------------ */
/* ijl15.dll's static CRT                                              */
/* ------------------------------------------------------------------ */

/* ijl15.dll is the Intel JPEG Library.  It is not a thin Win32 wrapper: it
 * links a *static* MSVC 8 CRT, so its entry point is __crtDllMain, which
 * builds _environ, installs the stdio handle table and runs the C
 * initialisers before DllMain ever sees DLL_PROCESS_ATTACH.  Those steps call
 * KERNEL32 directly, and a stub that returns 0 there does not merely lose a
 * value - the CRT carries on with a NULL _environ / a bogus codepage and
 * faults several frames below the guest, where the crash handler can only see
 * ijlInit as "the last import entered".
 *
 * runtime/host/hle.c already answers these for the Windows host ("They are
 * pure OS services"); these are the POSIX versions.  Where Windows has no
 * POSIX equivalent (the locale NLS entry points) the answer is a clean
 * failure rather than a plausible-looking table: returning 0 makes MSVCR80
 * fall back to its built-in C-locale tables, which is the correct behaviour,
 * whereas returning success with a zeroed buffer would give it a character
 * classification table in which no character is a letter or a digit.
 *
 * Order matters as much as the answers: every entry below is bound before
 * ijl15's entry runs (boot_probe.c calls it immediately after mapping). */

static uint32_t g_env_a, g_env_w;

/* The CRT walks the block as NAME=VALUE\0 ... \0 and stops at the empty
 * string, so an empty block is a legal (if minimal) environment.  ijl15 reads
 * no variable; it only requires _environ to be a valid NULL-terminated
 * array.  The block is cached because Windows keeps it alive for the life of
 * the process and the CRT may hold the pointer. */
static void h_get_environment_a(CPU *c)
{
    if (!g_env_a) {
        g_env_a = hle_guest_alloc(2);
        if (g_env_a) { wr8g(g_env_a, 0); wr8g(g_env_a + 1, 0); }
    }
    c->eax = g_env_a;
}
static void h_get_environment_w(CPU *c)
{
    if (!g_env_w) {
        g_env_w = hle_guest_alloc(4);
        if (g_env_w) { wr16g(g_env_w, 0); wr16g(g_env_w + 2, 0); }
    }
    c->eax = g_env_w;
}
static void h_free_environment(CPU *c)
{
    /* Same as the Windows host: the block is a cached guest copy that lives
     * until the process exits, so releasing it here is a no-op. */
    (void)c;
    c->eax = 1;
}
static void h_get_environment_variable_a(CPU *c)
{
    /* Nothing is set, so every lookup is "not found".  ERROR_ENVVAR_NOT_FOUND
     * is what the CRT checks for; a 0 return with a stale last-error would
     * make it treat the variable as present-but-empty. */
    (void)c;
    c->hle_last_error = 203;
    c->eax = 0;
}
/* win.ini profile queries: Miles asks for MSS/MSSDebug and uses the default
 * when the key is absent, which is what this host returns.  The output buffer
 * must be terminated even when the default is empty; leaving it untouched
 * makes Miles read stale guest bytes. */
static uint32_t copy_profile_default(CPU *c)
{
    const char *def = gstr(arg32(c, 2));
    uint32_t out = arg32(c, 3), n = arg32(c, 4);
    if (!out || !n || !guest_ok(out, n)) return 0;
    size_t len = def ? strlen(def) : 0;
    if (len >= n) len = n - 1;
    if (len) memcpy((void *)(uintptr_t)guest_host_ptr(out), def, len);
    ((char *)(uintptr_t)guest_host_ptr(out))[len] = 0;
    return (uint32_t)len;
}
static void h_get_profile_string_a(CPU *c) { c->eax = copy_profile_default(c); }
static void h_get_profile_int_a(CPU *c)
{
    const char *def = gstr(arg32(c, 2));
    c->eax = def ? (uint32_t)atoi(def) : 0;
}
static void h_set_error_mode(CPU *c) { (void)c; c->eax = 0; }
static void h_get_error_mode(CPU *c) { (void)c; c->eax = 0x8000; }
static void h_set_std_handle(CPU *c) { (void)c; c->eax = 1; }
static void h_set_handle_count(CPU *c) { c->eax = arg32(c, 0); }
static void h_lstrlen_a(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    c->eax = s ? (uint32_t)strlen(s) : 0;
}
static void h_lstrcpyn_a(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && n && guest_ok(dst, n)) {
        const char *s = gstr(src);
        uint32_t i = 0;
        while (i + 1 < n && s[i]) { wr8g(dst + i, (uint8_t)s[i]); i++; }
        wr8g(dst + i, 0);
    }
    c->eax = dst;
}

/* CPINFO is 20 bytes: MaxCharSize, DefaultChar[2], LeadByte[12].  The CRT
 * reads MaxCharSize to size its multibyte buffer and copies LeadByte into
 * _mbctype; a zeroed struct makes MaxCharSize 0 and _mbclen() returns 0 for
 * every byte, so the CRT stops consuming its input.  GetACP() is 1251 here
 * (h_get_acp), a single-byte codepage, so MaxCharSize 1 and no lead bytes is
 * the truthful answer for it. */
static void h_get_cp_info(CPU *c)
{
    uint32_t cp = arg32(c, 0), out = arg32(c, 1);
    if (!out || !guest_ok(out, 20)) { c->eax = 0; return; }
    memset((void *)(uintptr_t)guest_host_ptr(out), 0, 20);
    uint32_t maxch = (cp == 65001u) ? 4u : (cp == 1200u || cp == 1201u) ? 2u : 1u;
    wr32g(out, maxch);
    wr8g(out + 4, '?');                 /* DefaultChar[0] */
    c->eax = 1;
}

static void h_get_string_type_a(CPU *c) { (void)c; c->eax = 0; }
static void h_get_string_type_w(CPU *c) { (void)c; c->eax = 0; }
static void h_lcmap_string_a(CPU *c) { (void)c; c->eax = 0; }
static void h_lcmap_string_w(CPU *c) { (void)c; c->eax = 0; }

static void h_rtl_unwind(CPU *c)
{
    /* Same reasoning as the Windows host: the guest runs on the host C stack,
     * so there are no guest SEH frames to unwind.  Reaching this means a guest
     * exception was raised; fail loudly instead of pretending it was handled. */
    fprintf(stderr, "[hle] RtlUnwind(target=%08X ip=%08X rec=%08X) reached\n",
            arg32(c, 0), arg32(c, 1), arg32(c, 2));
    hle_android_report();
    abort();
}

static void h_exit_process(CPU *c)
{
    const uint32_t code = arg32(c, 0);

    fprintf(stderr, "[hle] ExitProcess(%u)\n", code);
    fflush(NULL);
    hle_android_report();
    fflush(NULL);
    if (code)
        wc3_crash_emit("ExitProcess", code, NULL, 0);
    else
        wc3_crash_export_log();
    _exit((int)code);
}

/* ------------------------------------------------------------------ */
/* registry table                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *dll;
    const char *name;
    HleFn       fn;
    uint16_t    argc;
    uint8_t     cdecl_abi;
    uint16_t    ord;        /* ordinal-only imports match on this, not the name */
} HleDef;

#define K(n, fn, argc)  { "KERNEL32.dll", n, fn, argc, 0 }
#define KC(n, fn, argc) { "KERNEL32.dll", n, fn, argc, 1 }
#define CR(n, fn, argc) { "MSVCR80.dll", n, fn, argc, 1 }
#define U(n, fn, argc)  { "USER32.dll", n, fn, argc, 0 }
#define UC(n, fn, argc) { "USER32.dll", n, fn, argc, 1 }
#define V(n, fn, argc)  { "VERSION.dll", n, fn, argc, 0 }
#define G(n, fn, argc)  { "GDI32.dll", n, fn, argc, 0 }
#define A(n, fn, argc)  { "ADVAPI32.dll", n, fn, argc, 0 }
#define S(n, fn, argc)  { "SHELL32.dll", n, fn, argc, 0 }
#define I(n, fn, argc)  { "IMM32.dll", n, fn, argc, 0 }
#define W(n, fn, argc)  { "WINMM.dll", n, fn, argc, 0 }

static const HleDef g_defs[] = {
    /* ---- d3d9: reached only through LoadLibraryA + GetProcAddress ---- */
    { "d3d9.dll", "Direct3DCreate9", h_create_d3d9, 1, 0 },
    /* ---- KERNEL32: process / module / strings ---- */
    K("GetVersion", h_get_version, 0),
    K("GetVersionExA", h_get_version_ex, 1),
    /* Everything a 2006-era CPU reports is available here; PF_FLOATING_POINT_
     * PRECISION_ERRATA (0) is the one a CRT must answer "no" to. */
    K("IsProcessorFeaturePresent", h_is_processor_feature, 1),
    K("DisableThreadLibraryCalls", h_one, 1),
    K("GetLastError", h_get_last_error, 0),
    K("SetLastError", h_set_last_error, 1),
    K("EncodePointer", h_identity, 1),
    K("DecodePointer", h_identity, 1),
    K("GetSystemInfo", h_get_system_info, 1),
    /* Same layout; a stub that returns without filling it leaves the caller
     * memcpy-ing a garbage length (one run died at 0x1F87C6C1). */
    K("GetNativeSystemInfo", h_get_system_info, 1),
    K("CreateToolhelp32Snapshot", h_toolhelp_snapshot, 2),
    K("GetProcessId", h_zero, 1),
    K("Process32First", h_process32_next, 2),
    K("Process32Next", h_process32_next, 2),
    K("GlobalMemoryStatus", h_global_memory_status, 1),
    K("GetStartupInfoA", h_get_startup_info, 1),
    K("GetCommandLineA", h_get_command_line, 0),
    K("GetProfileStringA", h_get_profile_string_a, 5),
    K("GetProfileIntA", h_get_profile_int_a, 3),
    K("SetErrorMode", h_set_error_mode, 1),
    K("GetErrorMode", h_get_error_mode, 0),
    K("GetModuleFileNameA", h_get_module_file_name, 3),
    K("GetWindowsDirectoryA", h_get_windows_directory, 2),
    K("GetSystemDirectoryA", h_get_system_directory, 2),
    K("GetCurrentDirectoryA", h_get_current_directory, 2),
    K("SetCurrentDirectoryA", h_set_current_directory, 1),
    K("GetTempPathA", h_get_temp_path_a, 2),
    K("GetTempPathW", h_get_temp_path_w, 2),
    K("GetFullPathNameA", h_get_full_path_name, 4),
    K("GetModuleHandleA", h_get_module_handle, 1),
    K("LoadLibraryA", h_load_library, 1),
    K("FreeLibrary", h_free_library, 1),
    K("GetProcAddress", h_get_proc_address, 2),
    K("GetACP", h_get_acp, 0),
    K("MultiByteToWideChar", h_multibyte_to_widechar, 6),
    /* Eight parameters, not six: CodePage, dwFlags, lpWideCharStr,
     * cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar,
     * lpUsedDefaultChar.  With argc 6, hle_call() popped 24 bytes instead of
     * 32 and left esp 8 bytes low, so every caller that read a local straight
     * after the call read the wrong slot.  Nothing did until ijl15's static CRT
     * converted its environment block and stored the result as _environ: it
     * read 1 instead of a pointer and then walked it (docs/ANDROID.md round 7).
     * runtime/host/hle.c has always registered 8. */
    K("WideCharToMultiByte", h_widechar_to_multibyte, 8),
    K("GetLocaleInfoA", h_get_locale_info, 4),
    K("GetUserDefaultLCID", h_get_user_default_lcid, 0),
    K("GetSystemDefaultLangID", h_get_system_default_langid, 0),
    K("GetUserDefaultLangID", h_get_user_default_langid, 0),
    K("GetSystemDefaultUILanguage", h_get_system_default_ui_language, 0),
    K("GetUserDefaultUILanguage", h_get_user_default_ui_language, 0),
    K("GetComputerNameA", h_get_computer_name, 2),
    K("FormatMessageA", h_format_message, 7),
    K("GetDateFormatA", h_get_date_format, 6),
    K("GetTimeFormatA", h_get_time_format, 6),

    /* ---- KERNEL32: files ---- */
    K("CreateFileA", h_create_file, 7),
    K("CloseHandle", h_close_handle, 1),
    K("ReadFile", h_read_file, 5),
    K("WriteFile", h_write_file, 5),
    K("FlushFileBuffers", h_flush_file_buffers, 1),
    K("SetFilePointer", h_set_file_pointer, 4),
    K("GetFileSize", h_get_file_size, 2),
    K("GetFileTime", h_get_file_time, 4),
    K("SetFileTime", h_set_file_time, 4),
    K("SetEndOfFile", h_set_end_of_file, 1),
    K("GetFileAttributesA", h_get_file_attributes, 1),
    K("SetFileAttributesA", h_set_file_attributes, 2),
    K("DeleteFileA", h_delete_file, 1),
    K("MoveFileA", h_move_file, 2),
    K("CopyFileA", h_copy_file, 3),
    K("CreateDirectoryA", h_create_directory, 2),
    K("RemoveDirectoryA", h_remove_directory, 1),
    K("FindFirstFileA", h_find_first_file, 2),
    K("FindNextFileA", h_find_next_file, 2),
    K("FindClose", h_find_close, 1),
    K("GetDiskFreeSpaceA", h_get_disk_free_space, 5),
    K("GetDiskFreeSpaceExA", h_get_disk_free_space_ex, 4),
    K("GetLogicalDriveStringsA", h_get_logical_drive_strings, 2),
    K("GetDriveTypeA", h_get_drive_type, 1),
    K("GetVolumeInformationA", h_get_volume_information, 8),
    K("CreateFileMappingA", h_create_file_mapping, 6),
    K("MapViewOfFile", h_map_view_of_file, 5),
    K("UnmapViewOfFile", h_unmap_view_of_file, 1),

    /* ---- KERNEL32: memory ---- */
    K("GlobalAlloc", h_global_alloc, 2),
    K("GlobalFree", h_global_free, 1),
    K("GlobalLock", h_global_lock, 1),
    K("GlobalUnlock", h_global_unlock, 1),
    K("GlobalSize", h_global_size, 1),
    K("LocalAlloc", h_global_alloc, 2),
    K("LocalFree", h_global_free, 1),
    K("VirtualAlloc", h_virtual_alloc, 4),
    K("VirtualFree", h_virtual_free, 3),
    K("VirtualProtect", h_virtual_protect, 4),
    K("VirtualQuery", h_virtual_query, 3),
    K("IsBadReadPtr", h_is_bad_ptr, 2),
    K("IsBadWritePtr", h_is_bad_ptr, 2),
    K("HeapCreate", h_heap_create, 3),
    K("HeapDestroy", h_heap_destroy, 1),
    K("HeapAlloc", h_heap_alloc, 3),
    K("HeapFree", h_heap_free, 3),
    K("HeapReAlloc", h_heap_realloc, 4),
    K("HeapSize", h_heap_size, 3),
    K("HeapLock", h_noop, 1),
    K("HeapUnlock", h_noop, 1),
    K("HeapWalk", h_zero, 2),
    K("GetProcessHeap", h_get_process_heap, 0),
    K("GetProcessHeaps", h_get_process_heaps, 2),

    /* ---- KERNEL32: sync / threads ---- */
    K("CreateEventA", h_create_event, 4),
    K("CreateEventW", h_create_event, 4),
    K("SetEvent", h_set_event, 1),
    K("ResetEvent", h_reset_event, 1),
    K("WaitForSingleObject", h_wait_one, 2),
    K("WaitForMultipleObjects", h_wait_many, 4),
    K("DuplicateHandle", h_dup_handle, 7),
    K("ReleaseSemaphore", h_release_sem, 3),
    K("CreateMutexA", h_create_mutex, 3),
    K("OpenMutexA", h_open_mutex, 3),
    K("ReleaseMutex", h_release_mutex, 1),
    K("CreateSemaphoreA", h_create_semaphore, 4),
    K("CreateThread", h_create_thread, 6),
    K("InitializeCriticalSection", h_init_cs, 1),
    K("DeleteCriticalSection", h_delete_cs, 1),
    K("EnterCriticalSection", h_enter_cs, 1),
    K("LeaveCriticalSection", h_leave_cs, 1),
    K("Sleep", h_sleep, 1),
    K("InterlockedExchange", h_interlocked_xchg, 2),
    K("InterlockedCompareExchange", h_interlocked_cmp, 3),
    K("InterlockedIncrement", h_interlocked_inc, 1),
    K("InterlockedDecrement", h_interlocked_dec, 1),
    K("TlsAlloc", h_tls_alloc, 0),
    K("TlsFree", h_tls_free, 1),
    K("TlsSetValue", h_tls_set, 2),
    K("TlsGetValue", h_tls_get, 1),
    K("GetCurrentProcess", h_get_current_process, 0),
    K("GetCurrentThread", h_get_current_thread, 0),
    K("GetCurrentProcessId", h_get_current_process_id, 0),
    K("GetCurrentThreadId", h_get_current_thread_id, 0),
    K("TerminateProcess", h_terminate_process, 2),
    K("TerminateThread", h_terminate_thread, 2),
    K("SuspendThread", h_suspend_thread, 1),
    K("ResumeThread", h_resume_thread, 1),
    K("SetThreadPriority", h_set_thread_priority, 2),
    K("GetThreadPriority", h_get_thread_priority, 1),
    K("CreateProcessA", h_create_process, 10),
    K("IsDebuggerPresent", h_is_debugger, 0),
    K("RaiseException", h_raise_exception, 4),
    K("OutputDebugStringA", h_output_debug_string, 1),
    K("UnhandledExceptionFilter", h_unhandled_filter, 1),
    K("SetUnhandledExceptionFilter", h_set_unhandled_filter, 1),
    K("CreateIoCompletionPort", h_create_iocp, 4),
    K("GetQueuedCompletionStatus", h_get_queued, 5),
    K("PostQueuedCompletionStatus", h_post_queued, 4),

    /* ---- KERNEL32: time ---- */
    K("GetTickCount", h_get_tick_count, 0),
    K("QueryPerformanceCounter", h_query_perf_counter, 1),
    K("QueryPerformanceFrequency", h_query_perf_freq, 1),
    K("GetSystemTimeAsFileTime", h_get_system_time_as_file_time, 1),
    K("GetSystemTime", h_get_system_time, 1),
    K("GetLocalTime", h_get_local_time, 1),
    K("GetTimeZoneInformation", h_get_time_zone_information, 1),
    K("FileTimeToSystemTime", h_filetime_to_system_time, 2),
    K("FileTimeToLocalFileTime", h_filetime_to_local, 2),
    K("SystemTimeToFileTime", h_systemtime_to_filetime, 2),
    K("CompareFileTime", h_compare_filetime, 2),


    /* ---- KERNEL32: ijl15.dll's static CRT ----
     * Bound arity, not just an answer: an unknown import is registered with
     * argc 0, so hle_call() pops 4 bytes instead of the real count and the
     * caller's frame drifts.  Inside __crtDllMain that shows up as a cookie
     * failure much later.  See the block above the registry table. */
    K("GetEnvironmentStrings", h_get_environment_a, 0),
    K("GetEnvironmentStringsW", h_get_environment_w, 0),
    K("FreeEnvironmentStringsA", h_free_environment, 1),
    K("FreeEnvironmentStringsW", h_free_environment, 1),
    K("GetEnvironmentVariableA", h_get_environment_variable_a, 3),
    K("SetStdHandle", h_set_std_handle, 2),
    K("SetHandleCount", h_set_handle_count, 1),
    K("lstrlenA", h_lstrlen_a, 1),
    K("lstrcpynA", h_lstrcpyn_a, 3),
    K("GetCPInfo", h_get_cp_info, 2),
    K("GetStringTypeA", h_get_string_type_a, 5),
    K("GetStringTypeW", h_get_string_type_w, 4),
    K("LCMapStringA", h_lcmap_string_a, 6),
    K("LCMapStringW", h_lcmap_string_w, 6),
    K("RtlUnwind", h_rtl_unwind, 4),
    K("ExitProcess", h_exit_process, 1),

    /* ---- MSVCR80 ---- */
    CR("fprintf", cr_fprintf, 2),
    CR("fopen", cr_fopen, 2),
    CR("fopen_s", cr_fopen_s, 3),
    S("SHGetFolderPathA", h_sh_get_folder_path, 5),
    CR("fclose", cr_fclose, 1),
    CR("fwrite", cr_fwrite, 4),
    CR("fread", cr_fread, 4),
    CR("fseek", cr_fseek, 3),
    CR("ftell", cr_ftell, 1),
    CR("fflush", cr_fflush, 1),
    CR("feof", cr_feof, 1),
    CR("ferror", cr_ferror, 1),
    CR("setvbuf", cr_setvbuf, 4),
    CR("_strupr", cr_strupr, 1),
    CR("_strlwr", cr_strlwr, 1),
    CR("strnlen", cr_strnlen, 2),
    CR("strrchr", cr_strrchr, 2),
    CR("strstr", cr_strstr, 2),
    CR("strpbrk", cr_strpbrk, 2),
    CR("strspn", cr_strspn, 2),
    CR("strcspn", cr_strcspn, 2),
    CR("_malloc_crt", cr_malloc_crt, 1),
    CR("_fullpath", cr_fullpath, 3),
    CR("strcpy_s", cr_strcpy_s, 3),
    CR("memmove", cr_memmove, 3),
    CR("memcpy", cr_memcpy, 3),
    CR("memset", cr_memset, 3),
    CR("qsort", cr_qsort, 4),
    CR("atof", cr_atof, 1),
    CR("strtoul", cr_strtoul, 3),
    CR("atoi", cr_atoi, 1),
    CR("_itoa", cr_itoa, 3),
    CR("_vsnprintf", cr_vsnprintf, 4),
    CR("__getmainargs", cr_getmainargs, 5),
    CR("_time64", cr_time64, 1),
    CR("_ctime64", cr_ctime64, 1),
    CR("_beginthreadex", cr_beginthreadex, 6),
    CR("_initterm", cr_initterm, 2),
    CR("_initterm_e", cr_initterm, 2),
    CR("exit", cr_exit, 1),
    CR("_exit", cr_exit, 1),
    CR("_cexit", cr_cexit, 0),
    CR("_XcptFilter", cr_xcpt_filter, 2),
    CR("_amsg_exit", cr_amsg_exit, 1),
    CR("_purecall", cr_purecall, 0),
    CR("_invoke_watson", cr_invoke_watson, 4),
    CR("_control87", cr_controlfp, 2),
    CR("_controlfp_s", cr_controlfp_s, 3),
    CR("_clearfp", cr_clearfp, 0),
    CR("_CIsqrt", cr_cisqrt, 0),
    CR("_CIlog10", cr_cilog10, 0),
    CR("_CIpow", cr_cipow, 0),
    CR("_CIfmod", cr_cifmod, 0),
    /* x87-returning math; see cr_arg_f64.  argc is the stack bytes for the
     * reader's benefit only - these are cdecl, so the caller pops them. */
    CR("ceil", cr_f64_ceil, 2),
    CR("floor", cr_f64_floor, 2),
    CR("fabs", cr_f64_fabs, 2),
    CR("sqrt", cr_f64_sqrt, 2),
    CR("sin", cr_f64_sin, 2),
    CR("cos", cr_f64_cos, 2),
    CR("tan", cr_f64_tan, 2),
    CR("asin", cr_f64_asin, 2),
    CR("acos", cr_f64_acos, 2),
    CR("atan", cr_f64_atan, 2),
    CR("exp", cr_f64_exp, 2),
    CR("log", cr_f64_log, 2),
    CR("log10", cr_f64_log10, 2),
    CR("pow", cr_f64_pow, 4),
    CR("fmod", cr_f64_fmod, 4),
    CR("atan2", cr_f64_atan2, 4),
    /* _CIatan2 is the same x87 atan2 under the name MSVCR80 uses
     * internally; game.dll's 3D math imports it directly.  Unlike atan2, its
     * arguments live on the x87 stack, so it must not use cr_f64_atan2. */
    CR("_CIatan2", cr_ciatan2, 0),
    CR("_ismbblead", cr_ismbblead, 1),
    CR("malloc", cr_malloc, 1),
    CR("free", cr_free, 1),
    CR("realloc", cr_realloc, 2),
    CR("calloc", cr_calloc, 2),
    CR("strncpy", cr_strncpy, 3),
    CR("_strdup", cr_strdup, 1),
    CR("strchr", cr_strchr, 2),
    CR("sscanf", cr_sscanf, 2),
    CR("strncmp", cr_strncmp, 3),
    CR("_strnicmp", cr_strnicmp, 3),
    CR("_libm_sse2_sqrt_precise", cr_sqrt_sse2, 0),
    CR("_libm_sse2_tan_precise", cr_tan_sse2, 0),
    CR("_libm_sse2_pow_precise", cr_pow_sse2, 0),
    CR("_libm_sse2_log10_precise", cr_log10_sse2, 0),
    CR("_libm_sse2_log_precise", cr_log_sse2, 0),
    CR("_libm_sse2_exp_precise", cr_exp_sse2, 0),
    CR("_libm_sse2_sin_precise", cr_sin_sse2, 0),
    CR("_libm_sse2_cos_precise", cr_cos_sse2, 0),
    CR("_libm_sse2_atan_precise", cr_atan_sse2, 0),
    CR("_libm_sse2_atan2_precise", cr_atan2_sse2, 0),
    CR("_libm_sse2_asin_precise", cr_asin_sse2, 0),
    CR("_libm_sse2_acos_precise", cr_acos_sse2, 0),
    CR("vsprintf", cr_vsprintf, 3),
    CR("__iob_func", cr_iob_func, 0),
    CR("strerror", cr_strerror, 1),
    CR("vfprintf", cr_vfprintf, 3),
    K("GetStdHandle", h_get_std_handle, 1),
    K("GetFileType", h_get_file_type, 1),
    U("RegisterClassExA", h_register_class_ex, 1),
    U("ClipCursor", h_one, 1),
    U("GetWindowInfo", h_get_window_info, 2),
    K("OpenEventA", h_zero, 3),
    CR("_ismbcspace", h_zero, 1),
    { "WS2_32.dll", "", h_wsa_startup, 2, 0, 115 },   /* WSAStartup */
    { "WS2_32.dll", "", h_htons, 1, 0, 9 },           /* htons */
    { "WS2_32.dll", "", h_ntohs, 1, 0, 15 },          /* ntohs */
    { "WS2_32.dll", "", h_htonl, 1, 0, 8 },           /* htonl */
    { "WS2_32.dll", "", h_ntohl, 1, 0, 14 },          /* ntohl */
    CR("_configthreadlocale", h_zero, 1),
    CR("__set_app_type", h_noop, 1),
    CR("__setusermatherr", h_noop, 1),
    CR("_crt_debugger_hook", h_noop, 0),
    CR("_lock", h_zero, 1),
    CR("_unlock", h_zero, 1),
    CR("_encode_pointer", h_identity, 1),
    CR("_decode_pointer", h_identity, 1),
    CR("_except_handler4_common", h_noop, 5),
    CR("__CxxFrameHandler3", h_noop, 4),
    CR("?terminate@@YAXXZ", h_noop, 0),
    CR("_onexit", h_zero, 1),
    CR("__dllonexit", h_zero, 3),
    CR("isdigit", cr_isdigit, 1),
    CR("isalpha", cr_isalpha, 1),
    CR("isspace", cr_isspace, 1),
    CR("iswspace", cr_iswspace, 1),
    CR("toupper", cr_toupper, 1),
    CR("tolower", cr_tolower, 1),
    CR("atol", cr_atol, 1),
    CR("srand", cr_srand, 1),
    CR("rand", cr_rand, 0),
    CR("atoi", cr_atoi, 1),
    CR("strtol", cr_strtol, 3),
    CR("strtoul", cr_strtoul, 3),
    CR("sprintf", cr_sprintf, 0),
    CR("_snprintf", cr_snprintf, 3),
    CR("_snprintf_s", cr_snprintf_s, 4),
    CR("?_type_info_dtor_internal_method@type_info@@QAEXXZ", h_noop, 1),
    /* The CRT's own entry points.  Each needs its real arity: an understated
     * argc leaves arguments on the guest stack and every later epilogue pops
     * one slot too low, which surfaces as a wild pointer far away. */
    CR("_calloc_crt", h_calloc_crt, 2),
    CR("__crtGetShowWindowMode", h_zero, 0),
    CR("__crtSetUnhandledExceptionFilter", h_noop, 1),
    CR("__crtTerminateProcess", h_noop, 1),
    CR("__crtUnhandledException", h_noop, 1),
    CR("_crt_debugger_hook", h_noop, 1),
    CR("_except1", h_noop, 3),

    /* ---- USER32 ---- */
    U("MessageBoxA", u_message_box, 4),
    U("LoadStringA", u_load_string, 4),
    UC("wsprintfA", u_wsprintf, 2),
    U("CreateWindowExA", u_create_window, 12),
    U("RegisterClassA", u_register_class, 1),
    U("GetMessageA", u_get_message, 4),
    U("PeekMessageA", u_peek_message, 5),
    U("DispatchMessageA", u_dispatch_message, 1),
    U("TranslateMessage", u_translate_message, 1),
    U("DefWindowProcA", u_def_window_proc, 4),
    U("CallWindowProcA", u_def_window_proc, 5),
    U("PostMessageA", u_post_message, 4),
    U("SendMessageA", u_send_message, 4),
    U("GetDC", u_get_dc, 1),
    U("GetDCEx", u_get_dc, 3),
    U("ReleaseDC", u_release_dc, 2),
    U("BeginPaint", u_begin_paint, 2),
    U("EndPaint", u_end_paint, 2),
    U("FillRect", u_fill_rect, 3),
    U("DrawTextA", u_draw_text, 5),
    U("GetClientRect", u_get_client_rect, 2),
    U("GetWindowRect", u_get_window_rect, 2),
    U("SetWindowPos", u_set_window_pos, 7),
    U("GetSysColor", u_get_sys_color, 1),
    U("GetSysColorBrush", u_get_sys_color_brush, 1),
    U("LoadCursorA", u_load_cursor, 2),
    U("LoadImageA", u_load_image, 6),
    U("GetDesktopWindow", u_get_desktop_window, 0),
    U("GetForegroundWindow", u_get_foreground_window, 0),
    U("SetForegroundWindow", u_set_foreground_window, 1),
    U("ShowWindow", u_show_window, 2),
    U("UpdateWindow", u_update_window, 1),
    U("InvalidateRect", u_fill_rect, 3),
    U("GetKeyState", u_get_key_state, 1),
    U("GetCursorPos", u_get_cursor_pos, 1),
    U("ScreenToClient", u_screen_to_client, 2),
    U("ClientToScreen", u_client_to_screen, 2),
    U("GetWindowLongA", u_get_window_long, 2),
    U("SetWindowLongA", u_set_window_long, 3),
    U("GetClassLongA", u_get_class_long, 2),
    U("SetClassLongA", u_set_class_long, 3),
    U("GetWindowTextA", u_get_window_text, 3),
    U("GetWindowTextLengthA", u_get_window_text_length, 1),
    U("SetWindowTextA", u_set_window_text, 2),
    U("MessageBeep", u_message_beep, 1),
    U("IsWindowVisible", u_is_window_visible, 1),
    U("IsWindowEnabled", u_is_window_enabled, 1),
    U("GetSystemMetrics", u_get_system_metrics, 1),
    U("EnumDisplaySettingsA", u_enum_display_settings, 3),
    U("EnumDisplaySettingsExA", u_enum_display_settings, 4),
    U("EnumDisplayDevicesA", u_enum_display_devices, 4),
    U("ChangeDisplaySettingsA", u_change_display_settings, 2),
    U("ChangeDisplaySettingsExA", u_change_display_settings, 5),
    U("SystemParametersInfoA", u_system_parameters_info, 4),
    U("GetMenu", u_get_menu, 1),
    U("CreateMenu", u_create_menu, 0),
    U("CreatePopupMenu", u_create_menu, 0),
    U("DestroyMenu", u_destroy_menu, 1),
    U("GetMenuItemCount", u_get_menu_item_count, 1),
    U("OpenClipboard", u_open_clipboard, 1),
    U("CloseClipboard", u_close_clipboard, 0),
    U("EmptyClipboard", u_empty_clipboard, 0),
    U("GetClipboardData", u_get_clipboard_data, 1),
    U("SetClipboardData", u_set_clipboard_data, 2),
    U("SetCapture", u_set_capture, 1),
    U("ReleaseCapture", u_release_capture, 0),
    U("WindowFromPoint", u_window_from_point, 2),
    U("GetParent", u_get_menu, 1),
    U("GetFocus", u_get_focus, 0),
    U("GetActiveWindow", u_get_active_window, 0),
    U("SetActiveWindow", u_set_active_window, 1),
    U("SetFocus", u_set_focus, 1),
    U("EnableWindow", u_enable_window, 2),
    U("DestroyWindow", u_destroy_window, 1),
    U("GetWindow", u_get_menu, 2),
    U("ShowCursor", h_one, 1),
    U("SetCursor", u_set_cursor, 1),
    U("SetCursorPos", u_set_cursor_pos, 2),

    /* ---- VERSION.dll: real RT_VERSION resource reads ----
     * ver-IX86-3!CheckRevision obtains the checked file's version through
     * these three.  All are stdcall and all write only through their out
     * pointers, so the arities are the whole ABI. */
    V("GetFileVersionInfoSizeA", h_get_file_version_info_size_a, 2),
    V("GetFileVersionInfoA", h_get_file_version_info_a, 4),
    V("VerQueryValueA", h_ver_query_value_a, 4),

    /* ---- GDI32 ---- */
    G("CreateSolidBrush", g_create_solid_brush, 1),
    G("GetStockObject", g_get_stock_object, 1),
    G("SelectObject", g_select_object, 2),
    G("DeleteObject", g_delete_object, 1),
    G("SetBkMode", g_set_bk_mode, 2),
    G("SetTextColor", g_set_text_color, 2),
    G("GetTextExtentPoint32A", g_get_text_extent, 4),

    /* ---- IMM32: there is no IME, and the honest answers are the ones a window
     * with no input context gives: no previous context (0), and "associated"
     * for the Ex form so the caller does not think IME setup failed.  Both are
     * real arities - 2 and 3 - because a 4-byte pop would drift the caller's
     * frame and surface as a stack-cookie failure far away. ---- */
    I("ImmAssociateContext", u_imm_associate_context, 2),
    I("ImmAssociateContextEx", h_one, 3),
    I("ImmGetContext", u_imm_get_context, 1),
    I("ImmReleaseContext", u_imm_release_context, 2),

    /* ---- ADVAPI32 / SHELL32 ---- */
    A("RegOpenKeyExA", a_reg_open_key, 5),
    A("RegQueryValueExA", a_reg_query_value, 6),
    A("RegSetValueExA", a_reg_set_value, 6),
    A("RegCreateKeyExA", a_reg_create_key, 9),
    A("RegCloseKey", a_reg_close_key, 1),
    A("GetUserNameA", a_get_user_name, 2),
    /* Storm's SFileAuthenticateArchive resolves these CryptoAPI entry points
     * dynamically through LoadLibraryA("advapi32.dll") + GetProcAddress.  A
     * name that is absent from this table becomes a zero-argument stub in
     * hle_thunk(), and the HLE bridge then removes only the return address.
     * The guest frame drifts by the real argument bytes, so the caller's
     * epilogue later pops an argument instead of its saved register; the
     * observed symptom was ebx = "Microsoft Base Cryptographic Provider v1.0"
     * after SFileAuthenticateArchive.  The platform has no CryptoAPI store, so
     * these are exact-arity, honest failures rather than invented success. */
    A("CryptAcquireContextA", h_zero, 5),
    A("CryptCreateHash", h_zero, 5),
    A("CryptDestroyHash", h_zero, 1),
    A("CryptDestroyKey", h_zero, 1),
    A("CryptHashData", h_zero, 4),
    A("CryptImportKey", h_zero, 6),
    A("CryptReleaseContext", h_zero, 2),
    A("CryptSignHashA", h_zero, 6),
    A("CryptVerifySignatureA", h_zero, 6),
    S("ShellExecuteA", s_shell_execute, 6),
    /* Code-signing surface, answered exactly as the Windows host answers it:
     * game.dll statically imports WINTRUST/CRYPT32 for its "is this binary
     * tampered with" check.  There is no Authenticode store in a recompiled
     * host and the trust decision is policy, not translation, so the verdict is
     * "trusted" and the certificate queries report "nothing". */
    { "WINTRUST.dll", "WinVerifyTrust", h_zero, 3, 0 },
    { "CRYPT32.dll", "CryptQueryObject", h_zero, 11, 0 },
    { "CRYPT32.dll", "CryptMsgGetParam", h_zero, 5, 0 },
    { "CRYPT32.dll", "CryptMsgClose", h_one, 1, 0 },
    { "CRYPT32.dll", "CertFindCertificateInStore", h_zero, 6, 0 },
    { "CRYPT32.dll", "CertGetNameStringW", h_zero, 6, 0 },
    { "CRYPT32.dll", "CertFreeCertificateContext", h_one, 1, 0 },
    { "CRYPT32.dll", "CertCloseStore", h_one, 2, 0 },
    /* blizzard.ax is the DirectShow filter the launcher registers before it
     * loads game.dll.  There is no COM registry here, and the filter is only
     * used by the campaign movies, so registration succeeds with no side
     * effects - the same answer the Windows host gives. */
    { "blizzard.ax", "DllRegisterServer", h_zero, 0, 0 },
    { "blizzard.ax", "DllUnregisterServer", h_zero, 0, 0 },
};

/* ------------------------------------------------------------------ */
/* thunk allocation and call                                           */
/* ------------------------------------------------------------------ */

static HleEnt *find_ent(const char *dll, const char *name, uint16_t ord)
{
    for (unsigned i = 0; i < g_hle_count; i++) {
        HleEnt *e = &g_hle[i];
        if (strcasecmp(e->dll, dll) != 0) continue;
        if (name) {
            if (e->name[0] && strcasecmp(e->name, name) == 0) return e;
        } else if (e->ord == ord && !e->name[0]) {
            return e;
        }
    }
    return NULL;
}

static HleEnt *reg_ent(const char *dll, const char *name, uint16_t ord,
                       HleFn fn, int argc, int cdecl_abi)
{
    if (g_hle_count >= HLE_MAX) {
        fprintf(stderr, "[hle] import table full\n");
        abort();
    }
    HleEnt *e = &g_hle[g_hle_count++];
    memset(e, 0, sizeof *e);
    snprintf(e->dll, sizeof e->dll, "%s", dll);
    if (name) snprintf(e->name, sizeof e->name, "%s", name);
    e->ord = ord;
    e->fn = fn ? fn : hle_stub;
    e->argc = (uint16_t)argc;
    e->cdecl_abi = (uint8_t)cdecl_abi;
    e->used = 1;
    /* P-16: a row with a real handler goes into the fast bridge now, while
     * registration is still single-threaded.  Rows left on hle_stub stay out
     * so hle_call() keeps naming the missing import. */
    if (fn) wc3_legacy_bind_row(e);
    return e;
}

/* The three entry points hle_d3d9.cpp needs (hle_registry.h).  `reg` is the
 * name the Windows host uses for the same operation, so the D3D9 layer needs
 * no #ifdef of its own: it registers its 324 COM slots here and reads them
 * back by thunk address. */
HleEnt *reg(const char *dll, const char *name, uint16_t ord, HleFn fn,
            int argc, int cdecl_abi)
{
    return reg_ent(dll, name, ord, fn, argc, cdecl_abi);
}

HleEnt *hle_entry(uint32_t thunk)
{
    /* Same body as hle_entry_inl() in the header; kept as the exported form for
     * consumers that cannot include the table. */
    return hle_entry_inl(thunk);
}

uint32_t g_alloc0(uint32_t size)
{
    return hle_alloc0(size);
}

/* The presentation window stand-in (see hle_internal.h).  game.dll tests
 * hFocusWindow for null before it creates its device, and DXVK's offscreen
 * presenter never dereferences it, so a stable non-null value is the whole
 * contract. */
void *hle_host_hwnd(void)
{
    return (void *)(uintptr_t)1;
}

/* ------------------------------------------------------------------ */
/* virtual-user harness (host.h)                                       */
/* ------------------------------------------------------------------ */

/* The Windows host drives its own presentation window with synthetic mouse and
 * keyboard messages - that is what WC3_CLICK_AT / WC3_CLICK_SEC / WC3_KEY_AT
 * do, and it is how the unattended menu tests work.  An `adb shell` process
 * has no window, no message queue and no input device, so these are no-ops:
 * the environment variables are inert here instead of pretending a click
 * happened.  Delivering real touches through the app process is a separate
 * step, and it will replace these bodies rather than add to them. */
void vu_host_pump(void) {}
void vu_host_move(int x, int y) { (void)x; (void)y; }
void vu_host_press(void) {}
void vu_host_release(void) {}
void vu_host_key_down(unsigned vk) { (void)vk; }
void vu_host_key_up(unsigned vk) { (void)vk; }
/* The Android click path calls the same helper from its first native move.
 * Keep the host.h contract real for any virtual-user caller: the first click
 * must not be the message that discovers the window is not active. */
void vu_host_activate(void) { input_activate_main(); }
void vu_host_client_size(int *w, int *h) { if (w) *w = 0; if (h) *h = 0; }
void vu_host_input_stats(unsigned *moves, unsigned *downs, unsigned *ups,
                         unsigned *dropped)
{
    if (moves) *moves = 0;
    if (downs) *downs = 0;
    if (ups) *ups = 0;
    if (dropped) *dropped = 0;
}

/* Argument bytes of a decorated __stdcall name ("Foo@12" -> 3 dwords). */
static int decorated_argc(const char *name)
{
    if (!name) return 0;
    const char *at = strrchr(name, '@');
    if (!at || !at[1]) return 0;
    char *end = NULL;
    long n = strtol(at + 1, &end, 10);
    if (end && !*end && n > 0 && n <= 1024 && (n & 3) == 0) return (int)(n / 4);
    return 0;
}

void hle_android_start(const char *exe_path, const char *cmdline)
{
    /* The target validator owns the immutable static layout page map.  Build
     * it once before guest threads can race the lazy first-use path. */
    wc3_guest_static_init();

    wc3_hle_direct_touch_start();

    if (exe_path && *exe_path) g_exe_path = exe_path;
    /* The launcher takes its data directory from its own image path, so that
     * path has to be absolute before it is handed back as "Z:\...".  The caller
     * may pass a bare "war3.exe" (that is what the probe's argv[1] is), and a
     * bare name makes the game look for "war3.exe\War3.mpq" - i.e. treat the
     * executable as a directory. */
    {
        static char g_exe_abs[1024];
        char abs[1024];
        if (realpath(g_exe_path, abs)) {
            snprintf(g_exe_abs, sizeof g_exe_abs, "%s", abs);
            g_exe_path = g_exe_abs;
        }
    }
    posix_to_win(g_exe_path, g_exe_path_win, sizeof g_exe_path_win);
#if WC3_DEBUG
    g_trace = getenv("WC3_A_TRACE");
    g_va_trace = getenv("WC3_VA_TRACE") != NULL;
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    g_sync_trace = getenv("WC3_SYNC_TRACE") != NULL;
#endif
#if WC3_DEBUG
    g_wait_no_block = getenv("WC3_WAIT_NOBLOCK") != NULL;
#endif
#if WC3_DEBUG
    /* The object watch rides on the same per-dispatch hook as the tree trace,
     * so asking for it has to arm the hook too. */
    g_obj_watch = getenv("WC3_OBJ_WATCH") != NULL;
    g_tex_trace = getenv("WC3_TEX") != NULL;
    {
        const char *fl = getenv("WC3_FN");
        if (fl && *fl) {
            const char *p = fl;
            while (*p && g_fn_probe_n < 16) {
                while (*p == ',' || *p == ' ') p++;
                if (!*p) break;
                char *end = NULL;
                unsigned long v = strtoul(p, &end, 16);
                if (end == p) break;
                g_fn_probe[g_fn_probe_n++] = (uint32_t)v;
                p = end;
            }
        }
    }
    g_dispatch_diag = getenv("WC3_TREE") != NULL || g_obj_watch ||
                      g_tex_trace || g_fn_probe_n != 0;
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* The Battle.net probes need EAX at the next block entry, which is exactly
     * the dispatch hook.  The tag is debug-only; release never sets this. */
    g_dispatch_diag = 1;
#endif
#endif
    heap_init();
#if WC3_DEBUG && WC3_DEBUG_HLE
    hang_watch_start();
#endif
    if (!g_screen_known) {
        uint32_t sw = 800, sh = 600;
        const char *ew = getenv("WC3_DXVK_WIDTH");
        const char *eh = getenv("WC3_DXVK_HEIGHT");
        if (ew && atoi(ew) > 0) sw = (uint32_t)atoi(ew);
        if (eh && atoi(eh) > 0) sh = (uint32_t)atoi(eh);
        hle_android_set_screen_size(sw, sh);
    }
    reg_seed_sound_defaults();
    reg_seed_resolution_defaults();

    /* CRT data imports: the IAT slot holds the address of a pointer cell. */
    g_cmdline_cell = hle_alloc0(4);
    /* argv[0] is what the game uses to find its data directory, and it cuts at
     * the last backslash, so it has to be the Windows form as well. */
    const char *cl = (cmdline && *cmdline) ? cmdline : g_exe_path;
    if (!strcmp(cl, g_exe_path)) cl = g_exe_path_win;
    /* WC3_ARGS forwards real war3.exe switches from the Android front end.
     * It is how a test run starts straight in a map (-loadfile ...) instead of
     * navigating the menus, and it costs nothing for a normal launch.  Quote
     * the executable path because it contains a space: the guest's own
     * scanner stops at the first space otherwise. */
    char args_cmdline[1400];
    const char *extra_args = getenv("WC3_ARGS");
    if (extra_args && *extra_args) {
        if (cl == g_exe_path_win)
            snprintf(args_cmdline, sizeof args_cmdline, "\"%s\" %s",
                     g_exe_path_win, extra_args);
        else
            snprintf(args_cmdline, sizeof args_cmdline, "%s %s", cl, extra_args);
        cl = args_cmdline;
    }
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    /* WC3_NOSOUND=1: the map-load path can park on the game's own sound
     * failure panel when Miles cannot initialize its device.  The game has a
     * -nosound switch, but the Android front end has no command line of its
     * own, so append it here.  This is a diagnostic switch, not a release
     * default. */
    char ns_cmdline[1500];
    const char *ns = getenv("WC3_NOSOUND");
    if (ns && *ns && strcmp(ns, "0")) {
        snprintf(ns_cmdline, sizeof ns_cmdline, "%s -nosound", cl);
        cl = ns_cmdline;
    }
#endif
    g_cmdline_str = hle_guest_strdup(cl);
    wr32g(g_cmdline_cell, g_cmdline_str);

    g_fmode_cell = hle_alloc0(4);
    wr32g(g_fmode_cell, 0x4000);
    g_commode_cell = hle_alloc0(4);
    wr32g(g_commode_cell, 0);
    g_adjust_fdiv_cell = hle_alloc0(4);
    wr32g(g_adjust_fdiv_cell, 0);

    for (unsigned i = 0; i < sizeof g_defs / sizeof g_defs[0]; i++) {
        /* With DXVK the whole d3d9.dll surface, Direct3DCreate9 included, is
         * registered by hle_register_d3d9() below.  Registering the null
         * backend's entry as well would win: find_ent() returns the first
         * match, and this table is walked before that call. */
        if (d3d9_want_dxvk() && strcmp(g_defs[i].dll, "d3d9.dll") == 0) continue;
        reg_ent(g_defs[i].dll, g_defs[i].name, g_defs[i].ord, g_defs[i].fn,
                g_defs[i].argc, g_defs[i].cdecl_abi);
    }

    if (d3d9_want_dxvk()) hle_register_d3d9();

    /* The CRT resolves the SSE2 libm entry points lazily, so they used to be
     * registered here as null stubs.  Every one of them now has a real handler
     * in g_defs (see cr_*_sse2): a stub returns 0.0, not "nothing", and the
     * guest believes it. */

    /* Guest memory is mapped and the image is ready; only now can the 1.27
     * client-rectangle cache be invalidated safely. */
    g_guest_started = 1;
}

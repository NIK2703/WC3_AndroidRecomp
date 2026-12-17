/*
 * layer_aa_protocol_test.cpp - T0: the 3D-layer AA mask protocol, executed.
 *
 * layer_aa.cpp holds the part of the layer-AA design that has to be exact: it
 * decides, per draw, which pixels the present filter may touch, and it must do
 * so without the guest ever seeing a state it did not set.  The other T0 gates
 * read that file (aa_maskflow, aa_state, aa_methods, aa_strings); this one runs
 * it against a fake IDirect3DDevice9 and asserts on the calls it makes.
 *
 * What the fake buys: the protocol is a state machine over Clear, SetTransform,
 * SetRenderState, SetRenderTarget, draws, surface copies and Present, and every
 * invariant in layer_aa.h is about the *order* and the *values* of the device
 * calls it issues.  A textual gate cannot see a wrong branch; this can.
 *
 * Two design points:
 *
 *   - The fake derives from the real IDirect3DDevice9 and overrides every
 *     method (119 on the interface, plus the resource methods of the surface).
 *     The stub list below mirrors d3d9.h, so a header change breaks the build
 *     instead of silently shifting a vtable: `override` is checked by the
 *     compiler for every one of them.  The stubs ignore their arguments on
 *     purpose, which is why the gate compiles with -Wno-unused-parameter.
 *
 *   - The bridge entry points the module links against (rd32g/wr32g,
 *     hle_android_guest_ok, wc3_guest_ok_scan, thin_gptr, thin_unwrap) are
 *     re-implemented over a small guest window.  That keeps the real translation: the test writes
 *     guest-stack arguments exactly as the HLE thunk does, and reads back the
 *     *rewritten* arguments - which is how the takeover is expressed.
 *
 * Scenarios run in separate processes because the module latches the mode and
 * the `lost` flag per loaded module:
 *
 *   layer      the whole mask lifetime: seed, layer/UI phases, Present,
 *              restore, cancel paths, read-back of a rewritten state,
 *              render target switches, NULL render target
 *   reseed     a whole-target clear re-seeds; a depth-only clear does not
 *   carrier    losing the alpha carrier stops the protocol and the filter
 *   drop       dropping the device returns the guest's state first
 *   surface    UpdateSurface / ColorFill / GetRenderTargetData / RT1
 *   surface-first
 *              the guest reads the back buffer before the frame seeded it:
 *              the X8 alpha is still painted, the frame is cancelled, and the
 *              next frame is normal again
 *   nosize     a device that cannot be measured - no GetRenderTarget, no
 *              back buffer pointer, or no extent - is never armed
 *   phase      ortho and unreadable projections are not layers; only the
 *              projection transform changes the phase
 *   off        WC3_AA_MODE=off must forward the guest's calls untouched
 *   apply      IDirect3DStateBlock9::Apply stops the protocol and the filter
 *   swapchain  CreateAdditionalSwapChain stops both
 *   front      GetFrontBufferData stops both
 *   unfixable  a copy out of the back buffer while a texture is bound stops
 *              both
 *   masklost   a copy into the back buffer under a bound texture stops both at
 *              Present
 *
 * Exit status: 0 all checks passed, 1 a check failed, 2 setup problem.
 */

#include "layer_aa.h"   /* d3d9_thin.h -> d3d9.h, CPU, thin_arg */
#include "guest_memory.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(_MSC_VER)
#include <io.h>
#define dup _dup
#define dup2 _dup2
#define close _close
#define fileno _fileno
#else
#include <unistd.h>
#endif
#include <string.h>

/* ------------------------------------------------------------------ */
/* guest window                                                       */
/* ------------------------------------------------------------------ */

/* The addresses the protocol sees are guest VAs in the lower 4 GB; the test
 * maps a window of them onto host memory.  Nothing here is 64-bit, because
 * the guest is not. */
static const uint32_t MEM_BASE = 0x10000000u;
static const uint32_t MEM_SIZE = 0x00010000u;
static unsigned char *g_mem;

static unsigned char *at(uint32_t addr)
{
    return g_mem + (size_t)(addr - MEM_BASE);
}

extern "C" uint32_t rd32g(uint32_t a)
{
    uint32_t v;
    memcpy(&v, at(a), sizeof v);
    return v;
}

extern "C" void wr32g(uint32_t a, uint32_t v)
{
    memcpy(at(a), &v, sizeof v);
}

extern "C" int hle_android_guest_ok(uint32_t addr, uint32_t size)
{
    uint64_t end = (uint64_t)addr + size;
    return addr >= MEM_BASE && end <= (uint64_t)MEM_BASE + MEM_SIZE;
}

/* The shipping bridge validates through wc3_guest_ok_fast().  This host
 * fixture does not link guest_memory.c; keep the page map unbuilt so the
 * inline fast path always defers to this out-of-line scan over the same
 * fixture window. */
extern "C" uint8_t wc3_guest_page_map[WC3_GUEST_PAGE_COUNT] = {};
extern "C" int wc3_guest_page_map_ready = 0;
extern "C" const Wc3GuestArena wc3_guest_arenas[1] = { { 0u, 0u } };
extern "C" const unsigned wc3_guest_arena_count = 0u;

extern "C" int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    uint64_t end = (uint64_t)addr + size;
    return addr >= MEM_BASE && end <= (uint64_t)MEM_BASE + MEM_SIZE;
}

/* Handles the guest passes to SetRenderTarget / StretchRect.  The bridge maps
 * them to host objects; here a small table does, because a truncated host
 * pointer would not survive the round trip on a 64-bit host. */
static void *g_unwrap[8];

void *thin_unwrap(uint32_t guest)
{
    if (guest >= 1u && guest <= 8u) return g_unwrap[guest - 1u];
    return (void *)(uintptr_t)guest;
}

/* cpu.h reaches guest memory through guest_host_ptr() = g_guest_host_base + va.
 * This fixture maps [MEM_BASE, MEM_BASE+MEM_SIZE) onto one calloc block, so the
 * base is the block address minus MEM_BASE and is set in main(); a translation
 * unit per fixture is unnecessary. */
uintptr_t g_guest_host_base = 0;

uintptr_t thin_gptr(CPU *c, unsigned n, size_t size)
{
    uint32_t a = thin_arg(c, n);
    if (!a) return 0;
    if (!hle_android_guest_ok(a, (uint32_t)size)) return 0;
    return (uintptr_t)at(a);
}

/* ------------------------------------------------------------------ */
/* present-side filter entry points (weak in layer_aa.cpp)            */
/* ------------------------------------------------------------------ */

static char g_log[1 << 18];
static size_t g_log_len;

static int g_armed = -1;      /* last wc3_aa_note_mask_armed() */
static size_t g_armed_len;    /* device-call log length at that moment */
static int g_disabled;        /* wc3_aa_disable() calls */
static int g_disabled_idle;   /* wc3_aa_disable_idle() calls */

extern "C" void wc3_aa_note_mask_armed(int armed)
{
    g_armed = armed;
    g_armed_len = g_log_len;  /* declared below, used only here */
}
extern "C" void wc3_aa_disable(void) { g_disabled++; }
extern "C" void wc3_aa_disable_idle(void) { g_disabled_idle++; }

/* ------------------------------------------------------------------ */
/* call log                                                           */
/* ------------------------------------------------------------------ */

static void logf(const char *fmt, ...)
{
    if (g_log_len >= sizeof g_log - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log + g_log_len, sizeof g_log - g_log_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_log_len += (size_t)n;
}

static size_t mark(void) { return g_log_len; }

static int found(size_t from, const char *needle)
{
    return strstr(g_log + from, needle) != NULL;
}

static int pos_from(size_t from, const char *needle)
{
    const char *p = strstr(g_log + from, needle);
    return p ? (int)(p - g_log) : -1;
}

static int count_in(size_t from, const char *needle)
{
    int n = 0;
    size_t len = strlen(needle);
    const char *p = g_log + from;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += len;
    }
    return n;
}

static const char *nd_rs(char *buf, size_t cap, D3DRENDERSTATETYPE s, DWORD v)
{
    snprintf(buf, cap, "RS %u %u\n", (unsigned)s, (unsigned)v);
    return buf;
}

/* ------------------------------------------------------------------ */
/* fake surfaces                                                      */
/* ------------------------------------------------------------------ */

struct FakeSurface : IDirect3DSurface9 {
    UINT w, h;
    ULONG refs;
    int zero_desc;    /* GetDesc reports a 0x0 surface */

    FakeSurface() : w(0), h(0), refs(1), zero_desc(0) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        (void)riid;
        *ppv = this;
        return D3D_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        if (refs > 1) refs--;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *d) override
    {
        memset(d, 0, sizeof *d);
        d->Width = zero_desc ? 0 : w;
        d->Height = zero_desc ? 0 : h;
        d->Format = D3DFMT_A8R8G8B8;
        d->Type = D3DRTYPE_SURFACE;
        return D3D_OK;
    }

    /* Surface methods the mask protocol never calls. */
    HRESULT STDMETHODCALLTYPE GetDevice(struct IDirect3DDevice9** ppDevice) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void *data, DWORD data_size, DWORD flags) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID refguid, void* pData, DWORD* pSizeOfData) override { return 0; }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID refguid) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** ppContainer) override { return 0; }
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *locked_rect, const RECT *rect, DWORD flags) override { return 0; }
    HRESULT STDMETHODCALLTYPE UnlockRect() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDC(HDC* phdc) override { return 0; }
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC hdc) override { return 0; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD PriorityNew) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return (D3DRESOURCETYPE)0; }
};

/* ------------------------------------------------------------------ */
/* fake device                                                        */
/* ------------------------------------------------------------------ */

struct FakeDevice : IDirect3DDevice9 {
    DWORD rs[256];
    DWORD tss[8][40];
    DWORD fvf;
    D3DVIEWPORT9 vp;
    IDirect3DSurface9 *rt;
    int fail_rt;      /* GetRenderTarget fails: no measurable target */

    FakeDevice() : fvf(0), rt(NULL), fail_rt(0)
    {
        memset(rs, 0, sizeof rs);
        memset(tss, 0, sizeof tss);
        memset(&vp, 0, sizeof vp);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        (void)riid;
        *ppv = this;
        return D3D_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s,
                                             DWORD v) override
    {
        if ((UINT)s < 256) rs[s] = v;
        logf("RS %u %u\n", (unsigned)s, (unsigned)v);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s,
                                             DWORD *v) override
    {
        *v = ((UINT)s < 256) ? rs[s] : 0;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(
        DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v) override
    {
        if (stage < 8 && (UINT)type < 40) tss[stage][type] = v;
        logf("TSS %u %u %u\n", (unsigned)stage, (unsigned)type, (unsigned)v);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(
        DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD *v) override
    {
        *v = (stage < 8 && (UINT)type < 40) ? tss[stage][type] : 0;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD f) override
    {
        fvf = f;
        logf("FVF %u\n", (unsigned)f);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD *f) override
    {
        *f = fvf;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(
        IDirect3DVertexDeclaration9 *d) override
    {
        logf("DECL %d\n", d ? 1 : 0);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(
        IDirect3DVertexDeclaration9 **d) override
    {
        *d = NULL;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *s) override
    {
        logf("PS %d\n", s ? 1 : 0);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **s) override
    {
        *s = NULL;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *s) override
    {
        logf("VS %d\n", s ? 1 : 0);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **s) override
    {
        *s = NULL;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage,
                                         IDirect3DBaseTexture9 *t) override
    {
        logf("TEX %u %d\n", (unsigned)stage, t ? 1 : 0);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage,
                                         IDirect3DBaseTexture9 **t) override
    {
        (void)stage;
        *t = NULL;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT n,
                                              IDirect3DVertexBuffer9 *b,
                                              UINT offset, UINT stride) override
    {
        logf("SS %u %d %u %u\n", (unsigned)n, b ? 1 : 0, (unsigned)offset,
             (unsigned)stride);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT n,
                                              IDirect3DVertexBuffer9 **b,
                                              UINT *offset, UINT *stride) override
    {
        (void)n;
        *b = NULL;
        *offset = 0;
        *stride = 0;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9 *v) override
    {
        vp = *v;
        logf("VP %u %u %u %u\n", (unsigned)v->X, (unsigned)v->Y,
             (unsigned)v->Width, (unsigned)v->Height);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *v) override
    {
        *v = vp;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE t, UINT count,
                                              const void *data,
                                              UINT stride) override
    {
        (void)t;
        (void)count;
        (void)data;
        (void)stride;
        logf("DRAWUP\n");
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD index,
                                              IDirect3DSurface9 **out) override
    {
        (void)index;
        if (fail_rt) {
            *out = NULL;
            return D3DERR_INVALIDCALL;
        }
        *out = g_bb();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD index,
                                              IDirect3DSurface9 *surf) override
    {
        rt = surf;
        logf("RT %u\n", (unsigned)index);
        return D3D_OK;
    }

    static FakeSurface *g_bb();

    /* Every other device method: not used by the protocol. */
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return 0; }
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** ppD3D9) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* pCaps) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE* pMode) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParameters) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9* pCursorBitmap) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DSwapChain9** pSwapChain) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9** pSwapChain) override { return 0; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* pPresentationParameters) override { return 0; }
    HRESULT STDMETHODCALLTYPE Present(const RECT *src_rect, const RECT *dst_rect, HWND dst_window_override, const RGNDATA *dirty_region) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9** ppBackBuffer) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS* pRasterStatus) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL bEnableDialogs) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, WINBOOL Lockable, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, WINBOOL Discard, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9 *src_surface, const RECT *src_rect, IDirect3DSurface9 *dst_surface, const POINT *dst_point) override { return 0; }
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* pSourceTexture, IDirect3DBaseTexture9* pDestinationTexture) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9* pDestSurface) override { return 0; }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *src_surface, const RECT *src_rect, IDirect3DSurface9 *dst_surface, const RECT *dst_rect, D3DTEXTUREFILTERTYPE filter) override { return 0; }
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9 *surface, const RECT *rect, D3DCOLOR color) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** ppZStencilSurface) override { return 0; }
    HRESULT STDMETHODCALLTYPE BeginScene() override { return 0; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return 0; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD rect_count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX *matrix) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX* pMatrix) override { return 0; }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX *matrix) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9 *material) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* pMaterial) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD index, const D3DLIGHT9 *light) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetLight(DWORD Index, D3DLIGHT9*) override { return 0; }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD Index, WINBOOL Enable) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD Index, WINBOOL* pEnable) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD index, const float *plane) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD Index, float* pPlane) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9** ppSB) override { return 0; }
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override { return 0; }
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** ppSB) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9 *clip_status) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* pClipStatus) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD* pValue) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) override { return 0; }
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* pNumPasses) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT palette_idx, const PALETTEENTRY *entries) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT PaletteNumber,PALETTEENTRY* pEntries) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT PaletteNumber) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT *PaletteNumber) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT *rect) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* pRect) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL bSoftware) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float nSegments) override { return 0; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE primitive_type, UINT min_vertex_idx, UINT vertex_count, UINT primitive_count, const void *index_data, D3DFORMAT index_format, const void *data, UINT stride) override { return 0; }
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT SrcStartIndex, UINT DestIndex, UINT VertexCount, IDirect3DVertexBuffer9* pDestBuffer, IDirect3DVertexDeclaration9* pVertexDecl, DWORD Flags) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9 *elements, IDirect3DVertexDeclaration9 **declaration) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD *byte_code, IDirect3DVertexShader9 **shader) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT reg_idx, const float *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT reg_idx, const int *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT reg_idx, const WINBOOL *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT StartRegister, WINBOOL* pConstantData, UINT BoolCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT StreamNumber, UINT Divider) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT StreamNumber, UINT* Divider) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* pIndexData) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** ppIndexData) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD *byte_code, IDirect3DPixelShader9 **shader) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT reg_idx, const float *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT StartRegister, float* pConstantData, UINT Vector4fCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT reg_idx, const int *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT StartRegister, int* pConstantData, UINT Vector4iCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT reg_idx, const WINBOOL *data, UINT count) override { return 0; }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT StartRegister, WINBOOL* pConstantData, UINT BoolCount) override { return 0; }
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT handle, const float *segment_count, const D3DRECTPATCH_INFO *patch_info) override { return 0; }
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT handle, const float *segment_count, const D3DTRIPATCH_INFO *patch_info) override { return 0; }
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT Handle) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) override { return 0; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override { return 0; }
    void STDMETHODCALLTYPE SetCursorPosition(int X,int Y, DWORD Flags) override {}
    WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL bShow) override { return 0; }
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 0; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT swapchain_idx, DWORD flags, const D3DGAMMARAMP *ramp) override {}
    void STDMETHODCALLTYPE GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP* pRamp) override {}
    WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return 0; }
    float STDMETHODCALLTYPE GetNPatchMode() override { return 0; }
};

static FakeSurface g_backbuffer;
static FakeSurface g_texture;

FakeSurface *FakeDevice::g_bb() { return &g_backbuffer; }

/* ------------------------------------------------------------------ */
/* checks                                                             */
/* ------------------------------------------------------------------ */

static const char *g_scenario = "?";
static int g_fail;

static void check(int cond, const char *what)
{
    if (cond) return;
    g_fail++;
    fprintf(stderr, "FAIL %s: %s\n", g_scenario, what);
}

/* ------------------------------------------------------------------ */
/* guest call helpers                                                 */
/* ------------------------------------------------------------------ */

static FakeDevice g_dev;

static const uint32_t STACK_VA = MEM_BASE + 0x2000u;
static const uint32_t MATRIX_VA = MEM_BASE + 0x3000u;
static const uint32_t OUT_VA = MEM_BASE + 0x3100u;
static const uint32_t RECT_VA = MEM_BASE + 0x3200u;
static const uint32_t VIEWPORT_VA = MEM_BASE + 0x3300u;
static const uint32_t SCISSOR_VA = MEM_BASE + 0x3400u;

struct Call {
    CPU cpu;
};

static Call mk(unsigned args)
{
    Call c;
    memset(&c.cpu, 0, sizeof c.cpu);
    memset(at(STACK_VA), 0, 0x40u + args * 4u);
    c.cpu.esp = STACK_VA;
    return c;
}

static void arg(Call &c, unsigned n, uint32_t v) { wr32g(c.cpu.esp + 4u + 4u * n, v); }
static uint32_t argr(Call &c, unsigned n) { return rd32g(c.cpu.esp + 4u + 4u * n); }
static int call(Call &c, unsigned key) { return layer_aa_call(&c.cpu, key); }

static void setup(void)
{
    memset(g_log, 0, sizeof g_log);
    g_log_len = 0;
    g_unwrap[0] = &g_backbuffer;
    g_unwrap[1] = &g_texture;
    g_backbuffer.w = 64;
    g_backbuffer.h = 64;
    g_texture.w = 32;
    g_texture.h = 32;
    layer_aa_note_backbuffer(1);
    layer_aa_bind_device(&g_dev, 0, 0);
}

/* A guest whole-target colour clear.  The colour carries a non-opaque alpha so
 * the rewrite the protocol applies to argument 4 is observable; the return
 * value is what the guest's stack slot holds after the hook ran. */
static uint32_t clear_color(uint32_t argb)
{
    Call c = mk(6);
    arg(c, 1, 0);                       /* Count = 0: whole viewport region */
    arg(c, 2, 0);
    arg(c, 3, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER);
    arg(c, 4, argb);
    call(c, 0x012b);
    return argr(c, 4);
}

static void clear_full(void) { (void)clear_color(0x40123456u); }

/* DXVK clears a rect list verbatim: the region is whatever the guest lists, so
 * the protocol cannot tell how much of the target it covered. */
static void clear_rects(void)
{
    Call c = mk(6);
    arg(c, 1, 1);                       /* Count = 1 */
    arg(c, 2, RECT_VA);
    arg(c, 3, D3DCLEAR_TARGET);
    arg(c, 4, 0x40123456u);
    call(c, 0x012b);
}

static void clear_partial(void)
{
    Call c = mk(6);
    arg(c, 1, 1);                       /* Count = 1: part of the target */
    arg(c, 2, RECT_VA);
    arg(c, 3, D3DCLEAR_TARGET);
    arg(c, 4, 0x40123456u);
    call(c, 0x012b);
}

/* Returns the colour slot, so a depth-only clear can be shown to leave the
 * guest's argument alone: rewriting it would be a silent colour change to a
 * call that has no colour. */
static uint32_t clear_depth(void)
{
    Call c = mk(6);
    arg(c, 1, 0);
    arg(c, 2, 0);
    arg(c, 3, D3DCLEAR_ZBUFFER);
    arg(c, 4, 0x40123456u);
    call(c, 0x012b);
    return argr(c, 4);
}

/* SetViewport/SetScissorRect are tracked because DXVK bounds a Clear by
 * viewport ∩ scissor, not by the whole render target. */
static void set_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    memset(at(VIEWPORT_VA), 0, 0x18u);
    wr32g(VIEWPORT_VA + 0x00u, x);
    wr32g(VIEWPORT_VA + 0x04u, y);
    wr32g(VIEWPORT_VA + 0x08u, w);
    wr32g(VIEWPORT_VA + 0x0cu, h);
    {
        Call c = mk(1);
        arg(c, 1, VIEWPORT_VA);
        call(c, 0x012f);
    }
}

static void set_scissor(long l, long t, long r, long b)
{
    memset(at(SCISSOR_VA), 0, 0x10u);
    wr32g(SCISSOR_VA + 0x00u, (uint32_t)l);
    wr32g(SCISSOR_VA + 0x04u, (uint32_t)t);
    wr32g(SCISSOR_VA + 0x08u, (uint32_t)r);
    wr32g(SCISSOR_VA + 0x0cu, (uint32_t)b);
    {
        Call c = mk(1);
        arg(c, 1, SCISSOR_VA);
        call(c, 0x014b);
    }
}

static void set_proj(float m32)
{
    memset(at(MATRIX_VA), 0, 16u * 4u);
    uint32_t bits;
    memcpy(&bits, &m32, sizeof bits);
    wr32g(MATRIX_VA + 0x38u, bits);     /* D3DMATRIX::m[3][2] */
    Call c = mk(2);
    arg(c, 1, (uint32_t)D3DTS_PROJECTION);
    arg(c, 2, MATRIX_VA);
    call(c, 0x012c);
}

static void draw(void)
{
    Call c = mk(0);
    call(c, 0x0151);                    /* DrawPrimitive */
}

/* A guest SetRenderState: run the hook, then dispatch the (possibly rewritten)
 * argument exactly as the bridge does. */
static void guest_rs(D3DRENDERSTATETYPE s, DWORD v)
{
    Call c = mk(2);
    arg(c, 1, (uint32_t)s);
    arg(c, 2, v);
    check(call(c, 0x0139) == 0, "SetRenderState is dispatched");
    g_dev.SetRenderState((D3DRENDERSTATETYPE)argr(c, 1), argr(c, 2));
}

static uint32_t guest_rs_rewritten(D3DRENDERSTATETYPE s, DWORD v)
{
    Call c = mk(2);
    arg(c, 1, (uint32_t)s);
    arg(c, 2, v);
    check(call(c, 0x0139) == 0, "SetRenderState is dispatched");
    uint32_t out = argr(c, 2);
    g_dev.SetRenderState((D3DRENDERSTATETYPE)argr(c, 1), out);
    return out;
}

static void set_rt0(uint32_t handle)
{
    Call c = mk(2);
    arg(c, 1, 0);
    arg(c, 2, handle);
    call(c, 0x0125);
}

static void present(void)
{
    Call c = mk(0);
    call(c, 0x0111);
}

/* ------------------------------------------------------------------ */
/* scenarios                                                          */
/* ------------------------------------------------------------------ */

static void scenario_layer(void)
{
    char b[128];

    setup();
    check(layer_aa_enabled() == 1, "the layer mode is enabled with a carrier");
    check(g_armed == 1, "binding the device arms the present filter");

    /* ---- frame 1: seed, layer phase, UI phase, Present -------------- */
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the whole-target Clear seeds the mask through its own alpha");
    check(g_log_len == 0, "Clear issues no device call");
    set_proj(-1.0f);
    guest_rs(D3DRS_ALPHABLENDENABLE, TRUE);
    /* The guest's logical destination-alpha colour factor is a value DXVK
     * would normalise to ONE on an X8 target; the takeover has to do the same
     * on the A8 target, on the guest's own stack slot. */
    check(guest_rs_rewritten(D3DRS_SRCBLEND, D3DBLEND_DESTALPHA) ==
              (uint32_t)D3DBLEND_ONE,
          "DESTALPHA is rewritten to ONE on the guest stack");
    check(guest_rs_rewritten(D3DRS_DESTBLEND, D3DBLEND_DESTALPHA) ==
              (uint32_t)D3DBLEND_ONE,
          "DESTALPHA destination factor is rewritten to ONE");
    /* A factor that only reads source alpha must pass through unchanged. */
    check(guest_rs_rewritten(D3DRS_SRCBLEND, D3DBLEND_SRCALPHASAT) ==
              (uint32_t)D3DBLEND_SRCALPHASAT,
          "SRCALPHASAT passes through unchanged");

    size_t m1 = mark();
    draw();
    check(!found(m1, "DRAWUP\n"),
          "a frame seeded by its Clear draws no seed quad");
    check(found(m1, nd_rs(b, sizeof b, D3DRS_SEPARATEALPHABLENDENABLE, TRUE)),
          "separate alpha blending is forced on");
    check(found(m1, nd_rs(b, sizeof b, D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO)),
          "the alpha source factor is pinned to ZERO");
    check(found(m1, nd_rs(b, sizeof b, D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD)),
          "the alpha blend op is pinned to ADD");
    check(found(m1, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "a layer draw preserves the marker (DESTBLENDALPHA = ONE)");

    /* The UI projection is +0.5, not a perspective camera. */
    set_proj(0.5f);
    size_t m2 = mark();
    draw();
    check(!found(m2, "DRAWUP\n"), "the seed is not repeated within a frame");
    check(found(m2, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO)),
          "a UI draw clears the marker (DESTBLENDALPHA = ZERO)");

    /* Guest state the takeover rewrote: colour writes were forced to include
     * alpha, and the guest sees its own value on the next SetRenderState. */
    guest_rs(D3DRS_COLORWRITEENABLE,
             D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                 D3DCOLORWRITEENABLE_BLUE);
    size_t m3 = mark();
    present();
    check(!found(m3, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a trusted frame needs no cancel quad");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_COLORWRITEENABLE,
                          D3DCOLORWRITEENABLE_RED |
                              D3DCOLORWRITEENABLE_GREEN |
                              D3DCOLORWRITEENABLE_BLUE)),
          "the guest's colour write mask is restored at Present");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_SEPARATEALPHABLENDENABLE, FALSE)),
          "the guest's separate-alpha flag is restored at Present");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_SRCBLENDALPHA, D3DBLEND_ONE)),
          "the guest's alpha source factor is restored at Present");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_ALPHABLENDENABLE, TRUE)),
          "the guest's blending flag is restored at Present");

    /* ---- frame 2: no draw at all ------------------------------------ */
    size_t m4 = mark();
    present();
    check(found(m4, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a frame with no draw presents an empty mask");

    /* ---- frame 3: the guest turns colour blending off --------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    /* Blending off means "the fragment replaces the destination".  The
     * takeover has to keep the alpha stage running, so the enable stays TRUE
     * on the device while the colour result is expressed as ONE/ZERO/ADD - the
     * guest's own factors and op would not be a pass-through. */
    check(guest_rs_rewritten(D3DRS_ALPHABLENDENABLE, FALSE) == (uint32_t)TRUE,
          "the blending enable stays TRUE inside a frame");
    check(guest_rs_rewritten(D3DRS_SRCBLEND, D3DBLEND_DESTALPHA) ==
              (uint32_t)D3DBLEND_ONE,
          "blending off pins the source factor to ONE");
    check(guest_rs_rewritten(D3DRS_DESTBLEND, D3DBLEND_DESTALPHA) ==
              (uint32_t)D3DBLEND_ZERO,
          "blending off pins the destination factor to ZERO");
    check(guest_rs_rewritten(D3DRS_BLENDOP, D3DBLENDOP_REVSUBTRACT) ==
              (uint32_t)D3DBLENDOP_ADD,
          "blending off pins the op to ADD, so SUBTRACT cannot leak through");

    /* ---- partial colour clear --------------------------------------- */
    size_t m5 = mark();
    clear_partial();
    present();
    check(found(m5, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a partial colour clear cancels the frame");

    /* ---- shadow read-back ------------------------------------------- */
    Call c = mk(2);
    arg(c, 1, (uint32_t)D3DRS_DESTBLEND);
    arg(c, 2, OUT_VA);
    check(call(c, 0x013a) == 1, "GetRenderState for a rewritten state is answered");
    check(c.cpu.eax == (uint32_t)D3D_OK, "the answered call reports D3D_OK");
    check(rd32g(OUT_VA) == (uint32_t)D3DBLEND_DESTALPHA,
          "the shadow returns the guest's own factor, not the device's ONE");
    Call c2 = mk(2);
    arg(c2, 1, (uint32_t)D3DRS_ZENABLE);
    arg(c2, 2, OUT_VA);
    check(call(c2, 0x013a) == 0, "GetRenderState for an untouched state is dispatched");

    /* ---- frame 4: the guest copies the frame out of the back buffer -- */
    clear_full();
    set_proj(-1.0f);
    draw();
    size_t m6 = mark();
    {
        Call sc = mk(5);
        arg(sc, 1, 1);                  /* src = handle of the back buffer */
        arg(sc, 2, 0);
        arg(sc, 3, 2);                  /* dst = an unrelated surface */
        arg(sc, 4, 0);
        arg(sc, 5, 0);
        call(sc, 0x0122);               /* StretchRect */
    }
    check(found(m6, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "a copy out of the back buffer paints the X8 alpha first");
    size_t m7 = mark();
    present();
    check(found(m7, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a frame whose back buffer was copied out is cancelled");

    /* ---- frame 5: render target 0 becomes a texture ----------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    size_t m8 = mark();
    set_rt0(2);
    g_dev.SetRenderTarget(0, &g_texture);   /* the bridge dispatches the call */
    {
        int i_zero = pos_from(m8, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0));
        int i_up = pos_from(m8, "DRAWUP\n");
        /* `RS 168 7` is the guest's own colour write mask: the zero quad sets
         * alpha-only and restores the takeover's 15, so only restore_guest()
         * writes 7.  With blending on, the guest's 7 would otherwise be
         * widened to 15 for the whole next frame. */
        int i_rest = pos_from(m8, nd_rs(b, sizeof b, D3DRS_COLORWRITEENABLE,
                                       D3DCOLORWRITEENABLE_RED |
                                           D3DCOLORWRITEENABLE_GREEN |
                                           D3DCOLORWRITEENABLE_BLUE));
        int i_rt = pos_from(m8, "RT 0\n");
        check(i_zero < 0 && i_up < 0,
              "switching render target 0 to a texture keeps the mask: the quad "
              "would land in the guest's texture");
        check(i_rest > 0 && i_rest < i_rt,
              "the guest's state is returned before the switch");
    }

    size_t m9 = mark();
    draw();
    check(g_log_len == m9,
          "while a texture is render target 0 the hook issues no device call");

    /* SetRenderTarget(0, NULL) is not a switch: DXVK keeps the old target. */
    set_rt0(0);
    size_t m10 = mark();
    draw();
    check(!found(m10, "DRAWUP\n"),
          "SetRenderTarget(0, NULL) is not a switch back to the back buffer");

    size_t m11 = mark();
    present();
    check(!found(m11, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "Present does not draw its quad into the guest's texture");

    /* Back on the back buffer the mask that was written before the switch is
     * still the frame's mask, so the next frame seeds and filters normally
     * instead of losing the layer. */
    set_rt0(1);                         /* the guest re-binds the back buffer */
    g_dev.SetRenderTarget(0, &g_backbuffer);
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the frame after the switch seeds through its own Clear");
    set_proj(-1.0f);
    size_t m12 = mark();
    draw();
    check(!found(m12, "DRAWUP\n"), "the resumed frame draws no seed quad");
    check(found(m12, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "the takeover resumes after the texture releases render target 0");

    size_t m13 = mark();
    present();
    check(!found(m13, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a resumed frame with a trusted mask needs no cancel quad");

    check(layer_aa_enabled() == 1, "the happy path never disarms the mode");
    check(g_disabled == 0 && g_armed == 1, "the present filter stays armed");
}

static void scenario_off(void)
{
    char b1[64], b2[64], want[160];
    setup();
    check(layer_aa_enabled() == 0, "WC3_AA_MODE=off leaves the mode disabled");
    check(g_armed == 0, "the present filter is told no mask is written");
    size_t m = mark();
    clear_full();
    set_proj(-1.0f);
    guest_rs(D3DRS_ALPHABLENDENABLE, TRUE);
    guest_rs(D3DRS_SRCBLEND, D3DBLEND_DESTALPHA);
    draw();
    present();
    /* Exactly the guest's own two calls: no seed quad, no blend takeover, no
     * alpha-only colour mask, no Present quad, and no destination-alpha
     * normalisation (that substitution exists only for the A8 target). */
    snprintf(want, sizeof want, "%s%s",
             nd_rs(b1, sizeof b1, D3DRS_ALPHABLENDENABLE, TRUE),
             nd_rs(b2, sizeof b2, D3DRS_SRCBLEND, D3DBLEND_DESTALPHA));
    check(strcmp(g_log + m, want) == 0,
          "AA=off forwards exactly the guest's own device calls");
}

static void scenario_apply(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    /* The frame is open and the takeover is applied, so a restore would be
     * visible: `Apply` is the one disarm that must *not* write our shadow back
     * over the block the guest just applied. */
    size_t m0 = mark();
    {
        Call c = mk(1);
        arg(c, 1, 0);                   /* IDirect3DStateBlock9::Apply */
        call(c, 0x0205);
    }
    check(!found(m0, "RS "),
          "a state block does not get our shadow written back over it");
    check(layer_aa_enabled() == 0, "a state block stops the mask protocol");
    check(g_armed == 0, "a state block disarms the present filter");
    check(g_disabled == 1, "a state block switches the filter off");
    size_t m = mark();
    draw();
    check(g_log_len == m, "after a state block the hook issues no device call");
}

static void scenario_swapchain(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    {
        Call c = mk(1);
        arg(c, 1, 0);                   /* CreateAdditionalSwapChain */
        call(c, 0x010d);
    }
    check(layer_aa_enabled() == 0, "a second swap chain stops the mask protocol");
    check(g_armed == 0, "a second swap chain disarms the present filter");
    check(g_disabled == 1, "a second swap chain switches the filter off");
    size_t m = mark();
    draw();
    check(g_log_len == m, "after a second swap chain the hook issues no device call");
}

static void scenario_front(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    {
        Call c = mk(2);
        arg(c, 1, 0);
        arg(c, 2, OUT_VA);              /* GetFrontBufferData */
        call(c, 0x0121);
    }
    check(layer_aa_enabled() == 0, "a front-buffer read stops the mask protocol");
    check(g_armed == 0, "a front-buffer read disarms the present filter");
    check(g_disabled == 1, "a front-buffer read switches the filter off");
    size_t m = mark();
    draw();
    check(g_log_len == m, "after a front-buffer read the hook issues no device call");
}

static void scenario_unfixable(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    set_rt0(2);                         /* render target 0 is a texture */
    {
        Call sc = mk(5);
        arg(sc, 1, 1);                  /* src = the back buffer */
        arg(sc, 3, 2);
        call(sc, 0x0122);               /* StretchRect out of the frame */
    }
    check(layer_aa_enabled() == 0,
          "a copy out of the back buffer under a texture stops the mode");
    check(g_armed == 0, "the present filter is disarmed");
    check(g_disabled == 1, "the filter is switched off");
}

static void scenario_masklost(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    set_rt0(2);                         /* render target 0 is a texture */
    {
        Call sc = mk(5);
        arg(sc, 1, 2);                  /* src = a texture */
        arg(sc, 3, 1);                  /* dst = the back buffer */
        call(sc, 0x0122);               /* StretchRect into the back buffer */
    }
    present();
    check(layer_aa_enabled() == 0,
          "Present stops the mode when the mask cannot be zeroed");
    check(g_armed == 0, "the present filter is disarmed");
    check(g_disabled == 1, "the filter is switched off");
}

static void scenario_reseed(void)
{
    char b[128];

    setup();
    clear_full();
    set_proj(-1.0f);
    draw();

    /* A whole-target colour clear in the middle of a frame wipes the seed:
     * every pixel is the clear colour again and the clear itself carries the
     * seed, so the next draw neither re-seeds nor repeats the phase write. */
    size_t m = mark();
    check(clear_color(0x40123456u) == 0xFF123456u,
          "a whole-target colour clear seeds the mask through its own alpha");
    draw();
    check(g_log_len == m, "the clear's own alpha replaces the seed quad");
    check(!found(m, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "a re-seed does not repeat the phase write");

    /* A depth-only clear leaves the alpha channel alone; re-seeding after one
     * would mark already-drawn non-layer pixels as layer. */
    size_t m2 = mark();
    clear_depth();
    draw();
    check(g_log_len == m2,
          "a depth-only clear and the draw after it write nothing");

    present();
    check(layer_aa_enabled() == 1, "the reseed path never disarms the mode");

    /* The same clear in a frame that no colour Clear opened: it must not seed
     * either.  It carries no colour to rewrite and it does not make the back
     * buffer a known surface, so the next draw stays uninstrumented instead of
     * starting the takeover on an image of unknown content. */
    set_proj(-1.0f);
    size_t m3 = mark();
    check(clear_depth() == 0x40123456u,
          "a depth-only clear leaves its colour argument alone");
    draw();
    check(g_log_len == m3, "a depth-only clear does not open a frame");
}

static void scenario_seed(void)
{
    char b[128];

    setup();

    /* DXVK clips a Clear to the current viewport, so a viewport that does not
     * cover the target leaves the rest of the alpha channel as it was: the
     * clear cannot seed, and the frame falls back to the explicit quad. */
    set_viewport(8, 8, 48, 48);
    check(clear_color(0x40123456u) == 0x40123456u,
          "a sub-rect viewport Clear is not rewritten");
    set_proj(-1.0f);
    size_t m = mark();
    draw();
    check(found(m, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "the sub-rect viewport frame falls back to the seed quad");
    check(count_in(m, "DRAWUP\n") == 1, "the fallback seed is one quad");

    /* A scissor that cuts into the target has the same effect. */
    present();
    set_viewport(0, 0, 64, 64);
    guest_rs(D3DRS_SCISSORTESTENABLE, TRUE);
    set_scissor(4, 4, 60, 60);
    check(clear_color(0x40123456u) == 0x40123456u,
          "a clipped scissor Clear is not rewritten");
    set_proj(-1.0f);
    size_t m2 = mark();
    draw();
    check(found(m2, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "the clipped scissor frame falls back to the seed quad");

    /* A scissor that contains the target does not clip anything. */
    present();
    set_scissor(0, 0, 64, 64);
    check(clear_color(0x40123456u) == 0xFF123456u,
          "a scissor that contains the target lets the Clear seed");
    set_proj(-1.0f);
    size_t m3 = mark();
    draw();
    check(!found(m3, "DRAWUP\n"), "and the frame draws no seed quad");
    check(layer_aa_enabled() == 1, "the seed path never disarms the mode");

    /* A viewport of the target's size that starts away from the origin still
     * leaves a strip unpainted: the extent test alone would call that a seed,
     * the origin test is what catches it. */
    present();
    set_viewport(8, 8, 64, 64);
    check(clear_color(0x40123456u) == 0x40123456u,
          "a viewport offset from the origin is not rewritten");
    set_proj(-1.0f);
    size_t mo = mark();
    draw();
    check(found(mo, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "an offset viewport falls back to the seed quad");

    /* A Clear seeded the whole target, then a second Clear repainted only part
     * of it: the earlier seed is no longer true over the region the second one
     * touched, so the next draw has to seed the target again. */
    present();
    set_viewport(0, 0, 64, 64);
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the frame seeds through its own Clear");
    set_viewport(8, 8, 48, 48);
    check(clear_color(0x40123456u) == 0x40123456u,
          "a second, clipped Clear cannot seed");
    set_proj(-1.0f);
    size_t mr = mark();
    draw();
    check(found(mr, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "a Clear that cannot seed makes the next draw seed again");

    /* The rect-list cases below assume the whole target is the viewport. */
    present();
    set_viewport(0, 0, 64, 64);

    /* Count == 0 and a NULL rect list are the same clear to DXVK; a real rect
     * list is a region this module cannot reason about and cancels the frame. */
    present();
    guest_rs(D3DRS_SCISSORTESTENABLE, FALSE);
    {
        Call c = mk(6);
        arg(c, 1, 1);                   /* Count = 1 */
        arg(c, 2, 0);                   /* pRects = NULL: whole region */
        arg(c, 3, D3DCLEAR_TARGET);
        arg(c, 4, 0x40123456u);
        call(c, 0x012b);
        check(argr(c, 4) == 0xFF123456u,
              "Count > 0 with a NULL rect list seeds like Count == 0");
    }
    set_proj(-1.0f);
    size_t m4 = mark();
    draw();
    check(!found(m4, "DRAWUP\n"), "a NULL rect list needs no seed quad");

    present();
    check(clear_color(0x40123456u) == 0xFF123456u, "the frame seeds again");
    set_proj(-1.0f);
    draw();
    size_t m5 = mark();
    clear_rects();                       /* Count = 1 and a real rect list */
    draw();
    check(g_log_len == m5, "a rect-list clear issues no device call");
    size_t m6 = mark();
    present();
    check(found(m6, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a rect-list clear cancels the frame instead of guessing");
}

static void scenario_mrt(void)
{
    setup();
    clear_full();
    set_proj(-1.0f);
    draw();

    /* A D3D9 blend equation is per device and a Clear writes every bound
     * target, so with render target 1 in use the takeover and the seed would
     * reach the guest's own textures. */
    {
        Call c = mk(2);
        arg(c, 1, 1);                   /* render target 1 */
        arg(c, 2, 2);                   /* a texture */
        call(c, 0x0125);
    }
    check(layer_aa_enabled() == 0, "render target 1 stops the mask protocol");
    check(g_armed == 0, "the present filter is disarmed");
    check(g_disabled == 1, "the filter is switched off");
    size_t m = mark();
    draw();
    present();
    check(g_log_len == m, "after render target 1 no call reaches the device");

    /* Unbinding it does not revive the session: the state the takeover would
     * rewrite from is no longer known. */
    {
        Call c = mk(2);
        arg(c, 1, 1);
        arg(c, 2, 0);
        call(c, 0x0125);
    }
    check(layer_aa_enabled() == 0, "unbinding render target 1 does not revive it");
}

static void scenario_rt_resume(void)
{
    char b[128];

    setup();
    clear_full();
    set_proj(-1.0f);
    draw();
    set_rt0(2);                          /* render target 0 is a texture */
    g_dev.SetRenderTarget(0, &g_texture);

    /* A colour Clear now paints the guest's texture, not the back buffer: the
     * rewrite would seed an alpha nobody reads and claim a back buffer that
     * was not touched was reseeded this frame. */
    check(clear_color(0x40123456u) == 0x40123456u,
          "a Clear into a guest texture is not rewritten");

    /* A copy into the back buffer while the texture is bound: the quad cannot
     * zero the alpha at that moment, so the frame is cancelled and the switch
     * back repairs it as soon as the quad lands where it belongs again. */
    {
        Call sc = mk(5);
        arg(sc, 1, 2);                   /* src = the texture */
        arg(sc, 3, 1);                   /* dst = the back buffer */
        call(sc, 0x0122);                /* StretchRect */
    }
    check(layer_aa_enabled() == 1,
          "a copy the protocol cannot undo does not end the session");
    size_t m = mark();
    set_rt0(1);
    g_dev.SetRenderTarget(0, &g_backbuffer);
    check(found(m, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "the switch back zeroes the alpha the copy left in the back buffer");
    check(found(m, "DRAWUP\n"), "the repair is a quad in the back buffer");

    size_t m2 = mark();
    present();
    check(found(m2, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "the copied frame is presented with an empty mask");

    /* And the next frame is an ordinary seeded frame again. */
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the next frame seeds through its own Clear");
    set_proj(-1.0f);
    size_t m3 = mark();
    draw();
    check(!found(m3, "DRAWUP\n"), "the next frame needs no seed quad");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "the takeover is back on the layer phase");

    /* `SetRenderTarget(0, NULL)` is not a switch back either: DXVK rejects it
     * and keeps the texture bound, so the next draw must not seed - the quad
     * would land in the guest's texture. */
    present();
    clear_full();
    set_proj(-1.0f);
    draw();
    set_rt0(2);
    g_dev.SetRenderTarget(0, &g_texture);
    set_rt0(0);                          /* NULL: not a switch */
    size_t m4 = mark();
    draw();
    check(g_log_len == m4, "a NULL render target does not resume the protocol");
}

static void scenario_carrier(void)
{
    char b[128];

    setup();
    check(layer_aa_enabled() == 1, "the mode starts enabled with a carrier");
    clear_full();
    set_proj(-1.0f);
    draw();

    /* Format substitution could not give the session an alpha channel: the
     * filter reads a constant instead of a mask, so it has to stop - and the
     * guest gets its render state back, because rewriting stops here. */
    size_t m = mark();
    layer_aa_note_backbuffer(0);
    check(layer_aa_enabled() == 0, "losing the carrier disables the mode");
    check(g_armed == 0, "losing the carrier disarms the present filter");
    check(g_disabled_idle == 1, "the filter is stopped through the idle entry");
    int i_rest = pos_from(m, nd_rs(b, sizeof b, D3DRS_SEPARATEALPHABLENDENABLE,
                                   FALSE));
    check(i_rest > 0, "losing the carrier returns the guest's state");
    /* The filter has to stop before anything else can go wrong, and this runs
     * at device creation where the state restore is the last thing that
     * happens. */
    check(g_armed_len <= (size_t)i_rest,
          "the filter is disarmed before the state is returned");

    size_t m2 = mark();
    draw();
    present();
    check(g_log_len == m2,
          "after losing the carrier no call reaches the device");

    /* CreateDevice/Reset run this on every recreation, and the present module
     * may have cleared its own latch in between; the disarm is re-asserted
     * both with and without a carrier. */
    layer_aa_note_backbuffer(0);
    layer_aa_note_backbuffer(1);
    check(g_armed == 0, "a recreated device is disarmed again");
    check(g_disabled_idle == 3, "each re-assertion stops the filter");
    check(layer_aa_enabled() == 0,
          "a carrier that comes back does not revive the lost session");
}

static void scenario_drop(void)
{
    char b[128];

    setup();
    clear_full();
    set_proj(-1.0f);
    /* The guest's own colour write mask, distinguishable from the takeover's
     * 15 (which is what the device holds while a frame is open). */
    guest_rs(D3DRS_COLORWRITEENABLE,
             D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                 D3DCOLORWRITEENABLE_BLUE);
    draw();

    size_t m = mark();
    layer_aa_drop_device();
    int i_rest = pos_from(m, nd_rs(b, sizeof b, D3DRS_COLORWRITEENABLE,
                                   D3DCOLORWRITEENABLE_RED |
                                       D3DCOLORWRITEENABLE_GREEN |
                                       D3DCOLORWRITEENABLE_BLUE));
    check(i_rest > 0, "dropping the device returns the guest's state");
    /* A failed Reset recovers on the same device: the state has to be back
     * before nothing rewrites or restores it any more. */
    check(g_armed_len > (size_t)i_rest,
          "the filter is disarmed only after the state is returned");
    check(g_armed == 0, "dropping the device disarms the present filter");

    /* The mode itself stays latched - only the device half is gone, so a
     * Reset that binds the new device re-arms both halves.  A frame carries
     * no mask while no device is bound: `layer_aa_call` refuses on `g.dev`. */
    check(layer_aa_mode_wanted() == 1, "the mode string survives the drop");
    size_t m2 = mark();
    draw();
    present();
    check(g_log_len == m2, "after the drop no call reaches the device");

    layer_aa_bind_device(&g_dev, 0, 0);
    check(g_armed == 1, "binding the new device re-arms the filter");
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the new device seeds through the frame's own Clear");
    set_proj(-1.0f);
    size_t m3 = mark();
    draw();
    check(!found(m3, "DRAWUP\n"), "the new device draws no seed quad");
    check(found(m3, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "the new device takes the layer phase over");
}

static void scenario_surface(void)
{
    char b[128];

    setup();

    /* ---- UpdateSurface into the back buffer ------------------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    size_t m = mark();
    {
        Call c = mk(4);
        arg(c, 1, 2);                   /* src = a system-memory texture */
        arg(c, 2, 0);
        arg(c, 3, 1);                   /* dst = the back buffer */
        arg(c, 4, 0);
        call(c, 0x011e);                /* UpdateSurface */
    }
    check(g_log_len == m, "a blit into the back buffer issues no device call");
    size_t m2 = mark();
    present();
    check(found(m2, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a blit into the back buffer cancels the frame's mask");

    /* ---- ColorFill on the back buffer ------------------------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    size_t m3 = mark();
    {
        Call c = mk(3);
        arg(c, 1, 1);                   /* the back buffer */
        arg(c, 2, 0);
        arg(c, 3, 0xFF00FF00u);
        call(c, 0x0123);                /* ColorFill */
    }
    check(g_log_len == m3, "a fill of the back buffer issues no device call");
    size_t m4 = mark();
    present();
    check(found(m4, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a fill of the back buffer cancels the frame's mask");

    /* ---- GetRenderTargetData out of the back buffer ----------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    size_t m5 = mark();
    {
        Call c = mk(2);
        arg(c, 1, 1);                   /* rt = the back buffer */
        arg(c, 2, 3);                   /* dst = D3DPOOL_SYSTEMMEM */
        call(c, 0x0120);                /* GetRenderTargetData */
    }
    check(found(m5, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "a read of the back buffer paints the X8 alpha first");
    size_t m6 = mark();
    present();
    check(found(m6, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "a frame that was read back is cancelled");

    /* ---- render target 1 stops the session -------------------------- */
    clear_full();
    set_proj(-1.0f);
    draw();
    /* The mask lives in the render target the device presents, but a D3D9
     * blend equation is per device and a Clear writes every bound target: with
     * render target 1 in use the takeover and the seed would reach the guest's
     * own texture.  See scenario_mrt. */
    size_t m7 = mark();
    {
        Call c = mk(2);
        arg(c, 1, 1);                   /* index 1, not the mask's target */
        arg(c, 2, 2);
        call(c, 0x0125);
    }
    g_dev.SetRenderTarget(1, &g_texture);    /* the bridge dispatches it */
    check(layer_aa_enabled() == 0, "render target 1 stops the session");
    check(g_armed == 0, "render target 1 disarms the present filter");
    int i_rest = pos_from(m7, nd_rs(b, sizeof b, D3DRS_SEPARATEALPHABLENDENABLE,
                                    FALSE));
    check(i_rest > 0,
          "the guest's state is returned before the session stops");
    size_t m8 = mark();
    draw();
    check(g_log_len == m8, "and the hook issues no device call afterwards");
}

/* The guest reads the back buffer as the first thing in a frame, before any
 * Clear seeded the mask.  The X8 alpha still has to be painted (1 in every
 * pixel is exactly what an X8 device returns), but the frame cannot be
 * filtered: seeding it would mark content whose layer-ness nobody knows.  The
 * existing `surface` scenario always seeds first, so this ordering - and the
 * `!g.cleared` guard it depends on - was executable nowhere else. */
static void scenario_surface_first(void)
{
    char b[128];

    setup();

    /* ---- frame 1: GetRenderTargetData before any Clear or draw ------ */
    size_t m1 = mark();
    {
        Call c = mk(2);
        arg(c, 1, 1);                   /* rt = the back buffer */
        arg(c, 2, 3);                   /* dst = a system-memory surface */
        call(c, 0x0120);                /* GetRenderTargetData */
    }
    check(found(m1, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "a read before the seed still paints the X8 alpha");
    check(found(m1, nd_rs(b, sizeof b, D3DRS_COLORWRITEENABLE,
                          D3DCOLORWRITEENABLE_ALPHA)),
          "the pre-seed paint writes alpha only");
    check(found(m1, "DRAWUP\n"), "the pre-seed paint is a quad");

    /* A draw after it must not take over the blend: there is no seed to keep
     * consistent with, so the guest's own render state stays untouched. */
    size_t m2 = mark();
    set_proj(-1.0f);
    draw();
    check(g_log_len == m2,
          "a draw after a pre-seed read leaves the device state alone");

    /* Present zeroes the mask rather than filtering it, and keeps the session
     * armed: nothing about the frame was unprovable, it was simply not seeded. */
    size_t m3 = mark();
    present();
    check(found(m3, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0)),
          "Present zeroes the mask of a frame that was never seeded");
    check(g_armed == 1, "a pre-seed read does not disarm the session");

    /* ---- frame 2: an ordinary frame is normal again ----------------- */
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the next frame seeds through its own Clear");
    set_proj(-1.0f);
    size_t m4 = mark();
    draw();
    check(!found(m4, "DRAWUP\n"), "the next frame draws no seed quad");
    check(found(m4, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "and a layer draw keeps the mask alive");
}

static void scenario_nosize(void)
{
    /* A device whose render target cannot be measured.  Unreachable on a live
     * device (the implicit swap chain always has a back buffer), but the state
     * is one the module reasons about explicitly, and the filter must not be
     * told to read a mask that can never be written. */
    memset(g_log, 0, sizeof g_log);
    g_log_len = 0;
    g_unwrap[0] = &g_backbuffer;
    g_unwrap[1] = &g_texture;
    g_backbuffer.w = 64;
    g_backbuffer.h = 64;
    g_dev.fail_rt = 1;
    layer_aa_note_backbuffer(1);
    layer_aa_bind_device(&g_dev, 0, 0);

    check(layer_aa_enabled() == 1, "the mode itself stays enabled");
    check(g_armed == 0,
          "a device with no measurable render target is not armed");

    size_t m = mark();
    clear_full();
    set_proj(-1.0f);
    draw();
    present();
    check(g_log_len == m,
          "no mask can be written, so no call reaches the device");

    /* A caller-supplied size is not the same knowledge: without g.rt0 a copy
     * into the back buffer cannot be told from a copy into a texture, so the
     * mask has no guarantee and the filter stays off. */
    g_dev.fail_rt = 1;
    layer_aa_bind_device(&g_dev, 64, 64);
    check(g_armed == 0,
          "a size without a recognisable back buffer is not enough to arm");

    /* A recognisable back buffer whose size cannot be measured cannot be
     * seeded either: marker_quad needs the extent. */
    g_dev.fail_rt = 0;
    g_backbuffer.zero_desc = 1;
    layer_aa_bind_device(&g_dev, 0, 0);
    check(g_armed == 0,
          "a back buffer without an extent is not enough to arm");
    g_backbuffer.zero_desc = 0;

    /* The next bind with a real target arms normally. */
    g_dev.fail_rt = 0;
    layer_aa_bind_device(&g_dev, 0, 0);
    check(g_armed == 1, "a measurable target arms the filter again");
    size_t m2 = mark();
    check(clear_color(0x40123456u) == 0xFF123456u,
          "and the new target seeds through its own Clear");
    set_proj(-1.0f);
    draw();
    check(!found(m2, "DRAWUP\n"), "the new target draws no seed quad");
}

/* A layer phase that starts after a non-layer draw owns its pixels: the guest
 * issued it later and depth rejection writes nothing, so the seed is restored
 * before the phase's first draw.  The cinematic portrait is this case (the
 * letterbox panel is a UI draw and the portrait lands inside it); the in-game
 * portrait is not, and must stay free. */
static void scenario_afterui(void)
{
    char b[128];

    setup();
    clear_full();

    /* In-game order: the layer opens the frame, the clear's own alpha is the
     * seed, and no quad is drawn. */
    set_proj(-1.0f);
    size_t m0 = mark();
    draw();
    check(!found(m0, "DRAWUP\n"),
          "a layer that opens the frame draws no seed quad");
    check(found(m0, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "and still writes the layer phase");

    /* The UI draw that owns the panel: non-layer, it zeroes the channel. */
    set_proj(0.5f);
    size_t m1 = mark();
    draw();
    check(found(m1, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO)),
          "the non-layer phase clears the marker");

    /* Cinematic order: the portrait lands inside the panel that was just
     * painted, so its pixels are no longer the clear's seed. */
    set_proj(-1.0f);
    size_t m2 = mark();
    draw();
    check(count_in(m2, "DRAWUP\n") == 1,
          "a layer phase after a non-layer draw re-seeds once");
    check(found(m2, nd_rs(b, sizeof b, D3DRS_TEXTUREFACTOR, 0xFF000000u)),
          "the restore writes alpha 1, not 0");
    check(pos_from(m2, "DRAWUP\n") <
              pos_from(m2, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA,
                                 D3DBLEND_ONE)),
          "the seed lands before the phase's own draw");

    /* One seed per phase, not one per draw. */
    size_t m3 = mark();
    draw();
    check(g_log_len == m3, "the seed is drawn once per phase");

    /* A second layer phase after another non-layer draw gets its own seed:
     * the first seed belongs to the previous interval, not to the frame. */
    set_proj(0.5f);
    draw();
    set_proj(-1.0f);
    size_t m4 = mark();
    draw();
    check(count_in(m4, "DRAWUP\n") == 1,
          "each layer phase after a non-layer draw re-seeds");

    /* A whole-target Clear repaints every pixel, so the phase after it is
     * already seeded and must not spend a quad. */
    check(clear_color(0x40123456u) == 0xFF123456u,
          "the clear seeds the mask through its own alpha");
    set_proj(0.5f);
    draw();
    check(clear_color(0x40123456u) == 0xFF123456u,
          "and seeds again after the non-layer draw");
    set_proj(-1.0f);
    size_t m5 = mark();
    draw();
    check(!found(m5, "DRAWUP\n"),
          "a layer after a whole-target clear re-seeds nothing");

    /* A clear that cannot prove coverage falls back to the explicit seed, and
     * that quad repaints every pixel: the non-layer draw it covers counts as
     * consumed, so the layer's own draw adds no second quad. */
    set_proj(0.5f);
    draw();                             /* uiDrawn = 1 */
    set_viewport(8, 8, 48, 48);         /* the next clear cannot cover 64x64 */
    check(clear_color(0x40123456u) == 0x40123456u,
          "a clear that cannot prove coverage keeps the guest's colour");
    set_proj(-1.0f);
    size_t m6 = mark();
    draw();
    check(count_in(m6, "DRAWUP\n") == 1,
          "the fallback seed is drawn once, not again by the layer draw");
    set_viewport(0, 0, 64, 64);

    size_t m7 = mark();
    present();
    check(layer_aa_enabled() == 1, "the re-seed never disarms the mode");
    check(!found(m7, "DRAWUP\n"),
          "the frame stays filterable: Present draws no cancel quad");
}

static void scenario_phase(void)
{
    char b[128];

    setup();
    clear_full();
    set_proj(-1.0f);
    draw();

    /* Ortho (m32 == 0) is not a layer: the cost of a wrong "layer" is a halo,
     * the cost of a wrong "UI" is no AA on that draw. */
    set_proj(0.0f);
    size_t m = mark();
    draw();
    check(found(m, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO)),
          "an ortho projection clears the marker");

    /* An unreadable matrix must not be treated as a layer either, and must not
     * silently inherit the previous phase: put the device in the layer state
     * first, so the safe answer has to be written explicitly. */
    set_proj(-1.0f);
    draw();
    {
        Call c = mk(2);
        arg(c, 1, (uint32_t)D3DTS_PROJECTION);
        arg(c, 2, 0xDEADBEEFu);         /* outside the guest window */
        call(c, 0x012c);
    }
    size_t m2 = mark();
    draw();
    check(found(m2, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO)),
          "an unreadable projection is never a layer, and does not inherit "
          "the previous phase");

    /* Only D3DTS_PROJECTION changes the phase.  The view matrix here carries
     * an UI-like m32, so reading it as a projection would flip the phase and
     * the draw below would write the other phase value. */
    set_proj(0.5f);
    draw();                             /* applied: UI */
    set_proj(-1.0f);                    /* phase: layer, not applied yet */
    memset(at(RECT_VA), 0, 16u * 4u);
    wr32g(RECT_VA + 0x38u, 0x3F000000u);    /* +0.5 */
    {
        Call c = mk(2);
        arg(c, 1, (uint32_t)D3DTS_VIEW);
        arg(c, 2, RECT_VA);
        call(c, 0x012c);
    }
    size_t m3 = mark();
    draw();
    check(found(m3, nd_rs(b, sizeof b, D3DRS_DESTBLENDALPHA, D3DBLEND_ONE)),
          "a non-projection SetTransform leaves the phase alone");

    /* A shadowed state with an out pointer outside the guest window must reach
     * the device, which is the side that rejects it. */
    {
        Call c = mk(2);
        arg(c, 1, (uint32_t)D3DRS_SRCBLEND);
        arg(c, 2, 0xDEADBEEFu);
        check(call(c, 0x013a) == 0,
              "an unwritable out pointer is not answered from the shadow");
    }

    /* Only the states this module rewrites are answered from the shadow.  A
     * state it never touched has no shadow value, and answering it from the
     * zero-initialised struct would hand the guest a wrong value. */
    wr32g(OUT_VA, 0xFFFFFFFFu);
    {
        Call c = mk(2);
        arg(c, 1, (uint32_t)D3DRS_SRCBLEND);
        arg(c, 2, OUT_VA);
        check(call(c, 0x013a) == 1, "a rewritten state is answered from the shadow");
        check(rd32g(OUT_VA) == D3DBLEND_ONE,
              "and the guest's own value comes back, not the zero default");
    }
    wr32g(OUT_VA, 0xFFFFFFFFu);
    {
        Call c = mk(2);
        arg(c, 1, (uint32_t)D3DRS_ZENABLE);
        arg(c, 2, OUT_VA);
        check(call(c, 0x013a) == 0,
              "a state this module never rewrites comes from the device");
        check(rd32g(OUT_VA) == 0xFFFFFFFFu,
              "and the shadow writes nothing into its out pointer");
    }
    present();
}


/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static void set_mode_env(const char *mode)
{
#if defined(_MSC_VER)
    _putenv_s("WC3_AA_MODE", mode);
#else
    setenv("WC3_AA_MODE", mode, 1);
#endif
}

int main(int argc, char **argv)
{
    g_scenario = (argc > 1) ? argv[1] : "layer";
    set_mode_env(strcmp(g_scenario, "off") == 0 ? "off" : "layer-fxaa");

    g_mem = (unsigned char *)calloc(1, MEM_SIZE);
    if (!g_mem) {
        fprintf(stderr, "layer_aa_protocol: out of memory\n");
        return 2;
    }
    g_guest_host_base = (uintptr_t)g_mem - MEM_BASE;

    if (strcmp(g_scenario, "layer") == 0)          scenario_layer();
    else if (strcmp(g_scenario, "reseed") == 0)    scenario_reseed();
    else if (strcmp(g_scenario, "seed") == 0)      scenario_seed();
    else if (strcmp(g_scenario, "mrt") == 0)       scenario_mrt();
    else if (strcmp(g_scenario, "rt-resume") == 0) scenario_rt_resume();
    else if (strcmp(g_scenario, "carrier") == 0)   scenario_carrier();
    else if (strcmp(g_scenario, "drop") == 0)      scenario_drop();
    else if (strcmp(g_scenario, "surface") == 0)   scenario_surface();
    else if (strcmp(g_scenario, "surface-first") == 0)
        scenario_surface_first();
    else if (strcmp(g_scenario, "nosize") == 0)    scenario_nosize();
    else if (strcmp(g_scenario, "afterui") == 0)   scenario_afterui();
    else if (strcmp(g_scenario, "phase") == 0)     scenario_phase();
    else if (strcmp(g_scenario, "off") == 0)       scenario_off();
    else if (strcmp(g_scenario, "apply") == 0)     scenario_apply();
    else if (strcmp(g_scenario, "swapchain") == 0) scenario_swapchain();
    else if (strcmp(g_scenario, "front") == 0)     scenario_front();
    else if (strcmp(g_scenario, "unfixable") == 0) scenario_unfixable();
    else if (strcmp(g_scenario, "masklost") == 0)  scenario_masklost();
    else {
        fprintf(stderr, "layer_aa_protocol: unknown scenario '%s'\n",
                g_scenario);
        return 2;
    }

    if (getenv("WC3_AA_DUMP")) fputs(g_log, stderr);
    if (g_fail) {
        fprintf(stderr, "%s: %d check(s) failed\n", g_scenario, g_fail);
        return 1;
    }
    printf("%s: ok\n", g_scenario);
    return 0;
}

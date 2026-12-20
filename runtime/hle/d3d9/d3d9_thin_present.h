/* Presentation-parameter, device-wrapper and query helpers for
 * d3d9_thin.cpp.  Moved verbatim out of the translation unit to keep it
 * under R4; include it where the block used to sit. */
#ifndef WC3_HLE_D3D9_THIN_PRESENT_H
#define WC3_HLE_D3D9_THIN_PRESENT_H

void thin_pp_from_guest(uint32_t g, D3DPRESENT_PARAMETERS *pp)
{
    memset(pp, 0, sizeof *pp);
    if (!g) return;
    const PP32 *p = (const PP32 *)guest_host_ptr(g);
    pp->BackBufferWidth = p->BackBufferWidth;
    pp->BackBufferHeight = p->BackBufferHeight;
    pp->BackBufferFormat = (D3DFORMAT)p->BackBufferFormat;
    pp->BackBufferCount = p->BackBufferCount;
    pp->MultiSampleType = (D3DMULTISAMPLE_TYPE)p->MultiSampleType;
    pp->MultiSampleQuality = p->MultiSampleQuality;
    pp->SwapEffect = (D3DSWAPEFFECT)p->SwapEffect;
    pp->hDeviceWindow = (HWND)hle_host_hwnd();
    pp->Windowed = p->Windowed ? TRUE : FALSE;
    pp->EnableAutoDepthStencil = p->EnableAutoDepthStencil ? TRUE : FALSE;
    pp->AutoDepthStencilFormat = (D3DFORMAT)p->AutoDepthStencilFormat;
    pp->Flags = p->Flags;
    pp->FullScreen_RefreshRateInHz = p->FullScreen_RefreshRateInHz;
    pp->PresentationInterval = p->FullScreen_PresentationInterval;
}

void thin_pp_to_guest(uint32_t g, const D3DPRESENT_PARAMETERS *pp)
{
    if (!g || !pp) return;
    PP32 *p = (PP32 *)guest_host_ptr(g);
    p->BackBufferWidth = pp->BackBufferWidth;
    p->BackBufferHeight = pp->BackBufferHeight;
    p->BackBufferFormat = (uint32_t)pp->BackBufferFormat;
    p->BackBufferCount = pp->BackBufferCount;
    p->MultiSampleType = (uint32_t)pp->MultiSampleType;
    p->MultiSampleQuality = pp->MultiSampleQuality;
    p->SwapEffect = (uint32_t)pp->SwapEffect;
    p->hDeviceWindow = (uint32_t)(uintptr_t)hle_host_hwnd();
    p->Windowed = pp->Windowed ? 1u : 0u;
    p->EnableAutoDepthStencil = pp->EnableAutoDepthStencil ? 1u : 0u;
    p->AutoDepthStencilFormat = (uint32_t)pp->AutoDepthStencilFormat;
    p->Flags = pp->Flags;
    p->FullScreen_RefreshRateInHz = pp->FullScreen_RefreshRateInHz;
    p->FullScreen_PresentationInterval = pp->PresentationInterval;
}

static void thin_build_pp(D3DPRESENT_PARAMETERS *pp, int w, int h, int windowed,
                          int vsync, uint32_t bb_fmt, uint32_t depth_fmt)
{
    memset(pp, 0, sizeof *pp);
    pp->BackBufferWidth = (UINT)w;
    pp->BackBufferHeight = (UINT)h;
    pp->BackBufferFormat = (D3DFORMAT)bb_fmt;
    pp->BackBufferCount = 1;
    pp->MultiSampleType = D3DMULTISAMPLE_NONE;
    pp->MultiSampleQuality = 0;
    pp->SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp->hDeviceWindow = (HWND)hle_host_hwnd();
    pp->Windowed = windowed ? TRUE : FALSE;
    pp->EnableAutoDepthStencil = depth_fmt != D3DFMT_UNKNOWN;
    pp->AutoDepthStencilFormat = (D3DFORMAT)depth_fmt;
    pp->Flags = 0;
    pp->FullScreen_RefreshRateInHz = windowed ? 0 : D3DPRESENT_RATE_DEFAULT;
    pp->PresentationInterval = vsync ? D3DPRESENT_INTERVAL_ONE
                                     : D3DPRESENT_INTERVAL_IMMEDIATE;
}

/* The layer-AA mask lives in the alpha channel of the back buffer, and DXVK's
 * present blit samples that channel through the texture's format mapping.
 * X8R8G8B8 maps to alpha = ONE (d3d9_format.cpp), which erases the mask before
 * the present pass can read it; A8R8G8B8 maps to identity and carries it
 * through.  The guest's own present parameters are untouched - GetPresentParameters
 * keeps returning g_pp - and the X8 colour result is restored exactly by the
 * destination-alpha blend-factor rewrite in layer_aa.cpp, so this changes
 * neither what the guest asked for nor what it sees on screen.  Only the layer
 * modes take this path; off/msaa keep the guest's format. */
static void thin_layer_aa_format(D3DPRESENT_PARAMETERS *pp)
{
    if (!pp) return;
    if (!layer_aa_mode_wanted()) {
        layer_aa_note_backbuffer(0);
        return;
    }
    if (pp->BackBufferFormat == D3DFMT_X8R8G8B8) {
        pp->BackBufferFormat = D3DFMT_A8R8G8B8;
        layer_aa_note_backbuffer(1);
        return;
    }
    /* A8R8G8B8 already has an identity alpha channel, so the mask survives the
     * present blit unchanged.  Every other format either loses alpha in DXVK's
     * mapping (X1R5G5B5 and friends read as 1) or has no room for an exact 0/1
     * mask; the mode turns itself off instead of filtering with a mask that
     * never arrives. */
    layer_aa_note_backbuffer(pp->BackBufferFormat == D3DFMT_A8R8G8B8);
}

/* MSAA is a D3D9 presentation mode, not a post-process: forcing it on the
 * back buffer and auto-depth-stencil lets DXVK render and resolve the real
 * multisampled target.  The launcher exposes msaa2/msaa4 through WC3_AA_MODE;
 * FXAA/SMAA modes leave this at none. */
static D3DMULTISAMPLE_TYPE thin_forced_msaa_type(void)
{
    const char *mode = getenv("WC3_AA_MODE");
    if (mode && strcmp(mode, "msaa2") == 0) return D3DMULTISAMPLE_2_SAMPLES;
    if (mode && strcmp(mode, "msaa4") == 0) return D3DMULTISAMPLE_4_SAMPLES;
    return D3DMULTISAMPLE_NONE;
}

static bool thin_msaa_supported(D3DFORMAT format,
                                D3DMULTISAMPLE_TYPE type, BOOL windowed)
{
    if (!g_d3d || format == D3DFMT_UNKNOWN ||
        type == D3DMULTISAMPLE_NONE)
        return false;
    DWORD levels = 0;
    const HRESULT hr = g_d3d->CheckDeviceMultiSampleType(
        0, D3DDEVTYPE_HAL, format, windowed, type, &levels);
    return SUCCEEDED(hr) && levels > 0;
}

static void thin_apply_forced_msaa(D3DPRESENT_PARAMETERS *pp)
{
    if (!pp) return;
    const D3DMULTISAMPLE_TYPE wanted = thin_forced_msaa_type();
    if (wanted == D3DMULTISAMPLE_NONE) return;

    bool supported = thin_msaa_supported(pp->BackBufferFormat, wanted,
                                         pp->Windowed);
    if (supported && pp->EnableAutoDepthStencil &&
        pp->AutoDepthStencilFormat != D3DFMT_UNKNOWN) {
        supported = thin_msaa_supported(pp->AutoDepthStencilFormat, wanted,
                                        pp->Windowed);
    }
    if (!supported) {
        THIN_LOG("MSAA %d unsupported for fmt=%u depth=%u, falling back",
                 (int)wanted, (unsigned)pp->BackBufferFormat,
                 (unsigned)pp->AutoDepthStencilFormat);
        pp->MultiSampleType = D3DMULTISAMPLE_NONE;
        pp->MultiSampleQuality = 0;
        return;
    }
    pp->MultiSampleType = wanted;
    pp->MultiSampleQuality = 0;
    THIN_LOG("MSAA forced type=%d fmt=%u depth=%u", (int)wanted,
             (unsigned)pp->BackBufferFormat,
             (unsigned)pp->AutoDepthStencilFormat);
}

/* ------------------------------------------------------------------ */
/* DXVK creation and device lifetime                                  */
/* ------------------------------------------------------------------ */

static IDirect3D9 *thin_create_d3d9(void)
{
    /* 4 is the low-latency fork; it is a separate archive, not a 3.1.1
     * configuration, so it keeps its own selector value. */
    enum { DXVK_1_10_3 = 1, DXVK_3_1_1 = 3, DXVK_LOW_LATENCY = 4 };
    int forced = 0;
    const char *e = getenv("WC3_DXVK_VERSION");
    if (e && *e) {
        if (*e == '1') forced = DXVK_1_10_3;
        else if (*e == '3') forced = DXVK_3_1_1;
        else if (*e == 'l') forced = DXVK_LOW_LATENCY;
    }
    wc3_dxvk_prepare();
    int major = 0, minor = 0;
    int have_vk = wc3_vulkan_major_minor(&major, &minor);
    if (!forced) {
        if (!have_vk || major < 1 || (major == 1 && minor < 3)) forced = DXVK_1_10_3;
        else forced = DXVK_3_1_1;
    }
    const char *label = forced == DXVK_1_10_3 ? "1.10.3"
                      : forced == DXVK_LOW_LATENCY ? "low-latency"
                      : "3.1.1";
    THIN_LOG("Vulkan %d.%d%s, trying DXVK %s", major, minor,
             have_vk ? "" : " (unknown)", label);
    THIN_LOG("android window at Direct3DCreate9: %p (hwnd=%p)",
             wc3_android_window(), hle_host_hwnd());

    IDirect3D9 *d3d = NULL;
    /* DXVK reports setup failures as dxvk::DxvkError, which does not derive
     * from std::exception.  A catch-all is what lets a failed 3.1.1 attempt
     * fall back to 1.10.3 instead of terminating the process. */
    try {
        if (forced == DXVK_1_10_3)
            d3d = wc3_dxvk1_Direct3DCreate9(D3D_SDK_VERSION);
        else if (forced == DXVK_LOW_LATENCY)
            d3d = wc3_dxvkll_Direct3DCreate9(D3D_SDK_VERSION);
        else
            d3d = wc3_dxvk3_Direct3DCreate9(D3D_SDK_VERSION);
    } catch (...) {
        THIN_LOG("Direct3DCreate9 v%d threw", forced);
        d3d = NULL;
    }
    if (!d3d && forced == DXVK_3_1_1) {
        THIN_LOG("3.1.1 could not create a device; falling back to 1.10.3");
        try {
            d3d = wc3_dxvk1_Direct3DCreate9(D3D_SDK_VERSION);
        } catch (...) {
            d3d = NULL;
        }
    }
    if (!d3d) THIN_LOG("no DXVK version could create IDirect3D9");
    return d3d;
}

static uint32_t thin_device_wrapper(void)
{
    if (g_device_obj) return g_device_obj;
    if (!g_dev) return 0;
    /* Reuse the existing device record if the guest released its handle: the
     * device itself is still alive, only the 32-bit wrapper was retired. */
    for (int i = 0; i < THIN_MAX_REC; i++) {
        ThinObj *r = &g_rec[i];
        if (!(r->flags & THIN_F_USED) || r->host != g_dev) continue;
        if (r->iface != D3D9_IFACE_IDirect3DDevice9) continue;
        r->refs = 1;
        r->flags &= (uint16_t)~THIN_F_DETACHED;
        g_device_obj = r->guest;
        return r->guest;
    }
    g_device_obj = thin_wrap(g_dev, D3D9_IFACE_IDirect3DDevice9, 1);
    if (!g_device_obj) {
        /* thin_wrap(take_ref=1) released the CreateDevice reference on
         * failure.  Leaving g_dev pointing at it would hand a dangling
         * device to the next Reset/CreateDevice. */
        g_dev = NULL;
    }
    return g_device_obj;
}

/* ------------------------------------------------------------------ */
/* frame-end debug hook (WC3_CLICK_AT/K)                              */
/* ------------------------------------------------------------------ */

static void thin_after_present(void)
{
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    static int parsed;
    static long click_at[8];
    static int click_x[8], click_y[8];
    static int nclicks;
    static long key_at[8];
    static int key_vk[8];
    static int nkeys;
    static int release_click;
    static int release_key = -1;

    if (!parsed) {
        parsed = 1;
        const char *s = getenv("WC3_CLICK_AT");
        while (s && *s && nclicks < 8) {
            long f = -1;
            int x = 0, y = 0;
            if (sscanf(s, "%ld:%d,%d", &f, &x, &y) == 3 && f >= 0) {
                click_at[nclicks] = f;
                click_x[nclicks] = x;
                click_y[nclicks] = y;
                nclicks++;
            }
            s = strchr(s, '|');
            if (!s) break;
            s++;
        }
        s = getenv("WC3_KEY_AT");
        while (s && *s && nkeys < 8) {
            long f = -1;
            int vk = 0;
            if (sscanf(s, "%ld:%d", &f, &vk) == 2 && f >= 0) {
                key_at[nkeys] = f;
                key_vk[nkeys] = vk;
                nkeys++;
            }
            s = strchr(s, '|');
            if (!s) break;
            s++;
        }
    }

    if (release_click) { hle_android_mouse_button(0); release_click = 0; }
    if (release_key >= 0) { hle_android_key_event(release_key, 0); release_key = -1; }

    for (int i = 0; i < nclicks; i++) {
        if (click_at[i] != (long)g_presents) continue;
        int w = (int)(g_pp.BackBufferWidth ? g_pp.BackBufferWidth : 800);
        int h = (int)(g_pp.BackBufferHeight ? g_pp.BackBufferHeight : 600);
        if (w <= 0) w = 800;
        if (h <= 0) h = 600;
        hle_android_mouse_move((float)click_x[i] / (float)w,
                               (float)click_y[i] / (float)h);
        hle_android_mouse_button(1);
        release_click = 1;
    }
    for (int i = 0; i < nkeys; i++) {
        if (key_at[i] != (long)g_presents) continue;
        hle_android_key_event(key_vk[i], 1);
        release_key = key_vk[i];
    }
#endif
}

/* ------------------------------------------------------------------ */
/* handwritten dispatch                                               */
/* ------------------------------------------------------------------ */

static void thin_query_interface(CPU *c, ThinObj *o)
{
    uint32_t iidp = thin_arg(c, 1);
    uint32_t outp = thin_arg(c, 2);
    if (!iidp || !wc3_guest_ok_fast(iidp, 16) ||
        !outp || !wc3_guest_ok_fast(outp, 4)) {
        c->eax = D3DERR_INVALIDCALL;
        return;
    }
    const uint8_t *want = (const uint8_t *)guest_host_ptr(iidp);
    const ThinIid *hit = NULL;
    for (unsigned i = 0; i < k_thin_iid_count; i++) {
        if (memcmp(want, k_thin_iids[i].bytes, 16) == 0) {
            hit = &k_thin_iids[i];
            break;
        }
    }
    if (!hit) {
        guest_st32(outp, 0);
        c->eax = E_NOINTERFACE;
        return;
    }

    if (hit->iface == -2) {
        /* IUnknown / Resource9: same object, concrete vtable. */
        guest_st32(outp, o->guest);
        c->eax = (uint32_t)thin_obj_addref(o->guest);
        return;
    }
    if (hit->iface == -3) {
        int kind = iface_from_type(o->host);
        if (kind < 0) {
            guest_st32(outp, 0);
            c->eax = E_NOINTERFACE;
            return;
        }
        guest_set_iface(o, kind);
        guest_st32(outp, o->guest);
        c->eax = (uint32_t)thin_obj_addref(o->guest);
        return;
    }
    if (hit->iface == (int)o->iface) {
        guest_st32(outp, o->guest);
        c->eax = (uint32_t)thin_obj_addref(o->guest);
        return;
    }

    /* Ask DXVK; it is the only authority on whether the object implements the
     * interface.  The returned reference is owned by the new wrapper. */
    void *p = NULL;
    HRESULT hr = ((IUnknown *)o->host)->QueryInterface(
        *reinterpret_cast<const IID *>(want), &p);
    if (FAILED(hr) || !p) {
        guest_st32(outp, 0);
        c->eax = E_NOINTERFACE;
        return;
    }
    uint32_t g = thin_wrap(p, hit->iface, 1);
    if (!g) {
        /* thin_wrap(take_ref=1) already released the QueryInterface
         * reference on failure; releasing it here would drop DXVK's
         * reference twice and free the object under the device. */
        guest_st32(outp, 0);
        c->eax = E_OUTOFMEMORY;
        return;
    }
    guest_st32(outp, g);
    c->eax = D3D_OK;
}

static void thin_get_container(CPU *c, ThinObj *o)
{
    uint32_t iidp = thin_arg(c, 1);
    uint32_t outp = thin_arg(c, 2);
    if (!iidp || !wc3_guest_ok_fast(iidp, 16) ||
        !outp || !wc3_guest_ok_fast(outp, 4)) {
        c->eax = D3DERR_INVALIDCALL;
        return;
    }
    const uint8_t *want = (const uint8_t *)guest_host_ptr(iidp);
    int kind = -1;
    for (unsigned i = 0; i < k_thin_iid_count; i++) {
        if (memcmp(want, k_thin_iids[i].bytes, 16) == 0) {
            kind = k_thin_iids[i].iface;
            break;
        }
    }
    /* GetContainer is not QueryInterface: it returns the *parent* (the
     * texture that owns a surface, the device that owns a texture), so it has
     * to be forwarded to the native method rather than answered from the
     * registry. */
    void *p = NULL;
    HRESULT hr;
    if (o->iface == D3D9_IFACE_IDirect3DVolume9)
        hr = ((IDirect3DVolume9 *)o->host)->GetContainer(
            *reinterpret_cast<const IID *>(want), &p);
    else
        hr = ((IDirect3DSurface9 *)o->host)->GetContainer(
            *reinterpret_cast<const IID *>(want), &p);
    if (FAILED(hr) || !p) {
        guest_st32(outp, 0);
        c->eax = E_NOINTERFACE;
        return;
    }
    uint32_t g = thin_wrap(p, kind, 1);
    if (!g) {
        /* As in QueryInterface: take_ref=1 means thin_wrap owns and has
         * already released the reference on failure.  The parent was already
         * returned by the native method, so a wrapping failure is exhaustion,
         * not an absent interface. */
        guest_st32(outp, 0);
        c->eax = E_OUTOFMEMORY;
        return;
    }
    guest_st32(outp, g);
    c->eax = D3D_OK;
}


#endif /* WC3_HLE_D3D9_THIN_PRESENT_H */

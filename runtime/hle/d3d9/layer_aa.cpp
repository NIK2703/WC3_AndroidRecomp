/*
 * layer_aa.cpp - exact per-pixel mask for the 3D-layer antialiasing mode.
 *
 * The design, the measured identifiers and the exactness argument are in
 * layer_aa.h.  This file implements the two halves of the mask protocol:
 *
 *   1. a render-state takeover that keeps the alpha channel of the guest
 *      backbuffer equal to "the pixels of this image that 3D layers own"
 *      (a non-layer draw clears it, a layer draw preserves it), and
 *   2. the seed of that channel: the alpha byte of the guest's own whole-target
 *      colour Clear when it can be proven to cover the back buffer, a single
 *      fullscreen alpha-only quad (fixed-function, no shader) otherwise, and
 *      one such quad again before a layer drawn over a non-layer element (the
 *      cinematic portrait over its letterbox panel).
 *
 * The takeover is expressed as argument rewriting on the guest stack, so the
 * guest's own COM calls stay the only ones the bridge dispatches: the device
 * never sees a second translation path and no guest-visible object changes.
 * Everything the guest logically set is shadowed here and restored at Present,
 * so the next frame starts from exactly the state the guest believes it has.
 */

#include "layer_aa.h"
#include "guest_memory.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* state                                                              */
/* ------------------------------------------------------------------ */

namespace {

enum Phase {
    PH_UNKNOWN = 0,   /* no projection read yet: treat as non-layer */
    PH_LAYER   = 1,   /* perspective camera: one of the three 3D layers */
    PH_UI      = 2    /* UI / ortho / anything else: never filtered */
};

/* Everything the guest logically asked for.  These values are never what the
 * device is told while a frame is open; they are what it is told again at
 * Present, which is why the guest cannot observe the takeover. */
struct GuestState {
    int      blend;       /* D3DRS_ALPHABLENDENABLE */
    DWORD    src, dst;    /* D3DRS_SRCBLEND / DSTBLEND */
    DWORD    op;          /* D3DRS_BLENDOP (colour) */
    int      sep;         /* D3DRS_SEPARATEALPHABLENDENABLE */
    DWORD    src_a, dst_a, op_a;
    DWORD    cw;          /* D3DRS_COLORWRITEENABLE */
};

struct LayerAa {
    int      parsed;
    int      on;          /* WC3_AA_MODE names a layer mode */
    int      carrier;     /* back buffer format can carry the mask */
    int      lost;        /* carrier was (or is) unavailable: the mask protocol
                           * stays off and the present filter was switched off
                           * through wc3_aa_disable_idle(), session-wide */
    IDirect3DDevice9 *dev;
    /* Render target 0 this module wrote the mask into.  Borrowed pointer: it
     * belongs to the device and is never released here, only compared, so that
     * a copy into the back buffer (StretchRect/UpdateSurface/ColorFill) is
     * recognised as a mask write.  Refreshed on every bind, i.e. on every
     * CreateDevice and Reset. */
    IDirect3DSurface9 *rt0;
    int      w, h;

    /* The region the guest's next colour Clear will cover.  DXVK's Clear
     * touches the current viewport intersected with the scissor rect, not the
     * whole surface (third_party/dxvk/3.1.1/src/d3d9/d3d9_device.cpp), so the
     * seed can only be taken from the clear when that region covers the back
     * buffer.  Both are tracked through their own rare hooks and start at the
     * device defaults after CreateDevice/Reset. */
    D3DVIEWPORT9 vp;
    RECT     sc;
    int      scEnabled;   /* D3DRS_SCISSORTESTENABLE, as the guest set it */

    int      frame_open;
    int      marker_ok;   /* the alpha channel is 1 wherever no non-layer draw
                           * has touched it since the last whole-target Clear */
    int      cleared;     /* a colour Clear covering the whole target was seen
                           * since the last Present: the only state in which
                           * the seed is trustworthy */
    int      maskDirty;   /* a mask value has been written since the last cancel */
    int      rtTexture;   /* render target 0 is currently a texture */
    int      cancelled;   /* frame must not be filtered (partial clear) */
    int      maskLost;    /* the alpha the presented back buffer holds was
                           * written by somebody other than this module and
                           * cannot be zeroed before the swap (a copy into the
                           * back buffer while render target 0 is a texture) */
    int      trusted;     /* alpha channel belongs to this module */
    int      phase;
    int      applied;     /* PH_LAYER / PH_UI currently installed */
    int      uiDrawn;     /* a non-layer draw has run since the last seed, so
                           * the alpha under anything drawn later is already 0 */
    GuestState guest;
    int      dirty;       /* device state differs from the guest's */
};

LayerAa g;

/* D3D9 device defaults for the shadowed states. */
void guest_defaults(GuestState *s)
{
    s->blend = 0;
    s->src   = D3DBLEND_ONE;
    s->dst   = D3DBLEND_ZERO;
    s->op    = D3DBLENDOP_ADD;
    s->sep   = 0;
    s->src_a = D3DBLEND_ONE;
    s->dst_a = D3DBLEND_ZERO;
    s->op_a  = D3DBLENDOP_ADD;
    s->cw    = (DWORD)(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                       D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA);
}

void reset_frame(void)
{
    g.frame_open = 0;
    g.marker_ok  = 0;
    g.cleared    = 0;
    g.maskDirty  = 0;
    g.trusted    = 0;
    g.rtTexture  = 0;
    g.cancelled  = 0;
    g.maskLost   = 0;
    g.phase      = PH_UNKNOWN;
    g.applied    = PH_UNKNOWN;
    g.uiDrawn    = 0;
}

/* ------------------------------------------------------------------ */
/* alpha protocol                                                     */
/* ------------------------------------------------------------------ */

/* The layer mode renders into an A8R8G8B8 back buffer so the mask survives
 * DXVK's present blit (see thin_layer_aa_format() in d3d9_thin.cpp).  With the
 * guest's X8R8G8B8 format, DXVK itself substitutes ONE/ZERO for the two
 * destination-alpha colour factors, because it swizzles that format's alpha to
 * ONE (third_party/dxvk/3.1.1/src/d3d9/d3d9_device.cpp, BindBlendState: the
 * hasAlphaSwizzle branch remaps DST_ALPHA and ONE_MINUS_DST_ALPHA); with A8
 * it would use the real destination alpha, which is now the mask.  Applying
 * the same two substitutions here keeps the colour result bit-identical to
 * the X8 path.
 *
 * Nothing else is remapped, and that is deliberate:
 *   - SRCALPHA_SATURATE is min(srcA, 1 - srcA); it reads the *source* alpha,
 *     which the render target format does not touch (DXVK maps it straight to
 *     VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, d3d9_util.cpp), so it must pass
 *     through unchanged.  Remapping it to ZERO would delete the colour of any
 *     draw that uses it.
 *   - SRCALPHA, INVSRCALPHA, SRCCOLOR, INVSRCCOLOR and the BLENDFACTOR
 *     constant never read destination alpha.
 *   - Factors that do read it in the *alpha* slots are not passed through
 *     this function: takeover overwrites the alpha op with ZERO/ZERO, and
 *     restore_guest() puts the guest's raw values back. */
DWORD device_factor(DWORD f)
{
    if (f == D3DBLEND_DESTALPHA)   return D3DBLEND_ONE;
    if (f == D3DBLEND_INVDESTALPHA) return D3DBLEND_ZERO;
    return f;
}

/* Colour blend operation the device must use for this draw so that the
 * *colour* result stays exactly what the guest asked for.  When the guest has
 * blending disabled the result is the source fragment; expressing that as
 * ONE/ZERO keeps the result identical while still running the alpha blend
 * stage we need in order to own the alpha channel. */
void apply_color_op(void)
{
    if (!g.dev) return;
    if (g.guest.blend) {
        g.dev->SetRenderState(D3DRS_SRCBLEND, device_factor(g.guest.src));
        g.dev->SetRenderState(D3DRS_DESTBLEND, device_factor(g.guest.dst));
        g.dev->SetRenderState(D3DRS_BLENDOP, g.guest.op);
    } else {
        /* "Blending off" means "the fragment replaces the destination".
         * ONE/ZERO expresses that only with ADD; the guest may have left
         * SUBTRACT/REVSUBTRACT/MIN/MAX in D3DRS_BLENDOP (those states are
         * ignored while blending is off, so nothing stops it), and with
         * these factors they would no longer be a pass-through. */
        g.dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
        g.dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
        g.dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    }
}

/* Take ownership of the alpha channel for the rest of the frame.  The alpha
 * operation never depends on the fragment's own alpha:
 *   layer draws       dstA = dstA          (marker stays 1)
 *   non-layer draws   dstA = 0             (marker cleared where drawn)
 * so a fragment with any alpha value, including 0 with additive colour
 * blending, still clears the mask. */
void frame_begin(void)
{
    if (!g.dev) return;
    g.frame_open = 1;
    g.applied    = PH_UNKNOWN;
    /* `marker_ok` is not touched here: a whole-target Clear may already have
     * seeded the channel (its alpha byte), and the takeover that starts at the
     * first draw must not make the caller seed a second time. */
    g.trusted    = 1;
    g.dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
    g.dev->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
    g.dev->SetRenderState(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
    g.dev->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_ZERO);
    g.dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    /* The guest may have set its colour write mask before this frame's first
     * draw, in which case the argument rewrite below never saw it.  The alpha
     * bit has to be on from the first draw on, or a non-layer draw could leave
     * the seed untouched and be filtered. */
    g.dev->SetRenderState(D3DRS_COLORWRITEENABLE,
                          g.guest.cw | (DWORD)D3DCOLORWRITEENABLE_ALPHA);
    apply_color_op();
    g.dirty = 1;
}

/* Put the device back into the guest's logical state.  Called at Present so
 * the receiver's frame N+1 starts exactly where frame N ended. */
void restore_guest(void)
{
    if (!g.dev || !g.dirty) return;
    g.dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE,
                          g.guest.sep ? TRUE : FALSE);
    /* The three alpha states go back unconditionally, not only when separate
     * alpha blending is on: the guest may have set them while it was off (they
     * are ordinary render states, unused but stored), and the takeover forced
     * its own values into the device.  Leaving the forced values behind would
     * mean that a later SetRenderState(SEPARATEALPHABLENDENABLE, TRUE) enables
     * a blend equation whose factors are ours, not the guest's, and the
     * difference would land on the next draw outside a frame - the window
     * between Present and the next full Clear, where this module does not
     * rewrite anything. */
    g.dev->SetRenderState(D3DRS_SRCBLENDALPHA, g.guest.src_a);
    g.dev->SetRenderState(D3DRS_DESTBLENDALPHA, g.guest.dst_a);
    g.dev->SetRenderState(D3DRS_BLENDOPALPHA, g.guest.op_a);
    g.dev->SetRenderState(D3DRS_COLORWRITEENABLE, g.guest.cw);
    g.dev->SetRenderState(D3DRS_SRCBLEND, device_factor(g.guest.src));
    g.dev->SetRenderState(D3DRS_DESTBLEND, device_factor(g.guest.dst));
    g.dev->SetRenderState(D3DRS_BLENDOP, g.guest.op);
    g.dev->SetRenderState(D3DRS_ALPHABLENDENABLE, g.guest.blend ? TRUE : FALSE);
    g.dirty = 0;
}

/* ------------------------------------------------------------------ */
/* marker quad                                                        */
/* ------------------------------------------------------------------ */

/* 1 when the region the guest's next colour Clear will paint covers the whole
 * back buffer, i.e. when the alpha that clear leaves behind is a valid seed.
 *
 * DXVK computes the clear rectangle from the current viewport and then
 * intersects it with the scissor rect (third_party/dxvk/3.1.1/src/d3d9/
 * d3d9_device.cpp, Clear): a viewport that starts at 0,0 and is at least as
 * large as the target, and a scissor that does not cut into it when scissor
 * testing is enabled.  Anything else may leave rows or columns holding the
 * previous frame's alpha, which the clear did not overwrite. */
int clear_covers_target(void)
{
    if (g.w <= 0 || g.h <= 0) return 0;
    if (g.vp.X != 0 || g.vp.Y != 0) return 0;
    if ((int)g.vp.Width < g.w || (int)g.vp.Height < g.h) return 0;
    if (!g.scEnabled) return 1;
    return g.sc.left <= 0 && g.sc.top <= 0 &&
           g.sc.right >= g.w && g.sc.bottom >= g.h;
}

/* The states this quad touches, saved and restored by hand.  A D3D9 state
 * block would be the shorter route, but Capture/Apply must not be called
 * between BeginScene and EndScene and the mask is drawn exactly there.
 *
 * FILLMODE is in here because the seed has to cover every pixel: with POINT
 * or WIREFRAME left over from the guest the full-screen quad would write the
 * mask to a handful of pixels and leave the rest of the frame carrying the
 * previous frame's alpha, which is exactly what the mask must not do. */
const D3DRENDERSTATETYPE kSavedRs[] = {
    D3DRS_ALPHABLENDENABLE,
    D3DRS_ALPHATESTENABLE,
    D3DRS_ZENABLE,
    D3DRS_ZWRITEENABLE,
    D3DRS_STENCILENABLE,
    D3DRS_SCISSORTESTENABLE,
    D3DRS_CULLMODE,
    D3DRS_FILLMODE,
    D3DRS_FOGENABLE,
    D3DRS_CLIPPLANEENABLE,
    D3DRS_SRGBWRITEENABLE,
    D3DRS_DITHERENABLE,
    D3DRS_SEPARATEALPHABLENDENABLE,
    D3DRS_COLORWRITEENABLE,
    D3DRS_TEXTUREFACTOR
};
const int kSavedRsCount = (int)(sizeof(kSavedRs) / sizeof(kSavedRs[0]));

struct Saved {
    DWORD rs[kSavedRsCount];
    DWORD tss0[5];
    DWORD tss1[5];
    DWORD fvf;
    IDirect3DVertexDeclaration9 *decl;
    IDirect3DPixelShader9 *ps;
    IDirect3DVertexShader9 *vs;
    IDirect3DBaseTexture9 *tex0;
    IDirect3DVertexBuffer9 *vb0;
    UINT     vb0Offset, vb0Stride;
    D3DVIEWPORT9 vp;
};

/* RESULTARG is in here because SELECTARG1 writes to whichever register the
 * guest last chose: with RESULTARG left on D3DTA_TEMP the mask would go to a
 * temp register and the pixel that reaches the back buffer would keep a
 * current register the quad never filled, so the alpha channel would not
 * carry what the present filter reads. */
const D3DTEXTURESTAGESTATETYPE kSavedTss[] = {
    D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1,
    D3DTSS_RESULTARG
};
const int kSavedTssCount = (int)(sizeof(kSavedTss) / sizeof(kSavedTss[0]));

void save_state(Saved *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < kSavedRsCount; i++)
        g.dev->GetRenderState(kSavedRs[i], &s->rs[i]);
    for (int i = 0; i < kSavedTssCount; i++) {
        g.dev->GetTextureStageState(0, kSavedTss[i], &s->tss0[i]);
        g.dev->GetTextureStageState(1, kSavedTss[i], &s->tss1[i]);
    }
    g.dev->GetFVF(&s->fvf);
    g.dev->GetVertexDeclaration(&s->decl);
    g.dev->GetPixelShader(&s->ps);
    g.dev->GetVertexShader(&s->vs);
    g.dev->GetTexture(0, &s->tex0);
    /* DrawPrimitiveUP leaves stream 0 unbound (DXVK mirrors D3D9 there), so a
     * marker quad between two guest draws would otherwise strip the vertex
     * stream the guest had set for its own DrawPrimitive. */
    s->vb0 = NULL;
    s->vb0Offset = 0;
    s->vb0Stride = 0;
    g.dev->GetStreamSource(0, &s->vb0, &s->vb0Offset, &s->vb0Stride);
    g.dev->GetViewport(&s->vp);
}

void load_state(const Saved *s)
{
    /* A guest that uses a declaration instead of an FVF must get its
     * declaration back, not an FVF: SetFVF would otherwise leave the device
     * in the wrong vertex-input mode for every later draw. */
    if (s->decl) g.dev->SetVertexDeclaration(s->decl);
    else         g.dev->SetFVF(s->fvf);
    g.dev->SetPixelShader(s->ps);
    g.dev->SetVertexShader(s->vs);
    g.dev->SetTexture(0, s->tex0);
    g.dev->SetStreamSource(0, s->vb0, s->vb0Offset, s->vb0Stride);
    for (int i = 0; i < kSavedTssCount; i++) {
        g.dev->SetTextureStageState(0, kSavedTss[i], s->tss0[i]);
        g.dev->SetTextureStageState(1, kSavedTss[i], s->tss1[i]);
    }
    for (int i = 0; i < kSavedRsCount; i++)
        g.dev->SetRenderState(kSavedRs[i], s->rs[i]);
    g.dev->SetViewport(&s->vp);
    if (s->decl) s->decl->Release();
    if (s->ps)   s->ps->Release();
    if (s->vs)   s->vs->Release();
    if (s->tex0) s->tex0->Release();
    if (s->vb0)  s->vb0->Release();
}

/* Overwrite the alpha channel of the current render target with `alpha`
 * (1.0 seeds "only 3D layers", 0.0 cancels the mask for this frame).  RGB is
 * not written, so the frame itself is untouched. */
void marker_quad(float alpha)
{
    if (!g.dev || g.w <= 0 || g.h <= 0) return;

    struct Vertex { float x, y, z, w; };
    Vertex v[4];
    v[0].x = -0.5f;          v[0].y = -0.5f;
    v[1].x = (float)g.w - 0.5f; v[1].y = -0.5f;
    v[2].x = -0.5f;          v[2].y = (float)g.h - 0.5f;
    v[3].x = (float)g.w - 0.5f; v[3].y = (float)g.h - 0.5f;
    for (int i = 0; i < 4; i++) { v[i].z = 0.0f; v[i].w = 1.0f; }

    Saved s;
    save_state(&s);

    D3DVIEWPORT9 vp;
    vp.X = 0; vp.Y = 0;
    vp.Width = (DWORD)g.w; vp.Height = (DWORD)g.h;
    vp.MinZ = 0.0f; vp.MaxZ = 1.0f;

    g.dev->SetPixelShader(NULL);
    g.dev->SetVertexShader(NULL);
    g.dev->SetFVF(D3DFVF_XYZRHW);
    g.dev->SetTexture(0, NULL);
    g.dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    g.dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    g.dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    g.dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
    g.dev->SetTextureStageState(0, D3DTSS_RESULTARG, D3DTA_CURRENT);
    g.dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    g.dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    g.dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    g.dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    g.dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    g.dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    g.dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_DITHERENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    g.dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA);
    g.dev->SetRenderState(D3DRS_TEXTUREFACTOR,
                          alpha >= 0.5f ? 0xFF000000u : 0x00000000u);
    g.dev->SetViewport(&vp);
    g.dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vertex));

    load_state(&s);
}

/* ------------------------------------------------------------------ */
/* per-call protocol                                                  */
/* ------------------------------------------------------------------ */

/* A copy or fill into the back buffer writes its own alpha over the mask, so
 * the frame stops being trustworthy the moment one lands.  Only the render
 * target this module seeded is compared; a copy into any other surface (a
 * guest texture, the usual case for blits) is not this module's business.
 * `argn` is the 1-based guest-stack index of the destination surface. */
void surface_write(CPU *c, unsigned argn)
{
    if (!g.rt0) return;
    void *dst = thin_unwrap(thin_arg(c, argn));
    if (dst != (void *)g.rt0) return;
    /* The frame is cancelled whatever the order.  After the seed the copy puts
     * the source surface's alpha into the mask; before it, the seed would
     * paint alpha 1 over content whose layer-ness nobody knows (a blitted
     * tooltip would become a "layer" and get filtered).  An earlier condition
     * here skipped the pre-seed case, which is exactly the one where the mask
     * would be most wrong. */
    g.cancelled = 1;
    /* When render target 0 is a texture, the cancel quad in Present() must not
     * be drawn - it would land in the guest's texture - so Present() skips it
     * and there is no point left at which this module can zero the alpha it
     * is about to hand to the filter.  Record that: Present() then switches
     * the filter off instead of reading a mask that a guest blit wrote. */
    if (g.rtTexture) g.maskLost = 1;
}

void before_draw(void)
{
    /* A seed drawn while render target 0 is a guest texture would land in that
     * texture, not in the back buffer whose alpha the filter reads.  A texture
     * that took render target 0 earlier in the frame and was switched back
     * from leaves `rtTexture` clear again, and the mask the back buffer still
     * holds is resumed by this function. */
    if (!g.dev || g.rtTexture) return;
    /* Only a colour Clear makes the back buffer a known surface for the
     * seed: without one the image may already hold a drawn scene (a Present in
     * the middle of a frame, or a frame that reused the previous content), and
     * painting alpha 1 over it would mark drawn UI pixels as layer. */
    if (!g.cleared) return;
    /* Without a usable target size the seed would cover nothing and leave the
     * rest of the alpha channel as the guest's Clear wrote it; skipping the
     * seed leaves the frame unseeded, which Present() turns into a full
     * alpha=0 cancel. */
    if (g.w <= 0 || g.h <= 0) return;
    if (!g.frame_open) frame_begin();
    if (!g.marker_ok) {
        /* The backbuffer holds nothing but the clear colour until the first
         * draw of the frame, so seeding the whole target here marks exactly
         * the pixels no non-layer element has touched yet.  Reached when the
         * frame's Clear could not be proven to cover the target (a sub-rect
         * viewport, a scissor, a rect list); a Clear later in the frame
         * invalidates the seed and the next draw re-applies it. */
        marker_quad(1.0f);
        g.marker_ok = 1;
        g.maskDirty = 1;
        g.uiDrawn = 0;      /* the quad repainted every pixel as layer */
    }
    int ph = g.phase == PH_LAYER ? PH_LAYER : PH_UI;
    if (ph == PH_LAYER) {
        /* A layer phase that starts after a non-layer draw is on top of it:
         * the guest issued it later, and depth rejection writes nothing - not
         * even alpha.  The takeover alone would leave that layer unmarked,
         * because a non-layer draw has already forced the channel to 0 under
         * it, so the seed is restored for this phase.  The cinematic portrait
         * is exactly this case: the letterbox panel is a UI draw and the
         * portrait lands inside it (docs/research/
         * LAYER_AA_IDENTIFIERS_2026-12-12.md).
         *
         * The flag is consumed here rather than counted per phase: a phase
         * is exactly the interval a projection runs for, so a non-layer draw
         * can only be followed by a layer draw after the projection changed,
         * and the next non-layer draw arms it again.  One quad per run of
         * layer draws; `uiDrawn == 0` keeps the common case free, where a
         * layer opens the frame (in-game world and portrait) and already
         * carries the clear's own seed. */
        if (g.uiDrawn) {
            marker_quad(1.0f);
            g.uiDrawn = 0;
        }
    } else {
        /* Zeroed where it draws; recorded so that a layer drawn after it can
         * tell that the channel is no longer the clear's seed. */
        g.uiDrawn = 1;
    }
    if (ph != g.applied) {
        g.dev->SetRenderState(D3DRS_DESTBLENDALPHA,
                              ph == PH_LAYER ? D3DBLEND_ONE : D3DBLEND_ZERO);
        g.applied = ph;
    }
}

void state_call(CPU *c)
{
    unsigned id = thin_arg(c, 1);
    DWORD v = (DWORD)thin_arg(c, 2);
    uint32_t slot = c->esp + 4u + 2u * 4u;

    switch (id) {
    case D3DRS_ALPHABLENDENABLE:
        g.guest.blend = v ? 1 : 0;
        if (g.frame_open) {
            guest_st32(slot, (uint32_t)TRUE);
            apply_color_op();
            g.dirty = 1;
        }
        break;
    case D3DRS_SRCBLEND:
        g.guest.src = v;
        if (g.frame_open && !g.guest.blend)
            guest_st32(slot, (uint32_t)D3DBLEND_ONE);
        else
            guest_st32(slot, (uint32_t)device_factor(v));
        break;
    case D3DRS_DESTBLEND:
        g.guest.dst = v;
        if (g.frame_open && !g.guest.blend)
            guest_st32(slot, (uint32_t)D3DBLEND_ZERO);
        else
            guest_st32(slot, (uint32_t)device_factor(v));
        break;
    case D3DRS_COLORWRITEENABLE:
        g.guest.cw = v;
        if (g.frame_open)
            guest_st32(slot, v | (uint32_t)D3DCOLORWRITEENABLE_ALPHA);
        break;
    case D3DRS_BLENDOP:
        g.guest.op = v;
        /* While the guest's blending is off the draw runs as ONE/ZERO, which
         * is a pass-through for ADD only, so the device must not hold the
         * guest's op until blending is enabled again; apply_color_op()
         * re-applies the remembered op at that point. */
        if (g.frame_open && !g.guest.blend)
            guest_st32(slot, (uint32_t)D3DBLENDOP_ADD);
        break;
    case D3DRS_SEPARATEALPHABLENDENABLE:
        g.guest.sep = v ? 1 : 0;
        if (g.frame_open) guest_st32(slot, (uint32_t)TRUE);
        break;
    case D3DRS_SRCBLENDALPHA:
        g.guest.src_a = v;
        if (g.frame_open) guest_st32(slot, (uint32_t)D3DBLEND_ZERO);
        break;
    case D3DRS_DESTBLENDALPHA:
        g.guest.dst_a = v;
        if (g.frame_open)
            guest_st32(slot, (uint32_t)(g.applied == PH_LAYER ? D3DBLEND_ONE
                                                         : D3DBLEND_ZERO));
        break;
    case D3DRS_BLENDOPALPHA:
        g.guest.op_a = v;
        if (g.frame_open) guest_st32(slot, (uint32_t)D3DBLENDOP_ADD);
        break;
    case D3DRS_SCISSORTESTENABLE:
        /* Not rewritten: tracked only so a Clear can be compared against the
         * region it really paints (clear_covers_target).  The marker quad
         * saves and restores this state through its own calls, which never
         * reach this hook, so the shadow always holds the guest's value. */
        g.scEnabled = v ? 1 : 0;
        break;
    default:
        break;
    }
}

/* Answer a GetRenderState for a state the takeover rewrites, from the guest
 * shadow.  Returns 1 when the call was answered (the bridge must not dispatch
 * it).  The device holds substituted values for some of these states - DESTALPHA
 * becomes ONE even outside a frame, and inside one the alpha state is ours - so
 * reading them back would hand the guest our values instead of its own. */
int shadow_get(CPU *c)
{
    uint32_t arg = thin_arg(c, 2);
    if (!arg) return 0;                      /* let the device reject it */
    /* The generated thunk validates one byte for a DWORD out parameter; this
     * write is four, so it checks all four before touching it. */
    uintptr_t out = thin_gptr(c, 2, sizeof(DWORD));
    if (!out) return 0;                      /* same error the device gives */

    DWORD v;
    switch (thin_arg(c, 1)) {
    case D3DRS_ALPHABLENDENABLE:         v = g.guest.blend ? TRUE : FALSE; break;
    case D3DRS_SRCBLEND:                 v = g.guest.src;   break;
    case D3DRS_DESTBLEND:                v = g.guest.dst;   break;
    case D3DRS_BLENDOP:                  v = g.guest.op;    break;
    case D3DRS_SEPARATEALPHABLENDENABLE: v = g.guest.sep ? TRUE : FALSE; break;
    case D3DRS_SRCBLENDALPHA:            v = g.guest.src_a; break;
    case D3DRS_DESTBLENDALPHA:           v = g.guest.dst_a; break;
    case D3DRS_BLENDOPALPHA:             v = g.guest.op_a;  break;
    case D3DRS_COLORWRITEENABLE:         v = g.guest.cw;    break;
    default:
        return 0;                            /* not ours: the device answers */
    }
    *(DWORD *)(void *)out = v;
    return 1;
}

/* The viewport and the scissor rect decide how much of the target a Clear
 * paints (clear_covers_target).  Both are rare calls and neither is rewritten,
 * so tracking them costs a struct copy.  An unreadable or empty argument is
 * stored as "covers nothing", which only ever costs the frame the free seed -
 * the explicit quad takes over. */
void viewport_call(CPU *c)
{
    uint32_t p = thin_arg(c, 1);
    if (!p || !wc3_guest_ok_fast(p, sizeof(D3DVIEWPORT9))) {
        g.vp.X = 1;                 /* never 0,0: cannot pass the coverage test */
        g.vp.Y = 0;
        g.vp.Width = 0;
        g.vp.Height = 0;
        return;
    }
    g.vp.X      = guest_ld32(p + 0x00u);
    g.vp.Y      = guest_ld32(p + 0x04u);
    g.vp.Width  = guest_ld32(p + 0x08u);
    g.vp.Height = guest_ld32(p + 0x0cu);
    g.vp.MinZ   = 0.0f;
    g.vp.MaxZ   = 1.0f;
}

void scissor_call(CPU *c)
{
    uint32_t p = thin_arg(c, 1);
    if (!p || !wc3_guest_ok_fast(p, sizeof(RECT))) {
        g.sc.left = g.sc.top = 1;   /* empty rect: covers nothing */
        g.sc.right = g.sc.bottom = 0;
        return;
    }
    g.sc.left   = (LONG)guest_ld32(p + 0x00u);
    g.sc.top    = (LONG)guest_ld32(p + 0x04u);
    g.sc.right  = (LONG)guest_ld32(p + 0x08u);
    g.sc.bottom = (LONG)guest_ld32(p + 0x0cu);
}

/* Projection phase from m[3][2] of the matrix the guest just bound. */
void projection_call(CPU *c)
{
    if (thin_arg(c, 1) != (unsigned)D3DTS_PROJECTION) return;
    uint32_t p = thin_arg(c, 2);
    if (!p || !wc3_guest_ok_fast(p, sizeof(D3DMATRIX))) {
        g.phase = PH_UNKNOWN;
        return;
    }
    uint32_t bits = guest_ld32(p + 0x38u);   /* D3DMATRIX::m[3][2] */
    float m32;
    memcpy(&m32, &bits, sizeof m32);
    /* Measured: perspective cameras are < 0, the UI is +0.5, ortho is 0.
     * Ortho and an unreadable matrix are deliberately not "layer": the cost
     * of a wrong "layer" answer is a halo, the cost of a wrong "UI" answer is
     * no AA on that draw. */
    g.phase = (m32 < -1e-6f) ? PH_LAYER : PH_UI;
}

} /* namespace */

/* ------------------------------------------------------------------ */
/* public entry points                                                */
/* ------------------------------------------------------------------ */

extern "C" int layer_aa_mode_wanted(void)
{
    if (!g.parsed) {
        const char *m = getenv("WC3_AA_MODE");
        g.on = m && (strcmp(m, "layer-fxaa") == 0 ||
                     strcmp(m, "layer-smaa") == 0);
        g.parsed = 1;
        guest_defaults(&g.guest);
        reset_frame();
    }
    return g.on;
}

extern "C" int layer_aa_enabled(void)
{
    return layer_aa_mode_wanted() && g.carrier && !g.lost;
}

/* The present-side post-process lives in runtime/gfx/android and is built into
 * the same library, but the D3D9 objects must link on their own too (the
 * headless verification target uses them without the Android present pass).
 * A weak reference keeps that possible; when it resolves, the bridge can stop
 * a filter whose mask can no longer travel.  This entry point is the one the
 * present module documents as safe between frames. */
extern "C" void wc3_aa_disable_idle(void) __attribute__((weak));
/* Same gate without the device wait: used from inside a frame, where waiting
 * for idle could block behind the frame being built. */
extern "C" void wc3_aa_disable(void) __attribute__((weak));
/* Tells the present module whether a mask is being written right now.  It is
 * the positive half of the contract: `wc3_aa_disable*()` stops the filter, and
 * this keeps it stopped even if that module's own latch is cleared by a device
 * recreation or by the game being started again inside one process.  Without
 * it, a filter running over an unwritten mask would read the guest's Clear
 * alpha (usually 1) as "every pixel is a 3D layer" and touch the whole screen,
 * UI included. */
extern "C" void wc3_aa_note_mask_armed(int armed) __attribute__((weak));

static void note_armed(int armed)
{
    if (wc3_aa_note_mask_armed) wc3_aa_note_mask_armed(armed);
}

/* Stop the mask protocol for the rest of the session.  Every caller is a state
 * in which no mask can be proven any more (a read of the presented image, a
 * second swap chain, a state block that rewrote the render state under the
 * takeover, render target 1..3 bound), and a filter running over a frame whose
 * alpha nobody maintains would smooth whatever that channel happens to hold -
 * on an opaque image the whole screen, UI included.
 *
 * `restore` returns the guest's render state first.  It is off for the state
 * block, where the applied block is the authority and writing the shadow back
 * would overwrite exactly the state the guest just restored. */
static void disarm_session(int restore)
{
    if (restore) restore_guest();
    g.frame_open = 0;
    g.lost = 1;
    note_armed(0);
    if (wc3_aa_disable) wc3_aa_disable();
    reset_frame();
}

extern "C" void layer_aa_note_backbuffer(int alphaCarrier)
{
    alphaCarrier = alphaCarrier ? 1 : 0;
    int wanted = layer_aa_mode_wanted();

    if (!alphaCarrier && wanted && !g.lost) {
        /* The mask lives in the alpha channel of the presented frame.  A back
         * buffer format without a usable alpha channel makes the filter read a
         * constant instead: DXVK maps the alpha of X1R5G5B5 (and its 16-bit
         * relatives) to ONE, so every pixel would look like a 3D layer and the
         * whole screen, UI included, would be filtered.  Starving the bridge of
         * a mask is not enough - the filter itself has to stop. */
        g.lost = 1;
        note_armed(0);
        if (wc3_aa_disable_idle) wc3_aa_disable_idle();
    } else if (wanted && g.lost) {
        /* `lost` is a latch for the life of this loaded module, but the present
         * module's own latch is cleared when its device is recreated or when
         * the game is started again in the same process.  This function runs on
         * every CreateDevice/Reset, so re-asserting the disarm here keeps the
         * two in step; the arm flag below is the per-frame guarantee, this is
         * what also frees what the filter had prepared. */
        note_armed(0);
        if (wc3_aa_disable_idle) wc3_aa_disable_idle();
    }

    if (g.carrier == alphaCarrier) return;

    g.carrier = alphaCarrier;
    if (!alphaCarrier) {
        /* Hand the device back before dropping the protocol: argument rewriting
         * stops here, so the guest's own calls must be the only thing it sees
         * from now on.  In practice this runs at device creation, where no
         * frame is open. */
        if (g.frame_open) {
            restore_guest();
            g.frame_open = 0;
        }
        reset_frame();
    }
}

extern "C" void layer_aa_bind_device(IDirect3DDevice9 *dev, int width,
                                     int height)
{
    g.dev = dev;
    g.rt0 = NULL;
    if (dev) {
        IDirect3DSurface9 *rt = NULL;
        if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt) {
            /* The seed quad covers the render target this module writes into,
             * so its real description wins over the requested size: a
             * windowed CreateDevice may pass 0 and mean "client area". */
            D3DSURFACE_DESC d;
            if (SUCCEEDED(rt->GetDesc(&d)) && d.Width && d.Height) {
                width  = (int)d.Width;
                height = (int)d.Height;
            }
            g.rt0 = rt;         /* borrowed: released immediately below */
            rt->Release();
        }
    }
    g.w = width;
    g.h = height;
    /* D3D9 defaults for the two regions a Clear is bounded by: the viewport
     * covers the whole target and scissor testing is off. */
    g.vp.X = 0;
    g.vp.Y = 0;
    g.vp.Width = (DWORD)(width > 0 ? width : 0);
    g.vp.Height = (DWORD)(height > 0 ? height : 0);
    g.vp.MinZ = 0.0f;
    g.vp.MaxZ = 1.0f;
    g.sc.left = 0;
    g.sc.top = 0;
    g.sc.right = (LONG)width;
    g.sc.bottom = (LONG)height;
    g.scEnabled = 0;
    g.dirty = 0;
    guest_defaults(&g.guest);
    reset_frame();
    /* From here on the mask is written into this device's back buffer, so the
     * present filter may test it.  `layer_aa_enabled()` covers the carrier and
     * the lost latch; g.dev covers a bind without a device.
     *
     * A device with no measurable render target is not armed.  Without a size
     * marker_quad() returns before touching anything, so neither the seed nor
     * the cancel quad can be drawn and no mask can ever be produced on this
     * device; what the filter would read is the alpha the guest's Clear left
     * behind, and a clear colour with alpha 1 marks the whole screen - UI
     * included - as a layer.  surface_read() already treats this state as the
     * end of the session for the same reason; arming has to agree with it.
     * Arming is re-derived on every bind, so a device created with a real
     * render target after this is armed normally.
     *
     * The back buffer has to be recognisable for a second reason: every copy
     * path decides "this writes the mask" by comparing the surface with g.rt0.
     * Without g.rt0 a guest blit into the back buffer is indistinguishable
     * from a blit into one of its own textures, so the module cannot cancel
     * the frame and the filter would read whatever alpha the copy left.  A
     * caller that passes the size does not supply that knowledge. */
    note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0 && g.rt0);
}

extern "C" void layer_aa_drop_device(void)
{
    /* Give the device back the guest's own render state before this module
     * forgets it.  A Reset overwrites every state anyway, so this costs
     * nothing on the paths that reset; the path that needs it is a *failed*
     * Reset, which the guest is allowed to recover from on the same device.
     * Without the restore that device would keep our blend equation
     * (SRCBLEND/DESTBLEND ONE, ALPHABLENDENABLE, alpha-only colour writes)
     * while nothing rewrites or restores it any more, and every later draw
     * outside a frame would composite differently from AA=off. */
    restore_guest();
    g.dev = NULL;
    g.rt0 = NULL;
    g.w = g.h = 0;
    g.dirty = 0;
    reset_frame();
    /* No device, no mask: the filter must not read the frame's alpha. */
    note_armed(0);
}

/* The other direction: a copy or a read that takes the frame *out* of the back
 * buffer.  Everything above assumes the alpha channel is dead state for the
 * guest, and it is - but only as long as nobody asks for it.  Under the
 * X8R8G8B8 format the guest itself asked for, every one of these calls hands
 * the guest alpha 1 for every pixel, and the guest is free to keep that alpha
 * and blend with it later.  Our mask would travel instead, so the alpha has to
 * be the X8 alpha before the call: painting 1 over the whole target makes the
 * copy identical to what the X8 device would have produced.  The frame is
 * cancelled because the seed also marks every already-drawn UI pixel as layer,
 * and the present filter must not read that.  `argn` is the 1-based
 * guest-stack index of the source surface.  The mirror image of
 * surface_write() above. */
void surface_read(CPU *c, unsigned argn)
{
    if (!g.rt0 || !g.dev) return;
    void *src = thin_unwrap(thin_arg(c, argn));
    if (src != (void *)g.rt0) return;
    /* Two states leave no way to paint the X8 alpha before the copy: render
     * target 0 already belongs to a guest texture (the quad would land in it),
     * and an unknown or empty target size (the quad would cover nothing).  In
     * each of them the copy is already leaving with whatever the mask protocol
     * left in the channel - 0 where an X8 device would have handed the guest 1
     * - and nothing drawn here can repair it.  Stop writing masks for this
     * session instead of leaving values in a channel the guest now reads.
     *
     * `rtTexture` also implies the SetRenderTarget branch already returned the
     * guest's render state and closed the frame, so the disarm drops
     * bookkeeping only and leaves nothing of ours in the device. */
    if (g.rtTexture || g.w <= 0 || g.h <= 0) {
        disarm_session(1);
        return;
    }
    marker_quad(1.0f);
    g.cancelled = 1;
    g.maskDirty = 0;
    g.trusted = 0;
}

extern "C" int layer_aa_call(CPU *c, unsigned key)
{
    if (!layer_aa_enabled() || !g.dev) return 0;

    switch (key) {
    case 0x012c: /* SetTransform */
        projection_call(c);
        break;
    case 0x012f: /* SetViewport */
        viewport_call(c);
        break;
    case 0x014b: /* SetScissorRect */
        scissor_call(c);
        break;
    case 0x012b: { /* Clear(count, rects, flags, color, z, stencil) */
        /* Only a colour clear rewrites the alpha channel.  A depth- or
         * stencil-only Clear leaves the mask intact, and re-seeding after one
         * would mark every already-drawn non-layer pixel as layer. */
        if (!(thin_arg(c, 3) & D3DCLEAR_TARGET)) break;
        /* Clearing a guest texture as render target 0 does not touch the back
         * buffer, so the mask it holds stays valid across the interval. */
        if (g.rtTexture) break;
        /* DXVK treats Count == 0 and a NULL rect list alike: clear the whole
         * viewport region.  A real rect list may cover less; a partial colour
         * clear leaves part of the alpha channel outside our control, so that
         * frame is cancelled rather than guessed. */
        if (thin_arg(c, 1) && thin_arg(c, 2)) {
            g.cancelled = 1;
            g.cleared = 0;
            break;
        }
        g.cleared = 1;
        if (!clear_covers_target()) {
            /* The clear painted only the current viewport region (DXVK clears
             * viewport ∩ scissor), so the alpha it left outside that region is
             * the previous frame's.  The frame keeps the explicit whole-target
             * quad, which is what every frame did before the clear itself could
             * seed; the quad normalises the channel the clear did not touch. */
            g.marker_ok = 0;
            break;
        }
        /* The clear replaced every pixel of the back buffer, so it already
         * wrote "1" wherever it painted - provided the guest's clear colour
         * carries an opaque alpha, which is the only part of the argument this
         * rewrites.  RGB is untouched and not a single device call is issued:
         * the seed is the guest's own clear. */
        {
            uint32_t slot = c->esp + 4u + 4u * 4u;   /* arg 4: Color */
            guest_st32(slot, (guest_ld32(slot) & 0x00FFFFFFu) | 0xFF000000u);
        }
        g.cancelled = 0;
        g.maskLost = 0;
        g.marker_ok = 1;
        g.maskDirty = 1;
        g.trusted = 1;
        /* The clear repainted every pixel, so nothing but the clear colour is
         * on the target any more: a layer phase after it needs no re-seed. */
        g.uiDrawn = 0;
        break;
    }
    case 0x0125: { /* SetRenderTarget(index, surface) */
        /* Render target 0 is the one the mask lives on.  A D3D9 blend equation
         * is per device and the clear colour goes to every bound target, so
         * with render target 1..3 in use the takeover would reach the guest's
         * own textures and the seed would rewrite their alpha.  Nothing about
         * the mask can stay exact there: stop the session (never happens in a
         * 1.27 frame, which binds a single target, but the cost of guessing
         * wrong is corrupted guest textures). */
        if (thin_arg(c, 1) != 0) {
            if (thin_unwrap(thin_arg(c, 2))) disarm_session(1);
            break;
        }
        void *surf = thin_unwrap(thin_arg(c, 2));
        /* A NULL render target is not a switch: DXVK rejects
         * SetRenderTarget(0, NULL) with D3DERR_INVALIDCALL and keeps the
         * current target bound (d3d9_device.cpp), and a handle the bridge
         * cannot unwrap reaches it as NULL.  Recording "the back buffer is
         * bound again" here would let the next draw seed alpha into whatever
         * is really bound - the guest's texture - which is the corruption
         * AA-11 exists to prevent. */
        if (!surf) break;
        if (surf == (void *)g.rt0) {
            /* Back to the back buffer.  Its alpha is still this frame's mask:
             * nothing but this module writes that channel while render target 0
             * is a texture, and every copy into it is tracked by
             * surface_write().  A copy did land there if `maskLost` is set, and
             * now that the quad lands in the right image again it can be
             * zeroed; the frame stays cancelled either way. */
            g.rtTexture = 0;
            if (g.maskLost) {
                marker_quad(0.0f);
                g.maskLost = 0;
                g.maskDirty = 0;
                g.trusted = 0;
            }
            break;
        }
        /* A texture took render target 0.  Stop writing the mask - the seed and
         * the takeover would land in the guest's texture - but keep the back
         * buffer's mask for the switch back.  No cancel quad is needed: the
         * image that gets presented is still the back buffer, and its alpha is
         * untouched until something tracked writes it.  Present() only has to
         * skip its own quad while a texture is bound here. */
        if (g.frame_open) {
            restore_guest();
            g.frame_open = 0;
        }
        g.rtTexture = 1;
        break;
    }
    case 0x011e: /* UpdateSurface(src, pSrcRect, dst, pDstPoint) */
    case 0x0122: /* StretchRect(src, pSrcRect, dst, pDstRect, filter) */
        /* Both directions: either end can be the back buffer.  For
         * UpdateSurface only the destination can be - DXVK requires the source
         * to be D3DPOOL_SYSTEMMEM (d3d9_device.cpp, UpdateSurface) - but the
         * pair is checked the same way so the two surfaces are always handled
         * as a source and a destination whatever the method. */
        surface_write(c, 3);
        surface_read(c, 1);
        break;
    case 0x0120: /* GetRenderTargetData(rt, dst) */
        /* Only the source is checked, and that is not an oversight: DXVK
         * requires the destination to be D3DPOOL_SYSTEMMEM, never the
         * D3DPOOL_DEFAULT back buffer, and returns D3DERR_INVALIDCALL
         * otherwise (d3d9_device.cpp, GetRenderTargetData).  A guest that
         * passes the same surface twice gets D3D_OK there without a copy, and
         * the read path below then cancels the frame - the safe direction. */
        surface_read(c, 1);
        break;
    case 0x0121: /* GetFrontBufferData(swapchain, dst) */
        /* The presented image is the back buffer, whose alpha is this module's
         * mask - and even an all-zero mask is not the 1 that an X8R8G8B8
         * device would report for every pixel.  Unlike the back buffer, the
         * front image is not something a quad here can repaint before the
         * copy (it is DXVK's swap-chain image), so the mode stops instead of
         * handing the guest an alpha it would never have seen. */
        disarm_session(1);
        break;
    case 0x0123: /* ColorFill(surface, pRect, color) */
        surface_write(c, 1);
        break;
    case 0x0139: /* SetRenderState */
        state_call(c);
        break;
    case 0x013a: /* GetRenderState */
        if (shadow_get(c)) {
            c->eax = D3D_OK;
            return 1;
        }
        break;
    case 0x0151: /* DrawPrimitive */
    case 0x0152: /* DrawIndexedPrimitive */
    case 0x0153: /* DrawPrimitiveUP */
    case 0x0154: /* DrawIndexedPrimitiveUP */
        before_draw();
        break;
    case 0x0205: /* IDirect3DStateBlock9::Apply */
        /* A state block rewrites device state without a single SetRenderState
         * call, so every shadow this protocol rewrites from would be stale
         * from here on, and the alpha writes that carry the mask would follow
         * the wrong blend state.  Re-reading the state cannot repair it
         * either: the block may have been captured while the takeover was
         * active, so what it restores is our values, not the guest's.  The
         * protocol and the filter therefore stop for this session, and the
         * guest's own Apply reaches a device nobody is rewriting.  No state
         * restore: the applied block is the authority from here on. */
        disarm_session(0);
        break;
    case 0x010d: /* CreateAdditionalSwapChain */
        /* The mask lives in the back buffer of the *implicit* swap chain, and
         * the present pass filters that chain's image.  An additional chain
         * gets back buffers of its own (created from the guest's own present
         * parameters, so no mask carrier) and images of its own; from here on
         * neither "the presented image carries the mask" nor "the filter sees
         * the frame the guest drew" can be proven, and a full-screen filter
         * over an image without a mask is exactly the halo this design
         * forbids.  The guest still gets its chain - the call is dispatched
         * normally - but the mode stops for the session. */
        disarm_session(1);
        break;
    case 0x0111: /* Present */
    case 0x0303: /* IDirect3DSwapChain9::Present */
        /* The presented image is the back buffer, and its alpha channel is the
         * mask, so it has to be known-good before the swap: opened by this
         * module in *this* frame (which is what makes it cleared and seeded),
         * never rendered into a texture, never partly re-cleared and never
         * written by a surface copy.  `maskDirty`/`trusted` alone are not
         * enough: they survive Present, so a frame that draws without a full
         * colour Clear - one the module never opened, because before_draw()
         * refuses to seed over unknown content - would present the previous
         * frame's mask over new pixels, and a UI element that appeared since
         * then would sit on a "layer" pixel and be filtered.  Everything else,
         * including a frame with no draw at all, where the alpha channel still
         * holds whatever the guest's Clear put there (a Clear colour with
         * alpha 1 would otherwise mark the whole screen as a layer), gets an
         * alpha-only quad that zeroes the mask, so the filter touches nothing.
         * When render target 0 is still a guest texture at present time, the
         * quad is skipped - it would land in the guest's texture - and the
         * back buffer keeps whatever mask it had when the texture took over.
         * It is a valid mask for the image that gets presented, because the
         * whole interval in between is tracked: no draw seeds then, and every
         * copy into the back buffer cancels the frame.  The one thing that can
         * put alpha there after that cannot be undone here - the quad cannot
         * follow into the texture - and the filter is switched off instead. */
        if (!g.rtTexture &&
            !(g.frame_open && g.maskDirty && g.trusted && !g.cancelled)) {
            marker_quad(0.0f);
            g.maskDirty = 0;
            g.maskLost = 0;
        } else if (g.rtTexture && g.maskLost) {
            /* A guest copy wrote the back buffer's alpha while render target 0
             * was a texture.  The quad cannot follow: it would land in the
             * guest's texture, and the presented image keeps the alpha the copy
             * put there.  Nothing this module can draw now makes the mask
             * provable, so the filter goes off rather than smooth whatever
             * those alpha values happen to be - on a blitted, opaque image that
             * is the whole screen, UI included. */
            disarm_session(1);
        }
        g.cancelled = 0;
        g.cleared = 0;
        g.maskDirty = 0;
        g.trusted = 0;
        if (g.frame_open) {
            restore_guest();
            g.frame_open = 0;
        }
        g.marker_ok = 0;
        break;
    default:
        break;
    }
    return 0;
}

/*
 * layer_aa.h - antialiasing restricted to the three 3D layers.
 *
 * The filter itself is the project's existing present-time FXAA/SMAA pass
 * (runtime/gfx/android/present_aa.cpp, runtime/gfx/android/shaders/aa_*.frag).
 * Nothing here duplicates or replaces that algorithm; this module only builds
 * the per-pixel mask that tells the filter which pixels belong to the 3D
 * layers, and which belong to the 2D UI.
 *
 * Why a mask and not a boundary pass: the post-process runs on the finished
 * frame at Vulkan present time, after the guest's UI draws have already been
 * recorded.  A rect, a depth test or an FVF test cannot separate the layers
 * (WC3 draws the UI as 3D geometry with its own projection), so the only exact
 * discriminator is the one the guest's own draws provide: the projection
 * matrix column m[3][2] (D3DMATRIX offset 0x38).  Measured values are < 0 for
 * the three layers, +0.5 for the UI and exactly 0 for ortho/effect passes
 * (docs/research/LAYER_AA_IDENTIFIERS_2026-12-12.md).
 *
 * The mask lives in the alpha channel of the guest backbuffer, which is dead
 * state for the guest: X8R8G8B8 gives it no alpha to read, and the two paths
 * that would hand that channel back - a copy out of the back buffer and a
 * front-buffer read - either restore the X8 value first or stop the mode (see
 * surface_read() and the GetFrontBufferData case in layer_aa.cpp).  Per frame:
 *
 *   whole-target colour Clear alpha = 1 through the clear itself (no draw)
 *   first draw (if the clear could not seed)  alpha = 1 over the backbuffer
 *   layer draw (m32 < 0)       alpha preserved
 *   non-layer draw             alpha forced to 0 where the draw rasterises
 *   layer draw after a non-layer draw  alpha = 1 over the backbuffer once,
 *                              before that draw
 *
 * The alpha channel therefore ends the frame as "1 = only 3D layers touched
 * this pixel, 0 = a non-layer element touched it" - or, for a layer drawn
 * after a non-layer element, as "1 = 3D layers are on top here".  The last
 * clause exists because the guest composites the cinematic portrait into the
 * letterbox panel: the panel is a UI draw and the portrait lands inside it, so
 * the preserved-alpha rule alone would leave the portrait unmarked (measured
 * 1905/1905 cinematic frames, docs/research/
 * LAYER_AA_IDENTIFIERS_2026-12-12.md).  The present filter keeps
 * its existing algorithm and only adds a mask test: it filters a pixel when
 * its 3x3 kernel is entirely 1, and returns the unfiltered centre otherwise.
 * That is why a halo can never reach a non-layer element: FXAA leaves a pixel
 * whose 3x3 kernel contains a non-layer fragment untouched, the output tap of
 * both filters is bounded by one source texel (ApplyFXAA offsets uv by
 * pixelStep * finalBlend with finalBlend <= 1 and pixelStep = one texel - a tap
 * of exactly one texel lands on the neighbour's centre; SMAA's blending offset
 * is a normalised area, so also <= one texel), and the edge-length search
 * inside the filters reads further (up to ~20 texels) only to decide the blend
 * *amount*, never the colour.  SMAA also blends a pixel whose own edge was
 * suppressed when an adjacent clean pixel points at it, but that neighbour's
 * kernel contains the pixel, so both are layer pixels and only layer colour
 * moves.  Neither filter ever writes a non-layer pixel, and no non-layer
 * colour ever enters one.
 *
 * Why the back buffer is A8R8G8B8 in this mode: DXVK maps X8R8G8B8 to alpha =
 * ONE for every view (d3d9_format.cpp), and its present blit samples the back
 * buffer through such a view - the mask would arrive at the present pass as a
 * constant 1 and the filter would touch the whole frame.  A8R8G8B8 maps to an
 * identity alpha channel, so the blit carries the mask into the swap-chain
 * image the present pass reads.  The guest never sees the difference: its
 * present parameters are kept (GetPresentParameters returns the guest's copy)
 * and destination-alpha blend factors, which DXVK normalises to ONE/ZERO for
 * X8 targets, are normalised by device_factor() here, so the colour result is
 * the X8 result.  d3d9_thin.cpp applies the substitution; see
 * thin_layer_aa_format().
 *
 * Failure always degrades to less AA, never to a halo:
 *   - no usable projection matrix           -> draw treated as non-layer
 *   - guest renders into a texture this frame -> the protocol is suspended for
 *                                              that interval: no seed, no
 *                                              takeover and no quad goes into
 *                                              the guest's texture, while the
 *                                              back buffer keeps the mask it
 *                                              already has.  Rendering back
 *                                              into the back buffer resumes the
 *                                              protocol if that mask is intact
 *                                              (see the SetRenderTarget case)
 *   - a surface write targets the back buffer -> whole-frame mask cleared
 *     (or, when render target 0 is a texture at that moment, the alpha cannot
 *     be zeroed before the swap and AA is switched off for the session)
 *   - render target 1..3 is bound (MRT)     -> AA switched off for the session:
 *     a D3D9 blend equation is per device, so the alpha takeover would also
 *     reach the guest's textures, and the Clear that seeds RT 0 writes the same
 *     colour into all of them
 *   - SetRenderTarget(0, NULL) is not a switch -> DXVK keeps the target that
 *     is bound, so the seed stays refused instead of being drawn into the
 *     guest's texture
 *   - the guest copies the frame *out* of the back buffer -> alpha 1 (the X8
 *     value) is painted before the copy and the frame is cancelled; when
 *     render target 0 is a texture at that moment (or the target size is
 *     unknown) the copy cannot be corrected, so AA is switched off for the
 *     session
 *   - the guest reads the front buffer -> AA switched off for the session:
 *     the presented image carries the mask, and that image cannot be
 *     repainted before the copy
 *   - the guest creates an additional swap chain -> AA switched off for the
 *     session: the mask exists only in the implicit chain's back buffer, and a
 *     second chain has back buffers and images of its own, so neither "the
 *     presented image carries the mask" nor "the filter sees this frame" can be
 *     proven any more
 *   - no full colour Clear since the last present, so the frame was never
 *     opened and never seeded          -> whole-frame mask cleared at present
 *     (the previous frame's mask is not reused on new pixels)
 *   - Clear after the marker                -> marker re-applied at next draw,
 *     or seeded through the clear itself when the clear covers the whole
 *     target (see below)
 *   - guest leaves an exotic rasteriser or texture-stage state -> the marker
 *     and cancel quads save it and force FILLMODE to SOLID and RESULTARG to
 *     CURRENT before drawing, so a point/wireframe fill mode or a guest that
 *     redirected the stage output cannot leave the seed half-written
 *   - back buffer format cannot carry alpha -> layer mode off entirely
 *   - the device cannot be measured: no GetRenderTarget, no back buffer
 *     pointer, or no extent                  -> the filter is not armed, so it
 *     never reads a mask this module cannot write or recognise; the protocol
 *     then calls marker_quad(), which returns without touching anything
 *     (marker_quad needs the extent) and refuses to seed, so the frame keeps
 *     the alpha the guest's Clear left and nothing is filtered
 *   - mode off / device lost                -> filter untouched, exact path
 *
 * Why the Clear seeds instead of a quad: a colour Clear already writes every
 * pixel of the region it covers, so the alpha channel is already "every pixel
 * is a layer" when the guest clears with an opaque alpha - and the one thing
 * this module has to change is the alpha byte of the argument.  The seed quad
 * stays for the case where the clear cannot be proven to cover the whole
 * target.  DXVK's Clear covers the *current viewport* intersected with the
 * scissor (third_party/dxvk/3.1.1/src/d3d9/d3d9_device.cpp), not the whole
 * surface, so the viewport and the scissor rect are tracked here (two rare
 * device calls) and the rewrite only happens when that region covers the back
 * buffer.  An unprovable clear falls back to the explicit full-target quad,
 * which is what the protocol did for every frame before.
 *
 * The filter modes are WC3_AA_MODE=layer-fxaa and WC3_AA_MODE=layer-smaa.
 * WC3_AA_MODE=off keeps the bit-identical no-AA path: this module does not
 * issue a single device call in that case.
 */

#ifndef WC3_HLE_D3D9_LAYER_AA_H
#define WC3_HLE_D3D9_LAYER_AA_H

#include "d3d9_thin.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 when WC3_AA_MODE selects one of the layer modes.  The value is latched on
 * first use; the environment is set by the launcher before the guest runs.
 * This answers the mode question only - it says nothing about the back buffer,
 * which is why the presentation-parameter rewrite uses it. */
int layer_aa_mode_wanted(void);

/* 1 when the mode is selected *and* the back buffer can carry the mask.
 * Every hook tests this; a missing carrier therefore costs not a single device
 * call and the frame stays bit-identical to AA=off. */
int layer_aa_enabled(void);

/* Record whether the back buffer format carries alpha across DXVK's present
 * blit.  Called from the one place that rewrites the presentation parameters,
 * before the device exists.  Without a carrier the layer mode turns itself
 * off: a mask that arrives at the filter as a constant 1 would antialias the
 * whole frame, UI included, which is exactly the halo this design forbids.
 *
 * This is also where the *present-side filter* is disarmed.  Turning off only
 * the mask writer would leave FXAA/SMAA running with a mask that reads as 1
 * everywhere (DXVK maps the alpha of X1R5G5B5 and friends to ONE), i.e. a
 * full-screen filter over the UI - the same halo by another route.  The call
 * goes through a weak `wc3_aa_disable_idle()`, so the D3D9 objects still link
 * without the Android present pass.  The state is session-wide: a later
 * carrier cannot resurrect a filter that was switched off.  While the carrier
 * is lost, every subsequent call re-asserts the disarm (this runs on each
 * CreateDevice/Reset), so a present module that came back - a new game start
 * in the same process clears its own latch - is switched off again. */
void layer_aa_note_backbuffer(int alphaCarrier);

/* Attach the device the mask is written with.  Called on every successful
 * CreateDevice and Reset.  Also resets the per-frame state and tells the
 * present module that a mask is now being written
 * (`wc3_aa_note_mask_armed`).  That flag is the positive half of the
 * contract: the filter tests the alpha mask only while this module says it is
 * writing one, so a frame whose mask nobody wrote can never be filtered -
 * the guest's Clear alpha would otherwise read as "every pixel is a layer"
 * and the whole screen, UI included, would be smoothed.  Reaching the present
 * pass also goes through a weak symbol; when it does not resolve, AA stays
 * off rather than unsafe. */
void layer_aa_bind_device(IDirect3DDevice9 *dev, int width, int height);

/* Forget the device.  Called before Reset and before the device is released:
 * a stale pointer must never reach the hook below.  Returns the guest's render
 * state to the device first (a failed Reset can leave the guest running on it,
 * and our blend equation must not stay behind), then disarms the present
 * filter for the window in which no mask is being written. */
void layer_aa_drop_device(void);

/* Per-call hook, called from thin_entry() for every forwarded device method
 * before the bridge dispatches it.  Rewrites guest arguments on the stack
 * where the mask protocol needs a different render state than the guest asked
 * for.  No-op when the mode is off.
 *
 * Returns 1 when the protocol answered the call itself and the bridge must not
 * dispatch it: GetRenderState for a state the takeover rewrites has to report
 * the guest's logical value, not the substituted one, or an engine that saves
 * and restores state by reading it would start seeing our values. */
int layer_aa_call(CPU *c, unsigned key);

/* 1 for the handful of device methods the mask protocol observes.  The call
 * site tests this before calling layer_aa_call() so the hook costs nothing on
 * the Lock/Unlock/query traffic that dominates a frame.  The three surface
 * writers are here only to notice a copy into the back buffer, which would
 * overwrite the mask with a texture's alpha; the check itself compares the
 * destination against the render target this module bound.  The two read-back
 * methods are the mirror image: they hand the guest the alpha channel the mask
 * lives in, which under the guest's own X8R8G8B8 format would have read 1 in
 * every pixel.  CreateAdditionalSwapChain is here because a second chain has
 * back buffers and images of its own, so the mask protocol stops before it has
 * to reason about which image the guest presents.  SetViewport/SetScissorRect
 * are tracked so a Clear can be told apart from the region it does not cover
 * (DXVK clears viewport ∩ scissor, not the whole target). */
static inline int layer_aa_interesting(unsigned key)
{
    switch (key) {
    case 0x010d: /* IDirect3DDevice9::CreateAdditionalSwapChain */
    case 0x0111: /* IDirect3DDevice9::Present */
    case 0x0303: /* IDirect3DSwapChain9::Present */
    case 0x012b: /* Clear */
    case 0x0125: /* SetRenderTarget */
    case 0x012c: /* SetTransform */
    case 0x012f: /* SetViewport */
    case 0x0139: /* SetRenderState */
    case 0x013a: /* GetRenderState */
    case 0x014b: /* SetScissorRect */
    case 0x0205: /* IDirect3DStateBlock9::Apply */
    case 0x011e: /* UpdateSurface */
    case 0x0120: /* GetRenderTargetData */
    case 0x0121: /* GetFrontBufferData */
    case 0x0122: /* StretchRect */
    case 0x0123: /* ColorFill */
    case 0x0151: case 0x0152: case 0x0153: case 0x0154: /* draws */
        return 1;
    default:
        return 0;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_D3D9_LAYER_AA_H */

#ifndef WC3_GFX_ANDROID_PRESENT_GRID_H
#define WC3_GFX_ANDROID_PRESENT_GRID_H

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Half-resolution grid inside the present pass (K-7 / DSP-2).
 *
 * The grid display mode has two full-screen Android layers: the game image and
 * a static mask SurfaceView.  When the present pass already fills the screen at
 * exactly twice the guest size, the mask is a pure function of the destination
 * pixel, so both the 2x selection and the mask fit in the pass that replaces
 * the nearest blit.  The layer then disappears and the compositor reads one
 * full-screen buffer less.
 *
 * The pattern is the one of grid_pattern.h, evaluated in destination pixels.
 * Selection is texelFetch(dst/2), which is the same texel vkCmdBlitImage with
 * VK_FILTER_NEAREST picks at 2x, so the game image is unchanged and only the
 * mask is added.  A compositor that rounds differently can differ by one LSB
 * on a masked pixel; the game frame itself is untouched (PRESENT_SCALING
 * PS-5.7).
 *
 * Ownership: the layer is the default.  The pass only draws the mask when the
 * caller says the layer is not installed, and stops the moment a layer is
 * attached, so the mask is never applied twice.  AA and the mask are not
 * combined: with AA on the screen image is written by the filter and the mask
 * stays on its layer.
 */

/* Attach to a device and build the pass for `format`.  Called whenever a guest
 * swap chain is created (the same place AA attaches); a no-op when the device
 * and format did not change.  Returns 1 when the pass can record. */
int wc3_grid_prepare(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                     VkFormat format);

/* 1 when prepare succeeded for `format` on the attached device. */
int wc3_grid_ready(VkFormat format);

/* Record 2x nearest selection plus the mask from `srcImage` (srcW x srcH) into
 * `dstImage` (exactly 2x the source), leaving the destination in
 * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR.  Every precondition is checked before the
 * first command; 0 means nothing was recorded and the caller runs its ordinary
 * blit.  `slotKey` selects the per-frame descriptor set: the caller must have
 * waited on that command buffer's fence before recording again, exactly like
 * the AA module's slot contract.  `srcEndLayout` receives the layout the source
 * is left in. */
int wc3_grid_apply(VkCommandBuffer cmd, VkImage srcImage,
                   VkImageLayout srcLayout, uint32_t srcW, uint32_t srcH,
                   VkFormat srcFormat, VkImage dstImage,
                   VkImageLayout dstLayout, uint32_t dstW, uint32_t dstH,
                   uint32_t slotKey, int phase, int alpha,
                   VkImageLayout *srcEndLayout);

/* Views of guest swap-chain images.  The chain may recycle image handles, so
 * the caller drops them when a new guest chain is created. */
void wc3_grid_flush_sources(void);

/* Views and framebuffers of screen swap-chain images.  Called when the screen
 * chain is destroyed (its images may be recycled). */
void wc3_grid_flush_screen_targets(void);

/* Release everything created by wc3_grid_prepare.  Called with the device idle
 * before vkDestroyDevice. */
void wc3_grid_shutdown(VkDevice device);

#ifdef __cplusplus
}
#endif

#endif /* WC3_GFX_ANDROID_PRESENT_GRID_H */

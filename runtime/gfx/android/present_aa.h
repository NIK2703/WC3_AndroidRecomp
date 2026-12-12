#ifndef WC3_GFX_ANDROID_PRESENT_AA_H
#define WC3_GFX_ANDROID_PRESENT_AA_H

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Layer-masked FXAA/SMAA post-process.
 *
 * WC3 renders the 3D scene and the 2D UI into DXVK's internal backbuffer, then
 * DXVK blits that image to the guest swap chain.  The present pass calls
 * wc3_aa_apply_present() once per presented frame, immediately before scaling
 * that image to the screen.  The input is the finished frame, but the filter
 * only writes pixels whose alpha says "only the 3D layers touched this pixel":
 * the D3D9 bridge (runtime/hle/d3d9/layer_aa.cpp) keeps that coverage mask in
 * the alpha channel, so the 2D UI, fonts, panels, tooltips, cursor and
 * floating text are never filtered and never gain a halo.  A frame whose mask
 * is not being written is left untouched.
 *
 * AA is off by default (WC3_AA_MODE=off).  Any failure at preparation or
 * recording leaves the ordinary exact path active.
 */

/* Called from vkGetDeviceProcAddr for every device function DXVK resolves.
 * Returns a wrapper for the functions this module needs, otherwise `real`. */
PFN_vkVoidFunction wc3_aa_wrap_device_proc(const char *name,
                                           PFN_vkVoidFunction real);

/* Tell the module what the guest chain was created with: COLOR_ATTACHMENT
 * enables the in-place output path, SAMPLED enables reading the finished
 * frame where it lies.  Called on creation and with (NULL, 0) on destruction,
 * which flushes the cached per-image views.  The image array itself is not
 * retained. */
void wc3_aa_note_swapchain_images(const VkImage *images, uint32_t count,
                                  VkFormat format, uint32_t width,
                                  uint32_t height, VkImageUsageFlags usage);

/* Attach AA to a device: the device, its entry-point resolver, the physical
 * device with its memory-property query, and the guest target extent.  This is
 * the single attach point for every presentation path, because the objects AA
 * builds need the memory types and only the presenter owns the instance.  A
 * prerequisite installed by a path-specific activation instead leaves AA
 * unable to prepare wherever that activation does not run. */
void wc3_aa_set_device(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                       VkPhysicalDevice physical,
                       PFN_vkGetPhysicalDeviceMemoryProperties memoryProperties,
                       uint32_t width, uint32_t height);

/* Create shader modules, samplers, images and pipelines on `device`.
 * Returns 1 on success, 0 when AA must stay off. */
int wc3_aa_prepare(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                   uint32_t width, uint32_t height, VkFormat colorFormat);

/* Run the filter once on a finished guest image and return the image the
 * caller must scale from, or VK_NULL_HANDLE when AA is off or preparation
 * failed.  The returned image is in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; it is
 * either srcImage itself (the chain rendered into it) or the module's own
 * scratch colour image.
 *
 * `sampleSource` asks the module to bind the guest image as a texture instead
 * of copying it into that scratch image.  It is a request, not a promise: the
 * module samples only when the swap chain was created with SAMPLED, and
 * otherwise takes the copy path.  `srcEndLayout`, when non-null, receives the
 * layout `srcImage` is left in, which is what the caller needs for the
 * transition back before vkQueuePresentKHR.
 *
 * `slotKey` identifies the command buffer that is recording this frame.  The
 * module keeps one AA resource set per key and does not touch a set until the
 * caller reuses its key, so the caller must wait on that command buffer's
 * fence before recording into it again.  Key 0 is reserved as "no slot". */
VkImage wc3_aa_apply_present(VkCommandBuffer cmd, VkImage srcImage,
                             VkImageLayout srcLayout, uint32_t width,
                             uint32_t height, VkFormat format,
                             uint64_t slotKey, int sampleSource,
                             VkImageLayout *srcEndLayout);

/* 1 when the layer-masked FXAA/SMAA post-process is requested and has not
 * failed.  MSAA modes report 0 here: multisampling is forced through the D3D9
 * present parameters, not through this post-process. */
int wc3_aa_present_wanted(void);

/* The layer modes (layer-fxaa / layer-smaa) need the D3D9 bridge to write a
 * coverage mask into the guest frame's alpha channel.  The bridge calls this
 * with 1 once it has a device it will build the mask on, and with 0 when that
 * stops (back buffer format cannot carry the mask, a state block rewrote the
 * device state, the device was dropped).  The filter reads it every frame and
 * leaves the image untouched while it is 0: without it, a run in which the
 * bridge writes no mask would filter the guest's Clear colour as if every
 * pixel belonged to a 3D layer, UI included.  Safe to call before attach and
 * from any thread; it is a single relaxed flag. */
void wc3_aa_note_mask_armed(int armed);

/* 1 when the current guest chain can be sampled directly, so
 * wc3_aa_apply_present() will not copy the frame first.  Reported separately
 * because the present pass must not pay for a scratch copy it will not use. */
int wc3_aa_wants_sample(void);

/* Variant for the direct WSI present path, where there is no second swap chain
 * to receive the filtered image.  Runs the same filter and copies the result
 * back into `srcImage`, leaving it in `dstLayout` for vkQueuePresentKHR.
 * `slotKey` has the same fence-before-reuse contract as above. */
int wc3_aa_apply_present_inplace(VkCommandBuffer cmd, VkImage srcImage,
                                 VkImageLayout srcLayout,
                                 VkImageLayout dstLayout, uint32_t width,
                                 uint32_t height, VkFormat format,
                                 uint64_t slotKey);

/* Fused variant: run the filter's last pass straight into `dstImage` (the
 * screen swap-chain image) at (dstW, dstH), sampling `srcImage` at
 * (srcW, srcH) and scaling by dst/src.  The destination is left in
 * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, so the caller must not copy or blit
 * afterwards and must skip its own transition to PRESENT_SRC.
 *
 * Returns 1 only when the whole filter was recorded and `dstImage` holds the
 * finished frame.  Every precondition is checked before the first command is
 * recorded: 0 leaves the command buffer untouched and the caller runs the
 * ordinary two-step path.  `srcEndLayout` reports the layout `srcImage` is
 * left in, exactly like wc3_aa_apply_present().  The caller must pass the
 * destination's current layout; the module transitions it. */
int wc3_aa_apply_present_scaled(VkCommandBuffer cmd, VkImage srcImage,
                                VkImageLayout srcLayout, uint32_t srcW,
                                uint32_t srcH, VkFormat srcFormat,
                                VkImage dstImage, VkImageLayout dstLayout,
                                uint32_t dstW, uint32_t dstH, uint64_t slotKey,
                                int sampleSource,
                                VkImageLayout *srcEndLayout);

/* Forget the views and framebuffers created for screen swap-chain images.
 * Must be called when the screen chain is destroyed (its images may be
 * recycled) and before vkDestroyDevice. */
void wc3_aa_flush_screen_targets(void);

/* Release all objects created by wc3_aa_prepare.  Called with the device
 * idle before vkDestroyDevice. */
void wc3_aa_shutdown(VkDevice device);

/* Supplied by the present pass, which owns the instance/physical device. */
void wc3_aa_set_memory_properties(
    VkPhysicalDevice physical,
    PFN_vkGetPhysicalDeviceMemoryProperties getProperties);

/* Permanently disable AA for this process.  The ordinary exact path then
 * remains active. */
void wc3_aa_disable(void);

/* The same disarm, for a caller that knows no frame is in flight (the D3D9
 * bridge calls it from CreateDevice/Reset when the back buffer cannot carry
 * the layer mask).  Unlike wc3_aa_disable() this waits for the device to go
 * idle and frees the objects the filter had prepared, so it must not be used
 * from inside the present path. */
void wc3_aa_disable_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* WC3_GFX_ANDROID_PRESENT_AA_H */

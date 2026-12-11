#ifndef WC3_GFX_ANDROID_PRESENT_AA_H
#define WC3_GFX_ANDROID_PRESENT_AA_H

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Fullscreen FXAA/SMAA post-process.
 *
 * WC3 renders the 3D scene and the 2D UI into DXVK's internal backbuffer, then
 * DXVK blits that image to the guest swap chain.  The present pass calls
 * wc3_aa_apply_present() once per presented frame, immediately before scaling
 * that image to the screen.  The input is the finished frame, so the
 * filter is fullscreen, includes the 2D UI, and needs no 3D/2D boundary
 * detection or in-frame render-scope tracking.
 *
 * AA is off by default (WC3_AA_MODE=off).  Any failure at preparation or
 * recording leaves the ordinary exact path active.
 */

/* Called from vkGetDeviceProcAddr for every device function DXVK resolves.
 * Returns a wrapper for the functions this module needs, otherwise `real`. */
PFN_vkVoidFunction wc3_aa_wrap_device_proc(const char *name,
                                           PFN_vkVoidFunction real);

/* Register/clear the guest swap chain.  Scratch sets are keyed by
 * command-buffer slot and own no guest image, so a chain change does not
 * invalidate them; each set rechecks its extent and format on first use. */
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

/* Run the filter once on a finished guest image and return the filtered image,
 * or VK_NULL_HANDLE when AA is off or preparation failed.  The returned image
 * is in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL.  `srcImage` is only read.
 *
 * `slotKey` identifies the command buffer that is recording this frame.  The
 * module keeps one AA resource set per key and does not touch a set until the
 * caller reuses its key, so the caller must wait on that command buffer's
 * fence before recording into it again.  Key 0 is reserved as "no slot". */
VkImage wc3_aa_apply_present(VkCommandBuffer cmd, VkImage srcImage,
                             VkImageLayout srcLayout, uint32_t width,
                             uint32_t height, VkFormat format,
                             uint64_t slotKey);

/* 1 when fullscreen FXAA/SMAA is requested and has not failed.  MSAA modes
 * report 0 here: multisampling is forced through the D3D9 present parameters,
 * not through this post-process. */
int wc3_aa_present_wanted(void);

/* Variant for the direct WSI present path, where there is no second swap chain
 * to receive the filtered image.  Runs the same filter and copies the result
 * back into `srcImage`, leaving it in `dstLayout` for vkQueuePresentKHR.
 * `slotKey` has the same fence-before-reuse contract as above. */
int wc3_aa_apply_present_inplace(VkCommandBuffer cmd, VkImage srcImage,
                                 VkImageLayout srcLayout,
                                 VkImageLayout dstLayout, uint32_t width,
                                 uint32_t height, VkFormat format,
                                 uint64_t slotKey);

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

#ifdef __cplusplus
}
#endif

#endif /* WC3_GFX_ANDROID_PRESENT_AA_H */

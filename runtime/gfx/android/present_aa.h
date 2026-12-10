#ifndef WC3_GFX_ANDROID_PRESENT_AA_H
#define WC3_GFX_ANDROID_PRESENT_AA_H

#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * In-frame FXAA/SMAA for the 3D layer.
 *
 * WC3 renders its 3D scene into DXVK's internal backbuffer and then draws the
 * 2D UI on top of the same image with depth writes disabled.  It never keeps
 * the two as separate layers, so the only place where a "3D layer" exists is
 * the moment the depth-writing phase ends and the first overlay draw begins.
 *
 * This module finds that moment in the Vulkan command stream: it tracks the
 * dynamic depth state DXVK emits for each draw and treats the first
 * non-depth-writing draw after a depth-writing phase as the boundary.  It
 * copies the 3D colour out, runs FXAA or SMAA on it, copies the result back
 * into the same backbuffer, and re-begins DXVK's render pass.  The UI then
 * draws on top of the already antialiased 3D image.  No 2D object is
 * classified or masked out and the UI stays bit-exact.
 *
 * AA is off by default (WC3_AA_MODE=off).  Any failure at preparation or
 * recording makes the flush a no-op, so the ordinary exact path stays active.
 */

/* Called from vkGetDeviceProcAddr for every device function DXVK resolves.
 * Returns a wrapper for the functions this module needs, otherwise `real`. */
PFN_vkVoidFunction wc3_aa_wrap_device_proc(const char *name,
                                           PFN_vkVoidFunction real);

/* Kept for the swap-chain hook: parses the launch mode once.  The guest
 * swap-chain images are only read by the presenter, so no extra usage is
 * needed on them. */
void wc3_aa_adjust_swapchain_usage(VkSwapchainCreateInfoKHR *info);

/* Register the images of the guest swap chain.  DXVK draws the 3D layer into
 * them (they are created by DXVK itself, not by vkCreateImage), so without
 * this the render-scope tracker cannot map the rendered view back to an image
 * and every flush would be a silent no-op. */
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

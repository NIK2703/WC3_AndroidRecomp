/*
 * present_pass.cpp - the guest's resolution on screen, scaled by design.
 *
 * Layout of the problem, in one place:
 *
 *   guest D3D9 back buffer      guest mode      (the game renders here)
 *   DXVK swap chain image       producer size   (guest image at 0,0, 1:1)
 *   our screen swap chain       see below       (grid: surface, else guest)
 *   SurfaceFlinger                              (1:1, or the scaler)
 *
 * DXVK's own blitter is what places the guest image at the origin without
 * filtering: with GetClientRect equal to the guest extent, dstRect.extent ==
 * srcRect.extent, so DxvkSwapchainBlitter::draw takes sameSize -> m_fsCopy
 * (dxvk_swapchain_blitter.cpp:47,51), whose shader is a texelFetch with a
 * destination offset.  This pass only has to move the resulting rectangle.
 *
 * Two shapes, and only two:
 *
 *   half-resolution grid  2x nearest into a surface-sized image.  At a whole
 *                         factor vkCmdBlitImage with VK_FILTER_NEAREST is
 *                         specified as exact texel replication (destination
 *                         pixel i takes source texel floor(i / 2)).  When the
 *                         grid mask is enabled and no SurfaceView layer owns
 *                         it, the identical texelFetch selection runs together
 *                         with the mask in one pass (present_grid.cpp, K-7),
 *                         so the compositor reads one full-screen layer less.
 *
 *   everything else       a 1:1 copy into an image of the game's own size, and
 *                         the Android compositor scales the layer to the view.
 *                         No filter of ours runs here at all, not even when the
 *                         ratio happens to be whole.
 */
#include "present_pass.h"

#include "grid_android.h"
#include "platform.h"
#include "present_aa.h"
#include "present_grid.h"
#include "present_scale.h"
#include "present_target.h"
#include "wc3_debug.h"

#include <android/log.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define PP_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3present", __VA_ARGS__)
#else
#define PP_LOG(...) ((void)0)
#endif

namespace {

/* Three slots cover CPU submit time while the previous screen present is in
 * the presentation engine. */
constexpr uint32_t kFrames = 3;

/* DXVK passes exactly one wait semaphore today; anything larger is forwarded
 * untouched to the guest present instead of being copied. */
constexpr uint32_t kMaxWaitSemaphores = 4;

/* What a failed frame means for the pass (K-4).
 *
 * The old code treated every failure as "rebuild the presenter": a transient
 * out-of-memory on a semaphore create or a fence that simply had not signalled
 * yet cost a full unpublish, a DXVK presenter rebuild and several unfiltered
 * frames.  The three classes are distinct:
 *
 *   Skip     the frame is dropped, the pass and its objects stay.  A shortage
 *            or a timeout is retried on the next present.
 *   Degrade  the screen swap chain is dropped and rebuilt on the next frame.
 *            The target stays published, so the guest keeps presenting here.
 *   Retire   the pass cannot continue with this surface/device.  Unpublish and
 *            let DXVK rebuild on the real window (PS-6, PS-10).
 */
enum class PassFailure { Skip, Degrade, Retire };

static PassFailure classify_failure(VkResult result)
{
    switch (result) {
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
    case VK_TIMEOUT:
    case VK_NOT_READY:
        return PassFailure::Skip;
    case VK_ERROR_DEVICE_LOST:
    case VK_ERROR_SURFACE_LOST_KHR:
    case VK_ERROR_INITIALIZATION_FAILED:
    case VK_ERROR_OUT_OF_DATE_KHR:
        return PassFailure::Retire;
    default:
        return PassFailure::Degrade;
    }
}

struct SurfaceFns {
    PFN_vkCreateAndroidSurfaceKHR createSurface = nullptr;
    PFN_vkDestroySurfaceKHR destroySurface = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getCaps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR getFormats = nullptr;
    /* Optional: without it the screen swap chain stays on FIFO. */
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR getPresentModes = nullptr;
};

struct DeviceFns {
    PFN_vkQueuePresentKHR queuePresent = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
    PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR getSwapchainImages = nullptr;
    PFN_vkAcquireNextImageKHR acquireNextImage = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdBlitImage cmdBlitImage = nullptr;
    PFN_vkCmdCopyImage cmdCopyImage = nullptr;
    PFN_vkCreateSemaphore createSemaphore = nullptr;
    PFN_vkDestroySemaphore destroySemaphore = nullptr;
    PFN_vkCreateFence createFence = nullptr;
    PFN_vkDestroyFence destroyFence = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;
    PFN_vkResetFences resetFences = nullptr;
};

PFN_vkGetInstanceProcAddr g_realGipa;
PFN_vkGetDeviceProcAddr g_realGdpa;
VkInstance g_instance;
VkPhysicalDevice g_phys;
VkDevice g_device;
uint32_t g_queueFamily;

SurfaceFns g_surface;
DeviceFns g_dev;

std::atomic<int> g_ready;
/* A guest swap chain was destroyed, but its presenter may still own the
 * VkSurfaceKHR built on the reader's ANativeWindow (DXVK destroys the swap
 * chain before the surface).  Freeing the reader here would race that surface
 * teardown, so reap at the next swap chain creation, which happens after the
 * old presenter, including its surface, is gone. */
bool g_reapPending;

/* DXVK's swap chain.  One at a time: the guest has one device and one swap
 * chain, and every creation goes through our wrapper. */
VkSwapchainKHR g_guestSwapchain;
VkExtent2D g_guestExtent;
VkFormat g_guestFormat;
VkImageUsageFlags g_guestUsage;
std::vector<VkImage> g_guestImages;

/* Direct-present AA helper.  The native path presents DXVK's WSI image
 * directly, so there is no screen swap chain to hold the filtered result.  A
 * small queue submission waits on DXVK's present semaphores, filters the
 * finished image in place, and signals a per-image semaphore for the real
 * present.  Per-image semaphores are safe to recycle because a swap-chain image
 * is not acquired again until its previous present has completed. */
VkCommandPool g_directPool;
VkCommandBuffer g_directCmd;
VkFence g_directFence;
bool g_directFencePending;
std::vector<VkSemaphore> g_directImageDone;

/* Our swap chain on the real window.  Its extent follows the plan: the surface
 * size for the grid path, the guest size for the compositor path. */
VkSurfaceKHR g_screenSurface;
uintptr_t g_screenWindow;
VkSwapchainKHR g_screenSwapchain;
VkExtent2D g_screenExtent;
VkFormat g_screenFormat;
std::vector<VkImage> g_screenImages;

VkCommandPool g_pool;
/* One slot per frame in flight (K-3).  These were four parallel arrays indexed
 * by the same `frame`; one object makes "this slot's GPU work is done" a
 * single fact instead of four that could drift out of step. */
struct FrameSlot {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore imageReady = VK_NULL_HANDLE;
    bool submitted = false;
};
FrameSlot g_slots[kFrames];
/* Per-image binary semaphores: a screen/guest image is reused only after its
 * previous present has completed, so its semaphore wait has been consumed. */
std::vector<VkSemaphore> g_screenImageDone;
std::vector<VkSemaphore> g_guestImageDone;
/* Semaphores from a replaced swap chain are retired instead of destroyed:
 * vkDestroySwapchainKHR does not promise that the presentation engine has
 * consumed the last wait.  Device destruction waits idle and frees them. */
std::vector<VkSemaphore> g_retiredSemaphores;
uint32_t g_frame;

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
uint32_t g_frameLog;
#endif

VkImageMemoryBarrier image_barrier(VkImage image, VkImageLayout from,
                                   VkImageLayout to, VkAccessFlags srcAccess,
                                   VkAccessFlags dstAccess);

/* Defined in the bootstrap section: finishes the pass on an already-created
 * device, either at device creation or on the first swap chain after a runtime
 * target start.  `checkProducer` is false in the latter case: DXVK has already
 * created its VkSurface on the new reader, and a second temporary surface on
 * the same ANativeWindow is not worth asking the WSI to support. */
bool activate_pass(bool checkProducer);

/* ------------------------------------------------------------ helpers ---- */

const Wc3Platform *platform_or_null()
{
    return wc3_platform();
}

int surface_acquire(const Wc3Platform *platform, uintptr_t *window)
{
    if (!platform || !platform->surface.acquire || !window) return -1;
    *window = 0;
    return platform->surface.acquire(platform->surface.ctx, window);
}

void surface_release(const Wc3Platform *platform, uintptr_t window)
{
    if (platform && platform->surface.release && window)
        platform->surface.release(platform->surface.ctx, window);
}

PFN_vkVoidFunction instance_fn(const char *name)
{
    if (!g_realGipa || !g_instance) return nullptr;
    return g_realGipa(g_instance, name);
}

bool load_surface_fns()
{
    g_surface.createSurface = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
        instance_fn("vkCreateAndroidSurfaceKHR"));
    g_surface.destroySurface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(
        instance_fn("vkDestroySurfaceKHR"));
    g_surface.getCaps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
            instance_fn("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    g_surface.getFormats =
        reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
            instance_fn("vkGetPhysicalDeviceSurfaceFormatsKHR"));
    g_surface.getPresentModes =
        reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
            instance_fn("vkGetPhysicalDeviceSurfacePresentModesKHR"));

    return g_surface.createSurface && g_surface.destroySurface &&
           g_surface.getCaps && g_surface.getFormats;
}

bool load_device_fns()
{
    if (!g_realGdpa || !g_device) return false;

    /* vkQueuePresentKHR has to be loaded here, not only when DXVK asks for it.
     * Activation runs inside vkCreateDevice, before DXVK has queried any device
     * entry points, and the loader used to reject the whole activation because
     * this one pointer was still null.  The result was a permanently dormant
     * target: DXVK created its swap chain on the real window at 2400x1080 and
     * its own blitter stretched the 1200x540 back buffer. */
    g_dev.queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(
        g_realGdpa(g_device, "vkQueuePresentKHR"));
    g_dev.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(
        g_realGdpa(g_device, "vkQueueSubmit"));
    g_dev.queueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(
        g_realGdpa(g_device, "vkQueueWaitIdle"));
    g_dev.deviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(
        g_realGdpa(g_device, "vkDeviceWaitIdle"));
    g_dev.createSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(
        g_realGdpa(g_device, "vkCreateSwapchainKHR"));
    g_dev.destroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(
        g_realGdpa(g_device, "vkDestroySwapchainKHR"));
    g_dev.getSwapchainImages = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(
        g_realGdpa(g_device, "vkGetSwapchainImagesKHR"));
    g_dev.acquireNextImage = reinterpret_cast<PFN_vkAcquireNextImageKHR>(
        g_realGdpa(g_device, "vkAcquireNextImageKHR"));
    g_dev.createCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(
        g_realGdpa(g_device, "vkCreateCommandPool"));
    g_dev.destroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(
        g_realGdpa(g_device, "vkDestroyCommandPool"));
    g_dev.allocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(
        g_realGdpa(g_device, "vkAllocateCommandBuffers"));
    g_dev.resetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(
        g_realGdpa(g_device, "vkResetCommandBuffer"));
    g_dev.beginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(
        g_realGdpa(g_device, "vkBeginCommandBuffer"));
    g_dev.endCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(
        g_realGdpa(g_device, "vkEndCommandBuffer"));
    g_dev.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
        g_realGdpa(g_device, "vkCmdPipelineBarrier"));
    g_dev.cmdBlitImage = reinterpret_cast<PFN_vkCmdBlitImage>(
        g_realGdpa(g_device, "vkCmdBlitImage"));
    g_dev.cmdCopyImage = reinterpret_cast<PFN_vkCmdCopyImage>(
        g_realGdpa(g_device, "vkCmdCopyImage"));
    g_dev.createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(
        g_realGdpa(g_device, "vkCreateSemaphore"));
    g_dev.destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(
        g_realGdpa(g_device, "vkDestroySemaphore"));
    g_dev.createFence = reinterpret_cast<PFN_vkCreateFence>(
        g_realGdpa(g_device, "vkCreateFence"));
    g_dev.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(
        g_realGdpa(g_device, "vkDestroyFence"));
    g_dev.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(
        g_realGdpa(g_device, "vkWaitForFences"));
    g_dev.resetFences = reinterpret_cast<PFN_vkResetFences>(
        g_realGdpa(g_device, "vkResetFences"));

    return g_dev.queuePresent && g_dev.queueSubmit && g_dev.queueWaitIdle &&
           g_dev.deviceWaitIdle && g_dev.createSwapchain &&
           g_dev.destroySwapchain && g_dev.getSwapchainImages &&
           g_dev.acquireNextImage && g_dev.createCommandPool &&
           g_dev.destroyCommandPool && g_dev.allocateCommandBuffers &&
           g_dev.beginCommandBuffer && g_dev.endCommandBuffer &&
           g_dev.cmdPipelineBarrier && g_dev.cmdBlitImage &&
           g_dev.cmdCopyImage && g_dev.createSemaphore &&
           g_dev.destroySemaphore && g_dev.createFence && g_dev.destroyFence &&
           g_dev.waitForFences && g_dev.resetFences;
}

/* ------------------------------------------------------------ probing ---- */

/*
 * Ask the driver whether a surface accepts the usage this pass needs on its
 * images.  `producer` selects the stricter test: the producer must be
 * readable (TRANSFER_SRC) and large enough to hold the guest image; the real
 * window only has to be writable (TRANSFER_DST) at the guest size.
 */
bool probe_surface(ANativeWindow *window, uint32_t guestW, uint32_t guestH,
                   bool producer)
{
    if (!window || !g_surface.createSurface || !g_surface.getCaps) return false;

    VkAndroidSurfaceCreateInfoKHR info;
    std::memset(&info, 0, sizeof info);
    info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    info.window = window;

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (g_surface.createSurface(g_instance, &info, nullptr, &surface) !=
        VK_SUCCESS) {
        PP_LOG("probe: surface create failed");
        return false;
    }

    VkSurfaceCapabilitiesKHR caps;
    VkResult capsResult = g_surface.getCaps(g_phys, surface, &caps);
    if (capsResult != VK_SUCCESS) {
        g_surface.destroySurface(g_instance, surface, nullptr);
        PP_LOG("probe: caps failed %d", (int)capsResult);
        return false;
    }

    const VkImageUsageFlags required = producer
                                           ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                           : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    bool usable = (caps.supportedUsageFlags & required) != 0;

    uint32_t extentW = caps.currentExtent.width;
    uint32_t extentH = caps.currentExtent.height;
    if (usable && producer && extentW != UINT32_MAX &&
        (extentW < guestW || extentH < guestH)) {
        /* The producer reports a size it cannot grow from.  Patch the buffer
         * geometry once and ask again; a WSI that derives currentExtent from
         * the requested buffer size will follow. */
        PP_LOG("probe: producer extent %ux%u < guest %ux%u, regrow", extentW,
               extentH, guestW, guestH);
        ANativeWindow_setBuffersGeometry(window, (int32_t)guestW,
                                         (int32_t)guestH,
                                         WINDOW_FORMAT_RGBA_8888);
        capsResult = g_surface.getCaps(g_phys, surface, &caps);
        if (capsResult == VK_SUCCESS) {
            extentW = caps.currentExtent.width;
            extentH = caps.currentExtent.height;
            usable = extentW == UINT32_MAX ||
                     (extentW >= guestW && extentH >= guestH);
        } else {
            usable = false;
        }
    }

    /* Our own swap chain may be created at the guest extent even when the
     * surface reports a different currentExtent, so the guest extent has to be
     * inside the allowed range. */
    if (usable && !producer &&
        (guestW < caps.minImageExtent.width ||
         guestH < caps.minImageExtent.height ||
         guestW > caps.maxImageExtent.width ||
         guestH > caps.maxImageExtent.height)) {
        PP_LOG("probe: guest %ux%u outside window image range %ux%u..%ux%u",
               guestW, guestH, caps.minImageExtent.width,
               caps.minImageExtent.height, caps.maxImageExtent.width,
               caps.maxImageExtent.height);
        usable = false;
    }

    PP_LOG("probe %s %ux%u: current=%ux%u min=%ux%u max=%ux%u usage=0x%x %s",
           producer ? "producer" : "window", guestW, guestH, extentW, extentH,
           caps.minImageExtent.width, caps.minImageExtent.height,
           caps.maxImageExtent.width, caps.maxImageExtent.height,
           (unsigned)caps.supportedUsageFlags, usable ? "ok" : "rejected");

    const uint32_t minImages = caps.minImageCount;
    g_surface.destroySurface(g_instance, surface, nullptr);

    /* K-2: the reader is created before any swap chain exists, so its image
     * count is a guess.  This probe is the first point where the producer
     * surface reports the real minimum.  DXVK keeps minImageCount + 1 images,
     * so minImageCount + 2 leaves the drain one spare; anything more is
     * dormant memory.  The target refuses the resize once a guest swap chain
     * exists, and it also refuses while a surface may still reference the
     * reader window (this probe runs at device creation, before DXVK's
     * presenter creates its surface). */
    if (usable && producer && minImages)
        wc3_present_target_resize_reader(minImages + 2u);

    return usable;
}

void destroy_screen();

/* Move semaphores belonging to a replaced swap chain to the deletion list.
 * They must not be destroyed before the presentation engine has consumed
 * their last wait; vkDestroySwapchainKHR alone does not provide that
 * guarantee.  Device destruction waits idle and frees every retired object. */
void retire_semaphores(std::vector<VkSemaphore> &semaphores)
{
    for (size_t i = 0; i < semaphores.size(); ++i) {
        if (semaphores[i]) g_retiredSemaphores.push_back(semaphores[i]);
    }
    semaphores.clear();
}

void destroy_semaphores_now(std::vector<VkSemaphore> &semaphores)
{
    if (!g_dev.destroySemaphore || !g_device) {
        semaphores.clear();
        return;
    }
    for (size_t i = 0; i < semaphores.size(); ++i) {
        if (semaphores[i])
            g_dev.destroySemaphore(g_device, semaphores[i], nullptr);
    }
    semaphores.clear();
}

/* Create the command pool, per-frame semaphores and command buffers. */
bool create_device_objects()
{
    VkCommandPoolCreateInfo poolInfo;
    std::memset(&poolInfo, 0, sizeof poolInfo);
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = g_queueFamily;
    if (!g_dev.createCommandPool ||
        g_dev.createCommandPool(g_device, &poolInfo, nullptr, &g_pool) !=
            VK_SUCCESS) {
        PP_LOG("device: command pool failed");
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo;
    std::memset(&allocInfo, 0, sizeof allocInfo);
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = g_pool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkSemaphoreCreateInfo semInfo;
    std::memset(&semInfo, 0, sizeof semInfo);
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo;
    std::memset(&fenceInfo, 0, sizeof fenceInfo);
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    for (uint32_t i = 0; i < kFrames; ++i) {
        FrameSlot &slot = g_slots[i];
        slot.submitted = false;
        if (g_dev.allocateCommandBuffers(g_device, &allocInfo, &slot.cmd) !=
                VK_SUCCESS ||
            g_dev.createSemaphore(g_device, &semInfo, nullptr,
                                  &slot.imageReady) != VK_SUCCESS ||
            g_dev.createFence(g_device, &fenceInfo, nullptr, &slot.fence) !=
                VK_SUCCESS) {
            PP_LOG("device: frame objects failed at slot %u", i);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------ screen surface ---- */

void destroy_screen()
{
    const Wc3Platform *platform = platform_or_null();

    /* The fused AA and grid output caches hold views and framebuffers of these
     * images; the next chain may recycle their handles, so drop them before
     * the images.  Every caller of this function has the queue idle. */
    wc3_aa_flush_screen_targets();
    wc3_grid_flush_screen_targets();

    retire_semaphores(g_screenImageDone);
    g_screenImages.clear();

    if (g_screenSwapchain && g_dev.destroySwapchain)
        g_dev.destroySwapchain(g_device, g_screenSwapchain, nullptr);
    g_screenSwapchain = VK_NULL_HANDLE;

    if (g_screenSurface && g_surface.destroySurface)
        g_surface.destroySurface(g_instance, g_screenSurface, nullptr);
    g_screenSurface = VK_NULL_HANDLE;

    if (g_screenWindow) {
        surface_release(platform, g_screenWindow);
        g_screenWindow = 0;
    }
    g_screenExtent = {0, 0};
    g_screenFormat = VK_FORMAT_UNDEFINED;
}

VkCompositeAlphaFlagBitsKHR pick_composite_alpha(VkCompositeAlphaFlagsKHR flags)
{
    if (flags & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (flags & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if (flags & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
        return VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    return VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
}

/* Product launch settings for the screen swap chain.  Unknown or absent
 * values keep the old FIFO behaviour.  The host writes both variables before
 * android_main; create_screen reads them on every screen recreation. */
VkPresentModeKHR requested_present_mode()
{
    const char *value = std::getenv("WC3_PRESENT_MODE");
    if (!value || !*value || std::strcmp(value, "fifo") == 0)
        return VK_PRESENT_MODE_FIFO_KHR;
    if (std::strcmp(value, "fifo_relaxed") == 0)
        return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    if (std::strcmp(value, "mailbox") == 0)
        return VK_PRESENT_MODE_MAILBOX_KHR;
    if (std::strcmp(value, "immediate") == 0)
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    return VK_PRESENT_MODE_FIFO_KHR;
}

uint32_t requested_extra_images()
{
    const char *value = std::getenv("WC3_PRESENT_BUFFERS");
    if (!value || !*value) return 0;
    char *end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || parsed < 0) return 0;
    if (parsed > 2) return 2;
    return static_cast<uint32_t>(parsed);
}

/* When the present pass is dormant, DXVK's own swap chain on the real window
 * is the final swap chain.  Apply the product present mode and buffering to it
 * here instead of forcing a 1:1 pass just to reach create_screen(). */
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
const char *present_mode_name(VkPresentModeKHR mode);
#endif
bool apply_direct_screen_settings(const VkSwapchainCreateInfoKHR *info,
                                  VkSwapchainCreateInfoKHR *out)
{
    if (!info || !out || !info->surface || !g_phys || !g_instance ||
        !g_surface.getCaps)
        return false;

    VkSurfaceCapabilitiesKHR caps;
    if (g_surface.getCaps(g_phys, info->surface, &caps) != VK_SUCCESS)
        return false;

    const VkPresentModeKHR requested = requested_present_mode();
    bool supported = requested == VK_PRESENT_MODE_FIFO_KHR;
    if (requested != VK_PRESENT_MODE_FIFO_KHR && g_surface.getPresentModes) {
        uint32_t modeCount = 0;
        VkResult status = g_surface.getPresentModes(g_phys, info->surface,
                                                    &modeCount, nullptr);
        if (status == VK_SUCCESS && modeCount) {
            std::vector<VkPresentModeKHR> modes(modeCount);
            status = g_surface.getPresentModes(g_phys, info->surface,
                                               &modeCount, modes.data());
            if (status == VK_SUCCESS || status == VK_INCOMPLETE) {
                modes.resize(modeCount);
                for (size_t i = 0; i < modes.size(); ++i) {
                    if (modes[i] == requested) {
                        supported = true;
                        break;
                    }
                }
            }
        }
    }

    const VkPresentModeKHR mode =
        supported ? requested : VK_PRESENT_MODE_FIFO_KHR;
    const uint32_t extra = requested_extra_images();
    uint32_t imageCount = info->minImageCount;
    if (extra) {
        const uint64_t desired = static_cast<uint64_t>(imageCount) +
                                 static_cast<uint64_t>(extra);
        imageCount = desired > 0xFFFFFFFFu
                         ? 0xFFFFFFFFu
                         : static_cast<uint32_t>(desired);
    }
    if (caps.minImageCount && imageCount < caps.minImageCount)
        imageCount = caps.minImageCount;
    if (caps.maxImageCount && imageCount > caps.maxImageCount)
        imageCount = caps.maxImageCount;
    if (!imageCount) imageCount = 1;

    *out = *info;
    out->presentMode = mode;
    out->minImageCount = imageCount;

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if (!supported && requested != VK_PRESENT_MODE_FIFO_KHR) {
        PP_LOG("direct: present mode %s unsupported, using fifo",
               present_mode_name(requested));
    }
    PP_LOG("direct: final swapchain mode=%s images=%u (requested=%s extra=%u)",
           present_mode_name(mode), imageCount, present_mode_name(requested),
           extra);
#endif
    return true;
}

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
const char *present_mode_name(VkPresentModeKHR mode)
{
    switch (mode) {
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    default: return "unknown";
    }
}
#endif

bool create_screen(VkQueue queue, uintptr_t window, uint32_t wantW, uint32_t wantH)
{
    /* The old swap chain may still be owned by the presentation engine and a
     * previous blit may still be in flight.  This runs on a mode or window
     * change, not per frame, so waiting here is the correct trade. */
    if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
    destroy_screen();

    if (!g_surface.createSurface || !g_surface.getCaps || !g_surface.getFormats)
        return false;

    ANativeWindow *native = reinterpret_cast<ANativeWindow *>(window);
    /* The real window's buffer geometry is the layer the compositor scans
     * out.  On the grid path it must be the full surface, not the previous
     * screen swap chain's guest-sized buffer; otherwise our exact 2x image is
     * written into a smaller layer and the compositor scales it again with
     * its own (smooth) filter.  Set it explicitly before asking for caps so
     * currentExtent/maxImageExtent describe the buffer we are about to use. */
    /* Only the debug trace reads the result; the call itself is the action. */
    [[maybe_unused]] const int geoRc = ANativeWindow_setBuffersGeometry(
        native, (int32_t)wantW, (int32_t)wantH, WINDOW_FORMAT_RGBA_8888);
    PP_LOG("screen: geometry %ux%u rc=%d live=%dx%d", wantW, wantH, geoRc,
           ANativeWindow_getWidth(native), ANativeWindow_getHeight(native));

    VkAndroidSurfaceCreateInfoKHR surfaceInfo;
    std::memset(&surfaceInfo, 0, sizeof surfaceInfo);
    surfaceInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surfaceInfo.window = native;
    if (g_surface.createSurface(g_instance, &surfaceInfo, nullptr,
                                &g_screenSurface) != VK_SUCCESS) {
        PP_LOG("screen: surface create failed window=%p", (void *)window);
        return false;
    }

    VkSurfaceCapabilitiesKHR caps;
    if (g_surface.getCaps(g_phys, g_screenSurface, &caps) != VK_SUCCESS) {
        PP_LOG("screen: caps failed");
        destroy_screen();
        return false;
    }

    PP_LOG("screen: caps current=%ux%u min=%ux%u max=%ux%u transform=0x%x "
           "usage=0x%x",
           caps.currentExtent.width, caps.currentExtent.height,
           caps.minImageExtent.width, caps.minImageExtent.height,
           caps.maxImageExtent.width, caps.maxImageExtent.height,
           (unsigned)caps.currentTransform, (unsigned)caps.supportedUsageFlags);

    /* imageExtent is ours to choose (between min and max); it does not have to
     * equal currentExtent.  A smaller image is scaled by the presentation
     * engine / compositor, which is exactly what the general-case path wants. */
    VkExtent2D extent;
    extent.width = wantW;
    extent.height = wantH;
    if (extent.width < caps.minImageExtent.width)
        extent.width = caps.minImageExtent.width;
    if (extent.height < caps.minImageExtent.height)
        extent.height = caps.minImageExtent.height;
    if (extent.width > caps.maxImageExtent.width)
        extent.width = caps.maxImageExtent.width;
    if (extent.height > caps.maxImageExtent.height)
        extent.height = caps.maxImageExtent.height;
    if (!extent.width || !extent.height) {
        PP_LOG("screen: empty extent");
        destroy_screen();
        return false;
    }
    if (extent.width != wantW || extent.height != wantH) {
        /* A clamped screen image would be handed to the compositor for the
         * rest of the scale, so the grid would lose its exact 2x output.  Do
         * not silently build a screen the plan did not ask for; the caller
         * retires the target and the next Present goes to the real window. */
        PP_LOG("screen: extent clamped %ux%u -> %ux%u, refusing", wantW, wantH,
               extent.width, extent.height);
        destroy_screen();
        return false;
    }

    uint32_t formatCount = 0;
    g_surface.getFormats(g_phys, g_screenSurface, &formatCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    if (formatCount) {
        g_surface.getFormats(g_phys, g_screenSurface, &formatCount,
                             formats.data());
        formats.resize(formatCount);
    }
    if (formats.empty()) {
        PP_LOG("screen: no surface formats");
        destroy_screen();
        return false;
    }

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    for (size_t i = 0; i < formats.size(); ++i) {
        PP_LOG("screen: format[%u]=%d colorSpace=%d (guest=%d)", (unsigned)i,
               (int)formats[i].format, (int)formats[i].colorSpace,
               (int)g_guestFormat);
    }
#endif

    VkSurfaceFormatKHR chosen = formats[0];
    bool exact = false;
    for (size_t i = 0; i < formats.size(); ++i) {
        if (formats[i].format == g_guestFormat) {
            chosen = formats[i];
            exact = true;
            if (formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                break;
        }
    }
    if (!exact) {
        /* A copy or a blit between compatible 32-bit formats reinterprets the
         * texels; it does not swap red and blue.  This path has no shader to
         * fix a channel order, so a window that cannot take the guest format
         * gets the ordinary path instead of a colour-swapped image. */
        PP_LOG("screen: window does not offer guest format %d (first %d)",
               (int)g_guestFormat, (int)formats[0].format);
        destroy_screen();
        return false;
    }

    /* Ask for the requested mode, but never create an unsupported one.  FIFO
     * is mandatory for every surface, so it is both the default and the
     * fallback. */
    const VkPresentModeKHR requestedMode = requested_present_mode();
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    bool modeSupported = requestedMode == VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkPresentModeKHR> presentModes;
    if (g_surface.getPresentModes) {
        uint32_t modeCount = 0;
        VkResult status = g_surface.getPresentModes(
            g_phys, g_screenSurface, &modeCount, nullptr);
        if (status == VK_SUCCESS && modeCount) {
            presentModes.resize(modeCount);
            status = g_surface.getPresentModes(g_phys, g_screenSurface,
                                               &modeCount,
                                               presentModes.data());
            if (status == VK_SUCCESS || status == VK_INCOMPLETE) {
                presentModes.resize(modeCount);
                for (size_t i = 0; i < presentModes.size(); ++i) {
                    if (presentModes[i] == requestedMode) {
                        modeSupported = true;
                        break;
                    }
                }
            } else {
                presentModes.clear();
            }
        }
    }
    if (modeSupported) {
        presentMode = requestedMode;
    } else if (requestedMode != VK_PRESENT_MODE_FIFO_KHR) {
        PP_LOG("screen: present mode %s unsupported, using fifo",
               present_mode_name(requestedMode));
    }
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    for (size_t i = 0; i < presentModes.size(); ++i) {
        PP_LOG("screen: present mode[%u]=%s", (unsigned)i,
               present_mode_name(presentModes[i]));
    }
#endif

    /* Buffering adds images above the surface minimum.  The cap is applied
     * after the addition; a maxImageCount of 0 means "no limit". */
    const uint32_t extraImages = requested_extra_images();
    uint32_t imageCount = caps.minImageCount ? caps.minImageCount : 2;
    if (extraImages) {
        const uint64_t desired = static_cast<uint64_t>(imageCount) +
                                 static_cast<uint64_t>(extraImages);
        imageCount = desired > 0xFFFFFFFFu
                        ? 0xFFFFFFFFu
                        : static_cast<uint32_t>(desired);
    }
    if (caps.maxImageCount && imageCount > caps.maxImageCount)
        imageCount = caps.maxImageCount;
    if (!imageCount) imageCount = 1;

    VkSwapchainCreateInfoKHR swapInfo;
    std::memset(&swapInfo, 0, sizeof swapInfo);
    swapInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swapInfo.surface = g_screenSurface;
    swapInfo.minImageCount = imageCount;
    swapInfo.imageFormat = chosen.format;
    swapInfo.imageColorSpace = chosen.colorSpace;
    swapInfo.imageExtent = extent;
    swapInfo.imageArrayLayers = 1;
    /* TRANSFER_DST alone is not enough on Android: without COLOR_ATTACHMENT
     * the WSI does not add AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT and the
     * compositor scans out a black buffer even though the blit succeeded.
     * The as-built host asks for COLOR_ATTACHMENT | TRANSFER_SRC. */
    swapInfo.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swapInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* The guest image is blitted without rotating it, exactly like DXVK's own
     * direct present.  The SurfaceView's rotation belongs to the compositor,
     * so the screen swap chain must not claim the content is already rotated.
     * Using caps.currentTransform here (ROTATE_270 on this device) told the
     * WSI that the landscape image was pre-rotated; the compositor then
     * rotated the whole layer out of view and the integer scaler looked
     * black even though the magenta clear was visible. */
    swapInfo.preTransform =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : caps.currentTransform;
    swapInfo.compositeAlpha = pick_composite_alpha(caps.supportedCompositeAlpha);
    swapInfo.presentMode = presentMode;
    swapInfo.clipped = VK_TRUE;
    swapInfo.oldSwapchain = VK_NULL_HANDLE;

    /* The handle is undefined after a failed create; clearing it keeps the
     * FIFO retry and destroy_screen() from acting on a stale value. */
    g_screenSwapchain = VK_NULL_HANDLE;
    VkResult createStatus =
        g_dev.createSwapchain(g_device, &swapInfo, nullptr, &g_screenSwapchain);
    if (createStatus != VK_SUCCESS && presentMode != VK_PRESENT_MODE_FIFO_KHR) {
        /* The query said the mode was supported, but the driver can still
         * reject it.  A FIFO retry keeps the game visible instead of retiring
         * the whole pass. */
        PP_LOG("screen: swapchain create failed in mode %s, retrying fifo",
               present_mode_name(presentMode));
        g_screenSwapchain = VK_NULL_HANDLE;
        swapInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        presentMode = VK_PRESENT_MODE_FIFO_KHR;
        createStatus =
            g_dev.createSwapchain(g_device, &swapInfo, nullptr,
                                  &g_screenSwapchain);
    }
    if (createStatus != VK_SUCCESS) {
        PP_LOG("screen: swapchain create failed %ux%u format=%d", extent.width,
               extent.height, (int)chosen.format);
        destroy_screen();
        return false;
    }

    uint32_t count = 0;
    g_dev.getSwapchainImages(g_device, g_screenSwapchain, &count, nullptr);
    g_screenImages.resize(count);
    if (count) {
        g_dev.getSwapchainImages(g_device, g_screenSwapchain, &count,
                                 g_screenImages.data());
        g_screenImages.resize(count);
    }
    if (g_screenImages.empty()) {
        PP_LOG("screen: no images");
        destroy_screen();
        return false;
    }

    std::vector<VkSemaphore> screenDone(g_screenImages.size(), VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semInfo;
    std::memset(&semInfo, 0, sizeof semInfo);
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (size_t i = 0; i < screenDone.size(); ++i) {
        if (g_dev.createSemaphore(g_device, &semInfo, nullptr,
                                  &screenDone[i]) != VK_SUCCESS) {
            PP_LOG("screen: semaphore create failed at image %u",
                   (unsigned)i);
            for (size_t j = 0; j < screenDone.size(); ++j) {
                if (screenDone[j])
                    g_dev.destroySemaphore(g_device, screenDone[j], nullptr);
            }
            destroy_screen();
            return false;
        }
    }
    g_screenImageDone = std::move(screenDone);

    g_screenWindow = window;
    g_screenExtent = extent;
    g_screenFormat = chosen.format;

    PP_LOG("screen: created %ux%u format=%d images=%u (wanted %ux%u mode=%s)",
           extent.width, extent.height, (int)chosen.format,
           (unsigned)g_screenImages.size(), wantW, wantH,
           present_mode_name(presentMode));
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    PP_LOG("screen: create params usage=0x%x preTransform=0x%x composite=0x%x "
           "minImages=%u extra=%u requested=%s actual=%s extent=%ux%u fmt=%d "
           "capsTransform=0x%x supportedTransforms=0x%x alphaSupport=0x%x",
           (unsigned)swapInfo.imageUsage, (unsigned)swapInfo.preTransform,
           (unsigned)swapInfo.compositeAlpha, (unsigned)imageCount,
           (unsigned)extraImages, present_mode_name(requestedMode),
           present_mode_name(swapInfo.presentMode), extent.width, extent.height,
           (int)chosen.format, (unsigned)caps.currentTransform,
           (unsigned)caps.supportedTransforms,
           (unsigned)caps.supportedCompositeAlpha);
#endif
    return true;
}

/* One semaphore per guest swap-chain image.  The submit signals the one whose
 * image DXVK is presenting; that present waits on it.  Reusing the same image
 * implies its previous present completed, so the wait was consumed. */
bool ensure_guest_semaphores()
{
    if (g_guestImages.empty()) return false;
    if (g_guestImageDone.size() >= g_guestImages.size()) return true;

    std::vector<VkSemaphore> done(g_guestImages.size(), VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semInfo;
    std::memset(&semInfo, 0, sizeof semInfo);
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (size_t i = 0; i < done.size(); ++i) {
        if (g_dev.createSemaphore(g_device, &semInfo, nullptr, &done[i]) !=
            VK_SUCCESS) {
            PP_LOG("guest: semaphore create failed at image %u", (unsigned)i);
            for (size_t j = 0; j < done.size(); ++j) {
                if (done[j])
                    g_dev.destroySemaphore(g_device, done[j], nullptr);
            }
            return false;
        }
    }
    retire_semaphores(g_guestImageDone);
    g_guestImageDone = std::move(done);
    return true;
}

/* ---------------------------------------------------------- recording ---- */

VkImageMemoryBarrier image_barrier(VkImage image, VkImageLayout from,
                                   VkImageLayout to, VkAccessFlags srcAccess,
                                   VkAccessFlags dstAccess)
{
    VkImageMemoryBarrier barrier;
    std::memset(&barrier, 0, sizeof barrier);
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    return barrier;
}

/* ------------------------------------------------------------- present ---- */

PFN_vkQueuePresentKHR real_present()
{
    if (!g_dev.queuePresent && g_realGdpa && g_device) {
        g_dev.queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(
            g_realGdpa(g_device, "vkQueuePresentKHR"));
    }
    return g_dev.queuePresent;
}

void destroy_direct_aa_objects()
{
    if (g_device && g_dev.deviceWaitIdle) g_dev.deviceWaitIdle(g_device);
    if (g_device && g_dev.destroyFence && g_directFence) {
        g_dev.destroyFence(g_device, g_directFence, nullptr);
    }
    g_directFence = VK_NULL_HANDLE;
    g_directFencePending = false;

    if (g_device && g_dev.destroyCommandPool && g_directPool) {
        g_dev.destroyCommandPool(g_device, g_directPool, nullptr);
    }
    g_directPool = VK_NULL_HANDLE;
    g_directCmd = VK_NULL_HANDLE;

    if (g_device && g_dev.destroySemaphore) {
        for (VkSemaphore semaphore : g_directImageDone) {
            if (semaphore)
                g_dev.destroySemaphore(g_device, semaphore, nullptr);
        }
    }
    g_directImageDone.clear();
}

#include "present_pass_direct_aa.h"

/* --------------------------------------------------------- swap chains ---- */

PFN_vkCreateSwapchainKHR real_create_swapchain()
{
    if (!g_dev.createSwapchain && g_realGdpa && g_device) {
        g_dev.createSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(
            g_realGdpa(g_device, "vkCreateSwapchainKHR"));
    }
    return g_dev.createSwapchain;
}

/* Record the swap chain DXVK renders the guest frame into and hand its images
 * to the AA tracker.  These images are created by DXVK, not by vkCreateImage,
 * so this is the only place that can map a rendered view back to an image;
 * without it the 3D target is unknown and every flush is a silent no-op.  The
 * active (reader) path did this and the dormant path did not, which is why AA
 * only ever worked on the half-grid presentation. */
static void note_guest_swapchain(VkDevice device, VkSwapchainKHR swapchain,
                                 VkFormat format, uint32_t width,
                                 uint32_t height, VkImageUsageFlags usage)
{
    if (!swapchain || !width || !height || format == VK_FORMAT_UNDEFINED)
        return;

    /* A new chain invalidates the image-index-to-semaphore mapping used by the
     * direct AA path.  DXVK rebuilds its presenter with the device idle, so
     * waiting here is safe and keeps an old chain's wait from being recycled
     * for a different image. */
    if (g_directPool) destroy_direct_aa_objects();

    /* The reader must not be recreated while this chain references its
     * buffers (K-2).  Set conservatively: a chain outside the reader also
     * only blocks an optimization that is already done by now. */
    wc3_present_target_note_guest_swapchain(1);

    g_guestSwapchain = swapchain;
    g_guestExtent.width = width;
    g_guestExtent.height = height;
    g_guestFormat = format;
    g_guestUsage = usage;

    if (device == g_device && g_realGdpa) {
        /* AA needs the physical device's memory types on every path.  This
         * swap chain is created on the direct and native paths too, while the
         * presenter's own activation only runs for the reader, so attach here
         * rather than from activate_pass(). */
        PFN_vkGetPhysicalDeviceMemoryProperties memProps = nullptr;
        if (g_realGipa && g_instance) {
            memProps =
                reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
                    g_realGipa(g_instance,
                               "vkGetPhysicalDeviceMemoryProperties"));
        }
        wc3_aa_set_device(g_device, g_realGdpa, g_phys, memProps, width,
                          height);
        /* The grid pass samples guest images, and this chain may recycle the
         * handles the previous one used.  Prepare builds the pipeline once;
         * later calls are a device/format check. */
        if (wc3_present_target_half_grid()) {
            wc3_grid_flush_sources();
            wc3_grid_prepare(g_device, g_realGdpa, format);
        }
    }

    if (!g_dev.getSwapchainImages) load_device_fns();
    uint32_t count = 0;
    g_guestImages.clear();
    if (g_dev.getSwapchainImages) {
        g_dev.getSwapchainImages(device, swapchain, &count, nullptr);
        g_guestImages.resize(count);
        if (count) {
            g_dev.getSwapchainImages(device, swapchain, &count,
                                     g_guestImages.data());
            g_guestImages.resize(count);
        }
    }
    if (!g_guestImages.empty())
        wc3_aa_note_swapchain_images(g_guestImages.data(),
                                     (uint32_t)g_guestImages.size(), format,
                                     width, height, usage);
}

VKAPI_ATTR VkResult VKAPI_CALL
pp_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                        const VkAllocationCallbacks *alloc,
                        VkSwapchainKHR *swapchain)
{
    PFN_vkCreateSwapchainKHR real = real_create_swapchain();
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;

    if (g_reapPending) {
        g_reapPending = false;
        wc3_present_target_reap();
    }

    if (!info || !swapchain) return real(device, info, alloc, swapchain);

    if (!wc3_present_target_active()) {
        /* DXVK is going back to the real window.  Our screen swap chain is a
         * second consumer of that same window, so destroy it before DXVK's
         * swap chain starts using the window's buffer queue.  DXVK is idle
         * here (presenter rebuild waits for the device). */
        if (g_screenSwapchain) {
            PP_LOG("target inactive: destroy screen swap chain");
            destroy_screen();
        }
        /* The pass is dormant: this is the final swap chain.  Apply the
         * product present mode and buffering here rather than forcing a 1:1
         * pass.  Unsupported modes become FIFO; a driver rejection of a
         * queried mode gets one FIFO retry. */
        /* The dormant path can be reached before any device function was
         * loaded; the helper below resolves what it needs. */
        load_device_fns();
        if (load_surface_fns()) {
            VkSwapchainCreateInfoKHR direct;
            if (apply_direct_screen_settings(info, &direct)) {
                /* Present-time AA reads the finished WSI image (TRANSFER_SRC)
                 * and, when the driver allows it, writes the filtered frame
                 * back into that same image instead of copying it in from a
                 * scratch target (COLOR_ATTACHMENT).  Ask for both and drop
                 * them one at a time: a surface that rejects either falls back
                 * to the untouched DXVK chain rather than failing the device. */
                const VkImageUsageFlags originalUsage = direct.imageUsage;
                const bool addAaUsage = wc3_aa_present_wanted() != 0;
                if (addAaUsage)
                    direct.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                VkResult directResult = real(device, &direct, alloc, swapchain);
                if (directResult != VK_SUCCESS && addAaUsage) {
                    PP_LOG("direct: swapchain rejected COLOR_ATTACHMENT (%d), "
                           "retrying without in-place AA", (int)directResult);
                    direct.imageUsage =
                        originalUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    directResult = real(device, &direct, alloc, swapchain);
                }
                if (directResult != VK_SUCCESS && addAaUsage) {
                    PP_LOG("direct: swapchain rejected TRANSFER_SRC (%d), "
                           "retrying without AA", (int)directResult);
                    direct.imageUsage = originalUsage;
                    directResult = real(device, &direct, alloc, swapchain);
                }
                if (directResult != VK_SUCCESS &&
                    direct.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
                    PP_LOG("direct: swapchain create failed %d in mode %s, "
                           "retrying fifo",
                           (int)directResult, present_mode_name(
                                                  direct.presentMode));
                    direct.presentMode = VK_PRESENT_MODE_FIFO_KHR;
                    directResult = real(device, &direct, alloc, swapchain);
                }
                if (directResult == VK_SUCCESS) {
                    note_guest_swapchain(device, *swapchain, direct.imageFormat,
                                         direct.imageExtent.width,
                                         direct.imageExtent.height,
                                         direct.imageUsage);
                }
                return directResult;
            }
        }
        {
            VkSwapchainCreateInfoKHR create = *info;
            const bool addAaUsage = wc3_aa_present_wanted() != 0;
            if (addAaUsage)
                create.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            VkResult r = real(device, &create, alloc, swapchain);
            if (r != VK_SUCCESS && addAaUsage) {
                PP_LOG("direct: untuned swapchain rejected COLOR_ATTACHMENT "
                       "(%d), retrying without in-place AA", (int)r);
                create.imageUsage =
                    info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                r = real(device, &create, alloc, swapchain);
            }
            if (r != VK_SUCCESS && addAaUsage) {
                PP_LOG("direct: untuned swapchain rejected TRANSFER_SRC (%d), "
                       "retrying without AA", (int)r);
                create.imageUsage = info->imageUsage;
                r = real(device, &create, alloc, swapchain);
            }
            if (r == VK_SUCCESS)
                note_guest_swapchain(device, *swapchain, create.imageFormat,
                                     create.imageExtent.width,
                                     create.imageExtent.height,
                                     create.imageUsage);
            return r;
        }
    }

    if (!g_ready.load(std::memory_order_acquire) && !activate_pass(false)) {
        /* The target cannot be displayed on this device.  Unpublish it but do
         * not delete the reader yet: DXVK is about to create a swap chain on
         * it and the generation change makes the next Present rebuild on the
         * real window.  The reader is reaped after that presenter's swap chain
         * and surface are gone. */
        PP_LOG("late activation failed: retiring target");
        g_guestSwapchain = VK_NULL_HANDLE;
        g_guestImages.clear();
        wc3_present_target_retire();
        return real(device, info, alloc, swapchain);
    }

    /* The pass reads the guest image, so DXVK's swap chain needs TRANSFER_SRC
     * on top of whatever it asked for.  At boot the producer probe checked that
     * the surface advertises it; a target started at runtime skipped that probe
     * because DXVK's VkSurface already exists, so a rejected creation is
     * handled here by retrying exactly what DXVK asked for and returning the
     * next Present to the real window. */
    const bool addedTransferSrc =
        (info->imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0;
    const bool addedColorAttachment =
        wc3_aa_present_wanted() != 0 &&
        (info->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0;
    /* SAMPLED lets the filter read the finished frame where it lies instead of
     * copying it into its own scratch image, which is one full-frame transfer
     * pair less per presented frame.  Asked for together with the rest and
     * dropped again on rejection, because a surface that refuses it can still
     * run the copy path. */
    const bool addedSampled =
        wc3_aa_present_wanted() != 0 &&
        (info->imageUsage & VK_IMAGE_USAGE_SAMPLED_BIT) == 0;
    VkSwapchainCreateInfoKHR create = *info;
    create.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (addedColorAttachment)
        create.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (addedSampled) create.imageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;

    VkResult result = real(device, &create, alloc, swapchain);
    if (result != VK_SUCCESS && addedSampled) {
        PP_LOG("guest swapchain rejected SAMPLED (%d), retrying without "
               "direct sampling", (int)result);
        create.imageUsage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_SAMPLED_BIT;
        result = real(device, &create, alloc, swapchain);
    }
    if (result != VK_SUCCESS && addedColorAttachment) {
        /* The pass only needs TRANSFER_SRC; COLOR_ATTACHMENT is what lets AA
         * write its result straight into the presented image. */
        PP_LOG("guest swapchain rejected COLOR_ATTACHMENT (%d), retrying "
               "without in-place AA", (int)result);
        create.imageUsage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        result = real(device, &create, alloc, swapchain);
    }
    if (result != VK_SUCCESS && addedTransferSrc) {
        PP_LOG("guest swapchain rejected TRANSFER_SRC (%d), retrying direct",
               (int)result);
        result = real(device, info, alloc, swapchain);
        if (result == VK_SUCCESS) {
            g_guestSwapchain = VK_NULL_HANDLE;
            g_guestImages.clear();
            g_ready.store(0, std::memory_order_release);
            wc3_present_target_retire();
        }
        return result;
    }
    if (result != VK_SUCCESS) return result;

    note_guest_swapchain(device, *swapchain, create.imageFormat,
                         create.imageExtent.width, create.imageExtent.height,
                         create.imageUsage);

    /* The old guest images are gone.  Their semaphores may still be waited on
     * by a present that was queued before this swap-chain recreation, so park
     * them and create a fresh set for the new image indices. */
    retire_semaphores(g_guestImageDone);
    if (!ensure_guest_semaphores()) {
        PP_LOG("guest: present semaphores unavailable");
        g_ready.store(0, std::memory_order_release);
        wc3_present_target_retire();
    }

    PP_LOG("guest swapchain %ux%u format=%d images=%u usage=0x%x",
           create.imageExtent.width, create.imageExtent.height,
           (int)create.imageFormat, (unsigned)g_guestImages.size(),
           (unsigned)create.imageUsage);
    return result;
}

VKAPI_ATTR void VKAPI_CALL
pp_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                         const VkAllocationCallbacks *alloc)
{
    /* The wrapper is installed even while the target is dormant, so resolve
     * the real entry point lazily instead of assuming load_device_fns ran. */
    PFN_vkDestroySwapchainKHR real = g_dev.destroySwapchain;
    if (!real && g_realGdpa && device) {
        real = reinterpret_cast<PFN_vkDestroySwapchainKHR>(
            g_realGdpa(device, "vkDestroySwapchainKHR"));
        g_dev.destroySwapchain = real;
    }

    if (swapchain && swapchain == g_guestSwapchain) {
        g_guestSwapchain = VK_NULL_HANDLE;
        wc3_present_target_note_guest_swapchain(0);
        g_guestImages.clear();
        g_guestUsage = 0;
        retire_semaphores(g_guestImageDone);
        /* Forget the AA and grid views of these images: the handles can be
         * recycled by the next chain and must not keep resolving to a stale
         * target. */
        wc3_aa_note_swapchain_images(nullptr, 0, VK_FORMAT_UNDEFINED, 0, 0, 0);
        wc3_grid_flush_sources();
    }
    if (real) real(device, swapchain, alloc);

    /* Do not reap here: this runs before the presenter destroys its surface,
     * which still holds the reader's ANativeWindow.  The next
     * vkCreateSwapchainKHR (or vkDestroyDevice) does it after teardown. */
    g_reapPending = true;
}

VKAPI_ATTR void VKAPI_CALL
pp_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc)
{
    /* Resolve the real entry point before any state is cleared: afterwards
     * there is no device left to ask. */
    PFN_vkDestroyDevice destroy = nullptr;
    if (g_realGdpa && device) {
        destroy = reinterpret_cast<PFN_vkDestroyDevice>(
            g_realGdpa(device, "vkDestroyDevice"));
    }

    if (device && device == g_device) {
        g_ready.store(0, std::memory_order_release);
        /* The device is going away, so wait for the last frame instead of
         * leaking in-flight work. */
        if (g_dev.deviceWaitIdle) g_dev.deviceWaitIdle(device);

        destroy_screen();
        destroy_direct_aa_objects();
        wc3_aa_shutdown(device);
        wc3_grid_shutdown(device);

        if (g_pool && g_dev.destroyCommandPool)
            g_dev.destroyCommandPool(device, g_pool, nullptr);
        g_pool = VK_NULL_HANDLE;

        /* The device is idle, so every retired per-image semaphore is safe to
         * free now.  Current guest semaphores join the same list. */
        retire_semaphores(g_guestImageDone);
        retire_semaphores(g_screenImageDone);
        destroy_semaphores_now(g_retiredSemaphores);

        for (uint32_t i = 0; i < kFrames; ++i) {
            if (g_dev.destroySemaphore && g_slots[i].imageReady) {
                g_dev.destroySemaphore(device, g_slots[i].imageReady, nullptr);
                g_slots[i].imageReady = VK_NULL_HANDLE;
            }
            if (g_dev.destroyFence && g_slots[i].fence) {
                g_dev.destroyFence(device, g_slots[i].fence, nullptr);
                g_slots[i].fence = VK_NULL_HANDLE;
            }
            g_slots[i].submitted = false;
            g_slots[i].cmd = VK_NULL_HANDLE;
        }

        g_guestSwapchain = VK_NULL_HANDLE;
        g_guestImages.clear();
        /* The device is idle and going away: readers retired for a swap chain
         * that is already destroyed (or is about to be) are safe to free. */
        wc3_present_target_reap();
        g_device = VK_NULL_HANDLE;
        g_phys = VK_NULL_HANDLE;
    }

    if (destroy) destroy(device, alloc);
}

/* ------------------------------------------------------------ bootstrap ---- */

bool probe(VkPhysicalDevice physical, uint32_t guestW, uint32_t guestH,
           bool checkProducer)
{
    (void)physical;

    const Wc3Platform *platform = platform_or_null();

    if (checkProducer) {
        ANativeWindow *producer = wc3_present_target_window();
        if (!producer) {
            PP_LOG("probe: no producer window");
            return false;
        }
        if (!probe_surface(producer, guestW, guestH, true)) return false;
    }

    uintptr_t window = 0;
    if (surface_acquire(platform, &window) != 0 || !window) {
        PP_LOG("probe: no screen window");
        return false;
    }
    ANativeWindow *native = reinterpret_cast<ANativeWindow *>(window);
    /* Probe the extent the pass will actually ask the screen swap chain for.
     * In grid mode that is the full surface; in the general path it is the
     * guest extent.  Setting the geometry first matters because Android WSI
     * commonly reports currentExtent == minImageExtent == the window buffer
     * size; probing a 1200x540 target while the window is still 2400x1080
     * fails the minImageExtent check even though create_screen would resize
     * the window before creating the surface. */
    uint32_t targetW = guestW;
    uint32_t targetH = guestH;
    uint32_t surfaceW = 0;
    uint32_t surfaceH = 0;
    if (wc3_present_target_surface_extent(&surfaceW, &surfaceH) && surfaceW &&
        surfaceH) {
        const PresentScalePlan plan =
            present_scale_plan(guestW, guestH, surfaceW, surfaceH,
                               wc3_present_target_half_grid());
        targetW = plan.target_w;
        targetH = plan.target_h;
    }
    [[maybe_unused]] const int rc = ANativeWindow_setBuffersGeometry(
        native, (int32_t)targetW, (int32_t)targetH, WINDOW_FORMAT_RGBA_8888);
    PP_LOG("probe: window geometry target=%ux%u guest=%ux%u surface=%ux%u "
           "rc=%d live=%dx%d",
           targetW, targetH, guestW, guestH, surfaceW, surfaceH, rc,
           ANativeWindow_getWidth(native), ANativeWindow_getHeight(native));
    const bool screenOk = probe_surface(native, targetW, targetH, false);
    surface_release(platform, window);
    return screenOk;
}

/* Finish the pass on an existing device.  Called either at device creation or,
 * for a target that was dormant at boot, from the first swap chain creation
 * after a runtime mode change.  Runs on the guest render thread in both cases,
 * so it never races a present. */
bool activate_pass(bool checkProducer)
{
    if (g_ready.load(std::memory_order_acquire)) return true;
    if (!g_device || !g_realGdpa) {
        PP_LOG("activate: no device/gdpa");
        return false;
    }

    uint32_t guestW = 0;
    uint32_t guestH = 0;
    if (!wc3_present_target_extent(&guestW, &guestH)) {
        PP_LOG("activate: no target extent");
        return false;
    }

    if (!load_surface_fns() || !load_device_fns()) {
        PP_LOG("activate: entry points missing");
        return false;
    }

    /* Depth-gated AA runs on the same device.  It needs the physical device's
     * memory types to place its scratch images; failure only disables AA.
     * The pipelines are built later, in pp_vkCreateSwapchainKHR, because the
     * format of the guest swap chain is only known there. */
    wc3_aa_set_memory_properties(
        g_phys,
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            g_realGipa(g_instance, "vkGetPhysicalDeviceMemoryProperties")));

    if (!probe(g_phys, guestW, guestH, checkProducer)) {
        PP_LOG("activate: probe rejected");
        return false;
    }

    if (!create_device_objects()) {
        PP_LOG("activate: device objects failed");
        return false;
    }

    g_ready.store(1, std::memory_order_release);
    PP_LOG("device: ready guest=%ux%u queueFamily=%u halfGrid=%d", guestW, guestH,
           g_queueFamily, wc3_present_target_half_grid());
    return true;
}

void on_device_created(VkPhysicalDevice physical, VkDevice device,
                       const VkDeviceCreateInfo *info)
{
    g_phys = physical;
    g_device = device;

    /* DXVK asks for vkGetDeviceProcAddr only after vkCreateDevice returns, but
     * activation runs here, inside the create call.  Resolve the real device
     * entry point from the instance now; otherwise load_device_fns() sees a
     * null g_realGdpa and the whole pass is rejected before the first frame. */
    if (!g_realGdpa && g_realGipa && g_instance) {
        g_realGdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            g_realGipa(g_instance, "vkGetDeviceProcAddr"));
        PP_LOG("device: resolved gdpa at creation (%p)",
               reinterpret_cast<void *>(g_realGdpa));
    }

    g_queueFamily = 0;
    if (info && info->queueCreateInfoCount && info->pQueueCreateInfos)
        g_queueFamily = info->pQueueCreateInfos[0].queueFamilyIndex;

    if (!wc3_present_target_active()) {
        /* Native resolution: the target is deliberately unpublished and DXVK
         * presents into the real window.  Keep the device so a later mode
         * change can activate the pass without another device creation. */
        PP_LOG("device: pass dormant (direct window)");
        return;
    }

    if (!activate_pass(true)) {
        /* Fail safe: hand DXVK the real window again.  No guest swap chain
         * exists yet, so deleting the producer here is safe. */
        PP_LOG("device: activation rejected, falling back to the real window");
        wc3_present_target_stop();
    }
}

VKAPI_ATTR VkResult VKAPI_CALL
pp_vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                  const VkAllocationCallbacks *alloc, VkDevice *device)
{
    auto real = reinterpret_cast<PFN_vkCreateDevice>(instance_fn("vkCreateDevice"));
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;

    const VkResult result = real(physical, info, alloc, device);
    if (result == VK_SUCCESS && device && *device)
        on_device_created(physical, *device, info);
    return result;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pp_gdpa(VkDevice device,
                                                const char *name)
{
    if (!g_realGdpa) return nullptr;
    const PFN_vkVoidFunction fn = g_realGdpa(device, name);
    if (!name || !fn) return fn;

    /* Depth-gated AA installs its own entry-point wrappers (image views,
     * framebuffers, render passes, begin-render-pass) before the present
     * pass' own hooks. */
    PFN_vkVoidFunction aa = wc3_aa_wrap_device_proc(name, fn);
    if (aa != fn) return aa;

    if (std::strcmp(name, "vkQueuePresentKHR") == 0) {
        g_dev.queuePresent = reinterpret_cast<PFN_vkQueuePresentKHR>(fn);
        return reinterpret_cast<PFN_vkVoidFunction>(pp_vkQueuePresentKHR);
    }
    if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) {
        g_dev.createSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(fn);
        return reinterpret_cast<PFN_vkVoidFunction>(pp_vkCreateSwapchainKHR);
    }
    if (std::strcmp(name, "vkDestroySwapchainKHR") == 0) {
        g_dev.destroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(fn);
        return reinterpret_cast<PFN_vkVoidFunction>(pp_vkDestroySwapchainKHR);
    }
    if (std::strcmp(name, "vkDestroyDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(pp_vkDestroyDevice);
    return fn;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pp_gipa(VkInstance instance,
                                                const char *name)
{
    if (!g_realGipa) return nullptr;
    if (instance) g_instance = instance;
    if (!name) return g_realGipa(instance, name);

    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
        if (!g_realGdpa && instance) {
            g_realGdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                g_realGipa(instance, "vkGetDeviceProcAddr"));
        }
        return g_realGdpa ? reinterpret_cast<PFN_vkVoidFunction>(pp_gdpa)
                          : nullptr;
    }
    if (std::strcmp(name, "vkCreateDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(pp_vkCreateDevice);

    return g_realGipa(instance, name);
}

}  /* namespace */

extern "C" PFN_vkGetInstanceProcAddr
wc3_present_pass_wrap_gipa(PFN_vkGetInstanceProcAddr real_gipa)
{
    if (!real_gipa) return real_gipa;

    /* Installed even when the target is dormant at boot: a resolution change
     * may start it later, and DXVK caches the device entry points.  While no
     * target is published every hook forwards to the real entry point, so the
     * direct path is the ordinary DXVK path plus one branch. */
    g_realGipa = real_gipa;

    uint32_t width = 0;
    uint32_t height = 0;
    if (wc3_present_target_extent(&width, &height)) {
        PP_LOG("installed for guest %ux%u", width, height);
    } else {
        PP_LOG("installed dormant (direct window)");
    }
    return pp_gipa;
}

extern "C" int wc3_present_pass_active(void)
{
    return g_ready.load(std::memory_order_acquire);
}

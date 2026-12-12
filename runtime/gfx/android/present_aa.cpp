/*
 * present_aa.cpp - fullscreen FXAA/SMAA post-process.
 *
 * FXAA or SMAA is applied once to the finished guest swap-chain image in the
 * present pass, immediately before that image is scaled to the screen.  The
 * image is the final composite of the 3D scene and the 2D UI, so this is the
 * only frame boundary the filter needs: there is no in-frame scope tracking,
 * no 3D/2D boundary detection, and no work multiplied by DXVK's render-pass
 * count.
 *
 * AA is off by default (WC3_AA_MODE=off).  Any failure at preparation or
 * recording keeps the ordinary exact path active.
 */
#include "present_aa.h"

#include "aa_scale.h"
#include "aa_shaders.h"
#include "present_target.h"
#include "wc3_debug.h"

#include <vulkan/vulkan.h>
#include <android/log.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define AA_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3aa", __VA_ARGS__)
#else
#define AA_LOG(...) ((void)0)
#endif

namespace {

/* ------------------------------------------------------------------ fns -- */

struct Fns {
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateFramebuffer createFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer destroyFramebuffer = nullptr;
    PFN_vkCreateRenderPass createRenderPass = nullptr;
    PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRenderingKHR cmdBeginRendering = nullptr;
    PFN_vkCmdEndRenderingKHR cmdEndRendering = nullptr;

    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements getImageMemReq = nullptr;
    PFN_vkGetImageSubresourceLayout getImageSubresLayout = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;

    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufferMemReq = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;

    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateDescriptorSetLayout createDescLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDescLayout = nullptr;
    PFN_vkCreateDescriptorPool createDescPool = nullptr;
    PFN_vkDestroyDescriptorPool destroyDescPool = nullptr;
    PFN_vkAllocateDescriptorSets allocDescSets = nullptr;
    PFN_vkUpdateDescriptorSets updateDescSets = nullptr;

    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines createPipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;

    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyImage cmdCopyImage = nullptr;
    PFN_vkCmdEndRenderPass cmdEndRp = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescSets = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdSetViewport cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor cmdSetScissor = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;

    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
};

Fns g_fn;

uint32_t g_memoryTypes[32] = {};
PFN_vkGetPhysicalDeviceMemoryProperties g_getMemProps = nullptr;
VkPhysicalDevice g_physical = VK_NULL_HANDLE;

/* AA is a present-time filter only.  One mode, one switch. */
enum Mode { AA_OFF = 0, AA_FXAA = 1, AA_SMAA = 2 };
Mode g_mode = AA_OFF;
Mode g_modeRequested = AA_OFF;
bool g_modeLoaded = false;
std::atomic<bool> g_aaWanted{false};
bool g_aaFailed = false;
/* 1 while the D3D9 bridge reports that it is building the mask for the
 * current device.  The post-process must never filter without a mask: the
 * guest's own Clear writes alpha 1 into the back buffer, so a filter running
 * over an unwritten mask reads "every pixel is a 3D layer" and touches the
 * whole screen, UI included - the one outcome the mode exists to prevent.
 * It is consulted per frame, so the bridge and this module cannot disagree
 * across a device recreation, a Reset or a game restart inside one process.
 * Set by wc3_aa_note_mask_armed(). */
std::atomic<bool> g_maskArmed{false};

/* Per-image view and framebuffer for writing the AA result straight into the
 * presented image.  Owned by this module, keyed by the swap-chain image
 * handle; flushed when the chain is destroyed, because the next chain can
 * recycle those handles.  g_inplaceAllowed says whether the current chain was
 * created with COLOR_ATTACHMENT at all. */
struct InplaceTarget {
    /* Format the cached view was created with.  A swap-chain image handle can
     * be recycled by a chain with another format; the view must not outlive
     * that. */
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageView view = VK_NULL_HANDLE;
    /* One framebuffer per render pass that ever used this image.  The screen
     * path rotates over several command-buffer slots and every slot owns its
     * own scratch set, so the render pass of a given image changes; replacing
     * the entry instead of adding one would destroy a framebuffer that an
     * earlier slot may still be executing.  Bounded by images x slots. */
    std::unordered_map<VkRenderPass, VkFramebuffer> fbs;
};
std::unordered_map<VkImage, InplaceTarget> g_inplace;
bool g_inplaceAllowed = false;
/* Screen swap-chain images that receive the fused filter output (K-5).  Same
 * shape as g_inplace but a separate cache: it is flushed when the pass
 * destroys its own screen chain, not when the guest chain changes, and the
 * extent of these images is the surface target, not the guest mode. */
std::unordered_map<VkImage, InplaceTarget> g_scaledDst;
/* Whether the current chain was created with SAMPLED as well.  Then the
 * filter can read the finished frame where it lies and the full-frame copy
 * into g_res.srcColor disappears for as long as the chain lives. */
bool g_sampleable = false;

/* ---------------------------------------------------------------- state --- */

VkDevice g_device = VK_NULL_HANDLE;
PFN_vkGetDeviceProcAddr g_gdpa = nullptr;
VkFormat g_colorFormat = VK_FORMAT_UNDEFINED;
uint32_t g_width = 0, g_height = 0;
/* Reference extent DXVK's swap chain was created at.  It is a fallback only;
 * the filter always runs at the size it is handed (the guest image's). */
uint32_t g_targetW = 0, g_targetH = 0;

struct Img {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

struct Pass {
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    /* The SMAA edges shader discards non-edge fragments, so its target must
     * be cleared first; LOAD_OP_DONT_CARE would leave undefined texels that
     * the weights pass then reads as edges everywhere. */
    bool clear = false;
    /* False when the pipeline layout is shared with another pass.  The
     * in-place variant mirrors an existing pass and reuses its layout and
     * descriptor set, so destroying it must not take those with it. */
    bool ownsPl = true;
    /* True for the scaled mirrors: they render at the screen target extent,
     * which is not known when the pipeline is built, so viewport and scissor
     * are dynamic there and set per draw. */
    bool dynamicViewport = false;
};

struct Res {
    bool ready = false;
    /* One-time transitions of the SMAA lookup tables.  Per set, because the
     * lookup images are part of the set: a shared flag would claim a
     * transition that another set never recorded. */
    bool areaInit = false;
    bool searchInit = false;
    Img color;        /* AA result, TRANSFER_SRC when idle */
    Img srcColor;     /* copy of the finished frame; AA never samples the live target */
    Img edges;        /* SMAA edge texture */
    Img blend;        /* SMAA blending weights */
    Img area, search; /* SMAA reference textures, LINEAR/GENERAL */
    VkSampler linear = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl[4] = {};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkBuffer ubo = VK_NULL_HANDLE;
    VkDeviceMemory uboMem = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE;
    VkShaderModule fs[4] = {};
    Pass fxaa, edgesPass, weightsPass, blendPass;
    /* Which view descriptor set 0 of this set currently samples.  The sampled
     * path points it at a guest swap-chain image, the copy path at srcColor; a
     * chain that loses SAMPLED, or is destroyed, must not leave the set bound to
     * a view that no longer exists. */
    VkImageView srcBoundView = VK_NULL_HANDLE;
    /* Same shader, descriptor set and pipeline layout as fxaa/blendPass, but a
     * render pass whose initial layout is COLOR_ATTACHMENT_OPTIMAL.  The result
     * of the last pass is then written straight into the image that is about to
     * be presented, and the full-frame copy back disappears.  The per-image
     * framebuffers live in g_inplace because they are not ours to keep. */
    Pass fxaaInPlace, blendInPlace;
    /* Mirrors of the last pass that render into the screen image at the
     * scaled target extent instead of g_res.color at the guest extent.  The
     * filter output and the scale blit are then one pass (K-5).  Framebuffers
     * are per screen image and live in g_scaledDst. */
    Pass fxaaScaled, blendScaled;
} g_res;

/* One AA resource set per in-flight command buffer, keyed by the caller.
 *
 * The AA chain reads and writes its own images inside the command buffer of
 * the frame it belongs to.  Nothing orders that traffic against another
 * submission: Vulkan only orders submissions for memory that an explicit
 * dependency covers, and a tiled GPU overlaps them.  A set must therefore not
 * be overwritten while the command buffer that used it can still be running.
 *
 * Keying by guest image looked equivalent - a guest image is not acquired
 * again until its present completed - but the reader path exposes 12 images
 * while the table had 8 slots.  Four images never got a set and were presented
 * unfiltered, which is the FXAA/SMAA on-off flicker in half-grid mode.  The
 * guest image count belongs to the driver; the number of in-flight command
 * buffers belongs to the present pass.
 *
 * The present pass has kFrames command buffers and waits on the slot's fence
 * before recording into it again, so a set keyed by that slot is exclusive.
 * The direct WSI path has one fenced command buffer and uses its own key.  A
 * key is non-zero and stable for the lifetime of a command buffer.  A set that
 * cannot find a slot is not silently evicted: AA is skipped for that frame
 * instead of leaking a whole set.
 *
 * Four keys can exist: the three screen slots (1..3) and the direct slot
 * (kFrames + 1).  The bound is that count, not a guess: every extra slot would
 * be an image pair (and, for SMAA, an edge and a blend image) that can never be
 * built.  Raising kFrames in the present pass therefore has to raise this
 * constant with it. */
constexpr unsigned kScratchMax = 4;

struct Scratch {
    uint64_t key = 0;
    uint64_t stamp = 0;
    uint32_t w = 0, h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    Res res;
};
Scratch g_scratch[kScratchMax];
int g_activeSlot = -1;   /* slot whose Res is currently copied into g_res */
uint64_t g_scratchClock = 0;
unsigned g_scratchBuilds = 0;
/* Consecutive failed preparations.  One refusal, typically a transient
 * allocation failure at a new extent, must not disable AA for the rest of the
 * session; a persistent one must be named instead of hiding as "AA does
 * nothing". */
unsigned g_prepareFailures = 0;

/* Sets that are no longer referenced by a live command buffer plan, but may
 * still be read by a command buffer already submitted.  They are destroyed
 * only after a device wait, never by dropping the handles on the floor. */
std::vector<Res> g_retired;

bool pass_has_handles(const Pass &p)
{
    return p.rp != VK_NULL_HANDLE || p.fb != VK_NULL_HANDLE ||
           p.pl != VK_NULL_HANDLE || p.pipe != VK_NULL_HANDLE;
}

bool res_has_handles(const Res &r)
{
    if (r.ready || r.linear != VK_NULL_HANDLE || r.pool != VK_NULL_HANDLE ||
        r.ubo != VK_NULL_HANDLE || r.uboMem != VK_NULL_HANDLE ||
        r.vs != VK_NULL_HANDLE)
        return true;
    for (unsigned i = 0; i < 4; ++i)
        if (r.dsl[i] != VK_NULL_HANDLE || r.fs[i] != VK_NULL_HANDLE)
            return true;
    const Img *img[] = { &r.color, &r.srcColor, &r.edges,
                         &r.blend, &r.area,    &r.search };
    for (const Img *i : img)
        if (i->image != VK_NULL_HANDLE || i->memory != VK_NULL_HANDLE ||
            i->view != VK_NULL_HANDLE)
            return true;
    return pass_has_handles(r.fxaa) || pass_has_handles(r.edgesPass) ||
           pass_has_handles(r.weightsPass) || pass_has_handles(r.blendPass);
}

void destroy_img(Img &img)
{
    if (img.view != VK_NULL_HANDLE && g_fn.destroyImageView)
        g_fn.destroyImageView(g_device, img.view, nullptr);
    if (img.image != VK_NULL_HANDLE && g_fn.destroyImage)
        g_fn.destroyImage(g_device, img.image, nullptr);
    if (img.memory != VK_NULL_HANDLE && g_fn.freeMemory)
        g_fn.freeMemory(g_device, img.memory, nullptr);
    img = Img{};
}

void destroy_pass(Pass &p)
{
    if (p.pipe != VK_NULL_HANDLE && g_fn.destroyPipeline)
        g_fn.destroyPipeline(g_device, p.pipe, nullptr);
    if (p.pl != VK_NULL_HANDLE && p.ownsPl && g_fn.destroyPipelineLayout)
        g_fn.destroyPipelineLayout(g_device, p.pl, nullptr);
    if (p.fb != VK_NULL_HANDLE && g_fn.destroyFramebuffer)
        g_fn.destroyFramebuffer(g_device, p.fb, nullptr);
    if (p.rp != VK_NULL_HANDLE && g_fn.destroyRenderPass)
        g_fn.destroyRenderPass(g_device, p.rp, nullptr);
    p = Pass{};
}

void res_destroy(Res &r)
{
    if (g_device != VK_NULL_HANDLE) {
        destroy_pass(r.fxaa);
        destroy_pass(r.edgesPass);
        destroy_pass(r.weightsPass);
        destroy_pass(r.blendPass);
        destroy_pass(r.fxaaInPlace);
        destroy_pass(r.blendInPlace);
        destroy_pass(r.fxaaScaled);
        destroy_pass(r.blendScaled);

        /* The pool owns all four descriptor sets, including Pass::set. */
        if (r.pool != VK_NULL_HANDLE && g_fn.destroyDescPool)
            g_fn.destroyDescPool(g_device, r.pool, nullptr);
        if (g_fn.destroyDescLayout)
            for (unsigned i = 0; i < 4; ++i)
                if (r.dsl[i] != VK_NULL_HANDLE)
                    g_fn.destroyDescLayout(g_device, r.dsl[i], nullptr);
        if (r.linear != VK_NULL_HANDLE && g_fn.destroySampler)
            g_fn.destroySampler(g_device, r.linear, nullptr);
        if (r.vs != VK_NULL_HANDLE && g_fn.destroyShaderModule)
            g_fn.destroyShaderModule(g_device, r.vs, nullptr);
        if (g_fn.destroyShaderModule)
            for (unsigned i = 0; i < 4; ++i)
                if (r.fs[i] != VK_NULL_HANDLE)
                    g_fn.destroyShaderModule(g_device, r.fs[i], nullptr);
        if (r.ubo != VK_NULL_HANDLE && g_fn.destroyBuffer)
            g_fn.destroyBuffer(g_device, r.ubo, nullptr);
        if (r.uboMem != VK_NULL_HANDLE && g_fn.freeMemory)
            g_fn.freeMemory(g_device, r.uboMem, nullptr);

        destroy_img(r.color);
        destroy_img(r.srcColor);
        destroy_img(r.edges);
        destroy_img(r.blend);
        destroy_img(r.area);
        destroy_img(r.search);
    }
    r = Res{};
}

void retire_res(Res &r)
{
    if (res_has_handles(r)) g_retired.push_back(r);
    r = Res{};
}

void aa_release_inplace();
void aa_release_scaled();

void flush_retired()
{
    if (!g_device || !g_fn.deviceWaitIdle) return;
    g_fn.deviceWaitIdle(g_device);
    /* Cached in-place framebuffers name a render pass of the set they were
     * built from; dropping them here keeps a retired render pass from being
     * destroyed while a framebuffer still refers to it. */
    aa_release_inplace();
    for (Res &r : g_retired) res_destroy(r);
    g_retired.clear();
    /* Same for the fused-output cache: its framebuffers are keyed by the
     * render passes just destroyed. */
    aa_release_scaled();
}


/* Shader uniform structs are:
 *   FXAA    : { vec2 invRes; }                                 16 bytes
 *   edges   : { vec2 invRes; }                                 16 bytes
 *   weights : { vec2 invRes; vec2 viewport; vec4 subsample; }  32 bytes
 *   blend   : { vec2 invRes; }                                 16 bytes
 * They share one buffer at distinct 256-byte aligned offsets. */
constexpr uint32_t kUboStride = 256;
constexpr uint32_t kUboSlots = 4;
constexpr uint32_t kUboSize = kUboStride * kUboSlots;

enum UboSlot { UBO_FXAA = 0, UBO_EDGES = 1, UBO_WEIGHTS = 2, UBO_BLEND = 3 };

/* Images are created with VK_IMAGE_LAYOUT_UNDEFINED; the per-set flags above
 * gate the one-time transition to the layout the sampling code expects. */

bool is_depth_format(VkFormat f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 ||
           f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT ||
           f == VK_FORMAT_S8_UINT;
}

/* True when a swap-chain format stores an alpha channel.  The layer modes keep
 * their coverage mask there, so a chain format without alpha cannot carry it.
 * The list mirrors the formats DXVK's presenter can choose
 * (third_party/dxvk/3.1.1/src/dxvk/dxvk_presenter.cpp, pickFormat) plus the
 * usual Android surface formats.  Formats added after Vulkan 1.0 (the
 * R5G5B5A1 / B5G5R5A1 aliases of A1R5G5B5 / B5G5R5A1) are deliberately not
 * named here, because naming them requires a newer NDK header; they answer
 * false and only cost the filter.  Anything unknown answers false on purpose:
 * the layer mode then degrades to "off" (bit-identical to AA=off) instead of
 * filtering a frame whose mask is unreadable, which is the only failure that
 * would let a halo reach the UI. */
bool format_has_alpha(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return true;
    default:
        return false;
    }
}

void aa_load_mode()
{
    if (g_modeLoaded) return;
    const char *mode = getenv("WC3_AA_MODE");
    /* The only post-process modes are the layer-restricted pair.  Both run the
     * same two filters and read the coverage mask the D3D9 bridge keeps in the
     * alpha channel of the guest frame, so the filter only ever touches the
     * three 3D layers.  A full-frame mode does not exist: any other value
     * leaves AA off, which also keeps MSAA (msaa2/msaa4) exclusive with the
     * post-process because those never reach this pass. */
    g_modeRequested = mode && std::strcmp(mode, "layer-fxaa") == 0 ? AA_FXAA
                   : mode && std::strcmp(mode, "layer-smaa") == 0 ? AA_SMAA
                   : AA_OFF;
    g_aaWanted.store(g_modeRequested != AA_OFF, std::memory_order_relaxed);
    g_modeLoaded = true;
    AA_LOG("mode env=%s requested=%d", mode ? mode : "(unset)",
           (int)g_modeRequested);
}

/* --------------------------------------------------------------- helpers - */

VkImageMemoryBarrier barrier(VkImage image, VkImageLayout from,
                             VkImageLayout to, VkAccessFlags src,
                             VkAccessFlags dst, VkImageAspectFlags aspect)
{
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    return b;
}

bool make_image(VkFormat format, uint32_t w, uint32_t h,
                VkImageUsageFlags usage, VkImageTiling tiling,
                VkImageLayout layout, VkMemoryPropertyFlags props, Img *out)
{
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = { w, h, 1 };
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = tiling;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* Host-written reference textures (the SMAA area/search lookup tables)
     * must keep their mapped contents across the first layout transition.
     * Vulkan only guarantees that when the image starts PREINITIALIZED. */
    info.initialLayout =
        (tiling == VK_IMAGE_TILING_LINEAR &&
         (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            ? VK_IMAGE_LAYOUT_PREINITIALIZED
            : VK_IMAGE_LAYOUT_UNDEFINED;
    (void)layout;
    if (g_fn.createImage(g_device, &info, nullptr, &out->image) != VK_SUCCESS)
        return false;

    VkMemoryRequirements req{};
    g_fn.getImageMemReq(g_device, out->image, &req);
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (g_memoryTypes[i] & props) == props) {
            alloc.memoryTypeIndex = i;
            break;
        }
    }
    if (g_fn.allocateMemory(g_device, &alloc, nullptr, &out->memory) != VK_SUCCESS)
        return false;
    if (g_fn.bindImageMemory(g_device, out->image, out->memory, 0) != VK_SUCCESS)
        return false;

    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = is_depth_format(format)
        ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (g_fn.createImageView(g_device, &vi, nullptr, &out->view) != VK_SUCCESS)
        return false;
    return true;
}

void write_linear_image(const uint8_t *src, uint32_t w, uint32_t h, Img *img)
{
    VkImageSubresource sub{};
    sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    VkSubresourceLayout layout{};
    g_fn.getImageSubresLayout(g_device, img->image, &sub, &layout);
    uint8_t *dst = nullptr;
    if (g_fn.mapMemory(g_device, img->memory, 0, VK_WHOLE_SIZE, 0,
                       reinterpret_cast<void **>(&dst)) != VK_SUCCESS)
        return;
    for (uint32_t y = 0; y < h; ++y)
        std::memcpy(dst + layout.offset + y * layout.rowPitch,
                    src + (size_t)y * w * 4, (size_t)w * 4);
    g_fn.unmapMemory(g_device, img->memory);
}

bool make_sampler(VkFilter filter, VkSampler *out)
{
    VkSamplerCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = filter;
    info.minFilter = filter;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    return g_fn.createSampler(g_device, &info, nullptr, out) == VK_SUCCESS;
}

VkShaderModule module(const uint32_t *spv, size_t bytes)
{
    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = bytes;
    info.pCode = spv;
    VkShaderModule m = VK_NULL_HANDLE;
    if (g_fn.createShaderModule(g_device, &info, nullptr, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

bool make_layout_ex(const VkDescriptorSetLayoutBinding *bindings,
                    uint32_t count, VkDescriptorSetLayout *out)
{
    VkDescriptorSetLayoutCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = count;
    info.pBindings = bindings;
    return g_fn.createDescLayout(g_device, &info, nullptr, out) == VK_SUCCESS;
}

bool make_layout(uint32_t sampled, uint32_t uniform, VkDescriptorSetLayout *out)
{
    VkDescriptorSetLayoutBinding b[2]{};
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[0].descriptorCount = sampled;
    b[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    b[1].descriptorCount = uniform;
    b[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    return make_layout_ex(b, 2, out);
}

/* Bindings must match the shaders exactly:
 *   FXAA    : 0 colour, 1 UBO
 *   edges   : 0 colour, 1 UBO
 *   weights : 0 edges, 1 area, 2 search, 3 UBO
 *   blend   : 0 colour, 1 blend weights, 2 UBO */
bool make_aa_layouts()
{
    VkDescriptorSetLayoutBinding weights[4]{};
    for (int i = 0; i < 3; ++i) {
        weights[i].binding = (uint32_t)i;
        weights[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        weights[i].descriptorCount = 1;
        weights[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    weights[3].binding = 3;
    weights[3].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    weights[3].descriptorCount = 1;
    weights[3].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutBinding blend[3]{};
    for (int i = 0; i < 2; ++i) {
        blend[i].binding = (uint32_t)i;
        blend[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        blend[i].descriptorCount = 1;
        blend[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    blend[2].binding = 2;
    blend[2].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    blend[2].descriptorCount = 1;
    blend[2].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    return make_layout(1, 1, &g_res.dsl[0]) &&
           make_layout(1, 1, &g_res.dsl[1]) &&
           make_layout_ex(weights, 4, &g_res.dsl[2]) &&
           make_layout_ex(blend, 3, &g_res.dsl[3]);
}

/* Pipeline of one fullscreen AA pass.  out->rp must already exist; out->pl is
 * created from dsl unless the caller supplied a shared layout, in which case it
 * is reused and this pass does not own it. */
bool make_pipeline(Pass *out, VkDescriptorSetLayout dsl, VkShaderModule fs)
{
    if (out->pl == VK_NULL_HANDLE) {
        VkPipelineLayoutCreateInfo pli{};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &dsl;
        /* Vertex -> fragment scale, in destination texels per source texel.
         * The last pass of a fused chain (K-5) writes at the screen target
         * extent while sampling the guest image at 1:1 texel size; pushing
         * (1,1) on the ordinary path reproduces the old uv exactly.  The
         * edges and weights passes share this layout but do not read it. */
        VkPushConstantRange pcr{};
        pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        pcr.offset = 0;
        pcr.size = sizeof(float) * 2;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pcr;
        if (g_fn.createPipelineLayout(g_device, &pli, nullptr, &out->pl) !=
            VK_SUCCESS)
            return false;
        out->ownsPl = true;
    } else {
        out->ownsPl = false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g_res.vs;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp{ 0.0f, 0.0f, (float)g_width, (float)g_height, 0.0f, 1.0f };
    VkRect2D sc{};
    sc.extent = { g_width, g_height };
    VkPipelineViewportStateCreateInfo vps{};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.pViewports = &vp;
    vps.scissorCount = 1;
    vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    VkDynamicState dynState[2] = {VK_DYNAMIC_STATE_VIEWPORT,
                                  VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynState;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = 2;
    pci.pStages = stages;
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vps;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = out->dynamicViewport ? &dyn : nullptr;
    pci.layout = out->pl;
    pci.renderPass = out->rp;
    return g_fn.createPipelines(g_device, VK_NULL_HANDLE, 1, &pci, nullptr,
                                &out->pipe) == VK_SUCCESS;
}

bool make_pass(VkFormat format, VkImageLayout initial, VkImageLayout final,
               VkImageView view, VkDescriptorSetLayout dsl,
               VkShaderModule fs, bool clear, Pass *out)
{
    VkAttachmentDescription att{};
    att.format = format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
                       : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = initial;
    att.finalLayout = final;
    out->clear = clear;
    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    if (g_fn.createRenderPass(g_device, &rpi, nullptr, &out->rp) != VK_SUCCESS)
        return false;

    VkFramebufferCreateInfo fbi{};
    fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbi.renderPass = out->rp;
    fbi.attachmentCount = 1;
    fbi.pAttachments = &view;
    fbi.width = g_width;
    fbi.height = g_height;
    fbi.layers = 1;
    if (g_fn.createFramebuffer(g_device, &fbi, nullptr, &out->fb) != VK_SUCCESS)
        return false;

    return make_pipeline(out, dsl, fs);
}

/* Mirror of `src` that renders into the image about to be presented.  Only the
 * initial layout differs: the caller has transitioned that image to
 * COLOR_ATTACHMENT_OPTIMAL, and the pass leaves it in TRANSFER_SRC_OPTIMAL,
 * which is the layout the present code expects after AA.  Render pass, shader,
 * descriptor set and pipeline layout are the ones of the pass it mirrors, so no
 * descriptor is rewritten per frame. */
bool make_inplace_pass(const Pass &src, VkShaderModule fs, Pass *out)
{
    VkAttachmentDescription att{};
    att.format = g_colorFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    if (g_fn.createRenderPass(g_device, &rpi, nullptr, &out->rp) != VK_SUCCESS)
        return false;

    out->set = src.set;
    out->pl = src.pl;
    out->clear = false;
    out->fb = VK_NULL_HANDLE; /* created per guest image */
    if (!make_pipeline(out, VK_NULL_HANDLE, fs)) {
        /* The render pass is ours; the layout, set and shader are not. */
        if (g_fn.destroyRenderPass)
            g_fn.destroyRenderPass(g_device, out->rp, nullptr);
        out->rp = VK_NULL_HANDLE;
        out->pl = VK_NULL_HANDLE;
        out->set = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

/* Mirror of `src` that renders the filter straight into the *screen* image at
 * the scaled target extent (K-5).  The image about to be presented is already
 * created with COLOR_ATTACHMENT, so no usage negotiation is needed; the pass
 * leaves it in PRESENT_SRC_KHR, the layout vkQueuePresentKHR requires.
 *
 * The pipeline is the one of the pass it mirrors (same shader, layout and
 * descriptor set), but with a dynamic viewport: the target extent is a
 * property of the frame, not of the prepared guest extent.  Its framebuffer is
 * per screen image and lives in g_scaledDst. */
bool make_scaled_pass(const Pass &src, VkShaderModule fs, Pass *out)
{
    /* The fused pass needs a dynamic viewport and the scale push constant;
     * without them it cannot render at the target extent or map source
     * texels.  Refusing keeps the caller on the two-step path. */
    if (!g_fn.cmdPushConstants || !g_fn.cmdSetViewport || !g_fn.cmdSetScissor)
        return false;

    VkAttachmentDescription att{};
    att.format = g_colorFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    /* The whole image is written by this pass; the acquired buffer may hold a
     * previous frame that nothing needs. */
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref{};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{};
    rpi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    if (g_fn.createRenderPass(g_device, &rpi, nullptr, &out->rp) != VK_SUCCESS)
        return false;

    out->set = src.set;
    out->pl = src.pl;
    out->clear = false;
    out->fb = VK_NULL_HANDLE;
    out->dynamicViewport = true;
    if (!make_pipeline(out, VK_NULL_HANDLE, fs)) {
        if (g_fn.destroyRenderPass)
            g_fn.destroyRenderPass(g_device, out->rp, nullptr);
        *out = Pass{};
        return false;
    }
    return true;
}

void write_image(VkDescriptorSet set, uint32_t binding, VkSampler sampler,
                 VkImageView view, VkImageLayout layout)
{
    VkDescriptorImageInfo ii{};
    ii.sampler = sampler;
    ii.imageView = view;
    ii.imageLayout = layout;
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    g_fn.updateDescSets(g_device, 1, &w, 0, nullptr);
}

void write_ubo(VkDescriptorSet set, uint32_t binding, UboSlot slot)
{
    VkDescriptorBufferInfo bi{};
    bi.buffer = g_res.ubo;
    bi.offset = (VkDeviceSize)slot * kUboStride;
    bi.range = 64;
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &bi;
    g_fn.updateDescSets(g_device, 1, &w, 0, nullptr);
}

void fill_ubo()
{
    /* The layer flag is part of the uniform data, so make sure the mode has
     * been read even if the caller got here before the first swap chain. */
    aa_load_mode();
    constexpr uint32_t kFloatsPerSlot = kUboStride / sizeof(float);
    float data[kFloatsPerSlot * kUboSlots] = {};
    const float invW = 1.0f / (float)g_width;
    const float invH = 1.0f / (float)g_height;
    /* The two post-process modes are both layer-restricted, so the shaders
     * always test the mask.  Whether a mask is actually being written is a per
     * frame question and is answered where the pass is recorded
     * (aa_frame_allowed), not here: this buffer is only rewritten when the
     * pass is rebuilt, and a flag latched at build time would keep a stale
     * answer for the whole life of a swap chain. */
    const bool layer = (g_modeRequested != AA_OFF);

    /* FXAA: { invRes, layerMask } */
    data[UBO_FXAA * kFloatsPerSlot + 0] = invW;
    data[UBO_FXAA * kFloatsPerSlot + 1] = invH;
    data[UBO_FXAA * kFloatsPerSlot + 2] = layer ? 1.0f : 0.0f;

    /* Edges: { invRes, layerMask } */
    data[UBO_EDGES * kFloatsPerSlot + 0] = invW;
    data[UBO_EDGES * kFloatsPerSlot + 1] = invH;
    data[UBO_EDGES * kFloatsPerSlot + 2] = layer ? 1.0f : 0.0f;

    /* Weights: { invRes, viewport, subsample } - SMAA 1x has zero subsample
     * indices, so the area texture is addressed from sub-tile 0. */
    data[UBO_WEIGHTS * kFloatsPerSlot + 0] = invW;
    data[UBO_WEIGHTS * kFloatsPerSlot + 1] = invH;
    data[UBO_WEIGHTS * kFloatsPerSlot + 2] = (float)g_width;
    data[UBO_WEIGHTS * kFloatsPerSlot + 3] = (float)g_height;
    data[UBO_WEIGHTS * kFloatsPerSlot + 4] = 0.0f;
    data[UBO_WEIGHTS * kFloatsPerSlot + 5] = 0.0f;
    data[UBO_WEIGHTS * kFloatsPerSlot + 6] = 0.0f;
    data[UBO_WEIGHTS * kFloatsPerSlot + 7] = 0.0f;

    /* Blend: { invRes } */
    data[UBO_BLEND * kFloatsPerSlot + 0] = invW;
    data[UBO_BLEND * kFloatsPerSlot + 1] = invH;

    void *p = nullptr;
    if (g_fn.mapMemory(g_device, g_res.uboMem, 0, kUboSize, 0, &p) ==
        VK_SUCCESS) {
        std::memcpy(p, data, sizeof data);
        g_fn.unmapMemory(g_device, g_res.uboMem);
    }
}

/* ------------------------------------------------------------ AA chain --- */

void aa_lut_init(VkCommandBuffer cmd)
{
    if (g_mode != AA_SMAA || (g_res.areaInit && g_res.searchInit)) return;
    VkImageMemoryBarrier tb[2];
    uint32_t n = 0;
    if (!g_res.areaInit) {
        tb[n++] = barrier(g_res.area.image, VK_IMAGE_LAYOUT_PREINITIALIZED,
                          VK_IMAGE_LAYOUT_GENERAL, 0,
                          VK_ACCESS_SHADER_READ_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (!g_res.searchInit) {
        tb[n++] = barrier(g_res.search.image, VK_IMAGE_LAYOUT_PREINITIALIZED,
                          VK_IMAGE_LAYOUT_GENERAL, 0,
                          VK_ACCESS_SHADER_READ_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
    }
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                            nullptr, 0, nullptr, n, tb);
    g_res.areaInit = true;
    g_res.searchInit = true;
}

/* Drop the per-image views and framebuffers of the in-place path.  Called when
 * the swap chain goes away (its images may be recycled by the next chain) and
 * when the scratch sets are rebuilt, because their render passes die with
 * them. */
void aa_release_inplace()
{
    /* Frames and views before the images they refer to, and before the render
     * passes that own the framebuffers.  The swap-chain destroy calls this
     * from exactly the point where DXVK destroys its own swap-chain views, so
     * the ordering matches the presenter's teardown. */
    if (g_device != VK_NULL_HANDLE) {
        for (auto &e : g_inplace) {
            for (auto &fb : e.second.fbs) {
                if (fb.second != VK_NULL_HANDLE && g_fn.destroyFramebuffer)
                    g_fn.destroyFramebuffer(g_device, fb.second, nullptr);
            }
            if (e.second.view != VK_NULL_HANDLE && g_fn.destroyImageView)
                g_fn.destroyImageView(g_device, e.second.view, nullptr);
        }
    }
    g_inplace.clear();
    /* Every sampled binding now names a dropped view.  Forget it so the next
     * frame rewrites set 0 before anything is drawn. */
    g_res.srcBoundView = VK_NULL_HANDLE;
    for (Scratch &s : g_scratch) s.res.srcBoundView = VK_NULL_HANDLE;
}

/* Drop the fused-output cache.  Called when the screen swap chain (whose
 * images it names) or the device is going away, and after a retired AA set
 * has been destroyed: its render passes are the keys of the per-image
 * framebuffers, so a recycled VkRenderPass handle must not find an old entry.
 * All callers hold the device idle. */
void aa_release_scaled()
{
    if (g_device != VK_NULL_HANDLE) {
        for (auto &e : g_scaledDst) {
            for (auto &fb : e.second.fbs) {
                if (fb.second != VK_NULL_HANDLE && g_fn.destroyFramebuffer)
                    g_fn.destroyFramebuffer(g_device, fb.second, nullptr);
            }
            if (e.second.view != VK_NULL_HANDLE && g_fn.destroyImageView)
                g_fn.destroyImageView(g_device, e.second.view, nullptr);
        }
    }
    g_scaledDst.clear();
}

/* A colour view of a guest swap-chain image, created once per image handle and
 * released with the chain.  The in-place path uses it as a framebuffer
 * attachment, the sampled path binds it as a texture; both need the same view,
 * so it is cached in g_inplace regardless of which path is active. */
VkImageView aa_view_for(VkImage image, VkFormat format)
{
    if (!image || format == VK_FORMAT_UNDEFINED || !g_fn.createImageView)
        return VK_NULL_HANDLE;
    auto it = g_inplace.find(image);
    if (it != g_inplace.end()) {
        if (it->second.format == format) return it->second.view;
        /* The handle was recycled by a chain with another format. */
        if (it->second.view != VK_NULL_HANDLE && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, it->second.view, nullptr);
        g_inplace.erase(it);
    }
    InplaceTarget t;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (g_fn.createImageView(g_device, &vi, nullptr, &t.view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    t.format = format;
    g_inplace.emplace(image, t);
    return t.view;
}

/* Framebuffer that lets the last AA pass write straight into `image`, or
 * VK_NULL_HANDLE when that image cannot take it: the swap chain was not created
 * with COLOR_ATTACHMENT, the extent/format differs from what the chain was
 * prepared for, or the matching in-place render pass is missing. */
VkFramebuffer aa_inplace_target(VkImage image, uint32_t w, uint32_t h,
                                VkFormat format)
{
    if (!g_inplaceAllowed || !image || w != g_width || h != g_height ||
        format != g_colorFormat)
        return VK_NULL_HANDLE;

    const bool fxaa = g_mode == AA_FXAA;
    const Pass *mirror = fxaa ? &g_res.fxaaInPlace : &g_res.blendInPlace;
    if (mirror->rp == VK_NULL_HANDLE || mirror->pipe == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    if (aa_view_for(image, g_colorFormat) == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;
    auto it = g_inplace.find(image);

    VkFramebuffer &fb = it->second.fbs[mirror->rp];
    if (fb == VK_NULL_HANDLE) {
        VkFramebufferCreateInfo fbi{};
        fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbi.renderPass = mirror->rp;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &it->second.view;
        fbi.width = w;
        fbi.height = h;
        fbi.layers = 1;
        if (g_fn.createFramebuffer(g_device, &fbi, nullptr, &fb) != VK_SUCCESS) {
            it->second.fbs.erase(mirror->rp);
            return VK_NULL_HANDLE;
        }
    }
    return fb;
}

/* Framebuffer that lets the scaled last pass write into a screen image at
 * (w, h).  Unlike aa_inplace_target() this is not gated on the guest chain's
 * usage: the screen images are always created with COLOR_ATTACHMENT (the
 * compositor needs it), and their extent is the surface target, not the guest
 * mode.  Cached per image and render pass, flushed with the screen chain. */
VkFramebuffer aa_scaled_target(VkImage image, uint32_t w, uint32_t h,
                               VkFormat format, const Pass &p)
{
    if (!image || !w || !h || format != g_colorFormat ||
        p.rp == VK_NULL_HANDLE || p.pipe == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    auto it = g_scaledDst.find(image);
    if (it == g_scaledDst.end()) {
        InplaceTarget t;
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (g_fn.createImageView(g_device, &vi, nullptr, &t.view) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        t.format = format;
        it = g_scaledDst.emplace(image, t).first;
    } else if (it->second.format != format) {
        /* The handle was recycled by a chain with another format. */
        if (it->second.view != VK_NULL_HANDLE && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, it->second.view, nullptr);
        g_scaledDst.erase(it);
        return aa_scaled_target(image, w, h, format, p);
    }

    VkFramebuffer &fb = it->second.fbs[p.rp];
    if (fb == VK_NULL_HANDLE) {
        VkFramebufferCreateInfo fbi{};
        fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbi.renderPass = p.rp;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &it->second.view;
        fbi.width = w;
        fbi.height = h;
        fbi.layers = 1;
        if (g_fn.createFramebuffer(g_device, &fbi, nullptr, &fb) != VK_SUCCESS) {
            it->second.fbs.erase(p.rp);
            return VK_NULL_HANDLE;
        }
    }
    return fb;
}

/* Run the chain.  `lastFb` is non-null when the final pass must render into the
 * presented image instead of g_res.color; the image is then expected in
 * COLOR_ATTACHMENT_OPTIMAL on entry.  With `lastScaled` the final pass is the
 * fused mirror: it renders at (lastW, lastH) — the screen target extent — with
 * a dynamic viewport and samples the guest image through `scaleX/scaleY`, and
 * leaves the image in PRESENT_SRC_KHR (K-5).  Otherwise the final pass runs at
 * the guest extent, leaves TRANSFER_SRC_OPTIMAL, and the caller copies or
 * blits it to the screen. */
void aa_run_chain(VkCommandBuffer cmd, VkFramebuffer lastFb,
                  const Pass *lastScaled, uint32_t lastW, uint32_t lastH,
                  float scaleX, float scaleY)
{
    VkClearValue clearValue{};
    auto run = [&](const Pass &p, VkFramebuffer fb, uint32_t w, uint32_t h,
                   float sx, float sy) {
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = p.rp;
        bi.framebuffer = fb;
        bi.renderArea.extent = { w, h };
        if (p.clear) {
            bi.clearValueCount = 1;
            bi.pClearValues = &clearValue;
        }
        g_fn.cmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        g_fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
        if (p.dynamicViewport && g_fn.cmdSetViewport && g_fn.cmdSetScissor) {
            VkViewport vp{0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
            VkRect2D sc{};
            sc.extent = { w, h };
            g_fn.cmdSetViewport(cmd, 0, 1, &vp);
            g_fn.cmdSetScissor(cmd, 0, 1, &sc);
        }
        if (g_fn.cmdPushConstants) {
            const float pc[2] = { sx, sy };
            g_fn.cmdPushConstants(cmd, p.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                  sizeof pc, pc);
        }
        g_fn.cmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pl, 0,
                             1, &p.set, 0, nullptr);
        g_fn.cmdDraw(cmd, 3, 1, 0, 0);
        g_fn.cmdEndRp(cmd);
    };

    auto read_after_write = [&](VkImage image) {
        VkImageMemoryBarrier b = barrier(
            image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(cmd,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                nullptr, 0, nullptr, 1, &b);
    };

    const bool fused = lastScaled != nullptr && lastScaled->pipe != VK_NULL_HANDLE &&
                       lastFb != VK_NULL_HANDLE;

    if (g_mode == AA_FXAA) {
        if (fused)
            run(*lastScaled, lastFb, lastW, lastH, scaleX, scaleY);
        else if (lastFb != VK_NULL_HANDLE &&
                 g_res.fxaaInPlace.pipe != VK_NULL_HANDLE)
            run(g_res.fxaaInPlace, lastFb, g_width, g_height, 1.0f, 1.0f);
        else
            run(g_res.fxaa, g_res.fxaa.fb, g_width, g_height, 1.0f, 1.0f);
    } else {
        run(g_res.edgesPass, g_res.edgesPass.fb, g_width, g_height, 1.0f, 1.0f);
        read_after_write(g_res.edges.image);
        run(g_res.weightsPass, g_res.weightsPass.fb, g_width, g_height, 1.0f,
            1.0f);
        read_after_write(g_res.blend.image);
        if (fused)
            run(*lastScaled, lastFb, lastW, lastH, scaleX, scaleY);
        else if (lastFb != VK_NULL_HANDLE &&
                 g_res.blendInPlace.pipe != VK_NULL_HANDLE)
            run(g_res.blendInPlace, lastFb, g_width, g_height, 1.0f, 1.0f);
        else
            run(g_res.blendPass, g_res.blendPass.fb, g_width, g_height, 1.0f,
                1.0f);
    }

    if (lastFb == VK_NULL_HANDLE) {
        VkImageMemoryBarrier b = barrier(
            g_res.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
}

/* Point set 0 of every pass that samples the frame at `view`.  Called only when
 * the binding really changes: the sampled and copy paths use different images,
 * and after a chain rebuild the old sampled view is gone. */
void bind_src_view(VkImageView view)
{
    if (g_res.srcBoundView == view) return;
    write_image(g_res.fxaa.set, 0, g_res.linear, view,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (g_mode == AA_SMAA) {
        write_image(g_res.edgesPass.set, 0, g_res.linear, view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_image(g_res.blendPass.set, 0, g_res.linear, view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    g_res.srcBoundView = view;
}

/* Copy the finished colour into srcColor and run the chain.  When the presented
 * image can take the result - it was created with COLOR_ATTACHMENT and has the
 * extent and format the chain was prepared for - the last pass renders into it
 * and the full-frame copy back disappears.  Otherwise the result stays in
 * g_res.color.  In both cases the destination image is left in
 * TRANSFER_SRC_OPTIMAL.  Returns true when the result is already inside
 * `colorImage`.
 *
 * With `sampleSource` the chain reads `colorImage` through a view instead of
 * copying it into srcColor: one full-frame copy less, and the result always
 * goes to g_res.color because the source cannot also be the render target of a
 * chain that samples it.  `srcEnd` reports the layout `colorImage` is left in,
 * which differs between the two paths. */
bool aa_run_chain_from(VkCommandBuffer cmd, VkImage colorImage,
                       VkImageLayout srcLayout, uint32_t w, uint32_t h,
                       VkFormat format, bool sampleSource,
                       VkImageLayout *srcEnd)
{
    if (sampleSource) {
        VkImageView view = aa_view_for(colorImage, format);
        if (view != VK_NULL_HANDLE) {
            VkImageMemoryBarrier toRead = barrier(
                colorImage, srcLayout,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            g_fn.cmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                nullptr, 1, &toRead);
            /* The guest image takes the place of srcColor in this set.  The
             * set belongs to a command-buffer slot whose fence the caller
             * waited on, so rewriting the binding cannot disturb a submission
             * that is still reading it. */
            bind_src_view(view);
            aa_lut_init(cmd);
            aa_run_chain(cmd, VK_NULL_HANDLE, nullptr, 0, 0, 1.0f, 1.0f);
            if (srcEnd) *srcEnd = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            return false;
        }
        /* No view means the chain was not created with SAMPLED after all.
         * The copy path below reads the same `srcLayout` and is exact. */
    }

    VkImageMemoryBarrier b = barrier(
        colorImage, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &b);

    VkImageMemoryBarrier srcPre = barrier(
        g_res.srcColor.image, VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &srcPre);

    VkImageCopy cp{};
    cp.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.srcSubresource.layerCount = 1;
    cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.dstSubresource.layerCount = 1;
    cp.extent = { w, h, 1 };
    g_fn.cmdCopyImage(cmd, colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      g_res.srcColor.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

    VkImageMemoryBarrier srcPost = barrier(
        g_res.srcColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                            nullptr, 0, nullptr, 1, &srcPost);

    VkFramebuffer lastFb = aa_inplace_target(colorImage, w, h, format);
    if (lastFb != VK_NULL_HANDLE) {
        /* The copy above read the image; the pass is about to write it. */
        VkImageMemoryBarrier toAtt = barrier(
            colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &toAtt);
    }

    /* The set may still name a guest view from a frame that sampled the chain
     * directly; put srcColor back before the chain reads it. */
    bind_src_view(g_res.srcColor.view);

    aa_lut_init(cmd);
    aa_run_chain(cmd, lastFb, nullptr, 0, 0, 1.0f, 1.0f);

    if (lastFb != VK_NULL_HANDLE) {
        /* The render pass leaves the image in TRANSFER_SRC_OPTIMAL; make the
         * colour-attachment writes visible to the transfer read that follows. */
        VkImageMemoryBarrier after = barrier(
            colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
            &after);
    }
    if (srcEnd) *srcEnd = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    return lastFb != VK_NULL_HANDLE;
}

/* Present-pass entry point: leave the filtered frame in TRANSFER_SRC_OPTIMAL,
 * either as g_res.color (read-only source image) or inside the source image
 * itself. */
bool aa_run_from_source(VkCommandBuffer cmd, VkImage colorImage,
                        VkImageLayout srcLayout, uint32_t w, uint32_t h,
                        VkFormat format, bool sampleSource,
                        VkImageLayout *srcEnd)
{
    return aa_run_chain_from(cmd, colorImage, srcLayout, w, h, format,
                             sampleSource && g_sampleable, srcEnd);
}

/* Select the AA resource set that belongs to this command-buffer slot and make
 * it the active g_res.  A slot that cannot own a set (none, or an unknown
 * extent) keeps the exact path. */
bool aa_activate_scratch(uint64_t key, uint32_t w, uint32_t h, VkFormat fmt)
{
    if (!key || !w || !h || fmt == VK_FORMAT_UNDEFINED) return false;

    int idx = -1;
    int freeIdx = -1;
    for (unsigned i = 0; i < kScratchMax; ++i) {
        const Scratch &s = g_scratch[i];
        if (s.key == key) {
            idx = (int)i;
            break;
        }
        if (s.key == 0 && freeIdx < 0) freeIdx = (int)i;
    }
    if (idx < 0) idx = freeIdx;
    if (idx < 0) {
        /* More live command-buffer slots than scratch sets.  Skip AA for this
         * frame rather than evicting a set that a submitted command buffer may
         * still read. */
        static unsigned full = 0;
        if (full++ < 3u)
            AA_LOG("scratch: all %u slots live, AA skipped for key=%llu %ux%u",
                   kScratchMax, (unsigned long long)key, w, h);
        return false;
    }

    Scratch &s = g_scratch[idx];
    const bool same = s.key == key && s.w == w && s.h == h && s.fmt == fmt;
    if (idx == g_activeSlot) {
        if (same) {
            s.stamp = ++g_scratchClock;
            return true;
        }
        /* The active slot changed extent or format.  Its previous commands may
         * still be pending, so retire the old set and build a new one. */
        if (g_res.ready)
            retire_res(g_res);
        else
            res_destroy(g_res);
        s.key = key;
        s.w = w;
        s.h = h;
        s.fmt = fmt;
        s.res = Res{};
        g_width = w;
        g_height = h;
        g_colorFormat = fmt;
        s.stamp = ++g_scratchClock;
        return true;
    }

    /* Park the active set back into the slot it came from. */
    if (g_activeSlot >= 0) {
        g_scratch[g_activeSlot].res = g_res;
    } else if (res_has_handles(g_res)) {
        retire_res(g_res);
    }

    if (!same) {
        if (res_has_handles(s.res)) retire_res(s.res);
        s.key = key;
        s.w = w;
        s.h = h;
        s.fmt = fmt;
    }
    g_res = s.res;
    s.res = Res{};
    s.stamp = ++g_scratchClock;
    g_activeSlot = idx;
    /* The working extent always describes the set that is active now; every
     * pass, framebuffer and UBO of the chain is built for it. */
    g_width = w;
    g_height = h;
    g_colorFormat = fmt;
    return true;
}

/* Fullscreen AA at the end of the depth-bearing main scope.  The caller has
 * already ended the scope, so there is no state to resume and no draw that can
 * land on the unfiltered side. */
} /* namespace */

extern "C" void wc3_aa_set_memory_properties(
    VkPhysicalDevice physical,
    PFN_vkGetPhysicalDeviceMemoryProperties getProperties)
{
    g_physical = physical;
    g_getMemProps = getProperties;
}

extern "C" void wc3_aa_set_device(VkDevice device,
                                  PFN_vkGetDeviceProcAddr gdpa,
                                  VkPhysicalDevice physical,
                                  PFN_vkGetPhysicalDeviceMemoryProperties
                                      memoryProperties,
                                  uint32_t width, uint32_t height)
{
    /* Attaching to the device installs everything the first fullscreen pass
     * needs.  The direct and native presentation paths never run the
     * presenter's activation, so a prerequisite installed only there (the
     * memory types) left wc3_aa_prepare returning "not installed" on every
     * frame of every configuration that does not use the reader. */
    if (physical && memoryProperties) {
        wc3_aa_set_memory_properties(physical, memoryProperties);
    } else {
        AA_LOG("attach: memory properties missing phys=%p get=%p",
               (const void *)physical, (const void *)memoryProperties);
    }

    /* width/height are DXVK's swap-chain extent when AA is attached.  They are
     * only recorded for diagnostics: the filter runs at the size the present
     * pass hands it, which is the guest image's size. */
    if (g_device && g_device != device) {
        /* A video setting change can recreate the device.  Images, pipelines
         * and descriptor sets of the old device are unusable on the new one;
         * the old device owns them and will free them.  Do not try to destroy
         * old-device handles with the new device. */
        g_res = Res{};
        for (unsigned i = 0; i < kScratchMax; ++i) g_scratch[i] = Scratch{};
        g_retired.clear();
        g_activeSlot = -1;
        g_scratchBuilds = 0;
        g_prepareFailures = 0;
        g_aaFailed = false;
        /* Handles of the old device: clear without destroying them. */
        g_inplace.clear();
        g_inplaceAllowed = false;
        g_sampleable = false;
    }
    g_device = device;
    g_gdpa = gdpa;
    g_targetW = width;
    g_targetH = height;
    aa_load_mode();
}

PFN_vkVoidFunction wc3_aa_wrap_device_proc(const char *name,
                                           PFN_vkVoidFunction real)
{
    /* Present-time AA resolves the handful of device entry points it needs
     * through gdpa in wc3_aa_prepare().  DXVK's command stream is not hooked:
     * there is no per-draw, per-bind or per-render-pass wrapper to pay for. */
    (void)name;
    return real;
}

void wc3_aa_note_swapchain_images(const VkImage *images, uint32_t count,
                                  VkFormat format, uint32_t width,
                                  uint32_t height, VkImageUsageFlags usage)
{
    /* Scratch sets are keyed by command-buffer slot, not by guest image, and
     * contain only AA-owned images.  A new or destroyed swap chain therefore
     * does not invalidate them.  Each set compares its own extent and format
     * on first use, so a mode change rebuilds exactly the sets it must.  The
     * old code retired every set here; on a presenter that re-creates its
     * chain often that turned every such change into several unfiltered
     * frames. */
    (void)format;
    (void)width;
    (void)height;

    if (!images || !count) {
        /* The chain is gone.  The cached views and framebuffers of the
         * in-place path point at images the next chain may recycle, and its
         * render passes may belong to a scratch set that is being retired. */
        aa_release_inplace();
        g_inplaceAllowed = false;
        g_sampleable = false;
        return;
    }

    /* Writing the AA result straight into the presented image needs
     * COLOR_ATTACHMENT on the swap-chain images.  The present pass asks for it
     * together with TRANSFER_SRC and retries without it, so the usage the chain
     * was actually created with is the only reliable witness. */
    g_inplaceAllowed = (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    /* Same reasoning for the sampled path: the present pass adds SAMPLED when
     * the filter is enabled and drops it again if the surface rejects it, so a
     * chain created without the bit must keep the copy into srcColor. */
    g_sampleable = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
}
extern "C" void wc3_aa_disable(void)
{
    g_mode = AA_OFF;
    g_res.ready = false;
    g_aaFailed = true;
    g_aaWanted.store(false, std::memory_order_relaxed);
    AA_LOG("disabled");
}

/* The same disarm, for a caller that knows no frame is in flight: the D3D9
 * bridge calls this from CreateDevice/Reset when the back buffer cannot carry
 * the mask.  Only this entry point waits for idle and frees what the filter had
 * prepared; wc3_aa_disable() itself stays device-free because it is also
 * reached from inside the present path when prepare keeps failing. */
extern "C" void wc3_aa_disable_idle(void)
{
    retire_res(g_res);
    wc3_aa_disable();
    flush_retired();
}

/* The D3D9 bridge owns the mask, so it is the only module that knows whether
 * one is being written.  It arms this on a device it will build the mask on
 * and disarms it whenever the protocol stops (carrier lost, state block
 * applied, device dropped).  Called on the guest thread; the filter reads it
 * once per frame with relaxed ordering, like g_aaWanted. */
extern "C" void wc3_aa_note_mask_armed(int armed)
{
    g_maskArmed.store(armed != 0, std::memory_order_relaxed);
}

int wc3_aa_prepare(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                   uint32_t width, uint32_t height, VkFormat colorFormat)
{
    aa_load_mode();
    if (g_modeRequested == AA_OFF || g_aaFailed || !width || !height ||
        colorFormat == VK_FORMAT_UNDEFINED) {
        g_mode = AA_OFF;
        return 0;
    }

    /* The mask travels in the guest frame's alpha channel.  Without an alpha
     * channel in the chain format there is no mask to test, and filtering
     * anyway would filter the 2D UI too - the one thing this mode must never
     * do.  Turning the post-process off keeps the output bit-identical to
     * AA=off. */
    if (!format_has_alpha(colorFormat)) {
        g_mode = AA_OFF;
        g_aaFailed = true;
        g_aaWanted.store(false, std::memory_order_relaxed);
        return 0;
    }

    auto fail = [&]() -> int {
        res_destroy(g_res);
        return 0;
    };

    if (g_res.ready) {
        if (g_device == device && g_colorFormat == colorFormat &&
            g_width == width && g_height == height)
            return 1;
        AA_LOG("prepare: extent/format changed %ux%u fmt=%d -> %ux%u fmt=%d",
               g_width, g_height, (int)g_colorFormat, width, height,
               (int)colorFormat);
        /* The old set may still be read by a submitted present command
         * buffer.  Retire it instead of dropping the handles; it is destroyed
         * once the device is known idle. */
        retire_res(g_res);
        g_scratchBuilds = 0;
    } else if (res_has_handles(g_res)) {
        /* A previous prepare failed halfway through.  Those objects were
         * never recorded anywhere, so they can be destroyed immediately. */
        res_destroy(g_res);
    }
    ++g_scratchBuilds;

    g_mode = g_modeRequested;
    g_device = device;
    g_gdpa = gdpa;
    g_width = width;
    g_height = height;
    g_colorFormat = colorFormat;

    struct FnEntry { const char *name; void *slot; };
    const FnEntry need[] = {
        { "vkCreateImageView", reinterpret_cast<void **>(&g_fn.createImageView) },
        { "vkDestroyImageView", reinterpret_cast<void **>(&g_fn.destroyImageView) },
        { "vkCreateFramebuffer", reinterpret_cast<void **>(&g_fn.createFramebuffer) },
        { "vkCreateRenderPass", reinterpret_cast<void **>(&g_fn.createRenderPass) },
        { "vkDestroyRenderPass", reinterpret_cast<void **>(&g_fn.destroyRenderPass) },
        { "vkCmdBeginRenderPass", reinterpret_cast<void **>(&g_fn.cmdBeginRenderPass) },
        { "vkCreateImage", reinterpret_cast<void **>(&g_fn.createImage) },
        { "vkDestroyImage", reinterpret_cast<void **>(&g_fn.destroyImage) },
        { "vkGetImageMemoryRequirements", reinterpret_cast<void **>(&g_fn.getImageMemReq) },
        { "vkGetImageSubresourceLayout", reinterpret_cast<void **>(&g_fn.getImageSubresLayout) },
        { "vkAllocateMemory", reinterpret_cast<void **>(&g_fn.allocateMemory) },
        { "vkFreeMemory", reinterpret_cast<void **>(&g_fn.freeMemory) },
        { "vkBindImageMemory", reinterpret_cast<void **>(&g_fn.bindImageMemory) },
        { "vkMapMemory", reinterpret_cast<void **>(&g_fn.mapMemory) },
        { "vkUnmapMemory", reinterpret_cast<void **>(&g_fn.unmapMemory) },
        { "vkCreateBuffer", reinterpret_cast<void **>(&g_fn.createBuffer) },
        { "vkDestroyBuffer", reinterpret_cast<void **>(&g_fn.destroyBuffer) },
        { "vkGetBufferMemoryRequirements", reinterpret_cast<void **>(&g_fn.getBufferMemReq) },
        { "vkBindBufferMemory", reinterpret_cast<void **>(&g_fn.bindBufferMemory) },
        { "vkCreateSampler", reinterpret_cast<void **>(&g_fn.createSampler) },
        { "vkDestroySampler", reinterpret_cast<void **>(&g_fn.destroySampler) },
        { "vkCreateDescriptorSetLayout", reinterpret_cast<void **>(&g_fn.createDescLayout) },
        { "vkDestroyDescriptorSetLayout", reinterpret_cast<void **>(&g_fn.destroyDescLayout) },
        { "vkCreateDescriptorPool", reinterpret_cast<void **>(&g_fn.createDescPool) },
        { "vkDestroyDescriptorPool", reinterpret_cast<void **>(&g_fn.destroyDescPool) },
        { "vkAllocateDescriptorSets", reinterpret_cast<void **>(&g_fn.allocDescSets) },
        { "vkUpdateDescriptorSets", reinterpret_cast<void **>(&g_fn.updateDescSets) },
        { "vkCreateShaderModule", reinterpret_cast<void **>(&g_fn.createShaderModule) },
        { "vkDestroyShaderModule", reinterpret_cast<void **>(&g_fn.destroyShaderModule) },
        { "vkCreatePipelineLayout", reinterpret_cast<void **>(&g_fn.createPipelineLayout) },
        { "vkDestroyPipelineLayout", reinterpret_cast<void **>(&g_fn.destroyPipelineLayout) },
        { "vkCreateGraphicsPipelines", reinterpret_cast<void **>(&g_fn.createPipelines) },
        { "vkDestroyPipeline", reinterpret_cast<void **>(&g_fn.destroyPipeline) },
        { "vkCmdPipelineBarrier", reinterpret_cast<void **>(&g_fn.cmdPipelineBarrier) },
        { "vkCmdCopyImage", reinterpret_cast<void **>(&g_fn.cmdCopyImage) },
        { "vkCmdEndRenderPass", reinterpret_cast<void **>(&g_fn.cmdEndRp) },
        { "vkCmdBindPipeline", reinterpret_cast<void **>(&g_fn.cmdBindPipeline) },
        { "vkCmdBindDescriptorSets", reinterpret_cast<void **>(&g_fn.cmdBindDescSets) },
        { "vkCmdPushConstants", reinterpret_cast<void **>(&g_fn.cmdPushConstants) },
        { "vkCmdSetViewport", reinterpret_cast<void **>(&g_fn.cmdSetViewport) },
        { "vkCmdSetScissor", reinterpret_cast<void **>(&g_fn.cmdSetScissor) },
        { "vkCmdDraw", reinterpret_cast<void **>(&g_fn.cmdDraw) },
        { "vkCmdBeginRendering", reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdBeginRenderingKHR", reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdEndRendering", reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkCmdEndRenderingKHR", reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkDeviceWaitIdle", reinterpret_cast<void **>(&g_fn.deviceWaitIdle) },
    };
    for (const auto &e : need) {
        /* Never replace a pointer the device-proc wrapper already installed
         * with a null from an alias query: DXVK resolves one of the
         * core/KHR spellings and the loader answers null for the other. */
        auto slot = reinterpret_cast<PFN_vkVoidFunction *>(e.slot);
        PFN_vkVoidFunction p = gdpa(device, e.name);
        if (p)
            *slot = p;
        else if (!*slot)
            AA_LOG("prepare: device entry %s missing", e.name);
    }
    if (!g_fn.createImage || !g_fn.createPipelines || !g_fn.cmdCopyImage ||
        !g_fn.createDescPool || !g_fn.cmdBindDescSets ||
        !g_fn.updateDescSets || !g_fn.cmdDraw || !g_fn.cmdBindPipeline ||
        !g_fn.cmdPipelineBarrier || !g_fn.createRenderPass ||
        !g_fn.cmdPushConstants) {
        AA_LOG("prepare: missing device entry points");
        return fail();
    }

    if (!g_getMemProps) {
        AA_LOG("prepare: memory properties not installed");
        return fail();
    }
    {
        VkPhysicalDeviceMemoryProperties props{};
        g_getMemProps(g_physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount && i < 32; ++i)
            g_memoryTypes[i] = props.memoryTypes[i].propertyFlags;
    }

    /* Bound the deferred-destroy queue.  This only runs after a resize or a
     * chain change filled the queue; it is never on the steady-state path.
     * It also drops the cached in-place targets, whose render passes belong to
     * the sets that are about to be destroyed. */
    if (g_retired.size() >= 4) flush_retired();

    g_res.vs = module(aa_fullscreen_vert_spv, AA_FULLSCREEN_VERT_SPV_SIZE);
    if (!g_res.vs) return fail();
    if (!make_sampler(VK_FILTER_LINEAR, &g_res.linear))
        return fail();

    if (!make_image(colorFormat, width, height,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_TILING_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.color))
        return fail();

    if (!make_image(colorFormat, width, height,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_TILING_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.srcColor))
        return fail();

    if (g_mode == AA_SMAA) {
        if (!make_image(VK_FORMAT_R8G8B8A8_UNORM, width, height,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_TILING_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.edges) ||
            !make_image(VK_FORMAT_R8G8B8A8_UNORM, width, height,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_TILING_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.blend))
            return fail();
        if (!make_image(VK_FORMAT_R8G8B8A8_UNORM, 160, 560,
                        VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_TILING_LINEAR,
                        VK_IMAGE_LAYOUT_GENERAL,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &g_res.area) ||
            !make_image(VK_FORMAT_R8G8B8A8_UNORM, 64, 16,
                        VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_TILING_LINEAR,
                        VK_IMAGE_LAYOUT_GENERAL,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &g_res.search))
            return fail();
        write_linear_image(aa_smaa_area_rgba, 160, 560, &g_res.area);
        write_linear_image(aa_smaa_search_rgba, 64, 16, &g_res.search);
    }

    /* UBO.  Four 256-byte slots: FXAA, edges, weights, blend. */
    {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = kUboSize;
        bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        if (g_fn.createBuffer(g_device, &bi, nullptr, &g_res.ubo) != VK_SUCCESS)
            return fail();
        VkMemoryRequirements req{};
        g_fn.getBufferMemReq(g_device, g_res.ubo, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        for (uint32_t i = 0; i < 32; ++i)
            if ((req.memoryTypeBits & (1u << i)) &&
                (g_memoryTypes[i] & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                ai.memoryTypeIndex = i;
                break;
            }
        if (g_fn.allocateMemory(g_device, &ai, nullptr, &g_res.uboMem) != VK_SUCCESS ||
            g_fn.bindBufferMemory(g_device, g_res.ubo, g_res.uboMem, 0) != VK_SUCCESS)
            return fail();
    }
    fill_ubo();

    /* Descriptor pool: 8 sampled images + 4 uniform buffers across four sets. */
    {
        VkDescriptorPoolSize size[2]{};
        size[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        size[0].descriptorCount = 8;
        size[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        size[1].descriptorCount = 4;
        VkDescriptorPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pi.maxSets = 4;
        pi.poolSizeCount = 2;
        pi.pPoolSizes = size;
        if (g_fn.createDescPool(g_device, &pi, nullptr, &g_res.pool) != VK_SUCCESS)
            return fail();
        VkDescriptorSetLayout layouts[4] = {};
        if (!make_aa_layouts()) return fail();
        for (int i = 0; i < 4; ++i) layouts[i] = g_res.dsl[i];
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = g_res.pool;
        ai.descriptorSetCount = 4;
        ai.pSetLayouts = layouts;
        VkDescriptorSet sets[4] = {};
        if (g_fn.allocDescSets(g_device, &ai, sets) != VK_SUCCESS) return fail();
        g_res.fxaa.set = sets[0];
        g_res.edgesPass.set = sets[1];
        g_res.weightsPass.set = sets[2];
        g_res.blendPass.set = sets[3];
    }

    g_res.fs[0] = module(aa_fxaa_depth_frag_spv, AA_FXAA_DEPTH_FRAG_SPV_SIZE);
    if (!g_res.fs[0]) return fail();
    if (!make_pass(g_colorFormat, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_res.color.view,
                   g_res.dsl[0], g_res.fs[0], false, &g_res.fxaa))
        return fail();
    write_image(g_res.fxaa.set, 0, g_res.linear, g_res.srcColor.view,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_res.srcBoundView = g_res.srcColor.view;
    write_ubo(g_res.fxaa.set, 1, UBO_FXAA);

    /* Optional: write the filtered frame straight into the presented image
     * instead of g_res.color and copying it back.  A driver that refuses the
     * extra render pass simply keeps the copy-back path, which is why the
     * failure is logged and not fatal. */
    if (!make_inplace_pass(g_res.fxaa, g_res.fs[0], &g_res.fxaaInPlace)) {
        AA_LOG("prepare: no in-place FXAA target, copy-back stays");
        g_res.fxaaInPlace = Pass{};
    }

    /* Optional: the same pass writing straight into the screen image at the
     * scaled target extent, which removes the scale blit (K-5).  Failing to
     * build it only keeps the two-step path. */
    if (!make_scaled_pass(g_res.fxaa, g_res.fs[0], &g_res.fxaaScaled)) {
        AA_LOG("prepare: no fused FXAA target, scale blit stays");
        g_res.fxaaScaled = Pass{};
    }

    if (g_mode == AA_SMAA) {
        g_res.fs[1] = module(aa_smaa_edges_frag_spv, AA_SMAA_EDGES_FRAG_SPV_SIZE);
        g_res.fs[2] = module(aa_smaa_weights_frag_spv, AA_SMAA_WEIGHTS_FRAG_SPV_SIZE);
        g_res.fs[3] = module(aa_smaa_blend_frag_spv, AA_SMAA_BLEND_FRAG_SPV_SIZE);
        if (!g_res.fs[1] || !g_res.fs[2] || !g_res.fs[3]) return fail();
        if (!make_pass(VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       g_res.edges.view, g_res.dsl[1], g_res.fs[1], true,
                       &g_res.edgesPass) ||
            !make_pass(VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       g_res.blend.view, g_res.dsl[2], g_res.fs[2], true,
                       &g_res.weightsPass) ||
            !make_pass(g_colorFormat, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_res.color.view,
                       g_res.dsl[3], g_res.fs[3], true, &g_res.blendPass))
            return fail();
        write_ubo(g_res.edgesPass.set, 1, UBO_EDGES);
        write_image(g_res.edgesPass.set, 0, g_res.linear, g_res.srcColor.view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_image(g_res.weightsPass.set, 0, g_res.linear, g_res.edges.view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_image(g_res.weightsPass.set, 1, g_res.linear, g_res.area.view,
                    VK_IMAGE_LAYOUT_GENERAL);
        write_image(g_res.weightsPass.set, 2, g_res.linear, g_res.search.view,
                    VK_IMAGE_LAYOUT_GENERAL);
        write_ubo(g_res.weightsPass.set, 3, UBO_WEIGHTS);
        write_image(g_res.blendPass.set, 0, g_res.linear, g_res.srcColor.view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_image(g_res.blendPass.set, 1, g_res.linear, g_res.blend.view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        write_ubo(g_res.blendPass.set, 2, UBO_BLEND);

        if (!make_inplace_pass(g_res.blendPass, g_res.fs[3],
                               &g_res.blendInPlace)) {
            AA_LOG("prepare: no in-place SMAA target, copy-back stays");
            g_res.blendInPlace = Pass{};
        }
        if (!make_scaled_pass(g_res.blendPass, g_res.fs[3],
                              &g_res.blendScaled)) {
            AA_LOG("prepare: no fused SMAA target, scale blit stays");
            g_res.blendScaled = Pass{};
        }
    }

    g_res.ready = true;
    g_prepareFailures = 0;
    AA_LOG("prepare mode=%d %ux%u fmt=%d ready", (int)g_mode, width, height,
           (int)colorFormat);
    return 1;
}

/* Lazily build the AA objects for the first frame that needs them.  Shared by
 * the ordinary and the fused entry points so both count and report preparation
 * failures the same way. */
bool aa_ensure_prepared(uint32_t width, uint32_t height, VkFormat format)
{
    if (g_res.ready) return true;
    if (!g_device || !g_gdpa) return false;
    if (!wc3_aa_prepare(g_device, g_gdpa, width, height, format)) {
        ++g_prepareFailures;
        if (g_prepareFailures <= 3u || (g_prepareFailures % 600u) == 0u)
            AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)", width,
                   height, (int)format, g_prepareFailures);
        if (g_prepareFailures >= 3u) wc3_aa_disable();
        return false;
    }
    return true;
}

/* 1 when this frame may be filtered at all.
 *
 * The two modes are mask-based: the shaders run their 3x3 kernel only where
 * the guest back buffer's alpha says "3D layer", so the mask test is what keeps
 * the filter off the 2D UI.  A frame whose alpha nobody wrote is not "the
 * guest's clear colour": it is either the previous frame's mask or plain opaque
 * alpha, and filtering it would smooth the whole screen - the halo this mode
 * exists to prevent.  The bridge arms this while it is writing a mask (device
 * bound, carrier present, protocol not lost) and disarms it across a Reset,
 * where the back buffer it armed is gone.
 *
 * Read per frame, relaxed, like g_aaWanted: the value only changes on device
 * create/reset, i.e. between presents, and a stale read can only cost one
 * unfiltered frame - never a frame filtered without a mask, because the flag
 * moves to "armed" before the first masked frame is recorded and to
 * "disarmed" only after the frame that wrote it was presented. */
static bool aa_frame_allowed(void)
{
    if (g_aaFailed) return false;
    if (!g_aaWanted.load(std::memory_order_relaxed)) return false;
    return g_maskArmed.load(std::memory_order_relaxed);
}

extern "C" VkImage wc3_aa_apply_present(VkCommandBuffer cmd, VkImage srcImage,
                                       VkImageLayout srcLayout, uint32_t width,
                                       uint32_t height, VkFormat format,
                                       uint64_t slotKey, int sampleSource,
                                       VkImageLayout *srcEndLayout)
{
    if (srcEndLayout) *srcEndLayout = srcLayout;
    if (!aa_frame_allowed() || !cmd ||
        !srcImage || !width || !height || format == VK_FORMAT_UNDEFINED ||
        srcLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        return VK_NULL_HANDLE;

    if (!aa_activate_scratch(slotKey, width, height, format))
        return VK_NULL_HANDLE;

    if (!aa_ensure_prepared(width, height, format))
        return VK_NULL_HANDLE;

    /* The filtered frame is either in our scratch colour image or, when the
     * source could take it, already inside srcImage.  Returning srcImage in the
     * second case keeps every caller's "blit/copy from this image" contract
     * unchanged, and wc3_aa_apply_present_inplace() detects it by identity to
     * skip the copy back. */
    const bool inPlace =
        aa_run_from_source(cmd, srcImage, srcLayout, width, height, format,
                           sampleSource != 0, srcEndLayout);
    return inPlace ? srcImage : g_res.color.image;
}

extern "C" int wc3_aa_apply_present_scaled(
    VkCommandBuffer cmd, VkImage srcImage, VkImageLayout srcLayout,
    uint32_t srcW, uint32_t srcH, VkFormat srcFormat, VkImage dstImage,
    VkImageLayout dstLayout, uint32_t dstW, uint32_t dstH, uint64_t slotKey,
    int sampleSource, VkImageLayout *srcEndLayout)
{
    if (srcEndLayout) *srcEndLayout = srcLayout;

    /* Every check below is a precondition the caller cannot see.  Refuse
     * before recording anything: the caller then runs the two-step path on the
     * same command buffer and the frame is still exact. */
    if (!aa_frame_allowed() || !cmd ||
        !srcImage || !dstImage || !srcW || !srcH || !dstW || !dstH ||
        srcFormat == VK_FORMAT_UNDEFINED ||
        srcLayout == VK_IMAGE_LAYOUT_UNDEFINED ||
        dstLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        return 0;
    /* The destination is the screen image.  The pass, its pipeline and the
     * sampler are built for the guest chain's format, and a copy between
     * different 32-bit formats would reinterpret texels rather than scale. */
    if (srcFormat != g_colorFormat) return 0;
    uint32_t scaleX = 0, scaleY = 0;
    /* 1:1 is the copy path of the ordinary pass, 2x is the exact canvas; a
     * fractional relation keeps the two-step path. */
    if (!wc3_aa_scale_ratio(srcW, srcH, dstW, dstH, &scaleX, &scaleY))
        return 0;

    if (!aa_activate_scratch(slotKey, srcW, srcH, srcFormat)) return 0;
    if (!aa_ensure_prepared(srcW, srcH, srcFormat)) return 0;

    const Pass &last =
        g_mode == AA_FXAA ? g_res.fxaaScaled : g_res.blendScaled;
    if (last.rp == VK_NULL_HANDLE || last.pipe == VK_NULL_HANDLE) return 0;

    VkFramebuffer fb = aa_scaled_target(dstImage, dstW, dstH, srcFormat, last);
    if (fb == VK_NULL_HANDLE) return 0;

    /* From here the frame is ours: the filter's last pass writes the screen
     * image directly and the caller must not copy or blit afterwards. */
    VkImageView srcView =
        (sampleSource && g_sampleable) ? aa_view_for(srcImage, srcFormat)
                                       : VK_NULL_HANDLE;
    if (srcView != VK_NULL_HANDLE) {
        VkImageMemoryBarrier toRead = barrier(
            srcImage, srcLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
            1, &toRead);
        bind_src_view(srcView);
        if (srcEndLayout)
            *srcEndLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    } else {
        VkImageMemoryBarrier toSrc = barrier(
            srcImage, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
            &toSrc);

        VkImageMemoryBarrier pre = barrier(
            g_res.srcColor.image, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                0, nullptr, 1, &pre);

        VkImageCopy cp{};
        cp.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cp.srcSubresource.layerCount = 1;
        cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cp.dstSubresource.layerCount = 1;
        cp.extent = { srcW, srcH, 1 };
        g_fn.cmdCopyImage(cmd, srcImage,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          g_res.srcColor.image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

        VkImageMemoryBarrier post = barrier(
            g_res.srcColor.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                nullptr, 0, nullptr, 1, &post);
        bind_src_view(g_res.srcColor.view);
        if (srcEndLayout) *srcEndLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }

    /* The present pass leaves the screen image in TRANSFER_DST before choosing
     * a path; the fused render pass needs it as a colour attachment and leaves
     * it in PRESENT_SRC_KHR, ready for vkQueuePresentKHR. */
    VkImageMemoryBarrier toAtt = barrier(
        dstImage, dstLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                            0, nullptr, 0, nullptr, 1, &toAtt);

    aa_lut_init(cmd);
    aa_run_chain(cmd, fb, &last, dstW, dstH, (float)scaleX, (float)scaleY);
    return 1;
}

extern "C" int wc3_aa_present_wanted(void)
{
    /* The dormant/direct path asks this before note_guest_swapchain() ever
     * attaches the device, i.e. before wc3_aa_set_device() loads the mode.
     * Without loading here the first swap chain is created without
     * TRANSFER_SRC, so the present pass silently skips AA until the window is
     * recreated (minimize/restore).  Reads the environment once. */
    aa_load_mode();
    return g_aaWanted.load(std::memory_order_relaxed) && !g_aaFailed ? 1 : 0;
}

extern "C" int wc3_aa_wants_sample(void)
{
    aa_load_mode();
    return g_sampleable && !g_aaFailed &&
                   g_aaWanted.load(std::memory_order_relaxed)
               ? 1
               : 0;
}

extern "C" int wc3_aa_apply_present_inplace(
    VkCommandBuffer cmd, VkImage srcImage, VkImageLayout srcLayout,
    VkImageLayout dstLayout, uint32_t width, uint32_t height, VkFormat format,
    uint64_t slotKey)
{
    VkImage filtered = wc3_aa_apply_present(cmd, srcImage, srcLayout, width,
                                            height, format, slotKey, 0, nullptr);
    if (filtered == VK_NULL_HANDLE) return 0;

    if (filtered == srcImage) {
        /* The chain rendered into the presented image itself.  It is already in
         * TRANSFER_SRC_OPTIMAL with its writes visible to a transfer read; only
         * the transition the presentation engine needs is left. */
        VkImageMemoryBarrier toPresent = barrier(
            srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstLayout,
            VK_ACCESS_TRANSFER_READ_BIT, 0, VK_IMAGE_ASPECT_COLOR_BIT);
        g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                nullptr, 0, nullptr, 1, &toPresent);
        return 1;
    }

    /* The direct WSI path has no second swap chain: the filtered image has to
     * go back into the image VK_KHR_swapchain will present.  The source image
     * is still held in TRANSFER_SRC_OPTIMAL by aa_run_from_source() and is no
     * longer read after the copy into the scratch chain, so it can become the
     * copy destination and then return to PRESENT_SRC_KHR. */
    VkImageMemoryBarrier toDst = barrier(
        srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &toDst);

    VkImageCopy cp{};
    cp.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.srcSubresource.layerCount = 1;
    cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.dstSubresource.layerCount = 1;
    cp.extent = { width, height, 1 };
    g_fn.cmdCopyImage(cmd, filtered, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      srcImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

    VkImageMemoryBarrier toPresent = barrier(
        srcImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dstLayout,
        VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                            nullptr, 0, nullptr, 1, &toPresent);
    return 1;
}

extern "C" void wc3_aa_flush_screen_targets(void)
{
    /* The caller destroys the screen swap chain around this call; its images
     * may be recycled by the next chain, so no cached view or framebuffer may
     * survive.  The caller is responsible for the device being idle, which the
     * present pass guarantees around every screen-chain rebuild. */
    aa_release_scaled();
}

void wc3_aa_shutdown(VkDevice device)
{
    /* The caller destroys the device immediately after this, with the device
     * idle.  Destroy our own images, buffers, pipelines and pools now; the
     * old code dropped the handles and relied on device destruction, which
     * made a resize look like a leak until the process ended. */
    if (g_device) {
        /* The device is idle here by contract: the caller destroys it right
         * after this call, so the in-place framebuffers are safe to drop. */
        aa_release_inplace();
        for (Res &r : g_retired) res_destroy(r);
        g_retired.clear();
        res_destroy(g_res);
        for (unsigned i = 0; i < kScratchMax; ++i)
            res_destroy(g_scratch[i].res);
        /* After every set is gone: the fused cache is keyed by their render
         * passes. */
        aa_release_scaled();
    } else {
        g_retired.clear();
        g_scaledDst.clear();
        g_res = Res{};
    }
    /* Nothing can be destroyed when the device is already gone, but the handles
     * are stale in either case. */
    g_inplace.clear();
    g_inplaceAllowed = false;
    g_sampleable = false;
    for (unsigned i = 0; i < kScratchMax; ++i) g_scratch[i] = Scratch{};
    g_activeSlot = -1;
    g_scratchClock = 0;
    g_scratchBuilds = 0;
    g_prepareFailures = 0;
    g_device = VK_NULL_HANDLE;
    g_gdpa = nullptr;
    g_colorFormat = VK_FORMAT_UNDEFINED;
    g_width = g_height = 0;
    g_targetW = g_targetH = 0;
    g_mode = AA_OFF;
    g_modeRequested = AA_OFF;
    g_modeLoaded = false;
    g_aaWanted.store(false, std::memory_order_relaxed);
    g_aaFailed = false;
    /* A restarted game gets a fresh bridge that arms this again on its own
     * device; until then no frame may be filtered. */
    g_maskArmed.store(false, std::memory_order_relaxed);
    (void)device;
}

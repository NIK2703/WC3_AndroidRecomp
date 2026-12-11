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

#include "aa_shaders.h"
#include "present_target.h"
#include "wc3_debug.h"

#include <vulkan/vulkan.h>
#include <android/log.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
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
    PFN_vkCmdBindDescriptorSets2KHR cmdBindDescSets2 = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;

    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
};

Fns g_fn;

/* ---------------------------------------------------------- discovery ---- */

struct ViewInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspects = 0;
};

struct ImageInfo {
    VkExtent3D extent = { 0, 0, 1 };
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    bool swapchain = false;
};

struct FbInfo {
    VkImageView color = VK_NULL_HANDLE;
    VkImageView depth = VK_NULL_HANDLE;
};

struct RpInfo {
    VkImageLayout colorFinal = VK_IMAGE_LAYOUT_UNDEFINED;
};

std::mutex g_mapMutex;
std::unordered_map<VkImageView, ViewInfo> g_views;
std::unordered_map<VkFramebuffer, FbInfo> g_fbs;
std::unordered_map<VkRenderPass, RpInfo> g_rpInfo;
std::unordered_map<VkImage, ImageInfo> g_imageInfo;

enum Mode { AA_OFF = 0, AA_FXAA = 1, AA_SMAA = 2 };
Mode g_mode = AA_OFF;
Mode g_modeRequested = AA_OFF;
bool g_modeLoaded = false;
std::atomic<bool> g_aaWanted{false};
bool g_aaFailed = false;

/* In-frame AA is retired.  The present pass owns the one frame boundary and
 * calls wc3_aa_apply_present(); tracking render scopes and descriptor binds
 * here would only add per-call overhead for work that is no longer done. */
constexpr bool kTrackScopes = false;

uint32_t g_memoryTypes[32] = {};
PFN_vkGetPhysicalDeviceMemoryProperties g_getMemProps = nullptr;
VkPhysicalDevice g_physical = VK_NULL_HANDLE;

/* -------------------------------------------------------------- scope ---- */

enum class ScopeKind { None, RenderPass, Dynamic };

/* Last binding DXVK recorded for descriptor set 0, and how to hand it back.
 * The AA chain binds its own descriptor set at index 0, so index 0 has to be
 * returned to DXVK exactly as it was.  DXVK caches the binding per index and
 * does not re-emit one it believes is unchanged, so an unrestored index 0 is
 * not cosmetic: the next draws would sample the AA chain's images instead of
 * their own textures.
 *
 * Only index 0 is restored.  A multi-set bind call is not replayed as a whole:
 * DXVK may bind set 1 later, and replaying the old call would undo that newer
 * binding.  Instead the dynamic-offset count belonging to set 0 is taken from
 * its descriptor set layout, so set 0 can be rebound alone with exactly the
 * offsets it had. */
struct BoundDesc {
    bool valid = false;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t dynCount = 0;
    uint32_t offsets[16] = {};

    bool restorable() const { return valid && set != VK_NULL_HANDLE; }
};

struct CmdState {
    ScopeKind kind = ScopeKind::None;

    /* The finished image AA reads and writes. */
    VkImage color = VK_NULL_HANDLE;
    VkFormat colorFormat = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags colorUsage = 0;
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImageLayout colorFinal = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t colorW = 0, colorH = 0;
    uint32_t colorCount = 0;

    bool hasDepth = false;
    bool mainTarget = false;

    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
};

std::unordered_map<VkCommandBuffer, CmdState> g_cmdStates;

/* Live DXVK bindings of a command buffer, restored after the AA draws. */
struct CmdBinds {
    VkPipeline pipe = VK_NULL_HANDLE;
    BoundDesc desc;
};
std::unordered_map<VkCommandBuffer, CmdBinds> g_binds;

/* Descriptor-set layout -> number of dynamic descriptors it declares.  Needed
 * to split the dynamic-offset array of a multi-set bind and recover the
 * offsets of set 0 alone. */
std::unordered_map<VkDescriptorSetLayout, uint32_t> g_descDyn;

/* Pipeline layout -> its set layouts, so set 0's descriptor set layout can be
 * found from the layout DXVK passes to vkCmdBindDescriptorSets. */
struct PlInfo {
    uint32_t count = 0;
    VkDescriptorSetLayout sets[8] = {};
};
std::unordered_map<VkPipelineLayout, PlInfo> g_plInfo;

/* Images of the guest swap chain, as returned by vkGetSwapchainImagesKHR.
 * They are registered by the present pass; a depth-bearing swap-chain scope is
 * not filtered because the internal back buffer is the frame target. */
std::vector<VkImage> g_scImages;

/* ---------------------------------------------------------------- state --- */

VkDevice g_device = VK_NULL_HANDLE;
PFN_vkGetDeviceProcAddr g_gdpa = nullptr;
VkFormat g_colorFormat = VK_FORMAT_UNDEFINED;
uint32_t g_width = 0, g_height = 0;
/* Fallback reference extent: DXVK's swap-chain extent, learned when the swap
 * chain is created.  frame_extent() prefers the guest mode. */
uint32_t g_targetW = 0, g_targetH = 0;

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
struct AaStatus {
    uint32_t frames = 0;
    uint32_t mainScopes = 0;
    uint32_t passes = 0;
    uint32_t notMain = 0;
    uint32_t noUsage = 0;
    uint32_t noSet = 0;
};
AaStatus g_status;
#define AA_COUNT(field) (++g_status.field)
#else
#define AA_COUNT(field) ((void)0)
#endif

bool frame_extent(uint32_t *w, uint32_t *h)
{
    uint32_t mw = 0, mh = 0;
    if (wc3_present_target_mode_extent(&mw, &mh) && mw && mh) {
        *w = mw;
        *h = mh;
        return true;
    }
    if (g_targetW && g_targetH) {
        *w = g_targetW;
        *h = g_targetH;
        return true;
    }
    return false;
}

/* The frame's own colour target: an extent the frame itself is known to use.
 * Offscreen passes (portraits, shadows, tooltips) are created at their own
 * sizes and are not the image the fullscreen pass should filter.
 *
 * Two witnesses, because either one of them can lag:
 *  - the guest mode the mode layer publishes.  Off the grid DXVK's swap chain
 *    is the window size while the guest back buffer stays at the guest mode.
 *  - DXVK's own swap-chain extent.  A guest mode change inside the game
 *    re-creates the swap chain at the new size immediately, while the mode
 *    layer can keep the previous mode until its presentation shape restarts.
 * The main target is a depth-bearing image at either extent, outside the swap
 * chain.  This selects the finished frame, not a 3D/2D boundary. */
bool is_frame_extent(uint32_t w, uint32_t h)
{
    uint32_t fw = 0, fh = 0;
    if (frame_extent(&fw, &fh) && w == fw && h == fh) return true;
    if (g_targetW && g_targetH && w == g_targetW && h == g_targetH) return true;
    return false;
}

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
 * instead of leaking a whole set. */
constexpr unsigned kScratchMax = 8;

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
    if (p.pl != VK_NULL_HANDLE && g_fn.destroyPipelineLayout)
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

void flush_retired()
{
    if (!g_device || !g_fn.deviceWaitIdle) return;
    g_fn.deviceWaitIdle(g_device);
    for (Res &r : g_retired) res_destroy(r);
    g_retired.clear();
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

bool is_dynamic_desc(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

void aa_load_mode()
{
    if (g_modeLoaded) return;
    const char *mode = getenv("WC3_AA_MODE");
    /* msaa2/msaa4 are D3D9 multisample modes, not post-process modes.  The
     * D3D9 thin layer forces them through D3DPRESENT_PARAMETERS.  Keeping the
     * post-process off here makes MSAA and FXAA/SMAA mutually exclusive. */
    g_modeRequested = mode && std::strcmp(mode, "fxaa") == 0 ? AA_FXAA
                   : mode && std::strcmp(mode, "smaa") == 0 ? AA_SMAA : AA_OFF;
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

    VkPipelineLayoutCreateInfo pli{};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    if (g_fn.createPipelineLayout(g_device, &pli, nullptr, &out->pl) != VK_SUCCESS)
        return false;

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
    pci.layout = out->pl;
    pci.renderPass = out->rp;
    return g_fn.createPipelines(g_device, VK_NULL_HANDLE, 1, &pci, nullptr,
                                &out->pipe) == VK_SUCCESS;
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
    constexpr uint32_t kFloatsPerSlot = kUboStride / sizeof(float);
    float data[kFloatsPerSlot * kUboSlots] = {};
    const float invW = 1.0f / (float)g_width;
    const float invH = 1.0f / (float)g_height;

    /* FXAA: { invRes } */
    data[UBO_FXAA * kFloatsPerSlot + 0] = invW;
    data[UBO_FXAA * kFloatsPerSlot + 1] = invH;

    /* Edges: { invRes } */
    data[UBO_EDGES * kFloatsPerSlot + 0] = invW;
    data[UBO_EDGES * kFloatsPerSlot + 1] = invH;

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

/* Run FXAA or SMAA from srcColor into g_res.color, leaving the result in
 * TRANSFER_SRC_OPTIMAL and visible to a transfer read. */
void aa_run_chain(VkCommandBuffer cmd)
{
    VkClearValue clearValue{};
    auto run = [&](Pass &p) {
        VkRenderPassBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        bi.renderPass = p.rp;
        bi.framebuffer = p.fb;
        bi.renderArea.extent = { g_width, g_height };
        if (p.clear) {
            bi.clearValueCount = 1;
            bi.pClearValues = &clearValue;
        }
        g_fn.cmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        g_fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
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

    if (g_mode == AA_FXAA) {
        run(g_res.fxaa);
    } else {
        run(g_res.edgesPass);
        read_after_write(g_res.edges.image);
        run(g_res.weightsPass);
        read_after_write(g_res.blend.image);
        run(g_res.blendPass);
    }

    VkImageMemoryBarrier b = barrier(
        g_res.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &b);
}

/* Copy the finished colour into srcColor, run the chain, and leave
 * g_res.color in TRANSFER_SRC_OPTIMAL for the caller's blit/copy.  The source
 * image is only read.  This is the present-pass entry point: it never writes
 * back to the guest swap-chain image. */
void aa_run_from_source(VkCommandBuffer cmd, VkImage colorImage,
                        VkImageLayout srcLayout, uint32_t w, uint32_t h)
{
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

    aa_lut_init(cmd);
    aa_run_chain(cmd);
}

/* Copy the finished colour into srcColor, run AA, copy the result back, and
 * leave the target in dstLayout.  Called with the target outside any rendering
 * scope. */
void aa_process(VkCommandBuffer cmd, VkImage colorImage,
                VkImageLayout srcLayout, VkImageLayout dstLayout,
                VkPipelineStageFlags dstStage, VkAccessFlags dstAccess,
                uint32_t w, uint32_t h)
{
    VkImageMemoryBarrier b = barrier(
        colorImage, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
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

    aa_lut_init(cmd);
    aa_run_chain(cmd);

    VkImageMemoryBarrier bDst = barrier(
        colorImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &bDst);

    g_fn.cmdCopyImage(cmd, g_res.color.image,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, colorImage,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

    VkImageMemoryBarrier bOut = barrier(
        colorImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dstLayout,
        VK_ACCESS_TRANSFER_WRITE_BIT, dstAccess, VK_IMAGE_ASPECT_COLOR_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0,
                            0, nullptr, 0, nullptr, 1, &bOut);
}

void restore_state(VkCommandBuffer cmd, const CmdBinds &binds)
{
    /* Pipeline first, then the set: vkCmdBindDescriptorSets requires the
     * pipeline layout of the currently bound pipeline to be compatible with
     * the set being bound.  Bound the other way round, the set would be
     * installed while the chain's last pipeline is still current, which is a
     * validation error and is allowed to be dropped by the driver - the next
     * DXVK draw would then run with descriptor set 0 missing and lose its
     * textures or its transform.  DXVK tracks both per command buffer and
     * re-emits them only when they change, so both must be restored. */
    if (binds.pipe)
        g_fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, binds.pipe);
    if (binds.desc.restorable())
        g_fn.cmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             binds.desc.layout, 0, 1, &binds.desc.set,
                             binds.desc.dynCount, binds.desc.offsets);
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
bool aa_apply_fullscreen(VkCommandBuffer cmd, const CmdState &st,
                         const CmdBinds &binds)
{
    if (!g_aaWanted.load(std::memory_order_relaxed) || g_aaFailed) return false;
    if (!st.color || st.colorFormat == VK_FORMAT_UNDEFINED ||
        !st.colorW || !st.colorH)
        return false;
    if (st.kind == ScopeKind::Dynamic && st.colorCount != 1) {
        static unsigned many = 0;
        if (many++ < 3)
            AA_LOG("fullscreen: %u colour attachments", st.colorCount);
        return false;
    }
    /* The AA chain leaves its own pipeline and descriptor set 0 bound.  DXVK
     * caches both per command buffer, so a binding that cannot be replayed
     * exactly would make the next draws sample the AA textures instead of
     * their own.  Refuse rather than corrupt the frame that follows. */
    if (!binds.pipe || !binds.desc.restorable()) {
        static unsigned noSet = 0;
        if (noSet < 6u || (noSet % 600u) == 0u)
            AA_LOG("fullscreen: bindings not restorable (pipe=%d valid=%d "
                   "dyn=%u)",
                   binds.pipe ? 1 : 0, binds.desc.valid ? 1 : 0,
                   binds.desc.dynCount);
        ++noSet;
        AA_COUNT(noSet);
        return false;
    }
    const VkImageUsageFlags need = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((st.colorUsage & need) != need) {
        static unsigned noUsage = 0;
        if (noUsage < 6u || (noUsage % 600u) == 0u)
            AA_LOG("fullscreen: skip %ux%u, target usage 0x%x has no transfer",
                   st.colorW, st.colorH, (unsigned)st.colorUsage);
        ++noUsage;
        AA_COUNT(noUsage);
        return false;
    }
    const VkImageLayout layout = st.kind == ScopeKind::RenderPass
                                     ? st.colorFinal
                                     : st.colorLayout;
    if (layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        static unsigned noLayout = 0;
        if (noLayout++ < 3)
            AA_LOG("fullscreen: %ux%u final layout unknown", st.colorW,
                   st.colorH);
        return false;
    }
    if (!aa_activate_scratch((uint64_t)(uintptr_t)st.color, st.colorW,
                             st.colorH, st.colorFormat))
        return false;
    if (!g_res.ready) {
        if (!g_device || !g_gdpa) return false;
        if (!wc3_aa_prepare(g_device, g_gdpa, st.colorW, st.colorH,
                            st.colorFormat)) {
            ++g_prepareFailures;
            if (g_prepareFailures <= 3u || (g_prepareFailures % 600u) == 0u)
                AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)",
                       st.colorW, st.colorH, (int)st.colorFormat,
                       g_prepareFailures);
            return false;
        }
    }

    aa_process(cmd, st.color, layout, layout,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
               st.colorW, st.colorH);
    restore_state(cmd, binds);

    AA_COUNT(passes);
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    ++g_status.frames;
    static unsigned applied = 0;
    if (applied < 6u || (applied % 600u) == 0u)
        AA_LOG("fullscreen AA %ux%u fmt=%d layout=%d", st.colorW, st.colorH,
               (int)st.colorFormat, (int)layout);
    ++applied;
    if ((g_status.frames % 240u) == 0u)
        AA_LOG("status frames=%u mainScopes=%u passes=%u notMain=%u "
               "noUsage=%u noSet=%u",
               g_status.frames, g_status.mainScopes, g_status.passes,
               g_status.notMain, g_status.noUsage, g_status.noSet);
#endif
    return true;
}

[[maybe_unused]] void finish_scope(VkCommandBuffer cmd)
{
    CmdState st;
    CmdBinds binds;
    bool have = false;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        auto it = g_cmdStates.find(cmd);
        if (it != g_cmdStates.end() && it->second.kind != ScopeKind::None) {
            st = it->second;
            it->second.kind = ScopeKind::None;
            have = true;
        }
        auto b = g_binds.find(cmd);
        if (b != g_binds.end()) binds = b->second;
    }
    if (have && st.mainTarget) aa_apply_fullscreen(cmd, st, binds);
}

/* ------------------------------------------------------------ wrappers --- */

VKAPI_ATTR VkResult VKAPI_CALL wrap_create_image_view(
    VkDevice device, const VkImageViewCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkImageView *view)
{
    VkResult r = g_fn.createImageView(device, info, alloc, view);
    if (r == VK_SUCCESS && view && *view) {
        ViewInfo v;
        v.image = info->image;
        v.format = info->format;
        v.aspects = info->subresourceRange.aspectMask;
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_views[*view] = v;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_image_view(
    VkDevice device, VkImageView view, const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_views.erase(view);
    }
    g_fn.destroyImageView(device, view, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_create_desc_layout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkDescriptorSetLayout *out)
{
    VkResult r = g_fn.createDescLayout(device, info, alloc, out);
    aa_load_mode();
    if (r == VK_SUCCESS && out && *out && info &&
        g_aaWanted.load(std::memory_order_relaxed)) {
        uint32_t dyn = 0;
        for (uint32_t i = 0; i < info->bindingCount; ++i) {
            const VkDescriptorSetLayoutBinding &b = info->pBindings[i];
            if (is_dynamic_desc(b.descriptorType)) dyn += b.descriptorCount;
        }
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_descDyn[*out] = dyn;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_desc_layout(
    VkDevice device, VkDescriptorSetLayout layout,
    const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_descDyn.erase(layout);
    }
    g_fn.destroyDescLayout(device, layout, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_create_pipeline_layout(
    VkDevice device, const VkPipelineLayoutCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkPipelineLayout *out)
{
    VkResult r = g_fn.createPipelineLayout(device, info, alloc, out);
    aa_load_mode();
    if (r == VK_SUCCESS && out && *out && info &&
        g_aaWanted.load(std::memory_order_relaxed)) {
        PlInfo pl;
        pl.count = info->setLayoutCount < 8 ? info->setLayoutCount : 8;
        for (uint32_t i = 0; i < pl.count; ++i) pl.sets[i] = info->pSetLayouts[i];
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_plInfo[*out] = pl;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_pipeline_layout(
    VkDevice device, VkPipelineLayout layout,
    const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_plInfo.erase(layout);
    }
    g_fn.destroyPipelineLayout(device, layout, alloc);
}

/* DXVK 1.10.3 renders through classic render passes.  Only the final layout is
 * needed now: AA runs after the pass has ended and restores that layout. */
VKAPI_ATTR VkResult VKAPI_CALL wrap_create_render_pass(
    VkDevice device, const VkRenderPassCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkRenderPass *rp)
{
    VkResult r = g_fn.createRenderPass(device, info, alloc, rp);
    aa_load_mode();
    if (r != VK_SUCCESS || !rp || !*rp || !info ||
        g_modeRequested == AA_OFF || !info->pAttachments ||
        info->attachmentCount < 1 || info->subpassCount != 1 ||
        !info->pSubpasses)
        return r;

    const VkSubpassDescription &sub = info->pSubpasses[0];
    if (sub.colorAttachmentCount != 1 || !sub.pColorAttachments) return r;
    const uint32_t idx = sub.pColorAttachments[0].attachment;
    if (idx >= info->attachmentCount) return r;
    const VkImageLayout final = info->pAttachments[idx].finalLayout;
    if (final == VK_IMAGE_LAYOUT_UNDEFINED) return r;

    RpInfo ri;
    ri.colorFinal = final;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_rpInfo[*rp] = ri;
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_render_pass(
    VkDevice device, VkRenderPass rp, const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_rpInfo.erase(rp);
    }
    g_fn.destroyRenderPass(device, rp, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_create_framebuffer(
    VkDevice device, const VkFramebufferCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkFramebuffer *fb)
{
    VkResult r = g_fn.createFramebuffer(device, info, alloc, fb);
    if (r == VK_SUCCESS && fb && *fb && info && info->pAttachments) {
        FbInfo f;
        std::lock_guard<std::mutex> lock(g_mapMutex);
        for (uint32_t i = 0; i < info->attachmentCount; ++i) {
            auto it = g_views.find(info->pAttachments[i]);
            if (it == g_views.end()) continue;
            if (it->second.aspects & (VK_IMAGE_ASPECT_DEPTH_BIT |
                                      VK_IMAGE_ASPECT_STENCIL_BIT)) {
                if (!f.depth) f.depth = info->pAttachments[i];
            } else if (!f.color) {
                f.color = info->pAttachments[i];
            }
        }
        g_fbs[*fb] = f;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_framebuffer(
    VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_fbs.erase(fb);
    }
    g_fn.destroyFramebuffer(device, fb, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_create_image(
    VkDevice device, const VkImageCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkImage *image)
{
    aa_load_mode();
    /* The fullscreen copy needs TRANSFER_SRC/DST on the frame target.  DXVK's
     * D3D9 back buffer is an ordinary colour-attachment image that has no
     * reason to ask for them, so add them at creation while AA is requested. */
    VkImageCreateInfo ci;
    const VkImageCreateInfo *ciPtr = info;
    if (info && g_aaWanted.load(std::memory_order_relaxed) &&
        (info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
        !(info->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) &&
        info->mipLevels == 1 && info->arrayLayers == 1 &&
        info->samples == VK_SAMPLE_COUNT_1_BIT &&
        info->format != VK_FORMAT_UNDEFINED) {
        const VkImageUsageFlags need = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ((info->usage & need) != need) {
            ci = *info;
            ci.usage |= need;
            ciPtr = &ci;
        }
    }
    VkResult r = g_fn.createImage(device, ciPtr, alloc, image);
    if (r == VK_SUCCESS && image && *image && info &&
        (info->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        ImageInfo ii;
        ii.extent = info->extent;
        ii.format = info->format;
        ii.usage = ciPtr->usage;
        ii.samples = info->samples;
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_imageInfo[*image] = ii;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_image(
    VkDevice device, VkImage image, const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_imageInfo.erase(image);
    }
    g_fn.destroyImage(device, image, alloc);
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_begin_render_pass(
    VkCommandBuffer cmd, const VkRenderPassBeginInfo *info,
    VkSubpassContents contents)
{
    g_fn.cmdBeginRenderPass(cmd, info, contents);
    if (!g_aaWanted.load(std::memory_order_relaxed) || !info ||
        !info->framebuffer)
        return;
    if (!kTrackScopes) return;

    CmdState st;
    st.kind = ScopeKind::RenderPass;
    st.rp = info->renderPass;
    st.fb = info->framebuffer;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_cmdStates[cmd] = st;

    auto f = g_fbs.find(info->framebuffer);
    if (f == g_fbs.end() || !f->second.color) return;

    auto v = g_views.find(f->second.color);
    if (v == g_views.end()) return;
    auto ii = g_imageInfo.find(v->second.image);
    if (ii == g_imageInfo.end() ||
        ii->second.samples != VK_SAMPLE_COUNT_1_BIT)
        return;

    st.color = v->second.image;
    st.colorFormat = ii->second.format;
    st.colorUsage = ii->second.usage;
    st.colorW = ii->second.extent.width;
    st.colorH = ii->second.extent.height;
    st.hasDepth = f->second.depth != VK_NULL_HANDLE;

    const bool secondary =
        contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
    st.mainTarget = st.hasDepth && !secondary && !ii->second.swapchain &&
                    is_frame_extent(st.colorW, st.colorH);

    auto p = g_rpInfo.find(info->renderPass);
    if (p != g_rpInfo.end()) st.colorFinal = p->second.colorFinal;
    if (st.mainTarget && st.colorFinal == VK_IMAGE_LAYOUT_UNDEFINED) {
        static unsigned noFinal = 0;
        if (noFinal++ < 3)
            AA_LOG("scope %ux%u: final layout unknown, fullscreen AA off",
                   st.colorW, st.colorH);
        st.mainTarget = false;
    }

    if (st.mainTarget) {
        AA_COUNT(mainScopes);
        static unsigned scopes = 0;
        if (scopes < 8u || (scopes % 120u) == 0u)
            AA_LOG("main scope %ux%u fmt=%d depth=%d final=%d", st.colorW,
                   st.colorH, (int)st.colorFormat, st.hasDepth ? 1 : 0,
                   (int)st.colorFinal);
        ++scopes;
        if (!g_res.ready && g_device && g_gdpa) {
            if (aa_activate_scratch((uint64_t)(uintptr_t)st.color, st.colorW,
                                    st.colorH, st.colorFormat) &&
                !wc3_aa_prepare(g_device, g_gdpa, st.colorW, st.colorH,
                                st.colorFormat)) {
                ++g_prepareFailures;
                if (g_prepareFailures <= 3u ||
                    (g_prepareFailures % 600u) == 0u)
                    AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)",
                           st.colorW, st.colorH, (int)st.colorFormat,
                           g_prepareFailures);
            }
        }
    } else if (st.hasDepth && !secondary) {
        AA_COUNT(notMain);
    }

    g_cmdStates[cmd] = st;
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_end_render_pass(VkCommandBuffer cmd)
{
    g_fn.cmdEndRp(cmd);
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_begin_rendering(
    VkCommandBuffer cmd, const VkRenderingInfo *info)
{
    g_fn.cmdBeginRendering(cmd, info);
    if (!g_aaWanted.load(std::memory_order_relaxed) || !info) return;
    if (!kTrackScopes) return;

    CmdState st;
    st.kind = ScopeKind::Dynamic;
    st.colorCount = info->colorAttachmentCount;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_cmdStates[cmd] = st;

    if (info->colorAttachmentCount && info->pColorAttachments) {
        const VkRenderingAttachmentInfo &c0 = info->pColorAttachments[0];
        if (c0.imageView && !c0.resolveImageView) {
            auto v = g_views.find(c0.imageView);
            if (v != g_views.end()) {
                auto ii = g_imageInfo.find(v->second.image);
                if (ii != g_imageInfo.end() &&
                    ii->second.samples == VK_SAMPLE_COUNT_1_BIT) {
                    st.color = v->second.image;
                    st.colorFormat = ii->second.format;
                    st.colorUsage = ii->second.usage;
                    st.colorW = ii->second.extent.width;
                    st.colorH = ii->second.extent.height;
                    st.colorLayout = c0.imageLayout;
                }
            }
        }
    }

    st.hasDepth = info->pDepthAttachment &&
                  info->pDepthAttachment->imageView != VK_NULL_HANDLE;
    const bool secondary =
        (info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0;
    bool swapchain = false;
    {
        auto ii = g_imageInfo.find(st.color);
        swapchain = ii != g_imageInfo.end() && ii->second.swapchain;
    }
    st.mainTarget = st.hasDepth && !secondary && !swapchain &&
                    is_frame_extent(st.colorW, st.colorH);

    if (st.mainTarget) {
        AA_COUNT(mainScopes);
        static unsigned scopes = 0;
        if (scopes < 8u || (scopes % 120u) == 0u)
            AA_LOG("main scope %ux%u fmt=%d depth=%d load0=%d", st.colorW,
                   st.colorH, (int)st.colorFormat, st.hasDepth ? 1 : 0,
                   st.colorCount ? (int)info->pColorAttachments[0].loadOp
                                 : -1);
        ++scopes;
        if (!g_res.ready && g_device && g_gdpa) {
            if (aa_activate_scratch((uint64_t)(uintptr_t)st.color, st.colorW,
                                    st.colorH, st.colorFormat) &&
                !wc3_aa_prepare(g_device, g_gdpa, st.colorW, st.colorH,
                                st.colorFormat)) {
                ++g_prepareFailures;
                if (g_prepareFailures <= 3u ||
                    (g_prepareFailures % 600u) == 0u)
                    AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)",
                           st.colorW, st.colorH, (int)st.colorFormat,
                           g_prepareFailures);
            }
        }
    } else if (st.hasDepth && !secondary) {
        AA_COUNT(notMain);
    }

    g_cmdStates[cmd] = st;
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_end_rendering(VkCommandBuffer cmd)
{
    g_fn.cmdEndRendering(cmd);
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_pipeline(VkCommandBuffer cmd,
                                                  VkPipelineBindPoint bp,
                                                  VkPipeline pipeline)
{
    g_fn.cmdBindPipeline(cmd, bp, pipeline);
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    if (!kTrackScopes) return;
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_binds[cmd].pipe = pipeline;
}

/* Record what DXVK just bound.  Two entry points reach the driver: the core
 * vkCmdBindDescriptorSets, and vkCmdBindDescriptorSets2KHR, which DXVK prefers
 * whenever the loader exposes VK_KHR_maintenance6. */
void record_bind(VkCommandBuffer cmd, VkShaderStageFlags stages,
                 VkPipelineLayout layout, uint32_t firstSet,
                 uint32_t setCount, const VkDescriptorSet *sets,
                 uint32_t dynCount, const uint32_t *offsets)
{
    constexpr VkShaderStageFlags kGraphics =
        VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT |
        VK_SHADER_STAGE_MESH_BIT_EXT;
    if (!(stages & kGraphics) || !sets || setCount == 0) return;
    if (!kTrackScopes) return;
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;
    if (firstSet != 0) return;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    BoundDesc &d = g_binds[cmd].desc;

    /* The offsets of the sets in the call are concatenated in set order.  Find
     * set 0's layout and take exactly its dynamic-descriptor count from the
     * front of the array.  Without the layout the split is unknowable, so a
     * call that carries dynamic offsets is not restorable. */
    uint32_t d0 = 0;
    auto pl = g_plInfo.find(layout);
    if (pl != g_plInfo.end() && pl->second.count != 0) {
        auto ds = g_descDyn.find(pl->second.sets[0]);
        if (ds != g_descDyn.end()) {
            d0 = ds->second;
        } else if (dynCount != 0) {
            d.valid = false;
            d.set = VK_NULL_HANDLE;
            return;
        }
    } else if (dynCount != 0) {
        d.valid = false;
        d.set = VK_NULL_HANDLE;
        return;
    }
    if (d0 > 16 || dynCount < d0) {
        d.valid = false;
        d.set = VK_NULL_HANDLE;
        return;
    }

    d.valid = true;
    d.layout = layout;
    d.set = sets[0];
    d.dynCount = d0;
    for (uint32_t i = 0; i < d0; ++i) d.offsets[i] = offsets[i];
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_descriptor_sets(
    VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t setCount, const VkDescriptorSet *sets,
    uint32_t dynCount, const uint32_t *offsets)
{
    g_fn.cmdBindDescSets(cmd, bp, layout, firstSet, setCount, sets, dynCount,
                         offsets);
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    record_bind(cmd, VK_SHADER_STAGE_ALL_GRAPHICS, layout, firstSet, setCount,
                sets, dynCount, offsets);
}

[[maybe_unused]] VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_descriptor_sets2(
    VkCommandBuffer cmd, const VkBindDescriptorSetsInfoKHR *info)
{
    g_fn.cmdBindDescSets2(cmd, info);
    if (!info) return;
    record_bind(cmd, info->stageFlags, info->layout, info->firstSet,
                info->descriptorSetCount, info->pDescriptorSets,
                info->dynamicOffsetCount, info->pDynamicOffsets);
}

[[maybe_unused]] VKAPI_ATTR VkResult VKAPI_CALL wrap_begin_command_buffer(
    VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
    if (!g_fn.beginCommandBuffer) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = g_fn.beginCommandBuffer(cmd, info);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_cmdStates.erase(cmd);
        g_binds.erase(cmd);
    }
    return r;
}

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

    /* width/height are DXVK's swap-chain extent.  They are only a fallback:
     * frame_extent() prefers the guest mode the mode layer publishes, because
     * off the grid the swap chain can be larger than the guest back buffer. */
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
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_scImages.clear();
        g_views.clear();
        g_fbs.clear();
        g_rpInfo.clear();
        g_imageInfo.clear();
        g_cmdStates.clear();
        g_binds.clear();
        g_descDyn.clear();
        g_plInfo.clear();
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
    (void)images;
    (void)count;
    (void)format;
    (void)width;
    (void)height;
    (void)usage;
}
void wc3_aa_disable(void)
{
    g_mode = AA_OFF;
    g_res.ready = false;
    g_aaFailed = true;
    g_aaWanted.store(false, std::memory_order_relaxed);
    AA_LOG("disabled");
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
        { "vkCmdBindDescriptorSets2KHR", reinterpret_cast<void **>(&g_fn.cmdBindDescSets2) },
        { "vkCmdBindDescriptorSets2", reinterpret_cast<void **>(&g_fn.cmdBindDescSets2) },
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
        !g_fn.cmdPipelineBarrier || !g_fn.createRenderPass) {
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
     * chain change filled the queue; it is never on the steady-state path. */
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
    write_ubo(g_res.fxaa.set, 1, UBO_FXAA);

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
    }

    g_res.ready = true;
    g_prepareFailures = 0;
    AA_LOG("prepare mode=%d %ux%u fmt=%d ready", (int)g_mode, width, height,
           (int)colorFormat);
    return 1;
}

extern "C" VkImage wc3_aa_apply_present(VkCommandBuffer cmd, VkImage srcImage,
                                       VkImageLayout srcLayout, uint32_t width,
                                       uint32_t height, VkFormat format,
                                       uint64_t slotKey)
{
    if (!g_aaWanted.load(std::memory_order_relaxed) || g_aaFailed || !cmd ||
        !srcImage || !width || !height || format == VK_FORMAT_UNDEFINED ||
        srcLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        return VK_NULL_HANDLE;

    if (!aa_activate_scratch(slotKey, width, height, format))
        return VK_NULL_HANDLE;

    if (!g_res.ready) {
        if (!g_device || !g_gdpa) return VK_NULL_HANDLE;
        if (!wc3_aa_prepare(g_device, g_gdpa, width, height, format)) {
            ++g_prepareFailures;
            if (g_prepareFailures <= 3u || (g_prepareFailures % 600u) == 0u)
                AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)", width,
                       height, (int)format, g_prepareFailures);
            if (g_prepareFailures >= 3u) wc3_aa_disable();
            return VK_NULL_HANDLE;
        }
    }

    aa_run_from_source(cmd, srcImage, srcLayout, width, height);
    return g_res.color.image;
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

extern "C" int wc3_aa_apply_present_inplace(
    VkCommandBuffer cmd, VkImage srcImage, VkImageLayout srcLayout,
    VkImageLayout dstLayout, uint32_t width, uint32_t height, VkFormat format,
    uint64_t slotKey)
{
    VkImage filtered = wc3_aa_apply_present(cmd, srcImage, srcLayout, width,
                                            height, format, slotKey);
    if (filtered == VK_NULL_HANDLE) return 0;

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

void wc3_aa_shutdown(VkDevice device)
{
    /* The caller destroys the device immediately after this, with the device
     * idle.  Destroy our own images, buffers, pipelines and pools now; the
     * old code dropped the handles and relied on device destruction, which
     * made a resize look like a leak until the process ended. */
    if (g_device) {
        for (Res &r : g_retired) res_destroy(r);
        g_retired.clear();
        res_destroy(g_res);
        for (unsigned i = 0; i < kScratchMax; ++i)
            res_destroy(g_scratch[i].res);
    } else {
        g_retired.clear();
        g_res = Res{};
    }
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
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_scImages.clear();
        g_views.clear();
        g_fbs.clear();
        g_imageInfo.clear();
        g_cmdStates.clear();
        g_binds.clear();
        g_rpInfo.clear();
        g_descDyn.clear();
        g_plInfo.clear();
    }
    (void)device;
}

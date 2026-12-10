/*
 * present_aa.cpp - in-frame FXAA/SMAA for the 3D layer.
 *
 * WC3 renders the 3D scene and then the 2D UI into the same guest backbuffer.
 * The only moment a "3D layer" exists is when the depth-writing phase ends and
 * the first overlay draw begins.
 *
 * The boundary is found in the command stream itself.  DXVK records D3D9
 * calls asynchronously on its own command-stream thread, so a flag raised on
 * the guest thread cannot be attached to the right draw.  Instead this module
 * tracks the depth state that is actually in effect for each recorded draw:
 *
 *   - DXVK 1.10.3 (classic render passes) compiles ZENABLE / ZWRITEENABLE /
 *     ZFUNC into VkPipelineDepthStencilStateCreateInfo and never emits a
 *     dynamic depth setter.  The state is captured from
 *     vkCreateGraphicsPipelines and followed through vkCmdBindPipeline.
 *   - DXVK 3.1.1 (dynamic rendering) emits vkCmdSetDepth{Test,Write}Enable
 *     and vkCmdSetDepthCompareOp.  Those setters are captured per command
 *     buffer and take precedence when all three were seen.
 *
 * The overlay rule is the D3D9 one: depth test off, or depth write off with a
 * compare op of ALWAYS.  The first such draw after a depth phase that is large
 * enough to be a scene is the boundary.  It usually arrives with the scope
 * still open, because WC3 records the 2D layer inside the same scope as the
 * scene, so the flush ends the scope, runs FXAA or SMAA over the finished 3D
 * image in place and re-opens the scope with LOAD; the overlay draw is then
 * recorded on top of the antialiased image.  No 2D object is classified,
 * masked out or blurred, which keeps the UI bit-exact.  A frame that alternates
 * 3D and overlay content (a screen transition) smooths each of its 3D batches,
 * with a small cap so the number of pass ends stays bounded.
 *
 * The AA target is a depth-bearing pass rendered at an extent the frame itself
 * is known to use: the guest display mode the mode layer publishes, or DXVK's
 * swap-chain extent.  Either of the two can lag - a mode change inside the game
 * re-creates the swap chain first, and off the grid the swap chain is the
 * window size while the guest back buffer stays at the guest mode - so both are
 * accepted and an offscreen pass at its own size is never selected.  Presenter
 * passes carry no depth attachment and are never selected.
 *
 * AA is off by default (WC3_AA_MODE=off).  Any failure at preparation or
 * recording makes the flush a no-op, so the ordinary exact path stays active.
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
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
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
    PFN_vkCmdClearAttachments cmdClearAttachments = nullptr;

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
    PFN_vkCmdDrawIndexed cmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndirect cmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect cmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDrawIndirectCount cmdDrawIndirectCount = nullptr;
    PFN_vkCmdDrawIndexedIndirectCount cmdDrawIndexedIndirectCount = nullptr;
    /* DXVK merges consecutive D3D9 draws and emits them through the
     * multi-draw extension.  A draw wrapper that only covers vkCmdDraw and
     * vkCmdDrawIndexed would miss every merged batch, and the 3D/UI boundary
     * would never be consumed on the render thread. */
    PFN_vkCmdDrawMultiEXT cmdDrawMulti = nullptr;
    PFN_vkCmdDrawMultiIndexedEXT cmdDrawMultiIndexed = nullptr;

    /* DXVK uses dynamic depth state for pipelines that have a depth-stencil
     * attachment.  The setters are what makes the 3D/UI transition visible in
     * the command stream, independently of the guest thread. */
    PFN_vkCmdSetDepthTestEnable cmdSetDepthTestEnable = nullptr;
    PFN_vkCmdSetDepthWriteEnable cmdSetDepthWriteEnable = nullptr;
    PFN_vkCmdSetDepthCompareOp cmdSetDepthCompareOp = nullptr;

    /* A command buffer handle is recycled.  Beginning a recording resets the
     * Vulkan dynamic state, so the per-buffer boundary tracking starts over
     * there as well. */
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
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
    /* Swap-chain images are not created through vkCreateImage; they are
     * registered from the present pass.  The flag lets a re-registration drop
     * only its own stale handles and leave a real image of the same handle
     * alone. */
    bool swapchain = false;
};

struct FbInfo {
    VkImageView color = VK_NULL_HANDLE;
    VkImageView depth = VK_NULL_HANDLE;
};

/* DXVK's classic render pass and the LOAD variant that resumes it after the
 * AA copy.  The final layout is what the colour attachment is in when the pass
 * ends, and therefore what the AA chain hands back. */
struct RpInfo {
    VkImageLayout colorFinal = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout depthFinal = VK_IMAGE_LAYOUT_UNDEFINED;
    VkRenderPass resume = VK_NULL_HANDLE;
};

std::mutex g_mapMutex;
std::unordered_map<VkImageView, ViewInfo> g_views;
std::unordered_map<VkFramebuffer, FbInfo> g_fbs;
std::unordered_map<VkRenderPass, RpInfo> g_rpInfo;
std::unordered_map<VkImage, ImageInfo> g_imageInfo;

enum Mode { AA_OFF = 0, AA_FXAA = 1, AA_SMAA = 2 };
/* g_mode is the state actually in use; g_modeRequested is what the launch
 * environment asked for.  The request is known before the swap chain exists,
 * but the pipelines can only be built once the internal backbuffer format is
 * known. */
Mode g_mode = AA_OFF;
Mode g_modeRequested = AA_OFF;
bool g_modeLoaded = false;
/* Hot-path flag: true once a non-off mode was requested.  Read without the
 * map lock by every wrapped draw. */
std::atomic<bool> g_aaWanted{false};
/* Set when a Vulkan step rejected AA, so the lazy preparation is not retried
 * every frame. */
bool g_aaFailed = false;

uint32_t g_memoryTypes[32] = {};
PFN_vkGetPhysicalDeviceMemoryProperties g_getMemProps = nullptr;
VkPhysicalDevice g_physical = VK_NULL_HANDLE;

/* -------------------------------------------------------------- scope ---- */

enum class ScopeKind { None, RenderPass, Dynamic };

/* Last binding DXVK recorded for descriptor set 0, and how to hand it back.
 *
 * The AA chain binds its own descriptor set at index 0, so index 0 has to be
 * returned to DXVK exactly as it was.  DXVK caches the binding per index and
 * does not re-emit one it believes is unchanged, so an unrestored index 0 is
 * not cosmetic: the next draws sample the AA chain's images instead of their
 * own textures, which painted a copy of the antialiased frame onto geometry.
 *
 * Only index 0 is recorded, because only index 0 is touched.  Replaying it
 * alone is exact whenever the bind call carried the offsets of this set alone
 * (a one-set call) or carried no dynamic offsets at all.  A multi-set call
 * with dynamic offsets cannot be split, and then the flush is skipped rather
 * than rebinding somebody else's offsets to the wrong set. */
struct BoundDesc {
    bool valid = false;   /* a call covering set 0 has been seen */
    bool exact = false;   /* the recorded offsets belong to set 0 alone */
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t dynCount = 0;
    uint32_t offsets[8] = {};

    bool restorable() const { return valid && exact; }
};

struct CmdState {
    ScopeKind kind = ScopeKind::None;

    /* dynamic rendering: everything vkCmdBeginRendering needs to be replayed
     * with LOAD after the AA copy */
    VkRenderingFlags flags = 0;
    VkRect2D renderArea{};
    uint32_t layerCount = 1;
    uint32_t viewMask = 0;
    std::vector<VkRenderingAttachmentInfo> colors;
    VkRenderingAttachmentInfo depth{};
    VkRenderingAttachmentInfo stencil{};
    bool hasDepth = false;
    bool hasStencil = false;

    /* the 3D colour attachment that the AA pass reads and writes */
    VkImage color = VK_NULL_HANDLE;
    VkFormat colorFormat = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags colorUsage = 0;
    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t colorW = 0, colorH = 0;
    /* True when this scope renders into the guest backbuffer rather than an
     * offscreen target of a different extent. */
    bool mainTarget = false;

    /* depth attachment, only for the visibility barrier and the resume */
    VkImage depthImage = VK_NULL_HANDLE;
    VkImageLayout depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkImageAspectFlags depthAspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    /* stencil aspect.  DXVK usually passes the same image as a second
     * attachment, but it can also hand over a separate stencil view, and the
     * visibility barrier has to cover whichever image actually holds it. */
    VkImage stencilImage = VK_NULL_HANDLE;
    VkImageLayout stencilLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkImageAspectFlags stencilAspects = VK_IMAGE_ASPECT_STENCIL_BIT;

    /* render-pass variant: the pass to resume and the layout it leaves */
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkImageLayout colorFinal = VK_IMAGE_LAYOUT_UNDEFINED;
};

std::unordered_map<VkCommandBuffer, CmdState> g_cmdStates;

/* Live DXVK bindings of a command buffer, restored after the AA draws.
 *
 * This lives per command buffer, not inside CmdState: a rendering scope begin
 * replaces CmdState wholesale, while the bindings it describes stay in effect
 * in the driver.  Losing the record at a scope boundary would leave the AA
 * pipeline and set 0 bound for whoever draws next, which is exactly the state
 * the AA chain must not leak. */
struct CmdBinds {
    VkPipeline pipe = VK_NULL_HANDLE;
    BoundDesc desc;
};
std::unordered_map<VkCommandBuffer, CmdBinds> g_binds;

/* Per-command-buffer 3D/2D boundary state.  Kept apart from CmdState because
 * Vulkan dynamic state and the "already flushed this frame" fact must survive
 * a mid-frame end/begin of the rendering scope. */
struct DrawTrack {
    bool sawDepthPhase = false;
    bool flushed = false;
    uint32_t draws = 0;      /* draws seen inside this scope, for diagnostics */
    uint32_t postFlush = 0;  /* depth-writing draws recorded after the flush */
    bool postFlushLogged = false;
    /* Depth draws accumulated since the last flush.  A boundary that fires
     * after one or two depth writes is a fade quad or a full-screen effect in
     * front of the scene, not the end of the 3D layer: smoothing there leaves
     * the real scene on the unsmoothed side of the flush and looks exactly
     * like AA switching itself off whenever the game changes screen. */
    uint32_t depthSinceFlush = 0;
    uint32_t flushes = 0;
    /* Colour image this command buffer fully cleared.  A cleared canvas is
     * the only proof that the image holds nothing but what this frame drew:
     * a scope opened with LOAD inherits the previous frame's pixels, and WC3
     * keeps the menu background that way, so smoothing such a scope also
     * smooths the UI that was already in the image. */
    VkImage clearedImage = VK_NULL_HANDLE;
    bool depthCleared = false;
    /* Colour image that already received 2D draws in this command buffer
     * before the boundary.  Those pixels are part of the image the flush
     * would filter, so a boundary behind them is too late. */
    VkImage uiImage = VK_NULL_HANDLE;
    bool gateLogged = false;
    uint32_t depthSeen = 0; /* bit 0 test, bit 1 write, bit 2 compare */
    VkBool32 dtTest = VK_FALSE;
    VkBool32 dtWrite = VK_FALSE;
    VkCompareOp dtCompare = VK_COMPARE_OP_ALWAYS;
};
std::unordered_map<VkCommandBuffer, DrawTrack> g_tracks;

/* Depth state baked into a graphics pipeline.  DXVK 1.10.3 (the archive this
 * device selects) has no dynamic depth state: it compiles the D3D9 ZENABLE /
 * ZWRITEENABLE / ZFUNC values into VkPipelineDepthStencilStateCreateInfo and
 * never calls the dynamic setters.  The guest 3D/2D boundary therefore only
 * exists in the pipeline create info, captured on the pipeline cache thread.
 * VkPipeline is a dispatchable handle, so a per-command-buffer map of the
 * last bound state is the only place the command-stream thread can read it. */
struct PipeDepth {
    bool known = false;
    /* Bits: 1 depthTest, 2 depthWrite, 4 compare op.  A state listed here is
     * dynamic for this pipeline, so the value recorded by the setters (and not
     * the one baked into the pipeline) is authoritative.  Without this mask
     * the tracker cannot tell a stale dynamic value from a baked one. */
    uint32_t dynMask = 0;
    VkBool32 test = VK_FALSE;
    VkBool32 write = VK_FALSE;
    VkCompareOp cmp = VK_COMPARE_OP_ALWAYS;
};
std::unordered_map<VkPipeline, PipeDepth> g_pipeDepth;
std::unordered_map<VkCommandBuffer, PipeDepth> g_boundPipe;

/* Diagnostics: the boot screens are depth-bearing passes too, so a plain
 * "first N" cap would hide the menu.  Sample the first command buffers
 * densely, then one buffer every few seconds.  The main frame scope is
 * re-opened with LOAD rather than CLEAR, so counting clear scopes never
 * advanced: the sample is taken per command buffer instead. */
unsigned g_drawLogCount = 0;
unsigned g_buffers = 0;

/* Images of the guest swap chain, as returned by vkGetSwapchainImagesKHR.
 * They are the render targets DXVK uses for the 3D layer, but they never pass
 * through vkCreateImage, so the present pass registers them here. */
std::vector<VkImage> g_scImages;

/* ---------------------------------------------------------------- state --- */

VkDevice g_device = VK_NULL_HANDLE;
PFN_vkGetDeviceProcAddr g_gdpa = nullptr;
VkFormat g_colorFormat = VK_FORMAT_UNDEFINED;
uint32_t g_width = 0, g_height = 0;
/* Fallback reference extent: DXVK's swap-chain extent, learned when the swap
 * chain is created.  It is only used before the mode layer has reported the
 * guest mode; see frame_extent(). */
uint32_t g_targetW = 0, g_targetH = 0;

/* Frame targets learned from the presentation itself.
 *
 * Extent equality was the original test for "is this the guest back buffer",
 * and it is not a property of the frame.  The image DXVK presents is sized by
 * the guest's D3D9 presentation parameters, a third source of truth next to
 * the guest mode our HLE reports and the swap-chain extent the WSI reports.
 * On the grid these happen to agree; on every other presentation shape they
 * can disagree, and then no scope was ever the frame target, so AA was
 * silently off however many times the extent witnesses were widened.
 *
 * The one exact fact available at draw time is the presentation itself: DXVK
 * ends a guest frame by drawing the back buffer into a swap-chain image in a
 * scope with no depth attachment (shader blit in 3.1.1, meta blit in 1.10.3).
 * When that scope is recorded, the image that received the frame's depth
 * phase is the frame target - no extent involved, no D3D9 state, identical on
 * every present path.  It is learned once and stays valid across frames; the
 * extent test remains as the bootstrap for a target that has not been
 * presented yet, so a configuration that works today cannot regress. */
std::unordered_set<VkImage> g_frameTargets;
/* Depth draws seen per image since the last presentation, used to choose the
 * frame target when a frame is closed.  The world is hundreds of depth draws
 * and an offscreen effect is a handful, so the winner is not a threshold but
 * the largest phase of the frame. */
std::unordered_map<VkImage, uint32_t> g_frameCandidates;

/* Everything that can refuse a flush, in one place: a configuration where AA
 * is off must be diagnosable from one captured line instead of from sampled
 * per-site messages that stop after three occurrences. */
struct AaStatus {
    uint32_t frames = 0;
    uint32_t mainScopes = 0;
    uint32_t boundaries = 0;
    uint32_t flushes = 0;
    uint32_t notMain = 0;
    uint32_t noSet = 0;
    uint32_t noStore = 0;
    uint32_t noUsage = 0;
    uint32_t shortBatch = 0;
};
AaStatus g_status;
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define AA_COUNT(field) (++g_status.field)
#else
#define AA_COUNT(field) ((void)0)
#endif

/* Extent the game itself renders at.  The mode layer publishes it in every
 * presentation shape; DXVK's swap-chain extent only equals it on the grid
 * (AImageReader) path.  Off the grid, DXVK's swap chain can be created on the
 * real window at the SurfaceView size while the guest back buffer, which is
 * what the AA chain has to filter, stays at the guest mode.  Comparing the
 * target against the swap-chain extent therefore refused every flush exactly
 * when the grid was off. */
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
 * sizes and must not own the flush.
 *
 * Two witnesses, because either one of them can lag:
 *  - the guest mode the mode layer publishes.  Off the grid DXVK's swap chain
 *    is the window size while the guest back buffer stays at the guest mode,
 *    so the swap chain alone would refuse every flush.
 *  - DXVK's own swap-chain extent.  A guest mode change inside the game
 *    re-creates the swap chain at the new size immediately, while the mode
 *    layer can keep the previous mode until its presentation shape restarts;
 *    the mode extent alone would then refuse every flush for the rest of the
 *    session, which is exactly the "other resolutions still do not work"
 *    failure.
 * A depth-bearing target at either extent is the frame's 3D layer. */
bool is_frame_extent(uint32_t w, uint32_t h)
{
    uint32_t fw = 0, fh = 0;
    if (frame_extent(&fw, &fh) && w == fw && h == fh) return true;
    if (g_targetW && g_targetH && w == g_targetW && h == g_targetH) return true;
    return false;
}

/* True when the scope rewrites the whole colour target.  A scoped or scissored
 * clear leaves the rest of the image untouched, so it cannot stand in for a
 * fresh canvas. */
bool covers_target(const CmdState &st)
{
    return st.colorW && st.colorH && st.renderArea.offset.x == 0 &&
           st.renderArea.offset.y == 0 &&
           st.renderArea.extent.width >= st.colorW &&
           st.renderArea.extent.height >= st.colorH;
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
    Img srcColor;     /* copy of the 3D layer; AA never samples the live target */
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

/* One AA resource set per frame target.
 *
 * The AA chain reads and writes its own images inside the command buffer of
 * the frame it belongs to.  Nothing orders that traffic against another
 * submission on the same queue: Vulkan only orders submissions for memory that
 * an explicit dependency covers, and a tiled GPU overlaps them.  A single
 * shared set therefore let frame N+1 overwrite the copy of frame N's 3D layer
 * while frame N was still filtering it, and frame N then copied a mixed image
 * back into its own backbuffer.  The visible result was the 3D geometry of one
 * frame, displaced by the camera movement, appearing in rectangles inside the
 * other frame - the "duplicated outline cut by a square" report.
 *
 * The frame target image is the frame identity: the swap chain (or DXVK's
 * internal backbuffer ring) never hands the same target to two frames in
 * flight, so one set per target is exclusive by construction.  Sets are
 * evicted least-recently-used; eviction abandons the handles instead of
 * destroying them because a command buffer recorded against the old set can
 * still be pending. */
constexpr unsigned kScratchMax = 4;

struct Scratch {
    VkImage owner = VK_NULL_HANDLE;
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

/* The boundary is the first overlay draw behind a depth phase that is large
 * enough to be the 3D layer.  Four draws rules out a fade quad, a full-screen
 * effect or a lone depth-prepass, while any real scene clears it by a wide
 * margin. */
constexpr uint32_t kMinDepthDraws = 4;
/* A depth phase this large is a scene that repaints its target, so 2D that
 * was recorded earlier in the command buffer is under the new pixels by the
 * time the boundary is reached.  WC3 draws its world in hundreds of depth
 * draws; a menu refresh that reuses the retained background draws a handful,
 * and a short batch under recorded 2D is refused below. */
constexpr uint32_t kSceneDepthDraws = 64;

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

bool trace_enabled();

void aa_load_mode()
{
    if (g_modeLoaded) return;
    const char *mode = getenv("WC3_AA_MODE");
    g_modeRequested = mode && std::strcmp(mode, "fxaa") == 0 ? AA_FXAA
                   : mode && std::strcmp(mode, "smaa") == 0 ? AA_SMAA : AA_OFF;
    g_aaWanted.store(g_modeRequested != AA_OFF, std::memory_order_relaxed);
    g_modeLoaded = true;
    AA_LOG("mode env=%s requested=%d", mode ? mode : "(unset)",
           (int)g_modeRequested);
    trace_enabled();
}

/* --------------------------------------------------------------- helpers - */

/* Diagnostic sweep.  A marker file next to the generated DXVK config turns the
 * per-draw log on for every frame, so a single captured second shows the real
 * 3D/2D order of the guest frame.  The path is derived from DXVK_CONFIG_FILE,
 * which the host already sets, so no app directory is hardcoded here. */
bool trace_enabled()
{
    static int state = -1;
    if (state >= 0) return state != 0;

    state = 0;
    const char *conf = getenv("DXVK_CONFIG_FILE");
    if (!conf || !*conf) return false;
    char path[512];
    const char *slash = std::strrchr(conf, '/');
    size_t n = slash ? (size_t)(slash - conf) : 0u;
    if (n + 10u >= sizeof path) return false;
    std::memcpy(path, conf, n);
    std::snprintf(path + n, sizeof path - n, "/aa_trace");
    if (access(path, F_OK) != 0) return false;

    state = 1;
    AA_LOG("trace: per-draw log on via %s", path);
    return true;
}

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

/* Copy the 3D colour into srcColor, run AA, copy the result back, and leave
 * the target in dstLayout.  Called with the target outside any rendering
 * scope. */
void aa_process(VkCommandBuffer cmd, VkImage colorImage,
                VkImageLayout srcLayout, VkImageLayout dstLayout,
                VkAccessFlags dstAccess, uint32_t w, uint32_t h)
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
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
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

/* Select the AA resource set that belongs to this frame target and make it the
 * active g_res.  A target that cannot own a set (none, or an unknown extent)
 * keeps the exact path. */
bool aa_activate_scratch(VkImage target, uint32_t w, uint32_t h, VkFormat fmt)
{
    if (!target || !w || !h || fmt == VK_FORMAT_UNDEFINED) return false;

    int idx = -1;
    int freeIdx = -1;
    int lruIdx = -1;
    for (unsigned i = 0; i < kScratchMax; ++i) {
        const Scratch &s = g_scratch[i];
        if (s.owner == target) {
            idx = (int)i;
            break;
        }
        if (s.owner == VK_NULL_HANDLE) {
            if (freeIdx < 0) freeIdx = (int)i;
        } else if (lruIdx < 0 || s.stamp < g_scratch[lruIdx].stamp) {
            lruIdx = (int)i;
        }
    }
    if (idx < 0) idx = freeIdx >= 0 ? freeIdx : lruIdx;
    if (idx < 0) return false;

    Scratch &s = g_scratch[idx];
    if (idx == g_activeSlot) {
        s.stamp = ++g_scratchClock;
        return true;
    }

    /* Park the active set back into the slot it came from. */
    if (g_activeSlot >= 0)
        g_scratch[g_activeSlot].res = g_res;

    if (s.owner != target || s.w != w || s.h != h || s.fmt != fmt) {
        /* The set belongs to another target or another extent.  Drop it
         * instead of reusing images of the wrong size; prepare builds a fresh
         * one.  The handles are abandoned rather than destroyed because a
         * command buffer recorded against them can still be pending. */
        if (s.owner != target) {
            static unsigned created = 0;
            if (created < 12u)
                AA_LOG("scratch: slot %d takes target %p %ux%u fmt=%d", idx,
                       (void *)target, w, h, (int)fmt);
            ++created;
        }
        s.res = Res{};
        s.w = w;
        s.h = h;
        s.fmt = fmt;
    }
    g_res = s.res;
    s.res = Res{};
    s.owner = target;
    s.stamp = ++g_scratchClock;
    g_activeSlot = idx;
    /* The working extent always describes the set that is active now; every
     * pass, framebuffer and UBO of the chain is built for it. */
    g_width = w;
    g_height = h;
    g_colorFormat = fmt;
    return true;
}

/* Build a LOAD variant of a single-subpass render pass so DXVK's own pass can
 * be resumed after the AA copy.  Only the simple one-colour plus optional depth
 * pattern is handled; anything else keeps the exact path. */
VkRenderPass build_resume_rp(VkDevice device, const VkRenderPassCreateInfo *ci,
                             VkImageLayout *colorFinal,
                             VkImageLayout *depthFinal)
{
    if (!ci || ci->subpassCount != 1 || !ci->pSubpasses ||
        !ci->pAttachments || ci->attachmentCount < 1 ||
        ci->attachmentCount > 2)
        return VK_NULL_HANDLE;
    const VkSubpassDescription &sub = ci->pSubpasses[0];
    if (sub.colorAttachmentCount != 1 || !sub.pColorAttachments ||
        sub.inputAttachmentCount != 0 || sub.preserveAttachmentCount != 0 ||
        sub.pResolveAttachments != nullptr)
        return VK_NULL_HANDLE;
    const uint32_t colorIdx = sub.pColorAttachments[0].attachment;
    if (colorIdx >= ci->attachmentCount) return VK_NULL_HANDLE;

    int depthIdx = -1;
    for (uint32_t i = 0; i < ci->attachmentCount; ++i)
        if (is_depth_format(ci->pAttachments[i].format)) depthIdx = (int)i;
    if (depthIdx == (int)colorIdx) return VK_NULL_HANDLE;
    if (depthIdx >= 0 &&
        (!sub.pDepthStencilAttachment ||
         sub.pDepthStencilAttachment->attachment != (uint32_t)depthIdx))
        return VK_NULL_HANDLE;

    std::vector<VkAttachmentDescription> atts(
        ci->pAttachments, ci->pAttachments + ci->attachmentCount);
    *colorFinal = atts[colorIdx].finalLayout;
    if (*colorFinal == VK_IMAGE_LAYOUT_UNDEFINED) return VK_NULL_HANDLE;

    for (uint32_t i = 0; i < ci->attachmentCount; ++i) {
        VkAttachmentDescription &a = atts[i];
        if ((int)i == depthIdx) {
            *depthFinal = a.finalLayout;
            if (a.finalLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            } else {
                a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                a.initialLayout = a.finalLayout;
            }
        } else if ((int)i == (int)colorIdx) {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            a.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        } else {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            a.initialLayout = a.finalLayout;
        }
    }

    VkRenderPassCreateInfo ri = *ci;
    ri.pAttachments = atts.data();
    VkRenderPass rp = VK_NULL_HANDLE;
    if (g_fn.createRenderPass(device, &ri, nullptr, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return rp;
}

/* End DXVK's dynamic-rendering scope, smooth the finished 3D image in place and
 * re-open the same scope with LOAD, so the overlay draws land on top of the
 * antialiased image instead of next to it. */
void aa_flush_dynamic(VkCommandBuffer cmd, const CmdState &st,
                      const CmdBinds &binds)
{
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    static unsigned resumeLog = 0;
    if (resumeLog < 6u || trace_enabled()) {
        ++resumeLog;
        AA_LOG("resume %ux%u layout=%d col load=%d store=%d depth=%d "
               "dload=%d dstore=%d dl=%d dlay=%d stencil=%d sload=%d",
               st.colorW, st.colorH, (int)st.colorLayout,
               st.colors.empty() ? -1 : (int)st.colors[0].loadOp,
               st.colors.empty() ? -1 : (int)st.colors[0].storeOp,
               st.hasDepth ? 1 : 0, st.hasDepth ? (int)st.depth.loadOp : -1,
               st.hasDepth ? (int)st.depth.storeOp : -1,
               st.hasDepth ? (int)st.depth.imageLayout : -1,
               st.hasDepth ? (int)st.depthLayout : -1, st.hasStencil ? 1 : 0,
               st.hasStencil ? (int)st.stencil.loadOp : -1);
    }
#endif
    g_fn.cmdEndRendering(cmd);

    /* Make the 3D phase's depth and stencil writes available to the resumed
     * instance.  The stencil aspect matters as much as depth: WC3 stencil-masks
     * parts of the scene, and a resumed instance that tests against stencil
     * content the previous instance never published drops those parts. */
    {
        VkImageMemoryBarrier db[2];
        uint32_t n = 0;
        if (st.hasDepth && st.depthImage) {
            db[n] = barrier(
                st.depthImage, st.depthLayout, st.depthLayout,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                st.depthAspects);
            if (st.hasStencil && st.stencilImage == st.depthImage)
                db[n].subresourceRange.aspectMask |=
                    VK_IMAGE_ASPECT_STENCIL_BIT;
            ++n;
        }
        if (st.hasStencil && st.stencilImage &&
            st.stencilImage != st.depthImage) {
            db[n++] = barrier(
                st.stencilImage, st.stencilLayout, st.stencilLayout,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                st.stencilAspects);
        }
        if (n) {
            g_fn.cmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                0, 0, nullptr, 0, nullptr, n, db);
        }
    }

    aa_process(cmd, st.color, st.colorLayout, st.colorLayout,
               VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               st.colorW, st.colorH);

    std::vector<VkRenderingAttachmentInfo> colors = st.colors;
    for (auto &c : colors) {
        c.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        c.imageLayout = st.colorLayout;
    }
    VkRenderingAttachmentInfo depth = st.depth;
    VkRenderingAttachmentInfo stencil = st.stencil;
    if (st.hasDepth) depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    if (st.hasStencil) stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.flags = st.flags;
    ri.renderArea = st.renderArea;
    ri.layerCount = st.layerCount;
    ri.viewMask = st.viewMask;
    ri.colorAttachmentCount = (uint32_t)colors.size();
    ri.pColorAttachments = colors.data();
    if (st.hasDepth) ri.pDepthAttachment = &depth;
    if (st.hasStencil) ri.pStencilAttachment = &stencil;
    g_fn.cmdBeginRendering(cmd, &ri);

    restore_state(cmd, binds);
}

/* Same for DXVK 1.10.3, whose pass cannot be modified and is resumed through
 * the LOAD variant built at vkCreateRenderPass time. */
void aa_flush_pass(VkCommandBuffer cmd, const CmdState &st,
                   const CmdBinds &binds)
{
    VkRenderPass resume = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        auto it = g_rpInfo.find(st.rp);
        if (it == g_rpInfo.end()) return;
        resume = it->second.resume;
    }
    if (!resume) return;

    g_fn.cmdEndRp(cmd);
    aa_process(cmd, st.color, st.colorFinal,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               st.colorW, st.colorH);

    VkRenderPassBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = resume;
    bi.framebuffer = st.fb;
    bi.renderArea = st.renderArea;
    g_fn.cmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    restore_state(cmd, binds);
}

/* Run the AA chain at the 3D/2D boundary, inside the recording.
 *
 * Everything that can refuse the flush is decided before the scope is touched:
 * once the scope has been ended, bailing out would leave DXVK recording draws
 * into a closed pass. */
void aa_flush(VkCommandBuffer cmd)
{
    if (!g_aaWanted.load(std::memory_order_relaxed) || g_aaFailed) return;

    CmdState st;
    CmdBinds binds;
    bool haveScope = false;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        auto it = g_cmdStates.find(cmd);
        if (it != g_cmdStates.end() && it->second.kind != ScopeKind::None) {
            st = it->second;
            haveScope = true;
        }
        auto b = g_binds.find(cmd);
        if (b != g_binds.end()) binds = b->second;
    }
    if (!haveScope) {
        static unsigned noScope = 0;
        if (noScope < 3u || (noScope % 600u) == 0u)
            AA_LOG("flush: no tracked render scope on this command buffer");
        ++noScope;
        return;
    }
    if (!st.color || st.colorFormat == VK_FORMAT_UNDEFINED) {
        static unsigned noColor = 0;
        if (noColor < 3u || (noColor % 600u) == 0u)
            AA_LOG("flush: no colour target (kind=%d colors=%u depthOnly=%d)",
                   (int)st.kind, (unsigned)st.colors.size(),
                   st.hasDepth ? 1 : 0);
        ++noColor;
        return;
    }
    if (st.kind == ScopeKind::Dynamic && st.colors.size() != 1) {
        static unsigned manyColors = 0;
        if (manyColors < 3u || (manyColors % 600u) == 0u)
            AA_LOG("flush: %u colour attachments", (unsigned)st.colors.size());
        ++manyColors;
        return;
    }
    /* Set 0 is about to become the chain's set, and the pipeline the chain's
     * own.  Without a replayable record of DXVK's bindings there is no way
     * back, and an unrestored set 0 feeds the next draws the AA images as
     * textures.  Refuse instead of corrupting the frame. */
    if (!binds.desc.restorable() || !binds.pipe) {
        static unsigned noSet = 0;
        if (noSet < 3u || (noSet % 600u) == 0u)
            AA_LOG("flush: bindings not restorable (valid=%d exact=%d pipe=%d)",
                   binds.desc.valid ? 1 : 0, binds.desc.exact ? 1 : 0,
                   binds.pipe ? 1 : 0);
        ++noSet;
        AA_COUNT(noSet);
        return;
    }
    /* Only the scope selected at begin time becomes the AA target.  An
     * offscreen pass that happened to end its depth phase first must not build
     * the AA resources for its own extent or steal the boundary.  Selection
     * already happened there (guest mode extent, or a guest swap-chain image);
     * repeating an extent test here would reject a guest swap-chain target
     * whose extent is the window size rather than the mode size. */
    if (!st.mainTarget) {
        static unsigned skipped = 0;
        if (skipped < 3u || (skipped % 600u) == 0u) {
            uint32_t fw = 0, fh = 0;
            frame_extent(&fw, &fh);
            AA_LOG("flush: skip %ux%u fmt=%d (mode %ux%u)", st.colorW,
                   st.colorH, (int)st.colorFormat, fw, fh);
        }
        ++skipped;
        AA_COUNT(notMain);
        return;
    }
    /* Ending a scope early keeps its attachments only if the recorded store op
     * is STORE.  With NONE or DONT_CARE the end of the instance makes the
     * content undefined, so the resumed instance would draw into discarded
     * colour and test against discarded depth: the visible result is geometry
     * that vanishes in the middle of the scene.  DXVK demotes both ops when it
     * believes the attachment is not accessed, so this is not hypothetical. */
    if (st.kind == ScopeKind::Dynamic) {
        const VkAttachmentStoreOp colStore =
            st.colors.empty() ? VK_ATTACHMENT_STORE_OP_NONE
                              : st.colors[0].storeOp;
        if (colStore != VK_ATTACHMENT_STORE_OP_STORE ||
            (st.hasDepth && st.depth.storeOp != VK_ATTACHMENT_STORE_OP_STORE) ||
            (st.hasStencil &&
             st.stencil.storeOp != VK_ATTACHMENT_STORE_OP_STORE)) {
            static unsigned noStore = 0;
            if (noStore < 6u || (noStore % 600u) == 0u)
                AA_LOG("flush: skip %ux%u, attachment not kept (colour=%d "
                       "depth=%d stencil=%d)",
                       st.colorW, st.colorH, (int)colStore,
                       st.hasDepth ? (int)st.depth.storeOp : -1,
                       st.hasStencil ? (int)st.stencil.storeOp : -1);
            ++noStore;
            AA_COUNT(noStore);
            return;
        }
    }
    /* The copy needs both transfer directions on the target image itself.  An
     * image created without them may still be copied by the driver, but the
     * result is undefined: the classic symptom is a scene where rectangles of
     * stale pixels replace parts of the geometry.  Refuse the flush instead. */
    {
        const VkImageUsageFlags need = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if ((st.colorUsage & need) != need) {
            static unsigned noUsage = 0;
            if (noUsage < 6u || (noUsage % 600u) == 0u)
                AA_LOG("flush: skip %ux%u, target usage 0x%x has no transfer",
                       st.colorW, st.colorH, (unsigned)st.colorUsage);
            ++noUsage;
            AA_COUNT(noUsage);
            return;
        }
    }

    if (!aa_activate_scratch(st.color, st.colorW, st.colorH, st.colorFormat))
        return;

    if (!g_res.ready) {
        if (!g_device || !g_gdpa) return;
        if (!wc3_aa_prepare(g_device, g_gdpa, st.colorW, st.colorH,
                            st.colorFormat)) {
            /* A failed build is not proof that the device cannot do this: the
             * usual cause is a transient allocation failure while the game is
             * loading at a new extent.  Name it and try again on the next
             * flush instead of switching AA off for the session. */
            ++g_prepareFailures;
            if (g_prepareFailures <= 3u || (g_prepareFailures % 600u) == 0u)
                AA_LOG("prepare failed at %ux%u fmt=%d (attempt %u)",
                       st.colorW, st.colorH, (int)st.colorFormat,
                       g_prepareFailures);
            return;
        }
    }

    if (st.kind == ScopeKind::Dynamic) {
        if (!g_fn.cmdEndRendering || !g_fn.cmdBeginRendering) {
            static unsigned missing = 0;
            if (missing++ < 3)
                AA_LOG("flush: dynamic rendering entry points missing");
            g_aaFailed = true;
            return;
        }
        aa_flush_dynamic(cmd, st, binds);
        AA_COUNT(flushes);
    } else {
        if (!g_fn.cmdBeginRenderPass || !g_fn.cmdEndRp) {
            static unsigned missing = 0;
            if (missing++ < 3)
                AA_LOG("flush: classic render pass entry points missing");
            g_aaFailed = true;
            return;
        }
        aa_flush_pass(cmd, st, binds);
        AA_COUNT(flushes);
    }
}

/* Called before every wrapped draw.  DXVK records D3D9 draws in order on its
 * command-stream thread, so the depth-state transition observed here is the
 * same moment the D3D9 bridge would see on the guest thread, but attached to
 * the draw that actually owns it.  Returns true when this draw is the 3D/2D
 * boundary, and the caller then runs the AA chain before recording it: the
 * scope is still open at that point, so the flush ends it, smooths the finished
 * 3D image and re-opens it with LOAD.  The map mutex is released before it
 * returns, because aa_flush takes the same mutex. */
bool note_draw(VkCommandBuffer cmd)
{
    if (!g_aaWanted.load(std::memory_order_relaxed) || g_aaFailed) return false;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    /* Counted before the scope lookup: a draw recorded on a command buffer
     * that carries no tracked scope is exactly the signature of DXVK's
     * secondary-command-buffer (tiler) path, and the count has to survive
     * to the scope-end diagnostic. */
    ++g_tracks[cmd].draws;
    auto it = g_cmdStates.find(cmd);
    if (it == g_cmdStates.end() || it->second.kind == ScopeKind::None)
        return false;
    CmdState &st = it->second;
    DrawTrack &tr = g_tracks[cmd];

    /* Rank this frame's 3D images; the present scope picks the winner. */
    if (st.hasDepth && st.color) ++g_frameCandidates[st.color];

    /* A scope without a depth attachment is 2D by definition.  If it draws
     * into the image the frame uses, those pixels are UI and a later flush
     * would filter them along with the 3D layer. */
    if (!st.hasDepth) {
        if (st.color && !tr.flushed) tr.uiImage = st.color;
        return false;
    }
    if (!st.mainTarget) return false;

    /* The depth state of this draw decides: test off, or no depth write
     * with a compare op of ALWAYS, is the overlay rule the D3D9-side
     * tracker used.  DXVK 3.1.1 emits the three dynamic setters; DXVK
     * 1.10.3 has none and compiles the same values into the bound
     * pipeline.  Prefer the dynamic state when it was fully seen,
     * otherwise read the pipeline record.  Never guess when neither is
     * known. */
    VkBool32 dTest = VK_FALSE, dWrite = VK_FALSE;
    VkCompareOp dCmp = VK_COMPARE_OP_ALWAYS;
    bool haveDepth = false;
    /* Resolve the state the way Vulkan does: a state the bound pipeline
     * declares dynamic takes the value last set on this command buffer
     * (or its spec default when never set), and every other state takes
     * the value baked into the pipeline.  Preferring the setters merely
     * because all three had been seen once applied the values of the last
     * 3D pipeline to a 2D pipeline that never re-set them, which moved the
     * boundary between identical frames. */
    if (st.hasDepth) {
        auto pd = g_boundPipe.find(cmd);
        if (pd != g_boundPipe.end() && pd->second.known) {
            const PipeDepth &p = pd->second;
            dTest = (p.dynMask & 1u)
                        ? ((tr.depthSeen & 1u) ? tr.dtTest : VK_FALSE)
                        : p.test;
            dWrite = (p.dynMask & 2u)
                         ? ((tr.depthSeen & 2u) ? tr.dtWrite : VK_FALSE)
                         : p.write;
            dCmp = (p.dynMask & 4u)
                       ? ((tr.depthSeen & 4u) ? tr.dtCompare
                                              : VK_COMPARE_OP_ALWAYS)
                       : p.cmp;
            haveDepth = true;
        }
    }
    bool overlay;
    if (!st.hasDepth) {
        overlay = true;
    } else if (haveDepth) {
        overlay = dTest == VK_FALSE ||
                  (dWrite == VK_FALSE && dCmp == VK_COMPARE_OP_ALWAYS);
    } else {
        return false;
    }

    if (g_buffers < 3u || trace_enabled() ||
        (g_buffers % 600u) == 0u) {
        if (trace_enabled() || g_drawLogCount < 6u) {
            ++g_drawLogCount;
            AA_LOG("draw %ux%u depth=%d test=%d write=%d cmp=%d "
                   "have=%d saw=%d ovl=%d batch=%u after=%u",
                   st.colorW, st.colorH, st.hasDepth ? 1 : 0, (int)dTest,
                   (int)dWrite, (int)dCmp, haveDepth ? 1 : 0,
                   tr.sawDepthPhase ? 1 : 0, overlay ? 1 : 0,
                   tr.depthSinceFlush, tr.postFlush);
        }
    }

    /* An overlay draw inside the frame target before the boundary has seen
     * the depth phase leaves UI below the boundary as well. */
    if (overlay && !tr.flushed && !tr.sawDepthPhase && st.color)
        tr.uiImage = st.color;

    if (tr.flushed && !overlay) ++tr.postFlush;

    if (!overlay) {
        /* Still inside the depth phase.  Nothing may be inserted yet: the 3D
         * image is not finished.  Arm the boundary for the first 2D draw. */
        tr.sawDepthPhase = true;
        ++tr.depthSinceFlush;
        return false;
    }
    if (!tr.sawDepthPhase) return false;

    /* Exactly one flush per command buffer.  A second boundary can only lie
     * behind UI that the first flush left sharp, so filtering there would
     * blur the interface - the flicker this gate exists to prevent. */
    if (tr.flushed) return false;

    /* A flush costs a full pass end/AA/resume, and smoothing a 3D image that
     * the frame is still building is worse than not smoothing it.  A depth
     * phase of four draws rules out a fade quad or a lone depth-prepass. */
    if (tr.depthSinceFlush < kMinDepthDraws) return false;

    /* The image must not still hold 2D under the boundary.  A full scene
     * repaints the target, so a large depth phase is taken as owning it; a
     * short batch that leaves 2D recorded earlier in this command buffer in
     * place would be smoothed together with that 2D, and is refused.  WC3
     * draws its world with two hundred depth draws and a menu refresh with a
     * handful, so the size of the batch is the discriminator. */
    if (tr.uiImage == st.color && tr.depthSinceFlush < kSceneDepthDraws) {
        if (!tr.gateLogged) {
            tr.gateLogged = true;
            AA_LOG("boundary: skip %ux%u, 2D under a short batch (batch=%u)",
                   st.colorW, st.colorH, tr.depthSinceFlush);
        }
        AA_COUNT(shortBatch);
        tr.flushed = true;
        return false;
    }
    /* This draw is the boundary and the scope is still open, so the flush ends
     * it, smooths the finished 3D image and re-opens it with LOAD; the overlay
     * is recorded on top of the result. */
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    const uint32_t batch = tr.depthSinceFlush;
    const bool cleared = tr.clearedImage == st.color;
#endif
    tr.sawDepthPhase = false;
    tr.flushed = true;
    tr.depthSinceFlush = 0;
    ++tr.flushes;
    AA_COUNT(boundaries);

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    static unsigned marks = 0;
    if (marks < 3u || (marks % 600u) == 0u)
        AA_LOG("boundary: depth phase complete, AA on %ux%u img=%p "
               "cleared=%d depthClear=%d batch=%u",
               st.colorW, st.colorH, (void *)st.color, cleared ? 1 : 0,
               tr.depthCleared ? 1 : 0, batch);
    ++marks;
#endif
    return true;
}

/* Called when a tracked scope closes.  It only reports: the boundary is taken
 * inside the scope, so a scope that ends without a flush is either the 2D layer
 * or a pass recorded in a secondary command buffer. */
void note_scope_end(VkCommandBuffer cmd, const CmdState &st)
{
    if (!st.mainTarget || !st.hasDepth) return;
    auto t = g_tracks.find(cmd);
    if (t == g_tracks.end()) return;
    DrawTrack &tr = t->second;

    if (tr.flushed) {
        /* A depth-writing draw recorded after the flush lands on top of the
         * antialiased image and is never smoothed: the boundary was taken too
         * early.  Report it once per command buffer. */
        if (tr.postFlush && !tr.postFlushLogged) {
            tr.postFlushLogged = true;
            AA_LOG("scope end %ux%u: %u depth draws after the flush", st.colorW,
                   st.colorH, tr.postFlush);
        }
        return;
    }

    static unsigned ends = 0;
    if (!tr.draws) {
        if (ends < 6u || (ends % 600u) == 0u)
            AA_LOG("scope end %ux%u: no draw on this command buffer - the "
                   "pass is recorded in a secondary buffer (DXVK tiler mode)",
                   st.colorW, st.colorH);
    } else if (!tr.sawDepthPhase) {
        if (ends % 600u == 0u)
            AA_LOG("scope end %ux%u: %u draws, no 3D draw - nothing to smooth",
                   st.colorW, st.colorH, tr.draws);
    }
    ++ends;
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

/* DXVK 1.10.3 renders through classic render passes, and a pass cannot gain a
 * LOAD variant later, so build one next to every pass it creates.  Without it
 * the depth phase could not be resumed after the AA copy. */
VKAPI_ATTR VkResult VKAPI_CALL wrap_create_render_pass(
    VkDevice device, const VkRenderPassCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkRenderPass *rp)
{
    VkResult r = g_fn.createRenderPass(device, info, alloc, rp);
    aa_load_mode();
    if (r != VK_SUCCESS || !rp || !*rp || !info ||
        g_modeRequested == AA_OFF)
        return r;

    VkImageLayout cf = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout df = VK_IMAGE_LAYOUT_UNDEFINED;
    VkRenderPass resume = build_resume_rp(device, info, &cf, &df);
    if (!resume) return r;

    RpInfo ri;
    ri.colorFinal = cf;
    ri.depthFinal = df;
    ri.resume = resume;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_rpInfo[*rp] = ri;
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_render_pass(
    VkDevice device, VkRenderPass rp, const VkAllocationCallbacks *alloc)
{
    VkRenderPass resume = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        auto it = g_rpInfo.find(rp);
        if (it != g_rpInfo.end()) {
            resume = it->second.resume;
            g_rpInfo.erase(it);
        }
    }
    if (resume && g_fn.destroyRenderPass)
        g_fn.destroyRenderPass(device, resume, alloc);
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

/* Only render targets matter; textures are ignored so the map stays small. */
VKAPI_ATTR VkResult VKAPI_CALL wrap_create_image(
    VkDevice device, const VkImageCreateInfo *info,
    const VkAllocationCallbacks *alloc, VkImage *image)
{
    aa_load_mode();
    /* The AA chain copies the 3D layer out of the frame target and back.  That
     * requires TRANSFER_SRC/DST usage on the target, and DXVK's D3D9 back
     * buffer is an ordinary colour-attachment image that has no reason to ask
     * for it.  A copy from an image without the usage is invalid: drivers are
     * free to return whatever tile content they have, which shows up as parts
     * of the scene replaced by stale pixels.  Add the usage at creation for
     * single-sample colour attachments, and only while AA is requested so the
     * exact path creates exactly what DXVK asked for. */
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
        g_frameTargets.erase(image);
        g_frameCandidates.erase(image);
    }
    g_fn.destroyImage(device, image, alloc);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_begin_render_pass(
    VkCommandBuffer cmd, const VkRenderPassBeginInfo *info,
    VkSubpassContents contents)
{
    g_fn.cmdBeginRenderPass(cmd, info, contents);
    if (!g_aaWanted.load(std::memory_order_relaxed) || !info ||
        !info->framebuffer)
        return;

    CmdState st;
    st.kind = ScopeKind::RenderPass;
    st.rp = info->renderPass;
    st.fb = info->framebuffer;
    st.renderArea = info->renderArea;

    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        /* Invalidate the previous scope first: a pass whose framebuffer is not
         * tracked must not leave an older main target looking current. */
        g_cmdStates[cmd] = st;

        auto f = g_fbs.find(info->framebuffer);
        if (f == g_fbs.end() || !f->second.color) return;

        /* DXVK 1.10.3 renders the guest frame in a classic render pass whose
         * framebuffer has the D3DFMT_D16 depth-stencil attached.  The
         * presenter's passes have no depth attachment, which is what keeps
         * the AA layer on the 3D backbuffer and off the final composite. */
        if (f->second.depth) {
            st.hasDepth = true;
            auto dv = g_views.find(f->second.depth);
            if (dv != g_views.end()) {
                st.depthImage = dv->second.image;
                st.depthAspects = dv->second.aspects;
            }
        }

        auto v = g_views.find(f->second.color);
        if (v == g_views.end()) return;
        auto ii = g_imageInfo.find(v->second.image);
        if (ii == g_imageInfo.end()) return;
        if (ii->second.samples != VK_SAMPLE_COUNT_1_BIT) return;
        st.color = v->second.image;
        st.colorFormat = ii->second.format;
        st.colorUsage = ii->second.usage;
        st.colorW = ii->second.extent.width;
        st.colorH = ii->second.extent.height;

        /* The frame's 3D layer is the depth-bearing target at the guest display
         * mode; an offscreen target (portrait, helper pass) has its own extent
         * and stays excluded.  A guest swap-chain image is the frame target by
         * construction whatever its extent. */
        const bool secondary =
            contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
        if (ii->second.swapchain) {
            /* The presented image identifies itself; the extent reference is
             * not moved to it, because the guest back buffer keeps the guest
             * mode while that image can be the window size. */
            st.mainTarget = st.hasDepth && !secondary;
        } else {
            /* An offscreen target has its own extent; only the guest mode
             * extent is the frame's own 3D layer. */
            st.mainTarget = st.hasDepth && !secondary &&
                            is_frame_extent(st.colorW, st.colorH);
        }

        /* A depth-bearing pass that is not the frame target is worth one line:
         * it proves the pass exists and shows its extent against the guest
         * mode it is being compared with. */
        if (st.hasDepth && !st.mainTarget) {
            static unsigned off = 0;
            if (off < 4u) {
                uint32_t fw = 0, fh = 0;
                frame_extent(&fw, &fh);
                AA_LOG("rp depth scope %ux%u fmt=%d not main (mode %ux%u)",
                       st.colorW, st.colorH, (int)st.colorFormat, fw, fh);
            }
            ++off;
        }

        /* A pass that clears its colour attachment hands us a fresh canvas:
         * whatever the previous frame left in the image is gone.  This path
         * has one colour attachment, so a non-empty clear value list is its
         * clear. */
        if (info->clearValueCount && info->pClearValues && st.color &&
            covers_target(st) && is_frame_extent(st.colorW, st.colorH))
            g_tracks[cmd].clearedImage = st.color;
        if (st.hasDepth && info->clearValueCount && info->pClearValues)
            g_tracks[cmd].depthCleared = true;

        auto p = g_rpInfo.find(info->renderPass);
        bool resumable = p != g_rpInfo.end() && p->second.resume;
        if (p != g_rpInfo.end()) st.colorFinal = p->second.colorFinal;
        /* Without the LOAD variant there is nowhere to resume after the AA
         * copy; keep the pass on the exact path instead of burning the frame's
         * single flush on a no-op. */
        if (st.mainTarget && !resumable) {
            static unsigned noResume = 0;
            if (noResume++ < 3)
                AA_LOG("rp scope %ux%u fmt=%d has no resume variant", st.colorW,
                       st.colorH, (int)st.colorFormat);
        }
        st.mainTarget = st.mainTarget && resumable;

        bool mainTarget = st.mainTarget;
        bool newFrame = mainTarget && info->pClearValues != nullptr;
        g_cmdStates[cmd] = st;
        if (mainTarget) {
            static unsigned scopes = 0;
            if (scopes < 8u || (scopes % 120u) == 0u)
                AA_LOG("rp scope %ux%u fmt=%d depth=%d clear=%d new=%d",
                       st.colorW, st.colorH, (int)st.colorFormat,
                       st.hasDepth ? 1 : 0,
                       info->pClearValues != nullptr ? 1 : 0,
                       newFrame ? 1 : 0);
            ++scopes;
        }
        if (newFrame) {
            DrawTrack &tr = g_tracks[cmd];
            tr.sawDepthPhase = false;
            tr.flushed = false;
            tr.draws = 0;
            tr.postFlush = 0;
            tr.postFlushLogged = false;
            tr.depthSinceFlush = 0;
            tr.flushes = 0;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_end_render_pass(VkCommandBuffer cmd)
{
    g_fn.cmdEndRp(cmd);
    std::lock_guard<std::mutex> lock(g_mapMutex);
    auto it = g_cmdStates.find(cmd);
    if (it != g_cmdStates.end()) {
        note_scope_end(cmd, it->second);
        it->second.kind = ScopeKind::None;
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_begin_rendering(
    VkCommandBuffer cmd, const VkRenderingInfo *info)
{
    g_fn.cmdBeginRendering(cmd, info);
    if (!g_aaWanted.load(std::memory_order_relaxed) || !info) return;

    CmdState st;
    st.kind = ScopeKind::Dynamic;
    st.flags = info->flags;
    st.renderArea = info->renderArea;
    st.layerCount = info->layerCount;
    st.viewMask = info->viewMask;

    std::lock_guard<std::mutex> lock(g_mapMutex);

    if (info->colorAttachmentCount && info->pColorAttachments) {
        st.colors.assign(info->pColorAttachments,
                         info->pColorAttachments + info->colorAttachmentCount);
        const VkRenderingAttachmentInfo &c0 = st.colors[0];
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

    if (info->pDepthAttachment && info->pDepthAttachment->imageView) {
        st.hasDepth = true;
        st.depth = *info->pDepthAttachment;
        st.depthLayout = info->pDepthAttachment->imageLayout;
        auto v = g_views.find(info->pDepthAttachment->imageView);
        if (v != g_views.end()) {
            st.depthImage = v->second.image;
            st.depthAspects = v->second.aspects;
        }
    }
    if (info->pStencilAttachment && info->pStencilAttachment->imageView) {
        st.hasStencil = true;
        st.stencil = *info->pStencilAttachment;
        st.stencilLayout = info->pStencilAttachment->imageLayout;
        auto v = g_views.find(info->pStencilAttachment->imageView);
        if (v != g_views.end()) {
            st.stencilImage = v->second.image;
            st.stencilAspects = v->second.aspects;
        }
    }

    /* Same target rule as the render-pass path: a depth-bearing colour
     * target is the 3D backbuffer, and the largest one is the frame pass. */
    const bool secondary =
        (info->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0;
    if (secondary) {
        /* DXVK 3.1.1/low-latency set this on tiling drivers: the real pass,
         * with every 3D and 2D draw, is recorded into a secondary command
         * buffer and replayed through one vkCmdExecuteCommands.  This begin
         * therefore arrives after the draws and nothing can be inserted
         * between the depth and the UI phase.  Refuse the scope and name the
         * cause once, so a mis-set dxvk.tilerMode can never fail silently. */
        static unsigned sec = 0;
        if (sec < 3u || (sec % 600u) == 0u)
            AA_LOG("scope %ux%u: secondary command buffer (DXVK tiler mode) - "
                   "3D AA impossible, dxvk.tilerMode must be False",
                   st.colorW, st.colorH);
        ++sec;
    }

    bool onSwapchain = false;
    {
        auto ii = g_imageInfo.find(st.color);
        onSwapchain = ii != g_imageInfo.end() && ii->second.swapchain;
    }
    if (onSwapchain && !st.hasDepth) {
        /* A depth-less scope on a swap-chain image is DXVK presenting the
         * finished guest frame.  This closes the frame: whoever received its
         * depth phase is the image AA has to filter, independent of the
         * extent, the grid, the present path and the swap-chain size. */
        VkImage best = VK_NULL_HANDLE;
        uint32_t bestDraws = 0;
        for (const auto &c : g_frameCandidates) {
            if (c.second < bestDraws) continue;
            auto ii = g_imageInfo.find(c.first);
            if (ii == g_imageInfo.end() || ii->second.swapchain) continue;
            best = c.first;
            bestDraws = c.second;
        }
        g_frameCandidates.clear();
        AA_COUNT(frames);
        if (best && bestDraws >= kMinDepthDraws &&
            g_frameTargets.insert(best).second) {
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
            auto bi = g_imageInfo.find(best);
            AA_LOG("frame target %ux%u fmt=%d img=%p learned from %u depth "
                   "draws",
                   bi != g_imageInfo.end() ? bi->second.extent.width : 0u,
                   bi != g_imageInfo.end() ? bi->second.extent.height : 0u,
                   bi != g_imageInfo.end() ? (int)bi->second.format : -1,
                   (void *)best, bestDraws);
#endif
        }
        if ((g_status.frames % 240u) == 0u) {
            AA_LOG("status frames=%u mainScopes=%u boundaries=%u flushes=%u "
                   "notMain=%u noSet=%u noStore=%u noUsage=%u short=%u "
                   "targets=%u", g_status.frames, g_status.mainScopes,
                   g_status.boundaries, g_status.flushes, g_status.notMain,
                   g_status.noSet, g_status.noStore, g_status.noUsage,
                   g_status.shortBatch, (unsigned)g_frameTargets.size());
        }
    }
    if (onSwapchain) {
        /* The presented frame target identifies itself; no extent guessing.
         * Its extent is not adopted as the reference: the guest back buffer
         * keeps the guest mode size. */
        st.mainTarget = st.hasDepth && !secondary;
    } else {
        /* A learned target is exact; the extent witnesses stay as the
         * bootstrap for an image that has not been presented yet (first frame
         * after a swap-chain or device change). */
        st.mainTarget = st.hasDepth && !secondary &&
                        (g_frameTargets.count(st.color) != 0 ||
                         is_frame_extent(st.colorW, st.colorH));
    }

    /* Record what this scope resets.  Both signals are used by the boundary
     * gate: a colour clear means the canvas is fresh, a depth clear means the
     * depth phase starts a new scene. */
    if (st.color && is_frame_extent(st.colorW, st.colorH)) {
        if (!st.colors.empty() &&
            st.colors[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            covers_target(st))
            g_tracks[cmd].clearedImage = st.color;
        if (st.hasDepth && st.depth.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            covers_target(st))
            g_tracks[cmd].depthCleared = true;
    }

    bool newFrame = false;
    if (st.mainTarget && !st.colors.empty() &&
        st.colors[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
        newFrame = true;

    const bool mainTarget = st.mainTarget;

    if (st.mainTarget) {
        AA_COUNT(mainScopes);
        static unsigned scopes = 0;
        if (scopes < 8u || (scopes % 120u) == 0u)
            AA_LOG("main scope %ux%u fmt=%d depth=%d load0=%d new=%d",
                   st.colorW, st.colorH, (int)st.colorFormat,
                   st.hasDepth ? 1 : 0,
                   st.colors.empty() ? -1 : (int)st.colors[0].loadOp,
                   newFrame ? 1 : 0);
        ++scopes;
    }

    g_cmdStates[cmd] = std::move(st);
    if (mainTarget && newFrame) {
        DrawTrack &tr = g_tracks[cmd];
        tr.sawDepthPhase = false;
        tr.flushed = false;
        tr.draws = 0;
        tr.postFlush = 0;
        tr.postFlushLogged = false;
        tr.depthSinceFlush = 0;
        tr.flushes = 0;
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_end_rendering(VkCommandBuffer cmd)
{
    g_fn.cmdEndRendering(cmd);
    std::lock_guard<std::mutex> lock(g_mapMutex);
    auto it = g_cmdStates.find(cmd);
    if (it != g_cmdStates.end()) {
        note_scope_end(cmd, it->second);
        it->second.kind = ScopeKind::None;
    }
}

/* DXVK 1.10.3 compiles the D3D9 depth state into every graphics pipeline.
 * Record it here so the command-stream thread can tell the 3D phase from the
 * overlay phase without any dynamic depth setter.  Runs for every pipeline,
 * including the ones created before the AA request is known. */
VKAPI_ATTR VkResult VKAPI_CALL wrap_create_graphics_pipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count,
    const VkGraphicsPipelineCreateInfo *infos,
    const VkAllocationCallbacks *alloc, VkPipeline *pipelines)
{
    VkResult r = g_fn.createPipelines(device, cache, count, infos, alloc,
                                      pipelines);
    if (r != VK_SUCCESS || !infos || !pipelines) return r;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    for (uint32_t i = 0; i < count; ++i) {
        if (!pipelines[i]) continue;
        PipeDepth d;
        const VkPipelineDepthStencilStateCreateInfo *ds =
            infos[i].pDepthStencilState;
        /* No depth-stencil state means the subpass has no depth attachment;
         * Vulkan then behaves as if the test were disabled. */
        d.known = true;
        if (ds) {
            d.test = ds->depthTestEnable;
            d.write = ds->depthWriteEnable;
            d.cmp = ds->depthCompareOp;
        }
        const VkPipelineDynamicStateCreateInfo *dyn = infos[i].pDynamicState;
        if (dyn && dyn->pDynamicStates) {
            for (uint32_t k = 0; k < dyn->dynamicStateCount; ++k) {
                switch (dyn->pDynamicStates[k]) {
                    case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
                        d.dynMask |= 1u;
                        break;
                    case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
                        d.dynMask |= 2u;
                        break;
                    case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
                        d.dynMask |= 4u;
                        break;
                    default:
                        break;
                }
            }
        }
        g_pipeDepth[pipelines[i]] = d;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_destroy_pipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *alloc)
{
    {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_pipeDepth.erase(pipeline);
    }
    if (g_fn.destroyPipeline)
        g_fn.destroyPipeline(device, pipeline, alloc);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_pipeline(VkCommandBuffer cmd,
                                                  VkPipelineBindPoint bp,
                                                  VkPipeline pipeline)
{
    g_fn.cmdBindPipeline(cmd, bp, pipeline);
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    g_binds[cmd].pipe = pipeline;
    PipeDepth d;
    auto pd = g_pipeDepth.find(pipeline);
    if (pd != g_pipeDepth.end()) d = pd->second;
    g_boundPipe[cmd] = d;
}

/* Record what DXVK just bound.  Two entry points reach the driver: the core
 * vkCmdBindDescriptorSets, and vkCmdBindDescriptorSets2KHR, which DXVK prefers
 * whenever the loader exposes VK_KHR_maintenance6.  Missing the second one
 * left the record empty, and the flush then refused to run at all - no AA. */
void record_bind(VkCommandBuffer cmd, VkShaderStageFlags stages,
                 VkPipelineLayout layout, uint32_t firstSet,
                 uint32_t setCount, const VkDescriptorSet *sets,
                 uint32_t dynCount, const uint32_t *offsets)
{
    constexpr VkShaderStageFlags kGraphics =
        VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT |
        VK_SHADER_STAGE_MESH_BIT_EXT;
    if (!(stages & kGraphics) || !sets) return;
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;

    if (firstSet != 0 || setCount == 0 || setCount > 4 || dynCount > 8) return;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    BoundDesc &d = g_binds[cmd].desc;
    d.valid = true;
    d.exact = setCount == 1 || dynCount == 0;
    d.layout = layout;
    d.set = sets[0];
    d.dynCount = d.exact ? dynCount : 0;
    for (uint32_t i = 0; i < d.dynCount; ++i) d.offsets[i] = offsets[i];
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_descriptor_sets(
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

VKAPI_ATTR void VKAPI_CALL wrap_cmd_bind_descriptor_sets2(
    VkCommandBuffer cmd, const VkBindDescriptorSetsInfoKHR *info)
{
    g_fn.cmdBindDescSets2(cmd, info);
    if (!info) return;
    record_bind(cmd, info->stageFlags, info->layout, info->firstSet,
                info->descriptorSetCount, info->pDescriptorSets,
                info->dynamicOffsetCount, info->pDynamicOffsets);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_begin_command_buffer(
    VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
    if (!g_fn.beginCommandBuffer) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = g_fn.beginCommandBuffer(cmd, info);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        g_cmdStates.erase(cmd);
        g_tracks.erase(cmd);
        g_boundPipe.erase(cmd);
        g_binds.erase(cmd);
        ++g_buffers;
        g_drawLogCount = 0;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_set_depth_test_enable(
    VkCommandBuffer cmd, VkBool32 enable)
{
    g_fn.cmdSetDepthTestEnable(cmd, enable);
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    DrawTrack &tr = g_tracks[cmd];
    tr.dtTest = enable;
    tr.depthSeen |= 1u;
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_set_depth_write_enable(
    VkCommandBuffer cmd, VkBool32 enable)
{
    g_fn.cmdSetDepthWriteEnable(cmd, enable);
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    DrawTrack &tr = g_tracks[cmd];
    tr.dtWrite = enable;
    tr.depthSeen |= 2u;
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_set_depth_compare_op(
    VkCommandBuffer cmd, VkCompareOp op)
{
    g_fn.cmdSetDepthCompareOp(cmd, op);
    if (!g_aaWanted.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    DrawTrack &tr = g_tracks[cmd];
    tr.dtCompare = op;
    tr.depthSeen |= 4u;
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_clear_attachments(
    VkCommandBuffer cmd, uint32_t count, const VkClearAttachment *attachments,
    uint32_t rectCount, const VkClearRect *rects)
{
    if (!g_fn.cmdClearAttachments) return;
    g_fn.cmdClearAttachments(cmd, count, attachments, rectCount, rects);
    if (!g_aaWanted.load(std::memory_order_relaxed) || !count || !attachments)
        return;

    std::lock_guard<std::mutex> lock(g_mapMutex);
    auto it = g_cmdStates.find(cmd);
    if (it == g_cmdStates.end() || it->second.kind == ScopeKind::None) return;
    const CmdState &st = it->second;
    if (!st.color || !is_frame_extent(st.colorW, st.colorH)) return;

    /* DXVK issues a clear here when the render target is already bound in the
     * open pass, which is how a mid-frame clear reaches the image.  Only a
     * rect that covers the whole target restores it to a fresh canvas; a
     * scissored clear leaves the rest of the previous content in place. */
    bool full = rectCount && rects && st.colorW && st.colorH;
    for (uint32_t r = 0; full && r < rectCount; ++r) {
        const VkRect2D &rc = rects[r].rect;
        if (rc.offset.x != 0 || rc.offset.y != 0 ||
            rc.extent.width < st.colorW || rc.extent.height < st.colorH)
            full = false;
    }

    DrawTrack &tr = g_tracks[cmd];
    for (uint32_t i = 0; i < count; ++i) {
        const VkImageAspectFlags aspects = attachments[i].aspectMask;
        if (aspects & VK_IMAGE_ASPECT_COLOR_BIT) {
            if (full) tr.clearedImage = st.color;
        } else if (aspects & (VK_IMAGE_ASPECT_DEPTH_BIT |
                              VK_IMAGE_ASPECT_STENCIL_BIT)) {
            if (full) tr.depthCleared = true;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw(VkCommandBuffer cmd,
                                         uint32_t vertexCount,
                                         uint32_t instanceCount,
                                         uint32_t firstVertex,
                                         uint32_t firstInstance)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDraw(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw_indexed(
    VkCommandBuffer cmd, uint32_t indexCount, uint32_t instanceCount,
    uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawIndexed(cmd, indexCount, instanceCount, firstIndex,
                        vertexOffset, firstInstance);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw_indirect(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
    uint32_t drawCount, uint32_t stride)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawIndirect(cmd, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw_indexed_indirect(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
    uint32_t drawCount, uint32_t stride)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawIndexedIndirect(cmd, buffer, offset, drawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw_indirect_count(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countOffset, uint32_t maxDrawCount,
    uint32_t stride)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawIndirectCount(cmd, buffer, offset, countBuffer, countOffset,
                              maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL wrap_cmd_draw_indexed_indirect_count(
    VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countOffset, uint32_t maxDrawCount,
    uint32_t stride)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawIndexedIndirectCount(cmd, buffer, offset, countBuffer,
                                     countOffset, maxDrawCount, stride);
}

VKAPI_ATTR void VKAPI_CALL
wrap_cmd_draw_multi(VkCommandBuffer cmd, uint32_t drawCount,
                    const VkMultiDrawInfoEXT *infos, uint32_t instanceCount,
                    uint32_t firstInstance, uint32_t stride)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawMulti(cmd, drawCount, infos, instanceCount, firstInstance,
                      stride);
}

VKAPI_ATTR void VKAPI_CALL
wrap_cmd_draw_multi_indexed(VkCommandBuffer cmd, uint32_t drawCount,
                            const VkMultiDrawIndexedInfoEXT *infos,
                            uint32_t instanceCount, uint32_t firstInstance,
                            uint32_t stride, const int32_t *vertexOffset)
{
    if (note_draw(cmd)) aa_flush(cmd);
    g_fn.cmdDrawMultiIndexed(cmd, drawCount, infos, instanceCount,
                             firstInstance, stride, vertexOffset);
}

} /* namespace */

/* ------------------------------------------------------------- public API - */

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
    /* Attaching to the device installs everything the first flush needs.  The
     * direct and native presentation paths never run the presenter's
     * activation, so a prerequisite installed only there (the memory types)
     * left wc3_aa_prepare returning "not installed" on every frame of every
     * configuration that does not use the reader. */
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
         * and descriptor sets of the old device are unusable on the new one,
         * so abandon them and let the first flush rebuild.  A refused flush
         * must not outlive the device that caused it either. */
        g_res = Res{};
        for (unsigned i = 0; i < kScratchMax; ++i) g_scratch[i] = Scratch{};
        g_activeSlot = -1;
        g_scratchBuilds = 0;
        g_prepareFailures = 0;
        g_aaFailed = false;
        g_frameTargets.clear();
        g_frameCandidates.clear();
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
    if (!name || !real) return real;
    aa_load_mode();
    struct Entry { const char *name; PFN_vkVoidFunction wrapper; void *slot; };
    static Entry entries[] = {
        { "vkCreateImageView", reinterpret_cast<PFN_vkVoidFunction>(wrap_create_image_view), reinterpret_cast<void **>(&g_fn.createImageView) },
        { "vkDestroyImageView", reinterpret_cast<PFN_vkVoidFunction>(wrap_destroy_image_view), reinterpret_cast<void **>(&g_fn.destroyImageView) },
        { "vkCreateFramebuffer", reinterpret_cast<PFN_vkVoidFunction>(wrap_create_framebuffer), reinterpret_cast<void **>(&g_fn.createFramebuffer) },
        { "vkDestroyFramebuffer", reinterpret_cast<PFN_vkVoidFunction>(wrap_destroy_framebuffer), reinterpret_cast<void **>(&g_fn.destroyFramebuffer) },
        { "vkCreateImage", reinterpret_cast<PFN_vkVoidFunction>(wrap_create_image), reinterpret_cast<void **>(&g_fn.createImage) },
        { "vkDestroyImage", reinterpret_cast<PFN_vkVoidFunction>(wrap_destroy_image), reinterpret_cast<void **>(&g_fn.destroyImage) },
        { "vkCreateGraphicsPipelines", reinterpret_cast<PFN_vkVoidFunction>(wrap_create_graphics_pipelines), reinterpret_cast<void **>(&g_fn.createPipelines) },
        { "vkDestroyPipeline", reinterpret_cast<PFN_vkVoidFunction>(wrap_destroy_pipeline), reinterpret_cast<void **>(&g_fn.destroyPipeline) },
        { "vkCmdBeginRenderPass", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_begin_render_pass), reinterpret_cast<void **>(&g_fn.cmdBeginRenderPass) },
        { "vkCmdEndRenderPass", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_end_render_pass), reinterpret_cast<void **>(&g_fn.cmdEndRp) },
        { "vkCmdBeginRendering", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_begin_rendering), reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdBeginRenderingKHR", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_begin_rendering), reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdEndRendering", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_end_rendering), reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkCmdEndRenderingKHR", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_end_rendering), reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkCmdClearAttachments", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_clear_attachments), reinterpret_cast<void **>(&g_fn.cmdClearAttachments) },
        { "vkCreateRenderPass", reinterpret_cast<PFN_vkVoidFunction>(wrap_create_render_pass), reinterpret_cast<void **>(&g_fn.createRenderPass) },
        { "vkDestroyRenderPass", reinterpret_cast<PFN_vkVoidFunction>(wrap_destroy_render_pass), reinterpret_cast<void **>(&g_fn.destroyRenderPass) },
        { "vkCmdBindPipeline", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_bind_pipeline), reinterpret_cast<void **>(&g_fn.cmdBindPipeline) },
        { "vkCmdBindDescriptorSets", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_bind_descriptor_sets), reinterpret_cast<void **>(&g_fn.cmdBindDescSets) },
        { "vkCmdBindDescriptorSets2KHR", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_bind_descriptor_sets2), reinterpret_cast<void **>(&g_fn.cmdBindDescSets2) },
        { "vkCmdBindDescriptorSets2", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_bind_descriptor_sets2), reinterpret_cast<void **>(&g_fn.cmdBindDescSets2) },
        { "vkBeginCommandBuffer", reinterpret_cast<PFN_vkVoidFunction>(wrap_begin_command_buffer), reinterpret_cast<void **>(&g_fn.beginCommandBuffer) },
        { "vkCmdSetDepthTestEnable", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_test_enable), reinterpret_cast<void **>(&g_fn.cmdSetDepthTestEnable) },
        { "vkCmdSetDepthTestEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_test_enable), reinterpret_cast<void **>(&g_fn.cmdSetDepthTestEnable) },
        { "vkCmdSetDepthWriteEnable", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_write_enable), reinterpret_cast<void **>(&g_fn.cmdSetDepthWriteEnable) },
        { "vkCmdSetDepthWriteEnableEXT", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_write_enable), reinterpret_cast<void **>(&g_fn.cmdSetDepthWriteEnable) },
        { "vkCmdSetDepthCompareOp", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_compare_op), reinterpret_cast<void **>(&g_fn.cmdSetDepthCompareOp) },
        { "vkCmdSetDepthCompareOpEXT", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_set_depth_compare_op), reinterpret_cast<void **>(&g_fn.cmdSetDepthCompareOp) },
        { "vkCmdDraw", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw), reinterpret_cast<void **>(&g_fn.cmdDraw) },
        { "vkCmdDrawIndexed", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_indexed), reinterpret_cast<void **>(&g_fn.cmdDrawIndexed) },
        { "vkCmdDrawIndirect", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_indirect), reinterpret_cast<void **>(&g_fn.cmdDrawIndirect) },
        { "vkCmdDrawIndexedIndirect", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_indexed_indirect), reinterpret_cast<void **>(&g_fn.cmdDrawIndexedIndirect) },
        { "vkCmdDrawIndirectCount", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_indirect_count), reinterpret_cast<void **>(&g_fn.cmdDrawIndirectCount) },
        { "vkCmdDrawIndexedIndirectCount", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_indexed_indirect_count), reinterpret_cast<void **>(&g_fn.cmdDrawIndexedIndirectCount) },
        { "vkCmdDrawMultiEXT", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_multi), reinterpret_cast<void **>(&g_fn.cmdDrawMulti) },
        { "vkCmdDrawMultiIndexedEXT", reinterpret_cast<PFN_vkVoidFunction>(wrap_cmd_draw_multi_indexed), reinterpret_cast<void **>(&g_fn.cmdDrawMultiIndexed) },
    };
    for (auto &e : entries) {
        if (std::strcmp(name, e.name) == 0) {
            *reinterpret_cast<PFN_vkVoidFunction *>(e.slot) = real;
            return e.wrapper;
        }
    }
    return real;
}

/* Usage the guest swap chain was created with, so the registered images
 * report what they really allow instead of an assumption. */
VkImageUsageFlags g_scUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

void wc3_aa_adjust_swapchain_usage(VkSwapchainCreateInfoKHR *info)
{
    /* When a guest swap-chain image is the frame target, the chain copies it
     * out and back, which needs both transfer directions.  Add them here so
     * the images are created with the usage they are used with; the registered
     * usage below is what the flush checks.  Parse the mode first so it is
     * known before the first render pass is created. */
    aa_load_mode();
    if (!info) return;
    if (g_aaWanted.load(std::memory_order_relaxed))
        info->imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    g_scUsage = info->imageUsage;
}

void wc3_aa_note_swapchain_images(const VkImage *images, uint32_t count,
                                  VkFormat format, uint32_t width,
                                  uint32_t height, VkImageUsageFlags usage)
{
    if (!count) {
        /* Swap chain gone.  Drop its images, or a recycled handle would be
         * mistaken for the frame target of the next chain. */
        std::lock_guard<std::mutex> lock(g_mapMutex);
        for (VkImage old : g_scImages) {
            auto it = g_imageInfo.find(old);
            if (it != g_imageInfo.end() && it->second.swapchain)
                g_imageInfo.erase(it);
        }
        g_scImages.clear();
        return;
    }
    if (!images || !width || !height || format == VK_FORMAT_UNDEFINED)
        return;
    std::lock_guard<std::mutex> lock(g_mapMutex);
    for (VkImage old : g_scImages) {
        auto it = g_imageInfo.find(old);
        if (it != g_imageInfo.end() && it->second.swapchain)
            g_imageInfo.erase(it);
    }
    g_scImages.clear();
    g_scImages.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!images[i]) continue;
        ImageInfo ii;
        ii.extent = { width, height, 1 };
        ii.format = format;
        ii.usage = usage;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.swapchain = true;
        g_imageInfo[images[i]] = ii;
        g_scImages.push_back(images[i]);
    }
    /* The reference extent is the guest mode, published by the mode layer and
     * stable across swap-chain re-creation.  The swap-chain extent is only the
     * fallback used before the mode layer has reported anything, so follow it
     * instead of dropping it. */
    if (g_targetW != width || g_targetH != height) {
        g_targetW = width;
        g_targetH = height;
        AA_LOG("swapchain now %ux%u fmt=%d - frame reference fallback updated",
               width, height, (int)format);
    }
    static bool logged = false;
    if (!logged && !g_scImages.empty()) {
        logged = true;
        AA_LOG("guest swapchain images=%u fmt=%d %ux%u", count, (int)format,
               width, height);
    }
}

void wc3_aa_disable(void)
{
    g_mode = AA_OFF;
    g_res.ready = false;
    g_aaFailed = true;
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

    if (g_res.ready) {
        if (g_device == device && g_colorFormat == colorFormat &&
            g_width == width && g_height == height)
            return 1;
        AA_LOG("prepare: extent/format changed %ux%u fmt=%d -> %ux%u fmt=%d",
               g_width, g_height, (int)g_colorFormat, width, height,
               (int)colorFormat);
        /* A video setting change recreates the swap chain at a new extent, so
         * a single fixed extent would switch AA off for the rest of the
         * process.  Rebuild for the new target.  Handles are abandoned rather
         * than destroyed: command buffers recorded before the change can still
         * be pending and would read freed objects at submit time.  The target
         * cache bounds how many sets exist, so this cannot grow without end,
         * and it never turns AA off permanently. */
        g_res = Res{};
        g_scratchBuilds = 0;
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
        { "vkCmdDrawIndexed", reinterpret_cast<void **>(&g_fn.cmdDrawIndexed) },
        { "vkCmdBeginRendering", reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdBeginRenderingKHR", reinterpret_cast<void **>(&g_fn.cmdBeginRendering) },
        { "vkCmdEndRendering", reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkCmdEndRenderingKHR", reinterpret_cast<void **>(&g_fn.cmdEndRendering) },
        { "vkCmdClearAttachments", reinterpret_cast<void **>(&g_fn.cmdClearAttachments) },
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
        return 0;
    }

    if (!g_getMemProps) {
        AA_LOG("prepare: memory properties not installed");
        return 0;
    }
    {
        VkPhysicalDeviceMemoryProperties props{};
        g_getMemProps(g_physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount && i < 32; ++i)
            g_memoryTypes[i] = props.memoryTypes[i].propertyFlags;
    }

    g_res.vs = module(aa_fullscreen_vert_spv, AA_FULLSCREEN_VERT_SPV_SIZE);
    if (!g_res.vs) return 0;
    if (!make_sampler(VK_FILTER_LINEAR, &g_res.linear))
        return 0;

    if (!make_image(colorFormat, width, height,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_TILING_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.color))
        return 0;

    if (!make_image(colorFormat, width, height,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_TILING_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_res.srcColor))
        return 0;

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
            return 0;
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
            return 0;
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
            return 0;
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
            return 0;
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
            return 0;
        VkDescriptorSetLayout layouts[4] = {};
        if (!make_aa_layouts()) return 0;
        for (int i = 0; i < 4; ++i) layouts[i] = g_res.dsl[i];
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = g_res.pool;
        ai.descriptorSetCount = 4;
        ai.pSetLayouts = layouts;
        VkDescriptorSet sets[4] = {};
        if (g_fn.allocDescSets(g_device, &ai, sets) != VK_SUCCESS) return 0;
        g_res.fxaa.set = sets[0];
        g_res.edgesPass.set = sets[1];
        g_res.weightsPass.set = sets[2];
        g_res.blendPass.set = sets[3];
    }

    g_res.fs[0] = module(aa_fxaa_depth_frag_spv, AA_FXAA_DEPTH_FRAG_SPV_SIZE);
    if (!g_res.fs[0]) return 0;
    if (!make_pass(g_colorFormat, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_res.color.view,
                   g_res.dsl[0], g_res.fs[0], false, &g_res.fxaa))
        return 0;
    write_image(g_res.fxaa.set, 0, g_res.linear, g_res.srcColor.view,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_ubo(g_res.fxaa.set, 1, UBO_FXAA);

    if (g_mode == AA_SMAA) {
        g_res.fs[1] = module(aa_smaa_edges_frag_spv, AA_SMAA_EDGES_FRAG_SPV_SIZE);
        g_res.fs[2] = module(aa_smaa_weights_frag_spv, AA_SMAA_WEIGHTS_FRAG_SPV_SIZE);
        g_res.fs[3] = module(aa_smaa_blend_frag_spv, AA_SMAA_BLEND_FRAG_SPV_SIZE);
        if (!g_res.fs[1] || !g_res.fs[2] || !g_res.fs[3]) return 0;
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
            return 0;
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

void wc3_aa_shutdown(VkDevice device)
{
    g_res = Res{};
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
        g_tracks.clear();
        g_boundPipe.clear();
        g_pipeDepth.clear();
        g_binds.clear();
        g_frameTargets.clear();
        g_frameCandidates.clear();
        for (auto &e : g_rpInfo)
            if (e.second.resume && g_fn.destroyRenderPass)
                g_fn.destroyRenderPass(device, e.second.resume, nullptr);
        g_rpInfo.clear();
    }
    /* The device owns every object; destroying it releases them. */
}

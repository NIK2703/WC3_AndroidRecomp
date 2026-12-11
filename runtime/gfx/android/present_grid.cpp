/*
 * present_grid.cpp - the half-resolution grid mask inside the present pass.
 *
 * The pass that replaces the 2x nearest blit of the grid mode also carries the
 * mask (see present_grid.h).  It is a single full-screen triangle with one
 * combined image sampler, one render pass and one pipeline per screen format;
 * the destination is the screen swap-chain image, so the result costs the same
 * one pass as the blit it replaces.
 *
 * The vertex shader is the full-screen triangle of the AA module: no vertex
 * buffer, no vertex input state.  The fragment shader is present_grid.frag.
 */
#include "present_grid.h"

#include "aa_shaders.h"
#include "wc3_debug.h"

#include <android/log.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstring>
#include <unordered_map>

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define PG_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3present", __VA_ARGS__)
#else
#define PG_LOG(...) ((void)0)
#endif

namespace {

/* One descriptor set per present command buffer, matching the presenter's
 * frame slots.  A set may only be rewritten after its command buffer's fence
 * has been waited on; the caller guarantees that by passing its slot key. */
constexpr uint32_t kSlots = 3;

struct Fns {
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImageView destroyImageView = nullptr;
    PFN_vkCreateSampler createSampler = nullptr;
    PFN_vkDestroySampler destroySampler = nullptr;
    PFN_vkCreateRenderPass createRenderPass = nullptr;
    PFN_vkDestroyRenderPass destroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer createFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer destroyFramebuffer = nullptr;
    PFN_vkCreateShaderModule createShaderModule = nullptr;
    PFN_vkDestroyShaderModule destroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout createDescLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout destroyDescLayout = nullptr;
    PFN_vkCreateDescriptorPool createDescPool = nullptr;
    PFN_vkDestroyDescriptorPool destroyDescPool = nullptr;
    PFN_vkAllocateDescriptorSets allocDescSets = nullptr;
    PFN_vkUpdateDescriptorSets updateDescSets = nullptr;
    PFN_vkCreatePipelineLayout createPipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout destroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines createPipelines = nullptr;
    PFN_vkDestroyPipeline destroyPipeline = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass cmdEndRenderPass = nullptr;
    PFN_vkCmdBindPipeline cmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescSets = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdSetViewport cmdSetViewport = nullptr;
    PFN_vkCmdSetScissor cmdSetScissor = nullptr;
    PFN_vkCmdDraw cmdDraw = nullptr;
};

struct SrcView {
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct DstTarget {
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

/* Push constants of present_grid.frag. */
struct GridPush {
    float dstPerSrc;
    int32_t alpha;
    int32_t phase;
};

VkDevice g_device = VK_NULL_HANDLE;
VkFormat g_format = VK_FORMAT_UNDEFINED;
bool g_failed = false;

Fns g_fn;

VkRenderPass g_rp = VK_NULL_HANDLE;
VkPipelineLayout g_pl = VK_NULL_HANDLE;
VkPipeline g_pipe = VK_NULL_HANDLE;
VkSampler g_sampler = VK_NULL_HANDLE;
VkDescriptorSetLayout g_dsl = VK_NULL_HANDLE;
VkDescriptorPool g_pool = VK_NULL_HANDLE;
VkDescriptorSet g_sets[kSlots] = {};
/* Last source view written to each slot's set.  Guest images rotate between a
 * few handles, so most frames rewrite nothing. */
VkImageView g_setView[kSlots] = {};

std::unordered_map<VkImage, SrcView> g_srcViews;
std::unordered_map<VkImage, DstTarget> g_dstTargets;

VkImageMemoryBarrier barrier(VkImage image, VkImageLayout from,
                             VkImageLayout to, VkAccessFlags src,
                             VkAccessFlags dst)
{
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    return b;
}

void destroy_objects()
{
    if (!g_device) {
        g_srcViews.clear();
        g_dstTargets.clear();
        return;
    }
    for (auto &e : g_srcViews) {
        if (e.second.view && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, e.second.view, nullptr);
    }
    g_srcViews.clear();
    for (auto &e : g_dstTargets) {
        if (e.second.fb && g_fn.destroyFramebuffer)
            g_fn.destroyFramebuffer(g_device, e.second.fb, nullptr);
        if (e.second.view && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, e.second.view, nullptr);
    }
    g_dstTargets.clear();

    if (g_pipe && g_fn.destroyPipeline) g_fn.destroyPipeline(g_device, g_pipe, nullptr);
    g_pipe = VK_NULL_HANDLE;
    if (g_pl && g_fn.destroyPipelineLayout)
        g_fn.destroyPipelineLayout(g_device, g_pl, nullptr);
    g_pl = VK_NULL_HANDLE;
    if (g_rp && g_fn.destroyRenderPass) g_fn.destroyRenderPass(g_device, g_rp, nullptr);
    g_rp = VK_NULL_HANDLE;
    if (g_sampler && g_fn.destroySampler)
        g_fn.destroySampler(g_device, g_sampler, nullptr);
    g_sampler = VK_NULL_HANDLE;
    /* Descriptor sets are freed with their pool. */
    if (g_pool && g_fn.destroyDescPool) g_fn.destroyDescPool(g_device, g_pool, nullptr);
    g_pool = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < kSlots; ++i) {
        g_sets[i] = VK_NULL_HANDLE;
        g_setView[i] = VK_NULL_HANDLE;
    }
    if (g_dsl && g_fn.destroyDescLayout)
        g_fn.destroyDescLayout(g_device, g_dsl, nullptr);
    g_dsl = VK_NULL_HANDLE;
}

bool load_fns(VkDevice device, PFN_vkGetDeviceProcAddr gdpa)
{
    struct Entry {
        const char *name;
        void *slot;
    };
    const Entry need[] = {
        {"vkCreateImageView", &g_fn.createImageView},
        {"vkDestroyImageView", &g_fn.destroyImageView},
        {"vkCreateSampler", &g_fn.createSampler},
        {"vkDestroySampler", &g_fn.destroySampler},
        {"vkCreateRenderPass", &g_fn.createRenderPass},
        {"vkDestroyRenderPass", &g_fn.destroyRenderPass},
        {"vkCreateFramebuffer", &g_fn.createFramebuffer},
        {"vkDestroyFramebuffer", &g_fn.destroyFramebuffer},
        {"vkCreateShaderModule", &g_fn.createShaderModule},
        {"vkDestroyShaderModule", &g_fn.destroyShaderModule},
        {"vkCreateDescriptorSetLayout", &g_fn.createDescLayout},
        {"vkDestroyDescriptorSetLayout", &g_fn.destroyDescLayout},
        {"vkCreateDescriptorPool", &g_fn.createDescPool},
        {"vkDestroyDescriptorPool", &g_fn.destroyDescPool},
        {"vkAllocateDescriptorSets", &g_fn.allocDescSets},
        {"vkUpdateDescriptorSets", &g_fn.updateDescSets},
        {"vkCreatePipelineLayout", &g_fn.createPipelineLayout},
        {"vkDestroyPipelineLayout", &g_fn.destroyPipelineLayout},
        {"vkCreateGraphicsPipelines", &g_fn.createPipelines},
        {"vkDestroyPipeline", &g_fn.destroyPipeline},
        {"vkCmdPipelineBarrier", &g_fn.cmdPipelineBarrier},
        {"vkCmdBeginRenderPass", &g_fn.cmdBeginRenderPass},
        {"vkCmdEndRenderPass", &g_fn.cmdEndRenderPass},
        {"vkCmdBindPipeline", &g_fn.cmdBindPipeline},
        {"vkCmdBindDescriptorSets", &g_fn.cmdBindDescSets},
        {"vkCmdPushConstants", &g_fn.cmdPushConstants},
        {"vkCmdSetViewport", &g_fn.cmdSetViewport},
        {"vkCmdSetScissor", &g_fn.cmdSetScissor},
        {"vkCmdDraw", &g_fn.cmdDraw},
    };
    for (const Entry &e : need) {
        auto *out = reinterpret_cast<PFN_vkVoidFunction *>(e.slot);
        PFN_vkVoidFunction p = gdpa(device, e.name);
        if (p) {
            *out = p;
        } else if (!*out) {
            PG_LOG("prepare: device entry %s missing", e.name);
        }
    }
    return g_fn.createImageView && g_fn.destroyImageView && g_fn.createSampler &&
           g_fn.destroySampler && g_fn.createRenderPass &&
           g_fn.destroyRenderPass && g_fn.createFramebuffer &&
           g_fn.destroyFramebuffer && g_fn.createShaderModule &&
           g_fn.destroyShaderModule && g_fn.createDescLayout &&
           g_fn.destroyDescLayout && g_fn.createDescPool &&
           g_fn.destroyDescPool && g_fn.allocDescSets && g_fn.updateDescSets &&
           g_fn.createPipelineLayout && g_fn.destroyPipelineLayout &&
           g_fn.createPipelines && g_fn.destroyPipeline &&
           g_fn.cmdPipelineBarrier && g_fn.cmdBeginRenderPass &&
           g_fn.cmdEndRenderPass && g_fn.cmdBindPipeline &&
           g_fn.cmdBindDescSets && g_fn.cmdPushConstants &&
           g_fn.cmdSetViewport && g_fn.cmdSetScissor && g_fn.cmdDraw;
}

VkShaderModule make_module(const uint32_t *spv, uint32_t size)
{
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = size;
    ci.pCode = spv;
    VkShaderModule module = VK_NULL_HANDLE;
    if (g_fn.createShaderModule(g_device, &ci, nullptr, &module) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return module;
}

bool make_sampler()
{
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_NEAREST;
    si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    return g_fn.createSampler(g_device, &si, nullptr, &g_sampler) == VK_SUCCESS;
}

bool make_layouts()
{
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 1;
    li.pBindings = &b;
    if (g_fn.createDescLayout(g_device, &li, nullptr, &g_dsl) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize ps{};
    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps.descriptorCount = kSlots;
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = kSlots;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (g_fn.createDescPool(g_device, &pi, nullptr, &g_pool) != VK_SUCCESS)
        return false;

    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = g_pool;
    ai.descriptorSetCount = kSlots;
    VkDescriptorSetLayout layouts[kSlots] = {g_dsl, g_dsl, g_dsl};
    ai.pSetLayouts = layouts;
    return g_fn.allocDescSets(g_device, &ai, g_sets) == VK_SUCCESS;
}

bool make_render_pass()
{
    VkAttachmentDescription att{};
    att.format = g_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    /* The whole screen image is overwritten; the acquired buffer may still
     * hold a frame nothing needs. */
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
    return g_fn.createRenderPass(g_device, &rpi, nullptr, &g_rp) == VK_SUCCESS;
}

bool make_pipeline()
{
    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(GridPush);
    VkPipelineLayoutCreateInfo pli{};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g_dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (g_fn.createPipelineLayout(g_device, &pli, nullptr, &g_pl) != VK_SUCCESS)
        return false;

    VkShaderModule vs = make_module(aa_fullscreen_vert_spv,
                                    AA_FULLSCREEN_VERT_SPV_SIZE);
    VkShaderModule fs = make_module(present_grid_frag_spv,
                                    PRESENT_GRID_FRAG_SPV_SIZE);
    if (!vs || !fs) {
        if (vs) g_fn.destroyShaderModule(g_device, vs, nullptr);
        if (fs) g_fn.destroyShaderModule(g_device, fs, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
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
    VkPipelineViewportStateCreateInfo vps{};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.scissorCount = 1;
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

    /* The destination extent is a property of the frame, not of the prepared
     * format: the half target follows the surface. */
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
    pci.pDynamicState = &dyn;
    pci.layout = g_pl;
    pci.renderPass = g_rp;

    const VkResult result =
        g_fn.createPipelines(g_device, VK_NULL_HANDLE, 1, &pci, nullptr,
                             &g_pipe);
    g_fn.destroyShaderModule(g_device, vs, nullptr);
    g_fn.destroyShaderModule(g_device, fs, nullptr);
    return result == VK_SUCCESS;
}

VkImageView src_view(VkImage image)
{
    auto it = g_srcViews.find(image);
    if (it != g_srcViews.end()) return it->second.view;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = g_format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    VkImageView view = VK_NULL_HANDLE;
    if (g_fn.createImageView(g_device, &vi, nullptr, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    g_srcViews.emplace(image, SrcView{view, g_format});
    return view;
}

VkFramebuffer dst_framebuffer(VkImage image, uint32_t w, uint32_t h)
{
    auto it = g_dstTargets.find(image);
    if (it != g_dstTargets.end() && it->second.format == g_format &&
        it->second.fb != VK_NULL_HANDLE) {
        return it->second.fb;
    }
    if (it != g_dstTargets.end()) {
        /* The handle was recycled by a chain with another format. */
        if (it->second.fb && g_fn.destroyFramebuffer)
            g_fn.destroyFramebuffer(g_device, it->second.fb, nullptr);
        if (it->second.view && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, it->second.view, nullptr);
        g_dstTargets.erase(it);
    }

    DstTarget t;
    t.format = g_format;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = g_format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (g_fn.createImageView(g_device, &vi, nullptr, &t.view) != VK_SUCCESS)
        return VK_NULL_HANDLE;

    VkFramebufferCreateInfo fbi{};
    fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbi.renderPass = g_rp;
    fbi.attachmentCount = 1;
    fbi.pAttachments = &t.view;
    fbi.width = w;
    fbi.height = h;
    fbi.layers = 1;
    if (g_fn.createFramebuffer(g_device, &fbi, nullptr, &t.fb) != VK_SUCCESS) {
        g_fn.destroyImageView(g_device, t.view, nullptr);
        return VK_NULL_HANDLE;
    }
    g_dstTargets.emplace(image, t);
    return t.fb;
}

void write_source(VkDescriptorSet set, VkImageView view)
{
    VkDescriptorImageInfo ii{};
    ii.sampler = g_sampler;
    ii.imageView = view;
    ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    g_fn.updateDescSets(g_device, 1, &w, 0, nullptr);
}

} // namespace

extern "C" int wc3_grid_prepare(VkDevice device, PFN_vkGetDeviceProcAddr gdpa,
                                VkFormat format)
{
    if (!device || !gdpa || format == VK_FORMAT_UNDEFINED) return 0;
    if (g_failed && g_device == device && g_format == format) return 0;
    if (g_device == device && g_format == format && g_pipe != VK_NULL_HANDLE)
        return 1;

    /* A format or device change means the old set is unusable.  Every caller
     * prepares at guest swap-chain creation, where the presenter has the
     * device idle. */
    if (g_device) destroy_objects();
    std::memset(&g_fn, 0, sizeof g_fn);
    g_device = device;
    g_format = format;
    g_failed = false;

    if (!load_fns(device, gdpa) || !make_sampler() || !make_layouts() ||
        !make_render_pass() || !make_pipeline()) {
        PG_LOG("prepare: failed fmt=%d", (int)format);
        destroy_objects();
        g_failed = true;
        return 0;
    }
    PG_LOG("prepare: ready fmt=%d", (int)format);
    return 1;
}

extern "C" int wc3_grid_ready(VkFormat format)
{
    return !g_failed && g_device && g_pipe != VK_NULL_HANDLE &&
           g_format == format;
}

extern "C" int wc3_grid_apply(VkCommandBuffer cmd, VkImage srcImage,
                              VkImageLayout srcLayout, uint32_t srcW,
                              uint32_t srcH, VkFormat srcFormat,
                              VkImage dstImage, VkImageLayout dstLayout,
                              uint32_t dstW, uint32_t dstH, uint32_t slotKey,
                              int phase, int alpha,
                              VkImageLayout *srcEndLayout)
{
    if (srcEndLayout) *srcEndLayout = srcLayout;

    /* Refuse before recording anything: the caller then runs its blit and the
     * frame is still exact. */
    if (!cmd || !srcImage || !dstImage || !srcW || !srcH || !dstW || !dstH)
        return 0;
    if (!wc3_grid_ready(srcFormat) || !g_fn.cmdDraw) return 0;
    /* Only the exact 2x half target: 1:1 has no mask and a fractional ratio
     * would need the blit's filter. */
    if (srcW * 2u != dstW || srcH * 2u != dstH) return 0;
    if (alpha <= 0) return 0;
    if (alpha > 255) alpha = 255;
    phase %= 4;
    if (phase < 0) phase += 4;

    const uint32_t slot = slotKey % kSlots;
    VkDescriptorSet set = g_sets[slot];
    if (!set) return 0;

    VkImageView view = src_view(srcImage);
    if (!view) return 0;
    VkFramebuffer fb = dst_framebuffer(dstImage, dstW, dstH);
    if (!fb) return 0;
    if (dstLayout == VK_IMAGE_LAYOUT_UNDEFINED) return 0;

    /* Source: the presenter left it in TRANSFER_SRC (or already sampled) after
     * the guest present was waited on.  Make it visible to the fragment
     * shader. */
    VkImageMemoryBarrier toRead =
        barrier(srcImage, srcLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                srcLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                    ? VK_ACCESS_SHADER_READ_BIT
                    : VK_ACCESS_TRANSFER_READ_BIT,
                VK_ACCESS_SHADER_READ_BIT);
    g_fn.cmdPipelineBarrier(cmd,
                            srcLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                : VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                            nullptr, 0, nullptr, 1, &toRead);

    /* Destination: the presenter transitioned it to TRANSFER_DST for the blit
     * it is not going to record. */
    const VkAccessFlags dstOldAccess =
        dstLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
            ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
            : VK_ACCESS_TRANSFER_WRITE_BIT;
    VkImageMemoryBarrier toAtt =
        barrier(dstImage, dstLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                dstOldAccess, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    g_fn.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                            0, nullptr, 0, nullptr, 1, &toAtt);

    if (g_setView[slot] != view) {
        write_source(set, view);
        g_setView[slot] = view;
    }

    VkRenderPassBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = g_rp;
    bi.framebuffer = fb;
    bi.renderArea.offset = {0, 0};
    bi.renderArea.extent = {dstW, dstH};
    g_fn.cmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0.0f, 0.0f, (float)dstW, (float)dstH, 0.0f, 1.0f};
    VkRect2D sc{};
    sc.extent = {dstW, dstH};
    g_fn.cmdSetViewport(cmd, 0, 1, &vp);
    g_fn.cmdSetScissor(cmd, 0, 1, &sc);
    g_fn.cmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe);
    g_fn.cmdBindDescSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pl, 0, 1,
                         &set, 0, nullptr);
    GridPush push{};
    push.dstPerSrc = 2.0f;
    push.alpha = alpha;
    push.phase = phase;
    g_fn.cmdPushConstants(cmd, g_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                          sizeof push, &push);
    g_fn.cmdDraw(cmd, 3, 1, 0, 0);
    g_fn.cmdEndRenderPass(cmd);

    if (srcEndLayout) *srcEndLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return 1;
}

extern "C" void wc3_grid_flush_sources(void)
{
    if (!g_device) {
        g_srcViews.clear();
        return;
    }
    for (auto &e : g_srcViews) {
        if (e.second.view && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, e.second.view, nullptr);
    }
    g_srcViews.clear();
    /* The sets may still name a view that no longer exists; force the next
     * apply to rewrite them even if a recycled handle compares equal. */
    for (uint32_t i = 0; i < kSlots; ++i) g_setView[i] = VK_NULL_HANDLE;
}

extern "C" void wc3_grid_flush_screen_targets(void)
{
    if (!g_device) {
        g_dstTargets.clear();
        return;
    }
    for (auto &e : g_dstTargets) {
        if (e.second.fb && g_fn.destroyFramebuffer)
            g_fn.destroyFramebuffer(g_device, e.second.fb, nullptr);
        if (e.second.view && g_fn.destroyImageView)
            g_fn.destroyImageView(g_device, e.second.view, nullptr);
    }
    g_dstTargets.clear();
}

extern "C" void wc3_grid_shutdown(VkDevice device)
{
    if (!device) return;
    if (g_device == device) {
        destroy_objects();
        g_device = VK_NULL_HANDLE;
        g_format = VK_FORMAT_UNDEFINED;
        g_failed = false;
    } else {
        g_srcViews.clear();
        g_dstTargets.clear();
    }
}

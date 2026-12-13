/* Debug-only name/feature/surface logging helpers for dxvk_trace.cpp.
 * Moved verbatim out of the anonymous namespace to keep the tracer under
 * R4; include it where the block used to sit, inside that namespace. */
#ifndef WC3_GFX_ANDROID_DXVK_TRACE_HELPERS_H
#define WC3_GFX_ANDROID_DXVK_TRACE_HELPERS_H

/* The include site sits inside `#if WC3_DEBUG && WC3_DEBUG_DXVK_DEBUG`, but
 * the release-hygiene scan reads this file on its own: a header reachable only
 * through a guarded #include still has to prove its own guard, and
 * trace_log() prints unconditionally.  Keeping the guard here also means a
 * future unguarded include loses the calls at compile time instead of
 * printing every Vulkan entry in a product build. */
#if WC3_DEBUG && WC3_DEBUG_DXVK_DEBUG

void trace_log(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    __android_log_print(ANDROID_LOG_INFO, "DXVK_DEBUG", "%s", buf);
    fprintf(stderr, "[DXVK_DEBUG] %s\n", buf);
    fflush(stderr);
}

/* ------------------------------------------------------------- strings -- */

const char *result_name(VkResult r)
{
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_EVENT_SET: return "VK_EVENT_SET";
    case VK_EVENT_RESET: return "VK_EVENT_RESET";
    case VK_INCOMPLETE: return "VK_INCOMPLETE";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
    case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
        return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR:
        return "VK_ERROR_INCOMPATIBLE_DISPLAY_KHR";
    case VK_ERROR_VALIDATION_FAILED_EXT:
        return "VK_ERROR_VALIDATION_FAILED_EXT";
    case VK_ERROR_INVALID_SHADER_NV: return "VK_ERROR_INVALID_SHADER_NV";
    default: return "VK_RESULT_OTHER";
    }
}

const char *device_type_name(VkPhysicalDeviceType type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:
        return "OTHER";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return "INTEGRATED_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return "DISCRETE_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return "VIRTUAL_GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return "CPU";
    default:
        return "UNKNOWN";
    }
}

const char *format_name(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_UNDEFINED: return "UNDEFINED";
    case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
    case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return "A8B8G8R8_UNORM_PACK32";
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return "A8B8G8R8_SRGB_PACK32";
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return "A2B10G10R10_UNORM_PACK32";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
    case VK_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
    case VK_FORMAT_R5G6B5_UNORM_PACK16: return "R5G6B5_UNORM_PACK16";
    case VK_FORMAT_D16_UNORM: return "D16_UNORM";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "D24_UNORM_S8_UINT";
    case VK_FORMAT_D32_SFLOAT: return "D32_SFLOAT";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32_SFLOAT_S8_UINT";
    default: return "FORMAT_OTHER";
    }
}

const char *present_mode_name(VkPresentModeKHR mode)
{
    switch (mode) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX";
    case VK_PRESENT_MODE_FIFO_KHR: return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
    case VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR:
        return "SHARED_DEMAND_REFRESH";
    case VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR:
        return "SHARED_CONTINUOUS_REFRESH";
    default: return "PRESENT_MODE_OTHER";
    }
}

const char *color_space_name(VkColorSpaceKHR space)
{
    switch (space) {
    case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return "SRGB_NONLINEAR";
    case VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT:
        return "DISPLAY_P3_NONLINEAR";
    case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
        return "EXTENDED_SRGB_LINEAR";
    case VK_COLOR_SPACE_DISPLAY_P3_LINEAR_EXT: return "DISPLAY_P3_LINEAR";
    case VK_COLOR_SPACE_DCI_P3_NONLINEAR_EXT: return "DCI_P3_NONLINEAR";
    case VK_COLOR_SPACE_BT709_LINEAR_EXT: return "BT709_LINEAR";
    case VK_COLOR_SPACE_BT709_NONLINEAR_EXT: return "BT709_NONLINEAR";
    case VK_COLOR_SPACE_BT2020_LINEAR_EXT: return "BT2020_LINEAR";
    case VK_COLOR_SPACE_HDR10_ST2084_EXT: return "HDR10_ST2084";
    case VK_COLOR_SPACE_HDR10_HLG_EXT: return "HDR10_HLG";
    case VK_COLOR_SPACE_ADOBERGB_LINEAR_EXT: return "ADOBERGB_LINEAR";
    case VK_COLOR_SPACE_ADOBERGB_NONLINEAR_EXT: return "ADOBERGB_NONLINEAR";
    case VK_COLOR_SPACE_PASS_THROUGH_EXT: return "PASS_THROUGH";
    case VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT:
        return "EXTENDED_SRGB_NONLINEAR";
    default: return "COLOR_SPACE_OTHER";
    }
}

const char *layout_name(VkImageLayout layout)
{
    switch (layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED: return "UNDEFINED";
    case VK_IMAGE_LAYOUT_GENERAL: return "GENERAL";
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return "COLOR_ATTACHMENT_OPTIMAL";
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return "DEPTH_STENCIL_ATTACHMENT_OPTIMAL";
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        return "DEPTH_STENCIL_READ_ONLY_OPTIMAL";
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return "SHADER_READ_ONLY_OPTIMAL";
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return "TRANSFER_SRC_OPTIMAL";
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return "TRANSFER_DST_OPTIMAL";
    case VK_IMAGE_LAYOUT_PREINITIALIZED: return "PREINITIALIZED";
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return "PRESENT_SRC_KHR";
    case VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR: return "SHARED_PRESENT_KHR";
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        return "DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL";
    case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
        return "DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL";
    case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL_KHR:
        return "ATTACHMENT_OPTIMAL";
    case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL_KHR: return "READ_ONLY_OPTIMAL";
    default: return "LAYOUT_OTHER";
    }
}

const char *load_op_name(VkAttachmentLoadOp op)
{
    switch (op) {
    case VK_ATTACHMENT_LOAD_OP_LOAD: return "LOAD";
    case VK_ATTACHMENT_LOAD_OP_CLEAR: return "CLEAR";
    case VK_ATTACHMENT_LOAD_OP_DONT_CARE: return "DONT_CARE";
    case VK_ATTACHMENT_LOAD_OP_NONE_EXT: return "NONE";
    default: return "LOAD_OP_OTHER";
    }
}

const char *store_op_name(VkAttachmentStoreOp op)
{
    switch (op) {
    case VK_ATTACHMENT_STORE_OP_STORE: return "STORE";
    case VK_ATTACHMENT_STORE_OP_DONT_CARE: return "DONT_CARE";
    case VK_ATTACHMENT_STORE_OP_NONE_EXT: return "NONE";
    default: return "STORE_OP_OTHER";
    }
}

const char *sharing_mode_name(VkSharingMode mode)
{
    switch (mode) {
    case VK_SHARING_MODE_EXCLUSIVE: return "EXCLUSIVE";
    case VK_SHARING_MODE_CONCURRENT: return "CONCURRENT";
    default: return "SHARING_OTHER";
    }
}

void append_flag(char *buf, size_t cap, const char *flag)
{
    size_t len = strlen(buf);

    if (len >= cap - 1)
        return;
    if (len) {
        buf[len++] = '|';
        buf[len] = 0;
    }
    snprintf(buf + len, cap - len, "%s", flag);
}

void usage_string(VkImageUsageFlags usage, char *buf, size_t cap)
{
    buf[0] = 0;
    if (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
        append_flag(buf, cap, "TRANSFER_SRC");
    if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)
        append_flag(buf, cap, "TRANSFER_DST");
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT)
        append_flag(buf, cap, "SAMPLED");
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT)
        append_flag(buf, cap, "STORAGE");
    if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        append_flag(buf, cap, "COLOR_ATTACHMENT");
    if (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
        append_flag(buf, cap, "DEPTH_STENCIL_ATTACHMENT");
    if (usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
        append_flag(buf, cap, "TRANSIENT_ATTACHMENT");
    if (usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
        append_flag(buf, cap, "INPUT_ATTACHMENT");
    if (!buf[0])
        snprintf(buf, cap, "0");
}

void queue_flags_string(VkQueueFlags flags, char *buf, size_t cap)
{
    buf[0] = 0;
    if (flags & VK_QUEUE_GRAPHICS_BIT)
        append_flag(buf, cap, "GRAPHICS");
    if (flags & VK_QUEUE_COMPUTE_BIT)
        append_flag(buf, cap, "COMPUTE");
    if (flags & VK_QUEUE_TRANSFER_BIT)
        append_flag(buf, cap, "TRANSFER");
    if (flags & VK_QUEUE_SPARSE_BINDING_BIT)
        append_flag(buf, cap, "SPARSE");
    if (flags & VK_QUEUE_PROTECTED_BIT)
        append_flag(buf, cap, "PROTECTED");
    if (!buf[0])
        snprintf(buf, cap, "0");
}

void composite_alpha_string(VkCompositeAlphaFlagsKHR alpha, char *buf,
                            size_t cap)
{
    buf[0] = 0;
    if (alpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        append_flag(buf, cap, "OPAQUE");
    if (alpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
        append_flag(buf, cap, "PRE_MULTIPLIED");
    if (alpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR)
        append_flag(buf, cap, "POST_MULTIPLIED");
    if (alpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
        append_flag(buf, cap, "INHERIT");
    if (!buf[0])
        snprintf(buf, cap, "0");
}

void transform_string(VkSurfaceTransformFlagsKHR transform, char *buf,
                      size_t cap)
{
    buf[0] = 0;
    if (transform & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
        append_flag(buf, cap, "IDENTITY");
    if (transform & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR)
        append_flag(buf, cap, "ROTATE_90");
    if (transform & VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR)
        append_flag(buf, cap, "ROTATE_180");
    if (transform & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)
        append_flag(buf, cap, "ROTATE_270");
    if (transform & VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR)
        append_flag(buf, cap, "H_MIRROR");
    if (transform & VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR)
        append_flag(buf, cap, "H_MIRROR_90");
    if (transform & VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR)
        append_flag(buf, cap, "H_MIRROR_180");
    if (transform & VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR)
        append_flag(buf, cap, "H_MIRROR_270");
    if (!buf[0])
        snprintf(buf, cap, "0");
}

/* -------------------------------------------------------------- state ---- */

std::atomic<uint64_t> g_present_count{0};
std::atomic<uint64_t> g_acquire_count{0};
std::atomic<uint64_t> g_submit_count{0};
std::atomic<uint64_t> g_draw_count{0};
std::atomic<uint64_t> g_clear_count{0};
std::atomic<uint64_t> g_pass_count{0};
std::atomic<uint32_t> g_current_image{0xFFFFFFFFu};
std::atomic<uint32_t> g_suboptimal_log_count{0};

std::atomic<uint32_t> g_draw_log_budget{8};
std::atomic<uint32_t> g_pass_log_budget{16};
std::atomic<uint32_t> g_clear_log_budget{8};
std::atomic<uint32_t> g_barrier_log_budget{8};

std::atomic<bool> g_instance_extensions_logged{false};
std::atomic<bool> g_instance_layers_logged{false};

std::mutex g_state_mutex;
VkInstance g_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_physical_device = VK_NULL_HANDLE;
VkDevice g_device = VK_NULL_HANDLE;
VkSurfaceKHR g_surface = VK_NULL_HANDLE;
VkSwapchainKHR g_swapchain = VK_NULL_HANDLE;
VkFormat g_swapchain_format = VK_FORMAT_UNDEFINED;
VkColorSpaceKHR g_swapchain_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
VkExtent2D g_swapchain_extent = {0, 0};
VkPresentModeKHR g_swapchain_present_mode = VK_PRESENT_MODE_FIFO_KHR;
uint32_t g_swapchain_min_images = 0;
uint32_t g_swapchain_image_total = 0;
VkImage g_swapchain_images[8] = {};

struct ViewRecord {
    VkImageView view;
    VkImage image;
    VkFormat format;
};
ViewRecord g_views[16] = {};

struct FramebufferRecord {
    VkFramebuffer framebuffer;
    bool has_swapchain;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t attachments;
};
FramebufferRecord g_framebuffers[16] = {};

VkPhysicalDevice g_props_logged[4] = {};
VkPhysicalDevice g_features_logged[4] = {};
VkPhysicalDevice g_queue_logged[4] = {};
VkPhysicalDevice g_memory_logged[4] = {};
VkPhysicalDevice g_ext_logged[4] = {};

struct SupportedCoreRecord {
    VkPhysicalDevice device;
    VkPhysicalDeviceFeatures features;
};
SupportedCoreRecord g_supported_core[4] = {};

PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;

char g_version[16] = "?";

bool mark_device(VkPhysicalDevice device, VkPhysicalDevice *slots,
                 size_t slot_count)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    size_t i;

    for (i = 0; i < slot_count; ++i) {
        if (slots[i] == device)
            return false;
    }
    for (i = 0; i < slot_count; ++i) {
        if (slots[i] == VK_NULL_HANDLE) {
            slots[i] = device;
            return true;
        }
    }
    return false;
}

bool is_swapchain_image_locked(VkImage image)
{
    uint32_t i;

    if (!image)
        return false;
    for (i = 0; i < g_swapchain_image_total && i < 8; ++i) {
        if (g_swapchain_images[i] == image)
            return true;
    }
    return false;
}

bool view_is_swapchain_locked(VkImageView view)
{
    uint32_t i;

    if (!view)
        return false;
    for (i = 0; i < 16; ++i) {
        if (g_views[i].view == view)
            return true;
    }
    return false;
}

bool is_swapchain_image(VkImage image)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return is_swapchain_image_locked(image);
}

void remember_swapchain_locked(VkSwapchainKHR swapchain,
                               const VkSwapchainCreateInfoKHR *info)
{
    g_swapchain = swapchain;
    g_swapchain_format = info->imageFormat;
    g_swapchain_color_space = info->imageColorSpace;
    g_swapchain_extent = info->imageExtent;
    g_swapchain_present_mode = info->presentMode;
    g_swapchain_min_images = info->minImageCount;
    g_swapchain_image_total = 0;
    memset(g_swapchain_images, 0, sizeof g_swapchain_images);
    memset(g_views, 0, sizeof g_views);
    memset(g_framebuffers, 0, sizeof g_framebuffers);
}

bool take_budget(std::atomic<uint32_t> &budget)
{
    uint32_t old = budget.load(std::memory_order_relaxed);

    while (old) {
        if (budget.compare_exchange_weak(old, old - 1,
                                         std::memory_order_relaxed,
                                         std::memory_order_relaxed))
            return true;
    }
    return false;
}

bool trace_detail_frame()
{
    uint64_t present = g_present_count.load(std::memory_order_relaxed);
    return present < 5 || (present % 300) == 0;
}

/* ---------------------------------------------------------- features ----- */

void log_core_features(const char *prefix, const VkPhysicalDeviceFeatures &f)
{
    trace_log("%s core: geometry=%u tess=%u dualSrc=%u depthClamp=%u "
              "fillNonSolid=%u fragmentStoresAtomics=%u fullDrawIndex=%u "
              "imageCubeArray=%u independentBlend=%u multiDrawIndirect=%u "
              "multiViewport=%u occlusionQueryPrecise=%u robustBuffer=%u "
              "sampleRateShading=%u samplerAnisotropy=%u shaderClip=%u "
              "shaderCull=%u shaderImageGatherExtended=%u shaderInt16=%u "
              "shaderInt64=%u sampledImageArrayDynamic=%u textureCompressionBC=%u",
              prefix, f.geometryShader, f.tessellationShader, f.dualSrcBlend,
              f.depthClamp, f.fillModeNonSolid, f.fragmentStoresAndAtomics,
              f.fullDrawIndexUint32, f.imageCubeArray, f.independentBlend,
              f.multiDrawIndirect, f.multiViewport, f.occlusionQueryPrecise,
              f.robustBufferAccess, f.sampleRateShading, f.samplerAnisotropy,
              f.shaderClipDistance, f.shaderCullDistance,
              f.shaderImageGatherExtended, f.shaderInt16, f.shaderInt64,
              f.shaderSampledImageArrayDynamicIndexing,
              f.textureCompressionBC);
}

void store_supported_core(VkPhysicalDevice device,
                          const VkPhysicalDeviceFeatures &features)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);

    for (auto &entry : g_supported_core) {
        if (entry.device == device) {
            entry.features = features;
            return;
        }
    }
    for (auto &entry : g_supported_core) {
        if (entry.device == VK_NULL_HANDLE) {
            entry.device = device;
            entry.features = features;
            return;
        }
    }
}

void log_unsupported_core_features(VkPhysicalDevice device,
                                   const VkPhysicalDeviceFeatures &requested)
{
    VkPhysicalDeviceFeatures supported = {};
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        for (const auto &entry : g_supported_core) {
            if (entry.device == device) {
                supported = entry.features;
                known = true;
                break;
            }
        }
    }

    if (!known) {
        trace_log("  requested core feature diff unavailable: "
                  "vkGetPhysicalDeviceFeatures was not observed");
        return;
    }

#define WC3_CHECK_CORE_FEATURE(name) \
    if (requested.name && !supported.name) \
        trace_log("  requested core feature unsupported: " #name)
    WC3_CHECK_CORE_FEATURE(robustBufferAccess);
    WC3_CHECK_CORE_FEATURE(geometryShader);
    WC3_CHECK_CORE_FEATURE(vertexPipelineStoresAndAtomics);
    WC3_CHECK_CORE_FEATURE(shaderStorageImageWriteWithoutFormat);
    WC3_CHECK_CORE_FEATURE(imageCubeArray);
    WC3_CHECK_CORE_FEATURE(depthClamp);
    WC3_CHECK_CORE_FEATURE(depthBiasClamp);
    WC3_CHECK_CORE_FEATURE(fillModeNonSolid);
    WC3_CHECK_CORE_FEATURE(pipelineStatisticsQuery);
    WC3_CHECK_CORE_FEATURE(sampleRateShading);
    WC3_CHECK_CORE_FEATURE(samplerAnisotropy);
    WC3_CHECK_CORE_FEATURE(shaderClipDistance);
    WC3_CHECK_CORE_FEATURE(shaderCullDistance);
    WC3_CHECK_CORE_FEATURE(textureCompressionBC);
    WC3_CHECK_CORE_FEATURE(occlusionQueryPrecise);
    WC3_CHECK_CORE_FEATURE(multiViewport);
    WC3_CHECK_CORE_FEATURE(independentBlend);
    WC3_CHECK_CORE_FEATURE(fullDrawIndexUint32);
    WC3_CHECK_CORE_FEATURE(depthBounds);
    WC3_CHECK_CORE_FEATURE(shaderStorageImageExtendedFormats);
    WC3_CHECK_CORE_FEATURE(shaderStorageImageReadWithoutFormat);
    WC3_CHECK_CORE_FEATURE(fragmentStoresAndAtomics);
    WC3_CHECK_CORE_FEATURE(shaderImageGatherExtended);
    WC3_CHECK_CORE_FEATURE(shaderUniformBufferArrayDynamicIndexing);
    WC3_CHECK_CORE_FEATURE(shaderSampledImageArrayDynamicIndexing);
    WC3_CHECK_CORE_FEATURE(shaderStorageBufferArrayDynamicIndexing);
    WC3_CHECK_CORE_FEATURE(shaderStorageImageArrayDynamicIndexing);
#undef WC3_CHECK_CORE_FEATURE
}

void log_vulkan11_features(const VkPhysicalDeviceVulkan11Features &f)
{
    trace_log("Vk11: storageBuffer16=%u uniformStorageBuffer16=%u "
              "storagePush16=%u storageInputOutput16=%u multiview=%u "
              "multiviewGeometry=%u multiviewTessellation=%u "
              "variablePointersStorage=%u variablePointers=%u "
              "shaderDrawParameters=%u",
              f.storageBuffer16BitAccess,
              f.uniformAndStorageBuffer16BitAccess,
              f.storagePushConstant16, f.storageInputOutput16, f.multiview,
              f.multiviewGeometryShader, f.multiviewTessellationShader,
              f.variablePointersStorageBuffer, f.variablePointers,
              f.shaderDrawParameters);
}

void log_vulkan12_features(const VkPhysicalDeviceVulkan12Features &f)
{
    trace_log("Vk12a: samplerMirrorClamp=%u drawIndirectCount=%u "
              "storageBuffer8=%u uniformStorageBuffer8=%u storagePush8=%u "
              "shaderBufferInt64Atomics=%u shaderSharedInt64Atomics=%u "
              "shaderFloat16=%u shaderInt8=%u descriptorIndexing=%u "
              "runtimeDescriptorArray=%u samplerFilterMinmax=%u "
              "scalarBlockLayout=%u imagelessFramebuffer=%u "
              "uniformBufferStandardLayout=%u separateDepthStencilLayouts=%u "
              "hostQueryReset=%u timelineSemaphore=%u bufferDeviceAddress=%u",
              f.samplerMirrorClampToEdge, f.drawIndirectCount,
              f.storageBuffer8BitAccess,
              f.uniformAndStorageBuffer8BitAccess, f.storagePushConstant8,
              f.shaderBufferInt64Atomics, f.shaderSharedInt64Atomics,
              f.shaderFloat16, f.shaderInt8, f.descriptorIndexing,
              f.runtimeDescriptorArray, f.samplerFilterMinmax,
              f.scalarBlockLayout, f.imagelessFramebuffer,
              f.uniformBufferStandardLayout, f.separateDepthStencilLayouts,
              f.hostQueryReset, f.timelineSemaphore, f.bufferDeviceAddress);
    trace_log("Vk12b: descriptorBindingUniformBufferUpdateAfterBind=%u "
              "descriptorBindingSampledImageUpdateAfterBind=%u "
              "descriptorBindingStorageImageUpdateAfterBind=%u "
              "descriptorBindingStorageBufferUpdateAfterBind=%u "
              "descriptorBindingUpdateUnusedWhilePending=%u "
              "descriptorBindingPartiallyBound=%u "
              "descriptorBindingVariableDescriptorCount=%u "
              "vulkanMemoryModel=%u vulkanMemoryModelDeviceScope=%u "
              "shaderOutputViewportIndex=%u shaderOutputLayer=%u",
              f.descriptorBindingUniformBufferUpdateAfterBind,
              f.descriptorBindingSampledImageUpdateAfterBind,
              f.descriptorBindingStorageImageUpdateAfterBind,
              f.descriptorBindingStorageBufferUpdateAfterBind,
              f.descriptorBindingUpdateUnusedWhilePending,
              f.descriptorBindingPartiallyBound,
              f.descriptorBindingVariableDescriptorCount,
              f.vulkanMemoryModel, f.vulkanMemoryModelDeviceScope,
              f.shaderOutputViewportIndex, f.shaderOutputLayer);
}

void log_vulkan13_features(const VkPhysicalDeviceVulkan13Features &f)
{
    trace_log("Vk13: robustImageAccess=%u inlineUniformBlock=%u "
              "descriptorBindingInlineUniformBlockUpdateAfterBind=%u "
              "pipelineCreationCacheControl=%u privateData=%u "
              "shaderDemoteToHelper=%u shaderTerminateInvocation=%u "
              "subgroupSizeControl=%u computeFullSubgroups=%u "
              "synchronization2=%u textureCompressionASTC_HDR=%u "
              "shaderZeroInitializeWorkgroupMemory=%u dynamicRendering=%u "
              "shaderIntegerDotProduct=%u maintenance4=%u",
              f.robustImageAccess, f.inlineUniformBlock,
              f.descriptorBindingInlineUniformBlockUpdateAfterBind,
              f.pipelineCreationCacheControl, f.privateData,
              f.shaderDemoteToHelperInvocation, f.shaderTerminateInvocation,
              f.subgroupSizeControl, f.computeFullSubgroups,
              f.synchronization2, f.textureCompressionASTC_HDR,
              f.shaderZeroInitializeWorkgroupMemory, f.dynamicRendering,
              f.shaderIntegerDotProduct, f.maintenance4);
}

void log_descriptor_indexing_features(
    const VkPhysicalDeviceDescriptorIndexingFeatures &f)
{
    trace_log("descriptorIndexing: shaderInputAttachmentArrayDynamic=%u "
              "shaderUniformTexelBufferArrayDynamic=%u "
              "shaderStorageTexelBufferArrayDynamic=%u "
              "shaderUniformBufferArrayNonUniform=%u "
              "shaderSampledImageArrayNonUniform=%u "
              "shaderStorageBufferArrayNonUniform=%u "
              "shaderStorageImageArrayNonUniform=%u "
              "shaderInputAttachmentArrayNonUniform=%u "
              "shaderUniformTexelBufferArrayNonUniform=%u "
              "shaderStorageTexelBufferArrayNonUniform=%u "
              "bindingUniformBufferUpdateAfterBind=%u "
              "bindingSampledImageUpdateAfterBind=%u "
              "bindingStorageImageUpdateAfterBind=%u "
              "bindingStorageBufferUpdateAfterBind=%u "
              "bindingUniformTexelBufferUpdateAfterBind=%u "
              "bindingStorageTexelBufferUpdateAfterBind=%u "
              "bindingUpdateUnusedWhilePending=%u "
              "bindingPartiallyBound=%u bindingVariableDescriptorCount=%u "
              "runtimeDescriptorArray=%u",
              f.shaderInputAttachmentArrayDynamicIndexing,
              f.shaderUniformTexelBufferArrayDynamicIndexing,
              f.shaderStorageTexelBufferArrayDynamicIndexing,
              f.shaderUniformBufferArrayNonUniformIndexing,
              f.shaderSampledImageArrayNonUniformIndexing,
              f.shaderStorageBufferArrayNonUniformIndexing,
              f.shaderStorageImageArrayNonUniformIndexing,
              f.shaderInputAttachmentArrayNonUniformIndexing,
              f.shaderUniformTexelBufferArrayNonUniformIndexing,
              f.shaderStorageTexelBufferArrayNonUniformIndexing,
              f.descriptorBindingUniformBufferUpdateAfterBind,
              f.descriptorBindingSampledImageUpdateAfterBind,
              f.descriptorBindingStorageImageUpdateAfterBind,
              f.descriptorBindingStorageBufferUpdateAfterBind,
              f.descriptorBindingUniformTexelBufferUpdateAfterBind,
              f.descriptorBindingStorageTexelBufferUpdateAfterBind,
              f.descriptorBindingUpdateUnusedWhilePending,
              f.descriptorBindingPartiallyBound,
              f.descriptorBindingVariableDescriptorCount,
              f.runtimeDescriptorArray);
}

void log_feature_chain(const char *prefix, const void *pNext)
{
    const VkBaseInStructure *base =
        reinterpret_cast<const VkBaseInStructure *>(pNext);

    while (base) {
        switch (base->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
            log_vulkan11_features(*reinterpret_cast<
                const VkPhysicalDeviceVulkan11Features *>(base));
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            log_vulkan12_features(*reinterpret_cast<
                const VkPhysicalDeviceVulkan12Features *>(base));
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            log_vulkan13_features(*reinterpret_cast<
                const VkPhysicalDeviceVulkan13Features *>(base));
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES:
            log_descriptor_indexing_features(*reinterpret_cast<
                const VkPhysicalDeviceDescriptorIndexingFeatures *>(base));
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceTimelineSemaphoreFeatures *>(base);
            trace_log("%s timelineSemaphore=%u", prefix, f->timelineSemaphore);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceBufferDeviceAddressFeatures *>(base);
            trace_log("%s bufferDeviceAddress=%u captureReplay=%u "
                      "multiDevice=%u", prefix, f->bufferDeviceAddress,
                      f->bufferDeviceAddressCaptureReplay,
                      f->bufferDeviceAddressMultiDevice);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceDynamicRenderingFeatures *>(base);
            trace_log("%s dynamicRendering=%u", prefix, f->dynamicRendering);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceSynchronization2Features *>(base);
            trace_log("%s synchronization2=%u", prefix, f->synchronization2);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceMaintenance5FeaturesKHR *>(base);
            trace_log("%s maintenance5=%u", prefix, f->maintenance5);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceMaintenance6FeaturesKHR *>(base);
            trace_log("%s maintenance6=%u", prefix, f->maintenance6);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceRobustness2FeaturesEXT *>(base);
            trace_log("%s robustBufferAccess2=%u robustImageAccess2=%u "
                      "nullDescriptor=%u", prefix, f->robustBufferAccess2,
                      f->robustImageAccess2, f->nullDescriptor);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDeviceDepthClipEnableFeaturesEXT *>(base);
            trace_log("%s depthClipEnable=%u", prefix, f->depthClipEnable);
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
            const auto *f = reinterpret_cast<
                const VkPhysicalDevice8BitStorageFeatures *>(base);
            trace_log("%s storageBuffer8BitAccess=%u "
                      "uniformAndStorageBuffer8BitAccess=%u "
                      "storagePushConstant8=%u", prefix,
                      f->storageBuffer8BitAccess,
                      f->uniformAndStorageBuffer8BitAccess,
                      f->storagePushConstant8);
            break;
        }
        default:
            break;
        }
        base = base->pNext;
    }
}

/* ---------------------------------------------------------- extension ---- */

void log_extension_list(const char *kind, uint32_t count,
                        const VkExtensionProperties *props)
{
    uint32_t i;
    uint32_t limit = count > 256 ? 256 : count;

    trace_log("%s extension count=%u%s", kind, count,
              count > limit ? " (showing first 256)" : "");
    for (i = 0; i < limit; ++i) {
        trace_log("  %s extension[%u] %s spec=%u", kind, i,
                  props[i].extensionName, props[i].specVersion);
    }
}

bool has_extension(uint32_t count, const VkExtensionProperties *props,
                   const char *name)
{
    uint32_t i;

    for (i = 0; i < count; ++i) {
        if (strcmp(props[i].extensionName, name) == 0)
            return true;
    }
    return false;
}

void log_missing_instance_extensions(const VkInstanceCreateInfo *info)
{
    PFN_vkEnumerateInstanceExtensionProperties enumerate;
    std::vector<VkExtensionProperties> props;
    uint32_t count = 0;
    uint32_t i;
    VkResult r;

    if (!info || !info->enabledExtensionCount || !g_real_gipa)
        return;

    enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        g_real_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    if (!enumerate)
        return;

    r = enumerate(nullptr, &count, nullptr);
    if (r != VK_SUCCESS || !count)
        return;
    props.resize(count);
    r = enumerate(nullptr, &count, props.data());
    if (r != VK_SUCCESS && r != VK_INCOMPLETE)
        return;
    props.resize(count);

    for (i = 0; i < info->enabledExtensionCount; ++i) {
        if (!has_extension(count, props.data(), info->ppEnabledExtensionNames[i]))
            trace_log("requested instance extension not advertised: %s",
                      info->ppEnabledExtensionNames[i]);
    }
}

void log_missing_device_extensions(VkPhysicalDevice device,
                                   const VkDeviceCreateInfo *info)
{
    PFN_vkEnumerateDeviceExtensionProperties enumerate;
    std::vector<VkExtensionProperties> props;
    uint32_t count = 0;
    uint32_t i;
    VkResult r;

    if (!info || !info->enabledExtensionCount || !g_real_gipa)
        return;

    enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        g_real_gipa(g_instance, "vkEnumerateDeviceExtensionProperties"));
    if (!enumerate)
        return;

    r = enumerate(device, nullptr, &count, nullptr);
    if (r != VK_SUCCESS || !count)
        return;
    props.resize(count);
    r = enumerate(device, nullptr, &count, props.data());
    if (r != VK_SUCCESS && r != VK_INCOMPLETE)
        return;
    props.resize(count);

    for (i = 0; i < info->enabledExtensionCount; ++i) {
        if (!has_extension(count, props.data(), info->ppEnabledExtensionNames[i]))
            trace_log("requested device extension not advertised: %s",
                      info->ppEnabledExtensionNames[i]);
    }
}

/* ------------------------------------------------------- surface caps ---- */

void log_surface_caps(const VkSurfaceCapabilitiesKHR &caps)
{
    char usage[256];
    char composite[128];
    char transforms[256];
    char current[64];

    usage_string(caps.supportedUsageFlags, usage, sizeof usage);
    composite_alpha_string(caps.supportedCompositeAlpha, composite,
                           sizeof composite);
    transform_string(caps.supportedTransforms, transforms, sizeof transforms);
    transform_string(1u << caps.currentTransform, current, sizeof current);

    trace_log("surface caps: minImages=%u maxImages=%u currentExtent=%ux%u "
              "minExtent=%ux%u maxExtent=%ux%u maxLayers=%u "
              "currentTransform=%s transforms=%s compositeAlpha=%s usage=%s",
              caps.minImageCount, caps.maxImageCount,
              caps.currentExtent.width, caps.currentExtent.height,
              caps.minImageExtent.width, caps.minImageExtent.height,
              caps.maxImageExtent.width, caps.maxImageExtent.height,
              caps.maxImageArrayLayers, current, transforms, composite,
              usage);
}

void log_surface_formats(uint32_t count, const VkSurfaceFormatKHR *formats)
{
    uint32_t i;

    trace_log("surface formats count=%u", count);
    for (i = 0; i < count; ++i) {
        trace_log("  surface format[%u] format=%d (%s) colorSpace=%d (%s)",
                  i, formats[i].format, format_name(formats[i].format),
                  formats[i].colorSpace,
                  color_space_name(formats[i].colorSpace));
    }
}

void log_present_modes(uint32_t count, const VkPresentModeKHR *modes)
{
    uint32_t i;

    trace_log("surface present modes count=%u", count);
    for (i = 0; i < count; ++i) {
        trace_log("  present mode[%u] %d (%s)", i, modes[i],
                  present_mode_name(modes[i]));
    }
}

void log_queue_families(uint32_t count, const VkQueueFamilyProperties *props)
{
    uint32_t i;

    trace_log("queue families count=%u", count);
    for (i = 0; i < count; ++i) {
        char flags[128];

        queue_flags_string(props[i].queueFlags, flags, sizeof flags);
        trace_log("  queue family[%u] count=%u flags=0x%x (%s) "
                  "timestampValidBits=%u granularity=%ux%ux%u", i,
                  props[i].queueCount, props[i].queueFlags, flags,
                  props[i].timestampValidBits,
                  props[i].minImageTransferGranularity.width,
                  props[i].minImageTransferGranularity.height,
                  props[i].minImageTransferGranularity.depth);
    }
}

void log_memory_properties(const VkPhysicalDeviceMemoryProperties &mem)
{
    uint32_t i;

    trace_log("memory heaps=%u types=%u", mem.memoryHeapCount,
              mem.memoryTypeCount);
    for (i = 0; i < mem.memoryHeapCount; ++i) {
        trace_log("  heap[%u] size=%llu flags=0x%x%s", i,
                  (unsigned long long)mem.memoryHeaps[i].size,
                  mem.memoryHeaps[i].flags,
                  (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                      ? " DEVICE_LOCAL" : "");
    }
    for (i = 0; i < mem.memoryTypeCount; ++i) {
        trace_log("  memoryType[%u] heap=%u flags=0x%x", i,
                  mem.memoryTypes[i].heapIndex,
                  mem.memoryTypes[i].propertyFlags);
    }
}

/* -------------------------------------------------------- property log --- */

void log_device_properties(VkPhysicalDevice device,
                           const VkPhysicalDeviceProperties &p)
{
    char name[256];
    size_t n = strnlen(p.deviceName, sizeof p.deviceName);

    if (n >= sizeof name)
        n = sizeof name - 1;
    memcpy(name, p.deviceName, n);
    name[n] = 0;

    trace_log("physical device %p: name='%s' type=%s api=%u.%u.%u "
              "driver=0x%08x vendor=0x%04x device=0x%04x", (void *)device,
              name, device_type_name(p.deviceType),
              VK_API_VERSION_MAJOR(p.apiVersion),
              VK_API_VERSION_MINOR(p.apiVersion),
              VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion,
              p.vendorID, p.deviceID);
    trace_log("limits: maxImageDimension2D=%u maxImageDimension3D=%u "
              "maxColorAttachments=%u maxFramebufferWidth=%u "
              "maxFramebufferHeight=%u maxViewportDimensions=%u,%u "
              "maxDescriptorSetSampledImages=%u maxMemoryAllocationCount=%u",
              p.limits.maxImageDimension2D, p.limits.maxImageDimension3D,
              p.limits.maxColorAttachments, p.limits.maxFramebufferWidth,
              p.limits.maxFramebufferHeight,
              p.limits.maxViewportDimensions[0],
              p.limits.maxViewportDimensions[1],
              p.limits.maxDescriptorSetSampledImages,
              p.limits.maxMemoryAllocationCount);
}


#endif /* WC3_DEBUG && WC3_DEBUG_DXVK_DEBUG */

#endif /* WC3_GFX_ANDROID_DXVK_TRACE_HELPERS_H */

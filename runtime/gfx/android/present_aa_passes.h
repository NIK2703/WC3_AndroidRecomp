/* Pass construction, descriptor writes and release helpers for
 * present_aa.cpp.  Moved verbatim out of the anonymous namespace to keep
 * that translation unit under R4; include it at the point the block used
 * to sit, inside the same anonymous namespace. */
#ifndef WC3_GFX_ANDROID_PRESENT_AA_PASSES_H
#define WC3_GFX_ANDROID_PRESENT_AA_PASSES_H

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


#endif /* WC3_GFX_ANDROID_PRESENT_AA_PASSES_H */

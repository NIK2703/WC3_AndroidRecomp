/* Direct-AA device objects for present_pass.cpp.  Moved verbatim out of
 * the anonymous namespace to keep that translation unit under R4; include
 * it where the block used to sit, inside the same anonymous namespace. */
#ifndef WC3_GFX_ANDROID_PRESENT_PASS_DIRECT_AA_H
#define WC3_GFX_ANDROID_PRESENT_PASS_DIRECT_AA_H

bool ensure_direct_aa_objects(uint32_t imageCount)
{
    if (!imageCount) return false;
    if (!g_dev.createCommandPool || !g_dev.createSemaphore ||
        !g_dev.queueSubmit || !g_dev.createFence || !g_dev.resetFences) {
        if (!load_device_fns()) return false;
    }

    if (!g_directPool) {
        VkCommandPoolCreateInfo poolInfo;
        std::memset(&poolInfo, 0, sizeof poolInfo);
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                         VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = g_queueFamily;
        if (g_dev.createCommandPool(g_device, &poolInfo, nullptr,
                                    &g_directPool) != VK_SUCCESS)
            return false;
    }

    if (!g_directCmd) {
        VkCommandBufferAllocateInfo allocInfo;
        std::memset(&allocInfo, 0, sizeof allocInfo);
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = g_directPool;
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        if (g_dev.allocateCommandBuffers(g_device, &allocInfo, &g_directCmd) !=
            VK_SUCCESS)
            return false;
    }

    if (!g_directFence) {
        VkFenceCreateInfo fenceInfo;
        std::memset(&fenceInfo, 0, sizeof fenceInfo);
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (g_dev.createFence(g_device, &fenceInfo, nullptr, &g_directFence) !=
            VK_SUCCESS)
            return false;
        g_directFencePending = false;
    }

    if (g_directImageDone.size() != imageCount) {
        /* The old chain may still have waits in flight.  This happens only on
         * a swap-chain rebuild, where one idle wait is cheaper than reasoning
         * about which old image index is still owned by the presentation
         * engine. */
        if (g_directFencePending) {
            if (g_dev.waitForFences(g_device, 1, &g_directFence, VK_TRUE,
                                    UINT64_MAX) != VK_SUCCESS)
                return false;
            g_directFencePending = false;
        }
        if (g_dev.deviceWaitIdle) g_dev.deviceWaitIdle(g_device);
        for (VkSemaphore semaphore : g_directImageDone) {
            if (semaphore)
                g_dev.destroySemaphore(g_device, semaphore, nullptr);
        }
        g_directImageDone.assign(imageCount, VK_NULL_HANDLE);
    }

    VkSemaphoreCreateInfo semInfo;
    std::memset(&semInfo, 0, sizeof semInfo);
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (VkSemaphore &semaphore : g_directImageDone) {
        if (!semaphore &&
            g_dev.createSemaphore(g_device, &semInfo, nullptr, &semaphore) !=
                VK_SUCCESS)
            return false;
    }
    return true;
}

VkResult direct_present_with_aa(VkQueue queue, const VkPresentInfoKHR *info,
                                PFN_vkQueuePresentKHR real)
{
    if (!wc3_aa_present_wanted() || !real || !info ||
        info->swapchainCount != 1 || !info->pSwapchains ||
        !info->pImageIndices || info->pSwapchains[0] != g_guestSwapchain ||
        info->waitSemaphoreCount > kMaxWaitSemaphores)
        return real(queue, info);

    const uint32_t imageIndex = info->pImageIndices[0];
    const VkImageUsageFlags transfer =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (imageIndex >= g_guestImages.size() || !g_guestImages[imageIndex] ||
        !g_guestExtent.width || !g_guestExtent.height ||
        g_guestFormat == VK_FORMAT_UNDEFINED ||
        (g_guestUsage & transfer) != transfer) {
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        static bool loggedUsage = false;
        if (!loggedUsage) {
            loggedUsage = true;
            PP_LOG("direct AA: skip usage=0x%x image=%u/%u extent=%ux%u fmt=%d",
                   (unsigned)g_guestUsage, imageIndex,
                   (unsigned)g_guestImages.size(), g_guestExtent.width,
                   g_guestExtent.height, (int)g_guestFormat);
        }
#endif
        return real(queue, info);
    }

    if (!ensure_direct_aa_objects((uint32_t)g_guestImages.size()))
        return real(queue, info);

    if (g_directFencePending) {
        if (g_dev.waitForFences(g_device, 1, &g_directFence, VK_TRUE,
                                UINT64_MAX) != VK_SUCCESS)
            return real(queue, info);
        g_directFencePending = false;
    }
    if (g_dev.resetFences(g_device, 1, &g_directFence) != VK_SUCCESS)
        return real(queue, info);
    if (g_dev.resetCommandBuffer(g_directCmd, 0) != VK_SUCCESS)
        return real(queue, info);

    VkCommandBufferBeginInfo begin;
    std::memset(&begin, 0, sizeof begin);
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (g_dev.beginCommandBuffer(g_directCmd, &begin) != VK_SUCCESS)
        return real(queue, info);

    /* The direct path has one fenced command buffer, so one key is enough and
     * it must not collide with the frame slots used by the screen path. */
    const int applied = wc3_aa_apply_present_inplace(
        g_directCmd, g_guestImages[imageIndex],
        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        g_guestExtent.width, g_guestExtent.height, g_guestFormat,
        (uint64_t)kFrames + 1);
    if (!applied) {
        g_dev.endCommandBuffer(g_directCmd);
        return real(queue, info);
    }
    if (g_dev.endCommandBuffer(g_directCmd) != VK_SUCCESS)
        return real(queue, info);

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    static bool loggedApplied = false;
    if (!loggedApplied) {
        loggedApplied = true;
        PP_LOG("direct AA: applied first image=%u %ux%u fmt=%d usage=0x%x",
               imageIndex, g_guestExtent.width, g_guestExtent.height,
               (int)g_guestFormat, (unsigned)g_guestUsage);
    }
#endif

    VkPipelineStageFlags waitStages[kMaxWaitSemaphores];
    for (uint32_t i = 0; i < info->waitSemaphoreCount; ++i)
        waitStages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    VkSubmitInfo submit;
    std::memset(&submit, 0, sizeof submit);
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = info->waitSemaphoreCount;
    submit.pWaitSemaphores = info->pWaitSemaphores;
    submit.pWaitDstStageMask = waitStages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g_directCmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &g_directImageDone[imageIndex];

    if (g_dev.queueSubmit(queue, 1, &submit, g_directFence) != VK_SUCCESS)
        return real(queue, info);
    g_directFencePending = true;

    VkPresentInfoKHR present = *info;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &g_directImageDone[imageIndex];
    const VkResult result = real(queue, &present);
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        /* The wait may not have been consumed.  Do not signal the same binary
         * semaphore again on a later frame. */
        if (g_dev.deviceWaitIdle) g_dev.deviceWaitIdle(g_device);
        if (g_dev.destroySemaphore && g_directImageDone[imageIndex]) {
            g_dev.destroySemaphore(g_device, g_directImageDone[imageIndex],
                                   nullptr);
            g_directImageDone[imageIndex] = VK_NULL_HANDLE;
        }
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL pp_vkQueuePresentKHR(VkQueue queue,
                                                   const VkPresentInfoKHR *info)
{
    PFN_vkQueuePresentKHR real = real_present();
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;

    /* A retired target must not be presented to: its producer is unpublished
     * and the next guest present goes back to the real window.  The reader is
     * still alive here (retire defers the delete to reap). */
    const bool readyNow = g_ready.load(std::memory_order_acquire) != 0;
    const bool targetNow = wc3_present_target_active() != 0;
    [[maybe_unused]] const bool sameSwapchain =
        info && info->swapchainCount == 1 && info->pSwapchains &&
        info->pImageIndices && info->pSwapchains[0] == g_guestSwapchain;
    const bool usable =
        readyNow && targetNow && info && info->swapchainCount == 1 &&
        info->pSwapchains && info->pImageIndices &&
        info->pSwapchains[0] == g_guestSwapchain &&
        info->waitSemaphoreCount <= kMaxWaitSemaphores;
    if (!usable) {
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
        /* A direct present means the pass did not touch the frame: DXVK is
         * presenting into the real window and its own blitter is scaling.
         * Print the first occurrence of each reason, not every frame. */
        int reason = 0;
        if (!readyNow) reason |= 1;
        if (!targetNow) reason |= 2;
        if (!info) reason |= 4;
        if (info && (info->swapchainCount != 1 || !info->pSwapchains ||
                     !info->pImageIndices || !sameSwapchain))
            reason |= 8;
        if (info && info->waitSemaphoreCount > kMaxWaitSemaphores) reason |= 16;
        static int lastReason = -1;
        if (reason != lastReason) {
            lastReason = reason;
            PP_LOG("direct present: reason=0x%x ready=%d target=%d info=%p "
                   "scCount=%u scMatch=%d waits=%u",
                   reason, readyNow, targetNow, (const void *)info,
                   info ? info->swapchainCount : 0u, sameSwapchain,
                   info ? info->waitSemaphoreCount : 0u);
        }
#endif
        /* The native path bypasses the scaling presenter, but it still hands
         * the finished WSI image to vkQueuePresentKHR.  Filter that image here
         * via a small pre-present submission; without this, FXAA/SMAA silently
         * disappears whenever guest extent == surface extent. */
        return direct_present_with_aa(queue, info, real);
    }

    uint32_t guestW = 0;
    uint32_t guestH = 0;
    if (!wc3_present_target_extent(&guestW, &guestH)) return real(queue, info);

    const Wc3Platform *platform = platform_or_null();
    uintptr_t window = 0;
    if (surface_acquire(platform, &window) != 0 || !window) {
        PP_LOG("direct present: no real window");
        return real(queue, info);
    }

    ANativeWindow *native = reinterpret_cast<ANativeWindow *>(window);
    /* The surface extent comes from the mode layer, not from the live window.
     * Once our screen swap chain exists, ANativeWindow_getWidth/Height can
     * report the swap chain's buffer extent (guest size on the compositor
     * path).  Reading that here would make exact half undetectable and send
     * the grid frame down the copy path. */
    uint32_t surfaceW = 0;
    uint32_t surfaceH = 0;
    const int surfaceFromMode =
        wc3_present_target_surface_extent(&surfaceW, &surfaceH);
    if (!surfaceFromMode || !surfaceW || !surfaceH) {
        surfaceW = (uint32_t)ANativeWindow_getWidth(native);
        surfaceH = (uint32_t)ANativeWindow_getHeight(native);
    }
    if (!surfaceW || !surfaceH) {
        /* No usable window geometry: fall back to the guest extent, which
         * yields the pure copy path. */
        surfaceW = guestW;
        surfaceH = guestH;
    }

    const int halfGrid = wc3_present_target_half_grid();
    /* The mode layer owns the plan (K-1): one publication, one generation, one
     * answer for every reader.  Re-deriving it here from two extent atomics and
     * the half flag was a second source of truth.  Only a pass that runs before
     * the first ensure() falls back to the local arithmetic. */
    PresentScalePlan plan;
    const int havePlan = wc3_present_target_plan(&plan);
    if (!havePlan)
        plan = present_scale_plan(guestW, guestH, surfaceW, surfaceH, halfGrid);
    if (plan.guest_w && plan.guest_h) {
        /* The plan describes the frame the game is producing; the extent atomics
         * can lag a mode change by one ensure(). */
        guestW = plan.guest_w;
        guestH = plan.guest_h;
    }

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    /* State-change trace for the scaling decision.  Printed once when any
     * input changes, then every 240 frames so a long run still proves which
     * path is active.  The individual fields are the full answer to "why is
     * this frame not 2x nearest?". */
    {
        static uint32_t lastGuestW, lastGuestH, lastSurfaceW, lastSurfaceH;
        static uint32_t lastTargetW, lastTargetH, lastSrcW, lastSrcH;
        static uint32_t lastImageW, lastImageH;
        static int lastHalf = -1, lastFilter = -1, lastSource = -1;
        static uint32_t traceFrames;
        const int source = surfaceFromMode ? 1 : 2;
        const bool changed =
            lastHalf < 0 || guestW != lastGuestW || guestH != lastGuestH ||
            surfaceW != lastSurfaceW || surfaceH != lastSurfaceH ||
            plan.target_w != lastTargetW || plan.target_h != lastTargetH ||
            plan.src_w != lastSrcW || plan.src_h != lastSrcH ||
            g_guestExtent.width != lastImageW ||
            g_guestExtent.height != lastImageH ||
            plan.filter != (uint32_t)lastFilter || source != lastSource;
        if (changed || (traceFrames++ % 240u) == 0u) {
            PP_LOG("plan: guest=%ux%u image=%ux%u surface=%ux%u(%s) "
                   "half=%d even=%d exactHalf=%d -> target=%ux%u filter=%s "
                   "system=%d",
                   guestW, guestH, g_guestExtent.width, g_guestExtent.height,
                   surfaceW, surfaceH,
                   surfaceFromMode ? "mode" : "window", halfGrid,
                   (surfaceW & 1u) == 0u && (surfaceH & 1u) == 0u,
                   guestW == surfaceW / 2u && guestH == surfaceH / 2u,
                   plan.target_w, plan.target_h,
                   plan.filter == PRESENT_SCALE_FILTER_NEAREST ? "nearest"
                                                              : "copy",
                   plan.system_scale);
            lastGuestW = guestW;
            lastGuestH = guestH;
            lastSurfaceW = surfaceW;
            lastSurfaceH = surfaceH;
            lastTargetW = plan.target_w;
            lastTargetH = plan.target_h;
            lastSrcW = plan.src_w;
            lastSrcH = plan.src_h;
            lastImageW = g_guestExtent.width;
            lastImageH = g_guestExtent.height;
            lastHalf = halfGrid;
            lastFilter = (int)plan.filter;
            lastSource = source;
        }
    }
#endif

    /* The plan's source rectangle comes from the published target extent; the
     * image comes from DXVK's swap chain.  A mode change should have rebuilt
     * that swap chain before this present, but a stale one must never make us
     * copy outside the image. */
    if (g_guestExtent.width < plan.src_w || g_guestExtent.height < plan.src_h) {
        PP_LOG("present: guest image %ux%u smaller than %ux%u, direct present",
               g_guestExtent.width, g_guestExtent.height, plan.src_w, plan.src_h);
        surface_release(platform, window);
        return real(queue, info);
    }

    const bool haveScreen =
        g_screenSwapchain != VK_NULL_HANDLE && g_screenWindow == window &&
        g_screenExtent.width == plan.target_w &&
        g_screenExtent.height == plan.target_h &&
        g_screenFormat == g_guestFormat;
    if (!haveScreen) {
        if (!create_screen(queue, window, plan.target_w, plan.target_h)) {
            /* Without a screen swap chain the guest image would go nowhere, so
             * this is the one case that must not silently continue: unpublish
             * the producer and let DXVK rebuild its presenter on the real
             * window.  The generation change is what makes DXVK notice.  The
             * reader stays alive until DXVK has destroyed the swap chain that
             * still references it; deleting it here would be a use-after-free
             * on the real present below. */
            PP_LOG("present: screen unavailable, falling back to the real window");
            surface_release(platform, window);
            g_ready.store(0, std::memory_order_release);
            wc3_present_target_retire();
            return real(queue, info);
        }
    }

    const uint32_t frame = g_frame;
    g_frame = (frame + 1) % kFrames;

    /* The command buffer, the acquire semaphore and the screen image of this
     * slot are reusable only after the submit that used them has completed.
     * commandBuffer/semaphore reuse without this wait was undefined. */
    if (g_slots[frame].submitted) {
        const VkResult fenceResult =
            g_dev.waitForFences(g_device, 1, &g_slots[frame].fence, VK_TRUE,
                                UINT64_MAX);
        if (fenceResult != VK_SUCCESS) {
            const PassFailure action = classify_failure(fenceResult);
            PP_LOG("present: fence wait failed %d (class %d)", (int)fenceResult,
                   (int)action);
            if (action == PassFailure::Skip) {
                /* The slot is still in flight.  Keep it marked so the next
                 * frame waits again; this frame goes to the real window
                 * instead of unpublishing a working pass. */
                surface_release(platform, window);
                return real(queue, info);
            }
            if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
            if (g_dev.resetFences)
                g_dev.resetFences(g_device, 1, &g_slots[frame].fence);
            g_slots[frame].submitted = false;
            destroy_screen();
            surface_release(platform, window);
            if (action == PassFailure::Retire) {
                g_ready.store(0, std::memory_order_release);
                wc3_present_target_retire();
            }
            return real(queue, info);
        }
        if (g_dev.resetFences)
            g_dev.resetFences(g_device, 1, &g_slots[frame].fence);
        g_slots[frame].submitted = false;
    }

    /* Resolve the guest image and its present semaphore before touching the
     * screen swap chain.  A retry after a guest present failure has already
     * retired the old semaphores. */
    const uint32_t guestIndex = info->pImageIndices[0];
    if (g_guestImages.empty() || guestIndex >= g_guestImages.size() ||
        !ensure_guest_semaphores() ||
        guestIndex >= g_guestImageDone.size()) {
        PP_LOG("present: guest image %u has no present semaphore", guestIndex);
        surface_release(platform, window);
        return real(queue, info);
    }

    uint32_t screenIndex = 0;
    VkResult acquire = g_dev.acquireNextImage(
        g_device, g_screenSwapchain, UINT64_MAX, g_slots[frame].imageReady,
        VK_NULL_HANDLE, &screenIndex);
    if (acquire != VK_SUCCESS && acquire != VK_SUBOPTIMAL_KHR) {
        const PassFailure action = classify_failure(acquire);
        PP_LOG("present: acquire failed %d (class %d), recreating screen",
               (int)acquire, (int)action);
        /* The previous submission may still be reading the screen images, and
         * the AA cache holds views of them.  This is a failure path; waiting
         * costs nothing on the steady state. */
        if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
        destroy_screen();
        surface_release(platform, window);
        if (action == PassFailure::Retire) {
            g_ready.store(0, std::memory_order_release);
            wc3_present_target_retire();
        }
        return real(queue, info);
    }
    if (screenIndex >= g_screenImages.size() ||
        screenIndex >= g_screenImageDone.size()) {
        /* The chain is inconsistent with its own bookkeeping.  Rebuilding the
         * screen chain is enough; the target and the guest chain are fine. */
        PP_LOG("present: acquired screen image %u has no semaphore",
               screenIndex);
        if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
        destroy_screen();
        surface_release(platform, window);
        return real(queue, info);
    }

    VkImage guestImage = g_guestImages[guestIndex];
    VkImage screenImage = g_screenImages[screenIndex];
    VkSemaphore guestDone = g_guestImageDone[guestIndex];
    VkSemaphore screenDone = g_screenImageDone[screenIndex];
    if (!guestDone || !screenDone) {
        PP_LOG("present: null image semaphore guest=%p screen=%p",
               (void *)guestDone, (void *)screenDone);
        if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
        destroy_screen();
        surface_release(platform, window);
        return real(queue, info);
    }

    VkCommandBuffer cmd = g_slots[frame].cmd;
    g_dev.resetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo begin;
    std::memset(&begin, 0, sizeof begin);
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_dev.beginCommandBuffer(cmd, &begin);

    /* Fullscreen antialiasing runs once, here, on the finished guest image.
     * By the time Present is called the image already contains the 3D scene
     * and the 2D UI; filtering it before the screen blit needs no in-frame
     * scope tracking and cannot run more than once per presented frame. */
    VkImage srcImage = guestImage;
    /* Layout the guest image ends in.  The filter may leave it in
     * SHADER_READ_ONLY (sampled directly) or TRANSFER_SRC (copied, or written
     * in place); with no filter at all it ends in TRANSFER_SRC below. */
    VkImageLayout guestEndLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    /* DXVK leaves its swap chain image in the layout of its own blit render
     * pass; PRESENT_SRC_KHR is the layout an acquired WSI image is defined to
     * have, and on Android both map to the same memory, so this transition is
     * exact in the normal case and a no-op in the worst one.  See PS-13. */
    /* The guest image was written by DXVK's swap-chain blit render pass at
     * COLOR_ATTACHMENT_OUTPUT and left in PRESENT_SRC_KHR there.  The wait on
     * the guest present semaphore must cover that stage as well as TRANSFER:
     * putting the layout transition on TOP_OF_PIPE let it run before the guest
     * render was complete, which loses the UBWC/tile contents on Adreno and
     * makes the blit read black. */
    VkPipelineStageFlags guestWriteStages =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_TRANSFER_BIT;

    /* The whole screen image is overwritten every frame, so its previous
     * contents do not need to be preserved and UNDEFINED is both the cheapest
     * and the only first-use-safe source layout.  The acquired image is still
     * owned by the presentation engine until g_slots[frame].imageReady is waited on,
     * so this transition must run in the TRANSFER stage, not TOP_OF_PIPE. */
    VkImageMemoryBarrier toDst =
        image_barrier(screenImage, VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                      VK_ACCESS_TRANSFER_WRITE_BIT);
    g_dev.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toDst);

    /* K-5: when the filter is on, its last pass writes the screen image at
     * the plan's target extent itself — the exact 2x canvas or the ordinary
     * 1:1 copy.  One full-frame intermediate and the scale blit/copy
     * disappear.  The module checks every precondition (format, integer
     * ratio, screen framebuffer) before recording anything and returns 0
     * untouched, so the two-step path below is the fallback.  The image must
     * be exactly the guest frame here: the fused pass maps the whole source,
     * while the fallback blit reads plan.src. */
    int fused = 0;
    if (wc3_aa_present_wanted() && plan.target_w && plan.target_h &&
        g_guestExtent.width == plan.src_w &&
        g_guestExtent.height == plan.src_h &&
        (plan.target_w == plan.src_w ||
         plan.filter == PRESENT_SCALE_FILTER_NEAREST)) {
        fused = wc3_aa_apply_present_scaled(
            cmd, guestImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, plan.src_w,
            plan.src_h, g_guestFormat, screenImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, plan.target_w, plan.target_h,
            (uint64_t)frame + 1, wc3_aa_wants_sample(), &guestEndLayout);
    }

    /* K-7: the half-grid mask is a function of the destination pixel, so when
     * this pass already fills the screen at exactly twice the guest size it can
     * draw the mask itself instead of the compositor reading a second
     * full-screen layer.  Ownership stays with the layer: the mask is drawn
     * only while no grid surface is attached (grid_android_layer_installed),
     * and the activity creates no layer once this path has proven it runs, so
     * the two never apply the mask together.  AA and the mask are not
     * combined: with AA on the filter owns the screen image and the mask stays
     * on its layer. */
    int gridAlpha = 0;
    const bool gridWanted =
        !wc3_aa_present_wanted() &&
        plan.filter == PRESENT_SCALE_FILTER_NEAREST &&
        g_guestExtent.width == plan.src_w &&
        g_guestExtent.height == plan.src_h &&
        plan.target_w == plan.src_w * 2u && plan.target_h == plan.src_h * 2u &&
        grid_android_mask_configured(&gridAlpha) &&
        grid_android_layer_installed() == 0;
    int gridDrawn = 0;

    if (!fused) {
        /* Two-step path: one filtered image per present.  When the guest chain
         * was created with SAMPLED the filter binds the finished frame
         * directly and pays no copy into srcColor; the returned image is still
         * TRANSFER_SRC and is either the module's scratch colour image or this
         * guest image, written in place.  The AA set is keyed by this
         * command-buffer slot: its fence was waited on above, so the previous
         * set for this slot is no longer in flight. */
        VkImage aaImage = wc3_aa_apply_present(
            cmd, guestImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            g_guestExtent.width, g_guestExtent.height, g_guestFormat,
            (uint64_t)frame + 1, wc3_aa_wants_sample(), &guestEndLayout);
        if (aaImage != VK_NULL_HANDLE) {
            srcImage = aaImage;
        } else {
            /* No filter ran, so the blit reads the guest image itself.  The
             * transition stays in the write stage of the guest render for the
             * reason documented above. */
            VkImageMemoryBarrier toSrc =
                image_barrier(guestImage, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                  VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT);
            g_dev.cmdPipelineBarrier(cmd, guestWriteStages,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                     nullptr, 0, nullptr, 1, &toSrc);
            guestEndLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }

        if (plan.filter == PRESENT_SCALE_FILTER_NEAREST) {
            /* The fused grid pass replaces the blit it would otherwise run:
             * same 2x nearest selection, mask added in the same pass.  It
             * leaves the screen image in PRESENT_SRC_KHR and the guest image
             * sampled, so both back-transitions below follow its report. */
            if (gridWanted &&
                wc3_grid_apply(
                    cmd, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    plan.src_w, plan.src_h, g_guestFormat, screenImage,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, plan.target_w,
                    plan.target_h, frame, grid_android_present_phase(),
                    gridAlpha, &guestEndLayout)) {
                gridDrawn = 1;
            } else {
                VkImageBlit region;
                std::memset(&region, 0, sizeof region);
                region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                region.srcSubresource.layerCount = 1;
                region.srcOffsets[1].x = (int32_t)plan.src_w;
                region.srcOffsets[1].y = (int32_t)plan.src_h;
                /* A 2D VkImageBlit still requires z == 1 at the far corner.  A
                 * zero depth makes the region empty and the driver drops the
                 * blit, which is why Turnip left the destination black. */
                region.srcOffsets[1].z = 1;
                region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                region.dstSubresource.layerCount = 1;
                region.dstOffsets[1].x = (int32_t)plan.target_w;
                region.dstOffsets[1].y = (int32_t)plan.target_h;
                region.dstOffsets[1].z = 1;
                g_dev.cmdBlitImage(cmd, srcImage,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   screenImage,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                   &region, VK_FILTER_NEAREST);
            }
        } else {
            VkImageCopy region;
            std::memset(&region, 0, sizeof region);
            region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.dstSubresource.layerCount = 1;
            region.extent.width = plan.src_w;
            region.extent.height = plan.src_h;
            region.extent.depth = 1;
            g_dev.cmdCopyImage(cmd, srcImage,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, screenImage,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &region);
        }
    }

    {
        /* The filter may have read the image as a texture (sampled path) or
         * through a transfer read (copy path, in-place write, no filter). */
        const bool readByShader =
            guestEndLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageMemoryBarrier backGuest = image_barrier(
            guestImage, guestEndLayout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            readByShader ? VK_ACCESS_SHADER_READ_BIT
                         : VK_ACCESS_TRANSFER_READ_BIT,
            0);
        g_dev.cmdPipelineBarrier(
            cmd,
            readByShader ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                         : VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
            &backGuest);
    }

    /* The fused AA pass and the fused grid pass already left the screen image
     * in PRESENT_SRC_KHR; only the plain two-step path wrote it as a transfer
     * destination. */
    if (!fused && !gridDrawn) {
        VkImageMemoryBarrier backScreen =
            image_barrier(screenImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                          VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        g_dev.cmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &backScreen);
    }

    g_dev.endCommandBuffer(cmd);

    /* The command slot is fenced: before it is reused, vkWaitForFences above
     * proves the previous submit finished.  The presents below wait on
     * per-image semaphores, so a semaphore is not re-signalled while the
     * presentation engine may still be waiting on it. */

    /* The screen image was just acquired with g_slots[frame].imageReady, so that
     * image is not readable by the presentation engine yet.  Waiting for the
     * acquire semaphore here is mandatory: without it the blit may overwrite
     * an image the compositor is still scanning out, which shows up as
     * tearing or stale blocks rather than as a wrong filter.  The guest's own
     * wait semaphores stay first so their stage order is preserved. */
    VkSemaphore waitSemaphores[kMaxWaitSemaphores + 1];
    VkPipelineStageFlags waitStages[kMaxWaitSemaphores + 1];
    uint32_t waitCount = 0;
    for (uint32_t i = 0; i < info->waitSemaphoreCount; ++i) {
        waitSemaphores[waitCount] = info->pWaitSemaphores[i];
        /* The guest semaphore covers DXVK's color-attachment writes.  Waiting
         * only at TRANSFER leaves the layout transition below able to execute
         * before the render is done. */
        waitStages[waitCount] = guestWriteStages;
        ++waitCount;
    }
    waitSemaphores[waitCount] = g_slots[frame].imageReady;
    waitStages[waitCount] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    ++waitCount;

    VkSemaphore signals[2] = {guestDone, screenDone};

    VkSubmitInfo submit;
    std::memset(&submit, 0, sizeof submit);
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = waitCount;
    submit.pWaitSemaphores = waitSemaphores;
    submit.pWaitDstStageMask = waitStages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    submit.signalSemaphoreCount = 2;
    submit.pSignalSemaphores = signals;

    const VkResult submitResult =
        g_dev.queueSubmit(queue, 1, &submit, g_slots[frame].fence);
    if (submitResult != VK_SUCCESS) {
        /* The guest's wait semaphores were not consumed, so the ordinary
         * present still owns them; the acquired screen image is dropped with
         * the swap chain and rebuilt on the next frame.  The failed submit
         * leaves the acquire semaphore in an unknown state, so replace it
         * before this slot is used again. */
        const PassFailure action = classify_failure(submitResult);
        PP_LOG("present: submit failed %d (class %d)", (int)submitResult,
               (int)action);
        if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
        if (g_dev.destroySemaphore && g_slots[frame].imageReady) {
            g_dev.destroySemaphore(g_device, g_slots[frame].imageReady, nullptr);
            g_slots[frame].imageReady = VK_NULL_HANDLE;
        }
        VkSemaphoreCreateInfo semInfo;
        std::memset(&semInfo, 0, sizeof semInfo);
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        const bool replaced =
            g_dev.createSemaphore(g_device, &semInfo, nullptr,
                                  &g_slots[frame].imageReady) == VK_SUCCESS;
        /* An acquired image that is never presented keeps the chain from
         * recycling it, so the screen chain always goes.  Only the presenter
         * rebuild is conditional: a transient failure keeps the target
         * published. */
        destroy_screen();
        if (!replaced || action == PassFailure::Retire) {
            g_ready.store(0, std::memory_order_release);
            wc3_present_target_retire();
        }
        surface_release(platform, window);
        return real(queue, info);
    }
    g_slots[frame].submitted = true;
    /* Publish what this frame did with the mask.  The activity reads it to
     * decide whether a grid layer is needed at all (K-7); the counter also
     * tells it whether the pass is running yet. */
    grid_android_note_present(gridDrawn);

    /* Present the visible screen first.  The guest present only releases
     * DXVK's swap-chain image into its AImageReader sink; issuing it after the
     * screen present lets the visible image reach the compositor without
     * waiting for that bookkeeping.  Both presents wait on semaphores from the
     * submit above, so their relative order does not change what is rendered. */
    VkPresentInfoKHR screenInfo;
    std::memset(&screenInfo, 0, sizeof screenInfo);
    screenInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    screenInfo.waitSemaphoreCount = 1;
    screenInfo.pWaitSemaphores = &screenDone;
    screenInfo.swapchainCount = 1;
    screenInfo.pSwapchains = &g_screenSwapchain;
    screenInfo.pImageIndices = &screenIndex;
    const VkResult screenResult = real(queue, &screenInfo);
    if (screenResult != VK_SUCCESS && screenResult != VK_SUBOPTIMAL_KHR) {
        const PassFailure action = classify_failure(screenResult);
        PP_LOG("present: screen present failed %d (class %d)",
               (int)screenResult, (int)action);
        g_dev.queueWaitIdle(queue);
        destroy_screen();
        if (action == PassFailure::Retire) {
            g_ready.store(0, std::memory_order_release);
            wc3_present_target_retire();
        }
    }

    VkPresentInfoKHR guestInfo = *info;
    guestInfo.waitSemaphoreCount = 1;
    guestInfo.pWaitSemaphores = &guestDone;
    VkResult guestResult = real(queue, &guestInfo);
    if (info->pResults) info->pResults[0] = guestResult;
    if (guestResult != VK_SUCCESS && guestResult != VK_SUBOPTIMAL_KHR) {
        /* The guest present did not consume its wait.  Wait for the queue,
         * then retire every guest-image semaphore; the next frame creates a
         * fresh set instead of re-signalling a binary semaphore that may still
         * be in the signalled state. */
        PP_LOG("present: guest present failed %d", (int)guestResult);
        if (g_dev.queueWaitIdle) g_dev.queueWaitIdle(queue);
        retire_semaphores(g_guestImageDone);
    }

    /* Drain the reader after the guest present.  It only has to make room for
     * the next producer hand-off, so it must not sit between the visible
     * screen present and DXVK's m_presentStatus bookkeeping. */
    wc3_present_target_drain();
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    {
        static VkResult lastGuestResult = VK_SUCCESS;
        static VkResult lastScreenResult = VK_SUCCESS;
        if (guestResult != lastGuestResult || screenResult != lastScreenResult) {
            lastGuestResult = guestResult;
            lastScreenResult = screenResult;
            PP_LOG("present results: guest=%d screen=%d", (int)guestResult,
                   (int)screenResult);
        }
    }
#endif

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    if ((g_frameLog++ % 240u) == 0u) {
        PP_LOG("frame %u: guest=%ux%u image=%ux%u fmt=%d surface=%ux%u "
               "screen=%ux%u images=%u fmt=%d target=%ux%u src=%ux%u "
               "filter=%s system=%d guestIdx=%u screenIdx=%u acq=%d waits=%u",
               (unsigned)g_frameLog, guestW, guestH, g_guestExtent.width,
               g_guestExtent.height, (int)g_guestFormat, surfaceW, surfaceH,
               g_screenExtent.width, g_screenExtent.height,
               (unsigned)g_screenImages.size(), (int)g_screenFormat,
               plan.target_w, plan.target_h, plan.src_w, plan.src_h,
               plan.filter == PRESENT_SCALE_FILTER_NEAREST ? "nearest" : "copy",
               plan.system_scale, info->pImageIndices[0], screenIndex,
               (int)acquire, (unsigned)waitCount);
    }
#endif

    surface_release(platform, window);
    return guestResult;
}


#endif /* WC3_GFX_ANDROID_PRESENT_PASS_DIRECT_AA_H */

#include "vulkan_layer_internal.h"
#include "vulkan_flip_metering_bridge.h"
#include "vulkan_held_clean_frame.h"
#include "vulkan_prerender_policy.h"
#include "vulkan_present_boundary.h"
#include "vulkan_queue_depth_pacing.h"
#include "vulkan_reflex_limiter.h"
#include "hook/metrics/perf_row_source_stats.h"
#include "hook/present/present_stage_cost.h"

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceFromQueue(queue);
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire)) {
        // A present ends an acquisition whether or not this process is eligible for
        // capture: the image went to the WSI. Left in the acquire FIFO, the
        // acquisitions an alt-tabbed application keeps making pile up, and the first
        // overlay submit after the resume resolves one that was presented minutes
        // ago. Still lock-free while nothing is in flight.
        ce::vulkan_pre_third_party::NotePresentedWithoutCapture(pPresentInfo);
        return (disp && disp->fp_vkQueuePresentKHR) ? disp->fp_vkQueuePresentKHR(queue, pPresentInfo)
                                                   : VK_ERROR_INITIALIZATION_FAILED;
    }

    using ce::present_stage_cost::EnterStage;
    using CostStage = ce::present_stage_cost::Stage;
    using CostScope = ce::present_stage_cost::StageScope;
    ce::present_stage_cost::DetourRecorder stageCost;
    EnterStage(CostStage::kEntry);

    // The loader lists a driver's implicit layers first, so VK_LAYER_NV_present should sit above this one and Smooth
    // Motion's outputs reach this entry. If not, one thread presents everything and the status stays with the heuristics.
    g_FGCompat.RecordPresentForNvidiaSmoothMotion(
        g_FGCompat.NoteInterposerOutputPresent(GetCurrentThreadId(), PerfLogger::GetQpcUs()));

    // Performance metrics for this frame
    FrameMetrics perfMetrics;
    perfMetrics.qpcUs = PerfLogger::GetQpcUs();
    strcpy(perfMetrics.api, "Vulkan");
    static uint64_t s_perfFrameNum = 0;
    perfMetrics.frameNum = ++s_perfFrameNum;

    // Set flag to inform DXGI hooks that Vulkan is presenting on this thread.
    // This prevents double-drawing and incorrect API labeling when Vulkan
    // presents via DXGI.
    auto* shm = g_IPCClient.GetSharedMem();
    if (shm) {
        perfMetrics.sourceCapturePhase = shm->runtimeState.capturePhase.load(std::memory_order_relaxed);
        perfMetrics.sourceEncoderQueueDepth = shm->encoderQueueDepth.load(std::memory_order_relaxed);
        perfMetrics.sourceMuxQueueKb =
            (shm->runtimeState.muxQueueBytes.load(std::memory_order_relaxed) + 1023u) / 1024u;
        perfMetrics.sourceOverloadFlags = shm->runtimeState.encoderOverloadFlags.load(std::memory_order_relaxed);
    }
    const uint64_t vulkanPresentThreadPublication =
        shm ? shm->runtimeState.PublishVulkanPresent(GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64())
            : 0;

    bool isFirstHook = !g_InPresentHook;
    g_InPresentHook = true;

    SwapchainData* sd = nullptr;
    if (g_LayerState.whitelisted && pPresentInfo && pPresentInfo->swapchainCount > 0) {
        sd = VulkanLayerState::Get().GetSwapchainData(pPresentInfo->pSwapchains[0]);
    }

    VkDevice queueDevice = VulkanLayerState::Get().GetVkDeviceFromQueue(queue);

    // A compute-only present queue may be fed by a graphics queue owned by a
    // different application thread. Learn that exact semaphore route before
    // applying the configured queue-depth marker. Some engines move the same
    // swapchain onto another queue family after startup, so that route change
    // re-arms the bounded dependency window too.
    VulkanLayerState::Get().ObservePrerenderPresentQueue(sd, queue);
    LearnPrerenderProducerTopology(sd, queue, pPresentInfo);

    const bool runtimeEligible = sd && sd->extent.width >= 320 && sd->extent.height >= 180;
    if (sd && !sd->runtimeInitialized.exchange(true, std::memory_order_acq_rel)) {
        if (runtimeEligible) {
            InitializeOverlay(sd->device, sd->swapchain, sd->format, sd->colorSpace, sd->extent, sd->imageUsage,
                              sd->imageCount, sd->images.data(), sd->window);
            LayerLog("[InjectLifecycle] Late-initialized Vulkan swapchain 0x%llx", LayerLogHandle(sd->swapchain));
        }
    }

    if (runtimeEligible) {
        const uint64_t hostGeneration = g_LayerHostGeneration.load(std::memory_order_acquire);
        const uint64_t captureGeneration = sd->captureHostGeneration.load(std::memory_order_acquire);
        if (hostGeneration != 0 && captureGeneration != hostGeneration) {
            using ce::vulkan_capture_transport::HostRepublish;
            const HostRepublish republish = RepublishCaptureTransportForHost(sd->device, sd->swapchain);
            if (republish == HostRepublish::Rebuild) {
                // A deferred rebuild is retried by the capture path, which
                // re-initializes whenever it finds no initialized state.
                InitializeCapture(sd->device, sd->swapchain, sd->format, sd->colorSpace, sd->extent, sd->imageCount);
            }
            // A contended republish is retried on the next present; recording the
            // generation now would leave the new host without a transport.
            if (republish != HostRepublish::Retry)
                sd->captureHostGeneration.store(hostGeneration, std::memory_order_release);
        }
    }

    bool asyncPresentDetected = ce::vulkan_present_boundary::ResolvePresentLimiterBoundary(sd, queueDevice);

    if (isFirstHook) {
        // Apply queue-depth control to the render-producing graphics queue.
        // When presentation itself uses a graphics queue that is the producer;
        // otherwise use the semaphore-derived queue cached above, which only
        // the thread that last submitted to it may append to.
        float prerenderLimit = VulkanLayerState::Get().GetPrerenderLimit();
        const bool paceOnProducerSubmit =
            sd && sd->prerenderOnProducerSubmit.load(std::memory_order_acquire);
        if (prerenderLimit >= 0.0f && !paceOnProducerSubmit && queueDevice != VK_NULL_HANDLE) {
            VkQueue prerenderQueue = VK_NULL_HANDLE;
            if (VulkanLayerState::Get().QueueSupportsGraphics(queue)) {
                prerenderQueue = queue;
            } else if (sd) {
                prerenderQueue = sd->prerenderProducerQueue.load(std::memory_order_acquire);
            }
            if (prerenderQueue != VK_NULL_HANDLE &&
                VulkanLayerState::Get().GetVkDeviceFromQueue(prerenderQueue) == queueDevice &&
                VulkanLayerState::Get().QueueSupportsGraphics(prerenderQueue)) {
                const uint32_t producerThreadId =
                    VulkanLayerState::Get().GetQueueLastSubmitThreadId(prerenderQueue);
                // The present queue itself is held by this call (see policy).
                const bool markerOnPresentQueue = prerenderQueue == queue;
                if (!markerOnPresentQueue) {
                    // A render thread that split off after the bounded learning
                    // window leaves neither route able to pace; learn its submits.
                    VulkanLayerState::Get().ObservePrerenderThreadSplit(sd, prerenderQueue, producerThreadId);
                }
                if (ce::vulkan_prerender_policy::CanAppendMarkerAtPresent(markerOnPresentQueue, asyncPresentDetected,
                                                                          producerThreadId, GetCurrentThreadId())) {
                    perfMetrics.prerenderWaitUs =
                        static_cast<int32_t>(ApplyPrerenderLimitVulkan(queueDevice, prerenderQueue, prerenderLimit));
                }
            }
        }
        const uint32_t producerWaitUs = vulkan_layer_g_ProducerPrerenderWaitUs.exchange(0, std::memory_order_relaxed);
        if (producerWaitUs > 0)
            perfMetrics.prerenderWaitUs += static_cast<int32_t>((std::min)(producerWaitUs, 0x7fffffffu));
    }

    // The DLSS-G runtime state lives in the hook DLL's NGX/Streamline hooks and
    // reaches this DLL only through shared memory, so mirroring it into the
    // layer's own detector is what the overlay's "DLSS FG 4x" label is made of.
    // It is not limiter work and must not sit inside the limiter block below:
    // `asyncPresentDetected` latches for the rest of the session the first time
    // the game acquires and presents from different threads, and Portal RTX
    // session 20260831_054801 latched it 7.5 s into the run. From that present
    // on, the mirror never ran again - the hook DLL logged the in-game 4x -> 3x
    // change ("FG: DLSS FG multiplier 4 -> 3") while the layer's detector, and
    // therefore the overlay, stayed frozen on the factor the game started with.
    const uint64_t vulkanClaim =
        shm ? shm->runtimeState.vulkanLayerClaim.load(std::memory_order_acquire) : 0;
    const ce::dlss_fg_publication::Snapshot sharedDLSSFG = ReadSharedFinalOutputPublication(shm);
    const bool sharedDLSSFGActive = sharedDLSSFG.active;
    const int sharedDLSSFGMultiplier = sharedDLSSFG.multiplier;
    if (shm) {
        if (sharedDLSSFG.publisherPid != 0 && !sharedDLSSFG.belongsToProcessTree) {
            static std::atomic<uint32_t> s_lastIgnoredFGPublisher{0};
            if (s_lastIgnoredFGPublisher.exchange(sharedDLSSFG.publisherPid, std::memory_order_relaxed) !=
                sharedDLSSFG.publisherPid) {
                LayerLog("DLSS FG publication ignored: publisherPid=%lu is outside rendererPid=%lu clientPid=%lu",
                         static_cast<unsigned long>(sharedDLSSFG.publisherPid),
                         static_cast<unsigned long>(ce::vulkan_layer_claim::RendererPid(vulkanClaim)),
                         static_cast<unsigned long>(ce::vulkan_layer_claim::ClientPid(vulkanClaim)));
            }
        }
        if (sharedDLSSFGActive) {
            // The hook DLL sees the runtime's evaluations and has weighed the factor already; the layer's own cadence
            // measurement must not overrule it.
            g_FGCompat.SetDLSSFGActive(true, std::clamp(sharedDLSSFGMultiplier, 2, kMaxDLSSFGMultiplier),
                                       FGCompatibility::DLSSFactorSource::kEvaluation);
        } else if (g_FGCompat.IsDLSSFGApiActive()) {
            g_FGCompat.SetDLSSFGActive(false);
        }
    }
    const bool meteredFinalOutputAvailable =
        sd && sd->finalOutputMeteredBatchSize.load(std::memory_order_acquire) >= 2;
    g_SharedFpsLimiter.SetInjectFinalOutputCaptureAvailable(
        sharedDLSSFGActive || meteredFinalOutputAvailable);

    // FPS limiter: pace EVERY present, not only the first one entering the hook.
    // Strange Brigade Vulkan presents several swapchain images per frame period
    // (concurrent present streams); gating only the first present let the other
    // images through unpaced, so the displayed rate stayed at 2x the configured
    // target with alternating short/long frame times and bad 1% lows. The
    // limiter's final-output-boundary site serializes concurrent presents onto the
    // cadence grid: exactly one present per target interval, evenly spaced.
    // Basic pacing waits before the driver call; native pacing keeps FIFO
    // untouched and hands the interval to the game's pre-input sleep or CE's
    // post-Present driver-signalled boundary.
    // DXVK D3D9 is paced here too: Vulkan owns the final presentation boundary,
    // and actively bootstrapping a parallel DX9 hook is unsafe for translation
    // runtimes with global renderer state.
    EnterStage(CostStage::kContext);
    const auto pacingRuntime = g_FGCompat.GetRuntimeMode();
    const bool paceAtPresent = !ce::interposer_output_pacing::PaceVulkanAtAcquire(asyncPresentDetected, pacingRuntime);
    if (paceAtPresent) {
        CostScope limiterStage(CostStage::kLimiter);
        const int64_t fpsLimitStartUs = PerfLogger::GetQpcUs();
        g_VulkanReflexLimiter.SetDevice(queueDevice, disp);
        g_SharedFpsLimiter.SetIPCClient(&g_IPCClient);
        g_SharedFpsLimiter.SetNativePacingBackend(GetVulkanNativeFpsPacingBackend());
        // One vkQueuePresentKHR call is one presented frame at every site this layer serves. The
        // DXGI Present+PresentEx pair a translation layer fires happens ABOVE the layer, so this
        // callback can never be the second half of one: giving it the duplicate window let whole
        // frames through unpaced below their cap (the acquire site's bug, same class). The
        // final-output site owns the cadence for a wrapper exactly as it does for native Vulkan.
        ce::vulkan_present_boundary::ReportPresentTimeLimiterBoundary(sd, true);
        g_SharedFpsLimiter.Apply(true, ce::interposer_output_pacing::ResolveVulkanFinalOutputSite(pacingRuntime));
        perfMetrics.fpsLimitWaitUs = static_cast<int32_t>(PerfLogger::GetQpcUs() - fpsLimitStartUs);
    }

    // NOTE: the overlay's own FPS/percentile statistics are sampled *after* the
    // present down-call, not here. They feed the perf CSV and nothing else, and
    // every microsecond spent in this hook before the down-call is a microsecond
    // the present is late by. That is invisible on a swapchain with spare
    // images and fully visible on one without - DOOM Eternal asks for two images
    // with "present from compute" on and three with it off, which is why CE's
    // per-present CPU showed up as a frame-rate difference between the two.

    const VkSemaphore* currentWaitSemaphores =
        (pPresentInfo && pPresentInfo->waitSemaphoreCount > 0) ? pPresentInfo->pWaitSemaphores : nullptr;
    uint32_t currentWaitSemaphoreCount = pPresentInfo ? pPresentInfo->waitSemaphoreCount : 0;
    VkSemaphore chainedWaitSemaphore = VK_NULL_HANDLE;
    bool modified = false;

    const bool injectCaptureRequested =
        shm && shm->runtimeState.IsInjectVideoCaptureRequested();
    if (sd && !injectCaptureRequested) {
        ce::capture_policy::UpdateFinalOutputCaptureEpoch(
            sd->finalOutputCapture.timeline, false);
    }
    const bool wantsVblankPacedPresentation =
        VulkanLayerState::Get().WantsVblankPacedPresentation();
    // A D3D12 frame generator's batch on a D3D12 translation device: CE carries its flip metering.
    FlipMeteringPresentTag flipMetering;
    PlanFlipMeteringPresent(disp, sd, pPresentInfo, flipMetering);
    const ce::vulkan_present_metering_policy::ChainScan presentMeteringScan =
        (pPresentInfo && pPresentInfo->pNext &&
         (injectCaptureRequested || wantsVblankPacedPresentation))
            ? ce::vulkan_present_metering_policy::ScanPresentChain(pPresentInfo->pNext)
            : ce::vulkan_present_metering_policy::ChainScan{};
    const uint32_t newMeteredBatchSize =
        presentMeteringScan.found && presentMeteringScan.framesPerBatch >= 2
            ? presentMeteringScan.framesPerBatch
            : (flipMetering.decision.framesPerBatch >= 2 ? flipMetering.decision.framesPerBatch : 0);
    if (sd && newMeteredBatchSize >= 2) {
        sd->finalOutputMeteredBatchSize.store(newMeteredBatchSize, std::memory_order_release);
    }
    const bool meteredBatchOutput =
        sd && ce::capture_policy::ConsumeFinalOutputMeteredBatchPresent(
                  sd->finalOutputMeteredPresentsRemaining, newMeteredBatchSize);
    const bool finalGeneratedOutput = sharedDLSSFGActive || meteredBatchOutput;
    // The overlay's submit runs before this present, so a generated output whose
    // frame it already captured had its virtual ordinal spent there. Consumed
    // unconditionally: a stale flag must never suppress a later output's plan.
    const bool preOverlayFinalOutputPlanned =
        sd && sd->preOverlayFinalOutputPlanned.exchange(false, std::memory_order_acq_rel);
    const int meteredBatchMultiplier =
        sd ? static_cast<int>(sd->finalOutputMeteredBatchSize.load(std::memory_order_acquire)) : 0;
    const int finalOutputMultiplier = std::clamp(
        sharedDLSSFGActive ? sharedDLSSFGMultiplier : meteredBatchMultiplier,
        2, 4);

    // Preserve NVIDIA's generated-frame spacing signal. Native relative timing
    // adds the display-rate ceiling later without unlinking application-owned
    // VK_NV_present_metering state (session 20260830_234347).
    if (pPresentInfo && pPresentInfo->pNext && wantsVblankPacedPresentation)
        ReportApplicationPresentMetering(sd, pPresentInfo, presentMeteringScan);

    // CE never rewrites the application's metering request, and never schedules
    // a present of its own: the only CE-owned head node here restores the
    // swapchain's created present mode against a per-present selection.
    const void* effectivePresentChain = pPresentInfo ? pPresentInfo->pNext : nullptr;
    const void* finalPresentChain = effectivePresentChain;
    ce::vulkan_present_chain::SwapchainPresentModeInfo forcedPresentModeNode = {};
    VkPresentModeKHR forcedPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (pPresentInfo && effectivePresentChain) {
        const ce::vulkan_present_chain::ChainDescription chain =
            ce::vulkan_present_chain::DescribeChain(effectivePresentChain, nullptr, 0);
        if (sd) {
            LogPresentChainIfChanged("vkQueuePresentKHR", effectivePresentChain, chain, sd->presentChainLogState,
                                     chain.hasPresentModeSelection
                                         ? "the application selects a present mode per present"
                                         : "no per-present mode selection");
        }
        ce::vulkan_present_chain::PresentModeSelectionInput selectionInput = {};
        selectionInput.vblankPacedPresentationRequested = wantsVblankPacedPresentation;
        selectionInput.swapchainPresentModeKnown = (sd != nullptr);
        selectionInput.swapchainPresentMode = sd ? sd->presentMode : VK_PRESENT_MODE_IMMEDIATE_KHR;
        selectionInput.presentSwapchainCount = pPresentInfo->swapchainCount;
        selectionInput.hasPresentModeSelection = chain.hasPresentModeSelection;
        selectionInput.presentModeSelectionIsChainHead = chain.presentModeSelectionIsChainHead;
        selectionInput.presentModeSelectionSwapchainCount = chain.presentModeSelectionSwapchainCount;
        selectionInput.selectedPresentMode = chain.selectedPresentMode;
        selectionInput.meteredBatchPresent = flipMetering.decision.metered;
        const ce::vulkan_present_chain::PresentModeSelectionDecision selectionDecision =
            ce::vulkan_present_chain::DecidePresentModeSelection(selectionInput);
        if (selectionDecision.forceCreatedMode) {
            forcedPresentMode = sd->presentMode;
            forcedPresentModeNode.sType = ce::vulkan_present_chain::kStructureTypeSwapchainPresentModeInfo;
            forcedPresentModeNode.pNext = chain.chainWithoutPresentModeSelection;
            forcedPresentModeNode.swapchainCount = 1;
            forcedPresentModeNode.pPresentModes = &forcedPresentMode;
            finalPresentChain = &forcedPresentModeNode;
            modified = true;
        }
        if (selectionDecision.forceCreatedMode || selectionDecision.blockedByChainPosition) {
            static std::atomic<int> s_selectionLogCount{0};
            if (s_selectionLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
                LayerLog(
                    "Vulkan Layer: per-present mode selection %d conflicts with the swapchain's created mode %d - %s",
                    static_cast<int>(chain.selectedPresentMode), static_cast<int>(selectionInput.swapchainPresentMode),
                    selectionDecision.forceCreatedMode
                        ? "forced back to the created mode"
                        : "NOT forced: the selection is not the chain head and replacing it would write application "
                          "memory");
            }
        }
    }

    if (g_LayerState.whitelisted && pPresentInfo && pPresentInfo->swapchainCount > 0) {

        if (sd) {
            uint32_t idx = pPresentInfo->pImageIndices[0];
            perfMetrics.sourceFrameIndex = idx + 1;
            ce::vulkan_held_clean_frame::NotePresentQueue(*sd, queue);
            // Sparse and change-gated: a window that only reaches its final
            // geometry after the swapchain was created is logged once here.
            if (sd->presentationPathPresentCount.fetch_add(1, std::memory_order_relaxed) %
                    kPresentationPathRecheckPresents ==
                kPresentationPathRecheckPresents - 1) {
                LogPresentationPathIfChanged("vkQueuePresentKHR", *sd, false);
            }

            // OPTIMIZATION: Keep overlay/capture queue work GPU-ordered while letting config choose whether
            // screenshots and capture happen before or after overlay submission.
            VkSemaphore overlayDone = VK_NULL_HANDLE;
            OverlayConfig overlayCfg{};
            overlayCfg.captureIncludeOverlay = true;
            overlayCfg.screenshotIncludeOverlay = true;
            overlayCfg.captureIncludeThirdPartyOverlays = true;
            overlayCfg.screenshotIncludeThirdPartyOverlays = true;
            if (shm) {
                overlayCfg = shm->ReadOverlayConfig();
            }
            const bool overlayEnabled = shm && overlayCfg.showOverlay;
            const bool captureRequested = injectCaptureRequested;
            const uint64_t screenshotRequestId = GetPendingScreenshotRequestId(shm);
            const bool screenshotRequested = screenshotRequestId != 0;
            const ce::third_party_capture::PresentSitePlan presentSite = ce::vulkan_pre_third_party::BeginVulkanPresent(
                shm, pPresentInfo, overlayCfg, captureRequested, screenshotRequested, screenshotRequestId);
            const bool captureAfterOverlay = captureRequested && overlayEnabled && overlayCfg.captureIncludeOverlay;
            const bool captureBeforeOverlay = captureRequested && !captureAfterOverlay;
            const bool screenshotAfterOverlay =
                screenshotRequested && overlayEnabled && overlayCfg.screenshotIncludeOverlay;
            const bool screenshotBeforeOverlay = screenshotRequested && !screenshotAfterOverlay;
            // A clean frame a third-party overlay's submit held for CE's overlay (vulkan_held_clean_frame.h): the
            // overlay pass draws onto it as well, and it is read right after.
            VulkanOverlayMirror heldMirror;
            const bool heldFrame = ce::vulkan_held_clean_frame::MirrorFor(*sd, idx, &heldMirror);
            bool overlayRenderedThisPresent = false;
            bool heldMirrorDrawn = false;

            auto doOverlay = [&]() {
                if (!overlayEnabled)
                    return;

                // Measure ONLY the actual CPU overhead of overlay work.
                // Fence wait is tracked separately (it's GPU sync, not our overhead).
                int32_t fenceWaitUs = 0;
                int32_t overlayGpuUs = 0;
                CostScope overlayStage(CostStage::kOverlay);
                int64_t overlayStartUs = PerfLogger::GetQpcUs();
                bool overlayRendered = RenderOverlay(sd->device, queue, idx, currentWaitSemaphores,
                                                     currentWaitSemaphoreCount, &overlayDone, asyncPresentDetected,
                                                     &fenceWaitUs, &overlayGpuUs,
                                                     sd->imageAcquireGeneration.get(), sd->imageCount,
                                                     heldFrame ? &heldMirror : nullptr, &heldMirrorDrawn);
                overlayRenderedThisPresent = overlayRendered;
                perfMetrics.overlayGpuUs = overlayGpuUs;
                perfMetrics.overlayUs = static_cast<int32_t>(PerfLogger::GetQpcUs() - overlayStartUs);
                perfMetrics.fenceWaitUs = fenceWaitUs;
                if (fenceWaitUs > 0 && perfMetrics.overlayUs > fenceWaitUs) {
                    perfMetrics.overlayUs -= fenceWaitUs;
                }
                if (overlayRendered) {
                    chainedWaitSemaphore = overlayDone;
                    currentWaitSemaphores = &chainedWaitSemaphore;
                    currentWaitSemaphoreCount = 1;
                    modified = true;
                }
            };

            auto doCapture = [&]() {
                if (!captureRequested || !shm)
                    return;
                // A generated output consumes its virtual ordinal even while capture
                // is throttled or this candidate loses cadence; otherwise the next
                // successful texture inherits an older generated output's timestamp.
                // It is planned ONCE per output, whoever takes the pixels: a frame
                // the pre-third-party capture already took spent its ordinal at the
                // overlay's submit, so this present must not advance the same output's
                // clock again.
                const bool ownsFinalOutputPlan = finalGeneratedOutput && !preOverlayFinalOutputPlanned;
                VulkanFinalOutputCapturePlan finalOutputPlan;
                const FrameCaptureMetadata* captureMetadata = nullptr;
                float finalOutputFps = 0.0f;
                if (ownsFinalOutputPlan) {
                    finalOutputFps = ObservedFinalOutputFps(queueDevice, finalOutputMultiplier);
                    finalOutputPlan = PlanVulkanFinalOutputCapture(
                        sd->finalOutputCapture, shm, finalOutputFps,
                        newMeteredBatchSize >= 2, meteredBatchOutput);
                    captureMetadata = &finalOutputPlan.metadata;
                }
                // Reached for a frame this present captures itself, and for one the
                // pre-overlay capture settled - whose ordinal is already spent, so
                // nothing is left to plan here.
                if (!presentSite.runNormalVideoCapture)
                    return;
                if (shm->throttleCapture.load(std::memory_order_acquire)) {
                    return;
                }
                if (ownsFinalOutputPlan && !finalOutputPlan.shouldCapture) {
                    return;
                }
                if (!finalGeneratedOutput && ShouldSkipCaptureForTargetCadence(shm, "Vulkan")) {
                    return;
                }

                CostScope captureStage(CostStage::kCapture);
                int64_t captureStartUs = PerfLogger::GetQpcUs();
                VkSemaphore captureDone = VK_NULL_HANDLE;
                bool captureStateMissing = false;
                bool captureSubmitted =
                    CaptureFrame(sd->device, sd->swapchain, queue, sd->images[idx], idx,
                                 currentWaitSemaphores, currentWaitSemaphoreCount, &captureDone,
                                 &captureStateMissing, captureMetadata);
                if (!captureSubmitted && captureStateMissing) {
                    // Initialization may have been deferred while the previous
                    // swapchain generation's media leases drained. Initialization
                    // and the retry both use try-locks on the Present path.
                    InitializeCapture(sd->device, sd->swapchain, sd->format, sd->colorSpace, sd->extent,
                                      sd->imageCount);
                    captureStateMissing = false;
                    captureSubmitted =
                        CaptureFrame(sd->device, sd->swapchain, queue, sd->images[idx], idx,
                                     currentWaitSemaphores, currentWaitSemaphoreCount, &captureDone,
                                     &captureStateMissing, captureMetadata);
                }
                perfMetrics.captureUs = static_cast<int32_t>(PerfLogger::GetQpcUs() - captureStartUs);
                // Capture may intentionally skip before queue submission (for
                // example while its non-blocking fence is busy). Preserve the
                // original Present wait chain unless captureDone was really signaled.
                if (captureSubmitted && captureDone != VK_NULL_HANDLE) {
                    chainedWaitSemaphore = captureDone;
                    currentWaitSemaphores = &chainedWaitSemaphore;
                    currentWaitSemaphoreCount = 1;
                    modified = true;
                }
                if (captureSubmitted && captureMetadata) {
                    LogCapturedFinalOutput(sd->finalOutputCapture, *captureMetadata, finalOutputPlan,
                                           finalOutputFps, finalOutputMultiplier);
                }
            };

            auto doScreenshot = [&]() {
                if (!screenshotRequested || !shm || !presentSite.runNormalScreenshot)
                    return;
                bool waitsConsumed = false;
                DeviceDispatch* vkDisp = VulkanLayerState::Get().GetDeviceDispatch(sd->device);
                if (vkDisp && idx < sd->images.size()) {
                    waitsConsumed = TakeVulkanScreenshot(vkDisp, sd->device, queue, sd->images[idx], sd->extent.width,
                                                         sd->extent.height, sd->format, sd->colorSpace,
                                                         currentWaitSemaphores,
                                                         currentWaitSemaphoreCount, shm, screenshotRequestId);
                }
                if (waitsConsumed) {
                    currentWaitSemaphores = nullptr;
                    currentWaitSemaphoreCount = 0;
                    modified = true;
                } else {
                    CompleteScreenshotRequest(shm, screenshotRequestId, ScreenshotRequestStatus::Failed,
                                              ERROR_READ_FAULT);
                }
            };

            // Before capture and before the overlay: the recording and the
            // screen both show the filtered frame, and CE's own overlay pixels
            // are written after the filter ran - which a clean capture already did.
            if (presentSite.runNormalPostProcess) {
                CostScope postProcessStage(CostStage::kPostProcess);
                VkSemaphore sharpenDone = VK_NULL_HANDLE;
                if (SharpenPresentedFrame(sd->device, sd->swapchain, queue, sd->images[idx], idx, sd->format,
                                          sd->colorSpace, sd->extent, sd->imageCount, sd->images.data(),
                                          currentWaitSemaphores, currentWaitSemaphoreCount, &sharpenDone) &&
                    sharpenDone != VK_NULL_HANDLE) {
                    chainedWaitSemaphore = sharpenDone;
                    currentWaitSemaphores = &chainedWaitSemaphore;
                    currentWaitSemaphoreCount = 1;
                    modified = true;
                }
            }

            if (captureBeforeOverlay) {
                doCapture();
            }
            if (screenshotBeforeOverlay) {
                doScreenshot();
            }
            doOverlay();
            if (ce::vulkan_held_clean_frame::Release(*sd, queue, idx, shm, overlayEnabled,
                                                     overlayRenderedThisPresent, heldMirrorDrawn,
                                                     &currentWaitSemaphores, &currentWaitSemaphoreCount,
                                                     &chainedWaitSemaphore)) {
                modified = true;
            }
            if (captureAfterOverlay) {
                doCapture();
            }
            if (screenshotAfterOverlay) {
                doScreenshot();
            }
        }
    }

    if (AttachFlipMeteringNode(flipMetering, finalPresentChain))
        modified = true;

    // backbuffer_count as a queue depth: after the limiter, right before the down-call, like DXGI.
    QueueDepthPresentTag queueDepthTag;
    if (PaceVulkanPresentQueueDepth(disp, queueDevice, sd, pPresentInfo,
                                    sharedDLSSFGActive || meteredFinalOutputAvailable || finalGeneratedOutput,
                                    queueDepthTag, finalPresentChain))
        modified = true;

    // Create modified PresentInfo with chained semaphore
    VkPresentInfoKHR presentInfoCopy;
    if (pPresentInfo && modified) {
        presentInfoCopy = *pPresentInfo;
        // Every CE-owned head node was assembled above without writing the
        // application's const chain: the preserved application nodes, then the
        // optional forced created mode.
        presentInfoCopy.pNext = finalPresentChain;
        if (currentWaitSemaphores && currentWaitSemaphoreCount > 0) {
            presentInfoCopy.waitSemaphoreCount = currentWaitSemaphoreCount;
            presentInfoCopy.pWaitSemaphores = currentWaitSemaphores;
        } else {
            // If we have no wait semaphore (e.g. game didn't provide one and we
            // didn't add one), we must ensure we don't pass garbage.
            presentInfoCopy.waitSemaphoreCount = 0;
            presentInfoCopy.pWaitSemaphores = nullptr;
        }
    }

    // The three-way split of the hook's wall time. CE's work before the
    // down-call delays the present itself; its work after the down-call delays
    // the game's next frame. Both are on the game's thread, so a swapchain with
    // no spare image pays for each of them in frame time, and a session that
    // reports a frame-rate cost has to be able to say which one it is paying.
    const int64_t presentCallStartUs = PerfLogger::GetQpcUs();
    perfMetrics.prePresentUs = static_cast<int32_t>(presentCallStartUs - perfMetrics.qpcUs);

    VkResult res = VK_SUCCESS;
    EnterStage(CostStage::kForward);
    if (disp && disp->fp_vkQueuePresentKHR) {
        res = disp->fp_vkQueuePresentKHR(queue, (pPresentInfo && modified) ? &presentInfoCopy : pPresentInfo);
    }
    EnterStage(CostStage::kPostPresent);
    const int64_t presentCallEndUs = PerfLogger::GetQpcUs();
    perfMetrics.presentCallUs = static_cast<int32_t>(presentCallEndUs - presentCallStartUs);
    NoteVulkanQueueDepthPresentResult(sd, queueDepthTag, res);
    NoteFlipMeteringPresentResult(sd, flipMetering, res);
    if (res != VK_SUCCESS && pPresentInfo && pPresentInfo->swapchainCount != 0 && pPresentInfo->pSwapchains)
        LogSwapchainInvalidationResult("vkQueuePresentKHR", res, pPresentInfo->pSwapchains[0]);
    if (paceAtPresent) {
        CostScope limiterStage(CostStage::kLimiter);
        if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) {
            g_SharedFpsLimiter.ApplyPostPresent();
            perfMetrics.fpsLimitWaitUs += static_cast<int32_t>(g_SharedFpsLimiter.GetLastWaitUs());
        } else {
            g_SharedFpsLimiter.CancelPostPresentPacing();
        }
    }

    if (isFirstHook)
        g_InPresentHook = false;

    if (shm)
        shm->runtimeState.ClearVulkanPresentThread(vulkanPresentThreadPublication);

    // Log performance metrics. The overlay's percentile statistics are sampled
    // here rather than before the down-call: they exist only to fill this CSV row.
    if (PerfLogger::Get().IsEnabled()) {
        CostScope perfRowStage(CostStage::kPerfRow);
        if (auto* perf = GetOverlayPerformanceMetrics(queueDevice)) {
            ce::perf_row::FillSourceStats(perfMetrics, *perf);
        }
        const int64_t endUs = PerfLogger::GetQpcUs();
        perfMetrics.postPresentUs = static_cast<int32_t>(endUs - presentCallEndUs);
        perfMetrics.totalUs = static_cast<int32_t>(endUs - perfMetrics.qpcUs);
        PerfLogger::Get().LogFrame(perfMetrics);
    }

    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo,
                                                       const VkAllocationCallbacks* pAllocator, VkSampler* pSampler) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateSampler || !pCreateInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire))
        return disp->fp_vkCreateSampler(device, pCreateInfo, pAllocator, pSampler);
    VkSamplerCreateInfo modified = *pCreateInfo;
    {
        auto& state = VulkanLayerState::Get();

        bool specialReduction = false;
        for (const VkBaseInStructure* node = reinterpret_cast<const VkBaseInStructure*>(modified.pNext); node;
             node = node->pNext) {
            if (node->sType == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO) {
                const auto* reduction = reinterpret_cast<const VkSamplerReductionModeCreateInfo*>(node);
                specialReduction = reduction->reductionMode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
                break;
            }
        }
        const auto isMaterialAddress = [](VkSamplerAddressMode mode) {
            return mode == VK_SAMPLER_ADDRESS_MODE_REPEAT || mode == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        };
        const bool materialAddress = isMaterialAddress(modified.addressModeU) &&
                                     isMaterialAddress(modified.addressModeV) &&
                                     isMaterialAddress(modified.addressModeW);
        const bool borderAddress = modified.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                   modified.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                   modified.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        const bool mipmapped = modified.maxLod > 0.0f && modified.minLod < modified.maxLod;
        const bool linearMinMag = modified.minFilter == VK_FILTER_LINEAR && modified.magFilter == VK_FILTER_LINEAR;
        const bool standardMinMag =
            (modified.minFilter == VK_FILTER_NEAREST || modified.minFilter == VK_FILTER_LINEAR) &&
            (modified.magFilter == VK_FILTER_NEAREST || modified.magFilter == VK_FILTER_LINEAR);
        ce::vulkan_sampler_policy::Input policyInput = {};
        policyInput.mipmapped = mipmapped;
        policyInput.comparison = modified.compareEnable != VK_FALSE;
        policyInput.specialReduction = specialReduction;
        policyInput.borderAddress = borderAddress;
        policyInput.unnormalizedCoordinates = modified.unnormalizedCoordinates != VK_FALSE;
        policyInput.standardMinMag = standardMinMag;
        policyInput.linearMinMag = linearMinMag;
        policyInput.materialAddress = materialAddress;
        policyInput.aggressive = state.IsAggressiveSamplerOverride();
        const ce::vulkan_sampler_policy::Decision policy = ce::vulkan_sampler_policy::Classify(policyInput);

        if (policy.allowAnisotropy) {
            // Anisotropic filtering override
            if (state.IsAnisotropyOverrideActive()) {
                const VkBool32 originalEnable = modified.anisotropyEnable;
                const float originalValue = modified.maxAnisotropy;
                uint32_t maxAniso = state.GetMaxAnisotropy();
                if (maxAniso <= 1) {
                    // "off" - disable anisotropic filtering
                    modified.anisotropyEnable = VK_FALSE;
                    modified.maxAnisotropy = 1.0f;
                } else if (disp->samplerAnisotropyEnabled) {
                    modified.anisotropyEnable = VK_TRUE;
                    modified.maxAnisotropy =
                        std::min(static_cast<float>(maxAniso), std::max(1.0f, disp->maxSamplerAnisotropy));
                } else {
                    static std::atomic<int> s_anisotropyFeatureLogCount{0};
                    if (s_anisotropyFeatureLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
                        LayerLog(
                            "Vulkan sampler: forced AF skipped because samplerAnisotropy was not enabled at "
                            "vkCreateDevice");
                    }
                }
                if ((modified.anisotropyEnable != originalEnable || modified.maxAnisotropy != originalValue) &&
                    (maxAniso <= 1 || disp->samplerAnisotropyEnabled)) {
                    static std::atomic<int> s_anisotropyAppliedLogCount{0};
                    if (s_anisotropyAppliedLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
                        LayerLog(
                            "Vulkan sampler: forced AF applied enable=%u/%.1fx -> %u/%.1fx "
                            "(requested=%ux deviceMax=%.1fx)",
                            originalEnable, originalValue, modified.anisotropyEnable, modified.maxAnisotropy,
                            maxAniso, disp->maxSamplerAnisotropy);
                    }
                }
            }

            // Mip bias override with mode support
            const ce::mip_bias::Limits biasLimits = state.GetMipBiasLimits();
            if (state.IsForceMipBiasClampEnabled()) {
                modified.mipLodBias = 0.0f;
            } else if (state.IsMipBiasOverrideActive() || biasLimits.Active()) {
                const float originalBias = pCreateInfo->mipLodBias;
                if (state.IsMipBiasOverrideActive()) {
                    float userBias = state.GetMipLodBias();
                    const char* mode = state.GetMipBiasMode();

                    if (strcmp(mode, "offset") == 0) {
                        modified.mipLodBias = originalBias + userBias;
                    } else if (strcmp(mode, "base") == 0) {
                        if (originalBias >= 0.0f)
                            modified.mipLodBias = originalBias;
                        else
                            modified.mipLodBias = originalBias + userBias;
                    } else {
                        // "strict" - absolute override
                        modified.mipLodBias = userBias;
                    }
                }
                // The bounds come last, so they hold whatever produced the value.
                const float preLimitBias = modified.mipLodBias;
                modified.mipLodBias = ce::mip_bias::ApplyLimits(modified.mipLodBias, biasLimits);
                if (modified.mipLodBias != preLimitBias) {
                    static std::atomic<int> s_biasLimitLogCount{0};
                    const int logIndex = s_biasLimitLogCount.fetch_add(1, std::memory_order_relaxed);
                    if (logIndex < 24) {
                        LayerLog("Vulkan sampler: mip bias limited app=%.2f %.2f->%.2f (#%d)", originalBias,
                                 preLimitBias, modified.mipLodBias, logIndex + 1);
                    }
                }

                const float maxBias = disp->maxSamplerLodBias > 0.0f ? disp->maxSamplerLodBias : 16.0f;
                modified.mipLodBias = std::clamp(modified.mipLodBias, -maxBias, maxBias);
            }
        }

        const ce::mip_mapping::Mode mipMode = ce::mip_mapping::ParseMode(state.GetMipMapping());
        if (ce::mip_mapping::IsExplicit(mipMode)) {
            static std::atomic<int> s_mipAppliedLogCount{0};
            static std::atomic<int> s_mipSkippedLogCount{0};
            if (policy.allowMipMapping) {
                if (mipMode == ce::mip_mapping::Mode::Nearest) {
                    modified.minFilter = VK_FILTER_NEAREST;
                    modified.magFilter = VK_FILTER_NEAREST;
                    modified.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                } else {
                    modified.minFilter = VK_FILTER_LINEAR;
                    modified.magFilter = VK_FILTER_LINEAR;
                    modified.mipmapMode = mipMode == ce::mip_mapping::Mode::Trilinear
                                              ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                              : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                }
                const int logIndex = s_mipAppliedLogCount.fetch_add(1, std::memory_order_relaxed);
                if (logIndex < 24) {
                    LayerLog("Vulkan sampler: mip override mode=%s min=%d mag=%d mip=%d (#%d)",
                             state.GetMipMapping(), static_cast<int>(modified.minFilter),
                             static_cast<int>(modified.magFilter), static_cast<int>(modified.mipmapMode), logIndex + 1);
                }
            } else {
                const int logIndex = s_mipSkippedLogCount.fetch_add(1, std::memory_order_relaxed);
                if (logIndex < 24) {
                    LayerLog("Vulkan sampler: mip override mode=%s skipped reason=%s (#%d)", state.GetMipMapping(),
                             ce::vulkan_sampler_policy::ReasonName(policy.mipMappingReason), logIndex + 1);
                }
            }
        }
    }
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison) - modified is a byte copy of pCreateInfo, so padding cannot differ
    const bool changed = std::memcmp(&modified, pCreateInfo, sizeof(modified)) != 0;
    VkResult result = disp->fp_vkCreateSampler(device, &modified, pAllocator, pSampler);
    if (result != VK_SUCCESS && changed) {
        static std::atomic<int> s_fallbackLogCount{0};
        if (s_fallbackLogCount.fetch_add(1, std::memory_order_relaxed) < 10) {
            LayerLog("Vulkan sampler: overridden descriptor failed result=%d; retrying original transactionally",
                     static_cast<int>(result));
        }
        result = disp->fp_vkCreateSampler(device, pCreateInfo, pAllocator, pSampler);
    }
    return result;
}

#ifdef VK_USE_PLATFORM_WIN32_KHR
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateWin32SurfaceKHR(VkInstance instance,
                                                               const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                                               const VkAllocationCallbacks* pAllocator,
                                                               VkSurfaceKHR* pSurface) {
    InstanceDispatch* disp = VulkanLayerState::Get().GetInstanceDispatch(instance);
    if (!disp || !disp->fp_vkCreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = disp->fp_vkCreateWin32SurfaceKHR(instance, pCreateInfo, pAllocator, pSurface);
    if (res == VK_SUCCESS) {
        // The owning instance is recorded with the surface so vkDestroyInstance
        // can retire surfaces the application never destroyed explicitly.
        VulkanLayerState::Get().RegisterSurface(*pSurface, pCreateInfo->hwnd, instance);
    }
    return res;
}

// Forwarding destroy hook so the WSI bridge can retire the surface's window:
// without it, a recycled HWND value would stay authorized after the surface
// that made it a Vulkan target is gone.
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                       const VkAllocationCallbacks* pAllocator) {
    InstanceDispatch* disp = VulkanLayerState::Get().GetInstanceDispatch(instance);
    if (disp && disp->fp_vkDestroySurfaceKHR)
        disp->fp_vkDestroySurfaceKHR(instance, surface, pAllocator);
    VulkanLayerState::Get().UnregisterSurface(surface);
}
#endif

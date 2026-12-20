#include "ffx_hook_internal.h"
#include "hook/metrics/performance_metrics.h"
#include "hook/fg/fg_transition_trace.h"

#include <algorithm>

ffxReturnCode_t Hooked_ffxDestroyContext(ffxContext* ffx_hook_context, const ffxAllocationCallbacks* memCb) {
    const auto originalDestroy = ffx_hook_t_FfxDestroyContextOriginalOverride
                                     ? ffx_hook_t_FfxDestroyContextOriginalOverride
                                     : ffx_hook_g_Original_ffxDestroyContext;
    if (!originalDestroy) {
        HookLog("FFX Hook: ffxDestroyContext called but original not set!");
        return 1;  // Error
    }
    if (HookIsShuttingDown() || ffx_hook_DelegatesToForeignObserver(reinterpret_cast<void*>(originalDestroy)))
        return originalDestroy(ffx_hook_context, memCb);

    const ffxContext contextHandle = ffx_hook_context ? *ffx_hook_context : nullptr;

    // Inspect before forwarding but commit no bookkeeping changes until AMD confirms destruction succeeded.
    // This preserves callback delegation and queue ownership if the provider rejects the destroy.
    bool isFGContext = false;
    bool isFGSwapchainContext = false;
    bool isKnownContext = false;
    bool isVulkanContext = false;
    bool isVulkanFGContext = false;
    bool isStreamlineAuxiliaryContext = false;
    bool wasConfiguredForNativeFSR = false;
    uint32_t effectId = 0;
    {
        std::lock_guard<std::mutex> lock(ffx_hook_g_ContextMapMutex);
        auto it = ffx_hook_g_ContextTypeMap.find(contextHandle);
        if (it != ffx_hook_g_ContextTypeMap.end()) {
            isKnownContext = true;
            effectId = it->second;
            isVulkanContext = ffx_hook_g_VulkanContextSet.find(contextHandle) != ffx_hook_g_VulkanContextSet.end();
            isVulkanFGContext = isVulkanContext && ce::ffx_api::IsFrameGenerationEffectType(effectId);
            isFGSwapchainContext = !isVulkanContext && effectId == ffx_hook_FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN;
            isFGContext = !isVulkanContext && (effectId == ffx_hook_FFX_API_EFFECT_ID_FRAMEGENERATION ||
                                               effectId == ffx_hook_FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN);
            isStreamlineAuxiliaryContext =
                ffx_hook_g_StreamlineAuxiliaryContextSet.find(contextHandle) !=
                ffx_hook_g_StreamlineAuxiliaryContextSet.end();
            wasConfiguredForNativeFSR =
                ffx_hook_g_FrameGenerationRoutingByContext.find(contextHandle) !=
                ffx_hook_g_FrameGenerationRoutingByContext.end();
        }
    }

    // Call original
    ffxReturnCode_t result = originalDestroy(ffx_hook_context, memCb);

    bool otherEnabledEffect = false;
    bool hasRemainingSwapchainContext = false;
    bool hasRemainingNonAuxiliaryFGContext = false;
    std::unique_lock<std::mutex> transitionLock;
    if (result == ffx_hook_FFX_API_RETURN_OK) {
        transitionLock = std::unique_lock<std::mutex>(ffx_hook_g_FrameGenerationRoutingTransitionMutex);
        {
            std::lock_guard<std::mutex> lock(ffx_hook_g_ContextMapMutex);
            ffx_hook_g_ContextTypeMap.erase(contextHandle);
            ffx_hook_g_VulkanContextSet.erase(contextHandle);
            ffx_hook_g_StreamlineAuxiliaryContextSet.erase(contextHandle);
            ffx_hook_g_FrameGenerationRoutingByContext.erase(contextHandle);
            if (isFGContext && !isFGSwapchainContext) {
                otherEnabledEffect = std::any_of(ffx_hook_g_FrameGenerationRoutingByContext.begin(),
                                                 ffx_hook_g_FrameGenerationRoutingByContext.end(),
                                                 [](const auto& entry) { return entry.second.enabled; });
            }
            // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order) - accumulates remaining-context flags; order is irrelevant
            for (const auto& entry : ffx_hook_g_ContextTypeMap) {
                if (ffx_hook_g_VulkanContextSet.find(entry.first) != ffx_hook_g_VulkanContextSet.end()) {
                    continue;
                }
                if (entry.second == ffx_hook_FFX_API_EFFECT_ID_FRAMEGENERATIONSWAPCHAIN) {
                    hasRemainingSwapchainContext = true;
                    hasRemainingNonAuxiliaryFGContext = true;
                } else if (entry.second == ffx_hook_FFX_API_EFFECT_ID_FRAMEGENERATION &&
                           ffx_hook_g_StreamlineAuxiliaryContextSet.find(entry.first) ==
                               ffx_hook_g_StreamlineAuxiliaryContextSet.end()) {
                    hasRemainingNonAuxiliaryFGContext = true;
                }
            }
        }
        const bool bypassNativeFSRTeardown = ce::ffx_api::ShouldBypassNativeFSRTeardownForDestroyedContext(
            isFGSwapchainContext, isStreamlineAuxiliaryContext, wasConfiguredForNativeFSR,
            hasRemainingSwapchainContext, DX12_IsRuntimeOwnedSwapchainActiveForFrameGeneration(),
            DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire));
        if (bypassNativeFSRTeardown && isFGContext) {
            int newCount = ffx_hook_g_FGContextCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (newCount < 0) {
                ffx_hook_g_FGContextCount.store(0, std::memory_order_release);
                newCount = 0;
            }
            HookLog(
                "FFX Hook: Streamline-hosted auxiliary FFX context %p destroyed; skipping native FSR teardown "
                "(liveContexts=%d auxiliary=%d configured=%d slFG=%d)",
                contextHandle, newCount, isStreamlineAuxiliaryContext ? 1 : 0, wasConfiguredForNativeFSR ? 1 : 0,
                DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire) ? 1 : 0);
            ce::fg_session::RecordFFXContextDestroy(contextHandle, effectId, result, isFGSwapchainContext);
            return result;
        }
        if (!isVulkanContext) {
            {
                std::lock_guard<std::mutex> lock(ffx_hook_g_PresentCallbackBridgeMutex);
                ffx_hook_g_PresentCallbackBridgeKeys.erase(contextHandle);
            }
            DX12_ClearFFXPresentCallbackBridge(contextHandle);
            // A known effect context (frame generation, upscaling) presents nothing: AMD keeps presenting what its
            // swapchain context scheduled, and games destroy the FG context first. Bind the queue registration to the
            // presentation lifetime; only tearing the presentation swapchain down unregisters the queue.
            if (isFGSwapchainContext || !isKnownContext) {
                DX12_UnregisterNativeFSRSwapchainPresentationQueue(contextHandle, "FFX swapchain context destroyed");
            } else {
                HookLog("FFX Hook: effect context %p destroyed; its swapchain's presentation stays registered",
                        contextHandle);
            }
            ClearSubstituteUiReRegistrationForContext(contextHandle);
            if (isFGSwapchainContext) {
                // The protected-startup latch belongs to this swapchain context, not to the process-wide
                // FG context count: the sibling FRAMEGENERATION context survives FG toggles, so the
                // count-based teardown below never runs and the latch would quiesce CE forever.
                DX12_RetireProtectedOfficialFFXStartupForDestroyedFFXSwapchainContext(
                    "FFX frame-generation swapchain context destroyed");
            }
        }
    }

    // Only decrement if this was actually an FG context
    if (result == ffx_hook_FFX_API_RETURN_OK && isFGContext) {
        int newCount = ffx_hook_g_FGContextCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (newCount < 0) {
            ffx_hook_g_FGContextCount.store(0, std::memory_order_release);
            newCount = 0;
        }

        HookLog("FFX Hook: FG Context destroyed (liveContexts=%d)", newCount);

        const bool allNativeFSRContextsGone = (newCount == 0) || !hasRemainingNonAuxiliaryFGContext;
        const bool retireEffect = !isFGSwapchainContext && !otherEnabledEffect;
        if (retireEffect && !allNativeFSRContextsGone) {
            HookLog("FFX Hook: FSR Frame Generation effect context destroyed; presentation remains live");
            DX12_OnNativeFSRPresentCallbackRoutingConfigured(false, false, false);
            DX12_OnNativeFSRFrameGenerationConfigured(false, false);
        } else if (!isFGSwapchainContext && otherEnabledEffect && !allNativeFSRContextsGone) {
            HookLogImportant(
                "FFX Hook: Stale FSR Frame Generation effect context %p destroyed while another FG effect context "
                "remains enabled (liveContexts=%d); preserving active native FSR state",
                contextHandle, newCount);
        }

        // Signal FG deactivation when all native FSR contexts are destroyed
        if (allNativeFSRContextsGone) {
            HookLog(
                "FFX Hook: FSR Frame Generation DEACTIVATED (all contexts "
                "destroyed)");
            DX12_ClearNativeFSRStartupConfigureArming("FFX FG context destroy");
            DX12_ClearNativeFSRRuntimeOwnedTeardown("FFX FG context destroy");
            // CRITICAL: Clear the progress-resolved assumption when the FFX
            // runtime destroys all FG contexts.  This ensures that if GTA
            // subsequently recreates FG contexts (e.g. after loading a save
            // game), the stale progress-resolved latch from the initial boot
            // does not permanently block the normal overlay fallback when the
            // FFX present-callback bridge fails to fire for the new session.
            DX12_ClearOfficialFFXRuntimeOwnedPresentPathAssumption("FFX FG context destroy");
            DX12_OnNativeFSRFrameGenerationContextsDestroyed();
        }
        if (retireEffect || allNativeFSRContextsGone) {
            g_FGCompat.NotifyAuthoritativeFSRFGApiTransition(false);
            g_FGCompat.SetFSRFGActive(false);
            if (auto* perf = DXGIShared::GetPerformanceMetrics()) {
                perf->NotifyFSRFrameGenerationTransition(false, allNativeFSRContextsGone ? "ffxContextDestroy"
                                                                                         : "ffxEffectContextDestroy");
            }
            ce::fg_session::EmitFGEvent(ce::fg_session::FGEventKind::kFFXContextDestroy,
                                        "FFXHook::Hooked_ffxDestroyContext", reinterpret_cast<void*>(ffx_hook_context),
                                        nullptr, ce::fg_runtime::RuntimeMode::kOff, false, true);
        }
    } else if (result == ffx_hook_FFX_API_RETURN_OK && isVulkanFGContext) {
        HookLogImportant(
            "FFX Hook: Vulkan Frame Generation context destroyed; DXGI/DX12 teardown intentionally bypassed "
            "(context=%p)",
            contextHandle);
    } else if (result == ffx_hook_FFX_API_RETURN_OK && !isFGContext) {
        HookLog("FFX Hook: Non-FG Context destroyed");
    }

    ce::fg_session::RecordFFXContextDestroy(contextHandle, effectId, result, isFGSwapchainContext);
    return result;
}

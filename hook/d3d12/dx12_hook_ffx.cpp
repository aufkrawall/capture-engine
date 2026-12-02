#include "dx12_hook_internal.h"
#include "hook/d3d12/dx12_api_label.h"
#include "hook/runtime/hook_clock.h"
#include "hook/pacing/pacing_trace.h"
#include "dx12_hook_ffx_shared.h"

#include "hook/fg/fg_cost_probe.h"
#include "hook/overlay/overlay_gpu_timing.h"
#include "hook/present/present_callback_association.h"
#include "hook/sharpen/gamma_external_submission.h"
#include "hook/sharpen/sharpen_dxgi_format.h"
#include "hook/sharpen/sharpen_request.h"
#include "hook/fg/fg_transition_trace.h"

static bool ShouldBridgeOverlayViaFFXPresentCallback(const ce::ffx_api::CallbackDescFrameGenerationPresent* desc) {
    if (!desc) {
        return false;
    }

    const bool runtimeOwnedNativeFGPresentPath = HookHasRuntimeOwnedNativeFGPresentPath();
    const bool authoritativeFSRActive = g_FGCompat.IsFSRFGApiActive();
    const bool directFFXConfirmation = g_FGCompat.HasDirectFFXApiConfirmation();
    const auto runtimeMode = g_FGCompat.GetRuntimeMode();
    if (!ce::dx12_overlay_policy::ShouldBridgeOverlayViaFFXPresentCallback(
            runtimeOwnedNativeFGPresentPath, authoritativeFSRActive, directFFXConfirmation, runtimeMode)) {
        static std::atomic<int> s_ffxPresentBridgeSkippedNoEvidenceLogCount{0};
        const int logCount = s_ffxPresentBridgeSkippedNoEvidenceLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge skipped overlay because no authoritative native FSR evidence is "
                "active (runtimeOwnedNativePath=%d apiFSR=%d directFFX=%d runtime=%s frameId=%llu log=%d)",
                runtimeOwnedNativeFGPresentPath ? 1 : 0, authoritativeFSRActive ? 1 : 0, directFFXConfirmation ? 1 : 0,
                ce::fg_runtime::GetRuntimeModeName(runtimeMode), static_cast<unsigned long long>(desc->frameID),
                logCount + 1);
        }
        return false;
    }

    if (!desc->device || !desc->commandList || !desc->outputSwapChainBuffer.resource) {
        static std::atomic<int> s_ffxPresentBridgeInvalidDescLogCount{0};
        const int logCount = s_ffxPresentBridgeInvalidDescLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge skipped overlay because callback resources are incomplete "
                "(device=%p cmdList=%p output=%p frameId=%llu log=%d)",
                desc->device, desc->commandList, desc->outputSwapChainBuffer.resource,
                static_cast<unsigned long long>(desc->frameID), logCount + 1);
        }
        return false;
    }

    if (!g_IPC) {
        static std::atomic<int> s_ffxPresentBridgeNoIPCLogCount{0};
        const int logCount = s_ffxPresentBridgeNoIPCLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge skipped overlay because IPC is not connected "
                "(frameId=%llu log=%d)",
                static_cast<unsigned long long>(desc->frameID), logCount + 1);
        }
        return false;
    }

    SharedMemoryLayout* shm = g_IPC->GetSharedMem();
    if (!shm) {
        static std::atomic<int> s_ffxPresentBridgeNoSharedMemLogCount{0};
        const int logCount = s_ffxPresentBridgeNoSharedMemLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge skipped overlay because shared memory is unavailable "
                "(frameId=%llu log=%d)",
                static_cast<unsigned long long>(desc->frameID), logCount + 1);
        }
        return false;
    }

    const OverlayConfig cfg = GetActiveDX12OverlayConfig(shm);
    if (!cfg.showOverlay) {
        static std::atomic<int> s_ffxPresentBridgeOverlayHiddenLogCount{0};
        const int logCount = s_ffxPresentBridgeOverlayHiddenLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLog(
                "DX12: FFX present callback bridge skipped overlay because overlay is hidden "
                "(frameId=%llu log=%d)",
                static_cast<unsigned long long>(desc->frameID), logCount + 1);
        }
        return false;
    }

    return true;
}

D3D12_RESOURCE_STATES GetDX12StateFromFFXResourceState(uint32_t state) {
    D3D12_RESOURCE_STATES dx12State = static_cast<D3D12_RESOURCE_STATES>(0);

    if (state & ce::ffx_api::kResourceStateUnorderedAccess) {
        dx12State |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    }
    if (state & ce::ffx_api::kResourceStateComputeRead) {
        dx12State |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (state & ce::ffx_api::kResourceStatePixelRead) {
        dx12State |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    if (state & ce::ffx_api::kResourceStateCopySrc) {
        dx12State |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (state & ce::ffx_api::kResourceStateCopyDest) {
        dx12State |= D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (state & ce::ffx_api::kResourceStateIndirectArgument) {
        dx12State |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }
    if (state & ce::ffx_api::kResourceStatePresent) {
        dx12State |= D3D12_RESOURCE_STATE_PRESENT;
    }
    if (state & ce::ffx_api::kResourceStateRenderTarget) {
        dx12State |= D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    if (state & ce::ffx_api::kResourceStateDepthAttachment) {
        dx12State |= D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }

    return dx12State == static_cast<D3D12_RESOURCE_STATES>(0) ? D3D12_RESOURCE_STATE_COMMON : dx12State;
}

bool DX12_ResolveRuntimeOwnedOverlayTargetHDRState(DXGI_FORMAT format) {
    const bool cachedHDRStateValid = dx12_hook_g_LastKnownSwapchainHDRStateValid.load(std::memory_order_acquire);
    const bool cachedHDRState = dx12_hook_g_LastKnownSwapchainIsHDR.load(std::memory_order_acquire);
    const int cachedColorSpace = dx12_hook_g_LastKnownSwapchainColorSpace.load(std::memory_order_acquire);
    const bool resolvedHDR = ce::dx12_overlay_policy::ResolveRuntimeOwnedCallbackHDRStateFromCachedState(
        static_cast<int>(format), cachedHDRStateValid, cachedHDRState);

    if (ce::dx12_overlay_policy::IsPresentationContractDependentFormat(static_cast<int>(format))) {
        static std::atomic<int> s_ffxPresentCachedHDRLogCount{0};
        const int logCount = s_ffxPresentCachedHDRLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || !cachedHDRStateValid) {
            HookLogImportant(
                "DX12: Runtime-owned overlay target using cached presentation HDR state "
                "(fmt=%d cachedValid=%d cachedHDR=%d cachedColorSpace=%d resolvedHDR=%d)",
                static_cast<int>(format), cachedHDRStateValid ? 1 : 0, cachedHDRState ? 1 : 0, cachedColorSpace,
                resolvedHDR ? 1 : 0);
        }
    }

    return resolvedHDR;
}

void DX12_TryCacheRuntimeOwnedCallbackHDRStateFromSwapchain(void* swapChain) {
    auto* dxgiSwapChain = static_cast<IDXGISwapChain*>(swapChain);
    if (!dxgiSwapChain || !IsReadableSwapchainPointer(dxgiSwapChain) ||
        !IsReadableSwapchainPointer(reinterpret_cast<const void*>(*(void***)dxgiSwapChain))) {
        return;
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(dxgiSwapChain->GetDesc(&desc))) {
        return;
    }

    int outputColorSpace = -1;
    bool presentationContractSupported = false;
    const bool isActualHDR = ResolveSwapchainOutputHDRState(
        dxgiSwapChain, desc.BufferDesc.Format, nullptr, &outputColorSpace,
        &presentationContractSupported);
    DX12_LogRuntimeOwnedCallbackHDRSourceChange(desc.BufferDesc.Format, outputColorSpace,
                                                presentationContractSupported, isActualHDR);
    UpdateLastKnownSwapchainHDRStateCache(desc.BufferDesc.Format, isActualHDR, outputColorSpace,
                                          presentationContractSupported);

    // Cache backbuffer geometry for the no-callback FSR FG UI-resource substitution path: CE sizes its own
    // substitute UI texture to the backbuffer and uses these dims to tell a usable game UI texture apart from
    // a degenerate placeholder (GTA's 1x1). Logged on first capture / on change so a GTA run shows the size.
    if (desc.BufferDesc.Width != 0 && desc.BufferDesc.Height != 0) {
        const uint32_t prevW = dx12_hook_g_NoCallbackBackbufferWidth.exchange(desc.BufferDesc.Width, std::memory_order_acq_rel);
        const uint32_t prevH = dx12_hook_g_NoCallbackBackbufferHeight.exchange(desc.BufferDesc.Height, std::memory_order_acq_rel);
        dx12_hook_g_NoCallbackBackbufferFormat.store(static_cast<uint32_t>(desc.BufferDesc.Format), std::memory_order_release);
        if (prevW != desc.BufferDesc.Width || prevH != desc.BufferDesc.Height) {
            HookLogImportant(
                "DX12: Cached no-callback FSR FG backbuffer geometry %ux%u fmt=%d (prev %ux%u) — sizes the CE "
                "substitute UI texture / classifies the game's registered UI texture",
                desc.BufferDesc.Width, desc.BufferDesc.Height, static_cast<int>(desc.BufferDesc.Format), prevW, prevH);
        }
    }
}

void TransitionResourceIfNeeded(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* resource,
                                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (!cmdList || !resource || before == after) {
        return;
    }

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &barrier);
}

void CopyFFXPresentSourceToOutput(ID3D12GraphicsCommandList* cmdList,
                                         const ce::ffx_api::CallbackDescFrameGenerationPresent* desc) {
    if (!cmdList || !desc || !desc->currentBackBuffer.resource || !desc->outputSwapChainBuffer.resource) {
        return;
    }

    auto* source = static_cast<ID3D12Resource*>(desc->currentBackBuffer.resource);
    auto* output = static_cast<ID3D12Resource*>(desc->outputSwapChainBuffer.resource);
    const D3D12_RESOURCE_STATES sourceState = GetDX12StateFromFFXResourceState(desc->currentBackBuffer.state);
    const D3D12_RESOURCE_STATES outputState = GetDX12StateFromFFXResourceState(desc->outputSwapChainBuffer.state);

    TransitionResourceIfNeeded(cmdList, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionResourceIfNeeded(cmdList, output, outputState, D3D12_RESOURCE_STATE_COPY_DEST);
    cmdList->CopyResource(output, source);
    TransitionResourceIfNeeded(cmdList, output, D3D12_RESOURCE_STATE_COPY_DEST, outputState);
    TransitionResourceIfNeeded(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
}

bool RenderOverlayViaFFXPresentCallback(const ce::ffx_api::CallbackDescFrameGenerationPresent* desc) {
    if (!ShouldBridgeOverlayViaFFXPresentCallback(desc)) {
        return false;
    }

    if (!DX12_EnsureOverlayAdapterReadyForFFXPresentCallback(desc)) {
        return false;
    }

    auto* cmdList = static_cast<ID3D12GraphicsCommandList*>(desc->commandList);
    auto* outputResource = static_cast<ID3D12Resource*>(desc->outputSwapChainBuffer.resource);
    auto* dx12Device = static_cast<ID3D12Device*>(desc->device);
    if (!cmdList || !outputResource || !dx12Device) {
        return false;
    }

    const GraphOutputContext graphOutput = NextGraphOutput();
    auto renderOverlayToResource = [&](ID3D12Resource* targetResource, D3D12_RESOURCE_STATES targetState,
                                       const char* targetName) -> bool {
        if (!targetResource) {
            return false;
        }

        const D3D12_RESOURCE_DESC targetDesc = targetResource->GetDesc();
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = {};
        std::lock_guard<std::recursive_mutex> lock(dx12_hook_g_OverlayMutex);
        if (!dx12_hook_g_FFXPresentRtvHeap) {
            D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                                                      D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
            if (FAILED(dx12Device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&dx12_hook_g_FFXPresentRtvHeap)))) {
                HookLogImportant("DX12: FFX present callback failed to create RTV heap");
                return false;
            }
        }

        rtvHandle = dx12_hook_g_FFXPresentRtvHeap->GetCPUDescriptorHandleForHeapStart();
        dx12Device->CreateRenderTargetView(targetResource, nullptr, rtvHandle);

        TransitionResourceIfNeeded(cmdList, targetResource, targetState, D3D12_RESOURCE_STATE_RENDER_TARGET);

        dx12_hook_g_FFXPresentOverlayAdapter.SetIPCClient(g_IPC);
        if (auto* perf = DXGIShared::GetPerformanceMetrics()) {
            dx12_hook_g_FFXPresentOverlayAdapter.SetMetrics(perf);
        }
        dx12_hook_g_FFXPresentOverlayAdapter.SetGraphicsAPI(Dx12OverlayApiLabel().c_str());
        dx12_hook_g_FFXPresentOverlayAdapter.SetDX12RenderTarget(cmdList, reinterpret_cast<void*>(rtvHandle.ptr));
        dx12_hook_g_FFXPresentOverlayAdapter.RenderOverlay(static_cast<int>(targetDesc.Width),
                                                           static_cast<int>(targetDesc.Height), graphOutput);

        TransitionResourceIfNeeded(cmdList, targetResource, D3D12_RESOURCE_STATE_RENDER_TARGET, targetState);

        static std::atomic<int> s_ffxPresentTargetLogCount{0};
        const int targetLogCount = s_ffxPresentTargetLogCount.fetch_add(1, std::memory_order_relaxed);
        if (targetLogCount < 20 || (targetLogCount % 600) == 0) {
            HookLog("DX12: FFX present callback rendered overlay target=%s resource=%p frameId=%llu generated=%d",
                    targetName ? targetName : "unknown", targetResource, static_cast<unsigned long long>(desc->frameID),
                    desc->isGeneratedFrame ? 1 : 0);
        }
        return true;
    };

    const D3D12_RESOURCE_STATES outputState = GetDX12StateFromFFXResourceState(desc->outputSwapChainBuffer.state);
    const bool renderedOutput = renderOverlayToResource(outputResource, outputState, "output");
    // The runtime presents this output next on this thread: a clean copy a third-party overlay's draw triggers
    // there already carries CE's overlay.
    if (renderedOutput)
        ce::dx12_pre_third_party_capture::NoteOwnOverlayOnNextPresentedFrame();
    if (!renderedOutput) {
        return false;
    }

    const bool fsrApiActive = g_FGCompat.IsFSRFGApiActive();
    const bool nativeFSRSuspended =
        dx12_hook_g_ExplicitNativeFSROffPendingRuntimeOwnedTeardown.load(std::memory_order_acquire) && !fsrApiActive;
    auto* currentResource = static_cast<ID3D12Resource*>(desc->currentBackBuffer.resource);
    const bool mirrorToCurrent = ce::dx12_overlay_policy::ShouldMirrorFFXPresentCallbackOverlayToCurrentBackBuffer(
        desc->isGeneratedFrame != 0, currentResource != nullptr, outputResource != nullptr,
        currentResource != nullptr && currentResource != outputResource, nativeFSRSuspended);
    bool renderedCurrent = false;
    if (mirrorToCurrent && !ce::fg_cost_probe::Active(ce::fg_cost_probe::kBridgeMirrorOff)) {
        renderedCurrent = renderOverlayToResource(
            currentResource, GetDX12StateFromFFXResourceState(desc->currentBackBuffer.state), "current-backbuffer");
    }

    static std::atomic<int> s_ffxPresentOverlayLogCount{0};
    const int logCount = s_ffxPresentOverlayLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 20 || (logCount % 300) == 0) {
        const auto runtimeMode = g_FGCompat.GetRuntimeMode();
        HookLogImportant(
            "DX12: FFX present callback rendered overlay on runtime-owned FSR path (generated=%d frameId=%llu "
            "output=%p current=%p mirroredCurrent=%d fsrApiActive=%d suspended=%d runtime=%s)",
            desc->isGeneratedFrame ? 1 : 0, static_cast<unsigned long long>(desc->frameID), outputResource,
            currentResource, renderedCurrent ? 1 : 0, fsrApiActive ? 1 : 0, nativeFSRSuspended ? 1 : 0,
            ce::fg_runtime::GetRuntimeModeName(runtimeMode));
    }
    if (nativeFSRSuspended) {
        static std::atomic<int> s_ffxPresentSuspendedRenderLogCount{0};
        const int suspendedLogCount = s_ffxPresentSuspendedRenderLogCount.fetch_add(1, std::memory_order_relaxed);
        if (suspendedLogCount < 20 || (suspendedLogCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback rendered overlay during native-FSR suspension "
                "(generated=%d frameId=%llu output=%p current=%p mirroredCurrent=%d log=%d)",
                desc->isGeneratedFrame ? 1 : 0, static_cast<unsigned long long>(desc->frameID), outputResource,
                currentResource, renderedCurrent ? 1 : 0, suspendedLogCount + 1);
        }
    }

    return true;
}

void DX12_OnNativeFSRPresentCallbackRoutingConfigured(bool enabled, bool bridgeActive, bool appCallbackProvided) {
    DX12_ResetBelowForeignChainFSRTopmostSubmitProof("native FSR callback routing changed");
    DX12_ClearNoCallbackFSRTopmostBatchAfterComposedFrames("native FSR callback routing changed");
    const bool previousInternalNoCallbackComposition =
        dx12_hook_g_NativeFSRInternalNoCallbackComposition.load(std::memory_order_acquire);
    const bool runtimeOwnsLivePresentPath = dx12_hook_g_FGRuntimeOwnsSwapchain || HookHasRuntimeOwnedNativeFGPresentPath();
    const bool retainedNoCallbackSuspension =
        ce::dx12_overlay_policy::ShouldRetainNativeFSRInternalNoCallbackCompositionForDisabledConfigure(
            enabled, bridgeActive, appCallbackProvided, previousInternalNoCallbackComposition,
            runtimeOwnsLivePresentPath);
    const bool internalNoCallbackComposition =
        (enabled && !bridgeActive && !appCallbackProvided) || retainedNoCallbackSuspension;
    dx12_hook_g_FFXPresentCallbackBridgeExpected.store(bridgeActive, std::memory_order_release);
    dx12_hook_g_NativeFSRInternalNoCallbackComposition.store(internalNoCallbackComposition, std::memory_order_release);
    if (!bridgeActive) {
        dx12_hook_g_LastFFXPresentCallbackTickMs.store(0, std::memory_order_release);
        ResetFFXPresentCallbackFirstStallDetection();
    }

    if (retainedNoCallbackSuspension) {
        static std::atomic<int> s_retainedNoCallbackSuspensionLogCount{0};
        const int retainLogCount = s_retainedNoCallbackSuspensionLogCount.fetch_add(1, std::memory_order_relaxed);
        if (retainLogCount < 20 || (retainLogCount % 300) == 0) {
            HookLogImportant(
                "DX12: Native FSR suspension retains internal no-callback composition route — normal overlay "
                "rendering stays allowed on the runtime-owned swapchain queue (runtime=%s scQueue=%p origGame=%p "
                "fgOwned=%d log=%d)",
                ce::fg_runtime::GetRuntimeModeName(g_FGCompat.GetRuntimeMode()), dx12_hook_g_SwapchainQueue, dx12_hook_g_OriginalGameQueue,
                dx12_hook_g_FGRuntimeOwnsSwapchain ? 1 : 0, retainLogCount + 1);
        }
    }

    static std::atomic<int> s_nativeFSRCallbackRoutingLogCount{0};
    const int logCount = s_nativeFSRCallbackRoutingLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 30 || (logCount % 300) == 0 || internalNoCallbackComposition) {
        HookLogImportant(
            "DX12: Native FSR present routing configured (enabled=%d bridgeActive=%d appCallback=%d "
            "internalNoCallback=%d retainedNoCallbackSuspension=%d runtime=%s scQueue=%p origGame=%p log=%d)",
            enabled ? 1 : 0, bridgeActive ? 1 : 0, appCallbackProvided ? 1 : 0, internalNoCallbackComposition ? 1 : 0,
            retainedNoCallbackSuspension ? 1 : 0, ce::fg_runtime::GetRuntimeModeName(g_FGCompat.GetRuntimeMode()),
            dx12_hook_g_SwapchainQueue, dx12_hook_g_OriginalGameQueue, logCount + 1);
    }
}

void DX12_OnNativeFSRFrameGenerationContextsDestroyed() {
    DX12_ResetBelowForeignChainFSRTopmostSubmitProof("native FSR contexts destroyed");
    ForceClearNativeFSRInternalNoCallbackComposition("native FSR contexts destroyed");
    DX12_UnregisterNativeFSRSwapchainPresentationQueue(nullptr, "all native FSR contexts destroyed");
    // The destroyed contexts are the strong half of the "stronger off signal":
    // the next GAME-created swapchain ends the runtime-owned teardown.
    dx12_hook_g_NativeFSRContextsDestroyedAwaitingGameSwapchain.store(true, std::memory_order_release);
    DX12_OnNativeFSRPresentCallbackRoutingConfigured(false, false, false);
    g_RenderWatchdog.SetRuntimePresentationMonitor(false);
    ClearExplicitNativeFSROffPendingRuntimeOwnedTeardown();
    static std::atomic<int> s_nativeFSRContextsDestroyedLogCount{0};
    const int logCount = s_nativeFSRContextsDestroyedLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 20 || (logCount % 300) == 0) {
        HookLogImportant(
            "DX12: Native FSR contexts destroyed; cleared callback routing and runtime presentation monitor "
            "(runtime=%s scQueue=%p origGame=%p log=%d)",
            ce::fg_runtime::GetRuntimeModeName(g_FGCompat.GetRuntimeMode()), dx12_hook_g_SwapchainQueue, dx12_hook_g_OriginalGameQueue,
            logCount + 1);
    }
}

void DX12_OnNativeFSRFrameGenerationConfigured(bool enabled, bool retainedPresentCallbackBridge) {
    static std::atomic<int> s_nativeFSROffRuntimeTeardownLogCount{0};
    DX12_ResetBelowForeignChainFSRTopmostSubmitProof(
        enabled ? "native FSR epoch enabled" : "native FSR epoch disabled");
    if (enabled) {
        g_RenderWatchdog.SetRuntimePresentationMonitor(true);
        s_nativeFSROffRuntimeTeardownLogCount.store(0, std::memory_order_release);
        g_FGCompat.SetFSRFGSupportPresent(true);
        g_FGCompat.SetFSRFGMultiplier(2);
        g_FGCompat.SetFSRFGActive(true);
        ClearExplicitNativeFSROffPendingRuntimeOwnedTeardown();
        // A fresh enabled configure starts a new FSR session; stale
        // off/destroy recovery evidence must not leak into it.
        dx12_hook_g_NativeFSRContextsDestroyedAwaitingGameSwapchain.store(false, std::memory_order_release);
        dx12_hook_g_PostNativeFSROffGameSwapchainRecoveryQueue.store(nullptr, std::memory_order_release);
        dx12_hook_g_ExactGameSwapchainRecoverySwapchain.store(nullptr, std::memory_order_release);
        dx12_hook_g_PostDLSSOffAuthoritativeNormalReturnSwapchain.store(nullptr, std::memory_order_release);
        dx12_hook_g_PrewarmedPostSLHandoffSwapchain.store(nullptr, std::memory_order_release);
        char deferredModulePath[MAX_PATH] = {};
        ID3D12CommandQueue* deferredQueue =
            ConsumeDeferredOfficialFFXTakeoverSideEffects(deferredModulePath, sizeof(deferredModulePath));
        const bool protectedOfficialStartup =
            dx12_hook_g_ProtectedOfficialFFXStartupSwapchainPending.exchange(false, std::memory_order_acq_rel);
        if (protectedOfficialStartup) {
            ResetProtectedOfficialFFXStartupProgressCounters();
        }
        if (deferredQueue) {
            HookLogImportant(
                "DX12: Finalizing staged official FFX takeover after enabled ffxConfigure "
                "(queue=%p module=%s)",
                deferredQueue, deferredModulePath[0] ? deferredModulePath : "unknown");
            ApplyAuthoritativeFFXTakeoverSideEffects(
                deferredQueue, deferredModulePath[0] ? deferredModulePath : "official FFX runtime",
                "native FSR enabled configure");
            deferredQueue->Release();
        } else if (protectedOfficialStartup) {
            HookLogImportant(
                "DX12: Finalizing protected official FFX startup pass-through after enabled ffxConfigure "
                "(no queue captured before configure)");
            ApplyAuthoritativeFFXTakeoverSideEffects(nullptr, "official FFX runtime",
                                                     "native FSR enabled configure after protected pass-through");
        }
        SetNativeFSRStartupConfigureArmingPending(false, "native FSR enabled configure");
        ce::fg_session::EmitFGEvent(ce::fg_session::FGEventKind::kNativeFSRConfigureOn,
                                    "DX12_OnNativeFSRFrameGenerationConfigured", nullptr, nullptr,
                                    ce::fg_runtime::RuntimeMode::kFSRFG, true, true);
        return;
    }

    const bool runtimeOwnedTeardownStillActive =
        ce::dx12_overlay_policy::ShouldPreserveRuntimeOwnedNativeFGPresentPathAfterDisabledConfigure(
            dx12_hook_g_FGRuntimeOwnsSwapchain, HookHasRuntimeOwnedNativeFGPresentPath(), retainedPresentCallbackBridge,
            g_FGCompat.HasDirectFFXApiConfirmation());
    g_RenderWatchdog.SetRuntimePresentationMonitor(runtimeOwnedTeardownStillActive);
    SetNativeFSRStartupConfigureArmingPending(false, "native FSR disabled configure");
    ClearDeferredOfficialFFXTakeoverSideEffects("native FSR disabled configure");
    ClearProtectedOfficialFFXStartupSwapchainPending("native FSR disabled configure");
    ClearOfficialFFXRuntimeOwnedPresentPathAssumption("native FSR disabled configure");
    dx12_hook_g_ExplicitNativeFSROffPendingRuntimeOwnedTeardown.store(runtimeOwnedTeardownStillActive, std::memory_order_release);
    if (runtimeOwnedTeardownStillActive) {
        const int logCount = s_nativeFSROffRuntimeTeardownLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: Native FSR explicitly configured FG OFF while runtime-owned swapchain teardown is still active "
                "(scQueue=%p origGame=%p cmdQ=%p retainedBridge=%d directFFX=%d log=%d)",
                dx12_hook_g_SwapchainQueue, dx12_hook_g_OriginalGameQueue, g_CommandQueue.load(std::memory_order_acquire),
                retainedPresentCallbackBridge ? 1 : 0, g_FGCompat.HasDirectFFXApiConfirmation() ? 1 : 0, logCount + 1);
        }
    }
    ce::fg_session::EmitFGEvent(ce::fg_session::FGEventKind::kNativeFSRConfigureOff,
                                "DX12_OnNativeFSRFrameGenerationConfigured", nullptr, nullptr,
                                ce::fg_runtime::RuntimeMode::kOff, false, true);
}

uint32_t DX12_RenderOverlayViaFFXPresentCallback(ce::ffx_api::CallbackDescFrameGenerationPresent* desc, void* userCtx) {
    const auto bridge = DX12_ResolveFFXPresentCallbackBridge(userCtx);
    const auto originalCallback = bridge.originalCallback;
    void* originalUserContext = bridge.originalUserContext;
    if (HookIsShuttingDown()) {
        return originalCallback && originalCallback != &DX12_RenderOverlayViaFFXPresentCallback
                   ? originalCallback(desc, originalUserContext)
                   : 0;
    }

    ce::fg_session::RecordFFXCallbackArrival(userCtx, desc ? desc->frameID : 0,
                                             desc && desc->isGeneratedFrame, bridge.installed);
    if (!bridge.installed) {
        return 0;
    }
    dx12_hook_g_LastFFXPresentCallbackTickMs.store(ce::hook_clock::TickCount64(), std::memory_order_release);

    // This bridge runs once per displayed output frame, so anything it adds is
    // multiplied by the frame-generation factor. Time it against the runtime
    // callback it wraps, and report the split rather than leaving CE's share to
    // be inferred from a frame-rate A/B.
    const int64_t bridgeEnterUs = PerfLogger::GetQpcUs();
    ce::pacing_trace::Record(ce::pacing_trace::Kind::CallbackBegin, desc ? desc->frameID : 0,
        desc ? desc->commandList : nullptr, 0, 0, 0, desc && desc->isGeneratedFrame ? 1u : 0u, bridgeEnterUs);
    int64_t wrappedCallUs = 0;
    auto costScope = ce::make_scope_guard([&]() {
        const auto exitUs = PerfLogger::GetQpcUs();
        DX12_ObserveFFXPresentCallbackCost(exitUs - bridgeEnterUs, wrappedCallUs);
        ce::pacing_trace::Record(ce::pacing_trace::Kind::CallbackEnd, desc ? desc->frameID : 0,
            desc ? desc->commandList : nullptr, exitUs - bridgeEnterUs, wrappedCallUs, 0,
            desc && desc->isGeneratedFrame ? 1u : 0u, exitUs);
        // The runtime presents this frame from this thread moments later. Staging
        // it here is what lets the health line measure screen time from the
        // callback rather than only from Present.
        // The frame ID is what lets the PC-latency correlator name the game
        // frame behind each displayed output instead of counting toward it.
        ce::present_association::NoteCallbackEnd(
            exitUs, desc && desc->isGeneratedFrame,
            desc ? ce::present_association::GeneratorFrameToken(desc->frameID) : 0);
    });

    static thread_local int s_ffxPresentCallbackDepth = 0;
    if (s_ffxPresentCallbackDepth > 0) {
        static std::atomic<int> s_recursiveCallbackLogCount{0};
        const int logCount = s_recursiveCallbackLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: Suppressing recursive FFX present-callback bridge entry "
                "(depth=%d frameId=%llu userCtx=%p log=%d)",
                s_ffxPresentCallbackDepth, desc ? static_cast<unsigned long long>(desc->frameID) : 0ULL, userCtx,
                logCount + 1);
        }
        return 0;
    }

    struct CallbackDepthGuard {
        int& depth;
        explicit CallbackDepthGuard(int& d) : depth(d) {
            ++depth;
        }
        ~CallbackDepthGuard() {
            --depth;
        }
    } depthGuard(s_ffxPresentCallbackDepth);

    uint32_t result = 0;
    if (originalCallback) {
        if (originalCallback == &DX12_RenderOverlayViaFFXPresentCallback) {
            static std::atomic<int> s_selfOriginalCallbackLogCount{0};
            const int logCount = s_selfOriginalCallbackLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "DX12: FFX present-callback bridge original was CE bridge; skipping recursive original "
                    "(frameId=%llu userCtx=%p originalUserCtx=%p log=%d)",
                    desc ? static_cast<unsigned long long>(desc->frameID) : 0ULL, userCtx, originalUserContext,
                    logCount + 1);
            }
        } else {
            const int64_t wrappedEnterUs = PerfLogger::GetQpcUs();
            result = originalCallback(desc, originalUserContext);
            wrappedCallUs = PerfLogger::GetQpcUs() - wrappedEnterUs;
        }
    }

    if (!desc) {
        return result;
    }

    if (ce::fg_cost_probe::Active(ce::fg_cost_probe::kBridgeTailOff)) {
        return result;
    }

    if (result != 0) {
        static std::atomic<int> s_ffxPresentCallbackErrorLogCount{0};
        if (s_ffxPresentCallbackErrorLogCount.fetch_add(1, std::memory_order_relaxed) < 10) {
            HookLogImportant(
                "DX12: FFX present callback bridge skipping overlay because runtime callback returned 0x%08X "
                "(frameId=%llu)",
                result, static_cast<unsigned long long>(desc->frameID));
        }
        return result;
    }

    static std::atomic<int> s_ffxPresentPremulLogCount{0};
    const bool usePremulAlpha = ce::ffx_api::ResolvePresentCallbackUsePremulAlpha(desc);
    const int premulLogCount = s_ffxPresentPremulLogCount.fetch_add(1, std::memory_order_relaxed);
    if (premulLogCount < 10) {
        HookLogImportant("DX12: FFX present callback composition contract (frameId=%llu premulAlpha=%d)",
                         static_cast<unsigned long long>(desc->frameID), usePremulAlpha ? 1 : 0);
    }

    const bool ffxCallbackHasCurrentBackBuffer = desc->currentBackBuffer.resource != nullptr;
    const bool ffxCallbackOutputDiffersFromCurrent =
        desc->currentBackBuffer.resource != desc->outputSwapChainBuffer.resource;
    const auto ffxCallbackRuntimeMode = g_FGCompat.GetRuntimeMode();
    const bool ffxRuntimeOwnsNativeFSRPresentation =
        g_FGCompat.IsFSRFGApiActive() || ce::fg_runtime::RuntimeModeUsesFSR(ffxCallbackRuntimeMode) ||
        (dx12_hook_g_FGRuntimeOwnsSwapchain && dx12_hook_g_ExplicitNativeFSROffPendingRuntimeOwnedTeardown.load(std::memory_order_acquire));

    const bool shouldComposeCurrentToOutput = ce::dx12_overlay_policy::ShouldComposeFFXPresentSourceToOutput(
        originalCallback != nullptr, ffxCallbackHasCurrentBackBuffer, ffxCallbackOutputDiffersFromCurrent);
    if (shouldComposeCurrentToOutput) {
        static std::atomic<int> s_ffxPresentComposeCopyLogCount{0};
        const int composeLogCount = s_ffxPresentComposeCopyLogCount.fetch_add(1, std::memory_order_relaxed);
        if (composeLogCount < 10 || (composeLogCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge composing current backbuffer into output because no "
                "app/default composition callback is available (frameId=%llu generated=%d runtimeOwnedNativeFSR=%d "
                "runtime=%s log=%d)",
                static_cast<unsigned long long>(desc->frameID), desc->isGeneratedFrame ? 1 : 0,
                ffxRuntimeOwnsNativeFSRPresentation ? 1 : 0, ce::fg_runtime::GetRuntimeModeName(ffxCallbackRuntimeMode),
                composeLogCount + 1);
        }
        if (ffxRuntimeOwnsNativeFSRPresentation) {
            static std::atomic<int> s_ffxComposeWedgeRiskLogCount{0};
            const int wedgeLogCount = s_ffxComposeWedgeRiskLogCount.fetch_add(1, std::memory_order_relaxed);
            if (wedgeLogCount < 20 || (wedgeLogCount % 120) == 0) {
                HookLogImportant(
                    "DX12: WARNING FFX bridge self-composing on AMD's command list for runtime-owned FSR — "
                    "ffxQuery-wedge risk (frameId=%llu generated=%d rawCurrentState=0x%X rawOutputState=0x%X "
                    "outputDiffersFromCurrent=%d log=%d)",
                    static_cast<unsigned long long>(desc->frameID), desc->isGeneratedFrame ? 1 : 0,
                    (unsigned)desc->currentBackBuffer.state, (unsigned)desc->outputSwapChainBuffer.state,
                    ffxCallbackOutputDiffersFromCurrent ? 1 : 0, wedgeLogCount + 1);
            }
        }
        auto* cmdList = static_cast<ID3D12GraphicsCommandList*>(desc->commandList);
        // Breadcrumb the self-compose path on AMD's command list for freeze attribution.
        BeginOverlayGpuBreadcrumbFrame(static_cast<ID3D12Device*>(desc->device));
        WriteOverlayGpuBreadcrumb(cmdList, kOverlayBcStart);
        CopyFFXPresentSourceToOutput(cmdList, desc);
        WriteOverlayGpuBreadcrumb(cmdList, kOverlayBcAfterRTBarrier);
    } else if (originalCallback && ffxCallbackHasCurrentBackBuffer && ffxCallbackOutputDiffersFromCurrent &&
               (desc->isGeneratedFrame || ffxRuntimeOwnsNativeFSRPresentation)) {
        static std::atomic<int> s_ffxPresentAppCompositionLogCount{0};
        const int logCount = s_ffxPresentAppCompositionLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FFX present callback bridge preserving app/default-composed runtime output "
                "(frameId=%llu generated=%d runtimeOwnedNativeFSR=%d runtime=%s log=%d)",
                static_cast<unsigned long long>(desc->frameID), desc->isGeneratedFrame ? 1 : 0,
                ffxRuntimeOwnsNativeFSRPresentation ? 1 : 0, ce::fg_runtime::GetRuntimeModeName(ffxCallbackRuntimeMode),
                logCount + 1);
        }
    }
    const bool nativeNoCallbackComposition = DX12_IsNativeFSRInternalNoCallbackCompositionActive();
    const bool belowForeignTopmostSubmitProven = DX12_ConsumeBelowForeignChainFSRTopmostSubmitProof();
    const bool completedNoCallbackTopmostBatch = DX12_IsNoCallbackFSRTopmostBatchActive();
    const bool callbackYieldsToTopmostRoute =
        ce::dx12_overlay_policy::ShouldYieldFFXPresentCallbackToTopmostRoute(
            nativeNoCallbackComposition, belowForeignTopmostSubmitProven, completedNoCallbackTopmostBatch);
    static std::atomic<bool> s_callbackYieldedToTopmostRoute{false};
    if (s_callbackYieldedToTopmostRoute.exchange(callbackYieldsToTopmostRoute, std::memory_order_acq_rel) !=
        callbackYieldsToTopmostRoute) {
        HookLogImportant(
            "[OVERLAY LAYER] FFX present-callback %s the proven topmost Present route "
            "(noCallback=%d belowForeignSubmitProven=%d finalBatchComplete=%d) — visible draw ownership moves; "
            "frame-time sampling remains independently owned by the displayed-output observer",
            callbackYieldsToTopmostRoute ? "YIELDS TO" : "RESUMES FROM", nativeNoCallbackComposition ? 1 : 0,
            belowForeignTopmostSubmitProven ? 1 : 0, completedNoCallbackTopmostBatch ? 1 : 0);
    }

    const bool probeSuppressesBridgeOverlay =
        ce::fg_cost_probe::Active(ce::fg_cost_probe::kBridgeOverlayOff) ||
        (desc->isGeneratedFrame && ce::fg_cost_probe::Active(ce::fg_cost_probe::kBridgeGeneratedFrameOverlayOff));
    // Opt-in GPU bracket around exactly the commands CE contributes to this
    // list. Every CPU span CE measures is identical between a healthy and a
    // degraded start; when this frame's commands actually execute is the one
    // thing that has never been observable from inside the process.
    const int gpuTimingSlot = ce::overlay_gpu_timing::Begin(
        static_cast<ID3D12Device*>(desc->device), static_cast<ID3D12GraphicsCommandList*>(desc->commandList),
        desc->isGeneratedFrame != 0, bridgeEnterUs);
    auto gpuTimingScope = ce::make_scope_guard([&]() {
        ce::overlay_gpu_timing::End(static_cast<ID3D12GraphicsCommandList*>(desc->commandList), gpuTimingSlot,
                                    PerfLogger::GetQpcUs());
    });
    const auto postProcessRequest = ce::sharpen::ResolveRequest(GetActiveGraphicsConfigCached());
    if (!callbackYieldsToTopmostRoute && ce::sharpen::Requested(postProcessRequest) &&
        desc->device && desc->commandList && desc->outputSwapChainBuffer.resource) {
        auto* output = static_cast<ID3D12Resource*>(desc->outputSwapChainBuffer.resource);
        const auto outputDesc = output->GetDesc();
        const bool hdr = DX12_ResolveRuntimeOwnedOverlayTargetHDRState(outputDesc.Format);
        const ce::sharpen::TargetEncoding outputEncoding = ce::sharpen::ResolveDxgiEncoding(outputDesc.Format, hdr);
        if (ce::sharpen::RequestHasWork(postProcessRequest, outputEncoding))
            NotePostProcessRouteResult(
                ce::post_process_route::RuntimeRoute::FsrCallback,
                ce::sharpen::RecordRuntimePostProcess(static_cast<ID3D12Device*>(desc->device),
                    static_cast<ID3D12GraphicsCommandList*>(desc->commandList), output,
                    GetDX12StateFromFFXResourceState(desc->outputSwapChainBuffer.state), postProcessRequest,
                    outputEncoding, true)
                    ? ce::post_process_route::PassResult::Applied
                    : ce::post_process_route::PassResult::Failed);
    }
    ce::sharpen::CollectRuntimePostProcess(!ce::sharpen::Requested(postProcessRequest));
    bool overlayDrawn = false;
    if (!callbackYieldsToTopmostRoute && !probeSuppressesBridgeOverlay && RenderOverlayViaFFXPresentCallback(desc)) {
        NoteDX12OverlayRendered(DX12OverlayRenderRoute::kFFXPresentCallback);
        NoteDX12FFXCallbackOverlayOutput(desc->outputSwapChainBuffer.resource);
        overlayDrawn = true;
    }
    // A hidden/yielded callback has no CE GPU work to breadcrumb. Keeping MARKER_OUT writes here
    // would still modify AMD's list and make an in-process visibility comparison inconclusive.
    if (overlayDrawn || shouldComposeCurrentToOutput) {
        WriteOverlayGpuBreadcrumb(static_cast<ID3D12GraphicsCommandList*>(desc->commandList), kOverlayBcAfterDraw);
        WriteOverlayGpuBreadcrumb(static_cast<ID3D12GraphicsCommandList*>(desc->commandList), kOverlayBcBeforeClose);
    }
    static thread_local int lastWorkState = -1;
    const int workState = (overlayDrawn ? 1 : 0) | (shouldComposeCurrentToOutput ? 2 : 0);
    ce::pacing_trace::Record(ce::pacing_trace::Kind::Work, desc->frameID, desc->commandList,
        workState, 0, 0, desc->isGeneratedFrame ? 1u : 0u);
    if (lastWorkState != workState) {
        HookLogImportant("[FSRCallbackWork] overlay=%d selfCompose=%d ceGpuCommands=%d frameId=%llu generated=%d",
                         overlayDrawn ? 1 : 0, shouldComposeCurrentToOutput ? 1 : 0, workState != 0 ? 1 : 0,
                         static_cast<unsigned long long>(desc->frameID), desc->isGeneratedFrame ? 1 : 0);
        lastWorkState = workState;
    }
    HookUpdatePreferredOverlayFGPublicationState(g_FGCompat.IsFGActive(), g_FGCompat.GetRuntimeMode(),
                                                 "DX12_RenderOverlayViaFFXPresentCallback");
    if (auto* perf = DXGIShared::GetPerformanceMetrics()) {
        perf->NotifyOverlayCallbackDraw(desc->isGeneratedFrame, overlayDrawn);
        DX12_UpdateFFXPresentCallbackFrameTiming(perf, ffxRuntimeOwnsNativeFSRPresentation,
                                                 callbackYieldsToTopmostRoute);
        const ce::fg_session::FGActionPlan plan = ce::fg_session::GetLatestFGActionPlan();
        ce::overlay_metrics::PublishOverlayFGMetrics(perf, plan, g_FGCompat.GetOutputFPS(), g_FGCompat.GetBaseFPS(),
                                                     g_FGCompat.GetFGMultiplier(),
                                                     "DX12_RenderOverlayViaFFXPresentCallback");
        static std::atomic<int> s_ffxCallbackFGPublishLogCount{0};
        if (s_ffxCallbackFGPublishLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
            HookLogImportant("FG publication: source=DX12_RenderOverlayViaFFXPresentCallback runtime=%s multiplier=%d",
                             ce::fg_runtime::GetRuntimeModeName(plan.publishRuntimeMode), g_FGCompat.GetFGMultiplier());
        }
    }
    return result;
}

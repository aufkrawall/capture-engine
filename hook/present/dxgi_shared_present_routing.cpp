#include "dxgi_shared_forwarded_present.h"
#include "dxgi_shared_internal.h"
#include "present_vtable_dispatch.h"
#include "hook/runtime/hook_clock.h"
#include "common/logging/log_meter.h"

namespace DXGIShared {
// Two VirtualQuery system calls per Present, on a pointer the detour has already called through by now. The first
// sight of a chain still probes it; after that a matching object and table cannot have become unreadable.
bool PresentSwapchainProbesOk(IDXGISwapChain* pSwapChain, size_t presentSlot, ce::present_probe::SwapchainProbeMemo& memo) {
    void** const table =
        ce::present_probe::ProbeSwapchainTable(pSwapChain, (presentSlot + 1) * sizeof(void*), memo, IsReadableMemory);
    return table && table[presentSlot] != nullptr;
}

void ApplyFpsLimiterBeforeBypassedFinalOutputPresent(IDXGISwapChain* pSwapChain, bool wrapperOwnsPresent,
                                                     bool callbackProvenRuntimeOutput, const char* route) {
    if (!g_IPC || wrapperOwnsPresent) {
        return;
    }
    {
        ce::present_stage_cost::StageScope limiterStage(ce::present_stage_cost::Stage::kLimiter);
        ApplyFpsLimiterStage(pSwapChain, true,
                             ce::fps_limiter_policy::ResolveBypassedFinalOutputSite(callbackProvenRuntimeOutput));
    }
    // Log only when pacing on this bypass starts or stops, so a limiter that
    // never engages on a recovered route shows up in the log.
    static std::atomic<int> s_lastLoggedLimiting{-1};
    static std::atomic<int> s_transitionLogCount{0};
    const int limiting = g_SharedFpsLimiter.IsActivelyLimiting() ? 1 : 0;
    if (s_lastLoggedLimiting.exchange(limiting, std::memory_order_relaxed) != limiting) {
        const int logCount = s_transitionLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (logCount <= 20 || (logCount % 100) == 0) {
            HookLogImportant("DetourPresent: FPS limiter %s on %s bypass (transition #%d, sc=%p, tid=0x%04lX)",
                             limiting ? "pacing" : "idle", route, logCount, (void*)pSwapChain, GetCurrentThreadId());
        }
    }
}

// The part of the routing every Present reaches once the frame-generation decisions are behind it: the swapchain
// checks, the limits that must run whichever way the Present goes on, and the routes that leave it to a CE wrapper.
HRESULT ExecuteCommonPresentRouting(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api,
                                    bool wrappedSwapchain, bool inWrapperPresent, bool* earlyReturn) {
    if (IsShuttingDown()) {
        if (IsReadableMemory(pSwapChain, sizeof(void*))) {
            *earlyReturn = true;
            return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        }
        *earlyReturn = true;
        return DXGI_ERROR_INVALID_CALL;
    }

    thread_local ce::present_probe::SwapchainProbeMemo t_probed;
    if (!PresentSwapchainProbesOk(pSwapChain, 8, t_probed)) {
        *earlyReturn = true;
        return DXGI_ERROR_INVALID_CALL;
    }

    if (!dxgi_shared_oPresentTrampoline && !dxgi_shared_oPresent) {
        HookLog("DetourPresent: No original Present function available");
        *earlyReturn = true;
        return DXGI_ERROR_INVALID_CALL;
    }

    {
        // Queue-depth waits are the limiter's: until 2026-10-18 the D3D11 one was charged to
        // startup_routing and hid there.
        ce::present_stage_cost::StageScope limiterStage(ce::present_stage_cost::Stage::kLimiter);
        // Apply SetMaximumFrameLatency override (must be BEFORE wrapper/recursive checks)
        ApplyPresentFrameLatencyOverrides(pSwapChain);

        // CPU prerender limit for D3D10/11, for all of them regardless of wrapper/vtable path. Its
        // marker is signaled after the forwarded Present (D3D11PrerenderPresentScope in DetourPresent).
        if (ShouldApplyD3D10Or11PrerenderLimit(api) && g_GraphicsOverridesActive.load(std::memory_order_acquire)) {
            float prerenderLimit = GetActivePrerenderLimit();
            if (prerenderLimit >= 0.0f) {
                ApplyPrerenderLimit(pSwapChain, prerenderLimit, api == APIType::D3D10);
            }
        }
    }

    if (wrappedSwapchain) {
        if (api == APIType::D3D12) {
            DX12_TryRenderExactPostSLOffKeepAliveBeforePresent(
                pSwapChain, "DXGIShared::DetourPresent wrapped-swapchain pass-through");
        }
        static int s_wrappedPassCount = 0;
        if (s_wrappedPassCount < 5) {
            s_wrappedPassCount++;
            HookLogImportant("DetourPresent: WRAPPED swapchain early return #%d", s_wrappedPassCount);
        }
        HRESULT wrappedHr = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        if (api == APIType::D3D12) {
            InvokeDX12FlushDeferredSignal();
        }
        if (SUCCEEDED(wrappedHr)) {
            g_SharedFpsLimiter.ApplyPostPresent();
        }
        *earlyReturn = true;
        return wrappedHr;
    }

    if (inWrapperPresent) {
        if (api == APIType::D3D12) {
            DX12_TryRenderExactPostSLOffKeepAliveBeforePresent(
                pSwapChain, "DXGIShared::DetourPresent wrapper re-entry pass-through");
        }
        static int s_inWrapperPassCount = 0;
        if (s_inWrapperPassCount < 5) {
            s_inWrapperPassCount++;
            HookLogImportant("DetourPresent: IsInWrapperPresent early return #%d", s_inWrapperPassCount);
        }
        HRESULT wrapperHr = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        if (api == APIType::D3D12) {
            InvokeDX12FlushDeferredSignal();
        }
        if (SUCCEEDED(wrapperHr)) {
            g_SharedFpsLimiter.ApplyPostPresent();
        }
        *earlyReturn = true;
        return wrapperHr;
    }
    return S_OK;
}

bool ExecuteCommonPresent1Routing(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                  const DXGI_PRESENT_PARAMETERS* pPresentParameters, APIType api, HRESULT* result) {
    if (IsShuttingDown()) {
        *result = IsReadableMemory(pSwapChain, sizeof(void*))
                      ? CallOriginalPresent1(pSwapChain, SyncInterval, Flags, pPresentParameters)
                      : DXGI_ERROR_INVALID_CALL;
        return false;
    }

    thread_local ce::present_probe::SwapchainProbeMemo t_probed;
    if (!PresentSwapchainProbesOk(pSwapChain, 22, t_probed)) {
        *result = DXGI_ERROR_INVALID_CALL;
        return false;
    }

    if (!dxgi_shared_oPresent1Trampoline && !dxgi_shared_oPresent1) {
        *result = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        return false;
    }

    ce::present_stage_cost::StageScope limiterStage(ce::present_stage_cost::Stage::kLimiter);
    // Apply SetMaximumFrameLatency override (must be BEFORE wrapper/recursive checks)
    ApplyPresentFrameLatencyOverrides(pSwapChain);

    // CPU prerender limit for D3D10/11 (dx11_hook_prerender.cpp).
    if (ShouldApplyD3D10Or11PrerenderLimit(api) && g_GraphicsOverridesActive.load(std::memory_order_acquire)) {
        float prerenderLimit = GetActivePrerenderLimit();
        if (prerenderLimit >= 0.0f) {
            ApplyPrerenderLimit(pSwapChain, prerenderLimit, api == APIType::D3D10);
        }
    }
    return true;
}

HRESULT ExecuteWrapperOwnedPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api,
                                   bool wrappedSwapchain, bool inWrapperPresent) {
    PresentInFlightScope presentInFlight;
    bool earlyReturn = false;
    return ExecuteCommonPresentRouting(pSwapChain, SyncInterval, Flags, api, wrappedSwapchain, inWrapperPresent,
                                       &earlyReturn);
}

HRESULT ExecuteStartupRouting(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                      PresentCallContext& ctx, bool* earlyReturn) {
    *earlyReturn = false;
    if (ctx.startupTopLevelCandidate) {
        // This is a runtime output even though the large gap classifies it as top-level.
        // Submit through PostSL on the prepared chain and keep the existing Present transport.
        const bool prewarmedHandoff = DX12_PrepareActiveStreamlineHandoffForOutput(pSwapChain, ctx.startupNativeDlssgOutput);
        bool expected = false;
        if (g_SharedState.streamlineStartupTopLevelPresentConsumed.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
            static std::atomic<int> s_streamlineStartupSuppressedTopLevelLogCount{0};
            int logCount = s_streamlineStartupSuppressedTopLevelLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (logCount <= 10 || (logCount % 100) == 0) {
                HookLogImportant(
                    "DetourPresent: Keeping Streamline startup-handoff Present on the normal SL route #%d "
                    "(owner=0x%04lX depth=%d expectedTid=0x%04lX currentTid=0x%04lX recentGap=1)"
                    " — top-level promotion disabled; relying on startup-policy + wrapper-progress activation",
                    logCount, ctx.presentOwner, ctx.presentDepthVal, ctx.expectedPresentThreadId, ctx.currentThreadId);
            }
        }

        if (ShouldBypassPresentForStreamlineStartupHandoffPresentOnNormalRoute(
                ctx.api == APIType::D3D12, ctx.startupTopLevelCandidate, ctx.streamlineStartupHandoffTransportRisk,
                ctx.postFSRRuntimeStartupHandoffRisk || ctx.startupHandoffSteamRisk)) {
            RefreshLivePresentHooksForSwapchainIfNeeded(pSwapChain, "Streamline startup-handoff Present");
            if (ce::dx12_overlay_policy::ShouldRetainStreamlineStartupActivationSwapchainFromStartupTransport(
                    ctx.api == APIType::D3D12, ctx.postSLConfirmedRendering)) {
                DX12_RetainStreamlineStartupActivationSwapchain(
                    pSwapChain, "DetourPresent: startup-handoff normal-route transport");
            }
            PFN_Present presentBypass = EnsurePresentBypassTrampoline();
            ForwardedPresentRecord record(presentBypass != nullptr, "Streamline startup-handoff Present");
            bool exactStartupTransportDrawn = false;
            if (prewarmedHandoff || DXGIShared::ShouldRenderExactPostSLBeforeStartupHandoffTransport(
                    ctx.api == APIType::D3D12, ctx.hadFSRFGPhase, ctx.safePostFSRBootstrapPath, ctx.streamlineFGRunning,
                    ctx.startupTopLevelCandidate, ctx.postSLConfirmedRendering)) {
                exactStartupTransportDrawn = DX12_TryRenderExactPostSLBeforeStartupHandoffPresent(
                    pSwapChain, "DetourPresent/startup-handoff-transport");
            }
            HRESULT guardedSteamHr = S_OK;
            record.BeginDownCall();
            if (TryInvokeGuardedExternalSteamOverlayPresent(pSwapChain, SyncInterval, Flags,
                                                            "Streamline startup-handoff Present", &guardedSteamHr)) {
                record.EndDownCall();
                if (SUCCEEDED(guardedSteamHr)) {
                    DX12_AccountOverlayTransportPresent(exactStartupTransportDrawn,
                                                        "streamline-startup-handoff-transport",
                                                        "DetourPresent/guarded-startup-handoff");
                }
                *earlyReturn = true;
                return ReportForwardedPresentResult(pSwapChain, SyncInterval, Flags, ctx.api, guardedSteamHr, "Present");
            }

            if (presentBypass) {
                static std::atomic<int> s_streamlineStartupHandoffBypassLogCount{0};
                int bypassCount = s_streamlineStartupHandoffBypassLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (bypassCount <= 10 || (bypassCount % 100) == 0) {
                    HookLogImportant(
                        "DetourPresent: Streamline startup-handoff normal-route bypass #%d "
                        "(hadFSR=%d runtimeOwnsSwapchain=%d transportRisk=%d fsrHandoffRisk=%d steamRisk=%d "
                        "startupPending=%d confirmed=%d settling=%d bypass=%p owner=0x%04lX depth=%d tid=0x%04lX)",
                        bypassCount, ctx.hadFSRFGPhase ? 1 : 0, ctx.runtimeOwnedSwapchainActive ? 1 : 0,
                        ctx.streamlineStartupHandoffTransportRisk ? 1 : 0, ctx.postFSRRuntimeStartupHandoffRisk ? 1 : 0,
                        ctx.startupHandoffSteamRisk ? 1 : 0, ctx.streamlineStartupHandoffPending ? 1 : 0,
                        ctx.postSLConfirmedRendering ? 1 : 0, ctx.postSLConfirmedButStartupSettling ? 1 : 0,
                        (void*)presentBypass, ctx.presentOwner, ctx.presentDepthVal, ctx.currentThreadId);
                }
                if (!exactStartupTransportDrawn) {
                    MaybeEagerDrawOverlayBeforeStreamlineStartupBypass(
                        pSwapChain, ctx.api == APIType::D3D12, ctx.streamlineFGRunning, ctx.postSLConfirmedRendering,
                        ctx.hadFSRFGPhase, ctx.explicitSetOptionsActivation, "startupHandoffNormalRoute");
                }
                const HRESULT hr =
                    record.Forward([&] { return ForwardPresentThrough(presentBypass, pSwapChain, SyncInterval, Flags); });
                if (SUCCEEDED(hr)) {
                    DX12_AccountOverlayTransportPresent(exactStartupTransportDrawn,
                                                        "streamline-startup-handoff-transport",
                                                        "DetourPresent/startup-handoff-bypass");
                }
                *earlyReturn = true;
                return ReportForwardedPresentResult(pSwapChain, SyncInterval, Flags, ctx.api, hr, "Present");
            }
        } else if (ctx.runtimeOwnedSwapchainActive) {
            if (prewarmedHandoff) {
                DX12_TryRenderExactPostSLBeforeStartupHandoffPresent(pSwapChain,
                                                                    "DetourPresent/prewarmed-handoff");
            }
            static std::atomic<int> s_streamlineStartupHandoffNormalTransportAllowedLogCount{0};
            int allowedCount =
                s_streamlineStartupHandoffNormalTransportAllowedLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (allowedCount <= 10 || (allowedCount % 100) == 0) {
                HookLogImportant(
                    "DetourPresent: Streamline startup-handoff normal-route transport allowed #%d "
                    "(hadFSR=%d runtimeOwnsSwapchain=%d transportRisk=%d fsrHandoffRisk=%d steamRisk=%d "
                    "startupPending=%d "
                    "confirmed=%d settling=%d owner=0x%04lX depth=%d tid=0x%04lX)",
                    allowedCount, ctx.hadFSRFGPhase ? 1 : 0, ctx.runtimeOwnedSwapchainActive ? 1 : 0,
                    ctx.streamlineStartupHandoffTransportRisk ? 1 : 0, ctx.postFSRRuntimeStartupHandoffRisk ? 1 : 0,
                    ctx.startupHandoffSteamRisk ? 1 : 0, ctx.streamlineStartupHandoffPending ? 1 : 0,
                    ctx.postSLConfirmedRendering ? 1 : 0, ctx.postSLConfirmedButStartupSettling ? 1 : 0, ctx.presentOwner,
                    ctx.presentDepthVal, ctx.currentThreadId);
            }
        }
    }
    const bool keepStartupPresentOnNormalRoute = DXGIShared::ShouldKeepSyntheticStartupStreamlinePresentOnNormalRoute(
        ctx.observerOnlyMode, ctx.hadFSRFGPhase, ctx.explicitSetOptionsActivation, ctx.safePostFSRBootstrapPath,
        g_SharedState.streamlineStartupTopLevelPresentConsumed.load(std::memory_order_acquire),
        ctx.callerFromStreamlineModule, ctx.postSLStartupActivationPending, ctx.postSLActiveButUnconfirmed,
        ctx.postSLConfirmedButStartupSettling, ctx.streamlineSyntheticReentrant);
    const bool stalePostFSRStartupNormalRoutePresentHookRisk =
        ctx.api == APIType::D3D12 &&
        ShouldTreatSteamDX12PresentHookChainAsStaleForPostFSRStartupNormalRoute(
            ctx.presentBypassAvailable, ctx.steamOverlayLoaded, ctx.api == APIType::D3D12, ctx.inWrapperPresent, ctx.wrappedSwapchain,
            ctx.hadFSRFGPhase, keepStartupPresentOnNormalRoute);
    const bool startupNormalRouteSteamRisk =
        ctx.staleThirdPartyPresentHookRisk || stalePostFSRStartupNormalRoutePresentHookRisk;
    const bool postFSRRuntimeStartupNormalRouteRisk =
        ctx.api == APIType::D3D12 && ctx.hadFSRFGPhase && ctx.safePostFSRBootstrapPath && keepStartupPresentOnNormalRoute;
    const bool streamlineStartupNormalRouteTransportRisk = ShouldTreatStreamlineStartupNormalRouteTransportAsUnsafe(
        ctx.api == APIType::D3D12, ctx.inWrapperPresent, ctx.wrappedSwapchain, ctx.presentBypassAvailable, ctx.callerFromStreamlineModule,
        ctx.streamlineStartupHandoffInProgress, ctx.runtimeOwnedSwapchainActive, keepStartupPresentOnNormalRoute,
        postFSRRuntimeStartupNormalRouteRisk, startupNormalRouteSteamRisk);
    if (keepStartupPresentOnNormalRoute) {
        const bool shouldInvokePostSLCallbackOnNormalRoute =
            DXGIShared::ShouldInvokePostSLCallbackWhileKeepingStreamlinePresentOnNormalRoute(
                ctx.observerOnlyMode, ctx.hadFSRFGPhase, ctx.explicitSetOptionsActivation, ctx.activeDLSSFGRuntimeSignalObserved,
                ctx.safePostFSRBootstrapPath, ctx.postSLStartupActivationPending, ctx.postSLActiveButUnconfirmed,
                ctx.postSLStartupActivationEntered, ctx.postSLConfirmedButStartupSettling, ctx.streamlineSyntheticReentrant);
        static std::atomic<int> s_streamlineSyntheticStartupNormalRouteLogCount{0};
        int logCount = s_streamlineSyntheticStartupNormalRouteLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (logCount <= 10 || (logCount % 100) == 0) {
            HookLogImportant(
                "DetourPresent: Keeping decisive synthetic Streamline startup Present on the normal SL route #%d "
                "(startupPending=%d unconfirmed=%d activationEntered=%d settling=%d callbackOnNormal=%d consumed=%d "
                "hadFSR=%d activeDLSSSignal=%d windowActive=%d tid=0x%04lX)",
                logCount, ctx.postSLStartupActivationPending ? 1 : 0, ctx.postSLActiveButUnconfirmed ? 1 : 0,
                ctx.postSLStartupActivationEntered ? 1 : 0, ctx.postSLConfirmedButStartupSettling ? 1 : 0,
                shouldInvokePostSLCallbackOnNormalRoute ? 1 : 0,
                g_SharedState.streamlineStartupTopLevelPresentConsumed.load(std::memory_order_relaxed) ? 1 : 0,
                ctx.hadFSRFGPhase ? 1 : 0, ctx.activeDLSSFGRuntimeSignalObserved ? 1 : 0,
                ctx.streamlineStartupTransitionWindowActive ? 1 : 0, ctx.currentThreadId);
        }
        const bool bypassStartupPresent = DXGIShared::ShouldBypassPresentWhileKeepingStreamlineStartupPresentOnNormalRoute(
            ctx.api == APIType::D3D12, keepStartupPresentOnNormalRoute, ctx.postSLConfirmedRendering,
            ctx.postSLConfirmedButStartupSettling, streamlineStartupNormalRouteTransportRisk, startupNormalRouteSteamRisk);
        PFN_Present presentBypass = bypassStartupPresent ? EnsurePresentBypassTrampoline() : nullptr;
        // Before the draw below, so total_us covers it. The first presents of DLSS FG after FSR FG run here, without a
        // row or a result until now (9 presents, 20261104_222523).
        ForwardedPresentRecord record(presentBypass != nullptr, "Streamline startup normal-route Present");
        if (shouldInvokePostSLCallbackOnNormalRoute) {
            auto postSLCallback = g_PostSLOverlayRenderCallback.load(std::memory_order_acquire);
            if (postSLCallback) {
                static std::atomic<int> s_unconfirmedStartupNormalRouteCallbackLogCount{0};
                const int callbackLogCount =
                    s_unconfirmedStartupNormalRouteCallbackLogCount.fetch_add(1, std::memory_order_relaxed);
                if (ctx.postSLStartupActivationEntered && ctx.postSLActiveButUnconfirmed &&
                    (callbackLogCount < 10 || (callbackLogCount % 100) == 0)) {
                    HookLogImportant(
                        "DetourPresent: Invoking PostSL on activated-but-unconfirmed Streamline startup normal route "
                        "#%d (startupPending=%d hadFSR=%d owner=0x%04lX depth=%d tid=0x%04lX)",
                        callbackLogCount + 1, ctx.postSLStartupActivationPending ? 1 : 0, ctx.hadFSRFGPhase ? 1 : 0,
                        ctx.presentOwner, ctx.presentDepthVal, ctx.currentThreadId);
                }
                if (ce::dx12_overlay_policy::ShouldRetainStreamlineStartupActivationSwapchainFromNormalRoute(
                        ctx.api == APIType::D3D12, true, ctx.postSLStartupActivationPending, ctx.postSLActiveButUnconfirmed,
                        ctx.postSLConfirmedRendering)) {
                    DX12_RetainStreamlineStartupActivationSwapchain(
                        pSwapChain, "DetourPresent: startup normal-route PostSL callback");
                }
                InvokePostSLCallbackForFinalOutputPresent(postSLCallback, pSwapChain);
            }
        } else {
            static std::atomic<int> s_skipPostSLCallbackLogCount{0};
            int skipCount = s_skipPostSLCallbackLogCount.fetch_add(1, std::memory_order_relaxed);
            if (skipCount < 5 || (skipCount % 100) == 0) {
                HookLogImportant(
                    "DetourPresent: PostSL callback skipped on normal route despite startup present kept "
                    "(startupPending=%d unconfirmed=%d activationEntered=%d hadFSR=%d explicitSetOptions=%d "
                    "activeDLSSSignal=%d safeBootstrap=%d tid=0x%04lX)",
                    ctx.postSLStartupActivationPending ? 1 : 0, ctx.postSLActiveButUnconfirmed ? 1 : 0,
                    ctx.postSLStartupActivationEntered ? 1 : 0, ctx.hadFSRFGPhase ? 1 : 0, ctx.explicitSetOptionsActivation ? 1 : 0,
                    ctx.activeDLSSFGRuntimeSignalObserved ? 1 : 0, ctx.safePostFSRBootstrapPath ? 1 : 0, ctx.currentThreadId);
            }
        }
        if (bypassStartupPresent) {
            RefreshLivePresentHooksForSwapchainIfNeeded(pSwapChain, "Streamline startup normal-route Present");
            HRESULT guardedSteamHr = S_OK;
            record.BeginDownCall();
            if (TryInvokeGuardedExternalSteamOverlayPresent(
                    pSwapChain, SyncInterval, Flags, "Streamline startup normal-route Present", &guardedSteamHr)) {
                record.EndDownCall();
                *earlyReturn = true;
                return ReportForwardedPresentResult(pSwapChain, SyncInterval, Flags, ctx.api, guardedSteamHr, "Present");
            }

            if (presentBypass) {
                static std::atomic<int> s_streamlineStartupNormalRouteBypassLogCount{0};
                int bypassCount =
                    s_streamlineStartupNormalRouteBypassLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (bypassCount <= 10 || (bypassCount % 100) == 0) {
                    HookLogImportant(
                        "DetourPresent: Streamline startup normal-route bypass #%d "
                        "(hadFSR=%d runtimeOwnsSwapchain=%d transportRisk=%d steamRisk=%d "
                        "startupPending=%d unconfirmed=%d confirmed=%d settling=%d bypass=%p owner=0x%04lX depth=%d "
                        "tid=0x%04lX)",
                        bypassCount, ctx.hadFSRFGPhase ? 1 : 0, ctx.runtimeOwnedSwapchainActive ? 1 : 0,
                        streamlineStartupNormalRouteTransportRisk ? 1 : 0, startupNormalRouteSteamRisk ? 1 : 0,
                        ctx.postSLStartupActivationPending ? 1 : 0, ctx.postSLActiveButUnconfirmed ? 1 : 0,
                        ctx.postSLConfirmedRendering ? 1 : 0, ctx.postSLConfirmedButStartupSettling ? 1 : 0,
                        (void*)presentBypass, ctx.presentOwner, ctx.presentDepthVal, ctx.currentThreadId);
                }
                if (ce::dx12_overlay_policy::ShouldRetainStreamlineStartupActivationSwapchainFromStartupTransport(
                        ctx.api == APIType::D3D12, ctx.postSLConfirmedRendering)) {
                    DX12_RetainStreamlineStartupActivationSwapchain(pSwapChain,
                                                                    "DetourPresent: startup normal-route bypass");
                }
                MaybeEagerDrawOverlayBeforeStreamlineStartupBypass(pSwapChain, ctx.api == APIType::D3D12,
                                                                   ctx.streamlineFGRunning, ctx.postSLConfirmedRendering,
                                                                   ctx.hadFSRFGPhase, ctx.explicitSetOptionsActivation,
                                                                   "keepStartupNormalRoute");
                const HRESULT hr =
                    record.Forward([&] { return ForwardPresentThrough(presentBypass, pSwapChain, SyncInterval, Flags); });
                *earlyReturn = true;
                return ReportForwardedPresentResult(pSwapChain, SyncInterval, Flags, ctx.api, hr, "Present");
            }
        } else if (ctx.runtimeOwnedSwapchainActive && ctx.callerFromStreamlineModule) {
            static std::atomic<int> s_streamlineStartupNormalTransportAllowedLogCount{0};
            int allowedCount =
                s_streamlineStartupNormalTransportAllowedLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (allowedCount <= 10 || (allowedCount % 100) == 0) {
                HookLogImportant(
                    "DetourPresent: Streamline startup normal-route transport allowed #%d "
                    "(hadFSR=%d runtimeOwnsSwapchain=%d transportRisk=%d steamRisk=%d startupPending=%d "
                    "unconfirmed=%d confirmed=%d settling=%d owner=0x%04lX depth=%d tid=0x%04lX)",
                    allowedCount, ctx.hadFSRFGPhase ? 1 : 0, ctx.runtimeOwnedSwapchainActive ? 1 : 0,
                    streamlineStartupNormalRouteTransportRisk ? 1 : 0, startupNormalRouteSteamRisk ? 1 : 0,
                    ctx.postSLStartupActivationPending ? 1 : 0, ctx.postSLActiveButUnconfirmed ? 1 : 0,
                    ctx.postSLConfirmedRendering ? 1 : 0, ctx.postSLConfirmedButStartupSettling ? 1 : 0, ctx.presentOwner,
                    ctx.presentDepthVal, ctx.currentThreadId);
            }
        }
        ctx.streamlineSyntheticReentrant = false;
    }
    const bool shouldInvokePostSLCallbackForConfirmedStandaloneNormalRoute =
        DXGIShared::ShouldInvokePostSLCallbackForConfirmedStandaloneStreamlinePresentOnNormalRoute(
            ctx.observerOnlyMode, ctx.api == APIType::D3D12, ctx.streamlineFGRunning, ctx.callerFromStreamlineModule,
            ctx.postSLConfirmedRendering, ctx.postSLConfirmedButStartupSettling, ctx.presentOwnershipActive,
            ctx.streamlineSyntheticReentrant);
    const bool stalePostFSRConfirmedStandalonePresentHookRisk =
        ctx.api == APIType::D3D12 &&
        ShouldTreatSteamDX12PresentHookChainAsStaleForPostFSRConfirmedStandaloneNormalRoute(
            EnsurePresentBypassTrampoline() != nullptr, ctx.steamOverlayLoaded, ctx.api == APIType::D3D12, ctx.inWrapperPresent,
            ctx.wrappedSwapchain, ctx.hadFSRFGPhase, shouldInvokePostSLCallbackForConfirmedStandaloneNormalRoute);
    if (shouldInvokePostSLCallbackForConfirmedStandaloneNormalRoute) {
        auto postSLCallback = g_PostSLOverlayRenderCallback.load(std::memory_order_acquire);
        if (postSLCallback) {
            static std::atomic<uint32_t> s_confirmedStandaloneNormalRouteCallbackLogCount{0};
            static ce::log_meter::ChangeGate s_confirmedStandaloneNormalRouteCallbackGate;
            const uint32_t logCount =
                s_confirmedStandaloneNormalRouteCallbackLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            const auto verdict = s_confirmedStandaloneNormalRouteCallbackGate.ObserveOrEvery(
                ce::log_meter::FieldKey(ctx.postSLConfirmedButStartupSettling, ctx.presentOwner, ctx.presentDepthVal,
                                        ctx.currentThreadId),
                logCount, 1000);
            if (verdict) {
                HookLogImportant(
                    "DetourPresent: Invoking PostSL on confirmed standalone Streamline Present while keeping the "
                    "normal SL route #%u (settling=%d owner=0x%04lX depth=%d tid=0x%04lX)%s",
                    logCount, ctx.postSLConfirmedButStartupSettling ? 1 : 0, ctx.presentOwner, ctx.presentDepthVal,
                    ctx.currentThreadId, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }
        }

        const PFN_Present presentBypass =
            DXGIShared::ShouldBypassPresentForConfirmedStandaloneStreamlinePresentOnNormalRoute(
                ctx.api == APIType::D3D12, ctx.hadFSRFGPhase, shouldInvokePostSLCallbackForConfirmedStandaloneNormalRoute,
                ctx.staleThirdPartyPresentHookRisk || stalePostFSRConfirmedStandalonePresentHookRisk)
                ? EnsurePresentBypassTrampoline()
                : nullptr;
        if (presentBypass) {
            *earlyReturn = true;
            return ExecuteStandaloneOutputBypass(
                pSwapChain, SyncInterval, Flags, postSLCallback, ctx.inWrapperPresent || ctx.wrappedSwapchain,
                ctx.callbackProvenRuntimeOutput, "post-FSR confirmed standalone Present", "Present",
                [&](UINT sync, UINT flags) {
                    HRESULT guardedSteamHr = S_OK;
                    if (TryInvokeGuardedExternalSteamOverlayPresent(pSwapChain, sync, flags,
                                                                    "post-FSR confirmed standalone Present",
                                                                    &guardedSteamHr)) {
                        return guardedSteamHr;
                    }
                    static std::atomic<int> s_confirmedStandaloneNormalRouteBypassLogCount{0};
                    const int bypassCount =
                        s_confirmedStandaloneNormalRouteBypassLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (bypassCount <= 10 || (bypassCount % 100) == 0) {
                        HookLogImportant(
                            "DetourPresent: Post-FSR confirmed standalone normal-route bypass #%d "
                            "(owner=0x%04lX depth=%d limiterActive=%d tid=0x%04lX)",
                            bypassCount, ctx.presentOwner, ctx.presentDepthVal,
                            g_SharedFpsLimiter.IsActivelyLimiting() ? 1 : 0, ctx.currentThreadId);
                    }
                    return ForwardPresentThrough(presentBypass, pSwapChain, sync, flags);
                });
        }
        InvokePostSLCallbackForFinalOutputPresent(postSLCallback, pSwapChain);
    }
    if (ctx.streamlineSyntheticReentrant) {
        auto postSLCallback =
            ctx.observerOnlyMode ? nullptr : g_PostSLOverlayRenderCallback.load(std::memory_order_acquire);
        if (postSLCallback && !WasPostSLOffKeepAlivePrePresentDrawn()) {
            InvokePostSLCallbackForFinalOutputPresent(postSLCallback, pSwapChain);
        } else if (postSLCallback) {
            static std::atomic<int> s_postSLOffKeepAliveNestedDedupLogCount{0};
            const int logCount = s_postSLOffKeepAliveNestedDedupLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "DetourPresent: Skipping nested PostSL callback because the exact-proxy explicit-OFF "
                    "keep-alive already drew before this Present (sc=%p log=%d)",
                    pSwapChain, logCount + 1);
            }
        }

        if (ctx.api == APIType::D3D12) {
            RefreshLivePresentHooksForSwapchainIfNeeded(pSwapChain, "Streamline synthetic Present");
        }

        // Service the deferred ECL probe: ProcessFrame may be dormant during
        // synthetic re-entrant Present routing, so the ProcessFrame-based
        // deferred probe check would never fire here.  The ECL detour also
        // services it, but may not fire if PostSL submits are being skipped.
        DX12_ServiceDeferredECLProbe();
        ProcessPresentVSyncOverride(SyncInterval, Flags, pSwapChain);

        HRESULT guardedSteamHr = S_OK;
        if (TryInvokeGuardedExternalSteamOverlayPresent(pSwapChain, SyncInterval, Flags, "Streamline synthetic Present",
                                                        &guardedSteamHr)) {
            *earlyReturn = true;
            return guardedSteamHr;
        }

        PFN_Present presentBypass = EnsurePresentBypassTrampoline();
        if (presentBypass) {
            static std::atomic<int> s_streamlineSyntheticPresentLogCount{0};
            int syntheticNum = s_streamlineSyntheticPresentLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (syntheticNum <= 10 || syntheticNum == 50 || (syntheticNum % 500) == 0) {
                HookLogImportant(
                    "DetourPresent: Treating Streamline-originated Present as synthetic re-entrant #%d "
                    "(postSL=%p, bypass=%p, tid=0x%04lX)",
                    syntheticNum, (void*)postSLCallback, (void*)presentBypass, GetCurrentThreadId());
            }
            *earlyReturn = true;
            return ForwardPresentThrough(presentBypass, pSwapChain, SyncInterval, Flags);
        }
    }

    PresentInFlightScope presentInFlight;

    const HRESULT commonResult = ExecuteCommonPresentRouting(pSwapChain, SyncInterval, Flags, ctx.api,
                                                             ctx.wrappedSwapchain, ctx.inWrapperPresent, earlyReturn);
    if (*earlyReturn) {
        return commonResult;
    }

    // Re-entrant Present call. When SL is loaded, calling oPresent enters SL's
    // E9 hook, and SL may call pSwapChain->Present() via the vtable for FG frames.
    // That vtable call hits Steam → DetourPresent → re-entrant. If we forward
    // to oPresent here, it re-enters SL → infinite loop / stack overflow.
    //
    // Solution: use the bypass trampoline which executes original Present bytes
    // from disk, jumping past SL's E9 JMP. This actually presents the frame
    // without re-entering the external hook chain.
    if (IsRecursivePresent()) {
        // DEBUG: Log that we're treating this as recursive
        static std::atomic<int> s_recurseCount{0};
        int rc = s_recurseCount.fetch_add(1, std::memory_order_relaxed);
        if (rc == 0) {
            HookLogImportant("DetourPresent: IsRecursivePresent=TRUE - returning early");
        }

        // Post-SL overlay rendering: when SL FG is active, the overlay is
        // rendered HERE (after SL's FG interpolation), not in ProcessFrame
        // (which runs before SL).  This matches the standard inject-overlay approach — overlay
        // appears on both real and interpolated frames without interfering
        // with SL's FG pipeline.
        auto postSLCallback =
            ctx.observerOnlyMode ? nullptr : g_PostSLOverlayRenderCallback.load(std::memory_order_acquire);
        if (postSLCallback && !WasPostSLOffKeepAlivePrePresentDrawn()) {
            InvokePostSLCallbackForFinalOutputPresent(postSLCallback, pSwapChain);
        } else if (postSLCallback) {
            static std::atomic<int> s_postSLOffKeepAliveRecursiveDedupLogCount{0};
            const int logCount = s_postSLOffKeepAliveRecursiveDedupLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "DetourPresent: Skipping re-entrant PostSL callback because the exact-proxy explicit-OFF "
                    "keep-alive already drew in this top-level Present (sc=%p log=%d)",
                    pSwapChain, logCount + 1);
            }
        }
        if (ctx.api == APIType::D3D12) {
            RefreshLivePresentHooksForSwapchainIfNeeded(pSwapChain, "re-entrant Present");
        }
        ProcessPresentVSyncOverride(SyncInterval, Flags, pSwapChain);
        static std::atomic<int> s_reentrantLogCount{0};
        int reentrantNum = s_reentrantLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (reentrantNum <= 10 || reentrantNum == 50 || reentrantNum == 100 || (reentrantNum % 500) == 0) {
            HookLogImportant("DetourPresent: Re-entrant #%d (postSL=%p, trampoline=%p, bypass=%p, tid=0x%04lX)",
                             reentrantNum, (void*)postSLCallback, (void*)dxgi_shared_oPresentTrampoline, (void*)dxgi_shared_oPresentBypass,
                             GetCurrentThreadId());
        }
        if (dxgi_shared_oPresentTrampoline) {
            *earlyReturn = true;
            return ForwardPresentThrough(dxgi_shared_oPresentTrampoline, pSwapChain, SyncInterval, Flags);
        }
        if (dxgi_shared_oPresentBypass) {
            *earlyReturn = true;
            return ForwardPresentThrough(dxgi_shared_oPresentBypass, pSwapChain, SyncInterval, Flags);
        }
        HRESULT vtableResult = S_OK;
        if (TryForwardReentrantPresentVTableCall(pSwapChain, SyncInterval, Flags, vtableResult)) {
            *earlyReturn = true;
            return vtableResult;
        }
        if (reentrantNum <= 10) {
            HookLogImportant("DetourPresent: Re-entrant #%d → S_OK (no bypass trampoline)", reentrantNum);
        }
        *earlyReturn = true;
        return S_OK;
    }
    auto presentDepthGuard = ce::make_scope_guard([]() { ReleasePresent(); });
    // Detect SL's E9 JMP on Present if not already detected. DetectSLPresentHook
    // itself owns the native-FSR suppression rule so the explicit native-FSR OFF
    // teardown window stays protected too.
    if (!dxgi_shared_s_slRoutingActive.load(std::memory_order_relaxed)) {
        static int s_slCheckCount = 0;
        bool slLoaded = IsSLInterposerLoaded();
        if (s_slCheckCount++ < 10) {
            HookLogImportant("DetourPresent: SL check #%d (slLoaded=%d, oPresent=%p, oPresentTrampoline=%p)",
                             s_slCheckCount, slLoaded ? 1 : 0, dxgi_shared_oPresent, dxgi_shared_oPresentTrampoline);
        }
        if (slLoaded) {
            DetectSLPresentHook();
        }
    }

    static int s_processCount = 0;
    if (s_processCount < 5) {
        s_processCount++;
        HookLog("DetourPresent: Processing frame #%d (not wrapped, not in wrapper)", s_processCount);

    }

    // Only send heartbeat if device is healthy — after device removal,
    // suppressing heartbeats lets the freeze watchdog fire and create a dump.
    if (!g_SharedState.deviceRemovedFatal.load(std::memory_order_relaxed))
        g_RenderWatchdog.HeartbeatFromHelperThread();

    // Periodic flush: forward any suppressed slDLSSGSetOptions(OFF) call that was
    // buffered during the DLSS FG startup transition window now that the window
    // has expired.  This ensures the real Streamline runtime eventually receives
    // the OFF signal even if slDLSSGGetState/SetOptions calls are infrequent.
    StreamlineHook::FlushSuppressedSetOptionsOffIfNeeded();

    if (IsVulkanActive()) {
        *earlyReturn = true;
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    }

    // Lazy check for NvPresent64.dll (may load after our hooks)
    g_FGCompat.CheckForNvPresent();

    // NVIDIA Smooth Motion compatibility: skip overlay/processing for invisible
    // windows. NvPresent64 creates invisible-window swapchains for DX11 frame
    // interpolation — processing them corrupts NvPresent64's internal state.
    if (g_FGCompat.IsNvPresentLoaded()) {
        DXGI_SWAP_CHAIN_DESC smDesc = {};
        if (SUCCEEDED(pSwapChain->GetDesc(&smDesc))) {
            if (!smDesc.OutputWindow || !IsWindowVisible(smDesc.OutputWindow)) {
                static int s_smSkipCount = 0;
                if (s_smSkipCount < 5) {
                    s_smSkipCount++;
                    HookLog(
                        "DetourPresent: Skipping invisible window (SM compat, "
                        "hwnd=%p) #%d",
                        smDesc.OutputWindow, s_smSkipCount);
                }
                *earlyReturn = true;
                return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
            }
        }
    }


    g_SharedState.presentCallCount.fetch_add(1, std::memory_order_relaxed);

    if (g_SharedState.deviceRemovedFatal.load()) {
        *earlyReturn = true;
        // A recovered game presents here on its new device; that Present's success clears the latch.
        const HRESULT passthroughHr = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        NotePresentDeviceResult(passthroughHr, "Present passthrough");
        return passthroughHr;
    }

    {
        // Safety: auto-clear swapchainInvalid after 3 seconds if no resize arrives.
        // This prevents permanent overlay death from invalidation without a matching
        // ResizeBuffers (e.g., FG type transitions that don't recreate the swapchain).
        static int64_t s_invalidSinceQpc = 0;
        if (g_SharedState.swapchainInvalid.load(std::memory_order_acquire)) {
            if (s_invalidSinceQpc == 0) {
                LARGE_INTEGER now;
                ce::hook_clock::QueryCounter(&now);
                s_invalidSinceQpc = now.QuadPart;
            }
            LARGE_INTEGER now, freq;
            ce::hook_clock::QueryCounter(&now);
            QueryPerformanceFrequency(&freq);
            double elapsedMs = (double)(now.QuadPart - s_invalidSinceQpc) * 1000.0 / (double)freq.QuadPart;
            if (elapsedMs > 3000.0) {
                HookLogImportant("DetourPresent: swapchainInvalid auto-cleared after %.0fms (no resize arrived)",
                                 elapsedMs);
                g_SharedState.swapchainInvalid.store(false, std::memory_order_release);
                s_invalidSinceQpc = 0;
                // Fall through to normal processing
            } else {
                *earlyReturn = true;
                return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
            }
        } else {
            s_invalidSinceQpc = 0;
        }
    }

    *earlyReturn = false;
    return S_OK;
}
}

namespace DXGIShared {
void MaybeInvokePostSLOverlayRenderFromWrappedRuntimePresent(IDXGISwapChain* pSwapChain, const char* source) {
    if (!pSwapChain) {
        return;
    }
    auto postSLCallback = g_PostSLOverlayRenderCallback.load(std::memory_order_acquire);
    if (!postSLCallback) {
        return;  // no PostSL epoch installed — ProcessFrame draws pre-SL
    }
    const bool observerOnlyMode = HookOverlayObserverOnlyEnabled();
    const bool streamlineFGRunning = DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire);
    const bool postSLConfirmedRendering = HookIsPostSLOverlayConfirmedRendering();
    const bool postSLConfirmedButStartupSettling = HookIsPostSLOverlayConfirmedButStartupSettling();
    const bool presentOwnershipActive = DXGIShared::HasPresentDetourHooks();
    // The wrapper sees every Streamline runtime present as a top-level call, so the
    // confirmed-standalone gate applies with wrapper semantics: Streamline is the caller,
    // CE owns no Present entry in this mode (presentOwnershipActive == HasPresentDetourHooks),
    // and the call is never synthetic re-entrant.
    const bool confirmedStandaloneRoute =
        DXGIShared::ShouldInvokePostSLCallbackForConfirmedStandaloneStreamlinePresentOnNormalRoute(
            observerOnlyMode, /*isD3D12SwapChain=*/true, streamlineFGRunning,
            /*callerFromStreamlineModule=*/true, postSLConfirmedRendering, postSLConfirmedButStartupSettling,
            presentOwnershipActive, /*streamlineSyntheticReentrant=*/false);
    // Startup-equivalent wrapper arm: the entry-hook routing services the unconfirmed
    // startup family through its synthetic/re-entrant branches, which cannot exist here.
    // The wrapper's own presents ARE the startup family, so once Streamline FG is running
    // and the PostSL epoch is pending/active-but-unconfirmed, invoke the gated callback
    // directly — its first healthy submit confirms rendering
    // (dx12_hook_postsl_render_submit.cpp) and ProcessFrame suppresses its own pre-SL draw
    // exactly while this callback is expected to draw ("Suppressing pre-SL draw during SL
    // FG startup — waiting for PostSL"). Without this arm, PostSL never confirms and the
    // overlay vanishes for the whole DLSS FG session (session 20260812_040330).
    const bool startupFamilyActive =
        !observerOnlyMode && streamlineFGRunning && !presentOwnershipActive &&
        (postSLConfirmedButStartupSettling ||
         DXGIShared::g_SharedState.postSLSyntheticStartupActivationPending.load(std::memory_order_acquire) ||
         HookIsPostSLOverlayActiveButUnconfirmed() || HookHasPostSLSyntheticStartupActivationEntered());
    if (!confirmedStandaloneRoute && !startupFamilyActive) {
        static std::atomic<int> s_wrappedRuntimePostSLSkipLogCount{0};
        const int skipNum = s_wrappedRuntimePostSLSkipLogCount.fetch_add(1, std::memory_order_relaxed);
        if (skipNum < 10 || (skipNum % 500) == 0) {
            HookLogImportant(
                "DetourPresent(wrapper): PostSL callback skipped on wrapped Streamline runtime Present "
                "(slFG=%d confirmed=%d settling=%d startupPending=%d unconfirmed=%d entered=%d "
                "observerOnly=%d detourHooks=%d source=%s log=%d)",
                streamlineFGRunning ? 1 : 0, postSLConfirmedRendering ? 1 : 0,
                postSLConfirmedButStartupSettling ? 1 : 0,
                DXGIShared::g_SharedState.postSLSyntheticStartupActivationPending.load(std::memory_order_relaxed)
                    ? 1
                    : 0,
                HookIsPostSLOverlayActiveButUnconfirmed() ? 1 : 0,
                HookHasPostSLSyntheticStartupActivationEntered() ? 1 : 0, observerOnlyMode ? 1 : 0,
                presentOwnershipActive ? 1 : 0, source ? source : "wrapped runtime Present", skipNum + 1);
        }
        return;
    }
    static std::atomic<int> s_wrappedRuntimePostSLInvokeLogCount{0};
    const int invokeNum = s_wrappedRuntimePostSLInvokeLogCount.fetch_add(1, std::memory_order_relaxed);
    if (invokeNum < 10 || (invokeNum % 500) == 0) {
        HookLogImportant(
            "DetourPresent(wrapper): Invoking PostSL on wrapped Streamline runtime Present "
            "(slFG=%d confirmed=%d startup=%d source=%s log=%d)",
            streamlineFGRunning ? 1 : 0, postSLConfirmedRendering ? 1 : 0, startupFamilyActive ? 1 : 0,
            source ? source : "wrapped runtime Present", invokeNum + 1);
    }
    InvokePostSLCallbackForFinalOutputPresent(postSLCallback, pSwapChain);
}
}

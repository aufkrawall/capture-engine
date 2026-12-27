#include "dxgi_shared_forwarded_present.h"
#include "dxgi_shared_internal.h"
#include "dx11_present_perf_row.h"
#include "hook/runtime/hook_clock.h"

#include <optional>

void FlushDX12DeferredOverlaySignalAfterHookedPresent(bool isD3D12Swapchain, const char* presentName) {
    const bool runtimeOwnsSwapchain = DXGIShared::DoesFGRuntimeOwnSwapchain();
    const auto runtimeMode = g_FGCompat.GetRuntimeMode();
    if (!ce::dx12_overlay_policy::ShouldFlushDeferredOverlaySignalAfterHookedPresent(
            isD3D12Swapchain, DX12_IsNativeFSRInternalNoCallbackCompositionActive(),
            HookHasRuntimeOwnedNativeFGPresentPath(), runtimeOwnsSwapchain, runtimeMode)) {
        return;
    }
    if (runtimeOwnsSwapchain) {
        // The flush on a runtime-owned (Streamline) swapchain queue is what retires CE's overlay
        // upload ring there; a missing line after an FG switch means the ring is starving again.
        static std::atomic<int> s_runtimeOwnedFlushLogCount{0};
        const int logCount = s_runtimeOwnedFlushLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 5 || (logCount % 4096) == 0) {
            HookLogImportant(
                "DetourPresent: Flushing deferred overlay fence Signal after %s on runtime-owned swapchain "
                "(runtime=%s log=%d)",
                presentName, ce::fg_runtime::GetRuntimeModeName(runtimeMode), logCount + 1);
        }
    }
    InvokeDX12FlushDeferredSignal();
}

namespace DXGIShared {
namespace {
void NotePresentResultForFocusTracking(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api, HRESULT hr,
                                       const char* presentName) {
    if (api == APIType::D3D12) {
        // Feed the present result into focus-transition/occlusion tracking so vtable-hooked
        // DX12 apps engage the invisible-safe not-presentable hold during the Alt+Tab mode
        // switch (the wrapped path already does this via the wrapper).
        ce::present_stage_cost::StageScope presentResultStage(ce::present_stage_cost::Stage::kPresentResult);
        NoteDX12PresentResultForVtablePath(pSwapChain, presentName, SyncInterval, Flags, hr);
    }
}
}  // namespace

HRESULT ReportForwardedPresentResult(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api, HRESULT hr,
                                     const char* presentName) {
    NotePresentResultForFocusTracking(pSwapChain, SyncInterval, Flags, api, hr, presentName);
    NotePresentDeviceResult(hr, presentName);
    return hr;
}

HRESULT FinishForwardedPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api, HRESULT hr,
                               const char* presentName) {
    NotePresentResultForFocusTracking(pSwapChain, SyncInterval, Flags, api, hr, presentName);

    if (SUCCEEDED(hr)) {
        ce::present_stage_cost::StageScope limiterStage(ce::present_stage_cost::Stage::kLimiter);
        g_SharedFpsLimiter.ApplyPostPresent();
    }

    NotePresentDeviceResult(hr, presentName);

    return hr;
}

// Runs inside DetourPresent's core_policy stage; named sub-regions below open their own
// scope and hand the clock back to it (present_stage_cost.h).
HRESULT ExecutePresentCore(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                  const PresentCallContext& ctx) {
    using CostStage = ce::present_stage_cost::Stage;
    using CostScope = ce::present_stage_cost::StageScope;
    bool isFirstHook = !g_SharedState.inPresentHook.exchange(true);
    auto hookGuard = ::ce::make_scope_guard([&] {
        if (isFirstHook)
            g_SharedState.inPresentHook.store(false);
    });

    // A present interposer's output chain is where CE's overlay belongs: this
    // Present is below every overlay that patched the dxgi entry, so CE draws
    // last and is topmost, and the driver has already generated the frame, so
    // the overlay is not interpolated. HOW CE may draw there is not a per-API
    // detail, though - the chain's resources belong to the interposer whatever
    // API created them, so the route is resolved for every API here.
    //
    // This used to live inside the D3D12 branch below, which left DX11 and DX10
    // compositing on an interposer's private chain with no policy at all
    // (Witcher 3 + Smooth Motion, session 20260919_154534 - see
    // ce::overlay_compat::ResolvePresentInterposerCompositeRoute).
    const bool presentInterposerPrivateOutputChain = DXGIShared::DX12_IsPresentInterposerPrivateSwapchain(pSwapChain);
    if (presentInterposerPrivateOutputChain) {
        const auto route = ce::overlay_compat::ResolvePresentInterposerCompositeRoute(
            ctx.api == APIType::D3D12, DXGIShared::DX12_GetPresentInterposerOutputQueue(pSwapChain) != nullptr);
        if (route == ce::overlay_compat::PresentInterposerCompositeRoute::kPassThroughUntouched) {
            static std::atomic<int> s_interposerPresentBypassLogCount{0};
            const int logCount = s_interposerPresentBypassLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 10 || (logCount % 2048) == 0) {
                HookLogImportant(
                    "DetourPresent: Present interposer output swapchain %p has no observed queue (#%d) — passing it "
                    "through untouched; the overlay stays on the application-facing chain",
                    pSwapChain, logCount + 1);
            }
            return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        }
        if (route == ce::overlay_compat::PresentInterposerCompositeRoute::kOutputChainTransientBackbuffer) {
            static std::atomic<int> s_interposerTransientRouteLogCount{0};
            const int logCount = s_interposerTransientRouteLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 10 || (logCount % 2048) == 0) {
                HookLogImportant(
                    "DetourPresent: Present interposer output swapchain %p composites through the transient "
                    "back-buffer route (#%d) — nothing CE creates here outlives this Present, because the "
                    "interposer recreates this chain through a ResizeBuffers CE never sees",
                    pSwapChain, logCount + 1);
            }
        }
    }
    // Consumed by the DX11/DX10 overlay path for this Present only.
    DXGIShared::SetPresentInterposerPrivateOutputChainScope(presentInterposerPrivateOutputChain);
    auto interposerScopeGuard =
        ::ce::make_scope_guard([] { DXGIShared::SetPresentInterposerPrivateOutputChainScope(false); });
    // Resolve the stream before UpdateDXGIPresentMetricsAndPublish measures a frame rate from
    // this present. D3D12 keeps its own app-facing view through the swapchain wrapper.
    if (ctx.api != APIType::D3D12) {
        DXGIShared::ClassifyPresentInterposerPresentSource();
    }

    bool startupTransportBypass = false;
    if (ctx.api == APIType::D3D12) {
        const char* overlayModule = nullptr;
        int startupPass = 0;
        DX12StartupPresentMode startupMode =
            GetDX12StartupPresentMode(dxgi_shared_oPresentBypass != nullptr, &overlayModule, &startupPass);
        if (startupMode == DX12StartupPresentMode::kPassThroughOriginal) {
            const bool steamOverlayPresent = IsCurrentExternalPresentHookSteamChain();
            startupTransportBypass = steamOverlayPresent && dxgi_shared_oPresentBypass && !dxgi_shared_oPresentTrampoline;
            HookLogImportant(
                "DetourPresent: Startup transport pass #%d for third-party overlay %s "
                "(trampoline=%p bypass=%p steam=%d useBypass=%d); overlay admission remains active",
                startupPass, overlayModule ? overlayModule : "module", (void*)dxgi_shared_oPresentTrampoline,
                (void*)dxgi_shared_oPresentBypass, steamOverlayPresent ? 1 : 0, startupTransportBypass ? 1 : 0);
        }
        // The present-interposer route (including the D3D12 "no observed queue
        // means no safe way to draw here at all" bypass) was resolved for every
        // API above, before this branch.
        if (ShouldBypassThirdPartyOverlayPresent(pSwapChain, ctx.callerFromThirdPartyOverlay,
                                                ctx.detourCallerModulePath, "DetourPresent")) {
            ApplyFpsLimiterStage(pSwapChain);
            ProcessPresentVSyncOverride(SyncInterval, Flags, pSwapChain);
            return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        }

        if (DXGIShared::ShouldUseOverlaylessAppThreadPresentForPostFSRStreamlineStartupHandoff(
                ctx.observerOnlyMode, ctx.api == APIType::D3D12, ctx.inWrapperPresent, ctx.wrappedSwapchain, dxgi_shared_oPresent != nullptr,
                ctx.streamlineFGRunning, dxgi_shared_s_slRoutingActive.load(std::memory_order_acquire), ctx.callerFromStreamlineModule,
                ctx.streamlineStartupHandoffInProgress, ctx.runtimeOwnedSwapchainActive, ctx.hadFSRFGPhase,
                ctx.safePostFSRBootstrapPath, ctx.postSLConfirmedRendering, ctx.startupTopLevelPresentAlreadyConsumed)) {
            bool expected = false;
            const bool markedStartupConsumed =
                g_SharedState.streamlineStartupTopLevelPresentConsumed.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel, std::memory_order_acquire);
            RefreshLivePresentHooksForSwapchainIfNeeded(pSwapChain, "app-thread post-FSR Streamline startup handoff");
            static std::atomic<int> s_appThreadPostFSRStartupOverlaylessLogCount{0};
            const int handoffCount =
                s_appThreadPostFSRStartupOverlaylessLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (handoffCount <= 10 || (handoffCount % 100) == 0) {
                HookLogImportant(
                    "DetourPresent: App-thread post-FSR Streamline startup-handoff overlayless SL route #%d "
                    "(markedConsumed=%d pending=%d transition=%d runtimeOwnsSwapchain=%d safeBootstrap=%d "
                    "confirmed=%d oPresent=%p owner=0x%04lX depth=%d tid=0x%04lX)",
                    handoffCount, markedStartupConsumed ? 1 : 0, ctx.streamlineStartupHandoffPending ? 1 : 0,
                    ctx.streamlineStartupTransitionWindowActive ? 1 : 0, ctx.runtimeOwnedSwapchainActive ? 1 : 0,
                    ctx.safePostFSRBootstrapPath ? 1 : 0, ctx.postSLConfirmedRendering ? 1 : 0, (void*)dxgi_shared_oPresent, ctx.presentOwner,
                    ctx.presentDepthVal, ctx.currentThreadId);
            }
            if (ce::dx12_overlay_policy::ShouldRetainStreamlineStartupActivationSwapchainFromStartupTransport(
                    ctx.api == APIType::D3D12, ctx.postSLConfirmedRendering)) {
                DX12_RetainStreamlineStartupActivationSwapchain(
                    pSwapChain, "DetourPresent: app-thread post-FSR startup-handoff overlayless SL route");
            }
            ForwardedPresentRecord record(true, "app-thread post-FSR Streamline startup handoff");
            {
                CostScope limiterStage(CostStage::kLimiter);
                record.TimeLimiter([&] { ApplyFpsLimiterStage(pSwapChain, true); });
                ProcessPresentVSyncOverride(SyncInterval, Flags, pSwapChain);
                WaitBackbufferFrameLatency(pSwapChain);
            }
            const HRESULT handoffHr =
                record.Forward([&] { return ForwardPresentThrough(dxgi_shared_oPresent, pSwapChain, SyncInterval, Flags); });
            return FinishForwardedPresent(pSwapChain, SyncInterval, Flags, ctx.api, handoffHr, "Present");
        }
    }
    {
        CostScope metricsStage(CostStage::kMetrics);
        g_SharedState.frameCount.fetch_add(1, std::memory_order_relaxed);
        UpdateDXGIPresentMetricsAndPublish(isFirstHook, "DXGIShared::DetourPresent");
    }

    // The present's perf CSV row, opened early so total_us covers HandleDX11/12ProcessFrame and the FPS
    // limiter. A DX11/DX10 present gets the shared DX11 row: CE's frame phases and the split around the
    // down-call (until 2026-10-17 only total_us). Every other API gets the OUTER catch-all row, SKIPPED
    // when the dispatched work logs its own richer per-API ProcessFrame row (overlay/capture breakdown)
    // — otherwise every such present wrote TWO CSV rows (~50% zero-delta qpc pairs, sessions
    // 20260702_094955/140811) and present-rate analysis from the CSV counted frames twice. perfGuard
    // logs either row on any exit path, in the post-present cost stage: the optional lets it end the
    // DX11 row there. A D3D12 present's row is its ProcessFrame's, logged before the Present: the same row
    // object holds it until the down-call returned and adds the split (2026-10-18; until then D3D12 rows
    // had no present_call/pre/post columns and the limiter wait of the previous present).
    const bool dx11Present = ShouldRunSharedD3D10Or11ProcessFrame(ctx.api);
    const bool dx12Present = ctx.api == APIType::D3D12;
    std::optional<DX11PresentPerfRow> dx11Row;
    dx11Row.emplace((dx11Present || dx12Present) && PerfLogger::Get().IsEnabled(),
                    dx12Present ? "DX12" : ctx.api == APIType::D3D10 ? "DX10" : "DX11", "DXGIShared::DetourPresent",
                    dx12Present);
    DX11PresentPerfRow& perfRow = *dx11Row;
    const int64_t perfMetricsQpcUs = PerfLogger::GetQpcUs();
    static uint64_t s_perfFrameNum = 0;
    ++s_perfFrameNum;
    const bool catchAllRow = !dx11Present && !dx12Present;
    if (catchAllRow) {
        PerfLogger::BeginPresentRowScope();
    }
    auto perfGuard = ce::make_scope_guard([&]() {
        CostScope postPresentStage(CostStage::kPostPresent);
        {
            CostScope perfRowStage(CostStage::kPerfRow);
            dx11Row.reset();
        }
        if (catchAllRow && PerfLogger::Get().IsEnabled() && !PerfLogger::InnerRowLoggedInPresentRowScope()) {
            FrameMetrics perfMetrics;
            perfMetrics.qpcUs = perfMetricsQpcUs;
            perfMetrics.totalUs = static_cast<int32_t>(PerfLogger::GetQpcUs() - perfMetricsQpcUs);
            perfMetrics.frameNum = s_perfFrameNum;
            strncpy(perfMetrics.api, "DXGI", sizeof(perfMetrics.api) - 1);
            perfMetrics.api[sizeof(perfMetrics.api) - 1] = '\0';
            PerfLogger::Get().LogFrame(perfMetrics);
        }
    });

    // ProcessFrame's captures run before the limiter stage's pre-present wait and the Present follows
    // it, so they carry the forecast present release; closed once the limiter stage returned.
    ce::present_release_forecast::ScopedPreLimiterCapture preLimiterCapture;
    if (!IsShuttingDown() && (dxgi_shared_oPresentTrampoline || dxgi_shared_oPresent)) {
        NoteOverlayCompositeSite(IsPresentInterceptedBelowForeignChain()
                                     ? OverlayCompositeSite::kBelowForeignChain
                                     : OverlayCompositeSite::kPresentEntry,
                                 "DetourPresent");
        // Experimental: skip CE overlay rendering when Steam-only overlay test is active.
        // This lets us determine whether the black screen with Steam invoke is caused by
        // CE overlay + Steam overlay interaction or by Steam's handler alone.
        // Enable via environment variable: CE_STEAM_ONLY_OVERLAY=1
        {
            static std::once_flag s_steamOnlyFlag;
            std::call_once(s_steamOnlyFlag, []() {
                char envVal[32] = {};
                if (GetEnvironmentVariableA("CE_STEAM_ONLY_OVERLAY", envVal, sizeof(envVal)) > 0 && envVal[0] == '1') {
                    DXGIShared::GetSteamOnlyOverlayExperimentalFlag().store(true, std::memory_order_relaxed);
                    HookLogImportant(
                        "DetourPresent: CE_STEAM_ONLY_OVERLAY=1 detected — Steam-only "
                        "overlay test activated. CE overlay rendering will be skipped.");
                }
            });
        }
        const bool steamOnlyTest = DXGIShared::GetSteamOnlyOverlayExperimentalFlag().load(std::memory_order_relaxed);
        if (steamOnlyTest) {
            static std::atomic<int> s_steamOnlySkipLogCount{0};
            const int skipNum = s_steamOnlySkipLogCount.fetch_add(1, std::memory_order_relaxed);
            if (skipNum < 5) {
                HookLogImportant(
                    "DetourPresent: Steam-only overlay test active — skipping ProcessFrame "
                    "#%d, Steam handler will be invoked in CallOriginalPresent",
                    skipNum + 1);
            }
        }
        // non-SL Steam path: log detection but DO NOT defer overlay ECL.
        // Deferral was attempted (builds 0.1.2960-2963) but the ECL-hook failed
        // because Steam's ECL hook only fires on frame #1 (before overlay init).
        // Every subsequent frame fell through to the fallback path (after Present).
        //
        // The real root cause was that CallOriginalPresent invoked Steam's
        // explicit hook (g_externalOverlayPresentHook) directly, skipping the E9
        // JMP chain.  Steam's handler DID NOT chain to dxgi!Present — the frame
        // was never presented, producing the black screen.
        //
        // Fix (build 0.1.2964, confirmed working on Strange Brigade DX12):
        // Call dxgi!Present through Steam's E9 JMP (presentOriginal).  Steam's
        // handler fires through the natural hook chain with the correct return
        // address and chains to the original dxgi!Present.  Overlay ECL is
        // submitted normally (non-deferred) during ProcessFrame.
        const bool nonSLSteamInvokePath =
            !steamOnlyTest && ctx.api == APIType::D3D12 && ctx.steamOverlayLoaded && !IsSLInterposerLoaded();
        if (nonSLSteamInvokePath) {
            static std::atomic<int> s_steamPathLog{0};
            if (s_steamPathLog.fetch_add(1, std::memory_order_relaxed) < 20) {
                HookLogImportant("DetourPresent: non-SL Steam path — SyncInterval=%u Flags=%u (normal overlay submit)",
                                 SyncInterval, Flags);
            }
        }

        if (!steamOnlyTest && ctx.api == APIType::D3D12) {
            // Near-passthrough during no-callback FSR FG: when the UI-texture bundle is active
            // (GTA-style), skip ProcessFrame entirely — even the minimal path's QueryInterface +
            // RecordFrame + inner ProcessFrame overhead on the runtime queue desyncs AMD's QPC-timed
            // pacing and freezes GTA (~900 frames). When the bundle is unavailable (no registered UI
            // texture intercepted — test app), call the minimal ProcessFrame path so the overlay
            // renders through the normal DX12 route.
            // AMD composes the frames scheduled before a switch to a present callback the no-callback way: a frame the
            // topmost route owns keeps this branch until its outputs are presented.
            const bool noCallbackFSRFG =
                DX12_IsNativeFSRInternalNoCallbackCompositionActive() || DX12_IsFFXComposingFrameOwnedByTopmost();
            const bool frameGenerationPresentationActive =
                noCallbackFSRFG || ctx.streamlineFGRunning || ctx.runtimeOwnedSwapchainActive || ctx.callerFromStreamlineModule ||
                ctx.callerFromFFXFrameGenerationModule || HookHasRuntimeOwnedNativeFGPresentPath();
            // Non-FG calls keep existing queue-depth behavior. Once a runtime
            // can emit its own Presents, only the pre-FG game thread may pace.
            // The runtime-generated classification deliberately excludes
            // callerFromStreamlineModule: the wrapper forwards the game's own
            // real-frame presents even before FG, and those must be able to
            // establish the source Present thread (otherwise the guarded Steam
            // overlay invoke can never fire in Streamline games).
            const bool runtimeGeneratedFrame = ce::dx12_overlay_policy::IsRuntimeGeneratedFrame(
                noCallbackFSRFG, ctx.streamlineFGRunning, ctx.runtimeOwnedSwapchainActive,
                ctx.callerFromFFXFrameGenerationModule, HookHasRuntimeOwnedNativeFGPresentPath());
            const bool applicationSourcePresent =
                ce::dx12_overlay_policy::ShouldApplyDX12PrerenderLimitOnPresent(
                    runtimeGeneratedFrame, DX12_GetGamePresentThreadId(), ctx.currentThreadId);
            {
                // Transition-edge diagnostic: the post-startup ProcessFrame route log is rate-limited, so the
                // FSR<->off handoff is otherwise invisible. Mark the exact edge + ownership/queue state so the
                // FSR->off recovery (does normal ProcessFrame resume, or does the runtime-owned latch stick?) is
                // attributable from the log alone.
                static std::atomic<bool> s_prevNoCallbackFSRFG{false};
                if (s_prevNoCallbackFSRFG.exchange(noCallbackFSRFG, std::memory_order_relaxed) != noCallbackFSRFG) {
                    HookLogImportant(
                        "DetourPresent: no-callback FSR FG window %s — overlay route is now %s (runtimeOwns=%d)",
                        noCallbackFSRFG ? "STARTED" : "ENDED",
                        noCallbackFSRFG ? "UI-resource baseline + learned same-batch topmost route"
                                        : "normal ProcessFrame backbuffer",
                        (DXGIShared::DoesFGRuntimeOwnSwapchain() || HookHasRuntimeOwnedNativeFGPresentPath()) ? 1 : 0);
                    if (!noCallbackFSRFG) {
                        DX12_ClearNoCallbackFSRTopmostBatch("no-callback FSR window ended");
                    }
                }
            }
            if (noCallbackFSRFG) {
                // CRASH BOUNDARY: under runtime-owned native FSR FG, ProcessFrame's submission - its fence Signal and
                // completion wait included - must NEVER reach AMD's backbuffer/present queue (the documented
                // ffxQuery null-deref AV, session 20260621_191028). The proven baseline is UI-resource composition
                // on its owner queue. The topmost route below is deliberately different: after learning AMD/foreign
                // ordering, CE first appends a marker-only list to the already-occurring final ECL batch. Only after
                // that marker completes and proxy prework retires the UI baseline may the same-batch list blend CE,
                // so every transition output has exactly one visible owner. AMD observes no extra queue operation,
                // except while another overlay draws into this Present: then CE's one list follows it on the queue
                // that owns the buffer, without a Signal or a wait (dx12_hook_fsr_layer_order.h).
                const bool runtimeOwnsSwapchain =
                    DXGIShared::DoesFGRuntimeOwnSwapchain() || HookHasRuntimeOwnedNativeFGPresentPath();
                // STALE-LATCH SIGNAL: during ACTIVE no-callback FSR FG the game presents on AMD's SEPARATE FG
                // queue (live swapchain queue != origGame). Once the game recreates a native swapchain on its
                // own queue (live swapchain queue == origGame), AMD's FG swapchain is gone — a still-set
                // no-callback latch is stale and the backbuffer route is safe again (FSR->off recovery).
                const bool liveSwapchainQueueIsOriginalGameQueue = DX12_IsLiveSwapchainQueueOriginalGameQueue();
                // SUSPEND SIGNAL: native FSR FG explicitly disabled while AMD still owns the swapchain (no-callback
                // suspension — AMD keeps the swapchain but is NOT interpolating). NOTE (session 20260703_210021):
                // the backbuffer submit is NOT safe during a suspension after all — AMD stops flushing its
                // runtime queue while suspended, so CE's overlay GPU-completion fence never signals and this
                // present stalls ~1s (app → ~1 fps). So the route keeps a runtime-owned suspension on the BUNDLE
                // (kSkipBundleCovers), same as active FG; the backbuffer is reached only once the game owns its
                // OWN native swapchain again (liveSwapchainQueueIsOriginalGameQueue). This flag no longer relaxes
                // the route toward the backbuffer.
                const bool fsrFGDisabledSuspendPending = DX12_IsNativeFSRFGSuspendedDisablePending();
                // Defensive guard-rail signal: AMD actively interpolating on its own FG queue (runtime-owned, NOT
                // suspended, live queue is AMD's separate FG queue). The route never yields kMinimalBackbuffer for
                // ANY runtime-owned state now, so reaching the backbuffer branch here would be a logic regression.
                const bool amdActivelyInterpolatingOnFGQueue =
                    runtimeOwnsSwapchain && !fsrFGDisabledSuspendPending && !liveSwapchainQueueIsOriginalGameQueue;
                // A frame the route owns keeps it while AMD composes its outputs, also after the game's configure
                // for its next frame suspended FG (that frame's real output is composed after it).
                const bool topmostSameBatchEligible =
                    !steamOnlyTest &&
                    (amdActivelyInterpolatingOnFGQueue || DX12_IsFFXComposingFrameOwnedByTopmost()) &&
                    !g_SharedState.deviceRemovedFatal.load(std::memory_order_acquire) && !IsShuttingDown();
                // This runs after the foreign Present chain has submitted its command lists but before the
                // system Present when CE is below the chain; when CE is above it, the per-thread trace naturally
                // spans to the next entry. The ECL detour records both forms without resolving modules. Two equal
                // consecutive final-batch signatures arm a same-ECL append; instability immediately falls back
                // to AMD's UI-resource composition. No known-overlay allowlist is involved.
                {
                    CostScope topmostStage(CostStage::kFsrTopmost);
                    DX12_ObserveNoCallbackFSRTopmostPresent(pSwapChain, topmostSameBatchEligible,
                                                            ctx.presentOriginatorFrame);
                    // The output AMD composed - and CE copied in that batch - before its pacing wait is the one
                    // this Present shows: its recording time is now, not the composition's.
                    DX12_PublishCaptureAtPresent();
                }
                // bundleOverlayActivelyFiring is hardwired false: the fenced composite is driven ONLY from the
                // kSkipBundleCovers arm below, and while AMD owns the swapchain the route selects kSkipBundleCovers
                // regardless of this arg (active OR suspended). It is consulted only in the non-runtime-owned
                // escape hatch, where AMD does not own the swapchain and the backbuffer is genuinely safe.
                const ce::dx12_overlay_policy::NoCallbackFSRFGOverlayRoute noCallbackRoute =
                    ce::dx12_overlay_policy::ChooseNoCallbackFSRFGOverlayRoute(
                        runtimeOwnsSwapchain, liveSwapchainQueueIsOriginalGameQueue, fsrFGDisabledSuspendPending,
                        DX12_IsFFXUiResourceCachedForBundle(), /*bundleOverlayActivelyFiring=*/false);
                if (noCallbackRoute == ce::dx12_overlay_policy::NoCallbackFSRFGOverlayRoute::kSkipBundleCovers) {
                    // The overlay rides AMD's UI-resource composition. PRIMARY driver: the FFX proxy-present
                    // prework already composited (and re-asserted the substitute registration) on the GAME
                    // thread before AMD's proxy Present ran. This present arrives on AMD's PRESENTER thread
                    // for AMD's internal real swapchain and must then stay hands-off: blocking CE work here
                    // stalls AMD's pacing-critical presenter, and the substitute re-assert from this thread
                    // deadlocks the game permanently (session 20260701_213656 freeze dump: AMD's Present holds
                    // its swapchain criticalSection on the game thread while fence-spinning without timeout;
                    // registerUiResource from the presenter thread closes the cycle). FALLBACK driver: while
                    // the proxy hook is not live (not installed / game not presenting through it), drive the
                    // composite from here on CE's OWN fenced queue — WITHOUT the re-assert (it hard-refuses
                    // outside the prework) — so the overlay is never silently blank.
                    static std::atomic<bool> s_proxyDrivingEdge{false};
                    const bool proxyDriving = DX12_IsFFXProxyPresentHookDriving();
                    if (s_proxyDrivingEdge.exchange(proxyDriving, std::memory_order_relaxed) != proxyDriving) {
                        HookLogImportant(
                            "DetourPresent: no-callback FSR FG composite driver is now %s",
                            proxyDriving
                                ? "the proxy-present prework (game thread) — presenter-thread present is passthrough"
                                : "the DetourPresent fallback (presenter thread, composite only, no re-assert)");
                    }
                    if (!proxyDriving && !DX12_IsNoCallbackFSRTopmostBatchActive()) {
                        CostScope overlayStage(CostStage::kOverlay);
                        DX12_CompositeOverlayOntoCachedFFXUiResource();
                    }
                    DX12_AccountFFXRuntimeOutputForOverlayCoverage(pSwapChain, true);
                } else if (amdActivelyInterpolatingOnFGQueue) {
                    // DEFENSIVE GUARD RAIL: the backbuffer submit is forbidden ONLY while AMD is actively
                    // interpolating on its own FG queue. The route selector never produces kMinimalBackbuffer in
                    // that case, so reaching here is a logic regression at the exact crash boundary — log loudly
                    // and skip rather than risk the ffxQuery wedge. (A suspension, or a stale latch with the live
                    // present back on origGame, is NOT this case — those correctly take the backbuffer path below.)
                    static std::atomic<int> s_noCallbackBackbufferGuardLog{0};
                    const int guardLog = s_noCallbackBackbufferGuardLog.fetch_add(1, std::memory_order_relaxed);
                    if (guardLog < 20 || (guardLog % 300) == 0) {
                        HookLogImportant(
                            "DetourPresent: GUARD — refusing minimal backbuffer ProcessFrame while AMD actively "
                            "interpolates on its FG queue (crash boundary; overlay rides UI composition only) log=%d",
                            guardLog + 1);
                    }
                    DX12_AccountFFXRuntimeOutputForOverlayCoverage(pSwapChain, false);
                } else {
                    // Backbuffer submit is safe here: AMD does not own this swapchain (non-runtime-owned escape
                    // hatch), OR a no-callback SUSPENSION (FG disabled, AMD not interpolating), OR a STALE
                    // no-callback latch with the live present back on the game's own queue (FSR->off recovery).
                    // Draw via the minimal backbuffer path so the overlay is NEVER blank across these windows;
                    // once active interpolation resumes, control returns to the composite skip branch above.
                    CostScope overlayStage(CostStage::kOverlay);
                    DX12_ProcessFrameMinimal(pSwapChain, applicationSourcePresent,
                                             frameGenerationPresentationActive);
                }
            } else {
                CostScope overlayStage(CostStage::kOverlay);
                HandleDX12ProcessFrame(pSwapChain, applicationSourcePresent, frameGenerationPresentationActive);
            }
        } else if (!steamOnlyTest && DXGIShared::ShouldRunSharedD3D10Or11ProcessFrame(ctx.api)) {
            if (ctx.api == APIType::D3D10) {
                static std::atomic<int> s_d3d10ProcessFrameLogCount{0};
                const int logCount = s_d3d10ProcessFrameLogCount.fetch_add(1, std::memory_order_relaxed);
                if (logCount < 5) {
                    HookLogImportant(
                        "DetourPresent: Routing D3D10 swapchain through shared DX10/DX11 ProcessFrame path #%d",
                        logCount + 1);
                }
            }
            CostScope overlayStage(CostStage::kOverlay);
            HandleDX11ProcessFrame(pSwapChain, true);
            perfRow.TakeFramePhases();
        }
    }

    // FPS Limiter - arm frame pacing before present. Explicit CE-owned Reflex
    // cadence is finished after Present returns so the wait happens before the
    // game starts building the next frame.
    //
    // This is a unique application-present boundary: IsRecursivePresent() and
    // the IsInWrapperPresent() early return above already rejected every
    // nested, cross-thread and wrapper-owned re-entry, so a second Apply() for
    // one presented frame cannot reach here and the limiter must gate the
    // cadence grid on every entry instead of on a duplicate-present time
    // window. A Present the FG runtime's callback proved to be one of its
    // outputs is paced as that single output (PresentSite::kRuntimeOutputPresent),
    // an interposer's private chain as its outputs (ce::interposer_output_pacing),
    // and Streamline's own outputs as the final-output boundary they are where
    // the game's Present never reaches this hook (IsStreamlineFinalOutputForLimiter).
    {
        const int64_t limiterStartUs = perfRow.NowUs();
        CostScope limiterStage(CostStage::kLimiter);
        const bool runtimeOutput =
            ctx.callbackProvenRuntimeOutput || DX12_IsNoCallbackFSRFinalOutputCaptureAvailable();
        ApplyFpsLimiterStage(pSwapChain, true,
                             ce::fps_limiter_policy::ResolveDxgiPresentSite(
                                 runtimeOutput,
                                 IsStreamlineFinalOutputForLimiter(
                                     pSwapChain, ctx.api == APIType::D3D12, ctx.streamlineFGRunning,
                                     ctx.callerFromStreamlineModule, ctx.callerFromFFXFrameGenerationModule,
                                     runtimeOutput),
                                 IsPresentOnPresentInterposerPrivateOutputChain()));
        perfRow.NoteFpsLimitWaitSince(limiterStartUs);
        preLimiterCapture.Close();

        ProcessPresentVSyncOverride(SyncInterval, Flags, pSwapChain);
    }

    // Always wait for overlay fence before Present.  The overlay ECL was
    // submitted during ProcessFrame (non-deferred), so the fence signals
    // completion before the buffer flips.
    // Skip during runtime-owned native FG presentation (including no-callback FSR FG):
    // the runtime presentation queue must not be stalled with overlay fence queries.
    const bool runtimeOwnedNativeFGPresent =
        DXGIShared::DoesFGRuntimeOwnSwapchain() || HookHasRuntimeOwnedNativeFGPresentPath();
    if (ctx.api == APIType::D3D12 && !DX12_IsNativeFSRInternalNoCallbackCompositionActive() &&
        !runtimeOwnedNativeFGPresent) {
        // DIAGNOSTIC: time the overlay-completion wait (one half of the present-thread cost; the
        // other is the real Present call timed below). Compare 32-bit vs 64-bit; a multi-second
        // wait here means CE's overlay GPU work hung, vs a slow real Present means the swapchain
        // flip blocked on the hung GPU.
        LARGE_INTEGER diagWaitT0, diagWaitT1, diagWaitFreq;
        ce::hook_clock::QueryCounter(&diagWaitT0);
        {
            CostScope overlayWaitStage(CostStage::kOverlayWait);
            InvokeDX12WaitForOverlayCompletion(nullptr);
        }
        ce::hook_clock::QueryCounter(&diagWaitT1);
        QueryPerformanceFrequency(&diagWaitFreq);
        const double diagWaitMs =
            (double)(diagWaitT1.QuadPart - diagWaitT0.QuadPart) * 1000.0 / (double)diagWaitFreq.QuadPart;
        if (diagWaitMs >= 5.0) {
            static std::atomic<int> s_diagWaitLog{0};
            const int n = s_diagWaitLog.fetch_add(1, std::memory_order_relaxed);
            if (n < 200 || (n % 50) == 0) {
                HookLogImportant("DX12 DIAG: overlay-completion wait SLOW %.1fms (tid=0x%04lX)", diagWaitMs,
                                 GetCurrentThreadId());
            }
        }
    }

    // Streamline external-overlay transport guard. On Steam's E9/vtable-hook
    // topology s_slRoutingActive intentionally remains false for the complete
    // swapchain lifetime, so this is a topology boundary rather than a startup
    // lifetime test. The guarded Steam path is allowed only on the verified
    // application source-Present thread; runtime-generated worker Presents use
    // the bypass trampoline and cannot synchronously enter a foreign handler.
    ce::present_stall::DownCallProbe stallProbe(ctx.api == APIType::D3D12);
    if (ctx.callerFromStreamlineModule &&
        !dxgi_shared_s_slRoutingActive.load(std::memory_order_relaxed) &&
        ctx.steamOverlayLoaded) {
        // After its forward, this transport ends like the normal route below. Without the stages its deferred Signal
        // read as `core_policy` (mean 28-68 us, p95 106-180, with `deferred_signal` n=0, 20261104_195245).
        const auto finishTransportPresent = [&](HRESULT presentHr) {
            stallProbe.Finish();
            ce::present_stage_cost::EnterStage(CostStage::kPostPresent);
            if (ctx.api == APIType::D3D12) {
                CostScope deferredSignalStage(CostStage::kDeferredSignal);
                InvokeDX12FlushDeferredSignal();
            }
            return FinishForwardedPresent(pSwapChain, SyncInterval, Flags, ctx.api, presentHr, "Present");
        };
        HRESULT guardedSteamHr = S_OK;
        // A declined invoke presents nothing: the forward below restarts the down-call's clock.
        perfRow.BeginPresentCall();
        if (TryInvokeGuardedExternalSteamOverlayPresent(pSwapChain, SyncInterval, Flags,
                                                        "SL external-overlay vtable transport",
                                                        &guardedSteamHr)) {
            perfRow.EndPresentCall();
            return finishTransportPresent(guardedSteamHr);
        }

        PFN_Present bypass = EnsurePresentBypassTrampoline();
        if (bypass) {
            static std::atomic<int> s_streamlineExternalOverlayBypassCount{0};
            int bypassNum = s_streamlineExternalOverlayBypassCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (bypassNum <= 10 || (bypassNum % 500) == 0) {
                HookLogImportant(
                    "DetourPresent: Streamline external-overlay transport bypass #%d "
                    "(sourceTid=0x%04lX tid=0x%04lX)",
                    bypassNum, DX12_GetGamePresentThreadId(), GetCurrentThreadId());
            }
            stallProbe.Restart();
            perfRow.BeginPresentCall();
            HRESULT bypassHr = ForwardPresentThrough(bypass, pSwapChain, SyncInterval, Flags);
            perfRow.EndPresentCall();
            return finishTransportPresent(bypassHr);
        }
        stallProbe.Restart();
    }

    HRESULT hr;
    perfRow.BeginPresentCall();
    if (startupTransportBypass) {
        hr = ForwardPresentThrough(dxgi_shared_oPresentBypass, pSwapChain, SyncInterval, Flags);
    } else if (dxgi_shared_s_slRoutingActive.load(std::memory_order_acquire)) {
        ce::fg_runtime::RuntimeMode runtimeMode = ce::fg_runtime::RuntimeMode::kOff;
        bool runtimeOwnedNativeFGPresentPath = false;
        // Safety: if SL routing is still active while the native FSR path owns
        // presentation, force-disable it. The effective runtime label alone is
        // not sufficient here because the explicit native-FSR OFF teardown window
        // can still be runtime-owned while temporarily publishing Off.
        if (ShouldKeepSLPresentRoutingDisabledNow(&runtimeMode, &runtimeOwnedNativeFGPresentPath)) {
            static int s_fsrlatchCount = 0;
            int latchNum = ++s_fsrlatchCount;
            if (latchNum <= 5) {
                HookLogImportant(
                    "DetourPresent: SL routing was active while native FG owned Present routing — "
                    "force-disabling SL routing (latch #%d, runtime=%s runtimeOwnedNativeFG=%d). Present will go "
                    "through trampoline directly.",
                    latchNum, ce::fg_runtime::GetRuntimeModeName(runtimeMode), runtimeOwnedNativeFGPresentPath ? 1 : 0);
            }
            dxgi_shared_s_slRoutingActive.store(false, std::memory_order_release);
            hr = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
        } else {
            // Route through oPresent which has SL's JMP (E9 or FF 25).  This
            // lets SL process FG.  SL's trampoline will re-enter DetourPresent
            // (handled above — forwarded to oPresentTrampoline for real Present).
            static std::atomic<int> s_slCallCount{0};
            int slCallNum = s_slCallCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (slCallNum <= 20 || (slCallNum % 500) == 0) {
                HookLog("DetourPresent: Calling oPresent=%p (SL route, call #%d, tid=0x%04lX)", dxgi_shared_oPresent, slCallNum,
                        GetCurrentThreadId());
            }
            {
                CostScope limiterStage(CostStage::kLimiter);
                WaitBackbufferFrameLatency(pSwapChain);
            }
            stallProbe.Restart();
            perfRow.BeginPresentCall();
            hr = ForwardPresentThrough(dxgi_shared_oPresent, pSwapChain, SyncInterval, Flags);
            if (slCallNum <= 20 || (slCallNum % 500) == 0) {
                HookLog("DetourPresent: oPresent returned hr=0x%08lX (call #%d)", hr, slCallNum);
            }
        }
    } else {
        static std::atomic<int> s_nonSlPresentCount{0};
        int nonSlNum = s_nonSlPresentCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (nonSlNum == 1 || (nonSlNum % 1000) == 0) {
            HookLog("DetourPresent: non-SL routing path (call #%d, slRouting=%d, tid=0x%04lX)", nonSlNum,
                    dxgi_shared_s_slRoutingActive.load(std::memory_order_relaxed), GetCurrentThreadId());
        }
        hr = CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    }
    perfRow.EndPresentCall();
    stallProbe.Finish();

    // Note: The Steam ECL deferred overlay handling was removed in build 0.1.2964.
    // The ECL-hook approach (builds 0.1.2960-2963) was a dead end — Steam's ECL
    // only fires on frame #1, making deferral useless.  The real root cause was
    // the wrong Steam invocation path in CallOriginalPresent (explicit hook
    // skipped the E9 JMP chain).  Fix confirmed working on Strange Brigade DX12:
    // overlay ECL submitted normally, Steam called through E9 JMP at presentOriginal,
    // all three layers (game, CE overlay, Steam overlay) visible simultaneously.

    // Everything from here to the detour's end, scope-guard teardown included, is
    // post-present bookkeeping.
    ce::present_stage_cost::EnterStage(CostStage::kPostPresent);
    // Flush deferred overlay fence Signal AFTER Present.  The NVIDIA driver
    // stalls the GPU when Signal sits between our overlay ECL and Present.
    // Skipped only on AMD's native FSR presentation queue; see
    // ShouldFlushDeferredOverlaySignalAfterHookedPresent.
    {
        CostScope deferredSignalStage(CostStage::kDeferredSignal);
        FlushDX12DeferredOverlaySignalAfterHookedPresent(ctx.api == APIType::D3D12, "Present");
    }
    return FinishForwardedPresent(pSwapChain, SyncInterval, Flags, ctx.api, hr, "Present");
}
}

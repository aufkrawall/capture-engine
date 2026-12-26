#include "dx12_hook_internal.h"
#include "hook/runtime/hook_clock.h"
#include "dx12_hook_ffx_shared.h"
#include "dx12_hook_fsr_layer_order.h"

#include <psapi.h>
#include "hook/d3d12/dx12_overlay_policy/ffx_substitute_retirement.h"
#include "hook/pacing/pacing_trace_boundary.h"

static void DX12_RemoveFFXProxyPresentHookLocked(const char* reason);  // defined below

static bool DX12_CompositeOverlayOntoCachedFFXUiResourceOnOwnerQueue(IDXGISwapChain* proxy, bool clearOnly = false) {
    ID3D12Resource* uiTexture = nullptr;
    uint32_t ffxState = 0;
    uint32_t flags = 0;
    bool isSubstitute = false;
    bool needsTransparentClear = false;
    {
        std::lock_guard<std::recursive_mutex> lock(dx12_hook_g_FFXUiCompositeMutex);
        uiTexture = g_CachedFFXUiTexture.load(std::memory_order_acquire);
        if (uiTexture) {
            uiTexture->AddRef();
            ffxState = g_CachedFFXUiState.load(std::memory_order_acquire);
            flags = g_CachedFFXUiFlags.load(std::memory_order_acquire);
            isSubstitute = g_CEUiSubstitutes.IsRegistered(uiTexture);
            needsTransparentClear = g_BundleTargetNeedsTransparentClear.load(std::memory_order_acquire);
        }
    }
    if (!uiTexture) {
        return false;
    }
    if (clearOnly && !isSubstitute) {
        // A game-owned UI resource is rewritten by its producer before proxy Present. Never erase that content;
        // simply stop injecting CE once the final-batch route has completion proof. A CE-owned substitute has
        // no producer, so it needs the explicit transparent retirement below.
        uiTexture->Release();
        return true;
    }

    const AcquiredNativeFSROwnerQueue ownerQueue = AcquireNativeFSRSwapchainPresentationQueue(proxy, uiTexture);
    if (!ownerQueue.queue) {
        static std::atomic<int> s_missingBindingLogCount{0};
        const int logCount = s_missingBindingLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FSR active UI-resource overlay has no target-compatible proxy owner queue "
                "(proxy=%p target=%p substitute=%d log=%d); owner-queue route unavailable",
                proxy, uiTexture, isSubstitute ? 1 : 0, logCount + 1);
        }
        // A CE-owned substitute has no incoming game-queue writer, so the legacy completion-waited route
        // remains a safe compatibility fallback for an unknown FFX descriptor revision. A game-owned UI
        // texture cannot use this fallback here because a foreign-queue write would race its producer.
        const bool rendered = !clearOnly && isSubstitute &&
                              DX12_CompositeOverlayOntoFFXUiResource(uiTexture, ffxState, flags);
        uiTexture->Release();
        return rendered;
    }

    ce::dx12_ffx_suspend_overlay::RenderRequest request = {};
    request.proxySwapChain = proxy;
    request.presentationQueue = ownerQueue.queue;
    request.targetResource = uiTexture;
    request.targetState = GetDX12StateFromFFXResourceState(ffxState);
    request.clearTransparent = clearOnly || needsTransparentClear;
    request.renderOverlay = !clearOnly;
    request.applyPostProcess = false;
    // A retirement is CE's own target, not this frame's output: it must not take the backbuffer-indexed slot
    // the same prework's backbuffer overlay needs (FlowInjectFGSwitch refused that draw as in-flight reuse).
    request.reservedSlot = clearOnly;
    request.routeName = clearOnly
                            ? "active-ui-resource-retire-ce-pixels"
                            : (ownerQueue.route ==
                                       ce::dx12_overlay_policy::NativeFSROwnerQueueRoute::kStreamlineUnderlyingGameQueue
                                   ? "active-ui-resource-streamline-unwrapped"
                                   : "active-ui-resource");
    request.submitCommandList = &SubmitNativeFSROwnerQueueOverlayCommandList;
    request.signalFence = &SignalNativeFSROwnerQueueOverlayFence;
    request.hdr = DX12_ResolveRuntimeOwnedOverlayTargetHDRState(uiTexture->GetDesc().Format);
    const bool rendered = ce::dx12_ffx_suspend_overlay::Render(request);
    ownerQueue.queue->Release();
    uiTexture->Release();

    return rendered;
}

bool DX12_IsFFXProxyPresentHookInstalled() {
    return g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire);
}

void DX12_AccountFFXRuntimeOutputForOverlayCoverage(IDXGISwapChain* realSwapChain, bool overlayRouteLive) {
    // An output attributed to the frame it shows is judged by that frame's owner and its own topmost draw. Judging it
    // by the latest prework instead credited AMD's pipelined outputs to the wrong frame: the output after a topmost
    // grant counted as uncovered although its frame carried the UI baseline (session 20261003_120641).
    DX12FFXOutputAttribution output;
    if (overlayRouteLive && DX12_TakeFFXOutputAttribution(&output) &&
        output.record.owner != ce::dx12_overlay_policy::FFXFrameOverlayOwner::kUnknown) {
        const auto verdict =
            ce::dx12_overlay_policy::JudgeFrameExactFFXOutput(output.record.owner, output.topmostDrawn);
        if (!verdict.covered || verdict.doubleDrawn) {
            static std::atomic<int> s_frameVerdictLogCount{0};
            const int logCount = s_frameVerdictLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "[OVERLAY COVERAGE] AMD FG output of frame %llu %s (owner=%s topmostDrawn=%d sc=%p log=%d)",
                    static_cast<unsigned long long>(output.frame),
                    verdict.doubleDrawn ? "drawn TWICE" : "has NO overlay owner",
                    ce::dx12_overlay_policy::FFXFrameOverlayOwnerName(output.record.owner),
                    output.topmostDrawn ? 1 : 0, realSwapChain, logCount + 1);
            }
        }
        AccountPresentForOverlayCoverageVerdict(verdict.covered, verdict.doubleDrawn, "FFXRuntimeOutputFrame",
                                                realSwapChain);
        return;
    }
    // Frame-agnostic: AMD composes the one UI resource the prework composited onto every output of that frame, so
    // the first output judged after a prework stands on its draw and the frame's later outputs inherit it; a frame
    // whose composite failed is uncovered from its first output on.
    static std::atomic<uint64_t> s_lastJudgedPrework{0};
    const uint64_t prework = g_FFXProxyPreworkCount.load(std::memory_order_acquire);
    const bool laterOutputOfJudgedFrame =
        overlayRouteLive && s_lastJudgedPrework.exchange(prework, std::memory_order_acq_rel) == prework;
    AccountPresentForOverlayCoverage(laterOutputOfJudgedFrame,
                                     overlayRouteLive ? "FFXRuntimeOutput" : "FFXRuntimeOutputRefused", realSwapChain);
}

bool DX12_IsCurrentThreadInsideFFXProxyPresentPrework() {
    return t_InsideFFXProxyPresentPrework;
}

bool DX12_IsFFXProxyPresentHookDriving() {
    if (!g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    LARGE_INTEGER now, freq;
    ce::hook_clock::QueryCounter(&now);
    QueryPerformanceFrequency(&freq);
    const uint64_t lastPrework = g_FFXProxyPreworkLastQpc.load(std::memory_order_acquire);
    if (!lastPrework || freq.QuadPart <= 0) {
        // Until the detour has actually performed prework, keep the real-present fallback alive. Treating a
        // freshly patched-but-never-entered proxy as the live driver creates a deterministic first-frame gap.
        return false;
    }
    const double ageMs = static_cast<double>(now.QuadPart - lastPrework) * 1000.0 / static_cast<double>(freq.QuadPart);
    return ageMs < 1000.0;
}

// Whether the UI resource registered for this frame keeps the frame's pixels until AMD composed its outputs: AMD
// copies it (ENABLE_INTERNAL_UI_DOUBLE_BUFFERING), or the registered texture changes every frame (the game's own
// double buffering, CE's alternating substitute). Prework only (game thread); textures are compared, never used.
static bool DX12_IsFFXUiResourceKeptPerFrame() {
    static ID3D12Resource* s_previousTexture = nullptr;
    static uint32_t s_consecutiveChanges = 0;
    ID3D12Resource* texture = g_CachedFFXUiTexture.load(std::memory_order_acquire);
    s_consecutiveChanges = texture && texture != s_previousTexture ? s_consecutiveChanges + 1 : 0;
    s_previousTexture = texture;
    const bool swapchainCopy = (g_CachedFFXUiFlags.load(std::memory_order_acquire) &
                                ce::ffx_api::kUiCompositionEnableInternalDoubleBuffering) != 0;
    // Two changes in a row: one change is a new registration, not a per-frame rotation.
    const bool perFrame = swapchainCopy || s_consecutiveChanges >= 2;
    static int s_lastLogged = -1;
    if (s_lastLogged != (perFrame ? 1 : 0)) {
        s_lastLogged = perFrame ? 1 : 0;
        HookLogImportant(
            "[OVERLAY LAYER] FFX UI resource %s (texture=%p swapchainCopy=%d) — %s",
            perFrame ? "kept per frame" : "read live by AMD (one texture, no swapchain copy)", (void*)texture,
            swapchainCopy ? 1 : 0,
            perFrame ? "the final-batch route may take over at a frame boundary"
                     : "the UI baseline stays the overlay's only owner");
    }
    return perFrame;
}

// `shown`: the Present shows the frame (no DXGI_PRESENT_TEST).
static void DX12_RunFFXProxyPrePresentWork(IDXGISwapChain* proxy, const char* entryPoint, uint64_t frame, bool shown) {
    const bool nativeNoCallbackCompositionActive = DX12_IsNativeFSRInternalNoCallbackCompositionActive();
    const bool protectedStartupBackbufferRoute =
        ce::dx12_overlay_policy::ShouldUseProtectedOfficialFFXStartupProxyBackbufferRoute(
            dx12_hook_g_ProtectedOfficialFFXStartupSwapchainPending.load(std::memory_order_acquire),
            HasResolvedOfficialFFXStartupPath(), DX12_IsFFXProxyPresentHookInstalled());
    if (!nativeNoCallbackCompositionActive && !protectedStartupBackbufferRoute) {
        return;
    }
    if (!protectedStartupBackbufferRoute) {
        const bool runtimeOwnsSwapchain =
            DXGIShared::DoesFGRuntimeOwnSwapchain() || HookHasRuntimeOwnedNativeFGPresentPath();
        const auto route = ce::dx12_overlay_policy::ChooseNoCallbackFSRFGOverlayRoute(
            runtimeOwnsSwapchain, DX12_IsLiveSwapchainQueueOriginalGameQueue(),
            DX12_IsNativeFSRFGSuspendedDisablePending(), DX12_IsFFXUiResourceCachedForBundle(),
            /*bundleOverlayActivelyFiring=*/false);
        if (route != ce::dx12_overlay_policy::NoCallbackFSRFGOverlayRoute::kSkipBundleCovers) {
            return;
        }
    }

    t_InsideFFXProxyPresentPrework = true;
    auto preworkScope = ce::make_scope_guard([]() { t_InsideFFXProxyPresentPrework = false; });
    LARGE_INTEGER qpc;
    ce::hook_clock::QueryCounter(&qpc);
    g_FFXProxyPreworkLastTid.store(GetCurrentThreadId(), std::memory_order_release);
    const uint64_t preworkNum = g_FFXProxyPreworkCount.fetch_add(1, std::memory_order_relaxed) + 1;
    g_SharedFpsLimiter.SetInjectFinalOutputCaptureAvailable(DX12_IsNoCallbackFSRFinalOutputCaptureAvailable());

    // A pending screenshot must read the application frame and the game's UI resource before the overlay composite
    // below draws CE onto that UI resource. Both run on the game queue, so submission order is the copy order.
    DX12_ServiceFSRNoCallbackScreenshotIfPending(proxy);

    // Active FG composites onto the cached/substituted UI texture before re-asserting its registration.
    // Both are game-thread-safe here: AMD's criticalSection is NOT held by this thread yet (Present enters it
    // after we forward), so the re-assert follows the exact lock order of the game's own per-frame register.
    //
    // BACKBUFFER EXCEPTIONS: disabled configure suspension and protected startup arming present the proxy
    // backbuffer without interpolation. Draw directly on that backbuffer via the target-compatible FFX owner
    // queue. Queue order guarantees game draw -> CE overlay -> AMD's internal gameFence handoff -> Present,
    // without the staged internal present queue or a CPU wait. AMD's no-interpolation present still blends the
    // registered UI resource over that backbuffer (presentWithUiComposition), so a CE-owned substitute is
    // cleared once on entry - it has no producer, and its last overlay frame would otherwise ghost on top
    // (GTA V Enhanced quit dialog, 20261018_210920). The substitute re-assert stays skipped.
    //
    // NO UI RESOURCE: a game that registers none (its HUD is part of the interpolated image) gets nothing
    // composited over AMD's outputs. Until the final-batch route is proven the overlay takes the same path as that
    // HUD - the proxy backbuffer AMD interpolates and presents, drawn here like the two exceptions above (FG flow
    // test FlowFSR without a UI resource: every FSR FG output had no overlay). Then the final-batch route draws
    // every output after AMD composed it, generated ones included (ChooseFFXProxyPreworkRoute).
    using ce::dx12_overlay_policy::FFXProxyPreworkRoute;
    bool composited;
    bool topmostBatchOwnsOverlay = false;
    bool overlayAtPresent = false;
    const bool suspendBackbufferRoute = !protectedStartupBackbufferRoute && DX12_IsNativeFSRFGSuspendedDisablePending();
    const bool uiResourceRegistered = DX12_IsFFXUiResourceCachedForBundle();
    // Only a frame without a UI resource asks for the proof here; the UI-resource handover below makes its own.
    const bool noUiResourceTopmostReady = !protectedStartupBackbufferRoute && !suspendBackbufferRoute &&
                                          !uiResourceRegistered && DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership();
    FFXProxyPreworkRoute preworkRoute = ce::dx12_overlay_policy::ChooseFFXProxyPreworkRoute(
        protectedStartupBackbufferRoute, suspendBackbufferRoute, uiResourceRegistered, noUiResourceTopmostReady);
    if (preworkRoute == FFXProxyPreworkRoute::kNoUiResourceTopmost) {
        topmostBatchOwnsOverlay = DX12_SetNoCallbackFSRTopmostBatchOwnership(
            true, "no UI resource: the final-batch route draws every output AMD composes");
        if (!topmostBatchOwnsOverlay) {
            // The proof was lost between the check and the grant: this frame keeps the backbuffer.
            preworkRoute = FFXProxyPreworkRoute::kNoUiResourceBackbuffer;
        }
    } else if (preworkRoute == FFXProxyPreworkRoute::kNoUiResourceBackbuffer) {
        DX12_SetNoCallbackFSRTopmostBatchOwnership(false, "no UI resource: the proxy backbuffer owns this frame");
    }
    const bool proxyBackbufferRoute = ce::dx12_overlay_policy::IsFFXProxyBackbufferRoute(preworkRoute);
    const int currentPreworkRoute = static_cast<int>(preworkRoute);
    const char* const preworkRouteName = ce::dx12_overlay_policy::FFXProxyPreworkRouteName(preworkRoute);
    static ID3D12Resource* s_substituteRetiredForBackbufferRoute = nullptr;  // compared, never dereferenced
    if (preworkRoute == FFXProxyPreworkRoute::kNoUiResourceTopmost) {
        // Nothing to draw or retire on the game thread: the frame's backbuffer stays the game's own.
        composited = true;
    } else if (proxyBackbufferRoute) {
        ID3D12Resource* registeredSubstitute = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lock(dx12_hook_g_FFXUiCompositeMutex);
            ID3D12Resource* cached = g_CachedFFXUiTexture.load(std::memory_order_acquire);
            registeredSubstitute = g_CEUiSubstitutes.IsRegistered(cached) ? cached : nullptr;
        }
        if (ce::dx12_overlay_policy::ShouldRetireCESubstituteBeforeProxyBackbufferRoute(
                true, registeredSubstitute != nullptr, s_substituteRetiredForBackbufferRoute == registeredSubstitute)) {
            const bool retired = DX12_CompositeOverlayOntoCachedFFXUiResourceOnOwnerQueue(proxy, /*clearOnly=*/true);
            static std::atomic<int> s_retireFailures{0};
            const int failures = retired ? 0 : s_retireFailures.fetch_add(1, std::memory_order_relaxed) + 1;
            if (retired) {
                s_substituteRetiredForBackbufferRoute = registeredSubstitute;
            }
            if (retired || failures <= 3 || (failures % 300) == 0) {
                HookLogImportant(
                    "[OVERLAY LAYER] CE substitute UI texture %s before the %s route (substitute=%p failures=%d) - "
                    "AMD blends the registered UI resource over the proxy backbuffer without interpolation too",
                    retired ? "cleared" : "could NOT be cleared", preworkRouteName, (void*)registeredSubstitute,
                    failures);
            }
        }
        // Overlays drawing in the Present chain: CE's follows them, to the back buffer AMD presents this frame in.
        overlayAtPresent = shown && preworkRoute == FFXProxyPreworkRoute::kSuspendBackbuffer &&
                           DX12_PlaceFsrPassthroughOverlay(proxy).atPresent;
        composited =
            DX12_CompositeOverlayOntoSuspendBackbuffer(proxy, preworkRouteName, overlayAtPresent) || overlayAtPresent;
    } else {
        s_substituteRetiredForBackbufferRoute = nullptr;
        // A marker-only append first proves the learned final ECL route without blending CE a second time.
        // Only after that marker completes and this prework retires the old UI pixels may the same-batch route
        // draw. Revoking the grant before the UI baseline resumes also closes the completion-between-prework-
        // and-ECL race: every output has exactly one CE overlay owner.
        //
        // AMD composes a frame's outputs from the UI resource registered for it: its own copy, or the texture
        // itself, which the game then keeps intact per frame (alternating textures; CE's substitute alternates
        // too). A game registering one texture every frame without AMD's copy rewrites it while AMD still
        // composes the previous frame: retiring the baseline at a frame boundary would leave those late outputs
        // with whichever pixels AMD reads, so the UI baseline stays the only owner there.
        const bool topmostBatchReady =
            DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership() && DX12_IsFFXUiResourceKeptPerFrame();
        static std::atomic<bool> s_uiBaselineRetiredForTopmost{false};
        if (topmostBatchReady) {
            topmostBatchOwnsOverlay = s_uiBaselineRetiredForTopmost.load(std::memory_order_acquire);
            if (!topmostBatchOwnsOverlay) {
                topmostBatchOwnsOverlay =
                    DX12_CompositeOverlayOntoCachedFFXUiResourceOnOwnerQueue(proxy, /*clearOnly=*/true);
                if (topmostBatchOwnsOverlay) {
                    s_uiBaselineRetiredForTopmost.store(true, std::memory_order_release);
                }
            }
        } else {
            s_uiBaselineRetiredForTopmost.store(false, std::memory_order_release);
        }
        topmostBatchOwnsOverlay = DX12_SetNoCallbackFSRTopmostBatchOwnership(
            topmostBatchOwnsOverlay,
            topmostBatchOwnsOverlay ? "UI baseline retired after activation proof"
                                    : "UI baseline owns this output");
        composited = topmostBatchOwnsOverlay ||
                     DX12_CompositeOverlayOntoCachedFFXUiResourceOnOwnerQueue(proxy);
        if (composited) {
            const auto reRegistration = FFXHook_ReRegisterSubstituteUiResource();
            if (reRegistration == FFXSubstituteUiReRegistrationResult::kFailed) {
                composited = false;
            }
        } else {
            static std::atomic<int> s_reassertSuppressedLogCount{0};
            const int logCount = s_reassertSuppressedLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "DX12: FFX proxy prework did not re-register the substitute UI resource because the "
                    "overlay composite lacked owner-queue submission proof (log=%d)",
                    logCount + 1);
            }
        }
        static std::atomic<bool> s_topmostBatchYieldEdge{false};
        if (s_topmostBatchYieldEdge.exchange(topmostBatchOwnsOverlay, std::memory_order_acq_rel) !=
            topmostBatchOwnsOverlay) {
            HookLogImportant(
                "[OVERLAY LAYER] FFX UI-resource overlay %s the no-callback topmost same-batch route — "
                "the baseline resumes automatically if final-batch completion proof is lost",
                topmostBatchOwnsOverlay ? "YIELDS TO" : "RESUMES FROM");
        }
    }
    static std::atomic<void*> s_lastPreworkRouteProxy{nullptr};
    static std::atomic<int> s_lastPreworkRoute{-1};
    void* previousPreworkProxy = s_lastPreworkRouteProxy.exchange(proxy, std::memory_order_acq_rel);
    const int previousPreworkRoute = s_lastPreworkRoute.exchange(currentPreworkRoute, std::memory_order_acq_rel);
    static std::atomic<uint32_t> s_preworkRouteTransitions{0};
    if ((previousPreworkProxy != proxy || previousPreworkRoute != currentPreworkRoute) &&
        ce::log_meter::ShouldLogCadence(s_preworkRouteTransitions.fetch_add(1, std::memory_order_relaxed) + 1, 40,
                                        300)) {
        HookLogImportant(
            "DX12: FFX proxy overlay route transition %s -> %s at prework #%llu (proxy=%p composited=%d "
            "transitions=%u) — "
            "the first present after the configure transition or route proof selected the new target",
            previousPreworkProxy != proxy || previousPreworkRoute < 0
                ? "uninitialized"
                : ce::dx12_overlay_policy::FFXProxyPreworkRouteName(
                      static_cast<FFXProxyPreworkRoute>(previousPreworkRoute)),
            preworkRouteName, static_cast<unsigned long long>(preworkNum), (void*)proxy, composited ? 1 : 0,
            s_preworkRouteTransitions.load(std::memory_order_relaxed));
    }
    // A merely-entered detour is not coverage. Publish the live-driver heartbeat only after the command list
    // was submitted; otherwise immediately reactivate the real-present fallback for this same transition.
    g_FFXProxyPreworkLastQpc.store(composited ? static_cast<uint64_t>(qpc.QuadPart) : 0, std::memory_order_release);
    // Who draws this frame's outputs (judged per frame: dx12_overlay_policy/ffx_output_frames.h).
    using ce::dx12_overlay_policy::FFXFrameOverlayOwner;
    ce::dx12_overlay_policy::FFXFrameOwnerRecord owner;
    owner.owner = topmostBatchOwnsOverlay ? FFXFrameOverlayOwner::kTopmost
                  : overlayAtPresent      ? FFXFrameOverlayOwner::kAtPresent
                  : composited            ? FFXFrameOverlayOwner::kBaseline
                                          : FFXFrameOverlayOwner::kNone;
    if (composited && !proxyBackbufferRoute && !topmostBatchOwnsOverlay) {
        g_FFXUiResourceCompositionActive.store(true, std::memory_order_release);
        g_FFXUiCompositeLastTickMs.store(ce::hook_clock::TickCount64(), std::memory_order_release);
        NoteDX12OverlayRendered(DX12OverlayRenderRoute::kFFXPresentCallback, /*frameAttributed=*/true);
    }
    DX12_RecordFFXFrameOverlayOwner(frame, owner);

    static std::atomic<int> s_preworkLog{0};
    const int n = s_preworkLog.fetch_add(1, std::memory_order_relaxed);
    if (n < 10 || (n % 600) == 0) {
        HookLogImportant(
            "DX12: FFX proxy-present prework #%llu via %s (proxy=%p tid=0x%04lX composited=%d route=%s) — composite "
            "on the GAME thread before AMD's Present (log=%d)",
            static_cast<unsigned long long>(preworkNum), entryPoint ? entryPoint : "Present", (void*)proxy,
            GetCurrentThreadId(), composited ? 1 : 0, preworkRouteName, n + 1);
    }
}

// The application's own Present, on the game thread, once per rendered frame.
// AMD's frame-generation swapchain takes it here and issues the real DXGI
// presents for the interpolated and application outputs later from its own
// presenter thread, so CE's DetourPresent below the chain only ever observes
// runtime presents. Without this classification the PC-latency correlator has
// no application frame to attribute a displayed transition to: it models the
// generator hold as one output interval instead of measuring how long the
// runtime actually held the frame, and the published estimate collapses toward
// that floor (session 20260904_034526: 45 ms under FSR FG against 70 ms of real
// Reflex/PCL markers at the same application and output cadence).
static void DX12_ObserveFFXProxyApplicationSourcePresent(int64_t presentQpcUs) {
    auto* metrics = DXGIShared::GetPerformanceMetrics();
    const bool active = metrics && metrics->IsFGActive();
    static std::atomic<bool> s_applicationSourceStreamActive{false};
    if (s_applicationSourceStreamActive.exchange(active, std::memory_order_relaxed) != active) {
        HookLogImportant(
            "DX12: FFX proxy present %s the PC-latency application-source stream — the generator hold is now %s",
            active ? "FEEDS" : "no longer feeds",
            active ? "measured against the game's own Present"
                   : "irrelevant (frame generation inactive; DetourPresent classifies source frames again)");
    }
    if (!active) {
        return;
    }
    metrics->ObserveApplicationPresent(presentQpcUs);
}

// Apply at the application boundary so AMD sees the same VSync intent that
// its generated outputs will use. Rewriting only the inner DXGI call is too late.
static void DX12_ApplyFFXProxyVSyncOverride(UINT& syncInterval, UINT& flags) {
    if ((flags & DXGI_PRESENT_TEST) != 0)
        return;
    const UINT incomingSync = syncInterval;
    const UINT incomingFlags = flags;
    ProcessVSyncOverride(syncInterval, flags);
    static thread_local UINT previousSync = UINT_MAX;
    static thread_local UINT previousFlags = UINT_MAX;
    static thread_local UINT previousIncomingSync = UINT_MAX;
    static thread_local UINT previousIncomingFlags = UINT_MAX;
    if (previousSync != syncInterval || previousFlags != flags ||
        previousIncomingSync != incomingSync || previousIncomingFlags != incomingFlags) {
        static thread_local uint32_t changes = 0;
        ++changes;
        if (changes <= 10 || changes % 300 == 0)
            HookLogImportant("FFX proxy VSync: input(sync=%u flags=0x%X) forwarded(sync=%u flags=0x%X); "
                             "runtime schedules outputs from the forwarded intent",
                             incomingSync, incomingFlags, syncInterval, flags);
        previousSync = syncInterval;
        previousFlags = flags;
        previousIncomingSync = incomingSync;
        previousIncomingFlags = incomingFlags;
    }
}

// The FPS limiter's game-thread site under FSR FG: the application's frame,
// before AMD's swapchain receives it. Pacing here limits the rendered rate and
// leaves output spacing to AMD's own pacer; the outputs AMD later presents from
// its presenter thread pass CE's limiter while this site owns the cadence
// (ce::runtime_input_site_policy). No AMD lock is held yet on this thread.
static bool DX12_PaceFFXProxyApplicationPresent(UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) != 0 || HookIsShuttingDown() ||
        g_FFXProxyPresentQuiescing.load(std::memory_order_acquire)) {
        return false;
    }
    g_SharedFpsLimiter.Apply(true, ce::fps_limiter_policy::PresentSite::kRuntimeInputPresent);
    return true;
}

static HRESULT STDMETHODCALLTYPE DX12_FFXProxyDetourPresent(IDXGISwapChain* self, UINT SyncInterval, UINT Flags) {
    ce::pacing_trace::PresentScope trace(ce::pacing_trace::PresentStage::Proxy, self, SyncInterval, Flags);
    g_FFXProxyPresentDetoursInFlight.fetch_add(1, std::memory_order_acq_rel);
    auto inFlightGuard = ce::make_scope_guard([]() {
        if (g_FFXProxyPresentDetoursInFlight.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            g_FFXProxyPresentDrain.Notify();
        }
    });
    PFN_FFXProxyPresent original = g_FFXProxyPresentOriginal.load(std::memory_order_acquire);
    if (!original) {
        return DXGI_ERROR_INVALID_CALL;
    }
    const bool outermost = t_FFXProxyPresentDetourDepth++ == 0;
    auto depthGuard = ce::make_scope_guard([&]() { --t_FFXProxyPresentDetourDepth; });
    const uint64_t frame = outermost ? DX12_BeginFFXProxyFrame() : 0;
    const int64_t enterUs = PerfLogger::GetQpcUs();
    if (outermost) {
        DX12_ObserveFFXProxyApplicationSourcePresent(enterUs);
    }
    const bool paced = outermost && DX12_PaceFFXProxyApplicationPresent(Flags);
    // CE's and AMD's cost exclude the limiter's waits on both sides, which are pacing, not cost.
    const int64_t costStartUs = PerfLogger::GetQpcUs();
    if (outermost && !HookIsShuttingDown() && !g_FFXProxyPresentQuiescing.load(std::memory_order_acquire)) {
        DX12_ApplyFFXProxyVSyncOverride(SyncInterval, Flags);
        DX12_RunFFXProxyPrePresentWork(self, "Present", frame, (Flags & DXGI_PRESENT_TEST) == 0);
    }
    const int64_t forwardUs = PerfLogger::GetQpcUs();
    if (frame) {
        DX12_BeginFFXProxyForward(frame);
    }
    trace.Forward(SyncInterval, Flags);
    const HRESULT hr = original(self, SyncInterval, Flags);
    if (frame) {
        DX12_EndFFXProxyForward(frame);
        if ((Flags & DXGI_PRESENT_TEST) == 0) {
            DX12_EndFsrProxyPresent();
        }
    }
    trace.Finish(static_cast<uint32_t>(hr));
    const int64_t returnUs = PerfLogger::GetQpcUs();
    if (paced && SUCCEEDED(hr)) {
        g_SharedFpsLimiter.ApplyPostPresent();
    }
    DX12_ObserveFFXProxyPresentCost(costStartUs, forwardUs, returnUs);
    return hr;
}

static HRESULT STDMETHODCALLTYPE DX12_FFXProxyDetourPresent1(IDXGISwapChain* self, UINT SyncInterval, UINT Flags,
                                                             const DXGI_PRESENT_PARAMETERS* pParams) {
    ce::pacing_trace::PresentScope trace(ce::pacing_trace::PresentStage::Proxy1, self, SyncInterval, Flags);
    g_FFXProxyPresentDetoursInFlight.fetch_add(1, std::memory_order_acq_rel);
    auto inFlightGuard = ce::make_scope_guard([]() {
        if (g_FFXProxyPresentDetoursInFlight.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            g_FFXProxyPresentDrain.Notify();
        }
    });
    PFN_FFXProxyPresent1 original = g_FFXProxyPresent1Original.load(std::memory_order_acquire);
    if (!original) {
        return DXGI_ERROR_INVALID_CALL;
    }
    const bool outermost = t_FFXProxyPresentDetourDepth++ == 0;
    auto depthGuard = ce::make_scope_guard([&]() { --t_FFXProxyPresentDetourDepth; });
    const uint64_t frame = outermost ? DX12_BeginFFXProxyFrame() : 0;
    const int64_t enterUs = PerfLogger::GetQpcUs();
    if (outermost) {
        DX12_ObserveFFXProxyApplicationSourcePresent(enterUs);
    }
    const bool paced = outermost && DX12_PaceFFXProxyApplicationPresent(Flags);
    // CE's and AMD's cost exclude the limiter's waits on both sides, which are pacing, not cost.
    const int64_t costStartUs = PerfLogger::GetQpcUs();
    if (outermost && !HookIsShuttingDown() && !g_FFXProxyPresentQuiescing.load(std::memory_order_acquire)) {
        DX12_ApplyFFXProxyVSyncOverride(SyncInterval, Flags);
        DX12_RunFFXProxyPrePresentWork(self, "Present1", frame, (Flags & DXGI_PRESENT_TEST) == 0);
    }
    const int64_t forwardUs = PerfLogger::GetQpcUs();
    if (frame) {
        DX12_BeginFFXProxyForward(frame);
    }
    trace.Forward(SyncInterval, Flags);
    const HRESULT hr = original(self, SyncInterval, Flags, pParams);
    if (frame) {
        DX12_EndFFXProxyForward(frame);
        if ((Flags & DXGI_PRESENT_TEST) == 0) {
            DX12_EndFsrProxyPresent();
        }
    }
    trace.Finish(static_cast<uint32_t>(hr));
    const int64_t returnUs = PerfLogger::GetQpcUs();
    if (paced && SUCCEEDED(hr)) {
        g_SharedFpsLimiter.ApplyPostPresent();
    }
    DX12_ObserveFFXProxyPresentCost(costStartUs, forwardUs, returnUs);
    return hr;
}

static HMODULE ModuleFromAddress(const void* address) {
    HMODULE module = nullptr;
    if (!address ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module)) {
        return nullptr;
    }
    return module;
}

// The runtime image composes every output it presents; the final-batch route anchors on its submissions.
static void DX12_PublishFFXProxyRuntimeImage(HMODULE module) {
    MODULEINFO info = {};
    const bool known = module && GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info)) &&
                       info.lpBaseOfDll == module && info.SizeOfImage != 0;
    const uintptr_t base = known ? reinterpret_cast<uintptr_t>(module) : 0;
    g_FFXProxyRuntimeImageBase.store(base, std::memory_order_release);
    g_FFXProxyRuntimeImageEnd.store(known ? base + info.SizeOfImage : 0, std::memory_order_release);
}

bool DX12_GetPresentingFFXRuntimeImage(uintptr_t* base, uintptr_t* end) {
    const uintptr_t imageBase = g_FFXProxyRuntimeImageBase.load(std::memory_order_acquire);
    const uintptr_t imageEnd = g_FFXProxyRuntimeImageEnd.load(std::memory_order_acquire);
    if (!base || !end || imageBase == 0 || imageEnd <= imageBase) {
        return false;
    }
    *base = imageBase;
    *end = imageEnd;
    return true;
}

DWORD DX12_GetFFXProxyPresentThreadId() {
    return g_FFXProxyPreworkLastTid.load(std::memory_order_acquire);
}

bool DX12_TryInstallFFXProxyPresentHook(void* swapChain, void* ffxRuntimeAnchor, const char* source) {
    if (!swapChain || !ffxRuntimeAnchor) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_FFXProxyPresentHookMutex);
    if (!IsReadableSwapchainPointer(swapChain) || !IsReadableSwapchainPointer(reinterpret_cast<const void*>(*(void***)swapChain))) {
        static std::atomic<int> s_unreadableLog{0};
        if (s_unreadableLog.fetch_add(1, std::memory_order_relaxed) < 10) {
            HookLogImportant("DX12: FFX proxy-present hook skipped — unreadable swapchain %p (source=%s)", swapChain,
                             source ? source : "?");
        }
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(swapChain);
    if (!IsReadableSwapchainPointer(reinterpret_cast<const void*>(&vtable[8]))) {
        return false;
    }
    void* presentEntry = vtable[8];
    const HMODULE ffxModule = ModuleFromAddress(ffxRuntimeAnchor);
    const HMODULE presentModule = ModuleFromAddress(presentEntry);
    const HMODULE ceModule = ModuleFromAddress(reinterpret_cast<const void*>(&DX12_TryInstallFFXProxyPresentHook));
    const bool presentModuleMatchesFFXAnchor = ffxModule != nullptr && presentModule == ffxModule;
    const bool presentModuleIsRecognizedFFXRuntime =
        presentModule != nullptr && ce::overlay_compat::IsFFXFrameGenerationModuleHandle(presentModule);
    const bool presentEntryInFFXRuntimeModule = ce::dx12_overlay_policy::IsFFXProxyPresentEntryInRuntime(
        presentModuleMatchesFFXAnchor, presentModuleIsRecognizedFFXRuntime);
    const bool presentEntryIsCEDetour = presentModule != nullptr && presentModule == ceModule;
    // "Already installed" requires the tracked ENTRY ADDRESS *and* the live entry VALUE to match CE's
    // detour: an FFX module unload+reload at the same base leaves the address equal but the fresh vtable
    // unpatched — that must be treated as a new install, not silently trusted.
    const bool alreadyInstalledOnThisVtableEntry = g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire) &&
                                                   g_FFXProxyPresentVtableEntry == &vtable[8] &&
                                                   presentEntry == reinterpret_cast<void*>(&DX12_FFXProxyDetourPresent);
    if (alreadyInstalledOnThisVtableEntry) {
        // Same class vtable already routed to CE (e.g. FG re-enable with a fresh proxy of the same class):
        // just refresh the tracked object identity for diagnostics.
        if (g_FFXProxySwapchain != swapChain) {
            HookLogImportant(
                "DX12: FFX proxy-present hook retained across proxy object change (old=%p new=%p source=%s)",
                g_FFXProxySwapchain, swapChain, source ? source : "?");
            g_FFXProxySwapchain = swapChain;
            // Do not let a successful heartbeat from the old object suppress the real-present fallback before
            // the replacement proxy has delivered its own first covered Present.
            g_FFXProxyPreworkLastQpc.store(0, std::memory_order_release);
        }
        return true;
    }
    if (!ce::dx12_overlay_policy::ShouldInstallFFXProxyPresentHook(presentEntryInFFXRuntimeModule,
                                                                   presentEntryIsCEDetour, false)) {
        static std::atomic<int> s_rejectLog{0};
        const int n = s_rejectLog.fetch_add(1, std::memory_order_relaxed);
        if (n < 20 || (n % 300) == 0) {
            HookLogImportant(
                "DX12: FFX proxy-present hook NOT installed — Present entry %p not in the FFX runtime module "
                "(sc=%p presentModule=%p ffxModule=%p ceDetour=%d source=%s log=%d); composite stays on the "
                "real-present fallback driver (no substitute re-assert there — deadlock boundary)",
                presentEntry, swapChain, (void*)presentModule, (void*)ffxModule, presentEntryIsCEDetour ? 1 : 0,
                source ? source : "?", n + 1);
        }
        return false;
    }
    // Keep the presenter-thread fallback enabled throughout a class-vtable handoff. Late entrants from the
    // previous detour only forward while quiescing is set; the new detour becomes authoritative after its
    // first observed prework.
    g_FFXProxyPreworkLastQpc.store(0, std::memory_order_release);
    g_FFXProxyPresentQuiescing.store(true, std::memory_order_release);
    if (g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire)) {
        // Different class vtable (new FFX runtime module / different proxy class): unhook the old entries
        // first so exactly one proxy vtable is ever patched.
        DX12_RemoveFFXProxyPresentHookLocked("new proxy class vtable");
    }
    // Publish the validated original before patching the shared class vtable. Another proxy instance can call
    // Present immediately after the slot changes; it must never observe CE's detour with a null forward target.
    g_FFXProxyPresentOriginal.store(reinterpret_cast<PFN_FFXProxyPresent>(presentEntry), std::memory_order_release);
    void* originalPresent = nullptr;
    const VTableHook::Status status =
        VTableHook::Create(reinterpret_cast<void*>(&vtable[8]), reinterpret_cast<void*>(&DX12_FFXProxyDetourPresent), &originalPresent);
    if (status != VTableHook::Success || !originalPresent) {
        HookLogImportant("DX12: FFX proxy-present vtable hook FAILED (%s) for sc=%p entry=%p source=%s",
                         VTableHook::StatusToString(status), swapChain, (void*)&vtable[8], source ? source : "?");
        return false;
    }
    g_FFXProxyPresentOriginal.store(reinterpret_cast<PFN_FFXProxyPresent>(originalPresent), std::memory_order_release);
    g_FFXProxyPresentVtableEntry = &vtable[8];
    // Present1 (IDXGISwapChain1 slot 22) — hook when the slot exists and resolves into the proxy's FFX module.
    g_FFXProxyPresent1VtableEntry = nullptr;
    const HMODULE present1Module =
        IsReadableSwapchainPointer(reinterpret_cast<const void*>(&vtable[22])) ? ModuleFromAddress(vtable[22]) : nullptr;
    if (present1Module != nullptr && (present1Module == presentModule || present1Module == ffxModule)) {
        g_FFXProxyPresent1Original.store(reinterpret_cast<PFN_FFXProxyPresent1>(vtable[22]), std::memory_order_release);
        void* originalPresent1 = nullptr;
        if (VTableHook::Create(reinterpret_cast<void*>(&vtable[22]), reinterpret_cast<void*>(&DX12_FFXProxyDetourPresent1), &originalPresent1) ==
                VTableHook::Success &&
            originalPresent1) {
            g_FFXProxyPresent1Original.store(reinterpret_cast<PFN_FFXProxyPresent1>(originalPresent1),
                                             std::memory_order_release);
            g_FFXProxyPresent1VtableEntry = &vtable[22];
        }
    }
    g_FFXProxySwapchain = swapChain;
    DX12_PublishFFXProxyRuntimeImage(presentModule);
    LARGE_INTEGER qpc;
    ce::hook_clock::QueryCounter(&qpc);
    g_FFXProxyPresentHookInstallQpc.store(static_cast<uint64_t>(qpc.QuadPart), std::memory_order_release);
    g_FFXProxyPreworkLastQpc.store(0, std::memory_order_release);
    g_FFXProxyPreworkCount.store(0, std::memory_order_relaxed);
    g_FFXProxyPresentHookInstalled.store(true, std::memory_order_release);
    g_FFXProxyPresentQuiescing.store(false, std::memory_order_release);
    HookLogImportant(
        "DX12: FFX proxy-present hook INSTALLED (proxy=%p vtable[8]=%p->%p present1Hooked=%d presentModule=%p "
        "ffxModule=%p delegated=%d source=%s) — composite + substitute re-assert now run on the GAME thread before "
        "AMD's Present; AMD's presenter thread stays untouched",
        swapChain, (void*)&vtable[8], originalPresent, g_FFXProxyPresent1VtableEntry ? 1 : 0, (void*)presentModule,
        (void*)ffxModule, presentModule != ffxModule ? 1 : 0, source ? source : "?");
    return true;
}

static void DX12_RemoveFFXProxyPresentHookLocked(const char* reason) {
    if (!g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire)) {
        return;
    }
    g_FFXProxyPresentHookInstalled.store(false, std::memory_order_release);
    if (g_FFXProxyPresentVtableEntry &&
        IsReadableSwapchainPointer(reinterpret_cast<const void*>(g_FFXProxyPresentVtableEntry)) &&
        *g_FFXProxyPresentVtableEntry == reinterpret_cast<void*>(&DX12_FFXProxyDetourPresent)) {
        VTableHook::Remove(reinterpret_cast<void*>(g_FFXProxyPresentVtableEntry),
                           reinterpret_cast<void*>(g_FFXProxyPresentOriginal.load(std::memory_order_acquire)));
    }
    if (g_FFXProxyPresent1VtableEntry &&
        IsReadableSwapchainPointer(reinterpret_cast<const void*>(g_FFXProxyPresent1VtableEntry)) &&
        *g_FFXProxyPresent1VtableEntry == reinterpret_cast<void*>(&DX12_FFXProxyDetourPresent1)) {
        VTableHook::Remove(reinterpret_cast<void*>(g_FFXProxyPresent1VtableEntry),
                           reinterpret_cast<void*>(g_FFXProxyPresent1Original.load(std::memory_order_acquire)));
    }
    HookLogImportant("DX12: FFX proxy-present hook removed (%s) (proxy=%p preworks=%llu)", reason ? reason : "?",
                     g_FFXProxySwapchain, static_cast<unsigned long long>(g_FFXProxyPreworkCount.load()));
    g_FFXProxySwapchain = nullptr;
    DX12_PublishFFXProxyRuntimeImage(nullptr);
    g_FFXProxyPresentVtableEntry = nullptr;
    g_FFXProxyPresent1VtableEntry = nullptr;
    // Keep the immutable forward targets published after unpatching. A detour already in flight owns a local
    // copy; clearing here creates an avoidable null-forward race. A later install replaces them atomically.
}

void DX12_RemoveFFXProxyPresentHook(const char* reason) {
    g_FFXProxyPresentQuiescing.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_FFXProxyPresentHookMutex);
        DX12_RemoveFFXProxyPresentHookLocked(reason);
    }

    if (t_FFXProxyPresentDetourDepth != 0) {
        // No current call site removes the hook from inside its detour. Keep this explicit diagnostic rather
        // than self-deadlocking if a future provider unexpectedly does so.
        HookLogImportant(
            "DX12: FFX proxy-present hook removal requested from inside its own detour; drain deferred "
            "(reason=%s inFlight=%u)",
            reason ? reason : "?", g_FFXProxyPresentDetoursInFlight.load(std::memory_order_acquire));
        return;
    }

    g_FFXProxyPresentDrain.Wait(
        []() { return g_FFXProxyPresentDetoursInFlight.load(std::memory_order_acquire) == 0; });
    HookLogImportant("DX12: FFX proxy-present detours drained (%s)", reason ? reason : "removed");
}

void DX12_LogFFXProxyPresentHookFreezeDiagnostics(const char* reason) {
    HookLogImportant(
        "DX12: [ffx-proxy-present-freeze-diag] %s — installed=%d driving=%d proxy=%p preworks=%llu "
        "lastPreworkQpc=%llu lastPreworkTid=0x%04X installQpc=%llu",
        reason ? reason : "freeze", g_FFXProxyPresentHookInstalled.load(std::memory_order_acquire) ? 1 : 0,
        DX12_IsFFXProxyPresentHookDriving() ? 1 : 0, g_FFXProxySwapchain,
        static_cast<unsigned long long>(g_FFXProxyPreworkCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_FFXProxyPreworkLastQpc.load(std::memory_order_acquire)),
        g_FFXProxyPreworkLastTid.load(std::memory_order_acquire),
        static_cast<unsigned long long>(g_FFXProxyPresentHookInstallQpc.load(std::memory_order_acquire)));
}

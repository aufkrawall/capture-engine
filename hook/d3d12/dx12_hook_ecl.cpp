#include "dx12_hook_internal.h"
#include "dx12_overlay_policy/ecl_caller_gate.h"
#include "hook/sharpen/gamma_external_submission.h"
#include "hook/runtime/hook_clock.h"
#include "common/logging/log_meter.h"
#include "hook/pacing/pacing_trace.h"

#include "hook/fg/fg_cost_probe.h"
#include "hook/metrics/hook_cpu_cost.h"
#include "dx12_hook_ecl_forward.h"
#include "dx12_hook_ecl_shared.h"
#include "dx12_hook_fsr_layer_order.h"

// Submissions whose queue the frame-generation fast path did not recognise, and which
// therefore re-ran queue registration. Reported once per second next to ECL timing.
static std::atomic<uint32_t> g_EclQueueRegistrationsThisWindow{0};

void STDMETHODCALLTYPE DetourExecuteCommandLists(ID3D12CommandQueue* pThis, UINT NumCommandLists,
                                                 ID3D12CommandList* const* ppCommandLists) {
    // No method has an admissible receiver when the queue identity is missing.
    if (!pThis || !*reinterpret_cast<void**>(pThis)) {
        static ce::log_meter::ChangeGate invalid;
        if (invalid.Observe(ce::log_meter::FieldKey(pThis)))
            HookLogImportant("DX12 ECL: rejected missing queue identity (queue=%p lists=%u)", pThis, NumCommandLists);
        return;
    }
    // A D3D11 translator can submit DX12 initialization work inside CE's temporary probe.
    // Forward that work on its own implementation without adopting the probe's device/queue,
    // publishing application cadence, or applying the application's device-loss/FG policy.
    if (DX12_IsInternalDXGISwapchainProbe()) {
        ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
        if (original) {
            ScopedHookForwardedCall forwardedCycles;
            original(pThis, NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        }
        static ce::log_meter::ChangeGate probeSubmit;
        if (probeSubmit.Observe(ce::log_meter::FieldKey(pThis, original != nullptr))) {
            HookLogImportant("DX12 ECL: internal discovery submit forwarded=%d queue=%p lists=%u; "
                             "runtime ownership unchanged", original != nullptr, pThis, NumCommandLists);
        }
        return;
    }
    if (ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclPassthrough)) {
        ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
        if (!original)
            original = DX12_RealD3D12ECLForQueue(pThis, "ECL cost-probe passthrough");

        if (original)
            {
                original(pThis, NumCommandLists, ppCommandLists);
                ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
            }
        return;
    }
    if (HookIsShuttingDown()) {
        ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);

        if (original)
            {
                ScopedHookForwardedCall forwardedCycles;
                original(pThis, NumCommandLists, ppCommandLists);
                ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
            }
        return;
    }

    // Safety: once the D3D12 device is removed/hung, the NV UMD context behind this
    // queue is torn down and forwarding the app's command lists into it dereferences
    // freed driver state — the deterministic nvwgf2um access violation seen ~1s after
    // a 32-bit DEVICE_HUNG TDR, while the app's render loop kept calling
    // ExecuteCommandLists (logs/20260608_211517). A D3D12 device is permanently lost
    // once removed; drop the submission. The app still learns of the loss when its next
    // Present returns DXGI_ERROR_DEVICE_*. g_DeviceRemoved is cleared by
    // DX12_SetCommandQueue when a fresh device is adopted, so a recovering app resumes.
    if (!ce::dx12_overlay_policy::ShouldForwardAppCommandListsToDriver(
            dx12_hook_g_DeviceRemoved.load(std::memory_order_relaxed))) {
        // A naive app that ignores Present's DXGI_ERROR_DEVICE_* (e.g. dx12_test) keeps
        // looping after removal, so this can fire hundreds of thousands of times — keep
        // the log bounded so it never floods (a real game recreates the device instead).
        static std::atomic<int> s_eclRemovedSkipLog{0};
        const int n = s_eclRemovedSkipLog.fetch_add(1, std::memory_order_relaxed);
        if (n < 5 || (n % 100000) == 0) {
            HookLogImportant(
                "DX12: Skipping app ExecuteCommandLists forward — device removed (queue=%p numLists=%u skip#%d); "
                "avoids nvwgf2um AV from submitting into a torn-down driver",
                (void*)pThis, NumCommandLists, n + 1);
        }
        return;
    }

    // One thread-local read unless this thread is between an FSR output's composition and its Present.
    if (dx12_hook_s_insideCEOverlayECLDepth == 0)
        DX12_NoteFsrOutputSubmission(pThis, CE_RETURN_ADDRESS(), ce::dx12_ecl_forward::recursionDepth > 0);

    // No-callback FSR composition: configured, or still running for a frame the topmost route owns - the game's
    // switch to a present callback takes effect with its next frame, not with the configure call.
    const bool noCallbackFSR =
        dx12_hook_g_NativeFSRInternalNoCallbackComposition.load(std::memory_order_acquire) ||
        DX12_IsFFXComposingFrameOwnedByTopmost();
    const bool transparentNativeFSRCallbackEcl =
        ce::dx12_overlay_policy::ShouldTransparentForwardNativeFSRCallbackEcl(
            g_FGCompat.IsFSRFGApiActive(),
            dx12_hook_g_FFXPresentCallbackBridgeExpected.load(std::memory_order_acquire), noCallbackFSR,
            DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire),
            g_PostSLLifecycle.RouteActive(),
            dx12_hook_s_insideCEOverlayECLDepth > 0);
    if (transparentNativeFSRCallbackEcl) {
        static thread_local bool s_loggedTransparentNativeFSRCallbackEcl = false;
        if (!s_loggedTransparentNativeFSRCallbackEcl) {
            static std::atomic<int> s_transparentThreadLogCount{0};
            const int logCount = s_transparentThreadLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20) {
                HookLogImportant(
                    "DX12: Native FSR app-callback owns overlay/timing; transparently forwarding ECL on this "
                    "submission thread (queue=%p tid=0x%04lX log=%d) - CE discovery, classification, diagnostics "
                    "and observers resume when FSR callback ownership ends",
                    pThis, GetCurrentThreadId(), logCount + 1);
            }
            s_loggedTransparentNativeFSRCallbackEcl = true;
        }
        ce::pacing_trace::Record(ce::pacing_trace::Kind::Submit, 0, pThis,
            reinterpret_cast<uintptr_t>(NumCommandLists && ppCommandLists ? ppCommandLists[0] : nullptr), NumCommandLists);
        // A third-party overlay drawing on the runtime's output (RTSS above FSR's present) still has to find the
        // clean frame first while its exclusion is configured; otherwise this stays one relaxed load.
        if (ce::dx12_pre_third_party_capture::ExclusionConfigured()) {
            if (ExecuteCommandListsPtr eclOriginal = GetOriginalExecuteCommandLists(pThis)) {
                ce::dx12_pre_third_party_capture::MaybeCaptureBeforeThirdPartyOverlayECL(
                    pThis, NumCommandLists, ppCommandLists, eclOriginal, CE_RETURN_ADDRESS(), false);
            }
            // The runtime's own submissions on its presenter thread are what that thread presents next.
            if (!ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(CE_RETURN_ADDRESS()))
                ce::dx12_pre_third_party_capture::NoteFrameSubmissionOnThisThread();
        }
        ce::dx12_ecl_forward::TransparentNativeFSRCallback(pThis, NumCommandLists, ppCommandLists);
        ce::pacing_trace::Record(ce::pacing_trace::Kind::Submit, 0, pThis,
            reinterpret_cast<uintptr_t>(NumCommandLists && ppCommandLists ? ppCommandLists[0] : nullptr), NumCommandLists, 0, 2);
        return;
    }

    // Frame generation multiplies submissions per frame, so this hook is on a
    // hotter path than the present hook is.
    ScopedHookCpuCost eclCpuCost(HookExecuteCommandListsCpuCost());

    if (Dx12TraceEnabled()) {
        static std::atomic<int> s_traceEclN{0};
        const int sn = s_traceEclN.fetch_add(1, std::memory_order_relaxed);
        // Finer steady-state sampling (every 64th ECL instead of every 300th) so
        // per-module submission composition (game vs RTSS vs Steam overlay) can be
        // tracked over time; needed to attribute ECL-activity loss (e.g. RTSS's
        // OSD stops submitting in Strange Brigade while the game keeps ~1200 fps).
        if (sn < 80 || (sn % 64) == 0) {
            char d[200];
            _snprintf_s(d, sizeof(d), _TRUNCATE, "queue=%p numLists=%u list0=%p seq=%d", (void*)pThis, NumCommandLists,
                        (NumCommandLists && ppCommandLists) ? (void*)ppCommandLists[0] : nullptr, sn);
            Dx12TraceLog("ExecuteCommandLists", d);
        }
    }

    // ===================== DIAGNOSTIC: ExecuteCommandLists timing =====================
    // Times the WHOLE ExecuteCommandLists call (including the real forward, where the NV
    // driver's command-buffer allocation D3D12Core CDevice::AllocateCB ->
    // NtGdiDdDDICreateAllocation happens). A slow ECL here during the Alt+Tab mode switch is
    // the 32-bit/WoW64 freeze (kernel GPU allocation slow under WoW64); on native 64-bit the
    // same ECL stays fast. Always-on, no env/flag — compare 32-bit vs 64-bit hook_debug.log.
    const bool diagEclIsOverlayQueue = (pThis == dx12_hook_g_State.overlayQueue);
    const bool diagEclEnabled = !ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclDiagnosticsOff);
    LARGE_INTEGER diagEclStart;
    ce::hook_clock::QueryCounter(&diagEclStart);
    auto diagEclTimer = ce::make_scope_guard([&]() {
        if (!diagEclEnabled) {
            return;
        }
        LARGE_INTEGER diagEclEnd, diagEclFreq;
        ce::hook_clock::QueryCounter(&diagEclEnd);
        QueryPerformanceFrequency(&diagEclFreq);
        const double diagEclMs =
            (double)(diagEclEnd.QuadPart - diagEclStart.QuadPart) * 1000.0 / (double)diagEclFreq.QuadPart;
        // Windowed stats (per ~1s) so steady-state baselines are visible too, not just spikes.
        static std::atomic<double> s_eclWindowMaxMs{0.0};
        static std::atomic<double> s_eclWindowSumMs{0.0};
        static std::atomic<uint32_t> s_eclWindowCount{0};
        static std::atomic<ULONGLONG> s_eclWindowStartMs{0};
        double prevMax = s_eclWindowMaxMs.load(std::memory_order_relaxed);
        while (diagEclMs > prevMax &&
               !s_eclWindowMaxMs.compare_exchange_weak(prevMax, diagEclMs, std::memory_order_relaxed)) {}
        // Approximate sum via double CAS-free add (relaxed; diagnostic only).
        s_eclWindowSumMs.store(s_eclWindowSumMs.load(std::memory_order_relaxed) + diagEclMs, std::memory_order_relaxed);
        const uint32_t windowCount = s_eclWindowCount.fetch_add(1, std::memory_order_relaxed) + 1;
        const ULONGLONG nowMs = ce::hook_clock::TickCount64();
        ULONGLONG windowStart = s_eclWindowStartMs.load(std::memory_order_relaxed);
        if (windowStart == 0) {
            s_eclWindowStartMs.compare_exchange_strong(windowStart, nowMs, std::memory_order_relaxed);
            windowStart = nowMs;
        }
        // Immediately log any slow ECL (the freeze signature).
        if (diagEclMs >= 2.0) {
            static std::atomic<int> s_slowEclLogCount{0};
            const int n = s_slowEclLogCount.fetch_add(1, std::memory_order_relaxed);
            if (n < 400 || (n % 50) == 0) {
                auto* diagDev = g_Device.load(std::memory_order_acquire);
                HRESULT diagDr = diagDev ? diagDev->GetDeviceRemovedReason() : E_FAIL;
                HookLogImportant(
                    "DX12 DIAG: ExecuteCommandLists SLOW %.1fms (queue=%p overlayQueue=%d lists=%u "
                    "devRemoved=0x%08X tid=0x%04lX)",
                    diagEclMs, pThis, diagEclIsOverlayQueue ? 1 : 0, NumCommandLists, (unsigned)diagDr,
                    GetCurrentThreadId());
            }
        }
        // Periodic (10 s) ECL-timing summary for steady-state comparison; single slow submissions
        // are reported on their own above.
        if (nowMs - windowStart >= 10000 && windowCount > 0) {
            if (s_eclWindowStartMs.compare_exchange_strong(windowStart, nowMs, std::memory_order_relaxed)) {
                const double winMax = s_eclWindowMaxMs.exchange(0.0, std::memory_order_relaxed);
                const double winSum = s_eclWindowSumMs.exchange(0.0, std::memory_order_relaxed);
                const uint32_t winCnt = s_eclWindowCount.exchange(0, std::memory_order_relaxed);
                const uint32_t winRegistrations =
                    g_EclQueueRegistrationsThisWindow.exchange(0, std::memory_order_relaxed);
                // registrations counts submissions whose queue the frame-generation fast path did not
                // recognise, so each one re-ran queue registration (command-queue mutex + queue calls)
                // on a submission thread. Under active FG this belongs at or near zero.
                HookLogImportant(
                    "DX12 DIAG: ECL timing/10s: count=%u maxMs=%.2f avgMs=%.3f registrations=%u tid=0x%04lX", winCnt,
                    winMax, winCnt ? (winSum / (double)winCnt) : 0.0, winRegistrations, GetCurrentThreadId());
            }
        }
    });
    // ================================================================================

    // ECL heartbeat counter — read by SL hook to verify ECL is still firing.
    static std::atomic<uint64_t> s_eclCallCounter{0};
    uint64_t eclCount = s_eclCallCounter.fetch_add(1, std::memory_order_relaxed);
    if ((eclCount & 0xFFF) == 0) {
        // Every 4096 ECL calls (~every few frames), log a heartbeat
        static std::atomic<uint32_t> s_eclHeartbeatLogCount{0};
        if (s_eclHeartbeatLogCount.fetch_add(1, std::memory_order_relaxed) < 20) {
            HookLogImportant("DX12: ECL heartbeat #%llu (queue=%p, tid=0x%04lX)", (unsigned long long)eclCount, pThis,
                             GetCurrentThreadId());
        }
    }

    // Heartbeat for freeze watchdog — skip when device is removed
    if (diagEclEnabled && !dx12_hook_g_DeviceRemoved.load(std::memory_order_relaxed)) {
        g_RenderWatchdog.HeartbeatFromHelperThread();
    }

    // CRITICAL: Recursion depth guard.  If an FG engine (FSR FG, DLSS FG) or a
    // third-party overlay proxy (ReShade) hooks ECL and its "original" pointer
    // loops back to us, we'd recurse infinitely. Detect and break the cycle by
    // forwarding to the deepest known native D3D12 ECL. Never call the global
    // an unrelated queue's predecessor blindly here: when a third-party overlay proxy queue
    // was hooked first, that global is the proxy's own hook and re-entering it
    // with the wrapped real queue throws std::system_error
    // (resource_deadlock_would_occur) from ReShade's queue mutex (Talos +
    // ReShade-only, session 20260813_041416).
    if (ce::dx12_ecl_forward::recursionDepth > 0) {
        if (ce::dx12_ecl_forward::recursionDepth >= 2) {
            // A previously selected break target looped back into CE. Stop
            // instead of recursing forever; the foreign hook above us is
            // mid-flight, so dropping this submission is the only safe exit.
            static std::atomic<int> s_eclBreakLoopBackLogCount{0};
            const int logCount = s_eclBreakLoopBackLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 5 || (logCount % 1000) == 0) {
                HookLogImportant(
                    "DX12: ECL recursion break target looped back - dropping submission "
                    "(queue=%p lists=%u depth=%d log=%d)",
                    pThis, NumCommandLists, ce::dx12_ecl_forward::recursionDepth, logCount + 1);
            }
            return;
        }
        ExecuteCommandListsPtr breakTarget = ce::dx12_ecl_forward::ResolveRecursionBreakTarget(pThis);
        if (breakTarget) {
            ++ce::dx12_ecl_forward::recursionDepth;
            auto breakGuard = ce::make_scope_guard([&]() { --ce::dx12_ecl_forward::recursionDepth; });
            breakTarget(pThis, NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        } else {
            static std::atomic<int> s_eclBreakUnresolvedLogCount{0};
            const int logCount = s_eclBreakUnresolvedLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 5 || (logCount % 1000) == 0) {
                HookLogImportant(
                    "DX12: ECL recursion with no usable native break target - skipping forward "
                    "(queue=%p lists=%u depth=%d log=%d)",
                    pThis, NumCommandLists, ce::dx12_ecl_forward::recursionDepth, logCount + 1);
            }
        }
        return;
    }
    ++ce::dx12_ecl_forward::recursionDepth;
    auto depthGuard = ce::make_scope_guard([&]() { --ce::dx12_ecl_forward::recursionDepth; });

    // Track that this thread is inside an ECL call.  During Alt+Tab, D3D12's
    // internal WaitImpl can pump window messages which may trigger Present →
    // ProcessFrame.  ProcessFrame checks s_insideECL and skips overlay rendering
    // to prevent a cascading second WaitImpl that hangs the render thread.
    bool wasInsideECL = dx12_hook_s_insideECL;
    dx12_hook_s_insideECL = true;
    auto eclGuard = ce::make_scope_guard([&]() { dx12_hook_s_insideECL = wasInsideECL; });

    // Minimal-overhead path: during no-callback FSR FG, observe every non-CE batch on the presenter thread so
    // the final submitter is learned without depending on a module/product name. Once its exact return-address
    // and ordinal signature is stable, CE joins THAT SAME batch as the final list. All other runtime-queue calls
    // remain pure forwards and avoid CE's policy/lock/module-resolution path, which would desync AMD's QPC-timed
    // pacing (ffxQuery+0x225fe). Game-queue calls continue into normal processing for frame counting.
    ExecuteCommandListsPtr noCallbackOriginal = nullptr;
    if (noCallbackFSR && dx12_hook_s_insideCEOverlayECLDepth == 0) {
        noCallbackOriginal = GetOriginalExecuteCommandLists(pThis);
        if (DX12_TryAppendNoCallbackFSRTopmostOverlayToECL(
                pThis, NumCommandLists, ppCommandLists, noCallbackOriginal, CE_RETURN_ADDRESS())) {
            return;
        }
    }
    if (noCallbackFSR && pThis != dx12_hook_g_OriginalGameQueue) {
        ExecuteCommandListsPtr original = noCallbackOriginal ? noCallbackOriginal : GetOriginalExecuteCommandLists(pThis);
        if (original) {
            {
                ScopedHookForwardedCall forwardedCycles;
                original(pThis, NumCommandLists, ppCommandLists);
                ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
            }
        } else {
            pThis->ExecuteCommandLists(NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        }
        return;
    }

    // Skip our own overlay queue - don't count overlay submissions as game
    // command lists and don't re-register the overlay queue as the game queue.
    if (pThis == dx12_hook_g_State.overlayQueue) {
        // During SL FG, use the real D3D12 ECL to bypass SL's vtable hook - when it fits CE's queue (a
        // debug-layer device wraps CE's queues too).
        ExecuteCommandListsPtr realECL = DX12_RealD3D12ECLForQueue(pThis, "CE overlay queue");
        if (realECL && IsStreamlineLoaded() && IsActualFrameGenerationActive()) {
            realECL(pThis, NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        } else {
            ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
            if (original)
                {
                    ScopedHookForwardedCall forwardedCycles;
                    original(pThis, NumCommandLists, ppCommandLists);
                    ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
                }
        }
        return;
    }

    // Skip queue tracking for PostSL overlay virtual calls.  When PostSL submits
    // via queue->ExecuteCommandLists() (virtual call through SL's COM wrapper),
    // SL dispatches to the real D3D12 queue which re-enters this detour.
    // The real queue address differs from g_OriginalGameQueue (SL's wrapper),
    // so without this guard we'd corrupt queue tracking state.
    if (dx12_hook_s_insidePostSLOverlayECL) {
        // REAL QUEUE CAPTURE from SL's COM wrapper dispatch:
        //
        // When PostSL submits via slQueue->ExecuteCommandLists() (bootstrap frame),
        // SL's COM wrapper dispatches to its internal real D3D12 queue, which
        // re-enters this ECL detour.  pThis here is the REAL D3D12 queue, not
        // SL's wrapper.
        //
        // We capture this queue into g_RealQueueBehindSLWrapper for subsequent
        // frames to use direct submission (bypassing SL's cumulative damage).
        //
        // The bootstrap happens ONCE per PostSL reactivation epoch.  All subsequent
        // PostSL frames use: g_RealD3D12ECL(g_RealQueueBehindSLWrapper, ...).
        //
        // NOTE: If SL recreates its internal queues during a session (e.g., after
        // DLSS mode switch), this captured pointer could become stale.  Currently
        // no known trigger for this.  If stale, PostSL would crash and we'd see
        // DEVICE_REMOVED in logs — at which point re-bootstrap can be triggered.
        static std::atomic<ID3D12CommandQueue*> s_realQueueBehindSL{nullptr};
        ID3D12CommandQueue* realQueue = (ID3D12CommandQueue*)pThis;
        ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
        ExecuteCommandListsPtr real = dx12_hook_g_RealD3D12ECL.load(std::memory_order_acquire);
        const bool queueLooksDirect = ce::dx12_queue_dispatch::MethodsShareImplementation(original, real);
        ID3D12CommandQueue* capturedSLWrapperQueue = dx12_hook_g_SLWrapperQueue.load(std::memory_order_acquire);
        ID3D12CommandQueue* currentCommandQueue = g_CommandQueue.load(std::memory_order_acquire);
        const bool usableDirectQueueCandidate = ce::dx12_overlay_policy::IsUsableValidatedPostSLDirectQueueCandidate(
            queueLooksDirect, realQueue == capturedSLWrapperQueue, realQueue == currentCommandQueue,
            realQueue == dx12_hook_g_OriginalGameQueue, realQueue == dx12_hook_g_SwapchainQueue);
        if (usableDirectQueueCandidate) {
            ID3D12CommandQueue* previousRealQueue = s_realQueueBehindSL.exchange(realQueue, std::memory_order_acq_rel);
            dx12_hook_g_RealQueueBehindSLWrapper.store(realQueue, std::memory_order_release);
            if (previousRealQueue != realQueue) {
                HookLogImportant(
                    "DX12: ECL captured validated real queue behind SL wrapper %p during PostSL submit/probe",
                    realQueue);
            }
        } else {
            // Repeats every PostSL submit while the candidate stays unusable (e.g. a debug-layer queue whose
            // original is the layer's ECL): logged on change.
            static ce::log_meter::ChangeGate s_ignoredCandidateGate;
            const bool matchesWrapper = realQueue == capturedSLWrapperQueue;
            const bool matchesCommandQueue = realQueue == currentCommandQueue;
            const bool matchesOriginal = realQueue == dx12_hook_g_OriginalGameQueue;
            const bool matchesSwapchainQueue = realQueue == dx12_hook_g_SwapchainQueue;
            const auto verdict = s_ignoredCandidateGate.Observe(ce::log_meter::FieldKey(
                realQueue, original, real, matchesWrapper, matchesCommandQueue, matchesOriginal,
                matchesSwapchainQueue));
            if (verdict) {
                HookLogImportant(
                    "DX12: ECL ignored PostSL direct-queue capture candidate %p (origECL=%p realECL=%p "
                    "matchesWrapper=%d matchesCmdQ=%d matchesOrig=%d matchesScQ=%d)%s",
                    realQueue, (void*)original, (void*)real, matchesWrapper ? 1 : 0, matchesCommandQueue ? 1 : 0,
                    matchesOriginal ? 1 : 0, matchesSwapchainQueue ? 1 : 0,
                    ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }
        }

        if (original)
            {
                ScopedHookForwardedCall forwardedCycles;
                original(pThis, NumCommandLists, ppCommandLists);
                ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
            }
        else {
            if (real && DX12_MayCallResolvedQueueMethod(pThis, reinterpret_cast<const void*>(real),
                                                        "ExecuteCommandLists", "PostSL wrapper dispatch"))
                {
                    ScopedHookForwardedCall forwardedCycles;
                    real = ce::dx12_queue_dispatch::CallableMethodForNative(real);
                    real(pThis, NumCommandLists, ppCommandLists);
                    ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
                }
        }
        return;
    }

    if (ce::dx12_overlay_policy::ShouldSuppressQueueTrackingForCEOverlaySubmission(dx12_hook_s_insideCEOverlayECLDepth > 0)) {
        static std::atomic<int> s_ceOverlayECLPassthroughLogCount{0};
        const int logCount = s_ceOverlayECLPassthroughLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 50 || (logCount % 512) == 0) {
            HookLogImportant(
                "DX12: Passing CE overlay ExecuteCommandLists through without queue tracking "
                "(queue=%p lists=%u reason=%s depth=%d count=%d)",
                pThis, NumCommandLists, dx12_hook_s_insideCEOverlayECLReason ? dx12_hook_s_insideCEOverlayECLReason : "unknown",
                dx12_hook_s_insideCEOverlayECLDepth, logCount + 1);
        }

        ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
        if (original) {
            {
                ScopedHookForwardedCall forwardedCycles;
                original(pThis, NumCommandLists, ppCommandLists);
                ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
            }
        } else {
            ExecuteCommandListsPtr real = DX12_RealD3D12ECLForQueue(pThis, "CE overlay ECL passthrough");
            if (real) {
                {
                    ScopedHookForwardedCall forwardedCycles;
                    real(pThis, NumCommandLists, ppCommandLists);
                    ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
                }

            }
        }
        return;
    }

    if (ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup()) {
        static std::atomic<int> s_protectedOfficialFFXECLPassThroughLogCount{0};
        const uint32_t progressCount =
            dx12_hook_g_ProtectedOfficialFFXStartupECLPassThroughs.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (MaybeFinalizeProtectedOfficialFFXStartupAfterSustainedProgress("ExecuteCommandLists")) {
            HookLogImportant(
                "DX12: Protected official FFX startup progress fallback completed on ECL; resuming CE side effects "
                "(queue=%p lists=%u eclProgress=%u)",
                pThis, NumCommandLists, progressCount);
        } else if (ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup()) {
            // The game's and the runtime's queues submit interleaved: one stream per queue and thread. The list count
            // alternates within a stream, so it is not what makes this a new line: 409 lines in 2.1 s, 12% of the log
            // (20261104_183540).
            static ce::log_meter::StreamChangeGate<16> s_protectedOfficialFFXECLPassThroughGate;
            const int logCount = s_protectedOfficialFFXECLPassThroughLogCount.fetch_add(1, std::memory_order_relaxed);
            const auto verdict = s_protectedOfficialFFXECLPassThroughGate.ObserveOrEveryPerStream(
                ce::log_meter::FieldKey(pThis, GetCurrentThreadId()), 0, 1024);
            if (verdict) {
                HookLogImportant(
                    "DX12: Protected official FFX startup pending - passing ExecuteCommandLists through without CE "
                    "side effects until enabled ffxConfigure or present-callback proof "
                    "(queue=%p lists=%u eclCount=%llu tid=0x%04lX count=%d progress=%u processFrameProgress=%u)%s",
                    pThis, NumCommandLists, (unsigned long long)eclCount, GetCurrentThreadId(), logCount + 1,
                    progressCount, dx12_hook_g_ProtectedOfficialFFXStartupProcessFrameSkips.load(std::memory_order_acquire),
                    ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }

            ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);
            if (original) {
                {
                    ScopedHookForwardedCall forwardedCycles;
                    original(pThis, NumCommandLists, ppCommandLists);
                    ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
                }
            }
            return;
        }
    }

    if (ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclClassificationOff)) {
        ExecuteCommandListsPtr probeOriginal = GetOriginalExecuteCommandLists(pThis);
        if (probeOriginal) {
            ScopedHookForwardedCall forwardedCycles;
            probeOriginal(pThis, NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        }
        return;
    }
    NoteStartupBlockingRenderModuleActivityFromECL(pThis, CE_RETURN_ADDRESS());

    if (!ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclStartupBlockOff)) {
        DX12_ServiceECLPostSLStartupActivation();
    }

    // Debug: Log first few calls to verify hook is working
    int count = dx12_hook_g_ECLCallCount.load(std::memory_order_relaxed);
    if (count < 5) {
        count = dx12_hook_g_ECLCallCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 5) {
            HookLog("DX12: ExecuteCommandLists called #%d (queue=%p)", count, pThis);
        }
    }

    // Count command lists only from the trusted frame-classification queue.
    // Once ProcessFrame has identified the original game queue, prefer it over
    // the "first direct queue seen" heuristic to avoid auxiliary queue bursts
    // being misclassified as real presents.
    ID3D12CommandQueue* primaryQ = dx12_hook_g_PrimaryGameQueue.load(std::memory_order_acquire);
    ID3D12CommandQueue* classificationQueue = GetFrameClassificationQueue();
    char eclCallerModulePath[MAX_PATH] = {};
    const bool anyFGActiveEarly = IsActualFrameGenerationActive() ||
                                  DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire) ||
                                  IsNvidiaSmoothMotionActiveRuntime();
    ID3D12CommandQueue* currentQEarly = g_CommandQueue.load(std::memory_order_acquire);
    const bool isKnownQueueEarly = primaryQ && (pThis == primaryQ || pThis == currentQEarly ||
                                                pThis == dx12_hook_g_OriginalGameQueue || pThis == dx12_hook_g_SwapchainQueue);
    bool callerFromThirdPartyOverlay = false;
    if ((!anyFGActiveEarly || !isKnownQueueEarly) &&
        !ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclCallerModuleLookupOff)) {
        const bool immediateCallerIsOverlay =
            IsECLCallerFromThirdPartyOverlay(CE_RETURN_ADDRESS(), eclCallerModulePath, sizeof(eclCallerModulePath));
        const void* currentQueueEntry = nullptr;
        bool forwardsApplicationLists = false;
        if (immediateCallerIsOverlay) {
            void** const queueVtable = *reinterpret_cast<void***>(pThis);
            currentQueueEntry = std::atomic_ref<void*>(queueVtable[10]).load(std::memory_order_acquire);
            forwardsApplicationLists =
                ce::dx12_pre_third_party_capture::BatchHoldsApplicationCommandList(NumCommandLists, ppCommandLists);
        }
        callerFromThirdPartyOverlay = ce::dx12_overlay_policy::IsOverlayOwnedEclSubmission(
            immediateCallerIsOverlay, currentQueueEntry, reinterpret_cast<const void*>(&DetourExecuteCommandLists),
            immediateCallerIsOverlay ? ce::dx12_queue_dispatch::InlineEclEntryOwnedByDetour(currentQueueEntry)
                                     : nullptr,
            forwardsApplicationLists);
        if (immediateCallerIsOverlay) {
            static ce::log_meter::StreamChangeGate<16> s_overlayCallerGate;
            if (const auto verdict = s_overlayCallerGate.Observe(
                    ce::log_meter::FieldKey(pThis, callerFromThirdPartyOverlay, forwardsApplicationLists),
                    ce::log_meter::FieldKey(currentQueueEntry))) {
                HookLogImportant("DX12: ExecuteCommandLists from %s: %s (queue=%p liveEntry=%p)%s", eclCallerModulePath,
                                 callerFromThirdPartyOverlay ? "overlay-owned"
                                 : forwardsApplicationLists
                                     ? "forwarding the application's lists - its hook sits in front of CE's handler"
                                     : "game or unproven",
                                 pThis, currentQueueEntry, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }
        }
    }
    if (!callerFromThirdPartyOverlay)
        ce::dx12_pre_third_party_capture::NoteFrameSubmissionOnThisThread();
    if ((!classificationQueue || pThis == classificationQueue) && !callerFromThirdPartyOverlay) {
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        dx12_hook_g_CommandListsExecutedThisFrame.fetch_add(NumCommandLists, std::memory_order_relaxed);
    } else if (callerFromThirdPartyOverlay) {
        static std::atomic<int> s_overlayECLCountIgnoreLogCount{0};
        int logCount = s_overlayECLCountIgnoreLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 256) == 0) {
            HookLogImportant("DX12: Ignoring command-list count from third-party overlay caller %s on queue %p",
                             eclCallerModulePath[0] ? eclCallerModulePath : "unknown", pThis);
        }
    } else if (pThis == primaryQ) {
        // The game's other DIRECT queue: shows where its work went when classification starves.
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        dx12_hook_g_PrimaryQueueCommandListsThisFrame.fetch_add(NumCommandLists, std::memory_order_relaxed);
    }

    // Register game's queue for overlay execution.
    // During FG, SL's worker threads may call ECL on transient internal queues
    // that can be freed at any time.  Skip registration for unknown queues to
    // avoid calling virtual methods (GetDesc/GetDevice) on freed objects.
    {
        const bool actualFGActive = IsActualFrameGenerationActive();
        const bool streamlineFGRunning = DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire);
        const bool anyFGActive = actualFGActive || IsNvidiaSmoothMotionActiveRuntime() || streamlineFGRunning;
        const bool postSLActive = g_PostSLLifecycle.RouteActive();
        const bool postFSRNonFGRecovery = ce::dx12_overlay_policy::IsPostFSRNonFGRecovery(
            dx12_hook_g_HadFSRFGPhase, dx12_hook_g_NeedOffscreenOverlayAfterPostFSRNonFG, actualFGActive, streamlineFGRunning,
            dx12_hook_g_SwapchainQueue != nullptr);
        const bool lastWorkingQueueStillActiveDuringRecentTeardown =
            g_PostSLQueues.LastDeviceHealthyQueue() != nullptr &&
            ce::hook_clock::TickCount64() <
                dx12_hook_g_PostSLRecentTeardownActivityUntilMs.load(std::memory_order_acquire);

        // Capture SL's wrapper queue: during SL FG, any DIRECT queue in ECL
        // that's NOT origGame/scQueue/primaryQ is likely SL's COM wrapper.
        // This wrapper routes ECL through SL's internal handler to the correct
        // queue.  We need it for PostSL overlay rendering after FSR→DLSS
        // transitions where origGame and scQueue both fail BB barriers.
        if (DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire) && pThis != dx12_hook_g_OriginalGameQueue &&
            pThis != dx12_hook_g_SwapchainQueue && pThis != primaryQ) {
            ID3D12CommandQueue* prevWrapper = dx12_hook_g_SLWrapperQueue.load(std::memory_order_relaxed);
            if (prevWrapper != pThis) {
                // Must use mutex: PostSL reads g_SLWrapperQueue under this mutex
                // and calls AddRef. Without mutex, we could Release the old wrapper
                // while PostSL is between load() and AddRef() → use-after-free.
                std::lock_guard<std::recursive_mutex> lock(g_CommandQueueMutex);
                prevWrapper = dx12_hook_g_SLWrapperQueue.load(std::memory_order_relaxed);
                if (prevWrapper != pThis) {
                    pThis->AddRef();
                    dx12_hook_g_SLWrapperQueue.store(pThis, std::memory_order_release);
                    if (prevWrapper)
                        prevWrapper->Release();
                    static int s_wrapperLog = 0;
                    if (s_wrapperLog++ < 10)
                        HookLogImportant("DX12: ECL captured SL wrapper queue %p (origGame=%p scQ=%p primaryQ=%p)",
                                         pThis, dx12_hook_g_OriginalGameQueue, dx12_hook_g_SwapchainQueue, primaryQ);
                }
            }

            const bool pureDLSSStartupWrapperProgressCandidate =
                DXGIShared::g_SharedState.postSLSyntheticStartupActivationPending.load(std::memory_order_acquire) &&
                !dx12_hook_g_HadFSRFGPhase &&
                DXGIShared::g_SharedState.streamlineStartupTopLevelPresentConsumed.load(std::memory_order_acquire) &&
                DXGIShared::IsStreamlineStartupTransitionWindowActive();
            if (pureDLSSStartupWrapperProgressCandidate) {
                int progressCount =
                    dx12_hook_g_PostSLSyntheticStartupWrapperProgressCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (progressCount <= 10 || progressCount == 50 || (progressCount % 500) == 0) {
                    HookLogImportant(
                        "DX12: PostSL synthetic startup observed wrapper ECL progress #%d after top-level handoff "
                        "(queue=%p)",
                        progressCount, pThis);
                }

                const ULONGLONG lastProcessFrameTickMs = dx12_hook_g_LastProcessFrameTickMs.load(std::memory_order_acquire);
                const ULONGLONG nowMs = ce::hook_clock::TickCount64();
                const ULONGLONG processFrameDormantMs = lastProcessFrameTickMs != 0 && nowMs >= lastProcessFrameTickMs
                                                            ? (nowMs - lastProcessFrameTickMs)
                                                            : 0;
                const bool dumpAlreadyRequested =
                    dx12_hook_g_PostSLSyntheticStartupWrapperOnlyDumpRequested.load(std::memory_order_acquire);
                const bool presentInFlight =
                    DXGIShared::g_SharedState.presentInFlightDepth.load(std::memory_order_acquire) > 0;
                const ULONGLONG lastPresentReturnTickMs =
                    DXGIShared::g_SharedState.lastPresentReturnTickMs.load(std::memory_order_acquire);
                const ULONGLONG msSincePresentReturned =
                    lastPresentReturnTickMs != 0 && nowMs >= lastPresentReturnTickMs ? (nowMs - lastPresentReturnTickMs)
                                                                                     : processFrameDormantMs;
                if (ce::dx12_overlay_policy::ShouldRequestImmediateDumpForPureDLSSStartupWrapperOnlyStall(
                        dx12_hook_g_HadFSRFGPhase,
                        DXGIShared::g_SharedState.streamlineStartupTopLevelPresentConsumed.load(
                            std::memory_order_acquire),
                        progressCount,
                        DXGIShared::g_SharedState.postSLSyntheticStartupActivationPending.load(
                            std::memory_order_acquire),
                        g_PostSLLifecycle.RouteActive(),
                        g_PostSLLifecycle.RouteConfirmed(), processFrameDormantMs,
                        presentInFlight, msSincePresentReturned, dumpAlreadyRequested)) {
                    bool expectedDumpRequested = false;
                    if (dx12_hook_g_PostSLSyntheticStartupWrapperOnlyDumpRequested.compare_exchange_strong(
                            expectedDumpRequested, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        HookLogImportant(
                            "DX12: Pure-DLSS startup stall detected — wrapper ECL progress continues without top-level "
                            "Present recovery (progress=%d dormant=%llums sincePresentReturned=%llums "
                            "postSLActive=%d confirmed=%d startupPending=%d)",
                            progressCount, (unsigned long long)processFrameDormantMs,
                            (unsigned long long)msSincePresentReturned,
                            g_PostSLLifecycle.RouteActive() ? 1 : 0,
                            g_PostSLLifecycle.RouteConfirmed() ? 1 : 0,
                            DXGIShared::g_SharedState.postSLSyntheticStartupActivationPending.load(
                                std::memory_order_relaxed)
                                ? 1
                                : 0);
                        g_RenderWatchdog.RequestImmediateDump(
                            "Pure DLSS FG startup stalled after top-level handoff while wrapper queue still advanced",
                            DX12_GetGamePresentThreadId());
                    }
                }
            }
        }

        // PERF FIX: During FG (especially FSR FG), the ECL detour fires on every
        // command list submission.  FSR FG alternates queues each call (origGame
        // vs FSR queue), so DX12_SetCommandQueue's early-out (g_CommandQueue==pThis)
        // NEVER fires.  This means GetDesc(), g_CommandQueueMutex, GetDevice(),
        // and DX12_HookQueueVTable all execute on every single ECL call —
        // tens of thousands per second.  The cumulative overhead breaks FSR FG's
        // tight internal timing, causing its fence wait to never complete → freeze.
        //
        // Fix: During active FG, skip DX12_SetCommandQueue for queues we already
        // know (origGame, scQueue, primaryQ).  These are stable DIRECT queues that
        // don't need repeated registration.  Only register truly new/unknown queues.
        ID3D12CommandQueue* currentQ = g_CommandQueue.load(std::memory_order_acquire);
        bool isKnownQueue =
            (pThis == primaryQ || pThis == currentQ || pThis == dx12_hook_g_OriginalGameQueue || pThis == dx12_hook_g_SwapchainQueue);
        const bool recentStreamlineTeardown = dx12_hook_g_SLOffHeuristicGrace.load(std::memory_order_acquire) > 0;
        if (ce::dx12_overlay_policy::ShouldIgnoreCommandQueueRegistrationAfterRecentStreamlineTeardown(
                recentStreamlineTeardown, postFSRNonFGRecovery, lastWorkingQueueStillActiveDuringRecentTeardown,
                pThis == primaryQ, pThis == dx12_hook_g_OriginalGameQueue, pThis == dx12_hook_g_SwapchainQueue,
                pThis == g_PostSLQueues.LastDeviceHealthyQueue())) {
            if (ce::dx12_overlay_policy::ShouldRefreshRecentPostSLTeardownActivity(
                    recentStreamlineTeardown, g_PostSLQueues.LastDeviceHealthyQueue() && pThis == g_PostSLQueues.LastDeviceHealthyQueue(),
                    streamlineFGRunning, postSLActive)) {
                MarkPostSLRecentTeardownActivity("DX12: ECL recent PostSL teardown activity", pThis);
            }
            static std::atomic<int> s_recentSLTeardownQueueIgnoreLogCount{0};
            int logCount = s_recentSLTeardownQueueIgnoreLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 256) == 0) {
                HookLogImportant(
                    "DX12: Ignoring departed queue %p during Streamline teardown / post-FSR recovery "
                    "(primary=%p orig=%p scQ=%p current=%p slOffGrace=%d postSLRecent=%d postFSR=%d)",
                    pThis, primaryQ, dx12_hook_g_OriginalGameQueue, dx12_hook_g_SwapchainQueue, currentQ,
                    dx12_hook_g_SLOffHeuristicGrace.load(std::memory_order_acquire),
                    lastWorkingQueueStillActiveDuringRecentTeardown ? 1 : 0, postFSRNonFGRecovery ? 1 : 0);
            }
            goto skip_command_queue_registration;
        }
        if (ce::dx12_overlay_policy::ShouldRegisterCommandQueueFromExecuteCommandLists(anyFGActive,
                primaryQ != nullptr, HookHasRuntimeOwnedNativeFGPresentPath() || dx12_hook_g_FGRuntimeOwnsSwapchain)) {
            // Registration is the expensive branch (command-queue mutex, GetDesc/GetDevice, vtable
            // hook). Count it so the per-second ECL summary shows when it runs on a hot submission
            // path at all; under active frame generation it must not run.
            g_EclQueueRegistrationsThisWindow.fetch_add(1, std::memory_order_relaxed);
            if (!ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclQueueRegistrationOff)) {
                DX12_SetCommandQueueInternal(pThis, callerFromThirdPartyOverlay, eclCallerModulePath, true);
            }
        } else if (!isKnownQueue) {
            // A queue CE does not recognise, submitting while frame generation owns presentation:
            // the runtime's own. Logged sparsely (once per new queue is not knowable here without
            // per-queue state, so this is rate-limited) because it is the signal that would have
            // named the 1.9 ms/frame regression immediately.
            static std::atomic<int> s_runtimeQueueSkipLogCount{0};
            const int logCount = s_runtimeQueueSkipLogCount.fetch_add(1, std::memory_order_relaxed);
            if (logCount < 10 || (logCount % 8192) == 0) {
                HookLogImportant(
                    "DX12: ECL skipping queue registration for a frame-generation runtime queue "
                    "(queue=%p primary=%p current=%p orig=%p scQ=%p actualFG=%d slFG=%d log=%d)",
                    pThis, primaryQ, currentQ, dx12_hook_g_OriginalGameQueue, dx12_hook_g_SwapchainQueue,
                    actualFGActive ? 1 : 0, streamlineFGRunning ? 1 : 0, logCount + 1);
            }
        }
    }
skip_command_queue_registration:

    // Periodic device-removed check in ECL detour during FG —
    // helps pinpoint when GPU dies relative to our hook activity.
    if ((eclCount & 0x3FF) == 0x200 && g_FGCompat.IsFGActive()) {
        auto* eclDev = g_Device.load(std::memory_order_acquire);
        if (eclDev) {
            HRESULT eclDevHr = eclDev->GetDeviceRemovedReason();
            if (FAILED(eclDevHr)) {
                static std::atomic<int> s_eclDevRemovedLogs{0};
                if (s_eclDevRemovedLogs.fetch_add(1, std::memory_order_relaxed) < 5) {
                    HookLogImportant(
                        "DX12: DEVICE REMOVED in ECL detour (eclCount=%llu queue=%p devRemoved=0x%08X tid=0x%04lX)",
                        (unsigned long long)eclCount, pThis, (unsigned)eclDevHr, GetCurrentThreadId());
                }
            }
        }
    }

    ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(pThis);


    if (original) {
        // Third-party overlay capture exclusion runs before this submission reaches the GPU: an injected
        // overlay's own command list is the last chance to copy the frame (and service a pending screenshot)
        // while the back buffer still holds only the application's pixels. A status-quo process stops at the
        // demand check inside; see dx12_pre_third_party_capture.cpp.
        ce::dx12_pre_third_party_capture::MaybeCaptureBeforeThirdPartyOverlayECL(
            pThis, NumCommandLists, ppCommandLists, original, CE_RETURN_ADDRESS(), callerFromThirdPartyOverlay);
        const bool streamlineUiObservers = !ce::fg_cost_probe::Active(ce::fg_cost_probe::kEclStreamlineUiHooksOff);
        // Arm coverage before entering a wrapped queue. Its ExecuteCommandLists implementation may
        // synchronously re-enter Present; the PostSL consumer accounts the official-UI route only
        // when an output actually inherits it (standby submissions remain invisible while FG is off).
        if (streamlineUiObservers) {
            (void)ce::dx12_streamline_ui_overlay::BeforeExecuteCommandLists(NumCommandLists, ppCommandLists);
        }
        {
            ScopedHookForwardedCall forwardedCycles;
            original(pThis, NumCommandLists, ppCommandLists);
            ce::sharpen::NotifyRuntimePostProcessSubmitted(pThis, NumCommandLists, ppCommandLists);
        }
        if (streamlineUiObservers) {
            ce::dx12_streamline_ui_overlay::AfterExecuteCommandLists(pThis, NumCommandLists, ppCommandLists);
        }
    }
}

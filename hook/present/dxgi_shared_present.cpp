#include "dxgi_shared_internal.h"
#include "dxgi_present_color_scope.h"
#include "hook/d3d12/dx12_hook_fsr_layer_order.h"
#include "hook/fg/fg_transition_trace.h"
#include "hook/streamline/streamline_runtime_policy.h"
#include "scanout_stall_report.h"
#include "dxgi_shared_forwarded_present.h"
#include "d3d11_prerender_present_scope.h"
#include "present_vtable_dispatch.h"
#include "translated_swapchain_owner.h"
#include "hook/runtime/hook_clock.h"
#include "hook/fg/fg_cost_probe.h"
#include "hook/metrics/hook_cpu_cost.h"
#include "hook/pacing/pacing_trace_boundary.h"
#include "present_heartbeat.h"
#include "present_callback_association.h"
#include "present_origin.h"
#include "common/logging/log_meter.h"

#include "hook/wrappers/vulkan_dxgi_fifo_present.h"

#ifdef BUILDING_CAPTURE_HOOK
extern "C" void DX12_WaitForOverlayCompletion(ID3D12CommandQueue* pQueue);
extern "C" void DX12_FlushDeferredSignal();
extern "C" bool DX12_SampleCaptureCopyProgress(CaptureCopyProgress* progress);
extern "C" size_t DX12_NoteCapturePresentDownCall(const CapturePresentDownCall* present, CaptureCopyGpuSample* out,
                                                  size_t capacity);
extern "C" void DX12_NoteWrappedD3D12PresentResult(const char* presentName, int callCount, UINT syncInterval,
                                                   UINT presentFlags, HRESULT presentHr, BOOL isFullscreen,
                                                   BOOL isIconic, BOOL hasZeroSize, HWND gameWindow);

void InvokeDX12WaitForOverlayCompletion(ID3D12CommandQueue* pQueue) {
    DX12_WaitForOverlayCompletion(pQueue);
}
void InvokeDX12FlushDeferredSignal() {
    DX12_FlushDeferredSignal();
}
CaptureCopyProgress InvokeDX12SampleCaptureCopyProgress() {
    CaptureCopyProgress progress;
    DX12_SampleCaptureCopyProgress(&progress);
    return progress;
}
size_t InvokeDX12NoteCapturePresentDownCall(const CapturePresentDownCall* present, CaptureCopyGpuSample* out,
                                            size_t capacity) {
    return DX12_NoteCapturePresentDownCall(present, out, capacity);
}

// Feed the DX12 present result into the focus-transition / occlusion tracking for the vtable
// DetourPresent path. The CWrapDXGISwapChain wrapper already calls
// DX12_NoteWrappedD3D12PresentResult itself; IsInWrapperPresent() gives exactly-once
// semantics (the wrapper keeps g_InWrapperPresent set across its real Present, so a re-entry
// here is skipped; the delegated external-overlay path leaves it false and relies on this).
// Without this, vtable-hooked apps (e.g. dx12_test) never update g_SwapchainPresentOccluded
// and never engage the invisible-safe not-presentable backbuffer-work hold during the Alt+Tab
// iflip<->composited mode switch, so the overlay touches the backbuffer mid-switch and the GPU
// hangs (DEVICE_HUNG).
void NoteDX12PresentResultForVtablePath(IDXGISwapChain* pSwapChain, const char* presentName, UINT SyncInterval,
                                               UINT Flags, HRESULT hr) {
    if (!pSwapChain || IsInWrapperPresent()) {
        return;
    }
    ce::scanout_stall::OnPresentReturned(pSwapChain, SyncInterval, Flags, hr);  // the wrapper reports its own
    static std::atomic<int> s_vtablePresentResultCount{0};
    const int callCount = s_vtablePresentResultCount.fetch_add(1, std::memory_order_relaxed) + 1;
    DXGI_SWAP_CHAIN_DESC desc = {};
    HWND hwnd = nullptr;
    BOOL isFullscreen = FALSE;
    BOOL isIconic = FALSE;
    BOOL hasZeroSize = FALSE;
    if (SUCCEEDED(pSwapChain->GetDesc(&desc))) {
        hwnd = desc.OutputWindow;
        isFullscreen = desc.Windowed ? FALSE : TRUE;  // borderless-fullscreen reports Windowed=TRUE
        hasZeroSize = (desc.BufferDesc.Width == 0 || desc.BufferDesc.Height == 0) ? TRUE : FALSE;
        isIconic = (hwnd && IsIconic(hwnd)) ? TRUE : FALSE;
    }
    DX12_NoteWrappedD3D12PresentResult(presentName, callCount, SyncInterval, Flags, hr, isFullscreen, isIconic,
                                       hasZeroSize, hwnd);
}

// Inline wrappers for the new Steam ECL deferred overlay functions.
// Since BUILDING_CAPTURE_HOOK is defined, these are direct calls to the exports.
#else
using PFN_DX12WaitForOverlayCompletion = void (*)(ID3D12CommandQueue* pQueue);
using PFN_DX12FlushDeferredSignal = void (*)();

static PFN_DX12WaitForOverlayCompletion ResolveDX12WaitForOverlayCompletion() {
    static std::once_flag s_once;
    static PFN_DX12WaitForOverlayCompletion s_fn = nullptr;

    std::call_once(s_once, []() {
        HMODULE hHook = GetModuleHandleA("capture_hook_x64.dll");
        if (!hHook) {
            hHook = GetModuleHandleA("capture_hook_x86.dll");
        }
        if (hHook) {
            s_fn = reinterpret_cast<PFN_DX12WaitForOverlayCompletion>(
                GetProcAddress(hHook, "DX12_WaitForOverlayCompletion"));
        }
    });

    return s_fn;
}

static PFN_DX12FlushDeferredSignal ResolveDX12FlushDeferredSignal() {
    static std::once_flag s_once;
    static PFN_DX12FlushDeferredSignal s_fn = nullptr;

    std::call_once(s_once, []() {
        HMODULE hHook = GetModuleHandleA("capture_hook_x64.dll");
        if (!hHook) {
            hHook = GetModuleHandleA("capture_hook_x86.dll");
        }
        if (hHook) {
            s_fn = reinterpret_cast<PFN_DX12FlushDeferredSignal>(GetProcAddress(hHook, "DX12_FlushDeferredSignal"));
        }
    });

    return s_fn;
}

void InvokeDX12WaitForOverlayCompletion(ID3D12CommandQueue* pQueue) {
    PFN_DX12WaitForOverlayCompletion fn = ResolveDX12WaitForOverlayCompletion();
    if (fn) {
        fn(pQueue);
    }
}

void InvokeDX12FlushDeferredSignal() {
    PFN_DX12FlushDeferredSignal fn = ResolveDX12FlushDeferredSignal();
    if (fn) {
        fn();
    }
}

// Outside the hook DLL there is no D3D12 inject capture to sample.
CaptureCopyProgress InvokeDX12SampleCaptureCopyProgress() {
    return {};
}
size_t InvokeDX12NoteCapturePresentDownCall(const CapturePresentDownCall*, CaptureCopyGpuSample*, size_t) {
    return 0;
}



// Stub for non-hook/test builds; present-result occlusion tracking lives in the hook DLL.
void NoteDX12PresentResultForVtablePath(IDXGISwapChain*, const char*, UINT, UINT, HRESULT) {}
#endif

namespace DXGIShared {
bool IsRecursiveResize() {
    DWORD currentId = GetCurrentThreadId();
    DWORD expected = dxgi_shared_g_resizeThreadId.load(std::memory_order_acquire);

    if (expected == currentId && dxgi_shared_g_resizeDepth.load(std::memory_order_acquire) > 0) {
        return true;
    }

    DWORD zero = 0;
    if (dxgi_shared_g_resizeThreadId.compare_exchange_strong(zero, currentId, std::memory_order_acq_rel)) {
        dxgi_shared_g_resizeDepth.store(1, std::memory_order_release);
        return false;
    }

    if (dxgi_shared_g_resizeThreadId.load(std::memory_order_acquire) == currentId) {
        dxgi_shared_g_resizeDepth.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

    return false;
}
}

namespace DXGIShared {
void ReleaseResize() {
    if (dxgi_shared_g_resizeDepth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        dxgi_shared_g_resizeThreadId.store(0, std::memory_order_release);
    }
}
}

namespace DXGIShared {
bool ShouldBypassDX12InvisibleWindowPresent(IDXGISwapChain* pSwapChain, const char* presentName) {
    if (!pSwapChain) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(pSwapChain->GetDesc(&desc))) {
        return false;
    }

    const bool hasOutputWindow = desc.OutputWindow != nullptr;
    const bool outputWindowVisible = hasOutputWindow && IsWindowVisible(desc.OutputWindow) != FALSE;
    if (!ce::dx12_overlay_policy::ShouldSkipDX12PresentProcessingForInvisibleWindowSwapchain(hasOutputWindow,
                                                                                             outputWindowVisible)) {
        return false;
    }

    static std::atomic<int> s_invisibleWindowPresentBypassLogCount{0};
    const int logCount = s_invisibleWindowPresentBypassLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 20 || (logCount % 256) == 0) {
        HookLogImportant(
            "%s: Bypassing CE DX12 Present processing for invisible-window helper swapchain "
            "(sc=%p hwnd=%p size=%ux%u count=%d)",
            presentName ? presentName : "DetourPresent", pSwapChain, desc.OutputWindow, desc.BufferDesc.Width,
            desc.BufferDesc.Height, logCount + 1);
    }
    return true;
}
}

namespace DXGIShared {
PFN_Present dxgi_shared_oPresent = nullptr;
}

namespace DXGIShared {
PFN_Present1 dxgi_shared_oPresent1 = nullptr;
}

namespace DXGIShared {
PFN_ResizeBuffers dxgi_shared_oResizeBuffers = nullptr;
}

namespace DXGIShared {
PFN_ResizeBuffers1 dxgi_shared_oResizeBuffers1 = nullptr;
}

namespace DXGIShared {
// Inline hook trampolines - calling these bypasses the hook entirely
PFN_Present dxgi_shared_oPresentTrampoline = nullptr;
}

namespace DXGIShared {
PFN_Present1 dxgi_shared_oPresent1Trampoline = nullptr;
}

namespace DXGIShared {
std::atomic<PFN_SetColorSpace1> dxgi_shared_oSetColorSpace1Trampoline{nullptr};
std::atomic<void*> dxgi_shared_oSetColorSpace1Target{nullptr};
}

namespace DXGIShared {
std::mutex dxgi_shared_s_setColorSpace1HookMutex;
}

namespace DXGIShared {
PresentCallContext CapturePresentCallContext(IDXGISwapChain* pSwapChain,
                                                    const void* detourCallerAddress, APIType api,
                                                    bool presentBypassAvailable, bool wrappedSwapchain) {
    PresentCallContext ctx;
    ctx.api = api;
    ctx.callbackProvenRuntimeOutput = ce::present_association::PeekPresentFrameVerdict().known;
    ctx.wrappedSwapchain = wrappedSwapchain;
    ctx.inWrapperPresent = IsInWrapperPresent();
    ctx.streamlineFGRunning = g_StreamlineFGRunning.load(std::memory_order_acquire);
    ctx.currentThreadId = GetCurrentThreadId();
    ctx.steamOverlayLoaded = IsSteamOverlayModule(ce::overlay_compat::GetLoadedThirdPartyOverlayModuleName());
    ctx.presentBypassAvailable = presentBypassAvailable;
    // Caller provenance is diagnostic only: a later overlay can forward the
    // game's swapchain into CE regardless of our original hook order. Below a
    // deep body hook every caller is foreign, so suppress that noisy provenance.
    // Creation identity alone decides helper-swapchain admission in the core.
    const PresentCallerVerdict& caller = ClassifyPresentCaller(detourCallerAddress);
    strncpy_s(ctx.detourCallerModulePath, sizeof(ctx.detourCallerModulePath), caller.path, _TRUNCATE);
    ctx.callerFromThirdPartyOverlay = caller.thirdPartyOverlay && !IsPresentInterceptedBelowForeignChain();
    ctx.streamlineStartupHandoffPending = (ctx.api == APIType::D3D12) && IsStreamlineStartupHandoffPending();
    ctx.streamlineStartupTransitionWindowActive = (ctx.api == APIType::D3D12) && IsStreamlineStartupTransitionWindowActive();
    ctx.streamlineStartupHandoffInProgress = ctx.streamlineStartupHandoffPending || ctx.streamlineStartupTransitionWindowActive;
    ctx.presentOwner = dxgi_shared_g_presentThreadId.load(std::memory_order_relaxed);
    ctx.presentDepthVal = dxgi_shared_g_presentDepth.load(std::memory_order_relaxed);
    ctx.presentOwnershipActive = ctx.presentOwner != 0 || ctx.presentDepthVal > 0;
    ctx.expectedPresentThreadId = g_RenderWatchdog.GetMonitoredThreadId();
    ctx.matchesExpectedPresentThread = ctx.expectedPresentThreadId == 0 || ctx.expectedPresentThreadId == ctx.currentThreadId;
    // FG provenance has the same problem as the overlay classification above, with the
    // opposite sign: below the chain the immediate caller is a foreign overlay, so an
    // interposer-originated present would read as NOT interposer-originated. The originator is
    // still on the stack, just a few frames further out, so resolve it there in that mode.
    const PresentOrigin& origin =
        IsPresentInterceptedBelowForeignChain() ? ResolvePresentOriginatorBelowForeignChain() : caller.origin;
    const bool originatorFromStreamline = origin.fromStreamline;
    if (originatorFromStreamline) {
        ce::fg_session::RecordStreamlineStartupNativePresent(pSwapChain, "Present");
    }
    const bool originatorFromFFXFrameGeneration = origin.fromFFXFrameGeneration;
    ctx.callerFromStreamlineModule = originatorFromStreamline || caller.streamlineModule;
    ctx.callerFromFFXFrameGenerationModule = originatorFromFFXFrameGeneration || caller.ffxFrameGenerationModule;
    NotePresentOrigin(pSwapChain, false, origin);
    ctx.callerFromXeFGModule = origin.fromXeFG;
    ctx.presentOriginatorFrame = origin.originatorFrame;
    ctx.recentLargePresentGap = HasRecentLargePresentGap(500);
    ctx.startupTopLevelPresentAlreadyConsumed = g_SharedState.streamlineStartupTopLevelPresentConsumed.load(std::memory_order_acquire);
    ctx.postSLStartupActivationPending = g_SharedState.postSLSyntheticStartupActivationPending.load(std::memory_order_acquire);
    ctx.postSLActiveButUnconfirmed = ctx.api == APIType::D3D12 && HookIsPostSLOverlayActiveButUnconfirmed();
    ctx.postSLStartupActivationEntered = ctx.api == APIType::D3D12 && HookHasPostSLSyntheticStartupActivationEntered();
    ctx.postSLConfirmedRendering = ctx.api == APIType::D3D12 && HookIsPostSLOverlayConfirmedRendering();
    ctx.postSLConfirmedButStartupSettling = ctx.api == APIType::D3D12 && HookIsPostSLOverlayConfirmedButStartupSettling();
    ctx.hadFSRFGPhase = ctx.api == APIType::D3D12 && HookHasFSRFGHistory();
    ctx.explicitSetOptionsActivation = ctx.api == APIType::D3D12 && HookHasExplicitStreamlineSetOptionsActivation();
    ctx.activeDLSSFGRuntimeSignalObserved = ctx.api == APIType::D3D12 && g_StreamlineFGRunning.load(std::memory_order_acquire);
    ctx.safePostFSRBootstrapPath = ctx.api == APIType::D3D12 && HookHasSafePostFSRBootstrapPath();
    ctx.runtimeOwnedSwapchainActive = ctx.api == APIType::D3D12 && DoesFGRuntimeOwnSwapchain();
    ctx.staleThirdPartyPresentHookRisk =
        ctx.api == APIType::D3D12 && ShouldForceSteamDX12BypassForD3D12Present(ctx.presentBypassAvailable, IsSLInterposerLoaded(),
                                                                               ctx.inWrapperPresent, ctx.wrappedSwapchain);
    ctx.observerOnlyMode = HookOverlayObserverOnlyEnabled();
    ctx.observerStartupPresentOnlyMode = HookOverlayObserverStartupPresentOnlyEnabled();
    ctx.ffxStartupBypass = ShouldBypassFFXPresentDuringStreamlineStartup(
        ctx.api == APIType::D3D12, ctx.callerFromFFXFrameGenerationModule,
        ctx.streamlineStartupHandoffPending, ctx.streamlineStartupTransitionWindowActive, ctx.observerOnlyMode,
        ctx.observerStartupPresentOnlyMode);
    ctx.streamlineSyntheticReentrant = ShouldAllowSpecialStreamlinePresentRouting(ctx.observerOnlyMode) &&
        ShouldTreatStreamlinePresentAsSyntheticReentrant(
            ctx.api == APIType::D3D12, ctx.streamlineFGRunning, ctx.callerFromStreamlineModule, ctx.postSLConfirmedRendering,
            ctx.postSLConfirmedButStartupSettling, ctx.streamlineStartupHandoffInProgress, ctx.presentOwnershipActive,
            ctx.recentLargePresentGap, ctx.matchesExpectedPresentThread, ctx.startupTopLevelPresentAlreadyConsumed);
    ctx.startupTopLevelCandidate = DXGIShared::ShouldUseStreamlineStartupTopLevelCandidate(
        ctx.observerOnlyMode, ctx.streamlineSyntheticReentrant, ctx.callerFromStreamlineModule, ctx.api == APIType::D3D12,
        ctx.streamlineFGRunning, ctx.streamlineStartupHandoffInProgress, ctx.recentLargePresentGap, ctx.matchesExpectedPresentThread,
        ctx.postSLConfirmedRendering);
    ctx.startupNativeDlssgOutput =
        ctx.startupTopLevelCandidate && ce::streamline_runtime_policy::IsStreamlineDLSSGFeatureModuleName(origin.module);
    ctx.stalePostFSRStartupHandoffPresentHookRisk = ctx.api == APIType::D3D12 && ShouldTreatSteamDX12PresentHookChainAsStaleForPostFSRStartupHandoff(
                                     ctx.presentBypassAvailable, ctx.steamOverlayLoaded, ctx.api == APIType::D3D12,
                                     ctx.inWrapperPresent, ctx.wrappedSwapchain, ctx.hadFSRFGPhase, ctx.startupTopLevelCandidate);
    ctx.startupHandoffSteamRisk = ctx.staleThirdPartyPresentHookRisk || ctx.stalePostFSRStartupHandoffPresentHookRisk;
    ctx.postFSRRuntimeStartupHandoffRisk = ShouldBypassPresentForPostFSRStartupHandoffPresentOnNormalRoute(
        ctx.api == APIType::D3D12, ctx.hadFSRFGPhase, ctx.startupTopLevelCandidate, ctx.safePostFSRBootstrapPath,
        ctx.startupHandoffSteamRisk);
    ctx.streamlineStartupHandoffTransportRisk = ShouldTreatStreamlineStartupNormalRouteTransportAsUnsafe(
        ctx.api == APIType::D3D12, ctx.inWrapperPresent, ctx.wrappedSwapchain, ctx.presentBypassAvailable, ctx.callerFromStreamlineModule,
        ctx.streamlineStartupHandoffInProgress, ctx.runtimeOwnedSwapchainActive, ctx.startupTopLevelCandidate,
        ctx.postFSRRuntimeStartupHandoffRisk, ctx.startupHandoffSteamRisk);
    return ctx;
}
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags) {
    PresentColorScope pacing(pSwapChain, (Flags & DXGI_PRESENT_TEST) == 0);
    if (ce::translated_swapchain::HasNativeOwner(pSwapChain)) {
        pacing.Suppress();
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    }
    if (Flags & DXGI_PRESENT_TEST) {
        static ce::log_meter::ChangeGate probes;
        const auto verdict = probes.Observe(ce::log_meter::FieldKey(pSwapChain, Flags));
        if (verdict) {
            HookLog("DXGI Present: forwarding status probe without frame processing (sc=%p flags=0x%X)%s",
                    pSwapChain, Flags, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    }
    using ce::present_stage_cost::EnterStage;
    using CostStage = ce::present_stage_cost::Stage;
    // Declared first so it closes last: the trace span and every scope guard's teardown below
    // are inside the accounted detour. Stages advance linearly along this function; nested
    // regions and every forward open their own scope (present_stage_cost.h).
    ce::present_stage_cost::DetourRecorder stageCost;
    EnterStage(CostStage::kEntry);
    ce::pacing_trace::PresentScope trace(ce::pacing_trace::PresentStage::Detour, pSwapChain, SyncInterval, Flags);
    ce::present_association::NotePresentEntry(PerfLogger::GetQpcUs());
    if (!pSwapChain)
        return DXGI_ERROR_INVALID_CALL;
    if (HookIsShuttingDown())
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    if (ce::fg_cost_probe::Active(ce::fg_cost_probe::kPresentPassthrough))
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    // Single parameter decision for the scoped Vulkan FIFO backstop: exactly one
    // physical Present hook (this one) consults the armed/lifecycle policy and
    // the registered live-WSI swapchain set, before any reentrancy or forwarding
    // choice below can act on the arguments. Disarmed calls and swapchains that
    // were never authorized pass through byte-identical.
    ce::vulkan_dxgi_fifo::ApplyFinalPresentPolicy(pSwapChain, SyncInterval, Flags,
                                                  ce::vulkan_dxgi_fifo::FinalPresentVariant::kPresent);
    g_PresentCallCounter.fetch_add(1, std::memory_order_relaxed);
    // Counted before every early return below: a present interposer's output chain is reached
    // through the wrapper re-entry path, which returns long before the routing decisions.
    NotePresentInterposerOutputPresent(pSwapChain);

    // DIAGNOSTIC: time the WHOLE DetourPresent call. The ECL diagnostic proved the Alt+Tab
    // freeze stall is NOT in ExecuteCommandLists, so it is in the present path. With the
    // ProcessFrame (overlay) and overlay-completion-wait phase timers, a slow total here with
    // NO matching slow ProcessFrame/wait log means the stall is the real Present call blocking
    // on the hung GPU (the iflip<->composited mode-switch GPU TDR). Compare 32-bit vs 64-bit.
    // What this present path takes from a CPU-bound game, which the wall-clock
    // timer below cannot separate from the runtime's own pacing block.
    ScopedHookCpuCost presentCpuCost(HookPresentCpuCost());
    ReportHookCpuCostIfDue();
    LARGE_INTEGER diagPresentT0;
    ce::hook_clock::QueryCounter(&diagPresentT0);
    auto diagPresentTimer = ce::make_scope_guard([&]() {
        LARGE_INTEGER diagPresentT1, diagPresentFreq;
        ce::hook_clock::QueryCounter(&diagPresentT1);
        QueryPerformanceFrequency(&diagPresentFreq);
        const double diagPresentMs =
            (double)(diagPresentT1.QuadPart - diagPresentT0.QuadPart) * 1000.0 / (double)diagPresentFreq.QuadPart;
        if (diagPresentMs >= 20.0) {
            static std::atomic<int> s_diagPresentLog{0};
            const int n = s_diagPresentLog.fetch_add(1, std::memory_order_relaxed);
            if (n < 200 || (n % 50) == 0) {
                HookLogImportant("DX12 DIAG: DetourPresent TOTAL SLOW %.1fms (tid=0x%04lX)", diagPresentMs,
                                 GetCurrentThreadId());
            }
        }
    });

    // CRITICAL: Recursion guard using thread-local depth counter.
    // When using vtable hooking with Steam overlay, Steam's trampoline can call
    // back into DetourPresent via early-return paths (wrapped swapchain, shutdown, etc.)
    // before reaching the normal IsRecursivePresent() check at line ~530.
    // This caused stack overflow crashes (0xC00000FD) with ~500 recursive frames.
    static thread_local int s_presentRecurseDepth = 0;
    EnterStage(CostStage::kEntryWrapper);
    const bool wrappedSwapchain = IsWrappedSwapChainObject(pSwapChain);
    EnterStage(CostStage::kEntry);
    const bool inWrapperPresent = IsInWrapperPresent();
    const bool streamlineFGRunning = g_StreamlineFGRunning.load(std::memory_order_acquire);
    const bool isReentrant =
        (s_presentRecurseDepth > 0) && DXGIShared::ShouldTreatEarlyPresentRecursionAsForwardable(
                                           dxgi_shared_oPresentTrampoline != nullptr, dxgi_shared_oPresentBypass != nullptr, inWrapperPresent,
                                           wrappedSwapchain, streamlineFGRunning);
    s_presentRecurseDepth++;
    auto depthGuard = ce::make_scope_guard([]() { s_presentRecurseDepth--; });

    if (isReentrant) {
        // Re-entrant call - forward directly to trampoline/bypass, or to a distinct
        // nested vtable swapchain's predecessor; only return S_OK to break a cycle.
        if (dxgi_shared_oPresentTrampoline) {
            return ForwardPresentThrough(dxgi_shared_oPresentTrampoline, pSwapChain, SyncInterval, Flags);

        }
        if (dxgi_shared_oPresentBypass) {
            return ForwardPresentThrough(dxgi_shared_oPresentBypass, pSwapChain, SyncInterval, Flags);
        }
        HRESULT vtableResult = S_OK;
        if (TryForwardReentrantPresentVTableCall(pSwapChain, SyncInterval, Flags, vtableResult)) {
            return vtableResult;
        }
        static ce::log_meter::ChangeGate s_earlyRecursionDropGate;
        if (const auto verdict = s_earlyRecursionDropGate.Observe(
                ce::log_meter::FieldKey(pSwapChain, s_presentRecurseDepth, streamlineFGRunning))) {
            HookLogImportant(
                "DetourPresent: Breaking early Present recursion cycle with S_OK (sc=%p depth=%d slFG=%d "
                "inWrapper=%d wrapped=%d tid=0x%04lX)%s",
                pSwapChain, s_presentRecurseDepth, streamlineFGRunning ? 1 : 0, inWrapperPresent ? 1 : 0,
                wrappedSwapchain ? 1 : 0, GetCurrentThreadId(),
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        // No non-cyclic forwarding target available - return S_OK to break recursion loop
        return S_OK;
    }
    // Every overlay-coverage accounting call below (PostSL, ProcessFrameExternal, transport) belongs
    // to this one physical Present and is judged once when the scope closes.
    DX12_BeginOverlayPresentScope(pSwapChain);
    auto overlayPresentScopeGuard = ce::make_scope_guard([]() {
        ce::present_stage_cost::StageScope postPresentStage(ce::present_stage_cost::Stage::kPostPresent);
        DX12_EndOverlayPresentScope();
    });
    // Before any route decides about this Present: an FSR overlay that waited for it goes to the queue now.
    DX12_SettleFsrOverlayAtPresent(pSwapChain);

    static std::atomic<int> s_entryCount{0};
    int entryNum = s_entryCount.fetch_add(1, std::memory_order_relaxed) + 1;

    // Present-call heartbeat diagnostic:
    // Logs periodically (every 1000th call) and whenever there's a gap >250ms.
    // Purpose: Detect whether the game stops calling Present during menus/pauses.
    //
    // GTA V Enhanced: During pause menu, Present calls stop entirely (10+ second
    // gaps observed).  This means our overlay can't render unless we detect the
    // gap and use an alternative rendering mechanism (like the pre-SL stall
    // fallback in ProcessFrame).
    //
    // Also logs: IsRecursivePresent (SL FG re-entrant calls), g_StreamlineFGRunning
    // (whether SL thinks FG is active), and thread ID (SL uses worker threads).
    {
        static ce::PresentHeartbeat heartbeat;
        const auto observation = heartbeat.Observe(PerfLogger::GetQpcUs());
        if (observation.gapUs > 0) {
            const double gapMs = static_cast<double>(observation.gapUs) / 1000.0;
            static constexpr double kLargePresentGapMs = 250.0;

            // Treat quarter-second Present gaps as scene/load transitions. This
            // is conservative enough to ignore ordinary jitter while still
            // catching save-load handoff disruptions.
            if (gapMs > kLargePresentGapMs || (observation.count % 1000 == 0)) {
                if (gapMs > kLargePresentGapMs) {
                    MarkLargePresentGap();
                }
                // READ-ONLY state peek: DO NOT call IsRecursivePresent() here!
                // IsRecursivePresent() has side effects (CAS on g_presentThreadId)
                // and would permanently corrupt the present ownership tracking,
                // making ALL subsequent calls appear recursive and blocking
                // ProcessFrame from ever running again.
                DWORD presentOwner = dxgi_shared_g_presentThreadId.load(std::memory_order_relaxed);
                int presentDepthVal = dxgi_shared_g_presentDepth.load(std::memory_order_relaxed);
                HookLogImportant(
                    "DetourPresent: heartbeat #%llu gap=%.0fms presentOwner=0x%04lX depth=%d slFG=%d tid=0x%04lX",
                    static_cast<unsigned long long>(observation.count), gapMs, presentOwner, presentDepthVal,
                    g_StreamlineFGRunning.load(std::memory_order_acquire) ? 1 : 0, GetCurrentThreadId());
            }
        }
    }

    if (entryNum <= 10) {
        HookLog(
            "DetourPresent: ENTRY #%d (pSwapChain=%p, IsInWrapper=%d, "
            "trampoline=%p)",
            entryNum, pSwapChain, IsInWrapperPresent() ? 1 : 0, dxgi_shared_oPresentTrampoline);
    }

    // Foreign Present-entry ownership watch. Steam and RTSS both restore and
    // re-install the shared dxgi!Present entry bytes on their own schedule; a
    // re-hook that lands while CE's prepend is live records CE as that tool's
    // chain successor and silently drops whatever was below it. CE cannot undo
    // that from its side, so make the transition observable instead of leaving
    // an overlay disappearance to be re-diagnosed from scratch. Metered: a
    // short memcmp on the first presents and then rarely.
    if (dxgi_shared_oPresentTrampoline && dxgi_shared_s_originalVtable8Present &&
        (entryNum <= 3 || (entryNum % 512) == 0)) {
        void* currentEntryOwner = nullptr;
        if (!InlineHook::IsInstalledEntryPatchIntact(
                reinterpret_cast<void*>(dxgi_shared_s_originalVtable8Present), &currentEntryOwner)) {
            static std::atomic<int> s_entryOwnershipLostLogCount{0};
            const int n = s_entryOwnershipLostLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 5 || (n % 200) == 0) {
                char ownerPath[MAX_PATH] = {};
                const bool resolvedOwner =
                    currentEntryOwner && ResolveExternalPresentHookOwnerPath(currentEntryOwner, ownerPath,
                                                                             sizeof(ownerPath));
                HookLogImportant(
                    "DetourPresent: foreign re-hook took the Present entry from CE #%d (entry=%p newTarget=%p "
                    "owner=%s) - CE remains reachable through that tool's saved chain, but an overlay below it "
                    "may have been dropped",
                    n, (void*)dxgi_shared_s_originalVtable8Present, currentEntryOwner,
                    resolvedOwner ? ownerPath : "<unresolved thunk>");
            }
        }
    }

    EnterStage(CostStage::kEntryApi);
    const APIType api = DetectAPIType(pSwapChain);
    EnterStage(CostStage::kEntryWindow);
    if (api == APIType::D3D12 && ShouldBypassDX12InvisibleWindowPresent(pSwapChain, "DetourPresent")) {
        return CallOriginalPresent(pSwapChain, SyncInterval, Flags);
    }
    EnterStage(CostStage::kKeepAlive);
    BeginPostSLOffKeepAlivePresentScope();
    auto postSLOffKeepAlivePresentScopeGuard = ce::make_scope_guard([]() { EndPostSLOffKeepAlivePresentScope(); });
    if (api == APIType::D3D12) {
        DX12_TryRenderExactPostSLOffKeepAliveBeforePresent(pSwapChain,
                                                           "DXGIShared::DetourPresent pre-routing");
    }

    EnterStage(CostStage::kContext);
    // Capture the caller here, not in a helper. We need the code that called
    // into DetourPresent, not the helper's own return address inside this DLL.
    const void* detourCallerAddress = ResolvePresentDetourCaller(pSwapChain, CE_CAPTURE_RETURN_ADDRESS());
    const DWORD currentThreadId = GetCurrentThreadId();
    const bool steamOverlayLoaded = IsSteamOverlayModule(ce::overlay_compat::GetLoadedThirdPartyOverlayModuleName());

    if (dxgi_shared_s_externalOverlayPresentInvokeDepth > 0) {
        PFN_Present recursiveBypass = EnsurePresentBypassTrampoline();
        if (DXGIShared::ShouldBypassRecursiveExternalOverlayPresent(true, recursiveBypass != nullptr)) {
            static std::atomic<int> s_recursiveExternalOverlayBypassLogCount{0};
            const int bypassNum = s_recursiveExternalOverlayBypassLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (bypassNum <= 10 || (bypassNum % 500) == 0) {
                HookLogImportant(
                    "DetourPresent: Bypassing recursive external-overlay Present #%d while guarded Steam hook is "
                    "active (depth=%d bypass=%p tid=0x%04lX)",
                    bypassNum, dxgi_shared_s_externalOverlayPresentInvokeDepth, (void*)recursiveBypass, currentThreadId);
            }
            return ForwardPresentThrough(recursiveBypass, pSwapChain, SyncInterval, Flags);
        }
    }
    // Log Steam overlay state once for diagnostics.
    static std::atomic<uint32_t> s_steamStateLogCount{0};
    if (s_steamStateLogCount.fetch_add(1, std::memory_order_relaxed) == 0) {
        const char* overlayModuleName = ce::overlay_compat::GetLoadedThirdPartyOverlayModuleName();
        HookLogImportant(
            "DetourPresent: Steam overlay state: steamLoaded=%d overlayModule=%s g_externalOverlayHook=%p "
            "oPresentTrampoline=%p oPresentBypass=%p slLoaded=%d streamlineFGRunning=%d",
            steamOverlayLoaded ? 1 : 0, overlayModuleName ? overlayModuleName : "none",
            (void*)dxgi_shared_g_externalOverlayPresentHook, (void*)dxgi_shared_oPresentTrampoline, (void*)dxgi_shared_oPresentBypass,
            IsSLInterposerLoaded() ? 1 : 0, g_StreamlineFGRunning.load(std::memory_order_acquire) ? 1 : 0);
    }
    if (ce::present_originator::WrapperOwnedPresentNeedsNoRouting(
            inWrapperPresent || wrappedSwapchain, ce::present_originator::PresentRuntimeModules().OnlyApplicationCanOriginate(),
            ce::overlay_compat::IsThirdPartyOverlayLoaded())) {
        NotePresentOrigin(pSwapChain, false,
                          IsPresentInterceptedBelowForeignChain() ? ResolvePresentOriginatorBelowForeignChain()
                                                                  : ClassifyPresentCaller(detourCallerAddress).origin);
        D3D11PrerenderPresentScope prerenderScope;
        EnterStage(CostStage::kStartupRouting);
        return ExecuteWrapperOwnedPresent(pSwapChain, SyncInterval, Flags, api, wrappedSwapchain, inWrapperPresent);
    }
    const bool presentBypassAvailable = EnsurePresentBypassTrampoline() != nullptr;
    PresentCallContext ctx = CapturePresentCallContext(pSwapChain, detourCallerAddress, api,
                                                            presentBypassAvailable, wrappedSwapchain);
    const bool runtimeOwnedOutput = api == APIType::D3D12 && IsRuntimeOwnedOutputPresent(pSwapChain);
    stageCost.SetRole(ce::present_stage_cost::ClassifyThreadRole(
        DX12_GetGamePresentThreadId(), ctx.currentThreadId,
        ctx.callerFromFFXFrameGenerationModule || ctx.callerFromStreamlineModule || ctx.streamlineFGRunning ||
            ctx.runtimeOwnedSwapchainActive || runtimeOwnedOutput ||
            (api == APIType::D3D12 && HookHasRuntimeOwnedNativeFGPresentPath())));
    // A swapchain XeFG created and presents: its own route, whatever this Present's stack shows (creator
    // attribution, fg_presenter.h). No Streamline or FFX routing applies to it.
    if (runtimeOwnedOutput) {
        return ExecuteRuntimeOwnedOutputPresent(pSwapChain, SyncInterval, Flags, nullptr, false);
    }
    if (ctx.ffxStartupBypass) {
        g_FGCompat.SetFSRFGSupportPresent(true);
        PFN_Present presentBypass = EnsurePresentBypassTrampoline();
        if (presentBypass) {
            static std::atomic<int> s_ffxStartupBypassLogCount{0};
            int bypassNum = s_ffxStartupBypassLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (bypassNum <= 10 || (bypassNum % 200) == 0) {
                HookLogImportant(
                    "DetourPresent: Treating FFX-originated Present as startup handoff bypass #%d (bypass=%p, "
                    "tid=0x%04lX)",
                    bypassNum, (void*)presentBypass, GetCurrentThreadId());
            }
            ForwardedPresentRecord record(true, "FFX startup-handoff Present");
            const HRESULT hr =
                record.Forward([&] { return ForwardPresentThrough(presentBypass, pSwapChain, SyncInterval, Flags); });
            return ReportForwardedPresentResult(pSwapChain, SyncInterval, Flags, api, hr, "Present");
        }
    }
    // Before the routing that applies the CPU prerender limit: every route below returns through it
    // after its forwarded Present.
    D3D11PrerenderPresentScope prerenderScope;
    EnterStage(CostStage::kStartupRouting);
    bool earlyReturn = false;
    const HRESULT routingResult = ExecuteStartupRouting(pSwapChain, SyncInterval, Flags, ctx, &earlyReturn);
    if (earlyReturn) {
        EnterStage(CostStage::kPostPresent);
        return routingResult;
    }
    EnterStage(CostStage::kCorePolicy);
    return ExecutePresentCore(pSwapChain, SyncInterval, Flags, ctx);
}
}

#include "ddraw_hook_internal.h"

#include "ddraw_pre_third_party_capture.h"

#include "common/logging/log_meter.h"

namespace ce::ddraw_pre_third_party {

namespace {

// Default configuration: no exclusion, so every interrupt point below returns
// after one relaxed load and the status-quo ordering is untouched.
std::atomic<bool> g_anyExclusionConfigured{false};
std::atomic<bool> g_videoDemanded{false};
std::atomic<bool> g_screenshotDemanded{false};
std::atomic<bool> g_captureIncludeOwnOverlay{true};
std::atomic<bool> g_screenshotIncludeOwnOverlay{true};

// Per-thread for the same reason the D3D9 state is: two devices may present from
// different threads.
tpc::FrameCaptureState& MutableFrameState() {
    static thread_local tpc::FrameCaptureState state;
    return state;
}

// Whether anything third-party had the chance to draw into this frame before the
// presentation that is about to read it. The legacy EndScene interruption is the
// only place a co-resident overlay can have drawn (directly, or through the entry
// CE forwards to), so its answer is the presentation site's evidence that a
// consumer including CE's own overlay may still be given one
// (ddraw_pre_third_party_capture_policy.h SelectCapturePhase). Reset with the
// rest of the frame markers.
thread_local bool g_thirdPartyMayHaveDrawn = false;
// Whether anything looked at all: a title that presents without a legacy D3D
// EndScene (pure 2D blits, D3D6) never proves its frames clean, so it keeps the
// conservative read phase it had before this evidence existed.
thread_local bool g_frameOverlayEvidenceKnown = false;

tpc::CaptureExclusionDemand CurrentDemand() {
    tpc::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = g_videoDemanded.load(std::memory_order_relaxed);
    demand.screenshotNeedsPreThirdPartyCapture = g_screenshotDemanded.load(std::memory_order_relaxed);
    return demand;
}

bool IsReadable(const void* address, size_t size) {
    if (!address || size == 0)
        return false;
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info))
        return false;
    if (info.State != MEM_COMMIT)
        return false;
    if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
        return false;
    const auto start = reinterpret_cast<uintptr_t>(address);
    const auto regionEnd = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    return start + size <= regionEnd;
}

// Who owns the code CE's EndScene detour forwards to, when that entry now starts
// with a jump. The jump target - not the entry itself - names the module that
// draws below CE in this frame.
const void* ForeignEndSceneDrawer(const void* originalEndScene) {
    if (!originalEndScene)
        return nullptr;
    uint8_t bytes[8] = {};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), originalEndScene, bytes, sizeof(bytes), &read) || read < 5u) {
        return nullptr;
    }
    if (!HasInlineJump(bytes, static_cast<size_t>(read)))
        return nullptr;
    uintptr_t target = ResolveInlineJumpTarget(bytes, static_cast<size_t>(read), originalEndScene);
    if (target == 0 && bytes[0] == 0xFF) {
        // FF 25 disp32: the indirect slot, RIP-relative on x64 and absolute on
        // x86 (ddraw_pre_third_party_capture_policy.h). The displacement bytes
        // and the slot itself are both validated as readable first: an entry
        // patched by something that is being unloaded must answer "unknown",
        // not fault.
        const uintptr_t slot = ResolveIndirectSlotAddress(bytes, static_cast<size_t>(read), originalEndScene);
        const auto slotPointer = reinterpret_cast<const void*>(slot);
        if (slot != 0 && IsReadable(slotPointer, sizeof(void*))) {
            void* indirect = nullptr;
            memcpy(static_cast<void*>(&indirect), slotPointer, sizeof(indirect));
            target = reinterpret_cast<uintptr_t>(indirect);
        }
    }
    if (target == 0)
        return nullptr;
    return reinterpret_cast<const void*>(target);
}

}  // namespace

void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording, uint64_t pendingScreenshotRequestId) {
    RefreshDemand(sharedMemory, sharedMemory ? sharedMemory->ReadOverlayConfig() : OverlayConfig{}, isRecording,
                  pendingScreenshotRequestId);
}

void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                   uint64_t pendingScreenshotRequestId) {
    if (!sharedMemory) {
        g_anyExclusionConfigured.store(false, std::memory_order_relaxed);
        g_videoDemanded.store(false, std::memory_order_relaxed);
        g_screenshotDemanded.store(false, std::memory_order_relaxed);
        g_captureIncludeOwnOverlay.store(true, std::memory_order_relaxed);
        g_screenshotIncludeOwnOverlay.store(true, std::memory_order_relaxed);
        return;
    }
    g_captureIncludeOwnOverlay.store(config.captureIncludeOverlay, std::memory_order_relaxed);
    g_screenshotIncludeOwnOverlay.store(config.screenshotIncludeOverlay, std::memory_order_relaxed);
    const tpc::CaptureExclusionDemand demand = tpc::EvaluateDemand(
        isRecording, isRecording, config.captureIncludeThirdPartyOverlays, pendingScreenshotRequestId != 0,
        config.screenshotIncludeThirdPartyOverlays);
    g_videoDemanded.store(demand.videoNeedsPreThirdPartyCapture, std::memory_order_relaxed);
    g_screenshotDemanded.store(demand.screenshotNeedsPreThirdPartyCapture, std::memory_order_relaxed);
    g_anyExclusionConfigured.store(demand.AnyNeeded() || !config.captureIncludeThirdPartyOverlays ||
                                      !config.screenshotIncludeThirdPartyOverlays,
                                  std::memory_order_relaxed);
}

bool VideoCapturedBeforeOverlay() {
    return MutableFrameState().preThirdPartyVideoCaptured;
}

bool ScreenshotCapturedBeforeOverlay(uint64_t requestId) {
    const tpc::FrameCaptureState& state = MutableFrameState();
    return state.preThirdPartyScreenshotCaptured &&
           (requestId == 0 || state.preThirdPartyScreenshotRequestId == requestId);
}

bool ThirdPartyMayHaveDrawnThisFrame() {
    return !g_frameOverlayEvidenceKnown || g_thirdPartyMayHaveDrawn;
}

void BeginFrame() {
    MutableFrameState().Reset();
    g_thirdPartyMayHaveDrawn = false;
    g_frameOverlayEvidenceKnown = false;
}

void AbandonFrame() {
    // A nested presentation - CE's own composite locks and unlocks surfaces
    // through the same hooked methods - runs inside a presentation that still
    // owns this frame, so the markers stay until that one reads them.
    if (ddraw_hook_g_CaptureRecurse != 0)
        return;
    MutableFrameState().Reset();
    g_thirdPartyMayHaveDrawn = false;
    g_frameOverlayEvidenceKnown = false;
}

void HandleLegacyEndScene(void* device, const void* originalEndScene, const void* callerAddress, const char* api,
                          EndScenePoint point, bool ownOverlayDrawn) {
    if (!device || HookIsShuttingDown())
        return;

    const bool afterOwnOverlay = point == EndScenePoint::AfterOwnOverlay;
    // The presentation site refreshes the cache where OverlayConfig is read
    // anyway (ddraw_hook_capture.cpp), so the default configuration costs one
    // relaxed load here instead of a configuration read on every EndScene. Once
    // an exclusion is configured the cache is kept current: the screenshot
    // demand follows the pending request id, which can arrive between two
    // presentations.
    if (!g_anyExclusionConfigured.load(std::memory_order_relaxed))
        return;

    SharedMemoryLayout* shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const bool isRecording = g_IPC && g_IPC->IsRecording();
    const uint64_t requestId = GetPendingScreenshotRequestId(shm);
    RefreshDemand(shm, isRecording, requestId);
    if (!g_anyExclusionConfigured.load(std::memory_order_relaxed))
        return;
    // A consumer that still has a copy to take in this frame is the only reason
    // to look further; the classification below walks module ranges.
    if (!CurrentDemand().AnyNeeded())
        return;

    // Who draws below CE in this frame: either the entry CE forwards to already
    // belongs to an overlay module (it hooked EndScene before CE), or its bytes
    // now jump into one. Either way that module's draw lands in this render
    // target after CE's own - and the frame therefore carries third-party pixels
    // by the time the presentation reads it, whichever read point serves them.
    // This is recorded before the point selection below, because a point that
    // does not apply does not make the frame clean.
    const void* foreignDrawer = ForeignEndSceneDrawer(originalEndScene);
    const bool foreignDrawsBelow = ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(
        foreignDrawer ? foreignDrawer : originalEndScene);
    const bool callerIsOverlay =
        callerAddress && ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(callerAddress);
    g_frameOverlayEvidenceKnown = true;
    if (foreignDrawsBelow || callerIsOverlay)
        g_thirdPartyMayHaveDrawn = true;

    // The read point after CE's own overlay only exists once that overlay drew:
    // otherwise the presentation site's reversible CPU composite still has to put
    // the overlay back before an overlay-including consumer reads the frame.
    if (!EndScenePointApplies(afterOwnOverlay, ownOverlayDrawn))
        return;

    const bool beforeOwnOverlay = !afterOwnOverlay;
    const tpc::CaptureExclusionDemand selected =
        SelectEndSceneDemand(CurrentDemand(), g_captureIncludeOwnOverlay.load(std::memory_order_relaxed),
                             g_screenshotIncludeOwnOverlay.load(std::memory_order_relaxed), beforeOwnOverlay);
    if (!selected.AnyNeeded())
        return;

    tpc::FrameCaptureState& state = MutableFrameState();
    const tpc::PreOverlayTriggerPlan plan = PlanEndSceneInterruption(
        selected, state, requestId, foreignDrawsBelow, callerIsOverlay, HookIsShuttingDown());
    if (!plan.AnyWork())
        return;

    using GetRenderTarget7_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice7*, IDirectDrawSurface7**);
    void** deviceVTable = *reinterpret_cast<void***>(device);
    auto getRenderTarget =
        deviceVTable ? reinterpret_cast<GetRenderTarget7_t>(deviceVTable[D3D7_VTABLE_GETRENDERTARGET]) : nullptr;
    if (!getRenderTarget)
        return;
    IDirectDrawSurface7* renderTarget = nullptr;
    if (FAILED(getRenderTarget(static_cast<IDirect3DDevice7*>(device), &renderTarget)) || !renderTarget)
        return;

    uint32_t width = 0;
    uint32_t height = 0;
    const bool haveGeometry = GetSurfaceSize(renderTarget, width, height) && width > 0 && height > 0;
    // Native sidecar pixels live in the render target itself; CE's own backdrop
    // is not saved for them, so a frame that may still carry them is not clean.
    size_t repairCount = 0;
    const ce::ddraw_native_overlay::State ownPixels =
        QueryNativeLegacyD3DOverlay(renderTarget, nullptr, 0, repairCount);
    const bool ownPixelsMayRemain = ownPixels != ce::ddraw_native_overlay::State::Absent;

    const void* surfaceForLog = renderTarget;
    bool videoCopied = false;
    bool screenshotCopied = false;
    if (!ownPixelsMayRemain) {
        // The capture locks and unlocks the render target, which in a fullscreen
        // chain is the primary surface. Nested Unlocks would otherwise present,
        // composite and capture again - the composite guards itself the same way.
        ddraw_hook_g_CaptureRecurse++;
        if (!ddraw_hook_g_DDrawCapture.initialized && haveGeometry) {
            ddraw_hook_g_DDrawCapture.EnsureCaptureResources(renderTarget, ResolveDirectDrawTargetWindow(), width,
                                                             height);
        }
        if (ddraw_hook_g_DDrawCapture.initialized) {
            // CE's own device calls must not travel through the forced-filtering
            // interception, exactly as for the native overlay draw.
            LegacyD3DInternalScope internalScope;
            if (plan.triggerVideoCapture) {
                videoCopied = ddraw_hook_g_DDrawCapture.CaptureFrameFromSurface(renderTarget);
                if (videoCopied)
                    tpc::NotePreThirdPartyVideoCaptured(state);
            }
            if (plan.triggerScreenshot && haveGeometry) {
                // The pixels this point serves carry CE's own overlay exactly when
                // it drew (the after-overlay point is skipped otherwise), so they
                // are the ones an overlay-including consumer asked for.
                screenshotCopied = ddraw_hook_g_DDrawCapture.CaptureScreenshotFromSurface(
                    renderTarget, shm, requestId, width, height, afterOwnOverlay);
                if (screenshotCopied)
                    tpc::NotePreThirdPartyScreenshotCaptured(state, requestId);
            }
        }
        ddraw_hook_g_CaptureRecurse--;
    }
    renderTarget->Release();

    if (!videoCopied && !screenshotCopied) {
        static ce::log_meter::ChangeGate gate;
        const auto verdict = gate.Observe(
            ce::log_meter::FieldKey(ownPixelsMayRemain, requestId != 0));
        if (verdict) {
            HookLogImportant(
                "DDraw: Legacy %s EndScene exclusion could not take a clean copy (surface=%p ownPixelsMayRemain=%d "
                "screenshotPending=%d)%s",
                api ? api : "D3D", surfaceForLog, ownPixelsMayRemain ? 1 : 0, requestId != 0 ? 1 : 0,
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return;
    }

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(
        ce::log_meter::FieldKey(videoCopied, screenshotCopied, beforeOwnOverlay, foreignDrawsBelow, callerIsOverlay));
    if (verdict) {
        HookLogImportant(
            "DDraw: Legacy %s EndScene copied the clean frame before a third-party overlay drew (surface=%p "
            "video=%d screenshot=%d ownOverlayDrawn=%d foreignPatch=%d overlayCaller=%d)%s",
            api ? api : "D3D", surfaceForLog, videoCopied ? 1 : 0, screenshotCopied ? 1 : 0,
            beforeOwnOverlay ? 0 : 1, foreignDrawsBelow ? 1 : 0, callerIsOverlay ? 1 : 0,
            ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

}  // namespace ce::ddraw_pre_third_party

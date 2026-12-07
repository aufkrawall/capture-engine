#include "dx8_hook_internal.h"

#include "common/logging/log_meter.h"
#include "hook/overlay/overlay_compat.h"
#include "hook/present/present_reentry_guard.h"

namespace ce::dx8_pre_third_party {

namespace {

std::atomic<bool> g_captureIncludeThirdParty{true};
std::atomic<bool> g_videoDemanded{false};

// Per-thread for the same reason the D3D9 state is: two devices may present from
// different threads.
ce::third_party_capture::FrameCaptureState& MutableFrameState() {
    static thread_local ce::third_party_capture::FrameCaptureState state;
    return state;
}

// The forwarded Present is in flight on this thread (ForwardedPresentGuard).
thread_local bool g_insideForwardedPresent = false;

// The thread whose frame holds the clean copy for CE's overlay pass (HoldForCeOverlayAtBeginScene), 0 for none, and
// whether that pass drew onto it. The overlay's BeginScene, CE's overlay and the Present run on that thread in that
// order. Kept out of thread_local storage: the hook's per-thread TLS template has a hard budget
// (tools/verify_pe_hardening.py), and a thread id is never 0.
std::atomic<DWORD> g_heldThread{0};
std::atomic<bool> g_heldCopyMirrored{false};

bool HeldOnThisThread() {
    return g_heldThread.load(std::memory_order_relaxed) == GetCurrentThreadId();
}

// The BeginScene hook is attempted at most once a second and 32 times in total,
// from whichever thread presents first. Two devices (or two windows) can present
// concurrently, so the attempt budget and its timestamp are atomic: a plain pair
// let both threads read the same count and attempt past the budget.
std::atomic<uint32_t> g_beginSceneHookAttempts{0};
std::atomic<int64_t> g_beginSceneHookLastAttemptMs{0};

int64_t NowMs() {
    return static_cast<int64_t>(GetTickCount64());
}

// The slot is read before VTableHook patches it, so a dispatch table that a
// runtime handed out page-guarded still yields a clean "not hooked" answer.
bool IsSlotReadable(const void* address) {
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info))
        return false;
    if (info.State != MEM_COMMIT)
        return false;
    return (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
}

}  // namespace

void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording) {
    if (!sharedMemory) {
        g_captureIncludeThirdParty.store(true, std::memory_order_relaxed);
        g_videoDemanded.store(false, std::memory_order_relaxed);
        return;
    }
    const OverlayConfig config = sharedMemory->ReadOverlayConfig();
    const bool captureIncludeThirdParty = config.captureIncludeThirdPartyOverlays;
    g_captureIncludeThirdParty.store(captureIncludeThirdParty, std::memory_order_relaxed);
    const ce::third_party_capture::CaptureExclusionDemand demand = ce::third_party_capture::EvaluateDemand(
        isRecording, isRecording, captureIncludeThirdParty, false, true);
    g_videoDemanded.store(demand.videoNeedsPreThirdPartyCapture, std::memory_order_relaxed);
}

bool CaptureExcludesThirdPartyOverlays() {
    return !g_captureIncludeThirdParty.load(std::memory_order_relaxed);
}

bool VideoCapturedBeforeOverlay() {
    return ce::dx8_pre_third_party::CapturedBeforeOverlayInFrame(MutableFrameState());
}

bool VideoHeldForCeOverlay() {
    return HeldOnThisThread();
}

void NoteHeldCopyRead() {
    static ce::log_meter::ChangeGate gate;
    const bool mirrored = g_heldCopyMirrored.load(std::memory_order_relaxed);
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(mirrored));
    if (verdict) {
        HookLogImportant("DX8: Held clean back buffer recorded %s%s",
                         mirrored ? "with CE's overlay drawn onto it"
                                            : "without CE's overlay (switched off, or its pass did not draw this frame)",
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void EndFrame() {
    MutableFrameState().Reset();
    DWORD self = GetCurrentThreadId();
    if (g_heldThread.compare_exchange_strong(self, 0, std::memory_order_relaxed))
        g_heldCopyMirrored.store(false, std::memory_order_relaxed);
}

CeOverlayMirrorScope::CeOverlayMirrorScope() {
    if (!HeldOnThisThread())
        return;
    // The capture lock keeps the held surface alive for the pass; a busy lock leaves this frame without CE's overlay
    // rather than waiting on the render thread.
    if (!dx8_hook_g_DX8Capture.captureMutex.try_lock())
        return;
    IDirect3DSurface8* held = dx8_hook_g_DX8Capture.d3d8HeldSurface;
    if (!held) {
        dx8_hook_g_DX8Capture.captureMutex.unlock();
        return;
    }
    CustomOverlay::MirrorTargets targets;
    targets.AddHandle(held);
    g_OverlayAdapter.SetMirrorRenderTargets(targets);
    active_ = true;
}

CeOverlayMirrorScope::~CeOverlayMirrorScope() {
    if (!active_)
        return;
    g_OverlayAdapter.SetMirrorRenderTargets({});
    g_heldCopyMirrored.store(true, std::memory_order_relaxed);
    dx8_hook_g_DX8Capture.captureMutex.unlock();
}

ForwardedPresentGuard::ForwardedPresentGuard() {
    g_insideForwardedPresent = true;
}

ForwardedPresentGuard::~ForwardedPresentGuard() {
    g_insideForwardedPresent = false;
}

void ArmBeginSceneHook(IDirect3DDevice8* device) {
    if (!device || dx8_hook_oD3D8BeginScene || !CaptureExcludesThirdPartyOverlays())
        return;
    const int64_t now = NowMs();
    if (g_beginSceneHookAttempts.load(std::memory_order_relaxed) > 0 &&
        now - g_beginSceneHookLastAttemptMs.load(std::memory_order_relaxed) < 1000)
        return;
    g_beginSceneHookLastAttemptMs.store(now, std::memory_order_relaxed);
    // The fetch is the budget: two threads presenting at once both get their own
    // attempt out of it instead of both reading the same count.
    if (g_beginSceneHookAttempts.fetch_add(1, std::memory_order_relaxed) + 1 > 32)
        return;

    void** vtable = *reinterpret_cast<void***>(device);
    if (!vtable || !IsSlotReadable(static_cast<const void*>(&vtable[kBeginSceneVTableSlot])))
        return;
    void* previous = vtable[kBeginSceneVTableSlot];
    const VTableHook::Status status =
        VTableHook::Create(reinterpret_cast<void*>(&vtable[kBeginSceneVTableSlot]),
                           reinterpret_cast<void*>(&DetourD3D8BeginScene),
                           reinterpret_cast<void**>(&dx8_hook_oD3D8BeginScene));
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(static_cast<int>(status), previous));
    if (verdict) {
        HookLogImportant("DX8: BeginScene hook for third-party overlay exclusion status=%d target=%p original=%p%s",
                         static_cast<int>(status), previous,
                         reinterpret_cast<void*>(dx8_hook_oD3D8BeginScene),
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void HandleBeginScene(IDirect3DDevice8* device, const void* callerAddress) {
    if (!device || HookIsShuttingDown() || !g_videoDemanded.load(std::memory_order_relaxed))
        return;

    ce::third_party_capture::FrameCaptureState& state = MutableFrameState();
    ce::third_party_capture::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = true;
    if (!ce::dx8_pre_third_party::BeginSceneMayCopy(demand, state, g_insideForwardedPresent, true, false))
        return;
    char overlayPath[MAX_PATH] = {};
    if (!ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(callerAddress, overlayPath,
                                                                         sizeof(overlayPath))) {
        return;
    }
    if (!dx8_hook_g_DX8Capture.initialized)
        return;

    // CE's own overlay is drawn at CE's Present, after this scene: a recording that includes it holds the clean
    // back buffer for that pass and publishes it at the Present.
    SharedMemoryLayout* sharedMemory = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const bool holdWanted =
        sharedMemory && ce::dx8_pre_third_party::HoldForCeOverlayAtBeginScene(
                            sharedMemory->overlayConfig.showOverlay, sharedMemory->overlayConfig.captureIncludeOverlay);
    const bool held = holdWanted && dx8_hook_g_DX8Capture.HoldBackBuffer(device);

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(overlayPath[0], holdWanted, held));
    if (verdict) {
        HookLogImportant(
            "DX8: Third-party overlay began its scene above CE (%s); %s (ceOverlayWanted=%d held=%d)%s",
            overlayPath[0] ? overlayPath : "unknown",
            held ? "holding the clean back buffer for CE's overlay" : "copying the clean back buffer first",
            holdWanted ? 1 : 0, held ? 1 : 0, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    if (held) {
        g_heldCopyMirrored.store(false, std::memory_order_relaxed);
        g_heldThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    } else {
        // Back buffer, before the overlay draws into it.
        dx8_hook_g_DX8Capture.CaptureFrame(device, false);
    }
    ce::third_party_capture::NotePreThirdPartyVideoCaptured(state);
}

}  // namespace ce::dx8_pre_third_party

HRESULT STDMETHODCALLTYPE DetourD3D8BeginScene(IDirect3DDevice8* device) {
    if (!dx8_hook_oD3D8BeginScene)
        return D3DERR_INVALIDCALL;
    if (HookIsShuttingDown())
        return dx8_hook_oD3D8BeginScene(device);
    ce::dx8_pre_third_party::HandleBeginScene(device, CE_PRESENT_RETURN_ADDRESS());
    return dx8_hook_oD3D8BeginScene(device);
}

#include "dx9_pre_third_party_capture.h"

#include "dx9_hook_internal.h"

#include "common/logging/log_meter.h"
#include "hook/overlay/overlay_compat.h"

namespace ce::dx9_pre_third_party {

namespace {

// Configuration and demand as read by RefreshDemand. Every intercept point
// checks these relaxed atomics first, so the default configuration never touches
// shared memory on a draw path.
std::atomic<bool> g_captureIncludeThirdParty{true};
std::atomic<bool> g_screenshotIncludeThirdParty{true};
std::atomic<bool> g_videoDemanded{false};
std::atomic<bool> g_screenshotDemanded{false};

// Per-frame state, shared instead of thread_local: OnHostDisconnect runs on
// HookThread and has to invalidate the render thread's frame too, which a
// thread_local copy would leave behind for the next host generation. Readers take
// a copy, so no state is mutated while a lock is held across GPU work.
std::mutex g_frameStateMutex;
ce::third_party_capture::FrameCaptureState g_frameState;
// Bumped by every reset. A mutation computed from an older generation is dropped,
// so a frame OnHostDisconnect invalidated stays invalidated even when the render
// thread was in the middle of it.
uint32_t g_frameStateGeneration = 0;

struct FrameStateView {
    ce::third_party_capture::FrameCaptureState state;
    uint32_t generation = 0;
};

FrameStateView ReadFrameState() {
    std::lock_guard<std::mutex> lock(g_frameStateMutex);
    FrameStateView view;
    view.state = g_frameState;
    view.generation = g_frameStateGeneration;
    return view;
}

template <typename Note>
void UpdateFrameState(uint32_t generation, Note note) {
    std::lock_guard<std::mutex> lock(g_frameStateMutex);
    if (generation != g_frameStateGeneration) {
        return;
    }
    note(g_frameState);
}

// Reusable GPU render target holding the back buffer as it looked before a
// third-party overlay below CE's EndScene slot drew into it. Default pool, so
// every release path has to run before the application's Reset.
//
// The pointer, its geometry, its device and the creation-failure latch are shared
// between the presenting thread and HookThread/exit paths (OnHostDisconnect,
// OnShutdown), so a mutex guards them. No Direct3D release ever runs while that
// lock is held: a release can run the driver's destruction path and must not run
// while another thread waits for this state.
std::mutex g_snapshotMutex;
IDirect3DSurface9* g_snapshotSurface = nullptr;
IDirect3DDevice9* g_snapshotDevice = nullptr;
uint32_t g_snapshotWidth = 0;
uint32_t g_snapshotHeight = 0;
D3DFORMAT g_snapshotFormat = D3DFMT_UNKNOWN;
// Whether the snapshot already holds CE's own overlay, which is what a consumer
// with captureIncludeOverlay/screenshotIncludeOverlay set needs.
bool g_snapshotRetainsCeOverlay = false;
// Held at a third-party overlay's BeginScene for CE's overlay pass to draw onto (PlanBeginSceneHold); cleared once
// it did, which sets g_snapshotRetainsCeOverlay.
bool g_snapshotAwaitsCeOverlay = false;
// Creation failed for this device; do not retry on every frame.
ce::dx9_pre_third_party::SnapshotCreationFailureLatch g_snapshotCreationFailure;
// Only one surface exists, and it belongs to the device that created it. A second
// device has to present a streak of its own frames before it takes the surface
// over, so an application alternating between two devices does not destroy and
// recreate a default-pool render target on every Present.
IDirect3DDevice9* g_snapshotContender = nullptr;
uint32_t g_snapshotContenderStreak = 0;
// Written by HookThread too (ResetFrameState), so this is an atomic. It is a
// frame-level fact, not part of the surface's own state.
std::atomic<bool> g_snapshotValidForFrame{false};
// Set on HookThread (OnHostDisconnect); the game's thread performs the release.
std::atomic<bool> g_snapshotReleaseRequested{false};
uint32_t g_beginSceneHookAttempts = 0;
int64_t g_beginSceneHookLastAttemptMs = 0;

int64_t NowMs() {
    return static_cast<int64_t>(GetTickCount64());
}

bool ExclusionConfigured() {
    return !g_captureIncludeThirdParty.load(std::memory_order_relaxed) ||
           !g_screenshotIncludeThirdParty.load(std::memory_order_relaxed);
}

bool CaptureIncludeThirdParty() {
    return g_captureIncludeThirdParty.load(std::memory_order_relaxed);
}

bool ScreenshotIncludeThirdParty() {
    return g_screenshotIncludeThirdParty.load(std::memory_order_relaxed);
}

void PublishDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& overlayConfig, bool isRecording,
                   bool screenshotRequested) {
    if (!sharedMemory) {
        g_captureIncludeThirdParty.store(true, std::memory_order_relaxed);
        g_screenshotIncludeThirdParty.store(true, std::memory_order_relaxed);
        g_videoDemanded.store(false, std::memory_order_relaxed);
        g_screenshotDemanded.store(false, std::memory_order_relaxed);
        return;
    }
    const bool captureIncludeThirdParty = overlayConfig.captureIncludeThirdPartyOverlays;
    const bool screenshotIncludeThirdParty = overlayConfig.screenshotIncludeThirdPartyOverlays;
    g_captureIncludeThirdParty.store(captureIncludeThirdParty, std::memory_order_relaxed);
    g_screenshotIncludeThirdParty.store(screenshotIncludeThirdParty, std::memory_order_relaxed);
    const ce::third_party_capture::CaptureExclusionDemand demand = ce::third_party_capture::EvaluateDemand(
        isRecording, isRecording, captureIncludeThirdParty, screenshotRequested, screenshotIncludeThirdParty);
    g_videoDemanded.store(demand.videoNeedsPreThirdPartyCapture, std::memory_order_relaxed);
    g_screenshotDemanded.store(demand.screenshotNeedsPreThirdPartyCapture, std::memory_order_relaxed);
}

// The frame's EndScene was patched directly rather than reached through a vtable
// slot CE owns: proof that something draws below CE's slot.
bool OriginalEndSceneHasExternalInlineHook() {
    const auto* code = reinterpret_cast<const uint8_t*>(dx9_hook_oEndScene);
    if (!code || !IsMemoryReadable(code, 2))
        return false;
    return IsExternalInlineJump(code[0], code[1]);
}

bool RenderTargetIsBackBuffer(IDirect3DDevice9* device, IDirect3DSurface9* renderTarget) {
    if (!device || !renderTarget)
        return false;
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        return false;
    const bool sameSurface = backBuffer == renderTarget;
    backBuffer->Release();
    return sameSurface;
}

// A reference to the snapshot surface as one frame's copy or read needs it. The
// lock hands it over and the caller owns the single reference; releasing it
// happens outside the lock.
struct SnapshotLease {
    IDirect3DSurface9* surface = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool retainsCeOverlay = false;
    bool awaitsCeOverlay = false;
};

// An AddRef is a refcount increment, not a driver call, so it may run under the
// lock - which is the only way to obtain a reference a concurrent release cannot
// invalidate.
SnapshotLease LeaseSnapshot(IDirect3DDevice9* device) {
    SnapshotLease lease{};
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    if (!g_snapshotSurface || g_snapshotDevice != device)
        return lease;
    lease.surface = g_snapshotSurface;
    lease.width = g_snapshotWidth;
    lease.height = g_snapshotHeight;
    lease.retainsCeOverlay = g_snapshotRetainsCeOverlay;
    lease.awaitsCeOverlay = g_snapshotAwaitsCeOverlay;
    lease.surface->AddRef();
    return lease;
}

bool EnsureSnapshotSurface(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer) {
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; GetDesc fills it
    D3DSURFACE_DESC desc = {};
    if (FAILED(backBuffer->GetDesc(&desc)) || !IsSnapshotGeometrySupported(desc.Width, desc.Height))
        return false;

    // Ownership, geometry and the failure latch are decided under the lock; the
    // release and the create below are Direct3D calls and stay outside it.
    bool reuse = false;
    bool creationBlocked = false;
    {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        if (g_snapshotSurface && g_snapshotDevice == device) {
            // The owner presenting again proves it is the primary device: a
            // takeover another device was building up starts over.
            g_snapshotContender = nullptr;
            g_snapshotContenderStreak = 0;
            reuse = g_snapshotWidth == desc.Width && g_snapshotHeight == desc.Height &&
                    g_snapshotFormat == desc.Format;
        } else if (g_snapshotSurface) {
            // A surface belongs to the device that created it, and an application
            // may present from two devices in turn. Destroying and recreating a
            // default-pool render target on every alternation would cost a create
            // plus a driver sync per Present, so the contender only takes over
            // after kSnapshotTakeoverStreak frames of its own. Everything else
            // reads the live back buffer, which never loses a frame - it only
            // keeps this device's third-party overlay in the image.
            if (g_snapshotContender == device) {
                ++g_snapshotContenderStreak;
            } else {
                g_snapshotContender = device;
                g_snapshotContenderStreak = 1;
            }
            if (g_snapshotContenderStreak < ce::dx9_pre_third_party::kSnapshotTakeoverStreak) {
                return false;
            }
        }
        // Read the latch before releasing: the release is what used to forget it,
        // so a device whose create failed retried on every single frame.
        creationBlocked = g_snapshotCreationFailure.Blocks(device);
    }
    if (reuse) {
        return true;
    }

    // A default-pool render target left over from another device or geometry
    // would keep the application's Reset from succeeding, so it goes first. This
    // release keeps the failure latch on purpose; only a Reset or a new host
    // generation clears it.
    ReleaseSnapshotSurface(false);
    if (creationBlocked) {
        return false;
    }

    IDirect3DSurface9* created = nullptr;
    const HRESULT hr = device->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE,
                                                 &created, nullptr);
    if (FAILED(hr) || !created) {
        {
            std::lock_guard<std::mutex> lock(g_snapshotMutex);
            g_snapshotCreationFailure.Record(device);
        }
        static ce::log_meter::ChangeGate gate;
        const auto verdict = gate.Observe(ce::log_meter::FieldKey(static_cast<unsigned>(hr), desc.Width, desc.Height));
        if (verdict) {
            HookLogImportant(
                "DX9: Pre-overlay snapshot surface creation failed hr=0x%08X (%ux%u format=%d); third-party "
                "overlays stay in the capture for this device%s",
                static_cast<unsigned>(hr), desc.Width, desc.Height, static_cast<int>(desc.Format),
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return false;
    }

    bool installed = false;
    {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        // A Reset, a retired host generation or another device's create could
        // have run while this one did; the surface then has no consumer.
        if (!g_snapshotSurface) {
            g_snapshotSurface = created;
            g_snapshotDevice = device;
            g_snapshotWidth = desc.Width;
            g_snapshotHeight = desc.Height;
            g_snapshotFormat = desc.Format;
            g_snapshotRetainsCeOverlay = false;
            g_snapshotAwaitsCeOverlay = false;
            g_snapshotContender = nullptr;
            g_snapshotContenderStreak = 0;
            g_snapshotCreationFailure.Clear();
            installed = true;
        }
    }
    if (!installed) {
        created->Release();
        return false;
    }
    HookLogImportant("DX9: Pre-overlay snapshot surface ready (%ux%u format=%d)", desc.Width, desc.Height,
                     static_cast<int>(desc.Format));
    return true;
}

// The image the frame is about to publish, taken before the overlay's EndScene
// hook runs. One GPU copy per frame at most: the first EndScene whose render
// target is the device's own back buffer is the one before Present.
void SnapshotCleanBackBuffer(IDirect3DDevice9* device, bool ceOverlayAlreadyDrawn) {
    if (g_snapshotValidForFrame.load(std::memory_order_relaxed))
        return;
    IDirect3DSurface9* renderTarget = nullptr;
    if (FAILED(device->GetRenderTarget(0, &renderTarget)) || !renderTarget)
        return;
    if (!RenderTargetIsBackBuffer(device, renderTarget)) {
        renderTarget->Release();
        return;
    }
    if (EnsureSnapshotSurface(device, renderTarget)) {
        // The copy runs on a reference the lock handed over, so a concurrent
        // release can neither detach nor destroy the surface under StretchRect.
        SnapshotLease lease = LeaseSnapshot(device);
        if (lease.surface) {
            const HRESULT hr = device->StretchRect(renderTarget, nullptr, lease.surface, nullptr, D3DTEXF_NONE);
            if (SUCCEEDED(hr)) {
                {
                    std::lock_guard<std::mutex> lock(g_snapshotMutex);
                    g_snapshotRetainsCeOverlay = ceOverlayAlreadyDrawn;
                }
                g_snapshotValidForFrame.store(true, std::memory_order_relaxed);
                static ce::log_meter::ChangeGate gate;
                if (gate.Observe(ce::log_meter::FieldKey(lease.width, lease.height,
                                                        static_cast<unsigned>(ceOverlayAlreadyDrawn)))) {
                    HookLogImportant(
                        "DX9: Pre-overlay snapshot taken before forwarding EndScene (%ux%u, ceOverlay=%d)",
                        lease.width, lease.height, ceOverlayAlreadyDrawn ? 1 : 0);
                }
            } else {
                static ce::log_meter::ChangeGate gate;
                const auto verdict = gate.Observe(ce::log_meter::FieldKey(static_cast<unsigned>(hr)));
                if (verdict) {
                    HookLogImportant("DX9: Pre-overlay snapshot StretchRect failed hr=0x%08X%s",
                                     static_cast<unsigned>(hr),
                                     ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
                }
            }
            lease.surface->Release();
        }
    }
    renderTarget->Release();
}

// Topology A with CE's overlay still ahead (PlanBeginSceneHold): the clean back
// buffer goes into the snapshot surface, which CE's overlay pass then draws onto.
bool HoldSnapshotForCeOverlay(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer) {
    if (g_snapshotValidForFrame.load(std::memory_order_relaxed) || !EnsureSnapshotSurface(device, backBuffer))
        return false;
    SnapshotLease lease = LeaseSnapshot(device);
    if (!lease.surface)
        return false;
    const HRESULT hr = device->StretchRect(backBuffer, nullptr, lease.surface, nullptr, D3DTEXF_NONE);
    if (SUCCEEDED(hr)) {
        {
            std::lock_guard<std::mutex> lock(g_snapshotMutex);
            g_snapshotRetainsCeOverlay = false;
            g_snapshotAwaitsCeOverlay = true;
        }
        g_snapshotValidForFrame.store(true, std::memory_order_relaxed);
    }
    lease.surface->Release();
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(static_cast<unsigned>(hr), lease.width, lease.height));
    if (verdict) {
        HookLogImportant("DX9: Clean image held for CE's overlay at the third-party overlay's BeginScene (%ux%u "
                         "hr=0x%08X)%s",
                         lease.width, lease.height, static_cast<unsigned>(hr),
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    return SUCCEEDED(hr);
}

// OnHostDisconnect runs on HookThread; this performs the deferred release on the
// game's thread, which owns the device.
void ApplyPendingHostDisconnectRelease() {
    if (g_snapshotReleaseRequested.exchange(false, std::memory_order_acq_rel)) {
        // A new host generation starts over: its device may succeed where the
        // previous one's create failed.
        ReleaseSnapshotSurface(true);
    }
}

// The back buffer of the device's own swap chain, not whichever render target an
// overlay happens to leave bound: an offscreen render-to-texture bound when an
// overlay calls BeginScene is not the game's frame. Only a device whose back
// buffer the runtime cannot hand out falls back to the bound target.
bool AcquireBackBufferForCapture(IDirect3DDevice9* device, IDirect3DSurface9** out) {
    *out = nullptr;
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, out)) && *out)
        return true;
    *out = nullptr;
    if (FAILED(device->GetRenderTarget(0, out)) || !*out) {
        *out = nullptr;
        return false;
    }
    return true;
}

}  // namespace

void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& overlayConfig, bool isRecording,
                   bool screenshotRequested) {
    PublishDemand(sharedMemory, overlayConfig, isRecording, screenshotRequested);
}

ce::third_party_capture::CaptureExclusionDemand CurrentDemand() {
    ce::third_party_capture::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = g_videoDemanded.load(std::memory_order_relaxed);
    demand.screenshotNeedsPreThirdPartyCapture = g_screenshotDemanded.load(std::memory_order_relaxed);
    return demand;
}

bool DemandActive() {
    return g_videoDemanded.load(std::memory_order_relaxed) || g_screenshotDemanded.load(std::memory_order_relaxed);
}

ce::third_party_capture::FrameCaptureState CurrentFrameState() {
    // Default configuration: no intercept point can have written this frame's
    // state, so its answer is empty and the lock is not worth taking.
    if (!DemandActive())
        return {};
    return ReadFrameState().state;
}

void ResetFrameState() {
    {
        std::lock_guard<std::mutex> lock(g_frameStateMutex);
        g_frameState.Reset();
        ++g_frameStateGeneration;
    }
    // The surface itself stays; only what this frame did with it is forgotten.
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    g_snapshotValidForFrame.store(false, std::memory_order_relaxed);
    g_snapshotRetainsCeOverlay = false;
    g_snapshotAwaitsCeOverlay = false;
}

void ArmBeginSceneHook(IDirect3DDevice9* device) {
    if (!device || !ExclusionConfigured())
        return;
    uintptr_t* vtable = *reinterpret_cast<uintptr_t**>(device);
    if (!IsPlausibleVTablePointer(vtable) || !IsMemoryReadable(&vtable[kBeginSceneVTableSlot], sizeof(uintptr_t)))
        return;

    // The slot, not the saved original, is the proof of life: an overlay or a
    // runtime table rewrite (BeginStateBlock does it every time) can hand the slot
    // back to its own function while CE still holds an original. Same drift check
    // as the EndScene slot at present time.
    if (dx9_hook_oBeginScene &&
        vtable[kBeginSceneVTableSlot] == reinterpret_cast<uintptr_t>(&DetourBeginScene)) {
        return;
    }

    const bool drifted = dx9_hook_oBeginScene != nullptr;
    const int64_t now = NowMs();
    if (now - g_beginSceneHookLastAttemptMs < 1000)
        return;
    g_beginSceneHookLastAttemptMs = now;
    // The rate limit above is what bounds repeated work; the attempt cap only
    // bounds the first arming, so a vtable the runtime keeps rewriting is still
    // repaired once per second instead of being given up on.
    if (!drifted && ++g_beginSceneHookAttempts > 32)
        return;

    void* previous = reinterpret_cast<void*>(vtable[kBeginSceneVTableSlot]);
    const VTableHook::Status status = VTableHook::Create(&vtable[kBeginSceneVTableSlot],
                                                         reinterpret_cast<void*>(&DetourBeginScene),
                                                         reinterpret_cast<void**>(&dx9_hook_oBeginScene));
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(static_cast<int>(status), previous));
    if (verdict) {
        HookLogImportant("DX9: BeginScene hook for third-party overlay exclusion status=%d target=%p drifted=%d "
                         "original=%p%s",
                         static_cast<int>(status), previous, drifted ? 1 : 0,
                         reinterpret_cast<void*>(dx9_hook_oBeginScene),
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void HandleBeginScene(IDirect3DDevice9* device, const void* callerReturnAddress) {
    if (!device || HookIsShuttingDown() || !DemandActive())
        return;
    ApplyPendingHostDisconnectRelease();

    const FrameStateView view = ReadFrameState();
    const ce::third_party_capture::CaptureExclusionDemand demand = CurrentDemand();
    if (!ce::dx9_pre_third_party::ShouldTriggerPreOverlayCapture(demand, view.state, true, dx9_hook_g_InOverlayRender,
                                                                dx9_hook_g_PresentRecurse, false)) {
        return;
    }
    // `callerReturnAddress` is the detour's own read of its caller. Reading it
    // here would classify this helper's return address, which is the detour.
    char overlayPath[MAX_PATH] = {};
    if (!ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(callerReturnAddress, overlayPath,
                                                                         sizeof(overlayPath))) {
        return;
    }

    SharedMemoryLayout* sharedMemory = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    if (!sharedMemory)
        return;
    const uint64_t screenshotRequestId = GetPendingScreenshotRequestId(sharedMemory);
    const ce::third_party_capture::PreOverlayTriggerPlan plan =
        ce::third_party_capture::PlanPreOverlayTrigger(demand, view.state, screenshotRequestId, true,
                                                      dx9_hook_g_InOverlayRender, false);
    if (!plan.AnyWork())
        return;

    IDirect3DSurface9* source = nullptr;
    if (!AcquireBackBufferForCapture(device, &source)) {
        UpdateFrameState(view.generation, [](ce::third_party_capture::FrameCaptureState& state) {
            ce::third_party_capture::NoteThirdPartyOverlayObserved(state);
        });
        return;
    }

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(plan.triggerVideoCapture, plan.triggerScreenshot));
    if (verdict) {
        HookLogImportant(
            "DX9: Third-party overlay began its scene above CE (%s); copying the clean image first "
            "(video=%d screenshot=%d)%s",
            overlayPath[0] ? overlayPath : "unknown", plan.triggerVideoCapture ? 1 : 0,
            plan.triggerScreenshot ? 1 : 0, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }

    // The cadence is decided once per frame, here: a frame it skips is settled, so the Present site neither copies
    // it from the back buffer RTSS's drawing is in by now, nor asks the cadence a second time.
    bool videoDue = false;
    if (plan.triggerVideoCapture && dx9_hook_g_DX9Capture.initialized) {
        videoDue = !ShouldSkipCaptureForTargetCadence(sharedMemory, "DX9");
        if (!videoDue) {
            UpdateFrameState(view.generation, [](ce::third_party_capture::FrameCaptureState& state) {
                ce::third_party_capture::NotePreThirdPartyVideoCaptured(state);
            });
        }
    }
    // CE's own overlay is drawn after this BeginScene unless the frame's EndScene already drew it: a consumer that
    // wants it reads the snapshot CE's overlay pass draws onto, at the Present site.
    const OverlayConfig& frameConfig = sharedMemory->overlayConfig;
    ce::dx9_pre_third_party::BeginSceneHoldInputs holdInputs;
    holdInputs.videoDue = videoDue;
    holdInputs.screenshotDue = plan.triggerScreenshot;
    holdInputs.ceOverlayShown = frameConfig.showOverlay;
    holdInputs.ceOverlayAlreadyDrawn = dx9_hook_g_overlayDrawnBeforePresent;
    holdInputs.videoIncludesCeOverlay = frameConfig.captureIncludeOverlay;
    holdInputs.screenshotIncludesCeOverlay = frameConfig.screenshotIncludeOverlay;
    ce::dx9_pre_third_party::BeginSceneHoldPlan hold = ce::dx9_pre_third_party::PlanBeginSceneHold(holdInputs);
    if (hold.Any() && !HoldSnapshotForCeOverlay(device, source))
        hold = {};

    if (videoDue && !hold.video) {
        const uint32_t droppedBefore = dx9_hook_g_DX9Capture.droppedFrames.load(std::memory_order_relaxed);
        dx9_hook_g_DX9Capture.CaptureFrame(device, source);
        // CaptureFrame drops instead of failing - its capture mutex was busy, the
        // generation was retired, the device stopped cooperating. A dropped copy
        // must not be noted as published, or the Present site skips its own
        // capture and the frame is lost instead of falling back to the live back
        // buffer.
        if (dx9_hook_g_DX9Capture.droppedFrames.load(std::memory_order_relaxed) == droppedBefore) {
            UpdateFrameState(view.generation, [](ce::third_party_capture::FrameCaptureState& state) {
                ce::third_party_capture::NotePreThirdPartyVideoCaptured(state);
            });
        }
    }
    if (plan.triggerScreenshot && !hold.screenshot) {
        // The readback answers the request on both paths: on failure it has
        // already completed it with Failed. Noting it either way is what keeps the
        // Present site from completing the same requestId a second time.
        CaptureScreenshotFromSurface(device, sharedMemory, source, screenshotRequestId);
        UpdateFrameState(view.generation, [screenshotRequestId](ce::third_party_capture::FrameCaptureState& state) {
            ce::third_party_capture::NotePreThirdPartyScreenshotCaptured(state, screenshotRequestId);
        });
    }
    // Whatever happened above, this frame's overlay work has been seen: a second
    // overlay starting a scene in the same frame must not copy again.
    UpdateFrameState(view.generation, [](ce::third_party_capture::FrameCaptureState& state) {
        ce::third_party_capture::NoteThirdPartyOverlayObserved(state);
    });
    source->Release();
}

void HandleEndSceneBeforeForward(IDirect3DDevice9* device, bool ceOverlayAlreadyDrawn,
                                 bool ceOverlayStillPending) {
    if (!device || HookIsShuttingDown() || !DemandActive())
        return;

    const FrameStateView view = ReadFrameState();
    const ce::third_party_capture::CaptureExclusionDemand demand = CurrentDemand();
    SharedMemoryLayout* sharedMemory = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    ce::dx9_pre_third_party::CeOverlaySnapshotOrdering ceOverlay;
    // CE's own overlay is an option of its own: video and screenshot decide
    // separately whether it belongs in their image.
    ceOverlay.videoIncludesCeOverlay = sharedMemory ? sharedMemory->overlayConfig.captureIncludeOverlay : true;
    ceOverlay.screenshotIncludesCeOverlay = sharedMemory ? sharedMemory->overlayConfig.screenshotIncludeOverlay : true;
    ceOverlay.alreadyDrawn = ceOverlayAlreadyDrawn;
    ceOverlay.stillPending = ceOverlayStillPending;
    const ce::dx9_pre_third_party::EndSceneSnapshotPlan plan = PlanEndSceneSnapshot(
        demand, view.state, dx9_hook_g_InOverlayRender, dx9_hook_g_PresentRecurse,
        OriginalEndSceneHasExternalInlineHook(), ce::overlay_compat::IsThirdPartyOverlayLoaded(), false, ceOverlay);
    if (!ce::dx9_pre_third_party::ShouldSampleEndSceneNow(plan, ceOverlayAlreadyDrawn))
        return;
    SnapshotCleanBackBuffer(device, ceOverlayAlreadyDrawn);
}

PresentSiteSource SelectPresentSiteSource(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer,
                                          SharedMemoryLayout* sharedMemory) {
    PresentSiteSource source{};
    if (!device || HookIsShuttingDown())
        return source;
    // A retired host generation is released here, but only while one is actually
    // pending: the default configuration must not pay a fence per Present.
    if (g_snapshotReleaseRequested.load(std::memory_order_relaxed))
        ApplyPendingHostDisconnectRelease();
    // Both options at their default: the frame is read exactly where it always
    // was, whatever a previous configuration left behind.
    if (!sharedMemory || !ExclusionConfigured())
        return source;

    const FrameStateView view = ReadFrameState();
    const ce::third_party_capture::CaptureExclusionDemand demand = CurrentDemand();
    // The lease is the lock's handover of the surface: the consumers below hold
    // references that a release path cannot invalidate while they copy.
    SnapshotLease lease;
    if (g_snapshotValidForFrame.load(std::memory_order_relaxed)) {
        lease = LeaseSnapshot(device);
    }
    const ce::dx9_pre_third_party::PresentSourcePlan plan = ce::dx9_pre_third_party::PlanPresentSource(
        demand, view.state, lease.surface != nullptr, lease.retainsCeOverlay, CaptureIncludeThirdParty(),
        ScreenshotIncludeThirdParty(), sharedMemory->overlayConfig.captureIncludeOverlay,
        sharedMemory->overlayConfig.screenshotIncludeOverlay, lease.awaitsCeOverlay);

    // One reference per consumer: the caller may still be holding the surfaces
    // when a release path runs, and two consumers can be served the same one. The
    // lease's own reference is dropped below, outside every lock.
    if (plan.videoFromSnapshot) {
        source.videoSurface = lease.surface;
        source.videoSurface->AddRef();
        // Its cadence was decided at the overlay's BeginScene.
        source.videoHeldForCeOverlay = lease.awaitsCeOverlay;
    }
    if (plan.screenshotFromSnapshot) {
        source.screenshotSurface = lease.surface;
        source.screenshotSurface->AddRef();
    }
    static ce::log_meter::ChangeGate gate;
    if (gate.Observe(ce::log_meter::FieldKey(plan.videoFromSnapshot, plan.screenshotFromSnapshot))) {
        HookLogImportant("DX9: Capturing this frame from the pre-overlay snapshot (%ux%u, backBuffer=%p, "
                         "video=%d screenshot=%d, ceOverlay=%d)",
                         lease.width, lease.height, backBuffer, plan.videoFromSnapshot ? 1 : 0,
                         plan.screenshotFromSnapshot ? 1 : 0, lease.retainsCeOverlay ? 1 : 0);
    }
    if (lease.surface) {
        lease.surface->Release();
    }
    return source;
}

namespace {

// Shared by the two deferral gates. `video` only selects the option and the
// diagnostic; the decision itself is the policy header's.
bool KeepDeferredToPresentEndScene(bool requested, SharedMemoryLayout* sharedMemory, bool video) {
    if (!requested)
        return false;
    // Default configuration: this consumer's capture includes third-party pixels,
    // so deferring into the nested EndScene is exactly the status quo. No shared
    // state is read to say so.
    const bool includesThirdParty = video ? CaptureIncludeThirdParty() : ScreenshotIncludeThirdParty();
    if (includesThirdParty)
        return true;
    if (!sharedMemory)
        return true;
    // CE's own overlay is drawn in the scene the deferral waits for. While that
    // overlay is still wanted and nothing is there to exclude, deferring is the
    // only way to keep it in the image.
    const bool thirdPartyOverlayPresent =
        ce::overlay_compat::IsThirdPartyOverlayLoaded() || CurrentFrameState().thirdPartyOverlayObserved;
    // CE's own overlay is an option of its own, and the two consumers own one flag
    // each; the same direct read the EndScene intercept uses.
    const OverlayConfig& frameConfig = sharedMemory->overlayConfig;
    const bool includesCeOverlay = video ? frameConfig.captureIncludeOverlay : frameConfig.screenshotIncludeOverlay;
    const ce::dx9_pre_third_party::DeferredCaptureAllowance allowance{includesThirdParty, includesCeOverlay,
                                                                     thirdPartyOverlayPresent};
    bool allowed = false;
    if (video) {
        allowed = ce::dx9_pre_third_party::AllowDeferredCaptureToPresentEndScene(requested, allowance);
    } else {
        allowed = ce::dx9_pre_third_party::AllowDeferredScreenshotToPresentEndScene(requested, allowance);
    }
    if (allowed)
        return true;

    // The eager copy inside CE's Present detour is what excludes the overlay's
    // pixels; where the two options genuinely meet, the exclusion wins and the
    // log says which side of the deferral lost.
    static ce::log_meter::ChangeGate videoGate;
    static ce::log_meter::ChangeGate screenshotGate;
    ce::log_meter::ChangeGate& gate = video ? videoGate : screenshotGate;
    if (gate.Observe(ce::log_meter::FieldKey(thirdPartyOverlayPresent, allowance.captureIncludesCeOverlay))) {
        HookLogImportant(
            "DX9: Third-party overlay exclusion keeps the %s copy in Present instead of the nested EndScene "
            "(thirdPartyOverlay=%d ceOverlayIncluded=%d)",
            video ? "video" : "screenshot", thirdPartyOverlayPresent ? 1 : 0,
            allowance.captureIncludesCeOverlay ? 1 : 0);
    }
    return false;
}

}  // namespace

bool AllowDeferredCaptureToPresentEndScene(bool requested, SharedMemoryLayout* sharedMemory) {
    return KeepDeferredToPresentEndScene(requested, sharedMemory, true);
}

bool AllowDeferredScreenshotToPresentEndScene(bool requested, SharedMemoryLayout* sharedMemory) {
    return KeepDeferredToPresentEndScene(requested, sharedMemory, false);
}

IDirect3DSurface9* AcquireHeldSnapshot(IDirect3DDevice9* device, bool* awaitsCeOverlay) {
    *awaitsCeOverlay = false;
    if (!device || !g_snapshotValidForFrame.load(std::memory_order_relaxed))
        return nullptr;
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    if (!g_snapshotSurface || g_snapshotDevice != device || (!g_snapshotAwaitsCeOverlay && !g_snapshotRetainsCeOverlay))
        return nullptr;
    *awaitsCeOverlay = g_snapshotAwaitsCeOverlay;
    g_snapshotSurface->AddRef();
    return g_snapshotSurface;
}

void NoteCeOverlayMirrored() {
    std::lock_guard<std::mutex> lock(g_snapshotMutex);
    if (!g_snapshotAwaitsCeOverlay)
        return;
    g_snapshotAwaitsCeOverlay = false;
    g_snapshotRetainsCeOverlay = true;
}

void ReleaseSnapshotSurface(bool clearFailureLatch) {
    IDirect3DSurface9* detached = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_snapshotMutex);
        detached = g_snapshotSurface;
        g_snapshotSurface = nullptr;
        g_snapshotDevice = nullptr;
        g_snapshotWidth = 0;
        g_snapshotHeight = 0;
        g_snapshotFormat = D3DFMT_UNKNOWN;
        g_snapshotRetainsCeOverlay = false;
        g_snapshotAwaitsCeOverlay = false;
        g_snapshotContender = nullptr;
        g_snapshotContenderStreak = 0;
        if (clearFailureLatch) {
            g_snapshotCreationFailure.Clear();
        }
    }
    g_snapshotValidForFrame.store(false, std::memory_order_relaxed);
    // Outside the lock: a Release is a Direct3D call and may run the driver's
    // destruction path while a presenting thread waits for the state.
    if (detached) {
        detached->Release();
        HookLog("DX9: Released pre-overlay snapshot surface");
    }
}

void OnDeviceReset() {
    // Ahead of the application's Reset: a surviving default-pool render target
    // makes Reset fail with D3DERR_INVALIDCALL. The reset is also the moment a
    // device whose surface creation failed may succeed again.
    ReleaseSnapshotSurface(true);
    ResetFrameState();
    g_snapshotReleaseRequested.store(false, std::memory_order_release);
}

void OnHostDisconnect() {
    g_snapshotReleaseRequested.store(true, std::memory_order_release);
    // Shared state, not thread_local: this runs on HookThread and the frame state
    // belongs to the render thread.
    ResetFrameState();
}

void OnShutdown() {
    ResetFrameState();
    ReleaseSnapshotSurface(true);
}

}  // namespace ce::dx9_pre_third_party

HRESULT STDMETHODCALLTYPE DetourBeginScene(IDirect3DDevice9* device) {
    if (!dx9_hook_oBeginScene)
        return D3DERR_INVALIDCALL;
    if (HookIsShuttingDown() || dx9_hook_g_InOverlayRender || ShouldBypassDX9HooksForDevice(device))
        return dx9_hook_oBeginScene(device);
    // Read the caller here, in the detour: a helper's own return address is this
    // detour, which no overlay classification would ever match. Anything else that
    // calls BeginScene (the game, CE's own overlay work, an overlay above CE)
    // reaches this line, and only the overlay's module is what the classifier sees.
    const void* const callerReturnAddress = CE_DX9_PRE_CAPTURE_RETURN_ADDRESS();
    ce::dx9_pre_third_party::HandleBeginScene(device, callerReturnAddress);
    return dx9_hook_oBeginScene(device);
}

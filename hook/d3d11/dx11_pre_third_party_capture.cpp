#include "dx11_hook_internal.h"

#include "common/logging/log_meter.h"
#include "d3d10_vtable_slots.h"
#include "dx11_back_buffer_view_cache.h"  // kDX11ApplicationBackBuffer
#include "dx11_frame_phases.h"        // DX11PreOverlayCaptureTimer
#include "dx11_held_clean_capture.h"
#include "dx11_pre_third_party_capture.h"

namespace ce::dx11_pre_third_party {

std::atomic<bool> g_AnyThirdPartyExclusionConfigured{false};

namespace {

// The target a pre-overlay capture reads from. The swap chain, the immediate
// context and the D3D10 device are all referenced by the module, and the ids
// compared against the calling object are the same pointers, so a stale token
// can only miss.
struct ActiveTarget {
    std::atomic<IDXGISwapChain*> swapChain{nullptr};
    std::atomic<const void*> immediateContext11{nullptr};
    std::atomic<const void*> device10{nullptr};
};

// Serializes replacing the target's references so a Release can never race an
// AddRef. Held across the reference counts only, never across D3D work.
std::mutex g_activeTargetMutex;
ActiveTarget g_activeTarget;
// The context `swapChain` presents on and its D3D10 counterpart, when the module
// had to resolve them itself: CE's own overlay owns a context only while it
// draws, so with the overlay off nothing else can name the game's.
ID3D11DeviceContext* g_chainImmediateContext11 = nullptr;
ID3D10Device* g_chainDevice10 = nullptr;
// The chain's destruction notification (ID3DDestructionNotifier).
UINT g_chainDestructionCookie = 0;
// Set once the target carries the pre-overlay detours - or once arming it settled - so the
// Present site does no COM work per frame.
std::atomic<IDXGISwapChain*> g_hooksEnsuredForSwapChain{nullptr};
// Arming retries of the tracked chain: a submit slot another tool owns for good, or a chain that
// never names its context, is not made better by a GetDevice() at every Present, so past
// kMaxArmAttempts the chain is settled into the marker above and its frames fall back to the
// Present site. ClearArmState() drops the count with the marker, so a resize or a replacement
// chain retries, and so does one whose device comes back.
constexpr int kMaxArmAttempts = 8;
std::atomic<int> g_armAttempts{0};

// Drops the armed marker of the chain it named, and the retries that went with it.
void ClearArmState() {
    g_hooksEnsuredForSwapChain.store(nullptr, std::memory_order_relaxed);
    g_armAttempts.store(0, std::memory_order_relaxed);
}

// Counts one attempt to arm `swapChain`; false once the chain is settled.
bool NoteArmAttempt(IDXGISwapChain* swapChain) {
    if (g_armAttempts.fetch_add(1, std::memory_order_relaxed) < kMaxArmAttempts) {
        return true;
    }
    if (g_hooksEnsuredForSwapChain.load(std::memory_order_relaxed) != swapChain) {
        g_hooksEnsuredForSwapChain.store(swapChain, std::memory_order_relaxed);
        HookLogImportant("DX11: %p settled without arming after %d attempts (a submit slot is owned "
                         "elsewhere, or the chain names no context); the frame falls back to the Present site",
                         swapChain, kMaxArmAttempts);
    }
    return false;
}

// This frame's results: written by the hot path on the render thread, read by
// the Present site that ends the same frame and by worker threads that sample
// it, so every access is under one mutex.
std::mutex g_frameStateMutex;
ce::third_party_capture::FrameCaptureState g_frameState;

// CE's own capture submits run through the context the game draws on; this keeps
// them from re-entering the snapshot they are part of.
thread_local bool t_inPreThirdPartyCapture = false;

ce::third_party_capture::FrameCaptureState ReadFrameState() {
    std::lock_guard<std::mutex> lock(g_frameStateMutex);
    return g_frameState;
}

template <typename Update>
void UpdateFrameState(Update&& update) {
    std::lock_guard<std::mutex> lock(g_frameStateMutex);
    update(g_frameState);
}

// --- Swap chain lifetime -----------------------------------------------------

// ID3DDestructionNotifier, the interface DXGI offers to hear about a swap chain's
// destruction: {A06EB39A-50DA-425B-8C31-4EECD6C270F3}, the SDK's own
// __uuidof(ID3DDestructionNotifier). The registration is what keeps a recycled
// chain address from being mistaken for the one this module tracked.
constexpr GUID kDestructionNotifierGuid = {
    0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}};

struct ID3DDestructionNotifierLocal : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RegisterDestructionCallback(void* callback, void* data, UINT* cookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterDestructionCallback(UINT cookie) = 0;
};

// The tracked chain is going away: a chain that never sees ResizeBuffers would
// otherwise stay recorded, and a new chain allocated at the same address would be
// taken for it. Nothing is released here - the object is being destroyed while
// this runs - and the frame state is reset afterwards, outside the target lock.
void WINAPI OnTrackedSwapChainDestroyed(void* data) {
    const auto* destroyed = static_cast<IDXGISwapChain*>(data);
    if (!destroyed || HookIsShuttingDown()) {
        return;
    }
    ID3D11DeviceContext* orphanedContext = nullptr;
    ID3D10Device* orphanedDevice = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_activeTargetMutex);
        if (g_activeTarget.swapChain.load(std::memory_order_relaxed) != destroyed) {
            return;  // a newer chain owns the target already
        }
        g_activeTarget.swapChain.store(nullptr, std::memory_order_relaxed);
        g_activeTarget.immediateContext11.store(nullptr, std::memory_order_relaxed);
        g_activeTarget.device10.store(nullptr, std::memory_order_relaxed);
        g_chainDestructionCookie = 0;  // the registration goes with the chain
        orphanedContext = g_chainImmediateContext11;
        g_chainImmediateContext11 = nullptr;
        orphanedDevice = g_chainDevice10;
        g_chainDevice10 = nullptr;
    }
    ClearArmState();
    g_AnyThirdPartyExclusionConfigured.store(false, std::memory_order_relaxed);
    ResetFrameCaptureState();
    if (orphanedContext) {
        orphanedContext->Release();
    }
    if (orphanedDevice) {
        orphanedDevice->Release();
    }
    HookLogImportant("DX11: tracked swapchain %p was destroyed; third-party capture exclusion disarmed",
                     destroyed);
}

// Drops the witness of a chain the module is about to stop tracking. The chain is
// still referenced here, so the notification cannot arrive after this returns. `cookie` is
// the one taken out of the target under the lock that replaced it: reading it here instead
// could unregister the registration a later chain just made.
void UnregisterDestructionWitness(IDXGISwapChain* swapChain, UINT cookie) {
    if (!cookie || !swapChain) {
        return;
    }
    ID3DDestructionNotifierLocal* notifier = nullptr;
    if (SUCCEEDED(swapChain->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&notifier))) &&
        notifier) {
        notifier->UnregisterDestructionCallback(cookie);
        notifier->Release();
    }
}

// A pre-DXGI-1.4 runtime has no notifier; a resize still clears the target then.
void RegisterDestructionWitness(IDXGISwapChain* swapChain) {
    ID3DDestructionNotifierLocal* notifier = nullptr;
    if (FAILED(swapChain->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&notifier))) ||
        !notifier) {
        return;
    }
    UINT cookie = 0;
    if (FAILED(notifier->RegisterDestructionCallback(reinterpret_cast<void*>(&OnTrackedSwapChainDestroyed),
                                                     swapChain, &cookie))) {
        notifier->Release();
        return;
    }
    bool kept = false;
    {
        std::lock_guard<std::mutex> lock(g_activeTargetMutex);
        // Only the tracked chain's registration is kept: a chain another thread
        // published in between would otherwise own a cookie that unregisters it.
        if (g_activeTarget.swapChain.load(std::memory_order_relaxed) == swapChain) {
            g_chainDestructionCookie = cookie;
            kept = true;
        }
    }
    if (!kept) {
        notifier->UnregisterDestructionCallback(cookie);  // a chain this module no longer tracks
    }
    notifier->Release();
}

// Publishes `swapChain` as the target and drops what belonged to the previous
// one. Called on every Present, so it does nothing while the chain is unchanged.
void PublishActiveSwapChain(IDXGISwapChain* swapChain) {
    if (g_activeTarget.swapChain.load(std::memory_order_relaxed) == swapChain) {
        return;
    }
    // The marker names a chain, not an address: cleared before the new one is
    // published so a chain allocated where the old one was is never mistaken for
    // one that already carries the detours.
    ClearArmState();
    IDXGISwapChain* previous = nullptr;
    ID3D11DeviceContext* previousContext = nullptr;
    ID3D10Device* previousDevice = nullptr;
    UINT previousCookie = 0;
    {
        std::lock_guard<std::mutex> lock(g_activeTargetMutex);
        previous = g_activeTarget.swapChain.exchange(swapChain, std::memory_order_acq_rel);
        g_activeTarget.immediateContext11.store(nullptr, std::memory_order_relaxed);
        g_activeTarget.device10.store(nullptr, std::memory_order_relaxed);
        previousContext = g_chainImmediateContext11;
        g_chainImmediateContext11 = nullptr;
        previousDevice = g_chainDevice10;
        g_chainDevice10 = nullptr;
        previousCookie = g_chainDestructionCookie;
        g_chainDestructionCookie = 0;
        if (swapChain) {
            swapChain->AddRef();
        }
    }
    UnregisterDestructionWitness(previous, previousCookie);
    if (swapChain) {
        RegisterDestructionWitness(swapChain);
    }
    if (previousContext) {
        previousContext->Release();
    }
    if (previousDevice) {
        previousDevice->Release();
    }
    if (previous) {
        // Outside the lock: a Release can run the chain's destructor.
        previous->Release();
    }
}

// The context the hot path records for `swapChain`, referenced by the module so
// the recorded address cannot be freed under it. `context` wins when it is known
// (the swap chain's own device answers with the same object); otherwise the chain
// is asked, once: a Present does not re-query it, and it is never replaced by a
// later null, which is what an overlay that is merely switched off looks like.
ID3D11DeviceContext* EnsureChainImmediateContext11(IDXGISwapChain* swapChain, ID3D11DeviceContext* context) {
    {
        std::lock_guard<std::mutex> lock(g_activeTargetMutex);
        if (g_chainImmediateContext11) {
            return g_chainImmediateContext11;
        }
    }
    ID3D11DeviceContext* resolved = context;
    if (resolved) {
        resolved->AddRef();
    } else {
        ID3D11Device* device = nullptr;
        if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device) {
            return nullptr;
        }
        device->GetImmediateContext(&resolved);  // AddRef'd
        device->Release();
    }
    if (!resolved) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_activeTargetMutex);
    if (g_chainImmediateContext11) {
        resolved->Release();  // another thread resolved it first
        return g_chainImmediateContext11;
    }
    if (g_activeTarget.swapChain.load(std::memory_order_relaxed) != swapChain) {
        resolved->Release();  // the chain changed under this call
        return nullptr;
    }
    g_chainImmediateContext11 = resolved;
    return resolved;
}

// The referenced chain to snapshot, or nullptr when `caller` is not the target.
IDXGISwapChain* AcquireActiveSwapChain(const std::atomic<const void*>& recorded, const void* caller) {
    if (!caller || recorded.load(std::memory_order_relaxed) != caller) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_activeTargetMutex);
    IDXGISwapChain* swapChain = g_activeTarget.swapChain.load(std::memory_order_relaxed);
    if (swapChain) {
        swapChain->AddRef();
    }
    return swapChain;
}

// --- Live demand -------------------------------------------------------------

// What this frame needs, read from the live IPC state at the trigger site rather
// than from what the last Present published: a screenshot requested on this frame
// arrives after that Present and must still be taken before an overlay draws over
// the frame it is for.
struct LiveFrameDemand {
    SharedMemoryLayout* shm = nullptr;
    ce::third_party_capture::CaptureExclusionDemand demand{};
    uint64_t pendingScreenshotRequestId = 0;
    // CE's own overlay belongs on the clean copy too: it is held for this Present's overlay pass.
    bool holdVideoForOwnOverlay = false;
    bool holdScreenshotForOwnOverlay = false;
};

LiveFrameDemand ReadLiveDemand() {
    LiveFrameDemand live;
    live.shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const OverlayConfig overlayCfg = GetActiveDX11OverlayConfig(live.shm);
    const bool recording = g_IPC && g_IPC->IsRecording();
    const bool injectVideoRequested = live.shm && live.shm->InjectVideoWantedFrom(GetCurrentProcessId());
    live.pendingScreenshotRequestId = GetPendingScreenshotRequestId(live.shm);
    live.demand = ce::third_party_capture::EvaluateDemand(
        recording, injectVideoRequested, overlayCfg.captureIncludeThirdPartyOverlays,
        live.pendingScreenshotRequestId != 0, overlayCfg.screenshotIncludeThirdPartyOverlays);
    const bool overlayShown = live.shm && overlayCfg.showOverlay;
    live.holdVideoForOwnOverlay =
        ce::third_party_capture::ShouldHoldCleanFrameForOwnOverlay(overlayShown, overlayCfg.captureIncludeOverlay);
    live.holdScreenshotForOwnOverlay =
        ce::third_party_capture::ShouldHoldCleanFrameForOwnOverlay(overlayShown, overlayCfg.screenshotIncludeOverlay);
    return live;
}

// --- Overlay submit target ---------------------------------------------------

// The chain's buffer 0 as the object an overlay's view or copy has to name, or
// nullptr when it cannot be resolved. Only the overlay path pays the GetBuffer.
template <typename Resource>
Resource* AcquireSwapChainBackBuffer(IDXGISwapChain* swapChain);

template <>
ID3D11Resource* AcquireSwapChainBackBuffer<ID3D11Resource>(IDXGISwapChain* swapChain) {
    ID3D11Texture2D* texture = nullptr;
    if (FAILED(swapChain->GetBuffer(kDX11ApplicationBackBuffer, IID_PPV_ARGS(&texture))) || !texture) {
        return nullptr;
    }
    return texture;
}

template <>
ID3D10Resource* AcquireSwapChainBackBuffer<ID3D10Resource>(IDXGISwapChain* swapChain) {
    ID3D10Texture2D* texture = nullptr;
    if (FAILED(swapChain->GetBuffer(kDX11ApplicationBackBuffer, __uuidof(ID3D10Texture2D),
                                   reinterpret_cast<void**>(&texture))) ||
        !texture) {
        return nullptr;
    }
    return texture;
}

// A view answers with the same resource object for the buffer it was created
// from, so the identity comparison is enough.
template <typename View, typename Resource>
bool ViewRendersInto(View* view, Resource* target) {
    if (!view) {
        return false;
    }
    Resource* resource = nullptr;
    view->GetResource(&resource);
    const bool match = resource && resource == target;
    if (resource) {
        resource->Release();
    }
    return match;
}

// What the context or device has bound as render target 0 right now; AddRef'd for
// the caller, nullptr when nothing is bound.
ID3D11Resource* AcquireBoundRenderTarget(ID3D11DeviceContext* context) {
    ID3D11RenderTargetView* view = nullptr;
    context->OMGetRenderTargets(1, &view, nullptr);
    if (!view) {
        return nullptr;
    }
    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    view->Release();
    return resource;
}

ID3D10Resource* AcquireBoundRenderTarget(ID3D10Device* device) {
    ID3D10RenderTargetView* view = nullptr;
    device->OMGetRenderTargets(1, &view, nullptr);
    if (!view) {
        return nullptr;
    }
    ID3D10Resource* resource = nullptr;
    view->GetResource(&resource);
    view->Release();
    return resource;
}

// Whether the overlay's submit reaches the buffer CE snapshots. An offscreen UI
// pass - what nvspcap, owclient, specialk and reshade render their interface into
// before compositing it - must not end the frame's budget: the snapshot would hold
// a half-rendered frame. A command list binds its own targets inside itself, so an
// empty binding proves nothing there; CE reads it on the immediate context, after
// the game's own draw.
template <typename Resource, typename View, typename Object>
bool SubmitReachesBackBuffer(Object* object, IDXGISwapChain* swapChain, const OverlaySubmit<Resource, View>& submit) {
    Resource* const backBuffer = AcquireSwapChainBackBuffer<Resource>(swapChain);
    if (!backBuffer) {
        return true;  // an unresolvable buffer must not block the snapshot for good
    }
    bool reaches = false;
    switch (submit.kind) {
        case OverlaySubmitKind::kRenderTargets:
            for (unsigned i = 0; i < submit.numRenderTargetViews && !reaches; ++i) {
                reaches = ViewRendersInto(submit.renderTargetViews[i], backBuffer);
            }
            break;
        case OverlaySubmitKind::kCopyDestination:
            reaches = submit.dstResource && submit.dstResource == backBuffer;
            break;
        default: {
            Resource* const bound = AcquireBoundRenderTarget(object);
            reaches = bound ? bound == backBuffer : submit.kind == OverlaySubmitKind::kCommandList;
            if (bound) {
                bound->Release();
            }
            break;
        }
    }
    backBuffer->Release();
    return reaches;
}

// --- The snapshot ------------------------------------------------------------

// Runs the plan for this frame. `swapChain` stays referenced for the whole call
// and is released by the caller; no lock is held across any of the work here.
void RunPreThirdPartySnapshot(const ce::third_party_capture::PreOverlayTriggerPlan& plan,
                              const LiveFrameDemand& live, IDXGISwapChain* swapChain, const char* apiTag) {
    // The CSV's capture_us: the snapshot as a whole - its sharpen and the copies it takes - runs
    // before the Present site opens the frame's phases, so the time is held for that site's row.
    const DX11PreOverlayCaptureTimer captureTimer;
    if (plan.triggerPostProcessBeforeCapture) {
        // Exactly what the Present site would have run, only now - so the frame
        // the overlay is about to draw into is never the one recorded.
        SharpenDX11PresentedFrame(swapChain);
        UpdateFrameState([](ce::third_party_capture::FrameCaptureState& state) {
            ce::third_party_capture::NotePreThirdPartyPostProcessApplied(state);
        });
    }

    if (plan.triggerVideoCapture && g_IPC && g_IPC->IsRecording()) {
        bool taken = false;
        // Paced on this route's own gate: only a frame it actually took is charged to the
        // Present site's, so an attempt that failed leaves that site's fallback the frame.
        static CaptureCadenceGateState s_preOverlayGate;
        const int64_t pacingUs = PerfLogger::GetQpcUs();
        if (ShouldSkipCaptureForTargetCadenceAtUs(live.shm, apiTag, pacingUs, s_preOverlayGate)) {
            // The Present site skips this frame under the same cadence too -
            // and would record it with the overlay in it if the gate opened
            // between the two calls, which is what the setting excludes.
            taken = true;
        } else {
            // The copy keeps what is presented now, and the Present site that reports it comes after this one.
            DXGI_SWAP_CHAIN_DESC desc{};
            if (SUCCEEDED(swapChain->GetDesc(&desc)))
                DXGIShared::ReportPresentedColor(live.shm, swapChain, desc);
            // Back buffer 0 straight from the swap chain: CE's overlay RTV would
            // need the pipeline state this runs between.
            const bool usesOverlayRTV = dx11_hook_g_CaptureUsesOverlayRTV;
            dx11_hook_g_CaptureUsesOverlayRTV = false;
            auto restoreOverlayRTV = ce::make_scope_guard(
                [usesOverlayRTV]() { dx11_hook_g_CaptureUsesOverlayRTV = usesOverlayRTV; });
            // A capture that failed took nothing: the frame stays with the Present
            // site, which records it with the overlay in it rather than dropping
            // it. No session means the same, for the same reason. A held copy is
            // published once this Present's overlay pass drew CE's overlay onto it.
            taken = live.holdVideoForOwnOverlay ? ce::dx11_held_clean_capture::HoldVideo(swapChain)
                                                : dx11_hook_g_DX11Capture.CaptureFrame(swapChain);
            if (taken) {
                // Spent here: the Present site must not capture the same frame again.
                NoteCaptureCadenceFrameTaken(DefaultCaptureCadenceGate(), pacingUs);
            }
        }
        if (taken) {
            UpdateFrameState([](ce::third_party_capture::FrameCaptureState& state) {
                ce::third_party_capture::NotePreThirdPartyVideoCaptured(state);
            });
        }
    }

    if (plan.triggerScreenshot) {
        // Only a request the capture consumed is marked - queued pixels, or the
        // completion it already sent as failed. An attempt that reached neither
        // leaves the Present site's own screenshot in place.
        const uint64_t requestId = live.pendingScreenshotRequestId;
        DXGI_SWAP_CHAIN_DESC desc{};
        const bool screenshotEligible =
            SUCCEEDED(swapChain->GetDesc(&desc)) && DXGIShared::ReportPresentedColor(live.shm, swapChain, desc);
        const bool held = screenshotEligible && live.holdScreenshotForOwnOverlay &&
                          ce::dx11_held_clean_capture::HoldScreenshot(swapChain, live.shm, requestId);
        if (screenshotEligible && (held || CaptureRequestedDX11Screenshot(swapChain, live.shm, requestId))) {
            UpdateFrameState([requestId](ce::third_party_capture::FrameCaptureState& state) {
                ce::third_party_capture::NotePreThirdPartyScreenshotCaptured(state, requestId);
            });
        }
    }

    static ce::log_meter::ChangeGate s_snapshotGate;
    if (const auto verdict = s_snapshotGate.Observe(
            ce::log_meter::FieldKey(swapChain, plan.triggerVideoCapture, plan.triggerScreenshot))) {
        HookLogImportant(
            "%s: frame captured before the third-party overlay drew (swapchain=%p video=%d screenshot=%d)%s", apiTag,
            swapChain, plan.triggerVideoCapture ? 1 : 0, plan.triggerScreenshot ? 1 : 0,
            ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

// Everything the hot path rules out besides the caller's identity, for the object the caller
// submits through: the immediate context, or the D3D10 device.
HotPathBypass BypassForSubmit(const void* sender, const std::atomic<const void*>& recorded) {
    HotPathBypass bypass;
    bypass.ownCaptureInProgress = t_inPreThirdPartyCapture;
    bypass.insideOwnOverlayRender = dx11_hook_g_InOverlayRender;
    bypass.wrapperContextForwarding = DX11Hook_IsWrapperContextForwarding();
    bypass.shuttingDown = HookIsShuttingDown();
    bypass.callerIsActiveImmediateContext = sender && recorded.load(std::memory_order_relaxed) == sender;
    // Present sits below a foreign chain only in the deep-body route, the one route
    // IsPresentInterceptedBelowForeignChain() reports; the dxgi detour and the wrapper run above it.
    bypass.presentAlreadyAheadOfOverlay = !DXGIShared::IsPresentInterceptedBelowForeignChain() || IsInWrapperPresent();
    return bypass;
}

// The hot path both APIs share: `sender` is the object the overlay submits through - the
// immediate context or the D3D10 device - and `recorded` is the target the Present site
// published for it. Templated so neither API pays for the other's types.
template <typename Sender, typename Submit>
void SnapshotIfOverlayAhead(Sender* sender, const std::atomic<const void*>& recorded, const void* returnAddress,
                            const Submit& submit, const char* apiTag) {
    // Status quo first: while both settings include third-party overlays this is the whole cost.
    if (!g_AnyThirdPartyExclusionConfigured.load(std::memory_order_relaxed)) {
        return;
    }
    const HotPathBypass bypass = BypassForSubmit(sender, recorded);
    // A module lookup per submit: the expensive half comes after the free checks.
    if (!MaySnapshotBeforeOverlay(bypass) ||
        !ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(returnAddress)) {
        return;
    }

    const LiveFrameDemand live = ReadLiveDemand();
    const ce::third_party_capture::FrameCaptureState state = ReadFrameState();
    const ce::third_party_capture::PreOverlayTriggerPlan plan = ce::third_party_capture::PlanPreOverlayTrigger(
        live.demand, state, live.pendingScreenshotRequestId, /*callerIsThirdPartyOverlay=*/true,
        bypass.insideOwnOverlayRender, bypass.shuttingDown);
    if (!plan.AnyWork()) {
        return;
    }

    IDXGISwapChain* swapChain = AcquireActiveSwapChain(recorded, sender);
    if (!swapChain) {
        return;
    }
    auto releaseSwapChain = ce::make_scope_guard([swapChain]() { swapChain->Release(); });
    // Offscreen UI passes stay out of the budget: only a submit into the buffer CE snapshots may
    // end this frame.
    if (!SubmitReachesBackBuffer(sender, swapChain, submit)) {
        return;
    }

    t_inPreThirdPartyCapture = true;
    auto leaveCapture = ce::make_scope_guard([]() { t_inPreThirdPartyCapture = false; });

    UpdateFrameState([](ce::third_party_capture::FrameCaptureState& s) {
        ce::third_party_capture::NoteThirdPartyOverlayObserved(s);
    });
    RunPreThirdPartySnapshot(plan, live, swapChain, apiTag);
}

}  // namespace

// --- Present site ------------------------------------------------------------

void NoteActiveSwapChain11(IDXGISwapChain* swapChain, ID3D11DeviceContext* context) {
    if (!swapChain) {
        return;
    }
    PublishActiveSwapChain(swapChain);
    if (ID3D11DeviceContext* recorded = EnsureChainImmediateContext11(swapChain, context)) {
        // Never null: a context only missing this frame must not disarm the hot
        // path for the rest of the chain's life.
        g_activeTarget.immediateContext11.store(recorded, std::memory_order_relaxed);
    }
}

void NoteActiveSwapChain10(IDXGISwapChain* swapChain, ID3D10Device* device) {
    if (!swapChain) {
        return;
    }
    PublishActiveSwapChain(swapChain);
    if (!device) {
        return;
    }
    device->AddRef();
    bool adopted = false;
    {
        std::lock_guard<std::mutex> lock(g_activeTargetMutex);
        // One reference per chain, kept so the recorded address cannot be freed;
        // a device only missing this frame never replaces a known one.
        if (!g_chainDevice10 && g_activeTarget.swapChain.load(std::memory_order_relaxed) == swapChain) {
            g_chainDevice10 = device;
            adopted = true;
        }
        if (g_chainDevice10) {
            g_activeTarget.device10.store(g_chainDevice10, std::memory_order_relaxed);
        }
    }
    if (!adopted) {
        device->Release();  // the device already cached for this chain answers for it
    }
}

void PublishExclusionGate(bool exclusionConfigured) {
    g_AnyThirdPartyExclusionConfigured.store(exclusionConfigured, std::memory_order_relaxed);
}

void EnsureCaptureOrderingHooks(IDXGISwapChain* swapChain) {
    if (!swapChain || HookIsShuttingDown()) {
        return;
    }
    // Steady state: one load and one compare, no COM call per Present.
    if (g_hooksEnsuredForSwapChain.load(std::memory_order_relaxed) == swapChain) {
        return;
    }
    if (!NoteArmAttempt(swapChain)) {
        return;  // settled: this frame falls back to the Present site
    }

    const DXGIShared::APIType api = DetectSwapChainAPITypeForDX11Hook(swapChain);
    bool installed = false;
    if (api == DXGIShared::APIType::D3D10) {
        ID3D10Device* device = nullptr;
        if (FAILED(swapChain->GetDevice(__uuidof(ID3D10Device), reinterpret_cast<void**>(&device))) || !device) {
            return;  // not marked: a later Present retries until the attempts run out
        }
        NoteActiveSwapChain10(swapChain, device);
        installed = InstallD3D10CaptureOrderingHooks(device);
        device->Release();
    } else if (api == DXGIShared::APIType::D3D11) {
        ID3D11Device* device = nullptr;
        if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&device))) || !device) {
            return;  // not marked: a later Present retries until the attempts run out
        }
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        if (!context) {
            device->Release();
            return;  // not marked: a later Present retries until the attempts run out
        }
        NoteActiveSwapChain11(swapChain, context);
        // Forced AF installs the same hooks, but only while it is on and only on
        // the context it reached; exclusion must not depend on it. The submit
        // slots come with it, so a session that never asks for exclusion leaves
        // them off the vtable entirely.
        installed =
            InstallContextVTableHooks11(context, "third-party-capture-exclusion", /*captureExclusion=*/true);
        context->Release();
        device->Release();
    } else {
        // D3D12 or an unknown owner: another API's hook owns this Present.
        return;
    }
    if (!installed) {
        return;  // not marked: a later Present retries, and the frame falls back to the Present site
    }

    g_hooksEnsuredForSwapChain.store(swapChain, std::memory_order_relaxed);
    static ce::log_meter::ChangeGate s_armGate;
    if (const auto verdict = s_armGate.Observe(ce::log_meter::FieldKey(swapChain, api))) {
        HookLogImportant("DX11: Third-party overlay capture exclusion armed (swapchain=%p api=%s)%s", swapChain,
                         GetDX11HookBaseAPIName(api), ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void ClearActiveSwapChain() {
    g_AnyThirdPartyExclusionConfigured.store(false, std::memory_order_relaxed);
    ce::dx11_held_clean_capture::Discard();
    ClearArmState();
    ResetFrameCaptureState();
    PublishActiveSwapChain(nullptr);
}

ce::third_party_capture::FrameCaptureState FrameCaptureSnapshot() {
    return ReadFrameState();
}

void ResetFrameCaptureState() {
    UpdateFrameState([](ce::third_party_capture::FrameCaptureState& state) { state.Reset(); });
}

// --- Submit hot path ---------------------------------------------------------

void MaybeCaptureBeforeThirdPartyOverlay11(ID3D11DeviceContext* context, const void* returnAddress,
                                           const OverlaySubmit11& submit) {
    SnapshotIfOverlayAhead(context, g_activeTarget.immediateContext11, returnAddress, submit, "DX11");
}

// The D3D10 counterpart: the device itself is what the game submits through, so
// that is the object the caller is compared against.
void MaybeCaptureBeforeThirdPartyOverlay10(ID3D10Device* device, const void* returnAddress,
                                           const OverlaySubmit10& submit) {
    SnapshotIfOverlayAhead(device, g_activeTarget.device10, returnAddress, submit, "DX10");
}

}  // namespace ce::dx11_pre_third_party

// --- D3D11 context detours ---------------------------------------------------

// Global scope, unlike the rest of this module: dx11_hook_state_types.h declares
// these four unqualified and dx11_hook_install.cpp names them unqualified at
// global scope, so defining them inside the namespace above would mangle
// differently and leave both sites unresolved (LNK2019).
//
// The submits an overlay that does not go through CE's own draw path still makes
// before its pixels reach the back buffer: the render-target switch, the copies a
// capture or a blit is made of. Each one snapshots first, then forwards.
void STDMETHODCALLTYPE DetourOMSetRenderTargets11(ID3D11DeviceContext* context, UINT numViews,
                                                  ID3D11RenderTargetView* const* renderTargetViews,
                                                  ID3D11DepthStencilView* depthStencilView) {
    ce::dx11_pre_third_party::OverlaySubmit11 submit;
    submit.kind = ce::dx11_pre_third_party::OverlaySubmitKind::kRenderTargets;
    submit.renderTargetViews = renderTargetViews;
    submit.numRenderTargetViews = numViews;
    ce::dx11_pre_third_party::MaybeCaptureBeforeThirdPartyOverlay11(context, CE_CAPTURE_RETURN_ADDRESS(), submit);
    const OMSetRenderTargets11_t original =
        ResolveContextOriginal11(context, ce::d3d11_slots::kOMSetRenderTargets,
                                 &D3D11ContextVTableOriginals::omSetRenderTargets, dx11_hook_oOMSetRenderTargets11);
    if (original) {
        original(context, numViews, renderTargetViews, depthStencilView);
    }
}

void STDMETHODCALLTYPE DetourOMSetRenderTargetsAndUAVs11(
    ID3D11DeviceContext* context, UINT numViews, ID3D11RenderTargetView* const* renderTargetViews,
    ID3D11DepthStencilView* depthStencilView, UINT uavStartSlot, UINT numUavs,
    ID3D11UnorderedAccessView* const* unorderedAccessViews, const UINT* uavInitialCounts) {
    ce::dx11_pre_third_party::OverlaySubmit11 submit;
    submit.kind = ce::dx11_pre_third_party::OverlaySubmitKind::kRenderTargets;
    submit.renderTargetViews = renderTargetViews;
    submit.numRenderTargetViews = numViews;
    ce::dx11_pre_third_party::MaybeCaptureBeforeThirdPartyOverlay11(context, CE_CAPTURE_RETURN_ADDRESS(), submit);
    const OMSetRenderTargetsAndUAVs11_t original = ResolveContextOriginal11(
        context, ce::d3d11_slots::kOMSetRenderTargetsAndUnorderedAccessViews,
        &D3D11ContextVTableOriginals::omSetRenderTargetsAndUAVs, dx11_hook_oOMSetRenderTargetsAndUAVs11);
    if (original) {
        original(context, numViews, renderTargetViews, depthStencilView, uavStartSlot, numUavs, unorderedAccessViews,
                 uavInitialCounts);
    }
}

void STDMETHODCALLTYPE DetourCopySubresourceRegion11(ID3D11DeviceContext* context, ID3D11Resource* dstResource,
                                                     UINT dstSubresource, UINT dstX, UINT dstY, UINT dstZ,
                                                     ID3D11Resource* srcResource, UINT srcSubresource,
                                                     const D3D11_BOX* srcBox) {
    ce::dx11_pre_third_party::OverlaySubmit11 submit;
    submit.kind = ce::dx11_pre_third_party::OverlaySubmitKind::kCopyDestination;
    submit.dstResource = dstResource;
    ce::dx11_pre_third_party::MaybeCaptureBeforeThirdPartyOverlay11(context, CE_CAPTURE_RETURN_ADDRESS(), submit);
    const CopySubresourceRegion11_t original = ResolveContextOriginal11(
        context, ce::d3d11_slots::kCopySubresourceRegion, &D3D11ContextVTableOriginals::copySubresourceRegion,
        dx11_hook_oCopySubresourceRegion11);
    if (original) {
        original(context, dstResource, dstSubresource, dstX, dstY, dstZ, srcResource, srcSubresource, srcBox);
    }
}

void STDMETHODCALLTYPE DetourCopyResource11(ID3D11DeviceContext* context, ID3D11Resource* dstResource,
                                            ID3D11Resource* srcResource) {
    ce::dx11_pre_third_party::OverlaySubmit11 submit;
    submit.kind = ce::dx11_pre_third_party::OverlaySubmitKind::kCopyDestination;
    submit.dstResource = dstResource;
    ce::dx11_pre_third_party::MaybeCaptureBeforeThirdPartyOverlay11(context, CE_CAPTURE_RETURN_ADDRESS(), submit);
    const CopyResource11_t original =
        ResolveContextOriginal11(context, ce::d3d11_slots::kCopyResource, &D3D11ContextVTableOriginals::copyResource,
                                 dx11_hook_oCopyResource11);
    if (original) {
        original(context, dstResource, srcResource);
    }
}

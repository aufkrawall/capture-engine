#include "dx12_hook_internal.h"
#include "dx12_hook_ecl_shared.h"
#include "dx12_pre_third_party_capture.h"

#include <atomic>

#include "common/logging/log_meter.h"
#include "dx12_overlay_policy/ecl_caller_gate.h"
#include "execute_dispatch_registry.h"
#include "hook/pacing/present_release_forecast.h"
// ResolveOverlayBehindGraphicsDispatch(): the overlay a translation layer (D3D11On12) creates command lists for.
#include "hook/present/present_origin.h"
// IsInWrapperPresent(): CE's own swapchain wrapper owns that Present, where the overlay's submission
// is not the frame's present-time draw (see MaybeCaptureBeforeThirdPartyOverlayECL).
#include "hook/wrappers/dxgi_swapchain_wrap.h"

// Third-party injected overlay capture exclusion for D3D12 (see
// dx12_pre_third_party_capture.h for the contract).
//
// The interception point is the existing ExecuteCommandLists detour: an overlay
// submits its own command list inside the Present call, after the application's
// frame is complete (back buffer in its presented state) and before the overlay's
// own barriers run. Copying there captures the frame without overlay pixels, and
// the same submission is the only place a pending screenshot can be serviced
// before those pixels exist.
//
// One injection order qualifies. With CE's Present view above the foreign chain its
// ProcessFrame already ran before the overlay drew, so a copy here would duplicate
// the Present site's overlay-free one; the trigger refuses that order (and CE's own
// swapchain wrapper's Present with it). Below the chain every foreign overlay draws
// before CE's DetourPresent for the frame, so ProcessFrame's exit is after all of
// them and before the next frame's overlays - which is what makes the per-frame
// marks and their reset correct.
//
// Under frame generation the overlay's submission and its own present callback can
// interleave CE's work; every such route keeps its proven capture ordering and is
// refused here (a refused trigger costs the exclusion, never a frame: the Present
// site falls back to its normal capture).
namespace ce::dx12_pre_third_party_capture {
namespace {

// Process-lifetime state: the present thread updates the active output and the
// overlay submits read it.
TrackingState g_tracking;
// A capture or screenshot this module started can reach the queue's virtual
// ExecuteCommandLists again through a helper. The thread-local depth keeps that
// re-entrant submission out of the trigger (ScopedCEOverlayECLSubmission covers
// the same case for CE's other routes).
thread_local int g_insidePreThirdPartyCaptureDepth = 0;

// Whether the published configuration asks for overlay exclusion at all. Written
// once per ProcessFrame from the code that reads OverlayConfig, read first by the
// ExecuteCommandLists detour: with the default (both flags `true`) the detour stops
// on this single relaxed load and never touches shared memory, a screenshot request
// or the configuration.
std::atomic<bool> g_ExclusionConfigured{false};
// Published by the Present site's focus-loss hold decision (NoteFocusLossBackbufferWorkHeld):
// sharpen, the capture copy and the screenshot stay off the back buffer while CE holds its
// backbuffer work, and they stay off it for an overlay's own submission too.
std::atomic<bool> g_FocusLossBackbufferWorkHeld{false};

// Destroyed swapchains, by address. The active output is tracked by identity only, so
// nothing keeps a chain alive; without this callback a chain the application released
// without a ResizeBuffers would leave an address that AcquireActiveSwapChain could
// AddRef after DXGI freed it. The callback only clears the record, never a pointer.
//
// IID_ID3DDestructionNotifier as d3dcommon.h declares it ({A06EB39A-50DA-425B-8C31-4EECD6C270F3},
// `MIDL_INTERFACE("a06eb39a-50da-425b-8c31-4eecd6c270f3")`): any other value silently fails the QI.
// The interface is re-declared here instead of using `__uuidof(ID3DDestructionNotifier)` because the
// 10.0.19041 SDK's d3dcommon.h does not declare it at all, and the ABI below is the whole contract.
constexpr GUID kDestructionNotifierGuid = {
    0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}};

struct ID3DDestructionNotifierLocal : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RegisterDestructionCallback(void* callback, void* context,
                                                                 UINT* cookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterDestructionCallback(UINT cookie) = 0;
};

void WINAPI OnActiveSwapChainDestroyed(void* context) {
    if (!context)
        return;
    // The identity form: DXGI has already dropped the registration, and this chain is on its way out,
    // so the record goes without a QueryInterface against it.
    ClearActiveSwapChain(static_cast<IDXGISwapChain*>(context));
}

// Removes the active chain's destruction callback before its record is dropped. Only called where the
// caller guarantees the chain is still alive - the resize clear and the hook's own shutdown - never
// from the destruction callback itself (DXGI has already dropped that registration and the address is
// on its way out) and never on a replaced chain's address, whose liveness this module cannot prove.
//
// The cookie is taken from the tracking state under its lock and everything that can re-enter DXGI
// (the QueryInterface, the unregister and the Release) runs after it is released: DXGI may dispatch
// into this module or drop a reference, and doing that while holding the state's mutex would deadlock.
void UnregisterActiveSwapChainWitness() {
    const void* chain = g_tracking.ActiveSwapChain();
    uint32_t cookie = 0;
    if (!chain || !g_tracking.TakeDestructionCookie(chain, &cookie))
        return;
    auto* const swapChain = static_cast<IDXGISwapChain*>(const_cast<void*>(chain));
    ID3DDestructionNotifierLocal* notifier = nullptr;
    if (FAILED(swapChain->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&notifier))) || !notifier)
        return;
    notifier->UnregisterDestructionCallback(cookie);
    notifier->Release();
}

// Registers the destruction witness on a chain recorded for the first time. A chain
// whose witness cannot be registered is never AddRef'd: the exclusion is given up for
// it, and the Present site's normal capture keeps working.
void WatchActiveSwapChainDestruction(IDXGISwapChain* swapChain) {
    ID3DDestructionNotifierLocal* notifier = nullptr;
    if (FAILED(swapChain->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&notifier))) || !notifier) {
        static ce::log_meter::ChangeGate unwitnessed;
        if (unwitnessed.Observe(ce::log_meter::FieldKey(swapChain))) {
            HookLog("DX12: Third-party capture exclusion cannot watch swapchain %p destruction - exclusion withheld "
                    "for it, the Present site keeps capturing",
                    swapChain);
        }
        return;
    }
    UINT cookie = 0;
    const HRESULT hr = notifier->RegisterDestructionCallback(reinterpret_cast<void*>(&OnActiveSwapChainDestroyed),
                                                            swapChain, &cookie);
    notifier->Release();
    // DXGI hands out a non-zero handle; a zero one could never be told apart from "no registration"
    // and must never be unregistered, so the chain is left unwatched (and never AddRef'd).
    if (FAILED(hr) || cookie == 0)
        return;
    // The handle is kept with the record: without it the registration could never be removed, and a
    // hook DLL unloaded while this chain is still alive would leave DXGI calling freed code.
    g_tracking.MarkActiveSwapChainWatched(swapChain, static_cast<uint32_t>(cookie));
}

using CreateCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);

// ID3D12Device: IUnknown[0..2], ID3D12Object[3..6], then GetNodeCount=7,
// CreateCommandQueue=8, CreateCommandAllocator=9, CreateGraphicsPipelineState=10,
// CreateComputePipelineState=11, CreateCommandList=12.
constexpr size_t kCreateCommandListSlot = 12;

HRESULT STDMETHODCALLTYPE DetourCreateCommandList(ID3D12Device* device, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                  ID3D12CommandAllocator* allocator, ID3D12PipelineState* initialState,
                                                  REFIID riid, void** commandList);

ce::dx12::ExecuteDispatchRegistry<CreateCommandListFn>& CommandListHookRegistry() {
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - process-lifetime synchronization before any hook call.
    static ce::dx12::ExecuteDispatchRegistry<CreateCommandListFn> registry;
    return registry;
}

using CreateCommandList1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device4*, UINT, D3D12_COMMAND_LIST_TYPE,
                                                         D3D12_COMMAND_LIST_FLAGS, REFIID, void**);

// ID3D12Device ends at GetAdapterLuid=43; ID3D12Device1 adds 44..46, ID3D12Device2 47, ID3D12Device3 48..50, and
// ID3D12Device4 starts with CreateCommandList1=51. Lists created closed through it are tracked the same way.
constexpr size_t kCreateCommandList1Slot = 51;

HRESULT STDMETHODCALLTYPE DetourCreateCommandList1(ID3D12Device4* device, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                   D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** commandList);

ce::log_meter::ChangeGate& CommandListInstallGate() {
    static ce::log_meter::ChangeGate gate;
    return gate;
}

void LogOverlayCommandListTracked(ID3D12CommandList* list, const void* returnAddress, const char* modulePath,
                                  bool throughTranslationLayer);
void LogSystemCommandListInsideOverlay(ID3D12CommandList* list, const void* returnAddress, const char* overlayPath);

// Every created list, from either creation method. Deliberately not gated on g_ExclusionConfigured: a list is
// created at init, a resize or a resource rebuild - never the per-frame path - and an overlay may create its list
// long before (or long after) a recording turns the exclusion on, while config.ini can be reloaded mid-session.
// Classifying here keeps that window covered at no per-frame cost.
void ClassifyCreatedCommandList(void* createdObject, const void* returnAddress) {
    if (!createdObject)
        return;
    auto* const created = static_cast<ID3D12CommandList*>(createdObject);
    char creatorPath[MAX_PATH] = {};
    if (ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(returnAddress, creatorPath,
                                                                        sizeof(creatorPath))) {
        NoteThirdPartyOverlayCommandListCreated(created);
        LogOverlayCommandListTracked(created, returnAddress, creatorPath, false);
        return;
    }
    using ce::present_originator::DispatchedCreationOwner;
    const DispatchedCreationOwner owner =
        DXGIShared::ResolveOverlayBehindGraphicsDispatch(returnAddress, creatorPath, sizeof(creatorPath));
    if (owner == DispatchedCreationOwner::kOverlay &&
        ce::overlay_compat::IsThirdPartyOverlayModuleForCaptureExclusion(creatorPath)) {
        // An overlay drawing through a system translation layer (RTSS's D3D12 OSD runs on D3D11On12): the layer
        // creates and later submits the list, so the list's identity is the only thing that names the overlay.
        NoteThirdPartyOverlayCommandListCreated(created);
        LogOverlayCommandListTracked(created, returnAddress, creatorPath, true);
        return;
    }
    if (owner == DispatchedCreationOwner::kSystemInsideOverlay)
        LogSystemCommandListInsideOverlay(created, returnAddress, creatorPath);
    // A caller that is not an overlay module created a list at this address: whatever was recorded there belonged to
    // an object that is gone, and keeping it would turn the game's own submission into an overlay batch. The list is
    // the application's from now on, which is what tells an overlay forwarding its submission from the overlay's own.
    NoteNonOverlayCommandListCreated(created);
}

// Whether CE holds this queue's live entry - its detour in the slot, or its intact inline
// patch on the native method the slot still holds - so an overlay immediate caller is that
// overlay's own submission rather than the application's forwarded call.
bool QueueEntryIsOwnDetour(ID3D12CommandQueue* queue, bool forwardsApplicationLists, const void** liveEntryOut) {
    void** const queueVtable = queue ? *reinterpret_cast<void***>(queue) : nullptr;
    if (!queueVtable)
        return false;
    const void* const entry = std::atomic_ref<void*>(queueVtable[10]).load(std::memory_order_acquire);
    if (liveEntryOut)
        *liveEntryOut = entry;
    return ce::dx12_overlay_policy::IsOverlayOwnedEclSubmission(
        true, entry, reinterpret_cast<const void*>(&DetourExecuteCommandLists),
        ce::dx12_queue_dispatch::InlineEclEntryOwnedByDetour(entry), forwardsApplicationLists);
}

// An overlay called ExecuteCommandLists inside the frame's present window, yet nothing proves the
// submission is its own: its lists were not created by an overlay module that CE saw, and the queue
// entry is not CE's, so the overlay may be forwarding the game's frame. The exclusion stays off for it
// and the recording keeps that overlay's pixels; this line is what names the cause.
void LogOverlaySubmissionUnproven(ID3D12CommandQueue* queue, const void* liveEntry, const char* modulePath,
                                  UINT numLists) {
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(queue, liveEntry));
    if (!verdict)
        return;
    HookLogImportant(
        "DX12: Third-party capture exclusion cannot prove %s's submission is its own (queue=%p liveEntry=%p "
        "lists=%u trackedOverlayLists=%zu) - the queue entry is not CE's and its lists are untracked, so this "
        "frame is recorded with that overlay's pixels%s",
        modulePath[0] ? modulePath : "unknown", queue, liveEntry, numLists, g_tracking.TrackedOverlayCommandLists(),
        ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

// Takes a reference on the swapchain the present frames go through, or nothing. The
// reference is only ever taken on the exact recorded connection, and only while its
// destruction is watched (see WatchActiveSwapChainDestruction).
IDXGISwapChain* AcquireActiveSwapChain(ID3D12CommandQueue* queue) {
    return g_tracking.AcquireActiveSwapChainForQueue<IDXGISwapChain>(queue);
}

// `screenshot_include_overlay` against the exclusion, decided where the clean copy is taken.
//
// CE's own overlay is drawn onto the back buffer by this same Present, after this copy. A recorded frame
// and a screenshot both wait for that pass to draw onto them too (DX12CaptureHandoff::kHoldForOwnOverlay,
// DX12_HoldScreenshotForOwnOverlay). `screenshotServiced` is a screenshot that could not be held - its
// render-target copy failed - and the operator gets one line per chain saying why it has no CE overlay.
void LogScreenshotOverlaySuperseded(IDXGISwapChain* swapChain, const OverlayConfig& cfg, bool screenshotServiced) {
    // Without the overlay on screen it is not part of the frame either: the configuration is exactly
    // what the operator asked for and there is nothing to explain.
    if (!cfg.showOverlay)
        return;
    if (screenshotServiced && cfg.screenshotIncludeOverlay) {
        static ce::log_meter::ChangeGate gate;
        const auto verdict = gate.Observe(ce::log_meter::FieldKey(swapChain, static_cast<uint64_t>('s')));
        if (verdict) {
            HookLogImportant(
                "DX12: screenshot_include_overlay is not applied to this screenshot (sc=%p) - a third-party overlay "
                "submits before CE's Present on this chain and no render-target copy could hold the clean frame "
                "for CE's overlay pass, so the request was serviced without CE's overlay%s",
                swapChain, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
}

void LogPreThirdPartyCapture(const char* what, IDXGISwapChain* swapChain, ID3D12CommandQueue* queue,
                             const ce::third_party_capture::FrameCaptureState& frame, const char* modulePath) {
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(swapChain, static_cast<uint64_t>(what[0])));
    if (!verdict)
        return;
    HookLogImportant(
        "DX12: Captured before third-party overlay %s (%s) - sc=%p queue=%p video=%d screenshot=%d req=%llu "
        "postProcess=%d%s",
        modulePath[0] ? modulePath : "unknown", what, swapChain, queue, frame.preThirdPartyVideoCaptured ? 1 : 0,
        frame.preThirdPartyScreenshotCaptured ? 1 : 0,
        static_cast<unsigned long long>(frame.preThirdPartyScreenshotRequestId),
        frame.preThirdPartyPostProcessApplied ? 1 : 0,
        ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

}  // namespace

namespace {
thread_local uint32_t t_submissionsSincePresent = 0;
thread_local bool t_ownOverlayOnNextPresent = false;
}  // namespace

void NoteFrameSubmissionOnThisThread() {
    ++t_submissionsSincePresent;
}

void NoteOwnOverlayOnNextPresentedFrame() {
    t_ownOverlayOnNextPresent = true;
}

void NoteActiveSwapChain(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue) {
    t_submissionsSincePresent = 0;
    t_ownOverlayOnNextPresent = false;
    if (!swapChain || !queue)
        return;
    // The Present thread is recorded here, unconditionally and on every Present: the trigger compares
    // against it to keep a third-party overlay's own render thread out of the frame's present-time
    // window, and the Present site's own provenance is only published for an application source
    // Present (dx12_hook_process_session_stage2b_queue_selection.cpp), so it is not enough on its own.
    // A chain seen for the first time is the only one that needs a destruction witness: the QI and
    // the registration are per-chain, not per-frame.
    if (g_tracking.NoteActiveSwapChain(swapChain, queue, GetCurrentThreadId())) {
        WatchActiveSwapChainDestruction(swapChain);
    }
}

bool ExclusionConfigured() {
    return g_ExclusionConfigured.load(std::memory_order_relaxed);
}

void NoteExclusionConfigured(bool exclusionRequested) {
    g_ExclusionConfigured.store(exclusionRequested, std::memory_order_relaxed);
}

void NoteFocusLossBackbufferWorkHeld(bool held) {
    g_FocusLossBackbufferWorkHeld.store(held, std::memory_order_relaxed);
}

void ClearActiveSwapChain(IDXGISwapChain* swapChain) {
    // A chain calling back with its own identity is on its way out: DXGI already dropped the
    // registration and the address must not be touched again. The no-argument form is the
    // caller-driven clear (a resize, a shutdown) for a chain that is still alive, and its witness has
    // to come off first - otherwise unloading this hook while that chain lives would leave DXGI
    // calling freed code.
    if (!swapChain)
        UnregisterActiveSwapChainWitness();
    if (!g_tracking.ClearActiveSwapChain(swapChain))
        return;
    static ce::log_meter::ChangeGate gate;
    if (gate.Observe(ce::log_meter::FieldKey(swapChain))) {
        HookLog("DX12: Third-party capture exclusion forgot the active swapchain (sc=%p lists=%zu)", swapChain,
                g_tracking.TrackedOverlayCommandLists());
    }
}

void Shutdown() {
    // The hook is going dormant, not the application: the chain it watched is still alive and still
    // holds this module's destruction callback. Removing it is the last chance to do so - a
    // registration left behind would call into this module's code after it is unloaded.
    UnregisterActiveSwapChainWitness();
    const size_t trackedLists = g_tracking.TrackedOverlayCommandLists();
    g_tracking.ClearAll();
    HookLog("DX12: Third-party capture exclusion shut down (forgot the output and %zu overlay command list(s))",
            trackedLists);
}

void ClearDeviceState() {
    // A device reset/recreate or a device change: its swapchain is gone with it, so nothing here may
    // QueryInterface that address. The registration dies with the chain (see Shutdown for the case
    // where the chain is still alive).
    const size_t trackedLists = g_tracking.TrackedOverlayCommandLists();
    g_tracking.ClearAll();
    HookLog("DX12: Third-party capture exclusion forgot the device's output and %zu overlay command list(s)",
            trackedLists);
}

void NoteThirdPartyOverlayCommandListCreated(ID3D12CommandList* list) {
    g_tracking.NoteOverlayCommandList(list);
}

namespace {

// One line per creating call site (an overlay creates its lists from one place), so the log shows which
// overlay's lists the exclusion can recognise by identity and how many are tracked.
void LogOverlayCommandListTracked(ID3D12CommandList* list, const void* returnAddress, const char* modulePath,
                                  bool throughTranslationLayer) {
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(returnAddress, throughTranslationLayer));
    if (!verdict)
        return;
    HookLog("DX12: Third-party capture exclusion tracks command list %p created by %s%s (lists=%zu)%s", list,
            modulePath[0] ? modulePath : "unknown",
            throughTranslationLayer ? " through a system translation layer" : "",
            g_tracking.TrackedOverlayCommandLists(), ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

// DXGI's or the D3D12 runtime's own list, created inside an overlay's hook (Steam's and RTSS's CreateSwapChain hooks
// forward the game's call): DXGI submits a swap chain's present lists inside every Present, after CE's Present site
// closed the frame. One line per creating call site.
void LogSystemCommandListInsideOverlay(ID3D12CommandList* list, const void* returnAddress, const char* overlayPath) {
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(returnAddress));
    if (!verdict)
        return;
    char creatorPath[MAX_PATH] = {};
    ce::overlay_compat::TryGetModulePathFromCodeAddress(returnAddress, creatorPath, sizeof(creatorPath));
    HookLog("DX12: Third-party capture exclusion leaves command list %p to the system: %s created it inside %s's hook "
            "with no translation layer between them (lists=%zu)%s",
            list, creatorPath[0] ? creatorPath : "unknown", overlayPath[0] ? overlayPath : "unknown",
            g_tracking.TrackedOverlayCommandLists(), ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

}  // namespace

void NoteNonOverlayCommandListCreated(ID3D12CommandList* list) {
    if (!g_tracking.NoteApplicationCommandList(list))
        return;
    static ce::log_meter::ChangeGate gate;
    if (gate.Observe(ce::log_meter::FieldKey(list))) {
        HookLog("DX12: Third-party capture exclusion forgot reused command-list address %p (lists=%zu)", list,
                g_tracking.TrackedOverlayCommandLists());
    }
}

bool IsThirdPartyOverlayCommandListBatch(UINT numLists, ID3D12CommandList* const* lists) {
    return g_tracking.IsOverlayCommandListBatch(reinterpret_cast<const void* const*>(lists), numLists);
}

bool BatchHoldsApplicationCommandList(UINT numLists, ID3D12CommandList* const* lists) {
    return g_tracking.BatchHoldsApplicationCommandList(reinterpret_cast<const void* const*>(lists), numLists);
}

size_t TrackedOverlayCommandListsForDiagnostics() {
    return g_tracking.TrackedOverlayCommandLists();
}

ce::third_party_capture::FrameCaptureState ConsumeFrameCaptureStateForPresent() {
    // Consumed once and cleared for the next Present in the same step: what an overlay recorded for
    // this Present can never be read by another one, and the Present's capture decision is closed.
    return g_tracking.ConsumeFrameState();
}

void ResetFrameCaptureStateForPresent() {
    g_tracking.ResetFrameState();
}

void NotePresentFrameVideoCaptured() {
    g_tracking.NoteVideoCaptured();
}

void MaybeCaptureBeforeThirdPartyOverlayECL(ID3D12CommandQueue* queue, UINT numLists,
                                            ID3D12CommandList* const* lists, ExecuteCommandListsPtr originalEcl,
                                            const void* returnAddress, bool isOverlayOwnedEcl) {
    // Zero-overhead fast path: with both configuration flags at their defaults (no exclusion
    // requested) this is the entire cost - one relaxed load, taken before shared memory, the
    // pending screenshot request or the configuration are touched. ProcessFrame publishes the
    // latch from the one place that reads OverlayConfig.
    if (!g_ExclusionConfigured.load(std::memory_order_relaxed))
        return;
    IPCClient* const ipc = g_IPC;
    if (!ipc || !queue || !originalEcl)
        return;
    SharedMemoryLayout* const shm = ipc->GetSharedMem();
    if (!shm)
        return;
    const bool isRecording = ipc->IsRecording();
    const uint64_t pendingScreenshotRequestId = GetPendingScreenshotRequestId(shm);
    if (!isRecording && pendingScreenshotRequestId == 0)
        return;
    const OverlayConfig cfg = GetActiveDX12OverlayConfig(shm);
    const ce::third_party_capture::CaptureExclusionDemand demand = ce::third_party_capture::EvaluateDemand(
        isRecording, shm->InjectVideoWantedFrom(GetCurrentProcessId()), cfg.captureIncludeThirdPartyOverlays,
        pendingScreenshotRequestId != 0, cfg.screenshotIncludeThirdPartyOverlays);
    if (!demand.AnyNeeded())
        return;

    // A frame generation runtime that captures the final output inside its own batch, before any
    // overlay drew (no-callback FSR composition, an FFX frame the topmost route owns), already has the
    // clean frame: copying again here would duplicate its work in an order its pacing depends on.
    const bool runtimeCapturedBeforeOverlays =
        DX12_IsNativeFSRInternalNoCallbackCompositionActive() || DX12_IsFFXComposingFrameOwnedByTopmost();
    // Streamline's final output (DLSS frame generation, on or off) and runtime-owned
    // generated output (XeFG) are captured at CE's Present site, below this overlay,
    // with the output's own final-output timing: the clean copy is held for that capture to adopt.
    // FSR with a present callback captures there without such timing, as a plain chain does.
    const bool presentSiteCapturesFinalOutput =
        DX12_ShouldUseStreamlineFinalOutputCapture() || g_PostSLLifecycle.RouteActive() ||
        DX12_ShouldUseRuntimeOwnedFinalOutputCapture();
    ce::dx12_pre_third_party_capture::SubmitInspectionInputs inputs;
    inputs.demandNeeded = demand.AnyNeeded();
    inputs.shuttingDown = HookIsShuttingDown();
    inputs.deviceRemoved = dx12_hook_g_DeviceRemoved.load(std::memory_order_relaxed);
    inputs.insideOwnOverlayEcl = dx12_hook_s_insideCEOverlayECLDepth > 0 || g_insidePreThirdPartyCaptureDepth > 0;
    inputs.insidePostSlOverlayEcl = dx12_hook_s_insidePostSLOverlayECL;
    inputs.runtimeCapturedBeforeOverlays = runtimeCapturedBeforeOverlays;
    // The Present site's own GPU holds apply here unchanged: the sharpen pass, the
    // capture copy and the screenshot all touch the same back buffer CE keeps off the
    // swapchain while the focus-loss hold is up.
    inputs.gpuWorkHeldForFocusLoss = g_FocusLossBackbufferWorkHeld.load(std::memory_order_relaxed);
    // One injection order only: below the foreign chain the overlay draws before CE's
    // DetourPresent, so this copy is the frame's only one. Above it - and inside CE's
    // own wrapper Present - ProcessFrame already captured before the overlay drew.
    inputs.belowForeignPresentChain = DXGIShared::IsPresentInterceptedBelowForeignChain();
    inputs.inWrapperPresent = IsInWrapperPresent();
    // The overlay's draw belongs to the frame the game already submitted, on the
    // presenting thread: a worker thread, or a submission before the game's frame,
    // presents nothing and must not be turned into a present-time window.
    //
    // The thread comes from the recorded connection, which NoteActiveSwapChain stamps on every
    // Present. It fails closed: a chain whose Present thread was never recorded, and a caller without
    // a thread, never match, so a third-party overlay's own render thread can never fire a mid-frame
    // transition on a back buffer that is not in its PRESENT state.
    inputs.onPresentThread = g_tracking.MatchesPresentingThread(GetCurrentThreadId());
    inputs.gameFrameSubmitted = dx12_hook_g_CommandListsExecutedThisFrame.load(std::memory_order_relaxed) > 0 ||
                                t_submissionsSincePresent > 0;
    inputs.presentCaptureCommitted = g_tracking.PresentCaptureCommitted();
    inputs.activeOutputMatchesQueue = g_tracking.IsActiveOutputQueue(queue);
    if (!ShouldInspectSubmitForPreThirdPartyCapture(inputs))
        return;
    // Last, and only once every cheap gate passed: a protected official FFX startup keeps every CE side
    // effect off the queues. The overlay's own separate-work latch is not consulted - it decides which
    // route draws CE's overlay (a native FSR present callback owns it, say), not whether a capture copy
    // may run, and the Present site's capture copies on such a chain too.
    inputs.separateGpuWorkBlocked = ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup();
    if (!ShouldInspectSubmitForPreThirdPartyCapture(inputs))
        return;

    // The caller classification is the expensive step of the gate, so it runs only here: the
    // submitted lists were created by an overlay module, or the overlay is the immediate caller of a
    // queue CE owns the entry of (its own submission, not the application's forwarded call).
    char callerModulePath[MAX_PATH] = {};
    const bool immediateOverlayCaller =
        ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(returnAddress, callerModulePath,
                                                                        sizeof(callerModulePath));
    const bool overlayListBatch = IsThirdPartyOverlayCommandListBatch(numLists, lists);
    // An overlay hooked in front of CE's handler forwards the application's own lists: that submission is the game's
    // frame, never the overlay's draw (ecl_caller_gate.h).
    const bool forwardsApplicationLists = immediateOverlayCaller && BatchHoldsApplicationCommandList(numLists, lists);
    const void* liveEntry = nullptr;
    const bool overlayOwnedSubmit =
        immediateOverlayCaller && !forwardsApplicationLists &&
        (isOverlayOwnedEcl || QueueEntryIsOwnDetour(queue, forwardsApplicationLists, &liveEntry));
    const bool callerIsThirdPartyOverlay = overlayListBatch || overlayOwnedSubmit;
    if (immediateOverlayCaller && !callerIsThirdPartyOverlay && !forwardsApplicationLists)
        LogOverlaySubmissionUnproven(queue, liveEntry, callerModulePath, numLists);

    const ce::third_party_capture::FrameCaptureState frame = g_tracking.FrameState();
    const ce::third_party_capture::PreOverlayTriggerPlan plan = ce::third_party_capture::PlanPreOverlayTrigger(
        demand, frame, pendingScreenshotRequestId, callerIsThirdPartyOverlay, inputs.insideOwnOverlayEcl,
        inputs.shuttingDown);
    if (!plan.AnyWork())
        return;

    // A reference only while this call uses it: a resize or device reset cannot
    // free the chain under the capture, and nothing this module holds extends the
    // application's or a runtime's own reference count.
    IDXGISwapChain* const swapChain = AcquireActiveSwapChain(queue);
    if (!swapChain)
        return;
    auto swapChainGuard = ce::make_scope_guard([&]() { swapChain->Release(); });

    ScopedCEOverlayECLSubmission submission("pre-third-party overlay capture");
    ++g_insidePreThirdPartyCaptureDepth;
    auto depthGuard = ce::make_scope_guard([&]() { --g_insidePreThirdPartyCaptureDepth; });

    // Marked before the first submission: a second overlay in the same frame must
    // not copy (or post-process) the frame again.
    g_tracking.NoteThirdPartyOverlayObserved();

    if (plan.triggerPostProcessBeforeCapture) {
        // The pass reads and restores the presented state, which is exactly where
        // this interception point sits.
        const ce::post_process_route::PassResult result =
            SharpenDX12PresentedFrame(swapChain, queue, false, 0);
        if (result == ce::post_process_route::PassResult::Applied ||
            result == ce::post_process_route::PassResult::AlreadyApplied) {
            g_tracking.NotePostProcessApplied();
        }
    }

    if (plan.triggerVideoCapture && presentSiteCapturesFinalOutput) {
        // The final-output plan at the Present site decides whether this output is recorded and when it
        // was shown; it adopts this copy instead of copying the back buffer the overlay drew onto. The
        // frame is not marked captured, so that site still runs.
        ce::present_release_forecast::ScopedPreLimiterCapture preLimiterCapture;
        const bool ownOverlayPending = !t_ownOverlayOnNextPresent && ce::third_party_capture::ShouldHoldCleanFrameForOwnOverlay(
                                                                         cfg.showOverlay, cfg.captureIncludeOverlay);
        PublishDX12CapturedFrame(swapChain, shm, queue, false, 0, nullptr, originalEcl, false,
                                 ownOverlayPending ? DX12CaptureHandoff::kHoldForPresentSiteAndOwnOverlay
                                                   : DX12CaptureHandoff::kHoldForPresentSite);
    } else if (plan.triggerVideoCapture) {
        // One cadence decision per frame: when this call takes it, the Present site
        // sees the frame already captured and does not ask again. A skipped cadence
        // still marks the frame captured - the Present site must not copy the
        // overlay's pixels a few instructions later.
        const bool cadenceSkip = ShouldSkipCaptureForTargetCadence(shm, "DX12");
        bool captured = false;
        if (!cadenceSkip) {
            // Before the limiter's pre-present wait, so the frame carries the
            // present it reaches; the same stamp source the Present site uses.
            ce::present_release_forecast::ScopedPreLimiterCapture preLimiterCapture;
            // CE's own overlay composites after this copy, in this Present's overlay pass below the
            // chain: with capture_include_overlay the copy waits there to be drawn onto as well.
            // A present-callback route that composited CE's overlay before the runtime presents left it in this
            // copy already.
            const DX12CaptureHandoff handoff =
                !t_ownOverlayOnNextPresent &&
                        ce::third_party_capture::ShouldHoldCleanFrameForOwnOverlay(cfg.showOverlay,
                                                                                   cfg.captureIncludeOverlay)
                    ? DX12CaptureHandoff::kHoldForOwnOverlay
                    : DX12CaptureHandoff::kPublish;
            captured = PublishDX12CapturedFrame(swapChain, shm, queue, false, 0, nullptr, originalEcl, false, handoff);
        }
        if (cadenceSkip || captured) {
            g_tracking.NoteVideoCaptured();
        }
    }

    bool screenshotHeld = false;
    bool screenshotEligible = false;
    if (plan.triggerScreenshot) {
        DXGI_SWAP_CHAIN_DESC desc{};
        screenshotEligible =
            SUCCEEDED(swapChain->GetDesc(&desc)) && DXGIShared::ReportPresentedColor(shm, swapChain, desc);
        if (screenshotEligible) {
            // CE's own overlay composites after this copy as well: with screenshot_include_overlay the copy waits for
            // this Present's overlay pass in a render-target texture, and is read back after it.
            screenshotHeld = ce::third_party_capture::ShouldHoldCleanFrameForOwnOverlay(cfg.showOverlay,
                                                                                       cfg.screenshotIncludeOverlay) &&
                             DX12_HoldScreenshotForOwnOverlay(swapChain, shm, pendingScreenshotRequestId, queue,
                                                              originalEcl);
            if (!screenshotHeld)
                CaptureRequestedDX12Screenshot(swapChain, shm, pendingScreenshotRequestId, queue);
            g_tracking.NoteScreenshotCaptured(pendingScreenshotRequestId);
        }
    }

    // What this call took is what the Present site will not copy, so the screenshot's precedence
    // question (CE's own overlay versus the exclusion) is settled here, once per chain.
    LogScreenshotOverlaySuperseded(swapChain, cfg, plan.triggerScreenshot && screenshotEligible && !screenshotHeld);

    LogPreThirdPartyCapture(overlayListBatch ? "module-created command list" : "overlay-owned submission", swapChain,
                            queue, g_tracking.FrameState(), callerModulePath);
}

void InstallDeviceCommandListTracking(ID3D12Device* device) {
    void** const vtable = device ? *reinterpret_cast<void***>(device) : nullptr;
    if (!vtable)
        return;
    const CreateCommandListFn current = reinterpret_cast<CreateCommandListFn>(
        std::atomic_ref<void*>(vtable[kCreateCommandListSlot]).load(std::memory_order_acquire));
    if (!current)
        return;
    const auto captured = CommandListHookRegistry().Install(
        vtable, current, &DetourCreateCommandList, [&](CreateCommandListFn* original) {
            return VTableHook::Create(static_cast<void*>(&vtable[kCreateCommandListSlot]),
                                      reinterpret_cast<void*>(&DetourCreateCommandList),
                                      reinterpret_cast<void**>(original)) == VTableHook::Success;
        });
    using Result = ce::dx12::ExecuteDispatchRegistry<CreateCommandListFn>::InstallResult;
    if (captured.result == Result::kCaptured) {
        HookLogImportant("DX12: Third-party overlay command-list tracking hooked CreateCommandList for device=%p vtable=%p",
                         device, vtable);
    } else {
        const auto verdict = CommandListInstallGate().Observe(
            ce::log_meter::FieldKey(vtable, static_cast<uint64_t>(captured.result)));
        if (verdict) {
            HookLog("DX12: Third-party overlay command-list tracking capture=%d device=%p vtable=%p%s",
                    static_cast<int>(captured.result), device, vtable,
                    ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }

    // CreateCommandList1 exists only from ID3D12Device4 on: the interface answers whether slot 51 is in this vtable.
    ID3D12Device4* device4 = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device4))) || !device4)
        return;
    void** const vtable4 = *reinterpret_cast<void***>(device4);
    device4->Release();
    // A creation path, never per frame: VTableHook's own record of the slot is the whole state (an
    // ExecuteDispatchRegistry instantiation would add a per-thread cache to a DLL at its TLS ceiling).
    void* original1 = nullptr;
    const VTableHook::Status status1 =
        VTableHook::Create(static_cast<void*>(&vtable4[kCreateCommandList1Slot]),
                           reinterpret_cast<void*>(&DetourCreateCommandList1), &original1);
    if (status1 == VTableHook::Success) {
        HookLogImportant(
            "DX12: Third-party overlay command-list tracking hooked CreateCommandList1 for device=%p vtable=%p", device,
            vtable4);
        return;
    }
    const auto verdict1 = CommandListInstallGate().Observe(
        ce::log_meter::FieldKey(vtable4, static_cast<uint64_t>(status1), static_cast<uint64_t>(kCreateCommandList1Slot)));
    if (verdict1) {
        HookLog("DX12: Third-party overlay command-list tracking CreateCommandList1 status=%d device=%p vtable=%p%s",
                static_cast<int>(status1), device, vtable4, ce::log_meter::SuppressedNote(verdict1.suppressed).c_str());
    }
}

namespace {

HRESULT STDMETHODCALLTYPE DetourCreateCommandList(ID3D12Device* device, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
                                                  ID3D12CommandAllocator* allocator, ID3D12PipelineState* initialState,
                                                  REFIID riid, void** commandList) {
    const void* const returnAddress = CE_RETURN_ADDRESS();
    void** const vtable = device ? *reinterpret_cast<void***>(device) : nullptr;
    CreateCommandListFn target = nullptr;
    if (vtable) {
        target = CommandListHookRegistry().ResolveInterception(
            vtable, &DetourCreateCommandList,
            [&] {
                void* original = nullptr;
                VTableHook::GetOriginal(static_cast<void*>(&vtable[kCreateCommandListSlot]),
                                        reinterpret_cast<void*>(&DetourCreateCommandList), &original);
                return reinterpret_cast<CreateCommandListFn>(original);
            },
            [&] {
                return reinterpret_cast<CreateCommandListFn>(
                    std::atomic_ref<void*>(vtable[kCreateCommandListSlot]).load(std::memory_order_acquire));
            });
    }
    if (!target) {
        static ce::log_meter::ChangeGate missing;
        if (missing.Observe(ce::log_meter::FieldKey(device, vtable))) {
            HookLogImportant("DX12: CreateCommandList forward refused - no exact predecessor (device=%p vtable=%p)",
                             device, vtable);
        }
        return E_FAIL;
    }
    const HRESULT hr = target(device, nodeMask, type, allocator, initialState, riid, commandList);
    if (SUCCEEDED(hr) && commandList)
        ClassifyCreatedCommandList(*commandList, returnAddress);
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourCreateCommandList1(ID3D12Device4* device, UINT nodeMask,
                                                   D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags,
                                                   REFIID riid, void** commandList) {
    const void* const returnAddress = CE_RETURN_ADDRESS();
    void** const vtable = device ? *reinterpret_cast<void***>(device) : nullptr;
    CreateCommandList1Fn target = nullptr;
    if (vtable) {
        // The exact predecessor CE saved for this slot; a live slot that is not CE's detour is the caller's own.
        void* original = nullptr;
        if (VTableHook::GetOriginal(static_cast<void*>(&vtable[kCreateCommandList1Slot]),
                                    reinterpret_cast<void*>(&DetourCreateCommandList1), &original) &&
            original && original != reinterpret_cast<void*>(&DetourCreateCommandList1)) {
            target = reinterpret_cast<CreateCommandList1Fn>(original);
        } else {
            void* const live = std::atomic_ref<void*>(vtable[kCreateCommandList1Slot]).load(std::memory_order_acquire);
            if (live != reinterpret_cast<void*>(&DetourCreateCommandList1))
                target = reinterpret_cast<CreateCommandList1Fn>(live);
        }
    }
    if (!target) {
        static ce::log_meter::ChangeGate missing;
        if (missing.Observe(ce::log_meter::FieldKey(device, vtable))) {
            HookLogImportant("DX12: CreateCommandList1 forward refused - no exact predecessor (device=%p vtable=%p)",
                             device, vtable);
        }
        return E_FAIL;
    }
    const HRESULT hr = target(device, nodeMask, type, flags, riid, commandList);
    if (SUCCEEDED(hr) && commandList)
        ClassifyCreatedCommandList(*commandList, returnAddress);
    return hr;
}

}  // namespace

}  // namespace ce::dx12_pre_third_party_capture

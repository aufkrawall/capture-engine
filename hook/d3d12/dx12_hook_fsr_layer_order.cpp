#include "dx12_hook_internal.h"
#include "dx12_hook_ffx_shared.h"
#include "dx12_hook_fsr_layer_order.h"

#include "dx12_ffx_presentation.h"
#include "dx12_overlay_policy/fsr_layer_order.h"
#include "dx12_queue_identity.h"
#include "hook/fg/fg_presenter.h"
#include "hook/present/swapchain_lifetime_witness.h"

namespace {

namespace renderer = ce::dx12_ffx_suspend_overlay;
using ce::dx12_overlay_policy::FsrRecordingCopy;

enum class Route : uint8_t { kPresentCallback, kFinalBatch, kPassthrough };

// The output this thread composed last and the presentation its last Present belonged to. Pointers are identities.
struct ThreadOutput {
    ce::dx12_overlay_policy::FsrLayerOrder order;
    renderer::PreparedOutput prepared;
    renderer::PreparedOutput probe;  // the list without pixels (ProvePresentSubmission)
    bool probeSubmitted = false;
    bool presentSubmissionProven = false;
    ID3D12Resource* target = nullptr;
    IDXGISwapChain* swapChain = nullptr;
    ID3D12CommandQueue* ownerQueue = nullptr;
    GraphOutputContext graphOutput;
    uint64_t registrationEpoch = 0;
    const IDXGISwapChain* proxy = nullptr;  // passthrough: the game-facing swapchain that presents `swapChain`
    Route route = Route::kPresentCallback;
    bool insideProxyPresent = false;  // passthrough: from the placement until the game's Present returned
    // A presenter nested below AMD's (Streamline's) copies the composed buffer into the one that is presented.
    bool indirect = false;
    bool compositionSubmitted = false;
    bool outerSubmissionNoted = false;
    bool frameAttributed = false;
    bool copyAtPresent = false;
    bool drawsLast = false;  // for the log's edges
};
thread_local ThreadOutput t_output;
// The swapchain whose recording copy joins the overlay's submission (SubmitWithRecordingCopy).
thread_local IDXGISwapChain* t_copySource = nullptr;

const char* RouteName(Route route) {
    switch (route) {
        case Route::kPresentCallback:
            return "present callback";
        case Route::kFinalBatch:
            return "final batch";
        case Route::kPassthrough:
            break;
    }
    return "paused passthrough";
}

void STDMETHODCALLTYPE ExecuteThroughQueue(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    queue->ExecuteCommandLists(count, lists);
}

ExecuteCommandListsPtr SubmitFunction(ID3D12CommandQueue* queue) {
    const ExecuteCommandListsPtr original = GetOriginalExecuteCommandLists(queue);
    return original ? original : &ExecuteThroughQueue;
}

bool SubmitOverlay(ID3D12CommandQueue* queue, ID3D12CommandList* overlay) {
    ScopedCEOverlayECLSubmission guard("fsr-overlay-at-present");
    SubmitFunction(queue)(queue, 1, &overlay);
    return true;
}

bool SubmitWithRecordingCopy(ID3D12CommandQueue* queue, ID3D12CommandList* overlay) {
    return DX12_SubmitFSRBatchWithCapture(t_copySource, queue, 0, nullptr, overlay, SubmitFunction(queue));
}

// The back buffer `swapChain` presents next.
Microsoft::WRL::ComPtr<ID3D12Resource> CurrentBuffer(IDXGISwapChain* swapChain) {
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapChain3;
    Microsoft::WRL::ComPtr<ID3D12Resource> current;
    if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) ||
        FAILED(swapChain3->GetBuffer(swapChain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&current)))) {
        return nullptr;
    }
    return current;
}

// The same for the swapchain this thread presented last, before the runtime presents it again. The runtime keeps it
// alive then, but only DXGI's own witness may say so about a remembered address.
Microsoft::WRL::ComPtr<ID3D12Resource> RememberedBuffer(const ThreadOutput& output) {
    using namespace ce::swapchain_lifetime_witness;
    return Describe(output.swapChain).state == ChainState::kAlive ? CurrentBuffer(output.swapChain) : nullptr;
}

bool IsRecordingVideo() {
    const auto* const shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    return shm && g_IPC->IsRecording() && shm->InjectVideoWantedFrom(GetCurrentProcessId());
}

FsrRecordingCopy PlanRecordingCopy() {
    const OverlayConfig config = GetActiveDX12OverlayConfig(g_IPC ? g_IPC->GetSharedMem() : nullptr);
    return ce::dx12_overlay_policy::PlanFsrRecordingCopy(IsRecordingVideo(), !config.captureIncludeThirdPartyOverlays,
                                                         config.showOverlay && config.captureIncludeOverlay);
}

void DiscardUnsentProbe(ThreadOutput& output) {
    if (output.probe.renderer && !output.probeSubmitted) {
        renderer::DiscardPreparedOutput(output.probe);
        output.probe = {};
    }
}

// Whether a list submitted at this presentation's Presents reaches the GPU. CE's work on a paused runtime's queue once
// never completed (session 20260703_210021), and an overlay waiting for such a queue would be missing from every
// output. False until a list that changes no pixel, prepared here and submitted at the Present, has completed.
bool ProvePresentSubmission(ThreadOutput& output, renderer::OutputRequest request) {
    if (output.presentSubmissionProven)
        return true;
    if (output.probe.renderer) {
        const renderer::OutputProgress progress = renderer::ProgressOf(output.probe);
        output.presentSubmissionProven = progress == renderer::OutputProgress::kCompleted;
        if (progress != renderer::OutputProgress::kUnknown)
            return output.presentSubmissionProven;
        output.probe = {};
    }
    request.drawOverlay = false;
    output.probeSubmitted = false;
    renderer::PrepareOutput(request, &output.probe);
    return false;
}

void DropPrepared(ThreadOutput& output, const char* reason) {
    renderer::DiscardPreparedOutput(output.prepared);
    output.prepared = {};
    output.order.Lose();
    static std::atomic<uint32_t> s_lost{0};
    const uint32_t lost = s_lost.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ce::log_meter::ShouldLogCadence(lost, 10, 300)) {
        HookLogImportant("[OVERLAY LAYER] FSR %s: an output was shown without the overlay that waited for its Present "
                         "(%s, sc=%p queue=%p tid=0x%04lX count=%u) - this presentation keeps CE in the composition",
                         RouteName(output.route), reason, output.swapChain, output.ownerQueue, GetCurrentThreadId(),
                         lost);
    }
}

// Starts the thread's next output; true when its overlay may wait for the Present.
bool BeginOutput(ThreadOutput& output, Route route, ID3D12Resource* target) {
    // Policy first: an overlay still waiting here belongs to an output whose Present never came back to CE.
    const bool mayWait = output.order.BeginOutput();
    if (output.prepared.renderer)
        DropPrepared(output, "the next output was composed first");
    DiscardUnsentProbe(output);
    output.route = route;
    output.target = target;
    output.compositionSubmitted = route == Route::kFinalBatch;  // this call is made from inside that submission
    output.outerSubmissionNoted = false;
    output.frameAttributed = false;
    output.copyAtPresent = false;
    return mayWait && output.ownerQueue && output.registrationEpoch == ce::fg_presenter::RegistrationEpoch() &&
           !HookIsShuttingDown() && !dx12_hook_g_DeviceRemoved.load(std::memory_order_acquire);
}

void NotePlacementEdge(ThreadOutput& output, bool drawsLast) {
    if (output.drawsLast == drawsLast)
        return;
    output.drawsLast = drawsLast;
    static std::atomic<uint32_t> s_edges{0};
    const uint32_t edges = s_edges.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ce::log_meter::ShouldLogCadence(edges, 20, 300)) {
        HookLogImportant("[OVERLAY LAYER] FSR %s: CE's overlay %s (sc=%p queue=%p tid=0x%04lX edge #%u)",
                         RouteName(output.route),
                         drawsLast ? "is submitted at the Present now, above the overlays drawing in the Present chain"
                                   : "is back in the runtime's composition",
                         output.swapChain, output.ownerQueue, GetCurrentThreadId(), edges);
    }
}

// The presentation a Present on this thread belongs to. False while the overlay prepared for the open output must not
// go to its queue any more.
bool AdoptPresentation(ThreadOutput& output, IDXGISwapChain* swapChain) {
    const uint64_t epoch = ce::fg_presenter::RegistrationEpoch();
    if (swapChain == output.swapChain && epoch == output.registrationEpoch)
        return true;
    const auto queue =
        ce::dx12_queue_identity::AcquireNativeQueue(ce::fg_presenter::BindingFor(swapChain).queue);
    const bool sameOwner = queue && queue.Get() == output.ownerQueue;
    if (swapChain != output.swapChain || !sameOwner) {
        static std::atomic<uint32_t> s_adoptions{0};
        if (ce::log_meter::ShouldLogCadence(s_adoptions.fetch_add(1, std::memory_order_relaxed) + 1, 20, 300)) {
            HookLogImportant("[OVERLAY LAYER] FSR %s presents swapchain %p from this thread (queue=%p tid=0x%04lX)%s",
                             RouteName(output.route), swapChain, queue.Get(), GetCurrentThreadId(),
                             queue ? "" : " - its owner is unknown, so the overlay stays in the composition");
        }
    }
    if (swapChain != output.swapChain) {
        // What another swapchain's outputs did says nothing about this one's.
        output.order = {};
        output.order.BeginOutput();
        DiscardUnsentProbe(output);
        output.probe = {};
        output.presentSubmissionProven = false;
    }
    output.swapChain = swapChain;
    output.ownerQueue = queue.Get();
    output.registrationEpoch = epoch;
    // For RememberedBuffer; a chain AMD created during its protected startup has none yet.
    ce::swapchain_lifetime_witness::Watch(swapChain, nullptr);
    return sameOwner;
}

// Other overlays excluded from the recording or a screenshot: the clean copies taken before they drew are held for CE's
// overlay (dx12_held_capture.h), and on the callback route the overlay that just followed them was this Present's only one.
void PaintHeldCopies(const ThreadOutput& output, IDXGISwapChain* swapChain) {
    DX12HeldCaptureTarget held[CustomOverlay::MirrorTargets::kMax];
    const uint32_t count = DX12_HeldCaptureOverlayTargets(output.ownerQueue, swapChain, held, std::size(held));
    if (count == 0)
        return;
    std::lock_guard<std::recursive_mutex> lock(dx12_hook_g_OverlayMutex);
    renderer::OutputRequest request;
    request.queue = output.ownerQueue;
    request.overlay = &DX12_PrepareFFXCallbackOverlayForDraw();
    request.graphOutput = output.graphOutput;
    uint32_t painted = 0;
    for (uint32_t i = 0; i < count; ++i) {
        request.target = held[i].texture;
        renderer::PreparedOutput copy;
        if (renderer::PrepareOutput(request, &copy) && renderer::SubmitPreparedOutput(copy, &SubmitOverlay))
            ++painted;
    }
    if (painted != count)
        return;  // released at the end of this Present, naming the missing overlay
    DX12_NoteHeldCaptureOverlayRecorded();
    DX12_ReleaseHeldCapture(DX12HeldCaptureMoment::kAfterOverlayList, nullptr);
}

void SubmitWaitingOverlay(ThreadOutput& output, IDXGISwapChain* swapChain) {
    t_copySource = swapChain;
    const bool submitted = renderer::SubmitPreparedOutput(
        output.prepared, output.copyAtPresent ? &SubmitWithRecordingCopy : &SubmitOverlay);
    t_copySource = nullptr;
    if (!submitted) {
        DropPrepared(output, "its submission failed");
        return;
    }
    output.prepared = {};
    if (output.route == Route::kPresentCallback) {
        NoteDX12OverlayRendered(DX12OverlayRenderRoute::kFFXPresentCallback);
        NoteDX12FFXCallbackOverlayDrawnAtPresent(output.target);
        PaintHeldCopies(output, swapChain);
    } else {
        // The outputs of both other routes are judged by the AMD frame they show.
        NoteDX12OverlayRendered(DX12OverlayRenderRoute::kBelowForeignChainRuntimeOwnedFSR, output.frameAttributed);
        DX12_NoteNoCallbackFSRTopmostDrawnAtPresent();
    }
}

}  // namespace

DX12FsrOverlayPlacement DX12_PlaceFsrCallbackOverlay(ID3D12Resource* target, GraphOutputContext graphOutput) {
    ThreadOutput& output = t_output;
    if (!BeginOutput(output, Route::kPresentCallback, target))
        return {};
    Microsoft::WRL::ComPtr<ID3D12Resource> presented;
    if (output.indirect) {
        presented = RememberedBuffer(output);
        if (!presented)
            return {};
        target = output.target = presented.Get();
    }
    output.graphOutput = graphOutput;
    renderer::OutputRequest request;
    request.queue = output.ownerQueue;
    request.target = target;
    request.graphOutput = graphOutput;
    std::lock_guard<std::recursive_mutex> lock(dx12_hook_g_OverlayMutex);
    request.overlay = &DX12_PrepareFFXCallbackOverlayForDraw();
    if (!ProvePresentSubmission(output, request) || !renderer::PrepareOutput(request, &output.prepared))
        return {};
    output.order.NoteWaiting();
    return {true};
}

DX12FsrOverlayPlacement DX12_PlaceFsrFinalBatchOverlay(const DX12FsrFinalBatchOutput& batch) {
    ThreadOutput& output = t_output;
    const Microsoft::WRL::ComPtr<ID3D12Resource> target = CurrentBuffer(batch.swapChain);
    if (!target)
        return {};
    const bool mayWait = BeginOutput(output, Route::kFinalBatch, target.Get());
    if (!mayWait || batch.queue != output.ownerQueue || batch.swapChain != output.swapChain)
        return {};

    const FsrRecordingCopy copy = PlanRecordingCopy();
    renderer::OutputRequest request;
    request.swapChain = batch.swapChain;
    request.queue = batch.queue;
    request.target = target.Get();
    request.hdr = batch.hdr;
    request.graphOutput = batch.graphOutput;
    if (!ProvePresentSubmission(output, request) || !renderer::PrepareOutput(request, &output.prepared))
        return {};
    output.order.NoteWaiting();
    output.frameAttributed = batch.frameAttributed;
    output.copyAtPresent = copy == FsrRecordingCopy::kAtPresent;
    return {true, output.copyAtPresent, copy == FsrRecordingCopy::kWithCompositionPainted};
}

DX12FsrOverlayPlacement DX12_PlaceFsrPassthroughOverlay(IDXGISwapChain* proxy) {
    ThreadOutput& output = t_output;
    const bool sameProxy = output.proxy == proxy;
    output.proxy = proxy;
    output.insideProxyPresent = true;
    if (!BeginOutput(output, Route::kPassthrough, nullptr) || !sameProxy)
        return {};
    const bool copyAtPresent = PlanRecordingCopy() == FsrRecordingCopy::kAtPresent;
    if (IsRecordingVideo() && !copyAtPresent)
        return {};
    const Microsoft::WRL::ComPtr<ID3D12Resource> target = RememberedBuffer(output);
    if (!target)
        return {};
    renderer::OutputRequest request;
    request.swapChain = output.swapChain;
    request.queue = output.ownerQueue;
    request.target = target.Get();
    request.hdr = ResolveSwapchainOutputHDRState(output.swapChain, target->GetDesc().Format, nullptr);
    if (!ProvePresentSubmission(output, request) || !renderer::PrepareOutput(request, &output.prepared))
        return {};
    output.target = target.Get();
    output.order.NoteWaiting();
    output.frameAttributed = true;
    output.copyAtPresent = copyAtPresent;
    return {true, copyAtPresent};
}

void DX12_EndFsrProxyPresent() {
    ThreadOutput& output = t_output;
    if (output.route != Route::kPassthrough)
        return;
    DiscardUnsentProbe(output);
    // Without a placement AMD generated outputs for this frame and presents them from its own thread.
    if (output.insideProxyPresent && !output.order.Open()) {
        output.insideProxyPresent = false;
        return;
    }
    output.insideProxyPresent = false;
    if (output.prepared.renderer)
        DropPrepared(output, "the game's Present returned without it");
    output.order.AbandonOutput();
}

void DX12_NoteFsrOutputSubmission(ID3D12CommandQueue* queue, const void* caller, bool nested) {
    ThreadOutput& output = t_output;
    if (!output.order.Open() || !output.ownerQueue)
        return;
    // A queue proxy's submission reaches the owner queue from inside its own forward; the owner queue's own one may
    // come back a second time through another hook on it.
    if (queue != output.ownerQueue || (nested && output.outerSubmissionNoted)) {
        output.outerSubmissionNoted = output.outerSubmissionNoted && nested;
        return;
    }
    output.outerSubmissionNoted = !nested;
    if (!output.compositionSubmitted) {
        output.compositionSubmitted = true;
        return;
    }
    uintptr_t runtimeBase = 0;
    uintptr_t runtimeEnd = 0;
    const auto address = reinterpret_cast<uintptr_t>(caller);
    if (DX12_GetPresentingFFXRuntimeImage(&runtimeBase, &runtimeEnd) && address >= runtimeBase && address < runtimeEnd)
        return;
    output.order.NoteLayer();
}

void DX12_SettleFsrOverlayAtPresent(IDXGISwapChain* swapChain) {
    ThreadOutput& output = t_output;
    if (!output.order.Open() || !swapChain)
        return;
    const bool waiting = output.prepared.renderer != nullptr;
    if (waiting || swapChain != output.swapChain) {
        const bool shown = output.target && CurrentBuffer(swapChain).Get() == output.target;
        if (!shown && swapChain != output.swapChain) {
            // Another swapchain presented from this thread says nothing about the open output, unless it is the one
            // that shows it: AMD's own, below a buffer the composition does not name.
            if (waiting || output.route == Route::kFinalBatch ||
                ce::fg_presenter::PresenterFor(swapChain) != ce::fg_presenter::Presenter::kFFXSwapchain) {
                return;
            }
        } else if (!shown) {
            DropPrepared(output, "the Present shows another buffer");
        }
        if (!waiting)
            output.indirect = !shown && output.route == Route::kPresentCallback;
    }
    const bool sameOwner = AdoptPresentation(output, swapChain);
    if (output.prepared.renderer) {
        if (sameOwner)
            SubmitWaitingOverlay(output, swapChain);
        else
            DropPrepared(output, "its queue no longer owns the swapchain");
    }
    if (output.probe.renderer && !output.probeSubmitted && sameOwner) {
        output.probeSubmitted = renderer::SubmitPreparedOutput(output.probe, &SubmitOverlay);
        if (!output.probeSubmitted)
            output.probe = {};
    }
    const bool layerDrew = output.order.LayerDrew();
    output.order.EndOutput();
    NotePlacementEdge(output, waiting);
    // The final-batch route's renderer is warm already; the callback's lists are created once another overlay draws.
    if (layerDrew && output.ownerQueue && output.route == Route::kPresentCallback && !output.order.LostOutput()) {
        renderer::EnsureOutputLists(output.ownerQueue, CurrentBuffer(swapChain).Get(),
                                    &dx12_hook_g_FFXPresentOverlayAdapter);
    }
    output.target = nullptr;
}

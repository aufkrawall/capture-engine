#include "dx12_ffx_presentation.h"
#include "dx12_hook_fsr_layer_order.h"
#include "dx12_hook_internal.h"
#include "hook/sharpen/gamma_external_submission.h"
#include "hook/sharpen/sharpen_request.h"
#include "hook/sharpen/sharpen_dxgi_format.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <new>

namespace {

constexpr size_t kMaxObservedECLBatches = 128;
constexpr size_t kCombinedECLBatchCapacity = 129;

struct ObservedECLBatch {
    uintptr_t callSite = 0;
    ID3D12CommandQueue* queue = nullptr;
    uint64_t composingFrame = 0;
    uintptr_t immediateSite = 0;  // the ECL caller before a relayed runtime site replaced it (diagnostics only)
    bool relayed = false;
    bool fromNestedPresenter = false;  // callSite is in the nested presenter's image (DX12FFXPresentation)
};
using ObservedECLBatches = std::array<ObservedECLBatch, kMaxObservedECLBatches>;

struct PresenterFrameTrace {
    size_t count = 0;
    bool overflow = false;
    bool appendSucceeded = false;
    bool overlayDrawn = false;
    bool relayedBatchSeen = false;
    uintptr_t targetOrdinalCallSite = 0;
    uint32_t targetOrdinal = 0;
    // The composing frame at the last batch outside the runtime's Present call: what a batch inside that call shows.
    uint64_t lastCompositionFrame = 0;
};

struct EmbeddedBatchSubmitContext {
    ExecuteCommandListsPtr original = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    UINT commandListCount = 0;
    ID3D12CommandList* const* commandLists = nullptr;
    DX12FsrBatchCopy copy;
    bool submitted = false;
};

thread_local PresenterFrameTrace t_PresenterFrameTrace;
// The trace's first `count` batches. On the heap from a thread's first batch on: few threads submit while FSR runs without
// a callback, and what is thread-local costs its size in every thread of the game (llm-wiki/binary-size.md, 16 KiB).
thread_local std::unique_ptr<ObservedECLBatches> t_ObservedBatches;
thread_local EmbeddedBatchSubmitContext* t_EmbeddedBatchSubmitContext = nullptr;
// The runtime's Present call site its last Present found on this thread: a relayed batch there is inside that call.
thread_local uintptr_t t_LastRuntimePresentSite = 0;

// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - std::mutex-family constructors are noexcept on this toolchain
std::recursive_mutex g_TopmostBatchMutex;
IDXGISwapChain* g_TopmostBatchSwapChain = nullptr;
ID3D12CommandQueue* g_TopmostBatchQueue = nullptr;
ce::dx12_overlay_policy::FinalECLBatchSignature g_LastObservedSignature = {};
std::atomic<uintptr_t> g_TargetCallSite{0};
std::atomic<uintptr_t> g_TargetQueueIdentity{0};
std::atomic<uint32_t> g_TargetOrdinal{0};
std::atomic<uint32_t> g_TargetStableFrames{0};
std::atomic<DWORD> g_TargetPresenterThreadId{0};
std::atomic<bool> g_TopmostBatchRouteReady{false};
std::atomic<bool> g_PreviousPresentAppendSucceeded{false};
std::atomic<bool> g_TopmostBatchOwnershipGranted{false};
std::atomic<uint64_t> g_TopmostBatchSubmitCount{0};
// The route tracks a live FFX presentation (g_TopmostBatchSwapChain set), readable without the mutex.
std::atomic<bool> g_TopmostBatchRouteTracked{false};

// AMD frame generation swapchain frames (policy and the AMD ordering they rely on: ffx_output_frames.h).
std::atomic<uint64_t> g_FFXProxyFrame{0};
ce::dx12_overlay_policy::FFXComposingFrame g_FFXComposingFrame;
ce::dx12_overlay_policy::FFXFrameOwnerRing g_FFXFrameOwners;
// The frame whose AMD Present this thread is inside, until its first submission advanced the composing frame.
thread_local uint64_t t_FFXForwardFrame = 0;
thread_local bool t_FFXForwardBoundaryNoted = false;
thread_local DX12FFXOutputAttribution t_PresentedOutput;
thread_local bool t_PresentedOutputValid = false;
#ifdef CE_FLOW_TEST
// The FG flow harness's copy of the same verdict: it judges each output after its Present returned, once a nested
// presenter's batch inside that Present carried CE's draw.
thread_local DX12FFXOutputAttribution t_ValidationOutput;
thread_local bool t_ValidationOutputValid = false;
#endif
// A routing change the frames before it must not see: applied once AMD composes the first frame after it.
std::atomic<uint64_t> g_TopmostClearAfterFrame{0};
std::atomic<const char*> g_TopmostClearReason{nullptr};

bool FrameOwnedByTopmost(uint64_t frame) {
    const ce::dx12_overlay_policy::FFXFrameOwnerRecord record = g_FFXFrameOwners.Lookup(frame);
    return record.owner == ce::dx12_overlay_policy::FFXFrameOverlayOwner::kTopmost;
}

void AdvanceFFXComposingFrame(uint64_t frame, bool atFirstSubmission) {
    if (!g_FFXComposingFrame.AdvanceTo(frame)) {
        return;
    }
    uint64_t clearAfter = g_TopmostClearAfterFrame.load(std::memory_order_acquire);
    if (ce::dx12_overlay_policy::ShouldRetireKeptTopmostRoute(frame, clearAfter) &&
        g_TopmostClearAfterFrame.compare_exchange_strong(clearAfter, 0, std::memory_order_acq_rel)) {
        const char* reason = g_TopmostClearReason.load(std::memory_order_acquire);
        HookLogImportant(
            "DX12: No-callback FSR topmost route retired at AMD frame %llu, once every output of the frames before "
            "the routing change was presented (%s); frames up to %llu kept their owner's route",
            static_cast<unsigned long long>(frame), reason ? reason : "unspecified",
            static_cast<unsigned long long>(clearAfter));
        DX12_ClearNoCallbackFSRTopmostBatch(reason);
    }
    // Which edge advanced it: AMD's first submission inside its Present (exact) or the Present's return (the
    // fallback when no submission came first - outputs composed before it count as the previous frame's).
    static std::atomic<int> s_edge{-1};
    static std::atomic<uint32_t> s_advances{0};
    const int edge = atFirstSubmission ? 1 : 0;
    const uint32_t advances = s_advances.fetch_add(1, std::memory_order_relaxed) + 1;
    if (s_edge.exchange(edge, std::memory_order_relaxed) != edge || advances <= 3) {
        HookLogImportant(
            "DX12: AMD FG frame %llu composing from %s (advance #%u) — earlier frames' outputs are all composed; "
            "the topmost draw and the overlay ledger attribute each output to the frame it shows",
            static_cast<unsigned long long>(frame),
            atFirstSubmission ? "AMD's first submission inside its Present" : "its Present's return (fallback)",
            advances);
    }
}

void ResetPresenterFrameTrace() {
    t_PresenterFrameTrace.count = 0;
    t_PresenterFrameTrace.overflow = false;
    t_PresenterFrameTrace.appendSucceeded = false;
    t_PresenterFrameTrace.overlayDrawn = false;
    t_PresenterFrameTrace.relayedBatchSeen = false;
    t_PresenterFrameTrace.targetOrdinalCallSite = 0;
    t_PresenterFrameTrace.targetOrdinal = 0;
    t_PresenterFrameTrace.lastCompositionFrame = 0;
}

bool IsInRuntimeImage(uintptr_t address, uintptr_t base, uintptr_t end) {
    return address >= base && address < end;
}

// Whose code submitted a batch on the presenter thread. The queue proxy can be the immediate caller even for AMD's own
// submission, and the runtime's Present passes every layer wrapping the swapchain it presents to (GTA V Enhanced with
// ReShade: Social Club, Epic's overlay, Streamline and ReShade), so the stack names the submitter. Only a batch on the
// queue the presented swapchain's buffers belong to can ever carry CE's draw, so only those pay for the walk.
uintptr_t RecordECLBatch(ID3D12CommandQueue* queue, const void* callSite) {
    if (t_FFXForwardFrame != 0 && !t_FFXForwardBoundaryNoted) {
        t_FFXForwardBoundaryNoted = true;
        AdvanceFFXComposingFrame(t_FFXForwardFrame, /*atFirstSubmission=*/true);
    }
    const auto immediateSite = reinterpret_cast<uintptr_t>(callSite);
    if (!t_ObservedBatches) {
        t_ObservedBatches.reset(new (std::nothrow) ObservedECLBatches());
    }
    if (!t_ObservedBatches || t_PresenterFrameTrace.count == kMaxObservedECLBatches) {
        t_PresenterFrameTrace.overflow = true;
        return immediateSite;
    }
    using ce::dx12_overlay_policy::PresenterImage;
    ce::dx12_overlay_policy::PresenterImages images;
    ce::dx12_overlay_policy::PresenterFrame submitter;
    if (queue && queue == DX12_CurrentFFXPresentation().ownerQueue && t_FFXForwardFrame == 0 &&
        DX12_CurrentFFXPresenterImages(/*includeNested=*/true, &images)) {
        submitter = ce::dx12_overlay_policy::NearestPresenterFrame(&immediateSite, 1, images);
        if (submitter.image == PresenterImage::kNone)
            submitter = DX12_FindNearestFFXPresenterFrame(images);
    }
    const bool fromNested = submitter.image == PresenterImage::kNested;
    const uintptr_t submitSite = submitter.image != PresenterImage::kNone ? submitter.address : immediateSite;
    const bool relayed = submitter.image != PresenterImage::kNone && submitSite != immediateSite;
    t_PresenterFrameTrace.relayedBatchSeen =
        t_PresenterFrameTrace.relayedBatchSeen || (relayed && submitter.image == PresenterImage::kRuntime);
    // A batch inside the runtime's Present call (a nested presenter's or a Present-chain layer's) presents the output
    // the runtime composed last. The game's next Present may already have advanced the composing frame by then.
    const bool insideRuntimePresent =
        fromNested || (relayed && t_LastRuntimePresentSite != 0 && submitSite == t_LastRuntimePresentSite);
    uint64_t composingFrame = g_FFXComposingFrame.Current();
    if (!insideRuntimePresent) {
        t_PresenterFrameTrace.lastCompositionFrame = composingFrame;
    } else if (t_PresenterFrameTrace.lastCompositionFrame != 0) {
        composingFrame = t_PresenterFrameTrace.lastCompositionFrame;
    }
    (*t_ObservedBatches)[t_PresenterFrameTrace.count++] = {
        submitSite, queue, composingFrame, immediateSite, relayed, fromNested};
    return submitSite;
}

// The batch whose composing frame names the output: the presenting runtime's own last one. An overlay hooked into the
// Present chain submits after AMD's pacing wait, when the game's next Present may already have advanced the composing
// frame (FG flow test FlowFSR with a Present-chain overlay: every such output was attributed to the next frame).
size_t AttributionBatchIndex() {
    uintptr_t runtimeBase = 0;
    uintptr_t runtimeEnd = 0;
    if (DX12_GetPresentingFFXRuntimeImage(&runtimeBase, &runtimeEnd)) {
        for (size_t i = t_PresenterFrameTrace.count; i-- > 0;) {
            const auto& batch = (*t_ObservedBatches)[i];
            if (!batch.relayed && IsInRuntimeImage(batch.callSite, runtimeBase, runtimeEnd)) {
                return i;
            }
        }
    }
    return t_PresenterFrameTrace.count - 1;
}

bool OutputAttributionForBatch(size_t index, DX12FFXOutputAttribution* out) {
    if (!out || t_PresenterFrameTrace.overflow || index >= t_PresenterFrameTrace.count) {
        return false;
    }
    out->frame = (*t_ObservedBatches)[index].composingFrame;
    out->record = g_FFXFrameOwners.Lookup(out->frame);
    out->topmostDrawn = t_PresenterFrameTrace.overlayDrawn;
    return out->frame != 0;
}

// The output the observed Present showed, as CE's coverage ledger takes it (DX12_TakeFFXOutputAttribution).
void NotePresentedOutput(bool valid) {
    t_PresentedOutputValid = valid;
#ifdef CE_FLOW_TEST
    t_ValidationOutput = t_PresentedOutput;
    t_ValidationOutputValid = valid;
#endif
}

bool CurrentOutputAttribution(DX12FFXOutputAttribution* out) {
    return t_PresenterFrameTrace.count != 0 && OutputAttributionForBatch(AttributionBatchIndex(), out);
}

bool SubmitOverlayInsideObservedBatch(ID3D12CommandQueue* queue, ID3D12CommandList* postProcessList,
                                      ID3D12CommandList* overlayCommandList) {
    EmbeddedBatchSubmitContext* context = t_EmbeddedBatchSubmitContext;
    if (!context || context->submitted || !context->original || context->queue != queue ||
        !overlayCommandList || context->commandListCount == 0 ||
        context->commandListCount >= kCombinedECLBatchCapacity) {
        return false;
    }

    if (!DX12_SubmitFSRBatchWithCapture(g_TopmostBatchSwapChain, queue, context->commandListCount,
                                      context->commandLists, overlayCommandList, context->original, postProcessList,
                                      context->copy))
        return false;
    context->submitted = true;
    return true;
}

void ReplaceRetainedPresentationObjects(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue) {
    if (swapChain == g_TopmostBatchSwapChain && queue == g_TopmostBatchQueue) {
        return;
    }
    if (swapChain) {
        swapChain->AddRef();
    }
    if (queue) {
        queue->AddRef();
    }
    IDXGISwapChain* oldSwapChain = g_TopmostBatchSwapChain;
    ID3D12CommandQueue* oldQueue = g_TopmostBatchQueue;
    const bool presentationReplaced =
        ce::dx12_overlay_policy::ShouldRetireWarmFSRRendererForPresentationChange(
            oldSwapChain != nullptr, swapChain != nullptr,
            oldSwapChain != swapChain || oldQueue != queue);
    g_TopmostBatchSwapChain = swapChain;
    g_TopmostBatchQueue = queue;
    g_TopmostBatchRouteTracked.store(swapChain != nullptr, std::memory_order_release);
    if (oldSwapChain) {
        // A callback/no-callback routing edge only releases this tracker's COM references. The FFX context and
        // exact presentation identity remain alive, so keep both renderer families warm; tearing them down here
        // rebuilt PSOs/upload pools on AMD's Present thread every cycle. A genuinely different live presentation
        // still retires the old key, while context teardown remains authoritative in the owner-binding path.
        if (presentationReplaced) {
            ce::dx12_ffx_suspend_overlay::RetireProxy(oldSwapChain,
                                                      "no-callback FSR final presentation changed");
        } else {
            HookLogImportant(
                "[OVERLAY PACING] Released the no-callback FSR route tracker while preserving its warm renderer "
                "cache (sc=%p queue=%p) — callback routing alone does not rebuild GPU resources; authoritative "
                "owner/context teardown still retires them",
                oldSwapChain, oldQueue);
        }
        oldSwapChain->Release();
    }
    if (oldQueue) {
        oldQueue->Release();
    }
}

}  // namespace

bool DX12_TryAppendNoCallbackFSRTopmostOverlayToECL(
    ID3D12CommandQueue* queue, UINT commandListCount, ID3D12CommandList* const* commandLists,
    ExecuteCommandListsPtr original, const void* callSite) {
    const uintptr_t currentCallSite = RecordECLBatch(queue, callSite);
    const uintptr_t currentQueueIdentity = reinterpret_cast<uintptr_t>(queue);
    const ce::dx12_overlay_policy::FinalECLBatchSignature target = {
        g_TargetCallSite.load(std::memory_order_acquire),
        g_TargetQueueIdentity.load(std::memory_order_acquire),
        g_TargetOrdinal.load(std::memory_order_acquire)};
    const uint32_t stableFrames = g_TargetStableFrames.load(std::memory_order_acquire);
    const bool routeEligible = g_TopmostBatchRouteReady.load(std::memory_order_acquire) &&
                               g_TargetPresenterThreadId.load(std::memory_order_acquire) == GetCurrentThreadId();
    uint32_t currentOrdinal = 0;
    if (routeEligible && currentCallSite == target.callSite) {
        if (t_PresenterFrameTrace.targetOrdinalCallSite != currentCallSite) {
            t_PresenterFrameTrace.targetOrdinalCallSite = currentCallSite;
            t_PresenterFrameTrace.targetOrdinal = 0;
        }
        currentOrdinal = ++t_PresenterFrameTrace.targetOrdinal;
    }
    if (!ce::dx12_overlay_policy::ShouldAppendTopmostOverlayToFinalECLBatch(
            routeEligible, stableFrames, target, currentCallSite, currentQueueIdentity, currentOrdinal,
            commandListCount, kCombinedECLBatchCapacity) || !original || !commandLists) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(g_TopmostBatchMutex);
    if (!g_TopmostBatchSwapChain || !g_TopmostBatchQueue || queue != g_TopmostBatchQueue) {
        return false;
    }
    // The learned route chose this queue as the presented swapchain's own; prove it again for the swapchain the draw
    // targets right now. Any other queue writing its back buffers removes the device (gtadlssfgtofsrfgcrash).
    const DX12FFXPresentation& presentation = DX12_CurrentFFXPresentation();
    if (presentation.swapChain != g_TopmostBatchSwapChain || queue != presentation.ownerQueue) {
        static std::atomic<uint32_t> s_foreignQueueRefusals{0};
        if (ce::log_meter::ShouldLogCadence(s_foreignQueueRefusals.fetch_add(1, std::memory_order_relaxed) + 1, 10,
                                            300)) {
            HookLogImportant(
                "DX12: No-callback FSR topmost append REFUSED on queue %p: swapchain %p owns its buffers on %p "
                "(owner known for %p) — CE never writes a back buffer from another queue",
                queue, g_TopmostBatchSwapChain, presentation.ownerQueue, presentation.swapChain);
        }
        return false;
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    bool hdr = false;
    if (SUCCEEDED(g_TopmostBatchSwapChain->GetDesc(&desc))) {
        hdr = ResolveSwapchainOutputHDRState(g_TopmostBatchSwapChain, desc.BufferDesc.Format, nullptr);
    }

    EmbeddedBatchSubmitContext submitContext = {original, queue, commandListCount, commandLists, {}, false};
    t_EmbeddedBatchSubmitContext = &submitContext;
    auto submitContextGuard = ce::make_scope_guard([]() { t_EmbeddedBatchSubmitContext = nullptr; });

    // A frame still carrying the UI baseline gets only the marker, also after the grant: AMD composes the previous
    // frame's outputs while the game's prework already retired the baseline for the next one.
    const bool ownershipGranted = g_TopmostBatchOwnershipGranted.load(std::memory_order_acquire);
    DX12FFXOutputAttribution output;
    const uint64_t outputFrame =
        OutputAttributionForBatch(t_PresenterFrameTrace.count - 1, &output) ? output.frame : 0;
    const ce::dx12_overlay_policy::FFXFrameOwnerRecord frameOwner = output.record;
    const bool renderOverlay = ce::dx12_overlay_policy::ShouldDrawTopmostOnFFXOutput(frameOwner, ownershipGranted);
    if (ownershipGranted != renderOverlay) {
        static std::atomic<int> s_frameDecisionLogCount{0};
        const int logCount = s_frameDecisionLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 300) == 0) {
            HookLogImportant(
                "[OVERLAY LAYER] No-callback FSR topmost %s on an output of AMD frame %llu (owner=%s grant=%d "
                "log=%d) — the frame's own overlay owner decides, not the time of the grant",
                renderOverlay ? "DRAWS" : "withheld (marker only)", static_cast<unsigned long long>(outputFrame),
                ce::dx12_overlay_policy::FFXFrameOverlayOwnerName(frameOwner.owner), ownershipGranted ? 1 : 0,
                logCount + 1);
        }
    }
    ce::dx12_ffx_suspend_overlay::RenderRequest request = {};
    request.proxySwapChain = g_TopmostBatchSwapChain;
    request.presentationQueue = queue;
    request.targetState = D3D12_RESOURCE_STATE_PRESENT;
    request.renderOverlay = renderOverlay;
    request.applyPostProcess = renderOverlay;
    const bool frameAttributed = frameOwner.owner != ce::dx12_overlay_policy::FFXFrameOverlayOwner::kUnknown;
    ce::dx12_ffx_suspend_overlay::OutputRequest copyPaint;
    if (renderOverlay) {
        request.graphOutput = NextGraphOutput();
        // While overlays draw in the Present chain, this batch only finishes the picture and carries the route's
        // marker; the overlay follows them (dx12_hook_fsr_layer_order.h).
        const DX12FsrOverlayPlacement placement = DX12_PlaceFsrFinalBatchOverlay(
            {g_TopmostBatchSwapChain, queue, hdr, frameAttributed, request.graphOutput});
        request.overlayAtPresent = placement.atPresent;
        request.renderOverlay = !placement.atPresent;
        submitContext.copy.allowed = !placement.copyAtPresent;
        if (placement.paintCopy) {
            copyPaint.swapChain = g_TopmostBatchSwapChain;
            copyPaint.queue = queue;
            copyPaint.hdr = hdr;
            copyPaint.graphOutput = request.graphOutput;
            submitContext.copy.paint = &copyPaint;
        }
    }
    request.routeName = request.renderOverlay      ? "no-callback-fsr-topmost-same-batch"
                        : request.overlayAtPresent ? "no-callback-fsr-topmost-at-present"
                                                   : "no-callback-fsr-topmost-activation-probe";
    request.submitPreparedCommandLists = &SubmitOverlayInsideObservedBatch;
    const auto* captureShm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const auto captureConfig = GetActiveDX12OverlayConfig(g_IPC ? g_IPC->GetSharedMem() : nullptr);
    request.separatePostProcess = captureShm && g_IPC->IsRecording() &&
        (!captureConfig.showOverlay || !captureConfig.captureIncludeOverlay);
    request.inlineCompletionMarker = true;
    request.embeddedInExistingBatch = true;
    request.hdr = hdr;
    const bool rendered = ce::dx12_ffx_suspend_overlay::Render(request);
    if (!rendered || !submitContext.submitted) {
        static std::atomic<int> s_appendRefusedLogCount{0};
        const int logCount = s_appendRefusedLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 20 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: No-callback FSR topmost same-batch append REFUSED "
                "(queue=%p sc=%p callSite=%p ordinal=%u stable=%u lists=%u submitted=%d log=%d); "
                "the UI-resource route remains the visibility fallback",
                queue, g_TopmostBatchSwapChain, callSite, currentOrdinal, stableFrames, commandListCount,
                submitContext.submitted ? 1 : 0, logCount + 1);
        }
        return false;
    }

    if (!renderOverlay) {
        // This callback fallback may become live several seconds after FSR activation. Build its immutable DX12
        // backend during the initial no-callback transition instead of synchronously creating PSOs, 32 upload
        // buffers, and font resources on the later steady-state callback output.
        DX12_PrewarmFFXPresentCallbackOverlayAdapter(g_TopmostBatchSwapChain, queue);
    }

    t_PresenterFrameTrace.appendSucceeded = true;
    t_PresenterFrameTrace.overlayDrawn = request.renderOverlay;
    const uint64_t submitCount = g_TopmostBatchSubmitCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (submitCount <= 10 || (submitCount % 300) == 0) {
        HookLogImportant(
            "[OVERLAY LAYER] CE appended a %s to the stable final foreign/runtime ECL batch under no-callback FSR "
            "(sc=%p queue=%p callSite=%p ordinal=%u lists=%u submit=%llu) — same ExecuteCommandLists call, "
            "inline GPU completion marker, no queue Signal%s",
            request.renderOverlay      ? "topmost overlay"
            : request.overlayAtPresent ? "marker"
                                       : "marker-only activation probe",
            g_TopmostBatchSwapChain, queue, callSite, currentOrdinal, commandListCount,
            static_cast<unsigned long long>(submitCount),
            request.renderOverlay      ? "; CE is the last layer unless the Present chain draws"
            : request.overlayAtPresent ? "; the overlay follows the Present chain's overlays"
                                       : "; UI baseline remains sole owner");
    }
    if (request.renderOverlay)
        NoteDX12OverlayRendered(DX12OverlayRenderRoute::kBelowForeignChainRuntimeOwnedFSR, frameAttributed);
    return true;
}

void DX12_NoteNoCallbackFSRTopmostDrawnAtPresent() {
    t_PresenterFrameTrace.overlayDrawn = true;
}

void DX12_ObserveNoCallbackFSRTopmostPresent(IDXGISwapChain* swapChain, bool routeEligible,
                                             const void* presentOriginatorFrame) {
    dx12_hook_g_SharedCaptureD3D12.RefreshEmbeddedCopies();
    // Before the route lock: a registry change resolves the owner through the queue's proxies (COM calls).
    static const DX12FFXPresentation s_noPresentation = {};
    const DX12FFXPresentation& presentation =
        routeEligible ? DX12_RefreshFFXPresentation(swapChain, presentOriginatorFrame) : s_noPresentation;
    ID3D12CommandQueue* const ownerQueue = presentation.ownerQueue;
    std::lock_guard<std::recursive_mutex> lock(g_TopmostBatchMutex);
    const bool traceUsable = !t_PresenterFrameTrace.overflow && t_PresenterFrameTrace.count != 0;
    ce::dx12_overlay_policy::PresenterImages runtimeOnly;
    const bool runtimeImageKnown = DX12_CurrentFFXPresenterImages(/*includeNested=*/false, &runtimeOnly);
    const uintptr_t runtimeBase = runtimeOnly.runtimeBase;
    const uintptr_t runtimeEnd = runtimeOnly.runtimeEnd;
    ce::dx12_overlay_policy::FinalECLBatchSignature observed = {};
    size_t anchorIndex = t_PresenterFrameTrace.count;
    uintptr_t runtimePresentSite = 0;
    size_t relayedBatches = 0;
    size_t nestedBatches = 0;
    if (routeEligible && swapChain && traceUsable) {
        std::array<ce::dx12_overlay_policy::PresenterBatch, kMaxObservedECLBatches> batches = {};
        for (size_t i = 0; i < t_PresenterFrameTrace.count; ++i) {
            const ObservedECLBatch& batch = (*t_ObservedBatches)[i];
            batches[i] = {batch.callSite, reinterpret_cast<uintptr_t>(batch.queue),
                          runtimeImageKnown && IsInRuntimeImage(batch.callSite, runtimeBase, runtimeEnd),
                          batch.relayed, ownerQueue != nullptr && batch.queue == ownerQueue, batch.fromNestedPresenter};
            relayedBatches += batch.relayed ? 1 : 0;
            nestedBatches += batch.fromNestedPresenter ? 1 : 0;
        }
        runtimePresentSite = t_PresenterFrameTrace.relayedBatchSeen && runtimeImageKnown
                                 ? DX12_FindNearestFFXPresenterFrame(runtimeOnly).address
                                 : 0;
        observed = ce::dx12_overlay_policy::ChooseTopmostAnchorBatch(
            batches.data(), t_PresenterFrameTrace.count, runtimeImageKnown, runtimePresentSite, &anchorIndex,
            presentation.nestedPresentSite);
    }
    if (runtimePresentSite != 0)
        t_LastRuntimePresentSite = runtimePresentSite;
    const bool anchorFound = ce::dx12_overlay_policy::IsValidFinalECLBatchSignature(observed);
    if (!routeEligible || !swapChain || !traceUsable || !anchorFound) {
        if (routeEligible && swapChain) {
            static ce::log_meter::ChangeGate s_unusableTraceLog;
            uint64_t key = ce::log_meter::FieldKey(
                swapChain, t_PresenterFrameTrace.count, t_PresenterFrameTrace.overflow, runtimePresentSite, runtimeBase);
            for (size_t i = 0; i < t_PresenterFrameTrace.count; ++i) {
                const auto& batch = (*t_ObservedBatches)[i];
                ce::log_meter::MixFieldBytes(key, batch.callSite);
                ce::log_meter::MixFieldBytes(key, batch.queue);
                ce::log_meter::MixFieldBytes(key, batch.relayed);
            }
            ce::log_meter::MixFieldBytes(key, ownerQueue);
            ce::log_meter::MixFieldBytes(key, presentation.nestedPresentSite);
            static std::atomic<uint32_t> s_unusableTraceChanges{0};
            const auto verdict = s_unusableTraceLog.Observe(key);
            if (verdict && ce::log_meter::ShouldLogCadence(
                    s_unusableTraceChanges.fetch_add(1, std::memory_order_relaxed) + 1, 10, 300)) {
                // presentSite=0 with relayed batches: the runtime's Present call was not found on this stack, so
                // its relayed batches cannot be told apart from the Present chain's.
                char nestedSite[MAX_PATH + 32] = "none";
                if (presentation.nestedPresentSite != 0)
                    DX12_DescribeCodeAddress(presentation.nestedPresentSite, nestedSite, sizeof(nestedSite));
                HookLogImportant(
                    "DX12: No-callback FSR final-batch trace unusable (sc=%p batches=%zu overflow=%d "
                    "anchor=%d relayed=%zu nested=%zu presentSite=%p nestedPresentSite=%s runtimeImage=%p "
                    "ownerQueue=%p)%s; proxy overlay baseline remains active",
                    swapChain, t_PresenterFrameTrace.count, t_PresenterFrameTrace.overflow ? 1 : 0,
                    anchorFound ? 1 : 0, relayedBatches, nestedBatches, reinterpret_cast<void*>(runtimePresentSite),
                    nestedSite, reinterpret_cast<void*>(runtimeBase), ownerQueue,
                    ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
                // Keep the actual sites and queues: counts alone cannot distinguish a nested presenter from a
                // missed queue-proxy return address. Never include the full per-output stack in the log.
                const size_t reported = std::min(t_PresenterFrameTrace.count, size_t{8});
                for (size_t i = 0; i < reported; ++i) {
                    const auto& batch = (*t_ObservedBatches)[i];
                    char site[MAX_PATH + 32] = {};
                    char submitter[MAX_PATH + 32] = {};
                    DX12_DescribeCodeAddress(batch.callSite, site, sizeof(site));
                    DX12_DescribeCodeAddress(batch.immediateSite, submitter, sizeof(submitter));
                    HookLogImportant(
                        "DX12: No-callback FSR batch %zu/%zu site=%s submitter=%s queue=%p owner=%d relayed=%d "
                        "runtime=%d nested=%d",
                        i + 1, t_PresenterFrameTrace.count, site, submitter, batch.queue,
                        ownerQueue != nullptr && batch.queue == ownerQueue ? 1 : 0, batch.relayed ? 1 : 0,
                        runtimeImageKnown && IsInRuntimeImage(batch.callSite, runtimeBase, runtimeEnd) ? 1 : 0,
                        batch.fromNestedPresenter ? 1 : 0);
                }
            }
        }
        g_TopmostBatchRouteReady.store(false, std::memory_order_release);
        g_TargetStableFrames.store(0, std::memory_order_release);
        g_TargetCallSite.store(0, std::memory_order_release);
        g_TargetQueueIdentity.store(0, std::memory_order_release);
        g_TargetOrdinal.store(0, std::memory_order_release);
        g_TargetPresenterThreadId.store(0, std::memory_order_release);
        g_PreviousPresentAppendSucceeded.store(false, std::memory_order_release);
        g_TopmostBatchOwnershipGranted.store(false, std::memory_order_release);
        g_LastObservedSignature = {};
        if (!routeEligible || !swapChain) {
            ReplaceRetainedPresentationObjects(nullptr, nullptr);
        }
        NotePresentedOutput(CurrentOutputAttribution(&t_PresentedOutput));
        ResetPresenterFrameTrace();
        return;
    }

    auto* const anchorQueue = reinterpret_cast<ID3D12CommandQueue*>(observed.queueIdentity);
    const size_t batchesAfterAnchor = t_PresenterFrameTrace.count - anchorIndex - 1;
    const bool presentationChanged = ce::dx12_overlay_policy::IsNewTopmostPresentation(
        swapChain != g_TopmostBatchSwapChain, anchorQueue != g_TopmostBatchQueue,
        g_TargetPresenterThreadId.load(std::memory_order_acquire) != GetCurrentThreadId());
    // Present-chain overlays draw above CE's overlay while they submit after the runtime's batch; one line per edge.
    static std::atomic<bool> s_layersAboveAnchor{false};
    static std::atomic<uint32_t> s_layersAboveAnchorEdges{0};
    if (s_layersAboveAnchor.exchange(batchesAfterAnchor != 0, std::memory_order_relaxed) != (batchesAfterAnchor != 0) &&
        ce::log_meter::ShouldLogCadence(s_layersAboveAnchorEdges.fetch_add(1, std::memory_order_relaxed) + 1, 20,
                                        300)) {
        HookLogImportant(
            "[OVERLAY LAYER] No-callback FSR: %zu submission(s) now follow the runtime's last batch on its presenter "
            "(sc=%p callSite=%p) — %s",
            batchesAfterAnchor, swapChain, reinterpret_cast<void*>(observed.callSite),
            batchesAfterAnchor != 0 ? "Present-chain overlays draw; CE's overlay moves behind them, to the Present"
                                    : "nothing draws after the runtime any more");
    }
    const ce::dx12_overlay_policy::FinalECLBatchSignature previousSignature =
        presentationChanged ? ce::dx12_overlay_policy::FinalECLBatchSignature{} : g_LastObservedSignature;
    const uint32_t previousStableFrames =
        presentationChanged ? 0 : g_TargetStableFrames.load(std::memory_order_relaxed);
    const bool sameSignature = ce::dx12_overlay_policy::SameFinalECLBatchSignature(
        previousSignature, observed);
    const uint32_t stableFrames = ce::dx12_overlay_policy::AdvanceFinalECLBatchSignatureStability(
        previousSignature, previousStableFrames, observed);
    g_LastObservedSignature = observed;
    ReplaceRetainedPresentationObjects(swapChain, anchorQueue);
    g_TargetCallSite.store(observed.callSite, std::memory_order_release);
    g_TargetQueueIdentity.store(observed.queueIdentity, std::memory_order_release);
    g_TargetOrdinal.store(observed.ordinal, std::memory_order_release);
    g_TargetStableFrames.store(stableFrames, std::memory_order_release);
    g_TargetPresenterThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    g_TopmostBatchRouteReady.store(stableFrames >= 2, std::memory_order_release);
    g_PreviousPresentAppendSucceeded.store(t_PresenterFrameTrace.appendSucceeded, std::memory_order_release);
    if (presentationChanged || !sameSignature || !t_PresenterFrameTrace.appendSucceeded) {
        ce::dx12_ffx_suspend_overlay::ResetInlineCompletionProof(g_TopmostBatchSwapChain);
        g_TopmostBatchOwnershipGranted.store(false, std::memory_order_release);
    }

    if (!sameSignature || stableFrames == 2) {
        static std::atomic<uint32_t> s_signatureLogs{0};
        if (ce::log_meter::ShouldLogCadence(s_signatureLogs.fetch_add(1, std::memory_order_relaxed) + 1, 40, 300)) {
            HookLogImportant(
                "DX12: No-callback FSR final ECL batch signature %s "
                "(sc=%p queue=%p callSite=%p ordinal=%u observedBatches=%zu after=%zu anchor=%s tid=0x%04lX "
                "stable=%u appended=%d) — "
                "topmost append requires two identical consecutive Presents",
                stableFrames >= 2 ? "STABLE" : "learning", swapChain, anchorQueue,
                reinterpret_cast<void*>(observed.callSite), observed.ordinal, t_PresenterFrameTrace.count,
                batchesAfterAnchor,
                (*t_ObservedBatches)[anchorIndex].fromNestedPresenter ? "nested-presenter"
                : (*t_ObservedBatches)[anchorIndex].relayed           ? "runtime-via-queue-proxy"
                : runtimeImageKnown                                            ? "runtime-image"
                                                                               : "last-batch",
                static_cast<unsigned long>(GetCurrentThreadId()), stableFrames,
                t_PresenterFrameTrace.appendSucceeded ? 1 : 0);
        }
    }
    NotePresentedOutput(OutputAttributionForBatch(anchorIndex, &t_PresentedOutput));
    ResetPresenterFrameTrace();
}

int DX12_DescribeOverlaySubmissionForValidationMessage(char* out, size_t size) {
    if (!out || size == 0) {
        return 0;
    }
    // Thread-local state and atomics only: a validation message can arrive inside any CE call on this thread,
    // the topmost route's own append included, and another thread may hold any CE lock meanwhile.
    const char* reason = dx12_hook_s_insideCEOverlayECLDepth > 0 ? dx12_hook_s_insideCEOverlayECLReason : nullptr;
    return std::snprintf(
        out, size,
        "ceSubmission=%s insideECL=%d proxyPrework=%d ceQueue=%p topmost(queue=%p callSite=%p ordinal=%u stable=%u "
        "ready=%d granted=%d presenterTid=%lu thisTid=%lu)",
        reason ? reason : "none", dx12_hook_s_insideECL ? 1 : 0, DX12_IsCurrentThreadInsideFFXProxyPresentPrework() ? 1 : 0,
        static_cast<void*>(g_CommandQueue.load(std::memory_order_acquire)),
        reinterpret_cast<void*>(g_TargetQueueIdentity.load(std::memory_order_acquire)),
        reinterpret_cast<void*>(g_TargetCallSite.load(std::memory_order_acquire)),
        g_TargetOrdinal.load(std::memory_order_acquire), g_TargetStableFrames.load(std::memory_order_acquire),
        g_TopmostBatchRouteReady.load(std::memory_order_acquire) ? 1 : 0,
        g_TopmostBatchOwnershipGranted.load(std::memory_order_acquire) ? 1 : 0,
        static_cast<unsigned long>(g_TargetPresenterThreadId.load(std::memory_order_acquire)),
        static_cast<unsigned long>(GetCurrentThreadId()));
}

#ifdef CE_FLOW_TEST
// The FG flow harness's debug-layer callback: what CE was submitting when the message arrived.
extern "C" __declspec(dllexport) int CEFlow_DescribeD3D12OverlaySubmission(char* out, int size) {
    return size > 0 ? DX12_DescribeOverlaySubmissionForValidationMessage(out, static_cast<size_t>(size)) : 0;
}
#endif

bool DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership() {
    std::lock_guard<std::recursive_mutex> lock(g_TopmostBatchMutex);
    // Unknown before the proxy prework ran (no game-thread identity to compare): the learned thread decides alone.
    const DWORD gameThread = DX12_GetFFXProxyPresentThreadId();
    const bool presentedOffTheGameThread =
        gameThread == 0 || g_TargetPresenterThreadId.load(std::memory_order_acquire) != gameThread;
    return ce::dx12_overlay_policy::HasCompletedNoCallbackTopmostActivation(
        g_TopmostBatchRouteReady.load(std::memory_order_acquire),
        g_PreviousPresentAppendSucceeded.load(std::memory_order_acquire),
        g_TopmostBatchSwapChain &&
            ce::dx12_ffx_suspend_overlay::HasCompletedInlineRender(g_TopmostBatchSwapChain),
        presentedOffTheGameThread);
}

bool DX12_IsNoCallbackFSRFinalOutputCaptureAvailable() {
    return (DX12_IsNativeFSRInternalNoCallbackCompositionActive() || DX12_IsFFXComposingFrameOwnedByTopmost()) &&
           g_TopmostBatchRouteReady.load(std::memory_order_acquire) &&
           !dx12_hook_g_DeviceRemoved.load(std::memory_order_acquire);
}

bool DX12_IsNoCallbackFSRTopmostBatchActive() {
    return g_TopmostBatchOwnershipGranted.load(std::memory_order_acquire) &&
           DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership();
}

bool DX12_SetNoCallbackFSRTopmostBatchOwnership(bool ownsOverlay, const char* reason) {
    std::lock_guard<std::recursive_mutex> lock(g_TopmostBatchMutex);
    const bool grant = ce::dx12_overlay_policy::ShouldGrantNoCallbackTopmostOwnership(
        DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership(), ownsOverlay);
    const bool previous = g_TopmostBatchOwnershipGranted.exchange(grant, std::memory_order_acq_rel);
    if (previous != grant) {
        // A final batch whose signature alternates flips the proof per frame: the edges are counted, not all logged.
        static std::atomic<uint32_t> s_ownershipEdges{0};
        const uint32_t edges = s_ownershipEdges.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(edges, 20, 300)) {
            HookLogImportant(
                "[OVERLAY LAYER] No-callback FSR final-batch overlay ownership %s (%s, edge #%u) — "
                "the marker-only proof and UI-baseline retirement prevent transition double blending",
                grant ? "GRANTED" : "REVOKED", reason && reason[0] ? reason : "unspecified", edges);
        }
    }
    return grant;
}

void DX12_ClearNoCallbackFSRTopmostBatch(const char* reason) {
    std::lock_guard<std::recursive_mutex> lock(g_TopmostBatchMutex);
    g_TopmostClearAfterFrame.store(0, std::memory_order_release);
    const bool hadState = g_TopmostBatchSwapChain || g_TopmostBatchRouteReady.load(std::memory_order_relaxed);
    g_TopmostBatchRouteReady.store(false, std::memory_order_release);
    g_TargetCallSite.store(0, std::memory_order_release);
    g_TargetQueueIdentity.store(0, std::memory_order_release);
    g_TargetOrdinal.store(0, std::memory_order_release);
    g_TargetStableFrames.store(0, std::memory_order_release);
    g_TargetPresenterThreadId.store(0, std::memory_order_release);
    g_PreviousPresentAppendSucceeded.store(false, std::memory_order_release);
    g_TopmostBatchOwnershipGranted.store(false, std::memory_order_release);
    g_LastObservedSignature = {};
    ReplaceRetainedPresentationObjects(nullptr, nullptr);
    ResetPresenterFrameTrace();
    if (hadState) {
        HookLogImportant("DX12: Cleared no-callback FSR topmost same-batch state (%s)",
                         reason && reason[0] ? reason : "unspecified");
    }
}

uint64_t DX12_BeginFFXProxyFrame() {
    return g_FFXProxyFrame.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void DX12_BeginFFXProxyForward(uint64_t frame) {
    // A passthrough frame presents on this thread: its trace starts with AMD's submissions for it.
    ResetPresenterFrameTrace();
    t_FFXForwardFrame = frame;
    t_FFXForwardBoundaryNoted = false;
}

void DX12_EndFFXProxyForward(uint64_t frame) {
    if (!t_FFXForwardBoundaryNoted) {
        AdvanceFFXComposingFrame(frame, /*atFirstSubmission=*/false);
    }
    t_FFXForwardFrame = 0;
    t_FFXForwardBoundaryNoted = false;
}

void DX12_RecordFFXFrameOverlayOwner(uint64_t frame, ce::dx12_overlay_policy::FFXFrameOwnerRecord record) {
    g_FFXFrameOwners.Record(frame, record);
    // One line per owner change (UI baseline <-> topmost); steady frames are silent.
    static std::atomic<uint32_t> s_lastOwner{0xFFFFFFFFu};
    const uint32_t owner = static_cast<uint32_t>(record.owner);
    if (s_lastOwner.exchange(owner, std::memory_order_relaxed) != owner) {
        HookLogImportant(
            "[OVERLAY LAYER] AMD FG frame %llu overlay owner -> %s (composing=%llu) — its outputs are drawn and "
            "judged by this owner",
            static_cast<unsigned long long>(frame), ce::dx12_overlay_policy::FFXFrameOverlayOwnerName(record.owner),
            static_cast<unsigned long long>(g_FFXComposingFrame.Current()));
    }
}

bool DX12_TakeFFXOutputAttribution(DX12FFXOutputAttribution* out) {
    if (!t_PresentedOutputValid || !out) {
        return false;
    }
    *out = t_PresentedOutput;
    t_PresentedOutputValid = false;
    return true;
}

#ifdef CE_FLOW_TEST
bool DX12_TakeFFXOutputAttributionForValidation(DX12FFXOutputAttribution* out) {
    if (!t_ValidationOutputValid || !out) {
        return false;
    }
    *out = t_ValidationOutput;
    t_ValidationOutputValid = false;
    return true;
}
#endif

bool DX12_IsFFXComposingFrameOwnedByTopmost() {
    // Only while the route's FFX presentation lives: its teardown presents every scheduled output first.
    return g_TopmostBatchRouteTracked.load(std::memory_order_acquire) &&
           FrameOwnedByTopmost(g_FFXComposingFrame.Current());
}

// A routing change made by the game's ffxConfigure for its next frame: AMD composes the frames presented before it
// with the routing they were scheduled with, so a frame the topmost route owns keeps it until all of its outputs were
// presented (ShouldRetireKeptTopmostRoute). Clearing at once left the last FSR FG frame's real output without any overlay
// (FG flow test FlowFSR, FSR disable edge: the configure for frame N+1 ran before AMD composed frame N's).
void DX12_ClearNoCallbackFSRTopmostBatchAfterComposedFrames(const char* reason) {
    const uint64_t lastFrame = g_FFXProxyFrame.load(std::memory_order_acquire);
    // AMD composes at most a frame or two behind the game; the owner ring remembers 16.
    const uint64_t firstFrame = std::max(g_FFXComposingFrame.Current(), lastFrame > 15 ? lastFrame - 15 : 1);
    bool inFlightTopmostFrame = false;
    for (uint64_t frame = firstFrame; frame != 0 && frame <= lastFrame; ++frame) {
        inFlightTopmostFrame = inFlightTopmostFrame || FrameOwnedByTopmost(frame);
    }
    if (!inFlightTopmostFrame) {
        DX12_ClearNoCallbackFSRTopmostBatch(reason);
        return;
    }
    g_TopmostClearReason.store(reason, std::memory_order_release);
    g_TopmostClearAfterFrame.store(lastFrame, std::memory_order_release);
    HookLogImportant(
        "DX12: No-callback FSR topmost route kept for AMD frames up to %llu (composing %llu) after a routing change "
        "(%s) - retired once their outputs were presented",
        static_cast<unsigned long long>(lastFrame), static_cast<unsigned long long>(g_FFXComposingFrame.Current()),
        reason ? reason : "unspecified");
}

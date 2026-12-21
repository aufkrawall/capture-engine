#include "dx12_hook_internal.h"
#include "dx12_device_identity.h"
#include "hook/runtime/hook_clock.h"

#include "common/ipc/inject_transport_snapshot.h"
#include "common/logging/log_meter.h"

namespace {

// The module a COM interface's vtable lives in: who implements this view of the device.
void DescribeInterfaceOwner(ID3D12Object* object, char* out, size_t outSize) {
    snprintf(out, outSize, "unknown");
    HMODULE owner = nullptr;
    if (!object || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       *reinterpret_cast<LPCSTR*>(object), &owner)) {
        return;
    }
    char path[MAX_PATH]{};
    if (GetModuleFileNameA(owner, path, MAX_PATH) == 0)
        return;
    const char* name = strrchr(path, '\\');
    snprintf(out, outSize, "%s", name ? name + 1 : path);
}

void LogDX12ScreenshotQueueFailure(const char* stage, HRESULT hr, IDXGISwapChain* swapChain,
                                   ID3D12CommandQueue* queue) {
    static std::atomic<uint64_t> s_failureCount{0};
    const uint64_t count = s_failureCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 20 || (count % 200) == 0) {
        HookLogImportant("DX12: Screenshot producer failed at %s hr=0x%08X (sc=%p queue=%p failure=%llu)",
                         stage ? stage : "unknown", static_cast<unsigned>(hr), swapChain, queue,
                         static_cast<unsigned long long>(count));
    }
}

}  // namespace

bool DX12_ScreenshotDevicesAreOneDevice(ID3D12Device* resourceDevice, ID3D12Device* queueDevice, const char* route) {
    const auto relation = ce::dx12_device_identity::Compare(resourceDevice, queueDevice);
    if (relation != ce::dx12_device_identity::Relation::kSameObject) {
        static ce::log_meter::ChangeGate gate;
        if (const auto verdict = gate.Observe(ce::log_meter::FieldKey(resourceDevice, queueDevice),
                                              static_cast<uint64_t>(relation))) {
            char resourceOwner[MAX_PATH]{};
            char queueOwner[MAX_PATH]{};
            DescribeInterfaceOwner(resourceDevice, resourceOwner, sizeof(resourceOwner));
            DescribeInterfaceOwner(queueDevice, queueOwner, sizeof(queueOwner));
            HookLogImportant("DX12: %s screenshot sees two device interfaces: %s (resource=%p from %s, queue=%p from "
                             "%s)%s",
                             route, ce::dx12_device_identity::Describe(relation), resourceDevice, resourceOwner,
                             queueDevice, queueOwner, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
    return ce::dx12_device_identity::IsOneDevice(relation);
}

// True while the PostSL callback draws the overlay for this Present. That
// callback runs before ProcessFrame in the same Present, so it owns the ordering
// for both screenshot variants: the overlay-free copy has to be submitted ahead
// of the overlay list there, and the overlay-included copy after it.
bool PostSLOwnsThisFramesOverlayDraw(const OverlayConfig& cfg) {
    return ce::dx12_overlay_policy::ShouldPostSLOwnScreenshotOrdering(
        cfg.showOverlay, g_PostSLLifecycle.RouteActive(),
        g_PostSLLifecycle.RouteConfirmed(),
        DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire),
        DXGIShared::IsPostSLFinalOutputPresentCallback(), DXGIShared::WasPostSLOffKeepAlivePrePresentDrawn());
}

void CaptureRequestedDX12Screenshot(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId,
                                    ID3D12CommandQueue* queueOverride) {
    if (!shm || requestId == 0 || GetPendingScreenshotRequestId(shm) != requestId)
        return;

    ComPtr<ID3D12CommandQueue> queue;
    if (queueOverride) {
        queue = queueOverride;
    } else {
        std::lock_guard<std::recursive_mutex> lock(g_CommandQueueMutex);
        queue = g_CommandQueue.load(std::memory_order_acquire);
    }

    bool queued = false;
    const char* failureStage = "missing swapchain or queue";
    HRESULT failureHr = E_POINTER;
    ComPtr<IDXGISwapChain3> swapChain3;
    if (swapChain && queue) {
        failureStage = "IDXGISwapChain3 query";
        failureHr = swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3));
    }
    ComPtr<ID3D12Resource> backBuffer;
    UINT backBufferIndex = 0;
    if (SUCCEEDED(failureHr) && swapChain3) {
        backBufferIndex = swapChain3->GetCurrentBackBufferIndex();
        failureStage = "backbuffer query";
        failureHr = swapChain3->GetBuffer(backBufferIndex, IID_PPV_ARGS(&backBuffer));
    }
    ComPtr<ID3D12Device> backBufferDevice;
    if (SUCCEEDED(failureHr) && backBuffer) {
        failureStage = "backbuffer device query";
        failureHr = backBuffer->GetDevice(IID_PPV_ARGS(&backBufferDevice));
    }
    ComPtr<ID3D12Device> queueDevice;
    if (SUCCEEDED(failureHr) && backBufferDevice) {
        failureStage = "queue device query";
        failureHr = queue->GetDevice(IID_PPV_ARGS(&queueDevice));
    }
    if (SUCCEEDED(failureHr) && !DX12_ScreenshotDevicesAreOneDevice(backBufferDevice.Get(), queueDevice.Get(), "D3D12")) {
        failureStage = "swapchain/queue device identity";
        failureHr = E_INVALIDARG;
    }
    if (SUCCEEDED(failureHr)) {
        const D3D12_RESOURCE_DESC resourceDesc = backBuffer->GetDesc();
        const auto presentation = DXGIShared::ResolveSwapChainPresentationContract(swapChain, resourceDesc.Format);
        failureStage = "asynchronous readback submission";
        // The readback's command list goes to this queue, so it comes from the device view this queue belongs to.
        queued = SaveDX12TextureAsScreenshotRaw(queueDevice.Get(), queue.Get(), backBuffer.Get(), shm, requestId,
                                                presentation);
        if (queued) {
            HookLogImportant("DX12: Screenshot request %llu read from back buffer %u (sc=%p queue=%p encoding=%s%s)",
                             static_cast<unsigned long long>(requestId), backBufferIndex, swapChain, queue.Get(),
                             ce::presentation_color::Describe(presentation.encoding),
                             presentation.colorSpaceUnknown ? " colorSpace=unknown" : "");
        } else {
            failureHr = E_FAIL;
        }
    }

    if (!queued && GetPendingScreenshotRequestId(shm) == requestId) {
        LogDX12ScreenshotQueueFailure(failureStage, failureHr, swapChain, queue.Get());
        CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
    }
}


namespace {

// Guarded by dx12_hook_g_DX12CaptureMutex. Initialize() closes the previous generation's shared handles right
// before creating new ones, so the new handles can carry the old numeric values.
uint32_t g_TransportGeneration = 0;
SharedMemoryLayout* g_TransportGenerationShm = nullptr;

// What a held copy publishes once CE's own overlay is drawn onto it (DX12_ReleaseHeldCapture). Guarded by
// dx12_hook_g_DX12CaptureMutex; `frameNumber` pairs it with the copy SharedCaptureD3D12 hands over.
struct HeldPublication {
    bool pending = false;
    // DX12CaptureHandoff::kHoldForPresentSite: adopted by that site's capture, never published on its own.
    bool forPresentSite = false;
    // CE's overlay pass draws onto it: never a copy whose capture excludes CE's overlay, which that capture may
    // publish before the overlay's list runs.
    bool wantsOwnOverlay = false;
    SharedMemoryLayout* shm = nullptr;
    const void* swapChain = nullptr;  // for the log only
    const void* swapChainKey = nullptr;  // COM identity, matched by the adopting capture
    int64_t sourceTimestampQpc = 0;
    uint32_t transportGeneration = 0;
    UINT bbIdx = 0;
    UINT frameNumber = 0;
};
HeldPublication g_HeldPublication;
std::atomic<DWORD> g_HeldCaptureThread{0};
std::atomic<bool> g_HeldCaptureOverlayRecorded{false};
// A copy made inside a runtime's composition batch, waiting for the Present that shows it (DX12_PublishCaptureAtPresent).
// Guarded by dx12_hook_g_DX12CaptureMutex.
struct PresentPendingPublication {
    bool pending = false;
    SharedMemoryLayout* shm = nullptr;
    SharedFrameDescriptor desc{};
    int64_t copyTimestampQpc = 0;
    uint32_t transportGeneration = 0;
    UINT bbIdx = 0;
    DWORD thread = 0;
};
PresentPendingPublication g_PresentPending;
std::atomic<bool> g_AnyPresentPending{false};

// A copy held for the Present site's capture: read before the capture mutex by every capture that might adopt it.
std::atomic<bool> g_HeldForPresentSite{false};
std::atomic<bool> g_HeldWantsOwnOverlay{false};

// The ring write every published copy ends in, under dx12_hook_g_DX12CaptureMutex (the ring has one producer).
bool PublishFrameToRing(SharedMemoryLayout* shm, const SharedFrameDescriptor& desc, int64_t sourceTimestampQpc,
                        const FrameCaptureMetadata* metadata, uint32_t transportGeneration, UINT bbIdx) {
    for (UINT i = 0; i < SharedCaptureD3D12::kSharedTextureCount; ++i) {
        shm->SetSharedHandle(static_cast<int>(i), (uint64_t)dx12_hook_g_SharedCaptureD3D12.GetSharedHandle((int)i));
    }
    shm->SetFenceShareHandle((uint64_t)dx12_hook_g_SharedCaptureD3D12.GetFenceShareHandle());
    shm->SetWidth(desc.width);
    shm->SetHeight(desc.height);
    shm->SetFormat(desc.format);

    uint32_t wIdx = shm->frameRing.writeIndex.load(std::memory_order_acquire);
    uint32_t rIdx = shm->frameRing.readIndex.load(std::memory_order_acquire);
    if ((uint32_t)(wIdx - rIdx) >= (uint32_t)FRAME_RING_SIZE) {
        shm->frameRing.droppedFrames.fetch_add(1, std::memory_order_relaxed);
        shm->runtimeState.injectProducerMetadataFullDrops.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const bool ringWasEmpty = wIdx == shm->frameRing.ingestIndex.load(std::memory_order_acquire);
    FrameSlot& slot = shm->frameRing.slots[wIdx % FRAME_RING_SIZE];
    slot.fenceValue = desc.fenceValue;
    slot.timestamp = sourceTimestampQpc;
    slot.displayTimingSequence = metadata ? metadata->displayTimingSequence : 0;
    slot.frameIndex = desc.frameNumber;
    slot.textureIndex = desc.textureIndex;
    slot.sourcePid = GetCurrentProcessId();
    slot.captureFlags = metadata ? metadata->captureFlags : SHARED_FRAME_CAPTURE_NONE;
    slot.displayTimingGeneration = metadata ? metadata->displayTimingGeneration : 0;
    slot.transportGeneration = transportGeneration;
    std::atomic_thread_fence(std::memory_order_release);
    slot.valid.store(1, std::memory_order_release);
    shm->frameRing.writeIndex.store(wIdx + 1, std::memory_order_release);
    if (ringWasEmpty && g_IPC) {
        g_IPC->SignalInjectFrameReady();
    }
    DXGIShared::SetLatestSourceFrameIndex(desc.frameNumber);
    static uint64_t s_lastPublishLineageLogTick = 0;
    uint64_t nowTick = ce::hook_clock::TickCount64();
    if (nowTick - s_lastPublishLineageLogTick >= 1000) {
        HookLog("DX12: Publish frame=%u ring=%u tex=%d fence=%llu ts=%llu bb=%u depth=%u flags=0x%X "
                "displaySequence=%llu/%u", desc.frameNumber, wIdx,
                desc.textureIndex, static_cast<unsigned long long>(desc.fenceValue),
                static_cast<unsigned long long>(desc.presentTime), bbIdx, static_cast<unsigned>(wIdx - rIdx),
                slot.captureFlags, static_cast<unsigned long long>(slot.displayTimingSequence),
                slot.displayTimingGeneration);
        s_lastPublishLineageLogTick = nowTick;
    }
    return true;
}

// The Present site's final-output capture takes the clean copy held before a third-party overlay drew instead of
// copying the back buffer it drew onto: the held slot is signaled on its queue (after CE's overlay, when a pass
// drew there) and published with this capture's timing. False when there was none to adopt for `swapChain`; a copy
// held for another chain or generation is discarded on the way.
bool AdoptHeldCaptureForPresentSite(IDXGISwapChain* swapChain, SharedMemoryLayout* shm,
                                    const FrameCaptureMetadata* metadata) {
    if (!g_HeldForPresentSite.load(std::memory_order_acquire) || !dx12_hook_g_SharedCaptureD3D12.HasHeldFrame())
        return false;
    const bool overlayRecorded = g_HeldCaptureOverlayRecorded.exchange(false, std::memory_order_relaxed);
    SharedFrameDescriptor desc;
    const bool released = dx12_hook_g_SharedCaptureD3D12.ReleaseHeldFrame(&desc);
    std::lock_guard<std::recursive_mutex> capLock(dx12_hook_g_DX12CaptureMutex);
    const HeldPublication publication = g_HeldPublication;
    if (released || !dx12_hook_g_SharedCaptureD3D12.HasHeldFrame()) {
        g_HeldPublication = {};
        g_HeldCaptureThread.store(0, std::memory_order_release);
        g_HeldForPresentSite.store(false, std::memory_order_release);
        g_HeldWantsOwnOverlay.store(false, std::memory_order_release);
    }
    const bool sameChain = publication.swapChainKey == ce::capture::ResolveComIdentityKey(swapChain);
    const bool matches = released && publication.pending && publication.forPresentSite &&
                         publication.frameNumber == desc.frameNumber && sameChain && publication.shm == shm;
    if (!matches || shm->throttleCapture.load(std::memory_order_acquire)) {
        static std::atomic<uint32_t> s_unadopted{0};
        const uint32_t count = s_unadopted.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(count, 5, 300)) {
            HookLogImportant("DX12: Held clean copy not adopted by the final-output capture (released=%d sameChain=%d "
                             "frame=%u/%u throttled=%d count=%u)",
                             released ? 1 : 0, sameChain ? 1 : 0, desc.frameNumber, publication.frameNumber,
                             shm->throttleCapture.load(std::memory_order_relaxed) ? 1 : 0, count);
        }
        return false;
    }
    const int64_t timestampQpc = metadata ? metadata->timestampQpc : 0;
    LARGE_INTEGER now{};
    ce::hook_clock::QueryCounter(&now);
    // The capture this replaces would have stamped its own copy: the output's planned time, or the Present
    // reached after the limiter's wait.
    const int64_t sourceTimestampQpc =
        timestampQpc > 0 ? timestampQpc : g_SharedFpsLimiter.StampPreLimiterCapture(now.QuadPart);
    static ce::log_meter::ChangeGate s_adoptGate;
    if (const auto verdict =
            s_adoptGate.Observe(ce::log_meter::FieldKey(publication.swapChain, overlayRecorded, metadata != nullptr))) {
        HookLogImportant("DX12: Final output recorded from the clean pre-third-party copy (sc=%p ceOverlayDrawn=%d "
                         "metadata=%d)%s",
                         publication.swapChain, overlayRecorded ? 1 : 0, metadata ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    return PublishFrameToRing(shm, desc, sourceTimestampQpc, metadata, publication.transportGeneration,
                              publication.bbIdx);
}

}  // namespace

bool PublishDX12CapturedFrame(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm,
                             ID3D12CommandQueue* captureQueue, bool hasCurrentBackBufferIdx,
                             UINT currentBackBufferIdx, const FrameCaptureMetadata* metadata,
                             ExecuteCommandListsPtr executeCommandLists, bool embeddedCopy,
                             DX12CaptureHandoff handoff) {
if (!pSwapChain || !shm || !captureQueue)
    return false;
// The Present site's own capture of a frame whose clean copy was held for it: that copy is the frame.
if (handoff == DX12CaptureHandoff::kPublish && !embeddedCopy && AdoptHeldCaptureForPresentSite(pSwapChain, shm, metadata))
    return true;
// A copy still held is handed over before the next one is taken: the capture refuses to copy while one is held, and
// its frame belongs before this one.
if (g_HeldCaptureThread.load(std::memory_order_acquire) == GetCurrentThreadId() ||
    g_HeldForPresentSite.load(std::memory_order_acquire))
    DX12_ReleaseHeldCapture(DX12HeldCaptureMoment::kPresentExit,
                            "the next capture began before CE's overlay pass drew onto it");
if (shm->throttleCapture.load(std::memory_order_acquire))
    return false;

DXGI_SWAP_CHAIN_DESC swapChainDesc{};
auto presentationEncoding = ce::presentation_color::Encoding::Unsupported;
if (SUCCEEDED(pSwapChain->GetDesc(&swapChainDesc))) {
    presentationEncoding =
        DXGIShared::ResolveSwapChainPresentationEncoding(pSwapChain, swapChainDesc.BufferDesc.Format);
}
shm->SetIsHDR(ce::presentation_color::IsHDR(presentationEncoding));

std::unique_lock<std::recursive_mutex> capLock(dx12_hook_g_DX12CaptureMutex, std::try_to_lock);
if (!capLock.owns_lock()) {
    shm->runtimeState.injectProducerCaptureLockDrops.fetch_add(1, std::memory_order_relaxed);
    return false;
}
ComPtr<ID3D12Device> queueDevice;
if (embeddedCopy && FAILED(captureQueue->GetDevice(IID_PPV_ARGS(&queueDevice))))
    return false;
ComPtr<ID3D12CommandQueue> outgoingQueue;
if (!embeddedCopy && dx12_hook_g_ExplicitNativeFSROffPendingRuntimeOwnedTeardown.load(std::memory_order_acquire)) {
    // FG OFF is intent for the next source frame. An outgoing callback output
    // retains the exact queue that successfully copied this backbuffer generation.
    outgoingQueue = dx12_hook_g_SharedCaptureD3D12.AcquireBoundCopyQueue(pSwapChain);
    if (outgoingQueue && outgoingQueue.Get() != captureQueue) {
        static ce::log_meter::ChangeGate queueHandoffLog;
        const auto verdict = queueHandoffLog.Observe(ce::log_meter::FieldKey(pSwapChain, outgoingQueue.Get()));
        if (verdict)
            HookLogImportant("DX12: Outgoing FSR capture keeps its proven copy queue (sc=%p selected=%p bound=%p)%s",
                             pSwapChain, captureQueue, outgoingQueue.Get(),
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        captureQueue = outgoingQueue.Get();
    }
}
ID3D12Device* captureDevice = embeddedCopy ? queueDevice.Get() : g_Device.load(std::memory_order_acquire);
// A replacement host's mapping (possibly at the same address) starts at 0; the
// handles below are republished into it every frame, under a generation of ours.
bool captureInitialized = dx12_hook_g_SharedCaptureD3D12.IsInitializedFor(captureDevice, pSwapChain, embeddedCopy);
bool captureRebound = false;
if (!captureInitialized) {
    const auto rebind = dx12_hook_g_SharedCaptureD3D12.TryRebind(captureDevice, pSwapChain, embeddedCopy);
    if (rebind == SharedCaptureD3D12::RebindResult::kDeferredInFlight) {
        return false;
    }
    if (rebind == SharedCaptureD3D12::RebindResult::kRebound) {
        captureInitialized = true;
        captureRebound = true;
    } else if (rebind == SharedCaptureD3D12::RebindResult::kAlreadyBound) {
        captureInitialized = true;
    }
}
const bool newTransportGeneration = ce::ShouldBeginInjectTransportGeneration(
    captureInitialized, g_TransportGenerationShm == shm, shm->GetTransportGeneration(), g_TransportGeneration);
if (newTransportGeneration) {
    // Before Initialize() closes the previous handles, not after: a frame of the
    // outgoing generation that media reads in between must already fail the
    // generation check instead of resolving a reused handle value to a new texture.
    g_TransportGeneration = static_cast<uint32_t>(shm->BeginTransportGeneration());
    g_TransportGenerationShm = shm;
}
if (!captureInitialized && !dx12_hook_g_SharedCaptureD3D12.Initialize(captureDevice, pSwapChain, embeddedCopy)) {
    return false;
}
if (newTransportGeneration) {
    HookLogImportant("DX12: Shared capture initialized for swapchain generation sc=%p device=%p transport=%u",
                     pSwapChain, captureDevice, g_TransportGeneration);
} else if (captureRebound) {
    HookLogImportant("DX12: Shared capture rebound swapchain without reallocating textures "
                     "(sc=%p device=%p embedded=%d transport=%u)",
                     pSwapChain, captureDevice, embeddedCopy ? 1 : 0, g_TransportGeneration);
}

UINT bbIdx = 0;
if (hasCurrentBackBufferIdx) {
    bbIdx = currentBackBufferIdx;
} else {
    IDXGISwapChain3* sc3 = nullptr;
    pSwapChain->QueryInterface(IID_PPV_ARGS(&sc3));
    bbIdx = sc3 ? sc3->GetCurrentBackBufferIndex() : 0;
    if (sc3)
        sc3->Release();
}

const int64_t timestampQpc = metadata ? metadata->timestampQpc : 0;
// Only a plain base-frame copy is held (for CE's overlay, or for the Present site's final-output capture): final
// outputs carry metadata of their own.
const bool holdForOwnOverlay = handoff != DX12CaptureHandoff::kPublish && !metadata && !embeddedCopy;
ScopedCEOverlayECLSubmission captureECLGuard("shared capture command list");
if (!dx12_hook_g_SharedCaptureD3D12.CaptureFrame(captureQueue, pSwapChain, bbIdx, timestampQpc,
                                                 executeCommandLists,
                                                 holdForOwnOverlay ? SharedCaptureD3D12::Handoff::kHeld
                                                                   : SharedCaptureD3D12::Handoff::kImmediate))
    return false;

SharedFrameDescriptor desc;
const bool held = holdForOwnOverlay && dx12_hook_g_SharedCaptureD3D12.PeekHeldFrame(&desc);
if (!held && !dx12_hook_g_SharedCaptureD3D12.GetCurrentFrame(&desc))
    return false;
// A final output carries its planned output time. A base frame copied before the FPS limiter's
// pre-present wait carries the Present it reaches after it (fps_limiter_detail/release_forecast.h).
const int64_t sourceTimestampQpc = timestampQpc > 0 ? static_cast<int64_t>(desc.presentTime)
                                                    : g_SharedFpsLimiter.StampPreLimiterCapture(
                                                          static_cast<int64_t>(desc.presentTime));
if (embeddedCopy && !metadata && !held) {
    // Copied in the runtime's composition batch, ahead of its pacing wait: published by the Present that shows it.
    // One still waiting here met no Present on its thread; it keeps the time it was copied.
    if (g_PresentPending.pending) {
        static std::atomic<uint32_t> s_unpresented{0};
        if (ce::log_meter::ShouldLogCadence(s_unpresented.fetch_add(1, std::memory_order_relaxed) + 1, 5, 600))
            HookLogImportant("DX12: composed output published with its copy time - no Present on its thread "
                             "followed (frame=%u)", g_PresentPending.desc.frameNumber);
        PublishFrameToRing(g_PresentPending.shm, g_PresentPending.desc, g_PresentPending.copyTimestampQpc, nullptr,
                           g_PresentPending.transportGeneration, g_PresentPending.bbIdx);
    }
    g_PresentPending = PresentPendingPublication{true, shm, desc, sourceTimestampQpc, g_TransportGeneration, bbIdx,
                                                 GetCurrentThreadId()};
    g_AnyPresentPending.store(true, std::memory_order_release);
    return true;
}
if (held) {
    g_HeldPublication.pending = true;
    g_HeldPublication.forPresentSite = handoff == DX12CaptureHandoff::kHoldForPresentSite ||
                                       handoff == DX12CaptureHandoff::kHoldForPresentSiteAndOwnOverlay;
    g_HeldPublication.wantsOwnOverlay = handoff != DX12CaptureHandoff::kHoldForPresentSite;
    g_HeldPublication.shm = shm;
    g_HeldPublication.swapChain = pSwapChain;
    g_HeldPublication.swapChainKey = ce::capture::ResolveComIdentityKey(pSwapChain);
    g_HeldPublication.sourceTimestampQpc = sourceTimestampQpc;
    g_HeldPublication.transportGeneration = g_TransportGeneration;
    g_HeldPublication.bbIdx = bbIdx;
    g_HeldPublication.frameNumber = desc.frameNumber;
    g_HeldCaptureOverlayRecorded.store(false, std::memory_order_relaxed);
    g_HeldForPresentSite.store(g_HeldPublication.forPresentSite, std::memory_order_release);
    g_HeldWantsOwnOverlay.store(g_HeldPublication.wantsOwnOverlay, std::memory_order_release);
    g_HeldCaptureThread.store(GetCurrentThreadId(), std::memory_order_release);
    return true;
}
return PublishFrameToRing(shm, desc, sourceTimestampQpc, metadata, g_TransportGeneration, bbIdx);
}

void DX12_PublishCaptureAtPresent() {
    if (!g_AnyPresentPending.load(std::memory_order_acquire))
        return;
    LARGE_INTEGER now{};
    ce::hook_clock::QueryCounter(&now);
    std::lock_guard<std::recursive_mutex> capLock(dx12_hook_g_DX12CaptureMutex);
    if (!g_PresentPending.pending || g_PresentPending.thread != GetCurrentThreadId())
        return;
    const PresentPendingPublication pending = g_PresentPending;
    g_PresentPending = {};
    g_AnyPresentPending.store(false, std::memory_order_release);
    // Never before the copy it publishes.
    const int64_t presentedQpc = (std::max)(static_cast<int64_t>(now.QuadPart), pending.copyTimestampQpc);
    static ce::log_meter::ChangeGate s_gate;
    if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(pending.shm))) {
        const int64_t frequency = PerfLogger::GetQpcFrequency();
        HookLogImportant("DX12: composed outputs are stamped at the Present that shows them (lead=%lldus)%s",
                         static_cast<long long>(frequency > 0 ? (presentedQpc - pending.copyTimestampQpc) * 1000000 /
                                                                    frequency
                                                              : 0),
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    PublishFrameToRing(pending.shm, pending.desc, presentedQpc, nullptr, pending.transportGeneration, pending.bbIdx);
}

uint32_t DX12_HeldCaptureOverlayTargets(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                        DX12HeldCaptureTarget* targets, uint32_t capacity) {
    if (!targets || capacity == 0)
        return 0;
    uint32_t count = 0;
    SharedCaptureD3D12::HeldFrameTarget held;
    if (g_HeldWantsOwnOverlay.load(std::memory_order_acquire) &&
        dx12_hook_g_SharedCaptureD3D12.GetHeldFrameTarget(queue, swapChain, &held)) {
        targets[count].texture = held.texture;
        targets[count].rtv = held.rtv;
        ++count;
    }
    if (count < capacity && DX12_HeldScreenshotOverlayTarget(queue, swapChain, &targets[count]))
        ++count;
    return count;
}

void DX12_NoteHeldCaptureOverlayRecorded() {
    g_HeldCaptureOverlayRecorded.store(true, std::memory_order_relaxed);
    DX12_NoteHeldScreenshotOverlayRecorded();
}

void DX12_ReleaseHeldCapture(DX12HeldCaptureMoment moment, const char* reasonWithoutOverlay) {
    // After the recording's copy: its ring entry does not wait for a readback.
    const auto releaseScreenshot =
        ce::make_scope_guard([reasonWithoutOverlay]() { DX12_ReleaseHeldScreenshot(reasonWithoutOverlay); });
    if (!dx12_hook_g_SharedCaptureD3D12.HasHeldFrame())
        return;
    // The Present site's final-output capture adopts it later in this Present; only its end discards it.
    const bool forPresentSite = g_HeldForPresentSite.load(std::memory_order_acquire);
    if (forPresentSite && moment == DX12HeldCaptureMoment::kAfterOverlayList)
        return;
    const bool overlayRecorded = g_HeldCaptureOverlayRecorded.exchange(false, std::memory_order_relaxed);
    // The signal goes out before the capture mutex is taken: a resize holds that mutex while it waits for it.
    SharedFrameDescriptor desc;
    const bool released = dx12_hook_g_SharedCaptureD3D12.ReleaseHeldFrame(&desc);
    std::lock_guard<std::recursive_mutex> capLock(dx12_hook_g_DX12CaptureMutex);
    const HeldPublication publication = g_HeldPublication;
    const bool matches = released && publication.pending && publication.frameNumber == desc.frameNumber;
    if (matches || !dx12_hook_g_SharedCaptureD3D12.HasHeldFrame()) {
        g_HeldPublication = {};
        g_HeldCaptureThread.store(0, std::memory_order_release);
        g_HeldForPresentSite.store(false, std::memory_order_release);
        g_HeldWantsOwnOverlay.store(false, std::memory_order_release);
    }
    if (matches && publication.forPresentSite) {
        // Signaled, so the slot retires, but never published: the site recorded nothing of this output.
        static std::atomic<uint32_t> s_discarded{0};
        const uint32_t discarded = s_discarded.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(discarded, 5, 600)) {
            HookLogImportant("DX12: Clean pre-third-party copy discarded - the Present site's final-output capture did "
                             "not record this output (sc=%p count=%u)",
                             publication.swapChain, discarded);
        }
        return;
    }
    if (!matches) {
        static std::atomic<uint32_t> s_dropped{0};
        const uint32_t dropped = s_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(dropped, 5, 300)) {
            HookLogImportant("DX12: Held clean capture dropped (released=%d pending=%d frame=%u/%u) - its generation "
                             "was reset before CE's overlay pass handed it over (count=%u)",
                             released ? 1 : 0, publication.pending ? 1 : 0, desc.frameNumber,
                             publication.frameNumber, dropped);
        }
        return;
    }
    if (overlayRecorded) {
        static ce::log_meter::ChangeGate gate;
        const auto verdict = gate.Observe(ce::log_meter::FieldKey(publication.swapChain));
        if (verdict) {
            HookLogImportant("DX12: CE's overlay drawn onto the clean pre-third-party copy (sc=%p tex=%d fence=%llu) - "
                             "the recording carries CE's overlay without the third-party overlay's%s",
                             publication.swapChain, desc.textureIndex,
                             static_cast<unsigned long long>(desc.fenceValue),
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    } else {
        static std::atomic<uint32_t> s_withoutOverlay{0};
        const uint32_t count = s_withoutOverlay.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ce::log_meter::ShouldLogCadence(count, 5, 600)) {
            HookLogImportant("DX12: Clean pre-third-party copy recorded without CE's overlay - %s (sc=%p count=%u)",
                             reasonWithoutOverlay ? reasonWithoutOverlay : "unknown", publication.swapChain, count);
        }
    }
    PublishFrameToRing(publication.shm, desc, publication.sourceTimestampQpc, nullptr,
                       publication.transportGeneration, publication.bbIdx);
}

extern "C" __declspec(dllexport) bool DX12_SampleCaptureCopyProgress(CaptureCopyProgress* progress) {
    if (!progress)
        return false;
    *progress = dx12_hook_g_SharedCaptureD3D12.SampleCopyProgress();
    return progress->valid;
}

extern "C" __declspec(dllexport) size_t DX12_NoteCapturePresentDownCall(const CapturePresentDownCall* present,
                                                                        CaptureCopyGpuSample* out, size_t capacity) {
    if (!out || capacity == 0)
        return 0;
    return dx12_hook_g_SharedCaptureD3D12.NotePresentDownCall(present, out, capacity);
}

bool DX12_ReleaseCaptureForSwapChainResize(IDXGISwapChain* swapChain, char* out, size_t outSize) {
    if (out && outSize != 0)
        out[0] = '\0';
    // Same lock order as PublishDX12CapturedFrame, which republishes the
    // generation's handles under it; that side only ever try-locks.
    std::lock_guard<std::recursive_mutex> capLock(dx12_hook_g_DX12CaptureMutex);
    const SharedCaptureD3D12::ResizeRelease release =
        dx12_hook_g_SharedCaptureD3D12.ReleaseForSwapChainResize(swapChain);
    if (!release.targeted)
        return false;
    if (out && outSize != 0) {
        snprintf(out, outSize, "captureRelease(waited=%d timedOut=%d texturesKept=%d fence=%llu)",
                 release.waitedForCopies ? 1 : 0, release.waitTimedOut ? 1 : 0, release.texturesKept ? 1 : 0,
                 static_cast<unsigned long long>(release.pendingFenceValue));
    }
    return true;
}

void DX12_DescribeCaptureBindingForResize(IDXGISwapChain* swapChain, char* out, size_t outSize) {
    if (!out || outSize == 0)
        return;
    const SharedCaptureD3D12::SwapChainBinding binding =
        dx12_hook_g_SharedCaptureD3D12.DescribeSwapChainBinding(swapChain);
    long long lastCopyAgeMs = -1;
    if (binding.lastCaptureQpc > 0) {
        LARGE_INTEGER now{};
        LARGE_INTEGER frequency{};
        ce::hook_clock::QueryCounter(&now);
        QueryPerformanceFrequency(&frequency);
        if (frequency.QuadPart > 0)
            lastCopyAgeMs = (now.QuadPart - binding.lastCaptureQpc) * 1000 / frequency.QuadPart;
    }
    snprintf(out, outSize, "capture(active=%d busy=%d thisChain=%d frames=%u lastCopyAgeMs=%lld)",
             binding.active ? 1 : 0, binding.busy ? 1 : 0, binding.targetsSwapChain ? 1 : 0, binding.framesCaptured,
             lastCopyAgeMs);
}

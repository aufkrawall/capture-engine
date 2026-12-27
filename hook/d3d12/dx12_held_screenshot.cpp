#include "dx12_hook_internal.h"

#include "common/logging/log_meter.h"
#include "hook/capture/screenshot_hook.h"

// A screenshot taken before a third-party overlay drew (screenshot_include_third_party_overlays=false) while CE's own
// overlay belongs in it (screenshot_include_overlay=true). CE presents below the foreign chain, so its overlay pass
// comes after that moment: the clean back buffer is copied into a render-target texture on the overlay's queue, the
// same Present's overlay pass repeats its draws onto it (RendererBackend::SetMirrorRenderTargets), and the readback
// is queued after that list. Nothing leaves the GPU before CE's overlay is on the image.
//
// The readback is prepared before the copy is submitted (PreparedDx12Screenshot): the hold owns the request from then
// on - the Streamline route draws CE's overlay and would otherwise serve the same request from the back buffer, third-
// party overlay included - and the readback keeps the texture, its list and allocator until the GPU is done with them.

namespace {

struct HeldScreenshot {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> texture;  // COMMON between submissions
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    const void* swapChainKey = nullptr;
    const void* swapChain = nullptr;  // for the log only
    SharedMemoryLayout* shm = nullptr;
    uint64_t requestId = 0;
    // The presenting thread: the overlay pass that draws onto the copy and the release after it run there.
    DWORD thread = 0;
    PreparedDx12Screenshot readback;
    bool overlayRecorded = false;
};

std::mutex g_mutex;
// Owned. Not a smart pointer: one still held at process exit must not reach D3D12 from loader-lock destruction.
HeldScreenshot* g_held = nullptr;
// The Present path's only cost while nothing is held.
std::atomic<bool> g_anyHeld{false};

// The held screenshot, when the calling thread may end it: it belongs to this thread's Present, or nobody waits for
// its request any more (the requester timed out, or asked again). Another thread's Present leaves it alone - its
// overlay pass may be recording onto the copy right now.
std::unique_ptr<HeldScreenshot> TakeHeld() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_held ||
        (g_held->thread != GetCurrentThreadId() &&
         g_held->shm->runtimeState.screenshotRequestId.load(std::memory_order_acquire) == g_held->requestId)) {
        return nullptr;
    }
    g_anyHeld.store(false, std::memory_order_relaxed);
    return std::unique_ptr<HeldScreenshot>(std::exchange(g_held, nullptr));
}

// Queues the readback after everything submitted to the held copy's queue so far: the overlay list included, when
// one drew onto it.
void ReadBack(HeldScreenshot& held, const char* reasonWithoutOverlay) {
    ScopedCEOverlayECLSubmission submission("held screenshot readback");
    const bool queued = held.readback.Submit(held.queue.Get());
    if (held.overlayRecorded) {
        static ce::log_meter::ChangeGate s_gate;
        if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(held.swapChain, queued))) {
            HookLogImportant("DX12: CE's overlay drawn onto the clean pre-third-party screenshot (sc=%p req=%llu "
                             "queued=%d)%s",
                             held.swapChain, static_cast<unsigned long long>(held.requestId), queued ? 1 : 0,
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    } else {
        HookLogImportant("DX12: Clean pre-third-party screenshot taken without CE's overlay - %s (sc=%p req=%llu "
                         "queued=%d)",
                         reasonWithoutOverlay ? reasonWithoutOverlay : "unknown", held.swapChain,
                         static_cast<unsigned long long>(held.requestId), queued ? 1 : 0);
    }
}

// The clean back buffer into a render-target texture, on `queue` ahead of the overlay's submission.
bool CopyIntoHolder(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue, ExecuteCommandListsPtr executeCommandLists,
                    HeldScreenshot& held, const char** failure) {
    ComPtr<IDXGISwapChain3> swapChain3;
    ComPtr<ID3D12Resource> backBuffer;
    ComPtr<ID3D12Device> backBufferDevice;
    *failure = "back buffer query";
    if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) ||
        FAILED(swapChain3->GetBuffer(swapChain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer))) ||
        FAILED(backBuffer->GetDevice(IID_PPV_ARGS(&backBufferDevice))) ||
        FAILED(queue->GetDevice(IID_PPV_ARGS(&held.device)))) {
        return false;
    }
    *failure = "swapchain/queue device identity";
    if (!DX12_ScreenshotDevicesAreOneDevice(backBufferDevice.Get(), held.device.Get(), "held"))
        return false;
    const D3D12_RESOURCE_DESC backBufferDesc = backBuffer->GetDesc();
    *failure = "multisampled back buffer";
    if (backBufferDesc.SampleDesc.Count != 1)
        return false;

    D3D12_RESOURCE_DESC desc = backBufferDesc;
    desc.Alignment = 0;
    desc.MipLevels = 1;
    desc.DepthOrArraySize = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN,
                               0, 0};
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    *failure = "holder creation";
    if (FAILED(held.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&held.texture))) ||
        FAILED(held.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&held.rtvHeap))) ||
        FAILED(held.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&held.allocator))) ||
        FAILED(held.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, held.allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&held.list)))) {
        return false;
    }
    held.rtv = held.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    held.device->CreateRenderTargetView(held.texture.Get(), nullptr, held.rtv);

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = backBuffer.Get();
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    held.list->ResourceBarrier(1, barriers);
    held.list->CopyResource(held.texture.Get(), backBuffer.Get());
    std::swap(barriers[0].Transition.StateBefore, barriers[0].Transition.StateAfter);
    // COMMON afterwards, as the overlay pass and the readback expect a held copy.
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = held.texture.Get();
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    held.list->ResourceBarrier(2, barriers);
    *failure = "copy list close";
    if (FAILED(held.list->Close()))
        return false;
    // Last, with nothing submitted yet: a refusal leaves nothing behind for the GPU to use.
    *failure = "readback preparation";
    IUnknown* const keepAlive[] = {held.texture.Get(), held.rtvHeap.Get(), held.allocator.Get(), held.list.Get()};
    if (!held.readback.Prepare(held.device.Get(), held.texture.Get(), held.shm, held.requestId,
                               DXGIShared::ResolveSwapChainPresentationContract(swapChain, backBufferDesc.Format),
                               keepAlive, std::size(keepAlive))) {
        return false;
    }
    ID3D12CommandList* lists[] = {held.list.Get()};
    if (executeCommandLists) {
        executeCommandLists(queue, 1, lists);
    } else {
        queue->ExecuteCommandLists(1, lists);
    }
    return true;
}

}  // namespace

bool DX12_HoldScreenshotForOwnOverlay(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId,
                                      ID3D12CommandQueue* queue, ExecuteCommandListsPtr executeCommandLists) {
    if (!swapChain || !shm || !queue || requestId == 0)
        return false;
    DXGI_SWAP_CHAIN_DESC presented{};
    if (FAILED(swapChain->GetDesc(&presented)) || !DXGIShared::ReportPresentedColor(shm, swapChain, presented))
        return false;
    // One that never met an overlay pass - its Present did not reach CE - is read back as it is first. This request
    // replaced its request, so it is taken whichever thread held it.
    if (std::unique_ptr<HeldScreenshot> stale = TakeHeld())
        ReadBack(*stale, "its Present never reached CE's overlay pass");

    auto held = std::make_unique<HeldScreenshot>();
    held->queue = queue;
    held->swapChainKey = ce::capture::ResolveComIdentityKey(swapChain);
    held->swapChain = swapChain;
    held->shm = shm;
    held->requestId = requestId;
    held->thread = GetCurrentThreadId();
    const char* failure = "unknown";
    if (!CopyIntoHolder(swapChain, queue, executeCommandLists, *held, &failure)) {
        static ce::log_meter::ChangeGate s_refusedGate;
        if (const auto verdict = s_refusedGate.Observe(ce::log_meter::FieldKey(swapChain, failure))) {
            HookLogImportant("DX12: no render-target copy for the clean screenshot (%s, sc=%p); it is taken without "
                             "CE's overlay%s",
                             failure, swapChain, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        // Nothing was submitted: the copy goes to the queue last.
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_held = held.release();
    g_anyHeld.store(true, std::memory_order_relaxed);
    return true;
}

bool DX12_HeldScreenshotOverlayTarget(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                      DX12HeldCaptureTarget* target) {
    if (!g_anyHeld.load(std::memory_order_relaxed) || !target || !queue || !swapChain)
        return false;
    const void* const key = ce::capture::ResolveComIdentityKey(swapChain);
    std::lock_guard<std::mutex> lock(g_mutex);
    // The overlay's list goes to its own queue: only a copy made there is ordered before its draws.
    if (!g_held || g_held->queue.Get() != queue || g_held->swapChainKey != key)
        return false;
    target->texture = g_held->texture.Get();
    target->rtv = g_held->rtv;
    return true;
}

void DX12_NoteHeldScreenshotOverlayRecorded() {
    if (!g_anyHeld.load(std::memory_order_relaxed))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_held)
        g_held->overlayRecorded = true;
}

void DX12_ReleaseHeldScreenshot(const char* reasonWithoutOverlay) {
    if (!g_anyHeld.load(std::memory_order_relaxed))
        return;
    if (std::unique_ptr<HeldScreenshot> held = TakeHeld())
        ReadBack(*held, reasonWithoutOverlay);
}

#include "custom_overlay_dx12.h"

#include <cstring>
#include "hook/runtime/hook_common.h"
#include "hook/pacing/pacing_trace.h"

namespace CustomOverlay {

bool DX12Backend::CreateInlineCompletionBuffer() {
    // CPU-readable cached memory, matching the existing FFX final-batch
    // marker transport. A MARKER_OUT retires preceding draws on the original
    // command list; it needs no queue Signal, extra submission, or CPU wait.
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - fields assigned below
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_CUSTOM;
    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kMaxUploadSlots * sizeof(uint32_t);
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&inlineCompletionBuffer));
    void* mapped = nullptr;
    if (SUCCEEDED(hr))
        hr = inlineCompletionBuffer->Map(0, nullptr, &mapped);
    if (FAILED(hr) || !mapped) {
        HookLogImportant("DX12 Overlay: inline upload completion allocation failed hr=0x%08lX", hr);
        return false;
    }
    inlineCompletions = static_cast<volatile uint32_t*>(mapped);
    std::memset(mapped, 0, static_cast<std::size_t>(desc.Width));
    inlineCompletionGpuVA = inlineCompletionBuffer->GetGPUVirtualAddress();
    return true;
}

int DX12Backend::AcquireInlineUploadSlot() {
    if (!inlineCompletions)
        return -1;
    // Diagnostic-only: the reuse check can be six frames late. Observe the latest
    // committed marker now without changing safety decisions or issuing GPU work.
    const auto latest = inlineSlots.LastCommitted();
    if (ce::pacing_trace::Enabled() && latest < inlineSlots.Count()) {
        const uint32_t observed = inlineCompletions[latest];
        ce::pacing_trace::Record(ce::pacing_trace::Kind::MarkerObserved, 0, inlineCompletionBuffer.Get(),
            observed, inlineSlots.Guard(latest), latest, 1);
    }
    const uint64_t fenceComplete = slotGuardBinding.GetFence()
                                       ? slotGuardBinding.GetFence()->GetCompletedValue() : UINT64_MAX;
    const std::size_t previousCount = inlineSlots.Count();
    const int slot = inlineSlots.FindReusable([&](std::size_t index, uint32_t guard) {
        const bool externalComplete = index >= kFramePoolSize || slotFenceValue[index] <= fenceComplete;
        if (!externalComplete || guard == 0) return externalComplete;
        const uint32_t observed = inlineCompletions[index];
        ce::pacing_trace::Record(ce::pacing_trace::Kind::MarkerObserved, 0, inlineCompletionBuffer.Get(),
            observed, guard, index);
        return observed == guard;
    });
    std::atomic_thread_fence(std::memory_order_acquire);
    ce::pacing_trace::Record(ce::pacing_trace::Kind::Fence, 0, slotGuardBinding.GetFence(),
        fenceComplete, static_cast<uint64_t>(slot), inlineSlots.Count());
    if (previousCount == 0 || (inlineSlots.Count() > previousCount && inlineSlots.Count() > kFramePoolSize)) {
        HookLogImportant("DX12 Overlay: callback upload pool slots=%zu completion=inline-marker "
                         "(no queue Signal, no CPU wait)", inlineSlots.Count());
    }
    if (slot < 0) {
        static std::atomic<uint32_t> exhausted{0};
        const uint32_t count = exhausted.fetch_add(1, std::memory_order_relaxed);
        if (count < 3 || count % 600 == 0)
            HookLogImportant("DX12 Overlay: all %d callback upload slots remain in flight; "
                             "refusing overwrite (count=%u)", kMaxUploadSlots, count + 1);
    }
    return slot;
}

void DX12Backend::MarkInlineUploadComplete(ID3D12GraphicsCommandList2* list, int slot) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker = {};
    marker.Dest = inlineCompletionGpuVA + static_cast<UINT64>(slot) * sizeof(uint32_t);
    marker.Value = inlineSlots.Commit(static_cast<std::size_t>(slot));
    ce::pacing_trace::Record(ce::pacing_trace::Kind::Marker, 0, list, marker.Value, slot,
        reinterpret_cast<uintptr_t>(inlineCompletionBuffer.Get()));
    constexpr auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    list->WriteBufferImmediate(1, &marker, &mode);
}

void DX12Backend::AbandonDraw(const DX12DrawRecord& draw) {
    if (draw.backend != this)
        return;
    // The marker the GPU would have written. A slot taken again since then carries a newer guard and is left alone.
    if (draw.inlineSlot >= 0 && inlineCompletions &&
        inlineSlots.Guard(static_cast<std::size_t>(draw.inlineSlot)) == draw.inlineGuard) {
        inlineCompletions[draw.inlineSlot] = draw.inlineGuard;
    }
    // The copy never ran, so the texture still waits for it in its initial copy-destination state.
    if (draw.uploadedFont)
        fontUploaded.store(false, std::memory_order_release);
}

bool DX12Backend::HasInlineUploadsInFlight() const {
    if (!inlineCompletions)
        return false;
    for (std::size_t slot = 0; slot < inlineSlots.Count(); ++slot) {
        const uint32_t guard = inlineSlots.Guard(slot);
        if (guard != 0 && inlineCompletions[slot] != guard)
            return device && SUCCEEDED(device->GetDeviceRemovedReason());
    }
    return false;
}

}  // namespace CustomOverlay

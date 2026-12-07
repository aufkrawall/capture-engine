#pragma once

// The queue a swap chain's buffers belong to, as the fake runtime that created or rebound the chain records it. DXGI
// does not answer that for a D3D12 chain; an overlay like RTSS learns it by hooking swap-chain creation, and the
// stand-in overlay (fakes/overlay/third_party_overlay_stand_in.cpp) reads it here to submit its OSD where a back buffer
// may be written - a frame generation runtime's present queue under FG.

#include <d3d12.h>
#include <dxgi.h>

namespace ce::flow::fake {

// {5E1A0A5C-6F2B-4C3D-9A41-2B7E1063D821}
inline constexpr GUID kPresentQueueTag = {0x5e1a0a5c, 0x6f2b, 0x4c3d, {0x9a, 0x41, 0x2b, 0x7e, 0x10, 0x63, 0xd8, 0x21}};

inline void TagPresentQueue(IDXGIObject* chain, ID3D12CommandQueue* queue) {
    if (chain && queue)
        chain->SetPrivateDataInterface(kPresentQueueTag, queue);
}

// AddRef'd, or null for a chain no fake runtime tagged.
inline ID3D12CommandQueue* TaggedPresentQueue(IDXGIObject* chain) {
    IUnknown* tagged = nullptr;
    UINT size = sizeof(IUnknown*);
    if (!chain || FAILED(chain->GetPrivateData(kPresentQueueTag, &size, static_cast<void*>(&tagged))) || !tagged)
        return nullptr;
    ID3D12CommandQueue* queue = nullptr;
    tagged->QueryInterface(IID_PPV_ARGS(&queue));
    tagged->Release();
    return queue;
}

}  // namespace ce::flow::fake

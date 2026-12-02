#include "dx12_hook_internal.h"

// CE's overlay pass onto the clean copies held for it (DX12_HeldCaptureOverlayTargets): the copies go to
// RENDER_TARGET in the same list, the backend repeats its draws onto them (RendererBackend::SetMirrorRenderTargets)
// and they return to COMMON - two barriers and the same draws per copy, no copy of the frame. Every route that draws
// CE's overlay onto a presented back buffer goes through here, so a held copy gets the overlay whichever route
// draws it (the plain Present route, Streamline's PostSL route).
bool DX12_RenderOverlayOntoHeldCopies(OverlayAdapter& adapter, ID3D12GraphicsCommandList* list,
                                      ID3D12CommandQueue* queue, IDXGISwapChain* swapChain, int width, int height,
                                      GraphOutputContext graphOutput) {
    DX12HeldCaptureTarget held[CustomOverlay::MirrorTargets::kMax];
    const uint32_t count =
        (list && queue && swapChain) ? DX12_HeldCaptureOverlayTargets(queue, swapChain, held, std::size(held)) : 0;
    D3D12_RESOURCE_BARRIER barriers[CustomOverlay::MirrorTargets::kMax] = {};
    CustomOverlay::MirrorTargets mirrors;
    for (uint32_t i = 0; i < count; ++i) {
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[i].Transition.pResource = held[i].texture;
        barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        mirrors.Add(static_cast<uintptr_t>(held[i].rtv.ptr));
    }
    if (count != 0) {
        list->ResourceBarrier(count, barriers);
        adapter.SetMirrorRenderTargets(mirrors);
    }
    adapter.RenderOverlay(width, height, graphOutput);
    if (count == 0)
        return false;
    adapter.SetMirrorRenderTargets({});
    for (uint32_t i = 0; i < count; ++i)
        std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
    list->ResourceBarrier(count, barriers);
    return true;
}

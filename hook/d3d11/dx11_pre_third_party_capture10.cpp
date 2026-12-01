#include "dx11_hook_internal.h"

#include "d3d10_vtable_slots.h"
#include "dx11_pre_third_party_capture.h"
#include "hook/present/dxgi_shared_internal.h"  // CE_CAPTURE_RETURN_ADDRESS

// The D3D10 half of third-party overlay capture exclusion
// (dx11_pre_third_party_capture.h). D3D10 publishes no immediate context - the
// device itself is what the game submits through - so its detours hang off the
// device vtable and their installation sits apart from the D3D11 context path.
// Kept in its own unit because that path is already the longest file in the hook.

namespace ce::dx11_pre_third_party {

namespace {


// The D3D10 device detours and their originals. D3D10 publishes no immediate
// context: the device itself is what the game submits through.
using DrawIndexed10_t = void(STDMETHODCALLTYPE*)(ID3D10Device*, UINT, UINT, INT);
using Draw10_t = void(STDMETHODCALLTYPE*)(ID3D10Device*, UINT, UINT);
using OMSetRenderTargets10_t = void(STDMETHODCALLTYPE*)(ID3D10Device*, UINT, ID3D10RenderTargetView* const*,
                                                        ID3D10DepthStencilView*);
using CopySubresourceRegion10_t = void(STDMETHODCALLTYPE*)(ID3D10Device*, ID3D10Resource*, UINT, UINT, UINT, UINT,
                                                           ID3D10Resource*, UINT, const D3D10_BOX*);
using CopyResource10_t = void(STDMETHODCALLTYPE*)(ID3D10Device*, ID3D10Resource*, ID3D10Resource*);

DrawIndexed10_t dx10_hook_oDrawIndexed = nullptr;
Draw10_t dx10_hook_oDraw = nullptr;
OMSetRenderTargets10_t dx10_hook_oOMSetRenderTargets = nullptr;
CopySubresourceRegion10_t dx10_hook_oCopySubresourceRegion = nullptr;
CopyResource10_t dx10_hook_oCopyResource = nullptr;

void STDMETHODCALLTYPE DetourDrawIndexed10(ID3D10Device* device, UINT indexCount, UINT startIndexLocation,
                                           INT baseVertexLocation) {
    MaybeCaptureBeforeThirdPartyOverlay10(device, CE_CAPTURE_RETURN_ADDRESS());
    if (dx10_hook_oDrawIndexed) {
        dx10_hook_oDrawIndexed(device, indexCount, startIndexLocation, baseVertexLocation);
    }
}

void STDMETHODCALLTYPE DetourDraw10(ID3D10Device* device, UINT vertexCount, UINT startVertexLocation) {
    MaybeCaptureBeforeThirdPartyOverlay10(device, CE_CAPTURE_RETURN_ADDRESS());
    if (dx10_hook_oDraw) {
        dx10_hook_oDraw(device, vertexCount, startVertexLocation);
    }
}

void STDMETHODCALLTYPE DetourOMSetRenderTargets10(ID3D10Device* device, UINT numViews,
                                                  ID3D10RenderTargetView* const* renderTargetViews,
                                                  ID3D10DepthStencilView* depthStencilView) {
    OverlaySubmit10 submit;
    submit.kind = OverlaySubmitKind::kRenderTargets;
    submit.renderTargetViews = renderTargetViews;
    submit.numRenderTargetViews = numViews;
    MaybeCaptureBeforeThirdPartyOverlay10(device, CE_CAPTURE_RETURN_ADDRESS(), submit);
    if (dx10_hook_oOMSetRenderTargets) {
        dx10_hook_oOMSetRenderTargets(device, numViews, renderTargetViews, depthStencilView);
    }
}

void STDMETHODCALLTYPE DetourCopySubresourceRegion10(ID3D10Device* device, ID3D10Resource* dstResource,
                                                     UINT dstSubresource, UINT dstX, UINT dstY, UINT dstZ,
                                                     ID3D10Resource* srcResource, UINT srcSubresource,
                                                     const D3D10_BOX* srcBox) {
    OverlaySubmit10 submit;
    submit.kind = OverlaySubmitKind::kCopyDestination;
    submit.dstResource = dstResource;
    MaybeCaptureBeforeThirdPartyOverlay10(device, CE_CAPTURE_RETURN_ADDRESS(), submit);
    if (dx10_hook_oCopySubresourceRegion) {
        dx10_hook_oCopySubresourceRegion(device, dstResource, dstSubresource, dstX, dstY, dstZ, srcResource,
                                        srcSubresource, srcBox);
    }
}

void STDMETHODCALLTYPE DetourCopyResource10(ID3D10Device* device, ID3D10Resource* dstResource,
                                            ID3D10Resource* srcResource) {
    OverlaySubmit10 submit;
    submit.kind = OverlaySubmitKind::kCopyDestination;
    submit.dstResource = dstResource;
    MaybeCaptureBeforeThirdPartyOverlay10(device, CE_CAPTURE_RETURN_ADDRESS(), submit);
    if (dx10_hook_oCopyResource) {
        dx10_hook_oCopyResource(device, dstResource, srcResource);
    }
}

}  // namespace

// --- D3D10 device hooks ------------------------------------------------------

bool InstallD3D10CaptureOrderingHooks(ID3D10Device* device) {
    if (!device || HookIsShuttingDown()) {
        return false;
    }
    namespace slots = ce::d3d10_vtable_slots;
    struct Slot {
        unsigned index;
        LPVOID detour;
        LPVOID* original;
        const char* name;
    };
    const Slot requested[] = {
        {slots::kDeviceDrawIndexed, reinterpret_cast<LPVOID>(&DetourDrawIndexed10),
         reinterpret_cast<LPVOID*>(&dx10_hook_oDrawIndexed), "DrawIndexed"},
        {slots::kDeviceDraw, reinterpret_cast<LPVOID>(&DetourDraw10), reinterpret_cast<LPVOID*>(&dx10_hook_oDraw),
         "Draw"},
        {slots::kDeviceOMSetRenderTargets, reinterpret_cast<LPVOID>(&DetourOMSetRenderTargets10),
         reinterpret_cast<LPVOID*>(&dx10_hook_oOMSetRenderTargets), "OMSetRenderTargets"},
        {slots::kDeviceCopySubresourceRegion, reinterpret_cast<LPVOID>(&DetourCopySubresourceRegion10),
         reinterpret_cast<LPVOID*>(&dx10_hook_oCopySubresourceRegion), "CopySubresourceRegion"},
        {slots::kDeviceCopyResource, reinterpret_cast<LPVOID>(&DetourCopyResource10),
         reinterpret_cast<LPVOID*>(&dx10_hook_oCopyResource), "CopyResource"},
    };

    void** vtable = *reinterpret_cast<void***>(device);
    if (!vtable) {
        return false;
    }
    int installed = 0;
    int failed = 0;
    for (const Slot& slot : requested) {
        void** entry = &vtable[slot.index];
        if (*entry == slot.detour) {
            continue;
        }
        // A tool that already hooked this slot keeps it: capturing through its
        // detour would reorder the frame for both of us. It cannot be fixed by
        // retrying, so it does not count as a failed install.
        const void* knownOriginal = *slot.original;
        if (knownOriginal && *entry != knownOriginal) {
            static std::atomic<int> s_foreignSkips{0};
            if (s_foreignSkips.fetch_add(1, std::memory_order_relaxed) < 8) {
                HookLogImportant("DX10: %s hook skipped on foreign vtable (slot=%u current=%p original=%p)",
                                 slot.name, slot.index, *entry, knownOriginal);
            }
            continue;
        }
        LPVOID captured = nullptr;
        if (VTableHook::Create(reinterpret_cast<void*>(entry), slot.detour, &captured) == VTableHook::Success &&
            *entry == slot.detour && captured) {
            if (!*slot.original) {
                *slot.original = captured;
            }
            ++installed;
        } else {
            ++failed;
        }
    }
    if (installed > 0) {
        HookLog("DX10: %d third-party capture exclusion hooks installed (device=%p)", installed, device);
    }
    // Not marked on a partial install: the caller retries at the next Present
    // rather than leaving the device without the submits the snapshot needs.
    return failed == 0;
}

}  // namespace ce::dx11_pre_third_party

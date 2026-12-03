#include "dx8_hook_internal.h"

#include "common/logging/log_meter.h"

// The clean back buffer held at a third-party overlay's BeginScene, for CE's overlay pass to draw onto before the
// Present reads it (dx8_pre_third_party_capture.h). One render target of the back buffer's size and format; the copy
// into it is a CopyRects between two default-pool surfaces, which stays on the GPU.

namespace {

typedef HRESULT(STDMETHODCALLTYPE* D3D8CreateRenderTarget_t)(IDirect3DDevice8* device, UINT Width, UINT Height,
                                                             D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample,
                                                             BOOL Lockable, IDirect3DSurface8** ppSurface);

D3D8CreateRenderTarget_t GetD3D8CreateRenderTarget(IDirect3DDevice8* device) {
    return reinterpret_cast<D3D8CreateRenderTarget_t>(
        (*reinterpret_cast<void***>(device))[D3D8_VTABLE_CREATERENDERTARGET]);
}

}  // namespace

bool DX8Capture::HoldBackBuffer(IDirect3DDevice8* device) {
    std::unique_lock<std::recursive_mutex> captureLock(captureMutex, std::try_to_lock);
    if (!captureLock.owns_lock() || !device || !initialized || heldCopyFailed || HookIsShuttingDown())
        return false;

    const char* stage = "GetBackBuffer";
    IDirect3DSurface8* backBuffer = nullptr;
    HRESULT hr = GetD3D8GetBackBuffer(device)(device, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
    if (SUCCEEDED(hr) && !backBuffer)
        hr = E_POINTER;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D8_SURFACE_DESC_LOCAL backDesc = {};
    if (SUCCEEDED(hr)) {
        stage = "GetDesc";
        hr = D3D8SurfaceGetDesc(backBuffer, &backDesc);
    }
    // CopyRects reads no multisampled surface; the back buffer copy of the Present site has the same limit.
    if (SUCCEEDED(hr) && backDesc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        stage = "multisampled back buffer";
        hr = D3DERR_INVALIDCALL;
    }
    if (SUCCEEDED(hr) && d3d8HeldSurface) {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
        D3D8_SURFACE_DESC_LOCAL heldDesc = {};
        if (FAILED(D3D8SurfaceGetDesc(d3d8HeldSurface, &heldDesc)) || heldDesc.Width != backDesc.Width ||
            heldDesc.Height != backDesc.Height || heldDesc.Format != backDesc.Format) {
            ReleaseD3D8Surface(d3d8HeldSurface);
        }
    }
    if (SUCCEEDED(hr) && !d3d8HeldSurface) {
        stage = "CreateRenderTarget";
        hr = GetD3D8CreateRenderTarget(device)(device, backDesc.Width, backDesc.Height, backDesc.Format,
                                               D3DMULTISAMPLE_NONE, FALSE, &d3d8HeldSurface);
        if (SUCCEEDED(hr) && !d3d8HeldSurface)
            hr = E_POINTER;
    }
    if (SUCCEEDED(hr)) {
        stage = "CopyRects";
        hr = GetD3D8CopyRects(device)(device, backBuffer, nullptr, 0, d3d8HeldSurface, nullptr);
    }
    if (backBuffer)
        ReleaseD3D8Surface(backBuffer);

    const bool held = SUCCEEDED(hr);
    heldCopyFailed = !held;
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(held, static_cast<long>(hr), backDesc.Width,
                                                              backDesc.Height, static_cast<int>(backDesc.Format)));
    if (verdict) {
        if (held) {
            HookLogImportant("DX8: Clean back buffer held for CE's overlay (%ux%u fmt=%d)%s", backDesc.Width,
                             backDesc.Height, static_cast<int>(backDesc.Format),
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        } else {
            HookLogImportant("DX8: Holding the clean back buffer for CE's overlay failed at %s hr=0x%08X (%ux%u "
                             "fmt=%d ms=%d); recording the clean frame without CE's overlay until the next Reset%s",
                             stage, static_cast<unsigned>(hr), backDesc.Width, backDesc.Height,
                             static_cast<int>(backDesc.Format), static_cast<int>(backDesc.MultiSampleType),
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
    return held;
}

void DX8Capture::ReleaseHeldSurface() {
    ReleaseD3D8Surface(d3d8HeldSurface);
    heldCopyFailed = false;
}

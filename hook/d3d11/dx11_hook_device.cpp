#include "dx11_hook_internal.h"
#include "dx11_overlay_gpu_timer.h"
#include "hook/present/translated_swapchain_owner.h"

// Use typedef from dx11_hook.h
// typedef HRESULT(WINAPI *D3D11CreateDeviceAndSwapChain_t)(...);
// Global original function pointer - set by IAT patching
PFN_D3D11CreateDeviceAndSwapChain oD3D11CreateDeviceAndSwapChain = NULL;

// Exported version of the detour for IAT patching access
HRESULT WINAPI DX11_DetourCreateDeviceAndSwapChain(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE DriverType, HMODULE Software,
                                                   UINT Flags, const D3D_FEATURE_LEVEL* pFeatureLevels,
                                                   UINT FeatureLevels, UINT SDKVersion,
                                                   const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
                                                   IDXGISwapChain** ppSwapChain, ID3D11Device** ppDevice,
                                                   D3D_FEATURE_LEVEL* pFeatureLevel,
                                                   ID3D11DeviceContext** ppImmediateContext) {
    return DetourD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels,
                                               SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel,
                                               ppImmediateContext);
}

void DX11Hook_OnSwapChainCreated(IDXGISwapChain* pSwapChain) {
    if (HookIsShuttingDown() || !pSwapChain)
        return;

    // Check if it's really a D3D11 swapchain
    ID3D11Device* pDevice = nullptr;
    if (SUCCEEDED(pSwapChain->GetDevice(__uuidof(ID3D11Device), (void**)&pDevice))) {
        ID3D11DeviceContext* pContext = nullptr;
        pDevice->GetImmediateContext(&pContext);

        HookLog("DX11: Manual Hook Activation triggered for SwapChain %p", pSwapChain);
        InstallVTableHooks(pDevice, pContext, pSwapChain);

        if (pContext)
            pContext->Release();
        pDevice->Release();
    }
}

void DX11Hook_InstallDeviceAndContextHooks(ID3D11Device* pDevice, ID3D11DeviceContext* pContext,
                                           IDXGISwapChain* pSwapChain) {
    if (HookIsShuttingDown())
        return;
    HookLog("DX11: InstallDeviceAndContextHooks device=%p context=%p swapChain=%p", pDevice, pContext, pSwapChain);
    InstallVTableHooks(pDevice, pContext, pSwapChain);
}

// Update metrics for wrapper calls
void DX11_UpdatePerformanceMetrics(int64_t qpcUs) {
    if (auto* m = DXGIShared::GetPerformanceMetrics()) {
        m->Update(qpcUs);
    }
}

void CleanupDX11Resources(bool releaseDeviceContext) {
    // First: the pre-overlay detours must stop reading a target whose resources are
    // about to go away (dx11_pre_third_party_capture.h). The next Present re-arms
    // them for the new chain, which also re-ensures the context hooks after a resize.
    ce::dx11_pre_third_party::ClearActiveSwapChain();

    ReleaseTrackedShaderResources11();
    ReleaseDX11SharpenResources(releaseDeviceContext);
    ce::dx11_overlay_gpu::Release(releaseDeviceContext);

    // When the window is being destroyed (releaseDeviceContext=false), skip ALL
    // releases because the underlying D3D device is already being torn down.
    // Calling Release() on any resource (even RTVs) can crash at this point.
    ReleaseDX11OverlayViews(releaseDeviceContext);

    // CRITICAL: Only call Shutdown() when doing normal cleanup (resize, etc.)
    // During app shutdown (releaseDeviceContext=false), skip Shutdown() - the
    // OverlayAdapter destructor will handle cleanup by leaking memory since
    // we've set skipDeviceRelease=true.
    if (releaseDeviceContext && g_OverlayAdapter.IsInitialized()) {
        g_OverlayAdapter.Shutdown();
    }

    if (releaseDeviceContext) {
        if (dx11_hook_g_pd3dDeviceContext) {
            dx11_hook_g_pd3dDeviceContext->Release();
            dx11_hook_g_pd3dDeviceContext = nullptr;
        }
        if (dx11_hook_g_pd3dDevice) {
            dx11_hook_g_pd3dDevice->Release();
            dx11_hook_g_pd3dDevice = nullptr;
        }
        if (dx11_hook_g_D3D11IdentityDevice) {
            dx11_hook_g_D3D11IdentityDevice->Release();
            dx11_hook_g_D3D11IdentityDevice = nullptr;
        }
        dx11_hook_g_D3D11IdentitySwapChain = nullptr;
    } else {
        dx11_hook_g_pd3dDeviceContext = nullptr;
        dx11_hook_g_pd3dDevice = nullptr;
        dx11_hook_g_D3D11IdentityDevice = nullptr;
        dx11_hook_g_D3D11IdentitySwapChain = nullptr;
    }
}

void HandleDX11ProcessFrame(IDXGISwapChain* pSwapChain, bool isRealFrame) {
    if (ce::translated_swapchain::HasNativeOwner(pSwapChain)) return;
    (void)isRealFrame;
    // The present path already wrote this present's history entry when it runs through the shared entries.
    if (!DXGIShared::HasPresentInterposerPresentSourceClassification()) {
        g_FGCompat.RecordPresentForNvidiaSmoothMotion();
    }
    ce::overlay_metrics::PublishDetectedOverlayFGMetrics(DXGIShared::GetPerformanceMetrics(),
                                                         "DX11::HandleProcessFrame");
    ProcessDX11FrameWithOverlayOrdering(pSwapChain);
}

void HandleDX11ResizeBegin() {
    CleanupDX11Resources();
}

#include "dx9_hook_internal.h"
#include "dx9_pre_third_party_capture.h"
#include "hook/runtime/hook_clock.h"


HRESULT STDMETHODCALLTYPE DetourPresent(IDirect3DDevice9* device,  CONST RECT* pSourceRect,  CONST RECT* pDestRect,
                                               HWND hDestWindowOverride,  CONST RGNDATA* pDirtyRegion) {


    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - non-throwing constructor; only registers this entry's thread-state slot
    static const ce::present_reentry::PresentReentryFamily reentryFamily{"DX9 Present", D3D_OK};
    ce::present_reentry::PresentReentryScope reentryScope(reentryFamily);
    if (reentryScope.IsReentrant()) {
        return static_cast<HRESULT>(reentryScope.AnswerNestedPresentation(
            reinterpret_cast<void*>(dx9_hook_oPresent), CE_PRESENT_RETURN_ADDRESS(), nullptr, dx9_hook_oPresent, device,
            pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion));
    }
    if (HookIsShuttingDown()) {
        return dx9_hook_oPresent ? dx9_hook_oPresent(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion)
                                 : D3DERR_INVALIDCALL;
    }
    if (ShouldBypassDX9HooksForDevice(device)) {
        return dx9_hook_oPresent(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    }
    if (ShouldSkipDX9PresentForVulkan()) {
        return dx9_hook_oPresent(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    }

    static int entryLogCount = 0;
    if (entryLogCount < 5) {
        EarlyLog("DX9: DetourPresent called (device=%p, count=%d)", device, entryLogCount);
        if (entryLogCount == 0) {
            HookLogImportant("DX9: DetourPresent first call (device=%p)", device);
        }
        entryLogCount++;
    }

    const bool topLevelPresent = (dx9_hook_g_PresentRecurse == 0);
    LARGE_INTEGER p0;
    LARGE_INTEGER p1;
    IDirect3DSurface9* backBuffer = nullptr;
    DX9_PresentBegin(device, backBuffer);
    ce::hook_clock::QueryCounter(&p0);
    HRESULT hr = dx9_hook_oPresent(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    ce::hook_clock::QueryCounter(&p1);
    dx9_hook_g_Timing.presentCallTime = p1.QuadPart - p0.QuadPart;
    DX9_PresentEnd(device, backBuffer, hr);
    int64_t qpcFreq = GetQpcFreqCached();
    int64_t presentUs = qpcFreq ? ((p1.QuadPart - p0.QuadPart) * 1000000) / qpcFreq : 0;
    if (topLevelPresent) {
        MaybeWaitForVSyncAfterPresent(presentUs);
    }
    reentryScope.RecordResult(static_cast<long>(hr));
    return hr;

}
HRESULT STDMETHODCALLTYPE DetourPresentEx(IDirect3DDevice9Ex* device,  CONST RECT* pSourceRect,
                                                 CONST RECT* pDestRect,  HWND hDestWindowOverride,
                                                 CONST RGNDATA* pDirtyRegion,  DWORD dwFlags) {


    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - non-throwing constructor; only registers this entry's thread-state slot
    static const ce::present_reentry::PresentReentryFamily reentryFamily{"DX9 PresentEx", D3D_OK};
    ce::present_reentry::PresentReentryScope reentryScope(reentryFamily);
    if (reentryScope.IsReentrant()) {
        return static_cast<HRESULT>(reentryScope.AnswerNestedPresentation(
            reinterpret_cast<void*>(dx9_hook_oPresentEx), CE_PRESENT_RETURN_ADDRESS(), nullptr, dx9_hook_oPresentEx,
            device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags));
    }
    if (HookIsShuttingDown()) {
        return dx9_hook_oPresentEx
                   ? dx9_hook_oPresentEx(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags)
                   : D3DERR_INVALIDCALL;
    }
    if (ShouldBypassDX9HooksForDevice(device)) {
        return dx9_hook_oPresentEx(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }
    if (ShouldSkipDX9PresentForVulkan()) {
        return dx9_hook_oPresentEx(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }

    static int entryLogCount = 0;
    if (entryLogCount < 5) {
        EarlyLog("DX9: DetourPresentEx called (device=%p, flags=0x%lX, count=%d)", device, dwFlags, entryLogCount);
        entryLogCount++;
    }

    const bool topLevelPresent = (dx9_hook_g_PresentRecurse == 0);
    LARGE_INTEGER p0;
    LARGE_INTEGER p1;
    VSyncOverride vsync = GetVSyncOverride();
    if (vsync.shouldOverride && vsync.presentInterval > 0) {
        const DWORD oldFlags = dwFlags;
        dwFlags &= ~D3DPRESENT_FORCEIMMEDIATE;
        dwFlags &= ~D3DPRESENT_DONOTWAIT;
        static int logCount = 0;
        if (oldFlags != dwFlags && logCount++ < 10) {
            HookLog("DX9: PresentEx: Cleared flags for VSync (old=0x%08lX new=0x%08lX)", oldFlags, dwFlags);
        }
    }
    IDirect3DSurface9* backBuffer = nullptr;
    DX9_PresentBegin(device, backBuffer);
    ce::hook_clock::QueryCounter(&p0);
    HRESULT hr = dx9_hook_oPresentEx(device, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    ce::hook_clock::QueryCounter(&p1);
    dx9_hook_g_Timing.presentCallTime = p1.QuadPart - p0.QuadPart;
    DX9_PresentEnd(device, backBuffer, hr);
    int64_t qpcFreq = GetQpcFreqCached();
    int64_t presentUs = qpcFreq ? ((p1.QuadPart - p0.QuadPart) * 1000000) / qpcFreq : 0;
    if (topLevelPresent) {
        MaybeWaitForVSyncAfterPresent(presentUs);
    }
    reentryScope.RecordResult(static_cast<long>(hr));
    return hr;

}
HRESULT STDMETHODCALLTYPE DetourPresentSwap(IDirect3DSwapChain9* swap,  CONST RECT* pSourceRect,
                                                   CONST RECT* pDestRect,  HWND hDestWindowOverride,
                                                   CONST RGNDATA* pDirtyRegion,  DWORD dwFlags) {


    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - non-throwing constructor; only registers this entry's thread-state slot
    static const ce::present_reentry::PresentReentryFamily reentryFamily{"DX9 SwapChain Present", D3D_OK};
    ce::present_reentry::PresentReentryScope reentryScope(reentryFamily);
    if (reentryScope.IsReentrant()) {
        return static_cast<HRESULT>(reentryScope.AnswerNestedPresentation(
            reinterpret_cast<void*>(dx9_hook_oPresentSwap), CE_PRESENT_RETURN_ADDRESS(), nullptr, dx9_hook_oPresentSwap,
            swap, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags));
    }
    if (HookIsShuttingDown()) {
        return dx9_hook_oPresentSwap
                   ? dx9_hook_oPresentSwap(swap, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags)
                   : D3DERR_INVALIDCALL;
    }
    if (ShouldBypassDX9HooksForSwapChain(swap)) {
        return dx9_hook_oPresentSwap(swap, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }
    if (ShouldSkipDX9PresentForVulkan()) {
        return dx9_hook_oPresentSwap(swap, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }

    static int entryLogCount = 0;
    if (entryLogCount < 5) {
        EarlyLog("DX9: DetourPresentSwap called (swap=%p, flags=0x%lX, count=%d)", swap, dwFlags, entryLogCount);
        entryLogCount++;
    }

    LARGE_INTEGER p0;
    LARGE_INTEGER p1;
    VSyncOverride vsync = GetVSyncOverride();
    if (vsync.shouldOverride && vsync.presentInterval > 0) {
        const DWORD oldFlags = dwFlags;
        dwFlags &= ~D3DPRESENT_FORCEIMMEDIATE;
        dwFlags &= ~D3DPRESENT_DONOTWAIT;
        static int logCount = 0;
        if (oldFlags != dwFlags && logCount++ < 10) {
            HookLog(
                "DX9: SwapChain Present: Cleared flags for VSync (old=0x%08lX "
                "new=0x%08lX)",
                oldFlags, dwFlags);
        }
    }
    IDirect3DSurface9* backBuffer = nullptr;
    IDirect3DDevice9* device = nullptr;
    bool ownsPresentScope = false;

    if (dx9_hook_g_PresentRecurse == 0) {
        if (SUCCEEDED(swap->GetDevice(&device))) {
            DX9_PresentBegin(device, backBuffer);
            ownsPresentScope = true;
        }
    }
    ce::hook_clock::QueryCounter(&p0);
    HRESULT hr = dx9_hook_oPresentSwap(swap, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    ce::hook_clock::QueryCounter(&p1);
    dx9_hook_g_Timing.presentCallTime = p1.QuadPart - p0.QuadPart;

    if (device) {
        DX9_PresentEnd(device, backBuffer, hr);
        device->Release();
    }

    int64_t qpcFreq = GetQpcFreqCached();
    int64_t presentUs = qpcFreq ? ((p1.QuadPart - p0.QuadPart) * 1000000) / qpcFreq : 0;
    if (ownsPresentScope) {
        MaybeWaitForVSyncAfterPresent(presentUs);
    }

    reentryScope.RecordResult(static_cast<long>(hr));
    return hr;

}
HRESULT STDMETHODCALLTYPE DetourReset(IDirect3DDevice9* device,  D3DPRESENT_PARAMETERS* pPresentationParameters) {


    // Also while dormant: Reset fails while a default-pool resource of a retired host generation is alive.
    dx9_hook_g_DX9Capture.ReleaseRetiredHostGeneration(device, "Reset");
    // CE's own default-pool render targets: the pre-overlay snapshot surface has
    // to be gone before the application's Reset, or it fails with D3DERR_INVALIDCALL.
    ce::dx9_pre_third_party::OnDeviceReset();
    if (HookIsShuttingDown())
        return dx9_hook_oReset ? dx9_hook_oReset(device, pPresentationParameters) : D3DERR_INVALIDCALL;
    if (ShouldBypassDX9HooksForDevice(device)) {
        return dx9_hook_oReset(device, pPresentationParameters);
    }
    HookLog("DX9: Reset called");

    // Cleanup OverlayAdapter before reset
    if (g_OverlayAdapter.IsInitialized()) {
        g_OverlayAdapter.Shutdown();
    }

    // Release game-device resources while keeping any leased cross-process
    // transport generation alive on its independent producer.
    if (!dx9_hook_g_DX9Capture.PrepareForDeviceReset()) {
        return D3DERR_DEVICELOST;
    }

    // Config Overrides
    if (pPresentationParameters) {
        const auto& gfx = GetActiveGraphicsConfig();
        dx9_hook_g_WindowedPresent = !!pPresentationParameters->Windowed;
        UINT originalInterval = pPresentationParameters->PresentationInterval;
        UINT originalBackBufferCount = pPresentationParameters->BackBufferCount;
        UINT originalRefresh = pPresentationParameters->FullScreen_RefreshRateInHz;
        EarlyLog("DX9: Reset: Requested MSAA Type=%d, Quality=%lu", pPresentationParameters->MultiSampleType,
                 pPresentationParameters->MultiSampleQuality);

        VSyncOverride vsync = GetVSyncOverride();
        if (vsync.shouldOverride) {
            pPresentationParameters->PresentationInterval = (UINT)vsync.presentInterval;

            // Avoid being pinned to an undesired refresh rate (e.g. 100Hz) in
            // exclusive fullscreen.
            if (!pPresentationParameters->Windowed && vsync.presentInterval > 0 &&
                pPresentationParameters->FullScreen_RefreshRateInHz != 0) {
                static int logCount = 0;
                if (logCount++ < 10) {
                    HookLog("DX9: Reset: Clearing FullScreen_RefreshRateInHz (was %u)",
                            pPresentationParameters->FullScreen_RefreshRateInHz);
                }
                pPresentationParameters->FullScreen_RefreshRateInHz = 0;
            }
        }

        // Backbuffer Count Override
        int count = gfx.backbufferCount;
        if (count >= 2 && count <= 6) {
            pPresentationParameters->BackBufferCount =
                (UINT)count - 1;  // DX9: BackBufferCount is additional buffers (0=1 buffer total)
            HookLog("DX9: Reset: Overriding BackBufferCount to %d", count);
        }

        // MSAA Override
        const char* msaa = gfx.msaaSamples.c_str();
        if (msaa[0] != 'd') {
            IDirect3D9* d3d = nullptr;
            if (SUCCEEDED(device->GetDirect3D(&d3d))) {
                D3DDEVICE_CREATION_PARAMETERS cp;
                if (SUCCEEDED(device->GetCreationParameters(&cp))) {
                    ApplyMSAAOverride(d3d, cp.AdapterOrdinal, cp.DeviceType, pPresentationParameters);
                }
                d3d->Release();
            }
        }

        static int s_ResetOverrideLogCount = 0;
        if (s_ResetOverrideLogCount++ < 20) {
            HookLogImportant(
                "DX9: Reset overrides vsync=%s interval %u->%u refresh %u->%u "
                "backbufferCfg=%d d3dBackBufferCount %u->%u prerender=%.2f",
                gfx.vsyncMode.c_str(), originalInterval, pPresentationParameters->PresentationInterval, originalRefresh,
                pPresentationParameters->FullScreen_RefreshRateInHz, gfx.backbufferCount, originalBackBufferCount,
                pPresentationParameters->BackBufferCount, gfx.cpuPrerenderLimit);
        }
    }

    HRESULT hr = dx9_hook_oReset(device, pPresentationParameters);

    if (SUCCEEDED(hr)) {
        ce::dx9_sampler_state::ResetDevice(device, IsD3D9SamplerInterceptionArmed(device));
        if (pPresentationParameters) {
            dx9_hook_g_WindowedPresent = !!pPresentationParameters->Windowed;
            dx9_hook_g_LivePresentInterval.store(pPresentationParameters->PresentationInterval,
                                                 std::memory_order_release);
            EarlyLog("DX9: Reset SUCCESS: Final MSAA Type=%d, Quality=%lu", pPresentationParameters->MultiSampleType,
                     pPresentationParameters->MultiSampleQuality);
        }
    }

    return hr;

}
HRESULT STDMETHODCALLTYPE DetourResetEx(IDirect3DDevice9Ex* device, 
                                               D3DPRESENT_PARAMETERS* pPresentationParameters, 
                                               D3DDISPLAYMODEEX* pFullscreenDisplayMode) {


    // Also while dormant: Reset fails while a default-pool resource of a retired host generation is alive.
    dx9_hook_g_DX9Capture.ReleaseRetiredHostGeneration(device, "ResetEx");
    ce::dx9_pre_third_party::OnDeviceReset();
    if (HookIsShuttingDown()) {
        return dx9_hook_oResetEx ? dx9_hook_oResetEx(device, pPresentationParameters, pFullscreenDisplayMode)
                                 : D3DERR_INVALIDCALL;
    }
    if (ShouldBypassDX9HooksForDevice(device)) {
        return dx9_hook_oResetEx(device, pPresentationParameters, pFullscreenDisplayMode);
    }
    HookLog("DX9: ResetEx called");

    // Cleanup OverlayAdapter before reset
    if (g_OverlayAdapter.IsInitialized()) {
        g_OverlayAdapter.Shutdown();
    }

    // Release game-device resources while keeping any leased cross-process
    // transport generation alive on its independent producer.
    if (!dx9_hook_g_DX9Capture.PrepareForDeviceReset()) {
        return D3DERR_DEVICELOST;
    }

    // Config Overrides
    if (pPresentationParameters) {
        const auto& gfx = GetActiveGraphicsConfig();
        dx9_hook_g_WindowedPresent = !!pPresentationParameters->Windowed;
        UINT originalInterval = pPresentationParameters->PresentationInterval;
        UINT originalBackBufferCount = pPresentationParameters->BackBufferCount;
        UINT originalRefresh = pPresentationParameters->FullScreen_RefreshRateInHz;
        EarlyLog("DX9: ResetEx: Requested MSAA Type=%d, Quality=%lu", pPresentationParameters->MultiSampleType,
                 pPresentationParameters->MultiSampleQuality);

        VSyncOverride vsync = GetVSyncOverride();
        if (vsync.shouldOverride) {
            pPresentationParameters->PresentationInterval = (UINT)vsync.presentInterval;

            if (!pPresentationParameters->Windowed && vsync.presentInterval > 0 &&
                pPresentationParameters->FullScreen_RefreshRateInHz != 0) {
                static int logCount = 0;
                if (logCount++ < 10) {
                    HookLog("DX9: ResetEx: Clearing FullScreen_RefreshRateInHz (was %u)",
                            pPresentationParameters->FullScreen_RefreshRateInHz);
                }
                pPresentationParameters->FullScreen_RefreshRateInHz = 0;
            }
        }

        // Backbuffer Count Override
        int count = gfx.backbufferCount;
        if (count >= 2 && count <= 6) {
            pPresentationParameters->BackBufferCount = (UINT)count - 1;
            HookLog("DX9: ResetEx: Overriding BackBufferCount to %d", count);
        }

        static int s_ResetExOverrideLogCount = 0;
        if (s_ResetExOverrideLogCount++ < 20) {
            HookLogImportant(
                "DX9: ResetEx overrides vsync=%s interval %u->%u refresh %u->%u "
                "backbufferCfg=%d d3dBackBufferCount %u->%u prerender=%.2f",
                gfx.vsyncMode.c_str(), originalInterval, pPresentationParameters->PresentationInterval, originalRefresh,
                pPresentationParameters->FullScreen_RefreshRateInHz, gfx.backbufferCount, originalBackBufferCount,
                pPresentationParameters->BackBufferCount, gfx.cpuPrerenderLimit);
        }
    }

    HRESULT hr = dx9_hook_oResetEx(device, pPresentationParameters, pFullscreenDisplayMode);

    if (SUCCEEDED(hr)) {
        ce::dx9_sampler_state::ResetDevice(device, IsD3D9SamplerInterceptionArmed(device));
        if (pPresentationParameters) {
            dx9_hook_g_WindowedPresent = !!pPresentationParameters->Windowed;
            dx9_hook_g_LivePresentInterval.store(pPresentationParameters->PresentationInterval,
                                                 std::memory_order_release);
            EarlyLog("DX9: ResetEx SUCCESS: Final MSAA Type=%d, Quality=%lu", pPresentationParameters->MultiSampleType,
                     pPresentationParameters->MultiSampleQuality);
        }
    }

    return hr;

}

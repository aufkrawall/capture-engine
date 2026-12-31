/**
 * DXGI Swapchain Wrapper
 *
 * COM proxy class that wraps IDXGISwapChain1-4 to intercept Present calls,
 * manage overlay resources safely, and prevent FG runtimes from unwrapping.
 */

#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <mutex>
#include "hook/d3d12/dx12_overlay_policy.h"
#include "hook/runtime/hook_common.h"
#include "wrapper_base.h"

// Streamline base interface GUID - blocks NV DLSS/FSR FG from unwrapping
// {ADEC44E2-61F0-45C3-AD9F-1B37379284FF}
static const GUID IID_IStreamlineBaseInterface = {
    0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};

// Forward declare overlay drawing function (implemented in dx12_hook.cpp)
extern void DrawOverlayOnSwapchain(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* pQueue);
extern bool IsOverlayEnabled();

// Independently owned context handed to DXGI as the destruction callback's pData; defined in
// dxgi_destruction_callback_context.h. DXGI can dispatch the callback after the wrapper is
// freed, so the raw wrapper pointer must never be the pData.
namespace ce::swapchain_destruction {
template <typename Target>
class CallbackContext;
}

/**
 * CWrapDXGISwapChain - Full IDXGISwapChain4 wrapper
 *
 * This is the core wrapper that:
 * 1. Intercepts Present calls to draw overlay
 * 2. Handles ResizeBuffers to safely cleanup/recreate overlay resources
 * 3. Blocks FG runtime unwrap attempts
 * 4. Applies VSync and other overrides
 */
class CWrapDXGISwapChain : public IDXGISwapChain4 {
public:
    // Constructors for different swapchain versions
    CWrapDXGISwapChain(IDXGISwapChain* pReal, IUnknown* pDevice);
    CWrapDXGISwapChain(IDXGISwapChain1* pReal, IUnknown* pDevice);
    // Streamline-runtime variant: the real swapchain is caller-owned (Streamline manages its
    // lifecycle and recreates it on FG transitions). The wrapper borrows the CreateSwapChain
    // reference instead of AddRef'ing, mirrors no refs, and must never pin the HWND past
    // Streamline's release — otherwise the runtime's recreate on the same HWND fails with
    // E_ACCESSDENIED and DLSS FG activation breaks.
    CWrapDXGISwapChain(IDXGISwapChain* pReal, IUnknown* pDevice, bool streamlineRuntimeNonRetaining);
    CWrapDXGISwapChain(IDXGISwapChain1* pReal, IUnknown* pDevice, bool streamlineRuntimeNonRetaining);
    virtual ~CWrapDXGISwapChain();

    // Get the real (unwrapped) swapchain - for internal use only
    IDXGISwapChain* GetReal() const {
        return m_pReal;
    }
    // True for the Streamline-runtime (non-retaining) wrapper mode: the wrapper adds no
    // reference to the real swapchain and forwards presents as its only interception.
    bool IsStreamlineRuntimeNonRetaining() const {
        return m_StreamlineRuntimeNonRetaining;
    }
    // True when the deep dxgi!Present body hook cannot see this object's presents because a
    // present interposer implements them (NVIDIA Smooth Motion).
    bool IsPresentInvisibleToDetourHook() const {
        return m_PresentInvisibleToDetourHook;
    }
    // Check if the wrapper is in a zombie state (destroying or shutdown).
    // Called by forwarding methods to safely reject calls during destruction.
    bool IsWrapperZombie() const;

    // ========================================================================
    // IUnknown
    // ========================================================================
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // ========================================================================
    // IDXGIObject
    // ========================================================================
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    // ========================================================================
    // IDXGIDeviceSubObject
    // ========================================================================
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    // ========================================================================
    // IDXGISwapChain
    // ========================================================================
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                            UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    // ========================================================================
    // IDXGISwapChain1
    // ========================================================================
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override;

    // ========================================================================
    // IDXGISwapChain2
    // ========================================================================
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override;

    // ========================================================================
    // IDXGISwapChain3
    // ========================================================================
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                     UINT* pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                             UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue) override;

    // ========================================================================
    // IDXGISwapChain4
    // ========================================================================
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override;

private:
    // The real swapchain we're wrapping
    IDXGISwapChain* m_pReal;

    // Promoted interfaces (cached for efficiency)
    IDXGISwapChain1* m_pReal1;
    IDXGISwapChain2* m_pReal2;
    IDXGISwapChain3* m_pReal3;
    IDXGISwapChain4* m_pReal4;

    // Device reference
    IUnknown* m_pDevice;
    ID3D12CommandQueue* m_pD3D12Queue;  // For DX12 overlay drawing

    // Reference count
    LONG m_RefCount;

    // Atomic reference count for real swapchain lifetime tracking
    std::atomic<int> m_RealSwapchainRefs{0};

    // Streamline-runtime non-retaining mode (see constructor overloads).
    bool m_StreamlineRuntimeNonRetaining = false;

    // True when CE's Present view is the deep dxgi!Present body hook below a foreign overlay
    // chain AND this object's Present is implemented somewhere else — a present interposer's
    // proxy (NVIDIA Smooth Motion). The detour then never sees this swapchain's presents, so
    // delegating to it would leave the frame uncomposited. Fixed at construction: an object's
    // vtable does not change.
    bool m_PresentInvisibleToDetourHook = false;

    // Window handle
    HWND m_hWnd;

    // Interface version (1-4)
    int m_Version;

    // Resource protection
    std::mutex m_ResourceLock;
    std::atomic<bool> m_OverlayResourcesValid;

    // Cached safe pointer for Present() operation
    // Set under m_ResourceLock before releasing mutex
    IDXGISwapChain* m_pRealCached = nullptr;

    // Overlay state
    bool m_IsD3D12;
    bool m_Promoted;  // Lazy promotion flag

    // Flip model detection for FSR FG compatibility
    struct {
        bool active = false;
        bool native = false;
    } m_FlipModel;

    // Destruction notification (DXGI 1.4+)
    UINT m_DestructionCookie = 0;
    // Independently owned callback context (see dxgi_destruction_callback_context.h): DXGI
    // keeps this pData until the real chain is destroyed or the registration is removed, which
    // can outlive the wrapper on the final-Release path (unregister is deliberately skipped
    // there) when foreign references pin the chain.
    ce::swapchain_destruction::CallbackContext<CWrapDXGISwapChain>* m_DestructionCallbackContext = nullptr;
    std::atomic<bool> m_SwapchainDestroyed{false};
    static void WINAPI DestructionCallback(void* pData);
    HRESULT RegisterDestructionCallback();

    // SAFETY: Track if destructor has already run (prevents double-free during
    // shutdown)
    std::atomic<bool> m_DestructorCalled{false};
    // SAFETY: Set when Release() detects external refs reached 0 and begins
    // swapchain destruction. Guards against re-entrant calls (e.g. D3D12/DXGI
    // cleanup calling back into the wrapper via SetPrivateData) before the
    // actual destructor runs.
    std::atomic<bool> m_Releasing{false};

    // Swapchain state tracking
    struct SwapChainState {
        bool isFullscreen = false;
        UINT frameLatency = 2;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT width = 0;
        UINT height = 0;
    } m_State;
    void DetectSwapChainState();

    // Helper methods
    void EnsurePromoted();  // Lazy promotion - only when needed
    void PromoteInterfaces();
    void CleanupOverlayResources();
    void WaitFrameLatency();  // Wait for DWM flip queue room (backbuffer pacing)
    HANDLE EnsureFrameLatencyWaitable(const char* reason);
    void WaitD3D12FocusLossOverlayFenceAfterPresent(
        const char* presentName, int callCount, UINT syncInterval, UINT presentFlags, HRESULT presentHr,
        const ce::dx12_overlay_policy::D3D12DeferredOverlaySignalFlushInfo& flushInfo);
    void ProbeD3D12FocusLossFrameLatencyAfterPresent(const char* presentName, int callCount, UINT syncInterval,
                                                     UINT presentFlags, HRESULT presentHr);

    HANDLE m_hFrameLatencyWaitable = INVALID_HANDLE_VALUE;
    bool m_FrameLatencyWaitableQueried = false;
    // Whether CE added the real swapchain's frame-latency waitable (and so may
    // pace on it); read once on the first pacing wait.
    bool m_CeAddedWaitable = false;
    bool m_CeAddedWaitableQueried = false;
    void DrawOverlay();
    bool IsFSRInternalSwapchain();  // FSR FG internal swapchain detection
    IDXGISwapChain* GetRealSafe();  // Thread-safe real swapchain access
};

// Shutdown safety function - sets the global shutdown flag
void SetSwapchainWrapperShutdown();

// True on the current thread while CWrapDXGISwapChain owns an in-flight Present/Present1 call.
bool IsInWrapperPresent();

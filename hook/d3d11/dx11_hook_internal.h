#pragma once

class D3D11InternalIdentityProbeScope;

struct D3D11ContextVTableOriginals;

struct D3D11PerContextState;

class DX11Capture;

#include <atomic>

#include <cmath>

#include <cstdint>

#include <cstdio>

#include <cstring>

#include <limits>

#include <mutex>

#include <shared_mutex>

#include <string>

#include <unordered_map>

#include <unordered_set>

#include <vector>

#include "common/capture/frame_timing.h"

#include "common/platform/raii_helpers.h"

#include "hook/capture/capture_base.h"

#include "hook/pacing/capture_pacing.h"

#include "hook/runtime/deferred_release.h"

#include "hook/runtime/dll_utils.h"

#include "hook/fg/fg_detection.h"

#include "hook/pacing/fps_limiter.h"

#include "hook/runtime/graphics_api_identity.h"

#include "hook/runtime/hook_common.h"

#include "hook/overlay/overlay_adapter.h"

#include "hook/overlay/overlay_metrics_publisher.h"

#include "hook/metrics/perf_logger.h"

#include "hook/overrides/sampler_override_utils.h"

#include "hook/capture/screenshot_hook.h"

#include "hook/metrics/system_metrics.h"

#include "hook/wrappers/dxgi_swapchain_wrap.h"

#include "hook/hooking/iat_hook.h"

#include "hook/wrappers/wrapper_base.h"

#include "dx11_hook.h"

#include "hook/d3d12/dx12_hook.h"

#include "hook/present/dxgi_shared.h"

#include "hook/runtime/graphics_hook.h"

#include "hook/ddraw/lod_helper.h"

#include "hook/metrics/performance_metrics.h"

// Global Deferred Release Queue for D3D11 resources
// Prevents render thread stalls during resource destruction
extern ce::DeferredReleaseQueue g_DeferredRelease;

#include <d3d10.h>    // For DX10 detection

#include <d3d10_1.h>  // For DX10.1 detection

#include <d3d11.h>

#include <d3d11_1.h>  // For ID3D11DeviceContext1

#include <d3d11_4.h>  // For ID3D11Fence and ID3D11Device5

#include <d3d12.h>    // For ID3D12CommandQueue detection

#include <d3dcompiler.h>

#include <dxgi1_2.h>  // Required for IDXGIResource1 and CreateSharedHandle

#include <dxgi1_4.h>  // For IDXGISwapChain3


#include "hook/hooking/custom_hook.h"

#include "hook/wrappers/d3d11_devicecontext_wrap.h"

#include "hook/hooking/iat_hook.h"

#include "hook/hooking/vtable_hook.h"

#include "hook/wrappers/wrapper_base.h"

extern thread_local unsigned g_D3D11InternalIdentityProbeDepth;

typedef HRESULT(STDMETHODCALLTYPE* D3D11QueryInterface_t)(IUnknown*, REFIID, void**);

typedef HRESULT(STDMETHODCALLTYPE* ResizeBuffers_t)(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width,
                                                    UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);

#ifndef DXGI_PRESENT_ALLOW_TEARING
#define DXGI_PRESENT_ALLOW_TEARING 0x00000200UL
#endif

typedef HRESULT(STDMETHODCALLTYPE* CreateSamplerState_t)(ID3D11Device* pDevice, const D3D11_SAMPLER_DESC* pSamplerDesc,
                                                         ID3D11SamplerState** ppSamplerState);

typedef HRESULT(STDMETHODCALLTYPE* CreatePixelShader11_t)(ID3D11Device* pDevice, const void* pShaderBytecode,
                                                          SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage,
                                                          ID3D11PixelShader** ppPixelShader);

typedef HRESULT(STDMETHODCALLTYPE* CreateDeferredContext11_t)(ID3D11Device* pDevice, UINT ContextFlags,
                                                              ID3D11DeviceContext** ppDeferredContext);

typedef void(STDMETHODCALLTYPE* SetShaderResources11_t)(ID3D11DeviceContext* pContext, UINT StartSlot, UINT NumViews,
                                                        ID3D11ShaderResourceView* const* ppShaderResourceViews);

typedef void(STDMETHODCALLTYPE* SetSamplers11_t)(ID3D11DeviceContext* pContext, UINT StartSlot, UINT NumSamplers,
                                                 ID3D11SamplerState* const* ppSamplers);

typedef void(STDMETHODCALLTYPE* PSSetShader11_t)(ID3D11DeviceContext* pContext, ID3D11PixelShader* pPixelShader,
                                                 ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);

typedef void(STDMETHODCALLTYPE* DrawIndexed11_t)(ID3D11DeviceContext* pContext, UINT IndexCount,
                                                 UINT StartIndexLocation, INT BaseVertexLocation);

typedef void(STDMETHODCALLTYPE* Draw11_t)(ID3D11DeviceContext* pContext, UINT VertexCount, UINT StartVertexLocation);

typedef void(STDMETHODCALLTYPE* DrawIndexedInstanced11_t)(ID3D11DeviceContext* pContext, UINT IndexCountPerInstance,
                                                          UINT InstanceCount, UINT StartIndexLocation,
                                                          INT BaseVertexLocation, UINT StartInstanceLocation);

typedef void(STDMETHODCALLTYPE* DrawInstanced11_t)(ID3D11DeviceContext* pContext, UINT VertexCountPerInstance,
                                                   UINT InstanceCount, UINT StartVertexLocation,
                                                   UINT StartInstanceLocation);

typedef void(STDMETHODCALLTYPE* DrawAuto11_t)(ID3D11DeviceContext* pContext);

typedef void(STDMETHODCALLTYPE* DrawIndexedInstancedIndirect11_t)(ID3D11DeviceContext* pContext,
                                                                  ID3D11Buffer* pBufferForArgs,
                                                                  UINT AlignedByteOffsetForArgs);

typedef void(STDMETHODCALLTYPE* DrawInstancedIndirect11_t)(ID3D11DeviceContext* pContext, ID3D11Buffer* pBufferForArgs,
                                                           UINT AlignedByteOffsetForArgs);

typedef void(STDMETHODCALLTYPE* ExecuteCommandList11_t)(ID3D11DeviceContext* pContext, ID3D11CommandList* pCommandList,
                                                        BOOL RestoreContextState);

// Slots a third-party overlay submits through, hooked for capture exclusion only
// (dx11_pre_third_party_capture.h).
typedef void(STDMETHODCALLTYPE* OMSetRenderTargets11_t)(ID3D11DeviceContext* pContext, UINT NumViews,
                                                        ID3D11RenderTargetView* const* ppRenderTargetViews,
                                                        ID3D11DepthStencilView* pDepthStencilView);

typedef void(STDMETHODCALLTYPE* OMSetRenderTargetsAndUAVs11_t)(
    ID3D11DeviceContext* pContext, UINT NumRTVs, ID3D11RenderTargetView* const* ppRenderTargetViews,
    ID3D11DepthStencilView* pDepthStencilView, UINT UAVStartSlot, UINT NumUAVs,
    ID3D11UnorderedAccessView* const* ppUnorderedAccessViews, const UINT* pUAVInitialCounts);

typedef void(STDMETHODCALLTYPE* CopySubresourceRegion11_t)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource,
                                                          UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ,
                                                          ID3D11Resource* pSrcResource, UINT SrcSubresource,
                                                          const D3D11_BOX* pSrcBox);

typedef void(STDMETHODCALLTYPE* CopyResource11_t)(ID3D11DeviceContext* pContext, ID3D11Resource* pDstResource,
                                                  ID3D11Resource* pSrcResource);

// D3D10 CreateSamplerState hook
typedef HRESULT(STDMETHODCALLTYPE* CreateSamplerState10_t)(ID3D10Device* pDevice,
                                                           const D3D10_SAMPLER_DESC* pSamplerDesc,
                                                           ID3D10SamplerState** ppSamplerState);

#include <algorithm>

#include <atomic>

#include <shared_mutex>

#include <unordered_map>

#include <unordered_set>


#include "d3d11_context_slots.h"

#include "dx11_hook_types.h"

#include "hook/capture/captured_source.h"

#include "dx11_hook_state_types.h"

class DX11Capture : public HookCaptureBase {
public:
    std::recursive_mutex captureMutex;
    ID3D11Texture2D* sharedTextures[CAPTURE_TEXTURE_COUNT]{};
    ID3D11Query* copyQueries[CAPTURE_TEXTURE_COUNT]{};  // GPU sync queries
    // A freshly created EVENT query has never been End()ed, and GetData() on such
    // a query returns DXGI_ERROR_INVALID_CALL rather than S_OK. Slot selection must
    // not read that as "GPU still busy": no slot would ever be picked, so End() would
    // never run, and the capture would wedge permanently. Track issuance explicitly.
    bool copyQueryIssued[CAPTURE_TEXTURE_COUNT]{};
    ID3D11Device* cachedDevice = nullptr;
    ID3D11DeviceContext* cachedContext = nullptr;
    ce::capture::CapturedSource source;
    bool generationResetPending = false;

    // DX10 capture must stay on the real D3D10 device to avoid invalid
    // cross-device copies from a DX10 swapchain buffer into D3D11-owned
    // textures, which can produce corrupted output.
    ID3D10Device* cachedDevice10 = nullptr;
    ID3D10Texture2D* sharedTextures10[CAPTURE_TEXTURE_COUNT]{};
    ID3D10Query* copyQueries10[CAPTURE_TEXTURE_COUNT]{};
    bool isDX10Mode = false;

    // For DXVK games: the game's D3D11 is DXVK's (Vulkan-backed). Shared handles
    // from DXVK are Vulkan-internal IDs the real encoder D3D11 can't open.
    // Fix: create ring buffer textures in a real system D3D11 device (ownedDevice),
    // then import each into DXVK's device for CopyResource.
    ID3D11Device* ownedDevice = nullptr;
    ID3D11DeviceContext* ownedContext = nullptr;
    bool isDXVKMode = false;
    ID3D11Texture2D* dxvkImportedTextures[CAPTURE_TEXTURE_COUNT]{};  // DXVK-side imports

    // DX11.3 Fence Support
    ID3D11Fence* fence = nullptr;
    ID3D11DeviceContext4* context4 = nullptr;  // Needed for Signal
    bool useFences = false;
    UINT64 fenceValue = 0;
    UINT64 slotFenceValues[CAPTURE_TEXTURE_COUNT]{};

    // Keyed Mutex Support (Proper Fix)
    IDXGIKeyedMutex* keyedMutexes[CAPTURE_TEXTURE_COUNT]{};
    bool useKeyedMutex = false;
    bool sharedTextureHandlesAreNt[CAPTURE_TEXTURE_COUNT]{};

    // sharedTextureHandles are in base class
    void Cleanup() override;
    void RequestGenerationReset(IDXGISwapChain* swapChain);
    void CreateSharedResources(uint32_t w, uint32_t h, uint32_t fmt) override;

    // Initialize for DX10 games - capture stays on the real D3D10 device and
    // publishes DXGI shared handles that the media-side D3D11 device opens.
bool InitDX10(IDXGISwapChain* swapChain);

    // Detect if the loaded d3d11.dll is DXVK's (not the system one).
    // DXVK games place their d3d11.dll in the game directory, shadowing System32.
bool IsCurrentD3D11DXVK();

    // Create a real system D3D11 device on the GPU identified by a LUID.
    // Used for DXVK games so ring buffer textures carry valid Windows NT handles.
bool CreateSystemD3D11DeviceForLUID(int32_t luidLowPart, int32_t luidHighPart);
void Init(ID3D11Device* device, IDXGISwapChain* swapChain);

// Wait for a specific query to complete (with timeout)
bool WaitForCopy(ID3D11DeviceContext* context, int idx, DWORD timeoutMs = 10);

    // Get the context to use for DX11 capture operations
ID3D11DeviceContext* GetCaptureContext();

    // How a copy reaches the recording. kHeld: a clean copy taken before a third-party overlay drew, while CE's own
    // overlay belongs in the recording too (third_party_capture_policy.h ShouldHoldCleanFrameForOwnOverlay). It is
    // copied into its ring slot now, and signaled and published by ReleaseHeldFrame once the same Present's overlay
    // pass drew onto that slot (HeldFrameRenderTarget). No frame is copied twice.
    enum class Handoff : uint8_t { kImmediate, kHeld };

    // Capture a frame from the swapchain to shared texture
    // Returns true if frame was captured (or held), false if skipped/dropped
bool CaptureFrame(IDXGISwapChain* swapChain, Handoff handoff = Handoff::kImmediate);

    bool HasHeldFrame();
    // The held copy as a render target of the device the overlay draws with - an ID3D11RenderTargetView*, or an
    // ID3D10RenderTargetView* in D3D10 mode - or 0 when nothing is held or no view could be made.
    uintptr_t HeldFrameRenderTarget();
    // Signals and publishes the held copy; false when nothing was held or the capture was torn down under it.
    bool ReleaseHeldFrame();

private:
    struct HeldFrame {
        bool active = false;
        int slot = -1;
        int64_t timestamp = 0;
        int frameNum = 0;
        FrameColorStamp color;
        uint32_t sourceAttachment = 0;
    };
    // Guarded by captureMutex. CaptureFrame refuses while a copy is held: its slot is not published yet, and a
    // later copy must not reach the ring ahead of it.
    HeldFrame heldFrame;
    // Render-target views of the ring slots for the overlay's mirrored draws, made on first use.
    ID3D11RenderTargetView* slotRenderTargets[CAPTURE_TEXTURE_COUNT]{};
    ID3D10RenderTargetView* slotRenderTargets10[CAPTURE_TEXTURE_COUNT]{};

    // The copy's completion query, its fence signal (or flush) and its ring entry. `color` is that of the
    // moment it was copied.
    bool PublishCopiedSlot(int slot, int64_t timestamp, int frameNum, const FrameColorStamp& color,
                           uint32_t sourceAttachment = 0);
    void ReleaseSlotRenderTargets();
};

    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - static object default construction is non-allocating (members are trivial or empty)
inline DX11Capture dx11_hook_g_DX11Capture;
OverlayConfig GetActiveDX11OverlayConfig(SharedMemoryLayout* shm);
bool CaptureDX11Screenshot(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm, uint64_t requestId);
bool CaptureDX10Screenshot(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm, uint64_t requestId);
// Reads `texture` back into the pending screenshot `requestId`; false when its pixels could not be queued.
bool SaveD3D10TextureAsScreenshot(ID3D10Device* device, ID3D10Texture2D* texture, SharedMemoryLayout* shm,
                                  uint64_t requestId, ce::presentation_color::PresentationContract presentation);
bool CaptureRequestedDX11Screenshot(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm, uint64_t requestId);
void ProcessDX11FrameWithOverlayOrdering(IDXGISwapChain* pSwapChain);

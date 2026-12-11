// Test stubs for hook symbols needed by tests
// These provide minimal implementations to satisfy linker requirements

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <windows.h>
#include <atomic>

#include "hook/streamline/streamline_hook.h"
#include "hook/fg/fg_runtime_state.h"
#include "hook/runtime/hook_common.h"
#include "hook/overlay/custom_overlay_vk.h"
#include "hook/wrappers/vulkan_dxgi_fifo_present.h"

void LayerLog(const char*, ...) {}

namespace CustomOverlay {
VulkanBackend::VulkanBackend(VkDevice device, VkPhysicalDevice physDevice, VkQueue queue, uint32_t queueFamily)
    : device(device), physicalDevice(physDevice), queue(queue), queueFamilyIndex(queueFamily) {}
VulkanBackend::~VulkanBackend() = default;
void VulkanBackend::SetDispatchTable(void* deviceTable, void* instanceTable) {
    deviceDispatch = deviceTable;
    instanceDispatch = instanceTable;
}
bool VulkanBackend::Initialize(int, int, const uint8_t*) {
    return false;
}
void VulkanBackend::Shutdown() {}
void VulkanBackend::Render(const std::vector<DrawVertex>&, const std::vector<uint16_t>&,
                           const std::vector<DrawCommand>&, int, int) {}
}  // namespace CustomOverlay

// Stubs for dxgi_shared.cpp dependencies
bool IsInWrapperPresent() {
    return false;
}

namespace DXGIShared {
void HandleDX12ProcessFrame(IDXGISwapChain*, bool, bool) {}
void HandleDX12RuntimeOwnedOutputFrame(IDXGISwapChain*) {}
void HandleDX11ProcessFrame(IDXGISwapChain*, bool) {}
void HandleDX12ResizeBegin() {}
// Counted so tests can prove a resize path released CE's D3D11 back-buffer views.
std::atomic<int> g_TestHandleDX11ResizeBeginCalls{0};
void HandleDX11ResizeBegin() {
    g_TestHandleDX11ResizeBeginCalls.fetch_add(1, std::memory_order_relaxed);
}
void HandleDX12ResizeEnd() {}
bool DX12_ShouldEagerDrawOverlayBeforeStreamlineStartupBypass(IDXGISwapChain*, bool, bool, bool, bool, bool) {
    return false;
}
}  // namespace DXGIShared
bool DX12_HasPrewarmedActiveStreamlineHandoff(IDXGISwapChain*) { return false; }
bool DX12_PrepareActiveStreamlineHandoffForOutput(IDXGISwapChain*, bool) { return false; }

// The scoped Vulkan FIFO backstop lives in the hook DLL's wrapper unit, which
// the unit-test link does not compile; the DXGIShared present detours call it,
// so tests get an identity no-op (hook/wrappers/vulkan_dxgi_fifo_present.cpp
// owns the real decision).
namespace ce::vulkan_dxgi_fifo {
void ApplyFinalPresentPolicy(IDXGISwapChain*, UINT&, UINT&, FinalPresentVariant) {}
}  // namespace ce::vulkan_dxgi_fifo

// The DX11 frame phases are timed in the hook DLL's DX11 unit (hook/d3d11/dx11_hook_screenshot.cpp),
// which the unit-test link does not compile; the present perf row takes them. Tests set what the next
// take returns, and a take resets it as the real one does.
#include "hook/d3d11/dx11_frame_phases.h"
DX11FramePhases g_TestDX11FramePhases;
DX11FramePhases TakeDX11FramePhases() {
    const DX11FramePhases phases = g_TestDX11FramePhases;
    g_TestDX11FramePhases = {};
    return phases;
}
void DiscardStaleDX11FramePhases() {
    g_TestDX11FramePhases = {};
}
void DX11FramePhasesAddCaptureUs(int64_t elapsedUs) {
    if (elapsedUs > 0) {
        g_TestDX11FramePhases.captureUs += static_cast<int32_t>(elapsedUs);
    }
}

// Stubs for InlineHook - need to match actual class definition
// The real InlineHook is a class with static methods, so we provide definitions here
#include "hook/hooking/inline_hook.h"
#include "hook/hooking/vtable_hook.h"

// Physical frontend lifetime interception is exercised by the real hook DLL in the
// flow suite. The unit-test host must not claim a lifetime hook it did not install.
namespace VTableHook {
Status Create(void*, void*, void**) { return ErrorUnsupportedFunction; }
bool GetOriginal(void*, void*, void**) { return false; }
}  // namespace VTableHook

size_t InlineHook::InstallPublishedBatch(PublishedHookSpec* hooks, size_t count) {
    for (size_t i = 0; hooks && i < count; ++i) {
        hooks[i].installed = false;
        if (hooks[i].outTrampoline) {
            *hooks[i].outTrampoline = nullptr;
        }
    }
    return 0;
}
bool InlineHook::Install(void*, void*, void**) {
    return false;
}
bool InlineHook::InstallPublished(void*, void*, void**, TrampolinePublisher, void*) {
    return false;
}
bool InlineHook::TryGetInstalledTrampoline(void*, void*, void**) {
    return false;
}
void InlineHook::RemoveAll() {}
bool InlineHook::Remove(void*) {
    return true;
}
void* InlineHook::CreateBypassTrampoline(void*) {
    return nullptr;
}

namespace ce::dx12_ffx_suspend_overlay {
void RetireProxy(void*, const char*) {}
}
void* InlineHook::InstallDeepHookPublished(void*, void*, TrampolinePublisher, void*, int,
                                           ce::hook_patch::UnstableSnapshotPolicy, unsigned) {
    return nullptr;
}
void* InlineHook::InstallDeepHookPublishedWithRetry(const char*, const char*, void*, void*, TrampolinePublisher,
                                                    void*, int, unsigned) {
    return nullptr;
}
ce::hook_patch::QuiesceFailure InlineHook::GetLastDeepHookQuiesceFailure() {
    return ce::hook_patch::QuiesceFailure::kNone;
}
bool InlineHook::IsInstalledEntryPatchIntact(void*, void** currentJumpTargetOut) {
    if (currentJumpTargetOut) {
        *currentJumpTargetOut = nullptr;
    }
    return true;
}
bool InlineHook::IsInTrampolinePool(void*) {
    return false;
}

// Stubs for DX12 - C++ linkage (matching header declarations in dx12_hook.h)
// Note: These are regular C++ functions, not extern "C"
void DX12_InvalidateSwapchain() {}
void DX12_ProcessFrameExternal(IDXGISwapChain*) {}
void DX12_AccountOverlayTransportPresent(bool, const char*, const char*) {}
void DX12_BeginOverlayPresentScope(IDXGISwapChain*) {}
void DX12_EndOverlayPresentScope() {}
void DX12_NoteOverlayPresentOriginator(uint8_t) {}
void DX12_NoteOverlayVisibilitySwapchainCreated(IDXGISwapChain*) {}
bool DX12_TryRenderExactPostSLBeforeStartupHandoffPresent(IDXGISwapChain*, const char*) {
    return false;
}
bool DX12_TryRenderExactPostSLOffKeepAliveBeforePresent(IDXGISwapChain*, const char*) {
    return false;
}
void DX12_OnSwapchainResizeBegin() {}
void DX12_OnSwapchainResizeEnd() {}
void DX12_DescribeCaptureBindingForResize(IDXGISwapChain*, char* out, size_t outSize) {
    if (out && outSize != 0)
        out[0] = '\0';
}
bool DX12_ReleaseCaptureForSwapChainResize(IDXGISwapChain*, char* out, size_t outSize) {
    if (out && outSize != 0)
        out[0] = '\0';
    return false;
}
void DX12_SignalFSR4SwapchainRecreated() {}
void DX12_ServiceDeferredECLProbe() {}
void DX12_RetainStreamlineStartupActivationSwapchain(IDXGISwapChain*, const char*) {}
bool DX12_TryInvokePostSLStartupActivationCallback(const char*, bool, bool) {
    return false;
}
DWORD DX12_GetGamePresentThreadId() {
    return 0;
}
HRESULT DX12_RemovedDeviceReason() {
    return S_OK;
}
void DX12_DumpDredIfDeviceRemoved(const char*) {}
void DX12_LogOverlayGpuBreadcrumbs(const char*) {}
void DX12_NoteFfxConfigureForward(uint64_t) {}
void FFXHook_ResetVehDisarmAndRearm() {}
bool DX12_IsNativeFSRInternalNoCallbackCompositionActive() {
    return false;
}
bool DX12_IsLiveSwapchainQueueOriginalGameQueue() {
    return false;
}
bool DX12_IsNativeFSRFGSuspendedDisablePending() {
    return false;
}
void DX12_PublishCaptureAtPresent() {}
void DX12_ObserveNoCallbackFSRTopmostPresent(IDXGISwapChain*, bool, const void*) {}
bool DX12_IsNoCallbackFSRTopmostBatchActive() {
    return false;
}
bool DX12_IsNoCallbackFSRFinalOutputCaptureAvailable() {
    return false;
}
void DX12_ClearNoCallbackFSRTopmostBatch(const char*) {}
bool DX12_IsFFXComposingFrameOwnedByTopmost() {
    return false;
}
bool DX12_CompositeOverlayOntoCachedFFXUiResource() {
    return false;
}
void DX12_ProcessFrameMinimal(IDXGISwapChain*, bool, bool) {}
void DX12_AccountFFXRuntimeOutputForOverlayCoverage(IDXGISwapChain*, bool) {}
bool DX12_ShouldCacheFFXUiResourceForBundle() {
    return false;
}
bool DX12_IsFFXUiResourceCachedForBundle() {
    return false;
}
// FFX proxy-swapchain Present hook (game-thread composite driver): tests exercise DetourPresent's fallback
// arm, so the proxy driver reports not-driving here.
bool DX12_IsFFXProxyPresentHookDriving() {
    return false;
}
bool DX12_IsFFXProxyPresentHookInstalled() {
    return false;
}
bool DX12_IsCurrentThreadInsideFFXProxyPresentPrework() {
    return false;
}
bool DX12_TryInstallFFXProxyPresentHook(void*, void*, const char*) {
    return false;
}
void DX12_RemoveFFXProxyPresentHook(const char*) {}
void DX12_LogFFXProxyPresentHookFreezeDiagnostics(const char*) {}

// DX12_SetCommandQueue is extern "C" in the header
extern "C" void DX12_SetCommandQueue(ID3D12CommandQueue*) {}

// Stubs for DX11
extern "C" void DX11_ProcessFrameExternal(IDXGISwapChain*) {}
void ApplyPrerenderLimit(IDXGISwapChain*, float, bool) {}
bool D3D11PrerenderSignalPending() {
    return false;
}
void D3D11PrerenderAfterPresent() {}
int32_t TakeD3D11PrerenderWaitUs() {
    return 0;
}

// Stubs for custom_overlay_dx12.cpp
HRESULT D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION version,
                                    ID3DBlob** blob, ID3DBlob** errors) {
    using Serialize = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION,
                                      ID3DBlob**, ID3DBlob**);
    const HMODULE module = GetModuleHandleW(L"d3d12.dll");
    const auto serialize = module ? reinterpret_cast<Serialize>(GetProcAddress(module, "D3D12SerializeRootSignature"))
                                  : nullptr;
    return serialize ? serialize(desc, version, blob, errors) : E_NOTIMPL;
}

namespace ce::sharpen {
void ExecutePostProcessCommandList(ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
}
}

// Stubs for freeze_watchdog.cpp
extern "C" BOOL MiniDumpWriteDump(HANDLE, DWORD, HANDLE, int, void*, void*, void*) {
    return FALSE;
}

// Stubs for hook_common.cpp
#include "common/config/config.h"
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - static object default construction is non-allocating (members are trivial or empty)
static AppConfig g_LocalConfigInstance{};
AppConfig* g_pLocalConfig = &g_LocalConfigInstance;
static std::atomic<bool> g_TestPreferredOverlayFGPublicationStateValid{false};
static std::atomic<bool> g_TestPreferredOverlayFGPublicationStateActive{false};
static std::atomic<int> g_TestPreferredOverlayFGPublicationStateRuntimeMode{
    static_cast<int>(ce::fg_runtime::RuntimeMode::kOff)};
static std::atomic<uint64_t> g_TestOverlayFGPublicationSequence{0};
static std::atomic<uint64_t> g_TestPreferredOverlayFGPublicationStateSequence{0};
bool IsProcessTerminating() {
    return false;
}

uint64_t HookAllocateOverlayFGPublicationSequence() {
    return g_TestOverlayFGPublicationSequence.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void TestStubSetPreferredOverlayFGPublicationState(bool valid, bool active, ce::fg_runtime::RuntimeMode runtimeMode) {
    g_TestPreferredOverlayFGPublicationStateActive.store(active, std::memory_order_release);
    g_TestPreferredOverlayFGPublicationStateRuntimeMode.store(static_cast<int>(runtimeMode), std::memory_order_release);
    if (valid) {
        g_TestPreferredOverlayFGPublicationStateSequence.store(HookAllocateOverlayFGPublicationSequence(),
                                                               std::memory_order_release);
    } else {
        g_TestPreferredOverlayFGPublicationStateSequence.store(0, std::memory_order_release);
    }
    g_TestPreferredOverlayFGPublicationStateValid.store(valid, std::memory_order_release);
}

void TestStubResetPreferredOverlayFGPublicationState() {
    TestStubSetPreferredOverlayFGPublicationState(false, false, ce::fg_runtime::RuntimeMode::kOff);
}

bool HookIsPostSLOverlayActiveButUnconfirmed() {
    return false;
}

bool HookHasPostSLSyntheticStartupActivationEntered() {
    return false;
}

bool HookIsPostSLOverlayConfirmedRendering() {
    return false;
}

bool HookIsPostSLOverlayConfirmedButStartupSettling() {
    return false;
}

bool HookIsPostSLOverlayConfirmedButRuntimeStateStabilizing() {
    return false;
}

int HookGetPostSLRuntimeStateStabilizationLastFrame() {
    return 12;
}

bool HookIsPostSLOverlayConfirmedButGetStateOffWarmupProtected() {
    return false;
}

int HookGetPostSLGetStateOffWarmupProtectionLastFrame() {
    return 30;
}

bool HookHasFSRFGHistory() {
    return false;
}

bool HookHasExplicitStreamlineSetOptionsActivation() {
    return false;
}

bool HookHasSafePostFSRBootstrapPath() {
    return false;
}

bool HookHasRuntimeOwnedNativeFGPresentPath() {
    return false;
}

bool HookTryGetPreferredOverlayFGPublicationState(PreferredOverlayFGPublicationState* state) {
    if (!state || !g_TestPreferredOverlayFGPublicationStateValid.load(std::memory_order_acquire)) {
        return false;
    }

    state->valid = true;
    state->active = g_TestPreferredOverlayFGPublicationStateActive.load(std::memory_order_acquire);
    state->runtimeMode = static_cast<ce::fg_runtime::RuntimeMode>(
        g_TestPreferredOverlayFGPublicationStateRuntimeMode.load(std::memory_order_acquire));
    state->sequence = g_TestPreferredOverlayFGPublicationStateSequence.load(std::memory_order_acquire);
    return true;
}

void HookUpdatePreferredOverlayFGPublicationState(bool active, ce::fg_runtime::RuntimeMode runtimeMode, const char*) {
    TestStubSetPreferredOverlayFGPublicationState(true, active, runtimeMode);
}

// Stubs for streamline_hook.cpp (StreamlineHook namespace)
namespace StreamlineHook {
ExternalOverlayPresentGuard::ExternalOverlayPresentGuard() {}
ExternalOverlayPresentGuard::~ExternalOverlayPresentGuard() {}
bool IsExternalOverlayPresentGuardActive() {
    return false;
}
bool IsExternalOverlayPluginLookupGuardReady() {
    return false;
}
void FlushSuppressedSetOptionsOffIfNeeded() {}
void ReconcileFrontSignal(const char*) {}
}  // namespace StreamlineHook

#include "hook/streamline/streamline_interposer_takeover.h"
namespace ce::streamline_interposer_takeover {
bool IsSupersededInterposerModule(HMODULE) {
    return false;
}
}  // namespace ce::streamline_interposer_takeover

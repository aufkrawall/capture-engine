#pragma once

namespace DXGIShared {
struct SteamNullCallbackRecoveryContext;
}

namespace DXGIShared {
class ScopedSteamNullCallbackRecoveryGuard;
}

namespace DXGIShared {
struct PresentCallContext;
}

#include "dxgi_shared.h"
#include "hook/present/dxgi_limiter_stage.h"
#include "hook/present/dxgi_shared_detail/present_pacing_scope.h"
#include "present_vtable_dispatch.h"
#include "swapchain_probe_memo.h"

#include "hook/present/dxgi_shared_detail/steam_null_callback.h"

#include "steam_recovery_armed_threads.h"

#include "common/platform/raii_helpers.h"

#include "hook/d3d11/dx11_hook.h"

#include "hook/d3d12/dx12_hook.h"

#include "hook/streamline/streamline_hook.h"

#include "hook/hooking/inline_hook.h"

#include "hook/hooking/vtable_hook.h"

#include "hook/wrappers/wrapper_base.h"

#include "common/config/config.h"

#include "hook/d3d12/dx12_overlay_policy.h"

#include "hook/fg/fg_detection.h"

#include "hook/fg/fg_session_state.h"

#include "hook/pacing/fps_limiter.h"

#include "hook/runtime/freeze_watchdog.h"

#include "hook/runtime/hook_common.h"

#include "common/logging/logging.h"

#include "hook/overlay/overlay_compat.h"

#include "hook/overlay/overlay_metrics_publisher.h"

#include "hook/metrics/perf_logger.h"

#include "hook/metrics/performance_metrics.h"

#include "present_stage_cost.h"
#include "present_stall_attribution.h"

#include <d3d10.h>

#include <d3d10_1.h>

#include <d3d11.h>

#include <d3d12.h>

#include <dxgi1_4.h>

#include <intrin.h>

#include <psapi.h>

#include <windows.h>

#include <atomic>

#include <chrono>

#include <cmath>

#include <cstdint>

#include <mutex>

#include <unordered_set>

// Original function pointers
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);

typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers1)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                                       const UINT*, IUnknown* const*);

typedef HRESULT(STDMETHODCALLTYPE* PFN_SetColorSpace1)(IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE);

namespace DXGIShared {
// Every Present the detour hands on to the runtime goes through here, so the
// detour's stage accounting charges it to the runtime and never to CE
// (present_stage_cost.h). CallOriginalPresent opens the same scope itself.
inline HRESULT ForwardPresentThrough(PFN_Present present, IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags) {
    ce::present_stage_cost::StageScope forwardStage(ce::present_stage_cost::Stage::kForward);
    return present(pSwapChain, SyncInterval, Flags);
}
inline HRESULT ForwardPresent1Through(PFN_Present1 present, IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                      const DXGI_PRESENT_PARAMETERS* pParams) {
    ce::present_stage_cost::StageScope forwardStage(ce::present_stage_cost::Stage::kForward);
    return present(pSwapChain, SyncInterval, Flags, pParams);
}

enum class DX12StartupPresentMode {
    kNone,
    kPassThroughOriginal,
};
}

#if defined(__clang__) || defined(__GNUC__)
#define CE_CAPTURE_RETURN_ADDRESS() __builtin_return_address(0)
#elif defined(_MSC_VER)
#define CE_CAPTURE_RETURN_ADDRESS() _ReturnAddress()
#else
#define CE_CAPTURE_RETURN_ADDRESS() nullptr
#endif

bool IsShuttingDown();

extern bool IsInWrapperPresent();

void NoteDX12PresentResultForVtablePath(IDXGISwapChain* swapChain, const char* presentName, UINT syncInterval, UINT presentFlags, HRESULT presentHr);

void InvokeDX12WaitForOverlayCompletion(ID3D12CommandQueue* pQueue);

void InvokeDX12FlushDeferredSignal();

// The capture's copy-fence progress for the Present-stall attribution (present_stall_attribution.h).
CaptureCopyProgress InvokeDX12SampleCaptureCopyProgress();
size_t InvokeDX12NoteCapturePresentDownCall(const CapturePresentDownCall* present, CaptureCopyGpuSample* out,
                                            size_t capacity);

// Flushes the deferred DX12 overlay fence Signal after a hooked Present unless
// the presentation queue is AMD's native FSR queue (policy: overlay_submission.h).
void FlushDX12DeferredOverlaySignalAfterHookedPresent(bool isD3D12Swapchain, const char* presentName);

namespace DXGIShared {
bool QuerySwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE& colorSpace);
bool RecordSwapChainColorSpace(IDXGISwapChain* swapChain, DXGI_COLOR_SPACE_TYPE colorSpace, bool* changed);
ce::presentation_color::Encoding ResolveSwapChainPresentationEncoding(IDXGISwapChain* swapChain, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE* trackedColorSpace, bool* hasTrackedColorSpace);
}

namespace DXGIShared {
void DX12_RegisterThirdPartyOverlaySwapchain(IDXGISwapChain* pSwapChain, const char* creatorModulePath);
}

namespace DXGIShared {
void DX12_UnregisterThirdPartyOverlaySwapchain(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
bool DX12_IsThirdPartyOverlaySwapchain(IDXGISwapChain* pSwapChain);
bool ShouldBypassThirdPartyOverlayPresent(IDXGISwapChain* swapchain, bool callerFromThirdPartyOverlay,
                                         const char* callerModulePath, const char* presentName);
}

namespace DXGIShared {
bool DX12_IsStartupBlockingOverlayTaggedSwapchain(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void BeginPostSLOffKeepAlivePresentScope();
}

namespace DXGIShared {
void EndPostSLOffKeepAlivePresentScope();
}

namespace DXGIShared {
void MarkPostSLOffKeepAlivePrePresentDrawn();
}

namespace DXGIShared {
bool WasPostSLOffKeepAlivePrePresentDrawn();
}

namespace DXGIShared {
void MarkPostSLPresentedOutputCaptureRouted();
}

namespace DXGIShared {
bool WasPostSLPresentedOutputCaptureRouted();
}

namespace DXGIShared {
bool IsRecursivePresent();
}

namespace DXGIShared {
void ReleasePresent();
}

namespace DXGIShared {
bool IsRecursiveResize();
}

namespace DXGIShared {
void ReleaseResize();
}

namespace DXGIShared {
bool ShouldBypassDX12InvisibleWindowPresent(IDXGISwapChain* pSwapChain, const char* presentName);
}

namespace DXGIShared {
HRESULT WINAPI SteamDummyRenderingCallback(IDXGISwapChain* /*pSwapChain*/, UINT /*SyncInterval*/, UINT /*Flags*/);
}

namespace DXGIShared {
bool IsReadableMemory(const void* ptr, size_t size);
}

namespace DXGIShared {
void* SelectSteamNullCallbackRecoveryTarget(const SteamNullCallbackRecoveryContext& recoveryContext);
}

namespace DXGIShared {
void** ResolveSteamNullCallbackSlotFromFault(uintptr_t returnAddress, uintptr_t steamStart, uintptr_t steamEnd);
}

namespace DXGIShared {
LONG CALLBACK SteamOverlayInitVehHandler(PEXCEPTION_POINTERS ep);
}

namespace DXGIShared {
PFN_Present EnsurePresentBypassTrampoline();
}

namespace DXGIShared {
bool IsSteamOverlayModule(const char* overlayModule);
}

namespace DXGIShared {
// Resolve a runtime-allocated Present hook thunk (`FF 25 00 00 00 00` + absolute
// pointer) to the real handler address inside the owning overlay DLL. Returns the
// hook address unchanged when it is not a resolvable thunk.
const void* ResolveExternalPresentHookThunkTarget(const void* externalHook);
}

namespace DXGIShared {
// Resolve the owning module path of a foreign Present hook (following its thunk
// when present). Returns false when no module backs the handler.
bool ResolveExternalPresentHookOwnerPath(const void* externalHook, char* modulePathOut, size_t modulePathOutCount);
}

namespace DXGIShared {
// True when `address` is committed, executable memory (no loader calls).
bool IsExecutableCodeAddress(const void* address);
}

namespace DXGIShared {
// True when control may still be transferred to this foreign Present handler: the entry, and
// for an E9/FF25 thunk the address it forwards to, must be committed executable memory. A
// handler captured once at install time goes stale when the owning overlay rebuilds or frees
// its runtime-allocated thunk.
bool IsCallableForeignPresentHandler(const void* handler);

// Re-derive the saved foreign Present hook from whoever owns the live dxgi!Present entry now.
PFN_Present RefreshExternalOverlayPresentHookFromLiveEntry();

// Saved foreign Present handler, validated (and refreshed when stale). nullptr means there is
// no safe foreign transport and the caller must use CE's clean DXGI bypass.
PFN_Present GetCallableExternalOverlayPresentHook();
}

namespace DXGIShared {
// Authoritative "does this foreign Present chain belong to Steam" classification.
// Resolves the thunk target into a module when possible; for unresolvable thunks
// falls back to load-order evidence (the most recently loaded overlay owns the
// entry jump) and then to the loaded-module name.
bool IsExternalPresentHookSteamChain(const void* externalHook);
}

namespace DXGIShared {
// Present-hot-path wrapper classifying the currently saved external Present hook.
bool IsCurrentExternalPresentHookSteamChain();
}

namespace DXGIShared {
bool IsStreamlineModuleHandle(HMODULE moduleHandle);
// The Streamline plugin API, whatever the module is called. Loader-notification safe: no lock of CE's.
bool ExportsStreamlinePluginApi(HMODULE moduleHandle);
}

namespace DXGIShared {
bool IsCaptureHookModulePath(const char* modulePath);
}

namespace DXGIShared {
bool IsCodeAddressFromStreamlineModule(const void* codeAddress);
}

namespace DXGIShared {
bool TryGetModulePathFromCodeAddress(const void* codeAddress, char* modulePathOut, size_t modulePathOutCount, HMODULE* moduleOut = nullptr);
}

namespace DXGIShared {
bool HasStartupBlockingOverlayModuleInCurrentStack();
}

namespace DXGIShared {
bool HasStreamlineModuleInCurrentStack();
}

namespace DXGIShared {
bool IsWrappedSwapChainObject(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
APIType DetectAPIType(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
bool ShouldForceSteamDX12Bypass(IDXGISwapChain* pSwapChain, bool bypassAvailable, bool slLoaded,
                                const char** overlayModuleOut = nullptr, bool* isD3D12SwapChainOut = nullptr);
// The same answer for a D3D12 Present whose context already holds what the swapchain would be asked again.
bool ShouldForceSteamDX12BypassForD3D12Present(bool bypassAvailable, bool slLoaded, bool inWrapperPresent,
                                               bool wrappedSwapchain);
}

namespace DXGIShared {
bool ShouldForceThirdPartyOverlayBypass(IDXGISwapChain* pSwapChain, bool bypassAvailable, const char** overlayModuleOut = nullptr);
}

namespace DXGIShared {
DX12StartupPresentMode GetDX12StartupPresentMode(bool bypassAvailable, const char** overlayModuleOut = nullptr, int* passIndexOut = nullptr);
}

namespace DXGIShared {
bool IsVulkanPrimary();
}

namespace DXGIShared {
UINT ResolvePresentFrameLatencyOverride(const char** sourceOut);
}

namespace DXGIShared {
void WaitBackbufferFrameLatency(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
bool WaitFlipQueuePacingObject(HANDLE waitable, const char* context);
}

namespace DXGIShared {
void ApplyPresentFrameLatencyOverrides(IDXGISwapChain* pSwapChain);
// The FPS limiter stage of the normal Present route (capture sync, general cap,
// frame-latency overrides), for a final-output Present that a routing branch
// forwards through a bypass trampoline before the normal route's limiter runs.
// Callers pair it with g_SharedFpsLimiter.ApplyPostPresent() after a successful
// forward, exactly like the normal route. A Present that the swapchain wrapper
// owns was already paced by the wrapper, so the limiter is skipped for it.
// callbackProvenRuntimeOutput selects the same PresentSite as the normal route.
void ApplyFpsLimiterBeforeBypassedFinalOutputPresent(IDXGISwapChain* pSwapChain, bool wrapperOwnsPresent,
                                                     bool callbackProvenRuntimeOutput, const char* route);
}

namespace DXGIShared {
PerformanceMetrics* GetPerformanceMetrics();
}

namespace DXGIShared {
uint32_t GetLatestSourceFrameIndex();
}

namespace DXGIShared {
void SetLatestSourceFrameIndex(uint32_t frameIndex);
}

namespace DXGIShared {
APIType DetectAPIType(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void* GetPresentAddress(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void* GetPresent1Address(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void InstallHooksIfPending(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
bool IsThirdPartyOverlayLoaded();
}

namespace DXGIShared {
bool IsReadableMemory(const void* ptr, size_t size);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, const DXGI_PRESENT_PARAMETERS* pPresentParameters);
}

namespace DXGIShared {
bool HasExternalEntryHook(const void* target);
}

namespace DXGIShared {
void* ResolveE9JmpTarget(void* funcAddress);
}

namespace DXGIShared {
void* ResolveFF25JmpTarget(void* funcAddress);
}

namespace DXGIShared {
bool TrampolineChainsToExternalOverlay(void* trampoline, void* externalHook);
}

namespace DXGIShared {
bool IsSteamExternalChainTrampoline(void* trampoline, void* externalHook, bool isD3D12SwapChain);
}

namespace DXGIShared {
PFN_Present EnsurePresentBypassTrampoline();
}

namespace DXGIShared {
PFN_Present1 EnsurePresent1BypassTrampoline();
}

namespace DXGIShared {
bool TryReadSteamOverlayNullCallbackSlot(void** callbackValueOut);
}

namespace DXGIShared {
// Discover Steam's Present-shaped callback slot(s) in the loaded overlay module.
// Read-only: CE inspects them to decide whether invoking Steam is safe, and never
// writes into them (a speculative write makes Steam skip its own hook install and
// chain to a raw Present, dropping every overlay below Steam).
size_t DiscoverSteamNullCallbackSlots(HMODULE steamModule, uintptr_t* slotsOut, size_t maxSlots);
}

namespace DXGIShared {
bool TryGetSwapChainBackBufferIndex(IDXGISwapChain* pSwapChain, UINT* indexOut);
}

namespace DXGIShared {
bool TryInvokeGuardedExternalSteamOverlayPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, const char* reason, HRESULT* resultOut);
}

namespace DXGIShared {
// Called after CE wrapped the FG runtime's own swapchain (Streamline runtime create). When two
// or more foreign overlays share the Present entry, this removes CE's entry prepend
// (ownership-checked) and publishes the leave-entry state, so the foreign chain is byte-identical
// to a process without CE and the wrapper is CE's interception for runtime presents too.
// `pRealSwapChain` is the unwrapped real swapchain the wrapper now forwards for.
void MaybeTransitionPresentEntryToForeignChainForWrappedRuntimeSwapchain(IDXGISwapChain* pRealSwapChain,
                                                                         const char* source);
}

namespace DXGIShared {
// Wrapper-mode PostSL service: invoke the gated PostSL overlay callback from a wrapped
// Streamline runtime Present (leave-entry mode), mirroring the entry-hook routing's
// "confirmed standalone Streamline Present on the normal route" invocation.
void MaybeInvokePostSLOverlayRenderFromWrappedRuntimePresent(IDXGISwapChain* pSwapChain, const char* source);
}

namespace DXGIShared {
bool IsSLInterposerLoaded();
}

namespace DXGIShared {
bool IsSLInterposerLoaded();
}

namespace DXGIShared {
bool ShouldKeepSLPresentRoutingDisabledNow(ce::fg_runtime::RuntimeMode* runtimeModeOut = nullptr, bool* runtimeOwnedNativeFGPresentPathOut = nullptr);
}

namespace DXGIShared {
void DetectSLPresentHook();
}

namespace DXGIShared {
void UpdateDXGIPresentMetricsAndPublish(bool isFirstHook, const char* publicationSource);
// The publication half: `advanceApplicationFrameRate` false for a present that carries no application frame.
void PublishDXGIPresentMetrics(bool isFirstHook, bool advanceApplicationFrameRate, const char* publicationSource);
// dxgi_shared_present_runtime_output.cpp: the Present of a swapchain a frame-generation runtime presents itself.
HRESULT ExecuteRuntimeOwnedOutputPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                         const DXGI_PRESENT_PARAMETERS* pPresentParameters, bool present1);
// d3d12: CE's overlay, capture and post-process for one such output, on the runtime's present queue.
void HandleDX12RuntimeOwnedOutputFrame(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void RefreshLivePresentHooksForSwapchainIfNeeded(IDXGISwapChain* pSwapChain, const char* source);
}

namespace DXGIShared {
bool IsDlssToggleEagerOverlayEnabled();
}

namespace DXGIShared {
void MaybeEagerDrawOverlayBeforeStreamlineStartupBypass(IDXGISwapChain* pSwapChain, bool isD3D12, bool streamlineFGRunning, bool postSLConfirmedRendering, bool hadFSRFGPhase, bool explicitSetOptionsActivation, const char* site);
}

namespace DXGIShared {
PresentCallContext CapturePresentCallContext(IDXGISwapChain* pSwapChain, const void* detourCallerAddress, APIType api, bool presentBypassAvailable, bool wrappedSwapchain);
}

namespace DXGIShared {
HRESULT ExecuteStartupRouting(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, PresentCallContext& ctx, bool* earlyReturn);
// A Present a CE wrapper already processed, in a process with nothing else to route (WrapperOwnedPresentNeedsNoRouting).
HRESULT ExecuteWrapperOwnedPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, APIType api,
                                   bool wrappedSwapchain, bool inWrapperPresent);
// What every Present1 passes through whichever way it goes on. False: it ends here with `*result`.
bool ExecuteCommonPresent1Routing(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                  const DXGI_PRESENT_PARAMETERS* pPresentParameters, APIType api, HRESULT* result);
// `presentSlot`: the method-table entry this Present goes through.
bool PresentSwapchainProbesOk(IDXGISwapChain* pSwapChain, size_t presentSlot, ce::present_probe::SwapchainProbeMemo& memo);
}

namespace DXGIShared {
HRESULT ExecutePresentCore(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, const PresentCallContext& ctx);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, const DXGI_PRESENT_PARAMETERS* pPresentParameters);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourResizeBuffers(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
// Reconcile-only claim: forwards the application's resize after making the
// flags CE added at creation agree with the real chain. Used on swapchains CE
// otherwise leaves completely alone.
extern PFN_ResizeBuffers dxgi_shared_oResizeBuffersReconcile;
extern PFN_ResizeBuffers1 dxgi_shared_oResizeBuffers1Reconcile;
extern void* dxgi_shared_s_resizeReconcileTarget;
extern void* dxgi_shared_s_resize1ReconcileTarget;
// True when CE's reconcile-only resize hooks patched the functions this chain's ResizeBuffers
// (and ResizeBuffers1, when it has one) lead to.
bool IsSwapchainResizeCoveredByReconciliationHooks(IDXGISwapChain* pSwapChain);
HRESULT STDMETHODCALLTYPE DetourResizeBuffersReconcileOnly(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width,
                                                           UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
HRESULT STDMETHODCALLTYPE DetourResizeBuffers1ReconcileOnly(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width,
                                                            UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags,
                                                            const UINT* pCreationNodeMask,
                                                            IUnknown* const* ppPresentQueue);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourResizeBuffers1(IDXGISwapChain* pSwapChain, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue);
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourSetColorSpace1(IDXGISwapChain* pSwapChain, DXGI_COLOR_SPACE_TYPE colorSpace);
}

namespace DXGIShared {
HRESULT SetSwapChainColorSpaceFromWrapper(IDXGISwapChain3* callableSwapChain, IDXGISwapChain* identitySwapChain, DXGI_COLOR_SPACE_TYPE colorSpace);
}

namespace DXGIShared {
void PublishSetColorSpace1Trampoline(void* trampoline, void* target);
void* ReadSwapChainSetColorSpace1Method(IDXGISwapChain* swapChain);
void ClearSwapChainFirstSightCertainty(IDXGISwapChain* swapChain);
}

namespace DXGIShared {
bool InstallSetColorSpace1InlineHook(IDXGISwapChain* pSwapChain, const char* source);
}

namespace DXGIShared {
bool InstallHooks(IDXGISwapChain* pSwapChain, bool presentOnly);
}

namespace DXGIShared {
bool HasPresentInlineHooks();
}

namespace DXGIShared {
bool HasPresentDetourHooks();
}

namespace DXGIShared {
bool CanSafelyInstallExternalPresentDetourPath(bool requiresBypassTrampoline, bool bypassTrampolineAvailable);
}

namespace DXGIShared {
void SetPendingSwapChainForLazyHook(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void InstallHooksIfPending(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void Init();
}

namespace DXGIShared {
bool InstallPresentInlineHooks(IDXGISwapChain* pSwapChain);
}

namespace DXGIShared {
void RemovePresentHooks();
}

namespace DXGIShared {
void ReleaseSwapchainPresentVTableHooksForRuntimeHandoff(const char* reason);
}

namespace DXGIShared {
void RepairVTableHooksIfNeeded();
}

namespace DXGIShared {
void RemoveSwapchainVTableHooks();
}

namespace DXGIShared {
bool AttemptSteamDX12OverlayInit(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, PFN_Present presentOriginal, PFN_Present presentBypass, HRESULT* resultOut);
}

namespace DXGIShared {
HRESULT CallOriginalPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags);
HRESULT CallOriginalPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags, const DXGI_PRESENT_PARAMETERS* pParams);
class DX11PresentPerfRow;
// DetourPresent1's last step: through Streamline's routing while it is active, timed by `perfRow`.
HRESULT ForwardFinalPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                             const DXGI_PRESENT_PARAMETERS* pParams, DX11PresentPerfRow& perfRow, bool d3d12);
HRESULT HandleReentrantPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,
                                const DXGI_PRESENT_PARAMETERS* pParams, APIType api, bool observerOnlyMode);
void DisableSLPresentRouting();
}

#include "hook/present/dxgi_shared_detail/present_state_globals.h"

namespace DXGIShared {
struct SteamNullCallbackRecoveryContext {
    const char* context = "unknown";
    const char* reason = nullptr;
    void* hook = nullptr;
    void* bypass = nullptr;
    bool streamlineStackActive = false;
    bool pluginLookupGuardReady = false;
    // Set only while a guard on THIS thread is armed. The vectored handler is
    // process-wide, so this is what keeps it from acting on another thread's
    // fault.
    bool active = false;
};
}

namespace DXGIShared {
// Registers SteamOverlayInitVehHandler once for the process lifetime. It is
// inert unless the faulting thread has an armed recovery context, so there is no
// reason to add and remove a process-wide handler around every Present (which
// took the loader's vectored-handler lock and allocated twice per frame).
bool EnsureSteamNullCallbackRecoveryHandlerRegistered();
}

namespace DXGIShared {
class ScopedSteamNullCallbackRecoveryGuard {
public:
    ScopedSteamNullCallbackRecoveryGuard(bool enabled, const char* context, const char* reason, void* hook,
                                         void* bypass, bool streamlineStackActive, bool pluginLookupGuardReady)
        : previousContext_(dxgi_shared_s_steamNullCallbackRecoveryContext) {
        if (!enabled) {
            return;
        }

        if (!EnsureSteamNullCallbackRecoveryHandlerRegistered()) {
            HookLogImportant(
                "Guarded Steam Present hook failed to register the Steam null-callback VEH recovery "
                "(context=%s reason=%s hook=%p bypass=%p streamlineStack=%d pluginGuard=%d err=%lu)",
                context ? context : "unknown", reason ? reason : "Present", hook, bypass, streamlineStackActive ? 1 : 0,
                pluginLookupGuardReady ? 1 : 0, GetLastError());
            return;
        }
        // Registered before the thread-local context is armed: the process-wide handler asks this set first
        // (steam_recovery_armed_threads.h) and must never read thread-local storage of a thread that is not in it.
        const ce::steam_recovery::ArmResult armResult =
            ce::steam_recovery::g_armedThreads.Arm(GetCurrentThreadId(), &armedSlot_);
        if (armResult == ce::steam_recovery::ArmResult::kFull) {
            HookLogImportant("Guarded Steam Present hook could not arm Steam null-callback VEH recovery: no free "
                             "armed-thread slot (context=%s tid=0x%04lX)",
                             context ? context : "unknown", GetCurrentThreadId());
            return;
        }
        ownsArmedThread_ = armResult == ce::steam_recovery::ArmResult::kArmed;
        dxgi_shared_s_steamNullCallbackRecoveryContext = SteamNullCallbackRecoveryContext{
            context ? context : "unknown", reason, hook, bypass, streamlineStackActive, pluginLookupGuardReady, true,
        };
        armed_ = true;
        static std::atomic<int> s_guardInstallLogCount{0};
        const int logCount = s_guardInstallLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (logCount <= 20 || logCount == 50 || (logCount % 500) == 0) {
            HookLogImportant(
                "Guarded Steam Present hook armed Steam null-callback VEH recovery #%d "
                "(context=%s reason=%s hook=%p bypass=%p streamlineStack=%d pluginGuard=%d tid=0x%04lX)",
                logCount, context ? context : "unknown", reason ? reason : "Present", hook, bypass,
                streamlineStackActive ? 1 : 0, pluginLookupGuardReady ? 1 : 0, GetCurrentThreadId());
        }
    }

    ~ScopedSteamNullCallbackRecoveryGuard() {
        dxgi_shared_s_steamNullCallbackRecoveryContext = previousContext_;
        if (ownsArmedThread_) {
            ce::steam_recovery::g_armedThreads.Disarm(armedSlot_);
        }
    }

    ScopedSteamNullCallbackRecoveryGuard(const ScopedSteamNullCallbackRecoveryGuard&) = delete;
    ScopedSteamNullCallbackRecoveryGuard& operator=(const ScopedSteamNullCallbackRecoveryGuard&) = delete;

    bool IsInstalled() const {
        return armed_;
    }

private:
    SteamNullCallbackRecoveryContext previousContext_;
    bool armed_ = false;
    // The registration in ce::steam_recovery::g_armedThreads this guard made (an outer guard on the same
    // thread keeps its own).
    size_t armedSlot_ = ce::steam_recovery::kArmedThreadCapacity;
    bool ownsArmedThread_ = false;
};
}

namespace DXGIShared {
struct PresentCallContext {
    APIType api = APIType::Unknown;
    bool wrappedSwapchain = false;
    bool inWrapperPresent = false;
    bool streamlineFGRunning = false;
    DWORD currentThreadId = 0;
    bool steamOverlayLoaded = false;
    bool presentBypassAvailable = false;
    char detourCallerModulePath[MAX_PATH] = {};
    bool callerFromThirdPartyOverlay = false;
    bool streamlineStartupHandoffPending = false;
    bool streamlineStartupTransitionWindowActive = false;
    bool streamlineStartupHandoffInProgress = false;
    DWORD presentOwner = 0;
    int presentDepthVal = 0;
    bool presentOwnershipActive = false;
    DWORD expectedPresentThreadId = 0;
    bool matchesExpectedPresentThread = false;
    bool callerFromStreamlineModule = false;
    bool callerFromFFXFrameGenerationModule = false;
    // The originator is XeFG's libxess_fg.dll (present_origin.h).
    bool callerFromXeFGModule = false;
    // PresentOrigin::originatorFrame: the originator's call into the layer below it (null when unresolved).
    const void* presentOriginatorFrame = nullptr;
    bool recentLargePresentGap = false;
    bool startupTopLevelPresentAlreadyConsumed = false;
    bool postSLStartupActivationPending = false;
    bool postSLActiveButUnconfirmed = false;
    bool postSLStartupActivationEntered = false;
    bool postSLConfirmedRendering = false;
    bool postSLConfirmedButStartupSettling = false;
    bool hadFSRFGPhase = false;
    bool explicitSetOptionsActivation = false;
    bool activeDLSSFGRuntimeSignalObserved = false;
    bool safePostFSRBootstrapPath = false;
    bool runtimeOwnedSwapchainActive = false;
    bool staleThirdPartyPresentHookRisk = false;
    bool observerOnlyMode = false;
    bool observerStartupPresentOnlyMode = false;
    bool ffxStartupBypass = false;
    bool streamlineSyntheticReentrant = false;
    bool startupTopLevelCandidate = false;
    bool startupNativeDlssgOutput = false;
    bool stalePostFSRStartupHandoffPresentHookRisk = false;
    bool startupHandoffSteamRisk = false;
    bool postFSRRuntimeStartupHandoffRisk = false;
    bool streamlineStartupHandoffTransportRisk = false;
    // The FG runtime's present callback ran for exactly this Present on this
    // thread (ce::present_association), so it is one runtime output. Captured
    // at entry because ProcessFrame consumes the verdict before the limiter.
    bool callbackProvenRuntimeOutput = false;
};
}

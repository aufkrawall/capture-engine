#pragma once


















namespace {
}
#include "common/graphics/post_process_route_policy.h"
#include "dx12_post_process_routes.h"
#include <combaseapi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <unknwn.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/capture/frame_timing.h"
#include "common/platform/raii_helpers.h"
#include "hook/capture/shared_capture.h"
#include "hook/capture/capture_base.h"
#include "hook/pacing/capture_pacing.h"
#include "hook/overlay/custom_overlay_dx12.h"
#include "dx12_process_frame_diagnostics.h"
#include "dx12_fg_transition_model.h"
#include "hook/fg/fg_detection.h"
#include "hook/fg/fg_session_state.h"
#include "hook/runtime/hook_common.h"
#include "hook/overlay/overlay_adapter.h"
#include "hook/overlay/overlay_compat.h"
#include "hook/overlay/overlay_metrics_publisher.h"
#include "hook/metrics/performance_metrics.h"
#include "hook/capture/screenshot_hook.h"
#include "hook/streamline/streamline_runtime_policy.h"
#include "common/platform/secure_dll_loading.h"
#include "hook/pacing/fps_limiter.h"
#include "hook/runtime/freeze_watchdog.h"
#include "hook/metrics/perf_logger.h"
#include "hook/present/swapchain_wrapper.h"
#include "hook/metrics/system_metrics.h"
#include "hook/wrappers/dxgi_swapchain_wrap.h"
#include "hook/wrappers/wrapper_hooks.h"
#include "hook/d3d11/dx11_hook.h"
#include "dx12_ffx_suspend_overlay.h"
#include "dx12_hook.h"
#include "dx12_sampler_hooks.h"
#include "dx12_streamline_ui_overlay.h"
#include "hook/ffx/ffx_hook.h"
#include "hook/runtime/graphics_hook.h"
#include "hook/ddraw/lod_helper.h"
#include "hook/streamline/streamline_hook.h"
#include "hook/overlay/custom_overlay.h"
#include "dx12_dred.h"
#include "dx12_overlay_policy.h"
#include "hook/ffx/ffx_api_parsing.h"
#include "hook/overlay/overlay_shader_bytecode.h"
#include "hook/hooking/inline_hook.h"
#include "hook/hooking/vtable_hook.h"
#include "hook/wrappers/wrapper_base.h"
#include "hook/present/dxgi_shared.h"
#include "dx12_hook_types.h"
#include "dx12_pre_third_party_capture.h"
#if defined(__clang__) || defined(__GNUC__)
#define CE_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#elif defined(_MSC_VER)
#include <intrin.h>
#define CE_RETURN_ADDRESS() _ReturnAddress()
#else
#define CE_RETURN_ADDRESS() nullptr
#endif
extern std::atomic<int> g_PostSLECLDiagCount;
extern std::atomic<ID3D12Device*> g_Device;
extern std::atomic<ID3D12CommandQueue*> g_CommandQueue;
extern std::recursive_mutex g_CommandQueueMutex;
extern ID3D12Resource* g_DummyBackBuffer;
extern DX12Hook* g_dx12HookInstance;
#ifndef DXGI_STATUS_OCCLUDED
#define DXGI_STATUS_OCCLUDED ((HRESULT)0x087A0001L)
#endif

HRESULT STDMETHODCALLTYPE DetourTraceCommandQueueSignal(ID3D12CommandQueue*, ID3D12Fence*, UINT64);

uint64_t HookAllocateOverlayFGPublicationSequence();

void HookUpdatePreferredOverlayFGPublicationState(bool active, ce::fg_runtime::RuntimeMode runtimeMode, const char* source);

bool HookTryGetPreferredOverlayFGPublicationState(PreferredOverlayFGPublicationState* state);

void DX12_AccountOverlayTransportPresent(bool inheritCoverageIfNoDraw, const char* gate, const char* source);

bool DX12_TryRenderExactPostSLBeforeStartupHandoffPresent(IDXGISwapChain* pSwapChain, const char* source);
bool DX12_HasPrewarmedActiveStreamlineHandoff(IDXGISwapChain* pSwapChain);

bool HookIsPostSLOverlayActiveButUnconfirmed();

bool HookHasPostSLSyntheticStartupActivationEntered();

bool HookIsPostSLOverlayConfirmedRendering();

bool HookIsPostSLOverlayConfirmedButStartupSettling();

bool HookIsPostSLOverlayConfirmedButRuntimeStateStabilizing();

int HookGetPostSLRuntimeStateStabilizationLastFrame();

bool HookIsPostSLOverlayConfirmedButStaleOffWarmupProtected();

int HookGetPostSLStaleOffWarmupProtectionLastFrame();

bool HookIsPostSLOverlayConfirmedButGetStateOffWarmupProtected();

int HookGetPostSLGetStateOffWarmupProtectionLastFrame();

bool HookHasFSRFGHistory();

bool HookHasExplicitStreamlineSetOptionsActivation();

// DLSS-G toggle-ON before the first confirmed PostSL render: keep drawing the live pre-SL overlay
// (same queue, pure DLSS, explicit enable or opt-in). See ShouldKeepPreSLOverlayLiveThroughDLSSToggleOn.
bool DX12_ShouldKeepPreSLOverlayLiveThroughDLSSToggleOn();


ID3D12CommandQueue* DX12_AcquireOriginalGameQueueForOverlay();

void DX12_DumpDredIfDeviceRemoved(const char* reason);

void DX12_LogFFXUiCompositeFreezeDiagnostics(const char* reason); // forward decl — defined near UI-composite globals;

void DX12_LogOverlayGpuBreadcrumbs(const char* reason);

void DX12_ClearNativeFSRRuntimeOwnedTeardown(const char* reason);

void DX12_ClearOfficialFFXRuntimeOwnedPresentPathAssumption(const char* reason);

bool DX12_IsNativeFSRStartupConfigureArmingPending();

void DX12_ClearNativeFSRStartupConfigureArming(const char* reason);
void DX12_RetireProtectedOfficialFFXStartupForSuccessfulStreamlineEnable();
// `streamlinePresents`: Streamline created the window's new chain, or its FG signal is no front (ce::fg_presenter).
void DX12_RetireProtectedOfficialFFXStartupForAuthoritativeStreamlineOwnership(const char* source,
                                                                              bool streamlinePresents);
void DX12_RetireProtectedOfficialFFXStartupForDestroyedFFXSwapchainContext(const char* source);
void DX12_RetireProtectedOfficialFFXStartupForGameSwapchainReturn(const char* source, IDXGISwapChain* swapchain,
                                                                  ID3D12CommandQueue* queue, bool gameCreatedSwapchain,
                                                                  bool officialFFXRuntimeCreator,
                                                                  bool createdOnOriginalGameQueue);

void DX12_RetainStreamlineStartupActivationSwapchain(IDXGISwapChain* swapchain, const char* source);

bool DX12_TryInvokePostSLStartupActivationCallback(const char* source, bool clearStartupWindow, bool allowConfirmedWarmupService);

bool HookHasSafePostFSRBootstrapPath();

bool HookHasRuntimeOwnedNativeFGPresentPath();

extern "C" __declspec(dllexport) void DX12_SetWrappedPresentFocusLossContext(const char* presentName, int callCount, UINT syncInterval, UINT presentFlags);

extern "C" __declspec(dllexport) void DX12_ClearWrappedPresentFocusLossContext();

bool DX12_ResolveRuntimeOwnedOverlayTargetHDRState(DXGI_FORMAT format);

void DX12_TryCacheRuntimeOwnedCallbackHDRStateFromSwapchain(void* swapChain);

void DX12_SetFFXPresentCallbackBridge(void* bridgeKey, ce::ffx_api::PresentCallback originalCallback, void* originalUserContext);

bool DX12_HasFFXPresentCallbackBridge(void* bridgeKey);

bool DX12_HasFFXPresentCallbackBridgeWithOriginal(void* bridgeKey);

bool DX12_IsFFXPresentCallbackBridgeCallback(ce::ffx_api::PresentCallback callback);

void DX12_ClearFFXPresentCallbackBridge(void* bridgeKey);
void DX12_ClearAllFFXPresentCallbackBridges();
size_t DX12_GetFFXPresentCallbackBridgeCount();

void DX12_OnNativeFSRPresentCallbackRoutingConfigured(bool enabled, bool bridgeActive, bool appCallbackProvided);

void DX12_OnNativeFSRFrameGenerationContextsDestroyed();

void DX12_OnNativeFSRFrameGenerationConfigured(bool enabled, bool retainedPresentCallbackBridge);

uint32_t DX12_RenderOverlayViaFFXPresentCallback(ce::ffx_api::CallbackDescFrameGenerationPresent* desc, void* userCtx);

void DX12_LogFFXProxyPresentHookFreezeDiagnostics(const char* reason); // defined with the proxy hook below;

void DX12_LogFFXUiCompositeFreezeDiagnostics(const char* reason);

bool DX12_IsFFXUiResourceCompositionActive();

bool DX12_ShouldCacheFFXUiResourceForBundle();

bool DX12_IsFFXUiResourceCachedForBundle();

bool DX12_IsNativeFSRInternalNoCallbackCompositionActive();

bool DX12_IsLiveSwapchainQueueOriginalGameQueue();

bool DX12_IsNativeFSRFGSuspendedDisablePending();

bool DX12_TryAppendNoCallbackFSRTopmostOverlayToECL(
    ID3D12CommandQueue* queue, UINT commandListCount, ID3D12CommandList* const* commandLists,
    ExecuteCommandListsPtr original, const void* callSite);

bool DX12_PrewarmFFXPresentCallbackOverlayAdapter(IDXGISwapChain* presentedSwapChain,
                                                   ID3D12CommandQueue* presentationQueue);

void DX12_ObserveNoCallbackFSRTopmostPresent(IDXGISwapChain* swapChain, bool routeEligible,
                                             const void* presentOriginatorFrame);
// One line for a D3D12 validation message raised on this thread: CE's submission in progress, CE's queue and
// the topmost route's learned target. Lock-free; returns the snprintf length.
int DX12_DescribeOverlaySubmissionForValidationMessage(char* out, size_t size);

bool DX12_IsNoCallbackFSRTopmostBatchActive();

bool DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership();

bool DX12_SetNoCallbackFSRTopmostBatchOwnership(bool ownsOverlay, const char* reason);

void DX12_ClearNoCallbackFSRTopmostBatch(const char* reason);

// The frame generation runtime image whose proxy Present CE hooks, and the thread presenting into that proxy (the
// game thread; 0 before its first prework): what the final-batch route anchors on (dx12_hook_ffx_proxy_present.cpp).
bool DX12_GetPresentingFFXRuntimeImage(uintptr_t* base, uintptr_t* end);
DWORD DX12_GetFFXProxyPresentThreadId();

// Frames of AMD's frame generation swapchain (dx12_hook_ffx_topmost_batch.cpp; policy in
// dx12_overlay_policy/ffx_output_frames.h). The proxy Present detour numbers each game frame and brackets its
// forward to AMD's Present; the prework records who draws the frame's overlay; each output is attributed to the
// frame AMD was composing at its final batch.
uint64_t DX12_BeginFFXProxyFrame();
void DX12_BeginFFXProxyForward(uint64_t frame);
void DX12_EndFFXProxyForward(uint64_t frame);
void DX12_RecordFFXFrameOverlayOwner(uint64_t frame, ce::dx12_overlay_policy::FFXFrameOwnerRecord record);
// DX12_ClearNoCallbackFSRTopmostBatch once AMD composes a frame after the current ones.
void DX12_ClearNoCallbackFSRTopmostBatchAfterComposedFrames(const char* reason);

struct DX12FFXOutputAttribution {
    uint64_t frame = 0;
    ce::dx12_overlay_policy::FFXFrameOwnerRecord record;
    bool topmostDrawn = false;
};
// The output this thread just presented, as DX12_ObserveNoCallbackFSRTopmostPresent left it; consumed once.
bool DX12_TakeFFXOutputAttribution(DX12FFXOutputAttribution* out);
#ifdef CE_FLOW_TEST
// The same output for the FG flow harness, consumed once by it: judged after the Present that showed it returned.
bool DX12_TakeFFXOutputAttributionForValidation(DX12FFXOutputAttribution* out);
#endif

bool DX12_PrepareFFXUiOverlayTarget(const ce::ffx_api::Resource& gameUi, uint32_t flags, ce::ffx_api::Resource* ceSubstitute, DX12FFXUiOverlayTargetPreparation* preparation);

void DX12_DiscardFFXUiOverlayTarget(DX12FFXUiOverlayTargetPreparation* preparation);

void DX12_CommitFFXUiOverlayTarget(DX12FFXUiOverlayTargetPreparation* preparation);

void DX12_NoteFfxConfigureForward(uint64_t configureType);

bool DX12_CompositeOverlayOntoFFXUiResource(void* uiResourcePtr, uint32_t ffxState, uint32_t flags);

bool DX12_CompositeOverlayOntoCachedFFXUiResource();

void DX12_RegisterNativeFSRSwapchainPresentationQueue(void* context, void* swapChain, ID3D12CommandQueue* presentationQueue);

bool DX12_TryRecoverNativeFSRSwapchainPresentationQueue(void* context, void* swapChain);

void DX12_UnregisterNativeFSRSwapchainPresentationQueue(void* context, const char* reason);

bool DX12_CompositeOverlayOntoSuspendBackbuffer(IDXGISwapChain* proxy, const char* routeName);
bool DX12_CompositeOverlayBelowForeignChainForRuntimeOwnedFSR(IDXGISwapChain* presentedSwapChain,
                                                              ID3D12CommandQueue* submitQueue);
bool DX12_ConsumeBelowForeignChainFSRTopmostSubmitProof();
void DX12_ResetBelowForeignChainFSRTopmostSubmitProof(const char* reason);
void DX12_UpdateFFXPresentCallbackFrameTiming(PerformanceMetrics* metrics,
                                              bool runtimeOwnsNativeFSRPresentation,
                                              bool callbackYieldsToTopmostRoute);
void DX12_LogRuntimeOwnedCallbackHDRSourceChange(DXGI_FORMAT format, int colorSpace,
                                                 bool presentationContractSupported, bool isHDR);

bool DX12_IsFFXProxyPresentHookInstalled();

bool DX12_IsCurrentThreadInsideFFXProxyPresentPrework();

bool DX12_IsFFXProxyPresentHookDriving();

bool DX12_TryInstallFFXProxyPresentHook(void* swapChain, void* ffxRuntimeAnchor, const char* source);

void DX12_RemoveFFXProxyPresentHook(const char* reason);

void DX12_LogFFXProxyPresentHookFreezeDiagnostics(const char* reason);

void ShutdownImGui();

void CleanupOverlay(bool preserveNativeFSRPresentCallbackBackend);

void CleanupOverlay();

void CleanupRTVs();

void STDMETHODCALLTYPE DetourExecuteCommandLists(ID3D12CommandQueue* pThis, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists);

void DX12_HookQueueVTable(ID3D12CommandQueue* queue);

void DX12_HookDeviceVTable(ID3D12Device* device);



void DX12_AdjustWrapperResizeDepth(int delta);


void DX12_InvalidateSwapchain();

void DX12_SignalFSR4SwapchainRecreated();

void DX12_AdjustWrapperResizeDepth_C(int delta);

__attribute__((noinline)) void DX12_NotifyCommandListsForQueue(ID3D12CommandQueue* pQueue, UINT numCommandLists);

void DX12_NotifyCommandLists(UINT numCommandLists);

void DX12_OnSwapchainResizeEnd();




void EnsureDX12Hook();

void DX12_StartTransitionCooldown();

void DX12_BeginStreamlineEnableCall();

void DX12_EndStreamlineEnableCall();

void DX12_PrepareForStreamlineEnableTransition();

bool DX12_IsRuntimeOwnedSwapchainActiveForFrameGeneration();

DWORD DX12_GetGamePresentThreadId();

void DX12_OnStreamlineExplicitSetOptionsActivationConfirmed();

void DX12_OnStreamlineFGStateChanged(bool active);

void RemoveGlobalVTableHooks();

void DX12_InstallPresentHooksForSwapchain(IDXGISwapChain* pSwapChain);


bool InitImGui(ID3D12Device* device, int buffers, DXGI_FORMAT format, HWND hwnd);

void DrawOverlay(ID3D12GraphicsCommandList* cmdList, bool isRealFrame, UINT bufferIdx, D3D12_CPU_DESCRIPTOR_HANDLE* rtvOverride);

void CreateRTVs(ID3D12Device* device, IDXGISwapChain3* swapChain, int bufferCount);

void InitOverlaySync(ID3D12Device* device, int bufferCount, ID3D12CommandQueue* gameQueue);



void DX12_OnSwapchainResizeBegin();


bool DX12_TryRenderExactPostSLOffKeepAliveBeforePresent(IDXGISwapChain* pSwapChain, const char* source);


extern "C" __declspec(dllexport) void DX12_NoteWrappedD3D12PresentResult(const char* presentName, int callCount, UINT syncInterval, UINT presentFlags, HRESULT presentHr, BOOL isFullscreen, BOOL isIconic, BOOL hasZeroSize, HWND gameWindow);

void ProcessFrame(IDXGISwapChain* pSwapChain, bool processCapture, bool applicationSourcePresent, bool frameGenerationPresentationActive, ce::dx12_process_frame_diagnostics::StageTimings* diagnostics = nullptr);

void DX12_ResetImGuiFrameCounter();

void DX12_ResetOverlayFrameDelay();

void DX12_ProcessFrameMinimal(IDXGISwapChain* pSwapChain, bool applicationSourcePresent, bool frameGenerationPresentationActive);

void DX12_ProcessFrameExternal(IDXGISwapChain* pSwapChain);

namespace DXGIShared {
void HandleDX12ProcessFrame(IDXGISwapChain* pSwapChain, bool applicationSourcePresent, bool frameGenerationPresentationActive);
}

namespace DXGIShared {
bool DX12_ShouldEagerDrawOverlayBeforeStreamlineStartupBypass(IDXGISwapChain* pSwapChain, bool isD3D12,
                                                              bool streamlineFGRunning,
                                                              bool postSLConfirmedRendering, bool hadFSRFGPhase,
                                                              bool explicitSetOptionsActivation);
}

namespace DXGIShared {
void HandleDX12ResizeBegin();
}

namespace DXGIShared {
void HandleDX12ResizeEnd();
}

extern "C" __declspec(dllexport) bool DX12_FlushDeferredSignalWithInfo( ce::dx12_overlay_policy::D3D12DeferredOverlaySignalFlushInfo* outInfo);

extern "C" __declspec(dllexport) void DX12_FlushDeferredSignal();
// Capture copy-fence progress for the Present-stall attribution; false while no generation is live.
extern "C" __declspec(dllexport) bool DX12_SampleCaptureCopyProgress(CaptureCopyProgress* progress);
// After the game's down-call: pairs it with the capture's copy (nullptr: it followed none) and returns copies
// with readable GPU timestamps.
extern "C" __declspec(dllexport) size_t DX12_NoteCapturePresentDownCall(const CapturePresentDownCall* present,
                                                                        CaptureCopyGpuSample* out, size_t capacity);

extern "C" __declspec(dllexport) bool DX12_WaitForFocusLossOverlayFenceAfterPresent( const ce::dx12_overlay_policy::D3D12FocusLossOverlayFenceWaitContext* context, const ce::dx12_overlay_policy::D3D12DeferredOverlaySignalFlushInfo* flushInfo);

extern "C" __declspec(dllexport) void DX12_WaitForOverlayCompletion(ID3D12CommandQueue* pGameQueue);


__attribute__((noinline)) void DX12_HookQueueVTable(ID3D12CommandQueue* queue);

HRESULT STDMETHODCALLTYPE DetourTraceCommandQueueSignal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value);

void DX12_ServiceDeferredECLProbe();

DWORD WINAPI UnloadThread(LPVOID lpParam);

bool IsActualFrameGenerationActive();

bool IsStreamlineLoaded();

bool DX12_SetSwapchainQueue(ID3D12CommandQueue* pQueue, bool authoritativeStreamlineRuntimeQueue, bool authoritativeFFXRuntimeQueue, bool gameCreatedSwapchain = false, IDXGISwapChain* associatedSwapchain = nullptr, bool authoritativeNormalSwapchainReturn = false);

bool ClearStaleNativeFGPresentOwnershipForStreamlineComebackLocked( bool explicitSetOptionsActivation, bool authoritativeStreamlineHandoff, const char* source);

void PostSLOverlayRender(IDXGISwapChain* pSwapChain, uint32_t admissionEpoch);
const char* DX12OverlayRenderRouteName(uint32_t route);
// Logs per-present overlay coverage for the next `presents` presents ([OVERLAY HANDOFF] lines).
void DX12_ArmOverlayHandoffTrace(const char* reason, int presents, IDXGISwapChain* pSwapChain);
void NoteDX12OverlayCoverageGate(const char* gate);
DX12OverlayCoverageSnapshot GetOverlayCoverageSnapshot();

void AccountPresentForOverlayCoverage(bool inheritCoverageIfNoDraw, const char* source,
                                      IDXGISwapChain* pSwapChain = nullptr);
void AccountPresentForOverlayCoverageVerdict(bool covered, bool doubleDrawn, const char* source,
                                             IDXGISwapChain* pSwapChain);
void LogOverlayCoverageSummary(const char* edge);
// `frameAttributed`: drawn for one FG runtime frame whose outputs are judged by that frame (AMD frame generation
// swapchain); two such draws in one present window are no double draw.
void NoteDX12OverlayRendered(DX12OverlayRenderRoute route, bool frameAttributed = false);
void NoteDX12FFXCallbackOverlayOutput(void* output);
bool DX12PresentAlreadyCoveredByFFXCallback(ID3D12Resource* output, IDXGISwapChain* swapchain);
void RequestFGDetectionHeuristicReset(ID3D12CommandQueue* authoritativeBaseline = nullptr);
void ShutdownDescFreeBackend(const char* reason, bool shutdownMode = false);
bool EnsureDescFreeBackendForDeviceAndFormat(ID3D12Device* dev, DXGI_FORMAT format, const char* context);
void EnsureOverlayBreadcrumbBuffer(ID3D12Device* device);
void BeginOverlayGpuBreadcrumbFrame(ID3D12Device* device);
void WriteOverlayGpuBreadcrumb(ID3D12GraphicsCommandList* list, OverlayGpuBreadcrumbOp op);
DX12Context GetDX12PrerenderContext(bool preferOriginalGameQueue, bool* usesOriginalGameQueue, ID3D12CommandQueue** currentQueueSnapshot);
void DX12_PublishNativeLimiterDevice(ID3D12Device* device, ID3D12CommandQueue* queue, const char* source);
void ResetAuthoritativeFSRRealFrameOnlyStreak();
void ResetStaleRuntimeOwnedStreamlineNoFGRealFrameOnlyStreak();
void ClearExplicitNativeFSROffPendingRuntimeOwnedTeardown();
bool HasResolvedOfficialFFXStartupPath();
void ResetProtectedOfficialFFXStartupProgressCounters();
void ArmProtectedOfficialFFXStartupProgressTracking(const char* reason);
void ClearOfficialFFXRuntimeOwnedPresentPathAssumption(const char* reason);
void StoreDeferredOfficialFFXTakeoverSideEffects(ID3D12CommandQueue* queue, const char* modulePath, const char* reason);
ID3D12CommandQueue* ConsumeDeferredOfficialFFXTakeoverSideEffects(char* modulePathOut, size_t modulePathOutCount);
ID3D12CommandQueue* ReferenceDeferredOfficialFFXTakeoverQueue();
void ClearDeferredOfficialFFXTakeoverSideEffects(const char* reason);
void ClearProtectedOfficialFFXStartupSwapchainPending(const char* reason);
void SetNativeFSRStartupConfigureArmingPending(bool pending, const char* reason);
void RememberOriginalQueueSwapchainIdentity(IDXGISwapChain* swapchain, const char* reason);
void UpdateLastKnownSwapchainHDRStateCache(DXGI_FORMAT format, bool isActualHDR, int swapChainColorSpace, bool presentationContractSupported);
bool IsReadableSwapchainPointer(const void* ptr);
bool IsExecutableCodePointer(const void* ptr);
void* ResolveLoadedOrLoadableExport(const char* moduleName, const char* functionName);
bool IsCrtPurecallFunctionPointer(const void* ptr);
bool IsUsableStartupActivationSwapchainPointer(IDXGISwapChain* swapchain);
bool SafeReleaseStartupActivationSwapchain(IDXGISwapChain* swapchain, const char* source);
bool ReleaseStreamlineStartupActivationSwapchain(const char* source);
bool HasRetainedStreamlineStartupActivationSwapchain();
bool HasUsableRetainedStreamlineStartupActivationSwapchainCandidate();
bool HasStartupActivationSwapchainCandidateForECLProbe();

bool HasTrackedExecuteCommandListsOriginal(ID3D12CommandQueue* queue);

bool HookHasSafePostFSRBootstrapPathImpl();

void PostSLOverlayRenderGated(IDXGISwapChain* pSwapChain);

void ClearPostSLQueues(const char* reason);

void ResetFFXPresentCallbackOverlayBackend(const char* reason);
void SetPostSLCallbackInstalled(bool installed, const char* reason);
void WaitForOverlayGpuIdle(const char* reason);

void CleanupDeferredPostSLQueuesIfSafe(const char* reason);

void RealignInactiveCommandQueueToSwapchainQueue(const char* reason);


void ResetPostSLLifecycleForTransition(const char* reason, bool clearRealQueueBehindSLWrapper, bool deferQueueReleaseUntilCallbacksDrain = false);
void ClearPostSLPinnedSLWrapperQueue(const char* reason);
void PrepareOverlayGpuRetirement();
void StageDeferredOverlaySignal(ID3D12CommandQueue* queue, UINT64 value, int allocatorIndex);
void FlushDeferredOverlaySignalBeforeDraw();
void RetireOverlayGpuResources(bool synchronization, bool views);
void CollectRetiredOverlayGpuResources();
void MarkPostSLRecentTeardownActivity(const char* reason, ID3D12CommandQueue* queue);
void InvalidateAllOverlayCachedFrames();
void ResetPostSLLifecycleForTransition(const char* reason, bool clearRealQueueBehindSLWrapper, bool deferQueueReleaseUntilCallbacksDrain);
void MarkForwardedCreateSwapchainForHwndInlineSideEffectsHandled();
bool TryGetModulePathFromCodeAddress(const void* codeAddress, char* modulePathOut, size_t modulePathOutCount, HMODULE* moduleHandleOut = nullptr);
bool Dx12TraceEnabled();
bool Dx12TraceIsInfraModule(const char* base);
void Dx12TraceLog(const char* api, const char* details);
// `callerAddress`: the detour's own CE_RETURN_ADDRESS(), which a helper cannot read for it.
bool IsECLCallerFromThirdPartyOverlay(const void* callerAddress, char* modulePathOut = nullptr, size_t modulePathOutCount = 0);
CreateSwapchainQueueCaptureEvidence BuildCreateSwapchainQueueCaptureEvidence( const void* callerAddress, bool callerFromThirdPartyOverlay, bool callerFromFFXFGModule, bool ffxFrameGenerationInStack, bool callerFromStreamlineFGModule, bool streamlineFrameGenerationInStack, const char* callerModulePath, const char* ffxModulePath);
CreateSwapchainForHwndCallerContext ResolveCreateSwapchainForHwndCallerContext();
bool ShouldTreatCreateSwapchainCallerAsThirdPartyOverlay( const char* context, bool rawCallerFromThirdPartyOverlay, bool callerFromFFXFGModule, bool ffxFrameGenerationInStack, bool callerFromStreamlineFGModule, bool streamlineFrameGenerationInStack, const char* callerModulePath);
bool ShouldUseProtectedOfficialFFXStartupSwapchainCreatePath( const CreateSwapchainQueueCaptureEvidence& captureEvidence);
void StageProtectedOfficialFFXStartupQueueFromCreateDevice( IUnknown* createDevice, const CreateSwapchainQueueCaptureEvidence& captureEvidence, const char* context);
bool ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup();
bool ShouldDeferPresentHookRefreshForPostFSRStreamlineRuntimeHandoff( IUnknown* pDevice, const CreateSwapchainQueueCaptureEvidence& captureEvidence, ID3D12CommandQueue** queueOut);
bool ShouldApplySwapchainDescriptorOverridesForCreate( const CreateSwapchainQueueCaptureEvidence& captureEvidence);
void PrepareForAuthoritativeFFXSwapchainCreate(const CreateSwapchainQueueCaptureEvidence& captureEvidence, const char* context);
void LogAccessDeniedSwapchainPinDiagnostics(HWND hWnd, const char* stage, bool detailed = false);
void LogSkippedSwapchainDescriptorOverridesForRuntimeCreate( const char* context, const CreateSwapchainQueueCaptureEvidence& captureEvidence, UINT bufferCount, UINT flags, DXGI_SWAP_EFFECT swapEffect);
bool ShouldBypassInvisibleWindowCreateSwapchainSideEffects(HWND hWnd, IDXGISwapChain* swapchain, const char* context, HRESULT hr, IUnknown* createDevice, const CreateSwapchainQueueCaptureEvidence& captureEvidence, bool createCapturesQueue);
void ParkInvisibleWindowCreateSwapchain(IDXGISwapChain* swapchain, HWND hWnd, IUnknown* createDevice, const CreateSwapchainQueueCaptureEvidence& captureEvidence, bool createCapturesQueue, const char* context);
void SupersedeParkedCreateSwapchains(IDXGISwapChain* created, HWND hWnd, const char* context);
void PromoteParkedCreateSwapchainOnVisiblePresent(IDXGISwapChain* swapchain);
// False when the overlay must not draw this Present (ce::dx12_overlay_policy::DecideUncapturedQueueFallback).
bool NoteUncapturedSwapchainQueueFallback(IDXGISwapChain* swapchain, ID3D12CommandQueue* chosenQueue);
void ReleaseParkedCreateSwapchains(const char* context);
void QuiesceStreamlinePostSLForProtectedOfficialFFXStartup( IDXGISwapChain* swapchain, const CreateSwapchainQueueCaptureEvidence& captureEvidence, const char* context);
bool HandleProtectedOfficialFFXStartupSwapchainCreate(const CreateSwapchainQueueCaptureEvidence& captureEvidence, IUnknown* createDevice, IDXGISwapChain* swapchain, const char* context);
void ApplyAuthoritativeFFXTakeoverSideEffects(ID3D12CommandQueue* capturedQueue, const char* callerModulePath, const char* reason);
bool MaybeFinalizeProtectedOfficialFFXStartupAfterSustainedProgress(const char* source);
void ClearStaleStreamlineOwnershipForFSRTakeover(const CreateSwapchainQueueCaptureEvidence& captureEvidence, bool runtimeOwnsSwapchain, bool runtimeOwnershipJustActivated, ID3D12CommandQueue* capturedQueue);

bool PrewarmPostSLOverlayForFreshStreamlineHandoff(IDXGISwapChain* swapChain, ID3D12CommandQueue* swapchainQueue, const char* context);
OverlayConfig GetActiveDX12OverlayConfig(SharedMemoryLayout* shm);
bool IsDX12ObserverOnlyModeActive(SharedMemoryLayout* shm);
bool IsDX12ObserverPolicyOnlyModeActive(SharedMemoryLayout* shm);
bool IsDX12ObserverStartupPresentOnlyModeActive(SharedMemoryLayout* shm);
void EnsurePostSLDisabledForObserverOnly(const char* reason, bool preserveStartupTransitionWindow = false);
bool PostSLOwnsThisFramesOverlayDraw(const OverlayConfig& cfg);
void CaptureRequestedDX12Screenshot(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId,
                                    ID3D12CommandQueue* queueOverride = nullptr);
// Whether a screenshot's resource and its queue belong to one device, also when each is reached through another
// interposer's view of it. Logs the two views once when they differ.
bool DX12_ScreenshotDevicesAreOneDevice(ID3D12Device* resourceDevice, ID3D12Device* queueDevice, const char* route);
// Services a pending screenshot request during native no-callback FSR FG, where no ProcessFrame or PostSL runs on the
// presenter. Called from the FFX proxy-present prework on the game thread, before the overlay composite.
void DX12_ServiceFSRNoCallbackScreenshotIfPending(IDXGISwapChain* proxy);
bool DX12_RenderFSRProxyWithCapture(const ce::dx12_ffx_suspend_overlay::RenderRequest& request);
bool DX12_SubmitFSRBatchWithCapture(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue,
                                  UINT count, ID3D12CommandList* const* lists,
                                  ID3D12CommandList* overlayList, ExecuteCommandListsPtr original,
                                  ID3D12CommandList* postProcessList = nullptr);
struct DX12FinalOutputCapturePlan {
    FrameCaptureMetadata metadata{};
    bool captureCandidate = false;
    bool includeOverlay = false;
    bool claimEvaluated = false;
    bool basePresentedOutput = false;
};
void DX12_NoteSkippedStreamlineFinalOutput();
DX12FinalOutputCapturePlan DX12_PlanStreamlineFinalOutputCapture(SharedMemoryLayout* shm,
                                                                 const OverlayConfig& overlayConfig,
                                                                 bool streamlineFGRunning);
bool DX12_TryClaimStreamlineFinalOutputCapture(DX12FinalOutputCapturePlan& plan);
void DX12_ObserveApplicationSourcePresentTiming();
void DX12_ResetStreamlineFinalOutputCaptureTiming(const char* reason);
bool DX12_ShouldUseStreamlineFinalOutputCapture();
// Filters the frame this Present will put on screen, before capture and before
// the overlay draws. See hook/d3d12/dx12_hook_sharpen.cpp.
bool DX12_PostProcessAlreadyRendered(IDXGISwapChain* swapchain);
void DX12_MarkPostProcessRendered(IDXGISwapChain* swapchain);
// What the DX12 frame transaction did with the post-process pass, per normal-route frame (testing and diagnostics).
struct DX12PostProcessSnapshot {
    uint64_t frames = 0;
    uint64_t corrected = 0;  // the pass ran in this frame's transaction
    uint64_t covered = 0;    // another route (PostSL, runtime output) runs it for these frames
    uint64_t uncorrected = 0;
    uint64_t gapRuns = 0;
    uint64_t failed = 0;
    uint64_t unclassified = 0;
    uint64_t leftBeforeDecision = 0;
    uint64_t routeApplied = 0;  // frames corrected by a route outside the frame transaction (PostSL, FSR output)
    uint64_t routeFailed = 0;
};
DX12PostProcessSnapshot GetPostProcessSnapshot();
ce::post_process_route::PassResult SharpenDX12PresentedFrame(IDXGISwapChain* pSwapChain, ID3D12CommandQueue* queue,
                                                             bool hasBackBufferIndex, UINT backBufferIndex);
void ReleaseDX12SharpenResources(bool releaseObjects = true);

// kHoldForOwnOverlay: the copy is withheld from the recording until DX12_ReleaseHeldCapture, so CE's own overlay
// can be drawn onto it first (a clean pre-third-party copy precedes CE's overlay pass; dx12_pre_third_party_capture).
enum class DX12CaptureHandoff : uint8_t { kPublish, kHoldForOwnOverlay };
bool PublishDX12CapturedFrame(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm,
                             ID3D12CommandQueue* captureQueue, bool hasCurrentBackBufferIdx,
                             UINT currentBackBufferIdx, const FrameCaptureMetadata* metadata = nullptr,
                             ExecuteCommandListsPtr executeCommandLists = nullptr, bool embeddedCopy = false,
                             DX12CaptureHandoff handoff = DX12CaptureHandoff::kPublish);
// A held copy as a render target for a command list submitted to `queue` next, for `swapChain`'s overlay pass: the
// copy's own queue and chain only, so the draw is ordered after the copy. Valid until DX12_ReleaseHeldCapture.
struct DX12HeldCaptureTarget {
    ID3D12Resource* texture = nullptr;  // COMMON between submissions (simultaneous-access texture)
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
};
// Every held copy - the recording's and a screenshot's - the overlay pass of `queue`/`swapChain` draws onto; the
// number written to `targets`.
uint32_t DX12_HeldCaptureOverlayTargets(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                        DX12HeldCaptureTarget* targets, uint32_t capacity);
// CE's overlay was recorded onto the held copies, in a list submitted to their queue before the release.
void DX12_NoteHeldCaptureOverlayRecorded();
// Hands the held copies over - the recording's to the ring, a screenshot's to its readback - after the list that
// drew CE's overlay onto them was submitted, or as copied, naming why CE's overlay is missing. A no-op when nothing
// is held.
void DX12_ReleaseHeldCapture(const char* reasonWithoutOverlay);

// A screenshot taken before a third-party overlay drew, held for CE's own overlay (dx12_held_screenshot.cpp): the
// back buffer is copied on `queue` now and read back after this Present's overlay list. False leaves the request
// to the caller's own screenshot.
bool DX12_HoldScreenshotForOwnOverlay(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId,
                                      ID3D12CommandQueue* queue, ExecuteCommandListsPtr executeCommandLists);
bool DX12_HeldScreenshotOverlayTarget(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                      DX12HeldCaptureTarget* target);
void DX12_NoteHeldScreenshotOverlayRecorded();
void DX12_ReleaseHeldScreenshot(const char* reasonWithoutOverlay);

const char* DX12WaitResultName(DWORD waitResult);
bool CanUseFSRFGHeuristics(const char** blockedReason = nullptr);
bool IsFFXPresentCallbackStalled();
ProgressResolvedOfficialFFXOverlayFallbackProof EvaluateProgressResolvedOfficialFFXOverlayFallbackProof();
void ResetFFXPresentCallbackFirstStallDetection();
ULONGLONG GetFFXPresentCallbackStallDurationMs();
void UpdateFFXPresentCallbackFirstStallDetection(bool ffxPresentCallbackStalled);
bool ShouldAllowNormalOverlayFallbackForCurrentFFXPresentCallbackStall(bool ffxPresentCallbackStalled);
void LogSuppressedFFXPresentCallbackStallNormalOverlayFallback();
bool ShouldSkipSeparateOverlayGpuWorkForCurrentSwapchain(const char** reason = nullptr);
void SyncSecondaryDx12OverlayColorState(DXGI_FORMAT format);
bool ResolveSwapchainOutputHDRState(IDXGISwapChain* swapchain, DXGI_FORMAT format, const char* logPrefix, int* outColorSpace = nullptr, bool* outSupported = nullptr);
void ForceClearNativeFSRInternalNoCallbackComposition(const char* reason);
bool UpdateHeuristicFSRFGState(bool active, const char* source);

void DrawOverlay(ID3D12GraphicsCommandList* list, bool isRealFrame, UINT bufferIdx, D3D12_CPU_DESCRIPTOR_HANDLE* rtvOverride = nullptr);

void ResetStartupOverlayBackendActivationStage();
bool IsStartupOverlayCompatibilityActive();
bool ShouldPreserveLiveStartupOverlayDuringRuntimeInactiveStreamlineHandoff();
void UpdateStartupOverlayCompatibilityState();
const char* GetStartupOverlayFirstDrawProbeStageName(StartupOverlayFirstDrawProbeStage stage);
bool IsFSRFrameGenerationActive();
bool IsDLSSFrameGenerationActive();
bool IsNvidiaSmoothMotionActiveRuntime();

ExecuteCommandListsPtr GetOriginalExecuteCommandLists(ID3D12CommandQueue* queue);
SignalPtr GetOriginalCommandQueueSignal(ID3D12CommandQueue* queue);
void DX12_HookQueueSignalVTable(ID3D12CommandQueue* queue);

bool ShouldUseDedicatedOverlayQueue(const char** disabledByOverlayModule = nullptr);
bool WaitForGameQueueBeforeDedicatedOverlaySubmission(ID3D12CommandQueue* gameQueue, const char* phase);
void ProbeRealD3D12ECL(ID3D12Device* device);
bool TryPublishRealD3D12ECLCandidate(ExecuteCommandListsPtr candidate, const char* source);
bool DX12_HasNativeStartupOutputSubmitPath(ID3D12CommandQueue* queue);
bool TryPublishRealD3D12SignalCandidate(SignalPtr candidate, const char* source);
// Whether a resolved D3D12 runtime queue method may be called with `queue`: only when the queue's vtable
// lives in the method's image (dx12_overlay_policy/resolved_queue_method.h); a wrapping layer's queue (debug
// layer, capture tools) must be called through its own vtable. Logs each site's decision on change.
bool DX12_MayCallResolvedQueueMethod(ID3D12CommandQueue* queue, const void* method, const char* methodName,
                                     const char* site);
// The resolved real ExecuteCommandLists / Signal when it fits `queue`, otherwise nullptr (the caller's
// unresolved path: the queue's own vtable).
ExecuteCommandListsPtr DX12_RealD3D12ECLForQueue(ID3D12CommandQueue* queue, const char* site);
SignalPtr DX12_RealD3D12SignalForQueue(ID3D12CommandQueue* queue, const char* site);
bool SubmitOverlayCommandList(ID3D12CommandQueue* gameQueue, ID3D12CommandList* list, int allocatorIndex,
                              const char* phase, bool requireGameQueueDrain, bool listTouchesBackbuffer);
void NoteStartupBlockingRenderModuleActivityFromECL(ID3D12CommandQueue* queue, const void* callerAddress);
// Serviced from the ExecuteCommandLists detour; see dx12_hook_ecl_startup_activation.cpp.
void DX12_ServiceECLPostSLStartupActivation();
bool ShouldSuppressOverlayForStartupCompat( HWND gameWindow, const char** overlayModule = nullptr, ULONGLONG* remainingMs = nullptr, ce::overlay_compat::AuxiliaryProcessWindowInfo* activeWindow = nullptr);
bool ShouldDeferOverlayInitForStartupCompat(HWND gameWindow, ULONGLONG* remainingMs = nullptr);
bool ShouldDelayOverlayInitAfterStartupResumeCompat(bool allowOverlayRender, HWND gameWindow, bool runtimeOwnedSwapchainActive, ULONGLONG* remainingMs = nullptr);
bool ApplyOverlayStartupCompatMode(HWND gameWindow);
void DisableDedicatedOverlayQueueForOverlayCompat();
void EnsureDedicatedOverlayQueueForFGCompat();
ID3D12CommandQueue* GetFrameClassificationQueue();
// Per Present, beside the classification count: reports when the classification queue starves while
// the primary queue carries the game's work (dx12_overlay_policy/frame_classification_starvation.h).
void DX12_ObserveFrameClassificationTraffic(int classifiedLists);
bool ShouldSuppressLikelyDuplicateTopLevelPresent(IDXGISwapChain3* sc3, UINT backBufferIdx);
bool ShouldSkipCaptureForTargetCadence();
__attribute__((noinline)) void DX12_SetCommandQueueInternal(ID3D12CommandQueue* pQueue, bool callerFromThirdPartyOverlay, const char* callerModulePath, bool fromExecuteCommandLists = false);
struct DX12RetiredQueueBinding {
    ce::ComGuard<ID3D12CommandQueue> queue;
    ce::ComGuard<ID3D12Device> device;
};
DX12RetiredQueueBinding DX12_AdoptCommandQueue(ID3D12CommandQueue* queue, bool fromExecuteCommandLists = false);
bool DX12_SetSwapchainQueue(ID3D12CommandQueue* pQueue, bool authoritativeStreamlineRuntimeQueue, bool authoritativeFFXRuntimeQueue, bool gameCreatedSwapchain, IDXGISwapChain* associatedSwapchain, bool authoritativeNormalSwapchainReturn);
bool IsDX12Swapchain(IDXGISwapChain* pSwapChain);
bool InvalidatePostSLProofForFreshAuthoritativeStreamlineHandoff(const char* context, ID3D12CommandQueue* newSwapchainQueue, ID3D12CommandQueue* previousSwapchainQueue, ID3D12CommandQueue* originalGameQueue);
void PublishPostSLRouteRetirementForNormalSwapchainReturn(const char* reason);
int FinishPostSLRouteRetirementForNormalSwapchainReturn(const char* reason);
int RetirePostSLRouteForNormalSwapchainReturn(const char* reason);
bool HandlePostSLRouteForNormalSwapchainReturn(const char* context, ID3D12CommandQueue* returnedQueue, IDXGISwapChain* returnedSwapchain, ID3D12CommandQueue* originalGameQueue, const CreateSwapchainQueueCaptureEvidence& captureEvidence);
void CaptureSwapchainQueueFromCreateDevice(IUnknown* pDevice, IDXGISwapChain* pSwapChain, const char* context, const CreateSwapchainQueueCaptureEvidence& captureEvidence);

// Forward declarations
void InstallGlobalVTableHooks();

bool TempSwapchainRefusedForLegacyPresentationProcess();
void HookSwapchainVTableViaTempSwapchain(bool presentOnly = false, bool guardedSystemRouteOnly = false);
void EnsurePresentInlineHooksForRealSwapchain(IDXGISwapChain* pSwapChain, const char* source);
void RefreshPresentHooksForRealSwapchain(IDXGISwapChain* pSwapChain, const char* source);
void StartTransitionCooldown();
void MarkThirdPartyOverlaySwapchain(IDXGISwapChain* pSwapChain, const char* creatorModulePath = nullptr);
void MarkThirdPartyOverlaySwapchain(IDXGISwapChain1* pSwapChain, const char* creatorModulePath = nullptr);
void ForgetSwapchainFromTracking(IDXGISwapChain* pSwapChain);
void TrackSwapchainHwnd(IDXGISwapChain* pSwapChain, HWND hWnd);

bool IsStreamlineRuntimeSwapchainWrappable(IUnknown* pDevice);
// CE's view of a swapchain Streamline's runtime created (ce::overlay_compat::ChooseStreamlineRuntimeSwapchainView):
// the wrapper the caller hands back instead, or nullptr to hand back the swapchain as created.
CWrapDXGISwapChain* TakeStreamlineRuntimeSwapchainView(const char* context, IUnknown* pDevice,
                                                       IDXGISwapChain* pSwapChain, HWND hwnd);
CWrapDXGISwapChain* TakeStreamlineRuntimeSwapchainView(const char* context, IUnknown* pDevice,
                                                       IDXGISwapChain1* pSwapChain, HWND hwnd);
bool ShouldPreserveDX12SwapchainIdentityForForeignChain(IUnknown* pDevice, IDXGISwapChain* pSwapChain);
// Registers a present interposer's output swapchain (NVIDIA Smooth Motion) with the queue that
// created it, and returns true so the caller skips every CE application-swapchain side effect.
bool NotePresentInterposerPrivateSwapchainCreate(const char* context, const void* callerAddress,
                                                 IDXGISwapChain* pSwapChain, IUnknown* pDevice);
HRESULT STDMETHODCALLTYPE DeepHookCreateSwapChainForHwnd(IDXGIFactory2* pThis, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFDesc, IDXGIOutput* pOut, IDXGISwapChain1** ppSC);
HRESULT STDMETHODCALLTYPE DetourCreateSwapChainForHwndInline(IDXGIFactory2* pThis, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFDesc, IDXGIOutput* pOut, IDXGISwapChain1** ppSC);
HRESULT RunCreateSwapChainForHwndEntrySemantics(PFN_CreateSwapChainForHwnd original, IDXGIFactory2* pThis,
                                                IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc,
                                                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFDesc, IDXGIOutput* pOut,
                                                IDXGISwapChain1** ppSC);
HRESULT STDMETHODCALLTYPE DetourCreateSwapChainGlobal(IDXGIFactory* pThis, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);
// The CreateSwapChain slot detour's handling, parameterized by what it forwards to and who called.
HRESULT RunCreateSwapChainGlobalSemantics(PFN_CreateSwapChain original,
                                          const CreateSwapchainForHwndCallerContext& caller,
                                          IDXGIFactory* pThis, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                          IDXGISwapChain** ppSwapChain);
// Below-chain create interception (dx12_hook_swapchain_create_below_chain.cpp): used when the factory slots
// belong to a loaded overlay.
bool InstallCreateSwapChainBelowChainHook(void* createSwapChainFn, size_t loadedOverlayCount);
bool RemoveCreateSwapChainBelowChainHook();
HRESULT STDMETHODCALLTYPE DeepHookCreateSwapChain(IDXGIFactory* pThis, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                                  IDXGISwapChain** ppSwapChain);
// Who originated a create that reached CE below a foreign chain: the first stack frame that is neither CE,
// a third-party overlay, the system dxgi image nor code outside any image. Never an overlay by inference.
CreateSwapchainForHwndCallerContext ResolveCreateSwapchainCallerBelowForeignChain();
bool DX12_IsSwapchainCreateBelowForeignChain();
class ScopedBelowForeignChainSwapchainCreate {
public:
    ScopedBelowForeignChainSwapchainCreate();
    ~ScopedBelowForeignChainSwapchainCreate();
    ScopedBelowForeignChainSwapchainCreate(const ScopedBelowForeignChainSwapchainCreate&) = delete;
    ScopedBelowForeignChainSwapchainCreate& operator=(const ScopedBelowForeignChainSwapchainCreate&) = delete;
};
HRESULT STDMETHODCALLTYPE DetourCreateSwapChainForHwndGlobal(IDXGIFactory2* pThis, IUnknown* pDevice, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFDesc, IDXGIOutput* pOut, IDXGISwapChain1** ppSC);
void HookSwapchainVTableViaTempSwapchain(bool presentOnly, bool guardedSystemRouteOnly);
bool EnsureOffscreenRT(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format);
void ApplyPrerenderLimitDX12(float limit, bool frameGenerationPresentationActive);
bool IsSteamOverlayModulePath(const char* modulePath);
bool IsD3D12ModuleAddress(void* address);
// Writes one session-local diagnostic minidump when a CreateSwapChainForHwnd E_ACCESSDENIED recovery
// exhausts every retry. That state is documented-fatal to the game (GTA null-derefed the missing
// swapchain, session 20260702_092933), yet it exits through a CLEAN process path — no exception, no
// dump — so the normal crash-dump pipeline never fires. Rate-limited to one dump per process.
void CaptureCreateSwapchainAccessDeniedExhaustedDump(HWND hWnd, const char* context);
void ClearFocusLossPendingOverlayFence(const char* reason, UINT64 fenceValue, UINT64 completedValue);
bool ShouldHoldOverlayDrawForPendingFocusLossFence();
const char* DescribeFocusLossImmediateFenceSkip(const ce::dx12_overlay_policy::D3D12FocusLossImmediateFenceDesc& desc);
const char* DescribeFocusLossImmediateFenceSkip(bool isWrappedD3D12Present, bool isFullscreen, bool processHasForeground, bool isIconic, bool hasZeroSize, bool overlaySubmitSucceeded, bool deviceLost, bool frameGenerationActive, bool runtimeOwnedPresentation,  bool usingDedicatedQueue, bool steamDeferredOverlaySubmit, bool hasFence, bool hasFenceEvent, bool hasQueue, UINT64 fenceValue);
void RequestImmediateFocusLossFenceDumpOnce(const char* reason, UINT64 fenceValue, UINT64 completedValue, ID3D12CommandQueue* queue, const DX12WrappedPresentFocusLossContext& presentContext, HWND foregroundWindow, DWORD foregroundPid, HWND gameWindow, DWORD processId, DWORD waitResult, DWORD waitLastError);
void RequestFocusLossDeviceRemovalDumpOnce(const char* reason, HRESULT deviceRemovedReason, const DX12WrappedPresentFocusLossContext& presentContext, HWND foregroundWindow, DWORD foregroundPid, HWND gameWindow, DWORD processId, ID3D12CommandQueue* queue);
bool WaitForFocusLossImmediateOverlayFenceBeforePresent( bool immediateFencePolicyAccepted, bool signalSucceeded, ID3D12Fence* fence, HANDLE fenceEvent, ID3D12CommandQueue* queue, UINT64 fenceValue, const DX12WrappedPresentFocusLossContext& presentContext, HWND foregroundWindow, DWORD foregroundPid, HWND gameWindow, DWORD processId, bool usedRealECL, bool directD3D12Submit, bool usedDescFree, bool offscreenCompositeRequired);
namespace {
}
void EnsureDx12FaAdapter();
bool IsDX12FocusAnalysisModeActive(SharedMemoryLayout* shm);
void Dx12SampleVaSpace(uint32_t* outCommitMB, uint32_t* outFreeMB, uint32_t* outLargestFreeMB);
void DX12_DumpFocusAnalysisRing(const char* reason);
void DX12_UpdateFocusAnalysis(SharedMemoryLayout* shm);
void DX12_ProcessFrameExternal(IDXGISwapChain* pSwapChain, bool applicationSourcePresent, bool frameGenerationPresentationActive, ce::dx12_process_frame_diagnostics::StageTimings* diagnostics);

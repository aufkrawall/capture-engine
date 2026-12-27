#pragma once

// The game side of an FG flow test: a D3D12 game on the WARP adapter with a visible, never-activated window
// off the desktop, into which the flow-test hook DLL is loaded like an injection. The game can integrate the
// fake Streamline (tests/flow/fakes/streamline) and FidelityFX (tests/flow/fakes/fidelityfx) runtimes and
// switch between their swapchains the way GTA and Talos do: the device and queue stay, only the swapchain
// is replaced. Each scenario runs in its own process (the hook's state is process-global).

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "common/overlay/overlay_font_policy.h"
#include "tests/flow/flow_api.h"

namespace ce::flow {

using Microsoft::WRL::ComPtr;

namespace fake {
class OutputPixelProbe;
}

// The pixels of the fake FidelityFX runtime's outputs after everything above DXGI drew (flow_host_output_probe.cpp);
// GameOptions::probeRuntimeOutput puts the probe under the runtime's real swapchain.
fake::OutputPixelProbe& RuntimeOutputProbe();
void SetRuntimeOutputProbing(bool enabled);
ComPtr<IDXGISwapChain4> WrapRuntimeOutputProbe(IDXGISwapChain4* real, ID3D12CommandQueue* queue);

enum class SwapchainKind {
    kNative,      // the system DXGI factory's swapchain
    kStreamline,  // Streamline's proxy (DLSS frame generation runs on it, on or off)
    kFidelityFX,  // the FidelityFX frame generation swapchain (FSR frame generation runs on it, on or off)
    kXeFG,        // Intel XeSS frame generation's proxy swapchain over a native one the runtime presents itself
};

// The UI resource an FSR game registers on its frame generation swapchain
// (ffxConfigure REGISTERUIRESOURCE); without a present callback AMD composites it onto every output.
enum class FSRUiResource {
    kNone,         // none: the HUD is part of the interpolated image
    kEmpty,        // a registration without a resource every frame, HUD interpolated too (OptiScaler, 20261024_010934)
    kFullSize,     // a backbuffer-sized HUD texture (testapp/dx12_fg_switch_fsr.cpp)
    kPlaceholder,  // a 1x1 placeholder with UI composition left on (GTA V Enhanced)
    kFullSizeWithSuspendedPlaceholder,  // full-size HUD while enabled; placeholder while disabled
};

// How the game keeps the UI resource it registers intact until AMD composed the frame's outputs.
enum class FSRUiBuffering {
    kSwapchainCopy,   // ENABLE_INTERNAL_UI_DOUBLE_BUFFERING: AMD copies it in Present (both validation games)
    kGameAlternates,  // no flag; the game registers one of two textures per frame
    kSingleTexture,   // no flag; one texture every frame (AMD reads it while the game rewrites it)
};

// Who answers the game's DLSS-G calls (GameOptions::dlssgApiTool).
enum class DLSSGApiTool {
    kNone,      // Streamline's DLSS-G plugin
    kAnswers,   // a tool's module answers them itself; no DLSS-G runs (OptiScaler with its own FG output)
    kForwards,  // a tool's module wraps them and forwards to Streamline's plugin (OptiScaler over a running DLSS-G)
};

// How the game's Streamline runtime serves the per-frame latency markers (GameOptions::streamlineMarkerApi).
enum class StreamlineMarkerApi {
    kPcl,             // the PCL feature's slPCLSetMarker
    kReflexOnly,      // Streamline up to 2.2: the Reflex feature's slReflexSetMarker, no PCL feature
    kReflexForwards,  // the game calls slReflexSetMarker, which passes every marker on to slPCLSetMarker
};

// A third-party overlay hooked into the Present chain (fakes/overlay/present_chain_layer.cpp), under its module name.
enum class OverlayStandIn {
    kReShade,   // ReShade64.dll: also wraps the game's and the runtime's queues, exports its add-on API
    kSteam,     // GameOverlayRenderer64.dll
    kEpic,      // EOSOVH-Win64-Shipping.dll
    kUbisoft,   // overlay64.dll in an "Ubisoft Game Launcher" folder
    kRockstar,  // socialclub.dll
};

struct PresentChainOverlay {
    OverlayStandIn overlay = OverlayStandIn::kReShade;
    uint32_t drawPresents = 0;  // 0: draws at every Present (ReShade's effects); N: at the first N only (a toast)
    bool coversPanel = false;   // its UI lies over the part of the image CE's panel is in, not a 16 px corner
};

// The default back buffer. WARP runs every pass of every output on the CPU, and CE's display-gamma pass, the overlay
// and the runtimes' copies cost per pixel: at 640x360 they took ~4x the CPU (2026-11-12). This is the smallest frame
// that holds CE's default panel (hero layout, GameOptions::overlayDpiScale and overlayFontSize) with room to spare, so
// the layout never reflows (ExpectPanelsFitTheDefaultFrame).
inline constexpr UINT kFrameWidth = 256;
inline constexpr UINT kFrameHeight = 160;
// The overlay's default display scale and size percent: CE's smallest panel, the same on every PC whatever its monitor's scale.
inline constexpr float kOverlayDpiScale = 1.0f;
inline constexpr int kOverlayScalePercent = 57;  // ~8 px base at 100% DPI (matches kMinBasePixelSize)
// The square of each target CE's post-process pass (display gamma, the harness enables it) shades, per side. The
// scenarios check where and when the pass runs, not its pixels, and it was ~70% of a scenario's CPU at the full frame
// (2026-11-12). Every command of the pass stays as in the product (CEFlow_SetPostProcessShadedExtent).
inline constexpr uint32_t kPostProcessShadedExtent = 16;

struct GameOptions {
    // Initialize Streamline like a DLSS-G game: slInit before the device, the device from the interposer and
    // slSetD3DDevice; Streamline swapchains come from its DXGI factory proxy and get a frame token, the
    // frame-generation tags and an slDLSSGGetState poll every frame.
    bool streamline = false;
    SwapchainKind swapchain = SwapchainKind::kNative;
    FSRUiResource fsrUi = FSRUiResource::kNone;
    FSRUiBuffering fsrUiBuffering = FSRUiBuffering::kSwapchainCopy;
    bool fsrTestSolidUi = false;  // initialize the HUD with a half-alpha red test color
    bool fsrTestPremultipliedUi = false;
    bool fsrTestAnimatedUi = false;  // alternate the HUD red channel on every game frame
    bool fsrTestHudWindow = false;   // clear HUD transparent every frame and draw a small HUD rect outside the panel
    bool probeRuntimeOutput = false;  // read each FidelityFX runtime output back after Present (RuntimeOutputProbe)
    uint32_t frameIntervalSpikePeriod = 0;  // inject a virtual-clock frame-time spike every N frames (0 = uniform)
    uint32_t frameIntervalSpikeDuration = 2;
    int64_t frameIntervalSpikeMicroseconds = 22000;
    bool fsrWrappedGameQueue = false;  // the descriptor queue has two native-interface proxy layers
    // kFidelityFX: the game's FidelityFX image is loaded but unused; frame generation runs on a second image of the
    // same name from a tool's folder, its exports read from its own export table so that none of CE's
    // GetProcAddress or import routes sees them (OptiScaler with FGOutput=FSRFG, 20261023_221541).
    bool fsrToolRuntimeCopy = false;
    bool fsrToolFFXInputs = false;  // the tool detours the exports and calls its saved originals
    // kFidelityFX: amd_fidelityfx_framegeneration_dx12.dll delegates proxy swapchain creation, Present/Present1
    // vtable methods, presenter thread, and queue submissions to AMD's driver-shipped backend driver\amdxcffx64.dll
    // (RDNA 4 / FSR 4 / FidelityFX SDK 2.0, Crimson Desert session 20261213_073638).
    bool fsrDriverDelegatedBackend = false;
    // kFidelityFX, after each frame generation enable: the runtime presents this many frames from the game thread
    // before its presenter thread takes over (AMD while its presenter starts), and an overlay hooked into the Present
    // chain submits after the runtime's composition for this many outputs, then stops (Steam's start-up message).
    uint32_t fsrPassthroughFramesAfterEnable = 0;
    uint32_t fsrPresentChainOverlayOutputs = 0;
    bool fsrRelayOutputSubmissions = false;  // a foreign queue layer forwards AMD's composition batch
    // The runtime submits its last presenter-thread batch on a second DIRECT queue that does not own the swapchain's
    // buffers (GTA V Enhanced: AMD's batch on a queue the real swapchain was not created on).
    bool fsrSideQueueBatch = false;
    // With streamline: the runtime creates its swapchain through Streamline, whose DLSS-G plugin (off) creates the native
    // one on a queue of its own, hands the runtime its own buffers and copies the runtime's image into the native back
    // buffer inside the runtime's Present call (GTA V Enhanced after DLSS FG -> FSR FG, session 20261112_013802). The
    // scenario's Present-chain overlays wrap the native swapchain below the plugin.
    bool fsrNestedPresenter = false;
    // With fsrRelayOutputSubmissions: stack frames the runtime's Present passes through before the swapchain, the
    // Present-chain overlay submitting at the deepest one (GTA V Enhanced: Social Club, Epic's overlay, Streamline
    // and ReShade wrap the swapchain AMD presents to).
    uint32_t fsrPresentChainDepth = 0;
    // streamline: the DLSS-G functions slGetFeatureFunction returns come from a tool's module (fakes/tool).
    DLSSGApiTool dlssgApiTool = DLSSGApiTool::kNone;
    StreamlineMarkerApi streamlineMarkerApi = StreamlineMarkerApi::kPcl;
    // streamline: slInit loads sl.dlss_g.dll, unloads it and loads it again at the same address (session 20261227_195808).
    bool streamlineReloadsDlssgPlugin = false;
    // kXeFG: hand XeFG a swapchain the game created (xefgSwapChainD3D12InitFromSwapChain) instead of a description.
    bool xefgFromSwapchain = false;
    // Overlays wrapped around the swapchain that reaches the screen, outermost first: the game's own (kNative) or the
    // one the FidelityFX runtime presents to (kFidelityFX). GTA V Enhanced: Rockstar's, Epic's, then ReShade.
    std::vector<PresentChainOverlay> presentChainOverlays;
    // kReShade only: the stand-in also hooks the system factory's CreateSwapChainForHwnd slot above CE, the shape of
    // ReShade installed as dxgi.dll where the application's create reaches CE from the overlay module.
    bool presentChainHooksFactoryCreate = false;
    // kNative: the game's CreateSwapChainForHwnd goes through this instead of the factory's own call - an overlay that
    // hooks swap-chain creation and forwards it (Steam, RTSS), so DXGI builds the chain's own D3D12 objects with that
    // overlay's module up the stack.
    HRESULT (*createSwapchainThrough)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                      IDXGISwapChain1**) = nullptr;
    // The game's back buffers: HDR10 is R10G10B10A2 with G2084/P2020, scRGB R16G16B16A16_FLOAT with G10/P709.
    DXGI_FORMAT backBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT width = kFrameWidth;
    UINT height = kFrameHeight;
    // The overlay's display scale and scale percentage (50..300; 100 = CE's default), applied before the
    // device exists: CE reads both when its overlay renderer starts. Scenarios that judge the panel's pixels draw it
    // larger in a larger frame (FlowFSRMenuPixels: the graph then moves ~2.7 px per output, not ~1).
    float overlayDpiScale = kOverlayDpiScale;
    int overlayScalePercent = kOverlayScalePercent;
    int dlssFGFactor = 0;  // the configured dlss_fg_factor (0 = default)
    // The post-process pass shades the whole target, as in the product, instead of kPostProcessShadedExtent: for
    // scenarios that read pixels of the game's image after CE's pass. --verify runs every scenario so
    // (kCEFlowFullPostProcessVariable).
    bool fullPostProcess = false;
};

struct StreamlineGame;  // flow_host_streamline.cpp
struct FidelityFXGame;  // flow_host_fidelityfx.cpp
struct XeFGGame;        // flow_host_xefg.cpp

// The D3D12 debug layer's messages in this process (flow_host_debug_layer.cpp); one scenario runs per process.
struct D3D12DebugMessages {
    bool watched = false;  // the debug layer is on and its messages reach logPath
    uint64_t total = 0;
    uint64_t corruptions = 0;
    uint64_t errors = 0;
    uint64_t warnings = 0;
    std::string firstFailure;  // the first CORRUPTION or ERROR, for a failure message
    std::string logPath;       // logs/<Suite.Test>/d3d12_debug.log
};
D3D12DebugMessages D3D12DebugMessagesSoFar();

struct NGXPublication {
    bool srActive = false;
    bool rrActive = false;
    bool fgActive = false;
    int fgMultiplier = 0;
};

class FlowGame {
public:
    // Loads build/flow_tests/capture_hook_x64.dll next to the executable, logging into logs/<testName>
    // beside it, and runs CE's hook installation with the flow config.
    explicit FlowGame(const std::string& testName, CEFlowEarlyLoaderProbe* earlyLoaderProbe = nullptr);
    ~FlowGame();

    FlowGame(const FlowGame&) = delete;
    FlowGame& operator=(const FlowGame&) = delete;

    // The game's D3D12 setup: the debug layer, WARP device, direct queue, a 3-buffer flip-discard swapchain of
    // `swapchain`.
    bool CreateDeviceAndSwapchain(const GameOptions& options = {});
    void EnableTraceLogging();

    // Replaces the swapchain with one of `kind` on the same device and queue (an FSR swapchain's FFX
    // contexts go with it), as a game does when its frame generation setting changes runtime.
    bool UseSwapchain(SwapchainKind kind);
    bool ReturnToNativeSwapchainOnNewQueue();
    bool ReplaceStreamlineSwapchainOnNewQueue();
    bool ReturnToNativeSwapchainThroughStreamline();
    void AdvanceVirtualClock(int64_t microseconds) { advanceClock_(microseconds); }
    // The sensor service's side of the display stream: publishes one transition reaching the screen now. A scenario
    // that never calls it leaves the stream inactive, as without the sensor; one that stops calling it is a screen that
    // stopped changing while the game keeps presenting (the scanout-stall report).
    bool PublishDisplayTransition();

    // ResizeBuffers to `format` at the same size, then SetColorSpace1(colorSpace), as a game does when it moves its
    // swapchain between SDR and HDR10 output at runtime.
    bool SetBackBufferFormat(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE colorSpace);

    // slDLSSGSetOptions(eOn/eOff), as a game's menu toggle sends it; the proxy stays alive while off.
    bool SetDLSSFrameGeneration(bool enabled, uint32_t framesToGenerate = 1);
    // slFreeResources(DLSS-G) then slSetFeatureLoaded(DLSS-G, false) with the swapchain proxy still alive, as GTA V
    // Enhanced does before it replaces its DLSS-G swapchain; LoadDLSSG is slSetFeatureLoaded(DLSS-G, true).
    // DLSSGReportedLoaded is slIsFeatureLoaded(DLSS-G) as the title sees it.
    bool UnloadDLSSG();
    bool LoadDLSSG();
    bool DLSSGReportedLoaded();
    bool DisableStreamlineReflex();
    // GTA V Enhanced passes its DLSS-G options to every slDLSSGGetState poll, and they keep the last mode for a while
    // after the title switched to FSR FG (20261110_222057). `mode`: -1 polls without options (the default), else the
    // sl::DLSSGMode the options carry.
    bool SetDLSSGGetStateOptions(int mode);
    // The (fake) DLSS-G runtime's mode set where CE's slDLSSGSetOptions hook never sees it: what slDLSSGGetState
    // reports is then the only evidence of it.
    bool SetDLSSFrameGenerationUnobserved(bool enabled, uint32_t framesToGenerate = 1);

    // Whether the (fake) DLSS-G runtime itself is in eOn - what reached it, not what the game asked for.
    bool DLSSFrameGenerationRunning();

    // The (fake) DLSS-G runtime paces every output this far apart whatever its factor, as dynamic MFG holds its
    // output rate while the factor changes. 0 returns to outputs sharing the game's frame interval.
    bool SetDLSSConstantOutputInterval(int64_t microseconds);

    // ffxConfigure(frameGenerationEnabled) on the FidelityFX swapchain, with or without a present callback.
    bool SetFSRFrameGeneration(bool enabled, bool presentCallback = true);
    bool WaitForFSRPresents();
    bool DestroyFSREffectContextOnly();
    bool RecreateFSREffectContext();
    bool ReplaceFSREffectContextKeepingOld();
    bool DestroyRetiredFSREffectContext();
    bool SendRejectedFSRConfigure();
    unsigned FSRAppPresentCallbackCalls() const;
    uint64_t FSRUiRegistrations(bool enabled) const;
    bool DetachForeignFFXInputs();
    bool ReloadForeignFFXRuntime();

    // Compute-only FFX effect context without an FFX swapchain or present callback (mirrors OptiScaler's
    // `FG Input=DLSSG via Streamline` + `FG Output=DLSSG (FFX + Enabler)` 2x/4x interpolation under Streamline).
    bool CreateAuxiliaryComputeFFXContext();
    bool ConfigureAuxiliaryComputeFFX(bool enabled);
    bool DestroyAuxiliaryComputeFFXContext();

    // xefgSwapChainSetEnabled and xefgSwapChainSetNumInterpolatedFrames on the XeFG context.
    bool SetXeFGFrameGeneration(bool enabled, uint32_t interpolatedFrames = 1, bool statusOnly = false);
    // Whether the game calls xefgSwapChainSetPresentId before its Presents. Talos sends none with generation off or in
    // a menu, and XeFG then generates nothing (20261104_183540).
    bool SetXeFGPresentIds(bool enabled);
    // xellSetSleepMode with a minimum frame interval: the game's own XeLL frame cap (0 lifts it).
    bool SetXeLLFrameCap(uint32_t minimumIntervalUs);
    // ResizeBuffers on the game's swapchain at a new size (the XeFG proxy rebinds its native swapchain).
    bool ResizeSwapchain(UINT width, UINT height);

    // Renders (clears the back buffer), submits and presents one frame, then waits for the GPU so every
    // frame finishes before the next starts. Pumps the hook thread every `kFramesPerHookThreadPass` frames.
    enum class PresentMethod { kPresent, kPresent1 };
    bool RenderFrame(PresentMethod method = PresentMethod::kPresent);
    bool RenderFrames(int count, PresentMethod method = PresentMethod::kPresent);

    // The overlay backend's render-target format handling on the game's device and queue (flow_hook_entry.cpp):
    // draws into one render target per entry of `formats`, in order. False when a step failed (Error() names none:
    // the hook's log does).
    struct DescFreeProbeResult {
        bool ok = false;
        std::vector<uint32_t> firstPixels;  // each target's first texel as stored in its format
        uint32_t pipelineFormats = 0;       // pipeline pairs the backend holds afterwards
    };
    DescFreeProbeResult ProbeOverlayBackendFormats(const std::vector<DXGI_FORMAT>& formats);

    // From the next frame on, the game's own batch goes through `forward` instead of straight to the queue: an
    // overlay that hooked ExecuteCommandLists in front of CE's handler (nullptr restores the direct call).
    using SubmitForwarder = void (*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
    void SubmitThrough(SubmitForwarder forward) { submitForwarder_ = forward; }

    CEFlowOverlayCoverage Coverage() const;
    CEFlowPostProcess PostProcess() const;
    uint64_t DrainPresentStageCalls() const;
    void StartPerfCsv(const std::string& path) const;
    void StopPerfCsv() const;
    // Presents on real swapchains, counted where they happen (the game's native swapchain, the fake
    // runtimes' presenters) - independent of what CE saw.
    uint64_t PhysicalPresents() const;
    CEFlowPublishedFG PublishedFG() const;
    NGXPublication PublishedNGX() const;
    void ServiceHookThread();
    SharedMemoryLayout* CaptureMemory() const { return hostMemory_; }
    ComPtr<ID3D12CommandQueue> RetainGameQueue() const { return queue_; }
    ComPtr<IDXGISwapChain3> RetainGameSwapchain() const { return swapchain_; }
    ComPtr<IDXGISwapChain> RetainUnderlyingGameSwapchain() const;
    void RepairPresentHooks();
    void ReleasePresentVTableHooks();
    bool InstallPresentVTableHooks(IDXGISwapChain* swapchain);
    void TrackQueue(ID3D12CommandQueue* queue);
    void ResetQueueBindings();
    void ResetDeviceTrace();
    void* QueueOriginal(ID3D12CommandQueue* queue) const;
    void ForwardQueue(ID3D12CommandQueue* queue);
    void TrackSignalQueue(ID3D12CommandQueue* queue);
    void* SignalOriginal(ID3D12CommandQueue* queue) const;
    HRESULT ForwardSignal(ID3D12CommandQueue* queue, UINT64 value);
    bool RemoveSignalQueue(ID3D12CommandQueue* queue);
    CEFlowPostSLLifecycle PostSLLifecycle() const;
    bool TryConfirmPostSLEpoch(uint32_t epoch);
    const std::string& LogDirectory() const {
        return logDirectory_;
    }
    const std::string& Error() const {
        return error_;
    }
    int FramesPresented() const {
        return frame_;
    }
    // Whether a frame was presented in the SDR color space (G2.2/P709), as opposed to only HDR10 or scRGB.
    bool PresentedSdr() const {
        return presentedSdr_;
    }

    // The game runs at 144 FPS on CE's virtual clock (hook/runtime/hook_clock.h): frame k starts at k * 6944 us
    // however fast WARP renders it. The production hook thread passes every 100 ms, so every 14th frame.
    static constexpr int64_t kFrameIntervalMicroseconds = 6944;
    static constexpr int kFramesPerHookThreadPass = 14;
    static constexpr UINT kBufferCount = 3;

private:
    bool Fail(const char* what, HRESULT hr);
    bool CreateSwapchain(SwapchainKind kind);
    void ReleaseSwapchain();
    void WaitForGpu();

    bool BeginStreamline();
    bool BindStreamlineDevice();
    void SubmitStreamlineFrame(UINT backBufferIndex);
    void PollStreamlineState();
    void MarkStreamlinePresent(bool start);
    void EndStreamline();
    HRESULT StreamlineCreateFactory(REFIID riid, void** factory);
    HRESULT StreamlineCreateDevice(IUnknown* adapter, REFIID riid, void** device);

    bool CreateFidelityFXSwapchain(const DXGI_SWAP_CHAIN_DESC1& desc, ComPtr<IDXGISwapChain1>* swapchain);
    bool EnsureFidelityFXModuleLoaded();
    void SubmitFidelityFXFrame();
    void DestroyFidelityFXContexts();
    void EndFidelityFX();

    bool CreateXeFGSwapchain(const DXGI_SWAP_CHAIN_DESC1& desc, ComPtr<IDXGISwapChain1>* swapchain);
    void SubmitXeFGFrame();
    void DestroyXeFGContext();
    void EndXeFG();
    bool CreateBackBufferViews();

    // flow_host_present_chain.cpp: loads the stand-ins from the scenario folder (after queue_ exists; ReShade's object
    // for it becomes submitQueue_); WrapGameSwapchain puts them around the game's own swapchain.
    bool LoadPresentChainOverlays(const std::vector<PresentChainOverlay>& overlays);
    bool InstallPresentChainFactoryCreateHook();
    bool RefreshPresentChainQueue();
    bool WrapGameSwapchain(ComPtr<IDXGISwapChain1>& swapchain);

    bool EnableD3D12DebugLayer();
    bool WatchD3D12DebugMessages();
    void NoteD3D12DebugFrame();
    void StopWatchingD3D12DebugMessages();

    std::string logDirectory_;
    std::string error_;
    HMODULE hook_ = nullptr;
    CEFlow_TrackQueue_t trackQueue_ = nullptr;
    CEFlow_ResetQueueBindings_t resetQueueBindings_ = nullptr;
    CEFlow_ResetDeviceTrace_t resetDeviceTrace_ = nullptr;
    CEFlow_QueueOriginal_t queueOriginal_ = nullptr;
    CEFlow_ForwardQueue_t forwardQueue_ = nullptr;
    CEFlow_TrackQueue_t trackSignalQueue_ = nullptr;
    CEFlow_QueueOriginal_t signalOriginal_ = nullptr;
    CEFlow_ForwardSignal_t forwardSignal_ = nullptr;
    CEFlow_RemoveSignalQueue_t removeSignalQueue_ = nullptr;
    CEFlow_ForeignOverlayLoaded_t foreignOverlayLoaded_ = nullptr;
    CEFlow_RepairPresentHooks_t repairPresentHooks_ = nullptr;
    CEFlow_RetainRealSwapchain_t retainRealSwapchain_ = nullptr;
    CEFlow_ReleasePresentVTableHooks_t releasePresentVTableHooks_ = nullptr;
    CEFlow_InstallPresentVTableHooks_t installPresentVTableHooks_ = nullptr;
    CEFlow_PumpHookThread_t pumpHookThread_ = nullptr;
    CEFlow_GetOverlayCoverage_t getOverlayCoverage_ = nullptr;
    CEFlow_GetPostProcess_t getPostProcess_ = nullptr;
    CEFlow_GetPublishedFG_t getPublishedFG_ = nullptr;
    CEFlow_Shutdown_t shutdown_ = nullptr;
    CEFlow_GetPostSLLifecycle_t getPostSLLifecycle_ = nullptr;
    CEFlow_ProbeDescFreeTargetFormats_t probeDescFreeTargetFormats_ = nullptr;
    CEFlow_TryConfirmPostSLEpoch_t tryConfirmPostSLEpoch_ = nullptr;
    CEFlow_SetOverlayDpiScale_t setOverlayDpiScale_ = nullptr;
    CEFlow_SetPostProcessShadedExtent_t setPostProcessShadedExtent_ = nullptr;
    bool fullPostProcessRun_ = false;  // kCEFlowFullPostProcessVariable
    CEFlow_AdvanceClock_t advanceClock_ = nullptr;
    CEFlow_ClockMicroseconds_t clockMicroseconds_ = nullptr;
    int64_t clockOrigin_ = 0;
    // The inject host's shared memory; the hook keeps reading it until the process exits, so it is never freed.
    SharedMemoryLayout* hostMemory_ = nullptr;

    HWND window_ = nullptr;
    UINT width_ = 0;
    UINT height_ = 0;
    SwapchainKind kind_ = SwapchainKind::kNative;
    bool streamlinePassthrough_ = false;  // kStreamline chain created while DLSS-G was unloaded
    HRESULT (*createSwapchainThrough_)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                       IDXGISwapChain1**) = nullptr;  // GameOptions::createSwapchainThrough
    FSRUiResource fsrUi_ = FSRUiResource::kNone;
    FSRUiBuffering fsrUiBuffering_ = FSRUiBuffering::kSwapchainCopy;
    bool fsrTestSolidUi_ = false;
    bool fsrTestPremultipliedUi_ = false;
    bool fsrTestAnimatedUi_ = false;
    bool fsrTestHudWindow_ = false;
    uint32_t frameIntervalSpikePeriod_ = 0;
    uint32_t frameIntervalSpikeDuration_ = 2;
    int64_t frameIntervalSpikeMicroseconds_ = 22000;
    int64_t nextFrameStartMicroseconds_ = 0;
    bool xefgFromSwapchain_ = false;
    bool fsrWrappedGameQueue_ = false;
    bool fsrToolRuntimeCopy_ = false;
    bool fsrToolFFXInputs_ = false;
    ComPtr<IDXGIFactory4> nativeFactory_;
    ComPtr<IDXGIFactory4> streamlineFactory_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12InfoQueue1> infoQueue_;
    DWORD debugMessageCookie_ = 0;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandQueue> submitQueue_;  // ReShade's object for queue_; null without that stand-in
    SubmitForwarder submitForwarder_ = nullptr;
    DXGI_FORMAT backBufferFormat_ = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_COLOR_SPACE_TYPE colorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool presentedSdr_ = false;
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    UINT rtvStride_ = 0;
    ComPtr<ID3D12Resource> backBuffers_[kBufferCount];
    ComPtr<ID3D12Resource> depth_;
    ComPtr<ID3D12Resource> motionVectors_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE fenceEvent_ = nullptr;
    UINT64 fenceValue_ = 0;
    int frame_ = 0;
    StreamlineGame* streamline_ = nullptr;
    FidelityFXGame* fidelityfx_ = nullptr;
    XeFGGame* xefg_ = nullptr;
};

ComPtr<ID3D12Resource> CreateFlowTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
                                         D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                         D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON);

}  // namespace ce::flow

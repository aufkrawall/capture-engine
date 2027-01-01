#include "tests/flow/flow_host.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <new>

#include "captureengine/injection/inject_config.h"
#include "common/config/config.h"
#include "common/ipc/shared_defs.h"

namespace {
std::atomic<uint64_t> g_physicalPresents{0};
std::atomic<uint64_t> g_runtimePresenterLifetimes{0};
std::atomic<uint32_t> g_presentChainDepth{0};  // GameOptions::fsrPresentChainDepth
volatile uint32_t g_presentChainSink = 0;

// One frame per layer of a wrapped swapchain's Present chain; the work after the call keeps each frame on the stack.
[[clang::noinline, clang::disable_tail_calls]] HRESULT PresentThroughLayers(uint32_t layers, IDXGISwapChain* swapchain,
                                                                           UINT sync, UINT flags,
                                                                           ID3D12CommandQueue* queue,
                                                                           ID3D12CommandList* list) {
    if (layers != 0) {
        const HRESULT hr = PresentThroughLayers(layers - 1, swapchain, sync, flags, queue, list);
        g_presentChainSink = layers;
        return hr;
    }
    if (list)
        queue->ExecuteCommandLists(1, &list);
    return swapchain->Present(sync, flags);
}
}  // namespace

// Every Present on a real swapchain, CE's or not: the game's own, or a fake runtime's (fake_clock.h).
extern "C" __declspec(dllexport) void CEFlowGame_CountPhysicalPresent() {
    g_physicalPresents.fetch_add(1, std::memory_order_relaxed);
}

// A fake runtime presenter's lifetime, unique in the process: a runtime image unloaded and loaded again restarts its
// own statics, and its next presenter may reuse the previous one's address (FlowFSRToolRuntime reload).
extern "C" __declspec(dllexport) uint64_t CEFlowGame_NewRuntimePresenterLifetime() {
    return g_runtimePresenterLifetimes.fetch_add(1, std::memory_order_relaxed) + 1;
}

// A fake queue proxy forwards the batch from outside the runtime image.
extern "C" __declspec(dllexport) void CEFlowGame_ExecuteRelayedBatch(ID3D12CommandQueue* queue,
                                                                    ID3D12CommandList* list) {
    queue->ExecuteCommandLists(1, &list);
}

extern "C" __declspec(dllexport) [[clang::disable_tail_calls]] HRESULT CEFlowGame_PresentThroughOverlay(
    IDXGISwapChain* swapchain, UINT sync, UINT flags, ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    return PresentThroughLayers(g_presentChainDepth.load(std::memory_order_relaxed), swapchain, sync, flags, queue,
                                list);
}

namespace ce::flow {
namespace {

std::string ExecutableDirectory() {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string directory(path);
    return directory.substr(0, directory.find_last_of('\\'));
}

LRESULT CALLBACK GameWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    return DefWindowProcA(window, message, wParam, lParam);
}

void PumpWindowMessages() {
    MSG message;
    while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageA(&message);
    }
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

}  // namespace

ComPtr<ID3D12Resource> CreateFlowTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
                                         D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0,
                               0};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> texture;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&texture));
    return texture;
}

FlowGame::FlowGame(const std::string& testName, CEFlowEarlyLoaderProbe* earlyLoaderProbe) {
    const std::string directory = ExecutableDirectory();
    CreateDirectoryA((directory + "\\logs").c_str(), nullptr);
    logDirectory_ = directory + "\\logs\\" + testName;
    SetEnvironmentVariableA(kCEFlowLogDirectoryVariable, logDirectory_.c_str());
    SetEnvironmentVariableA(kCEFlowFrameIntervalVariable, std::to_string(kFrameIntervalMicroseconds).c_str());
    // CE dumps DRED breadcrumbs and page faults into hook_debug.log when it finds the device removed.
    SetEnvironmentVariableA("CE_DX12_DRED", "full");
    hook_ = LoadLibraryA((directory + "\\capture_hook_x64.dll").c_str());
    if (!hook_) {
        Fail("LoadLibrary(capture_hook_x64.dll)", HRESULT_FROM_WIN32(GetLastError()));
        return;
    }
    auto init = reinterpret_cast<CEFlow_Init_t>(GetProcAddress(hook_, "CEFlow_Init"));
    pumpHookThread_ = reinterpret_cast<CEFlow_PumpHookThread_t>(GetProcAddress(hook_, "CEFlow_PumpHookThread"));
    getOverlayCoverage_ =
        reinterpret_cast<CEFlow_GetOverlayCoverage_t>(GetProcAddress(hook_, "CEFlow_GetOverlayCoverage"));
    getPublishedFG_ = reinterpret_cast<CEFlow_GetPublishedFG_t>(GetProcAddress(hook_, "CEFlow_GetPublishedFG"));
    getPostProcess_ = reinterpret_cast<CEFlow_GetPostProcess_t>(GetProcAddress(hook_, "CEFlow_GetPostProcess"));
    getPostSLLifecycle_ =
        reinterpret_cast<CEFlow_GetPostSLLifecycle_t>(GetProcAddress(hook_, "CEFlow_GetPostSLLifecycle"));
    tryConfirmPostSLEpoch_ =
        reinterpret_cast<CEFlow_TryConfirmPostSLEpoch_t>(GetProcAddress(hook_, "CEFlow_TryConfirmPostSLEpoch"));
    probeDescFreeTargetFormats_ = reinterpret_cast<CEFlow_ProbeDescFreeTargetFormats_t>(
        GetProcAddress(hook_, "CEFlow_ProbeDescFreeTargetFormats"));
    shutdown_ = reinterpret_cast<CEFlow_Shutdown_t>(GetProcAddress(hook_, "CEFlow_Shutdown"));
    trackQueue_ = reinterpret_cast<CEFlow_TrackQueue_t>(GetProcAddress(hook_, "CEFlow_TrackQueue"));
    resetQueueBindings_ = reinterpret_cast<CEFlow_ResetQueueBindings_t>(GetProcAddress(hook_, "CEFlow_ResetQueueBindings"));
    resetDeviceTrace_ = reinterpret_cast<CEFlow_ResetDeviceTrace_t>(GetProcAddress(hook_, "CEFlow_ResetDeviceTrace"));
    queueOriginal_ = reinterpret_cast<CEFlow_QueueOriginal_t>(GetProcAddress(hook_, "CEFlow_QueueOriginal"));
    forwardQueue_ = reinterpret_cast<CEFlow_ForwardQueue_t>(GetProcAddress(hook_, "CEFlow_ForwardQueue"));
    trackSignalQueue_ = reinterpret_cast<CEFlow_TrackQueue_t>(GetProcAddress(hook_, "CEFlow_TrackSignalQueue"));
    signalOriginal_ = reinterpret_cast<CEFlow_QueueOriginal_t>(GetProcAddress(hook_, "CEFlow_SignalOriginal"));
    forwardSignal_ = reinterpret_cast<CEFlow_ForwardSignal_t>(GetProcAddress(hook_, "CEFlow_ForwardSignal"));
    removeSignalQueue_ = reinterpret_cast<CEFlow_RemoveSignalQueue_t>(GetProcAddress(hook_, "CEFlow_RemoveSignalQueue"));
    foreignOverlayLoaded_ =
        reinterpret_cast<CEFlow_ForeignOverlayLoaded_t>(GetProcAddress(hook_, "CEFlow_ForeignOverlayLoaded"));
    repairPresentHooks_ = reinterpret_cast<CEFlow_RepairPresentHooks_t>(GetProcAddress(hook_, "CEFlow_RepairPresentHooks"));
    retainRealSwapchain_ = reinterpret_cast<CEFlow_RetainRealSwapchain_t>(GetProcAddress(hook_, "CEFlow_RetainRealSwapchain"));
    releasePresentVTableHooks_ = reinterpret_cast<CEFlow_ReleasePresentVTableHooks_t>(
        GetProcAddress(hook_, "CEFlow_ReleasePresentVTableHooks"));
    installPresentVTableHooks_ = reinterpret_cast<CEFlow_InstallPresentVTableHooks_t>(
        GetProcAddress(hook_, "CEFlow_InstallPresentVTableHooks"));
    advanceClock_ = reinterpret_cast<CEFlow_AdvanceClock_t>(GetProcAddress(hook_, "CEFlow_AdvanceClock"));
    clockMicroseconds_ =
        reinterpret_cast<CEFlow_ClockMicroseconds_t>(GetProcAddress(hook_, "CEFlow_ClockMicroseconds"));
    setOverlayDpiScale_ =
        reinterpret_cast<CEFlow_SetOverlayDpiScale_t>(GetProcAddress(hook_, "CEFlow_SetOverlayDpiScale"));
    setPostProcessShadedExtent_ = reinterpret_cast<CEFlow_SetPostProcessShadedExtent_t>(
        GetProcAddress(hook_, "CEFlow_SetPostProcessShadedExtent"));
    if (!init || !pumpHookThread_ || !getOverlayCoverage_ || !getPublishedFG_ || !getPostProcess_ || !shutdown_ || !advanceClock_ ||
        !clockMicroseconds_ || !getPostSLLifecycle_ || !tryConfirmPostSLEpoch_ || !trackQueue_ || !queueOriginal_ ||
        !forwardQueue_ || !resetQueueBindings_ || !trackSignalQueue_ || !signalOriginal_ || !forwardSignal_ ||
        !resetDeviceTrace_ || !removeSignalQueue_ || !repairPresentHooks_ || !retainRealSwapchain_ ||
        !releasePresentVTableHooks_ || !installPresentVTableHooks_ || !probeDescFreeTargetFormats_ ||
        !setOverlayDpiScale_ || !setPostProcessShadedExtent_) {
        Fail("resolving the CEFlow_* exports", E_NOINTERFACE);
        return;
    }
    // The game plays CaptureEngine's inject host: the flow config published into host memory exactly as the
    // host publishes it, then handed to the hook.
    const std::string configPath = directory + "\\config.ini";
    hostMemory_ = new SharedMemoryLayout();
    AppConfig hostConfig;
    LoadConfig(configPath, hostConfig);
    hostConfig.graphics.postProcessDisplayGamma = "srgb";
    // WARP rasterizes everything CE draws on the CPU, so a scenario costs what its outputs' pixels cost: CE's smallest
    // panel, whatever the PC's monitor scale, keeps its default layout inside the small default frame (kFrameWidth).
    hostConfig.overlay.scalePercent = kOverlayScalePercent;
    setOverlayDpiScale_(kOverlayDpiScale);
    char fullPostProcess[8] = {};
    fullPostProcessRun_ =
        GetEnvironmentVariableA(kCEFlowFullPostProcessVariable, fullPostProcess, sizeof(fullPostProcess)) != 0 &&
        fullPostProcess[0] == '1';
    // Pixel scenarios give the frame-time graph a color nothing else in the panel has (output_pixel_probe.h).
    char graphColor[8] = {};
    if (GetEnvironmentVariableA("CE_FLOW_MAGENTA_GRAPH", graphColor, sizeof(graphColor)) != 0 && graphColor[0] == '1')
        hostConfig.overlay.frametimeColor = 0xFFFF00FF;
    if (earlyLoaderProbe) {
        if (earlyLoaderProbe->keepColorCalibration)
            hostConfig.graphics.keepColorCalibration = *earlyLoaderProbe->keepColorCalibration;
        if (earlyLoaderProbe->overrideDirectory)
            hostConfig.graphics.streamlineDllPath = earlyLoaderProbe->overrideDirectory;
        if (earlyLoaderProbe->dlssFgOverrideDirectory)
            hostConfig.graphics.dlssFgDllPath = earlyLoaderProbe->dlssFgOverrideDirectory;
        if (earlyLoaderProbe->disableNgxOta)
            hostConfig.graphics.ngxOta = "off";
    }
    UpdateSharedMemoryFromConfig(hostMemory_, hostConfig);
    if (!init(configPath.c_str(), hostMemory_, earlyLoaderProbe))
        Fail("CEFlow_Init", E_FAIL);
    // After the hook's log exists: the scenario's log names the post-process extent it ran with.
    setPostProcessShadedExtent_(fullPostProcessRun_ ? 0 : kPostProcessShadedExtent);
    clockOrigin_ = clockMicroseconds_();
    nextFrameStartMicroseconds_ = clockOrigin_;
}

void FlowGame::EnableTraceLogging() {
    hostMemory_->SetLogLevel(LogLevel::Trace);
}

FlowGame::~FlowGame() {
    // A third-party overlay or a second CaptureEngine hook in this process changes the Present path the scenarios
    // check: the numbers are then not about CE. Reported before the hook shuts down, at the scenario's end.
    if (foreignOverlayLoaded_) {
        if (const char* overlay = foreignOverlayLoaded_())
            ADD_FAILURE() << "foreign overlay or CaptureEngine hook " << overlay << " was loaded into this test "
                             "process: the scenario result is not about CE; close it and rerun";
    }
    ReleaseSwapchain();
    EndXeFG();
    EndFidelityFX();
    EndStreamline();
    if (fenceEvent_)
        CloseHandle(fenceEvent_);
    if (window_)
        DestroyWindow(window_);
    // The DLL stays loaded, as an injected hook does until the process exits.
    if (shutdown_)
        shutdown_();
    StopWatchingD3D12DebugMessages();
}

bool FlowGame::Fail(const char* what, HRESULT hr) {
    char text[256];
    std::snprintf(text, sizeof(text), "%s failed (hr=0x%08lX) at frame %d", what, static_cast<unsigned long>(hr),
                  frame_);
    if (error_.empty())
        error_ = text;
    return false;
}

void FlowGame::WaitForGpu() {
    if (!queue_ || !fence_)
        return;
    queue_->Signal(fence_.Get(), ++fenceValue_);
    if (fence_->GetCompletedValue() < fenceValue_) {
        fence_->SetEventOnCompletion(fenceValue_, fenceEvent_);
        WaitForSingleObject(fenceEvent_, INFINITE);
    }
}

bool FlowGame::CreateDeviceAndSwapchain(const GameOptions& options) {
    if (!error_.empty())
        return false;
    width_ = options.width;
    height_ = options.height;
    fsrUi_ = options.fsrUi;
    fsrUiBuffering_ = options.fsrUiBuffering;
    fsrTestSolidUi_ = options.fsrTestSolidUi;
    fsrTestPremultipliedUi_ = options.fsrTestPremultipliedUi;
    fsrTestAnimatedUi_ = options.fsrTestAnimatedUi;
    fsrTestHudWindow_ = options.fsrTestHudWindow;
    SetRuntimeOutputProbing(options.probeRuntimeOutput);
    frameIntervalSpikePeriod_ = options.frameIntervalSpikePeriod;
    frameIntervalSpikeDuration_ = options.frameIntervalSpikeDuration;
    frameIntervalSpikeMicroseconds_ = options.frameIntervalSpikeMicroseconds;
    xefgFromSwapchain_ = options.xefgFromSwapchain;
    createSwapchainThrough_ = options.createSwapchainThrough;
    setOverlayDpiScale_(options.overlayDpiScale);
    setPostProcessShadedExtent_(fullPostProcessRun_ || options.fullPostProcess ? 0 : kPostProcessShadedExtent);
    hostMemory_->BeginWriteOverlayConfig();
    hostMemory_->overlayConfig.scalePercent = options.overlayScalePercent;
    hostMemory_->EndWriteOverlayConfig();
    hostMemory_->graphicsConfig.dlssFGFactor = options.dlssFGFactor;
    hostMemory_->configVersion.fetch_add(1, std::memory_order_acq_rel);
    fsrWrappedGameQueue_ = options.fsrWrappedGameQueue;
    fsrToolRuntimeCopy_ = options.fsrToolRuntimeCopy;
    fsrToolFFXInputs_ = options.fsrToolFFXInputs;
    backBufferFormat_ = options.backBufferFormat;
    colorSpace_ = options.colorSpace;
    WNDCLASSA windowClass{};
    windowClass.lpfnWndProc = GameWindowProc;
    windowClass.hInstance = GetModuleHandleA(nullptr);
    windowClass.lpszClassName = "CEFlowGameWindow";
    RegisterClassA(&windowClass);
    // Visible (CE skips invisible-window swapchains) but off the desktop and never activated: a test must not
    // take the user's focus. CE is told this window is the foreground one.
    window_ = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, windowClass.lpszClassName, "CE flow test", WS_POPUP,
                              -8000, -8000, static_cast<int>(width_), static_cast<int>(height_), nullptr, nullptr,
                              windowClass.hInstance, nullptr);
    if (!window_)
        return Fail("CreateWindowEx", HRESULT_FROM_WIN32(GetLastError()));
    ShowWindow(window_, SW_SHOWNOACTIVATE);
    if (auto setForeground =
            reinterpret_cast<CEFlow_SetForegroundWindow_t>(GetProcAddress(hook_, "CEFlow_SetForegroundWindow")))
        setForeground(window_);

    {
        // Read by the fake sl.interposer's slGetFeatureFunction (fakes/tool/dlssg_api_tool.cpp).
        char path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        std::string tool(path);
        tool = tool.substr(0, tool.find_last_of('\\')) + "\\optiscaler\\dlssg_api_tool.dll";
        SetEnvironmentVariableA("CE_FLOW_DLSSG_API_TOOL",
                                options.dlssgApiTool == DLSSGApiTool::kNone ? nullptr : tool.c_str());
        SetEnvironmentVariableA("CE_FLOW_SL_MARKER_API",
                                options.streamlineMarkerApi == StreamlineMarkerApi::kReflexOnly       ? "reflex-only"
                                : options.streamlineMarkerApi == StreamlineMarkerApi::kReflexForwards ? "reflex-forwards"
                                                                                                      : nullptr);
        SetEnvironmentVariableA("CE_FLOW_SL_RELOAD_DLSSG", options.streamlineReloadsDlssgPlugin ? "1" : nullptr);
        SetEnvironmentVariableA("CE_FLOW_DLSSG_API_TOOL_MODE",
                                options.dlssgApiTool == DLSSGApiTool::kForwards ? "forward" : "answer");
        // Read by the fake FidelityFX runtime at each frame generation enable.
        SetEnvironmentVariableA("CE_FLOW_FFX_PASSTHROUGH_AFTER_ENABLE",
                                std::to_string(options.fsrPassthroughFramesAfterEnable).c_str());
        SetEnvironmentVariableA("CE_FLOW_FFX_PRESENT_CHAIN_OVERLAY_OUTPUTS",
                                std::to_string(options.fsrPresentChainOverlayOutputs).c_str());
        SetEnvironmentVariableA("CE_FLOW_FFX_RELAY_OUTPUT_SUBMISSIONS", options.fsrRelayOutputSubmissions ? "1" : nullptr);
        SetEnvironmentVariableA("CE_FLOW_FFX_SIDE_QUEUE_BATCH", options.fsrSideQueueBatch ? "1" : nullptr);
        SetEnvironmentVariableA("CE_FLOW_FFX_NESTED_PRESENTER", options.fsrNestedPresenter ? "1" : nullptr);
        SetEnvironmentVariableA("CE_FLOW_FFX_DRIVER_BACKEND", options.fsrDriverDelegatedBackend ? "1" : nullptr);
        g_presentChainDepth.store(options.fsrPresentChainDepth, std::memory_order_relaxed);
    }
    if (options.streamline && !BeginStreamline())
        return false;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&nativeFactory_));
    if (FAILED(hr))
        return Fail("CreateDXGIFactory2", hr);
    // A Streamline game takes its factory and its device from the interposer.
    if (streamline_) {
        hr = StreamlineCreateFactory(IID_PPV_ARGS(&streamlineFactory_));
        if (FAILED(hr))
            return Fail("Streamline CreateDXGIFactory1", hr);
    }
    // The debug layer validates every call the game, CE and the fake runtimes make (ExpectNoDebugLayerErrors);
    // it wraps the device's queues in objects of its own, which CE must never hand to the ExecuteCommandLists
    // it resolved from D3D12Core. DRED names the operation a removed device failed on (CE dumps it into
    // hook_debug.log).
    if (!EnableD3D12DebugLayer())
        return false;
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    }
    ComPtr<IDXGIAdapter> warp;
    hr = nativeFactory_->EnumWarpAdapter(IID_PPV_ARGS(&warp));
    if (FAILED(hr))
        return Fail("EnumWarpAdapter", hr);
    hr = streamline_ ? StreamlineCreateDevice(warp.Get(), IID_PPV_ARGS(&device_))
                     : D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
    if (FAILED(hr))
        return Fail("D3D12CreateDevice", hr);
    if (!WatchD3D12DebugMessages())
        return false;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    hr = device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_));
    if (FAILED(hr))
        return Fail("CreateCommandQueue", hr);
    // Debug-layer messages name queues: a wrong-queue error then says whose queue it was.
    queue_->SetName(L"FlowGame_GameQueue");
    if (!LoadPresentChainOverlays(options.presentChainOverlays))
        return false;
    if (options.presentChainHooksFactoryCreate && !InstallPresentChainFactoryCreateHook())
        return false;
    depth_ = CreateFlowTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32_FLOAT);
    motionVectors_ = CreateFlowTexture(device_.Get(), width_, height_, DXGI_FORMAT_R16G16_FLOAT);
    if (streamline_ && !BindStreamlineDevice())
        return false;

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = kBufferCount;
    hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap_));
    if (FAILED(hr))
        return Fail("CreateDescriptorHeap", hr);
    rtvStride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_));
    if (FAILED(hr))
        return Fail("CreateCommandAllocator", hr);
    hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_));
    if (FAILED(hr))
        return Fail("CreateCommandList", hr);
    list_->Close();
    hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr))
        return Fail("CreateFence", hr);
    fenceEvent_ = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    return CreateSwapchain(options.swapchain);
}

bool FlowGame::CreateSwapchain(SwapchainKind kind) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.Format = backBufferFormat_;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBufferCount;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> swapchain1;
    HRESULT hr = E_FAIL;
    if (kind == SwapchainKind::kFidelityFX) {
        if (!CreateFidelityFXSwapchain(desc, &swapchain1))
            return false;
        hr = S_OK;
    } else if (kind == SwapchainKind::kXeFG) {
        if (!CreateXeFGSwapchain(desc, &swapchain1))
            return false;
        hr = S_OK;
    } else if (kind == SwapchainKind::kStreamline) {
        // Loaded on demand, as the switch test app does on its first DLSS request: bound to the existing device.
        if (!streamline_ && (!BeginStreamline() || !BindStreamlineDevice()))
            return false;
        if (!streamlineFactory_) {
            hr = StreamlineCreateFactory(IID_PPV_ARGS(&streamlineFactory_));
            if (FAILED(hr))
                return Fail("Streamline CreateDXGIFactory1", hr);
        }
        // With DLSS-G unloaded the interposer passes the create on: no plugin counts that chain's presents.
        const auto dlssgEnabled = reinterpret_cast<bool (*)()>(
            GetProcAddress(GetModuleHandleW(L"sl.interposer.dll"), "flowInterposerDLSSGEnabled"));
        streamlinePassthrough_ = dlssgEnabled && !dlssgEnabled();
        hr = streamlineFactory_->CreateSwapChainForHwnd(queue_.Get(), window_, &desc, nullptr, nullptr, &swapchain1);
    } else {
        hr = createSwapchainThrough_
                 ? createSwapchainThrough_(nativeFactory_.Get(), queue_.Get(), window_, &desc, &swapchain1)
                 : nativeFactory_->CreateSwapChainForHwnd(queue_.Get(), window_, &desc, nullptr, nullptr, &swapchain1);
        if (SUCCEEDED(hr) && !WrapGameSwapchain(swapchain1))
            return false;
    }
    if (FAILED(hr))
        return Fail("CreateSwapChainForHwnd", hr);
    hr = swapchain1.As(&swapchain_);
    if (FAILED(hr))
        return Fail("QueryInterface(IDXGISwapChain3)", hr);
    if (colorSpace_ != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) {
        hr = swapchain_->SetColorSpace1(colorSpace_);
        if (FAILED(hr))
            return Fail("SetColorSpace1", hr);
    }
    kind_ = kind;
    return CreateBackBufferViews();
}

bool FlowGame::CreateBackBufferViews() {
    for (UINT i = 0; i < kBufferCount; ++i) {
        const HRESULT hr = swapchain_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i]));
        if (FAILED(hr))
            return Fail("GetBuffer", hr);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(i) * rtvStride_;
        device_->CreateRenderTargetView(backBuffers_[i].Get(), nullptr, rtv);
    }
    return true;
}

bool FlowGame::ResizeSwapchain(UINT width, UINT height) {
    if (!error_.empty() || !swapchain_)
        return false;
    WaitForGpu();
    for (auto& buffer : backBuffers_)
        buffer.Reset();
    const HRESULT hr = swapchain_->ResizeBuffers(kBufferCount, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr))
        return Fail("ResizeBuffers", hr);
    width_ = width;
    height_ = height;
    return CreateBackBufferViews();
}

void FlowGame::ReleaseSwapchain() {
    WaitForGpu();
    for (auto& buffer : backBuffers_)
        buffer.Reset();
    swapchain_.Reset();
    if (kind_ == SwapchainKind::kFidelityFX)
        DestroyFidelityFXContexts();
    if (kind_ == SwapchainKind::kXeFG)
        DestroyXeFGContext();
}

bool FlowGame::UseSwapchain(SwapchainKind kind) {
    if (!error_.empty())
        return false;
    ReleaseSwapchain();
    return CreateSwapchain(kind);
}

bool FlowGame::ReturnToNativeSwapchainOnNewQueue() {
    if (!error_.empty())
        return false;
    ReleaseSwapchain();
    D3D12_COMMAND_QUEUE_DESC desc{};
    const HRESULT hr = device_->CreateCommandQueue(&desc, IID_PPV_ARGS(queue_.ReleaseAndGetAddressOf()));
    if (FAILED(hr))
        return Fail("CreateCommandQueue for native return", hr);
    queue_->SetName(L"FlowGame_NativeReturnQueue");
    if (!RefreshPresentChainQueue())
        return false;
    return CreateSwapchain(SwapchainKind::kNative);
}

bool FlowGame::ReplaceStreamlineSwapchainOnNewQueue() {
    if (!error_.empty())
        return false;
    ReleaseSwapchain();
    D3D12_COMMAND_QUEUE_DESC desc{};
    const HRESULT hr = device_->CreateCommandQueue(&desc, IID_PPV_ARGS(queue_.ReleaseAndGetAddressOf()));
    if (FAILED(hr))
        return Fail("CreateCommandQueue for Streamline replacement", hr);
    queue_->SetName(L"FlowGame_StreamlineReplacementQueue");
    if (!RefreshPresentChainQueue())
        return false;
    return CreateSwapchain(SwapchainKind::kStreamline);
}

bool FlowGame::SetBackBufferFormat(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (!error_.empty() || !swapchain_ || kind_ != SwapchainKind::kNative)
        return false;
    WaitForGpu();
    for (auto& buffer : backBuffers_)
        buffer.Reset();
    HRESULT hr = swapchain_->ResizeBuffers(kBufferCount, width_, height_, format, 0);
    if (FAILED(hr))
        return Fail("ResizeBuffers", hr);
    hr = swapchain_->SetColorSpace1(colorSpace);
    if (FAILED(hr))
        return Fail("SetColorSpace1", hr);
    colorSpace_ = colorSpace;
    backBufferFormat_ = format;
    for (UINT i = 0; i < kBufferCount; ++i) {
        hr = swapchain_->GetBuffer(i, IID_PPV_ARGS(&backBuffers_[i]));
        if (FAILED(hr))
            return Fail("GetBuffer", hr);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(i) * rtvStride_;
        device_->CreateRenderTargetView(backBuffers_[i].Get(), nullptr, rtv);
    }
    return true;
}

bool FlowGame::RenderFrame(PresentMethod method) {
    if (!error_.empty() || !swapchain_)
        return false;
    // Each frame starts one interval after the previous (a configured spike interval gives the graph a landmark); a
    // presenter's generated frames took part of the last one.
    int64_t interval = kFrameIntervalMicroseconds;
    if (frameIntervalSpikePeriod_ > 0 &&
        static_cast<uint32_t>(frame_) % frameIntervalSpikePeriod_ < frameIntervalSpikeDuration_) {
        interval = frameIntervalSpikeMicroseconds_;
    }
    nextFrameStartMicroseconds_ += interval;
    const int64_t now = clockMicroseconds_();
    if (nextFrameStartMicroseconds_ > now)
        advanceClock_(nextFrameStartMicroseconds_ - now);
    NoteD3D12DebugFrame();
    PumpWindowMessages();
    const UINT index = swapchain_->GetCurrentBackBufferIndex();
    HRESULT hr = allocator_->Reset();
    if (FAILED(hr))
        return Fail("CommandAllocator::Reset", hr);
    hr = list_->Reset(allocator_.Get(), nullptr);
    if (FAILED(hr))
        return Fail("CommandList::Reset", hr);
    ID3D12Resource* backBuffer = backBuffers_[index].Get();
    Transition(list_.Get(), backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index) * rtvStride_;
    const float shade = static_cast<float>(frame_ % 64) / 64.0f;
    const float color[4] = {0.1f, shade, 0.3f, 1.0f};
    list_->ClearRenderTargetView(rtv, color, 0, nullptr);
    Transition(list_.Get(), backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (kind_ == SwapchainKind::kStreamline)
        SubmitStreamlineFrame(index);
    else if (kind_ == SwapchainKind::kFidelityFX)
        SubmitFidelityFXFrame();
    else if (kind_ == SwapchainKind::kXeFG)
        SubmitXeFGFrame();
    hr = list_->Close();
    if (FAILED(hr))
        return Fail("CommandList::Close", hr);
    ID3D12CommandList* lists[] = {list_.Get()};
    ID3D12CommandQueue* const submitTo = submitQueue_ ? submitQueue_.Get() : queue_.Get();
    if (submitForwarder_)
        submitForwarder_(submitTo, 1, lists);
    else
        submitTo->ExecuteCommandLists(1, lists);
    if (kind_ == SwapchainKind::kStreamline)
        MarkStreamlinePresent(true);
    DXGI_PRESENT_PARAMETERS parameters{};
    hr = method == PresentMethod::kPresent1 ? swapchain_->Present1(0, 0, &parameters) : swapchain_->Present(0, 0);
    if (kind_ == SwapchainKind::kNative || (kind_ == SwapchainKind::kStreamline && streamlinePassthrough_))
        CEFlowGame_CountPhysicalPresent();
    presentedSdr_ = presentedSdr_ || colorSpace_ == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (kind_ == SwapchainKind::kStreamline)
        MarkStreamlinePresent(false);
    if (FAILED(hr))
        return Fail("Present", hr);
    WaitForGpu();
    PollStreamlineState();
    ++frame_;
    if (frame_ % kFramesPerHookThreadPass == 0)
        pumpHookThread_();
    return true;
}

bool FlowGame::RenderFrames(int count, PresentMethod method) {
    for (int i = 0; i < count; ++i) {
        if (!RenderFrame(method))
            return false;
    }
    return true;
}

FlowGame::DescFreeProbeResult FlowGame::ProbeOverlayBackendFormats(const std::vector<DXGI_FORMAT>& formats) {
    DescFreeProbeResult result;
    if (!error_.empty() || !device_ || !queue_ || formats.empty())
        return result;
    std::vector<int> raw(formats.begin(), formats.end());
    result.firstPixels.assign(formats.size(), 0);
    result.ok = probeDescFreeTargetFormats_(device_.Get(), queue_.Get(), raw.data(),
                                            static_cast<uint32_t>(raw.size()), result.firstPixels.data(),
                                            &result.pipelineFormats);
    return result;
}

CEFlowOverlayCoverage FlowGame::Coverage() const {
    CEFlowOverlayCoverage coverage;
    if (getOverlayCoverage_)
        getOverlayCoverage_(&coverage);
    return coverage;
}

CEFlowPostProcess FlowGame::PostProcess() const {
    CEFlowPostProcess postProcess;
    if (getPostProcess_)
        getPostProcess_(&postProcess);
    return postProcess;
}

uint64_t FlowGame::DrainPresentStageCalls() const {
    const auto drain =
        reinterpret_cast<CEFlow_DrainPresentStageCalls_t>(GetProcAddress(hook_, "CEFlow_DrainPresentStageCalls"));
    return drain ? drain() : 0;
}

void FlowGame::StartPerfCsv(const std::string& path) const {
    if (const auto start = reinterpret_cast<CEFlow_StartPerfCsv_t>(GetProcAddress(hook_, "CEFlow_StartPerfCsv"))) {
        start(path.c_str());
    }
}

void FlowGame::StopPerfCsv() const {
    if (const auto stop = reinterpret_cast<CEFlow_StopPerfCsv_t>(GetProcAddress(hook_, "CEFlow_StopPerfCsv"))) {
        stop();
    }
}

uint64_t FlowGame::PhysicalPresents() const {
    return g_physicalPresents.load(std::memory_order_relaxed);
}

CEFlowPublishedFG FlowGame::PublishedFG() const {
    CEFlowPublishedFG published;
    if (getPublishedFG_)
        getPublishedFG_(&published);
    return published;
}

void FlowGame::ResetQueueBindings() {
    if (resetQueueBindings_)
        resetQueueBindings_();
}
void FlowGame::ResetDeviceTrace() {
    if (resetDeviceTrace_)
        resetDeviceTrace_();
}
void FlowGame::TrackQueue(ID3D12CommandQueue* queue) {
    if (trackQueue_)
        trackQueue_(queue);
}
void* FlowGame::QueueOriginal(ID3D12CommandQueue* queue) const {
    return queueOriginal_ ? queueOriginal_(queue) : nullptr;
}
void FlowGame::ForwardQueue(ID3D12CommandQueue* queue) {
    if (forwardQueue_)
        forwardQueue_(queue);
}

NGXPublication FlowGame::PublishedNGX() const {
    if (!hostMemory_)
        return {};
    const auto fg = hostMemory_->dlssState.ReadFGStateForProcess(GetCurrentProcessId(), 0);
    return {hostMemory_->dlssState.srActive.load(std::memory_order_acquire),
            hostMemory_->dlssState.rrActive.load(std::memory_order_acquire), fg.active, fg.multiplier};
}

void FlowGame::TrackSignalQueue(ID3D12CommandQueue* queue) {
    if (trackSignalQueue_)
        trackSignalQueue_(queue);
}
void* FlowGame::SignalOriginal(ID3D12CommandQueue* queue) const {
    return signalOriginal_ ? signalOriginal_(queue) : nullptr;
}
HRESULT FlowGame::ForwardSignal(ID3D12CommandQueue* queue, UINT64 value) {
    return forwardSignal_ ? forwardSignal_(queue, value) : E_FAIL;
}
bool FlowGame::RemoveSignalQueue(ID3D12CommandQueue* queue) {
    return removeSignalQueue_ && removeSignalQueue_(queue);
}
void FlowGame::RepairPresentHooks() {
    if (repairPresentHooks_)
        repairPresentHooks_();
}
void FlowGame::ReleasePresentVTableHooks() {
    if (releasePresentVTableHooks_)
        releasePresentVTableHooks_();
}
bool FlowGame::InstallPresentVTableHooks(IDXGISwapChain* swapchain) {
    return installPresentVTableHooks_ && installPresentVTableHooks_(swapchain);
}
ComPtr<IDXGISwapChain> FlowGame::RetainUnderlyingGameSwapchain() const {
    ComPtr<IDXGISwapChain> real;
    if (retainRealSwapchain_)
        real.Attach(retainRealSwapchain_(swapchain_.Get()));
    return real;
}

void FlowGame::ServiceHookThread() {
    if (pumpHookThread_)
        pumpHookThread_();
}

CEFlowPostSLLifecycle FlowGame::PostSLLifecycle() const {
    CEFlowPostSLLifecycle result;
    if (getPostSLLifecycle_)
        getPostSLLifecycle_(&result);
    return result;
}
bool FlowGame::TryConfirmPostSLEpoch(uint32_t epoch) {
    return tryConfirmPostSLEpoch_ && tryConfirmPostSLEpoch_(epoch);
}

bool FlowGame::PublishDisplayTransition() {
    if (!hostMemory_ || !clockMicroseconds_)
        return false;
    // The sensor service's side of the display stream: one transition reaching the screen now, stamped on the clock
    // the hook reads (the virtual one).
    const int64_t nowUs = clockMicroseconds_();
    hostMemory_->displayTiming.Publish(nowUs, nowUs);
    return true;
}

}  // namespace ce::flow

#include "overlay_adapter_internal.h"

// Global adapter instance
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - static object default construction is non-allocating (members are trivial or empty)
OverlayAdapter g_OverlayAdapter;

void OverlayAdapter::RememberDpiReferenceHwnd(void* hwnd) {
    HWND h = reinterpret_cast<HWND>(hwnd);
    if (IsWindow(h)) {
        overlay_adapter_g_SharedOverlayDpiHwnd.store(h, std::memory_order_release);
    }
}

#ifdef CE_FLOW_TEST
namespace {
// The FG flow harness pins the overlay's display scale (0 = the monitor's): the panel's size, and with it the frame a
// scenario needs to hold the panel without reflowing it, then no longer depends on the PC that runs the tests.
std::atomic<float> g_FlowOverlayDpiScale{0.0f};
}  // namespace

extern "C" __declspec(dllexport) void CEFlow_SetOverlayDpiScale(float scale) {
    g_FlowOverlayDpiScale.store(scale, std::memory_order_release);
}
#endif

static float GetWindowsDpiScale(HWND targetHwnd) {
#ifdef CE_FLOW_TEST
    if (const float pinned = g_FlowOverlayDpiScale.load(std::memory_order_acquire); pinned > 0.0f) {
        HookLogImportant("[Overlay] DPI scale pinned by the flow harness: hwnd=%p scale=%.2f", targetHwnd, pinned);
        return pinned;
    }
#endif
    // The overlay draws in the swapchain's physical pixels. The nearest monitor's
    // effective DPI is therefore the display truth; a game window can report a
    // DPI-virtualized value (commonly 96) when the game is not per-monitor aware.
    HWND hwnd = ResolveOverlayReferenceHwnd(targetHwnd);

    ScopedThreadDpiAwareness dpiAwarenessScope;

    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    UINT monitorDpiX = 0;
    UINT monitorDpiY = 0;
    if (monitor) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (!shcore) {
            shcore = ce::security::LoadSystemLibrary(L"shcore.dll");
        }
        const auto getDpiForMonitor =
            shcore ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
        if (getDpiForMonitor &&
            SUCCEEDED(getDpiForMonitor(monitor, 0 /* MDT_EFFECTIVE_DPI */, &monitorDpiX, &monitorDpiY)) &&
            monitorDpiX > 0) {
            HookLogImportant("[Overlay] Windows effective DPI: hwnd=%p monitor=%p dpi=%u scale=%.2f", hwnd,
                             static_cast<void*>(monitor), static_cast<unsigned>(monitorDpiX),
                             static_cast<float>(ce::pseudo_overlay::ResolveOverlayDpi(monitorDpiX, 96u)) / 96.0f);
            return static_cast<float>(monitorDpiX) / 96.0f;
        }
    }

    // Keep older systems on the legacy system-DPI source when Shcore is unavailable.
    HDC hdc = GetDC(hwnd);
    if (hdc) {
        int dpiX = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(hwnd, hdc);
        if (dpiX > 0) {
            HookLogImportant("[Overlay] Windows legacy system DPI: hwnd=%p dpi=%d scale=%.2f", hwnd, dpiX,
                             static_cast<float>(ce::pseudo_overlay::ResolveOverlayDpi(
                                 0u, static_cast<uint32_t>(dpiX))) /
                                 96.0f);
            // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
            return dpiX / 96.0f;
        }
    }

    // Default to 1.0 if detection fails
    return 1.0f;
}

OverlayAdapter::OverlayAdapter() noexcept {
    memset(graphicsAPI, 0, sizeof(graphicsAPI));
}

OverlayAdapter::~OverlayAdapter() {
    // During process termination, skip all GPU resource cleanup to avoid
    // driver access violations (D3D12/NVIDIA may be partially torn down).
#ifndef VK_LAYER_CE_OVERLAY
    if (IsProcessTerminating())
        return;
#endif
    std::lock_guard<std::mutex> lock(stateMutex);
    if (skipDeviceRelease) {
        DestroyResourcesLocked(false);
        ResetStateLocked();
        return;
    }
    DestroyResourcesLocked(true);
    ResetStateLocked();
}

void OverlayAdapter::SetGraphicsAPI(const char* api, const char* evidenceSource) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!api)
        api = "";
    if (!ce::graphics_api_identity::LabelsDiffer(graphicsAPI, api))
        return;

    char previousAPI[sizeof(graphicsAPI)] = {};
    strncpy(previousAPI, graphicsAPI, sizeof(previousAPI) - 1);
    strncpy(graphicsAPI, api, sizeof(graphicsAPI) - 1);
    graphicsAPI[sizeof(graphicsAPI) - 1] = '\0';
    layoutDirty = true;
    hasCachedFrame = false;
    HookLogImportant("[GraphicsAPI] label transition '%s' -> '%s' evidence=%s", previousAPI[0] ? previousAPI : "unset",
                     graphicsAPI[0] ? graphicsAPI : "unset", evidenceSource ? evidenceSource : "unspecified");
}

void OverlayAdapter::SetLatencyDevice(void* device) {
    std::lock_guard<std::mutex> lock(stateMutex);
    BindLatencyDeviceLocked(device);
}

void OverlayAdapter::BindLatencyDeviceLocked(void* device) {
    if (latencyDevice == device)
        return;
    latencyDevice = device;
    cachedSystemLatency = {};
    lastNativeLatencyQueryTime = 0;
    if (metrics)
        metrics->ResetSystemLatency();
}

void OverlayAdapter::InvalidateCachedFrame() {
    std::lock_guard<std::mutex> lock(stateMutex);
    hasCachedFrame = false;
    layoutDirty = true;
}

bool OverlayAdapter::InitializeBackendLocked(CustomOverlay::RendererBackend* newBackend, OverlayBackendType type,
                                             const char* backendName, float dpiScale) {
    if (!newBackend) {
        return false;
    }

    if (initialized.load(std::memory_order_acquire)) {
        delete newBackend;
        return true;
    }

    // Resolve the initial font and overlay scale from shared memory; later changes reload live in RenderOverlay.
    // Most routes initialize before they call SetIPCClient, so the process' own client stands in for a missing one.
    CustomOverlay::FontRequest font;
    OverlayConfig fontConfig{};
    if (IPCClient* configSource = ipc ? ipc : g_IPC; configSource && configSource->GetSharedMem()) {
        fontConfig = configSource->GetSharedMem()->ReadOverlayConfig();
        font = ce::overlay_panel::FontFrom(fontConfig);
    }

    const float effectiveScale = dpiScale * ce::overlay_font::ScaleMultiplier(fontConfig.scalePercent);
    auto newRenderer = std::make_unique<CustomOverlay::Renderer>();
    if (!newRenderer->Initialize(newBackend, effectiveScale, font)) {
        HookLogImportant("[Overlay] Init%s: Renderer::Initialize FAILED (dpiScale=%.2f, scale=%d%%)", backendName,
                         dpiScale, ce::overlay_font::ClampScalePercent(fontConfig.scalePercent));
        delete newBackend;
        return false;
    }

    renderer = newRenderer.release();
    backend = newBackend;
    backendType = type;
    windowDpiScale = dpiScale;
    textureDX12Backend = type == OverlayBackendType::DX12 ? newBackend->AsTextureDX12Backend() : nullptr;
    if (type == OverlayBackendType::DX12)
        HookLogImportant("[Overlay] DX12 renderer binding: backend=%p textureBackend=%p", backend, textureDX12Backend);
    initialized.store(true, std::memory_order_release);
    HookLogImportant("[Overlay] %s backend initialized successfully (dpiScale=%.2f, scale=%d%%)", backendName,
                     dpiScale, ce::overlay_font::ClampScalePercent(fontConfig.scalePercent));
    return true;
}

void OverlayAdapter::ApplyShutdownModeLocked(bool skipRelease) {
    skipDeviceRelease = skipRelease;
    if (renderer) {
        renderer->SetSkipDeviceRelease(skipRelease);
    }
    // Virtual, not a cast on backendType: a custom renderer bound as DX11 got DX11Backend's
    // flag written into whatever followed it.
    if (backend)
        backend->SetSkipRelease(skipRelease);
}

void OverlayAdapter::DestroyResourcesLocked(bool shutdownRenderer) {
    ApplyShutdownModeLocked(skipDeviceRelease);

#ifndef VK_LAYER_CE_OVERLAY
    auto* retiringDX12 = !IsProcessTerminating() ? textureDX12Backend : nullptr;
    if (retiringDX12 && !retiringDX12->HasInlineUploadsInFlight())
        retiringDX12 = nullptr;
    if (retiringDX12 && renderer)
        renderer->SetSkipDeviceRelease(true);
#endif
    if (renderer) {
        if (shutdownRenderer) {
            renderer->Shutdown();
        }
        delete renderer;
        renderer = nullptr;
    }

    if (backend) {
#ifndef VK_LAYER_CE_OVERLAY
        if (retiringDX12)
            CustomOverlay::RetireDX12Backend(retiringDX12);
        else
#endif
        delete backend;
        backend = nullptr;
        textureDX12Backend = nullptr;
    }
}

void OverlayAdapter::ResetStateLocked() {
    backendType = OverlayBackendType::None;
    initialized.store(false, std::memory_order_release);
    hasCachedFrame = false;
    hasRenderedConfig = false;
    lastViewportWidth = 0;
    lastViewportHeight = 0;
    lastUpdateTime = 0;
    hasLastFrameLayout = false;
    lastFrameLayout = {};
    lastEncoderOverloadTick = 0;
    lastRecordingWarningKind = ce::capture_policy::kOverlayWarningNone;
    layoutDirty = true;
    panelSensorColumns = 0;
    panelRowMask = 0;
    panelHardware = {};
    hdrPaperWhiteMonitor = nullptr;
    resolvedHdrPaperWhiteNits = 203.0f;
    windowDpiScale = 1.0f;
    graphHistoryIdentity = UINT64_MAX;
    graphTimingState = PerformanceMetrics::FrameTimingState::Presentation;
    graphTail = {};
    graphLabels = {};
    lastMaxFrameTimeUpdateTime = 0;
    cachedMaxFrameTime = 0.0f;
    cachedAvgFrameTimeForColor = 0.0f;
    lastObservedFrameTimeSource = FrameTimeSource::Presentation;
    lastObservedFrameTimingState = PerformanceMetrics::FrameTimingState::Presentation;
    lastFrameTimeSourceLogTime = 0;
    hasObservedFrameTimeSource = false;
    suppressedFrameTimeSourceChanges = 0;
    lastPacingHealthLogTime = 0;
    targetPublisher = {};
    latencyDevice = nullptr;
    cachedSystemLatency = {};
    lastSystemLatencySourceLogTime = 0;
    lastNativeLatencyQueryTime = 0;
    hasObservedSystemLatencySource = false;
    lastLoggedSystemLatencyBand = 0;
    systemLatencyBandChangesSuppressed = 0;
    memset(&lastRenderedConfig, 0, sizeof(lastRenderedConfig));
}

bool OverlayAdapter::InitDX9(void* device) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device) {
        HookLogImportant("[Overlay] InitDX9 failed: null device pointer");
        return false;
    }

    HookLogImportant("[Overlay] Initializing DX9 backend (device=%p)", device);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(new CustomOverlay::DX9Backend((IDirect3DDevice9*)device),
                                                 OverlayBackendType::DX9, "DX9", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
#endif
    return true;
}

bool OverlayAdapter::InitDX8(void* device) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device) {
        HookLogImportant("[Overlay] InitDX8 failed: null device pointer");
        return false;
    }

    HookLogImportant("[Overlay] Initializing DX8 backend (device=%p)", device);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(new CustomOverlay::DX8Backend((IDirect3DDevice8*)device),
                                                 OverlayBackendType::DX8, "DX8", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
#endif
    return true;
}

bool OverlayAdapter::InitDX10(void* device) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device) {
        HookLogImportant("[Overlay] InitDX10 failed: null device pointer");
        return false;
    }

    HookLogImportant("[Overlay] Initializing DX10 backend (device=%p)", device);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(new CustomOverlay::DX10Backend((ID3D10Device*)device),
                                                 OverlayBackendType::DX10, "DX10", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
#endif
    return true;
}

bool OverlayAdapter::InitDX11(void* device, void* context) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device || !context) {
        HookLogImportant("[Overlay] InitDX11 failed: null device=%p context=%p", device, context);
        return false;
    }

    HookLogImportant("[Overlay] Initializing DX11 backend (device=%p, context=%p)", device, context);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(
        new CustomOverlay::DX11Backend((ID3D11Device*)device, (ID3D11DeviceContext*)context),
        OverlayBackendType::DX11, "DX11", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
#endif
    return true;
}

bool OverlayAdapter::InitDX12(void* device, void* queue, int rtvFormat) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device || !queue) {
        HookLogImportant("[Overlay] InitDX12 failed: null device=%p queue=%p", device, queue);
        return false;
    }

    HookLogImportant("[Overlay] Initializing DX12 backend (device=%p, queue=%p, fmt=%d)", device, queue, rtvFormat);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(
        new CustomOverlay::DX12Backend((ID3D12Device*)device, (ID3D12CommandQueue*)queue, (DXGI_FORMAT)rtvFormat),
        OverlayBackendType::DX12, "DX12", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
#endif
    return true;
}

bool OverlayAdapter::InitCpuRaster() {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    return InitializeBackendLocked(new CustomOverlay::CpuRasterBackend(), OverlayBackendType::CpuRaster, "CpuRaster",
                                   dpiScale);
}

bool OverlayAdapter::InitOpenGL() {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;

    HookLogImportant("[Overlay] Initializing OpenGL backend");
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    return InitializeBackendLocked(new CustomOverlay::OpenGLBackend(), OverlayBackendType::OpenGL, "OpenGL", dpiScale);
#endif
    return true;
}

bool OverlayAdapter::InitVulkan(void* device, void* physDevice, void* queue, uint32_t queueFamily, void* deviceDispatch,
                                void* instanceDispatch) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!device) {
        HookLogImportant("[Overlay] InitVulkan failed: null device pointer");
        return false;
    }

    HookLogImportant("[Overlay] Initializing Vulkan backend (device=%p, queue=%p, family=%u)", device, queue,
                     queueFamily);

    auto* vkBackend =
        new CustomOverlay::VulkanBackend((VkDevice)device, (VkPhysicalDevice)physDevice, (VkQueue)queue, queueFamily);

    // Set dispatch tables before initialization
    if (deviceDispatch && instanceDispatch) {
        vkBackend->SetDispatchTable(deviceDispatch, instanceDispatch);
    }

    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    const bool success = InitializeBackendLocked(vkBackend, OverlayBackendType::Vulkan, "Vulkan", dpiScale);
    if (success)
        BindLatencyDeviceLocked(device);
    return success;
}

bool OverlayAdapter::InitCustom(CustomOverlay::RendererBackend* customBackend, OverlayBackendType type) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (initialized.load(std::memory_order_acquire))
        return true;
    if (!customBackend) {
        HookLogImportant("[Overlay] InitCustom failed: null backend");
        return false;
    }

    HookLogImportant("[Overlay] Initializing custom backend (type=%d, ptr=%p)", (int)type, customBackend);
    float dpiScale = GetWindowsDpiScale(reinterpret_cast<HWND>(hwnd));
    return InitializeBackendLocked(customBackend, type, "Custom", dpiScale);
}

void OverlayAdapter::SetShutdownMode(bool skipRelease) {
    std::lock_guard<std::mutex> lock(stateMutex);
    ApplyShutdownModeLocked(skipRelease);
}

void OverlayAdapter::Shutdown() {
    std::lock_guard<std::mutex> lock(stateMutex);
    DestroyResourcesLocked(true);
    ResetStateLocked();
}

void OverlayAdapter::SetDX12RenderTarget(void* cmdList, void* rtvHandle) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend) {
        D3D12_CPU_DESCRIPTOR_HANDLE rtv;
        rtv.ptr = (SIZE_T)rtvHandle;
        textureDX12Backend->SetRenderTarget((ID3D12GraphicsCommandList*)cmdList, rtv);
    }
#endif
}

void OverlayAdapter::SetDX11RenderTarget(void* renderTargetView) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (backend && backendType == OverlayBackendType::DX11)
        backend->SetExternalRenderTarget(renderTargetView);
}

void OverlayAdapter::SetDX12UploadSlotFence(void* fence, uint64_t guardValue) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend) {
        textureDX12Backend->SetUploadSlotFence(static_cast<ID3D12Fence*>(fence), guardValue);
    }
#endif
}

void OverlayAdapter::SetDX12NextUploadSlot(int slot) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (backendType == OverlayBackendType::DX12 && backend) {
        backend->SetNextUploadSlot(slot);
    }
#endif
}

void OverlayAdapter::SetMirrorRenderTargets(const CustomOverlay::MirrorTargets& targets) {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (backend) {
        backend->SetMirrorRenderTargets(targets);
    }
}

bool OverlayAdapter::PrimeDX12Resources(void* cmdList) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend) {
        return textureDX12Backend->PrimeResources(static_cast<ID3D12GraphicsCommandList*>(cmdList));
    }
#endif
    return false;
}

CustomOverlay::DX12DrawRecord OverlayAdapter::LastDX12Draw() const {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend)
        return textureDX12Backend->LastDraw();
#endif
    return {};
}

void OverlayAdapter::AbandonDX12Draw([[maybe_unused]] const CustomOverlay::DX12DrawRecord& draw) {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend)
        textureDX12Backend->AbandonDraw(draw);
#endif
}

bool OverlayAdapter::HasPendingDX12Resources() const {
#ifndef VK_LAYER_CE_OVERLAY
    std::lock_guard<std::mutex> lock(stateMutex);
    if (textureDX12Backend) {
        return textureDX12Backend->HasPendingResources();
    }
#endif
    return false;
}

bool OverlayAdapter::GetLastRenderedBounds(int viewportWidth, int viewportHeight, RECT& outBounds) const {
    outBounds = RECT{};
    if (viewportWidth <= 0 || viewportHeight <= 0)
        return false;

    std::lock_guard<std::mutex> lock(stateMutex);
    return GetLastRenderedBoundsLocked(viewportWidth, viewportHeight, outBounds);
}

bool OverlayAdapter::GetLastRenderedBoundsLocked(int viewportWidth, int viewportHeight, RECT& outBounds) const {
    if (!renderer)
        return false;

    // The cached-frame path re-renders the same vertex buffer, so the geometry
    // the backend last drew is always the one described here.
    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
    if (!renderer->GetDrawBounds(minX, minY, maxX, maxY))
        return false;

    // One pixel of slack on each edge covers the anti-aliased fringe the graph
    // polyline writes just outside its own vertex positions.
    RECT bounds{};
    bounds.left = static_cast<LONG>(std::floor(minX)) - 1;
    bounds.top = static_cast<LONG>(std::floor(minY)) - 1;
    bounds.right = static_cast<LONG>(std::ceil(maxX)) + 1;
    bounds.bottom = static_cast<LONG>(std::ceil(maxY)) + 1;

    bounds.left = std::max<LONG>(bounds.left, 0);
    bounds.top = std::max<LONG>(bounds.top, 0);
    bounds.right = std::min<LONG>(bounds.right, viewportWidth);
    bounds.bottom = std::min<LONG>(bounds.bottom, viewportHeight);
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top)
        return false;

    outBounds = bounds;
    return true;
}

bool OverlayAdapter::InitializeAuxiliaryBackend(CustomOverlay::RendererBackend& auxiliary) const {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!renderer)
        return false;
    CustomOverlay::FontAtlas* font = renderer->GetFont();
    if (!font || !auxiliary.Initialize(font->GetTextureWidth(), font->GetTextureHeight(), font->GetTextureData()))
        return false;
    auxiliary.SetFontAtlasGeneration(renderer->GetFontAtlasGeneration());
    return true;
}

bool OverlayAdapter::RenderWithAuxiliaryBackend(CustomOverlay::RendererBackend& auxiliary, int viewportWidth,
                                                 int viewportHeight, RECT* renderedBounds) const {
    if (renderedBounds)
        *renderedBounds = RECT{};
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!renderer || renderer->GetVertices().empty() || renderer->GetIndices().empty() ||
        renderer->GetCommands().empty()) {
        return false;
    }
    const uint64_t generation = renderer->GetFontAtlasGeneration();
    if (auxiliary.GetFontAtlasGeneration() != generation) {
        if (CustomOverlay::FontAtlas* font = renderer->GetFont();
            font && auxiliary.UpdateFontTexture(font->GetTextureWidth(), font->GetTextureHeight(),
                                                font->GetTextureData())) {
            auxiliary.SetFontAtlasGeneration(generation);
        }
    }
    auxiliary.OnDrawDataChanged();
    auxiliary.Render(renderer->GetVertices(), renderer->GetIndices(), renderer->GetCommands(), viewportWidth,
                      viewportHeight);
    return !renderedBounds || GetLastRenderedBoundsLocked(viewportWidth, viewportHeight, *renderedBounds);
}

bool OverlayAdapter::RenderRasterCache(ce::overlay_cpu_raster::CommandCache& cache,
                                       const ce::overlay_cpu_raster::Target& target,
                                       ce::overlay_cpu_raster::RasterStats& stats,
                                       ce::overlay_cpu_raster::PixelRect& changedBounds) const {
    std::lock_guard<std::mutex> lock(stateMutex);
    if (!renderer)
        return false;

    CustomOverlay::FontAtlas* font = renderer->GetFont();
    ce::overlay_cpu_raster::FontAtlasView atlas;
    if (font) {
        atlas.pixels = font->GetTextureData();
        atlas.width = font->GetTextureWidth();
        atlas.height = font->GetTextureHeight();
    }
    return ce::overlay_cpu_raster::UpdateCommandCache(cache, renderer->GetVertices(), renderer->GetIndices(),
                                                      renderer->GetCommands(), atlas, target, stats, changedBounds);
}

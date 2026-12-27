#include "dx11_held_clean_capture.h"

#include "common/logging/log_meter.h"
#include "dx11_back_buffer_view_cache.h"  // kDX11ApplicationBackBuffer
#include "dx11_hook_internal.h"

namespace ce::dx11_held_clean_capture {
namespace {

// A screenshot taken before a third-party overlay drew, waiting in a render-target texture for CE's overlay. One
// API's objects only: a D3D10 chain fills the *10 members.
struct HeldScreenshot {
    SharedMemoryLayout* shm = nullptr;
    uint64_t requestId = 0;
    ce::presentation_color::PresentationContract encoding{};
    ID3D11Device* device11 = nullptr;
    ID3D11DeviceContext* context11 = nullptr;
    ID3D11Texture2D* texture11 = nullptr;
    ID3D11RenderTargetView* view11 = nullptr;
    ID3D10Device* device10 = nullptr;
    ID3D10Texture2D* texture10 = nullptr;
    ID3D10RenderTargetView* view10 = nullptr;

    bool Active() const {
        return requestId != 0;
    }
    const void* Device() const {
        return device11 ? static_cast<const void*>(device11) : static_cast<const void*>(device10);
    }
    uintptr_t RenderTarget() const {
        return view11 ? reinterpret_cast<uintptr_t>(view11) : reinterpret_cast<uintptr_t>(view10);
    }
};

template <typename T>
void ReleaseInto(T*& object) {
    if (object) {
        object->Release();
        object = nullptr;
    }
}

void ReleaseObjects(HeldScreenshot& held) {
    ReleaseInto(held.view11);
    ReleaseInto(held.texture11);
    ReleaseInto(held.context11);
    ReleaseInto(held.device11);
    ReleaseInto(held.view10);
    ReleaseInto(held.texture10);
    ReleaseInto(held.device10);
    held = HeldScreenshot{};
}

// The held screenshot and whether this Present's overlay pass drew onto the held copies. Taken by the presenting
// thread only; the mutex covers a teardown from another thread.
std::mutex g_mutex;
HeldScreenshot g_screenshot;
bool g_overlayDrawn = false;
// Release's fast path: nothing held, nothing to do.
std::atomic<bool> g_anyHeld{false};

// Reads the held screenshot back; the request is completed as failed when its pixels could not be queued.
void ReadBack(HeldScreenshot& held) {
    bool queued = false;
    if (held.texture11) {
        queued = SaveD3D11TextureAsScreenshotRaw(held.device11, held.context11, held.texture11, held.shm,
                                                 held.requestId, held.encoding);
    } else if (held.texture10) {
        queued = SaveD3D10TextureAsScreenshot(held.device10, held.texture10, held.shm, held.requestId, held.encoding);
    }
    if (!queued)
        CompleteScreenshotRequest(held.shm, held.requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
}

void LogRelease(IDXGISwapChain* swapChain, bool drawn, bool video, bool screenshot) {
    static ce::log_meter::ChangeGate s_gate;
    if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(swapChain, drawn, video, screenshot))) {
        if (drawn) {
            HookLogImportant("DX11: CE's overlay drawn onto the clean pre-third-party copy (sc=%p video=%d "
                             "screenshot=%d)%s",
                             swapChain, video ? 1 : 0, screenshot ? 1 : 0,
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        } else {
            HookLogImportant("DX11: Clean pre-third-party copy handed over without CE's overlay - this Present's "
                             "overlay pass did not draw onto it (sc=%p video=%d screenshot=%d)%s",
                             swapChain, video ? 1 : 0, screenshot ? 1 : 0,
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
}

bool HoldScreenshot11(IDXGISwapChain* swapChain, HeldScreenshot& held) {
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(swapChain->GetBuffer(kDX11ApplicationBackBuffer, IID_PPV_ARGS(&backBuffer))) || !backBuffer)
        return false;
    auto releaseBackBuffer = ce::make_scope_guard([&]() { backBuffer->Release(); });
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1)
        return false;  // a multisampled back buffer has no single-sample copy to draw onto
    backBuffer->GetDevice(&held.device11);
    if (!held.device11)
        return false;
    held.device11->GetImmediateContext(&held.context11);
    D3D11_TEXTURE2D_DESC holderDesc = desc;
    holderDesc.MipLevels = 1;
    holderDesc.ArraySize = 1;
    holderDesc.Usage = D3D11_USAGE_DEFAULT;
    holderDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    holderDesc.CPUAccessFlags = 0;
    holderDesc.MiscFlags = 0;
    if (!held.context11 || FAILED(held.device11->CreateTexture2D(&holderDesc, nullptr, &held.texture11)) ||
        FAILED(held.device11->CreateRenderTargetView(held.texture11, nullptr, &held.view11))) {
        return false;
    }
    held.encoding = DXGIShared::ResolveSwapChainPresentationContract(swapChain, desc.Format);
    held.context11->CopyResource(held.texture11, backBuffer);
    return true;
}

bool HoldScreenshot10(IDXGISwapChain* swapChain, HeldScreenshot& held) {
    ID3D10Texture2D* backBuffer = nullptr;
    if (FAILED(swapChain->GetBuffer(kDX11ApplicationBackBuffer, __uuidof(ID3D10Texture2D),
                                    reinterpret_cast<void**>(&backBuffer))) ||
        !backBuffer) {
        return false;
    }
    auto releaseBackBuffer = ce::make_scope_guard([&]() { backBuffer->Release(); });
    D3D10_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1)
        return false;
    backBuffer->GetDevice(&held.device10);
    if (!held.device10)
        return false;
    D3D10_TEXTURE2D_DESC holderDesc = desc;
    holderDesc.MipLevels = 1;
    holderDesc.ArraySize = 1;
    holderDesc.Usage = D3D10_USAGE_DEFAULT;
    holderDesc.BindFlags = D3D10_BIND_RENDER_TARGET;
    holderDesc.CPUAccessFlags = 0;
    holderDesc.MiscFlags = 0;
    if (FAILED(held.device10->CreateTexture2D(&holderDesc, nullptr, &held.texture10)) ||
        FAILED(held.device10->CreateRenderTargetView(held.texture10, nullptr, &held.view10))) {
        return false;
    }
    held.encoding = DXGIShared::ResolveSwapChainPresentationContract(swapChain, desc.Format);
    held.device10->CopyResource(held.texture10, backBuffer);
    return true;
}

// The device the held recording copy is drawn on, for the overlay device check.
const void* HeldVideoDevice() {
    DX11Capture& capture = dx11_hook_g_DX11Capture;
    return capture.isDX10Mode ? static_cast<const void*>(capture.cachedDevice10)
                              : static_cast<const void*>(capture.cachedDevice);
}

}  // namespace

bool HoldVideo(IDXGISwapChain* swapChain) {
    DX11Capture& capture = dx11_hook_g_DX11Capture;
    // A copy no Present released - the foreign overlay never forwarded the one it belonged to - goes first, as it
    // is: it holds the ring's next entry.
    if (capture.HasHeldFrame()) {
        const bool published = capture.ReleaseHeldFrame();
        LogRelease(swapChain, false, published, false);
    }
    if (!capture.CaptureFrame(swapChain, DX11Capture::Handoff::kHeld))
        return false;
    g_anyHeld.store(true, std::memory_order_relaxed);
    return true;
}

bool HoldScreenshot(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId) {
    if (!swapChain || !shm || requestId == 0)
        return false;
    DXGI_SWAP_CHAIN_DESC presented{};
    if (FAILED(swapChain->GetDesc(&presented)) || !DXGIShared::ReportPresentedColor(shm, swapChain, presented))
        return false;
    HeldScreenshot stale;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        stale = std::exchange(g_screenshot, HeldScreenshot{});
    }
    if (stale.Active()) {
        ReadBack(stale);
        ReleaseObjects(stale);
        LogRelease(swapChain, false, false, true);
    }

    HeldScreenshot held;
    held.shm = shm;
    held.requestId = requestId;
    const DXGIShared::APIType api = DetectSwapChainAPITypeForDX11Hook(swapChain);
    const bool copied = api == DXGIShared::APIType::D3D10   ? HoldScreenshot10(swapChain, held)
                        : api == DXGIShared::APIType::D3D11 ? HoldScreenshot11(swapChain, held)
                                                            : false;
    if (!copied) {
        static ce::log_meter::ChangeGate s_refusedGate;
        if (const auto verdict = s_refusedGate.Observe(ce::log_meter::FieldKey(swapChain, api))) {
            HookLogImportant("DX11: no render-target copy for the clean screenshot (sc=%p api=%s); it is taken "
                             "without CE's overlay%s",
                             swapChain, GetDX11HookBaseAPIName(api),
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        ReleaseObjects(held);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_screenshot = held;
    }
    g_anyHeld.store(true, std::memory_order_relaxed);
    return true;
}

OverlayMirrorScope::OverlayMirrorScope(IDXGISwapChain* swapChain) {
    if (!g_anyHeld.load(std::memory_order_relaxed) || !swapChain || !g_OverlayAdapter.IsInitialized())
        return;
    // A view belongs to the device that made it: only copies on the device the overlay draws with are bound. The
    // D3D11 overlay draws with the device it cached; the D3D10 one with the chain's own.
    const void* overlayDevice = nullptr;
    if (DetectSwapChainAPITypeForDX11Hook(swapChain) == DXGIShared::APIType::D3D10) {
        void* device10 = nullptr;
        if (SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D10Device), &device10)) && device10) {
            static_cast<IUnknown*>(device10)->Release();  // only compared, never used
            overlayDevice = device10;
        }
    } else {
        overlayDevice = dx11_hook_g_pd3dDevice;
    }
    if (!overlayDevice)
        return;

    CustomOverlay::MirrorTargets targets;
    if (dx11_hook_g_DX11Capture.HasHeldFrame() && HeldVideoDevice() == overlayDevice)
        targets.Add(dx11_hook_g_DX11Capture.HeldFrameRenderTarget());
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_screenshot.Active() && g_screenshot.Device() == overlayDevice)
            targets.Add(g_screenshot.RenderTarget());
    }
    if (targets.Empty())
        return;
    g_OverlayAdapter.SetMirrorRenderTargets(targets);
    mirrored_ = true;
}

OverlayMirrorScope::~OverlayMirrorScope() {
    if (!mirrored_)
        return;
    g_OverlayAdapter.SetMirrorRenderTargets({});
    std::lock_guard<std::mutex> lock(g_mutex);
    g_overlayDrawn = true;
}

void Release(IDXGISwapChain* swapChain) {
    if (!g_anyHeld.exchange(false, std::memory_order_relaxed))
        return;
    HeldScreenshot screenshot;
    bool drawn = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        screenshot = std::exchange(g_screenshot, HeldScreenshot{});
        drawn = std::exchange(g_overlayDrawn, false);
    }
    const bool video = dx11_hook_g_DX11Capture.HasHeldFrame() && dx11_hook_g_DX11Capture.ReleaseHeldFrame();
    const bool shot = screenshot.Active();
    if (shot) {
        ReadBack(screenshot);
        ReleaseObjects(screenshot);
    }
    if (video || shot)
        LogRelease(swapChain, drawn, video, shot);
}

void Discard() {
    HeldScreenshot screenshot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        screenshot = std::exchange(g_screenshot, HeldScreenshot{});
        g_overlayDrawn = false;
    }
    g_anyHeld.store(false, std::memory_order_relaxed);
    // The request stays pending: a later frame takes it.
    ReleaseObjects(screenshot);
    if (dx11_hook_g_DX11Capture.HasHeldFrame())
        dx11_hook_g_DX11Capture.ReleaseHeldFrame();
}

}  // namespace ce::dx11_held_clean_capture

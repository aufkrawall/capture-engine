#include "screenshot_wgc.h"

#include "common/logging/logging.h"
#include "common/platform/raii_helpers.h"
#include "wgc_capture.h"

#include <d3d11.h>
#include <dxgi1_6.h>

namespace {

using ce::screenshot::MakeRawScreenshot;
using ce::screenshot::RawScreenshot;

bool CaptureD3D11Texture(ID3D11Texture2D* texture, bool isHdrPresentation, RawScreenshot& screenshot) {
    if (!texture)
        return false;

    // Split-device WGC publishes each completed frame by releasing keyed
    // mutex key 1. Reading the consumer-side shared texture without acquiring
    // that key races the GPU handoff and commonly returns its initial black
    // contents even though CopyResource and Map both succeed.
    struct KeyedMutexReadGuard {
        IDXGIKeyedMutex* mutex = nullptr;
        bool acquired = false;

        ~KeyedMutexReadGuard() {
            if (!mutex)
                return;
            if (acquired) {
                const HRESULT releaseResult = mutex->ReleaseSync(0);
                if (FAILED(releaseResult))
                    LogError("[Screenshot] WGC keyed mutex ReleaseSync(0) failed: 0x%08X",
                             static_cast<unsigned>(releaseResult));
            }
            mutex->Release();
        }
    } keyedMutex;
    const HRESULT mutexQueryResult = texture->QueryInterface(IID_PPV_ARGS(&keyedMutex.mutex));
    if (FAILED(mutexQueryResult) && mutexQueryResult != E_NOINTERFACE) {
        LogError("[Screenshot] WGC keyed mutex query failed: 0x%08X",
                 static_cast<unsigned>(mutexQueryResult));
        return false;
    }
    if (keyedMutex.mutex) {
        const HRESULT acquireResult = keyedMutex.mutex->AcquireSync(1, 1000);
        if (acquireResult != S_OK) {
            LogError("[Screenshot] WGC keyed mutex AcquireSync(1) failed: 0x%08X",
                     static_cast<unsigned>(acquireResult));
            return false;
        }
        keyedMutex.acquired = true;
    }

    // WGCCapture may own a dedicated D3D11 device. A texture from that path
    // cannot be copied with the bootstrap device passed to WGCCapture::Init;
    // cross-device CopyResource is invalid and can silently leave a zero-filled
    // staging texture. Always read on the texture-owning device/context.
    ce::ComGuard<ID3D11Device> textureDevice;
    ce::ComGuard<ID3D11DeviceContext> textureContext;
    texture->GetDevice(textureDevice.addressof());
    if (!textureDevice)
        return false;
    textureDevice->GetImmediateContext(textureContext.addressof());
    if (!textureContext)
        return false;

    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    ScreenshotPixelFormat format{};
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    ScreenshotColorEncoding encoding{};
    switch (description.Format) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            format = ScreenshotPixelFormat::BGRA8;
            encoding = ScreenshotColorEncoding::SRGB;
            break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            format = ScreenshotPixelFormat::RGBA8;
            encoding = ScreenshotColorEncoding::SRGB;
            break;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            format = ScreenshotPixelFormat::R10G10B10A2;
            encoding = isHdrPresentation ? ScreenshotColorEncoding::BT2020_PQ
                                         : ScreenshotColorEncoding::BT709_G22;
            break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            format = ScreenshotPixelFormat::RGBA16F;
            encoding = isHdrPresentation ? ScreenshotColorEncoding::LinearScRGB
                                         : ScreenshotColorEncoding::LinearScRGBSdr;
            break;
        default:
            return false;
    }

    D3D11_TEXTURE2D_DESC stagingDescription = description;
    stagingDescription.Usage = D3D11_USAGE_STAGING;
    stagingDescription.BindFlags = 0;
    stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDescription.MiscFlags = 0;
    ce::ComGuard<ID3D11Texture2D> staging;
    if (FAILED(textureDevice->CreateTexture2D(&stagingDescription, nullptr, staging.addressof())))
        return false;
    textureContext->CopyResource(staging.get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT mapResult = textureContext->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
    bool copied = false;
    if (SUCCEEDED(mapResult)) {
        copied = MakeRawScreenshot(static_cast<const uint8_t*>(mapped.pData), description.Width, description.Height,
                                   mapped.RowPitch, format, encoding, screenshot);
        textureContext->Unmap(staging.get(), 0);
    }
    LogInfo("[Screenshot] Texture-owned D3D11 readback: %ux%u format=%u hdr=%s keyed_mutex=%s result=%s",
            description.Width, description.Height, static_cast<unsigned>(description.Format),
            isHdrPresentation ? "yes" : "no", keyedMutex.mutex ? "acquired" : "none",
            copied ? "ok" : "failed");
    return copied;
}

}  // namespace

bool TryWgcScreenshot(RawScreenshot& screenshot, WgcScreenshotSource& source, HMONITOR targetMonitor,
                      HWND targetWindow) {
    source = {};
    ce::ComGuard<ID3D11Device> deviceGuard;
    ce::ComGuard<ID3D11DeviceContext> contextGuard;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D_FEATURE_LEVEL featureLevel{};
    const HRESULT createResult =
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                          D3D11_SDK_VERSION, deviceGuard.addressof(), &featureLevel, contextGuard.addressof());
    if (FAILED(createResult) || !deviceGuard || !contextGuard)
        return false;

    // A display that switches HDR while the image is taken hands over a frame in the format of before: the capture is
    // made anew for what it shows then. So it is while Windows does not say what the display shows, which is soon over;
    // the last image is kept all the same.
    constexpr int kAttempts = 3;
    ID3D11Device* device = deviceGuard.get();
    bool captured = false;
    bool again = true;
    for (int attempt = 0; attempt < kAttempts && again && !captured; ++attempt) {
        again = false;
        WGCCapture wgc;
        const bool initialized = targetWindow    ? wgc.InitForWindow(device, targetWindow)
                                 : targetMonitor ? wgc.InitForMonitor(device, targetMonitor)
                                                 : wgc.Init(device);
        if (!initialized || !wgc.StartCapture())
            break;
        HWND identityWindow = nullptr;
        wgc.GetTargetIdentity(&identityWindow, &source.monitor);
        if (!source.monitor && targetWindow)
            source.monitor = MonitorFromWindow(targetWindow, MONITOR_DEFAULTTONEAREST);
        HANDLE event = wgc.GetFrameArrivedEvent();
        bool stale = false;
        if (event) {
            const uint64_t deadline = GetTickCount64() + 2000;
            for (;;) {
                const uint64_t now = GetTickCount64();
                if (now >= deadline)
                    break;
                if (WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0)
                    break;
                WGCCapturedFrame frame;
                const bool delivered = wgc.GetNextFrame(frame) && frame.texture;
                stale = wgc.NeedsReset();
                source.colorsUnverified = !wgc.KnowsDisplay();
                // Recreate on a discarded frame even when the recheck kept the same mode, so static content gets a
                // fresh initial frame instead of waiting out the 2 s deadline.
                again = stale || ((source.colorsUnverified || !delivered) && attempt + 1 < kAttempts);
                if (delivered && !again) {
                    captured = CaptureD3D11Texture(frame.texture, frame.isHDR, screenshot);
                    if (frame.texture)
                        frame.texture->Release();
                    break;
                }
                if (frame.texture)
                    frame.texture->Release();
                if (again)
                    break;
                // Final attempt exhausted without a delivered frame or reset: keep waiting inside the remaining
                // deadline for a subsequent frame.
            }
        }
        wgc.StopCapture();
        if (again)
            LogInfo("[Screenshot] %s (attempt %d of %d)",
                    source.colorsUnverified ? "Windows does not say what the display shows"
                    : stale                 ? "The display changed while the image was taken"
                                            : "The first frame was discarded for a display recheck",
                    attempt + 1, kAttempts);
    }
    return captured;
}

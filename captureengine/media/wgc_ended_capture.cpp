#include "wgc_ended_capture.h"

#if __has_include(<winrt/Windows.Graphics.Capture.h>)

#include <dxgi1_3.h>

#include <utility>

#include "background_close.h"
#include "common/logging/logging.h"

namespace ce::wgc {
namespace {

// One step failing never keeps the next one from running.
template <typename Step>
void RunStep(const char* name, Step&& step) {
    try {
        step();
    } catch (const winrt::hresult_error& e) {
        LogWarn("[WGC] %s failed: 0x%08lX", name, static_cast<unsigned long>(e.code().value));
    } catch (...) {
        LogWarn("[WGC] %s failed", name);
    }
}

void CloseNow(const char* what, EndedCapture& ended) {
    const ULONGLONG started = GetTickCount64();
    LogInfo("[WGC] Closing the %s", what);
    // No more frame events first, then the frames, then the session. The other way round Windows closes a session that
    // still delivers frames to us.
    if (ended.framePool) {
        if (ended.frameArrived)
            RunStep("FrameArrived unsubscribe", [&] { ended.framePool.FrameArrived(ended.frameArrived); });
        RunStep("Frame pool close", [&] { ended.framePool.Close(); });
    }
    const ULONGLONG poolClosed = GetTickCount64();
    if (ended.session)
        RunStep("Capture session close", [&] { ended.session.Close(); });
    if (ended.item && ended.itemClosed)
        RunStep("Capture-item Closed unsubscribe", [&] { ended.item.Closed(ended.itemClosed); });
    ended.framePool = nullptr;
    ended.session = nullptr;
    ended.item = nullptr;
    ended.winrtDevice = nullptr;
    const ULONGLONG closed = GetTickCount64();
    LogInfo("[WGC] Windows closed the %s (frame pool %llu ms, rest %llu ms)", what,
            static_cast<unsigned long long>(poolClosed - started),
            static_cast<unsigned long long>(closed - poolClosed));
    if (ended.ownDevice) {
        TrimCaptureDevice(ended.ownDevice.get());
        const ULONG left = ended.ownDevice.detach()->Release();
        LogInfo("[WGC] Dedicated capture D3D11 device released (references left=%lu)", left);
    }
}

}  // namespace

void TrimCaptureDevice(ID3D11Device* device) {
    IDXGIDevice3* dxgiDevice3 = nullptr;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice3))) && dxgiDevice3) {
        dxgiDevice3->Trim();
        dxgiDevice3->Release();
        LogInfo("[WGC] Trimmed capture-device residency");
    }
}

void CloseEndedCapture(const char* what, EndedCapture ended, BackgroundClose& closes) noexcept {
    try {
        // Moved all the way, so the thread is the last to hold the objects.
        closes.Begin(what, [what, ended = std::move(ended)]() mutable { CloseNow(what, ended); });
    } catch (...) {
        LogWarn("[WGC] Out of memory for closing the %s; its objects are only released", what);
    }
}

}  // namespace ce::wgc

#endif

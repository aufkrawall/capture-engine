#pragma once

// The Windows objects of a capture that has ended, and how they are closed (background_close.h says why elsewhere).

#if __has_include(<winrt/Windows.Graphics.Capture.h>)

#include <d3d11.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

namespace ce::wgc {

class BackgroundClose;

// Whatever is set is closed or released. No callback of these objects may reach the capture any more.
struct EndedCapture {
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framePool{nullptr};
    winrt::event_token frameArrived{};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
    winrt::event_token itemClosed{};
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice{nullptr};
    winrt::com_ptr<ID3D11Device> ownDevice;  // the capture's own device; empty when it used the encoder's
};

// Returns at once; Windows closes the objects on a thread of `closes`. `what`, a literal, names them in the log.
void CloseEndedCapture(const char* what, EndedCapture ended, BackgroundClose& closes) noexcept;

// Gives back what the driver cached for this device.
void TrimCaptureDevice(ID3D11Device* device);

}  // namespace ce::wgc

#endif

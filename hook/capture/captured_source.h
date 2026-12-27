#pragma once

#include <dxgi.h>

#include "hook/capture/capture_swapchain_binding.h"

namespace ce::capture {

// The swapchain a Direct3D 10/11 capture copies from, and what its shared textures were made for. A game can replace its
// swapchain without a resize the capture hears of, and a process can present several: a copy between textures of another
// size, format or device does nothing or shows garbage, without an error.
class CapturedSource {
public:
    // The capture made its textures for `desc` and `swapChain`'s device. False when it has no identity.
    bool Bind(IDXGISwapChain* swapChain, const DXGI_SWAP_CHAIN_DESC& desc) {
        Clear();
        if (!swapChain || !binding_.Bind(swapChain))
            return false;
        width_ = desc.BufferDesc.Width;
        height_ = desc.BufferDesc.Height;
        format_ = desc.BufferDesc.Format;
        device_ = DeviceKey(swapChain);
        return true;
    }

    // Whether a frame of `swapChain`, described by `desc` now, can be copied into the textures. Another swapchain that
    // fits is followed from here on.
    bool Follow(IDXGISwapChain* swapChain, const DXGI_SWAP_CHAIN_DESC& desc) {
        if (!swapChain || !binding_.IsBound() || desc.BufferDesc.Width != width_ ||
            desc.BufferDesc.Height != height_ || desc.BufferDesc.Format != format_) {
            return false;
        }
        if (binding_.Matches(swapChain))
            return true;
        return DeviceKey(swapChain) == device_ && binding_.Bind(swapChain);
    }

    bool Is(IDXGISwapChain* swapChain) const {
        return swapChain && binding_.Matches(swapChain);
    }

    void Clear() {
        binding_.Clear();
        device_ = nullptr;
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
    }

private:
    // Compared, never called: it keeps neither the device nor the swapchain alive.
    static const void* DeviceKey(IDXGISwapChain* swapChain) {
        IUnknown* device = nullptr;
        if (FAILED(swapChain->GetDevice(__uuidof(IUnknown), reinterpret_cast<void**>(&device))) || !device)
            return nullptr;
        const void* const key = ResolveComIdentityKey(device);
        device->Release();
        return key;
    }

    SwapChainIdentityBinding binding_;
    const void* device_ = nullptr;
    UINT width_ = 0;
    UINT height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace ce::capture

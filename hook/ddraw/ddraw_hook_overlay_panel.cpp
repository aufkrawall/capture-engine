#include "ddraw_hook_overlay_panel.h"

#include <cstddef>

#include "hook/runtime/hook_common.h"

namespace policy = ce::ddraw_present_policy;

namespace {

// Behind the parts of the overlay that let the game's picture through.
constexpr uint32_t kPanelBackground = 0xFF141416u;

bool PanelCanWrite(policy::SurfaceEncoding encoding) {
    return encoding == policy::SurfaceEncoding::Rgb888 || encoding == policy::SurfaceEncoding::Rgb565 ||
           encoding == policy::SurfaceEncoding::Rgb555;
}

}  // namespace

void DDrawOverlayPanel::Release() {
    if (surface_)
        surface_->Release();
    surface_ = nullptr;
    width_ = 0;
    height_ = 0;
    uploaded_ = false;
}

bool DDrawOverlayPanel::Prepare(IDirectDrawSurface7* target, uint32_t width, uint32_t height) {
    if (surface_ && width_ == width && height_ == height && surface_->IsLost() == DD_OK)
        return true;
    Release();

    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    if (FAILED(target->GetSurfaceDesc(&desc)) ||
        !PanelCanWrite(policy::ClassifySurfacePixelFormat(DescribeDirectDrawPixelFormat(desc.ddpfPixelFormat))))
        return false;
    const DDPIXELFORMAT format = desc.ddpfPixelFormat;

    IUnknown* owner = nullptr;
    if (FAILED(target->GetDDInterface(reinterpret_cast<void**>(&owner))) || !owner)
        return false;
    IDirectDraw7* ddraw7 = nullptr;
    const HRESULT queried = owner->QueryInterface(IID_IDirectDraw7, reinterpret_cast<void**>(&ddraw7));
    owner->Release();
    if (FAILED(queried) || !ddraw7)
        return false;

    desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = width;
    desc.dwHeight = height;
    desc.ddpfPixelFormat = format;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
    const HRESULT created = ddraw7->CreateSurface(&desc, &surface_, nullptr);
    ddraw7->Release();
    if (FAILED(created) || !surface_) {
        surface_ = nullptr;
        HookLogImportant("DDraw: Overlay panel surface %ux%u could not be created (hr=0x%08lx)", width, height,
                         static_cast<unsigned long>(created));
        return false;
    }
    width_ = width;
    height_ = height;
    return true;
}

bool DDrawOverlayPanel::Upload(const std::vector<uint32_t>& sprite, const SurfaceCalls& calls) {
    DDSURFACEDESC2 locked = {};
    locked.dwSize = sizeof(locked);
    // DDLOCK_NOSYSLOCK for the reason given at the blending composite's lock.
    constexpr DWORD kFlags = DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR | DDLOCK_NOSYSLOCK;
    const HRESULT hr = calls.lock ? calls.lock(surface_, nullptr, &locked, kFlags, nullptr)
                                  : surface_->Lock(nullptr, &locked, kFlags, nullptr);
    if (FAILED(hr) || !locked.lpSurface)
        return false;
    const policy::SurfaceEncoding encoding =
        policy::ClassifySurfacePixelFormat(DescribeDirectDrawPixelFormat(locked.ddpfPixelFormat));
    const bool writable = PanelCanWrite(encoding);
    for (uint32_t y = 0; writable && y < height_; ++y) {
        uint8_t* row = static_cast<uint8_t*>(locked.lpSurface) + static_cast<ptrdiff_t>(locked.lPitch) * y;
        const uint32_t* source = sprite.data() + static_cast<size_t>(y) * width_;
        for (uint32_t x = 0; x < width_; ++x) {
            const uint32_t color = policy::BlendPremultipliedOver(source[x], kPanelBackground);
            if (encoding == policy::SurfaceEncoding::Rgb888)
                reinterpret_cast<uint32_t*>(row)[x] = color;
            else
                reinterpret_cast<uint16_t*>(row)[x] =
                    encoding == policy::SurfaceEncoding::Rgb565 ? policy::PackRgb565(color) : policy::PackRgb555(color);
        }
    }
    const HRESULT unlocked = calls.unlock ? calls.unlock(surface_, nullptr) : surface_->Unlock(nullptr);
    return writable && SUCCEEDED(unlocked);
}

bool DDrawOverlayPanel::Draw(IDirectDrawSurface7* target, const policy::Rect& region, const std::vector<uint32_t>& sprite,
                             bool spriteChanged, const SurfaceCalls& calls) {
    if (!target || region.IsEmpty())
        return false;
    const auto width = static_cast<uint32_t>(region.right - region.left);
    const auto height = static_cast<uint32_t>(region.bottom - region.top);
    if (sprite.size() != static_cast<size_t>(width) * height || !Prepare(target, width, height))
        return false;
    if (spriteChanged || !uploaded_) {
        uploaded_ = Upload(sprite, calls);
        if (!uploaded_)
            return false;
    }
    RECT destination = {region.left, region.top, region.right, region.bottom};
    const HRESULT hr = calls.blt ? calls.blt(target, &destination, surface_, nullptr, DDBLT_WAIT, nullptr)
                                 : target->Blt(&destination, surface_, nullptr, DDBLT_WAIT, nullptr);
    return SUCCEEDED(hr);
}

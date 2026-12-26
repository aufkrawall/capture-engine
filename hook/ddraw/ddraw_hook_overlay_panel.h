#pragma once

#include <cstdint>
#include <vector>

#include "ddraw_surface_format.h"

// The overlay as an opaque picture of its own, copied over the game's by DirectDraw. The game's picture is never read,
// so the copy does not wait for the GPU (ddraw_late_attach_policy.h, CompositeRoute).
//
// The surface belongs to the game's DirectDraw object and keeps it alive, so it goes with CE's other composite
// resources before the game makes a new primary surface.
class DDrawOverlayPanel {
public:
    // The surface functions as they were before CE hooked them: CE's own bytes are no write of the game's.
    struct SurfaceCalls {
        HRESULT(WINAPI* lock)(IDirectDrawSurface7*, LPRECT, void*, DWORD, HANDLE) = nullptr;
        HRESULT(WINAPI* unlock)(IDirectDrawSurface7*, LPRECT) = nullptr;
        HRESULT(WINAPI* blt)(IDirectDrawSurface7*, LPRECT, IDirectDrawSurface7*, LPRECT, DWORD, void*) = nullptr;
    };

    DDrawOverlayPanel() = default;
    ~DDrawOverlayPanel() { Release(); }
    DDrawOverlayPanel(const DDrawOverlayPanel&) = delete;
    DDrawOverlayPanel& operator=(const DDrawOverlayPanel&) = delete;

    // Copies `sprite` (premultiplied 0xAARRGGBB, as large as `region`) to `region` of `target`. `spriteChanged`: it is
    // not the one of the previous call. A call that is missing in `calls` goes through the surface.
    bool Draw(IDirectDrawSurface7* target, const ce::ddraw_present_policy::Rect& region,
              const std::vector<uint32_t>& sprite, bool spriteChanged, const SurfaceCalls& calls);
    void Release();

private:
    bool Prepare(IDirectDrawSurface7* target, uint32_t width, uint32_t height);
    bool Upload(const std::vector<uint32_t>& sprite, const SurfaceCalls& calls);

    IDirectDrawSurface7* surface_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool uploaded_ = false;
};

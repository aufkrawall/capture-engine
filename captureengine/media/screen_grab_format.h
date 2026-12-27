#pragma once

#include <dxgiformat.h>

#include "display_color.h"

// What a screen capture of a display is made with.
struct ScreenGrabFormat {
    DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool highPrecision = false;
    bool hdr = false;
};

// A display Windows does not describe, as during a mode switch, is captured as if it showed HDR. The SDR desktop comes out
// whole in FP16, while an HDR one in 8 bits is cut off at white for good. The capture is made anew once Windows answers
// that it was SDR (HdrSwitchWatch).
inline ScreenGrabFormat SelectScreenGrabFormat(ce::display_color::Mode display, UINT bitsPerColor,
                                               bool requireHighPrecision) {
    if (display != ce::display_color::Mode::kSdr)
        return {DXGI_FORMAT_R16G16B16A16_FLOAT, true, true};
    if (bitsPerColor > 8 || requireHighPrecision)
        return {DXGI_FORMAT_R10G10B10A2_UNORM, true, false};
    return {};
}

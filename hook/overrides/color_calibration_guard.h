#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>

// `[Graphics] keep_color_calibration`: a gamma ramp is a property of the monitor, not of the game's
// picture, and Windows documents its interaction with a loaded calibration (MHC2 profile) as
// undefined. With the option on, the game's ramp writes are answered with success and dropped.
//
// Every user-mode route ends in one of three functions: GDI SetDeviceGammaRamp, D3DKMTSetGammaRamp
// (d3d9.dll, d3d8.dll and ddraw.dll) and D3DKMTAdjustFullscreenGamma (dxgi.dll).
namespace ce::color_calibration_guard {

// Hook-thread pass: follows the option and hooks the three functions the first time it is on. A
// process that never turns it on is never patched.
void Service();

// Whether a 3x256 ramp leaves colours as they are, for the log: a linear ramp from a game that only
// "initializes" gamma still replaces a calibration. One 8-bit step of tolerance covers both usual
// spellings (i * 256 and i * 257).
inline bool IsLinearRamp(const uint16_t* ramp) {
    for (size_t channel = 0; channel < 3; ++channel) {
        for (int i = 0; i < 256; ++i) {
            if (std::abs(static_cast<int>(ramp[channel * 256 + static_cast<size_t>(i)]) - i * 257) > 257) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace ce::color_calibration_guard

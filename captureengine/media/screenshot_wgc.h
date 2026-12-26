#pragma once

// A single image of a display or a window, taken with Windows Graphics Capture.

#include <windows.h>

#include "screenshot_encoding.h"

struct WgcScreenshotSource {
    HMONITOR monitor = nullptr;  // the image is of it, or of a window on it
    // Windows did not say whether that display shows HDR; the image was taken as if it did.
    bool colorsUnverified = false;
};

// Of `targetWindow`, else of `targetMonitor`.
bool TryWgcScreenshot(ce::screenshot::RawScreenshot& screenshot, WgcScreenshotSource& source, HMONITOR targetMonitor,
                      HWND targetWindow = nullptr);

#pragma once

#include <windows.h>

#include "common/ipc/shared_defs.h"
#include "presentation_color.h"

namespace ce::presentation_color {

// A presentation contract as media and screenshots get to know it.
inline PresentedColor ReportedColor(const PresentationContract& contract) {
    if (contract.encoding == Encoding::Unsupported)
        return PresentedColor::Undeclared;
    if (contract.colorSpaceUnknown) {
        return contract.encoding == Encoding::LinearScRgb ? PresentedColor::UndeclaredScRgb
                                                          : PresentedColor::Undeclared;
    }
    return IsHDR(contract.encoding) ? PresentedColor::Hdr : PresentedColor::Sdr;
}

// A frame of this process, whose own swapchain in `window` presents `color` as `observer` sees it. Where the display
// decides what its pixels are, that is the one the window is on now.
inline FrameColorStamp StampFrameColor(const SharedMemoryLayout& sharedMemory, PresentedColor color,
                                       PresentedColorObserver observer, void* window, uint64_t pixels = 0) {
    FrameColorStamp stamp;
    stamp.flag = sharedMemory.FrameColorCaptureFlag(GetCurrentProcessId(), color, observer, HandleToULong(window),
                                                    pixels);
    constexpr uint32_t kDisplayDecides =
        SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED | SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB;
    if (window && (stamp.flag & kDisplayDecides) != 0)
        stamp.monitor = HandleToULong(MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST));
    return stamp;
}

}  // namespace ce::presentation_color

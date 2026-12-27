#pragma once

// Whether the picture a screen grab takes is that of an HDR game. DWM hands out the same scRGB frames for the desktop and
// for a game, but means different things by them: it scales SDR windows to the "SDR content brightness" of Windows and
// passes a game's HDR picture through in the nits the game asked for. A recording made as SDR has to know which of the two
// it shows (SelectVideoToneMapParams in common/graphics/hdr_tonemap_policy.h).

#include <windows.h>

#include <cstdint>

#include "common/ipc/shared_defs.h"

// The decision alone; one thread calls it.
class CapturedHdrGame {
public:
    struct Observation {
        uint32_t pid = 0;      // the game Capture Engine is attached to; 0: none
        bool hdr = false;      // it presents HDR right now
        bool fillsCapture = false;
        uint64_t window = 0;   // root target window (0 when unspecified); hysteresis never crosses windows
    };

    // A game that switches its frame generation or resolution presents a few SDR frames in between. The brightness of the
    // recording does not follow those.
    static constexpr uint64_t kLeftHdrAfterMs = 2'000;

    // Returns whether the answer changed.
    bool Observe(const Observation& now, uint64_t nowMs);
    bool Active() const { return pid_ != 0; }

private:
    uint32_t pid_ = 0;     // the HDR game in the picture
    uint64_t window_ = 0;  // the presentation target window carrying hysteresis
    uint64_t lastHdrMs_ = 0;
};

// Overlays cover the whole screen without hiding what is below them.
bool IsSeeThroughWindow(HWND window);

// Whether the topmost window that fills `monitor` belongs to `pid`. Keyboard focus does not matter, so a click on another
// monitor changes nothing; a window laid over the game does.
bool ProcessFillsMonitor(uint32_t pid, HMONITOR monitor);

struct FilledMonitorWindow {
    uint32_t ownerPid = 0;
    HWND window = nullptr;
};

// The topmost opaque window covering `monitor` and its owner PID, or {0, nullptr} when the desktop shows through.
FilledMonitorWindow FindWindowFillingMonitor(HMONITOR monitor);

// The owner PID of the topmost opaque window covering `monitor`, or 0 when the desktop shows through.
uint32_t FindProcessFillingMonitor(HMONITOR monitor);

// Resolves which observer colour reports apply to `targetWindow` when one process owns multiple windows (for example,
// an HDR game window on monitor 1 and an SDR config or video window on monitor 2).
PresentedColor SettleTargetWindowColor(const PresentedSwapchain& dxgi, const PresentedSwapchain& vulkan,
                                       bool dxgiSameRoot, bool vulkanSameRoot);

// Reads what `pid` presents in `targetWindow` (falling back across split Vulkan renderers), ignoring reports that
// belong to a different root window of the same process.
SourcePresentation ReadTargetWindowPresentation(const SharedMemoryLayout& sharedMemory, uint32_t pid,
                                                HWND targetWindow);

// Keeps MediaSessionState::sourceDisplay up to date with what the attached game presents. Called like
// WatchCapturedHdrGame.
void WatchSourceDisplay(bool atOnce);

// Feeds the decision from the running session and publishes it for the frames captured from now on. Cheap to call often:
// it looks ten times a second, or at once with `atOnce`.
void WatchCapturedHdrGame(bool atOnce);

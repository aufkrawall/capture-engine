#pragma once

#include <d3d11.h>
#include <windows.h>
#include <cstdint>
#include "common/capture/virtual_desktop_watch.h"

namespace ce::screen_grab_privacy {

constexpr LONG kFullscreenTolerancePx = 8;

struct FullscreenFocusSnapshot {
    HWND foregroundRoot = nullptr;
    HMONITOR monitor = nullptr;
    bool stable = false;
    bool fullscreenLike = false;
    bool classificationReliable = false;
    bool desktopPending = false;  // not reliable only because the virtual desktop is not known yet
};

using ForegroundWindowSource = HWND(WINAPI*)();

bool RectNearlyMatches(const RECT& lhs, const RECT& rhs, LONG tolerance = kFullscreenTolerancePx);
bool IsFullscreenGeometry(const RECT* windowRect, const RECT* clientRect, const RECT& monitorRect,
                          LONG tolerance = kFullscreenTolerancePx);
bool GetWindowClientRectInScreen(HWND hwnd, RECT& rect);
HWND NormalizeRootWindow(HWND hwnd);
bool IsWindowFullscreenLike(HWND hwnd);
bool IsWindowCloaked(HWND hwnd);
// Waits for the shell, another process: never call it from a thread that has to keep up with frames
// (VirtualDesktopWatch asks for those).
bool IsWindowOnCurrentVirtualDesktop(HWND hwnd);
bool IsIgnoredShellWindow(HWND hwnd);
// Called for every output frame; waits for no other process. The snapshot is not reliable until `desktop` has an
// answer about the window in front.
FullscreenFocusSnapshot CaptureStableFullscreenFocus(VirtualDesktopWatch& desktop,
                                                     ForegroundWindowSource foreground = &GetForegroundWindow);
bool IsCaptureTargetValid(HWND targetWindow, HMONITOR targetMonitor);
bool SnapshotMatchesCaptureTarget(const FullscreenFocusSnapshot& snapshot, HWND targetWindow, HMONITOR targetMonitor);

struct GateDecision {
    bool useBlackFrame = false;
    bool enteredBlackout = false;
    bool focusReacquired = false;
    bool exitedBlackout = false;
    bool waitingForSafeFrame = false;
};

class FocusPrivacyGate {
public:
    void Reset(bool enabled);
    void ResetTarget();
    // Focus tracking for capture that is already running but does not produce output yet
    // (recording warmup). Warmup frames are discarded, but the look-ahead reservoir they
    // build is handed to the live output, so the verified-focus interval has to start at
    // the first warmup tick instead of at the first emitted frame. Never requests output.
    GateDecision Observe(bool activeScreenGrab, bool reliableFocusObservation, bool matchingFullscreenFocus,
                         int64_t observationQpc);
    GateDecision Evaluate(bool activeScreenGrab, bool reliableFocusObservation, bool matchingFullscreenFocus,
                          int64_t observationQpc, bool hasFreshFrame, int64_t freshFrameQpc);
    void CommitOutput(bool blackFrame);

    bool IsEnabled() const {
        return enabled_;
    }
    bool LastOutputWasBlack() const {
        return lastOutputWasBlack_;
    }
    bool IsWaitingForSafeFrame() const {
        return waitingForSafeFrame_;
    }
    int64_t SafeFrameThresholdQpc() const {
        return safeFrameThresholdQpc_;
    }
    uint64_t BlackoutEntries() const {
        return blackoutEntries_;
    }
    uint64_t BlackFrames() const {
        return blackFrames_;
    }
    uint64_t AmbiguousObservations() const {
        return ambiguousObservations_;
    }
    uint64_t ResumeWaitMaxQpc() const {
        return resumeWaitMaxQpc_;
    }

private:
    void UpdateFocusTracking(bool reliableFocusObservation, bool matchingFullscreenFocus, int64_t observationQpc,
                             GateDecision& decision);

    bool enabled_ = false;
    bool focusAccepted_ = false;
    bool blackoutActive_ = false;
    bool waitingForSafeFrame_ = false;
    bool lastOutputWasBlack_ = false;
    int64_t safeFrameThresholdQpc_ = 0;
    uint64_t blackoutEntries_ = 0;
    uint64_t blackFrames_ = 0;
    uint64_t ambiguousObservations_ = 0;
    uint64_t resumeWaitMaxQpc_ = 0;
};

class BlackFrameTextureCache {
public:
    BlackFrameTextureCache() = default;
    ~BlackFrameTextureCache();
    BlackFrameTextureCache(const BlackFrameTextureCache&) = delete;
    BlackFrameTextureCache& operator=(const BlackFrameTextureCache&) = delete;

    bool Prepare(ID3D11Texture2D* referenceTexture);
    void Reset();
    // An NV12/P010 reference (retained-YUV reservoir) is cleared to the video
    // black codes of the recording's range: limited Y 16/64, full Y 0, neutral chroma.
    void SetYuvFullRange(bool fullRange) {
        if (fullRange != yuvFullRange_)
            Reset();
        yuvFullRange_ = fullRange;
    }

    ID3D11Texture2D* Get() const {
        return texture_;
    }
    uint32_t Width() const {
        return width_;
    }
    uint32_t Height() const {
        return height_;
    }
    DXGI_FORMAT Format() const {
        return format_;
    }
    uint64_t Generation() const {
        return generation_;
    }

private:
    ID3D11Device* device_ = nullptr;
    ID3D11Texture2D* texture_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint64_t generation_ = 0;
    bool yuvFullRange_ = false;
};

}  // namespace ce::screen_grab_privacy

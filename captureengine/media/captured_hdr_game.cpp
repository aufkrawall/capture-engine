#include "captured_hdr_game.h"

#include "common/capture/screen_grab_privacy.h"
#include "media_main_internal.h"
#include "media_session_state.h"

namespace {

constexpr uint64_t kLookEveryMs = 100;

bool CoversMonitor(HWND window, HMONITOR monitor) {
    if (MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) != monitor)
        return false;
    RECT windowRect{};
    RECT covered{};
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetWindowRect(window, &windowRect) || !GetMonitorInfoW(monitor, &info) ||
        !IntersectRect(&covered, &windowRect, &info.rcMonitor))
        return false;
    const LONG width = info.rcMonitor.right - info.rcMonitor.left;
    const LONG height = info.rcMonitor.bottom - info.rcMonitor.top;
    // A maximized window leaves the taskbar uncovered.
    return width > 0 && height > 0 && (covered.right - covered.left) * 10 >= width * 9 &&
           (covered.bottom - covered.top) * 10 >= height * 9;
}

// A layered window can still be opaque, as one is that offers a transparency setting nobody uses.
bool IsLayeredSeeThrough(HWND window) {
    BYTE alpha = 0;
    DWORD flags = 0;
    if (!GetLayeredWindowAttributes(window, nullptr, &alpha, &flags))
        return true;  // each of its pixels has its own alpha (UpdateLayeredWindow)
    return (flags & LWA_COLORKEY) != 0 || ((flags & LWA_ALPHA) != 0 && alpha < 255);
}

struct FillSearch {
    HMONITOR monitor = nullptr;
    uint32_t ownerPid = 0;
};

BOOL CALLBACK VisitFromTheTop(HWND window, LPARAM parameter) {
    auto& search = *reinterpret_cast<FillSearch*>(parameter);
    if (!IsWindowVisible(window) || IsIconic(window) || !CoversMonitor(window, search.monitor))
        return TRUE;
    if (IsSeeThroughWindow(window))
        return TRUE;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    search.ownerPid = owner;
    return FALSE;
}

void ResolveCapturedTarget(uint32_t& ownerPid, HMONITOR& monitor) {
    ownerPid = 0;
    monitor = nullptr;
    HWND window = nullptr;
    {
        const auto capture = MediaState().wgcCap.Read();
        if (!capture)
            return;
        capture->GetTargetIdentity(&window, &monitor);
    }
    if (window) {
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        ownerPid = owner;
        monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        return;
    }
    monitor = monitor ? monitor : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    ownerPid = FindProcessFillingMonitor(monitor);
}

}  // namespace

bool CapturedHdrGame::Observe(const Observation& now, uint64_t nowMs) {
    const uint32_t before = pid_;
    const bool shown = now.pid != 0 && now.fillsCapture;
    if (shown && now.hdr) {
        pid_ = now.pid;
        lastHdrMs_ = nowMs;
    } else if (!shown || pid_ != now.pid || nowMs - lastHdrMs_ >= kLeftHdrAfterMs) {
        pid_ = 0;
    }
    return (before != 0) != (pid_ != 0);
}

bool IsSeeThroughWindow(HWND window) {
    constexpr LONG_PTR kOverlayStyles = WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    return (style & kOverlayStyles) != 0 || ((style & WS_EX_LAYERED) != 0 && IsLayeredSeeThrough(window)) ||
           ce::screen_grab_privacy::IsWindowCloaked(window) || ce::screen_grab_privacy::IsIgnoredShellWindow(window);
}

uint32_t FindProcessFillingMonitor(HMONITOR monitor) {
    if (!monitor)
        return 0;
    FillSearch search{monitor, 0};
    EnumWindows(VisitFromTheTop, reinterpret_cast<LPARAM>(&search));
    return search.ownerPid;
}

bool ProcessFillsMonitor(uint32_t pid, HMONITOR monitor) {
    return pid != 0 && FindProcessFillingMonitor(monitor) == pid;
}

void WatchSourceDisplay(bool atOnce) {
    MediaSessionState& media = MediaState();
    if (media.pSharedMem)
        media.sourceDisplay->Watch(media.pSharedMem->ReadSourcePresentation(), GetTickCount64(), atOnce);
}

void WatchCapturedHdrGame(bool atOnce) {
    MediaSessionState& media = MediaState();
    const uint64_t nowMs = GetTickCount64();
    if (!atOnce && nowMs - media.capturedHdrGameLookedMs < kLookEveryMs)
        return;
    media.capturedHdrGameLookedMs = nowMs;

    uint32_t capturedPid = 0;
    HMONITOR capturedMonitor = nullptr;
    ResolveCapturedTarget(capturedPid, capturedMonitor);

    CapturedHdrGame::Observation now;
    if (media.pSharedMem && capturedPid != 0) {
        // Resolve the captured window/monitor owner directly so another game becoming session source cannot
        // strip absolute HDR calibration from the picture actually being recorded.
        const SourcePresentation target = media.pSharedMem->ReadProcessPresentation(capturedPid);
        now.pid = capturedPid;
        now.fillsCapture = true;
        if (target.color == PresentedColor::UndeclaredScRgb && capturedPid == media.pSharedMem->GetSourcePid())
            media.sourceDisplay->Watch(target, nowMs, atOnce);
        now.hdr = PresentsHdrOn(target.color, target.color == PresentedColor::UndeclaredScRgb &&
                                                  media.sourceDisplay->IsHdr(target, nowMs, capturedMonitor));
    }
    if (!media.capturedHdrGame.Observe(now, nowMs))
        return;
    const bool active = media.capturedHdrGame.Active();
    media.capturesHdrGame.store(active, std::memory_order_release);
    LogInfo("[Media] The captured picture is %s (target pid=%u hmon=0x%p hdr=%d fills=%d); an SDR recording is "
            "calibrated for it",
            active ? "an HDR game" : "the desktop", now.pid, capturedMonitor, now.hdr ? 1 : 0,
            now.fillsCapture ? 1 : 0);
}

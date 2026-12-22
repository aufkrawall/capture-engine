#include "captured_hdr_game.h"

#include "common/capture/screen_grab_privacy.h"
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

// Overlays cover the whole screen without hiding what is below them.
bool IsSeeThrough(HWND window) {
    constexpr LONG_PTR kOverlayStyles = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    return (GetWindowLongPtrW(window, GWL_EXSTYLE) & kOverlayStyles) != 0 ||
           ce::screen_grab_privacy::IsWindowCloaked(window) || ce::screen_grab_privacy::IsIgnoredShellWindow(window);
}

struct FillSearch {
    uint32_t pid = 0;
    HMONITOR monitor = nullptr;
    bool found = false;
};

BOOL CALLBACK VisitFromTheTop(HWND window, LPARAM parameter) {
    auto& search = *reinterpret_cast<FillSearch*>(parameter);
    if (!IsWindowVisible(window) || IsIconic(window) || !CoversMonitor(window, search.monitor))
        return TRUE;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    if (owner == search.pid) {
        search.found = true;
        return FALSE;
    }
    return IsSeeThrough(window) ? TRUE : FALSE;
}

bool FillsTheCapture(uint32_t pid) {
    HWND window = nullptr;
    HMONITOR monitor = nullptr;
    {
        const auto capture = MediaState().wgcCap.Read();
        if (!capture)
            return false;
        capture->GetTargetIdentity(&window, &monitor);
    }
    if (window) {
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        return owner == pid;
    }
    return ProcessFillsMonitor(pid, monitor ? monitor : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY));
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

bool ProcessFillsMonitor(uint32_t pid, HMONITOR monitor) {
    if (pid == 0 || !monitor)
        return false;
    FillSearch search{pid, monitor, false};
    EnumWindows(VisitFromTheTop, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

void WatchCapturedHdrGame(bool atOnce) {
    MediaSessionState& media = MediaState();
    const uint64_t nowMs = GetTickCount64();
    if (!atOnce && nowMs - media.capturedHdrGameLookedMs < kLookEveryMs)
        return;
    media.capturedHdrGameLookedMs = nowMs;

    CapturedHdrGame::Observation now;
    if (media.pSharedMem) {
        now.pid = media.pSharedMem->GetSourcePid();
        now.hdr = now.pid != 0 && media.pSharedMem->GetIsHDR();
    }
    // Without an HDR game there is nothing to look for among the windows.
    now.fillsCapture = (now.hdr || media.capturedHdrGame.Active()) && FillsTheCapture(now.pid);
    if (!media.capturedHdrGame.Observe(now, nowMs))
        return;
    const bool active = media.capturedHdrGame.Active();
    media.capturesHdrGame.store(active, std::memory_order_release);
    LogInfo("[Media] The captured picture is %s (attached pid=%u hdr=%d fills=%d); an SDR recording is calibrated for it",
            active ? "an HDR game" : "the desktop", now.pid, now.hdr ? 1 : 0, now.fillsCapture ? 1 : 0);
}

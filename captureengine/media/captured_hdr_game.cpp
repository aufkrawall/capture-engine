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
    FilledMonitorWindow hit{};
};

BOOL CALLBACK VisitFromTheTop(HWND window, LPARAM parameter) {
    auto& search = *reinterpret_cast<FillSearch*>(parameter);
    if (!IsWindowVisible(window) || IsIconic(window) || !CoversMonitor(window, search.monitor))
        return TRUE;
    if (IsSeeThroughWindow(window))
        return TRUE;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    search.hit = {owner, window};
    return FALSE;
}

bool SameRootWindow(uint32_t reportedWindow, HWND targetWindow) {
    if (reportedWindow == 0 || !targetWindow)
        return false;
    const HWND reported = static_cast<HWND>(LongToHandle(static_cast<LONG>(reportedWindow)));
    if (reported == targetWindow)
        return true;
    const HWND reportedRoot = GetAncestor(reported, GA_ROOT);
    const HWND targetRoot = GetAncestor(targetWindow, GA_ROOT);
    return reportedRoot != nullptr && reportedRoot == (targetRoot ? targetRoot : targetWindow);
}

bool ReportMatchesTargetWindow(const PresentedSwapchain& report, const PresentedSwapchain& other,
                               bool reportSameRoot, bool otherSameRoot) {
    if (report.color == PresentedColor::NotReported)
        return false;
    if (report.window != 0)
        return reportSameRoot;
    if (other.window == 0)
        return true;
    return otherSameRoot && PresentedColorReports::SameKnownSize(report.pixels, other.pixels);
}

void ResolveCapturedTarget(uint32_t& ownerPid, HWND& targetWindow, HMONITOR& monitor) {
    ownerPid = 0;
    targetWindow = nullptr;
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
        targetWindow = window;
        monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        return;
    }
    monitor = monitor ? monitor : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const FilledMonitorWindow filled = FindWindowFillingMonitor(monitor);
    ownerPid = filled.ownerPid;
    targetWindow = filled.window;
}

}  // namespace

bool CapturedHdrGame::Observe(const Observation& now, uint64_t nowMs) {
    const uint32_t before = pid_;
    const bool shown = now.pid != 0 && now.fillsCapture;
    if (shown && now.hdr) {
        pid_ = now.pid;
        window_ = now.window;
        lastHdrMs_ = nowMs;
    } else if (!shown || pid_ != now.pid || window_ != now.window || nowMs - lastHdrMs_ >= kLeftHdrAfterMs) {
        pid_ = 0;
        window_ = 0;
    }
    return (before != 0) != (pid_ != 0);
}

bool IsSeeThroughWindow(HWND window) {
    constexpr LONG_PTR kOverlayStyles = WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    return (style & kOverlayStyles) != 0 || ((style & WS_EX_LAYERED) != 0 && IsLayeredSeeThrough(window)) ||
           ce::screen_grab_privacy::IsWindowCloaked(window) || ce::screen_grab_privacy::IsIgnoredShellWindow(window);
}

FilledMonitorWindow FindWindowFillingMonitor(HMONITOR monitor) {
    if (!monitor)
        return {};
    FillSearch search{monitor, {}};
    EnumWindows(VisitFromTheTop, reinterpret_cast<LPARAM>(&search));
    return search.hit;
}

uint32_t FindProcessFillingMonitor(HMONITOR monitor) {
    return FindWindowFillingMonitor(monitor).ownerPid;
}

PresentedColor SettleTargetWindowColor(const PresentedSwapchain& dxgi, const PresentedSwapchain& vulkan,
                                       bool dxgiSameRoot, bool vulkanSameRoot) {
    const bool haveDxgi = ReportMatchesTargetWindow(dxgi, vulkan, dxgiSameRoot, vulkanSameRoot);
    const bool haveVulkan = ReportMatchesTargetWindow(vulkan, dxgi, vulkanSameRoot, dxgiSameRoot);
    // The surface can be a child of the window the game gave to DXGI. Both belong to the captured window here, so only
    // different sizes tell two pictures apart, also in one and the same window: PictureOf() would join those.
    if (haveDxgi && haveVulkan) {
        if (dxgi.pixels != 0 && vulkan.pixels != 0 &&
            !PresentedColorReports::SameKnownSize(dxgi.pixels, vulkan.pixels))
            return dxgi.pixels > vulkan.pixels ? dxgi.color : vulkan.color;
        if (dxgi.window != 0 && vulkan.window != 0)
            return SettlePresentedColor(dxgi.color, vulkan.color);
    }
    return PresentedColorReports::PictureOf(haveDxgi ? dxgi : PresentedSwapchain{},
                                            haveVulkan ? vulkan : PresentedSwapchain{})
        .color;
}

SourcePresentation ReadTargetWindowPresentation(const SharedMemoryLayout& sharedMemory, uint32_t pid,
                                                HWND targetWindow) {
    if (pid == 0)
        return {};
    for (;;) {
        SourcePresentation now;
        now.source = {pid, 0};
        now.rendererPid = pid;
        const uint64_t claim = sharedMemory.runtimeState.VulkanRendererClaimForClient(pid);
        if (claim != 0 && ce::vulkan_layer_claim::ClientPid(claim) == pid &&
            sharedMemory.PresentedColors().Of(ce::vulkan_layer_claim::RendererPid(claim)) !=
                PresentedColor::NotReported) {
            now.rendererPid = ce::vulkan_layer_claim::RendererPid(claim);
        }
        const PresentedSwapchain dxgi =
            sharedMemory.PresentedColors().Of(now.rendererPid, PresentedColorObserver::kDxgi);
        const PresentedSwapchain vulkan =
            sharedMemory.PresentedColors().Of(now.rendererPid, PresentedColorObserver::kVulkan);
        if (sharedMemory.runtimeState.VulkanRendererClaimForClient(pid) != claim)
            continue;
        if (!targetWindow) {
            const PresentedSwapchain picture = sharedMemory.PresentedColors().PictureOf(now.rendererPid);
            now.color = picture.color;
            now.window = picture.window;
            return now;
        }
        const bool dxgiSameRoot = SameRootWindow(dxgi.window, targetWindow);
        const bool vulkanSameRoot = SameRootWindow(vulkan.window, targetWindow);
        now.color = SettleTargetWindowColor(dxgi, vulkan, dxgiSameRoot, vulkanSameRoot);
        if (now.color != PresentedColor::NotReported)
            now.window = HandleToULong(targetWindow);
        return now;
    }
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
    HWND capturedWindow = nullptr;
    HMONITOR capturedMonitor = nullptr;
    ResolveCapturedTarget(capturedPid, capturedWindow, capturedMonitor);

    CapturedHdrGame::Observation now;
    if (media.pSharedMem && capturedPid != 0) {
        // Resolve the captured window itself so neither another game nor another window of the same process can
        // miscalibrate the picture actually being recorded.
        const SourcePresentation target = ReadTargetWindowPresentation(*media.pSharedMem, capturedPid, capturedWindow);
        const HWND rootWindow = capturedWindow ? GetAncestor(capturedWindow, GA_ROOT) : nullptr;
        now.pid = capturedPid;
        now.window = reinterpret_cast<uintptr_t>(rootWindow ? rootWindow : capturedWindow);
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
    LogInfo("[Media] The captured picture is %s (target pid=%u hwnd=0x%p hmon=0x%p hdr=%d fills=%d); an SDR recording "
            "is calibrated for it",
            active ? "an HDR game" : "the desktop", now.pid, capturedWindow, capturedMonitor, now.hdr ? 1 : 0,
            now.fillsCapture ? 1 : 0);
}

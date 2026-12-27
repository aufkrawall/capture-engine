#include "screenshot.h"

#include "common/graphics/hdr_tonemap_policy.h"
#include "common/platform/ffmpeg_runtime_names.h"
#include "common/logging/log_privacy.h"
#include "common/logging/logging.h"
#include "common/platform/monitor_selection.h"
#include "common/platform/raii_helpers.h"
#include "common/capture/reserved_capture_output.h"
#include "common/platform/ansi_path.h"
#include "common/platform/secure_dll_loading.h"
#include "common/ipc/session_ipc_security.h"
#include "common/ipc/shared_defs.h"
#include "captured_hdr_game.h"
#include "display_color.h"
#include "screenshot_encoding.h"
#include "screenshot_fallback.h"
#include "screenshot_wgc.h"
#include "source_window.h"

// clang-format off
#include <windows.h>
// clang-format on

#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

// Captureengine-internal helper defined in media_main_window.cpp (same binary).

namespace {

using ce::screenshot::kMaximumScreenshotDimension;
using ce::screenshot::MakeRawScreenshot;
using ce::screenshot::RawScreenshot;
using ce::screenshot::ReadRawScreenshot;
using ce::screenshot::SaveRawScreenshot;
using ce::screenshot::ScreenshotOutputColorSpace;
using ce::screenshot::PublishedScreenshotPaths;
using ce::screenshot::ScreenshotPublication;

constexpr DWORD kHookScreenshotTimeoutMs = 15000;

std::atomic<uint64_t> g_screenshotRequestSequence{1};
std::mutex g_screenshotMutex;

using ce::HandleGuard;
using ce::screenshot::WideToUtf8;

class MappedViewGuard {
public:
    explicit MappedViewGuard(void* view) : view_(view) {}
    ~MappedViewGuard() {
        if (view_)
            UnmapViewOfFile(view_);
    }

private:
    void* view_ = nullptr;
};

class ComInitializer {
public:
    ComInitializer() : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComInitializer() {
        if (SUCCEEDED(result_))
            CoUninitialize();
    }
    bool IsUsable() const {
        return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT result_ = E_FAIL;
};

std::filesystem::path ReadyPathForPart(const std::filesystem::path& partPath) {
    std::wstring ready = partPath.wstring();
    if (ready.size() <= 5 || ready.compare(ready.size() - 5, 5, L".part") != 0)
        return {};
    ready.resize(ready.size() - 5);
    ready += L".ready";
    return ready;
}

void CleanupHookPayload(const std::filesystem::path& partPath) {
    DeleteFileW(partPath.c_str());
    const std::filesystem::path readyPath = ReadyPathForPart(partPath);
    if (!readyPath.empty())
        DeleteFileW(readyPath.c_str());
}

bool IsSourceProcessAlive(uint32_t processId) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD exitCode = 0;
    const bool alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
}

void SignalNamedScreenshotEvent(const char* eventName) {
    if (!eventName || eventName[0] == '\0')
        return;
    if (HANDLE event = OpenEventA(EVENT_MODIFY_STATE, FALSE, eventName)) {
        SetEvent(event);
        CloseHandle(event);
    }
}

void ResetScreenshotRequestState(SharedMemoryLayout* sharedMemory) {
    if (!sharedMemory)
        return;
    sharedMemory->runtimeState.screenshotRequestId.store(0, std::memory_order_release);
    sharedMemory->runtimeState.screenshotCompletedRequestId.store(0, std::memory_order_release);
    sharedMemory->runtimeState.screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Idle),
                                                      std::memory_order_release);
    sharedMemory->runtimeState.screenshotError.store(ERROR_SUCCESS, std::memory_order_relaxed);
    sharedMemory->runtimeState.screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None),
                                                           std::memory_order_relaxed);
    memset(sharedMemory->runtimeState.screenshotPath, 0, sizeof(sharedMemory->runtimeState.screenshotPath));
    memset(sharedMemory->runtimeState.screenshotCompletionEventName, 0,
           sizeof(sharedMemory->runtimeState.screenshotCompletionEventName));
}

// The desktop readback paths (WGC monitor item / GDI) capture this display.
HMONITOR ResolveDesktopCaptureMonitor() {
    return MonitorFromWindow(GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
}

ce::display_color::Mode DisplayModeOf(HMONITOR monitor) {
    return ce::display_color::Displays().ModeOf(monitor);
}

// The game that was asked for its picture, and the display it was on then.
struct HookedGame {
    SourceClaim source;
    HMONITOR monitor = nullptr;
};

bool TryHookScreenshot(const std::filesystem::path& outputDirectory, RawScreenshot& screenshot, HookedGame& game) {
    game = {};
    HandleGuard discovery(OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY));
    if (!discovery.get())
        return false;
    auto* discoveryInfo =
        static_cast<DiscoveryInfo*>(MapViewOfFile(discovery.get(), FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    if (!discoveryInfo)
        return false;
    MappedViewGuard discoveryView(discoveryInfo);
    if (!ValidateDiscoveryInfo(discoveryInfo) || discoveryInfo->GetInjectPid() == 0)
        return false;

    wchar_t sharedMemoryName[64]{};
    GenerateSharedMemName(sharedMemoryName, std::size(sharedMemoryName), discoveryInfo->GetInjectPid());
    HandleGuard mapping(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, sharedMemoryName));
    if (!mapping.get())
        return false;
    auto* sharedMemory = static_cast<SharedMemoryLayout*>(
        MapViewOfFile(mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SharedMemoryLayout)));
    if (!sharedMemory)
        return false;
    MappedViewGuard sharedMemoryView(sharedMemory);
    if (!ValidateSharedMemory(sharedMemory) || sharedMemory->GetVersion() != SHARED_MEMORY_VERSION)
        return false;
    const SourcePresentation source = sharedMemory->ReadSourcePresentation();
    const uint32_t sourcePid = source.source.pid;
    if (sourcePid == 0) {
        LogInfo("[Screenshot] No active injected source; selecting desktop capture without a hook wait");
        return false;
    }
    // The hook lives inside the source process and dies with it. A stale
    // sourcePid after a game exit must never block the desktop fallback for
    // the full hook timeout: verify liveness before publishing a request and
    // leave the protocol state clean for the next injected source.
    if (!IsSourceProcessAlive(sourcePid)) {
        LogInfo("[Screenshot] Injected source PID %lu is gone; selecting desktop capture without a hook wait",
                static_cast<unsigned long>(sourcePid));
        ResetScreenshotRequestState(sharedMemory);
        return false;
    }
    // HDR state and SDR white must be those of the display the game shows its picture on.
    game = {source.source, MonitorOfSource(source)};
    // A game that ends takes its hook along: the wait ends with it. Not every game lets itself be opened.
    const HandleGuard sourceProcess(OpenProcess(SYNCHRONIZE, FALSE, sourcePid));

    const auto currentStatus = static_cast<ScreenshotRequestStatus>(
        sharedMemory->runtimeState.screenshotStatus.load(std::memory_order_acquire));
    if (currentStatus == ScreenshotRequestStatus::Pending || currentStatus == ScreenshotRequestStatus::Writing)
        return false;

    const uint32_t processId = GetCurrentProcessId();
    for (uint32_t attempt = 0; attempt < 16; ++attempt) {
        const uint64_t requestId = g_screenshotRequestSequence.fetch_add(1, std::memory_order_relaxed);
        wchar_t rawName[160]{};
        _snwprintf_s(rawName, std::size(rawName), _TRUNCATE, L"._ce_screenshot_p%08X_r%016llX.raw.part", processId,
                     static_cast<unsigned long long>(requestId));
        const std::filesystem::path partPath = outputDirectory / rawName;
        if (GetFileAttributesW(partPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            continue;
        const std::string partPathUtf8 = WideToUtf8(partPath.wstring());
        if (partPathUtf8.empty() || partPathUtf8.size() >= sizeof(sharedMemory->runtimeState.screenshotPath))
            return false;

        char eventName[128]{};
        snprintf(eventName, sizeof(eventName), "Local\\CE_Screenshot_%08X_%016llX", processId,
                 static_cast<unsigned long long>(requestId));
        HandleGuard completionEvent(
            CreateEventA(ce::session_ipc_security::SharedSecurityAttributes(), FALSE, FALSE, eventName));
        if (!completionEvent.get() || GetLastError() == ERROR_ALREADY_EXISTS)
            continue;

        if (!sharedMemory->runtimeState.PostScreenshotRequest(requestId, sourcePid, partPathUtf8, eventName,
                                                              source.source.attachment))
            return false;

        // Close the TOCTOU window where another game became the session source after ReadSourcePresentation() and
        // before PostScreenshotRequest(); if a transition already occurred, cancel and signal immediately.
        const SourceClaim activeAfterPost = sharedMemory->GetSource();
        if (activeAfterPost != source.source) {
            char cancelledEvent[128]{};
            if (sharedMemory->runtimeState.CancelPendingScreenshotIfNotFor(
                    activeAfterPost.pid, activeAfterPost.attachment, cancelledEvent, sizeof(cancelledEvent))) {
                SignalNamedScreenshotEvent(cancelledEvent);
            }
        }

        const HANDLE waits[] = {completionEvent.get(), sourceProcess.get()};
        const DWORD waitCount = sourceProcess.get() ? 2u : 1u;
        const DWORD waitResult = WaitForMultipleObjects(waitCount, waits, FALSE, kHookScreenshotTimeoutMs);
        // Trust the authoritative release-published terminal request id regardless of which wait handle fired, so a
        // screenshot completed just as the target exited or the deadline elapsed is never discarded.
        const bool completed =
            sharedMemory->runtimeState.screenshotCompletedRequestId.load(std::memory_order_acquire) == requestId;
        const auto status = static_cast<ScreenshotRequestStatus>(
            sharedMemory->runtimeState.screenshotStatus.load(std::memory_order_acquire));
        const auto payloadKind = static_cast<ScreenshotPayloadKind>(
            sharedMemory->runtimeState.screenshotPayloadKind.load(std::memory_order_acquire));
        const uint32_t error = sharedMemory->runtimeState.screenshotError.load(std::memory_order_acquire);
        const bool requestStillOurs =
            sharedMemory->runtimeState.screenshotRequestId.load(std::memory_order_acquire) == requestId;
        if (requestStillOurs)
            sharedMemory->runtimeState.screenshotRequestId.store(0, std::memory_order_release);

        if (!completed || status != ScreenshotRequestStatus::Succeeded || payloadKind != ScreenshotPayloadKind::RawV2) {
            LogWarn("[Screenshot] Hook request %llu failed (wait=%lu status=%u error=%u)",
                    static_cast<unsigned long long>(requestId), waitResult, static_cast<unsigned>(status), error);
            CleanupHookPayload(partPath);
            if (requestStillOurs)
                ResetScreenshotRequestState(sharedMemory);
            return false;
        }

        const std::filesystem::path readyPath = ReadyPathForPart(partPath);
        if (!readyPath.empty() && ReadRawScreenshot(readyPath, requestId, screenshot)) {
            DeleteFileW(readyPath.c_str());
            return true;
        }
        LogError("[Screenshot] Hook published a truncated or invalid raw payload");
        CleanupHookPayload(partPath);
        return false;
    }
    return false;
}

float QuerySdrWhiteNits(HMONITOR monitor) {
    // Tone-map calibration must use the SDR content brightness of the display
    // the captured content lives on; it differs per monitor in HDR setups.
    constexpr float kFallbackNits = 203.0f;
    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) {
        LogWarn("[Screenshot] Windows SDR white-level query unavailable; using %.1f-nit fallback", kFallbackNits);
        return kFallbackNits;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        LONG result = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (result != ERROR_SUCCESS || pathCount == 0)
            break;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (result == ERROR_INSUFFICIENT_BUFFER)
            continue;
        if (result != ERROR_SUCCESS)
            break;
        paths.resize(pathCount);
        for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
            sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sourceName.header.size = sizeof(sourceName);
            sourceName.header.adapterId = path.sourceInfo.adapterId;
            sourceName.header.id = path.sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS ||
                !ce::monitor_selection::GdiDeviceNamesMatch(sourceName.viewGdiDeviceName, monitorInfo.szDevice)) {
                continue;
            }
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
            DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
            whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            whiteLevel.header.size = sizeof(whiteLevel);
            whiteLevel.header.adapterId = path.targetInfo.adapterId;
            whiteLevel.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel != 0) {
                const float nits = ce::monitor_selection::SdrWhiteNitsFromLevel(whiteLevel.SDRWhiteLevel);
                LogInfo("[Screenshot] Windows SDR white level: raw=%lu nits=%.1f monitor=%s",
                        static_cast<unsigned long>(whiteLevel.SDRWhiteLevel), nits,
                        WideToUtf8(monitorInfo.szDevice).c_str());
                return nits;
            }
            break;
        }
        break;
    }
    LogWarn("[Screenshot] Windows SDR white-level query unavailable; using %.1f-nit fallback", kFallbackNits);
    return kFallbackNits;
}

bool IsCapturableWindow(HWND hwnd) {
    return hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd) && hwnd != GetDesktopWindow() &&
           hwnd != GetShellWindow();
}

struct ActiveInjectSource {
    uint32_t pid = 0;
    uint32_t attachment = 0;
    bool isHdr = false;
    HWND window = nullptr;  // it presents in
};

ActiveInjectSource QueryActiveInjectSource() {
    HandleGuard discovery(OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY));
    if (!discovery.get())
        return {};
    auto* discoveryInfo =
        static_cast<DiscoveryInfo*>(MapViewOfFile(discovery.get(), FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    if (!discoveryInfo)
        return {};
    MappedViewGuard discoveryView(discoveryInfo);
    if (!ValidateDiscoveryInfo(discoveryInfo) || discoveryInfo->GetInjectPid() == 0)
        return {};

    wchar_t sharedMemoryName[64]{};
    GenerateSharedMemName(sharedMemoryName, std::size(sharedMemoryName), discoveryInfo->GetInjectPid());
    HandleGuard mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, sharedMemoryName));
    if (!mapping.get())
        return {};
    auto* sharedMemory =
        static_cast<SharedMemoryLayout*>(MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, sizeof(SharedMemoryLayout)));
    if (!sharedMemory)
        return {};
    MappedViewGuard sharedMemoryView(sharedMemory);
    if (!ValidateSharedMemory(sharedMemory) || sharedMemory->GetVersion() != SHARED_MEMORY_VERSION)
        return {};
    const SourcePresentation source = sharedMemory->ReadSourcePresentation();
    if (!source.source || !IsSourceProcessAlive(source.source.pid))
        return {};
    return {source.source.pid, source.source.attachment,
            PresentsHdrOn(source.color, source.color == PresentedColor::UndeclaredScRgb &&
                                            DisplayModeOf(MonitorOfSource(source)) != ce::display_color::Mode::kSdr),
            WindowOfSource(source)};
}

bool IsWindowOwnedByPid(HWND hwnd, uint32_t pid) {
    if (!hwnd || pid == 0)
        return false;
    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    return windowPid == pid;
}

HWND ResolveWgcTargetWindow(const ActiveInjectSource& source) {
    HWND foreground = GetForegroundWindow();
    if (source.pid != 0) {
        if (IsCapturableWindow(foreground) && IsWindowOwnedByPid(foreground, source.pid))
            return foreground;
        const HWND hookedWindow = source.window ? GetAncestor(source.window, GA_ROOT) : nullptr;
        if (IsCapturableWindow(hookedWindow))
            return hookedWindow;
    }
    return IsCapturableWindow(foreground) ? foreground : nullptr;
}

HMONITOR ResolveWgcTargetMonitor(HWND targetWindow) {
    if (targetWindow) {
        if (HMONITOR monitor = MonitorFromWindow(targetWindow, MONITOR_DEFAULTTONEAREST))
            return monitor;
    }
    if (HWND foreground = GetForegroundWindow()) {
        if (HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST))
            return monitor;
    }
    return ResolveDesktopCaptureMonitor();
}

// Reads what `pid` presents in `targetWindow` on `monitor`, independent of which process owns the session source.
bool ProcessPresentsHdrOn(uint32_t pid, HWND targetWindow, HMONITOR monitor, PresentedColor* colorOut = nullptr,
                          ce::display_color::Mode* displayModeOut = nullptr) {
    if (colorOut)
        *colorOut = PresentedColor::NotReported;
    const ce::display_color::Mode displayMode = DisplayModeOf(monitor);
    if (displayModeOut)
        *displayModeOut = displayMode;
    if (pid == 0 || !IsSourceProcessAlive(pid))
        return false;
    HandleGuard discovery(OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY));
    if (!discovery.get())
        return false;
    auto* discoveryInfo =
        static_cast<DiscoveryInfo*>(MapViewOfFile(discovery.get(), FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    if (!discoveryInfo)
        return false;
    MappedViewGuard discoveryView(discoveryInfo);
    if (!ValidateDiscoveryInfo(discoveryInfo) || discoveryInfo->GetInjectPid() == 0)
        return false;

    wchar_t sharedMemoryName[64]{};
    GenerateSharedMemName(sharedMemoryName, std::size(sharedMemoryName), discoveryInfo->GetInjectPid());
    HandleGuard mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, sharedMemoryName));
    if (!mapping.get())
        return false;
    auto* sharedMemory =
        static_cast<SharedMemoryLayout*>(MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, sizeof(SharedMemoryLayout)));
    if (!sharedMemory)
        return false;
    MappedViewGuard sharedMemoryView(sharedMemory);
    if (!ValidateSharedMemory(sharedMemory) || sharedMemory->GetVersion() != SHARED_MEMORY_VERSION)
        return false;
    const SourcePresentation source = ReadTargetWindowPresentation(*sharedMemory, pid, targetWindow);
    if (colorOut)
        *colorOut = source.color;
    return PresentsHdrOn(source.color, source.color == PresentedColor::UndeclaredScRgb &&
                                           displayMode != ce::display_color::Mode::kSdr);
}

struct WgcTargetCalibration {
    uint32_t ownerPid = 0;
    HWND window = nullptr;
    HMONITOR monitor = nullptr;
    ce::display_color::Mode displayMode = ce::display_color::Mode::kUnknown;
    PresentedColor color = PresentedColor::NotReported;
    bool showsHdrGame = false;

    bool operator==(const WgcTargetCalibration&) const = default;
};

WgcTargetCalibration ObserveWgcTargetCalibration(HWND targetWindow, HMONITOR targetMonitor, bool windowMode) {
    WgcTargetCalibration state;
    if (windowMode && targetWindow && IsWindow(targetWindow)) {
        DWORD owner = 0;
        GetWindowThreadProcessId(targetWindow, &owner);
        state.ownerPid = owner;
        state.window = targetWindow;
        state.monitor = MonitorFromWindow(targetWindow, MONITOR_DEFAULTTONEAREST);
    } else {
        state.monitor = targetMonitor ? targetMonitor : ResolveDesktopCaptureMonitor();
        const FilledMonitorWindow filled = FindWindowFillingMonitor(state.monitor);
        state.ownerPid = filled.ownerPid;
        state.window = filled.window;
    }
    state.showsHdrGame =
        ProcessPresentsHdrOn(state.ownerPid, state.window, state.monitor, &state.color, &state.displayMode);
    return state;
}

// Validates target ownership, display mode, and HDR presentation before and after WGC capture so a game switch,
// monitor move, or HDR toggle during the frame wait cannot calibrate the saved image from stale state.
bool CaptureValidatedWgcScreenshot(RawScreenshot& screenshot, WgcScreenshotSource& taken, HWND targetWindow,
                                   HMONITOR targetMonitor, bool& showsHdrGame) {
    constexpr int kValidationAttempts = 2;
    showsHdrGame = false;
    const bool windowMode = targetWindow != nullptr;
    for (int attempt = 0; attempt < kValidationAttempts; ++attempt) {
        const WgcTargetCalibration before = ObserveWgcTargetCalibration(targetWindow, targetMonitor, windowMode);
        if (!TryWgcScreenshot(screenshot, taken, windowMode ? nullptr : targetMonitor, targetWindow))
            return false;
        const WgcTargetCalibration after =
            ObserveWgcTargetCalibration(targetWindow, taken.monitor ? taken.monitor : targetMonitor, windowMode);
        showsHdrGame = after.showsHdrGame;
        if (before == after)
            return true;
        LogWarn("[Screenshot] WGC target changed during capture (attempt %d of %d: pid %u->%u hmon 0x%p->0x%p "
                "color %s->%s display %s->%s)",
                attempt + 1, kValidationAttempts, before.ownerPid, after.ownerPid, before.monitor, after.monitor,
                PresentedColorName(before.color), PresentedColorName(after.color),
                ce::display_color::ModeName(before.displayMode), ce::display_color::ModeName(after.displayMode));
        if (attempt + 1 == kValidationAttempts) {
            taken.colorsUnverified = true;
            return true;
        }
    }
    return false;
}

// The screen has moved on while the hook's image was on its way: it is only asked for the game that made that one, and
// only while the game is on it. A game that does not fill `monitor` is taken by its window, without what is around it.
bool RetakeFromTheScreen(const SourceClaim& game, HMONITOR monitor, RawScreenshot& screenshot,
                         WgcScreenshotSource& taken) {
    const auto stillTheSessions = [&game](const ActiveInjectSource& now) {
        if (now.pid != 0 && SourceClaim{now.pid, now.attachment} == game)
            return true;
        LogWarn("[Screenshot] The game (pid=%u) is not the session's any more; no retake", game.pid);
        return false;
    };
    const ActiveInjectSource now = QueryActiveInjectSource();
    if (!stillTheSessions(now))
        return false;
    const bool fillsMonitor = ProcessFillsMonitor(now.pid, monitor);
    const HWND window = now.window ? GetAncestor(now.window, GA_ROOT) : nullptr;
    if (!fillsMonitor && !IsCapturableWindow(window)) {
        LogWarn("[Screenshot] The game (pid=%u) is not on the screen any more; no retake", game.pid);
        return false;
    }
    if (!TryWgcScreenshot(screenshot, taken, fillsMonitor ? monitor : nullptr, fillsMonitor ? nullptr : window))
        return false;
    // The capture takes a moment, in which the game can have ended and another one taken its place on the screen.
    if (!stillTheSessions(QueryActiveInjectSource()))
        return false;
    if (fillsMonitor && !ProcessFillsMonitor(game.pid, monitor)) {
        LogWarn("[Screenshot] The game (pid=%u) left the screen during the retake; not used", game.pid);
        return false;
    }
    return true;
}

// Saves what WGC took from `monitor`. An HDR game is in absolute nits; anything else may be the SDR desktop, whose
// white is where the Windows slider of that monitor puts it.
bool SaveWgcScreenshot(const std::filesystem::path& outputDirectory, const RawScreenshot& screenshot,
                       ScreenshotPublication& published, ScreenshotOutputColorSpace outputColorSpace, HMONITOR monitor,
                       bool showsHdrGame) {
    const bool needsSlider = !showsHdrGame && outputColorSpace != ScreenshotOutputColorSpace::PreserveSource;
    return SaveRawScreenshot(outputDirectory, screenshot, published, outputColorSpace,
                             needsSlider ? QuerySdrWhiteNits(monitor) : ce::hdr_tonemap::kReferenceDiffuseWhiteNitsF,
                             showsHdrGame ? ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr
                                          : ce::screenshot::ScreenshotHdrCalibration::DwmComposedAuto);
}

ScreenshotOutputColorSpace ResolveOutputColorSpace(const std::string& colorSpace) {
    if (colorSpace == "bt709")
        return ScreenshotOutputColorSpace::Bt709;
    if (colorSpace == "auto")
        return ScreenshotOutputColorSpace::PreserveSource;
    // "both" is the documented default; the configuration layer already
    // rejected anything else before it reached this call.
    return ScreenshotOutputColorSpace::SourceAndBt709;
}

const char* DescribeOutputColorSpace(ScreenshotOutputColorSpace outputColorSpace) {
    switch (outputColorSpace) {
        case ScreenshotOutputColorSpace::Bt709:
            return "BT.709 SDR PNG";
        case ScreenshotOutputColorSpace::SourceAndBt709:
            return "HDR AVIF plus BT.709 SDR PNG";
        default:
            return "preserve source";
    }
}

void LogPublication(const char* source, const ScreenshotPublication& published) {
    if (!published.hdrPath.empty()) {
        LogInfo("[Screenshot] Saved (%s HDR): %s", source,
                ce::privacy::CollapsePathForLog(WideToUtf8(published.hdrPath.wstring())).c_str());
    }
    if (!published.sdrPath.empty()) {
        LogInfo("[Screenshot] Saved (%s SDR): %s", source,
                ce::privacy::CollapsePathForLog(WideToUtf8(published.sdrPath.wstring())).c_str());
    }
}

bool TakeGdiScreenshot(RawScreenshot& screenshot, HMONITOR monitor) {
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo))
        return false;
    const RECT& area = monitorInfo.rcMonitor;
    const int width = area.right - area.left;
    const int height = area.bottom - area.top;
    if (width <= 0 || height <= 0 || width > static_cast<int>(kMaximumScreenshotDimension) ||
        height > static_cast<int>(kMaximumScreenshotDimension)) {
        return false;
    }

    HDC screen = GetDC(nullptr);
    HDC memory = screen ? CreateCompatibleDC(screen) : nullptr;
    HBITMAP bitmap = memory ? CreateCompatibleBitmap(screen, width, height) : nullptr;
    if (!screen || !memory || !bitmap) {
        if (bitmap)
            DeleteObject(bitmap);
        if (memory)
            DeleteDC(memory);
        if (screen)
            ReleaseDC(nullptr, screen);
        return false;
    }
    HGDIOBJ previous = SelectObject(memory, bitmap);
    const BOOL copied = BitBlt(memory, 0, 0, width, height, screen, area.left, area.top, SRCCOPY | CAPTUREBLT);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const uint32_t rowPitch = static_cast<uint32_t>(width) * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(rowPitch) * height);
    const int rows = copied ? GetDIBits(memory, bitmap, 0, height, pixels.data(), &info, DIB_RGB_COLORS) : 0;

    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return rows == height &&
           MakeRawScreenshot(pixels.data(), static_cast<uint32_t>(width), static_cast<uint32_t>(height), rowPitch,
                             ScreenshotPixelFormat::BGRA8, ScreenshotColorEncoding::SRGB, screenshot);
}

// The directory of the module this code is linked into: the package in both hosts (cengine.dll in a client,
// captureengine.exe in the runtime's own process). Not the executable's, which a client does not own.
std::filesystem::path CodeModuleDirectory() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CodeModuleDirectory), &module);
    return std::filesystem::path(ce::ansi_path::ModulePathW(module)).parent_path();
}

}  // namespace

ScreenshotResult TakeScreenshot(const std::string& screenshotDirectory, const std::string& colorSpace,
                                const std::string& captureMethod) {
    std::lock_guard<std::mutex> lock(g_screenshotMutex);
    const std::filesystem::path executableDirectory = ce::capture_output::GetPackageDirectory();
    // The AVIF writer delay-loads FFmpeg. Its runtime is loaded for this call from the package this code runs in,
    // without the process default search order: a client's process keeps its own (DR-39).
    DWORD dllSearchError = ERROR_SUCCESS;
    const std::vector<std::wstring> ffmpegRuntimePrefixes{ce::ffmpeg_runtime::kAvutilPrefix, ce::ffmpeg_runtime::kAvcodecPrefix,
                                                          ce::ffmpeg_runtime::kAvformatPrefix};
    if (!ce::security::PreloadScopedRuntimeDlls(CodeModuleDirectory() / L"ffmpeg", ffmpegRuntimePrefixes,
                                                &dllSearchError)) {
        LogError("[Screenshot] Failed to load the FFmpeg runtime: error %lu", dllSearchError);
        return {};
    }
    const std::filesystem::path outputDirectory =
        ce::capture_output::ResolveCaptureDirectory(screenshotDirectory, executableDirectory);

    ComInitializer com;
    if (!com.IsUsable()) {
        LogError("[Screenshot] COM initialization failed");
        return {};
    }

    RawScreenshot screenshot;
    ScreenshotPublication published;
    const ScreenshotOutputColorSpace outputColorSpace = ResolveOutputColorSpace(colorSpace);
    const HMONITOR desktopMonitor = ResolveDesktopCaptureMonitor();
    const ce::screenshot::ScreenshotCaptureMethod resolvedMethod =
        ce::screenshot::ResolveScreenshotCaptureMethod(captureMethod);
    LogInfo("[Screenshot] Output color policy: requested=%s resolved=%s capture_method=%s", colorSpace.c_str(),
            DescribeOutputColorSpace(outputColorSpace), captureMethod.c_str());

    if (resolvedMethod != ce::screenshot::ScreenshotCaptureMethod::Auto) {
        const ActiveInjectSource activeSource = QueryActiveInjectSource();
        const HWND targetWindow = ResolveWgcTargetWindow(activeSource);
        const HMONITOR targetMonitor = ResolveWgcTargetMonitor(targetWindow);
        WgcScreenshotSource taken;
        bool captured = false;
        bool showsHdrGame = false;
        const char* sourceLabel = "WGC monitor";
        if (resolvedMethod == ce::screenshot::ScreenshotCaptureMethod::WgcWindow) {
            if (targetWindow && CaptureValidatedWgcScreenshot(screenshot, taken, targetWindow, targetMonitor,
                                                              showsHdrGame)) {
                captured = true;
                sourceLabel = "WGC window";
            } else {
                LogWarn("[Screenshot] WGC window capture %s; falling back to WGC monitor capture",
                        targetWindow ? "failed" : "had no visible target window");
            }
        }
        if (!captured)
            captured = CaptureValidatedWgcScreenshot(screenshot, taken, nullptr, targetMonitor, showsHdrGame);
        if (captured) {
            if (SaveWgcScreenshot(outputDirectory, screenshot, published, outputColorSpace,
                                  taken.monitor ? taken.monitor : targetMonitor, showsHdrGame)) {
                LogPublication(sourceLabel, published);
                return {true, PublishedScreenshotPaths(published), taken.colorsUnverified};
            }
        }
        LogPublication(sourceLabel, published);
        LogError("[Screenshot] %s capture failed", sourceLabel);
        return {false, PublishedScreenshotPaths(published)};
    }

    HookedGame hookedGame;
    if (TryHookScreenshot(outputDirectory, screenshot, hookedGame)) {
        const HMONITOR hookMonitor = hookedGame.monitor ? hookedGame.monitor : desktopMonitor;
        bool colorUnverified = false;
        const ce::display_color::Mode display = DisplayModeOf(hookMonitor);
        if (ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(screenshot.header, display)) {
            LogWarn("[Screenshot] The hook could not see the game's colour space (Capture Engine attached after the "
                    "game set it; encoding=%u): retaking from the composed HDR desktop (WGC) instead of saving HDR "
                    "content as SDR. The retake shows what is on screen, overlays included",
                    screenshot.header.colorEncoding);
            RawScreenshot desktopShot;
            WgcScreenshotSource taken;
            if (RetakeFromTheScreen(hookedGame.source, hookMonitor, desktopShot, taken)) {
                // Whether the game shows HDR is what the hook does not know here.
                if (SaveWgcScreenshot(outputDirectory, desktopShot, published, outputColorSpace,
                                      taken.monitor ? taken.monitor : hookMonitor, false)) {
                    LogPublication("WGC retake", published);
                    return {true, PublishedScreenshotPaths(published), taken.colorsUnverified};
                }
                LogPublication("WGC retake", published);
                if (published.Any()) {
                    LogError("[Screenshot] WGC retake encoding failed after publishing part of its output");
                    return {false, PublishedScreenshotPaths(published)};
                }
            }
            colorUnverified = !ce::screenshot::SettleUndeclaredScRgb(screenshot.header, display);
            LogWarn("[Screenshot] WGC retake failed; saving the hook's image (encoding=%u display=%s) - its colours are "
                    "%s",
                    screenshot.header.colorEncoding, ce::display_color::ModeName(display),
                    colorUnverified ? "unverified" : "those the display shows");
        }
        // Direct swapchain HDR captures (HDR10 PQ and native scRGB) emit absolute
        // luminance calibrated to ITU-R BT.2408 203-nit diffuse white independent
        // of Windows' desktop SDR slider.
        if (SaveRawScreenshot(outputDirectory, screenshot, published, outputColorSpace,
                              ce::hdr_tonemap::kReferenceDiffuseWhiteNitsF,
                              ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr)) {
            LogPublication("hook", published);
            return {true, PublishedScreenshotPaths(published), colorUnverified};
        }
        LogPublication("hook", published);
        LogError("[Screenshot] Hook capture encoding failed%s",
                 (!published.hdrPath.empty() || !published.sdrPath.empty()) ? "" : "; no partial output was published");
        return {false, PublishedScreenshotPaths(published), colorUnverified};
    }

    // A hook failure may coincide with a handover. Check the original attachment around either readback.
    const HMONITOR fallbackMonitor = hookedGame.monitor ? hookedGame.monitor : desktopMonitor;
    // GDI cuts an HDR desktop off at white, so it is used for a display that is known to be SDR.
    const ce::display_color::Mode fallbackDisplay = DisplayModeOf(fallbackMonitor);
    if (fallbackDisplay != ce::display_color::Mode::kSdr) {
        bool showsHdrGame = false;
        WgcScreenshotSource taken;
        const bool captured = ce::screenshot::CaptureDesktopFallback(hookedGame.source, QueryActiveInjectSource, [&] {
            return CaptureValidatedWgcScreenshot(screenshot, taken, nullptr, fallbackMonitor, showsHdrGame);
        });
        LogInfo("[Screenshot] Desktop display is %s; using WGC readback (hdrGame=%d gameMonitor=%d captured=%d)",
                ce::display_color::ModeName(fallbackDisplay), showsHdrGame ? 1 : 0, hookedGame.monitor ? 1 : 0,
                captured ? 1 : 0);
        if (captured) {
            if (SaveWgcScreenshot(outputDirectory, screenshot, published, outputColorSpace,
                                  taken.monitor ? taken.monitor : fallbackMonitor, showsHdrGame)) {
                LogPublication("WGC", published);
                return {true, PublishedScreenshotPaths(published), taken.colorsUnverified};
            }
        }
        LogPublication("WGC", published);
        if (fallbackDisplay == ce::display_color::Mode::kHdr || published.Any()) {
            LogError("[Screenshot] HDR WGC capture failed; refusing to publish a clipped SDR fallback");
            return {false, PublishedScreenshotPaths(published)};
        }
    }

    const bool colorUnverified = fallbackDisplay == ce::display_color::Mode::kUnknown;
    if (!ce::screenshot::CaptureDesktopFallback(hookedGame.source, QueryActiveInjectSource, [&] {
            return TakeGdiScreenshot(screenshot, fallbackMonitor);
        }) ||
        !SaveRawScreenshot(outputDirectory, screenshot, published, outputColorSpace)) {
        LogPublication("GDI", published);
        LogError("[Screenshot] GDI capture failed%s",
                 (!published.hdrPath.empty() || !published.sdrPath.empty()) ? "" : "; no partial output was published");
        return {false, PublishedScreenshotPaths(published)};
    }
    LogPublication("GDI", published);
    return {true, PublishedScreenshotPaths(published), colorUnverified};
}

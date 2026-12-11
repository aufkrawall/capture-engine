#include "frontend/tray/tray.h"
#include "frontend/tray/tray_menu_theme.h"
#include "include/cengine/cengine.h"
#include <shellapi.h>

#include <cstdarg>
#include <cstdio>

static constexpr UINT_PTR BLINK_TIMER_ID = 1001;
static constexpr UINT BLINK_INTERVAL_MS = 500;

TrayIcon::TrayIcon(HINSTANCE hInstance, Callbacks callbacks)
    : hInstance(hInstance),
      callbacks(std::move(callbacks)) {
    InitWindow();
    InitIcon();
}

TrayIcon::TrayIcon(HINSTANCE hInstance, std::function<void()> onQuit, std::function<void()> onOpenConfig)
    : hInstance(hInstance) {
    callbacks.onQuit = std::move(onQuit);
    callbacks.onOpenConfig = std::move(onOpenConfig);
    InitWindow();
    InitIcon();
}

TrayIcon::~TrayIcon() {
    Remove();
    if (hWnd)
        DestroyWindow(hWnd);
}

void TrayIcon::Log(int32_t level, const char* format, ...) const {
    if (!callbacks.log)
        return;
    char message[512];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    callbacks.log(level, message);
}

void TrayIcon::InitWindow() {
    taskbarCreatedMessage = RegisterWindowMessageA("TaskbarCreated");
    if (taskbarCreatedMessage == 0)
        Log(CE_LOG_WARN, "[Tray] Failed to register Explorer taskbar recreation message (error=%lu)", GetLastError());
    // A second launch of captureengine.exe wakes this instance instead of starting a runtime (llm-wiki/webui.md,
    // invariant 4.3). The id is session-wide, so both processes agree on it without sharing a header constant.
    wakeMessage = RegisterWindowMessageW(L"CaptureEngine_OpenUi");
    if (wakeMessage == 0)
        Log(CE_LOG_WARN, "[Tray] Failed to register the wake message (error=%lu)", GetLastError());

    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = "CaptureEngineTray";

    RegisterClassExA(&wc);

    // Use a hidden top-level tool window instead of a message-only window so
    // Explorer can observe a real UI window during launch and clear the startup
    // wait cursor promptly. Mark WS_EX_TOPMOST so popup menus owned by this window
    // inherit topmost status over the taskbar and fullscreen games.
    hWnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, "CaptureEngineTray", "CaptureEngine",
                           WS_POPUP, 0, 0, 0, 0, NULL, NULL, hInstance, this);
    if (!hWnd) {
        Log(CE_LOG_ERROR, "[Tray] Failed to create notification window (error=%lu)", GetLastError());
        return;
    }
    ShowWindow(hWnd, SW_HIDE);
    UpdateWindow(hWnd);
    // A medium-integrity launch has to reach this window even when the tray runs as administrator; without this
    // the post is filtered by UIPI and "already running" would silently do nothing.
    if (wakeMessage != 0)
        ChangeWindowMessageFilterEx(hWnd, wakeMessage, MSGFLT_ALLOW, nullptr);
}

void TrayIcon::InitIcon() {
    hIconIdle =
        (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(IDI_ICON_IDLE), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    hIconRecording = (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(IDI_ICON_RECORDING), IMAGE_ICON, 0, 0,
                                       LR_DEFAULTSIZE | LR_SHARED);
    hIconReplay =
        (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(IDI_ICON_REPLAY), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    hIconShutdown =
        (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(IDI_ICON_SHUTDOWN), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);

    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(NOTIFYICONDATAA);
    nid.hWnd = hWnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = IconForState(CurrentIconState());
    strcpy_s(nid.szTip, "Capture Engine");
    iconInitialized = true;

    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconA(NIM_ADD, &nid))
        Log(CE_LOG_ERROR, "[Tray] Failed to add tray icon (error=%lu)", GetLastError());
    else
        Log(CE_LOG_INFO, "[Tray] Tray icon added");
}

void TrayIcon::RestoreAfterTaskbarCreated() {
    if (iconRemovalRequested || !iconInitialized)
        return;

    Log(CE_LOG_INFO, "[Tray] Explorer taskbar was recreated; restoring tray icon");
    SetLastError(ERROR_SUCCESS);
    if (!Shell_NotifyIconA(NIM_ADD, &nid)) {
        Log(CE_LOG_ERROR, "[Tray] Failed to restore tray icon after taskbar recreation (error=%lu)", GetLastError());
        return;
    }
    Log(CE_LOG_INFO, "[Tray] Tray icon restored after taskbar recreation");
}

void TrayIcon::SetActivity(ce::frontend::TrayActivity current) {
    activity = current;
    RefreshIconAndTooltip();
}

// One selection answers both questions: the state decides the icon and the tooltip text, so the tray can never
// show the recording drawing next to the buffer's name. Called from SetActivity, which runs on the tray's own
// thread, and never from a capture callback.
void TrayIcon::RefreshIconAndTooltip() {
    const ce::frontend::TrayIconState state = CurrentIconState();
    nid.hIcon = IconForState(state);
    switch (state) {
        case ce::frontend::TrayIconState::Recording:
            strcpy_s(nid.szTip, activity == ce::frontend::TrayActivity::Streaming ? "Capture Engine (Streaming...)"
                                                                                  : "Capture Engine (Recording...)");
            break;
        case ce::frontend::TrayIconState::ReplayBuffer:
            strcpy_s(nid.szTip, "Capture Engine (Replay Buffer)");
            break;
        case ce::frontend::TrayIconState::ShuttingDown:
            strcpy_s(nid.szTip, "Capture Engine (Shutting down...)");
            break;
        case ce::frontend::TrayIconState::Idle:
        default:
            strcpy_s(nid.szTip, "Capture Engine");
            break;
    }
    Shell_NotifyIconA(NIM_MODIFY, &nid);
}

ce::frontend::TrayIconState TrayIcon::CurrentIconState() const {
    // Assigned by name: three adjacent bools in one braced list would silently swap the recording and buffer flags
    // if TrayIconInputs ever reordered them.
    ce::frontend::TrayIconInputs inputs;
    inputs.recording = activity == ce::frontend::TrayActivity::Recording ||
                       activity == ce::frontend::TrayActivity::Streaming;  // both are on the record: one icon
    inputs.replayBuffer = activity == ce::frontend::TrayActivity::ReplayBuffer;
    inputs.shuttingDown = shuttingDown;
    return ce::frontend::SelectTrayIconState(inputs);
}

// An icon the resource file could not supply falls back to the system icon rather than to another state's drawing,
// which would claim something about the runtime that is not true.
HICON TrayIcon::IconForState(ce::frontend::TrayIconState state) const {
    HICON icon = nullptr;
    switch (state) {
        case ce::frontend::TrayIconState::ReplayBuffer:
            icon = hIconReplay;
            break;
        case ce::frontend::TrayIconState::Recording:
            icon = hIconRecording;
            break;
        case ce::frontend::TrayIconState::ShuttingDown:
            icon = hIconShutdown;
            break;
        case ce::frontend::TrayIconState::Idle:
        default:
            icon = hIconIdle;
            break;
    }
    return icon ? icon : LoadIcon(NULL, IDI_APPLICATION);
}

// Left click and the menu's default item mean the window now; config.ini stays behind the item that always had
// it. A frontend that provides only onOpenConfig (the two-argument constructor) keeps the old click.
void TrayIcon::OpenUi() {
    if (callbacks.onOpenUi) {
        callbacks.onOpenUi();
        return;
    }
    if (callbacks.onOpenConfig)
        callbacks.onOpenConfig();
}

// Asked again for every menu, so a Windows theme changed while the tray runs is right on the next one. Logged when the
// answer changes.
void TrayIcon::ApplyMenuTheme() {
    const ce::frontend::MenuThemeApi api = ce::frontend::QueryMenuThemeApi();
    const ce::frontend::MenuThemeResult result = ce::frontend::FollowWindowsAppTheme(api);
    if (loggedMenuTheme == static_cast<int>(result))
        return;
    loggedMenuTheme = static_cast<int>(result);
    Log(CE_LOG_INFO, "[Tray] Menu theme: %s (Windows build %u)", ce::frontend::MenuThemeResultName(result),
        api.windowsBuild);
}

void TrayIcon::ShowContextMenu() {
    if (shuttingDown || !hWnd)
        return;

    POINT pt;
    if (!GetCursorPos(&pt))
        return;

    // Detect the taskbar rectangle and monitor bounds to prevent the context menu from
    // overlapping behind or under the taskbar.
    RECT rcExclude = {};
    bool hasExcludeRect = false;

    HWND hPointWnd = WindowFromPoint(pt);
    if (hPointWnd) {
        HWND hRoot = GetAncestor(hPointWnd, GA_ROOT);
        if (hRoot) {
            wchar_t cls[64] = {0};
            if (GetClassNameW(hRoot, cls, static_cast<int>(sizeof(cls) / sizeof(cls[0]))) &&
                (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0)) {
                if (GetWindowRect(hRoot, &rcExclude)) {
                    hasExcludeRect = true;
                }
            }
        }
    }

    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    const bool hasMonInfo = (hMon && GetMonitorInfoW(hMon, &mi));

    if (!hasExcludeRect && hasMonInfo) {
        if (mi.rcWork.bottom < mi.rcMonitor.bottom && pt.y >= mi.rcWork.bottom) {
            rcExclude = {mi.rcMonitor.left, mi.rcWork.bottom, mi.rcMonitor.right, mi.rcMonitor.bottom};
            hasExcludeRect = true;
        } else if (mi.rcWork.top > mi.rcMonitor.top && pt.y <= mi.rcWork.top) {
            rcExclude = {mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcWork.top};
            hasExcludeRect = true;
        } else if (mi.rcWork.left > mi.rcMonitor.left && pt.x <= mi.rcWork.left) {
            rcExclude = {mi.rcMonitor.left, mi.rcMonitor.top, mi.rcWork.left, mi.rcMonitor.bottom};
            hasExcludeRect = true;
        } else if (mi.rcWork.right < mi.rcMonitor.right && pt.x >= mi.rcWork.right) {
            rcExclude = {mi.rcWork.right, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom};
            hasExcludeRect = true;
        }
    }

    if (!hasExcludeRect) {
        rcExclude = {pt.x - 16, pt.y - 16, pt.x + 16, pt.y + 16};
        hasExcludeRect = true;
    }

    // Temporarily clear WS_EX_NOACTIVATE and ensure WS_EX_TOPMOST while showing the context menu
    // so Windows allows our window to take foreground focus and forces owned popups above the taskbar.
    const LONG_PTR originalExStyle = GetWindowLongPtr(hWnd, GWL_EXSTYLE);
    SetWindowLongPtr(hWnd, GWL_EXSTYLE, (originalExStyle & ~WS_EX_NOACTIVATE) | WS_EX_TOPMOST);

    // Bring hWnd to the foreground and ensure it is topmost. If a fullscreen borderless game is running,
    // attach thread input so SetForegroundWindow succeeds reliably.
    HWND hForeground = GetForegroundWindow();
    DWORD foregroundThreadId = hForeground ? GetWindowThreadProcessId(hForeground, nullptr) : 0;
    DWORD currentThreadId = GetCurrentThreadId();
    if (foregroundThreadId != 0 && foregroundThreadId != currentThreadId) {
        AttachThreadInput(currentThreadId, foregroundThreadId, TRUE);
        SetForegroundWindow(hWnd);
        SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        AttachThreadInput(currentThreadId, foregroundThreadId, FALSE);
    } else {
        SetForegroundWindow(hWnd);
        SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    ApplyMenuTheme();
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) {
        ShowWindow(hWnd, SW_HIDE);
        SetWindowLongPtr(hWnd, GWL_EXSTYLE, originalExStyle);
        return;
    }

    constexpr UINT kIdOpenConfig = 1001;
    constexpr UINT kIdInstallPawnIo = 1002;
    constexpr UINT kIdUninstallPawnIo = 1003;
    constexpr UINT kIdClose = 1004;
    constexpr UINT kIdElevationService = 1005;
    constexpr UINT kIdLaunchElevated = 1006;
    constexpr UINT kIdAutostart = 1007;
    constexpr UINT kIdToggleReplay = 1008;
    constexpr UINT kIdSaveReplay = 1009;
    constexpr UINT kIdOpenUi = 1010;
    constexpr UINT kIdRecord = 1011;
    constexpr UINT kIdStream = 1012;

    // The window first, as the default item: MF_DEFAULT is the append-time spelling of the MFS_DEFAULT state,
    // which draws the item bold. The ini stays reachable below for the users who edit it.
    AppendMenuW(hMenu, MF_STRING | MF_DEFAULT, kIdOpenUi, L"Open Capture Engine");
    AppendMenuW(hMenu, MF_STRING, kIdOpenConfig, L"Open config");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    ce::frontend::TrayRecordingInputs recordingInputs =
        callbacks.recordingInputs ? callbacks.recordingInputs() : ce::frontend::TrayRecordingInputs{};
    recordingInputs.activity = activity;
    const ce::frontend::TrayRecordingItems items = ce::frontend::SelectTrayRecordingItems(recordingInputs);
    AppendMenuW(hMenu, MF_STRING | (items.record.enabled ? 0 : MF_GRAYED), kIdRecord, items.record.text);
    AppendMenuW(hMenu, MF_STRING | (items.stream.enabled ? 0 : MF_GRAYED), kIdStream, items.stream.text);
    // A regular recording owns the endpoints: the buffer cannot start until it ends, so the item is grayed instead of
    // silently failing (the runtime refuses a replay toggle while a recording is live).
    const UINT replayToggleFlags = MF_STRING | (items.replayActive ? MF_CHECKED : MF_UNCHECKED) |
                                   (items.replayToggleEnabled ? 0 : MF_GRAYED);
    AppendMenuW(hMenu, replayToggleFlags, kIdToggleReplay, L"Replay Buffer");
    AppendMenuW(hMenu, MF_STRING | (items.replayActive ? 0 : MF_GRAYED), kIdSaveReplay, L"Save Replay");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    const ce::frontend::TraySetupState setup = callbacks.setupState ? callbacks.setupState() : ce::frontend::TraySetupState{};
    if (setup.pawnIoInstalled) {
        AppendMenuW(hMenu, MF_STRING, kIdUninstallPawnIo, L"Uninstall PawnIO");
    } else {
        AppendMenuW(hMenu, MF_STRING, kIdInstallPawnIo, L"Install PawnIO");
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    const UINT setupFlags = MF_STRING | (setup.busy ? MF_GRAYED : 0);
    AppendMenuW(hMenu, setupFlags | (setup.serviceChecked ? MF_CHECKED : MF_UNCHECKED), kIdElevationService,
                setup.serviceText.c_str());
    AppendMenuW(hMenu, setupFlags | (setup.elevatedChecked ? MF_CHECKED : MF_UNCHECKED), kIdLaunchElevated,
                L"Always request administrator privileges (next launch)");
    AppendMenuW(hMenu, setupFlags | (setup.autostartChecked ? MF_CHECKED : MF_UNCHECKED), kIdAutostart,
                L"Start with Windows");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kIdClose, L"Close");

    // Determine alignment: if the taskbar is at the bottom (or cursor in lower half),
    // open the menu upwards above the taskbar so items like "Close" are fully visible and clickable.
    UINT uFlags = TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY;
    const bool isBottomTaskbar =
        (hasExcludeRect && rcExclude.top > (hasMonInfo ? mi.rcMonitor.top : 0) &&
         rcExclude.bottom >= (hasMonInfo ? mi.rcMonitor.bottom : rcExclude.top));
    const bool isBottomHalf = hasMonInfo ? (pt.y >= (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2) : true;

    int menuY = pt.y;
    if (isBottomTaskbar || isBottomHalf) {
        uFlags |= TPM_BOTTOMALIGN | TPM_VERTICAL;
        if (hasExcludeRect && rcExclude.top > 0)
            menuY = rcExclude.top;
    } else {
        uFlags |= TPM_TOPALIGN | TPM_VERTICAL;
        if (hasExcludeRect && rcExclude.bottom > rcExclude.top)
            menuY = rcExclude.bottom;
    }

    const bool isRightHalf = hasMonInfo ? (pt.x > (mi.rcMonitor.left + mi.rcMonitor.right) / 2) : true;
    if (isRightHalf) {
        uFlags |= TPM_RIGHTALIGN;
    } else {
        uFlags |= TPM_LEFTALIGN;
    }

    TPMPARAMS tpm = {sizeof(TPMPARAMS), rcExclude};

    const UINT cmd = TrackPopupMenuEx(hMenu, uFlags, pt.x, menuY, hWnd, &tpm);

    DestroyMenu(hMenu);
    ShowWindow(hWnd, SW_HIDE);
    SetWindowLongPtr(hWnd, GWL_EXSTYLE, originalExStyle);
    PostMessage(hWnd, WM_NULL, 0, 0);

    if (cmd == kIdOpenUi) {
        OpenUi();
    } else if (cmd == kIdOpenConfig) {
        if (callbacks.onOpenConfig)
            callbacks.onOpenConfig();
    } else if (cmd == kIdRecord || cmd == kIdStream) {
        // What the clicked item said, not what runs by now: the runtime refuses a command that no longer fits.
        const ce::frontend::TrayRecordingItem& item = cmd == kIdRecord ? items.record : items.stream;
        const std::function<void()>& action = item.stops          ? callbacks.onStopRecording
                                              : cmd == kIdRecord ? callbacks.onStartRecording
                                                                 : callbacks.onStartStreaming;
        if (action)
            action();
    } else if (cmd == kIdToggleReplay) {
        if (callbacks.onToggleReplay)
            callbacks.onToggleReplay();
    } else if (cmd == kIdSaveReplay) {
        if (callbacks.onSaveReplay)
            callbacks.onSaveReplay();
    } else if (cmd == kIdInstallPawnIo || cmd == kIdUninstallPawnIo || cmd == kIdElevationService ||
               cmd == kIdLaunchElevated || cmd == kIdAutostart) {
        if (callbacks.onSetupCommand) {
            callbacks.onSetupCommand(cmd == kIdInstallPawnIo     ? ce::frontend::TrayCommand::PawnIoInstall
                                     : cmd == kIdUninstallPawnIo ? ce::frontend::TrayCommand::PawnIoUninstall
                                     : cmd == kIdElevationService ? ce::frontend::TrayCommand::ToggleService
                                     : cmd == kIdLaunchElevated   ? ce::frontend::TrayCommand::ToggleElevated
                                                                  : ce::frontend::TrayCommand::ToggleAutostart);
        }
    } else if (cmd == kIdClose) {
        if (callbacks.onQuit) {
            StartShutdownAnimation();
            callbacks.onQuit();
        }
    }
}

LRESULT CALLBACK TrayIcon::WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    TrayIcon* pThis = (TrayIcon*)GetWindowLongPtr(hWnd, GWLP_USERDATA);
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTA*>(lParam);
        pThis = static_cast<TrayIcon*>(create->lpCreateParams);
        SetWindowLongPtr(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pThis));
    }

    if (pThis && pThis->taskbarCreatedMessage != 0 && message == pThis->taskbarCreatedMessage) {
        pThis->RestoreAfterTaskbarCreated();
        return 0;
    } else if (pThis && pThis->wakeMessage != 0 && message == pThis->wakeMessage) {
        // Another process asked for the window. A launch during shutdown is ignored: the runtime is already gone and
        // a page for it would only fail to load. Two launches a moment apart are one request (llm-wiki/webui.md 4.3).
        if (pThis->shuttingDown)
            return 0;
        const ULONGLONG now = GetTickCount64();
        if (now - pThis->lastWakeMs < 500)
            return 0;
        pThis->lastWakeMs = now;
        if (pThis->callbacks.onWake)
            pThis->callbacks.onWake();
        else
            pThis->OpenUi();
        return 0;
    } else if (message == WM_INITMENUPOPUP) {
        HWND hMenuWnd = FindWindowW(L"#32768", nullptr);
        if (hMenuWnd) {
            SetWindowPos(hMenuWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    } else if (message == WM_TRAYICON) {
        if (pThis && pThis->shuttingDown) {
            // Ignore all clicks during shutdown
            return 0;
        }
        if (lParam == WM_LBUTTONUP) {
            if (pThis)
                pThis->OpenUi();
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            if (pThis)
                pThis->ShowContextMenu();
        }
    } else if (message == WM_TIMER && wParam == BLINK_TIMER_ID) {
        if (pThis) {
            pThis->UpdateBlinkState();
        }
    } else if (message == WM_CLOSE) {
        if (pThis && pThis->callbacks.onQuit && !pThis->shuttingDown) {
            pThis->StartShutdownAnimation();
            pThis->callbacks.onQuit();
        }
        return 0;
    } else if (message == WM_QUERYENDSESSION) {
        // Windows is asking if we can shut down — always say yes
        return TRUE;
    } else if (message == WM_ENDSESSION) {
        if (wParam) {
            // Session is ending (shutdown/logoff) — trigger graceful exit
            if (pThis && pThis->callbacks.onQuit && !pThis->shuttingDown) {
                pThis->StartShutdownAnimation();
                pThis->callbacks.onQuit();
            }
        }
        return 0;
    }

    return DefWindowProc(hWnd, message, wParam, lParam);
}

void TrayIcon::StartShutdownAnimation() {
    if (shuttingDown)
        return;

    shuttingDown = true;
    blinkState = false;

    // Shutting down is part of the selection, so one refresh paints its icon and tooltip and the timer below blinks
    // from here. A shutdown that starts while the engine is still reporting a recording keeps this icon, because
    // the selection puts the shutdown above everything else.
    RefreshIconAndTooltip();

    // Start timer for blinking (every 500ms)
    if (hWnd) {
        blinkTimerId = SetTimer(hWnd, BLINK_TIMER_ID, BLINK_INTERVAL_MS, NULL);
    }
}

void TrayIcon::UpdateBlinkState() {
    if (!shuttingDown || !iconInitialized || iconRemovalRequested)
        return;

    blinkState = !blinkState;

    // The blink alternates between the shutdown drawing and nothing, and which drawing that is comes from the one
    // selection: a state update arriving mid-animation cannot leave another state's icon standing.
    nid.hIcon = blinkState ? IconForState(CurrentIconState()) : nullptr;

    strcpy_s(nid.szTip, "Capture Engine (Shutting down...)");
    Shell_NotifyIconA(NIM_MODIFY, &nid);
}

void TrayIcon::ShowNotification(const char* titleUtf8, const char* textUtf8) {
    if (!iconInitialized || shuttingDown || !hWnd)
        return;
    // The wide structure: a recording's file name may hold any character.
    NOTIFYICONDATAW balloon{};
    balloon.cbSize = sizeof(balloon);
    balloon.hWnd = nid.hWnd;
    balloon.uID = nid.uID;
    balloon.uFlags = NIF_INFO;
    balloon.dwInfoFlags = NIIF_INFO;
    MultiByteToWideChar(CP_UTF8, 0, titleUtf8 ? titleUtf8 : "", -1, balloon.szInfoTitle,
                        static_cast<int>(sizeof(balloon.szInfoTitle) / sizeof(balloon.szInfoTitle[0])) - 1);
    MultiByteToWideChar(CP_UTF8, 0, textUtf8 ? textUtf8 : "", -1, balloon.szInfo,
                        static_cast<int>(sizeof(balloon.szInfo) / sizeof(balloon.szInfo[0])) - 1);
    Shell_NotifyIconW(NIM_MODIFY, &balloon);
}

void TrayIcon::Remove() {
    iconRemovalRequested = true;

    if (blinkTimerId && hWnd) {
        KillTimer(hWnd, blinkTimerId);
        blinkTimerId = 0;
    }

    if (iconInitialized) {
        Shell_NotifyIconA(NIM_DELETE, &nid);
        iconInitialized = false;
    }
}

void TrayIcon::Update() {
    MSG msg;
    while (PeekMessageA(&msg, hWnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

void TrayIcon::Run() {
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

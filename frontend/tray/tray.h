#pragma once

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include "frontend/tray/tray_resources.h"
#include "frontend/tray/tray_icon_state.h"
#include "frontend/tray/tray_recording_items.h"
#include "frontend/app/setup_model.h"

#define WM_TRAYICON (WM_USER + 1)
#define WM_SHUTDOWN_TIMER (WM_USER + 2)

class TrayIcon {
public:
    struct Callbacks {
        std::function<void()> onQuit;
        // Opens the CaptureEngine window: the left click on the icon and the default menu item both call it.
        // Without it both fall back to onOpenConfig, which is all the two-argument constructor provides.
        std::function<void()> onOpenUi;
        // Another process asked for the window by posting the wake message. Without it the tray calls onOpenUi.
        std::function<void()> onWake;
        std::function<void()> onOpenConfig;
        // The recording and streaming items. recordingInputs supplies the runtime's side (ready, streaming set up);
        // the tray adds the activity it was told. Start and stop are explicit commands, so a menu that was still
        // open when a recording ended cannot start a new one by its Stop item.
        std::function<ce::frontend::TrayRecordingInputs()> recordingInputs;
        std::function<void()> onStartRecording;
        std::function<void()> onStartStreaming;
        std::function<void()> onStopRecording;
        // The Replay Buffer items: start/stop the buffer, and save the buffered tail as a clip.
        std::function<void()> onToggleReplay;
        std::function<void()> onSaveReplay;
        // The setup items: the state the menu draws, and the item the user picked (SetupRequests decides what it means).
        std::function<ce::frontend::TraySetupState()> setupState;
        std::function<void(ce::frontend::TrayCommand)> onSetupCommand;
        // The tray's log lines: a CE_LOG_* level and UTF-8 text. The frontend routes them to the runtime's log.
        std::function<void(int32_t level, const char* message)> log;
    };

    TrayIcon(HINSTANCE hInstance, Callbacks callbacks);
    TrayIcon(HINSTANCE hInstance, std::function<void()> onQuit, std::function<void()> onOpenConfig);
    ~TrayIcon();

    void Update();  // Run message loop step or loop
    void Run();     // Blocking message loop

    // What the runtime runs. It decides the icon, the tooltip and the recording items of the menu; the "Save Replay"
    // item is grayed while no buffer is active.
    void SetActivity(ce::frontend::TrayActivity activity);

    // A balloon notification from the tray icon (UTF-8 title and text). Ignored before the icon exists and while
    // shutting down.
    void ShowNotification(const char* titleUtf8, const char* textUtf8);

    // Start shutdown animation (blinking icon with "Shutting down..." tooltip)
    // Icon will blink until Remove() is called
    void StartShutdownAnimation();

    // Remove the icon completely (call after shutdown is complete)
    void Remove();

    bool IsShuttingDown() const {
        return shuttingDown;
    }

private:
    HINSTANCE hInstance;
    HWND hWnd = nullptr;
    NOTIFYICONDATAA nid{};
    UINT taskbarCreatedMessage = 0;
    // RegisterWindowMessageW(L"CaptureEngine_OpenUi"): a second launch posts this to open the page (invariant 4.3).
    UINT wakeMessage = 0;
    ULONGLONG lastWakeMs = 0;  // two launches a moment apart must not open two tabs
    Callbacks callbacks;

    HICON hIconIdle = nullptr;
    HICON hIconRecording = nullptr;
    HICON hIconReplay = nullptr;
    HICON hIconShutdown = nullptr;

    bool shuttingDown = false;
    bool blinkState = false;
    ce::frontend::TrayActivity activity = ce::frontend::TrayActivity::Idle;
    bool iconInitialized = false;
    bool iconRemovalRequested = false;
    UINT_PTR blinkTimerId = 0;
    int loggedMenuTheme = -1;  // the last MenuThemeResult written to the log

    static LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
    void InitWindow();
    void InitIcon();
    void RestoreAfterTaskbarCreated();
    void Log(int32_t level, const char* format, ...) const __attribute__((format(printf, 3, 4)));
    // The state the tray is in right now, and the icon it stands for: one selection (tray_icon_state.h) feeds the
    // icon, the tooltip and the blink, so they cannot disagree.
    ce::frontend::TrayIconState CurrentIconState() const;
    HICON IconForState(ce::frontend::TrayIconState state) const;
    void RefreshIconAndTooltip();
    void UpdateBlinkState();
    void OpenUi();
    void ApplyMenuTheme();
    void ShowContextMenu();
};

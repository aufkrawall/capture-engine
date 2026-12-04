// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Waking an already running frontend for a second launch (llm-wiki/webui-plan.md 4.1 and 4.3): the new process posts
// a registered window message to the running tray's hidden window instead of starting a second runtime, so a plain
// double click never raises UAC for a tray that runs elevated.
//
// The steps are seams: a test drives TryWakeRunningFrontend against a window it creates itself, without a tray. The
// class and message names are values for the same reason (test-only names, invariant 2 of the plan).

#include <windows.h>

#include <functional>
#include <string>

namespace ce::frontend {

// The running frontend's hidden window and the message that asks it to open the web UI. frontend/tray/tray.cpp
// creates the window class and registers the message under exactly these names.
struct WakeNames {
    std::wstring windowClass = L"CaptureEngineTray";
    std::wstring messageName = L"CaptureEngine_OpenUi";
};

// What the launching process wants: Open asks the running instance for the page, Quiet only asks whether it is
// there (a --silent or --autostart start must never raise a browser tab on an instance that is already running).
enum class WakeIntent { Open, Quiet };

enum class WakeResult {
    Woken,       // the message was posted and the running instance opens the UI
    NotRunning,  // no window of that class exists, so the caller starts the app itself
    Failed,      // registration or the post failed; the caller reports it and exits
};

// The Win32 steps behind the seam defaults, declared here only so WakeSeams can default to them and defined in
// instance_wake.cpp. Nothing else calls them.
UINT RegisterWakeMessageWin32(const std::wstring& name);
HWND FindWakeWindowWin32(const std::wstring& windowClass);
bool AllowWakeMessageWin32(HWND window, UINT message);
bool PostWakeMessageWin32(HWND window, UINT message);

// Everything a wake does, replaceable by a test. An empty callable makes TryWakeRunningFrontend answer Failed without
// touching Win32, and a callable that throws answers Failed too.
struct WakeSeams {
    // RegisterWindowMessageW: the session-wide id of `name`, 0 on failure.
    std::function<UINT(const std::wstring& name)> register_message = RegisterWakeMessageWin32;
    // FindWindowW(windowClass, nullptr): the running tray's window, nullptr when nothing runs.
    std::function<HWND(const std::wstring& windowClass)> find_window = FindWakeWindowWin32;
    // ChangeWindowMessageFilterEx(window, message, MSGFLT_ALLOW, nullptr): lets a medium-IL launch reach an elevated
    // tray through UIPI. Its result is advisory, the post below decides.
    std::function<bool(HWND window, UINT message)> allow_message = AllowWakeMessageWin32;
    // PostMessageW(window, message, 0, 0): the wake itself; the message carries no payload.
    std::function<bool(HWND window, UINT message)> post_message = PostWakeMessageWin32;
};

// Registers `names.messageName`, finds `names.windowClass`, allows the message through UIPI and posts it. Never throws:
// every failure is a result value. `WakeIntent::Quiet` stops after the lookup: Woken then means "it is running", so
// the caller exits without a second runtime and without opening anything. The receiver's 500 ms debounce belongs to
// the tray, not here.
WakeResult TryWakeRunningFrontend(const WakeNames& names = {}, const WakeSeams& seams = {},
                                  WakeIntent intent = WakeIntent::Open) noexcept;

}  // namespace ce::frontend

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <windows.h>

#include <cstdint>

inline void PrimeStartupCursor() {
    MSG msg = {};
    PeekMessage(&msg, NULL, 0, 0, PM_NOREMOVE);
    HCURSOR arrow = LoadCursor(nullptr, IDC_ARROW);
    if (arrow) {
        SetCursor(arrow);
    }
}

// A second launch of captureengine.exe with a command line that opens the app (no --launch, --config=, --ce-* or
// other role token) posts a registered window message to the running instance and exits 0, so the wake never raises
// UAC for an elevated tray. Returns true when a running instance answered and this process must exit 0
// (llm-wiki/webui.md, invariant 4.1/4.3). Called by WinMain before the elevation bootstrap, which is why it lives in
// this header rather than behind a new module edge.
bool TryWakeRunningFrontendFromLaunch();

// The CaptureEngine app: its command line, tray, console handler and automation, driving the runtime through its
// public C API (include/cengine/cengine.hpp). WinMain dispatches to it before any role prelude runs, so this process
// initializes nothing of the runtime's own; the runtime it creates owns settings, logging and the session claim
// (llm-wiki/library/05).
int FrontendMain(HINSTANCE hInstance);

// The desktop-user agent (llm-wiki/webui.md, slice 1C, invariant 3): the process that does every user-path action
// for the page - reads, writes, folder picks, thumbnails, media parsing, launches - with the desktop user's own
// token, because the tray may run elevated. WinMain dispatches here on the exact token --ce-webui-agent, beside the
// --ce-service-* checks and before the wake or the elevation bootstrap, so nothing of the app runs in this
// process. The return value is the process's exit code (ce::frontend::agent::AgentExitCode).
int RunWebUiAgent();

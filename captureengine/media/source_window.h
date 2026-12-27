#pragma once

// Where the attached game shows its picture. The hook names the window its swapchain presents in; a game can have
// several, on displays of which only one is HDR.

#include <windows.h>

#include "common/ipc/shared_defs.h"

// The window `source` presents in, or the process's main window where no hook named one that still exists.
HWND WindowOfSource(const SourcePresentation& source);

// The window a screen capture shows the game with: the top-level one around the window it presents in, or its main window
// while that one is hidden. nullptr without a visible window.
HWND ScreenCaptureWindowOfSource(const SourcePresentation& source);

// The display the game presents on; nullptr without a window.
HMONITOR MonitorOfSource(const SourcePresentation& source);

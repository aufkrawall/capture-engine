#pragma once

// Where the attached game shows its picture. The hook names the window its swapchain presents in; a game can have
// several, on displays of which only one is HDR.

#include <windows.h>

#include "common/ipc/shared_defs.h"

// The window `source` presents in, or the process's main window where no hook named one that still exists.
HWND WindowOfSource(const SourcePresentation& source);

// The display that window is on; nullptr without a window.
HMONITOR MonitorOfSource(const SourcePresentation& source);

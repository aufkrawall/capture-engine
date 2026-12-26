#pragma once

#include <windows.h>

#include "common/ipc/shared_defs.h"

#include <functional>

// The picture a screen capture stands by to take over (inject_handover.h): a window, on a display, of the game the session
// followed when it was prepared. Until something is recorded another game can take that one's place, and a game replaces
// its splash screen by the window it plays in.
struct HandoverTarget {
    SourceClaim source;  // empty without a hooked game
    HWND window = nullptr;
    HMONITOR monitor = nullptr;

    // Windows, as far as it is asked.
    struct Desktop {
        std::function<HWND(const SourcePresentation& source)> windowOf;  // nullptr: none that shows
        std::function<HMONITOR(HWND window)> monitorOf;
        std::function<bool(HWND window)> exists;

        static Desktop Windows();
    };

    // Whether it still is the picture to record. A window found in another way than through the hook, as in front while
    // the game had named none, stays while it exists and nobody names one.
    bool IsCurrent(const SourcePresentation& now, const Desktop& desktop) const {
        if (now.source != source || !desktop.exists(window))
            return false;
        const HWND shows = desktop.windowOf(now);
        return (!shows || shows == window) && desktop.monitorOf(window) == monitor;
    }
};

#pragma once

// Whether the display the attached game is on shows HDR. Windows shows pixels a game declares nothing about by its
// display, so CE has to know it for them (PresentedColor). The session's loop keeps the answer fresh, and the inject
// thread asks with every such frame: one that arrives before anybody looked for this game makes its reader look, or a
// recording would open its file as SDR for good.

#include "common/ipc/shared_defs.h"
#include "display_color.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

class SourceDisplay {
public:
    // Windows, as far as it is asked.
    struct Desktop {
        // The display `source` shows its picture on now.
        std::function<HMONITOR(const SourcePresentation& source)> monitorOf;
        std::function<ce::display_color::Mode(HMONITOR monitor, uint64_t nowMs)> modeOf;
        // Invalidates any cached display inventory so the next modeOf call re-queries Windows.
        std::function<void()> askAgain;
    };

    SourceDisplay();
    explicit SourceDisplay(Desktop desktop) : desktop_(std::move(desktop)) {}

    // The loop's turn: what the source presents now. It looks ten times a second while that depends on the display, and
    // at once with `atOnce`.
    void Watch(const SourcePresentation& source, uint64_t nowMs, bool atOnce);

    // For `source` presenting its colour. Asks where the game's window is, and one atomic more while the loop's answer is
    // for that display: a window that was moved to another one, or another game's, is judged by its own at once. Any
    // thread. While Windows gives no answer the last one for the display holds; without any it is HDR, since taking HDR
    // pixels for SDR loses their highlights for good. `presentedOn`: the display of a frame, which the window can have
    // left since; nullptr, or one that is gone: where the window is now.
    bool IsHdr(const SourcePresentation& source, uint64_t nowMs, HMONITOR presentedOn = nullptr);

private:
    static constexpr uint64_t kLookEveryMs = 100;

    bool LookAgain(const SourcePresentation& source, HMONITOR monitor, uint64_t nowMs, bool forceRefresh);

    std::mutex mutex_;  // one look at a time
    Desktop desktop_;
    std::atomic<uint64_t> answer_{0};  // display << 32 | HDR << 1 | 1; 0: none
    std::atomic<uint64_t> lookedMs_{0};
    std::atomic<uint64_t> forcedRefreshMs_{0};
    uint64_t logged_ = 0;
};

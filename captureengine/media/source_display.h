#pragma once

// Whether the display the attached game is on shows HDR. Windows shows pixels a game declares nothing about by its
// display, so CE has to know it for them (PresentedColor). The session's loop keeps the answer fresh, and the inject
// thread asks with every such frame: one that arrives before anybody looked for this game makes its reader look, or a
// recording would open its file as SDR for good.

#include "common/ipc/shared_defs.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

class SourceDisplay {
public:
    // Asks Windows about the display `pid` shows its window on.
    using Look = std::function<bool(uint32_t pid, uint64_t nowMs)>;

    SourceDisplay();
    explicit SourceDisplay(Look look) : look_(std::move(look)) {}

    // The loop's turn: what the source `pid` presents now. It looks ten times a second while that depends on the
    // display, and at once with `atOnce`. An answer does not outlive the report it was made for.
    void Watch(uint32_t pid, PresentedColor color, uint64_t nowMs, bool atOnce);

    // For `pid` presenting `color`. Costs one atomic read while the loop's answer is for both. Any thread.
    bool IsHdr(uint32_t pid, PresentedColor color, uint64_t nowMs);

private:
    static constexpr uint64_t kLookEveryMs = 100;

    bool LookAgain(uint32_t pid, PresentedColor color, uint64_t nowMs);

    std::mutex mutex_;  // one look at a time
    Look look_;
    std::atomic<uint64_t> answer_{0};  // process id << 32 | PresentedColor << 1 | HDR; 0: none
    std::atomic<uint64_t> lookedMs_{0};
    uint64_t logged_ = 0;
};

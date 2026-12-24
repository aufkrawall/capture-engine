#pragma once

// Notices the state in which Windows' hardware GPU scheduling gives every program but the one that fills the GPU a single
// short turn per game frame, until the PC is restarted (llm-wiki/performance-priority.md "The bad GPU state"). CE then
// has about 2 ms of GPU time per game frame, and what recorded fine before can lose frames beside a slow game.
//
// It goes by CE's own conversions: when each one was handed over, and when the GPU had finished it. Two things have to
// hold, relative to the interval of the game's new frames. There is one turn per new frame, although repeats between
// them ask for more. And a conversion typically waits for a good part of a frame, where a healthy scheduler takes about
// a seventh, however slow the game. A game as fast as the recording leaves no repeats and is not judged: one conversion
// per frame has one turn per frame in any state, and needs no more.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ce::media {

class GpuTurnMonitor {
public:
    struct Conversion {
        uint64_t handedOverUs = 0;
        uint64_t finishedUs = 0;  // as the encoder thread saw it
        uint64_t waitedUs = 0;    // 0: finished before the encoder thread looked, `finishedUs` is only a bound then
        bool newFrame = false;    // not a repeat
    };
    struct Window {
        double frameMs = 0.0;        // interval of the game's new frames
        double waitMs = 0.0;         // median from hand-over to finished, of the conversions it is known of
        double turnsPerFrame = 0.0;  // of the GPU, for CE
        size_t conversions = 0;
        bool judged = false;  // enough was known to say yes or no
        bool oneTurn = false;
    };

    // Since the start, for the log.
    struct Totals {
        size_t windows = 0;
        size_t judged = 0;
        size_t oneTurn = 0;
        double lowestWaitFrames = 0.0;  // typical wait of a judged window, in game frames
        double highestWaitFrames = 0.0;
    };

    static constexpr uint64_t kWindowUs = 5'000'000;
    static constexpr int kWindowsToChange = 2;  // in a row, before the verdict changes

    // In the order of the hand-overs. Returns the window that this conversion closed.
    std::optional<Window> Observe(const Conversion& conversion);
    // The verdict that held for kWindowsToChange windows.
    bool OneTurnPerFrame() const {
        return oneTurn_;
    }
    const Totals& Total() const {
        return totals_;
    }

private:
    // A wait lies between the two; they are the same where the encoder thread was there when it ended.
    struct Wait {
        uint64_t atLeastUs = 0;
        uint64_t atMostUs = 0;
    };
    Window Judge() const;
    void Take(const Window& window);

    uint64_t windowStartUs_ = 0;
    uint64_t lastHandOverUs_ = 0;
    uint64_t lastTurnUs_ = 0;    // when the GPU had last finished something of CE
    uint64_t finishedByUs_ = 0;  // no conversion from here on finished before this: they finish in order
    size_t newFrames_ = 0;
    size_t turns_ = 0;
    std::vector<Wait> waits_;
    int against_ = 0;  // judged windows in a row that contradict the verdict; one that is not judged ends the row
    bool oneTurn_ = false;
    Totals totals_;
};

}  // namespace ce::media

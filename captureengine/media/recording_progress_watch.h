#pragma once

// Notices a recording that has stopped encoding. A constant-frame-rate recording writes a frame for every slot of its
// grid, also while nothing on the screen changes, so a count that stands still means a thread of it does. Without this
// a frozen recording looked alive until it was stopped, and its log did not say where it was stuck (user report
// 2026-12-19: nearly four minutes).

#include <cstdint>

// The decision alone; one thread calls it, about once a second.
class RecordingProgressWatch {
public:
    enum class Event : uint8_t { None, Stalled, Resumed };

    // Far beyond an encoder or a disk that is merely slow.
    static constexpr uint64_t kStalledMs = 10'000;

    // `expected` is whether a frame is due at all: the recording is live and has a constant frame rate. Each stall is
    // reported once.
    Event Observe(uint64_t nowMs, bool expected, uint32_t encodedFrames);

    // How long the count has stood still at the last Observe; after Resumed, how long it had.
    uint64_t StillMs() const { return stillMs_; }

private:
    bool watching_ = false;
    bool stalled_ = false;
    uint32_t encodedFrames_ = 0;
    uint64_t lastProgressMs_ = 0;
    uint64_t stillMs_ = 0;
};

// Feeds the watch from the running session. Logs a stall and its end, and writes a dump of the first stall, which shows
// what each thread waits for.
void WatchRecordingProgress(RecordingProgressWatch& watch);

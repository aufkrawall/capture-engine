#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

// The first frame of a screen recording decides about the colours of its file, and Windows does not always say at once what
// the display shows, as during a mode switch. The first frames wait for that, but not for long. Safe to use from several
// threads.
class DisplayAnswerWait {
public:
    // Then the picture is recorded as HDR: colours cut off for SDR are gone for good.
    static constexpr uint64_t kAtMostMs = 1000;

    void Begin(uint64_t nowMs) {
        untilMs_.store(nowMs + kAtMostMs, std::memory_order_relaxed);
        state_.store(State::kWaiting, std::memory_order_release);
    }

    // For each frame: true while it is to be held back.
    bool HoldsBack(bool displayKnown, uint64_t nowMs) {
        State state = state_.load(std::memory_order_acquire);
        while (state != State::kOver) {
            const State next = Ends(displayKnown, nowMs) ? State::kOver : State::kHeldBack;
            if (state == next || state_.compare_exchange_weak(state, next, std::memory_order_acq_rel))
                return next == State::kHeldBack;
        }
        return false;
    }
    // Frames were held back and none has been let through since: Windows is asked without waiting for the next one.
    bool Pending() const { return state_.load(std::memory_order_acquire) == State::kHeldBack; }
    // The session's turn: true once, when the wait ends without another frame. A still picture is delivered only once, so
    // the capture has to be made anew for it.
    bool EndsWithoutFrame(bool displayKnown, uint64_t nowMs) {
        State held = State::kHeldBack;
        return Ends(displayKnown, nowMs) && state_.compare_exchange_strong(held, State::kOver, std::memory_order_acq_rel);
    }

private:
    enum class State : uint8_t { kOver, kWaiting, kHeldBack };

    bool Ends(bool displayKnown, uint64_t nowMs) const {
        return displayKnown || nowMs >= untilMs_.load(std::memory_order_relaxed);
    }

    std::atomic<State> state_{State::kOver};
    std::atomic<uint64_t> untilMs_{0};
};

// Compares what a display shows with what a screen capture was made for. A capture cannot change its pixel format, so an
// HDR switch in Windows ends its use: what it still delivers has the colours of before. Safe to use from several threads.
class HdrSwitchWatch {
public:
    // How soon a capture that was not made anew is asked for again.
    static constexpr uint64_t kAskAgainMs = 2000;

    // A look at the display. True when the capture is to be made anew: once per switch, also for one right after
    // another, and again while nothing happens.
    bool Observe(bool displayIsHdr, bool captureIsHdr, uint64_t nowMs) {
        std::lock_guard<std::mutex> lock(mutex_);
        stale_.store(displayIsHdr != captureIsHdr, std::memory_order_release);
        if (displayIsHdr == captureIsHdr) {
            asked_ = false;
            return false;
        }
        if (asked_ && askedForHdr_ == displayIsHdr && nowMs - askedMs_ < kAskAgainMs)
            return false;
        asked_ = true;
        askedForHdr_ = displayIsHdr;
        askedMs_ = nowMs;
        return true;
    }

    // A formerly confirmed target disappeared from the latest display report. Drop queued frames too.
    void Invalidate() { stale_.store(true, std::memory_order_release); }

    // The capture was made anew.
    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        asked_ = false;
        stale_.store(false, std::memory_order_release);
    }

    // Its frames are of before the switch.
    bool Stale() const { return stale_.load(std::memory_order_acquire); }

private:
    std::mutex mutex_;
    std::atomic<bool> stale_{false};
    bool asked_ = false;
    bool askedForHdr_ = false;
    uint64_t askedMs_ = 0;
};

// Shared admission check for both CFR pull and VFR direct-callback WGC frame delivery: a frame of before a switch, one
// whose format contradicts the capture, or any while that is being looked into is of no use any more.
inline bool ShouldHoldBackWgcFrame(bool hdrSwitchStale, bool formatContradictsContract, bool recheckUrgent) {
    return hdrSwitchStale || formatContradictsContract || recheckUrgent;
}

// The next frame of `queue`, oldest first. Frames marked `displayUnconfirmed` arrived while nobody could say whether the
// display still shows what the capture was made for, which is so for a moment every two seconds. They wait in the queue
// until it is confirmed: a picture that stands still is delivered only once and would never come again.
// `displayIsConfirmed` is asked after they were queued, so its answer covers all of them.
template <typename Frame, typename DisplayIsConfirmed>
bool TakeConfirmedFrame(std::deque<Frame>& queue, DisplayIsConfirmed&& displayIsConfirmed, Frame& next) {
    if (queue.empty())
        return false;
    if (queue.front().displayUnconfirmed) {
        if (!displayIsConfirmed())
            return false;
        for (Frame& frame : queue)
            frame.displayUnconfirmed = false;
    }
    next = std::move(queue.front());
    queue.pop_front();
    return true;
}

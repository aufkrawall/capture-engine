#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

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

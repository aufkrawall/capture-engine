#pragma once

#include <windows.h>

#include <cstdint>

namespace ce::audio {

// Waits for a few milliseconds and means it: an ordinary timeout ends with the system's clock tick, which is up to
// 15.6 ms away, longer than the 10 ms a packet lasts.
class PollTimer {
public:
    PollTimer()
        : timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {}
    ~PollTimer() {
        if (timer_)
            CloseHandle(timer_);
    }
    PollTimer(const PollTimer&) = delete;
    PollTimer& operator=(const PollTimer&) = delete;

    // Returns after `milliseconds`, or as soon as `event` (may be null) is signaled.
    void Wait(HANDLE event, uint32_t milliseconds) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(milliseconds) * 10'000;
        if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[] = {timer_, event};
            if (WaitForMultipleObjects(event ? 2 : 1, handles, FALSE, milliseconds + 100) != WAIT_FAILED)
                return;
        }
        if (event) {
            WaitForSingleObject(event, milliseconds);
            return;
        }
        Sleep(milliseconds);
    }

    bool IsPrecise() const {
        return timer_ != nullptr;
    }

private:
    HANDLE timer_ = nullptr;
};

}  // namespace ce::audio

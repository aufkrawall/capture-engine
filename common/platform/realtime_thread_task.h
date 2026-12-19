#pragma once

// Real-time scheduling of the calling thread for as long as the object lives. A thread that has to keep up with a sound
// card or a display gets its turn even when a game loads or compiles shaders on every core; at normal priority it can
// wait for tens of milliseconds then. The system's multimedia scheduler (MMCSS) decides the priority; where it refuses,
// the thread runs at the highest ordinary one.

#include <windows.h>

#include <avrt.h>

namespace ce::platform {

class RealtimeThreadTask {
public:
    enum class Outcome {
        kScheduled,        // by MMCSS, at the wanted priority within the task
        kDefaultPriority,  // by MMCSS, but at the task's own priority
        kHighestOrdinary,  // MMCSS refused
        kUnchanged,        // and so did the thread priority
    };

    // `task`: a profile Windows knows, such as "Pro Audio" or "Capture".
    RealtimeThreadTask(const wchar_t* task, AVRT_PRIORITY priority) {
        DWORD index = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task, &index);
        if (handle_) {
            if (AvSetMmThreadPriority(handle_, priority)) {
                outcome_ = Outcome::kScheduled;
            } else {
                error_ = GetLastError();
                outcome_ = Outcome::kDefaultPriority;
            }
            return;
        }
        error_ = GetLastError();
        ordinary_ = GetThreadPriority(GetCurrentThread());
        outcome_ = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) ? Outcome::kHighestOrdinary
                                                                                  : Outcome::kUnchanged;
    }
    ~RealtimeThreadTask() {
        if (handle_) {
            AvRevertMmThreadCharacteristics(handle_);
        } else if (outcome_ == Outcome::kHighestOrdinary && ordinary_ != THREAD_PRIORITY_ERROR_RETURN) {
            SetThreadPriority(GetCurrentThread(), ordinary_);
        }
    }
    RealtimeThreadTask(const RealtimeThreadTask&) = delete;
    RealtimeThreadTask& operator=(const RealtimeThreadTask&) = delete;

    Outcome Result() const {
        return outcome_;
    }
    // Why MMCSS refused, or why it refused the priority.
    DWORD Error() const {
        return error_;
    }
    const char* Description() const {
        switch (outcome_) {
            case Outcome::kScheduled:
                return "real-time";
            case Outcome::kDefaultPriority:
                return "real-time at the default priority";
            case Outcome::kHighestOrdinary:
                return "highest ordinary priority";
            case Outcome::kUnchanged:
                break;
        }
        return "unchanged priority";
    }

private:
    HANDLE handle_ = nullptr;
    Outcome outcome_ = Outcome::kUnchanged;
    DWORD error_ = ERROR_SUCCESS;
    int ordinary_ = THREAD_PRIORITY_NORMAL;
};

}  // namespace ce::platform

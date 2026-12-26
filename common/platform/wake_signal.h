#pragma once

// Waking a thread that sleeps on a condition_variable, without losing the wakeup.
//
// A waiter checks its condition and then goes to sleep, both under the mutex. A notifier that never takes that mutex can
// change the condition and notify in between: nobody is asleep yet, the notification is gone, and a wait without a
// time limit never ends. Making the condition an atomic does not help. So the mutex is taken once between the change
// and the notification: whoever had checked the old value is asleep by then, and whoever checks later sees the new one.

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace ce {

// Changes what waiters on `condition` look at and wakes them all. `mutex` is the one they wait with; the caller must
// not hold it.
template <typename Mutex, typename ConditionVariable, typename Publish>
void PublishAndNotifyAll(Mutex& mutex, ConditionVariable& condition, Publish&& publish) {
    {
        const std::lock_guard<Mutex> lock(mutex);
        std::forward<Publish>(publish)();
    }
    condition.notify_all();
}

// For conditions that are atomics kept elsewhere: store them, then Notify(). The mutex and the condition variable stay
// in here, so no caller can notify without the lock.
class WakeSignal {
public:
    // Not from inside a wait's own condition.
    void Notify() {
        PublishAndNotifyAll(mutex_, condition_, [] {});
    }

    template <typename Condition>
    void Wait(Condition condition) {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, std::move(condition));
    }

    // Both return what the condition said last.
    template <typename Rep, typename Period, typename Condition>
    bool WaitFor(const std::chrono::duration<Rep, Period>& limit, Condition condition) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, limit, std::move(condition));
    }

    template <typename Clock, typename Duration, typename Condition>
    bool WaitUntil(const std::chrono::time_point<Clock, Duration>& deadline, Condition condition) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_until(lock, deadline, std::move(condition));
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
};

}  // namespace ce

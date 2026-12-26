#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "common/platform/wake_signal.h"
#include "hang_limit.h"

// common/platform/wake_signal.h: a wakeup is never lost between a waiter's check and its sleep.
namespace {

using ce::test_support::kHangLimit;

struct RecordingMutex {
    std::vector<std::string>& calls;
    void lock() {
        calls.emplace_back("lock");
    }
    void unlock() {
        calls.emplace_back("unlock");
    }
};

struct RecordingCondition {
    std::vector<std::string>& calls;
    void notify_all() {
        calls.emplace_back("notify");
    }
};

TEST(WakeSignalTest, PublishesUnderTheWaitersMutexAndNotifiesAfterwards) {
    std::vector<std::string> calls;
    RecordingMutex mutex{calls};
    RecordingCondition condition{calls};
    ce::PublishAndNotifyAll(mutex, condition, [&] { calls.emplace_back("publish"); });
    EXPECT_EQ(calls, (std::vector<std::string>{"lock", "publish", "unlock", "notify"}));
}

// The interleaving that used to hang the start of a recording: the condition changes after the waiter looked at it and
// before the waiter sleeps. The waiter's first check holds that window open until the change is made.
TEST(WakeSignalTest, WakesAWaiterThatHadJustSeenTheOldValue) {
    ce::WakeSignal signal;
    std::atomic<bool> ready{false};
    std::atomic<bool> checked{false};
    std::thread notifier([&] {
        checked.wait(false);
        ready.store(true);
        ready.notify_all();
        signal.Notify();
    });
    bool first = true;
    const bool woken = signal.WaitFor(kHangLimit, [&] {
        const bool seen = ready.load();
        if (std::exchange(first, false)) {
            EXPECT_FALSE(seen);
            checked.store(true);
            checked.notify_all();
            ready.wait(false);
        }
        return seen;
    });
    notifier.join();
    EXPECT_TRUE(woken);
}

TEST(WakeSignalTest, TimedWaitsReportWhatTheConditionSaid) {
    ce::WakeSignal signal;
    EXPECT_FALSE(signal.WaitFor(std::chrono::milliseconds(0), [] { return false; }));
    EXPECT_TRUE(signal.WaitFor(std::chrono::milliseconds(0), [] { return true; }));
    EXPECT_FALSE(signal.WaitUntil(std::chrono::steady_clock::now(), [] { return false; }));
    signal.Wait([] { return true; });
}

}  // namespace

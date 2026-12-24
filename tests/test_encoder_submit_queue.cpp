#include <gtest/gtest.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mediaengine/video/encoder_submit_queue.h"
#include "mediaengine/video/encoder_submit_telemetry.h"

extern "C" {
#include <libavutil/frame.h>
}

// The encoder thread and its elastic queue against a fake encoder: fences
// complete when the test says so, nothing depends on time.

namespace {

using ce::media::EncoderSubmitQueue;
using ce::media::EncoderSubmitQueueLimits;
using ce::media::QueuedEncoderFrame;
using WaitResult = EncoderSubmitQueue::WaitResult;

class FakeEncoder {
public:
    EncoderSubmitQueue::Callbacks Callbacks() {
        return {[this](uint64_t fence, DWORD timeoutMs) { return Wait(fence, timeoutMs); },
                [this](QueuedEncoderFrame& entry) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (refused_.count(entry.frame->pts) > 0)
                        return false;
                    sent_.push_back(entry.frame->pts);
                    events_ += "s" + std::to_string(entry.frame->pts) + " ";
                    changed_.notify_all();
                    return true;
                },
                [this](const QueuedEncoderFrame& entry, WaitResult wait, uint64_t) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    dropped_.push_back(entry.frame->pts);
                    lostConversions_ += wait != WaitResult::Complete;
                    changed_.notify_all();
                },
                {}};
    }
    EncoderSubmitQueue::Callbacks PreparingCallbacks() {
        EncoderSubmitQueue::Callbacks callbacks = Callbacks();
        callbacks.prepare = [this](QueuedEncoderFrame& entry) {
            std::lock_guard<std::mutex> lock(mutex_);
            events_ += "p" + std::to_string(entry.frame->pts) + " ";
        };
        return callbacks;
    }
    // "p1" frame 1 prepared, "s1" sent.
    std::string Events() {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }
    void Complete(uint64_t fence) {
        std::lock_guard<std::mutex> lock(mutex_);
        completed_ = fence;
        changed_.notify_all();
    }
    // From here on a wait for an unfinished conversion runs into its timeout.
    void LoseConversions() {
        std::lock_guard<std::mutex> lock(mutex_);
        lose_ = true;
        changed_.notify_all();
    }
    void Refuse(int64_t pts) {
        std::lock_guard<std::mutex> lock(mutex_);
        refused_.insert(pts);
    }
    void AwaitWaitFor(uint64_t fence) {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return waitingFor_ >= fence; });
    }
    void AwaitSent(size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return sent_.size() >= count; });
    }
    std::vector<int64_t> Sent() {
        std::lock_guard<std::mutex> lock(mutex_);
        return sent_;
    }
    std::vector<int64_t> Dropped() {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }
    int LostConversions() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lostConversions_;
    }

private:
    WaitResult Wait(uint64_t fence, DWORD timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (timeoutMs == 0)
            return completed_ >= fence ? WaitResult::Complete : WaitResult::Timeout;
        waitingFor_ = fence;
        changed_.notify_all();
        changed_.wait(lock, [&] { return completed_ >= fence || lose_; });
        return completed_ >= fence ? WaitResult::Complete : WaitResult::Timeout;
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    uint64_t completed_ = 0;
    uint64_t waitingFor_ = 0;
    bool lose_ = false;
    int lostConversions_ = 0;
    std::set<int64_t> refused_;
    std::vector<int64_t> sent_;
    std::string events_;
    std::vector<int64_t> dropped_;
};

// Frame n waits for fence n.
QueuedEncoderFrame Frame(int64_t number) {
    QueuedEncoderFrame entry;
    entry.frame = av_frame_alloc();
    entry.frame->pts = number;
    entry.fenceValue = static_cast<uint64_t>(number);
    entry.label = "test";
    return entry;
}

const auto kNoGrowth = [] { return false; };

TEST(EncoderSubmitQueueTest, SendsEveryFrameInOrderOnceItsConversionIsDone) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, encoder.Callbacks());
    for (int64_t number = 1; number <= 3; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(1);
    EXPECT_TRUE(encoder.Sent().empty()) << "nothing may be sent before its fence";
    EXPECT_EQ(queue.Pending(), 3u);
    encoder.Complete(2);
    encoder.AwaitSent(2);
    encoder.AwaitWaitFor(3);
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 2}));
    encoder.Complete(3);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 2, 3}));
    EXPECT_TRUE(encoder.Dropped().empty());
    EXPECT_FALSE(queue.Running());
}

// GpuTurnMonitor goes by these two times.
TEST(EncoderSubmitQueueTest, AFrameCarriesWhenItWasHandedOverAndWhenItsConversionWasDone) {
    FakeEncoder encoder;
    EncoderSubmitQueue::Callbacks callbacks = encoder.Callbacks();
    std::vector<QueuedEncoderFrame> seen;
    callbacks.send = [&seen, send = callbacks.send](QueuedEncoderFrame& entry) {
        seen.push_back(entry);
        return send(entry);
    };
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, std::move(callbacks));
    queue.Push(Frame(1), kNoGrowth);
    queue.Push(Frame(2), kNoGrowth);
    encoder.AwaitWaitFor(1);
    encoder.Complete(2);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_GT(seen[0].handedOverUs, 0u);
    EXPECT_GE(seen[1].handedOverUs, seen[0].handedOverUs);
    EXPECT_GE(seen[0].conversionFinishedUs, seen[0].handedOverUs + seen[0].conversionWaitUs);
    EXPECT_GE(seen[1].conversionFinishedUs, seen[0].conversionFinishedUs);
}

TEST(EncoderSubmitQueueTest, TheNextFrameIsPreparedBeforeThisOneIsSent) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, encoder.PreparingCallbacks());
    for (int64_t number = 1; number <= 3; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(1);
    encoder.Complete(3);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    EXPECT_EQ(encoder.Events(), "p1 p2 s1 p3 s2 s3 ");
}

TEST(EncoderSubmitQueueTest, AFrameNeverWaitsForThePreparationOfTheNextOne) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, encoder.PreparingCallbacks());
    encoder.Refuse(3);
    for (int64_t number = 1; number <= 4; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.Complete(1);
    encoder.AwaitWaitFor(2);
    EXPECT_EQ(encoder.Events(), "p1 s1 ") << "the second conversion still runs";
    encoder.Complete(4);
    queue.DrainAndStop();
    // A frame the encoder refuses was prepared like any other: the results stay in step.
    EXPECT_EQ(encoder.Events(), "p1 s1 p2 p3 s2 p4 s4 ");
    EXPECT_EQ(encoder.Dropped(), (std::vector<int64_t>{3}));
}

TEST(EncoderSubmitQueueTest, WithLookaheadAFrameIsSentOnceTheNextOnesArePrepared) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({6, 6, 2}, encoder.PreparingCallbacks());
    encoder.Complete(2);
    for (int64_t number = 1; number <= 4; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(3);
    EXPECT_EQ(encoder.Events(), "p1 p2 ") << "frame 3 is part of what frame 1 is judged by";
    encoder.Complete(4);
    encoder.AwaitSent(2);
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 2})) << "nothing has followed frame 4 yet";
    EXPECT_EQ(queue.Pending(), 2u);
    // The end of the recording is all that is ahead of the last frames.
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    EXPECT_EQ(encoder.Events(), "p1 p2 p3 p4 s1 s2 s3 s4 ");
}

TEST(EncoderSubmitQueueTest, ALostConversionAheadLeavesTheFramesBeforeIt) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({6, 6, 2}, encoder.PreparingCallbacks());
    encoder.Complete(2);
    for (int64_t number = 1; number <= 4; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(3);
    std::thread gpuHangs([&] { encoder.LoseConversions(); });
    queue.DrainAndStop();
    gpuHangs.join();
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 2}));
    EXPECT_EQ(encoder.Dropped(), (std::vector<int64_t>{3, 4}));
}

TEST(EncoderSubmitQueueTest, GrowsPastTheBaseOnlyWhileTheCallerAllowsIt) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({2, 5}, encoder.Callbacks());
    int asked = 0;
    const auto allow = [&] {
        ++asked;
        return true;
    };
    queue.Push(Frame(1), allow);
    queue.Push(Frame(2), allow);
    EXPECT_EQ(asked, 0) << "the base depth is never negotiated";
    EXPECT_FALSE(queue.Backlogged());
    for (int64_t number = 3; number <= 5; ++number)
        queue.Push(Frame(number), allow);
    EXPECT_EQ(asked, 3);
    EXPECT_TRUE(queue.Backlogged());
    EXPECT_EQ(queue.Pending(), 5u);
    EXPECT_EQ(queue.TakeWindow().blocked, 0u) << "an absorbed pause costs the capture thread nothing";
    encoder.Complete(5);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
}

TEST(EncoderSubmitQueueTest, WaitsForRoomWhenItMayNotGrow) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({2, 5}, encoder.Callbacks());
    queue.Push(Frame(1), kNoGrowth);
    queue.Push(Frame(2), kNoGrowth);
    // Asked while the queue is locked: the worker cannot make room before the push waits for it.
    queue.Push(Frame(3), [&] {
        encoder.Complete(1);
        return false;
    });
    EXPECT_LE(queue.Pending(), 2u);
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1}));
    const EncoderSubmitQueue::Window window = queue.TakeWindow();
    EXPECT_EQ(window.blocked, 1u);
    EXPECT_EQ(window.blockedUs, window.blockedMaxUs);
    EXPECT_EQ(window.pendingPeak, 3u);
    EXPECT_EQ(queue.TakeWindow().blocked, 0u) << "a window is reported once";
    encoder.Complete(3);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
}

TEST(EncoderSubmitQueueTest, NeverHoldsMoreThanItsMaximum) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({1, 2}, encoder.Callbacks());
    const auto allow = [] { return true; };
    queue.Push(Frame(1), allow);
    queue.Push(Frame(2), allow);
    // A push keeps the queue locked until it waits, so three pending frames mean it is waiting.
    std::thread encoderCatchesUp([&] {
        while (queue.Pending() < 3)
            std::this_thread::yield();
        encoder.Complete(1);
    });
    queue.Push(Frame(3), allow);
    encoderCatchesUp.join();
    EXPECT_LE(queue.Pending(), 2u);
    EXPECT_EQ(queue.TakeWindow().blocked, 1u);
    encoder.Complete(3);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 2, 3}));
}

TEST(EncoderSubmitQueueTest, ALostConversionOrARefusedFrameCostsOnlyThatFrame) {
    FakeEncoder encoder;
    encoder.Refuse(2);
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, encoder.Callbacks());
    encoder.Complete(3);
    for (int64_t number = 1; number <= 3; ++number)
        queue.Push(Frame(number), kNoGrowth);
    queue.DrainAndStop();
    EXPECT_EQ(encoder.Sent(), (std::vector<int64_t>{1, 3}));
    EXPECT_EQ(encoder.Dropped(), (std::vector<int64_t>{2}));
    EXPECT_EQ(encoder.LostConversions(), 0) << "the encoder refused it";
}

TEST(EncoderSubmitQueueTest, StopWaitsForOneHungConversionNotForEachOfThem) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    queue.Start({4, 4}, encoder.Callbacks());
    for (int64_t number = 1; number <= 4; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(1);
    std::thread gpuHangs([&] { encoder.LoseConversions(); });
    queue.DrainAndStop();
    gpuHangs.join();
    EXPECT_TRUE(encoder.Sent().empty());
    EXPECT_EQ(encoder.Dropped(), (std::vector<int64_t>{1, 2, 3, 4}));
    EXPECT_GE(encoder.LostConversions(), 1);
}

TEST(EncoderSubmitQueueTest, DroppingDiscardsWhatWaitsAndTheQueueCanStartAgain) {
    FakeEncoder encoder;
    EncoderSubmitQueue queue;
    EXPECT_EQ(queue.DropAndStop(), 0u) << "never started";
    queue.Start({4, 4}, encoder.Callbacks());
    for (int64_t number = 1; number <= 3; ++number)
        queue.Push(Frame(number), kNoGrowth);
    encoder.AwaitWaitFor(1);
    std::thread conversionFinishes([&] { encoder.Complete(1); });
    queue.DropAndStop();
    conversionFinishes.join();
    EXPECT_EQ(encoder.Sent().size() + encoder.Dropped().size(), 3u) << "every frame is accounted for";
    EXPECT_EQ(encoder.LostConversions(), 0);

    queue.Start({4, 4}, encoder.Callbacks());
    encoder.Complete(9);
    queue.Push(Frame(9), kNoGrowth);
    EXPECT_EQ(queue.DrainAndStop(), 0u);
    EXPECT_EQ(encoder.Sent().back(), 9);
}

TEST(EncoderSubmitQueueTest, LimitsFollowTheFrameRateAndTheEncodersOwnPipeline) {
    using ce::media::ResolveSubmitQueueLimits;
    // 300 ms at most, the conversion latency always.
    EXPECT_EQ(ResolveSubmitQueueLimits(120, 12).base, ce::media::DeferredSubmitDepth(120));
    EXPECT_EQ(ResolveSubmitQueueLimits(120, 12).max, 36u);
    EXPECT_EQ(ResolveSubmitQueueLimits(60, 6).max, 18u);
    EXPECT_EQ(ResolveSubmitQueueLimits(30, 3).max, 9u);
    // Queue, encoder and the frame in conversion fit FFmpeg's registered textures.
    EXPECT_EQ(ResolveSubmitQueueLimits(240, 24).max, 39u);
    EXPECT_EQ(ResolveSubmitQueueLimits(120, 45).max, 18u);
    // Frames that wait for the ones after them are no backlog.
    const EncoderSubmitQueueLimits lookahead = ResolveSubmitQueueLimits(120, 12, 4);
    EXPECT_EQ(lookahead.ahead, 4u);
    EXPECT_EQ(lookahead.base, ce::media::DeferredSubmitDepth(120) + 4);
    EXPECT_EQ(lookahead.max, 40u);
    EXPECT_GT(ResolveSubmitQueueLimits(0, 500, 4).base, 4u) << "always enough for one frame to go on";
    // Never below the base, whatever is reported.
    for (const auto& [fps, pipeline] : {std::pair<int, int64_t>{120, 63}, {240, 500}, {0, 0}, {-1, -1}}) {
        const EncoderSubmitQueueLimits limits = ResolveSubmitQueueLimits(fps, pipeline);
        EXPECT_GE(limits.base, 1u);
        EXPECT_EQ(limits.max, limits.base);
    }
}

TEST(EncoderSubmitQueueTest, GrowthLeavesATenthOfTheVideoMemoryBudget) {
    using ce::media::VideoMemoryAllowsGrowth;
    EXPECT_TRUE(VideoMemoryAllowsGrowth(800, 1000, 100));
    EXPECT_FALSE(VideoMemoryAllowsGrowth(800, 1000, 101));
    EXPECT_FALSE(VideoMemoryAllowsGrowth(950, 1000, 0)) << "already past it";
    EXPECT_FALSE(VideoMemoryAllowsGrowth(2000, 1000, 1));
    EXPECT_FALSE(VideoMemoryAllowsGrowth(0, 0, 1)) << "unknown budget";
}

TEST(EncoderSubmitTelemetryTest, FramesAreInFlightFromTheHandOverToTheirPacketOrLoss) {
    ce::media::EncoderSubmitTelemetry telemetry;
    for (int frame = 0; frame < 4; ++frame)
        telemetry.OnAccepted();
    EXPECT_EQ(telemetry.InFlight(), 4u) << "frames waiting for the encoder thread count too";
    telemetry.OnSubmitted(0);
    telemetry.OnSubmitted(1);
    telemetry.OnDropped();
    EXPECT_EQ(telemetry.InFlight(), 3u);
    telemetry.OnPacket(0);
    EXPECT_EQ(telemetry.InFlight(), 2u);
    EXPECT_EQ(telemetry.Submitted(), 2u);
    ce::media::EncoderSubmitTelemetry::Window window;
    ASSERT_TRUE(telemetry.TakeWindow(5000, &window));
    EXPECT_EQ(window.inFlight, 2u);
    EXPECT_EQ(window.inFlightPeak, 4u);
    EXPECT_EQ(window.awaitingPacket, 1u);
    telemetry.Reset();
    EXPECT_EQ(telemetry.InFlight(), 0u);
    telemetry.OnPacket(1);  // a late packet of the previous session
    EXPECT_EQ(telemetry.InFlight(), 0u);
}

TEST(EncoderSubmitTelemetryTest, WindowsAreASecondApartAndStartEmpty) {
    ce::media::EncoderSubmitTelemetry telemetry;
    ce::media::EncoderSubmitTelemetry::Window window;
    telemetry.OnSendCall(100);
    telemetry.OnSendCall(300);
    telemetry.OnReceiveCall(50);
    telemetry.OnPipelineFull();
    ASSERT_TRUE(telemetry.TakeWindow(1000, &window));
    EXPECT_EQ(window.sends, 2u);
    EXPECT_EQ(window.sendAvgUs, 200u);
    EXPECT_EQ(window.receiveAvgUs, 50u);
    EXPECT_EQ(window.pipelineFull, 1u);
    telemetry.OnSendCall(700);
    EXPECT_FALSE(telemetry.TakeWindow(1999, &window));
    ASSERT_TRUE(telemetry.TakeWindow(2000, &window));
    EXPECT_EQ(window.sends, 1u);
    EXPECT_EQ(window.sendAvgUs, 700u);
    EXPECT_EQ(window.pipelineFull, 0u);
}

}  // namespace

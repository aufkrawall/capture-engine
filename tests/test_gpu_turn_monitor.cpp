#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <vector>

#include "mediaengine/video/gpu_turn_monitor.h"

// Recordings beside a game that fills the GPU, without a GPU and without a clock: a scheduler decides when a conversion
// ends, and the encoder thread looks at them in order, as EncoderSubmitQueue does. The waits are the measured ones
// (llm-wiki/performance-priority.md "The bad GPU state").

namespace {

using ce::media::GpuTurnMonitor;

constexpr uint64_t kSecondUs = 1'000'000;

struct Recording {
    double fps = 120.0;
    double gameFps = 30.0;
    // How long the encoder thread is busy with a frame after its conversion.
    uint64_t encoderUs = 300;
};

// When a conversion that was handed over at `us` ends.
using Scheduler = std::function<uint64_t(uint64_t us)>;

// One turn at the end of each game frame, for everything that waits.
Scheduler OneTurnPerFrame(double gameFps) {
    return [gameFps](uint64_t us) {
        const double frameUs = 1e6 / gameFps;
        return static_cast<uint64_t>((std::floor(static_cast<double>(us) / frameUs) + 1.0) * frameUs) + 1500;
    };
}

// Typical wait as a part of the game frame, and one in a hundred that takes a whole one.
Scheduler Healthy(double gameFps, double typicalFrames) {
    auto random = std::make_shared<std::mt19937>(7);
    auto last = std::make_shared<uint64_t>(0);
    return [=](uint64_t us) {
        const double frameUs = 1e6 / gameFps;
        const double part = std::uniform_real_distribution<double>(0.4, 1.6)(*random) * typicalFrames;
        const bool outlier = std::uniform_int_distribution<int>(0, 99)(*random) == 0;
        *last = std::max(*last, us + static_cast<uint64_t>((outlier ? 1.0 : part) * frameUs));
        return *last;
    };
}

class Bench {
public:
    std::vector<GpuTurnMonitor::Window> Run(const Recording& recording, const Scheduler& ends, uint64_t seconds) {
        std::vector<GpuTurnMonitor::Window> windows;
        const uint64_t slots = static_cast<uint64_t>(recording.fps * static_cast<double>(seconds));
        for (uint64_t slot = 0; slot < slots; ++slot, ++slot_) {
            const uint64_t us = kSecondUs + skippedUs_ + static_cast<uint64_t>(static_cast<double>(slot_) * 1e6 / recording.fps);
            const int64_t picture = static_cast<int64_t>(static_cast<double>(slot_) * recording.gameFps / recording.fps);
            const uint64_t ended = ends(us);
            const uint64_t looked = std::max(us, encoderFreeUs_);
            const uint64_t seen = std::max(looked, ended);
            encoderFreeUs_ = seen + recording.encoderUs;
            if (const auto window = monitor.Observe({us, seen, seen - looked, picture != picture_}))
                windows.push_back(*window);
            picture_ = picture;
        }
        return windows;
    }
    void Pause(uint64_t us) {
        skippedUs_ += us;
    }

    GpuTurnMonitor monitor;

private:
    uint64_t slot_ = 0;
    uint64_t skippedUs_ = 0;
    uint64_t encoderFreeUs_ = 0;
    int64_t picture_ = -1;
};

}  // namespace

TEST(GpuTurnMonitorTest, OneTurnPerGameFrameIsNoticedAfterTwoWindows) {
    for (const double gameFps : {15.0, 30.0, 45.0, 60.0}) {
        SCOPED_TRACE(gameFps);
        Bench bench;
        bench.Run({.gameFps = gameFps}, OneTurnPerFrame(gameFps), 6);
        EXPECT_FALSE(bench.monitor.OneTurnPerFrame()) << "one window is not enough";
        const auto windows = bench.Run({.gameFps = gameFps}, OneTurnPerFrame(gameFps), 5);
        ASSERT_FALSE(windows.empty());
        EXPECT_TRUE(bench.monitor.OneTurnPerFrame());
        EXPECT_NEAR(windows.back().frameMs, 1000.0 / gameFps, 1.0);
        EXPECT_NEAR(windows.back().turnsPerFrame, 1.0, 0.1);
        EXPECT_GE(windows.back().waitMs, 0.3 * 1000.0 / gameFps);
    }
}

// The measured waits of the good state: 0.14 of the frame at 30 and at 15 fps, and 1% that take a whole frame.
TEST(GpuTurnMonitorTest, AHealthySchedulerIsNeverMistakenForIt) {
    for (const double gameFps : {15.0, 30.0, 45.0, 60.0, 75.0, 120.0}) {
        SCOPED_TRACE(gameFps);
        Bench bench;
        bench.Run({.gameFps = gameFps}, Healthy(gameFps, 0.14), 120);
        EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
        EXPECT_EQ(bench.monitor.Total().oneTurn, 0u);
    }
}

// Without repeats there is one conversion and so one turn per frame in any state, however long it takes.
TEST(GpuTurnMonitorTest, AGameAsFastAsTheRecordingIsNotJudged) {
    Bench bench;
    bench.Run({.fps = 60.0, .gameFps = 60.0}, OneTurnPerFrame(60.0), 60);
    EXPECT_GT(bench.monitor.Total().windows, 5u);
    EXPECT_EQ(bench.monitor.Total().judged, 0u);
    EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
}

// Long waits alone are a slow GPU: with several turns per frame a restart would change nothing.
TEST(GpuTurnMonitorTest, LongWaitsWithSeveralTurnsPerFrameAreNotIt) {
    Bench bench;
    const auto windows = bench.Run(
        {.gameFps = 30.0}, [](uint64_t us) { return us + 11'000; }, 60);
    ASSERT_FALSE(windows.empty());
    EXPECT_TRUE(windows.back().judged);
    EXPECT_GT(windows.back().turnsPerFrame, 2.0);
    EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
}

// An encoder thread that lags behind finds every conversion finished and knows only ranges. It must still notice the
// state, which is when frames are lost, and must not invent it.
TEST(GpuTurnMonitorTest, ABusyEncoderThreadNeitherHidesNorInventsIt) {
    for (const double gameFps : {15.0, 30.0, 45.0, 60.0}) {
        for (const uint64_t encoderUs : {2'000, 5'000, 7'000, 8'000}) {
            SCOPED_TRACE(testing::Message() << gameFps << " game fps, " << encoderUs << " us per frame");
            const Recording busy{.gameFps = gameFps, .encoderUs = encoderUs};
            Bench stuck;
            stuck.Run(busy, OneTurnPerFrame(gameFps), 30);
            EXPECT_TRUE(stuck.monitor.OneTurnPerFrame());
            Bench healthy;
            healthy.Run(busy, Healthy(gameFps, 0.14), 60);
            EXPECT_FALSE(healthy.monitor.OneTurnPerFrame());
            EXPECT_EQ(healthy.monitor.Total().oneTurn, 0u);
        }
    }
}

// An encoder that never keeps up is what is slow then, not the scheduler.
TEST(GpuTurnMonitorTest, AnOverloadedEncoderIsNotBlamedOnTheScheduler) {
    Bench bench;
    bench.Run({.gameFps = 30.0, .encoderUs = 9'000}, Healthy(30.0, 0.14), 120);
    EXPECT_EQ(bench.monitor.Total().oneTurn, 0u);
    EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
}

TEST(GpuTurnMonitorTest, TheVerdictIsTakenBackOnceTheTurnsAreBack) {
    Bench bench;
    bench.Run({}, OneTurnPerFrame(30.0), 15);
    ASSERT_TRUE(bench.monitor.OneTurnPerFrame());
    bench.Run({}, Healthy(30.0, 0.14), 20);
    EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
}

// A game that mostly runs as fast as the recording is judged only where it is slow, such as while it loads.
TEST(GpuTurnMonitorTest, BadWindowsWithUnjudgedOnesBetweenThemAreNotInARow) {
    Bench bench;
    for (int slowScene = 0; slowScene < 3; ++slowScene) {
        bench.Run({.gameFps = 30.0}, OneTurnPerFrame(30.0), 5);
        bench.Run({.gameFps = 120.0}, OneTurnPerFrame(120.0), 20);
        EXPECT_FALSE(bench.monitor.OneTurnPerFrame());
    }
    EXPECT_EQ(bench.monitor.Total().oneTurn, 3u) << "each of them was a bad one";
    EXPECT_EQ(bench.monitor.Total().judged, 3u);
}

TEST(GpuTurnMonitorTest, APauseIsNoSlowGame) {
    Bench bench;
    bench.Run({}, Healthy(30.0, 0.14), 3);
    bench.Pause(60 * kSecondUs);
    const auto windows = bench.Run({}, Healthy(30.0, 0.14), 1);
    ASSERT_EQ(windows.size(), 1u);
    EXPECT_NEAR(windows.front().frameMs, 1000.0 / 30.0, 1.0);
    EXPECT_FALSE(windows.front().oneTurn);
}

// Times that never advance must not end in a division by zero that stays in the recording's totals.
TEST(GpuTurnMonitorTest, ConversionsWithoutAnyTimeBetweenThemAreNotJudged) {
    GpuTurnMonitor monitor;
    for (int conversion = 0; conversion < 60; ++conversion)
        monitor.Observe({kSecondUs, kSecondUs + 5000, 5000, conversion % 2 == 0});
    const auto window = monitor.Observe({kSecondUs + GpuTurnMonitor::kWindowUs, kSecondUs * 9, 5000, true});
    if (!window)
        FAIL() << "window has no value";
    EXPECT_FALSE(window->judged);
    EXPECT_EQ(monitor.Total().judged, 0u);
    EXPECT_EQ(monitor.Total().highestWaitFrames, 0.0);
}

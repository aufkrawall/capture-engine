// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// What a status says about the running session (runtime/core/session_readings.h), read from the state the media helper
// publishes: no helper process, no clock, every number is the test's own.
#include "runtime/core/runtime_telemetry.h"
#include "runtime/core/session_readings.h"

#include <gtest/gtest.h>

#include <memory>

namespace {

using ce::engine::RecordingReadings;
using ce::engine::SessionReadings;

constexpr uint64_t kLiveAt = 100000;

class SessionReadingsTest : public ::testing::Test {
protected:
    void SetUp() override {
        state.recordingStartTime.store(static_cast<int64_t>(kLiveAt));
        config->replayBuffer.durationSeconds = 60;
    }

    RecordingReadings At(uint64_t msAfterLive, uint64_t bytes) {
        state.sessionBytes.store(bytes);
        return readings.Read(state, *config, kLiveAt + msAfterLive);
    }

    CaptureState state{};
    std::unique_ptr<AppConfig> config = std::make_unique<AppConfig>();
    SessionReadings readings;
};

TEST_F(SessionReadingsTest, ARecordingReportsItsTimeBytesAndCounters) {
    state.hostDroppedFrames.store(2);
    state.duplicateFrames.store(5);
    const RecordingReadings live = At(2500, 4096);
    EXPECT_EQ(live.elapsedUs, 2500000);
    EXPECT_EQ(live.bytes, 4096u);
    EXPECT_EQ(live.framesDropped, 2u);
    EXPECT_EQ(live.framesRepeated, 5u);
    EXPECT_EQ(live.replayFillPermille, 0u) << "a recording has no buffer to fill";
    EXPECT_EQ(live.audioWarnings, 0u);
    state.recordingAudioWarnings.store(CE_AUDIO_WARNING_MICROPHONE_MISSING);
    EXPECT_EQ(At(2600, 4096).audioWarnings, CE_AUDIO_WARNING_MICROPHONE_MISSING);
}

TEST_F(SessionReadingsTest, TheCountersOfAStoppedRecordingAreNotReported) {
    state.hostDroppedFrames.store(7);
    state.recordingAudioWarnings.store(CE_AUDIO_WARNING_OUTPUT_MISSING);
    EXPECT_NE(At(1000, 5000).bytes, 0u);
    state.recordingStartTime.store(0);
    const RecordingReadings idle = At(2000, 5000);
    EXPECT_EQ(idle.elapsedUs, 0);
    EXPECT_EQ(idle.bytes, 0u);
    EXPECT_EQ(idle.bitrateKbps, 0u);
    EXPECT_EQ(idle.framesDropped, 0u);
    EXPECT_EQ(idle.audioWarnings, 0u);
}

TEST_F(SessionReadingsTest, ALiveStampAheadOfTheClockIsNotNegativeTime) {
    EXPECT_EQ(readings.Read(state, *config, kLiveAt - 1).elapsedUs, 0);
}

TEST_F(SessionReadingsTest, TheBitrateIsTheAverageOfTheLastSeconds) {
    EXPECT_EQ(At(0, 0).bitrateKbps, 0u);
    EXPECT_EQ(At(500, 5000000).bitrateKbps, 0u) << "half a second is no rate yet";
    // 12.5 MB in a second is 100 Mb/s.
    EXPECT_EQ(At(1000, 12500000).bitrateKbps, 100000u);
    // Samples every 250 ms at 20 Mb/s from here on: the fast start has left the average once the window moved past it.
    uint64_t bytes = 12500000;
    uint32_t kbps = 0;
    for (uint64_t ms = 1250; ms <= 10000; ms += 250) {
        bytes += 625000;
        kbps = At(ms, bytes).bitrateKbps;
    }
    EXPECT_EQ(kbps, 20000u);
}

TEST_F(SessionReadingsTest, AnotherRecordingStartsItsRateFromNothing) {
    At(0, 0);
    EXPECT_NE(At(2000, 9000000).bitrateKbps, 0u);
    state.recordingStartTime.store(static_cast<int64_t>(kLiveAt + 3000));
    EXPECT_EQ(At(3000, 100).bitrateKbps, 0u);
    EXPECT_EQ(At(4000, 125100).bitrateKbps, 1000u) << "only the new recording's bytes count";
    // A byte count that went back, without a new live stamp seen in between, is another file too.
    EXPECT_EQ(At(4250, 50).bitrateKbps, 0u);
}

TEST_F(SessionReadingsTest, TheReplayBufferReportsWhatItHolds) {
    state.SetRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive, true);
    state.replayBufferedMs.store(30000);
    const RecordingReadings half = At(30000, 75000000);
    EXPECT_EQ(half.replayFillPermille, 500u);
    EXPECT_EQ(half.bytes, 75000000u);
    EXPECT_EQ(half.bitrateKbps, 20000u) << "75 MB over the 30 s it covers";
    // Full, the buffer drops its oldest packets: its size stands still and its rate does not fall to nothing.
    state.replayBufferedMs.store(61000);
    At(90000, 150000000);
    const RecordingReadings full = At(95000, 150000000);
    EXPECT_EQ(full.replayFillPermille, 1000u);
    EXPECT_NEAR(full.bitrateKbps, 19672u, 1);
}

TEST(LoopWaitTest, ALiveSessionIsPublishedTwiceASecond) {
    EXPECT_EQ(ce::engine::LoopWaitMs(60000, false), 2000u);
    EXPECT_EQ(ce::engine::LoopWaitMs(60000, true), 500u);
    EXPECT_EQ(ce::engine::LoopWaitMs(120, true), 120u) << "the settings check still comes on time";
    EXPECT_EQ(ce::engine::LoopWaitMs(0, false), 0u);
}

}  // namespace

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The video bitrate a recording achieved, as the log states it at its end (mediaengine/mux/written_bitrate.h).

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "mediaengine/mux/written_bitrate.h"

namespace {

using ce::mux::WrittenBitrateMeter;

constexpr int kFps = 100;
constexpr int64_t kFrameUs = 1'000'000 / kFps;

// `seconds` of constant `mbps`, beginning at `fromSecond`.
void Write(WrittenBitrateMeter& meter, int fromSecond, int seconds, int mbps) {
    const uint64_t frameBytes = static_cast<uint64_t>(mbps) * 1'000'000 / 8 / kFps;
    for (int frame = 0; frame < seconds * kFps; ++frame)
        meter.Observe((static_cast<int64_t>(fromSecond) * kFps + frame) * kFrameUs, frameBytes);
}

TEST(WrittenBitrateTest, StatesTheOvershootAndTheHighestSecond) {
    WrittenBitrateMeter meter;
    meter.SetTarget(80'000'000, 80'000'000);
    Write(meter, 0, 9, 80);
    Write(meter, 9, 1, 160);
    EXPECT_EQ(meter.AverageBps(10'000'000), 88'000'000);
    EXPECT_EQ(meter.PeakSecondBps(), 160'000'000);
    EXPECT_EQ(meter.Describe(10'000'000),
              "achieved=88.00Mbps target=80.00Mbps(+10.0%) max=80.00Mbps peak1s=160.00Mbps(+100.0% of max)@9s "
              "peak10s=88.00Mbps(+10.0% of max)@0s bytes=110000000 dur=10.0s");
}

TEST(WrittenBitrateTest, TheHighestTenSecondsTellAMomentFromALastingOvershoot) {
    WrittenBitrateMeter moment;
    moment.SetTarget(100'000'000, 100'000'000);
    Write(moment, 0, 20, 90);
    Write(moment, 20, 1, 190);
    Write(moment, 21, 19, 90);
    EXPECT_EQ(moment.PeakSecondBps(), 190'000'000);
    EXPECT_EQ(moment.PeakWindowBps(), 100'000'000);

    WrittenBitrateMeter lasting;
    lasting.SetTarget(100'000'000, 100'000'000);
    Write(lasting, 0, 20, 90);
    Write(lasting, 20, 12, 120);
    Write(lasting, 32, 8, 90);
    EXPECT_EQ(lasting.PeakWindowBps(), 120'000'000);
    EXPECT_NE(lasting.Describe(40'000'000).find("peak10s=120.00Mbps(+20.0% of max)@20s"), std::string::npos)
        << lasting.Describe(40'000'000);
}

TEST(WrittenBitrateTest, SecondsWithoutPacketsCountInTheTenSeconds) {
    WrittenBitrateMeter meter;
    Write(meter, 0, 5, 100);
    Write(meter, 8, 2, 100);  // three empty seconds inside the window
    EXPECT_EQ(meter.PeakWindowBps(), 70'000'000);
    Write(meter, 40, 6, 100);  // and nothing left of it after a long hole
    EXPECT_EQ(meter.PeakWindowBps(), 70'000'000);
    Write(meter, 46, 2, 100);
    EXPECT_EQ(meter.PeakWindowBps(), 80'000'000);
}

TEST(WrittenBitrateTest, ARateTheEncoderWasNotGivenIsNotCompared) {
    WrittenBitrateMeter meter;
    meter.SetTarget(0, 0);
    Write(meter, 0, 2, 40);
    EXPECT_EQ(meter.Describe(2'000'000),
              "achieved=40.00Mbps target=none max=encoder peak1s=40.00Mbps@0s bytes=10000000 dur=2.0s");
}

TEST(WrittenBitrateTest, ReorderedPacketsDoNotReopenASecond) {
    WrittenBitrateMeter meter;
    meter.Observe(990'000, 1000);
    meter.Observe(1'010'000, 1000);
    meter.Observe(1'000'000, 1000);
    meter.Observe(980'000, 1000);  // a B-frame behind the boundary
    meter.Observe(1'020'000, 1000);
    EXPECT_EQ(meter.Bytes(), 5000u);
    EXPECT_EQ(meter.PeakSecondBps(), 4 * 8000);
}

TEST(WrittenBitrateTest, TheNextRecordingStartsEmptyAndKeepsItsTarget) {
    WrittenBitrateMeter meter;
    meter.SetTarget(40'000'000, 0);
    Write(meter, 0, 3, 90);
    meter.ResetWritten();
    EXPECT_EQ(meter.Bytes(), 0u);
    EXPECT_EQ(meter.PeakSecondBps(), 0);
    EXPECT_EQ(meter.PeakWindowBps(), 0);
    EXPECT_EQ(meter.AverageBps(0), 0) << "a recording without a length has no rate";
    Write(meter, 0, 1, 40);
    EXPECT_EQ(meter.Describe(1'000'000),
              "achieved=40.00Mbps target=40.00Mbps(+0.0%) max=encoder peak1s=40.00Mbps@0s bytes=5000000 dur=1.0s");
}

}  // namespace

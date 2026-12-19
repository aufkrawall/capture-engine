#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <random>
#include <utility>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"
#include "common/capture/frame_timing_utils.h"

namespace {

constexpr int64_t kQpcFreq = 1000000;
constexpr int64_t kOutputInterval = 8333;

void CheckRateChange(int64_t firstInterval, int64_t nextInterval, size_t rampFrames,
                     int64_t origin = 1000000, int64_t qpcFreq = kQpcFreq) {
    InputFrameRatePredictor predictor;
    const int64_t outputInterval = qpcFreq / 120;
    const size_t changeFrame = 128;
    const size_t settledFrame = changeFrame + rampFrames + 128;
    const size_t totalFrames = settledFrame + 128;
    int64_t raw = origin;
    int64_t previous = 0;
    int64_t settledMaxError = 0;
    for (size_t i = 0; i < totalFrames; ++i) {
        int64_t interval = i < changeFrame ? firstInterval : nextInterval;
        if (i >= changeFrame && i < changeFrame + rampFrames) {
            interval = firstInterval + (nextInterval - firstInterval) *
                                           static_cast<int64_t>(i - changeFrame + 1) /
                                           static_cast<int64_t>(rampFrames);
        }
        raw += interval;
        predictor.Update(raw, qpcFreq);
        const int64_t selected = predictor.SmoothMonotonicTimestamp(raw, outputInterval);
        ASSERT_GT(selected, previous) << "frame " << i;
        EXPECT_LE(AbsoluteTimestampDistance(selected, raw), predictor.GetSmoothingMaxDeviationQpc(outputInterval))
            << "frame " << i;
        previous = selected;
        if (i >= settledFrame) {
            settledMaxError = std::max(settledMaxError, AbsoluteTimestampDistance(selected, raw));
        }
    }
    // A steady source after a rate change has no noise to smooth. Its old interval
    // must not survive as a permanent content-time offset (previously 2.8-4.2 ms).
    EXPECT_LE(settledMaxError, 1) << "interval " << firstInterval << " -> " << nextInterval;
    EXPECT_EQ(predictor.SmoothingSnapCount(), 0u);
}

}  // namespace

TEST(FrameTimestampSmoothingTest, RateChangesDoNotLeavePermanentPhaseOffsets) {
    for (const auto& intervals : {std::pair<int64_t, int64_t>{11200, 13000}, {13000, 11200},
                                  {7143, 8333}, {8333, 7143}}) {
        CheckRateChange(intervals.first, intervals.second, 0);
    }
}

TEST(FrameTimestampSmoothingTest, GradualRateChangesDoNotLeavePermanentPhaseOffsets) {
    CheckRateChange(11200, 13000, 256);
    CheckRateChange(13000, 11200, 256);
}

TEST(FrameTimestampSmoothingTest, PhaseFitPreservesPrecisionAtLargeQpcValues) {
    // Beyond double's exact-integer range: fit relative timestamps, not absolute QPC.
    const int64_t origin = (int64_t{1} << 55) + 123;
    CheckRateChange(112000, 130000, 0, origin, 10000000);
    CheckRateChange(130000, 112000, 256, origin, 10000000);
}

TEST(FrameTimestampSmoothingTest, QuantizedSurplusSourcesKeepEveryGapInsideOneOutputInterval) {
    for (const double fps : {135.0, 140.0, 144.0}) {
        InputFrameRatePredictor predictor;
        int64_t previous = 0;
        int64_t largestGap = 0;
        for (size_t i = 0; i < 1200; ++i) {
            const int64_t ideal = 1000000 + static_cast<int64_t>(static_cast<double>(i) * 1000000.0 / fps);
            const int64_t raw = ((ideal + 4999) / 5000) * 5000;
            predictor.Update(raw, kQpcFreq);
            const int64_t selected = predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
            ASSERT_GT(selected, previous) << "fps " << fps << " frame " << i;
            EXPECT_LE(AbsoluteTimestampDistance(selected, raw), predictor.GetSmoothingMaxDeviationQpc(kOutputInterval));
            if (i >= 64) {
                largestGap = std::max(largestGap, selected - previous);
            }
            previous = selected;
        }
        EXPECT_LE(largestGap, kOutputInterval) << "fps " << fps;
        EXPECT_EQ(predictor.SmoothingSnapCount(), 0u);
    }
}

TEST(FrameTimestampSmoothingTest, ARealStallClearsTheOldPhaseHistory) {
    InputFrameRatePredictor predictor;
    int64_t raw = 1000000;
    for (int i = 0; i < 96; ++i) {
        raw += i < 48 ? 11200 : 13000;
        predictor.Update(raw, kQpcFreq);
        predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
    }
    raw += 100000;
    predictor.Update(raw, kQpcFreq);
    EXPECT_EQ(predictor.SmoothMonotonicTimestamp(raw, kOutputInterval), raw);
    EXPECT_EQ(predictor.SmoothingSnapCount(), 1u);
    for (int i = 0; i < 64; ++i) {
        raw += 13000;
        predictor.Update(raw, kQpcFreq);
        EXPECT_LE(AbsoluteTimestampDistance(predictor.SmoothMonotonicTimestamp(raw, kOutputInterval), raw), 1)
            << "post-stall frame " << i;
    }
}

TEST(FrameTimestampSmoothingTest, ResetDiscardsAChangedSourcePhase) {
    InputFrameRatePredictor predictor;
    int64_t raw = 1000000;
    for (int i = 0; i < 96; ++i) {
        raw += i < 48 ? 11200 : 13000;
        predictor.Update(raw, kQpcFreq);
        predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
    }
    predictor.Reset();
    raw = 500000;
    for (int i = 0; i < 64; ++i) {
        raw += 7143;
        predictor.Update(raw, kQpcFreq);
        EXPECT_LE(AbsoluteTimestampDistance(predictor.SmoothMonotonicTimestamp(raw, kOutputInterval), raw), 1);
    }
    EXPECT_EQ(predictor.SmoothingSnapCount(), 0u);
}

TEST(FrameTimestampSmoothingTest, DuplicateTimestampsDoNotAdvanceTheFittedSourceOrdinal) {
    InputFrameRatePredictor predictor;
    int64_t raw = 1000000;
    int64_t previous = 0;
    for (int i = 0; i < 256; ++i) {
        if (i % 7 != 0) {
            raw += 7143;
        }
        predictor.Update(raw, kQpcFreq);
        const int64_t selected = predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
        EXPECT_GT(selected, previous);
        EXPECT_LE(AbsoluteTimestampDistance(selected, raw), predictor.GetSmoothingMaxDeviationQpc(kOutputInterval));
        if (i >= 64 && i % 7 != 0) {
            EXPECT_LE(AbsoluteTimestampDistance(selected, raw), 1);
        }
        previous = selected;
    }
}

TEST(FrameTimestampSmoothingTest, LongThinnedSourceRateChangesRemainAnchored) {
    InputFrameRatePredictor predictor;
    int64_t raw = (int64_t{1} << 55) + 123;
    int64_t previous = 0;
    int64_t settledMaxError = 0;
    for (size_t i = 0; i < 300000; ++i) {
        const uint32_t span = 1u + static_cast<uint32_t>(i % 4);
        raw += (i < 150000 ? 112000 : 130000) * static_cast<int64_t>(span);
        predictor.Update(raw, 10000000, span);
        const int64_t selected = predictor.SmoothMonotonicTimestamp(raw, 83333, span);
        ASSERT_GT(selected, previous) << "frame " << i;
        EXPECT_LE(AbsoluteTimestampDistance(selected, raw), predictor.GetSmoothingMaxDeviationQpc(83333));
        if (i >= 150128) {
            settledMaxError = std::max(settledMaxError, AbsoluteTimestampDistance(selected, raw));
        }
        previous = selected;
    }
    EXPECT_LE(settledMaxError, 1);
    EXPECT_EQ(predictor.SmoothingSnapCount(), 0u);
    EXPECT_NEAR(predictor.GetPredictedFps(10000000), 10000000.0 / 130000.0, 0.001);
}

namespace {

// What screen capture delivered for a game below a 144 Hz refresh (session 20261219_184509): one picture per refresh,
// some refreshes without one, and now and then two pictures that carry one refresh's stamp while a neighbour has none.
struct PairedSource {
    std::vector<int64_t> raw;
    size_t pairs = 0;
};

PairedSource MakePairedSource(double refreshHz, double gameFps, double pairsPerSecond, size_t refreshes) {
    std::mt19937 random(20261219);  // NOLINT(bugprone-random-generator-seed) - the same source in every run
    const auto chance = [&](double probability) { return random() < probability * 4294967296.0; };
    PairedSource source;
    const auto stamp = [&](size_t refresh) {
        return 1000000 + static_cast<int64_t>(std::llround(static_cast<double>(refresh) * 1000000.0 / refreshHz));
    };
    for (size_t refresh = 0; refresh < refreshes; ++refresh) {
        if (!chance(gameFps / refreshHz)) {
            continue;  // the game had nothing new for this refresh
        }
        if (refresh > 64 && chance(pairsPerSecond / gameFps)) {
            // Two pictures for two refreshes, stamped with the first of them or with the second.
            const int64_t shared = stamp(refresh + (chance(0.5) ? 1 : 0));
            source.raw.push_back(shared);
            source.raw.push_back(shared);
            ++source.pairs;
            ++refresh;
            continue;
        }
        source.raw.push_back(stamp(refresh));
    }
    return source;
}

struct Playout {
    int repeats = 0;
    int seconds = 0;
};

// The CFR playout loop over the smoothed stamps, with the second frame of every pair kept or dropped.
Playout PlayPairedSource(const PairedSource& source, bool keepPairs) {
    namespace policy = ce::capture_policy;
    InputFrameRatePredictor predictor;
    std::vector<int64_t> selection;
    uint32_t span = 1;
    for (const int64_t raw : source.raw) {
        if (predictor.IsLastRawTimestamp(raw)) {
            if (!keepPairs) {
                ++span;
                continue;
            }
            selection.push_back(predictor.SmoothSameTimestampPicture(kOutputInterval));
        } else {
            predictor.Update(raw, kQpcFreq, span);
            selection.push_back(predictor.SmoothMonotonicTimestamp(raw, kOutputInterval, span));
            span = 1;
        }
        // One tick more than the limit when the first of a pair already sits on it and the order has to hold.
        EXPECT_LE(AbsoluteTimestampDistance(selection.back(), raw),
                  predictor.GetSmoothingMaxDeviationQpc(kOutputInterval) + 1);
        if (selection.size() > 1) {
            EXPECT_GT(selection.back(), selection[selection.size() - 2]);
        }
    }
    const int64_t tolerance = policy::GetWgcActiveDelayResidualToleranceQpc(kOutputInterval);
    std::deque<int64_t> buffer(selection.begin() + 64, selection.end());
    const int64_t start = buffer.front();
    const int64_t end = selection.back() - 4 * kOutputInterval;
    int64_t lastEmitted = 0;
    Playout result;
    for (int64_t target = start; target <= end; target += kOutputInterval) {
        while (buffer.size() > 1 &&
               policy::ShouldDropCfrFrontForNearerPlayout(buffer[0], buffer[1], target, tolerance)) {
            buffer.pop_front();
        }
        if (policy::DecideCfrNearestPlayout(buffer.front(), target, tolerance, lastEmitted).emit) {
            lastEmitted = buffer.front();
            buffer.pop_front();
        } else {
            ++result.repeats;
        }
    }
    result.seconds = static_cast<int>((end - start) / 1000000);
    return result;
}

}  // namespace

TEST(FrameTimestampSmoothingTest, PicturesWithARepeatedTimestampFillTheHoleNextToThem) {
    const PairedSource source = MakePairedSource(144.0, 139.6, 8.0, 144 * 600);
    ASSERT_GT(source.pairs, 4000u);
    const Playout dropped = PlayPairedSource(source, false);
    const Playout kept = PlayPairedSource(source, true);
    EXPECT_GT(dropped.repeats, dropped.seconds);
    EXPECT_LT(kept.repeats * 4, dropped.repeats);
}

TEST(FrameTimestampSmoothingTest, KeepingPairsNeverCostsARepeatAtOtherRates) {
    for (const double refresh : {120.0, 144.0, 165.0, 240.0}) {
        for (const double share : {0.5, 0.8, 0.95, 1.0}) {
            for (const double pairsPerSecond : {1.0, 8.0, 20.0}) {
                const PairedSource source =
                    MakePairedSource(refresh, refresh * share, pairsPerSecond, static_cast<size_t>(refresh) * 120);
                const Playout dropped = PlayPairedSource(source, false);
                const Playout kept = PlayPairedSource(source, true);
                EXPECT_LE(kept.repeats, dropped.repeats)
                    << "refresh " << refresh << " share " << share << " pairs/s " << pairsPerSecond;
            }
        }
    }
}

TEST(FrameTimestampSmoothingTest, APairMovesTowardsTheSideWithTheHole) {
    constexpr int64_t kInterval = 7000;
    for (const bool holeBefore : {true, false}) {
        InputFrameRatePredictor predictor;
        int64_t raw = 1000000;
        for (int i = 0; i < 64; ++i) {
            raw += kInterval;
            predictor.Update(raw, kQpcFreq);
            predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
        }
        raw += holeBefore ? 2 * kInterval : kInterval;
        EXPECT_FALSE(predictor.IsLastRawTimestamp(raw));
        predictor.Update(raw, kQpcFreq);
        const int64_t first = predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
        ASSERT_TRUE(predictor.IsLastRawTimestamp(raw));
        const int64_t second = predictor.SmoothSameTimestampPicture(kOutputInterval);
        raw += holeBefore ? kInterval : 2 * kInterval;
        predictor.Update(raw, kQpcFreq);
        const int64_t next = predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
        // No two neighbours are further apart than one output interval, so no slot between them stays empty.
        EXPECT_GT(second - first, kInterval / 2) << "holeBefore " << holeBefore;
        EXPECT_LE(second - first, kOutputInterval) << "holeBefore " << holeBefore;
        EXPECT_GT(next - second, kInterval / 2) << "holeBefore " << holeBefore;
        EXPECT_LE(next - second, kOutputInterval) << "holeBefore " << holeBefore;
        // The pair counts as two source frames, so the rate stays that of the source.
        EXPECT_NEAR(predictor.GetPredictedFps(kQpcFreq), 1000000.0 / kInterval, 1000000.0 / kInterval * 0.3);
        EXPECT_EQ(predictor.SmoothingSnapCount(), 0u);
    }
}

TEST(FrameTimestampSmoothingTest, AStallAfterAPairIsStillAStall) {
    InputFrameRatePredictor predictor;
    int64_t raw = 1000000;
    for (int i = 0; i < 64; ++i) {
        raw += 7143;
        predictor.Update(raw, kQpcFreq);
        predictor.SmoothMonotonicTimestamp(raw, kOutputInterval);
    }
    predictor.SmoothSameTimestampPicture(kOutputInterval);
    raw += 100000;
    predictor.Update(raw, kQpcFreq);
    EXPECT_EQ(predictor.SmoothMonotonicTimestamp(raw, kOutputInterval), raw);
    EXPECT_EQ(predictor.SmoothingSnapCount(), 1u);
}

TEST(FrameTimestampSmoothingTest, PairsBeforeCalibrationOnlyKeepTheOrder) {
    InputFrameRatePredictor predictor;
    predictor.Update(1000000, kQpcFreq);
    EXPECT_EQ(predictor.SmoothMonotonicTimestamp(1000000, kOutputInterval), 1000000);
    EXPECT_EQ(predictor.SmoothSameTimestampPicture(kOutputInterval), 1000001);
    EXPECT_FALSE(predictor.IsLastRawTimestamp(0));
    predictor.Reset();
    EXPECT_FALSE(predictor.IsLastRawTimestamp(1000000));
}

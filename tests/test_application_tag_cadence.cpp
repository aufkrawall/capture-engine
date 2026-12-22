#include <gtest/gtest.h>

#include "hook/fg/fg_detection.h"
#include "hook/metrics/application_tag_cadence.h"
#include "hook/metrics/performance_metrics.h"
#include "hook/overlay/overlay_metrics_publisher.h"

#include <array>
#include <cstdint>

namespace {

using ce::system_latency::ApplicationTagCadence;
using ce::system_latency::ResolveMeasuredFGMultiplier;
using ce::system_latency::Tracker;

// Long enough for the tag cadence to fill and for a factor to be proven after it.
constexpr int kProvingFrames = 2 * ce::system_latency::GeneratorFactorMeasurement::kProvingSourceFrames;

TEST(ApplicationTagCadenceTest, ResolveMeasuredFGMultiplierQuantizesWithDeadZones) {
    EXPECT_EQ(ResolveMeasuredFGMultiplier(8'333, 4'166), 2);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(16'667, 8'333), 2);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(12'500, 4'166), 3);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(12'886, 4'310), 3);  // uncapped ~232 / 77.6 fps
    EXPECT_EQ(ResolveMeasuredFGMultiplier(16'667, 4'166), 4);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(20'833, 4'166), 5);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(25'000, 4'166), 6);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(29'167, 4'166), 0);  // above maxMultiplier (6)

    // Idle / near-1x never invents a 2x multiplier.
    EXPECT_EQ(ResolveMeasuredFGMultiplier(4'166, 4'166), 0);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(6'000, 4'166), 0);

    // Dead zones around half-integers prevent flapping on jittery ratios.
    EXPECT_EQ(ResolveMeasuredFGMultiplier(10'415, 4'166), 0);  // 2.50x
    EXPECT_EQ(ResolveMeasuredFGMultiplier(14'581, 4'166), 0);  // 3.50x

    // Invalid / stale bounds.
    EXPECT_EQ(ResolveMeasuredFGMultiplier(0, 4'166), 0);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(12'500, 0), 0);
    EXPECT_EQ(ResolveMeasuredFGMultiplier(260'000, 4'166), 0);
}

TEST(ApplicationTagCadenceTest, DeduplicatesMultiRoleFrameTokensAndIgnoresLegacyWhileActive) {
    ApplicationTagCadence cadence;
    std::array<uint8_t, 6> tokenPool{};
    int64_t timeUs = 10'000'000;
    for (int frame = 0; frame < 16; ++frame) {
        const void* token = &tokenPool[static_cast<size_t>(frame) % tokenPool.size()];
        // Mirror HFW + OptiScaler: one legacy slSetTag plus three slSetTagForFrame calls
        // sharing the same rotating frameToken (MV, Depth, HUDLess).
        cadence.Observe(timeUs, 0, nullptr, /*isFrameScopedApi=*/false, /*hasDepthTag=*/true);
        cadence.Observe(timeUs + 50, 0, token, /*isFrameScopedApi=*/true, /*hasDepthTag=*/false);
        cadence.Observe(timeUs + 100, 0, token, /*isFrameScopedApi=*/true, /*hasDepthTag=*/false);
        cadence.Observe(timeUs + 150, 0, token, /*isFrameScopedApi=*/true, /*hasDepthTag=*/false);
        // Secondary viewport must not double-count.
        cadence.Observe(timeUs + 200, 1, &tokenPool[5], /*isFrameScopedApi=*/true, /*hasDepthTag=*/false);
        timeUs += 12'500;
    }

    EXPECT_EQ(cadence.IntervalCount(), 15u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 12'500);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs + ApplicationTagCadence::kMaximumIntervalUs + 1), 0);
}

TEST(ApplicationTagCadenceTest, LegacyDepthTagWorksAndTakesOverAfterFrameScopedStreamStops) {
    ApplicationTagCadence cadence;
    std::array<uint8_t, 4> tokenPool{};
    int64_t timeUs = 20'000'000;
    for (int frame = 0; frame < 10; ++frame) {
        cadence.Observe(timeUs, 0, &tokenPool[static_cast<size_t>(frame) % tokenPool.size()], true, false);
        timeUs += 10'000;
    }
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 10'000);

    // Wait past freshness so legacy slSetTag is allowed to take over cleanly without mixing intervals.
    timeUs += ApplicationTagCadence::kMaximumIntervalUs + 50'000;
    for (int frame = 0; frame < 12; ++frame) {
        // Non-Depth role tags must not count.
        cadence.Observe(timeUs - 100, 0, nullptr, false, false);
        cadence.Observe(timeUs, 0, nullptr, false, true);
        timeUs += 12'500;
    }
    EXPECT_EQ(cadence.IntervalCount(), 11u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 12'500);
}

TEST(ApplicationTagCadenceTest, TrackerMeasuresThreeXOverTwoXRequestWithoutPresentHookOrPcl) {
    Tracker tracker;
    // Game reports 2x (120 base) through slDLSSGSetOptions, while runtime outputs 240 Hz (3x of 80 Hz).
    tracker.SetFrameGeneration(120.0f, 2, /*fgType=*/1);
    std::array<uint8_t, 6> tokenPool{};
    int64_t nowUs = 30'000'000;
    for (int frame = 0; frame < kProvingFrames; ++frame) {
        const void* token = &tokenPool[static_cast<size_t>(frame) % tokenPool.size()];
        tracker.ObserveApplicationTagFrame(nowUs, 0, token, true, false);
        tracker.ObserveApplicationTagFrame(nowUs + 40, 0, token, true, false);
        tracker.ObserveApplicationTagFrame(nowUs + 80, 0, token, true, false);
        tracker.ObserveApplicationTagFrame(nowUs, 0, nullptr, false, true);
        for (int out = 0; out < 3; ++out) {
            const int64_t displayUs = nowUs + 4'166 * (out + 1);
            tracker.ObservePresent(displayUs - 1'000, 0, ce::system_latency::FrameBeginKind::Modelled);
            tracker.ObserveDisplay(displayUs, displayUs - 1'000);
        }
        nowUs += 12'498;
    }

    const auto rates = tracker.GetMeasuredRates(nowUs);
    EXPECT_EQ(rates.outputIntervalUs, 4'166);
    EXPECT_EQ(rates.sourceIntervalUs, 12'498);
    EXPECT_EQ(rates.measuredMultiplier, 3);

    const auto diag = tracker.GetDiagnostics(nowUs);
    EXPECT_FALSE(diag.applicationPresentStreamFresh);
    EXPECT_TRUE(diag.tagStreamFresh);
    EXPECT_EQ(diag.tagIntervalUs, 12'498);
    EXPECT_EQ(diag.applicationIntervalUs, 12'498);
    EXPECT_EQ(diag.observedOutputRatioPermille, 3000);
    EXPECT_EQ(diag.measuredFgMultiplier, 3);
    // Tag timestamps are mid-frame, never paired as application Presents for hold measurement.
    EXPECT_FALSE(diag.generatorHoldMeasured);
}

TEST(ApplicationTagCadenceTest, PerformanceMetricsAndPublisherCorrectReportedTwoXToMeasuredThreeX) {
    PerformanceMetrics metrics;
    SharedDisplayTiming timing{};
    timing.Reset(1, 1, DisplayTimingStatus::Active);

    const bool prevActive = g_FGCompat.IsDLSSFGApiActive();
    g_FGCompat.SetDLSSGHealthIdle(false);
    g_FGCompat.SetDLSSFGActive(true, 2);
    metrics.SetFGMetrics(240.0f, 120.0f, 2, /*fgType=*/1);

    std::array<uint8_t, 6> tokenPool{};
    int64_t nowUs = 40'000'000;
    for (int frame = 0; frame < kProvingFrames; ++frame) {
        const void* token = &tokenPool[static_cast<size_t>(frame) % tokenPool.size()];
        metrics.ObserveApplicationTagFrame(nowUs, 0, token, true, false);
        metrics.ObserveApplicationTagFrame(nowUs + 40, 0, token, true, false);
        for (int out = 0; out < 3; ++out) {
            const int64_t displayUs = nowUs + 4'166 * (out + 1);
            timing.Publish(displayUs, displayUs, displayUs - 1'000);
        }
        nowUs += 12'498;
        metrics.ConsumeDisplayTiming(timing, nowUs);
        // Publication asks for the proof on every Present, under the same request.
        (void)metrics.ProvenFGMultiplier(2);
    }

    EXPECT_EQ(metrics.GetFGMultiplier(), 2) << "a measurement alone changes nothing; the owner decides";
    EXPECT_EQ(metrics.ProvenFGMultiplier(2), 3);
    EXPECT_NEAR(metrics.GetFGBaseFPS(), 80.0f, 0.5f);
    EXPECT_NEAR(metrics.GetFGOutputFPS(), 240.0f, 1.0f);

    ce::overlay_metrics::PublishOverlayFGMetrics(&metrics, {
                                                               .effectiveFGActive = true,
                                                               .runtimeMode = ce::fg_runtime::RuntimeMode::kDLSSFG,
                                                               .outputFPS = 240.0f,
                                                               .baseFPS = 120.0f,
                                                               .multiplier = 2,
                                                               .publicationSource = "test",
                                                           });
    EXPECT_EQ(g_FGCompat.GetFGMultiplier(), 3);
    EXPECT_EQ(g_FGCompat.GetDLSSFGRequestedMultiplier(), 2);
    EXPECT_EQ(metrics.GetFGMultiplier(), 3);
    EXPECT_EQ(metrics.GetReportedFGMultiplier(), 2);
    // Repeated SetOptions(2x) poll must not overwrite the measured runtime multiplier.
    g_FGCompat.SetDLSSFGMultiplier(2);
    EXPECT_EQ(g_FGCompat.GetFGMultiplier(), 3);

    // A changed request makes the wrapper start over, so the old proof is void.
    EXPECT_EQ(metrics.ProvenFGMultiplier(4), 0);

    // Turning DLSS FG off clears the measured multiplier.
    metrics.SetFGMetrics(0.0f, 0.0f, 1, 0);
    EXPECT_EQ(metrics.ProvenFGMultiplier(4), 0);
    EXPECT_EQ(metrics.GetFGMultiplier(), 1);
    g_FGCompat.SetDLSSFGActive(prevActive);
}

TEST(ApplicationTagCadenceTest, IgnoresNonDlssFgAndIdleOneToOneTagCadence) {
    Tracker fsr;
    fsr.SetFrameGeneration(60.0f, 2, /*fgType=*/2);
    std::array<uint8_t, 4> tokens{};
    int64_t nowUs = 50'000'000;
    for (int frame = 0; frame < 20; ++frame) {
        fsr.ObserveApplicationTagFrame(nowUs, 0, &tokens[static_cast<size_t>(frame) % tokens.size()], true, false);
        fsr.ObserveDisplay(nowUs + 4'166, nowUs + 3'000);
        fsr.ObserveDisplay(nowUs + 8'332, nowUs + 7'000);
        fsr.ObserveDisplay(nowUs + 12'498, nowUs + 11'000);
        nowUs += 12'498;
    }
    EXPECT_EQ(fsr.GetMeasuredRates(nowUs).measuredMultiplier, 0);
    EXPECT_FALSE(fsr.GetDiagnostics(nowUs).tagStreamFresh);

    Tracker idle;
    idle.SetFrameGeneration(80.0f, 2, /*fgType=*/1);
    for (int frame = 0; frame < 20; ++frame) {
        idle.ObserveApplicationTagFrame(nowUs, 0, &tokens[static_cast<size_t>(frame) % tokens.size()], true, false);
        idle.ObserveDisplay(nowUs + 12'500, nowUs + 11'500);
        nowUs += 12'500;
    }
    EXPECT_EQ(idle.GetMeasuredRates(nowUs).measuredMultiplier, 0);
}

TEST(ApplicationTagCadenceTest, IgnoresConcurrentSecondaryViewportAndSwitchesAfterStaleness) {
    ApplicationTagCadence cadence;
    std::array<uint8_t, 4> tokenPool{};
    int64_t timeUs = 60'000'000;
    for (int frame = 0; frame < 14; ++frame) {
        const void* token = &tokenPool[static_cast<size_t>(frame) % tokenPool.size()];
        cadence.Observe(timeUs, 0, token, true, false);
        // A stale/backward timestamp from an inactive secondary viewport must not reset viewport 0.
        cadence.Observe(timeUs - 5'000'000, 1, &tokenPool[3], true, false);
        timeUs += 12'500;
    }
    EXPECT_EQ(cadence.IntervalCount(), 13u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 12'500);

    // Once viewport 0 stops past freshness, viewport 1 takes over cleanly with fresh intervals.
    timeUs += ApplicationTagCadence::kMaximumIntervalUs + 50'000;
    for (int frame = 0; frame < 12; ++frame) {
        cadence.Observe(timeUs, 1, &tokenPool[static_cast<size_t>(frame) % tokenPool.size()], true, false);
        timeUs += 10'000;
    }
    EXPECT_EQ(cadence.IntervalCount(), 11u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 10'000);
}

TEST(ApplicationTagCadenceTest, LegacyTagsFollowAViewportThatReplacesTheirs) {
    ApplicationTagCadence cadence;
    int64_t timeUs = 60'000'000;
    for (int frame = 0; frame < 14; ++frame) {
        cadence.Observe(timeUs, 0, nullptr, false, true);
        // A second viewport beside the first one, on time or with an old time stamp, never counts.
        cadence.Observe(timeUs + 5'000, 1, nullptr, false, true);
        cadence.Observe(timeUs - 5'000'000, 1, nullptr, false, true);
        timeUs += 12'500;
    }
    EXPECT_EQ(cadence.IntervalCount(), 13u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 12'500);

    // The game has made a new viewport: the first one never comes back.
    timeUs += ApplicationTagCadence::kMaximumIntervalUs + 50'000;
    for (int frame = 0; frame < 12; ++frame) {
        cadence.Observe(timeUs, 1, nullptr, false, true);
        cadence.Observe(timeUs + 5'000, 2, nullptr, false, true);
        timeUs += 10'000;
    }
    EXPECT_EQ(cadence.IntervalCount(), 11u);
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 10'000);

    // A clock that starts again is followed by the latched viewport, which begins anew.
    timeUs = 1'000'000;
    for (int frame = 0; frame < 13; ++frame) {
        cadence.Observe(timeUs, 1, nullptr, false, true);
        timeUs += 8'000;
    }
    EXPECT_EQ(cadence.FreshIntervalUs(timeUs), 8'000);
}

TEST(ApplicationTagCadenceTest, StaleMarkerReportFallsBackToTagCadenceForEffectiveMultiplier) {
    Tracker tracker;
    tracker.SetFrameGeneration(120.0f, 2, /*fgType=*/1);
    int64_t nowUs = 70'000'000;

    // Submit one trusted 2x PCL marker report (8.333 ms simulation interval).
    ce::system_latency::NativeReport report{};
    report.count = 4;
    for (size_t i = 0; i < 4; ++i) {
        const uint64_t base = static_cast<uint64_t>(nowUs + static_cast<int64_t>(i) * 8'333);
        report.frames[i].frameId = i + 1;
        report.frames[i].inputSampleTimeUs = base;
        report.frames[i].simulationStartTimeUs = base + 1'000;
        report.frames[i].presentStartTimeUs = base + 2'000;
        report.frames[i].gpuRenderEndTimeUs = base + 3'000;
    }
    tracker.SubmitNativeReport(report);

    // Advance well past kSampleFreshnessUs (2 s) with 3x display/tag cadence (80 Hz -> 240 Hz).
    nowUs += ce::system_latency::kSampleFreshnessUs + 500'000;
    std::array<uint8_t, 6> tokens{};
    for (int frame = 0; frame < kProvingFrames; ++frame) {
        tracker.ObserveApplicationTagFrame(nowUs, 0, &tokens[static_cast<size_t>(frame) % tokens.size()], true, false);
        for (int out = 0; out < 3; ++out) {
            const int64_t displayUs = nowUs + 4'166 * (out + 1);
            tracker.ObservePresent(displayUs - 1'000, 0, ce::system_latency::FrameBeginKind::Modelled);
            tracker.ObserveDisplay(displayUs, displayUs - 1'000);
        }
        nowUs += 12'498;
    }

    EXPECT_EQ(tracker.GetMeasuredRates(nowUs).measuredMultiplier, 3);
    EXPECT_EQ(tracker.GetDiagnostics(nowUs).measuredFgMultiplier, 3);
    EXPECT_EQ(tracker.GetDiagnostics(nowUs).applicationIntervalUs, 12'498);
}

}  // namespace

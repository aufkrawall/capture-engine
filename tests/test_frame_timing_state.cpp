#include "hook/metrics/performance_metrics.h"

#include <gtest/gtest.h>

namespace {
using State = PerformanceMetrics::FrameTimingState;

TEST(FrameTimingStateTest, StartupUsesTheFirstActualIntervalWithoutAStartupGapFrame) {
    PerformanceMetrics metrics;
    metrics.Update(1'000'000);
    metrics.Update(1'001'000);  // warm presentation history must not mean display is ready
    SharedDisplayTiming timing;
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    metrics.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    metrics.ConsumeDisplayTiming(timing, 3'000'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayStarting);

    timing.Publish(2'000'000, 3'000'000);
    metrics.ConsumeDisplayTiming(timing, 3'000'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayStarting);
    EXPECT_FALSE(metrics.HasDisplayTimingSamples());
    timing.Publish(2'008'000, 3'001'000);
    metrics.ConsumeDisplayTiming(timing, 3'001'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayActive);
    EXPECT_EQ(metrics.GetEffectiveFrameTimeSource(), FrameTimeSource::DisplayChange);
    EXPECT_EQ(metrics.GetSampleCount(), 1u);
    EXPECT_FLOAT_EQ(metrics.GetLastDisplayFrameTimeMs(), 8.0f);
    EXPECT_NEAR(metrics.GetCurrentFPS(), 125.0f, 0.01f);
}

TEST(FrameTimingStateTest, ReasonsDistinguishCompositionStalenessAndCollectionFailure) {
    PerformanceMetrics metrics;
    SharedDisplayTiming timing;
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    metrics.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    timing.Publish(2'000'000, 3'000'000, 0, true, 0, true);
    metrics.ConsumeDisplayTiming(timing, 3'000'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Composed);
    metrics.ConsumeDisplayTiming(timing, 5'000'001);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Stale);
    for (const auto status : {DisplayTimingStatus::Unavailable, DisplayTimingStatus::AccessDenied,
                              DisplayTimingStatus::Failed}) {
        timing.SetStatus(status);
        metrics.ConsumeDisplayTiming(timing, 5'000'002);
        EXPECT_EQ(metrics.GetFrameTimingState(), State::Unavailable);
        EXPECT_EQ(metrics.GetEffectiveFrameTimeSource(), FrameTimeSource::Presentation);
    }
    metrics.SetFrameTimeSource(FrameTimeSource::Presentation);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Presentation);
}

// Presents and draws once per `stepUs`, as a game with an overlay does, until `untilUs`.
void PresentUntil(PerformanceMetrics& metrics, const SharedDisplayTiming& timing, int64_t& nowUs, int64_t untilUs,
                  int64_t stepUs) {
    for (; nowUs < untilUs; nowUs += stepUs) {
        metrics.Update(nowUs);
        metrics.ConsumeDisplayTiming(timing, nowUs);
    }
}

TEST(FrameTimingStateTest, AProducerThatNeverSeesTheGameLeavesPresentTimesInTheGraph) {
    // Revert: a 0.1.7169 session showed "Display starting" and an empty graph from start to end, although the sensor ran
    // and 42.7 fps were counted from the Presents.
    PerformanceMetrics metrics;
    SharedDisplayTiming timing;
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    metrics.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    int64_t now = 1'000'000;
    PresentUntil(metrics, timing, now, 2'900'000, 20'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayStarting) << "a stream may still be starting";
    PresentUntil(metrics, timing, now, 3'200'000, 20'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Unavailable);
    EXPECT_EQ(metrics.GetEffectiveFrameTimeSource(), FrameTimeSource::Presentation);
    float graph[PerformanceMetrics::GRAPH_HISTORY_SIZE] = {};
    metrics.PrepareGraphHistory(now, {}, graph, PerformanceMetrics::GRAPH_HISTORY_SIZE);
    EXPECT_NEAR(graph[PerformanceMetrics::GRAPH_HISTORY_SIZE - 2], 20.0f, 0.1f) << "the graph has the Presents";

    // A new stream that shows nothing either does not take the graph away again.
    timing.Reset(42, 0, DisplayTimingStatus::Active);
    PresentUntil(metrics, timing, now, 3'300'000, 20'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Unavailable);

    // The first interval the display reports is used at once.
    timing.Publish(now - 30'000, now);
    metrics.ConsumeDisplayTiming(timing, now);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::Unavailable) << "one transition is no interval";
    timing.Publish(now - 10'000, now);
    metrics.ConsumeDisplayTiming(timing, now);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayActive);
    EXPECT_EQ(metrics.GetEffectiveFrameTimeSource(), FrameTimeSource::DisplayChange);

    // And a later stream has its own time to start.
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    now += 20'000;
    PresentUntil(metrics, timing, now, now + 1'000'000, 20'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayStarting);
}

TEST(FrameTimingStateTest, AGameThatStandsStillIsNotGivenUp) {
    PerformanceMetrics metrics;
    SharedDisplayTiming timing;
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    metrics.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    // Two draws with a loading pause of ten seconds between them: nothing was on its way to the screen meanwhile.
    metrics.ConsumeDisplayTiming(timing, 1'000'000);
    metrics.ConsumeDisplayTiming(timing, 11'000'000);
    EXPECT_EQ(metrics.GetFrameTimingState(), State::DisplayStarting);
}

TEST(FrameTimingStateTest, NewDisplayGenerationHasAnIdentityIndependentOfItsSampleCount) {
    PerformanceMetrics metrics;
    SharedDisplayTiming timing;
    metrics.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    timing.Publish(2'000'000, 3'000'000);
    timing.Publish(2'007'000, 3'000'000);
    metrics.ConsumeDisplayTiming(timing, 3'000'000);
    const auto first = metrics.GetHistoryIdentity();
    EXPECT_NE(first, 0u);
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    for (int i = 0; i < 100; ++i)
        timing.Publish(4'000'000 + i * 8'000, 5'000'000);
    metrics.ConsumeDisplayTiming(timing, 5'000'000);
    EXPECT_NE(metrics.GetHistoryIdentity(), first);
    EXPECT_EQ(metrics.GetSampleCount(), 99u);
    EXPECT_FLOAT_EQ(metrics.GetLastDisplayFrameTimeMs(), 8.0f);
    metrics.SetFrameTimeSource(FrameTimeSource::Presentation);
    EXPECT_EQ(metrics.GetHistoryIdentity(), 0u);
}
}  // namespace

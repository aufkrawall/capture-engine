#include <gtest/gtest.h>

#include "captureengine/media/recording_progress_watch.h"

namespace {

using Event = RecordingProgressWatch::Event;
constexpr uint64_t kLimit = RecordingProgressWatch::kStalledMs;

}  // namespace

TEST(RecordingProgressWatchTest, ARecordingThatKeepsEncodingIsNeverReported) {
    RecordingProgressWatch watch;
    for (uint64_t second = 0; second < 60; ++second)
        EXPECT_EQ(watch.Observe(second * 1000, true, static_cast<uint32_t>(1 + second * 120)), Event::None);
}

TEST(RecordingProgressWatchTest, AStallIsReportedOnceAndSoIsItsEnd) {
    RecordingProgressWatch watch;
    EXPECT_EQ(watch.Observe(1000, true, 120), Event::None);
    EXPECT_EQ(watch.Observe(1000 + kLimit - 1, true, 120), Event::None);
    EXPECT_EQ(watch.Observe(1000 + kLimit, true, 120), Event::Stalled);
    EXPECT_EQ(watch.StillMs(), kLimit);
    EXPECT_EQ(watch.Observe(1000 + 2 * kLimit, true, 120), Event::None);

    EXPECT_EQ(watch.Observe(1000 + 3 * kLimit, true, 121), Event::Resumed);
    EXPECT_EQ(watch.StillMs(), 3 * kLimit);
    EXPECT_EQ(watch.Observe(2000 + 3 * kLimit, true, 240), Event::None);
    EXPECT_EQ(watch.Observe(2000 + 4 * kLimit, true, 240), Event::Stalled) << "a second stall is one of its own";
}

TEST(RecordingProgressWatchTest, TimeInWhichNoFrameIsDueDoesNotCount) {
    RecordingProgressWatch watch;
    EXPECT_EQ(watch.Observe(0, false, 0), Event::None);
    EXPECT_EQ(watch.Observe(5 * kLimit, false, 0), Event::None);
    EXPECT_EQ(watch.Observe(5 * kLimit + 1000, true, 1), Event::None);
    EXPECT_EQ(watch.Observe(6 * kLimit, true, 1), Event::None);

    // The recording ends during a stall; the next one starts afresh.
    EXPECT_EQ(watch.Observe(7 * kLimit, true, 1), Event::Stalled);
    EXPECT_EQ(watch.Observe(8 * kLimit, false, 1), Event::None);
    EXPECT_EQ(watch.Observe(9 * kLimit, true, 1), Event::None);
    EXPECT_EQ(watch.Observe(10 * kLimit - 1, true, 1), Event::None);
}

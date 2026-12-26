#include <gtest/gtest.h>

#include "captureengine/media/hdr_switch_watch.h"

TEST(HdrSwitchWatchTest, OneSwitchAsksOnceAndAgainWhileNothingHappens) {
    HdrSwitchWatch watch;
    EXPECT_FALSE(watch.Observe(false, false, 1000));
    EXPECT_FALSE(watch.Stale());

    EXPECT_TRUE(watch.Observe(true, false, 1000));
    EXPECT_TRUE(watch.Stale()) << "what comes now has the colours of before";
    EXPECT_FALSE(watch.Observe(true, false, 1000 + HdrSwitchWatch::kAskAgainMs - 1));
    EXPECT_TRUE(watch.Observe(true, false, 1000 + HdrSwitchWatch::kAskAgainMs));
    EXPECT_FALSE(watch.Observe(true, true, 3100)) << "made anew";
    EXPECT_FALSE(watch.Stale());
}

// Two switches within two seconds: the second one used to wait, and until then the recording had the wrong colours.
TEST(HdrSwitchWatchTest, ASwitchRightAfterAnotherIsNotHeldBack) {
    HdrSwitchWatch watch;
    ASSERT_TRUE(watch.Observe(true, false, 1000));
    watch.Reset();
    EXPECT_FALSE(watch.Stale());
    EXPECT_TRUE(watch.Observe(false, true, 1200));
}

TEST(HdrSwitchWatchTest, ADisplayThatSwitchesBackNeedsNothing) {
    HdrSwitchWatch watch;
    ASSERT_TRUE(watch.Observe(true, false, 1000));
    EXPECT_FALSE(watch.Observe(false, false, 1100));
    EXPECT_FALSE(watch.Stale());
    EXPECT_TRUE(watch.Observe(true, false, 1200)) << "a new switch";
}

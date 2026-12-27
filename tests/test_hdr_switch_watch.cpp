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

TEST(HdrSwitchWatchTest, LossOfConfirmationRejectsQueuedFramesUntilReprobe) {
    HdrSwitchWatch watch;
    ASSERT_FALSE(watch.Observe(false, false, 1000));
    watch.Invalidate();
    EXPECT_TRUE(watch.Stale());
    EXPECT_TRUE(watch.Observe(true, false, 1100));
    EXPECT_TRUE(watch.Stale());
    watch.Reset();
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

// Windows described no display when a recording began; it was made an HDR file although the display turned out to be SDR.
TEST(DisplayAnswerWaitTest, FirstFramesWaitUntilTheDisplayIsKnown) {
    DisplayAnswerWait wait;
    EXPECT_FALSE(wait.HoldsBack(false, 1000)) << "a capture that is made anew during a recording does not wait";
    wait.Begin(1000);
    EXPECT_FALSE(wait.Pending());
    EXPECT_TRUE(wait.HoldsBack(false, 1000));
    EXPECT_TRUE(wait.Pending());
    EXPECT_TRUE(wait.HoldsBack(false, 1000 + DisplayAnswerWait::kAtMostMs - 1));
    EXPECT_FALSE(wait.HoldsBack(true, 1500)) << "this one is recorded";
    EXPECT_FALSE(wait.Pending());
    EXPECT_FALSE(wait.EndsWithoutFrame(true, 1500));
    EXPECT_FALSE(wait.HoldsBack(false, 1600)) << "once decided, the recording goes on";
}

TEST(DisplayAnswerWaitTest, AReusedTargetWaitsForItsNewAnswer) {
    DisplayAnswerWait wait;
    wait.Begin(1000);
    EXPECT_FALSE(wait.HoldsBack(true, 1001));
    wait.Begin(2000);
    EXPECT_TRUE(wait.HoldsBack(false, 2001));
    EXPECT_TRUE(wait.EndsWithoutFrame(true, 2010));
    EXPECT_FALSE(wait.HoldsBack(true, 2011));
}

TEST(DisplayAnswerWaitTest, ItDoesNotWaitForever) {
    DisplayAnswerWait wait;
    wait.Begin(1000);
    ASSERT_TRUE(wait.HoldsBack(false, 1000));
    EXPECT_FALSE(wait.HoldsBack(false, 1000 + DisplayAnswerWait::kAtMostMs));
}

// A still desktop is delivered once. That one was held back, and no other would come.
TEST(DisplayAnswerWaitTest, AStillPictureIsAskedForAgain) {
    DisplayAnswerWait wait;
    wait.Begin(1000);
    EXPECT_FALSE(wait.EndsWithoutFrame(true, 1001)) << "nothing was held back";
    ASSERT_TRUE(wait.HoldsBack(false, 1002));
    EXPECT_FALSE(wait.EndsWithoutFrame(false, 1003));
    EXPECT_TRUE(wait.EndsWithoutFrame(true, 1004));
    EXPECT_FALSE(wait.EndsWithoutFrame(true, 1005)) << "once";
    EXPECT_FALSE(wait.HoldsBack(false, 1006));
}

TEST(HdrSwitchWatchTest, HoldsBackFramesOnEveryTransitionSignal) {
    EXPECT_FALSE(ShouldHoldBackWgcFrame(false, false, false));
    EXPECT_TRUE(ShouldHoldBackWgcFrame(true, false, false));
    EXPECT_TRUE(ShouldHoldBackWgcFrame(false, true, false));
    EXPECT_TRUE(ShouldHoldBackWgcFrame(false, false, true));
}

// Frames that arrived while the display was asked about its colours were thrown away. When the picture then stood still,
// the last one never came again and the recording repeated the one before it.
TEST(HdrSwitchWatchTest, FramesWaitForTheDisplaysAnswerAndAllOfThemComeInOrder) {
    struct Frame {
        int id = 0;
        bool displayUnconfirmed = false;
    };
    std::deque<Frame> queue = {{1, false}, {2, true}, {3, true}, {4, false}};
    int asked = 0;
    bool confirmed = false;
    const auto confirms = [&] {
        ++asked;
        return confirmed;
    };
    Frame next;
    ASSERT_TRUE(TakeConfirmedFrame(queue, confirms, next));
    EXPECT_EQ(next.id, 1);
    EXPECT_EQ(asked, 0) << "nothing was in doubt";
    EXPECT_FALSE(TakeConfirmedFrame(queue, confirms, next));
    EXPECT_EQ(queue.size(), 3u) << "kept, and nothing overtakes them";

    confirmed = true;
    for (const int id : {2, 3, 4}) {
        ASSERT_TRUE(TakeConfirmedFrame(queue, confirms, next));
        EXPECT_EQ(next.id, id);
        EXPECT_FALSE(next.displayUnconfirmed);
    }
    EXPECT_EQ(asked, 2) << "one answer covers all that were waiting";
    EXPECT_FALSE(TakeConfirmedFrame(queue, confirms, next));
}

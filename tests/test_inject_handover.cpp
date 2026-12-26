#include <gtest/gtest.h>

#include "captureengine/media/inject_handover.h"

#include <atomic>
#include <thread>

using Take = InjectHandover::Take;

TEST(InjectHandoverTest, WithoutAScreenCaptureEveryFrameIsRecorded) {
    InjectHandover handover;
    handover.Begin(false);
    EXPECT_FALSE(handover.Waits());
    EXPECT_EQ(handover.Offer(true), Take::kRecord);
    EXPECT_TRUE(handover.GameDelivers());
}

TEST(InjectHandoverTest, FramesOfUnknownColoursWaitForTheScreenCapture) {
    InjectHandover handover;
    handover.Begin(true);
    EXPECT_EQ(handover.Offer(true), Take::kHold);
    EXPECT_EQ(handover.Offer(true), Take::kHold);
    EXPECT_TRUE(handover.Holds());
    EXPECT_TRUE(handover.Waits());
    EXPECT_FALSE(handover.GameDelivers());

    EXPECT_TRUE(handover.ClaimForScreen());
    EXPECT_TRUE(handover.ScreenDelivers());
    EXPECT_EQ(handover.Offer(false), Take::kRefuse);
    EXPECT_EQ(handover.Offer(true), Take::kRefuse);
    EXPECT_FALSE(handover.Holds());
}

// The media loop used to see only that frames had been held, and went on with the hand-over.
TEST(InjectHandoverTest, AFrameOfKnownColoursEndsTheWait) {
    InjectHandover handover;
    handover.Begin(true);
    ASSERT_EQ(handover.Offer(true), Take::kHold);
    EXPECT_EQ(handover.Offer(false), Take::kRecord);
    EXPECT_TRUE(handover.GameDelivers());
    EXPECT_FALSE(handover.Holds());
    EXPECT_FALSE(handover.ClaimForScreen());
    EXPECT_EQ(handover.Offer(true), Take::kRecord) << "the file is the game's now";
}

TEST(InjectHandoverTest, FramesAreRecordedOnceTheScreenCaptureCannotFollow) {
    InjectHandover handover;
    handover.Begin(true);
    ASSERT_EQ(handover.Offer(true), Take::kHold);
    handover.StopWaiting();
    EXPECT_FALSE(handover.Waits());
    EXPECT_EQ(handover.Offer(true), Take::kRecord);
    handover.StopWaiting();
    EXPECT_TRUE(handover.GameDelivers()) << "a decision stays";

    handover.Begin(true);
    ASSERT_TRUE(handover.ClaimForScreen());
    handover.StopWaiting();
    EXPECT_TRUE(handover.ScreenDelivers());
    handover.Begin(false);
    EXPECT_EQ(handover.Offer(false), Take::kRecord) << "the next recording";
}

// Both have their first frame at the same moment, each on its thread. Both were recorded, or the game's was thrown away
// after the loop had counted on it.
TEST(InjectHandoverTest, OnlyOneOfTwoFirstFramesDecides) {
    for (int round = 0; round < 2000; ++round) {
        InjectHandover handover;
        handover.Begin(true);
        std::atomic<int> ready{0};
        const auto together = [&ready] {
            ready.fetch_add(1);
            while (ready.load() != 2)
                std::this_thread::yield();
        };
        Take take = Take::kHold;
        std::thread inject([&] {
            together();
            take = handover.Offer(false);
        });
        together();
        const bool screen = handover.ClaimForScreen();
        inject.join();
        ASSERT_NE(screen, take == Take::kRecord);
        ASSERT_EQ(handover.ScreenDelivers(), screen);
        ASSERT_EQ(handover.GameDelivers(), !screen);
    }
}

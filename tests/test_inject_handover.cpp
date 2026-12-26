#include <gtest/gtest.h>

#include "captureengine/media/inject_handover.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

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
    // Both go through the same recordings in the same order, so they meet at many of them.
    constexpr size_t kRecordings = 20000;
    const auto recordings = std::make_unique<InjectHandover[]>(kRecordings);
    for (size_t i = 0; i < kRecordings; ++i)
        recordings[i].Begin(true);
    std::vector<Take> game(kRecordings, Take::kHold);
    std::vector<char> screen(kRecordings, 0);
    std::atomic<bool> started{false};
    std::thread inject([&] {
        started.store(true);
        for (size_t i = 0; i < kRecordings; ++i)
            game[i] = recordings[i].Offer(false);
    });
    while (!started.load())
        std::this_thread::yield();
    for (size_t i = 0; i < kRecordings; ++i)
        screen[i] = recordings[i].ClaimForScreen() ? 1 : 0;
    inject.join();
    for (size_t i = 0; i < kRecordings; ++i) {
        ASSERT_EQ(game[i], screen[i] ? Take::kRefuse : Take::kRecord) << i;
        ASSERT_EQ(recordings[i].ScreenDelivers(), screen[i] != 0) << i;
        ASSERT_EQ(recordings[i].GameDelivers(), screen[i] == 0) << i;
    }
}

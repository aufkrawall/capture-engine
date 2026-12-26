#include <gtest/gtest.h>

#include "captureengine/media/handover_target.h"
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

// The screen capture was prepared for the game of the recording's start. Another one that attached before anything was
// recorded had its frames held back, and the recording was made of the first one's window.
TEST(HandoverTargetTest, AScreenCaptureStandsByForOneWindowOfOneGame) {
    const auto handle = [](uintptr_t value) { return reinterpret_cast<HWND>(value); };
    const auto monitor = [](uintptr_t value) { return reinterpret_cast<HMONITOR>(value); };
    HWND shown = handle(0x10);
    HWND closed = nullptr;
    HMONITOR display = monitor(1);
    const HandoverTarget::Desktop desktop{[&](const SourcePresentation&) { return shown; },
                                          [&](HWND) { return display; }, [&](HWND window) { return window != closed; }};
    SourcePresentation now;
    now.source = {100, 1};
    const HandoverTarget target{now.source, shown, display};
    EXPECT_TRUE(target.IsCurrent(now, desktop));

    shown = nullptr;
    EXPECT_TRUE(target.IsCurrent(now, desktop)) << "nobody names a better one";
    shown = handle(0x20);
    EXPECT_FALSE(target.IsCurrent(now, desktop)) << "the splash screen has gone, the game's window is there";
    shown = nullptr;
    closed = handle(0x10);
    EXPECT_FALSE(target.IsCurrent(now, desktop));
    closed = nullptr;
    shown = handle(0x10);
    display = monitor(2);
    EXPECT_FALSE(target.IsCurrent(now, desktop)) << "moved to another display";
    display = monitor(1);

    now.source = {200, 2};
    EXPECT_FALSE(target.IsCurrent(now, desktop)) << "another game";
    now.source = {100, 3};
    EXPECT_FALSE(target.IsCurrent(now, desktop)) << "a later process with the same id";

    // A recording can start before anything is hooked, of the window in front.
    const HandoverTarget unhooked{{}, handle(0x10), monitor(1)};
    now.source = {};
    shown = nullptr;
    EXPECT_TRUE(unhooked.IsCurrent(now, desktop));
    now.source = {100, 1};
    EXPECT_FALSE(unhooked.IsCurrent(now, desktop));
}

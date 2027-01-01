#include "test_fps_limiter_shared.h"

#include "hook/pacing/application_present_pacing.h"

// The D3D9/D3D8 Present hooks' way into the limiter. BioShock -dx9 with a 140
// cap and 144 Hz V-Sync presented 144.0 fps (session 20270101_013320): a frame
// that blocks in Present is followed by one whose Present returns at once,
// 1.3-2.0 ms after the limiter's last release, and the 2 ms duplicate window
// let 4-8 of every 120 such frames through unpaced.
namespace {

using ce::application_present_pacing::PresentPacing;
using ce::application_present_pacing::ResolveSite;
using ce::fps_limiter_policy::PresentSite;

class ApplicationPresentPacingTest : public FpsLimiterTest {
protected:
    static constexpr int kCap = 140;

    void SetUp() override {
        FpsLimiterTest::SetUp();
        UseVirtualClock();
        mockShm->runtimeState.isRecording = false;
        mockShm->runtimeState.captureRequested = false;
        mockShm->fpsLimiter.SetGeneralEnabled(true);
        mockShm->fpsLimiter.SetGeneralFps(kCap);
        mockShm->fpsLimiter.SetGeneralLimiterMode(static_cast<uint32_t>(LimiterMode::kBasic));
    }

    // One Present: `presentUs` inside the real Present, then the limiter.
    bool PresentOnce(int64_t presentUs, bool runtimePresentsElsewhere = false, bool presentationSucceeded = true) {
        PresentPacing pacing;
        pacing.Begin();
        clock.Advance(TicksFromUs(presentUs));
        return pacing.Pace(limiter, runtimePresentsElsewhere, presentationSucceeded);
    }
};

}  // namespace

TEST_F(ApplicationPresentPacingTest, AFrameArrivingRightAfterTheLastReleaseWaitsForItsSlot) {
    EXPECT_TRUE(PresentOnce(200));
    const int64_t expectedWait = FirstIntervalTicks(kCap) - TicksFromUs(1600);
    clock.Advance(TicksFromUs(1400));
    const int64_t ticks = VirtualTicksOf([&] { EXPECT_TRUE(PresentOnce(200)); });
    EXPECT_NEAR(ticks - TicksFromUs(200), expectedWait, 2);
    EXPECT_GT(limiter.GetLastWaitUs(), 0);
}

TEST_F(ApplicationPresentPacingTest, VSyncedPresentsNeverExceedTheCap) {
    // The captured pattern: most Presents return at once, some block for most of a refresh.
    const int64_t presentUs[] = {200, 200, 200, 5500, 5400, 4900, 3300, 1100, 200, 200};
    PresentOnce(200);
    const int64_t start = clock.Now();
    constexpr int kFrames = 1400;
    for (int i = 0; i < kFrames; ++i) {
        clock.Advance(TicksFromUs(1400));
        PresentOnce(presentUs[i % 10]);
    }
    const double fps = static_cast<double>(kFrames) * static_cast<double>(freq.QuadPart) /
                       static_cast<double>(clock.Now() - start);
    EXPECT_LE(fps, kCap + 0.2);
    EXPECT_GE(fps, kCap - 0.5) << "the cap must be reached, not undershot";
}

TEST_F(ApplicationPresentPacingTest, AFailedAttemptThenImmediateSuccessConsumesOnlyOneCadenceSlot) {
    PresentPacing failed;
    failed.Begin();
    const int64_t ticks = VirtualTicksOf([&] {
        EXPECT_FALSE(failed.Pace(limiter, false, false));
        PresentPacing success;
        success.Begin();
        EXPECT_TRUE(success.Pace(limiter, false, true));
    });

    // The failed DONOTWAIT submission does not take the first slot; its retry takes that slot,
    // not the first slot plus another full interval.
    EXPECT_EQ(ticks, FirstSlotTicks(kCap));
}

TEST_F(ApplicationPresentPacingTest, AFrameANestedPresentPacedIsNotPacedAgain) {
    PresentOnce(200);
    PresentPacing outer;  // a D3D8 wrapper's Present
    outer.Begin();
    clock.Advance(TicksFromUs(1400));
    EXPECT_TRUE(PresentOnce(200));         // the D3D9 Present it issues
    clock.Advance(TicksFromUs(5000));      // still blocking, far outside any time window
    EXPECT_EQ(VirtualTicksOf([&] { EXPECT_FALSE(outer.Pace(limiter, false, true)); }), 0);

    // The next frame's pacing starts clean.
    EXPECT_TRUE(PresentOnce(200));
}

TEST_F(ApplicationPresentPacingTest, ARuntimePresentingThroughAnotherApiKeepsTheDuplicateWindow) {
    EXPECT_EQ(ResolveSite(true), PresentSite::kDuplicateProne);
    EXPECT_EQ(ResolveSite(false), PresentSite::kUniqueApplicationPresent);
    PresentOnce(200, true);
    clock.Advance(TicksFromUs(800));
    EXPECT_EQ(VirtualTicksOf([&] { PresentOnce(200, true); }), TicksFromUs(200));
}

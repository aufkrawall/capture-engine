#include <gtest/gtest.h>

#include "captureengine/media/captured_hdr_game.h"

namespace {

constexpr uint64_t kHold = CapturedHdrGame::kLeftHdrAfterMs;

}  // namespace

TEST(CapturedHdrGameTest, AnHdrGameCountsOnlyWhileItFillsThePicture) {
    CapturedHdrGame game;
    EXPECT_FALSE(game.Observe({}, 0));
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = false}, 100));
    EXPECT_FALSE(game.Active());

    EXPECT_TRUE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true}, 200));
    EXPECT_TRUE(game.Active());
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true}, 300)) << "nothing changed";

    EXPECT_TRUE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = false}, 400)) << "minimized: the desktop at once";
    EXPECT_FALSE(game.Active());
}

TEST(CapturedHdrGameTest, AnSdrGameIsTheDesktop) {
    CapturedHdrGame game;
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true}, 0));
    EXPECT_FALSE(game.Active());
}

TEST(CapturedHdrGameTest, SdrFramesOfAModeSwitchDoNotMakeTheRecordingFlicker) {
    CapturedHdrGame game;
    ASSERT_TRUE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true}, 1000));
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true}, 1100));
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true}, 1000 + kHold - 1));
    EXPECT_TRUE(game.Active());
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true}, 1000 + kHold)) << "HDR again in time";

    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true}, 1000 + 2 * kHold - 1));
    EXPECT_TRUE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true}, 1000 + 2 * kHold))
        << "HDR was switched off in the game";
    EXPECT_FALSE(game.Active());
}

TEST(CapturedHdrGameTest, AnotherGameDoesNotInheritTheAnswer) {
    CapturedHdrGame game;
    ASSERT_TRUE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true}, 0));
    EXPECT_FALSE(game.Observe({.pid = 8, .hdr = true, .fillsCapture = true}, 100));
    EXPECT_TRUE(game.Active());
    EXPECT_TRUE(game.Observe({.pid = 9, .hdr = false, .fillsCapture = true}, 200)) << "an SDR game took its place";
    EXPECT_FALSE(game.Active());
}

TEST(CapturedHdrGameTest, NoProcessOrMonitorFillsNothing) {
    EXPECT_FALSE(ProcessFillsMonitor(0, MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY)));
    EXPECT_FALSE(ProcessFillsMonitor(GetCurrentProcessId(), nullptr));
}

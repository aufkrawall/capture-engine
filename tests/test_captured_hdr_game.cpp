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

// An SDR program over the HDR game is what the recording shows, also when its window is layered but opaque.
TEST(CapturedHdrGameTest, OnlyALayeredWindowThatLetsSomethingThroughIsSeeThrough) {
    // Never shown: only the styles and attributes count here.
    const auto window = [](DWORD style) {
        return CreateWindowExW(style, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr),
                               nullptr);
    };
    const HWND plain = window(0);
    const HWND layered = window(WS_EX_LAYERED);
    const HWND clickThrough = window(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    ASSERT_TRUE(plain && layered && clickThrough);
    EXPECT_FALSE(IsSeeThroughWindow(plain));
    EXPECT_TRUE(IsSeeThroughWindow(layered)) << "without attributes each pixel has its own alpha";
    ASSERT_TRUE(SetLayeredWindowAttributes(layered, 0, 255, LWA_ALPHA));
    EXPECT_FALSE(IsSeeThroughWindow(layered)) << "opaque";
    ASSERT_TRUE(SetLayeredWindowAttributes(layered, 0, 200, LWA_ALPHA));
    EXPECT_TRUE(IsSeeThroughWindow(layered));
    ASSERT_TRUE(SetLayeredWindowAttributes(layered, RGB(255, 0, 255), 255, LWA_COLORKEY));
    EXPECT_TRUE(IsSeeThroughWindow(layered));
    ASSERT_TRUE(SetLayeredWindowAttributes(clickThrough, 0, 255, LWA_ALPHA));
    EXPECT_TRUE(IsSeeThroughWindow(clickThrough)) << "an overlay that passes clicks on";
    for (const HWND created : {plain, layered, clickThrough})
        DestroyWindow(created);
}

#include <gtest/gtest.h>

#include "captureengine/media/captured_hdr_game.h"
#include "captureengine/media/recorded_frame_color.h"
#include "captureengine/media/source_display.h"

namespace {

constexpr uint64_t kHold = CapturedHdrGame::kLeftHdrAfterMs;

using ce::display_color::Mode;

// The display the game is on, as Windows would describe it.
struct Display {
    bool hdr = false;
    bool silent = false;  // Windows describes nothing right now
    bool changed = true;  // tracks whether an explicit askAgain or monitor switch invalidated the cached mode
    bool cachedHdr = false;
    int looks = 0;
    int askAgains = 0;

    // Each window is on a display of its own; `hdr` is what the one asked about shows.
    SourceDisplay::Desktop Desktop() {
        return {[](const SourcePresentation& source) {
                    return reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(source.window));
                },
                [this](HMONITOR, uint64_t) {
                    ++looks;
                    if (changed) {
                        cachedHdr = hdr;
                        changed = false;
                    }
                    return silent ? Mode::kUnknown : cachedHdr ? Mode::kHdr : Mode::kSdr;
                },
                [this]() {
                    ++askAgains;
                    changed = true;
                }};
    }
};

SourcePresentation Game(uint32_t pid, PresentedColor color, uint32_t window = 0) {
    return {SourceClaim{pid, 1}, pid, color, window != 0 ? window : pid};
}

}  // namespace

// A recording can start before the game has presented anything. The loop then looks again only a tenth of a second
// later, and a frame that came first was taken for SDR, which decided about the whole file.
TEST(SourceDisplayTest, AFrameThatComesBeforeTheNextLookGetsTheTruth) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    source.Watch(Game(7, PresentedColor::NotReported), 1000, true);
    EXPECT_TRUE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb), 1005));
}

TEST(SourceDisplayTest, AnotherGameDoesNotInheritTheAnswer) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb), 1000, true);
    display.hdr = false;
    display.changed = true;
    EXPECT_TRUE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb), 1005));
    EXPECT_FALSE(source.IsHdr(Game(8, PresentedColor::UndeclaredScRgb), 1005));
}

TEST(SourceDisplayTest, SameMonitorRelaunchAndPeriodicRefreshCatchSilentDisplayChanges) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    const SourcePresentation first = Game(7, PresentedColor::UndeclaredScRgb, 1);
    const SourcePresentation second = Game(8, PresentedColor::UndeclaredScRgb, 1);
    source.Watch(first, 1000, true);
    ASSERT_TRUE(source.IsHdr(first, 1005));
    EXPECT_EQ(display.askAgains, 1);

    // DXGI fails to signal IsCurrent()==false across a desktop HDR switch on the same monitor.
    display.hdr = false;
    source.Watch(second, 1100, false);
    EXPECT_TRUE(source.IsHdr(second, 1105));

    // A consequential boundary (recording start / attach) forces a fresh display listing immediately.
    source.Watch(second, 1200, true);
    EXPECT_FALSE(source.IsHdr(second, 1205));
    EXPECT_EQ(display.askAgains, 2);

    // During ongoing capture, a bounded periodic refresh still catches a silent switch after 2 s.
    display.hdr = true;
    source.Watch(second, 3199, false);
    EXPECT_FALSE(source.IsHdr(second, 3199));
    source.Watch(second, 3200, false);
    EXPECT_TRUE(source.IsHdr(second, 3200));
    EXPECT_EQ(display.askAgains, 3);
}

// The answer used to be kept for the process: a game that moved to the other display went on being judged by the first
// one until the loop looked again, and one with two windows by either.
TEST(SourceDisplayTest, AnotherDisplayIsAskedAboutAtOnce) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb, 1), 1000, true);
    display.hdr = false;
    display.changed = true;
    EXPECT_FALSE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb, 2), 1001));
    display.hdr = true;
    display.changed = true;
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb, 1), 1002, false);
    EXPECT_TRUE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb, 1), 1002));

    display.silent = true;
    EXPECT_TRUE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb, 3), 1003)) << "nothing is known of that one";
}

// The last frames a game presents before its window goes to the SDR monitor are looked at when the window is there.
TEST(SourceDisplayTest, AFrameIsJudgedByTheDisplayItWasPresentedOn) {
    const auto monitor = [](uintptr_t number) { return reinterpret_cast<HMONITOR>(number); };
    uintptr_t gone = 0;
    SourceDisplay source(SourceDisplay::Desktop{
        [&](const SourcePresentation& shown) { return monitor(shown.window); },
        [&](HMONITOR asked, uint64_t) {
            return asked == monitor(gone) ? Mode::kUnknown : asked == monitor(1) ? Mode::kHdr : Mode::kSdr;
        },
        {}});
    const SourcePresentation moved = Game(7, PresentedColor::UndeclaredScRgb, 2);
    source.Watch(moved, 1000, true);
    EXPECT_TRUE(source.IsHdr(moved, 1001, monitor(1)));
    EXPECT_FALSE(source.IsHdr(moved, 1001, monitor(2)));
    EXPECT_FALSE(source.IsHdr(moved, 1001)) << "the frame before changed nothing for the others";
    const SourcePresentation back = Game(7, PresentedColor::UndeclaredScRgb, 1);
    source.Watch(back, 1002, true);
    EXPECT_FALSE(source.IsHdr(back, 1003, monitor(2)));
    gone = 2;
    EXPECT_TRUE(source.IsHdr(back, 1004, monitor(2))) << "nobody knows that display any more: the one it is on now";
}

TEST(SourceDisplayTest, AnAnswerEndsWithTheReportItWasMadeFor) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb), 1000, false);
    source.Watch(Game(7, PresentedColor::Hdr), 1100, false);
    display.hdr = false;  // the window went to another display meanwhile
    display.changed = true;
    EXPECT_FALSE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb), 1105));
}

TEST(SourceDisplayTest, FramesReuseTheAnswerTheLoopKeepsFresh) {
    Display display{.hdr = true};
    SourceDisplay source(display.Desktop());
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb), 1000, false);
    for (uint64_t ms = 1000; ms < 1100; ms += 4) {
        source.Watch(Game(7, PresentedColor::UndeclaredScRgb), ms, false);
        EXPECT_TRUE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb), ms));
    }
    EXPECT_EQ(display.looks, 1);

    display.hdr = false;
    display.changed = true;
    source.Watch(Game(7, PresentedColor::UndeclaredScRgb), 1100, false);
    EXPECT_FALSE(source.IsHdr(Game(7, PresentedColor::UndeclaredScRgb), 1100));
    EXPECT_EQ(display.looks, 2);

    source.Watch(Game(7, PresentedColor::Sdr), 1200, false);
    source.Watch(Game(7, PresentedColor::Hdr), 1300, false);
    EXPECT_EQ(display.looks, 2) << "a game that says what it presents needs no display";
}

// During a mode switch Windows describes no display. That used to be remembered as SDR, and with a recording that began
// then the whole file was.
TEST(SourceDisplayTest, NoAnswerIsNotTakenForSdr) {
    Display display{.hdr = false, .silent = true};
    SourceDisplay source(display.Desktop());
    const SourcePresentation game = Game(7, PresentedColor::UndeclaredScRgb);
    source.Watch(game, 1000, true);
    EXPECT_TRUE(source.IsHdr(game, 1005)) << "nothing is known yet: highlights cut off cannot be brought back";
    display.silent = false;
    EXPECT_FALSE(source.IsHdr(game, 1010)) << "the next frame asks again";

    display.silent = true;
    source.Watch(game, 1200, true);
    EXPECT_FALSE(source.IsHdr(game, 1205)) << "what was known last holds";
    EXPECT_TRUE(source.IsHdr(Game(8, PresentedColor::UndeclaredScRgb), 1206)) << "but not for another display";
}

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

TEST(CapturedHdrGameTest, HdrHysteresisDoesNotCrossWindowsOfTheSameProcess) {
    CapturedHdrGame game;
    ASSERT_TRUE(game.Observe({.pid = 7, .hdr = true, .fillsCapture = true, .window = 0x1001}, 1000));
    EXPECT_TRUE(game.Active());
    // Brief SDR frame on the same window stays HDR for hysteresis.
    EXPECT_FALSE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true, .window = 0x1001}, 1100));
    EXPECT_TRUE(game.Active());
    // Switching to another fullscreen SDR window owned by the same PID drops HDR immediately.
    EXPECT_TRUE(game.Observe({.pid = 7, .hdr = false, .fillsCapture = true, .window = 0x2002}, 1200));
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
    EXPECT_EQ(FindProcessFillingMonitor(nullptr), 0u);
    const FilledMonitorWindow empty = FindWindowFillingMonitor(nullptr);
    EXPECT_EQ(empty.ownerPid, 0u);
    EXPECT_EQ(empty.window, nullptr);
}

TEST(CapturedHdrGameTest, SameProcessWindowCalibrationDoesNotLeakHdrToAnotherWindow) {
    const PresentedSwapchain hdrWindow{PresentedColor::Hdr, 0x1001, 3840ull * 2160};
    const PresentedSwapchain sdrWindow{PresentedColor::Sdr, 0x2002, 1920ull * 1080};
    const PresentedSwapchain windowlessHdr{PresentedColor::UndeclaredScRgb, 0, 3840ull * 2160};
    const PresentedSwapchain windowlessSmall{PresentedColor::Sdr, 0, 400ull * 300};

    // Process owns HDR game window W1 and SDR config window W2: W2 must never inherit W1's HDR report.
    EXPECT_EQ(SettleTargetWindowColor(hdrWindow, sdrWindow, false, true), PresentedColor::Sdr);
    EXPECT_EQ(SettleTargetWindowColor(hdrWindow, sdrWindow, true, false), PresentedColor::Hdr);
    EXPECT_EQ(SettleTargetWindowColor(hdrWindow, {}, false, false), PresentedColor::NotReported);
    // Windowless report pairs only when no observer pins a different window (or sizes match the matched window).
    EXPECT_EQ(SettleTargetWindowColor(windowlessHdr, {}, false, false), PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(SettleTargetWindowColor(windowlessHdr, hdrWindow, false, true), PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(SettleTargetWindowColor(windowlessSmall, hdrWindow, false, true), PresentedColor::Hdr);
    // So small that its size was rounded to "unknown", which matched every window; and one of unknown size.
    for (const uint64_t pixels : {32ull * 32, 0ull}) {
        SCOPED_TRACE(pixels);
        const PresentedSwapchain tiny{PresentedColor::UndeclaredScRgb, 0, pixels};
        const PresentedSwapchain windowlessPicture{PresentedColor::Hdr, 0, 3840ull * 2160};
        EXPECT_EQ(SettleTargetWindowColor(tiny, hdrWindow, false, true), PresentedColor::Hdr);
        EXPECT_EQ(SettleTargetWindowColor(tiny, windowlessPicture, false, false), PresentedColor::Hdr);
    }

    const HWND w1 = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
    const HWND w2 = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 80, 0, 64, 64, nullptr, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(w1 && w2);
    const auto shm = std::make_unique<SharedMemoryLayout>();
    constexpr uint32_t kGame = 700;
    ASSERT_TRUE(shm->PresentedColors().Report(kGame, {PresentedColor::Hdr, HandleToULong(w1), 3840ull * 2160},
                                              PresentedColorObserver::kDxgi));
    EXPECT_EQ(ReadTargetWindowPresentation(*shm, kGame, w1).color, PresentedColor::Hdr);
    EXPECT_EQ(ReadTargetWindowPresentation(*shm, kGame, w2).color, PresentedColor::NotReported);
    DestroyWindow(w1);
    DestroyWindow(w2);
}

// A translation layer can present into a child of the window the game gave to DXGI. Judged as two pictures of one size,
// Vulkan's answer hid that the game had declared nothing, and its picture counted as HDR on an SDR display as well.
TEST(CapturedHdrGameTest, AChildWindowOfTheCapturedOneShowsTheSamePicture) {
    constexpr uint64_t kPixels = 3840ull * 2160;
    constexpr uint64_t kSmall = 640ull * 360;
    constexpr uint32_t kGame = 701;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND game = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, instance, nullptr);
    const HWND other = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 80, 0, 64, 64, nullptr, nullptr, instance, nullptr);
    ASSERT_TRUE(game && other);
    const HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 64, 64, game, nullptr, instance, nullptr);
    ASSERT_TRUE(child);
    const auto colorOf = [&](PresentedColor dxgi, uint64_t dxgiPixels, HWND vulkanWindow, PresentedColor vulkan,
                             uint64_t vulkanPixels, HWND captured) {
        const auto shm = std::make_unique<SharedMemoryLayout>();
        auto& reports = shm->PresentedColors();
        EXPECT_TRUE(reports.Report(kGame, {dxgi, HandleToULong(game), dxgiPixels}, PresentedColorObserver::kDxgi));
        EXPECT_TRUE(reports.Report(kGame, {vulkan, HandleToULong(vulkanWindow), vulkanPixels},
                                   PresentedColorObserver::kVulkan));
        return ReadTargetWindowPresentation(*shm, kGame, captured).color;
    };
    using enum PresentedColor;
    for (const HWND captured : {game, child}) {
        EXPECT_EQ(colorOf(UndeclaredScRgb, kPixels, child, Hdr, kPixels, captured), UndeclaredScRgb);
        EXPECT_EQ(colorOf(UndeclaredScRgb, 0, child, Hdr, kPixels, captured), UndeclaredScRgb) << "size not known";
        EXPECT_EQ(colorOf(Hdr, kPixels, child, Sdr, kSmall, captured), Hdr) << "a video in the game's window";
        EXPECT_EQ(colorOf(Sdr, kSmall, child, Hdr, kPixels, captured), Hdr);
        // The same window for both: they were joined whatever their sizes.
        EXPECT_EQ(colorOf(Hdr, kPixels, game, Sdr, kSmall, captured), Hdr);
        EXPECT_EQ(colorOf(Sdr, kSmall, game, Hdr, kPixels, captured), Hdr);
        EXPECT_EQ(colorOf(Sdr, kPixels, game, Hdr, kSmall, captured), Sdr);
        EXPECT_EQ(colorOf(UndeclaredScRgb, kPixels, game, Hdr, kPixels, captured), UndeclaredScRgb);
        EXPECT_EQ(colorOf(UndeclaredScRgb, 0, game, Hdr, kPixels, captured), UndeclaredScRgb) << "size not known";
        // A back buffer the translation scales to the window is one picture, whichever window the surface is in.
        for (const HWND surface : {game, child})
            EXPECT_EQ(colorOf(UndeclaredScRgb, kSmall, surface, Hdr, kPixels, captured), UndeclaredScRgb);
    }
    EXPECT_EQ(colorOf(UndeclaredScRgb, kPixels, other, Hdr, kPixels, game), UndeclaredScRgb);
    EXPECT_EQ(colorOf(Sdr, kPixels, other, Hdr, kPixels, game), Sdr) << "another window of the game";
    EXPECT_EQ(colorOf(Sdr, kPixels, other, Hdr, kPixels, other), Hdr);
    DestroyWindow(game);  // with its child
    DestroyWindow(other);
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

// An HDR10 game that made a new swapchain, whose colour space was set unseen, was recorded as SDR from there on.
TEST(RecordedFrameColorTest, UnknownColoursAreThoseOfTheFramesBefore) {
    constexpr SourceClaim kGame{7, 1};
    RecordedFrameColor color;
    EXPECT_FALSE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true).hdr) << "nothing is known";
    EXPECT_TRUE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_HDR, false).hdr);
    for (int frame = 0; frame < 3; ++frame) {
        const auto verdict = color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true);
        EXPECT_TRUE(verdict.hdr);
        EXPECT_TRUE(verdict.unknown);
    }
    EXPECT_FALSE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, false).hdr) << "an SDR display";
    EXPECT_FALSE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true).hdr) << "SDR before";

    ASSERT_TRUE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB, true).hdr);
    EXPECT_TRUE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true).hdr);
    EXPECT_FALSE(color.Judge({8, 2}, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true).hdr) << "another game";
    EXPECT_FALSE(color.Judge(kGame, SHARED_FRAME_CAPTURE_NONE, true).hdr);
    EXPECT_FALSE(color.Judge(kGame, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED, true).hdr) << "it had left HDR";
}

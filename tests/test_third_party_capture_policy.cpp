// Third-party injected overlay capture exclusion: the per-frame policy
// (common/overlay/third_party_capture_policy.h) and the caller classifier
// (hook/overlay/overlay_compat_detail/capture_exclusion_classifier.h).
//
// Both settings ship on, so the default path must ask for no pre-overlay work at all and the present
// site must still capture when no third-party overlay drew - a frame or a screenshot is never dropped
// for a setting the user did not change. When exclusion is requested, the first third-party draw in a
// frame takes one clean copy and every later draw in that frame is deduplicated.

#include <gtest/gtest.h>

#include <string>

#include "common/overlay/third_party_capture_policy.h"
#include "hook/overlay/overlay_compat_detail/capture_exclusion_classifier.h"

namespace {

using namespace ce::third_party_capture;
using namespace ce::overlay_compat;

// EvaluateDemand(isRecording, injectVideoCaptureRequested, captureIncludeThirdPartyOverlays,
//                screenshotRequested, screenshotIncludeThirdPartyOverlays)
constexpr CaptureExclusionDemand DemandingBoth(bool isRecording, bool injectVideoCaptureRequested,
                                               bool screenshotRequested) {
    return EvaluateDemand(isRecording, injectVideoCaptureRequested, false, screenshotRequested, false);
}

// Failure labels for the wide cases; the literals below are ASCII, so narrowing is lossless.
std::string Narrow(const wchar_t* path) {
    std::string narrow;
    for (const wchar_t* cursor = path; cursor && *cursor; ++cursor) {
        narrow.push_back(static_cast<char>(*cursor));
    }
    return narrow;
}

class ThirdPartyCaptureClassifierTest : public ::testing::Test {
protected:
    // The identified-module hash table outlives an individual test; a clean bank is what makes the
    // "not an overlay" cases below deterministic in a binary that publishes paths elsewhere.
    void SetUp() override { ResetIdentifiedThirdPartyOverlayModulePaths(); }
};

TEST(ThirdPartyCaptureDemandTest, IncludesThirdPartyOverlaysByDefaultWithNoPreOverlayWork) {
    // Nothing recording, nothing requested: no setting can ask for a copy.
    EXPECT_FALSE(EvaluateDemand(false, false, true, false, true).AnyNeeded());
    // Recording and a pending screenshot, both settings left on: still the status quo.
    const CaptureExclusionDemand none = EvaluateDemand(true, true, true, true, true);
    EXPECT_FALSE(none.videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(none.screenshotNeedsPreThirdPartyCapture);
    EXPECT_FALSE(none.AnyNeeded());
}

TEST(ThirdPartyCaptureDemandTest, VideoExclusionNeedsARecordingThatRequestsTheInjectedCopy) {
    EXPECT_TRUE(DemandingBoth(true, true, false).videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(DemandingBoth(false, true, false).videoNeedsPreThirdPartyCapture) << "not recording";
    EXPECT_FALSE(DemandingBoth(true, false, false).videoNeedsPreThirdPartyCapture) << "no injected copy";
    EXPECT_FALSE(DemandingBoth(false, false, false).videoNeedsPreThirdPartyCapture);

    // The video switch alone never asks for a screenshot copy, and vice versa.
    const CaptureExclusionDemand videoOnly = EvaluateDemand(true, true, false, false, true);
    EXPECT_TRUE(videoOnly.AnyNeeded());
    EXPECT_FALSE(videoOnly.screenshotNeedsPreThirdPartyCapture);
    EXPECT_FALSE(EvaluateDemand(false, false, true, false, false).AnyNeeded());
}

TEST(ThirdPartyCaptureDemandTest, ScreenshotExclusionFollowsTheRequestOnly) {
    const CaptureExclusionDemand shotOnly = EvaluateDemand(false, false, true, true, false);
    EXPECT_FALSE(shotOnly.videoNeedsPreThirdPartyCapture) << "a screenshot is not a recording";
    EXPECT_TRUE(shotOnly.screenshotNeedsPreThirdPartyCapture);
    EXPECT_TRUE(shotOnly.AnyNeeded());

    const CaptureExclusionDemand both = DemandingBoth(true, true, true);
    EXPECT_TRUE(both.videoNeedsPreThirdPartyCapture);
    EXPECT_TRUE(both.screenshotNeedsPreThirdPartyCapture);
}

TEST(ThirdPartyCaptureTriggerTest, IgnoresTheGameCeItsOwnOverlayWorkAndShutdown) {
    const CaptureExclusionDemand demand = DemandingBoth(true, true, true);
    FrameCaptureState frame;

    // The game's own draw is the content of the frame, not an overlay on top of it.
    const PreOverlayTriggerPlan game = PlanPreOverlayTrigger(demand, frame, 11, false, false, false);
    EXPECT_FALSE(game.AnyWork());
    EXPECT_FALSE(game.triggerPostProcessBeforeCapture);

    // CE's own overlay work runs after its copy; copying inside it would record a half-drawn overlay.
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, frame, 11, true, true, false).AnyWork());
    // Shutdown forwards work already recorded, so there is nothing left to capture before it.
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, frame, 11, true, false, true).AnyWork());

    // Both settings on: a third-party draw is ordinary frame content even for the right caller.
    const CaptureExclusionDemand none = EvaluateDemand(true, true, true, true, true);
    EXPECT_FALSE(PlanPreOverlayTrigger(none, frame, 11, true, false, false).AnyWork());
}

TEST(ThirdPartyCaptureTriggerTest, FirstThirdPartyDrawTakesTheVideoCopyOnceBeforeForwardingIt) {
    const CaptureExclusionDemand demand = EvaluateDemand(true, true, false, false, true);
    FrameCaptureState frame;

    const PreOverlayTriggerPlan first = PlanPreOverlayTrigger(demand, frame, 0, true, false, false);
    EXPECT_TRUE(first.triggerVideoCapture);
    EXPECT_FALSE(first.triggerScreenshot) << "no screenshot was requested";
    EXPECT_TRUE(first.triggerPostProcessBeforeCapture) << "post-process belongs ahead of the copy";
    EXPECT_TRUE(first.AnyWork());

    NotePreThirdPartyVideoCaptured(frame);
    // Another tracked overlay draws in the same frame: no duplicate copy and no second post-process.
    const PreOverlayTriggerPlan second = PlanPreOverlayTrigger(demand, frame, 0, true, false, false);
    EXPECT_FALSE(second.AnyWork());
    EXPECT_FALSE(second.triggerPostProcessBeforeCapture);
}

TEST(ThirdPartyCaptureTriggerTest, ASecondThirdPartyDrawInTheFrameIsDeduplicated) {
    const CaptureExclusionDemand demand = DemandingBoth(true, true, true);
    FrameCaptureState frame;

    const PreOverlayTriggerPlan first = PlanPreOverlayTrigger(demand, frame, 4, true, false, false);
    EXPECT_TRUE(first.triggerVideoCapture);
    EXPECT_TRUE(first.triggerScreenshot);
    EXPECT_TRUE(first.triggerPostProcessBeforeCapture);

    NoteThirdPartyOverlayObserved(frame);
    EXPECT_TRUE(frame.thirdPartyOverlayObserved);
    // A later draw - even carrying a new screenshot request - must not copy the same frame twice.
    const PreOverlayTriggerPlan again = PlanPreOverlayTrigger(demand, frame, 9, true, false, false);
    EXPECT_FALSE(again.AnyWork());
    EXPECT_FALSE(again.triggerPostProcessBeforeCapture);
}

TEST(ThirdPartyCaptureTriggerTest, TheScreenshotCopyNeedsAPendingRequestAndHappensOnce) {
    const CaptureExclusionDemand demand = EvaluateDemand(false, false, true, true, false);
    FrameCaptureState frame;

    EXPECT_FALSE(PlanPreOverlayTrigger(demand, frame, 0, true, false, false).AnyWork()) << "no pending request";

    const PreOverlayTriggerPlan shot = PlanPreOverlayTrigger(demand, frame, 7, true, false, false);
    EXPECT_TRUE(shot.triggerScreenshot);
    EXPECT_FALSE(shot.triggerVideoCapture) << "not recording";
    EXPECT_TRUE(shot.triggerPostProcessBeforeCapture);

    NotePreThirdPartyScreenshotCaptured(frame, 7);
    EXPECT_TRUE(frame.preThirdPartyScreenshotCaptured);
    EXPECT_EQ(frame.preThirdPartyScreenshotRequestId, 7u);
    // One screenshot copy per frame; a later request waits for the present site instead.
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, frame, 8, true, false, false).AnyWork());
}

TEST(ThirdPartyCaptureTriggerTest, PostProcessRunsAtMostOncePerFrame) {
    const CaptureExclusionDemand demand = EvaluateDemand(true, true, false, false, true);
    FrameCaptureState frame;
    NotePreThirdPartyPostProcessApplied(frame);

    const PreOverlayTriggerPlan plan = PlanPreOverlayTrigger(demand, frame, 0, true, false, false);
    EXPECT_TRUE(plan.triggerVideoCapture) << "the copy itself still has to happen";
    EXPECT_FALSE(plan.triggerPostProcessBeforeCapture) << "already applied earlier in this frame";
}

TEST(ThirdPartyCapturePresentSiteTest, FallsBackToTheNormalCaptureWhenNoOverlayDrew) {
    const FrameCaptureState frame;

    const PresentSitePlan plan = PlanPresentSite(true, true, 21, frame);
    EXPECT_TRUE(plan.runNormalVideoCapture) << "no pre-overlay copy ran, so the frame is not dropped";
    EXPECT_TRUE(plan.runNormalScreenshot);
    EXPECT_TRUE(plan.runNormalPostProcess);

    // Presenting and shooting nothing still asks for no video or screenshot work.
    const PresentSitePlan idle = PlanPresentSite(false, false, 0, frame);
    EXPECT_FALSE(idle.runNormalVideoCapture);
    EXPECT_FALSE(idle.runNormalScreenshot);
    EXPECT_TRUE(idle.runNormalPostProcess);
}

TEST(ThirdPartyCapturePresentSiteTest, SkipsTheCopiesThePreOverlayTriggerAlreadyTook) {
    FrameCaptureState frame;
    NotePreThirdPartyVideoCaptured(frame);

    PresentSitePlan plan = PlanPresentSite(true, false, 0, frame);
    EXPECT_FALSE(plan.runNormalVideoCapture) << "a second copy would duplicate the same frame";
    EXPECT_FALSE(plan.runNormalScreenshot);
    EXPECT_TRUE(plan.runNormalPostProcess) << "the pre-overlay path did not post-process";

    NotePreThirdPartyScreenshotCaptured(frame, 3);
    NotePreThirdPartyPostProcessApplied(frame);
    plan = PlanPresentSite(true, true, 3, frame);
    EXPECT_FALSE(plan.runNormalVideoCapture);
    EXPECT_FALSE(plan.runNormalScreenshot) << "this frame's screenshot was taken before the overlay drew";
    EXPECT_FALSE(plan.runNormalPostProcess);
}

TEST(ThirdPartyCapturePresentSiteTest, ANewScreenshotRequestAfterThePreOverlayShotStillCaptures) {
    FrameCaptureState frame;
    NotePreThirdPartyVideoCaptured(frame);
    NotePreThirdPartyPostProcessApplied(frame);
    NotePreThirdPartyScreenshotCaptured(frame, 3);

    // Request 4 is a different screenshot, not a duplicate of the one taken before the overlay drew.
    const PresentSitePlan later = PlanPresentSite(true, true, 4, frame);
    EXPECT_TRUE(later.runNormalScreenshot);
    EXPECT_FALSE(later.runNormalVideoCapture);
    EXPECT_FALSE(later.runNormalPostProcess);

    // No pending request at all means the pre-overlay copy already served this frame's shot.
    EXPECT_FALSE(PlanPresentSite(true, true, 0, frame).runNormalScreenshot);
    EXPECT_FALSE(PlanPresentSite(true, false, 4, frame).runNormalScreenshot);
}

// 20261202_092925: the clean copy was recorded without CE's own overlay, which composites after it.
TEST(ThirdPartyCaptureOwnOverlayTest, TheCleanFrameWaitsForCEsOverlayOnlyWhenTheRecordingIncludesAShownOne) {
    EXPECT_TRUE(ShouldHoldCleanFrameForOwnOverlay(/*ownOverlayShown=*/true, /*captureIncludeOverlay=*/true));
    EXPECT_FALSE(ShouldHoldCleanFrameForOwnOverlay(true, false));
    EXPECT_FALSE(ShouldHoldCleanFrameForOwnOverlay(false, true)) << "a hidden overlay is in no frame";
    EXPECT_FALSE(ShouldHoldCleanFrameForOwnOverlay(false, false));
}

TEST(ThirdPartyCaptureFrameStateTest, ResetClearsEveryPieceOfPerFrameState) {
    FrameCaptureState frame;
    NotePreThirdPartyVideoCaptured(frame);
    NotePreThirdPartyScreenshotCaptured(frame, 42);
    NotePreThirdPartyPostProcessApplied(frame);
    ASSERT_TRUE(frame.thirdPartyOverlayObserved);
    ASSERT_EQ(frame.preThirdPartyScreenshotRequestId, 42u);

    frame.Reset();
    EXPECT_FALSE(frame.thirdPartyOverlayObserved);
    EXPECT_FALSE(frame.preThirdPartyVideoCaptured);
    EXPECT_FALSE(frame.preThirdPartyScreenshotCaptured);
    EXPECT_EQ(frame.preThirdPartyScreenshotRequestId, 0u);
    EXPECT_FALSE(frame.preThirdPartyPostProcessApplied);

    // The next frame therefore takes fresh copies instead of trusting the previous frame's state.
    const PreOverlayTriggerPlan plan = PlanPreOverlayTrigger(DemandingBoth(true, true, true), frame, 5, true,
                                                             false, false);
    EXPECT_TRUE(plan.triggerVideoCapture);
    EXPECT_TRUE(plan.triggerScreenshot);
    EXPECT_TRUE(plan.triggerPostProcessBeforeCapture);
}

TEST_F(ThirdPartyCaptureClassifierTest, RecognizesTheOverlaysThatDrawOverTheCapturedFrame) {
    const char* paths[] = {
        "C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSHooks64.dll",
        "C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSHooks.dll",
        "C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSVkLayer64.dll",
        "C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSVkLayer32.dll",
        "C:\\Program Files (x86)\\Steam\\GameOverlayRenderer64.dll",
        "C:\\Program Files (x86)\\Steam\\SteamOverlayVulkanLayer64.dll",
        "C:\\Users\\player\\AppData\\Local\\Discord\\DiscordHook64.dll",
        "C:\\Users\\player\\AppData\\Local\\Discord\\discord_hook.dll",
        "C:\\Program Files\\Rockstar Games\\Social Club\\socialclub.dll",
        "D:\\Games\\Epic\\EOSSDK\\EOSOVH-Win64-Shipping.dll",
        "D:\\Games\\Epic\\EOSSDK\\EOSOverlayVkLayer-Win64-Shipping.dll",
        "C:\\Program Files\\NVIDIA Corporation\\NvContainer\\nvspcap64.dll",
        "C:\\Program Files\\NVIDIA Corporation\\NvContainer\\nvoverlay.dll",
        "C:\\Program Files (x86)\\Overwolf\\owclient.dll",
        "C:\\Program Files (x86)\\Overwolf\\ow-graphics-hook64.dll",
        "C:\\Program Files (x86)\\Origin\\IGO64.dll",
        "H:\\Tools\\ReShade\\ReShade64.dll",
        "H:\\Tools\\ReShade\\relimiter.addon64",
        "H:\\Tools\\ReShade\\legacy.addon",
        "H:\\Tools\\SpecialK\\SpecialK64.dll",
        "C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\overlay64.dll",
        "C:\\Tools\\Fraps\\fraps64.dll",
        "C:\\Tools\\FPSMon\\FPSMon.dll",
        "C:\\Tools\\MangoHud\\MangoHud.dll",
    };
    for (const char* path : paths) {
        EXPECT_TRUE(IsThirdPartyOverlayModuleForCaptureExclusion(path)) << path;
    }
}

TEST_F(ThirdPartyCaptureClassifierTest, TheWideBuildAgreesWithTheNarrowOne) {
    const wchar_t* paths[] = {
        L"C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSHooks64.dll",
        L"C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSVkLayer64.dll",
        L"C:\\Program Files (x86)\\Steam\\GameOverlayRenderer64.dll",
        L"C:\\Program Files (x86)\\Steam\\SteamOverlayVulkanLayer64.dll",
        L"C:\\Users\\player\\AppData\\Local\\Discord\\DiscordHook64.dll",
        L"C:\\Program Files\\Rockstar Games\\Social Club\\socialclub.dll",
        L"D:\\Games\\Epic\\EOSSDK\\EOSOVH-Win64-Shipping.dll",
        L"C:\\Program Files\\NVIDIA Corporation\\NvContainer\\nvspcap64.dll",
        L"C:\\Program Files\\NVIDIA Corporation\\NvContainer\\nvoverlay.dll",
        L"C:\\Program Files (x86)\\Overwolf\\ow-graphics-hook64.dll",
        L"C:\\Program Files (x86)\\Origin\\IGO64.dll",
        L"H:\\Tools\\ReShade\\ReShade64.dll",
        L"H:\\Tools\\ReShade\\relimiter.addon64",
        L"H:\\Tools\\SpecialK\\SpecialK64.dll",
        L"C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\overlay64.dll",
        L"C:\\Tools\\Fraps\\fraps64.dll",
        L"C:\\Tools\\FPSMon\\FPSMon.dll",
        L"C:\\Tools\\MangoHud\\MangoHud.dll",
    };
    for (const wchar_t* path : paths) {
        EXPECT_TRUE(IsThirdPartyOverlayModuleForCaptureExclusion(path)) << Narrow(path);
    }

    const wchar_t* notOverlays[] = {
        L"D:\\Steam\\FrapsTest\\game.exe",
        L"C:\\Games\\OptiScaler\\game.exe",
        L"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll",
        L"C:\\Program Files\\Capture Engine\\VK_LAYER_CE_overlay.dll",
        L"C:\\Games\\OptiScaler\\OptiScaler.dll",
        L"C:\\npi\\sl\\sl.interposer.dll",
        L"H:\\Games\\Talos1\\Binaries\\Win64\\libxess_fg.dll",
        L"C:\\WINDOWS\\System32\\NvPresent64.dll",
        L"C:\\WINDOWS\\System32\\dxgi.dll",
        L"C:\\SomeApp\\overlay64.dll",
    };
    for (const wchar_t* path : notOverlays) {
        EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(path)) << Narrow(path);
    }
}

TEST_F(ThirdPartyCaptureClassifierTest, LeavesGamesCeFrameGenerationAndTheSystemRuntimeOut) {
    const char* paths[] = {
        // A game executable is not an overlay because a folder above it is named after one.
        "D:\\Steam\\FrapsTest\\game.exe",
        "C:\\Games\\OptiScaler\\game.exe",
        // CE's own modules submit and present inside the frame being captured.
        "C:\\Program Files\\Capture Engine\\capture_hook_x64.dll",
        "C:\\Program Files\\Capture Engine\\VK_LAYER_CE_overlay.dll",
        // Mid-frame upscaling and frame generation complete later in the frame than a copy would.
        "C:\\Games\\OptiScaler\\OptiScaler.dll",
        "C:\\npi\\sl\\sl.interposer.dll",
        "C:\\npi\\sl\\sl.dlss_g.dll",
        "H:\\Games\\Talos1\\Binaries\\Win64\\amd_fidelityfx_framegeneration_dx12.dll",
        "H:\\Games\\Talos1\\Binaries\\Win64\\libxess_fg.dll",
        "C:\\WINDOWS\\System32\\NvPresent64.dll",
        // The system graphics runtime is the frame's path, not something drawn onto it.
        "C:\\WINDOWS\\System32\\d3d12.dll",
        "C:\\WINDOWS\\System32\\dxgi.dll",
        "C:\\WINDOWS\\System32\\vulkan-1.dll",
        "C:\\WINDOWS\\System32\\opengl32.dll",
        // An overlay-shaped name alone is not evidence: overlay64.dll is only an overlay in the
        // launcher's own folder, and any other copy of that name is something else.
        "C:\\SomeApp\\overlay64.dll",
    };
    for (const char* path : paths) {
        EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(path)) << path;
    }
}

TEST_F(ThirdPartyCaptureClassifierTest, MatchesTheBaseNameCaseInsensitivelyAndNeverTheFolder) {
    EXPECT_TRUE(IsThirdPartyOverlayModuleForCaptureExclusion("c:\\anything\\RTSSHOOKS64.DLL"));
    EXPECT_TRUE(IsThirdPartyOverlayModuleForCaptureExclusion("C:\\Program Files\\Steam\\gameoverlayrenderer64.dll"));
    EXPECT_TRUE(IsThirdPartyOverlayModuleForCaptureExclusion(L"c:\\anything\\RTSSHOOKS64.DLL"));
    // The folder a game keeps a tool in is not the module that draws.
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion("C:\\RTSS\\game.exe"));
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion("C:\\Steam\\Talos1-Win64-Shipping.exe"));
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(static_cast<const char*>(nullptr)));
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(""));
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(static_cast<const wchar_t*>(nullptr)));
    EXPECT_FALSE(IsThirdPartyOverlayModuleForCaptureExclusion(L""));
}

TEST_F(ThirdPartyCaptureClassifierTest, AnUnresolvableCallerIsNeverAnOverlayCaller) {
    char pathOut[MAX_PATH] = {};
    EXPECT_FALSE(IsThirdPartyOverlayCallerForCaptureExclusion(nullptr));
    EXPECT_FALSE(IsThirdPartyOverlayCallerForCaptureExclusion(nullptr, pathOut, sizeof(pathOut)));
    EXPECT_STREQ(pathOut, "");
}

}  // namespace

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "common/overlay/third_party_capture_policy.h"
#include "hook/d3d11/dx11_pre_third_party_capture.h"
#include "source_fragment_reader.h"

// The policy and frame state D3D11/D3D10 third-party overlay capture exclusion runs on
// (common/overlay/third_party_capture_policy.h), plus the hot-path bypass rule the detours
// share (hook/d3d11/dx11_pre_third_party_capture.h). Only the header-only helpers are
// covered here: the module's globals live in dx11_pre_third_party_capture.cpp, which links
// into the hook DLL, not into unit_tests.exe.
namespace {

using ce::third_party_capture::CaptureExclusionDemand;
using ce::third_party_capture::EvaluateDemand;
using ce::third_party_capture::FrameCaptureState;
using ce::third_party_capture::NotePreThirdPartyPostProcessApplied;
using ce::third_party_capture::NotePreThirdPartyScreenshotCaptured;
using ce::third_party_capture::NotePreThirdPartyVideoCaptured;
using ce::third_party_capture::NoteThirdPartyOverlayObserved;
using ce::third_party_capture::PlanPreOverlayTrigger;
using ce::third_party_capture::PlanPresentSite;
using ce::third_party_capture::PreOverlayTriggerPlan;
using ce::third_party_capture::PresentSitePlan;

constexpr uint64_t kRequestId = 41;

// The status quo: both settings keep third-party overlays, so not even recording plus a
// pending screenshot asks the hot path for anything.
CaptureExclusionDemand NoDemand() {
    return EvaluateDemand(true, true, true, true, true);
}

CaptureExclusionDemand VideoOnlyDemand() {
    return EvaluateDemand(true, true, false, false, true);
}

CaptureExclusionDemand ScreenshotOnlyDemand() {
    return EvaluateDemand(false, false, true, true, false);
}

PreOverlayTriggerPlan PlanFor(const CaptureExclusionDemand& demand, const FrameCaptureState& state,
                              uint64_t pendingScreenshotRequestId = kRequestId) {
    return PlanPreOverlayTrigger(demand, state, pendingScreenshotRequestId, /*callerIsThirdPartyOverlay=*/true,
                                 /*insideOwnOverlayWork=*/false, /*shuttingDown=*/false);
}

PresentSitePlan PresentFor(const FrameCaptureState& state, bool isRecording = true, bool screenshotRequested = true,
                           uint64_t pendingScreenshotRequestId = kRequestId) {
    return PlanPresentSite(isRecording, screenshotRequested, pendingScreenshotRequestId, state);
}

ce::dx11_pre_third_party::HotPathBypass ActiveCaller() {
    ce::dx11_pre_third_party::HotPathBypass bypass;
    bypass.callerIsActiveImmediateContext = true;
    return bypass;
}

// The unit's own sources: the module links into the hook DLL, so the state machine below is
// covered by what it is built from rather than by running it.
std::string ReadHookSource(const char* fileName) {
    return ce::test_source::ReadLogicalSource(ce::test_source::FindSource("hook", fileName));
}

size_t CountOccurrences(const std::string& text, const std::string& needle) {
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
        ++count;
    }
    return count;
}

}  // namespace

TEST(Dx11PreThirdPartyDemandTest, DefaultSettingsAskForNoPreOverlayWork) {
    const CaptureExclusionDemand demand = NoDemand();
    EXPECT_FALSE(demand.videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(demand.screenshotNeedsPreThirdPartyCapture);
    EXPECT_FALSE(demand.AnyNeeded());
}

TEST(Dx11PreThirdPartyDemandTest, VideoExclusionNeedsARecordingAndAnInjectRequest) {
    const CaptureExclusionDemand notRecording = EvaluateDemand(false, true, false, false, true);
    EXPECT_FALSE(notRecording.videoNeedsPreThirdPartyCapture);

    const CaptureExclusionDemand notInjecting = EvaluateDemand(true, false, false, false, true);
    EXPECT_FALSE(notInjecting.videoNeedsPreThirdPartyCapture);

    const CaptureExclusionDemand excluding = EvaluateDemand(true, true, false, false, true);
    EXPECT_TRUE(excluding.videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(excluding.screenshotNeedsPreThirdPartyCapture);
}

TEST(Dx11PreThirdPartyDemandTest, ScreenshotExclusionNeedsAPendingRequest) {
    EXPECT_FALSE(EvaluateDemand(false, false, true, false, false).screenshotNeedsPreThirdPartyCapture);
    EXPECT_TRUE(EvaluateDemand(false, false, true, true, false).screenshotNeedsPreThirdPartyCapture);
}

TEST(Dx11PreThirdPartyTriggerTest, NothingIsPlannedWithoutDemand) {
    EXPECT_FALSE(PlanFor(NoDemand(), {}).AnyWork());
}

TEST(Dx11PreThirdPartyTriggerTest, OnlyAThirdPartyCallerOutsideOwnWorkTriggers) {
    const FrameCaptureState fresh;
    EXPECT_FALSE(PlanPreOverlayTrigger(VideoOnlyDemand(), fresh, kRequestId, /*callerIsThirdPartyOverlay=*/false,
                                       /*insideOwnOverlayWork=*/false, /*shuttingDown=*/false)
                     .AnyWork());
    EXPECT_FALSE(PlanPreOverlayTrigger(VideoOnlyDemand(), fresh, kRequestId, /*callerIsThirdPartyOverlay=*/true,
                                       /*insideOwnOverlayWork=*/true, /*shuttingDown=*/false)
                     .AnyWork());
    EXPECT_FALSE(PlanPreOverlayTrigger(VideoOnlyDemand(), fresh, kRequestId, /*callerIsThirdPartyOverlay=*/true,
                                       /*insideOwnOverlayWork=*/false, /*shuttingDown=*/true)
                     .AnyWork());
}

TEST(Dx11PreThirdPartyTriggerTest, VideoDemandSnapshotsOnceAndAppliesTheSharpenFirst) {
    FrameCaptureState state;
    const PreOverlayTriggerPlan plan = PlanFor(VideoOnlyDemand(), state);
    EXPECT_TRUE(plan.triggerVideoCapture);
    EXPECT_FALSE(plan.triggerScreenshot);
    // The Present site's sharpen would otherwise run after the overlay drew.
    EXPECT_TRUE(plan.triggerPostProcessBeforeCapture);

    NotePreThirdPartyVideoCaptured(state);
    // Later submits of the same frame - the overlay's next draw included - must not copy again.
    EXPECT_FALSE(PlanFor(VideoOnlyDemand(), state).AnyWork());
}

TEST(Dx11PreThirdPartyTriggerTest, ScreenshotDemandNeedsARequestId) {
    EXPECT_FALSE(PlanFor(ScreenshotOnlyDemand(), {}, /*pendingScreenshotRequestId=*/0).AnyWork());

    const PreOverlayTriggerPlan plan = PlanFor(ScreenshotOnlyDemand(), {});
    EXPECT_TRUE(plan.triggerScreenshot);
    EXPECT_FALSE(plan.triggerVideoCapture);
    EXPECT_TRUE(plan.triggerPostProcessBeforeCapture);
}

TEST(Dx11PreThirdPartyTriggerTest, SharpenIsNotRepeatedOnASecondRequestedFrame) {
    FrameCaptureState state;
    NotePreThirdPartyPostProcessApplied(state);
    // A screenshot request arriving after the first snapshot still gets its own copy ...
    const CaptureExclusionDemand videoAndScreenshot = EvaluateDemand(true, true, false, true, false);
    const PreOverlayTriggerPlan plan =
        PlanPreOverlayTrigger(videoAndScreenshot, state, kRequestId + 1, /*callerIsThirdPartyOverlay=*/true,
                              /*insideOwnOverlayWork=*/false, /*shuttingDown=*/false);
    EXPECT_TRUE(plan.triggerVideoCapture);
    EXPECT_TRUE(plan.triggerScreenshot);
    // ... but never a second sharpen of an already filtered frame.
    EXPECT_FALSE(plan.triggerPostProcessBeforeCapture);
}

TEST(Dx11PreThirdPartyTriggerTest, AnObservedOverlayEndsTheFramesSnapshotBudget) {
    FrameCaptureState state;
    NoteThirdPartyOverlayObserved(state);
    // Observed without a capture (demand was empty): the frame is over for the hot path.
    EXPECT_FALSE(PlanFor(VideoOnlyDemand(), state).AnyWork());
    EXPECT_FALSE(PlanFor(ScreenshotOnlyDemand(), state).AnyWork());
}

TEST(Dx11PreThirdPartyPresentTest, NoSnapshotLeavesTheNormalCaptureInPlace) {
    const FrameCaptureState none;
    const PresentSitePlan plan = PresentFor(none);
    EXPECT_TRUE(plan.runNormalVideoCapture);
    EXPECT_TRUE(plan.runNormalScreenshot);
    EXPECT_TRUE(plan.runNormalPostProcess);
}

TEST(Dx11PreThirdPartyPresentTest, WhatTheOverlaySnapshotTookIsNotCapturedAgain) {
    FrameCaptureState state;
    NotePreThirdPartyVideoCaptured(state);
    NotePreThirdPartyScreenshotCaptured(state, kRequestId);
    NotePreThirdPartyPostProcessApplied(state);

    const PresentSitePlan plan = PresentFor(state);
    EXPECT_FALSE(plan.runNormalVideoCapture);
    EXPECT_FALSE(plan.runNormalScreenshot);
    EXPECT_FALSE(plan.runNormalPostProcess);
}

TEST(Dx11PreThirdPartyPresentTest, AScreenshotForADifferentRequestIsStillTaken) {
    FrameCaptureState state;
    NotePreThirdPartyScreenshotCaptured(state, kRequestId);
    // The pre-overlay copy was for the previous request; this one would otherwise be lost.
    EXPECT_TRUE(PresentFor(state, /*isRecording=*/true, /*screenshotRequested=*/true, kRequestId + 1)
                    .runNormalScreenshot);
    EXPECT_FALSE(PresentFor(state, /*isRecording=*/true, /*screenshotRequested=*/true, kRequestId)
                     .runNormalScreenshot);
}

TEST(Dx11PreThirdPartyPresentTest, AnIdleSessionNeverCapturesVideo) {
    const FrameCaptureState none;
    EXPECT_FALSE(PresentFor(none, /*isRecording=*/false, /*screenshotRequested=*/false, 0).runNormalVideoCapture);
    EXPECT_FALSE(PresentFor(none, /*isRecording=*/false, /*screenshotRequested=*/false, 0).runNormalScreenshot);
}

TEST(Dx11PreThirdPartyPresentTest, ResetClearsEveryPerFrameResult) {
    FrameCaptureState state;
    NoteThirdPartyOverlayObserved(state);
    NotePreThirdPartyVideoCaptured(state);
    NotePreThirdPartyScreenshotCaptured(state, kRequestId);
    NotePreThirdPartyPostProcessApplied(state);

    state.Reset();
    EXPECT_FALSE(state.thirdPartyOverlayObserved);
    EXPECT_FALSE(state.preThirdPartyVideoCaptured);
    EXPECT_FALSE(state.preThirdPartyScreenshotCaptured);
    EXPECT_EQ(state.preThirdPartyScreenshotRequestId, 0u);
    EXPECT_FALSE(state.preThirdPartyPostProcessApplied);
}

TEST(Dx11PreThirdPartyHotPathTest, TheActiveImmediateContextMaySnapshot) {
    EXPECT_TRUE(ce::dx11_pre_third_party::MaySnapshotBeforeOverlay(ActiveCaller()));
}

TEST(Dx11PreThirdPartyHotPathTest, EveryBypassBlocksTheSnapshot) {
    auto blocked = [](auto mutate) {
        ce::dx11_pre_third_party::HotPathBypass bypass = ActiveCaller();
        mutate(bypass);
        return ce::dx11_pre_third_party::MaySnapshotBeforeOverlay(bypass);
    };
    EXPECT_FALSE(blocked([](auto& b) { b.ownCaptureInProgress = true; }));
    EXPECT_FALSE(blocked([](auto& b) { b.insideOwnOverlayRender = true; }));
    // A wrapper context forwards to the real one, which snapshots for both.
    EXPECT_FALSE(blocked([](auto& b) { b.wrapperContextForwarding = true; }));
    EXPECT_FALSE(blocked([](auto& b) { b.shuttingDown = true; }));
    // A deferred context records no presented frame; only the game's own context has one.
    EXPECT_FALSE(blocked([](auto& b) { b.callerIsActiveImmediateContext = false; }));
}

// The ordering fix: a foreign chain that intercepts Present below CE's runs after CE's own
// Present site captured the frame, so its submits must not snapshot again. A foreign chain
// above CE's draws before that site, and only then does the snapshot have to happen here.
TEST(Dx11PreThirdPartyHotPathTest, OnlyASubmitAheadOfCEsPresentSiteSnapshots) {
    ce::dx11_pre_third_party::HotPathBypass ahead = ActiveCaller();
    ahead.presentAlreadyAheadOfOverlay = true;
    EXPECT_FALSE(ce::dx11_pre_third_party::MaySnapshotBeforeOverlay(ahead))
        << "a down-call submit after CE's Present capture would capture the frame twice and drop the next";

    ce::dx11_pre_third_party::HotPathBypass behind = ActiveCaller();
    behind.presentAlreadyAheadOfOverlay = false;
    EXPECT_TRUE(ce::dx11_pre_third_party::MaySnapshotBeforeOverlay(behind));
}

// The freshness fix: the Present site publishes only a gate, and the demand is read at the
// submit. A screenshot requested between the two, or a setting the user just switched, must
// still be taken before the overlay draws over the frame it is for.
TEST(Dx11PreThirdPartyTriggerTest, ADemandThatArrivesAfterThePresentIsStillTaken) {
    // What the Present published: latest present is not behind the snapshot.
    const FrameCaptureState fresh;
    const CaptureExclusionDemand staleGate = NoDemand();  // both settings kept third-party overlays
    EXPECT_FALSE(PlanFor(staleGate, fresh).AnyWork());

    // The user excludes them afterwards and asks for a screenshot on the same frame.
    const CaptureExclusionDemand arrived = EvaluateDemand(false, false, true, true, false);
    EXPECT_TRUE(arrived.AnyNeeded());
    EXPECT_TRUE(PlanFor(arrived, fresh).triggerScreenshot);
}

// Only a request the snapshot consumed is remembered, and a capture that took nothing leaves
// the frame to the Present site. A new request on the next frame is never suppressed by the
// previous one's id.
TEST(Dx11PreThirdPartyPresentTest, AnUnconsumedRequestStillReachesThePresentSite) {
    const FrameCaptureState untouched;  // the snapshot failed: nothing was marked
    EXPECT_TRUE(PresentFor(untouched).runNormalScreenshot);
    EXPECT_TRUE(PresentFor(untouched).runNormalVideoCapture);
    EXPECT_TRUE(PresentFor(untouched).runNormalPostProcess);
}

// The screenshot entry points answer whether the request is spent, and the pre-overlay snapshot
// reads that answer before it marks one captured. A declaration that returned void would make the
// call a discarded statement instead of a condition, and the Present site would complete a request
// the snapshot had already consumed.
TEST(Dx11PreThirdPartySourceTest, TheScreenshotEntryPointsDeclareTheAnswerTheyReturn) {
    const std::string internal = ReadHookSource("dx11_hook_internal.h");
    const std::string screenshot = ReadHookSource("dx11_hook_screenshot.cpp");
    ASSERT_FALSE(internal.empty());
    ASSERT_FALSE(screenshot.empty());

    for (const char* name : {"CaptureDX11Screenshot", "CaptureDX10Screenshot", "CaptureRequestedDX11Screenshot"}) {
        const std::string signature = std::string(name) + "(IDXGISwapChain* pSwapChain";
        EXPECT_NE(internal.find("bool " + signature), std::string::npos) << name;
        EXPECT_NE(screenshot.find("bool " + signature), std::string::npos) << name;
        EXPECT_EQ(internal.find("void " + signature), std::string::npos) << name;
    }
}

// The pre-overlay snapshot paces on its own gate and charges the Present site's only once a
// capture was actually taken: a snapshot that failed took nothing, so the frame has to stay
// available to the fallback that records it with the overlay in it.
TEST(Dx11PreThirdPartySourceTest, AFailedSnapshotDoesNotSpendThePresentSitesCadenceBudget) {
    const std::string source = ReadHookSource("dx11_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("ShouldSkipCaptureForTargetCadenceAtUs(live.shm, apiTag, pacingUs, s_preOverlayGate)"),
              std::string::npos);
    EXPECT_EQ(source.find("ShouldSkipCaptureForTargetCadence(live.shm"), std::string::npos)
        << "the shared gate is advanced by the Present site's own capture, not by this route";

    // Held for CE's own overlay (dx11_held_clean_capture.h) or published at once: either is the frame taken.
    const size_t capture = source.find("taken = live.holdVideoForOwnOverlay ? ce::dx11_held_clean_capture::HoldVideo(swapChain)");
    EXPECT_NE(source.find(": dx11_hook_g_DX11Capture.CaptureFrame(swapChain);", capture), std::string::npos);
    const size_t charge = source.find("NoteCaptureCadenceFrameTaken(DefaultCaptureCadenceGate(), pacingUs);");
    ASSERT_NE(capture, std::string::npos);
    ASSERT_NE(charge, std::string::npos);
    EXPECT_LT(capture, charge);
    EXPECT_NE(source.substr(capture, charge - capture).find("if (taken) {"), std::string::npos)
        << "only a frame the snapshot took may be charged to the Present site's gate";
}

// The snapshot can be the first anybody sees of a frame. Published before the Present site had reported what the game
// presents, it carried the answer of the frame before, or none at all: the first FP16 frame opened the file as SDR.
TEST(Dx11PreThirdPartySourceTest, TheSnapshotReportsTheColourBeforeItCopies) {
    const std::string source = ReadHookSource("dx11_pre_third_party_capture.cpp");
    const size_t branch = source.find("if (plan.triggerVideoCapture && g_IPC && g_IPC->IsRecording())");
    ASSERT_NE(branch, std::string::npos);
    const size_t report = source.find("DXGIShared::ReportPresentedColor(live.shm, swapChain, desc);", branch);
    ASSERT_NE(report, std::string::npos);
    EXPECT_LT(report, source.find("taken = live.holdVideoForOwnOverlay", branch));

    const size_t shotBranch = source.find("if (plan.triggerScreenshot)");
    ASSERT_NE(shotBranch, std::string::npos);
    const size_t shotGate = source.find("DXGIShared::ReportPresentedColor(live.shm, swapChain, desc);", shotBranch);
    ASSERT_NE(shotGate, std::string::npos);
    EXPECT_LT(shotGate, source.find("HoldScreenshot(", shotBranch));

    const std::string held = ReadHookSource("dx11_held_clean_capture.cpp");
    const size_t holdFn = held.find("bool HoldScreenshot(");
    ASSERT_NE(holdFn, std::string::npos);
    const size_t holdGate = held.find("DXGIShared::ReportPresentedColor(shm, swapChain, presented)", holdFn);
    ASSERT_NE(holdGate, std::string::npos);
    EXPECT_LT(holdGate, held.find("HoldScreenshot11(", holdFn));
}

// A slot another tool owns for good, or a chain that never names its context, cannot be fixed by
// a GetDevice() at every Present: the attempts are bounded, and the settled chain is marked so no
// frame pays for it again. The count and the marker are cleared together, so a resize or a
// replacement chain retries from zero.
TEST(Dx11PreThirdPartySourceTest, ArmingAChainIsBoundedAndSettles) {
    const std::string source = ReadHookSource("dx11_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("constexpr int kMaxArmAttempts"), std::string::npos);
    EXPECT_NE(source.find("if (g_armAttempts.fetch_add(1, std::memory_order_relaxed) < kMaxArmAttempts)"),
              std::string::npos);
    EXPECT_NE(source.find("if (!NoteArmAttempt(swapChain)) {"), std::string::npos);
    EXPECT_NE(source.find("g_hooksEnsuredForSwapChain.store(swapChain, std::memory_order_relaxed);"),
              std::string::npos)
        << "a settled chain is marked like an armed one, so the ensure step stops running";
    // The definition plus the three places the marker is dropped: destruction, a new chain, a resize.
    EXPECT_EQ(CountOccurrences(source, "ClearArmState();"), 3u);
}

// The snapshot runs before the Present site opens the frame's phases, so its cost is held for that
// site's row instead of falling outside every column of the perf CSV.
TEST(Dx11PreThirdPartySourceTest, TheSnapshotIsTimedForThePerfCsvOfItsFrame) {
    EXPECT_NE(ReadHookSource("dx11_pre_third_party_capture.cpp")
                  .find("const DX11PreOverlayCaptureTimer captureTimer;"),
              std::string::npos);
    EXPECT_NE(ReadHookSource("dx11_hook_screenshot.cpp").find("void DX11FramePhasesAddCaptureUs(int64_t elapsedUs)"),
              std::string::npos);
    EXPECT_NE(ReadHookSource("dx11_present_perf_row.cpp").find("DiscardStaleDX11FramePhases();"), std::string::npos)
        << "a stale-phase discard must keep the capture this present already took";
}

// Why the hot path may use one flag for the hook order: every current hook/present/ route either
// owns Present above the foreign chain, or is the deep body below it.
TEST(Dx11PreThirdPartySourceTest, TheHookOrderDiscriminatorIsDocumented) {
    const std::string source = ReadHookSource("dx11_pre_third_party_capture.cpp");
    const size_t comment = source.find("Present sits below a foreign chain only in the deep-body route");
    const size_t discriminator = source.find("bypass.presentAlreadyAheadOfOverlay =");
    ASSERT_NE(comment, std::string::npos);
    ASSERT_NE(discriminator, std::string::npos);
    EXPECT_LT(comment, discriminator);
}

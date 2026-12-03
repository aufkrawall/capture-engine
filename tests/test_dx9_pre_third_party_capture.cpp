#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/d3d9/dx9_pre_third_party_capture_policy.h"

#include "common/overlay/third_party_capture_policy.h"
#include "source_fragment_reader.h"

// Decisions behind excluding a third-party inject overlay (RTSS, Steam, Discord)
// from injected D3D9 video and screenshot captures. Everything worth pinning here
// is a pure decision in dx9_pre_third_party_capture_policy.h; the wiring facts a
// pure test cannot reach - where the detour reads its caller's return address,
// which release keeps the creation-failure latch - are read from the unit.
namespace policy = ce::dx9_pre_third_party;
namespace capture = ce::third_party_capture;

namespace {

capture::CaptureExclusionDemand VideoAndScreenshotDemanded() {
    capture::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = true;
    demand.screenshotNeedsPreThirdPartyCapture = true;
    return demand;
}

capture::FrameCaptureState FreshFrame() {
    capture::FrameCaptureState state{};
    return state;
}

policy::EndSceneSnapshotPlan PlanWithoutCeOverlay(const capture::CaptureExclusionDemand& demand,
                                                  const capture::FrameCaptureState& frameState, bool inlineHook,
                                                  bool overlayModule) {
    policy::CeOverlaySnapshotOrdering ceOverlay;
    return policy::PlanEndSceneSnapshot(demand, frameState, false, 0, inlineHook, overlayModule, false, ceOverlay);
}

std::string FunctionBody(const std::string& source, const std::string& signaturePrefix) {
    const size_t begin = source.find(signaturePrefix);
    if (begin == std::string::npos) {
        return {};
    }
    const size_t end = source.find("\n}\n", begin);
    if (end == std::string::npos) {
        return {};
    }
    return source.substr(begin, end - begin);
}

}  // namespace

TEST(Dx9PreThirdPartyCaptureTest, DefaultConfigurationAsksForNoPreOverlayWork) {
    // Both options at their default: the demand is empty, so every intercept
    // point short-circuits before touching the back buffer.
    const capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, true, true, true);
    EXPECT_FALSE(demand.AnyNeeded());
    EXPECT_FALSE(PlanWithoutCeOverlay(demand, FreshFrame(), true, true).snapshotCleanBackBuffer);
}

TEST(Dx9PreThirdPartyCaptureTest, OwnOverlayWorkAndANestedPresentNeverSnapshot) {
    const capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, false, true, false);
    policy::CeOverlaySnapshotOrdering ceOverlay;
    EXPECT_FALSE(policy::PlanEndSceneSnapshot(demand, FreshFrame(), true, 0, true, true, false, ceOverlay)
                     .snapshotCleanBackBuffer);
    EXPECT_FALSE(policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 1, true, true, false, ceOverlay)
                     .snapshotCleanBackBuffer);
    EXPECT_FALSE(policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 0, true, true, true, ceOverlay)
                     .snapshotCleanBackBuffer);
}

TEST(Dx9PreThirdPartyCaptureTest, AFramesOverlayWorkIsNotSampledTwice) {
    capture::FrameCaptureState state = FreshFrame();
    state.thirdPartyOverlayObserved = true;
    EXPECT_FALSE(PlanWithoutCeOverlay(VideoAndScreenshotDemanded(), state, true, true).snapshotCleanBackBuffer);
}

TEST(Dx9PreThirdPartyCaptureTest, OnlyAProofOfABelowSlotDrawPaysForTheSnapshot) {
    // An overlay module that is loaded but did not patch the runtime function
    // draws nowhere below CE, so the GPU copy would be pure cost.
    EXPECT_TRUE(PlanWithoutCeOverlay(VideoAndScreenshotDemanded(), FreshFrame(), true, false).snapshotCleanBackBuffer);
    EXPECT_TRUE(PlanWithoutCeOverlay(VideoAndScreenshotDemanded(), FreshFrame(), false, true).snapshotCleanBackBuffer);
}

TEST(Dx9PreThirdPartyCaptureTest, AConsumerThatExcludesCeOverlaySamplesBeforeThatOverlayDraws) {
    capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, false, true, true);
    policy::CeOverlaySnapshotOrdering ceOverlay;
    ceOverlay.stillPending = true;
    ceOverlay.videoIncludesCeOverlay = false;
    ceOverlay.screenshotIncludesCeOverlay = true;
    const policy::EndSceneSnapshotPlan plan =
        policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 0, true, false, false, ceOverlay);
    ASSERT_TRUE(plan.snapshotCleanBackBuffer);
    EXPECT_TRUE(plan.snapshotBeforeCeOverlay);
    // The draw is still ahead, so only the first of the two calls samples.
    EXPECT_TRUE(policy::ShouldSampleEndSceneNow(plan, false));
    EXPECT_FALSE(policy::ShouldSampleEndSceneNow(plan, true));
}

TEST(Dx9PreThirdPartyCaptureTest, AConsumerThatIncludesCeOverlayWaitsForIt) {
    capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, false, true, false);
    policy::CeOverlaySnapshotOrdering ceOverlay;
    ceOverlay.stillPending = true;
    ceOverlay.videoIncludesCeOverlay = true;
    ceOverlay.screenshotIncludesCeOverlay = true;
    const policy::EndSceneSnapshotPlan plan =
        policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 0, true, false, false, ceOverlay);
    ASSERT_TRUE(plan.snapshotCleanBackBuffer);
    EXPECT_FALSE(plan.snapshotBeforeCeOverlay);
    EXPECT_FALSE(policy::ShouldSampleEndSceneNow(plan, false));
    EXPECT_TRUE(policy::ShouldSampleEndSceneNow(plan, true));
}

TEST(Dx9PreThirdPartyCaptureTest, PendingCeOverlayPlusOneExcludingConsumerSamplesFirst) {
    // Asymmetric options: the screenshot excludes CE's overlay, the recording
    // includes it. Sampling before the draw serves the excluding consumer, and
    // the recording's own consumer is refused the snapshot rather than published
    // without CE's overlay.
    capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, true, true, false);
    policy::CeOverlaySnapshotOrdering ceOverlay;
    ceOverlay.stillPending = true;
    ceOverlay.videoIncludesCeOverlay = true;
    ceOverlay.screenshotIncludesCeOverlay = false;
    const policy::EndSceneSnapshotPlan plan =
        policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 0, true, false, false, ceOverlay);
    ASSERT_TRUE(plan.snapshotCleanBackBuffer);
    EXPECT_TRUE(plan.snapshotBeforeCeOverlay);

    const policy::PresentSourcePlan source = policy::PlanPresentSource(
        demand, FreshFrame(), true, /*snapshotRetainsCeOverlay=*/false, /*captureIncludeThirdPartyOverlays=*/true,
        /*screenshotIncludeThirdPartyOverlays=*/false, /*captureIncludeOverlay=*/true,
        /*screenshotIncludeOverlay=*/false);
    EXPECT_FALSE(source.videoFromSnapshot);
    EXPECT_TRUE(source.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, NothingLeftToDrawMeansSamplingImmediately) {
    // Waiting for an overlay draw that will never come would drop the snapshot
    // entirely, so a frame with nothing pending samples at the first call.
    capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, false, true, true);
    policy::CeOverlaySnapshotOrdering ceOverlay;
    ceOverlay.stillPending = false;
    ceOverlay.videoIncludesCeOverlay = true;
    ceOverlay.screenshotIncludesCeOverlay = true;
    const policy::EndSceneSnapshotPlan plan =
        policy::PlanEndSceneSnapshot(demand, FreshFrame(), false, 0, true, false, false, ceOverlay);
    ASSERT_TRUE(plan.snapshotCleanBackBuffer);
    EXPECT_TRUE(plan.snapshotBeforeCeOverlay);
    EXPECT_TRUE(policy::ShouldSampleEndSceneNow(plan, false));
}

TEST(Dx9PreThirdPartyCaptureTest, NoPlanMeansNoSampleAtEitherMoment) {
    const policy::EndSceneSnapshotPlan plan{};
    EXPECT_FALSE(policy::ShouldSampleEndSceneNow(plan, false));
    EXPECT_FALSE(policy::ShouldSampleEndSceneNow(plan, true));
}

TEST(Dx9PreThirdPartyCaptureTest, TheTwoIncludeOptionsResolveTheirOwnSurface) {
    // The regression this encodes: one shared "snapshot surface" was handed to
    // both consumers, so excluding the overlay from the recording also replaced
    // the screenshot's back buffer - and the other way round.
    capture::FrameCaptureState state = FreshFrame();
    const policy::PresentSourcePlan videoOnly = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), state, true, false, /*captureIncludeThirdPartyOverlays=*/false,
        /*screenshotIncludeThirdPartyOverlays=*/true, /*captureIncludeOverlay=*/false,
        /*screenshotIncludeOverlay=*/false);
    EXPECT_TRUE(videoOnly.videoFromSnapshot);
    EXPECT_FALSE(videoOnly.screenshotFromSnapshot);

    const policy::PresentSourcePlan screenshotOnly = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), state, true, false, /*captureIncludeThirdPartyOverlays=*/true,
        /*screenshotIncludeThirdPartyOverlays=*/false, /*captureIncludeOverlay=*/false,
        /*screenshotIncludeOverlay=*/false);
    EXPECT_FALSE(screenshotOnly.videoFromSnapshot);
    EXPECT_TRUE(screenshotOnly.screenshotFromSnapshot);

    const policy::PresentSourcePlan both = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), state, true, false, false, false, false, false);
    EXPECT_TRUE(both.videoFromSnapshot);
    EXPECT_TRUE(both.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, NoSnapshotNeverSubstitutesForEitherConsumer) {
    const policy::PresentSourcePlan plan = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), FreshFrame(), /*snapshotAvailable=*/false, false, false, false, false, false);
    EXPECT_FALSE(plan.videoFromSnapshot);
    EXPECT_FALSE(plan.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, AConsumerThatIncludesCeOverlayRefusesASnapshotWithoutIt) {
    const policy::PresentSourcePlan plan = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), FreshFrame(), /*snapshotAvailable=*/true,
        /*snapshotRetainsCeOverlay=*/false, false, false, /*captureIncludeOverlay=*/true,
        /*screenshotIncludeOverlay=*/false);
    EXPECT_FALSE(plan.videoFromSnapshot);
    EXPECT_TRUE(plan.screenshotFromSnapshot);

    // The snapshot was taken after CE's own overlay drew: both consumers can use it.
    const policy::PresentSourcePlan retained =
        policy::PlanPresentSource(VideoAndScreenshotDemanded(), FreshFrame(), true, true, false, false, true, true);
    EXPECT_TRUE(retained.videoFromSnapshot);
    EXPECT_TRUE(retained.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, ASnapshotHeldForCeOverlayServesTheConsumersThatIncludeIt) {
    // Held at the overlay's BeginScene: CE's overlay pass draws onto it before it is read.
    const policy::PresentSourcePlan plan = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), FreshFrame(), /*snapshotAvailable=*/true,
        /*snapshotRetainsCeOverlay=*/false, false, false, /*captureIncludeOverlay=*/true,
        /*screenshotIncludeOverlay=*/true, /*snapshotAwaitsCeOverlay=*/true);
    EXPECT_TRUE(plan.videoFromSnapshot);
    EXPECT_TRUE(plan.screenshotFromSnapshot);
}

policy::BeginSceneHoldInputs RecordingWithCeOverlayAhead() {
    policy::BeginSceneHoldInputs in;
    in.videoDue = true;
    in.ceOverlayShown = true;
    in.ceOverlayAlreadyDrawn = false;
    in.videoIncludesCeOverlay = true;
    in.screenshotIncludesCeOverlay = true;
    return in;
}

TEST(Dx9PreThirdPartyCaptureTest, ARecordingThatIncludesCeOverlayHoldsTheCleanImageForIt) {
    const policy::BeginSceneHoldPlan plan = policy::PlanBeginSceneHold(RecordingWithCeOverlayAhead());
    EXPECT_TRUE(plan.video);
    EXPECT_FALSE(plan.screenshot);

    policy::BeginSceneHoldInputs in = RecordingWithCeOverlayAhead();
    in.videoDue = false;
    in.screenshotDue = true;
    EXPECT_TRUE(policy::PlanBeginSceneHold(in).screenshot);
    EXPECT_FALSE(policy::PlanBeginSceneHold(in).video);
}

TEST(Dx9PreThirdPartyCaptureTest, AConsumerThatExcludesCeOverlayCopiesAtTheBeginScene) {
    policy::BeginSceneHoldInputs in = RecordingWithCeOverlayAhead();
    in.screenshotDue = true;
    in.videoIncludesCeOverlay = false;
    const policy::BeginSceneHoldPlan plan = policy::PlanBeginSceneHold(in);
    EXPECT_FALSE(plan.video);
    EXPECT_TRUE(plan.screenshot);
}

TEST(Dx9PreThirdPartyCaptureTest, NothingIsHeldWhenCeOverlayIsAlreadyInTheImageOrHidden) {
    policy::BeginSceneHoldInputs drawn = RecordingWithCeOverlayAhead();
    drawn.screenshotDue = true;
    drawn.ceOverlayAlreadyDrawn = true;
    EXPECT_FALSE(policy::PlanBeginSceneHold(drawn).Any());

    policy::BeginSceneHoldInputs hidden = RecordingWithCeOverlayAhead();
    hidden.screenshotDue = true;
    hidden.ceOverlayShown = false;
    EXPECT_FALSE(policy::PlanBeginSceneHold(hidden).Any());
}

TEST(Dx9PreThirdPartyCaptureTest, AFrameTheCadenceSkippedIsNotHeld) {
    policy::BeginSceneHoldInputs in = RecordingWithCeOverlayAhead();
    in.videoDue = false;
    EXPECT_FALSE(policy::PlanBeginSceneHold(in).Any());
}

TEST(Dx9PreThirdPartyCaptureTest, AFramesAlreadyCapturedVideoIsNotOfferedTheSnapshot) {
    capture::FrameCaptureState state = FreshFrame();
    state.preThirdPartyVideoCaptured = true;
    state.preThirdPartyScreenshotCaptured = true;
    const policy::PresentSourcePlan plan = policy::PlanPresentSource(
        VideoAndScreenshotDemanded(), state, true, false, false, false, false, false);
    EXPECT_FALSE(plan.videoFromSnapshot);
    EXPECT_FALSE(plan.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, ADemandThatIsNotConfiguredNeverSubstitutes) {
    // Demand false means the consumer includes third-party pixels; a snapshot would
    // silently remove them.
    capture::CaptureExclusionDemand demand = capture::EvaluateDemand(true, true, true, true, true);
    const policy::PresentSourcePlan plan = policy::PlanPresentSource(
        demand, FreshFrame(), true, false, /*captureIncludeThirdPartyOverlays=*/true,
        /*screenshotIncludeThirdPartyOverlays=*/true, false, false);
    EXPECT_FALSE(plan.videoFromSnapshot);
    EXPECT_FALSE(plan.screenshotFromSnapshot);
}

TEST(Dx9PreThirdPartyCaptureTest, ThePresentSiteSkipsExactlyWhatThePreOverlayCopyPublished) {
    capture::FrameCaptureState state = FreshFrame();
    state.preThirdPartyVideoCaptured = true;
    state.preThirdPartyScreenshotCaptured = true;
    state.preThirdPartyScreenshotRequestId = 21;
    // Video is answered; the screenshot request is a different one, so it still
    // has to be taken at the Present site.
    capture::PresentSitePlan plan = capture::PlanPresentSite(true, true, 22, state);
    EXPECT_FALSE(plan.runNormalVideoCapture);
    EXPECT_TRUE(plan.runNormalScreenshot);

    plan = capture::PlanPresentSite(true, true, 21, state);
    EXPECT_FALSE(plan.runNormalScreenshot);
}

TEST(Dx9PreThirdPartyCaptureTest, TheCreationFailureLatchSurvivesARecreateAndOnlyAResetClearsIt) {
    policy::SnapshotCreationFailureLatch latch;
    const int firstDevice = 1;
    const int secondDevice = 2;
    EXPECT_FALSE(latch.Blocks(nullptr));
    EXPECT_FALSE(latch.Blocks(&firstDevice));

    latch.Record(&firstDevice);
    EXPECT_TRUE(latch.Blocks(&firstDevice));
    EXPECT_FALSE(latch.Blocks(&secondDevice));

    // Recreating the surface for new geometry keeps the latch, which is the whole
    // point: retrying the create on every frame is what it prevents. The bug this
    // pins: the release inside the ensure path cleared it, so the check right
    // after it never fired.
    EXPECT_EQ(latch.Device(), &firstDevice);

    latch.Clear();
    EXPECT_FALSE(latch.Blocks(&firstDevice));
    EXPECT_EQ(latch.Device(), nullptr);
}

TEST(Dx9PreThirdPartyCaptureTest, SnapshotGeometryIsBounded) {
    EXPECT_FALSE(policy::IsSnapshotGeometrySupported(0, 1080));
    EXPECT_FALSE(policy::IsSnapshotGeometrySupported(1920, 0));
    EXPECT_TRUE(policy::IsSnapshotGeometrySupported(1920, 1080));
    EXPECT_TRUE(policy::IsSnapshotGeometrySupported(policy::kMaxSnapshotDimension, policy::kMaxSnapshotDimension));
    EXPECT_FALSE(policy::IsSnapshotGeometrySupported(policy::kMaxSnapshotDimension + 1, 1080));
}

TEST(Dx9PreThirdPartyCaptureTest, OnlyALeadingJumpCountsAsAnExternalEndSceneHook) {
    EXPECT_TRUE(policy::IsExternalInlineJump(0xE9, 0x00));
    EXPECT_TRUE(policy::IsExternalInlineJump(0xFF, 0x25));
    EXPECT_FALSE(policy::IsExternalInlineJump(0xFF, 0x00));
    EXPECT_FALSE(policy::IsExternalInlineJump(0x8B, 0xFF));
}

// The deferral into the nested EndScene is where CE's own overlay is drawn. With
// both options at their default the answer must be the pre-existing ordering,
// whatever the frame looks like.
TEST(Dx9PreThirdPartyCaptureTest, DeferralIsTheStatusQuoOnTheDefaultConfiguration) {
    policy::DeferredCaptureAllowance allowance;
    EXPECT_TRUE(policy::AllowDeferredCaptureToPresentEndScene(true, allowance));
    EXPECT_TRUE(policy::AllowDeferredScreenshotToPresentEndScene(true, allowance));
    EXPECT_FALSE(policy::AllowDeferredCaptureToPresentEndScene(false, allowance));
    EXPECT_FALSE(policy::AllowDeferredScreenshotToPresentEndScene(false, allowance));

    allowance.thirdPartyOverlayPresent = true;
    allowance.captureIncludesCeOverlay = false;
    EXPECT_TRUE(policy::AllowDeferredCaptureToPresentEndScene(true, allowance));
    EXPECT_TRUE(policy::AllowDeferredScreenshotToPresentEndScene(true, allowance));
}

// The regression this encodes: an exclusion switched on with nothing to exclude
// dropped CE's own overlay from the recording, because the deferral that draws it
// was vetoed for the whole session.
TEST(Dx9PreThirdPartyCaptureTest, AnExclusionWithNothingToExcludeKeepsTheDeferral) {
    policy::DeferredCaptureAllowance allowance;
    allowance.captureIncludesThirdPartyOverlays = false;
    allowance.captureIncludesCeOverlay = true;
    allowance.thirdPartyOverlayPresent = false;
    EXPECT_TRUE(policy::AllowDeferredCaptureToPresentEndScene(true, allowance));
    EXPECT_TRUE(policy::AllowDeferredScreenshotToPresentEndScene(true, allowance));
}

// A loaded (or already drawn) third-party overlay is what the eager pre-Present
// copy exists for: the deferral would publish its pixels.
TEST(Dx9PreThirdPartyCaptureTest, AThirdPartyOverlayVetoesTheDeferralWhenPixelsAreExcluded) {
    policy::DeferredCaptureAllowance allowance;
    allowance.captureIncludesThirdPartyOverlays = false;
    allowance.captureIncludesCeOverlay = true;
    allowance.thirdPartyOverlayPresent = true;
    EXPECT_FALSE(policy::AllowDeferredCaptureToPresentEndScene(true, allowance));
    EXPECT_FALSE(policy::AllowDeferredScreenshotToPresentEndScene(true, allowance));
}

// A consumer that asked CE's overlay out of its image cannot use the scene the
// deferral waits for, so that consumer never defers.
TEST(Dx9PreThirdPartyCaptureTest, AConsumerThatExcludesCeOverlayNeverDefers) {
    policy::DeferredCaptureAllowance allowance;
    allowance.captureIncludesThirdPartyOverlays = false;
    allowance.captureIncludesCeOverlay = false;
    allowance.thirdPartyOverlayPresent = false;
    EXPECT_FALSE(policy::AllowDeferredCaptureToPresentEndScene(true, allowance));
    EXPECT_FALSE(policy::AllowDeferredScreenshotToPresentEndScene(true, allowance));
}

// The two options are independent: a recording that excludes third-party pixels
// must not drag the screenshot, which still wants them, out of its deferral.
TEST(Dx9PreThirdPartyCaptureTest, EachConsumerResolvesItsOwnDeferralOption) {
    policy::DeferredCaptureAllowance videoExcludes;
    videoExcludes.captureIncludesThirdPartyOverlays = false;
    videoExcludes.captureIncludesCeOverlay = true;
    videoExcludes.thirdPartyOverlayPresent = true;
    EXPECT_FALSE(policy::AllowDeferredCaptureToPresentEndScene(true, videoExcludes));

    policy::DeferredCaptureAllowance screenshotIncludes;
    screenshotIncludes.captureIncludesThirdPartyOverlays = true;
    screenshotIncludes.captureIncludesCeOverlay = true;
    screenshotIncludes.thirdPartyOverlayPresent = true;
    EXPECT_TRUE(policy::AllowDeferredScreenshotToPresentEndScene(true, screenshotIncludes));
}

// The classifier cannot read the caller itself: a helper's return address is the
// detour that called it, which never belongs to an overlay module.
TEST(Dx9PreThirdPartyCaptureSourceTest, TheDetourReadsItsOwnReturnAddressForTheClassifier) {
    namespace fs = std::filesystem;
    const std::string unit = ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" /
                                                       "dx9_pre_third_party_capture.cpp");
    ASSERT_FALSE(unit.empty());
    const std::string detour = FunctionBody(unit, "HRESULT STDMETHODCALLTYPE DetourBeginScene(");
    ASSERT_FALSE(detour.empty());
    EXPECT_NE(detour.find("CE_DX9_PRE_CAPTURE_RETURN_ADDRESS()"), std::string::npos);
    EXPECT_NE(detour.find("HandleBeginScene(device, callerReturnAddress)"), std::string::npos);

    const std::string helper = FunctionBody(unit, "void HandleBeginScene(");
    ASSERT_FALSE(helper.empty());
    EXPECT_NE(helper.find("const void* callerReturnAddress"), std::string::npos);
    EXPECT_EQ(helper.find("CE_DX9_PRE_CAPTURE_RETURN_ADDRESS()"), std::string::npos);
}

// The latch has to be read before the release that used to clear it, and that
// release must ask for the latch to be kept.
TEST(Dx9PreThirdPartyCaptureSourceTest, TheEnsurePathReadsTheFailureLatchBeforeReleasing) {
    namespace fs = std::filesystem;
    const std::string unit = ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" /
                                                       "dx9_pre_third_party_capture.cpp");
    ASSERT_FALSE(unit.empty());
    const std::string ensure = FunctionBody(unit, "bool EnsureSnapshotSurface(");
    ASSERT_FALSE(ensure.empty());
    const size_t blocks = ensure.find("g_snapshotCreationFailure.Blocks(device)");
    const size_t release = ensure.find("ReleaseSnapshotSurface(false)");
    ASSERT_NE(blocks, std::string::npos);
    ASSERT_NE(release, std::string::npos);
    EXPECT_LT(blocks, release);

    const std::string releaseBody = FunctionBody(unit, "void ReleaseSnapshotSurface(bool clearFailureLatch)");
    ASSERT_FALSE(releaseBody.empty());
    EXPECT_NE(releaseBody.find("if (clearFailureLatch)"), std::string::npos);
    EXPECT_NE(releaseBody.find("g_snapshotCreationFailure.Clear()"), std::string::npos);
}

TEST(Dx9PreThirdPartyCaptureSourceTest, ThePresentSitePlansWithTheSharedPolicy) {
    namespace fs = std::filesystem;
    const std::string present = ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" /
                                                          "dx9_hook_present.cpp");
    ASSERT_FALSE(present.empty());
    EXPECT_NE(present.find("ce::third_party_capture::PlanPresentSite("), std::string::npos);
    EXPECT_NE(present.find("presentSource.videoSurface"), std::string::npos);
    EXPECT_NE(present.find("presentSource.screenshotSurface"), std::string::npos);
}

// An offscreen render-to-texture bound when an overlay calls BeginScene must never
// be captured as the game's frame.
TEST(Dx9PreThirdPartyCaptureSourceTest, TopologyAReadsTheSwapChainBackBufferFirst) {
    namespace fs = std::filesystem;
    const std::string unit = ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" /
                                                       "dx9_pre_third_party_capture.cpp");
    ASSERT_FALSE(unit.empty());
    const std::string acquire = FunctionBody(unit, "bool AcquireBackBufferForCapture(");
    ASSERT_FALSE(acquire.empty());
    const size_t backBuffer = acquire.find("GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO");
    const size_t bound = acquire.find("GetRenderTarget(0, out)");
    ASSERT_NE(backBuffer, std::string::npos);
    ASSERT_NE(bound, std::string::npos);
    EXPECT_LT(backBuffer, bound);

    const std::string handle = FunctionBody(unit, "void HandleBeginScene(");
    ASSERT_FALSE(handle.empty());
    EXPECT_NE(handle.find("AcquireBackBufferForCapture(device, &source)"), std::string::npos);
}

// The two calls bracket CE's own overlay draw, so both have to be told the same
// thing about that draw. Passing "nothing is pending" to the second call asks the
// plan for the image from before a draw that has already happened: neither call
// then samples, and the frame keeps exactly the third-party pixels the exclusion
// was configured to remove.
TEST(Dx9PreThirdPartyCaptureSourceTest, BothEndSceneCallsShareOneStillPendingAnswer) {
    namespace fs = std::filesystem;
    const std::string detours =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" / "dx9_hook_state_detours.cpp");
    ASSERT_FALSE(detours.empty());
    const std::string endScene = FunctionBody(detours, "HRESULT STDMETHODCALLTYPE DetourEndScene(");
    ASSERT_FALSE(endScene.empty());

    // One frame-level answer, derived from the draw that is still ahead.
    EXPECT_NE(endScene.find("const bool ceOverlayStillPending = ceOverlayWillDrawHere;"), std::string::npos);

    size_t calls = 0;
    for (size_t pos = endScene.find("HandleEndSceneBeforeForward("); pos != std::string::npos;
         pos = endScene.find("HandleEndSceneBeforeForward(", pos + 1)) {
        ++calls;
        const size_t callEnd = endScene.find(");", pos);
        ASSERT_NE(callEnd, std::string::npos);
        const std::string call = endScene.substr(pos, callEnd - pos);
        EXPECT_NE(call.find("ceOverlayStillPending"), std::string::npos) << "call " << calls;
        EXPECT_EQ(call.find(", false"), std::string::npos) << "call " << calls;
        EXPECT_EQ(call.find(", true"), std::string::npos) << "call " << calls;
    }
    EXPECT_EQ(calls, 2u);

    // The second call is the one after CE's own overlay draw, and CE's draw sits
    // between the two.
    const size_t first = endScene.find("HandleEndSceneBeforeForward(");
    const size_t draw = endScene.find("DrawDX9Overlay(device);", first);
    const size_t second = endScene.find("HandleEndSceneBeforeForward(", first + 1);
    ASSERT_NE(draw, std::string::npos);
    ASSERT_NE(second, std::string::npos);
    EXPECT_LT(first, draw);
    EXPECT_LT(draw, second);
}

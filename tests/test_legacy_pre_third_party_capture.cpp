#include <gtest/gtest.h>

#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

#include "hook/d3d8/dx8_pre_third_party_capture_policy.h"
#include "hook/ddraw/ddraw_pre_third_party_capture_policy.h"
#include "hook/opengl/opengl_pre_third_party_capture_policy.h"

// Pure policy and state helpers of the third-party overlay capture exclusion for
// D3D8, DirectDraw (legacy D3D6/D3D7) and OpenGL. The interception points, the
// install steps and the capture transports need the hook DLL, a device and a GL
// context; what has to be provable without them is the ordering: default
// configuration untouched, exclusion never capturing after an overlay drew, and
// never copying one frame twice.

namespace tpc = ce::third_party_capture;
namespace dx8 = ce::dx8_pre_third_party;
namespace ddraw = ce::ddraw_pre_third_party;
namespace gl = ce::opengl_pre_third_party;

namespace {

// A frame that has not been copied yet.
tpc::FrameCaptureState CleanFrame() {
    tpc::FrameCaptureState state;
    return state;
}

}  // namespace

TEST(Dx8PreThirdPartyCaptureTest, DefaultConfigurationKeepsTheStatusQuoOrdering) {
    // Recording with CE's overlay inside the copy: the front buffer after the
    // forwarded Present, exactly as before the exclusion existed.
    const auto plan = dx8::PlanPresentCapture(true, true, true, true, false);
    EXPECT_EQ(plan.order, dx8::PresentCaptureOrder::AfterPresent);
    EXPECT_TRUE(plan.useFrontBuffer);
}

TEST(Dx8PreThirdPartyCaptureTest, DefaultConfigurationStillCopiesBeforeAnExcludedOwnOverlay) {
    const auto plan = dx8::PlanPresentCapture(true, true, false, true, false);
    EXPECT_EQ(plan.order, dx8::PresentCaptureOrder::BeforeOverlayDraw);
    EXPECT_FALSE(plan.useFrontBuffer);
}

TEST(Dx8PreThirdPartyCaptureTest, ExclusionNeverCopiesAfterTheForwardedPresent) {
    const auto plan = dx8::PlanPresentCapture(true, true, true, false, false);
    EXPECT_EQ(plan.order, dx8::PresentCaptureOrder::AfterOverlayDrawBeforePresent);
    EXPECT_FALSE(plan.useFrontBuffer);

    const auto ownOverlayExcluded = dx8::PlanPresentCapture(true, true, false, false, false);
    EXPECT_EQ(ownOverlayExcluded.order, dx8::PresentCaptureOrder::BeforeOverlayDraw);
    EXPECT_FALSE(ownOverlayExcluded.useFrontBuffer);
}

TEST(Dx8PreThirdPartyCaptureTest, ACopyTakenBeforeAnOverlayDrewIsNotRepeated) {
    const auto plan = dx8::PlanPresentCapture(true, true, true, false, true);
    EXPECT_EQ(plan.order, dx8::PresentCaptureOrder::None);
    EXPECT_FALSE(plan.useFrontBuffer);
}

TEST(Dx8PreThirdPartyCaptureTest, NothingIsPlannedWhileNotRecording) {
    EXPECT_EQ(dx8::PlanPresentCapture(false, true, true, false, false).order, dx8::PresentCaptureOrder::None);
    EXPECT_EQ(dx8::PlanPresentCapture(false, true, true, false, true, true).order, dx8::PresentCaptureOrder::None);
}

TEST(Dx8PreThirdPartyCaptureTest, ARecordingThatIncludesCeOverlayHoldsTheCleanBackBufferForIt) {
    EXPECT_TRUE(dx8::HoldForCeOverlayAtBeginScene(/*ceOverlayShown=*/true, /*captureIncludeOverlay=*/true));
    // Excluded or hidden: the copy at the BeginScene is the right image already.
    EXPECT_FALSE(dx8::HoldForCeOverlayAtBeginScene(true, false));
    EXPECT_FALSE(dx8::HoldForCeOverlayAtBeginScene(false, true));
}

TEST(Dx8PreThirdPartyCaptureTest, AHeldCopyIsReadAfterCeOverlayInsteadOfTheBackBuffer) {
    // The BeginScene marks the frame copied as well, so no second overlay copies it again.
    const auto plan = dx8::PlanPresentCapture(true, true, true, false, /*alreadyCapturedBeforeOverlay=*/true,
                                              /*heldForCeOverlay=*/true);
    EXPECT_EQ(plan.order, dx8::PresentCaptureOrder::AfterOverlayDrawBeforePresent);
    EXPECT_TRUE(plan.useHeldCopy);
    EXPECT_FALSE(plan.useFrontBuffer);

    // CE's overlay switched off between the BeginScene and the Present: still the held clean frame.
    const auto hidden = dx8::PlanPresentCapture(true, false, true, false, true, true);
    EXPECT_EQ(hidden.order, dx8::PresentCaptureOrder::AfterOverlayDrawBeforePresent);
    EXPECT_TRUE(hidden.useHeldCopy);

    EXPECT_FALSE(dx8::PlanPresentCapture(true, true, true, false, false).useHeldCopy);
}

TEST(Dx8PreThirdPartyCaptureTest, ExclusionIsOnlyConfiguredWhenTheOptionIsOff) {
    EXPECT_FALSE(dx8::ExclusionConfigured(true));
    EXPECT_TRUE(dx8::ExclusionConfigured(false));
    EXPECT_EQ(dx8::kBeginSceneVTableSlot, 34u);
}

TEST(Dx8PreThirdPartyCaptureTest, OnlyAThirdPartyOverlaySceneInterruptsForACleanCopy) {
    tpc::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = true;
    const tpc::FrameCaptureState frame = CleanFrame();
    EXPECT_TRUE(dx8::ShouldCaptureAtBeginScene(demand, frame, true, false));
    // The application's own scene is not an overlay draw.
    EXPECT_FALSE(dx8::ShouldCaptureAtBeginScene(demand, frame, false, false));
    // Shutting down, or nothing demanded: status quo.
    EXPECT_FALSE(dx8::ShouldCaptureAtBeginScene(demand, frame, true, true));
    tpc::CaptureExclusionDemand noVideo{};
    EXPECT_FALSE(dx8::ShouldCaptureAtBeginScene(noVideo, frame, true, false));
}

TEST(Dx8PreThirdPartyCaptureTest, ASecondOverlaySceneInTheSameFrameCopiesNothing) {
    const tpc::PreOverlayTriggerPlan first = tpc::PlanPreOverlayTrigger(
        tpc::CaptureExclusionDemand{true, false}, CleanFrame(), 0, true, false, false);
    EXPECT_TRUE(first.triggerVideoCapture);

    tpc::FrameCaptureState copied = CleanFrame();
    tpc::NotePreThirdPartyVideoCaptured(copied);
    EXPECT_FALSE(dx8::ShouldCaptureAtBeginScene(tpc::CaptureExclusionDemand{true, false}, copied, true, false));
}

// The presentation site consumes the marker a pre-overlay copy left in the
// frame and drops it when that presentation ends, so it has to read first. A
// reset ordered before the read always answers "nothing copied", which plans a
// second capture of a frame the overlay has already drawn into.
TEST(Dx8PreThirdPartyCaptureTest, TheFrameMarkerIsReadBeforeTheFrameIsDropped) {
    tpc::FrameCaptureState frame = CleanFrame();
    EXPECT_FALSE(dx8::CapturedBeforeOverlayInFrame(frame));

    tpc::NotePreThirdPartyVideoCaptured(frame);
    EXPECT_TRUE(dx8::CapturedBeforeOverlayInFrame(frame));

    frame.Reset();
    EXPECT_FALSE(dx8::CapturedBeforeOverlayInFrame(frame))
        << "a marker that outlives its presentation suppresses every later frame";
}

// CE's Present can run before an overlay's Present detour, which then begins its
// own scene from inside the forwarded call: CE's overlay is already in the
// buffer there, so that BeginScene owns no clean moment.
TEST(Dx8PreThirdPartyCaptureTest, ABeginSceneInsideTheForwardedPresentCopiesNothing) {
    const tpc::CaptureExclusionDemand video{true, false};
    const tpc::FrameCaptureState clean = CleanFrame();
    EXPECT_TRUE(dx8::BeginSceneMayCopy(video, clean, false, true, false));
    EXPECT_FALSE(dx8::BeginSceneMayCopy(video, clean, true, true, false));

    // The other gates still apply inside and outside the forwarded call.
    EXPECT_FALSE(dx8::BeginSceneMayCopy(video, clean, false, false, false));
    EXPECT_FALSE(dx8::BeginSceneMayCopy(tpc::CaptureExclusionDemand{}, clean, false, true, false));
    EXPECT_FALSE(dx8::BeginSceneMayCopy(video, clean, false, true, true));
    tpc::FrameCaptureState copied = CleanFrame();
    tpc::NotePreThirdPartyVideoCaptured(copied);
    EXPECT_FALSE(dx8::BeginSceneMayCopy(video, copied, false, true, false));
}

TEST(DDrawPreThirdPartyCaptureTest, DefaultConfigurationKeepsTheStatusQuoReadPhase) {
    for (bool showOverlay : {false, true}) {
        for (bool includeOverlay : {false, true}) {
            for (bool thirdPartyMayHaveDrawn : {false, true}) {
                const auto expected =
                    ce::ddraw_present_policy::SelectOverlayReadPhase(true, showOverlay, includeOverlay);
                EXPECT_EQ(ddraw::SelectCapturePhase(true, showOverlay, includeOverlay, true, thirdPartyMayHaveDrawn),
                          expected);
            }
        }
    }
}

TEST(DDrawPreThirdPartyCaptureTest, ExclusionReadsTheApplicationPixelsOnly) {
    // The composite restores CE's own pixels first, so a pre-overlay draw is the
    // only read that cannot contain a co-resident overlay - and a consumer that
    // excludes CE's own overlay always needs it.
    EXPECT_EQ(ddraw::SelectCapturePhase(true, true, false, false, false),
              ce::ddraw_present_policy::OverlayReadPhase::BeforeOverlay);
    EXPECT_EQ(ddraw::SelectCapturePhase(true, false, false, false, true),
              ce::ddraw_present_policy::OverlayReadPhase::BeforeOverlay);
    EXPECT_EQ(ddraw::SelectCapturePhase(false, true, true, false, false),
              ce::ddraw_present_policy::OverlayReadPhase::None);
}

// An overlay-including consumer is served by the status-quo phase as long as the
// frame may still be the application's own: forcing the pre-overlay read there
// dropped CE's overlay from a recording that asked for it, which is a missing
// overlay rather than an excluded one.
TEST(DDrawPreThirdPartyCaptureTest, AnOverlayIncludingConsumerKeepsCeOverlayWhenNothingThirdPartyDrew) {
    EXPECT_EQ(ddraw::SelectCapturePhase(true, true, true, false, false),
              ce::ddraw_present_policy::OverlayReadPhase::AfterOverlay);
    // Once another overlay had the chance to draw, the frame cannot prove itself
    // clean, so the same consumer falls back to the application's pixels.
    EXPECT_EQ(ddraw::SelectCapturePhase(true, true, true, false, true),
              ce::ddraw_present_policy::OverlayReadPhase::BeforeOverlay);
    // Without CE's overlay on screen there is nothing to include either way.
    EXPECT_EQ(ddraw::SelectCapturePhase(true, false, true, false, false),
              ce::ddraw_present_policy::OverlayReadPhase::BeforeOverlay);
    EXPECT_EQ(ddraw::SelectCapturePhase(true, false, true, false, true),
              ce::ddraw_present_policy::OverlayReadPhase::BeforeOverlay);
}

TEST(DDrawPreThirdPartyCaptureTest, EachEndSceneReadPointServesItsOwnConsumers) {
    tpc::CaptureExclusionDemand full{};
    full.videoNeedsPreThirdPartyCapture = true;
    full.screenshotNeedsPreThirdPartyCapture = true;

    // Records without CE's own overlay, screenshots with it.
    const auto before = ddraw::SelectEndSceneDemand(full, false, true, true);
    EXPECT_TRUE(before.videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(before.screenshotNeedsPreThirdPartyCapture);

    const auto after = ddraw::SelectEndSceneDemand(full, false, true, false);
    EXPECT_FALSE(after.videoNeedsPreThirdPartyCapture);
    EXPECT_TRUE(after.screenshotNeedsPreThirdPartyCapture);
}

TEST(DDrawPreThirdPartyCaptureTest, BothEndScenePointsCanHaveNothingToDo) {
    const auto selected = ddraw::SelectEndSceneDemand(tpc::CaptureExclusionDemand{false, false}, true, true, true);
    EXPECT_FALSE(selected.AnyNeeded());
}

// The read point after CE's own overlay only exists once that overlay drew: with
// application pixels only it must stay quiet, or an overlay-including consumer
// would record a frame without the overlay it asked for, and the presentation
// site's reversible composite - which restores the overlay first - never runs.
TEST(DDrawPreThirdPartyCaptureTest, TheAfterOverlayReadPointNeedsTheOverlayToHaveDrawn) {
    EXPECT_TRUE(ddraw::EndScenePointApplies(false, false)) << "the application-only point never needs the overlay";
    EXPECT_TRUE(ddraw::EndScenePointApplies(false, true));
    EXPECT_TRUE(ddraw::EndScenePointApplies(true, true));
    EXPECT_FALSE(ddraw::EndScenePointApplies(true, false));

    // Skipping the point must not drop the frame: the presentation site's phase
    // for the same configuration still carries the consumer, which is why the
    // remaining-work flag there is driven by the frame marker and not by
    // "this EndScene interruption ran".
    EXPECT_NE(ddraw::SelectCapturePhase(true, true, true, false, false),
              ce::ddraw_present_policy::OverlayReadPhase::None);
}

TEST(DDrawPreThirdPartyCaptureTest, InlineJumpShapesAreRecognized) {
    const uint8_t relativeJump[] = {0xE9, 0x10, 0x00, 0x00, 0x00};
    EXPECT_TRUE(ddraw::HasInlineJump(relativeJump, sizeof(relativeJump)));

    const uint8_t indirectJump[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    EXPECT_TRUE(ddraw::HasInlineJump(indirectJump, sizeof(indirectJump)));

    const uint8_t pushRet[] = {0x68, 0x78, 0x56, 0x34, 0x12, 0xC3};
    EXPECT_TRUE(ddraw::HasInlineJump(pushRet, sizeof(pushRet)));

    // An indirect call, a plain prologue and a truncated jump are not entry
    // patches: treating them as one would read a frame on every EndScene.
    const uint8_t indirectCall[] = {0xFF, 0x15, 0x00, 0x00, 0x00, 0x00};
    EXPECT_FALSE(ddraw::HasInlineJump(indirectCall, sizeof(indirectCall)));
    const uint8_t prologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10};
    EXPECT_FALSE(ddraw::HasInlineJump(prologue, sizeof(prologue)));
    EXPECT_FALSE(ddraw::HasInlineJump(relativeJump, 3));
    EXPECT_FALSE(ddraw::HasInlineJump(nullptr, 0));
}

TEST(DDrawPreThirdPartyCaptureTest, InlineJumpTargetsAreResolvedFromTheEntryAddress) {
    const uint8_t forward[] = {0xE9, 0x10, 0x00, 0x00, 0x00};
    const uintptr_t base = 0x1000;
    EXPECT_EQ(ddraw::ResolveInlineJumpTarget(forward, sizeof(forward), reinterpret_cast<const void*>(base)),
              base + 5u + 0x10u);

    const uint8_t backward[] = {0xE9, 0xF0, 0xFF, 0xFF, 0xFF};
    EXPECT_EQ(ddraw::ResolveInlineJumpTarget(backward, sizeof(backward), reinterpret_cast<const void*>(base)),
              base + 5u - 0x10u);

    // The x86 push/ret shape carries its target inline.
    const uint8_t pushRet[] = {0x68, 0x78, 0x56, 0x34, 0x12, 0xC3};
    EXPECT_EQ(ddraw::ResolveInlineJumpTarget(pushRet, sizeof(pushRet), reinterpret_cast<const void*>(base)),
              static_cast<uintptr_t>(0x12345678u));

    // FF 25 has no inline-resolvable target; its reader dereferences the slot.
    const uint8_t indirectJump[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    EXPECT_EQ(ddraw::ResolveInlineJumpTarget(indirectJump, sizeof(indirectJump), reinterpret_cast<const void*>(base)),
              0u);
    EXPECT_EQ(ddraw::ResolveInlineJumpTarget(forward, sizeof(forward), nullptr), 0u);
}

// `FF 25 disp32` means two different things: RIP-relative to the end of the
// instruction on x64, an absolute slot address on x86. Applying the x64 math
// unconditionally dereferences a near-null address on x86, and the classifier
// then blames whatever that garbage pointer resolves to.
TEST(DDrawPreThirdPartyCaptureTest, TheIndirectSlotAddressFollowsTheInstructionEncoding) {
    const uint8_t indirectJump[] = {0xFF, 0x25, 0x10, 0x00, 0x00, 0x00};
    const uintptr_t base = 0x1000;
    const auto entry = reinterpret_cast<const void*>(base);
#if defined(_WIN64)
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(indirectJump, sizeof(indirectJump), entry), base + 6u + 0x10u);
    // A backward displacement is still a slot inside the module on x64.
    const uint8_t backward[] = {0xFF, 0x25, 0xF0, 0xFF, 0xFF, 0xFF};
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(backward, sizeof(backward), entry), base + 6u - 0x10u);
#else
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(indirectJump, sizeof(indirectJump), entry),
              static_cast<uintptr_t>(0x10u));
#endif
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(indirectJump, sizeof(indirectJump), nullptr), 0u);

    // Only the FF 25 shape resolves to a slot, and only with all six bytes.
    const uint8_t indirectCall[] = {0xFF, 0x15, 0x10, 0x00, 0x00, 0x00};
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(indirectCall, sizeof(indirectCall), entry), 0u);
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(indirectJump, 5, entry), 0u);
    EXPECT_EQ(ddraw::ResolveIndirectSlotAddress(nullptr, 0, entry), 0u);
}

TEST(DDrawPreThirdPartyCaptureTest, EndSceneInterruptionNeedsADemandAndAnotherDrawer) {
    const tpc::CaptureExclusionDemand video{true, false};
    const tpc::FrameCaptureState frame = CleanFrame();
    // Another overlay draws below CE in this entry.
    EXPECT_TRUE(ddraw::PlanEndSceneInterruption(video, frame, 0, true, false, false).triggerVideoCapture);
    EXPECT_TRUE(ddraw::PlanEndSceneInterruption(video, frame, 0, false, true, false).triggerVideoCapture);
    // Nothing demands a copy, nobody draws below CE, or the frame is already done.
    EXPECT_FALSE(
        ddraw::PlanEndSceneInterruption(tpc::CaptureExclusionDemand{}, frame, 0, true, true, false).AnyWork());
    EXPECT_FALSE(ddraw::PlanEndSceneInterruption(video, frame, 0, false, false, false).AnyWork());
    EXPECT_FALSE(ddraw::PlanEndSceneInterruption(video, frame, 0, true, false, true).AnyWork());

    tpc::FrameCaptureState copied = CleanFrame();
    tpc::NotePreThirdPartyVideoCaptured(copied);
    EXPECT_FALSE(ddraw::PlanEndSceneInterruption(video, copied, 0, true, true, false).AnyWork());
}

TEST(DDrawPreThirdPartyCaptureTest, EndSceneScreenshotNeedsAPendingRequest) {
    const tpc::CaptureExclusionDemand screenshotOnly{false, true};
    const tpc::FrameCaptureState frame = CleanFrame();
    EXPECT_TRUE(ddraw::PlanEndSceneInterruption(screenshotOnly, frame, 42, true, false, false).triggerScreenshot);
    EXPECT_FALSE(ddraw::PlanEndSceneInterruption(screenshotOnly, frame, 0, true, false, false).AnyWork());
}

TEST(OpenGLPreThirdPartyCaptureTest, DemandFollowsTheConfiguredConsumers) {
    EXPECT_TRUE(gl::SelectDemand(true, false, false, true).videoNeedsPreThirdPartyCapture);
    EXPECT_FALSE(gl::SelectDemand(false, false, false, true).videoNeedsPreThirdPartyCapture);
    EXPECT_TRUE(gl::SelectDemand(false, true, true, false).screenshotNeedsPreThirdPartyCapture);
    EXPECT_FALSE(gl::SelectDemand(false, false, true, false).screenshotNeedsPreThirdPartyCapture);
}

TEST(OpenGLPreThirdPartyCaptureTest, DefaultConfigurationNeverInterrupts) {
    // One relaxed load decides this in the hook; here it is the policy itself.
    EXPECT_FALSE(gl::InterruptEligible(false, false, 0, false, true));
}

// Answering "who called" walks module ranges, so a frame no consumer asked for
// has to be refused before that: the demand predicate is the gate the
// interception reads first, and this is every combination it can see.
TEST(OpenGLPreThirdPartyCaptureTest, TheCallerIsOnlyClassifiedWhenAConsumerAskedForTheFrame) {
    EXPECT_TRUE(gl::DemandActive(tpc::CaptureExclusionDemand{true, false}));
    EXPECT_TRUE(gl::DemandActive(tpc::CaptureExclusionDemand{false, true}));
    EXPECT_TRUE(gl::DemandActive(tpc::CaptureExclusionDemand{true, true}));
    EXPECT_FALSE(gl::DemandActive(tpc::CaptureExclusionDemand{false, false}));
}

// glViewport/glPushAttrib stay literally unhooked while both options are default:
// the interception is only patched once the exclusion is configured, and once
// per process even if the option is switched off and on again.
TEST(OpenGLPreThirdPartyCaptureTest, OverlayHooksAreArmedOnlyForAConfiguredExclusionAndOnlyOnce) {
    EXPECT_FALSE(gl::ShouldArmOverlayHooks(false, false)) << "the default configuration patches nothing";
    EXPECT_TRUE(gl::ShouldArmOverlayHooks(true, false));
    EXPECT_FALSE(gl::ShouldArmOverlayHooks(true, true)) << "one failed install never retries per frame";
    EXPECT_FALSE(gl::ShouldArmOverlayHooks(false, true));
}

TEST(OpenGLPreThirdPartyCaptureTest, InterruptionNeedsAnOverlayCallOutsideTheSwap) {
    EXPECT_TRUE(gl::InterruptEligible(true, false, 0, false, true));
    // CE's own overlay draw and the swap site already copied the clean frame.
    EXPECT_FALSE(gl::InterruptEligible(true, true, 0, false, true));
    EXPECT_FALSE(gl::InterruptEligible(true, false, 1, false, true));
    EXPECT_FALSE(gl::InterruptEligible(true, false, 0, true, true));
    // The application's own viewport/bind calls are not overlay draws.
    EXPECT_FALSE(gl::InterruptEligible(true, false, 0, false, false));
}

TEST(OpenGLPreThirdPartyCaptureTest, SwapSiteSkipsWhatWasAlreadyCopied) {
    tpc::FrameCaptureState frame = CleanFrame();
    frame.preThirdPartyVideoCaptured = true;
    frame.preThirdPartyScreenshotCaptured = true;
    frame.preThirdPartyScreenshotRequestId = 7;

    const tpc::PresentSitePlan plan = tpc::PlanPresentSite(true, true, 7, frame);
    EXPECT_FALSE(gl::ShouldRunSwapCapture(plan, false));
    EXPECT_FALSE(gl::ShouldRunSwapScreenshot(plan));

    // A legacy context has no FBO capture path at all.
    const tpc::PresentSitePlan recording = tpc::PlanPresentSite(true, false, 0, CleanFrame());
    EXPECT_TRUE(gl::ShouldRunSwapCapture(recording, false));
    EXPECT_FALSE(gl::ShouldRunSwapCapture(recording, true));
}

TEST(OpenGLPreThirdPartyCaptureTest, OnlyTheFirstOverlayDrawOfAFrameIsInterrupted) {
    const tpc::CaptureExclusionDemand video{true, false};
    tpc::FrameCaptureState frame = CleanFrame();
    EXPECT_TRUE(gl::PlanInterruption(video, frame, 0, true).triggerVideoCapture);
    // Before anything was copied an ineligible caller copies nothing; once one
    // copy happened, every later draw in the frame sees it and stays quiet.
    EXPECT_FALSE(gl::PlanInterruption(video, frame, 0, false).AnyWork());
    tpc::NotePreThirdPartyVideoCaptured(frame);
    EXPECT_FALSE(gl::PlanInterruption(video, frame, 0, true).AnyWork());
}

TEST(OpenGLPreThirdPartyCaptureTest, AScreenshotCannotBeMarkedAsIncludedTwice) {
    tpc::FrameCaptureState frame = CleanFrame();
    tpc::NotePreThirdPartyScreenshotCaptured(frame, 11);
    EXPECT_TRUE(frame.preThirdPartyScreenshotCaptured);
    EXPECT_EQ(frame.preThirdPartyScreenshotRequestId, 11u);
    // A later request id is a new screenshot, not this frame's.
    EXPECT_TRUE(tpc::PlanPresentSite(false, true, 12, frame).runNormalScreenshot);
    EXPECT_FALSE(tpc::PlanPresentSite(false, true, 11, frame).runNormalScreenshot);
}

namespace {

gl::HoldInputs GlRecordingWithCeOverlayAhead() {
    gl::HoldInputs in;
    in.videoDue = true;
    in.ceOverlayShown = true;
    in.videoIncludesCeOverlay = true;
    in.screenshotIncludesCeOverlay = true;
    return in;
}

}  // namespace

TEST(OpenGLPreThirdPartyCaptureTest, AConsumerThatIncludesCeOverlayHoldsTheCleanFrameForIt) {
    gl::HoldInputs in = GlRecordingWithCeOverlayAhead();
    in.screenshotDue = true;
    const gl::HoldPlan plan = gl::PlanHold(in);
    EXPECT_TRUE(plan.video);
    EXPECT_TRUE(plan.screenshot);

    // A consumer that excludes CE's overlay copies at the overlay's call, as before.
    in.screenshotIncludesCeOverlay = false;
    EXPECT_TRUE(gl::PlanHold(in).video);
    EXPECT_FALSE(gl::PlanHold(in).screenshot);
}

TEST(OpenGLPreThirdPartyCaptureTest, NothingIsHeldWhileCeOverlayIsHiddenOrOnALegacyContext) {
    gl::HoldInputs hidden = GlRecordingWithCeOverlayAhead();
    hidden.ceOverlayShown = false;
    EXPECT_FALSE(gl::PlanHold(hidden).Any());

    // A GL2 context has no framebuffer object to hold the frame in.
    gl::HoldInputs legacy = GlRecordingWithCeOverlayAhead();
    legacy.legacyContext = true;
    EXPECT_FALSE(gl::PlanHold(legacy).Any());

    gl::HoldInputs nothingDue = GlRecordingWithCeOverlayAhead();
    nothingDue.videoDue = false;
    EXPECT_FALSE(gl::PlanHold(nothingDue).Any());
}

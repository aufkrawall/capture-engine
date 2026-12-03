#include <gtest/gtest.h>

#include "hook/vulkan_layer/vulkan_held_clean_frame_policy.h"

namespace {

using ce::vulkan_held_clean_frame::HoldInputs;
using ce::vulkan_held_clean_frame::HoldPlan;
using ce::vulkan_held_clean_frame::PlanHold;
using ce::vulkan_held_clean_frame::PlanRelease;
using ce::vulkan_held_clean_frame::ReleaseAction;
using ce::vulkan_held_clean_frame::WithoutOverlayReason;

// RTSS above CE: its OSD submit on the present queue, a recording with CE's overlay in it.
HoldInputs RecordingWithCeOverlay() {
    HoldInputs in;
    in.videoCapture = true;
    in.overlayShown = true;
    in.videoIncludesCeOverlay = true;
    in.screenshotIncludesCeOverlay = true;
    in.submitQueueIsPresentQueue = true;
    in.presentQueueSupportsGraphics = true;
    return in;
}

TEST(VulkanHeldCleanFrame, ARecordingThatIncludesCesOverlayHoldsTheCleanFrameForTheOverlayPass) {
    const HoldPlan plan = PlanHold(RecordingWithCeOverlay());
    EXPECT_TRUE(plan.video);
    EXPECT_FALSE(plan.screenshot);
    EXPECT_TRUE(plan.Any());
}

TEST(VulkanHeldCleanFrame, AScreenshotThatIncludesCesOverlayIsHeldOnItsOwnOption) {
    HoldInputs in = RecordingWithCeOverlay();
    in.videoCapture = false;
    in.screenshot = true;
    const HoldPlan plan = PlanHold(in);
    EXPECT_FALSE(plan.video);
    EXPECT_TRUE(plan.screenshot);

    in.screenshotIncludesCeOverlay = false;
    EXPECT_FALSE(PlanHold(in).Any());
}

TEST(VulkanHeldCleanFrame, AConsumerThatExcludesCesOverlayKeepsItsCopyAtTheSubmit) {
    HoldInputs in = RecordingWithCeOverlay();
    in.screenshot = true;
    in.videoIncludesCeOverlay = false;
    const HoldPlan plan = PlanHold(in);
    EXPECT_FALSE(plan.video);
    EXPECT_TRUE(plan.screenshot);
}

TEST(VulkanHeldCleanFrame, NothingIsHeldWhileCesOverlayIsHidden) {
    HoldInputs in = RecordingWithCeOverlay();
    in.screenshot = true;
    in.overlayShown = false;
    EXPECT_FALSE(PlanHold(in).Any());
}

// The copy, CE's overlay on the holder and the reads stay in one queue's submission order: that order alone keeps
// the next frame's copy behind this frame's reads.
TEST(VulkanHeldCleanFrame, ASubmitOnAnotherQueueThanThePresentsIsNotHeld) {
    HoldInputs in = RecordingWithCeOverlay();
    in.submitQueueIsPresentQueue = false;
    EXPECT_FALSE(PlanHold(in).Any());
}

TEST(VulkanHeldCleanFrame, AComputeOnlyPresentQueueIsNotHeld) {
    HoldInputs in = RecordingWithCeOverlay();
    in.presentQueueSupportsGraphics = false;
    EXPECT_FALSE(PlanHold(in).Any());
}

TEST(VulkanHeldCleanFrame, AFrameThatLostCadenceOrIsThrottledIsNotHeld) {
    HoldInputs in = RecordingWithCeOverlay();
    in.videoCapture = false;
    EXPECT_FALSE(PlanHold(in).Any());
}

TEST(VulkanHeldCleanFrame, ThePresentOfTheHeldImageReadsIt) {
    EXPECT_EQ(PlanRelease(true, 2, 2, true), ReleaseAction::kRead);
}

TEST(VulkanHeldCleanFrame, NothingHeldIsNothingToRelease) {
    EXPECT_EQ(PlanRelease(false, 2, 2, true), ReleaseAction::kNone);
}

TEST(VulkanHeldCleanFrame, AHeldFrameOfAnotherImageOrQueueIsDiscardedNotRecorded) {
    EXPECT_EQ(PlanRelease(true, 1, 2, true), ReleaseAction::kDiscard);
    EXPECT_EQ(PlanRelease(true, 2, 2, false), ReleaseAction::kDiscard);
}

TEST(VulkanHeldCleanFrame, AFrameRecordedWithoutCesOverlaySaysWhy) {
    EXPECT_EQ(WithoutOverlayReason(true, true, true), nullptr);
    ASSERT_NE(WithoutOverlayReason(false, false, false), nullptr);
    ASSERT_NE(WithoutOverlayReason(true, false, false), nullptr);
    ASSERT_NE(WithoutOverlayReason(true, true, false), nullptr);
    EXPECT_STRNE(WithoutOverlayReason(true, false, false), WithoutOverlayReason(true, true, false));
}

}  // namespace

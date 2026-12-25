#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "hook/vulkan_layer/vulkan_pre_third_party_capture.h"
#include "hook/vulkan_layer/vulkan_pre_third_party_capture_gates.h"

namespace {

using ce::third_party_capture::CaptureExclusionDemand;
using ce::third_party_capture::FrameCaptureState;
using ce::third_party_capture::PlanPreOverlayTrigger;
using ce::third_party_capture::PlanPresentSite;
using ce::third_party_capture::PreOverlayTriggerPlan;
using ce::third_party_capture::PresentSitePlan;
using ce::vulkan_pre_third_party::BuildRewrittenWaits;
using ce::vulkan_pre_third_party::ChooseRewriteTarget;
using ce::vulkan_pre_third_party::FinalOutputFrame;
using ce::vulkan_pre_third_party::ForgetDeviceFrameStates;
using ce::vulkan_pre_third_party::FrameStateRegistry;
using ce::vulkan_pre_third_party::GateSemaphoreTable;
using ce::vulkan_pre_third_party::kMaxFrameStates;
using ce::vulkan_pre_third_party::kMaxPendingAcquires;
using ce::vulkan_pre_third_party::kMaxSwapchainImages;
using ce::vulkan_pre_third_party::PlanPreCaptureWork;
using ce::vulkan_pre_third_party::PlanSubmitWaitChain;
using ce::vulkan_pre_third_party::PlanSubmitWaitChainAt;
using ce::vulkan_pre_third_party::PreCaptureWork;
using ce::vulkan_pre_third_party::RecordsTrackerNotification;
using ce::vulkan_pre_third_party::ResolveFinalOutputFrame;
using ce::vulkan_pre_third_party::RewrittenWaitCount;
using ce::vulkan_pre_third_party::SubmitRewriteTarget;
using ce::vulkan_pre_third_party::SubmitWaitChainPlan;
using ce::vulkan_pre_third_party::SwapchainImageTarget;
using ce::vulkan_pre_third_party::TargetTracker;
using ce::vulkan_pre_third_party::TrackerNotification;
using ce::vulkan_pre_third_party::WaitKind;

// The tables never dereference a handle, so a distinct integer per object is
// enough to keep every comparison meaningful.
template <typename Handle>
Handle FakeHandle(uintptr_t value) noexcept {
    return reinterpret_cast<Handle>(value);
}

const VkDevice kDevice = FakeHandle<VkDevice>(0xD0);
const VkDevice kSecondDevice = FakeHandle<VkDevice>(0xD1);
const VkSwapchainKHR kFirstSwapchain = FakeHandle<VkSwapchainKHR>(0x5C1);
const VkSwapchainKHR kSecondSwapchain = FakeHandle<VkSwapchainKHR>(0x5C2);
const VkSemaphore kGate = FakeHandle<VkSemaphore>(0x6A7E);

}  // namespace

// ---------------------------------------------------------------------------
// Semaphore chaining: a binary semaphore may be waited on exactly once
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureSemaphoreChainTest, NoGateLeavesTheSubmitUntouched) {
    const SubmitWaitChainPlan plan = PlanSubmitWaitChain(false, kGate);
    EXPECT_FALSE(plan.rewrite);
    EXPECT_EQ(plan.gate, VK_NULL_HANDLE);

    const WaitKind kinds[2] = {WaitKind::kBinary, WaitKind::kBinary};
    const VkSemaphore waits[2] = {FakeHandle<VkSemaphore>(1), FakeHandle<VkSemaphore>(2)};
    EXPECT_EQ(RewrittenWaitCount(plan, kinds, 2), 2u);

    VkSemaphore out[2] = {};
    EXPECT_EQ(BuildRewrittenWaits(plan, kinds, waits, 2, out, 2), 2u);
    EXPECT_EQ(out[0], waits[0]);
    EXPECT_EQ(out[1], waits[1]);
}

TEST(VulkanPreThirdPartyCaptureSemaphoreChainTest, AConsumedCaptureWithoutAGateStillForwardsUntouched) {
    const SubmitWaitChainPlan plan = PlanSubmitWaitChain(true, VK_NULL_HANDLE);
    EXPECT_FALSE(plan.rewrite) << "nothing consumed the waits, so nothing may be replaced";

    const WaitKind kinds[1] = {WaitKind::kBinary};
    const VkSemaphore waits[1] = {FakeHandle<VkSemaphore>(3)};
    VkSemaphore out[1] = {};
    EXPECT_EQ(BuildRewrittenWaits(plan, kinds, waits, 1, out, 1), 1u);
    EXPECT_EQ(out[0], waits[0]);
}

TEST(VulkanPreThirdPartyCaptureSemaphoreChainTest, TheGateReplacesEveryBinaryWaitItConsumed) {
    const SubmitWaitChainPlan plan = PlanSubmitWaitChain(true, kGate);
    ASSERT_TRUE(plan.rewrite);
    EXPECT_EQ(plan.gate, kGate);

    const WaitKind kinds[2] = {WaitKind::kBinary, WaitKind::kBinary};
    const VkSemaphore waits[2] = {FakeHandle<VkSemaphore>(4), FakeHandle<VkSemaphore>(5)};
    EXPECT_EQ(RewrittenWaitCount(plan, kinds, 2), 1u) << "only the gate may be waited on";

    VkSemaphore out[1] = {};
    EXPECT_EQ(BuildRewrittenWaits(plan, kinds, waits, 2, out, 1), 1u);
    EXPECT_EQ(out[0], kGate);
}

TEST(VulkanPreThirdPartyCaptureSemaphoreChainTest, TimelineWaitsKeepTheirOrderAfterTheGate) {
    const SubmitWaitChainPlan plan = PlanSubmitWaitChain(true, kGate);
    const WaitKind kinds[3] = {WaitKind::kTimeline, WaitKind::kBinary, WaitKind::kTimeline};
    const VkSemaphore waits[3] = {FakeHandle<VkSemaphore>(6), FakeHandle<VkSemaphore>(7),
                                  FakeHandle<VkSemaphore>(8)};
    ASSERT_EQ(RewrittenWaitCount(plan, kinds, 3), 3u);

    VkSemaphore out[3] = {};
    ASSERT_EQ(BuildRewrittenWaits(plan, kinds, waits, 3, out, 3), 3u);
    EXPECT_EQ(out[0], kGate);
    EXPECT_EQ(out[1], waits[0]) << "a timeline wait keeps its position, its value and its stage mask";
    EXPECT_EQ(out[2], waits[2]);
}

TEST(VulkanPreThirdPartyCaptureSemaphoreChainTest, ASmallBufferIsRefusedRatherThanPartiallyWritten) {
    const SubmitWaitChainPlan plan = PlanSubmitWaitChain(true, kGate);
    const WaitKind kinds[2] = {WaitKind::kTimeline, WaitKind::kTimeline};
    const VkSemaphore waits[2] = {FakeHandle<VkSemaphore>(9), FakeHandle<VkSemaphore>(10)};
    ASSERT_EQ(RewrittenWaitCount(plan, kinds, 2), 3u);

    VkSemaphore out[2] = {};
    EXPECT_EQ(BuildRewrittenWaits(plan, kinds, waits, 2, out, 2), 0u)
        << "the caller forwards the submit untouched instead";
    EXPECT_EQ(out[0], VK_NULL_HANDLE);
    EXPECT_EQ(BuildRewrittenWaits(plan, kinds, waits, 2, nullptr, 8), 0u);
}

// ---------------------------------------------------------------------------
// A batch of submits: only the one whose waits the capture consumed is rewritten
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureSubmitBatchTest, OnlyTheFirstSubmitCarryingWaitsIsConsumed) {
    const uint32_t waitCounts[3] = {0, 2, 1};
    const SubmitRewriteTarget target = ChooseRewriteTarget(waitCounts, 3);
    ASSERT_TRUE(target.found);
    EXPECT_EQ(target.index, 1u) << "the first submit that carries waits, not the last";

    const uint32_t firstCarries[2] = {3, 0};
    const SubmitRewriteTarget first = ChooseRewriteTarget(firstCarries, 2);
    ASSERT_TRUE(first.found);
    EXPECT_EQ(first.index, 0u);

    const uint32_t noneCarries[3] = {0, 0, 0};
    EXPECT_FALSE(ChooseRewriteTarget(noneCarries, 3).found);
    EXPECT_FALSE(ChooseRewriteTarget(nullptr, 3).found);
    EXPECT_FALSE(ChooseRewriteTarget(noneCarries, 0).found);
}

TEST(VulkanPreThirdPartyCaptureSubmitBatchTest, EverySubmitButTheConsumedOneKeepsItsOwnWaits) {
    const uint32_t waitCounts[3] = {0, 2, 1};
    const SubmitRewriteTarget target = ChooseRewriteTarget(waitCounts, 3);
    ASSERT_TRUE(target.found);

    const VkSemaphore consumedWaits[2] = {FakeHandle<VkSemaphore>(0xA1), FakeHandle<VkSemaphore>(0xA2)};
    const WaitKind binaryKinds[2] = {WaitKind::kBinary, WaitKind::kBinary};
    const VkSemaphore untouchedWait = FakeHandle<VkSemaphore>(0xA3);
    const WaitKind untouchedKinds[1] = {WaitKind::kBinary};

    // The consumed submit: one wait, the gate, and nothing else. Waiting on the
    // semaphores the capture already consumed a second time is a validation error.
    const SubmitWaitChainPlan consumed = PlanSubmitWaitChainAt(target, 1, kGate);
    ASSERT_TRUE(consumed.rewrite);
    ASSERT_EQ(RewrittenWaitCount(consumed, binaryKinds, 2), 1u);
    VkSemaphore rewritten[1] = {};
    ASSERT_EQ(BuildRewrittenWaits(consumed, binaryKinds, consumedWaits, 2, rewritten, 1), 1u);
    EXPECT_EQ(rewritten[0], kGate);

    // The other two: not rewritten at all, so their own lists are forwarded as the
    // application wrote them.
    for (const uint32_t index : {0u, 2u}) {
        const SubmitWaitChainPlan other = PlanSubmitWaitChainAt(target, index, kGate);
        EXPECT_FALSE(other.rewrite) << "submit " << index << " did not have its waits consumed";
        VkSemaphore forwarded[1] = {};
        ASSERT_EQ(BuildRewrittenWaits(other, untouchedKinds, &untouchedWait, 1, forwarded, 1), 1u);
        EXPECT_EQ(forwarded[0], untouchedWait);
    }
}

// ---------------------------------------------------------------------------
// What the trigger at the overlay's submit turns into
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureWorkTest, NoTriggerIsZeroWork) {
    const PreCaptureWork work = PlanPreCaptureWork(PreOverlayTriggerPlan{}, false, false);
    EXPECT_FALSE(work.AnyGpuWork());
    EXPECT_FALSE(work.videoSettled);
}

TEST(VulkanPreThirdPartyCaptureWorkTest, ATargetCadenceSkipStillSettlesTheVideoDemand) {
    PreOverlayTriggerPlan trigger{};
    trigger.triggerVideoCapture = true;
    trigger.triggerPostProcessBeforeCapture = true;

    const PreCaptureWork work = PlanPreCaptureWork(trigger, true, false);
    EXPECT_FALSE(work.videoCapture);
    EXPECT_TRUE(work.videoSettled) << "the present site must not copy this already-overlaid frame";
    EXPECT_FALSE(work.sharpen) << "the filter only runs when a capture consumes its result";
    EXPECT_FALSE(work.AnyGpuWork());
}

TEST(VulkanPreThirdPartyCaptureWorkTest, AThrottledCaptureRunsNothingAndStillSettlesTheDemand) {
    PreOverlayTriggerPlan trigger{};
    trigger.triggerVideoCapture = true;
    trigger.triggerScreenshot = true;
    trigger.triggerPostProcessBeforeCapture = true;

    const PreCaptureWork work = PlanPreCaptureWork(trigger, false, true);
    EXPECT_FALSE(work.AnyGpuWork());
    EXPECT_TRUE(work.videoSettled);
}

TEST(VulkanPreThirdPartyCaptureWorkTest, AScreenshotAloneStillAppliesTheFilter) {
    PreOverlayTriggerPlan trigger{};
    trigger.triggerScreenshot = true;
    trigger.triggerPostProcessBeforeCapture = true;

    const PreCaptureWork work = PlanPreCaptureWork(trigger, false, false);
    EXPECT_TRUE(work.screenshot);
    EXPECT_FALSE(work.videoCapture);
    EXPECT_FALSE(work.videoSettled);
    EXPECT_TRUE(work.sharpen);
    EXPECT_TRUE(work.AnyGpuWork());
}

// ---------------------------------------------------------------------------
// A generated final output is recognised before the present that owns it
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyFinalOutputTest, AGeneratedOutputIsRecognisedWithoutThePresentChain) {
    // DLSS-FG: the live publication is the whole answer, and the factor decides the
    // refresh rate the virtual clock calibrates against.
    const FinalOutputFrame dlss = ResolveFinalOutputFrame(true, 3, 0, 0);
    EXPECT_TRUE(dlss.generatedOutput);
    EXPECT_FALSE(dlss.meteredOutput) << "the metered cursor belongs to VkSetPresentConfigNV";
    EXPECT_EQ(dlss.multiplier, 3);
    EXPECT_EQ(ResolveFinalOutputFrame(true, 6, 0, 0).multiplier, 6);

    // VkSetPresentConfigNV: a batch still has presents left on its cursor. The
    // cursor itself stays owned by the present, which is the only site that knows
    // when a new batch starts.
    const FinalOutputFrame metered = ResolveFinalOutputFrame(false, 0, 4, 2);
    EXPECT_TRUE(metered.generatedOutput);
    EXPECT_TRUE(metered.meteredOutput);
    EXPECT_EQ(metered.multiplier, 4) << "the batch size is this frame's generation factor";

    // Nothing generated: the frame keeps the ordinary capture cadence.
    const FinalOutputFrame plain = ResolveFinalOutputFrame(false, 0, 0, 0);
    EXPECT_FALSE(plain.generatedOutput);
    EXPECT_EQ(plain.multiplier, 2) << "clamped to the range the final-output clock accepts";
}

// ---------------------------------------------------------------------------
// Target resolution: which swapchain image a submit is drawing into
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureTargetTest, ACommandBuffersRenderTargetNamesTheImageExactly) {
    TargetTracker tracker;
    const VkImage images[2] = {FakeHandle<VkImage>(0x1001), FakeHandle<VkImage>(0x1002)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 2);

    const VkImageView view = FakeHandle<VkImageView>(0x2002);
    tracker.NoteImageViewCreated(view, images[1]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3000);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);

    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4000);
    tracker.NoteRenderTargetBound(commandBuffer, framebuffer);

    const SwapchainImageTarget target = tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1);
    EXPECT_TRUE(target.resolved);
    EXPECT_EQ(target.swapchain, kFirstSwapchain);
    EXPECT_EQ(target.imageIndex, 1u);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, DynamicRenderingResolvesFromItsColorAttachmentViews) {
    TargetTracker tracker;
    const VkImage images[2] = {FakeHandle<VkImage>(0x1101), FakeHandle<VkImage>(0x1102)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 2);

    const VkImageView views[2] = {FakeHandle<VkImageView>(0x2201), FakeHandle<VkImageView>(0x2202)};
    tracker.NoteImageViewCreated(views[0], images[0]);
    tracker.NoteImageViewCreated(views[1], images[1]);

    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4100);
    tracker.NoteRenderTargetBoundToViews(commandBuffer, views, 2);

    const SwapchainImageTarget target = tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1);
    ASSERT_TRUE(target.resolved);
    EXPECT_EQ(target.imageIndex, 0u);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, TheBindingsOfAResubmittedCommandBufferSurvive) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1201)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);
    const VkImageView view = FakeHandle<VkImageView>(0x2201);
    tracker.NoteImageViewCreated(view, images[0]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3200);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);
    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4200);
    tracker.NoteRenderTargetBound(commandBuffer, framebuffer);

    for (int submit = 0; submit < 3; ++submit) {
        const SwapchainImageTarget target = tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1);
        EXPECT_TRUE(target.resolved) << "the binding belongs to the recording, not to the submit";
        EXPECT_EQ(target.imageIndex, 0u);
    }
}

TEST(VulkanPreThirdPartyCaptureTargetTest, AResetOrFreedCommandBufferKeepsNoTarget) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1301)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);
    const VkImageView view = FakeHandle<VkImageView>(0x2301);
    tracker.NoteImageViewCreated(view, images[0]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3300);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);

    const VkCommandBuffer resetBuffer = FakeHandle<VkCommandBuffer>(0x4300);
    tracker.NoteRenderTargetBound(resetBuffer, framebuffer);
    ASSERT_TRUE(tracker.ResolveSubmitTarget(kDevice, &resetBuffer, 1).resolved);
    tracker.NoteCommandBufferReset(resetBuffer);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, &resetBuffer, 1).resolved);

    const VkCommandBuffer freedBuffer = FakeHandle<VkCommandBuffer>(0x4301);
    tracker.NoteRenderTargetBound(freedBuffer, framebuffer);
    ASSERT_TRUE(tracker.ResolveSubmitTarget(kDevice, &freedBuffer, 1).resolved);
    tracker.NoteCommandBuffersFreed(&freedBuffer, 1);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, &freedBuffer, 1).resolved);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, TheAcquireFifoAnswersWithTheOldestPresentedImage) {
    TargetTracker tracker;
    const VkImage images[3] = {FakeHandle<VkImage>(0x1401), FakeHandle<VkImage>(0x1402),
                               FakeHandle<VkImage>(0x1403)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 3);

    tracker.NoteAcquired(kFirstSwapchain, 2);
    tracker.NoteAcquired(kFirstSwapchain, 0);
    tracker.NoteAcquired(kFirstSwapchain, 1);
    EXPECT_EQ(tracker.PendingAcquireCount(kFirstSwapchain), 3u);

    SwapchainImageTarget target;
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(target.imageIndex, 2u) << "images are presented in the order they were acquired";

    tracker.NotePresented(kFirstSwapchain, 2);
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(target.imageIndex, 0u) << "the next acquisition in that order is now the head";

    tracker.NotePresented(kFirstSwapchain, 0);
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(target.imageIndex, 1u) << "the newest acquisition is presented last";
}

TEST(VulkanPreThirdPartyCaptureTargetTest, AFullAcquireFifoDropsItsHeadAndNeverTheNewestAcquisition) {
    constexpr uint32_t kImageCount = kMaxPendingAcquires + 2;
    VkImage images[kImageCount] = {};
    for (uint32_t image = 0; image < kImageCount; ++image)
        images[image] = FakeHandle<VkImage>(0x1A00 + image);
    TargetTracker tracker;
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, kImageCount);
    for (uint32_t image = 0; image < kImageCount; ++image)
        tracker.NoteAcquired(kFirstSwapchain, image);

    EXPECT_EQ(tracker.PendingAcquireCount(kFirstSwapchain), kMaxPendingAcquires);
    SwapchainImageTarget target;
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(target.imageIndex, kImageCount - kMaxPendingAcquires)
        << "the oldest acquisitions were dropped, the head is the oldest one that is still held";

    for (uint32_t presented = 1; presented < kMaxPendingAcquires; ++presented) {
        ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
        tracker.NotePresented(kFirstSwapchain, target.imageIndex);
    }
    EXPECT_EQ(tracker.PendingAcquireCount(kFirstSwapchain), 1u);
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(target.imageIndex, kImageCount - 1) << "the newest acquisition is never the one dropped";
}

TEST(VulkanPreThirdPartyCaptureTargetTest, TwoSwapchainsOnOneDeviceMakeTheFifoAmbiguous) {
    TargetTracker tracker;
    const VkImage firstImages[2] = {FakeHandle<VkImage>(0x1501), FakeHandle<VkImage>(0x1502)};
    const VkImage secondImages[2] = {FakeHandle<VkImage>(0x1601), FakeHandle<VkImage>(0x1602)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, firstImages, 2);
    tracker.NoteSwapchain(kDevice, kSecondSwapchain, secondImages, 2);
    tracker.NoteAcquired(kFirstSwapchain, 1);
    tracker.NoteAcquired(kSecondSwapchain, 0);

    SwapchainImageTarget target;
    EXPECT_FALSE(tracker.ResolveFromAcquireFifo(kDevice, &target))
        << "the head of one of the two FIFOs names no particular swapchain";
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, nullptr, 0).resolved);
    EXPECT_EQ(tracker.TotalPendingAcquires(), 2u) << "both FIFOs still count";
}

TEST(VulkanPreThirdPartyCaptureTargetTest, OneSwapchainOfTwoHoldingAnAcquisitionStillResolves) {
    TargetTracker tracker;
    const VkImage firstImages[2] = {FakeHandle<VkImage>(0x1511), FakeHandle<VkImage>(0x1512)};
    const VkImage secondImages[2] = {FakeHandle<VkImage>(0x1611), FakeHandle<VkImage>(0x1612)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, firstImages, 2);
    tracker.NoteSwapchain(kDevice, kSecondSwapchain, secondImages, 2);
    // Only one of the two windows has an image in flight, so there is no second
    // candidate the answer could name.
    tracker.NoteAcquired(kFirstSwapchain, 1);

    SwapchainImageTarget target;
    ASSERT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target))
        << "an idle second swapchain must not hide the only acquisition there is";
    EXPECT_EQ(target.swapchain, kFirstSwapchain);
    EXPECT_EQ(target.imageIndex, 1u);

    // A second device's window is not this device's candidate at all.
    const VkSwapchainKHR otherDeviceSwapchain = FakeHandle<VkSwapchainKHR>(0x5C3);
    const VkImage otherDeviceImages[2] = {FakeHandle<VkImage>(0x1711), FakeHandle<VkImage>(0x1712)};
    tracker.NoteSwapchain(kSecondDevice, otherDeviceSwapchain, otherDeviceImages, 2);
    tracker.NoteAcquired(otherDeviceSwapchain, 0);
    EXPECT_TRUE(tracker.ResolveFromAcquireFifo(kDevice, &target)) << "another device's FIFO is not a candidate";
    EXPECT_EQ(target.imageIndex, 1u);
    EXPECT_TRUE(tracker.ResolveFromAcquireFifo(kSecondDevice, &target));
    EXPECT_EQ(target.swapchain, otherDeviceSwapchain);

    // Both of this device's swapchains in flight: no particular image, so refused.
    tracker.NoteAcquired(kSecondSwapchain, 1);
    EXPECT_FALSE(tracker.ResolveFromAcquireFifo(kDevice, &target));
}

TEST(VulkanPreThirdPartyCaptureTargetTest, AnEmptyFifoResolvesNothing) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1701)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);

    SwapchainImageTarget target;
    EXPECT_FALSE(tracker.ResolveFromAcquireFifo(kDevice, &target));
    EXPECT_EQ(tracker.PendingAcquireCount(kFirstSwapchain), 0u);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, nullptr, 0).resolved);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, ADestroyedSwapchainLeavesNothingBehind) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1801)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);
    const VkImageView view = FakeHandle<VkImageView>(0x2801);
    tracker.NoteImageViewCreated(view, images[0]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3800);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);
    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4800);
    tracker.NoteRenderTargetBound(commandBuffer, framebuffer);
    tracker.NoteAcquired(kFirstSwapchain, 0);

    tracker.ForgetSwapchain(kFirstSwapchain);
    EXPECT_EQ(tracker.SwapchainCountForDevice(kDevice), 0u);
    EXPECT_EQ(tracker.PendingAcquireCount(kFirstSwapchain), 0u);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1).resolved);

    tracker.NoteSwapchain(kDevice, kSecondSwapchain, images, 1);
    ASSERT_EQ(tracker.SwapchainCountForDevice(kDevice), 1u);
    tracker.ForgetDevice(kDevice);
    EXPECT_EQ(tracker.SwapchainCountForDevice(kDevice), 0u);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, AnImageOfNoTrackedSwapchainResolvesNothing) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1901)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);

    SwapchainImageTarget target;
    EXPECT_TRUE(tracker.FindImageTarget(images[0], &target));
    EXPECT_EQ(target.imageIndex, 0u);
    EXPECT_FALSE(tracker.FindImageTarget(FakeHandle<VkImage>(0x1902), &target));
    EXPECT_FALSE(tracker.FindImageTarget(VK_NULL_HANDLE, &target));
}

TEST(VulkanPreThirdPartyCaptureTargetTest, OnlySwapchainBackedViewsAreRecorded) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1B01)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);

    // An application's own render target, not a swapchain image: recording it
    // would fill the view table and evict the swapchain views it needs.
    const VkImageView foreignView = FakeHandle<VkImageView>(0x2B00);
    tracker.NoteImageViewCreated(foreignView, FakeHandle<VkImage>(0x1B99));
    const VkFramebuffer foreignFramebuffer = FakeHandle<VkFramebuffer>(0x3B00);
    tracker.NoteFramebufferCreated(foreignFramebuffer, &foreignView, 1);
    const VkCommandBuffer foreignBuffer = FakeHandle<VkCommandBuffer>(0x4B00);
    tracker.NoteRenderTargetBound(foreignBuffer, foreignFramebuffer);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, &foreignBuffer, 1).resolved);

    // A view of a swapchain image still resolves.
    const VkImageView swapchainView = FakeHandle<VkImageView>(0x2B01);
    tracker.NoteImageViewCreated(swapchainView, images[0]);
    const VkFramebuffer swapchainFramebuffer = FakeHandle<VkFramebuffer>(0x3B01);
    tracker.NoteFramebufferCreated(swapchainFramebuffer, &swapchainView, 1);
    const VkCommandBuffer swapchainBuffer = FakeHandle<VkCommandBuffer>(0x4B01);
    tracker.NoteRenderTargetBound(swapchainBuffer, swapchainFramebuffer);
    const SwapchainImageTarget target = tracker.ResolveSubmitTarget(kDevice, &swapchainBuffer, 1);
    ASSERT_TRUE(target.resolved);
    EXPECT_EQ(target.imageIndex, 0u);
}

TEST(VulkanPreThirdPartyCaptureTargetTest, ADestroyedSwapchainDropsTheViewsAndFramebuffersOverItsImages) {
    TargetTracker tracker;
    const VkImage images[1] = {FakeHandle<VkImage>(0x1C01)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);
    const VkImageView view = FakeHandle<VkImageView>(0x2C01);
    tracker.NoteImageViewCreated(view, images[0]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3C00);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);
    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4C00);
    tracker.NoteRenderTargetBound(commandBuffer, framebuffer);
    ASSERT_TRUE(tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1).resolved);

    tracker.ForgetSwapchain(kFirstSwapchain);
    // The driver recycles the freed image and view handle values into the next
    // swapchain, so a record left behind would name that next swapchain's image.
    tracker.NoteSwapchain(kDevice, kSecondSwapchain, images, 1);
    const VkCommandBuffer freshBuffer = FakeHandle<VkCommandBuffer>(0x4C01);
    tracker.NoteRenderTargetBound(freshBuffer, framebuffer);
    EXPECT_FALSE(tracker.ResolveSubmitTarget(kDevice, &freshBuffer, 1).resolved)
        << "the framebuffer record died with the images it was built over";
}

// ---------------------------------------------------------------------------
// Object creation is recorded before anything can be active
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureNotificationTest, ObjectCreationIsRecordedBeforeAnyCaptureStarts) {
    // A swapchain, its image views and the framebuffers over them exist long
    // before the frame a recording starts on. Gating their registration on demand
    // would lose the whole graph that frame resolves its target against.
    EXPECT_TRUE(RecordsTrackerNotification(TrackerNotification::kObjectCreated, false));
    EXPECT_TRUE(RecordsTrackerNotification(TrackerNotification::kObjectCreated, true));

    // The per-frame ones keep the steady state free.
    EXPECT_FALSE(RecordsTrackerNotification(TrackerNotification::kPerFrame, false));
    EXPECT_TRUE(RecordsTrackerNotification(TrackerNotification::kPerFrame, true));
}

TEST(VulkanPreThirdPartyCaptureNotificationTest, ATrackedSwapchainResolvesItsTargetWithNothingActive) {
    // The tracker itself never consults demand: the gate lives in the layer entry
    // points, and this is what they hand it before a single frame was captured.
    TargetTracker tracker;
    const VkImage images[2] = {FakeHandle<VkImage>(0x1D01), FakeHandle<VkImage>(0x1D02)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 2);
    const VkImageView view = FakeHandle<VkImageView>(0x2D01);
    tracker.NoteImageViewCreated(view, images[0]);
    const VkFramebuffer framebuffer = FakeHandle<VkFramebuffer>(0x3D00);
    tracker.NoteFramebufferCreated(framebuffer, &view, 1);
    const VkCommandBuffer commandBuffer = FakeHandle<VkCommandBuffer>(0x4D00);
    tracker.NoteRenderTargetBound(commandBuffer, framebuffer);

    const SwapchainImageTarget target = tracker.ResolveSubmitTarget(kDevice, &commandBuffer, 1);
    ASSERT_TRUE(target.resolved);
    EXPECT_EQ(target.swapchain, kFirstSwapchain);
    EXPECT_EQ(target.imageIndex, 0u);
}

// ---------------------------------------------------------------------------
// Per-image frame state
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureFrameStateTest, PeekNeverCreatesAndTakeDropsTheEntry) {
    FrameStateRegistry registry;
    EXPECT_EQ(registry.Peek(kFirstSwapchain, 1), nullptr);
    EXPECT_EQ(registry.TrackedCount(), 0u);

    FrameCaptureState* state = registry.ForImage(kFirstSwapchain, 1);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(registry.TrackedCount(), 1u);
    state->thirdPartyOverlayObserved = true;

    EXPECT_NE(registry.Peek(kFirstSwapchain, 1), nullptr);
    const FrameCaptureState taken = registry.TakeForPresent(kFirstSwapchain, 1);
    EXPECT_TRUE(taken.thirdPartyOverlayObserved);
    EXPECT_EQ(registry.TrackedCount(), 0u) << "taking the state is the per-image reset";
    EXPECT_EQ(registry.Peek(kFirstSwapchain, 1), nullptr);

    const FrameCaptureState again = registry.TakeForPresent(kFirstSwapchain, 1);
    EXPECT_FALSE(again.thirdPartyOverlayObserved);

    // The image starts the next frame from a clean entry.
    FrameCaptureState* next = registry.ForImage(kFirstSwapchain, 1);
    ASSERT_NE(next, nullptr);
    EXPECT_FALSE(next->thirdPartyOverlayObserved);
    EXPECT_FALSE(next->preThirdPartyVideoCaptured);
    EXPECT_EQ(next->preThirdPartyScreenshotRequestId, 0u);
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, ImageStatesAreIndependentOfOneAnother) {
    FrameStateRegistry registry;
    FrameCaptureState* first = registry.ForImage(kFirstSwapchain, 0);
    FrameCaptureState* second = registry.ForImage(kFirstSwapchain, 1);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(first, second);
    first->preThirdPartyVideoCaptured = true;

    const FrameCaptureState* untouched = registry.Peek(kFirstSwapchain, 1);
    ASSERT_NE(untouched, nullptr);
    EXPECT_FALSE(untouched->preThirdPartyVideoCaptured);
    registry.TakeForPresent(kFirstSwapchain, 0);
    EXPECT_TRUE(registry.Peek(kFirstSwapchain, 1) != nullptr) << "another image's entry is untouched";
    EXPECT_EQ(registry.TrackedCount(), 1u);
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, ASaturatedTableReplacesTheAskingSwapchainsOwnEntry) {
    constexpr uint32_t kSecondSwapchainEntries = kMaxFrameStates - kMaxSwapchainImages;
    FrameStateRegistry registry;
    for (uint32_t image = 0; image < kMaxSwapchainImages; ++image)
        registry.ForImage(kFirstSwapchain, image);
    for (uint32_t image = 0; image < kSecondSwapchainEntries; ++image)
        registry.ForImage(kSecondSwapchain, image);
    ASSERT_EQ(registry.TrackedCount(), kMaxFrameStates);

    EXPECT_NE(registry.ForImage(kSecondSwapchain, kSecondSwapchainEntries), nullptr);
    EXPECT_EQ(registry.TrackedCount(), kMaxFrameStates);
    EXPECT_NE(registry.Peek(kSecondSwapchain, kSecondSwapchainEntries), nullptr);
    EXPECT_EQ(registry.Peek(kSecondSwapchain, 0), nullptr) << "the asking swapchain's entry was reused";
    EXPECT_NE(registry.Peek(kFirstSwapchain, 0), nullptr) << "another swapchain's entry is never taken";
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, ADestroyedSwapchainDropsItsEntriesOnly) {
    FrameStateRegistry registry;
    ASSERT_NE(registry.ForImage(kFirstSwapchain, 0), nullptr);
    ASSERT_NE(registry.ForImage(kSecondSwapchain, 0), nullptr);

    registry.ForgetSwapchain(kFirstSwapchain);
    EXPECT_EQ(registry.Peek(kFirstSwapchain, 0), nullptr);
    EXPECT_NE(registry.Peek(kSecondSwapchain, 0), nullptr);
    EXPECT_EQ(registry.TrackedCount(), 1u);

    registry.Clear();
    EXPECT_EQ(registry.TrackedCount(), 0u);
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, ADeviceTeardownKeepsAnotherDevicesFrameStates) {
    TargetTracker tracker;
    FrameStateRegistry registry;
    const VkSwapchainKHR otherDeviceSwapchain = FakeHandle<VkSwapchainKHR>(0x5C4);
    const VkImage images[1] = {FakeHandle<VkImage>(0x1E01)};
    tracker.NoteSwapchain(kDevice, kFirstSwapchain, images, 1);
    tracker.NoteSwapchain(kSecondDevice, otherDeviceSwapchain, images, 1);

    FrameCaptureState* doomed = registry.ForImage(kFirstSwapchain, 0);
    FrameCaptureState* survivor = registry.ForImage(otherDeviceSwapchain, 0);
    ASSERT_NE(doomed, nullptr);
    ASSERT_NE(survivor, nullptr);
    doomed->preThirdPartyVideoCaptured = true;
    survivor->preThirdPartyVideoCaptured = true;
    survivor->preThirdPartyScreenshotRequestId = 99;

    ForgetDeviceFrameStates(tracker, registry, kDevice);

    // A wipe here left the surviving device's in-flight frames with no state at
    // all: their present site then re-captured an already-overlaid frame.
    EXPECT_EQ(registry.Peek(kFirstSwapchain, 0), nullptr) << "the destroyed device's state is gone";
    const FrameCaptureState* kept = registry.Peek(otherDeviceSwapchain, 0);
    ASSERT_NE(kept, nullptr) << "another device's frame state survives this teardown";
    EXPECT_TRUE(kept->preThirdPartyVideoCaptured);
    EXPECT_EQ(kept->preThirdPartyScreenshotRequestId, 99u);
    EXPECT_EQ(registry.TrackedCount(), 1u);
    EXPECT_EQ(tracker.SwapchainCountForDevice(kDevice), 0u);
    EXPECT_EQ(tracker.SwapchainCountForDevice(kSecondDevice), 1u);
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, ACapturedImageSkipsEveryPresentSiteCopy) {
    const CaptureExclusionDemand demand{true, true};
    constexpr uint64_t kRequestId = 77;
    FrameStateRegistry registry;
    FrameCaptureState* state = registry.ForImage(kFirstSwapchain, 2);
    ASSERT_NE(state, nullptr);

    const PreOverlayTriggerPlan trigger = PlanPreOverlayTrigger(demand, *state, kRequestId, true, false, false);
    EXPECT_TRUE(trigger.triggerVideoCapture);
    EXPECT_TRUE(trigger.triggerScreenshot);
    EXPECT_TRUE(trigger.triggerPostProcessBeforeCapture);

    ce::third_party_capture::NotePreThirdPartyPostProcessApplied(*state);
    ce::third_party_capture::NotePreThirdPartyVideoCaptured(*state);
    ce::third_party_capture::NotePreThirdPartyScreenshotCaptured(*state, kRequestId);

    // A second third-party overlay submit in the same frame must not copy again.
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, *state, kRequestId, true, false, false).AnyWork());

    const PresentSitePlan present = PlanPresentSite(true, true, kRequestId, *state);
    EXPECT_FALSE(present.runNormalVideoCapture);
    EXPECT_FALSE(present.runNormalScreenshot);
    EXPECT_FALSE(present.runNormalPostProcess) << "the filter already ran on the frame itself";

    // What the present site consumes is the reset: a clean frame gets the copy.
    registry.TakeForPresent(kFirstSwapchain, 2);
    const PresentSitePlan clean = PlanPresentSite(true, true, kRequestId, FrameCaptureState{});
    EXPECT_TRUE(clean.runNormalVideoCapture);
    EXPECT_TRUE(clean.runNormalScreenshot);
    EXPECT_TRUE(clean.runNormalPostProcess);
}

TEST(VulkanPreThirdPartyCaptureFrameStateTest, AnObservedOverlayWithoutACaptureStillSettlesTheFrame) {
    const CaptureExclusionDemand demand{true, true};
    FrameStateRegistry registry;
    FrameCaptureState* state = registry.ForImage(kFirstSwapchain, 0);
    ASSERT_NE(state, nullptr);

    // Throttled: the trigger fired, nothing was captured, but the demand is
    // settled for the frame and a second overlay must not try again.
    ce::third_party_capture::NoteThirdPartyOverlayObserved(*state);
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, *state, 1, true, false, false).AnyWork());
    const PresentSitePlan present = PlanPresentSite(true, true, 1, *state);
    EXPECT_TRUE(present.runNormalVideoCapture) << "no clean copy exists, so the status quo capture still runs";
    EXPECT_TRUE(present.runNormalScreenshot);
}

// ---------------------------------------------------------------------------
// Gate semaphores: whose device owns them
// ---------------------------------------------------------------------------

TEST(VulkanPreThirdPartyCaptureGateTest, AGateIsCreatedOncePerImageAndReused) {
    GateSemaphoreTable gates;
    const VkSemaphore first = FakeHandle<VkSemaphore>(0x7001);
    const VkSemaphore second = FakeHandle<VkSemaphore>(0x7002);

    EXPECT_EQ(gates.Peek(kDevice, kFirstSwapchain, 0), VK_NULL_HANDLE) << "nothing exists before it is needed";
    EXPECT_EQ(gates.Publish(kDevice, kFirstSwapchain, 0, first), first);
    EXPECT_EQ(gates.Publish(kDevice, kFirstSwapchain, 0, second), first) << "the existing gate is never replaced";
    EXPECT_EQ(gates.Peek(kDevice, kFirstSwapchain, 0), first);
    EXPECT_EQ(gates.Peek(kDevice, kFirstSwapchain, 1), VK_NULL_HANDLE) << "another image has its own gate";
    EXPECT_EQ(gates.Peek(kDevice, kSecondSwapchain, 0), VK_NULL_HANDLE) << "another swapchain has its own gates";

    EXPECT_EQ(gates.Publish(kDevice, kFirstSwapchain, 1, second), second);
    EXPECT_EQ(gates.Size(), 1u) << "one entry per swapchain, whatever its image count";
}

TEST(VulkanPreThirdPartyCaptureGateTest, TearingOneDeviceDownKeepsAnotherDevicesGates) {
    GateSemaphoreTable gates;
    const VkSemaphore firstGate = FakeHandle<VkSemaphore>(0x7101);
    const VkSemaphore secondGate = FakeHandle<VkSemaphore>(0x7201);
    ASSERT_EQ(gates.Publish(kDevice, kFirstSwapchain, 0, firstGate), firstGate);
    ASSERT_EQ(gates.Publish(kSecondDevice, kSecondSwapchain, 1, secondGate), secondGate);
    ASSERT_EQ(gates.Size(), 2u);

    std::vector<GateSemaphoreTable::Entry> doomed;
    gates.TakeDevice(kDevice, &doomed);
    ASSERT_EQ(doomed.size(), 1u);
    EXPECT_EQ(doomed[0].device, kDevice) << "destroyed on the device the entry recorded";
    EXPECT_EQ(doomed[0].swapchain, kFirstSwapchain);
    ASSERT_EQ(doomed[0].semaphores.size(), 1u);
    EXPECT_EQ(doomed[0].semaphores[0], firstGate);

    EXPECT_EQ(gates.Peek(kDevice, kFirstSwapchain, 0), VK_NULL_HANDLE);
    EXPECT_EQ(gates.Size(), 1u);
    EXPECT_EQ(gates.Peek(kSecondDevice, kSecondSwapchain, 1), secondGate)
        << "another live device's gates stay valid and reusable";
}

TEST(VulkanPreThirdPartyCaptureGateTest, ASwapchainTeardownTakesOnlyItsOwnEntry) {
    GateSemaphoreTable gates;
    const VkSemaphore gate = FakeHandle<VkSemaphore>(0x7301);
    ASSERT_EQ(gates.Publish(kDevice, kFirstSwapchain, 0, gate), gate);
    ASSERT_EQ(gates.Publish(kSecondDevice, kSecondSwapchain, 0, gate), gate);

    GateSemaphoreTable::Entry doomed;
    // The same swapchain handle on another device is a different live entry.
    EXPECT_FALSE(gates.TakeSwapchain(kSecondDevice, kFirstSwapchain, &doomed));
    EXPECT_EQ(gates.Size(), 2u);

    ASSERT_TRUE(gates.TakeSwapchain(kDevice, kFirstSwapchain, &doomed));
    EXPECT_EQ(doomed.device, kDevice);
    EXPECT_EQ(doomed.semaphores.size(), 1u);
    EXPECT_EQ(gates.Size(), 1u);
    EXPECT_EQ(gates.Peek(kSecondDevice, kSecondSwapchain, 0), gate);
}

TEST(VulkanPreThirdPartyCaptureGateTest, TheTableIsBoundedAndRefusesMoreSwapchains) {
    GateSemaphoreTable gates;
    uint32_t created = 0;
    for (uint32_t index = 0; index <= ce::vulkan_pre_third_party::kMaxTrackedSwapchains; ++index) {
        const VkSwapchainKHR swapchain = FakeHandle<VkSwapchainKHR>(0x8000 + index);
        const VkSemaphore gate = FakeHandle<VkSemaphore>(0x8100 + index);
        if (index < ce::vulkan_pre_third_party::kMaxTrackedSwapchains) {
            EXPECT_EQ(gates.Publish(kDevice, swapchain, 0, gate), gate);
            ++created;
        } else {
            EXPECT_EQ(gates.Publish(kDevice, swapchain, 0, gate), VK_NULL_HANDLE)
                << "a saturated table refuses rather than evicting a live gate";
        }
    }
    EXPECT_EQ(gates.Size(), created);
}

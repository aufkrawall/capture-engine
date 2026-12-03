#pragma once

#include <cstdint>

// Pure decisions of the Vulkan held clean frame (vulkan_held_clean_frame.h). Header-only so the unit tests
// exercise them without a driver (tests/test_vulkan_held_clean_frame.cpp).

namespace ce::vulkan_held_clean_frame {

// What the clean copy taken at a third-party overlay's submit is for, and where CE's overlay will be drawn.
struct HoldInputs {
    // The clean copy records this frame / answers a screenshot request.
    bool videoCapture = false;
    bool screenshot = false;
    // CE's overlay is shown, so this frame's present draws it.
    bool overlayShown = false;
    // capture_include_overlay / screenshot_include_overlay.
    bool videoIncludesCeOverlay = true;
    bool screenshotIncludesCeOverlay = true;
    // The submit runs on the queue the swapchain presents on. The holder is copied into here, drawn onto by CE's
    // overlay and read at the present: one queue keeps all three in submission order, and the next frame's copy
    // behind the previous frame's reads, without a CPU wait.
    bool submitQueueIsPresentQueue = false;
    // CE's overlay is a render pass on a graphics-capable present queue (a compute-only one composites through an
    // offscreen target that is never the frame).
    bool presentQueueSupportsGraphics = false;
};

struct HoldPlan {
    bool video = false;
    bool screenshot = false;

    constexpr bool Any() const {
        return video || screenshot;
    }
};

// Which consumers keep the clean frame in the holder until CE's overlay drew onto it. A consumer that excludes CE's
// overlay keeps its copy at the submit, as before; so does every consumer while CE's overlay cannot reach the
// holder - then the recording keeps the clean frame without CE's overlay rather than losing the frame.
constexpr HoldPlan PlanHold(const HoldInputs& in) {
    HoldPlan plan{};
    if (!in.overlayShown || !in.submitQueueIsPresentQueue || !in.presentQueueSupportsGraphics)
        return plan;
    plan.video = in.videoCapture && in.videoIncludesCeOverlay;
    plan.screenshot = in.screenshot && in.screenshotIncludesCeOverlay;
    return plan;
}

// What the present of a swapchain does with the frame its holder holds.
enum class ReleaseAction : uint8_t {
    // Nothing held.
    kNone,
    // The held frame is the one this present shows: read it into the recording / the screenshot.
    kRead,
    // The holder holds another image's frame, or was filled on another queue: a frame this present does not show
    // and cannot read in order. Dropped, its GPU use fenced.
    kDiscard,
};

constexpr ReleaseAction PlanRelease(bool held, uint32_t heldImageIndex, uint32_t presentedImageIndex,
                                    bool presentQueueIsHoldQueue) {
    if (!held)
        return ReleaseAction::kNone;
    if (heldImageIndex != presentedImageIndex || !presentQueueIsHoldQueue)
        return ReleaseAction::kDiscard;
    return ReleaseAction::kRead;
}

// Why a held frame reached the recording without CE's overlay, for the log.
constexpr const char* WithoutOverlayReason(bool overlayShown, bool overlayRendered, bool mirrorDrawn) {
    if (mirrorDrawn)
        return nullptr;
    if (!overlayShown)
        return "CE's overlay was switched off";
    if (!overlayRendered)
        return "CE's overlay pass did not run";
    return "the overlay pass could not draw onto the held copy (compute route, queue family or format)";
}

}  // namespace ce::vulkan_held_clean_frame

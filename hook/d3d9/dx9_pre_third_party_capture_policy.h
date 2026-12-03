#pragma once

#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

// Pure decisions for excluding third-party inject overlays from injected D3D9
// captures. Header-only so the unit tests can exercise them without the hook
// DLL: nothing here touches Direct3D, shared memory or hooked state.
//
// Three topologies have to be covered, because an overlay (RTSS, Steam,
// Discord, ...) can sit on either side of CE in the dispatch chain:
//
//   A: the overlay hooks Present above CE and begins a scene of its own before
//      forwarding. The back buffer still holds the application's frame when its
//      BeginScene reaches CE, so the clean copy belongs there.
//   B: the overlay hooked d3d9!EndScene below CE's vtable[42] slot. The clean
//      image has to be snapshotted before CE forwards EndScene, because the
//      overlay draws inside that forwarded call.
//   C: the overlay hooks d3d9!Present below CE's vtable[17] slot. CE's Present
//      detour already ran before the overlay draws, so deferring the copy into
//      a nested EndScene would capture an already polluted back buffer.

namespace ce::dx9_pre_third_party {

// IDirect3DDevice9 slot numbers, as addressed by dx9_hook_device.cpp.
inline constexpr uint32_t kBeginSceneVTableSlot = 41;
inline constexpr uint32_t kEndSceneVTableSlot = 42;

// A snapshot is only taken for a back buffer that is the device's own, and only
// while a presentation of that device is in flight.
inline constexpr uint32_t kNoPresentInFlight = 0;

struct EndSceneSnapshotPlan {
    bool snapshotCleanBackBuffer = false;
    // The image has to be free of CE's own overlay, which means sampling it
    // before that overlay draws. Only such a snapshot can serve a consumer whose
    // captureIncludeOverlay/screenshotIncludeOverlay is off.
    bool snapshotBeforeCeOverlay = false;
};

// CE's own overlay, as seen from the frame's own EndScene: whether it is already
// in the back buffer, whether it can still land in this scene, and whether each
// capture consumer asked for it to stay in the image. The two include flags are
// independent options, so one consumer can want CE's overlay while the other
// does not.
struct CeOverlaySnapshotOrdering {
    bool alreadyDrawn = false;
    bool stillPending = false;
    bool videoIncludesCeOverlay = true;
    bool screenshotIncludesCeOverlay = true;
};

// Whether the frame's own EndScene has to be sampled before CE forwards it.
//
// `endSceneHasExternalInlineHook` is CE's read of the first bytes of the
// original EndScene: a jump there belongs to an overlay that patched the
// runtime function directly, which is exactly the case where the overlay draws
// inside the forwarded call. A loaded overlay module without that jump keeps the
// answer false - nothing below CE draws there, so the snapshot and its GPU copy
// are not paid for.
//
// CE's own overlay is drawn in this same scene, so the snapshot additionally has
// to be taken on the side of that draw which the consumers asked for. Waiting
// for a draw that will never happen would drop the snapshot entirely, which is
// why a consumer excluding CE's overlay always samples immediately.
constexpr EndSceneSnapshotPlan PlanEndSceneSnapshot(const ce::third_party_capture::CaptureExclusionDemand& demand,
                                                    const ce::third_party_capture::FrameCaptureState& frameState,
                                                    bool inOverlayRender, int presentRecurse,
                                                    bool endSceneHasExternalInlineHook,
                                                    bool thirdPartyOverlayModuleLoaded, bool shuttingDown,
                                                    const CeOverlaySnapshotOrdering& ceOverlay) {
    EndSceneSnapshotPlan plan{};
    if (shuttingDown || inOverlayRender || presentRecurse != 0) {
        return plan;
    }
    if (!demand.AnyNeeded() || frameState.thirdPartyOverlayObserved) {
        return plan;
    }
    plan.snapshotCleanBackBuffer = endSceneHasExternalInlineHook || thirdPartyOverlayModuleLoaded;
    if (!plan.snapshotCleanBackBuffer) {
        return plan;
    }
    const bool videoExcludesCeOverlay =
        demand.videoNeedsPreThirdPartyCapture && !ceOverlay.videoIncludesCeOverlay;
    const bool screenshotExcludesCeOverlay =
        demand.screenshotNeedsPreThirdPartyCapture && !ceOverlay.screenshotIncludesCeOverlay;
    // Sample before CE's overlay when some consumer wants it excluded, and also
    // when no overlay of CE's can reach this frame - then the two moments are the
    // same image and there is nothing to wait for.
    plan.snapshotBeforeCeOverlay = videoExcludesCeOverlay || screenshotExcludesCeOverlay || !ceOverlay.stillPending;
    return plan;
}

// Whether a snapshot taken at this moment is the one the plan asked for. Two
// calls bracket CE's own overlay draw; exactly one of them samples.
constexpr bool ShouldSampleEndSceneNow(const EndSceneSnapshotPlan& plan, bool ceOverlayAlreadyDrawn) {
    if (!plan.snapshotCleanBackBuffer) {
        return false;
    }
    return plan.snapshotBeforeCeOverlay != ceOverlayAlreadyDrawn;
}

// Which consumer may read the pre-EndScene clean snapshot instead of the live
// back buffer. The two options are independent: `captureIncludeThirdPartyOverlays`
// governs only the recording, `screenshotIncludeThirdPartyOverlays` only the
// screenshot, and neither may ever be served the other's substitute.
//
// `snapshotRetainsCeOverlay` says whether CE's own overlay was already in the
// back buffer when the snapshot was taken; a consumer that includes CE's overlay
// can only be served an image that kept it - or one held for CE's overlay pass to
// draw onto (`snapshotAwaitsCeOverlay`, PlanBeginSceneHold), which is read after
// that pass.
struct PresentSourcePlan {
    bool videoFromSnapshot = false;
    bool screenshotFromSnapshot = false;
};

constexpr PresentSourcePlan PlanPresentSource(const ce::third_party_capture::CaptureExclusionDemand& demand,
                                              const ce::third_party_capture::FrameCaptureState& frameState,
                                              bool snapshotAvailable, bool snapshotRetainsCeOverlay,
                                              bool captureIncludeThirdPartyOverlays,
                                              bool screenshotIncludeThirdPartyOverlays, bool captureIncludeOverlay,
                                              bool screenshotIncludeOverlay, bool snapshotAwaitsCeOverlay = false) {
    PresentSourcePlan plan{};
    if (!snapshotAvailable) {
        return plan;
    }
    const bool carriesCeOverlay = snapshotRetainsCeOverlay || snapshotAwaitsCeOverlay;
    plan.videoFromSnapshot = !captureIncludeThirdPartyOverlays && demand.videoNeedsPreThirdPartyCapture &&
                             !frameState.preThirdPartyVideoCaptured && (carriesCeOverlay || !captureIncludeOverlay);
    plan.screenshotFromSnapshot = !screenshotIncludeThirdPartyOverlays &&
                                  demand.screenshotNeedsPreThirdPartyCapture &&
                                  !frameState.preThirdPartyScreenshotCaptured &&
                                  (carriesCeOverlay || !screenshotIncludeOverlay);
    return plan;
}

// Topology A, when CE's own overlay is still ahead of the frame: the overlay above
// CE begins its scene before CE's Present runs, and CE's overlay is drawn after it
// (in CE's Present, or in a scene nested in it) unless the frame's own EndScene
// already drew it. A consumer that wants CE's overlay therefore does not take its
// copy at the overlay's BeginScene: the clean image goes into the snapshot
// surface, CE's overlay pass draws onto it as well (RendererBackend mirror), and
// the Present site reads it from there. One GPU copy of the frame.
struct BeginSceneHoldInputs {
    // The copy this BeginScene would take: a recorded frame (cadence already
    // decided) and/or a screenshot request.
    bool videoDue = false;
    bool screenshotDue = false;
    bool ceOverlayShown = false;
    bool ceOverlayAlreadyDrawn = false;
    bool videoIncludesCeOverlay = true;
    bool screenshotIncludesCeOverlay = true;
};
struct BeginSceneHoldPlan {
    bool video = false;
    bool screenshot = false;
    constexpr bool Any() const {
        return video || screenshot;
    }
};
constexpr BeginSceneHoldPlan PlanBeginSceneHold(const BeginSceneHoldInputs& in) {
    BeginSceneHoldPlan plan{};
    // Already in the image, or never coming: the copy here is the right one.
    if (!in.ceOverlayShown || in.ceOverlayAlreadyDrawn) {
        return plan;
    }
    plan.video = in.videoDue && in.videoIncludesCeOverlay;
    plan.screenshot = in.screenshotDue && in.screenshotIncludesCeOverlay;
    return plan;
}

// Topology A: an overlay above CE began its own scene. A frame whose Present is
// already being processed belongs to CE's own chain (topology C), where the copy
// has run before the overlay drew and must not be repeated.
constexpr bool ShouldTriggerPreOverlayCapture(
    const ce::third_party_capture::CaptureExclusionDemand& demand,
    const ce::third_party_capture::FrameCaptureState& frameState, bool callerIsThirdPartyOverlay,
    bool insideOwnOverlayWork, int presentRecurse, bool shuttingDown) {
    if (shuttingDown || insideOwnOverlayWork || presentRecurse != static_cast<int>(kNoPresentInFlight)) {
        return false;
    }
    if (!demand.AnyNeeded() || frameState.thirdPartyOverlayObserved) {
        return false;
    }
    return callerIsThirdPartyOverlay;
}

// What a deferral into the nested EndScene would put in the image, and what the
// consumers asked for. `thirdPartyOverlayPresent` covers both a loaded overlay
// module and one that already drew in this frame.
struct DeferredCaptureAllowance {
    bool captureIncludesThirdPartyOverlays = true;
    bool captureIncludesCeOverlay = true;
    bool thirdPartyOverlayPresent = false;
};

// Topology C: with the third-party pixels excluded, the copy has to stay where
// CE's Present detour already performs it. Deferring it to the nested EndScene
// would run it after the overlay's own Present hook, which is the output the
// exclusion is about.
//
// That veto only has an image to protect while something is actually there to
// exclude. CE's own overlay is drawn in the very scene the deferral waits for,
// so a frame with no third-party overlay present keeps deferring and keeps that
// overlay instead of dropping it for an exclusion that has nothing to do. An
// explicit "CE's overlay out of this image" asks for the eager copy as well,
// which is where the two preferences genuinely meet.
constexpr bool AllowDeferredToPresentEndScene(bool requested, const DeferredCaptureAllowance& allowance) {
    if (!requested) {
        return false;
    }
    if (allowance.captureIncludesThirdPartyOverlays) {
        return true;
    }
    return allowance.captureIncludesCeOverlay && !allowance.thirdPartyOverlayPresent;
}

constexpr bool AllowDeferredCaptureToPresentEndScene(bool requested, const DeferredCaptureAllowance& allowance) {
    return AllowDeferredToPresentEndScene(requested, allowance);
}

constexpr bool AllowDeferredScreenshotToPresentEndScene(bool requested, const DeferredCaptureAllowance& allowance) {
    return AllowDeferredToPresentEndScene(requested, allowance);
}

// `CreateRenderTarget` on a device failed once: retrying it on every frame costs
// a full create attempt on the render thread, so the device is remembered until a
// Reset or a new host generation may succeed where the old one did not.
//
// Recreating the surface for new geometry must not forget it, which is why
// recording and clearing are separate operations here: the release that runs
// inside the ensure path keeps the latch, the ones that run for a Reset or a
// retired host generation clear it.
class SnapshotCreationFailureLatch {
public:
    void Record(const void* device) {
        device_ = device;
    }

    bool Blocks(const void* device) const {
        return device != nullptr && device == device_;
    }

    void Clear() {
        device_ = nullptr;
    }

    const void* Device() const {
        return device_;
    }

private:
    const void* device_ = nullptr;
};

// A jump prologue at the first byte(s) of the original EndScene is proof that
// something patched the runtime function below CE's slot. `0xE9` is a relative
// jump, `0xFF 0x25` an absolute indirect one; both are what the inline hook
// helpers here and in co-resident overlays install.
constexpr bool IsRelativeJumpPrologue(uint8_t firstByte) {
    return firstByte == 0xE9;
}

constexpr bool IsIndirectJumpPrologue(uint8_t firstByte, uint8_t secondByte) {
    return firstByte == 0xFF && secondByte == 0x25;
}

constexpr bool IsExternalInlineJump(uint8_t firstByte, uint8_t secondByte) {
    return IsRelativeJumpPrologue(firstByte) || IsIndirectJumpPrologue(firstByte, secondByte);
}

// Ceiling for the reusable snapshot surface so a pathological back buffer cannot
// make CE allocate an arbitrary amount of video memory.
inline constexpr uint32_t kMaxSnapshotDimension = 16384;

// A surface belongs to the device that created it, so an application presenting
// from two devices in turn cannot share one. Alternating frames must not destroy
// and recreate a default-pool render target each Present, so the device that owns
// the surface keeps it until another device presents this many of its own frames
// without the owner presenting in between.
inline constexpr uint32_t kSnapshotTakeoverStreak = 8;

constexpr bool IsSnapshotGeometrySupported(uint32_t width, uint32_t height) {
    return width > 0 && height > 0 && width <= kMaxSnapshotDimension && height <= kMaxSnapshotDimension;
}

}  // namespace ce::dx9_pre_third_party

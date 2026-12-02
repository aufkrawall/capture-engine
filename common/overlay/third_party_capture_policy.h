#pragma once

#include <cstdint>

// Shared policy and per-frame state machine for excluding third-party injected
// overlays (for example RTSS, Steam, Discord) from injected video and
// screenshot captures.
//
// Invariants:
// - Default behavior (`captureIncludeThirdPartyOverlays == true` and
//   `screenshotIncludeThirdPartyOverlays == true`) produces zero pre-overlay
//   work and preserves exact status-quo capture ordering.
// - When exclusion is requested, the first third-party overlay draw/submit
//   observed in a frame triggers clean capture BEFORE forwarding that overlay's
//   GPU work. Subsequent overlays in the same frame see
//   `thirdPartyOverlayObserved == true` and perform no duplicate copy.
// - If no third-party overlay drew during a frame, CE's Present site sees
//   `preThirdPartyVideoCaptured == false` / `preThirdPartyScreenshotCaptured == false`
//   and falls through to the normal Present-site capture so no frame or
//   screenshot is ever dropped.
// - CE's own overlay is not a third-party overlay: with `capture_include_overlay`
//   the clean copy waits for CE's overlay pass to draw onto it as well
//   (ShouldHoldCleanFrameForOwnOverlay).

namespace ce::third_party_capture {

struct CaptureExclusionDemand {
    bool videoNeedsPreThirdPartyCapture = false;
    bool screenshotNeedsPreThirdPartyCapture = false;

    constexpr bool AnyNeeded() const {
        return videoNeedsPreThirdPartyCapture || screenshotNeedsPreThirdPartyCapture;
    }
};

constexpr CaptureExclusionDemand EvaluateDemand(bool isRecording, bool injectVideoCaptureRequested,
                                                bool captureIncludeThirdPartyOverlays, bool screenshotRequested,
                                                bool screenshotIncludeThirdPartyOverlays) {
    CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture =
        isRecording && injectVideoCaptureRequested && !captureIncludeThirdPartyOverlays;
    demand.screenshotNeedsPreThirdPartyCapture = screenshotRequested && !screenshotIncludeThirdPartyOverlays;
    return demand;
}

struct FrameCaptureState {
    bool thirdPartyOverlayObserved = false;
    bool preThirdPartyVideoCaptured = false;
    bool preThirdPartyScreenshotCaptured = false;
    uint64_t preThirdPartyScreenshotRequestId = 0;
    bool preThirdPartyPostProcessApplied = false;

    constexpr void Reset() {
        thirdPartyOverlayObserved = false;
        preThirdPartyVideoCaptured = false;
        preThirdPartyScreenshotCaptured = false;
        preThirdPartyScreenshotRequestId = 0;
        preThirdPartyPostProcessApplied = false;
    }
};

struct PreOverlayTriggerPlan {
    bool triggerVideoCapture = false;
    bool triggerScreenshot = false;
    bool triggerPostProcessBeforeCapture = false;

    constexpr bool AnyWork() const {
        return triggerVideoCapture || triggerScreenshot;
    }
};

// Pure decision at a third-party overlay draw/submit interception point (before
// forwarding the overlay's GPU command).
constexpr PreOverlayTriggerPlan PlanPreOverlayTrigger(const CaptureExclusionDemand& demand,
                                                      const FrameCaptureState& frameState,
                                                      uint64_t pendingScreenshotRequestId,
                                                      bool callerIsThirdPartyOverlay, bool insideOwnOverlayWork,
                                                      bool shuttingDown) {
    PreOverlayTriggerPlan plan{};
    if (shuttingDown || insideOwnOverlayWork || !callerIsThirdPartyOverlay) {
        return plan;
    }
    if (!demand.AnyNeeded() || frameState.thirdPartyOverlayObserved) {
        return plan;
    }
    plan.triggerVideoCapture = demand.videoNeedsPreThirdPartyCapture && !frameState.preThirdPartyVideoCaptured;
    plan.triggerScreenshot = demand.screenshotNeedsPreThirdPartyCapture && pendingScreenshotRequestId != 0 &&
                             !frameState.preThirdPartyScreenshotCaptured;
    plan.triggerPostProcessBeforeCapture = plan.AnyWork() && !frameState.preThirdPartyPostProcessApplied;
    return plan;
}

// CE's own overlay on the clean frame (`capture_include_overlay`). The pre-overlay copy precedes CE's own overlay
// composite too, because CE presents below the foreign overlays' chain. A backend that can draw its overlay onto that
// copy withholds it from the recording until its overlay pass has drawn there; a pass that draws nothing hands the
// copy over as taken, before the Present returns. With CE's overlay hidden there is nothing to wait for.
constexpr bool ShouldHoldCleanFrameForOwnOverlay(bool ownOverlayShown, bool captureIncludeOverlay) {
    return ownOverlayShown && captureIncludeOverlay;
}

inline void NoteThirdPartyOverlayObserved(FrameCaptureState& state) {
    state.thirdPartyOverlayObserved = true;
}

inline void NotePreThirdPartyVideoCaptured(FrameCaptureState& state) {
    state.thirdPartyOverlayObserved = true;
    state.preThirdPartyVideoCaptured = true;
}

inline void NotePreThirdPartyScreenshotCaptured(FrameCaptureState& state, uint64_t requestId) {
    state.thirdPartyOverlayObserved = true;
    state.preThirdPartyScreenshotCaptured = true;
    state.preThirdPartyScreenshotRequestId = requestId;
}

inline void NotePreThirdPartyPostProcessApplied(FrameCaptureState& state) {
    state.preThirdPartyPostProcessApplied = true;
}

struct PresentSitePlan {
    bool runNormalVideoCapture = false;
    bool runNormalScreenshot = false;
    bool runNormalPostProcess = true;
};

// Pure decision at CE's Present site (after third-party overlays may have
// already drawn onto the backbuffer).
constexpr PresentSitePlan PlanPresentSite(bool isRecording, bool screenshotRequested,
                                          uint64_t pendingScreenshotRequestId, const FrameCaptureState& frameState) {
    PresentSitePlan plan{};
    plan.runNormalVideoCapture = isRecording && !frameState.preThirdPartyVideoCaptured;
    const bool screenshotAlreadyHandled = frameState.preThirdPartyScreenshotCaptured &&
                                          (pendingScreenshotRequestId == 0 ||
                                           frameState.preThirdPartyScreenshotRequestId == pendingScreenshotRequestId);
    plan.runNormalScreenshot = screenshotRequested && !screenshotAlreadyHandled;
    plan.runNormalPostProcess = !frameState.preThirdPartyPostProcessApplied;
    return plan;
}

}  // namespace ce::third_party_capture

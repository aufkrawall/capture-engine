#pragma once

#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

// Pure ordering decisions for excluding third-party inject overlays (ReShade,
// RTSS, Steam, Discord) from injected OpenGL captures. Header-only so the unit
// tests exercise it without the hook DLL, GL context or shared memory.
//
// OpenGL draws overlays into the default framebuffer from *inside* the entry
// points a co-resident overlay owns: a viewport or attribute-stack call right
// before its quad, or a framebuffer bind when it renders through its own FBO.
// CE's own copy happens in SwapBegin, before the swap is forwarded, so anything
// an overlay draws below the swap entry (where SwapRecurse is already 1) is
// excluded by that ordering alone. The case this policy covers is the one it is
// not: an overlay that draws *before* CE's SwapBegin, i.e. while no swap is in
// flight. The frame is clean exactly until that call, so the copy has to happen
// there, before the call is forwarded.

namespace ce::opengl_pre_third_party {

namespace tpc = ce::third_party_capture;

// The demand for one frame. The screenshot half only exists while a request is
// pending, exactly as at the swap site.
constexpr tpc::CaptureExclusionDemand SelectDemand(bool isRecording, bool screenshotRequested,
                                                   bool captureIncludeThirdPartyOverlays,
                                                   bool screenshotIncludeThirdPartyOverlays) {
    return tpc::EvaluateDemand(isRecording, isRecording, captureIncludeThirdPartyOverlays, screenshotRequested,
                               screenshotIncludeThirdPartyOverlays);
}

// Whether any consumer asked for a pre-overlay copy in this frame. Checked
// before the caller classification, which walks module ranges: a frame nobody
// records and nobody screenshots costs two relaxed loads and never asks who
// called.
constexpr bool DemandActive(const tpc::CaptureExclusionDemand& demand) {
    return demand.videoNeedsPreThirdPartyCapture || demand.screenshotNeedsPreThirdPartyCapture;
}

// Whether the draw interception may be armed at this swap. Only while an
// exclusion is configured, and only once: with both options at their default the
// dispatch table of glViewport/glPushAttrib stays untouched, so the interception
// is literally unhooked rather than merely cheap.
constexpr bool ShouldArmOverlayHooks(bool exclusionConfigured, bool alreadyArmed) {
    return exclusionConfigured && !alreadyArmed;
}

// Whether an interception point may act at all. `insideOwnOverlayRender` keeps
// CE's own overlay draw out of it, `swapRecurse`/`insideSwapCall` keep the work
// at the swap site out of it, and `callerIsThirdPartyOverlay` is the only
// evidence that the call is an overlay's and not the application's.
constexpr bool InterruptEligible(bool exclusionConfigured, bool insideOwnOverlayRender, int swapRecurse,
                                 bool insideSwapCall, bool callerIsThirdPartyOverlay) {
    return exclusionConfigured && !insideOwnOverlayRender && swapRecurse == 0 && !insideSwapCall &&
           callerIsThirdPartyOverlay;
}

// What the swap site still has to do once a pre-overlay copy may have happened.
// A legacy (GL2) context has no FBO capture path at all, so its video consumer
// stays exactly as it was.
constexpr bool ShouldRunSwapCapture(const tpc::PresentSitePlan& presentSite, bool legacyContext) {
    return presentSite.runNormalVideoCapture && !legacyContext;
}

constexpr bool ShouldRunSwapScreenshot(const tpc::PresentSitePlan& presentSite) {
    return presentSite.runNormalScreenshot;
}

// The plan for one interception point: no work while nothing is demanded, the
// frame was already copied, or the caller is not an overlay.
constexpr tpc::PreOverlayTriggerPlan PlanInterruption(const tpc::CaptureExclusionDemand& demand,
                                                      const tpc::FrameCaptureState& frameState,
                                                      uint64_t pendingScreenshotRequestId,
                                                      bool eligible) {
    return tpc::PlanPreOverlayTrigger(demand, frameState, pendingScreenshotRequestId, eligible, false, false);
}

// CE's own overlay is drawn at CE's swap, after every interception point above
// (they only act while no swap is in flight). A consumer that wants it in the
// image therefore does not take its copy at the overlay's call: the clean frame is
// blitted into a held framebuffer, CE's overlay pass draws onto it as well
// (RendererBackend mirror), and the swap reads it from there. One GPU copy of the
// frame. A legacy (GL2) context has no framebuffer objects to hold it in.
struct HoldInputs {
    // The copy this interception would take: a recorded frame (cadence already
    // decided) and/or a screenshot request.
    bool videoDue = false;
    bool screenshotDue = false;
    bool ceOverlayShown = false;
    bool videoIncludesCeOverlay = true;
    bool screenshotIncludesCeOverlay = true;
    bool legacyContext = false;
};

struct HoldPlan {
    bool video = false;
    bool screenshot = false;
    constexpr bool Any() const {
        return video || screenshot;
    }
};

constexpr HoldPlan PlanHold(const HoldInputs& in) {
    HoldPlan plan{};
    if (!in.ceOverlayShown || in.legacyContext)
        return plan;
    plan.video = in.videoDue && in.videoIncludesCeOverlay;
    plan.screenshot = in.screenshotDue && in.screenshotIncludesCeOverlay;
    return plan;
}

}  // namespace ce::opengl_pre_third_party

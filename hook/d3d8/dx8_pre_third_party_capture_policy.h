#pragma once

#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

// Pure ordering decision for excluding third-party inject overlays from injected
// D3D8 captures. Header-only so the unit tests can exercise it without the hook
// DLL.
//
// D3D8's Present is a single entry point, and a co-resident overlay (RTSS, ...)
// typically patches d3d8!Present inline. Whatever runs below CE inside
// IDirect3DDevice8::Present draws after CE's own detour, so a copy taken after
// the forwarded call reads the overlay's pixels. With exclusion requested the
// copy therefore has to happen before the forwarded call, from the back buffer;
// the status-quo path keeps reading the front buffer after the present.
//
// D3D8 has no injected screenshot path (like D3D9's), so
// OverlayConfig::screenshotIncludeThirdPartyOverlays has nothing to change here.

namespace ce::dx8_pre_third_party {

// IDirect3DDevice8 slot numbers, as used by dx8_hook_detours.cpp.
inline constexpr uint32_t kBeginSceneVTableSlot = 34;

enum class PresentCaptureOrder {
    None,                           // nothing to copy for this frame
    BeforeOverlayDraw,              // back buffer, before CE's own overlay is drawn
    AfterOverlayDrawBeforePresent,  // back buffer, with CE's overlay, before the forwarded Present
    AfterPresent,                   // front buffer, after the forwarded Present (status quo)
};

struct PresentCapturePlan {
    PresentCaptureOrder order = PresentCaptureOrder::None;
    // Read the front buffer instead of the back buffer.
    bool useFrontBuffer = false;
    // Read the clean copy held at the overlay's BeginScene (HoldForCeOverlayAtBeginScene), after CE's overlay pass
    // drew onto it, instead of the back buffer the overlay drew into.
    bool useHeldCopy = false;
};

constexpr PresentCapturePlan PlanPresentCapture(bool isRecording, bool shouldDrawOverlay,
                                                bool captureIncludeOverlay,
                                                bool captureIncludeThirdPartyOverlays,
                                                bool alreadyCapturedBeforeOverlay, bool heldForCeOverlay = false) {
    PresentCapturePlan plan{};
    if (!isRecording) {
        return plan;
    }
    // Held, not yet published: read after CE's overlay - even if CE's overlay was switched off since, the held
    // copy is the clean frame.
    if (heldForCeOverlay) {
        plan.order = PresentCaptureOrder::AfterOverlayDrawBeforePresent;
        plan.useHeldCopy = true;
        return plan;
    }
    if (alreadyCapturedBeforeOverlay) {
        return plan;
    }
    const bool includeOwnOverlay = !shouldDrawOverlay || captureIncludeOverlay;
    if (!captureIncludeThirdPartyOverlays) {
        plan.useFrontBuffer = false;
        plan.order = includeOwnOverlay ? PresentCaptureOrder::AfterOverlayDrawBeforePresent
                                       : PresentCaptureOrder::BeforeOverlayDraw;
        return plan;
    }
    if (!includeOwnOverlay) {
        plan.order = PresentCaptureOrder::BeforeOverlayDraw;
        return plan;
    }
    plan.order = PresentCaptureOrder::AfterPresent;
    plan.useFrontBuffer = true;
    return plan;
}

// Whether the exclusion is configured at all; the BeginScene detour is only armed
// while it is, so the default configuration keeps its dispatch table untouched.
constexpr bool ExclusionConfigured(bool captureIncludeThirdPartyOverlays) {
    return !captureIncludeThirdPartyOverlays;
}

// The marker a pre-overlay BeginScene copy leaves in the frame, as the
// presentation site reads it. It is a one-shot handshake: the presentation that
// consumes it drops it when it ends (dx8_pre_third_party_capture.h FrameGuard),
// so the read has to come first. A presentation that reset before reading always
// answers "nothing copied" and publishes the overlay's pixels a second time.
constexpr bool CapturedBeforeOverlayInFrame(const ce::third_party_capture::FrameCaptureState& frameState) {
    return frameState.preThirdPartyVideoCaptured;
}

// An overlay above CE begins its own scene before CE's Present, where CE draws its
// own overlay: at that BeginScene CE's overlay is always still ahead. A recording
// that includes it does not publish the back buffer there; the clean image goes
// into a render target that CE's overlay pass draws onto as well (RendererBackend
// mirror), and the Present reads that. One GPU copy of the frame.
constexpr bool HoldForCeOverlayAtBeginScene(bool ceOverlayShown, bool captureIncludeOverlay) {
    return ceOverlayShown && captureIncludeOverlay;
}

// An overlay above CE begins its own scene from its own module, which is the last
// moment the frame is still clean.
constexpr bool ShouldCaptureAtBeginScene(const ce::third_party_capture::CaptureExclusionDemand& demand,
                                        const ce::third_party_capture::FrameCaptureState& frameState,
                                        bool callerIsThirdPartyOverlay, bool shuttingDown) {
    if (shuttingDown || !callerIsThirdPartyOverlay) {
        return false;
    }
    if (!demand.videoNeedsPreThirdPartyCapture || frameState.preThirdPartyVideoCaptured) {
        return false;
    }
    return true;
}

// The BeginScene detour's decision. `insideForwardedPresent` covers the other
// layering: CE's Present runs first and an overlay's Present detour below it
// begins its own scene from inside `dx8_hook_oD3D8Present`. That scene draws
// after this presentation's copy - CE's own overlay is already in the buffer -
// so copying there publishes the frame twice and the marker the presentation
// site needs is already settled.
constexpr bool BeginSceneMayCopy(const ce::third_party_capture::CaptureExclusionDemand& demand,
                                const ce::third_party_capture::FrameCaptureState& frameState,
                                bool insideForwardedPresent, bool callerIsThirdPartyOverlay, bool shuttingDown) {
    if (insideForwardedPresent) {
        return false;
    }
    return ShouldCaptureAtBeginScene(demand, frameState, callerIsThirdPartyOverlay, shuttingDown);
}

}  // namespace ce::dx8_pre_third_party

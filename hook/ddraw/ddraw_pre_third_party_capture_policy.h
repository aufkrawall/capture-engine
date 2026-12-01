#pragma once

#include <cstddef>
#include <cstdint>

#include "hook/ddraw/ddraw_present_policy.h"

#include "common/overlay/third_party_capture_policy.h"

// Pure ordering decisions for excluding third-party inject overlays from
// injected DirectDraw captures. Header-only so the unit tests exercise it
// without the hook DLL.
//
// DirectDraw has no single presentation entry point, and its compositing site
// (`ComposePresentation`) already runs before the original Flip/Blt is
// forwarded. Everything a co-resident overlay draws *inside* those entries is
// therefore already excluded by the existing ordering - with one exception: the
// legacy Direct3D 7 render path, where the application's frames are drawn by
// EndScene and the overlays (Steam, RTSS, ...) draw from inside the same
// EndScene entry, below CE. Those pixels are in the render target before any
// Flip/Blt is called, so a copy taken at Flip time can no longer exclude them.
// `PlanEndSceneInterruption` is the only place that can: it fires before the
// application's EndScene is forwarded.

namespace ce::ddraw_pre_third_party {

namespace tpc = ce::third_party_capture;
namespace present = ce::ddraw_present_policy;

// The read phase for one consumer (recording capture, or a screenshot request).
//
// The status-quo phases are unchanged when third-party overlays are included.
// When they are excluded, a consumer that excludes CE's own overlay must read
// the application's pixels only: `RestoreCompositeRegion` puts the saved
// backdrop back first, which is the same reversible step an own-overlay-excluded
// capture already takes. A consumer that *includes* CE's own overlay keeps the
// status-quo phase unless something third-party had the chance to draw into the
// frame before this presentation - forcing `BeforeOverlay` there would hand it a
// frame without the overlay it asked for, for no exclusion gain. The caller
// answers `thirdPartyMayHaveDrawn` from this frame's evidence and defaults it to
// true while nothing looked.
constexpr present::OverlayReadPhase SelectCapturePhase(bool requested, bool showOverlay, bool includeOverlay,
                                                       bool includeThirdPartyOverlays,
                                                       bool thirdPartyMayHaveDrawn) {
    if (!requested) {
        return present::OverlayReadPhase::None;
    }
    if (!includeThirdPartyOverlays && (!includeOverlay || thirdPartyMayHaveDrawn)) {
        return present::OverlayReadPhase::BeforeOverlay;
    }
    return present::SelectOverlayReadPhase(true, showOverlay, includeOverlay);
}

// The demand a legacy EndScene interruption may act on at one of the two read
// points around CE's own native overlay draw: `beforeOwnOverlay` serves the
// consumers whose configuration excludes CE's overlay (they must read before it
// is drawn), the other point serves the ones that include it (they must read
// after it is drawn).
constexpr tpc::CaptureExclusionDemand SelectEndSceneDemand(const tpc::CaptureExclusionDemand& fullDemand,
                                                          bool captureIncludeOwnOverlay,
                                                          bool screenshotIncludeOwnOverlay,
                                                          bool beforeOwnOverlay) {
    tpc::CaptureExclusionDemand selected{};
    selected.videoNeedsPreThirdPartyCapture =
        fullDemand.videoNeedsPreThirdPartyCapture &&
        (beforeOwnOverlay ? !captureIncludeOwnOverlay : captureIncludeOwnOverlay);
    selected.screenshotNeedsPreThirdPartyCapture =
        fullDemand.screenshotNeedsPreThirdPartyCapture &&
        (beforeOwnOverlay ? !screenshotIncludeOwnOverlay : screenshotIncludeOwnOverlay);
    return selected;
}

// Whether a legacy EndScene interruption may act at one of the two read points
// around CE's own native overlay draw. The point after that draw only exists
// once the overlay actually drew: with no overlay pixels in the render target an
// overlay-including consumer has nothing to read there, and reading anyway would
// publish a frame the configuration asked to contain CE's overlay. Leaving it to
// the present site lets the reversible CPU composite put the overlay back first.
constexpr bool EndScenePointApplies(bool afterOwnOverlay, bool ownOverlayDrawn) {
    return !afterOwnOverlay || ownOverlayDrawn;
}

// Whether a *foreign* patch owns the entry bytes: an x64 `E9 rel32` jump, the
// `FF 25` indirect entry Detours and friends use, or (x86) `push imm32; ret`.
// A jump into CE's own trampoline is not foreign; the caller resolves who owns
// the target, this only answers whether the bytes are a jump at all.
inline bool HasInlineJump(const uint8_t* entryBytes, size_t available) {
    if (!entryBytes || available == 0) {
        return false;
    }
    if (entryBytes[0] == 0xE9) {
        return available >= 5;
    }
    if (entryBytes[0] == 0xFF) {
        return available >= 2 && entryBytes[1] == 0x25;
    }
    if (entryBytes[0] == 0x68) {
        return available >= 6 && entryBytes[5] == 0xC3;
    }
    return false;
}

// Absolute target of the jump `HasInlineJump` recognized at `entryAddress`, or
// 0 when the shape has no inline-resolvable target (or `entryAddress` is null).
inline uintptr_t ResolveInlineJumpTarget(const uint8_t* entryBytes, size_t available, const void* entryAddress) {
    if (!HasInlineJump(entryBytes, available) || !entryAddress) {
        return 0;
    }
    const auto base = reinterpret_cast<uintptr_t>(entryAddress);
    if (entryBytes[0] == 0xE9) {
        uint32_t relativeBits = 0;
        for (int i = 4; i >= 1; --i) {
            relativeBits = (relativeBits << 8) | static_cast<uint32_t>(entryBytes[i]);
        }
        const auto relative = static_cast<int32_t>(relativeBits);
        return base + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(relative));
    }
    if (entryBytes[0] == 0x68) {
        uint32_t absolute = 0;
        for (int i = 4; i >= 1; --i) {
            absolute = (absolute << 8) | static_cast<uint32_t>(entryBytes[i]);
        }
        return static_cast<uintptr_t>(absolute);
    }
    // 0xFF 0x25: the indirect slot has no inline-resolvable target; the reader
    // dereferences it after validating readability.
    return 0;
}

// Address of the pointer slot an `FF 25 disp32` entry jumps through, or 0 when
// the bytes are not that shape.
//
// The displacement means two different things per architecture: on x64 it is
// RIP-relative to the end of the six-byte instruction, on x86 it *is* the
// absolute address of the slot. Applying the x64 math unconditionally reads a
// near-null address on x86 and the classification of the module that owns the
// EndScene entry is then decided by garbage.
inline uintptr_t ResolveIndirectSlotAddress(const uint8_t* entryBytes, size_t available, const void* entryAddress) {
    if (!entryBytes || !entryAddress || available < 6) {
        return 0;
    }
    if (entryBytes[0] != 0xFF || entryBytes[1] != 0x25) {
        return 0;
    }
    uint32_t displacementBits = 0;
    for (int i = 5; i >= 2; --i) {
        displacementBits = (displacementBits << 8) | static_cast<uint32_t>(entryBytes[i]);
    }
#if defined(_WIN64)
    const auto displacement = static_cast<int32_t>(displacementBits);
    return reinterpret_cast<uintptr_t>(entryAddress) + 6u +
           static_cast<uintptr_t>(static_cast<intptr_t>(displacement));
#else
    return static_cast<uintptr_t>(displacementBits);
#endif
}

// One legacy EndScene interruption is only worth a copy while a consumer still
// needs it and something below CE may draw this frame.
constexpr tpc::PreOverlayTriggerPlan PlanEndSceneInterruption(const tpc::CaptureExclusionDemand& demand,
                                                             const tpc::FrameCaptureState& frameState,
                                                             uint64_t pendingScreenshotRequestId,
                                                             bool foreignEndScenePatch,
                                                             bool callerIsThirdPartyOverlay, bool shuttingDown) {
    return tpc::PlanPreOverlayTrigger(demand, frameState, pendingScreenshotRequestId,
                                      foreignEndScenePatch || callerIsThirdPartyOverlay, false, shuttingDown);
}

}  // namespace ce::ddraw_pre_third_party

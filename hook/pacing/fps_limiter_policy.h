#pragma once

#include <algorithm>
#include <climits>
#include <cstdint>

#include "common/ipc/shared_defs_detail/dlss_frame_generation_policy.h"
#include "hook/fg/fg_runtime_state.h"
#include "hook/pacing/fps_limiter_cadence_policy.h"
#include "hook/pacing/reflex_warmup_policy.h"

namespace ce::fps_limiter_policy {

inline bool ShouldReturnNvApiReflexWrapper(bool manualReflexLimiterConfiguredOrActive, bool callerIsStreamlineRuntime,
                                           bool callerIsThirdPartyOverlay, bool callerIsSystemModule,
                                           bool callerIsCaptureHookModule) {
    return manualReflexLimiterConfiguredOrActive && !callerIsStreamlineRuntime && !callerIsThirdPartyOverlay &&
           !callerIsSystemModule && !callerIsCaptureHookModule;
}

// Whether ReflexLimiter::Init may store the exported nvapi_QueryInterface as the function the detour
// forwards to. Once CE has inline-hooked that export, `stored` is the hook's trampoline and the export is
// the patched entry: storing the export again makes ReflexDetour_QueryInterface forward to itself through
// its own patch, forever and without growing the stack. Witcher 3 + ReShade (nvapi64 mapped before the
// hook thread armed, then NGX re-loading it on the game thread): the game's main thread inside slInit and
// the hook thread both spun in the detour and no window ever appeared. A stale raw pointer (no inline
// hook, export moved) is still refreshed.
inline bool ShouldAdoptExportedNvApiQueryInterface(const void* stored, const void* exported,
                                                   bool storedIsInlineTrampoline) {
    if (!exported) {
        return false;
    }
    if (!stored) {
        return true;
    }
    return !storedIsInlineTrampoline && stored != exported;
}

inline bool IsManualReflexLimiterConfigured(bool generalEnabled, int generalFps, uint32_t generalMode,
                                            bool captureSyncEnabled, uint32_t captureSyncMode,
                                            uint32_t nativeModeValue) {
    return (generalEnabled && generalFps > 0 && generalMode == nativeModeValue) ||
           (captureSyncEnabled && captureSyncMode == nativeModeValue);
}

inline bool ShouldScaleTargetForFrameGeneration(bool usingCaptureSync, bool injectVideoCaptureRequested,
                                                bool injectFinalOutputAvailable) {
    // Ordinary inject capture publishes application-rendered frames, while
    // WGC/DXGI and the explicit DX12/Vulkan final-output routes observe the
    // presented stream including generated frames.
    return !usingCaptureSync || !injectVideoCaptureRequested || injectFinalOutputAvailable;
}

// Streamline's requested/available state can report DLSS-G ON before the game
// starts executing the frame-generation pipeline. Dividing the limiter target
// from that nominal state caps an ordinary one-Present render loop at
// target/multiplier (Gothic Remake sat at 60 fps under a 120 fps cap while its
// pre-menu DLSS-G state still produced no generated frames). A successful,
// recent game-owned low-latency sleep is a protocol-level production signal:
// DLSS-G requires Reflex, while Vulkan publishes the equivalent native pacing
// ownership through its backend. FSR FG and Smooth Motion runtime detection is
// already based on an active presentation path and does not need this extra
// Streamline qualification.
// `dlssgGenerationIdle` is FGCompatibility::IsDLSSGGenerationIdle: DLSS-G enabled but proven to present no
// generated frame. Reflex sleep is not production; dividing by the factor then halves the game (Talos
// 20261019_182822: 60 fps in a menu under a 120 cap).
inline bool IsFrameGenerationProducingForPacing(ce::fg_runtime::RuntimeMode runtimeMode,
                                                bool runtimeFrameGenerationActive,
                                                bool recentActivatedD3DGameSleep,
                                                bool externalNativeGameActive, bool dlssgGenerationIdle = false) {
    if (!runtimeFrameGenerationActive) {
        return false;
    }
    if (runtimeMode != ce::fg_runtime::RuntimeMode::kDLSSFG) {
        return true;
    }
    return (recentActivatedD3DGameSleep || externalNativeGameActive) && !dlssgGenerationIdle;
}

// The D3D Reflex interval while DLSS-G is enabled but idle. A frame-generation-aware driver interval limits
// the OUTPUT rate and stretches the render loop by the runtime's factor (DriverLowLatencyIntervalCoversGenerated-
// Frames). Whether NVIDIA still stretches while generating nothing is not observable, so CE asks for target x
// factor: a driver that stretches lands on the target, one that does not is still capped by CE's own cadence,
// which paces this site's frames at the base target. Every other state keeps the regular driver target.
inline int ResolveIdleGenerationDriverTargetFps(int driverTargetFps, bool dlssgGenerationIdle, int runtimeMultiplier,
                                                bool driverIntervalCoversGeneratedFrames) {
    if (!dlssgGenerationIdle || !driverIntervalCoversGeneratedFrames || runtimeMultiplier < 2 ||
        driverTargetFps <= 0) {
        return driverTargetFps;
    }
    return driverTargetFps * std::min(runtimeMultiplier, kMaxDLSSFGMultiplier);
}

enum class LimiterConstraintSource : uint8_t {
    kNone,
    kCaptureSync,
    kGeneral,
    // The display's own maximum refresh, owned by CE only while its Vulkan
    // present-mode override stood down for a metered frame generator; see
    // ce::vulkan_present_metering_policy::ResolveVblankCeilingOutputFps.
    kDisplayVblankCeiling,
};

struct LimiterTargetSelection {
    LimiterConstraintSource source = LimiterConstraintSource::kNone;
    int targetFps = 0;
    int captureTargetFps = 0;
    int captureOutputEquivalentFps = 0;
    int generalTargetFps = 0;
    int displayCeilingTargetFps = 0;
    bool captureSourceIsFinalOutput = false;

    bool IsActive() const {
        return source != LimiterConstraintSource::kNone;
    }

    bool UsesCaptureSync() const {
        return source == LimiterConstraintSource::kCaptureSync;
    }

    bool UsesDisplayVblankCeiling() const {
        return source == LimiterConstraintSource::kDisplayVblankCeiling;
    }
};

inline int SaturatingPositiveProduct(int value, int multiplier) {
    if (value <= 0 || multiplier <= 0) {
        return 0;
    }
    if (value > INT_MAX / multiplier) {
        return INT_MAX;
    }
    return value * multiplier;
}

// Capture sync, the general limiter and the display's vertical-blank ceiling
// are simultaneous constraints, not a priority list. Compare them in the
// final-output domain so starting a base-frame inject capture cannot silently
// replace a stricter displayed-rate cap. Equal constraints prefer capture sync
// to retain its stable CFR grid phase, then the general limiter, because both
// are things the user configured and the ceiling is only the bound CE took
// over when it stopped forcing a vertical-blank-paced present mode.
inline LimiterTargetSelection ResolveLimiterTargetSelection(
    bool captureRequested, bool captureSyncEnabled, int captureFps, int captureSyncMultiplier,
    bool useVfr, bool generalEnabled, int generalFps, bool frameGenerationActive,
    int frameGenerationMultiplier, bool injectVideoCaptureRequested,
    bool injectFinalOutputAvailable, int displayVblankCeilingFps = 0) {
    LimiterTargetSelection selection;
    const bool captureAvailable = captureRequested && captureSyncEnabled && !useVfr &&
                                  captureFps > 0 && captureSyncMultiplier >= 1 &&
                                  captureSyncMultiplier <= 8;
    const bool generalAvailable = generalEnabled && generalFps > 0;

    selection.generalTargetFps = generalAvailable ? generalFps : 0;
    if (captureAvailable) {
        selection.captureTargetFps = SaturatingPositiveProduct(captureFps, captureSyncMultiplier);
        selection.captureSourceIsFinalOutput =
            !injectVideoCaptureRequested || injectFinalOutputAvailable;
        selection.captureOutputEquivalentFps = selection.captureTargetFps;
        if (frameGenerationActive && frameGenerationMultiplier >= 2 &&
            !selection.captureSourceIsFinalOutput) {
            selection.captureOutputEquivalentFps = SaturatingPositiveProduct(
                selection.captureTargetFps, std::min(frameGenerationMultiplier, kMaxDLSSFGMultiplier));
        }
    }

    const bool ceilingAvailable = displayVblankCeilingFps > 0;
    selection.displayCeilingTargetFps = ceilingAvailable ? displayVblankCeilingFps : 0;

    if (captureAvailable &&
        (!generalAvailable || selection.captureOutputEquivalentFps <= generalFps) &&
        (!ceilingAvailable || selection.captureOutputEquivalentFps <= displayVblankCeilingFps)) {
        selection.source = LimiterConstraintSource::kCaptureSync;
        selection.targetFps = selection.captureTargetFps;
    } else if (generalAvailable && (!ceilingAvailable || generalFps <= displayVblankCeilingFps)) {
        selection.source = LimiterConstraintSource::kGeneral;
        selection.targetFps = generalFps;
    } else if (ceilingAvailable) {
        selection.source = LimiterConstraintSource::kDisplayVblankCeiling;
        selection.targetFps = displayVblankCeilingFps;
    }
    return selection;
}

inline int ResolveFrameGenerationBaseTarget(int outputTargetFps, bool frameGenerationActive, int multiplier,
                                            bool scaleForFrameGeneration) {
    if (outputTargetFps <= 0)
        return outputTargetFps;
    if (!frameGenerationActive || multiplier < 2 || !scaleForFrameGeneration)
        return outputTargetFps;
    return std::max(1, outputTargetFps / std::min(multiplier, kMaxDLSSFGMultiplier));
}

// Size of one output group at a real final presentation/acquire boundary: the
// FG multiplier while frame generation is active, otherwise every callback is
// its own group owner. Deliberately ordinal-based, never time-based.
inline int ResolveOutputGroupAdmissionMultiplier(bool frameGenerationActive, int frameGenerationMultiplier) {
    if (!frameGenerationActive || frameGenerationMultiplier < 2) {
        return 1;
    }
    return std::min(frameGenerationMultiplier, kMaxDLSSFGMultiplier);
}

// Scale of the local rational cadence interval: the group period is
// frequency * cadenceScale / configuredTarget. Final-output observers scale by
// the FG multiplier so target/multiplier groups per second yield exactly the
// configured output rate (130/3 = 43.333... groups/s under a 130 cap), while
// ordinary/base inject capture-sync keeps scale 1 because that source contains
// only application-rendered frames and its target already IS the base rate.
inline int ResolveCadenceScaleMultiplier(bool frameGenerationActive, int frameGenerationMultiplier,
                                         bool scaleForFrameGeneration) {
    if (!frameGenerationActive || !scaleForFrameGeneration || frameGenerationMultiplier < 2) {
        return 1;
    }
    return std::min(frameGenerationMultiplier, kMaxDLSSFGMultiplier);
}

// NVIDIA's driver-owned low-latency interval - `minimumIntervalUs` in
// NvAPI_D3D_SetSleepMode / NvAPI_Vulkan_SetSleepMode / vkSetLatencySleepModeNV -
// is frame-generation aware for NVIDIA's OWN generated frames: the driver
// stretches the application's render loop by the active DLSS-G/MFG factor so
// the interval constrains the FINAL presented rate. Third-party generated
// frames (FSR FG) are invisible to it; there the interval throttles the game's
// Reflex sleep, i.e. the render loop itself, and the base target is correct.
inline bool DriverLowLatencyIntervalCoversGeneratedFrames(ce::fg_runtime::RuntimeMode runtimeMode) {
    return runtimeMode == ce::fg_runtime::RuntimeMode::kDLSSFG ||
           runtimeMode == ce::fg_runtime::RuntimeMode::kNvidiaSmoothMotion;
}

// Target handed to a driver-owned low-latency interval. CE's own cadence paces
// base frames, but a frame-generation-aware driver interval must receive the
// OUTPUT rate: giving it the FG-divided base target applies the divisor twice.
// Portal RTX with 3x MFG under a 130 cap received 43, the driver then paced the
// render loop at 43/3 = 14.3 fps, and the game displayed 43 fps instead of 130.
inline int ResolveNativeDriverPacingTargetFps(int configuredTargetFps, int baseTargetFps,
                                              bool frameGenerationActive, int multiplier,
                                              bool scaleForFrameGeneration,
                                              bool driverIntervalCoversGeneratedFrames) {
    if (configuredTargetFps <= 0 || baseTargetFps <= 0) {
        return baseTargetFps;
    }
    if (!frameGenerationActive || multiplier < 2 || !driverIntervalCoversGeneratedFrames) {
        return baseTargetFps;
    }
    if (scaleForFrameGeneration) {
        // The configured cap already denotes the final output rate.
        return configuredTargetFps;
    }
    // Ordinary/base inject capture sync configures the application-rendered
    // rate; the equivalent output rate that the driver interval expects is
    // base * multiplier. Explicit final-output inject routes take the
    // scaleForFrameGeneration branch above instead.
    const int clampedMultiplier = std::min(multiplier, kMaxDLSSFGMultiplier);
    if (configuredTargetFps > INT_MAX / clampedMultiplier) {
        return configuredTargetFps;
    }
    return configuredTargetFps * clampedMultiplier;
}

// What a call site can promise about its own Apply() entries. This is a
// structural contract owned by the hook that calls Apply(), never a property
// measured from a clock.
//
// kDuplicateProne is the legacy default: the site can fire more than once for
// a single logical frame (DXVK Present+PresentEx, the DDraw/OpenGL hooks,
// D3D9 on D3D9On12), so the extra call really is the same frame and the duplicate-
// present time window still owns the classification.
//
// kUniqueApplicationPresent is a site that structurally cannot deliver a
// second entry for one application present: DXGI's Present/Present1 detours
// and the swapchain wrapper are mutually exclusive (IsInWrapperPresent) and
// guarded by IsRecursivePresent(), so nested and cross-thread re-entries
// return before Apply() is ever reached. Those sites must be gated by the
// cadence grid, because a duplicate window there can only misfire: Strange
// Brigade DX12 renders a new frame in 1-2ms, so ~46 genuine presents per
// second landed inside the 2ms window and reached the swapchain completely
// unpaced (~130 fps against a 90 fps cap, alternating short/long frame times).
// The D3D9 and D3D8 Present hooks are such sites too; they enter through
// application_present_pacing.h, which also handles layered wrappers.
//
// kFinalOutputBoundary is a site that observes EVERY final presented output,
// generated frames included (native-Vulkan vkQueuePresentKHR /
// vkAcquireNextImageKHR). Only those sites may own multiplier-sized output-
// group admission.
//
// kRuntimeOutputPresent is the DXGI Present/Present1 boundary for a Present the
// frame-generation runtime itself issues for ONE output, proven by the present
// callback it ran for exactly that output on the same thread
// (ce::present_association). Callback-owned native FSR FG presents every output,
// generated and application alike, from AMD's presenter thread, so this stream
// is the displayed stream and inject capture records all of it. Each entry is
// one output: CE paces it on the output grid itself, never on a base-frame
// target that the generated outputs would then halve. It stays non-blocking
// (see ShouldGateEveryApplyOnCadenceGrid) because the caller is the runtime's
// presenter thread.
//
// kRuntimeInputPresent is the application's own Present into a frame-generation
// runtime's proxy swapchain, on the game thread, once per rendered frame and
// before the runtime receives it (the FFX proxy Present detour). It paces whole
// output groups on the exact rational grid and leaves output spacing to the
// runtime's own pacer, which is how FSR FG expects to be limited; while it owns
// pacing, the runtime's outputs pass (runtime_input_site_policy.h).
//
// kInterposerOutputPresent is a present on a present interposer's private output
// chain (NVIDIA Smooth Motion). It sees every output and owns whole groups like a
// final-output boundary, and it also spaces the group's later outputs, because
// here nothing else will (interposer_output_pacing.h).
//
// kAcquireBoundary is a swapchain acquire (vkAcquireNextImageKHR /
// vkAcquireNextImage2KHR) that does not observe presentation itself, because a
// translation layer sits in front of Vulkan (DXVK serving the game's D3D11). It
// owns no output groups for that reason - but it is still an ACQUIRE, and the
// swapchain's image rotation guarantees one callback per acquired image and
// never a second one for a frame this site already paced. It was handed
// kDuplicateProne's duplicate window instead: HotS + DXVK under a 140 cap
// presented 142.84 fps against a 7143 us target (median interval 7001 us, 5425
// presents) because 17 of every 600 paced callbacks were skipped as duplicates
// and each skip let one frame through unpaced. There is no duplicate to filter
// at an acquire, so every callback here takes a grid slot. Both acquire sites
// serialize on the process-global cadence lock, so a second acquiring swapchain
// waits behind the first one's full-interval sleep: the cap is process-global at
// the acquire boundary, exactly as it already was at a native final-output
// acquire.
enum class PresentSite : uint8_t {
    kDuplicateProne = 0,
    kUniqueApplicationPresent = 1,
    kFinalOutputBoundary = 2,
    kRuntimeOutputPresent = 3,
    kRuntimeInputPresent = 4,
    kInterposerOutputPresent = 5,
    kAcquireBoundary = 6,
};

// The site of a swapchain acquire-boundary callback. `observesEveryFinalOutput`
// is whether that acquire observes final presentation (native Vulkan), the same
// fact the present side folds into its own site
// (ce::interposer_output_pacing::ResolveVulkanFinalOutputSite); a translation
// layer in front of Vulkan does not, and the acquire still paces there, it just
// owns no output groups. Acquiring is never a duplicate-capable event at either
// site.
inline PresentSite ResolveAcquireBoundarySite(bool observesEveryFinalOutput) {
    return observesEveryFinalOutput ? PresentSite::kFinalOutputBoundary : PresentSite::kAcquireBoundary;
}

// The DXGI Present detours' site: a Present the runtime's callback proved to be
// one of its outputs, a present on an interposer's private chain, one of
// Streamline's final outputs on a swapchain where only they are paced
// (ce::streamline_output_site::IsFinalOutputBoundary), otherwise the
// application's own Present.
inline PresentSite ResolveDxgiPresentSite(bool callbackProvenRuntimeOutput, bool streamlineFinalOutputBoundary,
                                          bool presentInterposerOutput = false) {
    if (callbackProvenRuntimeOutput) {
        return PresentSite::kRuntimeOutputPresent;
    }
    if (presentInterposerOutput) {
        return PresentSite::kInterposerOutputPresent;
    }
    return streamlineFinalOutputBoundary ? PresentSite::kFinalOutputBoundary
                                         : PresentSite::kUniqueApplicationPresent;
}

// The site of the post-FSR confirmed-standalone bypass. After an FSR FG phase, Streamline presents every final
// output from its own thread and the game's Present never reaches the DXGI hook, so this bypass sees all outputs:
// a final-output boundary. As an application Present it had no output-group admission; Talos 4x evaluated two
// outputs per game frame, the second never saw a new Reflex Sleep, and the warmup after each FG-switch gap never
// finished: CE timer-paced Streamline's thread for 30 ms a frame (20261019_195220, PC latency 115-145 ms).
inline PresentSite ResolveBypassedFinalOutputSite(bool callbackProvenRuntimeOutput) {
    return callbackProvenRuntimeOutput ? PresentSite::kRuntimeOutputPresent : PresentSite::kFinalOutputBoundary;
}

// How many Apply() evaluations one game frame can produce at this site, i.e. what one game-owned Reflex
// Sleep paces (IsEvaluationCoveredByGameSleep). A final-output boundary admits one output per
// multiplier-sized group, a runtime-input site sees each rendered frame once, and an acquire boundary
// sees each game frame once too: a frame's generated outputs are presented on the present boundary, the
// acquire that opened that frame is its only one, so crediting the multiplier there would let a single
// game Sleep stand for evaluations that never happen. Every other site evaluates each frame-generation
// output it carries: a runtime-output site paces every output, and the DXGI application-present stream
// also carries the runtime's own Presents (see ShouldGateEveryApplyOnCadenceGrid); on Talos's pre-FSR
// DLSS-G route every output is a standalone Streamline Present there.
inline uint32_t ResolveEvaluationsPerGameFrame(PresentSite site, bool frameGenerationActive,
                                               int frameGenerationMultiplier) {
    if (!frameGenerationActive || site == PresentSite::kFinalOutputBoundary ||
        site == PresentSite::kRuntimeInputPresent || site == PresentSite::kInterposerOutputPresent ||
        site == PresentSite::kAcquireBoundary) {
        return 1;
    }
    return static_cast<uint32_t>(std::max(frameGenerationMultiplier, 1));
}

// Whether inject capture records the final presented output for this Apply():
// the DX12/Vulkan final-output routes publish it, and a runtime-output site IS
// the stream DX12 inject capture copies (every callback-proven output), which
// holds before media's delayed handshake too. Getting this wrong divides the
// capture-sync cap by the FG multiplier at the start of every recording (Talos
// FSR FG logs/20260930_032355: `captureSource=final effective=60` for 1.2 s,
// then `captureSource=base captureEq=240`).
inline bool IsInjectCaptureFinalOutputForSite(bool finalOutputRoutePublished, PresentSite site) {
    return finalOutputRoutePublished || site == PresentSite::kRuntimeOutputPresent;
}

// The local cadence targets for one Apply().
//
// The render grid is what a game-owned Reflex Sleep paces: one rendered frame,
// i.e. a whole output group once the target denotes output frames. The present
// grid is what CE's own wait at this call site paces: a whole group at a final-
// output boundary (the generated outputs pass without a wait), a single output
// at a runtime-output site, a base frame everywhere else. presentTargetFps is
// the matching per-entry rate for the duplicate window, post-present Reflex
// cadence and statistics.
struct LocalCadencePlan {
    int presentTargetFps = 0;
    int presentCadenceTargetFps = 0;
    int presentCadenceScale = 1;
    int renderCadenceTargetFps = 0;
    int renderCadenceScale = 1;
};

inline LocalCadencePlan ResolveLocalCadencePlan(int outputTargetFps, int baseTargetFps, bool frameGenerationActive,
                                                int frameGenerationMultiplier, bool scaleForFrameGeneration,
                                                PresentSite site) {
    LocalCadencePlan plan;
    const bool groupBoundary = site == PresentSite::kFinalOutputBoundary ||
                               site == PresentSite::kRuntimeInputPresent ||
                               site == PresentSite::kInterposerOutputPresent;
    const bool runtimeOutput = site == PresentSite::kRuntimeOutputPresent;
    plan.renderCadenceScale = ResolveCadenceScaleMultiplier(
        frameGenerationActive, frameGenerationMultiplier,
        scaleForFrameGeneration && (groupBoundary || runtimeOutput));
    plan.renderCadenceTargetFps = plan.renderCadenceScale > 1 ? outputTargetFps : baseTargetFps;
    if (runtimeOutput && scaleForFrameGeneration) {
        plan.presentTargetFps = outputTargetFps;
        plan.presentCadenceTargetFps = outputTargetFps;
        plan.presentCadenceScale = 1;
        return plan;
    }
    plan.presentTargetFps = baseTargetFps;
    plan.presentCadenceTargetFps = runtimeOutput ? baseTargetFps : plan.renderCadenceTargetFps;
    plan.presentCadenceScale = runtimeOutput ? 1 : plan.renderCadenceScale;
    return plan;
}

// Whether cadence-lock contention must serialize this site's Apply() entries.
// Duplicate filtering is a separate contract (ShouldUseDuplicatePresentWindow).
//
// A kUniqueApplicationPresent site only owns the application's own present
// stream. While a frame-generation runtime is producing, that same DXGI stream
// also carries runtime-owned generated presents (FFX presents an interpolated
// frame from its own proxy swapchain), and the site cannot tell them apart
// from the application's frames. CE's cadence paces base frames there, so
// gating every entry would both spend a base-rate grid slot on a generated
// present - halving the output - and block the runtime's own presenter thread
// inside CE's cadence lock, which is the FFX freeze class CE must never enter.
// Until those sites can classify a generated present structurally the way a
// final-output boundary does, frame generation keeps the established
// behaviour. This is NOT the rejected `strictGrid = boundary && !FGActive`
// escape from Portal RTX: a real final-output boundary stays strict and is
// owned by OutputGroupAdmission below.
//
// A kRuntimeOutputPresent site classifies structurally, but its caller is the
// FG runtime's presenter thread: it keeps the non-blocking cadence lock while
// every admitted output takes a cadence slot, even when outputs arrive in a burst.
//
// A kAcquireBoundary site is gated as well: an acquire IS the frame, so a
// callback that may not be filtered (see ShouldUseDuplicatePresentWindow) has to
// take its slot. Both acquire sites therefore serialize concurrently.
inline bool ShouldGateEveryApplyOnCadenceGrid(PresentSite site, bool frameGenerationActive) {
    switch (site) {
        case PresentSite::kFinalOutputBoundary:
        case PresentSite::kRuntimeInputPresent:
        case PresentSite::kInterposerOutputPresent:
        case PresentSite::kAcquireBoundary:
            return true;
        case PresentSite::kUniqueApplicationPresent:
            return !frameGenerationActive;
        case PresentSite::kRuntimeOutputPresent:
        case PresentSite::kDuplicateProne:
            break;
    }
    return false;
}

// Only sites that may repeat a logical frame use the time-based duplicate
// filter. Runtime outputs are proven distinct by their callbacks, independently
// of the non-blocking lock their presenter thread requires. Keeping these
// decisions separate prevents closely spaced FSR outputs from escaping a cap.
//
// An acquire boundary can never repeat a frame, at any multiplier: one acquire
// hands out one image, and a second callback is the next frame. Handing it this
// window is what let DXVK workloads run above their cap - the skipped callback
// spends no cadence slot, so the frame it carried reaches the swapchain unpaced
// (HotS + DXVK, 142.84 fps against 140). A site that cannot prove a repeat is
// therefore excluded by name, not by omission.
inline bool ShouldUseDuplicatePresentWindow(PresentSite site, bool frameGenerationActive) {
    if (site == PresentSite::kAcquireBoundary) {
        return false;
    }
    return site == PresentSite::kDuplicateProne ||
           (site == PresentSite::kUniqueApplicationPresent && frameGenerationActive);
}

}  // namespace ce::fps_limiter_policy

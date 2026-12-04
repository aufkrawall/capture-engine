#pragma once

// The plain-data hand-offs between the phases of FpsLimiter::Apply(). The
// phases themselves are ordered in fps_limiter_detail/apply.h and each one
// keeps its state in its own apply_*.h; only the values they pass on live here,
// and only as plain scalars, so a phase boundary can never carry a policy
// object - or a decision already made on it - across.

#include "hook/pacing/fps_limiter_policy.h"

namespace ce::fps_limiter_detail {

// What a phase tells the coordinator: carry on with the next phase, or end this
// Apply() the way the inline code the phase was extracted from returned.
enum class ApplyPhaseOutcome {
    kContinue,
    kFinished,
};

// Everything PrepareApplyFrame resolved for one Apply() call: the configured
// targets, the frame-generation snapshot and the call site's own contract. The
// target selection arrives as the scalars it produced, never as the policy
// object, so no phase can rewrite a decision another phase already reads.
struct ApplyFrame {
    ce::fps_limiter_policy::PresentSite site = ce::fps_limiter_policy::PresentSite::kDuplicateProne;
    bool allowPostPresentReflexCadence = false;
    bool finalOutputBoundary = false;
    bool interposerOutput = false;
    int64_t nowQpc = 0;
    bool captureRequested = false;
    bool captureSyncEnabled = false;
    int captureSyncMultiplier = 0;
    bool generalEnabled = false;
    int generalFps = 0;
    int captureFps = 0;
    bool useVFR = false;
    uint32_t captureSyncMode = 0;
    uint32_t generalMode = 0;
    bool externalNativeCallbacks = false;
    ce::fg_runtime::RuntimeMode fgRuntimeMode = ce::fg_runtime::RuntimeMode::kOff;
    bool fgRuntimeSignaledActive = false;
    int fgRuntimeSignaledMultiplier = 1;
    bool externalNativeGameActive = false;
    bool recentD3DGameSleep = false;
    bool dlssgGenerationIdle = false;
    bool fgActive = false;
    int fgMultiplier = 1;
    const char* fgPacingProof = nullptr;
    bool injectVideoCaptureRequested = false;
    bool injectFinalOutputAvailable = false;
    bool limiterActive = false;
    int targetFps = 0;
    bool usingCaptureSync = false;
    bool captureSourceIsFinalOutput = false;
    int captureOutputEquivalentFps = 0;
    int generalTargetFps = 0;
    int displayCeilingTargetFps = 0;
    bool usesDisplayVblankCeiling = false;
    uint32_t configuredMode = 0;
    const char* constraintName = nullptr;
};

// The cadence targets ResolveApplyPacingPlan resolved. The render pair is the
// grid a game-owned Reflex Sleep paces, the present pair what this call site's
// own wait paces; see ce::fps_limiter_policy::LocalCadencePlan.
struct ApplyPacingPlan {
    int effectiveTargetFps = 0;
    int cadenceTargetFps = 0;
    int cadenceScale = 1;
    int presentTargetFps = 0;
    int nativeDriverTargetFps = 0;
    int renderCadenceTargetFps = 0;
    int renderCadenceScale = 1;
};

// The limiter mode one Apply() call resolved: the AUTO chain's decision, whether
// the user asked for Reflex by name, and whether an API-native backend can serve
// that mode here. Scalars only, like the two above, so no phase can rewrite a
// decision another phase already reads.
struct ApplyModePlan {
    uint32_t effectiveMode = 0;
    bool explicitReflexMode = false;
    bool externalNativeAvailable = false;
    bool d3dReflexAvail = false;
    bool nativeGamePacingActive = false;
};

}  // namespace ce::fps_limiter_detail

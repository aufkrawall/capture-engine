#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>

#include "common/capture/capture_pipeline_policy.h"
#include "common/ipc/shared_defs.h"
#include "hook/runtime/hook_common.h"
#include "hook/metrics/perf_logger.h"

// Shared capture cadence gating for all graphics APIs.
//
// Returns true if the current frame should be SKIPPED to maintain target FPS
// cadence.  Uses an atomic last-accepted timestamp with compare-and-swap so
// that concurrent Present threads (e.g. frame-generation paths) are handled
// lock-free.
//
// Overcapture: the gate publishes at the shared CFR source-publication rate.
// CFR needs candidates on both sides of an output-grid tick; otherwise a
// source that is merely close to the target FPS can still arrive just after a
// tick and force a repeat.  The encoder thread drops excess candidates before
// encode, so publication headroom buys smoothness without extra encoded frames.
//
// Publication spacing: this gate only limits excessive hook-side publication.
// It does not align to an output grid; the media thread owns CFR selection.
// A small early slack absorbs QPC/source jitter so a 240 Hz source is not
// accidentally reduced to every third frame for a 240 Hz publication cap.
//
// Each binary (hook DLL, Vulkan layer DLL) gets its own default state. A final
// output route can provide a separate state so a base-frame fallback never
// consumes its cadence budget.
using CaptureCadenceGateState = ce::capture_policy::FinalOutputCadenceState;

inline bool ShouldSkipCaptureForTargetCadenceAtUs(
    SharedMemoryLayout* shm, const char* apiTag, int64_t nowUs, CaptureCadenceGateState& gate,
    uint32_t headroomPermille = ce::capture_policy::kInjectCfrPublicationHeadroomPermille) {
    if (!shm) {
        return false;
    }

    if (!shm->runtimeState.IsInjectVideoCaptureRequested()) {
        return false;
    }

    const int captureFps = shm->fpsLimiter.GetCaptureFps();
    if (captureFps <= 0) {
        return false;
    }

    const uint32_t publicationFps = ce::capture_policy::GetInjectCfrSourcePublicationFps(
        static_cast<uint32_t>(captureFps), headroomPermille);
    const int64_t targetIntervalUs = ce::capture_policy::GetInjectCfrSourcePublicationIntervalUs(
        static_cast<uint32_t>(captureFps), headroomPermille);
    if (publicationFps == 0 || targetIntervalUs <= 0) {
        return false;
    }
    const int64_t minSpacingUs = ce::capture_policy::GetInjectCfrPublicationMinSpacingUs(targetIntervalUs);
    const int64_t earlySlackUs = ce::capture_policy::GetInjectCfrPublicationEarlySlackUs(targetIntervalUs);
    const int64_t resetThresholdUs = targetIntervalUs * 8;
    int64_t lastCaptureUs = gate.lastCaptureUs.load(std::memory_order_acquire);
    for (;;) {
        const auto step = ce::capture_policy::EvaluateCaptureCadenceStep(
            lastCaptureUs, nowUs, targetIntervalUs, minSpacingUs, resetThresholdUs);
        if (step.skip) {
            const uint64_t skipCount = gate.pacedCaptureSkipCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (skipCount <= 10 || (skipCount % 1000) == 0) {
                const uint64_t acceptedCount = gate.acceptedCaptureCount.load(std::memory_order_relaxed);
                HookLogImportant(
                    "%s: Pacing capture skip #%llu (until=%lldus interval=%lldus minSpacing=%lldus slack=%lldus "
                    "captureFps=%d publicationFps=%u accepted=%llu)",
                    apiTag, static_cast<unsigned long long>(skipCount),
                    static_cast<long long>(step.untilUs), static_cast<long long>(targetIntervalUs),
                    static_cast<long long>(minSpacingUs), static_cast<long long>(earlySlackUs), captureFps,
                    publicationFps, static_cast<unsigned long long>(acceptedCount));
            }
            return true;  // Skip
        }

        if (gate.lastCaptureUs.compare_exchange_weak(lastCaptureUs, step.nextAnchorUs, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
            gate.acceptedCaptureCount.fetch_add(1, std::memory_order_relaxed);
            return false;  // Capture this frame
        }
    }
}

// The gate a Present-site capture paces on. Exposed so a route that captures earlier in the
// same frame - before a third-party overlay draws into it - charges the frame it took here,
// and that site then skips a frame which is already captured.
inline CaptureCadenceGateState& DefaultCaptureCadenceGate() {
    static CaptureCadenceGateState s_defaultGate;
    return s_defaultGate;
}

// Charges `gate` a frame the caller already took, without asking it for a decision. A route that
// paces on its own gate calls this only once its capture succeeded: an attempt that failed took
// nothing and must stay available to the site it falls back to.
// Monotonic: the pre-overlay snapshot and the Present site can both charge this gate in the same
// frame, and the one that charges last may hold the earlier timestamp. Only a forward move is
// published, so a stale charge can never rewind the gate and let the next frame publish twice.
inline void NoteCaptureCadenceFrameTaken(CaptureCadenceGateState& gate, int64_t nowUs) {
    int64_t prev = gate.lastCaptureUs.load(std::memory_order_acquire);
    while (nowUs > prev && !gate.lastCaptureUs.compare_exchange_weak(prev, nowUs, std::memory_order_acq_rel,
                                                                    std::memory_order_acquire)) {
    }
}

inline bool ShouldSkipCaptureForTargetCadence(SharedMemoryLayout* shm, const char* apiTag) {
    return ShouldSkipCaptureForTargetCadenceAtUs(shm, apiTag, PerfLogger::GetQpcUs(), DefaultCaptureCadenceGate());
}

inline bool ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(
    SharedMemoryLayout* shm, const char* apiTag, int64_t nowUs, CaptureCadenceGateState& gate,
    bool clampedVirtualLead, int64_t estimatedIntervalUs,
    uint32_t headroomPermille = ce::capture_policy::kFinalOutputCfrPublicationHeadroomPermille) {
    if (shm && shm->runtimeState.IsInjectVideoCaptureRequested()) {
        const int captureFps = shm->fpsLimiter.GetCaptureFps();
        if (captureFps > 0) {
            const int64_t targetIntervalUs = ce::capture_policy::GetInjectCfrSourcePublicationIntervalUs(
                static_cast<uint32_t>(captureFps), headroomPermille);
            const int64_t minSpacingUs = ce::capture_policy::GetInjectCfrPublicationMinSpacingUs(targetIntervalUs);
            if (ce::capture_policy::ShouldBypassCadenceSkipForVirtualLeadClamp(clampedVirtualLead,
                                                                               estimatedIntervalUs, minSpacingUs)) {
                NoteCaptureCadenceFrameTaken(gate, nowUs);
                gate.acceptedCaptureCount.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
    }
    return ShouldSkipCaptureForTargetCadenceAtUs(shm, apiTag, nowUs, gate, headroomPermille);
}

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"
#include "hook/pacing/capture_pacing.h"

namespace {

namespace policy = ce::capture_policy;

void InitRecordingShm(SharedMemoryLayout& shm, int captureFps) {
    shm.runtimeState.captureRequested.store(true, std::memory_order_release);
    shm.runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested, true);
    shm.fpsLimiter.SetCaptureFps(captureFps);
}

// 144 Hz Reflex-capped DLSS MFG runs around 138.4 fps (7225 us/frame). With a
// 60 fps CFR final-output gate (publicationFps=120, minSpacing=7292 us), the
// old greedy gate skipped every second frame and collapsed publication to
// 69.3 fps. Advancing the cadence anchor keeps publication near 120 fps across
// all rates above 120 fps.
TEST(DlssMfgCaptureCadenceTest, PhaseAdvancingGateAvoidsTwoToOneCollapseAbovePublicationFps) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);

    for (const double sourceFps : {138.4, 144.0, 158.0, 165.0, 180.0, 225.0, 240.0}) {
        CaptureCadenceGateState gate;
        const double stepUs = 1'000'000.0 / sourceFps;
        const int totalFrames = static_cast<int>(std::llround(sourceFps * 5.0));
        int accepted = 0;
        int64_t prevAcceptedUs = 0;
        int64_t maxGapUs = 0;

        for (int i = 0; i < totalFrames; ++i) {
            const int64_t nowUs = 1'000'000 + static_cast<int64_t>(std::llround(i * stepUs));
            if (!ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", nowUs, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille)) {
                ++accepted;
                if (prevAcceptedUs > 0) {
                    maxGapUs = std::max(maxGapUs, nowUs - prevAcceptedUs);
                }
                prevAcceptedUs = nowUs;
            }
        }

        const double effectiveFps = static_cast<double>(accepted) / 5.0;
        EXPECT_GE(effectiveFps, 112.0) << "sourceFps=" << sourceFps << " collapsed instead of tracking ~120 fps";
        EXPECT_LE(effectiveFps, 122.0) << "sourceFps=" << sourceFps << " exceeded publication ceiling";
        EXPECT_LE(maxGapUs, 15'500) << "sourceFps=" << sourceFps << " produced an excessive gap";
        EXPECT_EQ(gate.acceptedCaptureCount.load(), static_cast<uint64_t>(accepted));
    }
}

TEST(DlssMfgCaptureCadenceTest, PhaseAdvancingGatePassesThroughAllFramesAtOrBelowPublicationFps) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);
    for (const double sourceFps : {30.0, 60.0, 90.0, 118.0, 120.0}) {
        CaptureCadenceGateState gate;
        const double stepUs = 1'000'000.0 / sourceFps;
        const int totalFrames = static_cast<int>(std::llround(sourceFps * 3.0));
        int skipped = 0;
        for (int i = 0; i < totalFrames; ++i) {
            const int64_t nowUs = 1'000'000 + static_cast<int64_t>(std::llround(i * stepUs));
            if (ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", nowUs, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille)) {
                ++skipped;
            }
        }
        EXPECT_EQ(skipped, 0) << "sourceFps=" << sourceFps;
    }
}

TEST(DlssMfgCaptureCadenceTest, EarlyArrivalDoesNotTriggerFalseRollbackRebaseOnNextBurstFrame) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);
    CaptureCadenceGateState gate;

    // Accept t=0 -> anchor=0.
    EXPECT_FALSE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'000'000, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille));
    // Early arrival inside slack (7300 >= 7292) -> accepted, anchor advances to 1'008'333 (> nowUs).
    EXPECT_FALSE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'007'300, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille));
    // A frame 200 us later (nowUs < anchor) must be skipped, NOT treated as a clock rollback.
    EXPECT_TRUE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'007'500, gate,
                                                      policy::kFinalOutputCfrPublicationHeadroomPermille));
    // A real backwards clock jump (> 1 target interval) still rebases cleanly.
    EXPECT_FALSE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 500'000, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille));
}

TEST(DlssMfgCaptureCadenceTest, StallRecoveryRebasesWithoutBurstCatchUpAndNoteFrameTakenStillDedupes) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);
    CaptureCadenceGateState gate;

    EXPECT_FALSE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'000'000, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille));
    // After a 25 ms stall (>= 2 * 8333 us), the next frame rebases to nowUs so a
    // back-to-back burst frame 500 us later is still rejected.
    EXPECT_FALSE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'025'000, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille));
    EXPECT_TRUE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 1'025'500, gate,
                                                      policy::kFinalOutputCfrPublicationHeadroomPermille));

    // Pre-third-party charge still prevents Present from taking the same frame.
    CaptureCadenceGateState chargedGate;
    NoteCaptureCadenceFrameTaken(chargedGate, 2'000'000);
    EXPECT_TRUE(ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", 2'000'100, chargedGate,
                                                      policy::kFinalOutputCfrPublicationHeadroomPermille));
}

}  // namespace

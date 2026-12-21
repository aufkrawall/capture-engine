#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"
#include "hook/pacing/capture_pacing.h"

namespace {

namespace policy = ce::capture_policy;

constexpr int64_t kQpcFreq = 10'000'000;

void InitRecordingShm(SharedMemoryLayout& shm, int captureFps) {
    shm.runtimeState.captureRequested.store(true, std::memory_order_release);
    shm.runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested, true);
    shm.fpsLimiter.SetCaptureFps(captureFps);
}

// Reproduces Talos 20261221_152250 DLSS FG 4x activation (15:28:59 / 15:30:12):
// warmup runs at ~68-92 fps (1x) followed by a 260 ms NGX CreateFeature pause,
// leaving the 1-second presentation-FPS average lagging around ~70-95 fps for
// ~500 ms after 4x bursts start at 138.4 fps (28.9 ms per 4-frame burst).
// Without burst-head arrival convergence and virtual-lead clamp gating, the
// virtual clock hit 37-47 lead clamps (~88 ms lead) and the 240 fps publication
// gate dropped 2-3 outputs from every burst.
TEST(RuntimeFinalOutputCadenceTest, BurstArrivalRateShrinksOverestimatedStartupIntervalWithoutDroppingFrames) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 120);  // publicationFps = 240, minSpacing = 3646 us

    policy::FinalOutputTimelineState timeline;
    CaptureCadenceGateState gate;

    int64_t nowQpc = 100'000'000;
    // 10 warmup 1x frames at ~68 fps (~14.7 ms) so estimatedIntervalQpc starts high.
    for (int i = 0; i < 10; ++i) {
        bool clamped = false;
        const int64_t tsQpc =
            policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 68.0f, true, &clamped);
        const int64_t estUs = timeline.estimatedIntervalQpc.load() / 10;
        EXPECT_FALSE(ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", tsQpc / 10, gate, clamped, estUs));
        nowQpc += 147'000;
    }
    ASSERT_GT(timeline.estimatedIntervalQpc.load(), 130'000);

    // 260 ms NGX creation pause, then 30 bursts of 4x DLSS FG at 138.4 fps (28.9 ms/burst, 800 us intra-burst)
    // while the lagging 1-second metrics window still reports 72..95 fps for the first ~500 ms.
    nowQpc += 2'600'000;
    int skipped = 0;
    int accepted = 0;
    int64_t previousTsQpc = 0;
    for (int burst = 0; burst < 30; ++burst) {
        const float laggingObservedFps = burst < 18 ? (72.0f + static_cast<float>(burst) * 1.5f) : 138.4f;
        for (int output = 0; output < 4; ++output) {
            const int64_t cbQpc = nowQpc + output * 8'000;  // 800 us apart on CPU
            bool clamped = false;
            const int64_t tsQpc =
                policy::NextFinalOutputTimestampQpc(timeline, cbQpc, kQpcFreq, laggingObservedFps, true, &clamped);
            EXPECT_GT(tsQpc, previousTsQpc);
            previousTsQpc = tsQpc;
            const int64_t estUs = timeline.estimatedIntervalQpc.load() / 10;
            if (ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", tsQpc / 10, gate, clamped, estUs)) {
                ++skipped;
            } else {
                ++accepted;
            }
        }
        nowQpc += 289'000;  // 28.9 ms per 4-frame burst (~138.4 fps)
    }

    EXPECT_EQ(skipped, 0) << "138.4 fps DLSS 4x startup must not drop frames under 240 fps publication cap";
    EXPECT_EQ(accepted, 120);
    EXPECT_LE(timeline.virtualLeadClampCount.load(), 6u)
        << "burst-head arrival convergence must prevent sustained virtual-lead clamping";
    EXPECT_NEAR(timeline.estimatedIntervalQpc.load(), 72'250, 2'000);
}

TEST(RuntimeFinalOutputCadenceTest, VirtualLeadClampBypassRespectsPublicationCeiling) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 120);  // final-output publicationFps = 240, targetInterval = 4166 us, minSpacing = 3646 us

    EXPECT_TRUE(policy::ShouldBypassCadenceSkipForVirtualLeadClamp(true, 7225, 3646));
    EXPECT_FALSE(policy::ShouldBypassCadenceSkipForVirtualLeadClamp(false, 7225, 3646));
    EXPECT_FALSE(policy::ShouldBypassCadenceSkipForVirtualLeadClamp(true, 2500, 3646));

    // Sub-cap stream (138 fps -> 7225 us >= 3646 us): clamped burst frame 500 us later is kept.
    {
        CaptureCadenceGateState gate;
        EXPECT_FALSE(ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", 1'000'000, gate, false, 7225));
        EXPECT_FALSE(ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", 1'000'500, gate, true, 7225));
        EXPECT_EQ(gate.acceptedCaptureCount.load(), 2u);
        EXPECT_EQ(gate.pacedCaptureSkipCount.load(), 0u);
    }

    // Above-cap stream (400 fps -> 2500 us < 3646 us): clamped burst frame 500 us later is still paced.
    {
        CaptureCadenceGateState gate;
        EXPECT_FALSE(ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", 1'000'000, gate, false, 2500));
        EXPECT_TRUE(ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "test", 1'000'500, gate, true, 2500));
        EXPECT_EQ(gate.acceptedCaptureCount.load(), 1u);
        EXPECT_EQ(gate.pacedCaptureSkipCount.load(), 1u);
    }
}

}  // namespace

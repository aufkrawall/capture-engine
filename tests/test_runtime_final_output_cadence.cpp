#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"
#include "hook/pacing/capture_pacing.h"
#include "source_fragment_reader.h"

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

// Reproduces Talos 20261221_152250 XeFG 2x (15:29:32-15:29:44, perf_metrics_4828.csv rows 7800-7829):
// 55 fps base (18.2 ms per application frame) where XeFG submits its generated + real pair ~1.4 ms apart
// on the CPU while the GPU/flip queue paces them ~9.1 ms apart (~110 output fps).
// The raw CPU cadence gate (minSpacing = 1823 us at 120 fps CFR / 3646 us at 60 fps CFR) dropped Output 2
// of every pair (recording ~55 fps instead of ~110 fps). Spreading the pair with FinalOutputTimelineState
// refined by SetPresentId preserves 100% of outputs with ~9.1 ms spacing under both 60 and 120 fps CFR.
TEST(RuntimeFinalOutputCadenceTest, XeFGTwoOutputCpuBurstAt55BaseFpsRetainsEveryOutputUnder120And60FpsCfr) {
    constexpr int64_t kBasePeriodQpc = 182'000;   // 18.2 ms (~54.95 base fps -> ~109.9 output fps)
    constexpr int64_t kIntraPairQpc = 14'000;     // 1.4 ms between generated and real Present1 on CPU
    constexpr int kBaseFrames = 60;

    // Baseline check: the raw CPU cadence gate drops Output 2 of every pair at 120 fps CFR.
    {
        SharedMemoryLayout shm;
        InitRecordingShm(shm, 120);
        CaptureCadenceGateState rawGate;
        int rawAccepted = 0;
        int64_t tQpc = 100'000'000;
        for (int f = 0; f < kBaseFrames; ++f) {
            for (int out = 0; out < 2; ++out) {
                const int64_t cbUs = (tQpc + out * kIntraPairQpc) / 10;
                if (!ShouldSkipCaptureForTargetCadenceAtUs(&shm, "raw", cbUs, rawGate)) {
                    ++rawAccepted;
                }
            }
            tQpc += kBasePeriodQpc;
        }
        EXPECT_EQ(rawAccepted, kBaseFrames);  // Half the outputs lost on the old raw-CPU path
    }

    for (const int captureFps : {60, 120}) {
        SharedMemoryLayout shm;
        InitRecordingShm(shm, captureFps);
        policy::FinalOutputTimelineState timeline;
        CaptureCadenceGateState gate;

        int accepted = 0;
        int skipped = 0;
        std::vector<int64_t> publishedUs;
        publishedUs.reserve(kBaseFrames * 2);

        int64_t tQpc = 100'000'000;
        for (int f = 0; f < kBaseFrames; ++f) {
            policy::ObserveFinalOutputSourcePresent(timeline, tQpc, kQpcFreq);
            for (int out = 0; out < 2; ++out) {
                const int64_t cbQpc = tQpc + out * kIntraPairQpc;
                bool clamped = false;
                const int64_t tsQpc =
                    policy::NextFinalOutputTimestampQpc(timeline, cbQpc, kQpcFreq, 110.0f, true, &clamped);
                const int64_t estUs = timeline.estimatedIntervalQpc.load() / 10;
                const int64_t tsUs = tsQpc / 10;
                if (ShouldSkipFinalOutputCaptureForTargetCadenceAtUs(&shm, "xefg", tsUs, gate, clamped, estUs)) {
                    ++skipped;
                } else {
                    ++accepted;
                    publishedUs.push_back(tsUs);
                }
            }
            tQpc += kBasePeriodQpc;
        }

        EXPECT_EQ(skipped, 0) << "captureFps=" << captureFps;
        EXPECT_EQ(accepted, kBaseFrames * 2) << "captureFps=" << captureFps;
        EXPECT_EQ(timeline.virtualLeadClampCount.load(), 0u) << "captureFps=" << captureFps;
        ASSERT_EQ(publishedUs.size(), static_cast<size_t>(kBaseFrames * 2));
        for (size_t i = 4; i < publishedUs.size(); ++i) {
            EXPECT_NEAR(static_cast<double>(publishedUs[i] - publishedUs[i - 1]), 9100.0, 200.0)
                << "captureFps=" << captureFps << " i=" << i;
        }
    }
}

TEST(RuntimeFinalOutputCadenceTest, RuntimeOwnedOutputWiringRoutesThroughFinalOutputCapturePlan) {
    const auto read = [](const char* rel) {
        return ce::test_source::ReadLogicalSource(std::filesystem::current_path() / rel);
    };
    const std::string runtimeSwapchain = read("hook/d3d12/dx12_hook_runtime_swapchain.cpp");
    const std::string stage4 = read("hook/d3d12/dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    const std::string drawMain = read("hook/d3d12/dx12_hook_process_session_draw_main.cpp");
    const std::string drawCapture = read("hook/d3d12/dx12_hook_process_session_draw_capture.cpp");
    const std::string preThirdParty = read("hook/d3d12/dx12_pre_third_party_capture.cpp");
    const std::string xefgHook = read("hook/xefg/xefg_hook.cpp");

    EXPECT_NE(runtimeSwapchain.find("DX12_PlanRuntimeOwnedOutputCapture("), std::string::npos);
    EXPECT_NE(runtimeSwapchain.find("DX12_IsRuntimeOwnedFinalOutputCaptureGenerating()"), std::string::npos);
    EXPECT_EQ(runtimeSwapchain.find("if (processCapture)"), std::string::npos);
    const size_t firstSlCheck = runtimeSwapchain.find("DX12_ShouldUseStreamlineFinalOutputCapture()");
    ASSERT_NE(firstSlCheck, std::string::npos);
    EXPECT_EQ(runtimeSwapchain.find("DX12_ShouldUseStreamlineFinalOutputCapture()", firstSlCheck + 1),
              std::string::npos);
    EXPECT_NE(stage4.find("cadenceSettledByFinalOutputPlan"), std::string::npos);
    EXPECT_NE(drawMain.find("currentBackBufferIdx, finalOutputMetadata)"), std::string::npos);
    EXPECT_NE(drawCapture.find("currentBackBufferIdx, finalOutputMetadata)"), std::string::npos);
    EXPECT_NE(preThirdParty.find("DX12_ShouldUseRuntimeOwnedFinalOutputCapture()"), std::string::npos);
    EXPECT_NE(xefgHook.find("DX12_ObserveRuntimeOwnedOutputSourcePresent()"), std::string::npos);
    EXPECT_NE(xefgHook.find("DX12_ResetRuntimeOwnedOutputCaptureTiming("), std::string::npos);
    EXPECT_NE(xefgHook.find("xefgSwapChainSetEnabled(1)"), std::string::npos);
    EXPECT_NE(xefgHook.find("xefgSwapChainSetNumInterpolatedFrames"), std::string::npos);
    EXPECT_NE(xefgHook.find("xefgSwapChainGetLastPresentStatus"), std::string::npos);
}

TEST(RuntimeFinalOutputCadenceTest, JitteredIntraBurstGapsOverTwoMsDoNotUnderestimateBurstArrivalInterval) {
    policy::FinalOutputTimelineState timeline;
    constexpr int64_t kBurstPeriodQpc = 480'000;  // 48.0 ms per 4-frame burst -> 12.0 ms/output (83.33 fps)
    constexpr int64_t kTrueIntervalQpc = 120'000;
    int64_t burstStart = 100'000'000;

    // Seed steady state at 83.33 fps.
    for (int burst = 0; burst < 6; ++burst) {
        const int64_t intraOffsets[4] = {0, 25'000, 50'000, 58'000};  // 2.5 ms jittered intra-burst gaps
        for (int out = 0; out < 4; ++out) {
            policy::NextFinalOutputTimestampQpc(timeline, burstStart + intraOffsets[out], kQpcFreq, 83.333f);
            EXPECT_NEAR(static_cast<double>(timeline.estimatedIntervalQpc.load()),
                        static_cast<double>(kTrueIntervalQpc), 4'000.0)
                << "burst=" << burst << " out=" << out;
        }
        burstStart += kBurstPeriodQpc;
    }
    EXPECT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()),
                static_cast<double>(kTrueIntervalQpc), 1'000.0);

    // 6x MFG (5 intra-burst gaps per burst) with 2.5 ms jitter must not trip the stale-threshold rebase.
    policy::FinalOutputTimelineState timeline6x;
    constexpr int64_t kBurstPeriod6xQpc = 600'000;  // 60.0 ms per 6-frame burst -> 10.0 ms/output (100 fps)
    constexpr int64_t kTrueInterval6xQpc = 100'000;
    int64_t burstStart6x = 100'000'000;
    for (int burst = 0; burst < 6; ++burst) {
        const int64_t intraOffsets[6] = {0, 25'000, 50'000, 75'000, 100'000, 110'000};
        for (int out = 0; out < 6; ++out) {
            policy::NextFinalOutputTimestampQpc(timeline6x, burstStart6x + intraOffsets[out], kQpcFreq, 100.0f);
        }
        burstStart6x += kBurstPeriod6xQpc;
    }
    EXPECT_NEAR(static_cast<double>(timeline6x.measuredArrivalIntervalQpc.load()),
                static_cast<double>(kTrueInterval6xQpc), 1'000.0);
}

TEST(RuntimeFinalOutputCadenceTest, LargeBurstHeadOrNonStallHitchDoesNotBlockSlowdownClearOrWindowClose) {
    // 1. Bursted 83.33 fps 4x (42.2 ms burst-head gap -> old burstGapThresholdQpc = 21.1 ms)
    // dropping to 50 fps 1x (20.0 ms gaps < 21.1 ms) must immediately clear the stale 12 ms
    // arrival authority instead of keeping it until TTL/250 ms rebase.
    {
        policy::FinalOutputTimelineState timeline;
        constexpr int64_t kBurstPeriodQpc = 480'000;
        const int64_t intraOffsets[4] = {0, 25'000, 50'000, 58'000};
        int64_t burstStart = 100'000'000;
        // 3 bursts close a window at burst 2 head (measured = 12 ms), then burst 3 head lifts
        // arrivalWindowMaxGapQpc to 42.2 ms while the new window is still open (< 50 ms span).
        for (int burst = 0; burst < 4; ++burst) {
            const int count = (burst == 3) ? 1 : 4;
            for (int out = 0; out < count; ++out) {
                policy::NextFinalOutputTimestampQpc(timeline, burstStart + intraOffsets[out], kQpcFreq, 83.333f);
            }
            if (burst < 3)
                burstStart += kBurstPeriodQpc;
        }
        ASSERT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()), 120'000.0, 1'000.0);
        ASSERT_GT(timeline.arrivalWindowMaxGapQpc.load(), 400'000);

        int64_t nowQpc = burstStart + 200'000;  // 50 fps 1x (20 ms gap < 42.2 / 2 = 21.1 ms)
        policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 50.0f);
        EXPECT_EQ(timeline.measuredArrivalIntervalQpc.load(), 0)
            << "50 fps 1x gap after 42.2 ms burst-head gap must clear stale 12 ms authority";
        EXPECT_EQ(timeline.arrivalWindowMaxGapQpc.load(), 0);
    }

    // 2. Single 100 ms non-stall hitch (< 167 ms) followed by steady 120 fps (8.33 ms gaps)
    // must rebase after kMaxDLSSFGMultiplier sub-threshold gaps and close a fresh arrival window
    // well before the 250 ms span fallback.
    {
        policy::FinalOutputTimelineState timeline;
        int64_t nowQpc = 100'000'000;
        policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 60.0f);
        nowQpc += 1'000'000;  // 100 ms hitch (< 167 ms stall boundary) -> windowMaxGapQpc = 100 ms
        policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 60.0f);
        ASSERT_EQ(timeline.arrivalWindowMaxGapQpc.load(), 1'000'000);

        // Resume steady 120 fps for 18 frames (~150 ms total, well under 250 ms).
        constexpr int64_t k120FpsGapQpc = 83'333;
        for (int i = 0; i < 18; ++i) {
            nowQpc += k120FpsGapQpc;
            policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 60.0f);
        }
        EXPECT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()),
                    static_cast<double>(k120FpsGapQpc), 1'000.0)
            << "steady 120 fps after a 100 ms hitch must close a fresh window before 250 ms";
        EXPECT_NEAR(static_cast<double>(timeline.estimatedIntervalQpc.load()),
                    static_cast<double>(k120FpsGapQpc), 2'000.0);
    }
}

// 240 fps from 4x frame generation: half an output interval is 2.08 ms, so a 2.1 ms gap between two outputs of one burst
// is as long as the gap in front of a burst. It must not count as one: the pause before the next real burst then belongs
// to a single output, looks like a drop to 74 fps, and the measured rate is thrown away.
TEST(RuntimeFinalOutputCadenceTest, AGapInsideABurstIsNotTakenForASlowdown) {
    constexpr int64_t kBurstPeriodQpc = 166'667;
    constexpr double kOutputIntervalQpc = 41'667.0;
    const std::array<std::array<int64_t, 4>, 4> jitteredBursts = {{
        {0, 5'000, 10'000, 31'500},   // the last output late
        {0, 5'000, 26'500, 31'500},   // one in the middle
        {0, 21'500, 26'500, 31'500},  // the first after the head
        {0, 5'000, 10'000, 63'000},   // far more than half an interval
    }};
    for (size_t shape = 0; shape < jitteredBursts.size(); ++shape) {
        policy::FinalOutputTimelineState timeline;
        int64_t burstStart = 100'000'000;
        for (int burst = 0; burst < 8; ++burst, burstStart += kBurstPeriodQpc) {
            for (const int64_t offset : {0, 5'000, 10'000, 15'000})
                policy::NextFinalOutputTimestampQpc(timeline, burstStart + offset, kQpcFreq, 240.0f);
        }
        ASSERT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()), kOutputIntervalQpc, 500.0);

        for (int burst = 0; burst < 12; ++burst, burstStart += kBurstPeriodQpc) {
            for (const int64_t offset : jitteredBursts[shape]) {
                policy::NextFinalOutputTimestampQpc(timeline, burstStart + offset, kQpcFreq, 240.0f);
                EXPECT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()), kOutputIntervalQpc, 4'000.0)
                    << "shape=" << shape << " burst=" << burst << " offset=" << offset;
            }
        }

        // A real drop to 60 fps without frame generation still ends the measured rate within two frames.
        for (int frame = 0; frame < 3; ++frame, burstStart += kBurstPeriodQpc)
            policy::NextFinalOutputTimestampQpc(timeline, burstStart, kQpcFreq, 60.0f);
        const int64_t afterDrop = timeline.measuredArrivalIntervalQpc.load();
        EXPECT_TRUE(afterDrop == 0 || afterDrop > 120'000) << "shape=" << shape << " afterDrop=" << afterDrop;
    }
}

// Reproduces FlowXeFGCapture's mid-recording 2x -> 4x switch at 144 Hz base:
// resetting only the clock (preserving captureEpochActive) keeps Frame 0's SetPresentId
// source boundary intact across Output 0 so Frame 1 locks the 1736 us 4x interval immediately
// without accumulating >6 intervals of stale 2x virtual lead and clamping to previous + 1 (0.1 us).
TEST(RuntimeFinalOutputCadenceTest, MidRecordingFactorSwitchPreservesFirstSourcePresentBoundary) {
    policy::FinalOutputTimelineState timeline;
    ASSERT_TRUE(policy::UpdateFinalOutputCaptureEpoch(timeline, true));

    // Mid-recording factor switch (2x -> 4x) resets clock state while keeping the recording epoch open.
    policy::ResetFinalOutputTimelineClock(timeline);

    constexpr int64_t kBasePeriodQpc = 69'444;  // 144 Hz base
    constexpr int64_t kOutputSpacingQpc = 17'361;  // 576 Hz 4x
    int64_t frameStartQpc = 100'000'000;
    std::vector<int64_t> timestamps;
    for (int frame = 0; frame < 6; ++frame) {
        policy::ObserveFinalOutputSourcePresent(timeline, frameStartQpc, kQpcFreq);
        for (int out = 0; out < 4; ++out) {
            ASSERT_FALSE(policy::UpdateFinalOutputCaptureEpoch(timeline, true));
            bool clamped = false;
            const int64_t tsQpc = policy::NextFinalOutputTimestampQpc(
                timeline, frameStartQpc + out * kOutputSpacingQpc, kQpcFreq, 288.0f /* stale 2x FPS */, true, &clamped);
            EXPECT_FALSE(clamped) << "frame=" << frame << " out=" << out;
            timestamps.push_back(tsQpc);
        }
        frameStartQpc += kBasePeriodQpc;
    }

    EXPECT_EQ(timeline.virtualLeadClampCount.load(), 0u);
    ASSERT_GE(timestamps.size(), 24u);
    for (size_t i = 8; i < timestamps.size(); ++i) {
        EXPECT_NEAR(static_cast<double>(timestamps[i] - timestamps[i - 1]), static_cast<double>(kOutputSpacingQpc), 100.0)
            << "i=" << i;
    }
}

TEST(RuntimeFinalOutputCadenceTest, RateDropAndStallClearStaleFasterArrivalAuthority) {
    // 1. Smooth drop from 240 fps (4.167 ms) to 60 fps (16.667 ms) without a >167 ms stall.
    {
        policy::FinalOutputTimelineState timeline;
        int64_t nowQpc = 100'000'000;
        for (int i = 0; i < 20; ++i) {
            policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 240.0f);
            nowQpc += 41'667;
        }
        ASSERT_NEAR(static_cast<double>(timeline.measuredArrivalIntervalQpc.load()), 41'667.0, 500.0);

        // Drop immediately to 60 fps: even before 4 callbacks close a new window, the stale 4.167 ms
        // arrival authority must not override observedOutputFps=60 and ratchet the estimate back down.
        nowQpc += 166'667 - 41'667;
        for (int i = 0; i < 3; ++i) {
            policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 60.0f);
            EXPECT_GT(timeline.estimatedIntervalQpc.load(), 140'000) << "60 fps frame " << i;
            nowQpc += 166'667;
        }
    }

    // 2. Stall > 167 ms after 240 fps clears the pre-stall arrival authority immediately.
    {
        policy::FinalOutputTimelineState timeline;
        int64_t nowQpc = 100'000'000;
        for (int i = 0; i < 20; ++i) {
            policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 240.0f);
            nowQpc += 41'667;
        }
        ASSERT_GT(timeline.measuredArrivalIntervalQpc.load(), 0);

        nowQpc += 2'000'000;  // 200 ms stall (> 167 ms maxGapQpc)
        policy::NextFinalOutputTimestampQpc(timeline, nowQpc, kQpcFreq, 60.0f);
        EXPECT_EQ(timeline.measuredArrivalIntervalQpc.load(), 0);
        EXPECT_EQ(timeline.arrivalIntervalAuthorityQpc.load(), 0);
        EXPECT_NEAR(static_cast<double>(timeline.estimatedIntervalQpc.load()), 166'667.0, 2'000.0);
    }
}

}  // namespace

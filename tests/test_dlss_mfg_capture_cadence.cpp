#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <tuple>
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

TEST(DlssMfgCaptureCadenceTest, InjectCopyPipelineDelayAddsNoOverheadForFastNonFgGames) {
    constexpr int64_t kFreq = 10'000'000;
    policy::InjectCopyPipelineDelayInputs in;
    in.avContentDelayQpc = (kFreq * 16) / 1000;
    in.observedCopyWallLagQpc = (kFreq * 2) / 1000;  // fast 2 ms GPU copy
    in.observedVirtualLeadQpc = 0;
    in.sourceIntervalQpc = kFreq / 120;
    in.outputIntervalQpc = kFreq / 60;
    in.publicationIntervalQpc = kFreq / 240;
    in.qpcFrequency = kFreq;
    in.retentionCeilingFrames = 14;
    in.finalOutputPath = false;

    const auto d = policy::ComputeInjectCopyPipelineDelay(in);
    EXPECT_EQ(d.extraDelayQpc, 0);
    EXPECT_EQ(d.effectiveDelayQpc, in.avContentDelayQpc);
    EXPECT_STREQ(d.reason, "none");

    // Even with zero audio delay, sub-threshold GPU copies add zero extra delay.
    in.avContentDelayQpc = 0;
    const auto dZero = policy::ComputeInjectCopyPipelineDelay(in);
    EXPECT_EQ(dZero.extraDelayQpc, 0);
    EXPECT_STREQ(dZero.reason, "none");
}

TEST(DlssMfgCaptureCadenceTest, InjectCopyPipelineDelayCovers6xMfgCopyLatencyWithoutStarvingTexturePool) {
    constexpr int64_t kFreq = 10'000'000;
    // Matches white2: 6x MFG at 138.4 fps (23.1 base fps), 60 fps CFR, 16.37 ms audio delay,
    // 18 ms warmup GPU copy lag, 34 ms virtual lead, 16-slot shared texture pool (ceiling=14).
    policy::InjectCopyPipelineDelayInputs in;
    in.avContentDelayQpc = 163'680;
    in.observedCopyWallLagQpc = 180'000;
    in.observedVirtualLeadQpc = 340'000;
    in.sourceIntervalQpc = 72'250;
    in.outputIntervalQpc = kFreq / 60;
    in.publicationIntervalQpc = kFreq / 120;
    in.qpcFrequency = kFreq;
    in.retentionCeilingFrames = 14;
    in.finalOutputPath = true;

    const auto d = policy::ComputeInjectCopyPipelineDelay(in);
    EXPECT_GT(d.extraDelayQpc, 150'000);       // > 15 ms extra reserve
    EXPECT_GE(d.effectiveDelayQpc, 340'000);   // >= 34 ms total, absorbing 20-30 ms GPU spikes
    EXPECT_LE(d.effectiveDelayQpc, d.maxSafeTotalDelayQpc);
    EXPECT_STREQ(d.reason, "measured-copy-lag");

    // When 120 fps CFR at 240 fps 6x MFG has a tight 14-slot texture pool, the cap bounds extra delay
    // so (virtualLead + effectiveDelay) fits inside (retentionCeiling - safety) slots.
    policy::InjectCopyPipelineDelayInputs tight = in;
    tight.avContentDelayQpc = 100'000;
    tight.observedCopyWallLagQpc = 250'000;
    tight.observedVirtualLeadQpc = 208'000;  // 5 * 4.17 ms
    tight.sourceIntervalQpc = kFreq / 240;
    tight.outputIntervalQpc = kFreq / 120;
    tight.publicationIntervalQpc = kFreq / 240;
    const auto dTight = policy::ComputeInjectCopyPipelineDelay(tight);
    EXPECT_LE(dTight.effectiveDelayQpc + tight.observedVirtualLeadQpc,
              static_cast<int64_t>(tight.retentionCeilingFrames - policy::kInjectCopyPipelineRetentionSafetyFrames) *
                  tight.publicationIntervalQpc);
    EXPECT_STREQ(dTight.reason, "capped-by-texture-pool");
}

// End-to-end replay of a 6x DLSS MFG stream (23.1 base fps -> 138.6 output fps,
// 6 Presents bursted in 2 ms every 43.3 ms, GPU copies completing 18-29 ms after
// Present, 16.37 ms audio loopback delay, 60 fps CFR): proves the combined
// virtual-clock, phase-advancing gate, and copy-pipeline reserve fixes eliminate
// pending-tail repeat+skip starvation while staying within the 14-slot ceiling.
TEST(DlssMfgCaptureCadenceTest, EndToEndSixTimesMfgReplayEliminatesPendingCopyStarvation) {
    constexpr int64_t kFreq = 10'000'000;
    constexpr int64_t kOutputIntervalQpc = kFreq / 60;
    constexpr int64_t kAvDelayQpc = 163'680;  // 16.368 ms
    constexpr float kOutputFps = 138.6f;
    constexpr int64_t kDisplayIntervalQpc = 72'150;
    constexpr int64_t kIntraBurstStepQpc = 4'000;

    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);

    policy::FinalOutputTimelineState timeline;
    CaptureCadenceGateState gate;
    struct PublishedFrame {
        int64_t tsQpc;
        int64_t enqueueQpc;
        int64_t copyDoneQpc;
    };
    std::vector<PublishedFrame> published;
    int64_t burstStartQpc = 100'000'000;
    for (int burst = 0; burst < 120; ++burst) {
        // Warmup bursts (0..19) have 18 ms copy latency; live bursts (20..119) spike to 22-29 ms.
        const int64_t copyLatencyQpc = (burst < 20) ? 180'000 : ((burst % 3 == 0) ? 290'000 : 220'000);
        for (int i = 0; i < 6; ++i) {
            const int64_t cbQpc = burstStartQpc + i * kIntraBurstStepQpc;
            const int64_t tsQpc = policy::NextFinalOutputTimestampQpc(timeline, cbQpc, kFreq, kOutputFps);
            const int64_t tsUs = tsQpc / 10;
            if (!ShouldSkipCaptureForTargetCadenceAtUs(&shm, "replay", tsUs, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille)) {
                published.push_back({tsQpc, cbQpc + 1'200, cbQpc + copyLatencyQpc});
            }
        }
        burstStartQpc += kDisplayIntervalQpc * 6;
    }
    ASSERT_EQ(timeline.virtualLeadClampCount.load(), 0u);
    ASSERT_GT(published.size(), 550u);  // ~115-120 fps over 5.2 s (not ~69 fps)

    // Measure copy latency during warmup and compute the inject copy-pipeline reserve.
    policy::InjectCopyLagTracker tracker;
    for (const auto& f : published) {
        if (f.enqueueQpc < 100'000'000 + 8'000'000) {
            tracker.ObservePendingFrame(f.copyDoneQpc - 1'000, f.tsQpc, f.enqueueQpc, /*live=*/false);
        }
    }
    policy::InjectCopyPipelineDelayInputs delayIn;
    delayIn.avContentDelayQpc = kAvDelayQpc;
    delayIn.observedCopyWallLagQpc = tracker.warmupMaxCopyWallQpc;
    delayIn.observedVirtualLeadQpc = tracker.warmupMaxVirtualLeadQpc;
    delayIn.sourceIntervalQpc = kDisplayIntervalQpc;
    delayIn.outputIntervalQpc = kOutputIntervalQpc;
    delayIn.publicationIntervalQpc = kFreq / 120;
    delayIn.qpcFrequency = kFreq;
    delayIn.retentionCeilingFrames = 14;
    delayIn.finalOutputPath = true;
    const auto delayDecision = policy::ComputeInjectCopyPipelineDelay(delayIn);
    ASSERT_GT(delayDecision.extraDelayQpc, 0);

    auto runLiveCfr = [&](int64_t effectiveDelayQpc) {
        std::deque<PublishedFrame> buf;
        size_t nextPub = 0;
        const int64_t startWallQpc = 100'000'000 + 8'600'000;
        const int64_t endWallQpc = published.back().enqueueQpc - 500'000;
        while (nextPub < published.size() && published[nextPub].enqueueQpc <= startWallQpc) {
            buf.push_back(published[nextPub++]);
        }
        // Discard frames older than the go-live target (like SelectInjectCfrStartFrame).
        const int64_t startTarget = startWallQpc - effectiveDelayQpc;
        while (buf.size() > 1 && buf[1].tsQpc <= startTarget) {
            buf.pop_front();
        }
        int64_t lastEmitted = buf.front().tsQpc;
        buf.pop_front();

        int duplicates = 0;
        int pendingStarves = 0;
        size_t maxBuf = 0;
        const int64_t leadTol = policy::GetInjectCfrSelectionLeadToleranceQpc(kOutputIntervalQpc);
        for (int64_t wall = startWallQpc + kOutputIntervalQpc; wall <= endWallQpc; wall += kOutputIntervalQpc) {
            while (nextPub < published.size() && published[nextPub].enqueueQpc <= wall) {
                buf.push_back(published[nextPub++]);
            }
            maxBuf = std::max(maxBuf, buf.size());
            while (buf.size() > 14) {
                buf.pop_front();
            }
            auto completionAt = [&](size_t idx) {
                return buf[idx].copyDoneQpc <= wall ? policy::InjectFrameCopyCompletion::kComplete
                                                    : policy::InjectFrameCopyCompletion::kPending;
            };
            size_t tail = policy::ExtendInjectTailOverPendingCopies(buf.size(), 1, completionAt);
            tail = policy::ReleaseSettledInjectTailFrames(buf.size(), tail, completionAt);
            size_t avail = buf.size() > tail ? buf.size() - tail : 0;
            while (avail > 0 && buf.front().tsQpc <= lastEmitted) {
                buf.pop_front();
                --avail;
            }
            const int64_t target = wall - effectiveDelayQpc;
            if (avail == 0) {
                ++duplicates;
                if (!buf.empty() && tail >= buf.size()) {
                    ++pendingStarves;
                }
                continue;
            }
            size_t best = 0;
            int64_t bestDist = std::llabs(buf[0].tsQpc - target);
            for (size_t i = 1; i < avail; ++i) {
                const int64_t dist = std::llabs(buf[i].tsQpc - target);
                if (dist < bestDist) {
                    best = i;
                    bestDist = dist;
                }
            }
            const auto decision = policy::DecideCfrNearestPlayout(buf[best].tsQpc, target, leadTol, lastEmitted);
            if (!decision.emit) {
                ++duplicates;
            } else {
                lastEmitted = buf[best].tsQpc;
                buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(best + 1));
            }
        }
        return std::tuple<int, int, size_t>{duplicates, pendingStarves, maxBuf};
    };

    const auto [dupsWithoutReserve, starvesWithoutReserve, maxBufOld] = runLiveCfr(kAvDelayQpc);
    const auto [dupsWithReserve, starvesWithReserve, maxBufNew] = runLiveCfr(delayDecision.effectiveDelayQpc);
    (void)maxBufOld;
    EXPECT_GT(starvesWithoutReserve, 10) << "16.37 ms audio delay alone must starve on 22-29 ms GPU copies";
    EXPECT_GT(dupsWithoutReserve, 10);
    EXPECT_EQ(starvesWithReserve, 0) << "copy-pipeline reserve must eliminate pending-tail starvation";
    EXPECT_EQ(dupsWithReserve, 0) << "60 fps CFR over smooth 138.6 fps 6x MFG must emit zero duplicates";
    EXPECT_LE(maxBufNew, 14u) << "must stay inside the 16-slot shared texture retention ceiling";
}

TEST(DlssMfgCaptureCadenceTest, FinalOutputOrderingPassIsIdempotentAndDoesNotRatchetOnMixedDomains) {
    struct BufferedSlot {
        int64_t rawTimestamp = 0;
        int64_t resolvedTimestamp = 0;
        int64_t timestamp = 0;
        bool resolved = false;
    };

    // Reproduces the 6x -> 2x DLSS FG switch where correlationPhaseUs shifts by +10 ms
    // while kClaimed/fallback frames remain on the virtual clock interleaved with resolved frames.
    constexpr int64_t kBaseQpc = 381'296'000'000;
    constexpr int64_t kStepQpc = 72'250;     // 7.225 ms at 10 MHz QPC
    constexpr int64_t kResidualQpc = 100'000;  // +10.0 ms transient cadence residual
    std::vector<BufferedSlot> slots;
    for (int i = 0; i < 12; ++i) {
        BufferedSlot s;
        s.rawTimestamp = kBaseQpc + static_cast<int64_t>(i) * kStepQpc;
        s.resolved = (i % 2 == 0);  // alternating resolved and fallback/claimed frames
        s.resolvedTimestamp = s.resolved ? s.rawTimestamp + kResidualQpc : 0;
        s.timestamp = s.resolved ? s.resolvedTimestamp : s.rawTimestamp;
        slots.push_back(s);
    }

    auto runOrderingPass = [&](int64_t lastEmittedQpc) {
        policy::FinalOutputTimestampOrderState order;
        order.previousQpc = lastEmittedQpc;
        for (auto& s : slots) {
            const bool hasResolved = s.resolved && s.resolvedTimestamp > 0;
            const int64_t candidate =
                policy::SelectFinalOutputOrderCandidateQpc(s.rawTimestamp, s.resolvedTimestamp, s.resolved);
            s.timestamp = policy::PreserveFinalOutputTimestampOrder(order, candidate, hasResolved);
        }
        return order;
    };

    const int64_t initialLastEmitted = kBaseQpc - kStepQpc;
    const auto firstOrder = runOrderingPass(initialLastEmitted);
    std::vector<int64_t> firstPassTimestamps;
    firstPassTimestamps.reserve(slots.size());
    for (const auto& s : slots) {
        firstPassTimestamps.push_back(s.timestamp);
    }

    // Repeated encoder ticks (1000 passes = ~8.3s at 120 fps) must be bit-identical:
    // previously, mutating timestamp in place compounded shifts exponentially into int64 overflow.
    for (int pass = 0; pass < 1000; ++pass) {
        runOrderingPass(initialLastEmitted);
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        EXPECT_EQ(slots[i].timestamp, firstPassTimestamps[i]) << "pass idempotence broke at index=" << i;
        if (i > 0) {
            EXPECT_GT(slots[i].timestamp, slots[i - 1].timestamp) << "strict order broke at index=" << i;
        }
        if (slots[i].resolved) {
            EXPECT_EQ(slots[i].timestamp, slots[i].resolvedTimestamp)
                << "fallback dip must not ratchet subsequent resolved frame at index=" << i;
        }
    }
    EXPECT_EQ(firstOrder.accumulatedShiftQpc, 0);
    EXPECT_GT(firstOrder.virtualAccumulatedShiftQpc, 0);

    // Emitting frames one by one must never ratchet the remaining tail forward either.
    int64_t lastEmitted = initialLastEmitted;
    while (!slots.empty()) {
        runOrderingPass(lastEmitted);
        EXPECT_GT(slots.front().timestamp, lastEmitted);
        if (slots.front().resolved) {
            EXPECT_EQ(slots.front().timestamp, slots.front().resolvedTimestamp);
        }
        lastEmitted = slots.front().timestamp;
        slots.erase(slots.begin());
    }
}

TEST(DlssMfgCaptureCadenceTest, PreserveFinalOutputTimestampOrderSaturatesNearInt64Limits) {
    policy::FinalOutputTimestampOrderState state;
    state.previousQpc = std::numeric_limits<int64_t>::max() - 2;
    EXPECT_EQ(policy::PreserveFinalOutputTimestampOrder(state, 100, true),
              std::numeric_limits<int64_t>::max() - 1);
    EXPECT_EQ(policy::PreserveFinalOutputTimestampOrder(state, 200, true),
              std::numeric_limits<int64_t>::max());
    EXPECT_EQ(policy::PreserveFinalOutputTimestampOrder(state, 300, true),
              std::numeric_limits<int64_t>::max());

    policy::FinalOutputTimestampOrderState minState;
    minState.previousQpc = 1'000;
    EXPECT_EQ(policy::PreserveFinalOutputTimestampOrder(minState, std::numeric_limits<int64_t>::min() + 10, false),
              1'001);
}

TEST(DlssMfgCaptureCadenceTest, EngineReplaySixToTwoMfgSwitchWithClaimedSamplesNeverFreezes) {
    // Drives the exact production FinalOutputDisplayTimingEngine against a synthetic SharedDisplayTiming
    // stream reproducing Talos's 6x -> 2x -> 4x -> 6x DLSS MFG switches at 120 fps CFR (138.4 fps output,
    // 32 ms audio delay, 24 ms ETW display latency, and dropped/claimed display samples during transitions).
    struct ReplayFrame {
        uint32_t ringIndex = 0;
        uint32_t frameIndex = 0;
        uint32_t captureFlags = 0;
        uint64_t displayTimingSequence = 0;
        uint32_t displayTimingGeneration = 0;
        int64_t rawTimestamp = 0;
        int64_t resolvedTimestamp = 0;
        int64_t timestamp = 0;
    };

    constexpr int64_t kQpcFreq = 10'000'000;
    constexpr int64_t kCfrStepQpc = 83'333;    // 120 fps CFR
    constexpr int64_t kOutStepQpc = 72'250;    // 138.4 fps output
    constexpr int64_t kAvDelayQpc = 320'000;   // 32 ms
    constexpr int64_t kEtwDelayQpc = 240'000;  // 24 ms ETW reordering delay
    constexpr int64_t kLeadTolQpc = kCfrStepQpc / 2;

    SharedDisplayTiming timing{};
    timing.Reset(100, 100, DisplayTimingStatus::Active);

    policy::FinalOutputDisplayTimingEngine engine;
    std::deque<ReplayFrame> buffered;
    struct PendingDisplaySample {
        int64_t publishAtQpc = 0;
        int64_t displayQpc = 0;
    };
    std::deque<PendingDisplaySample> pendingDisplay;

    int64_t wall = 3'800'000'000;
    int64_t nextProduceQpc = wall;
    uint32_t frameIdx = 1;
    int64_t lastEmitted = 0;
    int64_t maxFutureLeadQpc = 0;
    int64_t maxDeviationFromRawQpc = 0;
    int consecutiveDups = 0;
    int maxConsecutiveDups = 0;
    int totalEmitted = 0;

    // 4 seconds at 120 fps = 480 CFR ticks.
    for (int tick = 0; tick < 480; ++tick) {
        wall += kCfrStepQpc;

        // Multiplier phase profile: 6x (-32 ms) -> 2x (-22 ms, +10 ms jump) -> 4x (-28 ms) -> 6x (-32 ms).
        int64_t phaseOffsetQpc = -320'000;
        if (tick >= 120 && tick < 240)
            phaseOffsetQpc = -220'000;
        else if (tick >= 240 && tick < 360)
            phaseOffsetQpc = -280'000;

        // Publish any delayed ETW display samples whose arrival time has passed.
        while (!pendingDisplay.empty() && pendingDisplay.front().publishAtQpc <= wall) {
            const int64_t dispUs = pendingDisplay.front().displayQpc / 10;
            timing.Publish(dispUs, dispUs, 0, /*screenTimeResolved=*/true);
            pendingDisplay.pop_front();
        }

        // Produce new final-output frames due by `wall`.
        const size_t firstNew = buffered.size();
        while (nextProduceQpc <= wall) {
            const auto watermark = policy::CaptureDisplayTimingPublicationWatermark(timing);
            ReplayFrame f;
            f.ringIndex = frameIdx;
            f.frameIndex = frameIdx;
            f.captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT |
                             SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
            f.displayTimingSequence = watermark.sequence;
            f.displayTimingGeneration = watermark.generation;
            f.rawTimestamp = nextProduceQpc;
            f.timestamp = nextProduceQpc;
            buffered.push_back(f);

            // Drop occasional display samples right around the 6x -> 2x switch so kClaimed/fallback
            // frames interleave with resolved frames (exact trigger from session 20261220_194939).
            const bool dropSample = (tick >= 118 && tick <= 150 && (frameIdx % 3 == 0));
            if (!dropSample) {
                pendingDisplay.push_back(PendingDisplaySample{
                    nextProduceQpc + kEtwDelayQpc, nextProduceQpc + phaseOffsetQpc});
            }
            nextProduceQpc += kOutStepQpc;
            ++frameIdx;
        }

        engine.Refresh(timing, buffered, firstNew, lastEmitted, kQpcFreq);

        // Verify strict monotonicity and bounded deviation from rawTimestamp on every tick.
        for (size_t i = 0; i < buffered.size(); ++i) {
            if (i > 0) {
                ASSERT_GT(buffered[i].timestamp, buffered[i - 1].timestamp)
                    << "non-monotonic timestamp at tick=" << tick << " idx=" << i;
            }
            if (lastEmitted > 0) {
                ASSERT_GT(buffered[i].timestamp, lastEmitted)
                    << "regressed behind lastEmitted at tick=" << tick << " idx=" << i;
            }
            const int64_t dev = std::llabs(buffered[i].timestamp - buffered[i].rawTimestamp);
            maxDeviationFromRawQpc = std::max(maxDeviationFromRawQpc, dev);
        }

        // Cap retention to 14 frames (same as 16-slot shared texture pool).
        while (buffered.size() > 14) {
            buffered.pop_front();
        }

        if (tick < 6 || buffered.empty())
            continue;

        const int64_t target = wall - kAvDelayQpc;
        size_t best = 0;
        int64_t bestDist = std::llabs(buffered[0].timestamp - target);
        for (size_t i = 1; i < buffered.size(); ++i) {
            const int64_t dist = std::llabs(buffered[i].timestamp - target);
            if (dist < bestDist) {
                best = i;
                bestDist = dist;
            }
        }
        const auto decision =
            policy::DecideCfrNearestPlayout(buffered[best].timestamp, target, kLeadTolQpc, lastEmitted);
        if (decision.emit) {
            ASSERT_GT(buffered[best].timestamp, lastEmitted);
            lastEmitted = buffered[best].timestamp;
            buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(best + 1));
            consecutiveDups = 0;
            ++totalEmitted;
        } else {
            maxFutureLeadQpc = std::max(maxFutureLeadQpc, buffered[best].timestamp - target);
            ++consecutiveDups;
            maxConsecutiveDups = std::max(maxConsecutiveDups, consecutiveDups);
        }
    }

    const auto& metrics = engine.Metrics();
    EXPECT_GT(metrics.resolvedCount, 300u);
    EXPECT_GT(metrics.claimedCount + metrics.fallbackCount, 0u)
        << "test must exercise interleaved fallback/claimed frames";
    EXPECT_LT(maxDeviationFromRawQpc, 400'000) << "timestamps must stay within 40 ms of virtual clock";
    EXPECT_LT(maxFutureLeadQpc, 400'000) << "no frame may be held far in the future";
    EXPECT_LE(maxConsecutiveDups, 2) << "6x -> 2x -> 4x -> 6x switching must never freeze on a stale frame";
    EXPECT_GT(totalEmitted, 460);
}

TEST(DlssMfgCaptureCadenceTest, EngineReplayDynamicMfgPathTransitionsAndGenerationReset) {
    struct ReplayFrame {
        uint32_t ringIndex = 0;
        uint32_t frameIndex = 0;
        uint32_t captureFlags = 0;
        uint64_t displayTimingSequence = 0;
        uint32_t displayTimingGeneration = 0;
        int64_t rawTimestamp = 0;
        int64_t resolvedTimestamp = 0;
        int64_t timestamp = 0;
    };

    constexpr int64_t kQpcFreq = 10'000'000;
    constexpr int64_t kOutStepQpc = 72'250;
    SharedDisplayTiming timing{};
    timing.Reset(200, 200, DisplayTimingStatus::Active);

    policy::FinalOutputDisplayTimingEngine engine;
    std::deque<ReplayFrame> buffered;
    int64_t t = 4'000'000'000;
    int64_t lastEmitted = 0;
    uint32_t frameIdx = 1;
    std::vector<policy::FinalOutputPathTransitionEvent> pathEvents;

    // 3 phases: 0..59 DLSS final-output (dynamic 2x..6x), 60..119 base-present (FSR/XeFG/cutscene),
    // 120..179 DLSS final-output again after a display-timing generation reset at frame 140.
    for (int step = 0; step < 180; ++step) {
        if (step == 140) {
            timing.Reset(200, 200, DisplayTimingStatus::Active);
        }
        const bool isFinalOutput = (step < 60 || step >= 120);
        const auto watermark = policy::CaptureDisplayTimingPublicationWatermark(timing);
        ReplayFrame f;
        f.ringIndex = frameIdx;
        f.frameIndex = frameIdx;
        f.captureFlags = isFinalOutput
                             ? (SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT |
                                SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK)
                             : SHARED_FRAME_CAPTURE_NONE;
        f.displayTimingSequence = watermark.sequence;
        f.displayTimingGeneration = watermark.generation;
        // Simulate slight step back on final-output -> base-present boundary (virtual lead cleared).
        f.rawTimestamp = (step == 60) ? (t - 250'000) : t;
        f.timestamp = f.rawTimestamp;
        const size_t firstNew = buffered.size();
        buffered.push_back(f);

        if (isFinalOutput) {
            // Dynamic MFG changes virtual lead smoothly between -10 ms (2x) and -35 ms (6x).
            const int64_t dynamicPhase = -100'000 - ((step % 5) * 60'000);
            const int64_t dispUs = (f.rawTimestamp + dynamicPhase) / 10;
            timing.Publish(dispUs, dispUs, 0, /*screenTimeResolved=*/(step % 7 != 0));
        }

        engine.Refresh(
            timing, buffered, firstNew, lastEmitted, kQpcFreq,
            [&](const policy::FinalOutputPathTransitionEvent& ev) { pathEvents.push_back(ev); },
            [](const policy::FinalOutputPhaseReacquireEvent&) {});

        for (size_t i = 0; i < buffered.size(); ++i) {
            if (i > 0)
                ASSERT_GT(buffered[i].timestamp, buffered[i - 1].timestamp);
            if (lastEmitted > 0)
                ASSERT_GT(buffered[i].timestamp, lastEmitted);
        }

        if (buffered.size() >= 4) {
            lastEmitted = buffered.front().timestamp;
            buffered.pop_front();
        }
        t += kOutStepQpc;
        ++frameIdx;
    }

    ASSERT_EQ(pathEvents.size(), 2u);
    EXPECT_TRUE(pathEvents[0].previousFinalOutput);
    EXPECT_FALSE(pathEvents[0].finalOutput);
    EXPECT_GT(pathEvents[0].continuityOffsetQpc, 0);
    EXPECT_FALSE(pathEvents[1].previousFinalOutput);
    EXPECT_TRUE(pathEvents[1].finalOutput);
    EXPECT_EQ(engine.Metrics().pathTransitionCount, 2u);
    EXPECT_GT(engine.Metrics().resolvedCount, 40u);
    EXPECT_GT(engine.Metrics().latchOnlyCount, 0u);
}

TEST(DlssMfgCaptureCadenceTest, EngineReplayPhaseMismatchReacquiresWithoutStallingPlayout) {
    struct ReplayFrame {
        uint32_t ringIndex = 0;
        uint32_t frameIndex = 0;
        uint32_t captureFlags = 0;
        uint64_t displayTimingSequence = 0;
        uint32_t displayTimingGeneration = 0;
        int64_t rawTimestamp = 0;
        int64_t resolvedTimestamp = 0;
        int64_t timestamp = 0;
    };

    constexpr int64_t kQpcFreq = 10'000'000;
    constexpr int64_t kOutStepQpc = 72'250;
    SharedDisplayTiming timing{};
    timing.Reset(300, 300, DisplayTimingStatus::Active);

    policy::FinalOutputDisplayTimingEngine engine;
    std::deque<ReplayFrame> buffered;
    int64_t t = 5'000'000'000;
    int64_t lastEmitted = 0;
    uint32_t frameIdx = 1;
    std::vector<policy::FinalOutputPhaseReacquireEvent> reacquireEvents;

    // 0..29: phase = +10 ms; 30..89: sudden +70 ms jump (> 20 ms max distance -> kPhaseMismatch x4 -> reacquire).
    for (int step = 0; step < 90; ++step) {
        const auto watermark = policy::CaptureDisplayTimingPublicationWatermark(timing);
        ReplayFrame f;
        f.ringIndex = frameIdx;
        f.frameIndex = frameIdx;
        f.captureFlags =
            SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT | SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
        f.displayTimingSequence = watermark.sequence;
        f.displayTimingGeneration = watermark.generation;
        f.rawTimestamp = t;
        f.timestamp = t;
        const size_t firstNew = buffered.size();
        buffered.push_back(f);

        const int64_t phase = (step < 30) ? 100'000 : 700'000;
        const int64_t dispUs = (t + phase) / 10;
        timing.Publish(dispUs, dispUs, 0, /*screenTimeResolved=*/true);

        engine.Refresh(
            timing, buffered, firstNew, lastEmitted, kQpcFreq,
            [](const policy::FinalOutputPathTransitionEvent&) {},
            [&](const policy::FinalOutputPhaseReacquireEvent& ev) { reacquireEvents.push_back(ev); });

        for (size_t i = 0; i < buffered.size(); ++i) {
            if (i > 0)
                ASSERT_GT(buffered[i].timestamp, buffered[i - 1].timestamp);
            EXPECT_LT(std::llabs(buffered[i].timestamp - buffered[i].rawTimestamp), 300'000);
        }
        if (buffered.size() >= 4) {
            lastEmitted = buffered.front().timestamp;
            buffered.pop_front();
        }
        t += kOutStepQpc;
        ++frameIdx;
    }

    EXPECT_GE(reacquireEvents.size(), 1u);
    EXPECT_EQ(engine.Metrics().phaseReacquireCount, reacquireEvents.size());
    EXPECT_GT(engine.Metrics().resolvedCount, 60u);
    EXPECT_TRUE(engine.Metrics().offsetValid);
    EXPECT_GT(engine.Metrics().offsetQpc, 500'000) << "engine must reacquire the new +70 ms transport phase";
}

// dargo7 (HFW + OptiScaler, 180.00 fps = 2x FG from 90 fps base, 60 fps CFR):
// The old greedy capture gate (publicationFps=120, minSpacing=7292 us) skipped
// every second 5556 us frame and collapsed publication to 90.00 fps, forcing
// 60 fps CFR to alternate 11.1 ms / 22.2 ms steps (100% 3:2 judder on smooth
// camera pans). Verify the phase-advancing gate keeps ~120 fps publication and
// yields uniform ~16.67 ms CFR steps across all phase offsets.
TEST(DlssMfgCaptureCadenceTest, PhaseAdvancingGateEliminates180To60FpsThreeTwoJudder) {
    SharedMemoryLayout shm;
    InitRecordingShm(shm, 60);

    constexpr int kDurationSec = 4;
    constexpr int kSourceFrames = 180 * kDurationSec;
    constexpr int kOutputSlots = 60 * kDurationSec;
    constexpr double kSourceStepUs = 1'000'000.0 / 180.0;
    constexpr double kSlotStepUs = 1'000'000.0 / 60.0;
    constexpr int64_t kJitterUs[6] = {0, 80, -110, 60, -70, 40};

    for (int phaseIdx = 0; phaseIdx < 8; ++phaseIdx) {
        CaptureCadenceGateState gate;
        std::vector<int64_t> publishedUs;
        publishedUs.reserve(120 * kDurationSec + 8);
        const int64_t baseStartUs = 2'000'000 + phaseIdx * 2'083;
        for (int i = 0; i < kSourceFrames; ++i) {
            const int64_t nowUs =
                baseStartUs + static_cast<int64_t>(std::llround(i * kSourceStepUs)) + kJitterUs[i % 6];
            if (!ShouldSkipCaptureForTargetCadenceAtUs(&shm, "test", nowUs, gate,
                                                       policy::kFinalOutputCfrPublicationHeadroomPermille)) {
                publishedUs.push_back(nowUs);
            }
        }

        const double publishedFps = static_cast<double>(publishedUs.size()) / static_cast<double>(kDurationSec);
        EXPECT_GE(publishedFps, 118.0) << "phaseIdx=" << phaseIdx << " collapsed below ~120 fps";
        EXPECT_LE(publishedFps, 121.0) << "phaseIdx=" << phaseIdx;

        // Nearest-timestamp 60 fps CFR selection after 100 ms warmup.
        int judderSteps = 0;
        int duplicateSteps = 0;
        int64_t prevChosenUs = -1;
        size_t cursor = 0;
        for (int slot = 6; slot < kOutputSlots - 2; ++slot) {
            const int64_t slotUs = baseStartUs + static_cast<int64_t>(std::llround(slot * kSlotStepUs));
            while (cursor + 1 < publishedUs.size() &&
                   std::llabs(publishedUs[cursor + 1] - slotUs) <= std::llabs(publishedUs[cursor] - slotUs)) {
                ++cursor;
            }
            const int64_t chosenUs = publishedUs[cursor];
            if (prevChosenUs >= 0) {
                const int64_t deltaUs = chosenUs - prevChosenUs;
                if (deltaUs == 0)
                    ++duplicateSteps;
                if (std::llabs(deltaUs - 16'667) > 2'500)
                    ++judderSteps;
            }
            prevChosenUs = chosenUs;
        }
        EXPECT_EQ(duplicateSteps, 0) << "phaseIdx=" << phaseIdx;
        EXPECT_EQ(judderSteps, 0) << "phaseIdx=" << phaseIdx << " suffered 3:2 judder";
    }
}

}  // namespace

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

}  // namespace

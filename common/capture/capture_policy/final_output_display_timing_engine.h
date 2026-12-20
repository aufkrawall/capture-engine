#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>

#include "common/capture/capture_policy/final_output_timing.h"
#include "common/ipc/shared_defs_detail/frame_ring.h"

namespace ce::capture_policy {

struct FinalOutputPathTransitionEvent {
    bool previousFinalOutput = false;
    bool finalOutput = false;
    uint32_t frameIndex = 0;
    int64_t rawTimestampQpc = 0;
    int64_t continuityOffsetQpc = 0;
    uint64_t transitionCount = 0;
};

struct FinalOutputPhaseReacquireEvent {
    int64_t retiredPhaseQpc = 0;
    uint64_t reacquireCount = 0;
};

struct FinalOutputDisplayTimingRefreshResult {
    bool sawFinalOutput = false;
    uint64_t pendingThisPass = 0;
    int64_t maxResolvedOrderShiftQpc = 0;
    int64_t maxVirtualOrderShiftQpc = 0;
};

struct FinalOutputDisplayTimingMetrics {
    uint64_t resolvedCount = 0;
    // Of the resolved correlations, how many matched a display sample carrying a
    // flip-latch timestamp rather than a screen time, so its per-sample cadence
    // residual was deliberately not written onto the recording timeline.
    uint64_t latchOnlyCount = 0;
    uint64_t fallbackCount = 0;
    uint64_t pendingPassSum = 0;
    uint64_t phaseReacquireCount = 0;
    uint64_t claimedCount = 0;  // outputs whose nearest sample the previous one owned
    uint64_t pathTransitionCount = 0;
    uint32_t phaseMismatchStreak = 0;
    bool offsetValid = false;
    int64_t offsetQpc = 0;
    bool finalOutputPathActive = false;
};

// Stateful correlation, path-continuity, and monotonic ordering engine for inject
// final-output display timing. Owns all correlation observations, learned
// virtual-to-display phase, path-segment rebase state, and ordering counters so
// MediaEncoderSession and deterministic/flow tests run the exact same state machine.
class FinalOutputDisplayTimingEngine {
public:
    void Reset() {
        observations_.clear();
        activeGeneration_ = 0;
        lastMatchedSequence_ = 0;
        pathKnown_ = false;
        nonFinalTimestampOffsetQpc_ = 0;
        metrics_ = {};
    }

    const FinalOutputDisplayTimingMetrics& Metrics() const {
        return metrics_;
    }

    bool IsFinalOutputPathActive() const {
        return metrics_.finalOutputPathActive;
    }

    template <typename FrameBufferT, typename OnPathTransitionFn, typename OnPhaseReacquireFn>
    FinalOutputDisplayTimingRefreshResult Refresh(const SharedDisplayTiming& displayTiming,
                                                  FrameBufferT& bufferedFrames,
                                                  size_t firstNewBufferedFrame,
                                                  int64_t lastEmittedSourceQpc,
                                                  int64_t qpcFrequency,
                                                  OnPathTransitionFn&& onPathTransition,
                                                  OnPhaseReacquireFn&& onPhaseReacquire) {
        FinalOutputDisplayTimingRefreshResult result;
        if (qpcFrequency <= 0)
            return result;

        auto resetCorrelation = [&]() {
            metrics_.fallbackCount += observations_.size();
            for (const auto& observation : observations_) {
                for (auto& buffered : bufferedFrames) {
                    if (buffered.ringIndex == observation.ringIndex &&
                        buffered.frameIndex == observation.frameIndex) {
                        buffered.captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
                        break;
                    }
                }
            }
            observations_.clear();
            lastMatchedSequence_ = 0;
            metrics_.offsetValid = false;
            metrics_.offsetQpc = 0;
            metrics_.phaseMismatchStreak = 0;
        };

        const uint64_t publicationGeneration =
            displayTiming.publicationGeneration.load(std::memory_order_acquire);
        if ((publicationGeneration & 1u) == 0) {
            const uint32_t activeGeneration = static_cast<uint32_t>(publicationGeneration);
            if (activeGeneration_ != activeGeneration) {
                resetCorrelation();
                activeGeneration_ = activeGeneration;
                for (auto& queuedFrame : bufferedFrames) {
                    if ((queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK) != 0 &&
                        queuedFrame.displayTimingGeneration != activeGeneration) {
                        queuedFrame.captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
                    }
                }
            }
        }
        firstNewBufferedFrame = std::min(firstNewBufferedFrame, bufferedFrames.size());

        // A game may temporarily suspend DLSS-G around a cutscene or switch to
        // another FG runtime and toggle the capture source between final displayed
        // outputs and ordinary application Presents. Detect that boundary from the
        // frame metadata so correlation from the old path never calibrates the new
        // one, while the base-Present path is rebased once to the preceding
        // adjusted timestamp so source lineage stays continuous.
        int64_t previousScannedTimestampQpc =
            firstNewBufferedFrame > 0 ? bufferedFrames[firstNewBufferedFrame - 1].timestamp
                                      : lastEmittedSourceQpc;
        for (size_t index = firstNewBufferedFrame; index < bufferedFrames.size(); ++index) {
            auto& queuedFrame = bufferedFrames[index];
            const bool finalOutput =
                (queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT) != 0;
            const int64_t rawTimestamp =
                queuedFrame.rawTimestamp > 0 ? queuedFrame.rawTimestamp : queuedFrame.timestamp;
            if (!pathKnown_) {
                pathKnown_ = true;
                metrics_.finalOutputPathActive = finalOutput;
                nonFinalTimestampOffsetQpc_ = 0;
            } else if (finalOutput != metrics_.finalOutputPathActive) {
                const bool previousFinalOutput = metrics_.finalOutputPathActive;
                resetCorrelation();
                metrics_.finalOutputPathActive = finalOutput;
                ++metrics_.pathTransitionCount;
                nonFinalTimestampOffsetQpc_ =
                    !finalOutput ? GetCapturePathContinuityOffsetQpc(previousScannedTimestampQpc, rawTimestamp)
                                 : 0;
                onPathTransition(FinalOutputPathTransitionEvent{
                    previousFinalOutput, finalOutput, queuedFrame.frameIndex, rawTimestamp,
                    nonFinalTimestampOffsetQpc_, metrics_.pathTransitionCount});
            }

            if (rawTimestamp > 0) {
                int64_t provisionalTimestampQpc = rawTimestamp;
                if (!finalOutput) {
                    provisionalTimestampQpc =
                        SaturatingAddFinalOutputQpc(rawTimestamp, nonFinalTimestampOffsetQpc_);
                }
                if (previousScannedTimestampQpc > 0 &&
                    provisionalTimestampQpc <= previousScannedTimestampQpc) {
                    provisionalTimestampQpc =
                        previousScannedTimestampQpc == std::numeric_limits<int64_t>::max()
                            ? previousScannedTimestampQpc
                            : previousScannedTimestampQpc + 1;
                }
                queuedFrame.timestamp = provisionalTimestampQpc;
                previousScannedTimestampQpc = provisionalTimestampQpc;
            }
        }

        // Queue drains can straddle several rapid FG on/off transitions. Only the
        // newest contiguous path segment may consume the current correlation state.
        size_t activePathSegmentStart = bufferedFrames.size();
        while (activePathSegmentStart > 0) {
            const bool finalOutput =
                (bufferedFrames[activePathSegmentStart - 1].captureFlags &
                 SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT) != 0;
            if (finalOutput != metrics_.finalOutputPathActive)
                break;
            --activePathSegmentStart;
        }
        for (size_t index = 0; index < activePathSegmentStart; ++index) {
            bufferedFrames[index].captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
        }
        const size_t firstNewActivePathFrame = std::max(firstNewBufferedFrame, activePathSegmentStart);
        for (size_t index = firstNewActivePathFrame; index < bufferedFrames.size(); ++index) {
            const auto& queuedFrame = bufferedFrames[index];
            if ((queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT) == 0)
                continue;
            result.sawFinalOutput = true;
            if ((queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK) == 0) {
                continue;
            }

            if (observations_.size() >= DISPLAY_TIMING_RING_SIZE) {
                const auto expired = observations_.front();
                observations_.pop_front();
                for (auto& buffered : bufferedFrames) {
                    if (buffered.ringIndex == expired.ringIndex &&
                        buffered.frameIndex == expired.frameIndex) {
                        buffered.captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
                        break;
                    }
                }
                ++metrics_.fallbackCount;
            }
            observations_.push_back(Observation{
                queuedFrame.displayTimingSequence, queuedFrame.displayTimingGeneration,
                queuedFrame.rawTimestamp > 0 ? queuedFrame.rawTimestamp : queuedFrame.timestamp,
                queuedFrame.ringIndex, queuedFrame.frameIndex});
        }

        auto findBufferedObservation = [&](const Observation& observation) {
            for (auto& queuedFrame : bufferedFrames) {
                if (queuedFrame.ringIndex == observation.ringIndex &&
                    queuedFrame.frameIndex == observation.frameIndex) {
                    return &queuedFrame;
                }
            }
            return static_cast<decltype(&bufferedFrames[0])>(nullptr);
        };

        for (auto it = observations_.begin(); it != observations_.end();) {
            const int64_t targetTimestampQpc =
                metrics_.offsetValid ? SaturatingAddFinalOutputQpc(it->virtualTimestampQpc, metrics_.offsetQpc)
                                     : it->virtualTimestampQpc;
            uint64_t matchedSequence = 0;
            int64_t displayTimestampQpc = 0;
            bool matchedScreenTime = true;
            const int64_t maximumDistanceQpc =
                metrics_.offsetValid ? std::max<int64_t>(1, qpcFrequency / 50)
                                     : std::max<int64_t>(1, qpcFrequency / 2);
            const auto resolution = ResolveDisplayTimingAfterWatermark(
                displayTiming, it->publicationWatermark, it->generation,
                lastMatchedSequence_ + 1, targetTimestampQpc, qpcFrequency,
                maximumDistanceQpc, &matchedSequence, &displayTimestampQpc, &matchedScreenTime);
            if (resolution == DisplayTimingResolution::kPending) {
                break;
            }

            auto* buffered = findBufferedObservation(*it);
            if (resolution == DisplayTimingResolution::kResolved) {
                metrics_.phaseMismatchStreak = 0;
                lastMatchedSequence_ = matchedSequence;
                const int64_t measuredOffsetQpc = displayTimestampQpc - it->virtualTimestampQpc;
                if (metrics_.offsetValid) {
                    metrics_.offsetQpc = (metrics_.offsetQpc * 7 + measuredOffsetQpc) / 8;
                } else {
                    metrics_.offsetQpc = measuredOffsetQpc;
                    metrics_.offsetValid = true;
                }
                if (buffered) {
                    const int64_t resolvedTimestampQpc =
                        matchedScreenTime ? NormalizeFinalOutputDisplayTimestampQpc(
                                                it->virtualTimestampQpc, displayTimestampQpc,
                                                metrics_.offsetQpc)
                                          : it->virtualTimestampQpc;
                    buffered->resolvedTimestamp = resolvedTimestampQpc;
                    buffered->timestamp = resolvedTimestampQpc;
                    buffered->captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
                    buffered->captureFlags |= SHARED_FRAME_CAPTURE_DISPLAY_TIMING_RESOLVED;
                }
                ++metrics_.resolvedCount;
                if (!matchedScreenTime)
                    ++metrics_.latchOnlyCount;
            } else {
                if (buffered)
                    buffered->captureFlags &= ~SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
                ++metrics_.fallbackCount;
                if (resolution == DisplayTimingResolution::kPhaseMismatch && metrics_.offsetValid) {
                    ++metrics_.phaseMismatchStreak;
                    if (ShouldReacquireFinalOutputDisplayPhase(metrics_.phaseMismatchStreak)) {
                        const int64_t retiredPhaseQpc = metrics_.offsetQpc;
                        metrics_.offsetValid = false;
                        metrics_.offsetQpc = 0;
                        metrics_.phaseMismatchStreak = 0;
                        lastMatchedSequence_ = 0;
                        ++metrics_.phaseReacquireCount;
                        onPhaseReacquire(FinalOutputPhaseReacquireEvent{
                            retiredPhaseQpc, metrics_.phaseReacquireCount});
                    }
                } else if (resolution != DisplayTimingResolution::kClaimed) {
                    metrics_.phaseMismatchStreak = 0;
                } else {
                    ++metrics_.claimedCount;
                }
            }
            it = observations_.erase(it);
            result.sawFinalOutput = true;
        }

        result.pendingThisPass = observations_.size();
        metrics_.pendingPassSum += result.pendingThisPass;

        FinalOutputTimestampOrderState timestampOrder;
        timestampOrder.previousQpc = lastEmittedSourceQpc;
        for (size_t index = 0; index < bufferedFrames.size(); ++index) {
            auto& queuedFrame = bufferedFrames[index];
            const bool finalOutput =
                (queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT) != 0;
            const bool activeFinalOutput = finalOutput && metrics_.finalOutputPathActive &&
                                           index >= activePathSegmentStart;
            if (!activeFinalOutput) {
                timestampOrder.previousQpc = std::max(timestampOrder.previousQpc, queuedFrame.timestamp);
                timestampOrder.accumulatedShiftQpc = 0;
                timestampOrder.virtualAccumulatedShiftQpc = 0;
                result.sawFinalOutput = result.sawFinalOutput || finalOutput;
                continue;
            }

            result.sawFinalOutput = true;
            const int64_t virtualTimestamp =
                queuedFrame.rawTimestamp > 0 ? queuedFrame.rawTimestamp : queuedFrame.timestamp;
            const bool alreadyResolved =
                (queuedFrame.captureFlags & SHARED_FRAME_CAPTURE_DISPLAY_TIMING_RESOLVED) != 0;
            const bool hasResolvedTimestamp = alreadyResolved && queuedFrame.resolvedTimestamp > 0;
            const int64_t candidateTimestamp = SelectFinalOutputOrderCandidateQpc(
                virtualTimestamp, queuedFrame.resolvedTimestamp, alreadyResolved);

            queuedFrame.timestamp = PreserveFinalOutputTimestampOrder(
                timestampOrder, candidateTimestamp, hasResolvedTimestamp);
            result.maxResolvedOrderShiftQpc =
                std::max(result.maxResolvedOrderShiftQpc, timestampOrder.accumulatedShiftQpc);
            result.maxVirtualOrderShiftQpc =
                std::max(result.maxVirtualOrderShiftQpc, timestampOrder.virtualAccumulatedShiftQpc);
        }

        return result;
    }

    template <typename FrameBufferT>
    FinalOutputDisplayTimingRefreshResult Refresh(const SharedDisplayTiming& displayTiming,
                                                  FrameBufferT& bufferedFrames,
                                                  size_t firstNewBufferedFrame,
                                                  int64_t lastEmittedSourceQpc,
                                                  int64_t qpcFrequency) {
        return Refresh(displayTiming, bufferedFrames, firstNewBufferedFrame, lastEmittedSourceQpc, qpcFrequency,
                       [](const FinalOutputPathTransitionEvent&) {},
                       [](const FinalOutputPhaseReacquireEvent&) {});
    }

private:
    struct Observation {
        uint64_t publicationWatermark = 0;
        uint32_t generation = 0;
        int64_t virtualTimestampQpc = 0;
        uint32_t ringIndex = 0;
        uint32_t frameIndex = 0;
    };

    std::deque<Observation> observations_{};
    uint32_t activeGeneration_ = 0;
    uint64_t lastMatchedSequence_ = 0;
    bool pathKnown_ = false;
    int64_t nonFinalTimestampOffsetQpc_ = 0;
    FinalOutputDisplayTimingMetrics metrics_{};
};

}  // namespace ce::capture_policy

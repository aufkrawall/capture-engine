#pragma once

#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <array>
#include <cmath>

#include "cfr_rational_grid.h"

inline int64_t AbsoluteTimestampDistance(int64_t lhs, int64_t rhs) {
    return (lhs >= rhs) ? (lhs - rhs) : (rhs - lhs);
}

template <typename Frame>
inline int64_t GetFrameSelectionTimestamp(const Frame& frame) {
    return frame.selectionTimestamp > 0 ? frame.selectionTimestamp : frame.timestamp;
}

template <typename FrameContainer>
size_t SelectFrameClosestToTimestamp(const FrameContainer& frames, size_t availableCount, int64_t targetTimestampQpc) {
    if (availableCount <= 1 || targetTimestampQpc <= 0) {
        return 0;
    }

    size_t bestIndex = 0;
    int64_t bestDistance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[0]), targetTimestampQpc);

    for (size_t i = 1; i < availableCount; ++i) {
        const int64_t distance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[i]), targetTimestampQpc);
        if (distance < bestDistance ||
            (distance == bestDistance &&
             GetFrameSelectionTimestamp(frames[i]) > GetFrameSelectionTimestamp(frames[bestIndex]))) {
            bestDistance = distance;
            bestIndex = i;
        }
    }

    return bestIndex;
}

template <typename FrameContainer, typename Predicate>
size_t SelectFrameClosestToTimestampIf(const FrameContainer& frames, size_t availableCount, int64_t targetTimestampQpc,
                                       Predicate&& predicate) {
    if (availableCount == 0 || targetTimestampQpc <= 0) {
        return availableCount;
    }

    size_t bestIndex = availableCount;
    int64_t bestDistance = 0;
    for (size_t i = 0; i < availableCount; ++i) {
        if (!predicate(frames[i])) {
            continue;
        }

        const int64_t distance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[i]), targetTimestampQpc);
        if (bestIndex == availableCount || distance < bestDistance ||
            (distance == bestDistance &&
             GetFrameSelectionTimestamp(frames[i]) > GetFrameSelectionTimestamp(frames[bestIndex]))) {
            bestDistance = distance;
            bestIndex = i;
        }
    }

    return bestIndex;
}

template <typename FrameContainer, typename Predicate>
size_t FindPreviousFrameIndexIf(const FrameContainer& frames, size_t startExclusive, Predicate&& predicate) {
    const size_t searchStart = std::min(startExclusive, frames.size());
    for (size_t i = searchStart; i > 0; --i) {
        const size_t candidateIndex = i - 1;
        if (predicate(frames[candidateIndex])) {
            return candidateIndex;
        }
    }

    return frames.size();
}

template <typename FrameContainer, typename Predicate>
size_t FindNextFrameIndexIf(const FrameContainer& frames, size_t startExclusive, Predicate&& predicate) {
    const size_t searchStart = std::min(startExclusive, frames.size());
    for (size_t i = searchStart; i < frames.size(); ++i) {
        if (predicate(frames[i])) {
            return i;
        }
    }

    return frames.size();
}

inline int64_t ComputeIdealOutputQpc(int64_t gridStartQpc, int64_t gridTickCount, int64_t targetIntervalTicks) {
    if (gridStartQpc <= 0 || targetIntervalTicks <= 0 || gridTickCount <= 0) {
        return gridStartQpc;
    }

    return gridStartQpc + (gridTickCount - 1) * targetIntervalTicks;
}

// ComputeIdealOutputQpc on the exact rational grid: tick 1 lies at gridStartQpc
// and tick k at floor((k - 1) * qpcFrequency / fps) after it. The truncated
// stride above drifts against the exact n/fps packet timeline (cfr_rational_grid.h).
inline int64_t ComputeIdealOutputQpcOnRationalGrid(int64_t gridStartQpc, int64_t gridTickCount, int64_t qpcFrequency,
                                                   int fps) {
    if (gridStartQpc <= 0 || gridTickCount <= 0 || qpcFrequency <= 0 || fps <= 0) {
        return gridStartQpc;
    }

    return ce::cfr_grid::GetSlotQpc(gridStartQpc, static_cast<uint64_t>(gridTickCount - 1), qpcFrequency, fps,
                                    gridStartQpc);
}

inline int64_t ComputeDelayedContentGridStartQpc(int64_t gridStartQpc, int64_t contentDelayQpc) {
    if (gridStartQpc <= 0 || contentDelayQpc <= 0) {
        return gridStartQpc;
    }

    return gridStartQpc - contentDelayQpc;
}

// The content time an output slot shows, where slot-timed overlays (cursor,
// face camera) pick their samples: the slot minus the content delay its video
// selection applies. Screen grab selects at scheduled - (A/V delay + active
// smoothness delay); inject's playout target is scheduled - A/V delay
// (SelectInjectFrame). 0 for an unscheduled slot, otherwise at least 1.
inline int64_t ComputeSlotContentQpc(int64_t scheduledQpc, bool screenGrab, int64_t avContentDelayQpc,
                                     int64_t screenGrabSmoothnessDelayQpc) {
    if (scheduledQpc <= 0) {
        return 0;
    }

    int64_t contentDelayQpc = std::max<int64_t>(0, avContentDelayQpc);
    if (screenGrab) {
        contentDelayQpc += std::max<int64_t>(0, screenGrabSmoothnessDelayQpc);
    }
    return std::max<int64_t>(1, scheduledQpc - contentDelayQpc);
}

inline int64_t ComputeWgcSelectionTargetQpc(int64_t scheduledSampleQpc, int64_t gridStartQpc, int64_t gridTickCount,
                                            int64_t targetIntervalTicks) {
    if (scheduledSampleQpc > 0) {
        return scheduledSampleQpc;
    }

    return ComputeIdealOutputQpc(gridStartQpc, gridTickCount, targetIntervalTicks);
}

inline int64_t ComputeCfrFrameIndexForElapsedUs(int64_t elapsedUs, int fps, int64_t lastAssignedFrameIndex) {
    if (fps <= 0) {
        fps = 60;
    }

    if (elapsedUs < 0) {
        elapsedUs = 0;
    }

    const int64_t roundedFrameIndex = (elapsedUs * static_cast<int64_t>(fps) + 500000) / 1000000;
    if (lastAssignedFrameIndex < 0) {
        return roundedFrameIndex;
    }

    return std::max<int64_t>(roundedFrameIndex, lastAssignedFrameIndex + 1);
}

inline int64_t ComputeNextCfrFrameIndex(int64_t lastAssignedFrameIndex) {
    return lastAssignedFrameIndex >= 0 ? (lastAssignedFrameIndex + 1) : 0;
}

inline int64_t ResolveCfrTimelineElapsedUs(int64_t steadyElapsedUs, int64_t explicitTimelineElapsedUs,
                                           int64_t lastElapsedUs) {
    const int64_t candidateElapsedUs = explicitTimelineElapsedUs >= 0 ? explicitTimelineElapsedUs : steadyElapsedUs;
    return std::max(candidateElapsedUs, lastElapsedUs);
}

inline int64_t ResolveAuthoritativeCfrTimelineElapsedUs(int64_t steadyElapsedUs, int64_t explicitTimelineElapsedUs,
                                                        int64_t lastElapsedUs) {
    if (explicitTimelineElapsedUs >= 0) {
        return explicitTimelineElapsedUs;
    }
    if (lastElapsedUs > 0) {
        return lastElapsedUs;
    }
    return std::max<int64_t>(steadyElapsedUs, 0);
}

inline bool ShouldHoldFrameForNextTick(int64_t frameTimestampQpc, int64_t idealQpc, int64_t targetIntervalTicks,
                                       int64_t holdSlackQpc) {
    if (frameTimestampQpc <= 0 || idealQpc <= 0 || targetIntervalTicks <= 0) {
        return false;
    }

    if (frameTimestampQpc <= idealQpc) {
        return false;
    }

    const int64_t currentDistance = AbsoluteTimestampDistance(frameTimestampQpc, idealQpc);
    const int64_t nextDistance = AbsoluteTimestampDistance(frameTimestampQpc, idealQpc + targetIntervalTicks);
    return nextDistance + std::max<int64_t>(holdSlackQpc, 0) < currentDistance;
}

template <typename FrameContainer>
size_t SelectFrameClosestToGrid(const FrameContainer& frames, size_t availableCount, int64_t gridStartQpc,
                                int64_t gridTickCount, int64_t targetIntervalTicks) {
    if (availableCount <= 1 || gridStartQpc <= 0 || targetIntervalTicks <= 0) {
        return 0;
    }

    const int64_t idealQpc = ComputeIdealOutputQpc(gridStartQpc, gridTickCount, targetIntervalTicks);
    size_t bestIndex = 0;
    int64_t bestDistance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[0]), idealQpc);

    for (size_t i = 1; i < availableCount; ++i) {
        const int64_t distance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[i]), idealQpc);
        if (distance < bestDistance ||
            (distance == bestDistance &&
             GetFrameSelectionTimestamp(frames[i]) > GetFrameSelectionTimestamp(frames[bestIndex]))) {
            bestDistance = distance;
            bestIndex = i;
        }
    }

    return bestIndex;
}

template <typename FrameContainer, typename Predicate>
size_t SelectFrameClosestToGridIf(const FrameContainer& frames, size_t availableCount, int64_t gridStartQpc,
                                  int64_t gridTickCount, int64_t targetIntervalTicks, Predicate&& predicate) {
    if (availableCount == 0 || gridStartQpc <= 0 || targetIntervalTicks <= 0) {
        return availableCount;
    }

    const int64_t idealQpc = ComputeIdealOutputQpc(gridStartQpc, gridTickCount, targetIntervalTicks);
    size_t bestIndex = availableCount;
    int64_t bestDistance = 0;

    for (size_t i = 0; i < availableCount; ++i) {
        if (!predicate(frames[i])) {
            continue;
        }

        const int64_t distance = AbsoluteTimestampDistance(GetFrameSelectionTimestamp(frames[i]), idealQpc);
        if (bestIndex == availableCount || distance < bestDistance ||
            (distance == bestDistance &&
             GetFrameSelectionTimestamp(frames[i]) > GetFrameSelectionTimestamp(frames[bestIndex]))) {
            bestDistance = distance;
            bestIndex = i;
        }
    }

    return bestIndex;
}

struct SourceTimelineState {
    int64_t startSourceQpc = 0;
    int64_t lastElapsedUs = 0;

    void Reset() {
        startSourceQpc = 0;
        lastElapsedUs = 0;
    }
};

inline int64_t ComputeSourceDrivenElapsedUs(int64_t qpcFreq, int64_t frameTimestampQpc, int64_t steadyElapsedUs,
                                            SourceTimelineState& state) {
    if (qpcFreq > 0 && frameTimestampQpc > 0) {
        if (state.startSourceQpc <= 0) {
            state.startSourceQpc = frameTimestampQpc;
        }

        if (frameTimestampQpc >= state.startSourceQpc) {
            const int64_t sourceElapsedUs = ((frameTimestampQpc - state.startSourceQpc) * 1000000) / qpcFreq;
            if (sourceElapsedUs > state.lastElapsedUs) {
                state.lastElapsedUs = sourceElapsedUs;
                return sourceElapsedUs;
            }
        }
    }

    state.lastElapsedUs = std::max(steadyElapsedUs, state.lastElapsedUs);
    return state.lastElapsedUs;
}

// Smooths the input frame delivery rate and reconstructs a locally uniform
// source cadence from noisy raw timestamps.  This prevents irregular frame
// hold patterns (e.g. 2:1:3:1) caused by jittery WGC delivery or duplicate
// timestamps.
class InputFrameRatePredictor {
public:
    void Reset() {
        smoothedIntervalQpc_ = 0.0;
        smoothedJitterQpc_ = 0.0;
        lastInputQpc_ = 0;
        gridOriginQpc_ = 0;
        frameCount_ = 0;
        jitterEmaUpdates_ = 0;
        consecutiveGapOutlierIntervals_ = 0;
        lastSmoothedQpc_ = 0;
        lastSmoothedRawQpc_ = 0;
        smoothingSnapCount_ = 0;
        sameStampSpanForInterval_ = 0;
        ResetSmoothingPhase();
    }

    // Called each time a new source frame arrives.  Returns the smoothed
    // interval in QPC ticks (0 if not yet calibrated).
    // sourceFramesSincePrevious > 1 says the previous frame this predictor saw was that many source
    // frames ago (ingress thinned the stream), so the interval is per source frame, not per delivery.
    int64_t Update(int64_t frameQpc, int64_t qpcFreq, uint32_t sourceFramesSincePrevious = 1) {
        if (qpcFreq <= 0) {
            return 0;
        }

        if (lastInputQpc_ <= 0) {
            lastInputQpc_ = frameQpc;
            gridOriginQpc_ = frameQpc;
            return 0;
        }

        // Count duplicate timestamps toward calibration so the predictor can
        // stabilize even when only 1 frame arrives per encoder tick (common
        // when game FPS ~= encoder FPS).
        if (frameQpc == lastInputQpc_) {
            ++frameCount_;
            return static_cast<int64_t>(std::llround(smoothedIntervalQpc_));
        }

        if (frameQpc < lastInputQpc_) {
            lastInputQpc_ = frameQpc;
            gridOriginQpc_ = frameQpc;
            frameCount_ = 0;
            sameStampSpanForInterval_ = 0;
            return 0;
        }

        const int64_t sourceSpan =
            static_cast<int64_t>(std::max<uint32_t>(1u, sourceFramesSincePrevious)) + sameStampSpanForInterval_;
        sameStampSpanForInterval_ = 0;
        const int64_t rawInterval = (frameQpc - lastInputQpc_ + sourceSpan / 2) / sourceSpan;
        lastInputQpc_ = frameQpc;
        ++frameCount_;

        if (frameCount_ <= 2) {
            smoothedIntervalQpc_ = static_cast<double>(rawInterval);
            smoothedJitterQpc_ = 0.0;
            gridOriginQpc_ = frameQpc;
            return rawInterval;
        }

        double alpha = 0.3;
        if (frameCount_ < 8) {
            alpha = 0.6;
        } else if (smoothedIntervalQpc_ > 1.0) {
            if (static_cast<double>(rawInterval) > smoothedIntervalQpc_ * 3.0) {
                // Delivery stall/gap outlier: an isolated multi-interval gap
                // must not inflate the cadence EMA — that would scale the
                // smoother's stall-snap threshold (2*interval + deviation)
                // past the very stall it needs to detect, smearing the stall
                // into earlier content time. A sustained slower cadence (3
                // consecutive long intervals) is a genuine regime change and
                // is accepted with fast adaptation.
                ++consecutiveGapOutlierIntervals_;
                if (consecutiveGapOutlierIntervals_ < 3) {
                    return static_cast<int64_t>(std::llround(smoothedIntervalQpc_));
                }
                consecutiveGapOutlierIntervals_ = 0;
                alpha = 0.5;
            } else {
                consecutiveGapOutlierIntervals_ = 0;
                double deviation =
                    std::abs(static_cast<double>(rawInterval) - smoothedIntervalQpc_) / smoothedIntervalQpc_;
                if (deviation > 0.20) {
                    alpha = 0.5;
                }
            }
        }

        smoothedIntervalQpc_ = smoothedIntervalQpc_ * (1.0 - alpha) + static_cast<double>(rawInterval) * alpha;

        const double absJitter = std::abs(static_cast<double>(rawInterval) - smoothedIntervalQpc_);
        ++jitterEmaUpdates_;
        const double jitterAlpha = jitterEmaUpdates_ < 8 ? 0.5 : 0.1;
        smoothedJitterQpc_ = smoothedJitterQpc_ * (1.0 - jitterAlpha) + absJitter * jitterAlpha;

        return static_cast<int64_t>(std::llround(smoothedIntervalQpc_));
    }

    // Maximum per-frame deviation the monotonic smoother may introduce between
    // the smoothed selection timestamp and the raw source timestamp.  Sized to
    // cover compositor-clock quantization up to 3/4 of the source interval
    // (WGC/DXGI timestamps are DWM composition times: under VRR or composed
    // presentation a perfectly smooth game present stream arrives quantized,
    // e.g. ~4.2/8.3/12.5 ms interval mixes for a 140 fps game) while keeping
    // the content-time error of any emitted frame bounded by 3/4 of the CFR
    // output interval, well inside the active-delay hard sync cap.  Raw
    // timestamps stay untouched for sync validation and diagnostics.
    int64_t GetSmoothingMaxDeviationQpc(int64_t outputIntervalQpc) const {
        if (smoothedIntervalQpc_ < 1.0) {
            return 0;
        }
        const int64_t sourceBoundQpc = static_cast<int64_t>((smoothedIntervalQpc_ * 3.0) / 4.0);
        if (outputIntervalQpc <= 0) {
            return sourceBoundQpc;
        }
        return std::min<int64_t>(sourceBoundQpc, (outputIntervalQpc * 3) / 4);
    }

    // Monotonic bounded-deviation timestamp smoothing for CFR source selection.
    //
    // A CFR playout slaved to raw compositor timestamps sees recurring
    // artificial 9-17 ms holes at the fixed-latency read boundary and converts
    // a surplus source into constant single-tick repeats (observed: 22%
    // duplicates from a healthy 133-140 fps input into a 120 fps target).
    // Fit recent raw timestamps against their source frame ordinals. This anchors
    // both rate and phase; integrating the interval EMA alone retains a permanent
    // phase offset after the source rate changes. Pull timestamps toward that fit
    // while guaranteeing:
    //   1. bounded deviation:   |smoothed - raw| <= maxDeviationQpc
    //   2. strict monotonicity: smoothed(n) > smoothed(n-1)
    //   3. real gaps pass through un-smeared: a raw jump beyond
    //      2*interval + maxDeviation snaps to the raw timestamp (a genuine
    //      stall must stay a visible hold, not become smeared content time)
    // Recent phase anchoring prevents old rate estimates from biasing later
    // content time, while suppressing compositor-clock quantization.
    // sourceFramesSincePrevious: see Update(); both the fit's source ordinals and
    // the stall threshold account for frames omitted by ingress.
    int64_t SmoothMonotonicTimestamp(int64_t rawQpc, int64_t outputIntervalQpc,
                                     uint32_t sourceFramesSincePrevious = 1) {
        if (rawQpc <= 0) {
            return rawQpc;
        }
        if (lastSmoothedRawQpc_ <= 0 || rawQpc < lastSmoothedRawQpc_) {
            ResetSmoothingPhase();
        }
        if (rawQpc != lastSmoothedRawQpc_) {
            RecordSmoothingPhase(rawQpc, sourceFramesSincePrevious);
        }
        const int64_t maxDeviationQpc = GetSmoothingMaxDeviationQpc(outputIntervalQpc);
        const int64_t intervalQpc = static_cast<int64_t>(std::llround(smoothedIntervalQpc_));
        if (!IsCalibrated() || intervalQpc <= 0 || maxDeviationQpc <= 0 || lastSmoothedQpc_ <= 0 ||
            lastSmoothedRawQpc_ <= 0 || rawQpc < lastSmoothedRawQpc_) {
            lastSmoothedQpc_ = std::max(rawQpc, lastSmoothedQpc_ + 1);
            lastSmoothedRawQpc_ = rawQpc;
            sameStampSpanForGap_ = 0;
            return lastSmoothedQpc_;
        }

        const int64_t sourceSpan =
            static_cast<int64_t>(std::max<uint32_t>(1u, sourceFramesSincePrevious)) + sameStampSpanForGap_;
        const int64_t rawGapQpc = rawQpc - lastSmoothedRawQpc_;
        if (rawGapQpc == 0) {
            // Compositor timestamp collision: content time did not advance, so
            // the smoothed time must not race a full predicted interval ahead
            // of the raw stamp. Advance minimally for strict monotonicity.
            lastSmoothedQpc_ += 1;
            return lastSmoothedQpc_;
        }
        sameStampSpanForGap_ = 0;
        if (rawGapQpc > intervalQpc * (sourceSpan + 1) + maxDeviationQpc) {
            // Genuine delivery stall / regime change: relock to the raw time so
            // post-stall content is not shown early by a stale prediction.
            ++smoothingSnapCount_;
            ResetSmoothingPhase();
            RecordSmoothingPhase(rawQpc, sourceFramesSincePrevious);
            lastSmoothedQpc_ = std::max(rawQpc, lastSmoothedQpc_ + 1);
            lastSmoothedRawQpc_ = rawQpc;
            return lastSmoothedQpc_;
        }

        const int64_t predictedQpc = EstimateSmoothingPhase(rawQpc);
        int64_t smoothedQpc = std::clamp(predictedQpc, rawQpc - maxDeviationQpc, rawQpc + maxDeviationQpc);
        smoothedQpc = std::max(smoothedQpc, lastSmoothedQpc_ + 1);
        lastSmoothedQpc_ = smoothedQpc;
        lastSmoothedRawQpc_ = rawQpc;
        return smoothedQpc;
    }

    // Whether the last smoothed frame had this raw timestamp, so that another one with it is the second of a pair.
    bool IsLastRawTimestamp(int64_t rawQpc) const {
        return rawQpc > 0 && rawQpc == lastSmoothedRawQpc_;
    }

    // Time for a picture of its own that came with the raw timestamp of the frame before (screen capture hands out
    // such pairs when two refreshes get one stamp). Call it instead of Update() and SmoothMonotonicTimestamp(), and
    // only when IsLastRawTimestamp().
    //
    // The pair counts as two source frames, so the fit already knows where each belongs: with a hole before the pair
    // the first is pulled back into it and this one takes the stamp, with a hole after it this one moves forward.
    // The same limits apply as for any other frame: bounded deviation from the raw stamp and strict order.
    int64_t SmoothSameTimestampPicture(int64_t outputIntervalQpc, uint32_t sourceFramesSincePrevious = 1) {
        const uint32_t span = std::max<uint32_t>(1u, sourceFramesSincePrevious);
        ++frameCount_;
        sameStampSpanForInterval_ += span;
        sameStampSpanForGap_ += span;
        RecordSmoothingPhase(lastSmoothedRawQpc_, span);
        const int64_t maxDeviationQpc = GetSmoothingMaxDeviationQpc(outputIntervalQpc);
        int64_t smoothedQpc = lastSmoothedQpc_ + 1;
        if (IsCalibrated() && maxDeviationQpc > 0) {
            smoothedQpc = std::max(smoothedQpc, std::clamp(EstimateSmoothingPhase(lastSmoothedRawQpc_),
                                                           lastSmoothedRawQpc_ - maxDeviationQpc,
                                                           lastSmoothedRawQpc_ + maxDeviationQpc));
        }
        lastSmoothedQpc_ = smoothedQpc;
        return smoothedQpc;
    }

    double GetPredictedFps(int64_t qpcFreq) const {
        if (smoothedIntervalQpc_ < 1.0 || qpcFreq <= 0) {
            return 0.0;
        }
        return static_cast<double>(qpcFreq) / smoothedIntervalQpc_;
    }

    double GetJitterUs(int64_t qpcFreq) const {
        if (smoothedJitterQpc_ < 0.5 || qpcFreq <= 0) {
            return 0.0;
        }
        return smoothedJitterQpc_ * 1000000.0 / static_cast<double>(qpcFreq);
    }

    bool IsCalibrated() const {
        return frameCount_ >= 4;
    }

    // Number of stall/regime-change relocks performed by SmoothMonotonicTimestamp.
    uint64_t SmoothingSnapCount() const {
        return smoothingSnapCount_;
    }

    double SmoothedIntervalQpc() const {
        return smoothedIntervalQpc_;
    }

private:
    struct SmoothingPhaseSample {
        int64_t rawQpc = 0;
        uint64_t sourceOrdinal = 0;
    };

    void ResetSmoothingPhase() {
        smoothingPhaseBegin_ = 0;
        smoothingPhaseCount_ = 0;
        smoothingSourceOrdinal_ = 0;
    }

    void RecordSmoothingPhase(int64_t rawQpc, uint32_t sourceFramesSincePrevious) {
        smoothingSourceOrdinal_ += std::max<uint32_t>(1u, sourceFramesSincePrevious);
        const size_t index = (smoothingPhaseBegin_ + smoothingPhaseCount_) % smoothingPhase_.size();
        smoothingPhase_[index] = {rawQpc, smoothingSourceOrdinal_};
        if (smoothingPhaseCount_ < smoothingPhase_.size()) {
            ++smoothingPhaseCount_;
        } else {
            smoothingPhaseBegin_ = (smoothingPhaseBegin_ + 1) % smoothingPhase_.size();
        }
    }

    int64_t EstimateSmoothingPhase(int64_t fallbackQpc) const {
        if (smoothingPhaseCount_ < 3) {
            return fallbackQpc;
        }
        // Recenter before converting to double: absolute QPC values and source
        // ordinals can grow large, but this window's differences remain small.
        const auto& first = smoothingPhase_[smoothingPhaseBegin_];
        double sumX = 0.0;
        double sumY = 0.0;
        double sumXX = 0.0;
        double sumXY = 0.0;
        for (size_t i = 0; i < smoothingPhaseCount_; ++i) {
            const auto& sample = smoothingPhase_[(smoothingPhaseBegin_ + i) % smoothingPhase_.size()];
            const double x = static_cast<double>(sample.sourceOrdinal - first.sourceOrdinal);
            const double y = static_cast<double>(sample.rawQpc - first.rawQpc);
            sumX += x;
            sumY += y;
            sumXX += x * x;
            sumXY += x * y;
        }
        const double count = static_cast<double>(smoothingPhaseCount_);
        const double denominator = count * sumXX - sumX * sumX;
        if (denominator <= 0.0) {
            return fallbackQpc;
        }
        const double slope = (count * sumXY - sumX * sumY) / denominator;
        const double currentX = static_cast<double>(smoothingSourceOrdinal_ - first.sourceOrdinal);
        return first.rawQpc + static_cast<int64_t>(std::llround(sumY / count + slope * (currentX - sumX / count)));
    }

    std::array<SmoothingPhaseSample, 16> smoothingPhase_{};
    size_t smoothingPhaseBegin_ = 0;
    size_t smoothingPhaseCount_ = 0;
    uint64_t smoothingSourceOrdinal_ = 0;
    double smoothedIntervalQpc_ = 0.0;
    double smoothedJitterQpc_ = 0.0;
    int64_t lastInputQpc_ = 0;
    int64_t gridOriginQpc_ = 0;
    uint32_t frameCount_ = 0;
    uint32_t jitterEmaUpdates_ = 0;
    uint32_t consecutiveGapOutlierIntervals_ = 0;
    int64_t lastSmoothedQpc_ = 0;
    int64_t lastSmoothedRawQpc_ = 0;
    uint64_t smoothingSnapCount_ = 0;
    // Source frames that shared the last raw timestamp, owed to the next interval and to the next stall check.
    int64_t sameStampSpanForInterval_ = 0;
    int64_t sameStampSpanForGap_ = 0;
};

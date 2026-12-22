#pragma once

// Measures Streamline's application-frame cadence from slSetTagForFrame / slSetTag
// calls when neither the game's own Present (DXGI hook) nor slPCLSetMarker arrives.
//
// Some frame-generation runtimes present every output from their own thread while
// a foreign wrapper or driver override generates a different factor than the game
// requested in slDLSSGSetOptions (for example, Horizon Forbidden West's Streamline
// 2.2.1 asks for 2x while a co-resident wrapper outputs 3x: 80 base -> 240 output).
// Tagging calls still execute on the game's render thread once per application
// frame (or per role sharing the same rotating frameToken), so they expose the
// true application cadence without entering DXGI or depending on PCL.
//
// This tracker is intentionally separate from Tracker::applicationPresents_: tag
// calls occur mid-frame rather than at Present, so they must never be paired as a
// Present timestamp for hold measurement or queue-depth conservation.

#include "system_latency_windows.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace ce::system_latency {

// Fewer than 1.65 outputs for each source frame: nothing is being generated. False without both cadences.
inline bool IsBelowGeneratedOutputRatio(int64_t sourceIntervalUs, int64_t outputIntervalUs) {
    return sourceIntervalUs > 0 && outputIntervalUs > 0 && sourceIntervalUs * 100 < outputIntervalUs * 165;
}

// Quantizes sourceIntervalUs / outputIntervalUs into a whole frame-generation
// multiplier within [2, maxMultiplier]. Returns 0 when the ratio is below 1.65x
// (not proven generating / idle) or sits in the ±0.15x dead zone around half
// integers so transient jitter never flaps between adjacent factors.
inline int ResolveMeasuredFGMultiplier(int64_t sourceIntervalUs, int64_t outputIntervalUs,
                                       int maxMultiplier = 6) {
    if (sourceIntervalUs <= 0 || outputIntervalUs <= 0 || maxMultiplier < 2)
        return 0;
    if (sourceIntervalUs > 250'000 || outputIntervalUs > 250'000)
        return 0;
    // Reject ratios below 1.65x before rounding so near-1x idle frames never publish 2x.
    if (IsBelowGeneratedOutputRatio(sourceIntervalUs, outputIntervalUs))
        return 0;

    const int64_t rounded = (sourceIntervalUs * 2 + outputIntervalUs) / (outputIntervalUs * 2);
    if (rounded < 2 || rounded > maxMultiplier)
        return 0;

    const int64_t targetUs = rounded * outputIntervalUs;
    const int64_t diffUs = sourceIntervalUs >= targetUs ? (sourceIntervalUs - targetUs) : (targetUs - sourceIntervalUs);
    if (diffUs * 100 > outputIntervalUs * 35)
        return 0;

    return static_cast<int>(rounded);
}

class ApplicationTagCadence {
public:
    static constexpr int64_t kMinimumIntervalUs = 3'000;
    static constexpr int64_t kMaximumIntervalUs = 250'000;
    static constexpr int64_t kClockResetThresholdUs = 1'000'000;
    static constexpr size_t kMinIntervalsForCadence = 8;
    static constexpr size_t kMinIntervalsForMultiplier = 12;

    void Observe(int64_t timeUs, uint32_t viewportKey, const void* frameToken, bool isFrameScopedApi,
                 bool hasDepthTag) {
        if (timeUs <= 0)
            return;

        if (isFrameScopedApi) {
            if (!frameToken)
                return;
            if (!hasFrameScopedViewport_) {
                hasFrameScopedViewport_ = true;
                frameScopedViewport_ = viewportKey;
            } else if (viewportKey != frameScopedViewport_) {
                // Allow a new viewport to take over once the latched one stops arriving,
                // while ignoring concurrent secondary viewports so streams never mix.
                if (lastFrameScopedUs_ > 0 && timeUs > lastFrameScopedUs_ &&
                    timeUs - lastFrameScopedUs_ > kMaximumIntervalUs) {
                    intervals_.Clear();
                    lastFrameUs_ = 0;
                    recentTokens_ = {};
                    recentTokenWrite_ = 0;
                    frameScopedViewport_ = viewportKey;
                } else {
                    return;
                }
            }
            if (lastFrameScopedUs_ > 0 && timeUs < lastFrameScopedUs_ &&
                lastFrameScopedUs_ - timeUs > kClockResetThresholdUs) {
                Reset();
                hasFrameScopedViewport_ = true;
                frameScopedViewport_ = viewportKey;
            }
            if (usingLegacy_) {
                intervals_.Clear();
                lastFrameUs_ = 0;
                usingLegacy_ = false;
                recentTokens_ = {};
                recentTokenWrite_ = 0;
            }
            lastFrameScopedUs_ = timeUs;
            for (const void* recent : recentTokens_) {
                if (recent == frameToken)
                    return;
            }
            recentTokens_[recentTokenWrite_] = frameToken;
            recentTokenWrite_ = (recentTokenWrite_ + 1) % recentTokens_.size();
            RecordBoundary(timeUs);
            return;
        }

        // Legacy slSetTag has no frameToken. Ignore it while slSetTagForFrame is
        // arriving so callers using both APIs never double-count.
        if (!hasDepthTag)
            return;
        if (lastFrameScopedUs_ > 0 && timeUs >= lastFrameScopedUs_ &&
            timeUs - lastFrameScopedUs_ <= kMaximumIntervalUs) {
            return;
        }
        if (lastFrameScopedUs_ > 0 && timeUs < lastFrameScopedUs_ &&
            lastFrameScopedUs_ - timeUs <= kMaximumIntervalUs) {
            return;
        }
        if (!hasLegacyViewport_) {
            hasLegacyViewport_ = true;
            legacyViewport_ = viewportKey;
        } else if (viewportKey != legacyViewport_) {
            // As above: the next viewport takes over once the latched one has stopped arriving.
            if (timeUs <= lastLegacyUs_ || timeUs - lastLegacyUs_ <= kMaximumIntervalUs)
                return;
            intervals_.Clear();
            lastFrameUs_ = 0;
            legacyViewport_ = viewportKey;
        }
        lastLegacyUs_ = timeUs;
        if (!usingLegacy_) {
            intervals_.Clear();
            lastFrameUs_ = 0;
            usingLegacy_ = true;
        }
        RecordBoundary(timeUs);
    }

    bool IsFresh(int64_t newestObservationUs) const {
        if (lastFrameUs_ <= 0 || intervals_.Size() < kMinIntervalsForCadence)
            return false;
        const int64_t referenceUs = newestObservationUs > lastFrameUs_ ? newestObservationUs : lastFrameUs_;
        return referenceUs - lastFrameUs_ <= kMaximumIntervalUs;
    }

    int64_t FreshIntervalUs(int64_t newestObservationUs, size_t minIntervals = kMinIntervalsForCadence) const {
        if (lastFrameUs_ <= 0 || intervals_.Size() < minIntervals)
            return 0;
        const int64_t referenceUs = newestObservationUs > lastFrameUs_ ? newestObservationUs : lastFrameUs_;
        if (referenceUs - lastFrameUs_ > kMaximumIntervalUs)
            return 0;
        return MedianRing(intervals_);
    }

    size_t IntervalCount() const { return intervals_.Size(); }

    void Reset() {
        intervals_.Clear();
        lastFrameUs_ = 0;
        lastFrameScopedUs_ = 0;
        lastLegacyUs_ = 0;
        recentTokens_ = {};
        recentTokenWrite_ = 0;
        frameScopedViewport_ = 0;
        legacyViewport_ = 0;
        hasFrameScopedViewport_ = false;
        hasLegacyViewport_ = false;
        usingLegacy_ = false;
    }

private:
    void RecordBoundary(int64_t timeUs) {
        if (lastFrameUs_ > 0) {
            if (timeUs <= lastFrameUs_) {
                if (lastFrameUs_ - timeUs > kClockResetThresholdUs)
                    Reset();
                return;
            }
            const int64_t intervalUs = timeUs - lastFrameUs_;
            if (intervalUs < kMinimumIntervalUs)
                return;
            if (intervalUs > kMaximumIntervalUs) {
                intervals_.Clear();
                lastFrameUs_ = timeUs;
                return;
            }
            intervals_.Push(intervalUs);
        }
        lastFrameUs_ = timeUs;
    }

    ValueRing<32> intervals_;
    int64_t lastFrameUs_ = 0;
    int64_t lastFrameScopedUs_ = 0;
    int64_t lastLegacyUs_ = 0;
    // Kept at 2 slots intentionally: slGetNewFrameToken commonly rotates a 3-6
    // token pool, so a larger pointer-only ring collides with past frames and
    // stalls cadence collection.
    std::array<const void*, 2> recentTokens_{};
    size_t recentTokenWrite_ = 0;
    uint32_t frameScopedViewport_ = 0;
    uint32_t legacyViewport_ = 0;
    bool hasFrameScopedViewport_ = false;
    bool hasLegacyViewport_ = false;
    bool usingLegacy_ = false;
};

}  // namespace ce::system_latency

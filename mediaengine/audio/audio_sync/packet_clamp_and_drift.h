#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

#include "timeline_constants.h"

// Packet duration clamping, lead trimming, and clock-mismatch drift compensation.

namespace ce::audio {

inline PacketEndClamp ClampPacketDurationToTargetSamples(int64_t packetPtsSamples, int64_t packetDurationSamples,
                                                         int64_t targetSamples) {
    PacketEndClamp result{};
    result.durationSamples = packetDurationSamples;

    if (targetSamples <= 0 || packetPtsSamples < 0) {
        return result;
    }

    if (packetPtsSamples >= targetSamples) {
        result.keep = false;
        result.durationSamples = 0;
        return result;
    }

    if (packetDurationSamples > 0 && packetDurationSamples > targetSamples - packetPtsSamples) {
        result.clamped = true;
        result.durationSamples = std::max<int64_t>(1, targetSamples - packetPtsSamples);
    }

    return result;
}

inline double ComputeSamplesPerMinute(uint64_t sampleCount, int64_t durationUs) {
    if (durationUs <= 0) {
        return 0.0;
    }

    const double durationMinutes = static_cast<double>(durationUs) / 60000000.0;
    if (durationMinutes <= 0.0) {
        return 0.0;
    }

    return static_cast<double>(sampleCount) / durationMinutes;
}

inline int64_t ResolveAudioSourceClockDriftLagMs(bool isCfrRecording, bool isScreenGrabCfrRecording,
                                                 int64_t screenGrabDriftLagMs, int64_t videoPipelineLagMs,
                                                 int64_t timelineShortfallMs) {
    if (!isCfrRecording) {
        return std::max<int64_t>(0, videoPipelineLagMs) + std::max<int64_t>(0, timelineShortfallMs);
    }

    // Encoder/lookahead latency is downstream of capture and says nothing about
    // the source clock. Screen capture has its own measured content-lag target;
    // inject CFR must therefore keep only the base ingestion reservoir.
    return isScreenGrabCfrRecording ? std::max<int64_t>(0, screenGrabDriftLagMs) : 0;
}

inline int64_t ResolveAudioTargetBufferLagMs(bool isCfrRecording, bool isScreenGrabCfrRecording,
                                              int64_t screenGrabTargetLagMs, int64_t videoPipelineLagMs) {
    if (!isCfrRecording) {
        return std::max<int64_t>(0, videoPipelineLagMs);
    }

    return isScreenGrabCfrRecording ? std::max<int64_t>(0, screenGrabTargetLagMs) : 0;
}

// A track that has fallen more than maxGapSamples behind the live target is catching up after a
// read-stall (alt-tab, DPC spike, encoder overload) and MUST make forward progress on every pull.
// When this returns true the caller suppresses the buffer-wait defer: otherwise a co-mixed source
// sitting at the live edge (a second app keeping up at ~100ms) never accrues the full catch-up
// chunk, so the defer fires every iteration, the track cursor freezes, and the stalled source's
// ring saturates into permanent silence. Only triggers when already multiple seconds behind, so a
// healthy track keeps the defer/buffer-wait protection. initialTrackCatchup is the legitimate
// startup catch-up (its own path) and is never treated as a stall.
inline bool ShouldSuppressBufferDeferForCatchup(int64_t samplesToEncode, int64_t maxGapSamples,
                                                bool initialTrackCatchup) {
    return samplesToEncode > std::max<int64_t>(0, maxGapSamples) && !initialTrackCatchup;
}

inline int64_t ComputeAudioSamplesAllowedBeforeEnd(int64_t targetSamples, int64_t encodedSamples,
                                                   int64_t queuedSamples) {
    return std::max<int64_t>(0, std::max<int64_t>(0, targetSamples) - std::max<int64_t>(0, encodedSamples) -
                                    std::max<int64_t>(0, queuedSamples));
}

inline bool IsTrackAudioStartupSettled(bool trackBootstrapComplete, bool allSourcesPrimed) {
    return trackBootstrapComplete || allSourcesPrimed;
}

struct AudioCaptureEpochReadinessReset {
    bool timelineValid = false;
    bool isPrimed = false;
    bool bootstrapComplete = false;
};

// Capture epochs own packet-format, resampler, timeline, and priming readiness. Bootstrap
// settlement belongs to the recording: once a source has joined a settled track, an endpoint
// or process-loopback reactivation must not make that source a strict startup blocker again.
inline AudioCaptureEpochReadinessReset ComputeAudioCaptureEpochReadinessReset(bool sourceBootstrapComplete) {
    return {false, false, sourceBootstrapComplete};
}

// Defense in depth for persisted/older state or a future reset regression. A settled track
// cannot legitimately contain a live, primed source that is still marked startup-ineligible.
inline bool ShouldRestoreSettledSourceBootstrap(bool trackBootstrapComplete, bool sourceTimelineValid,
                                                 bool sourceIsPrimed, bool sourceBootstrapComplete) {
    return trackBootstrapComplete && sourceTimelineValid && sourceIsPrimed && !sourceBootstrapComplete;
}

inline bool ShouldRememberPreStartPacketForAppBootstrap(bool isAppAudioSource, bool firstSourcePacket,
                                                        int64_t packetTimestampMs, int64_t recordingStartQpcMs,
                                                        int64_t preStartToleranceMs = 5) {
    if (!isAppAudioSource || !firstSourcePacket || recordingStartQpcMs == 0) {
        return false;
    }

    return packetTimestampMs < (recordingStartQpcMs - std::max<int64_t>(0, preStartToleranceMs));
}

inline bool IsAudioSourceEpochResetPending(uint64_t requestedEpoch, uint64_t acknowledgedEpoch) {
    return requestedEpoch != 0 && requestedEpoch != acknowledgedEpoch;
}

inline bool IsOptionalUnstartedAppAudioSource(bool isAppAudioSource, bool sourceTimelineValid,
                                              bool sawPreStartPackets = false,
                                              bool sourceBootstrapComplete = false) {
    return isAppAudioSource && !sourceTimelineValid && (!sawPreStartPackets || sourceBootstrapComplete);
}

inline bool IsExpectedSourceTimelineSilence(bool isAppAudioSource, bool appCaptureRouteEnded,
                                            bool isSystemLoopbackSource, bool hasAlignedStart) {
    return (isAppAudioSource && appCaptureRouteEnded) || (isSystemLoopbackSource && !hasAlignedStart);
}

inline bool IsSourceStartupPrimed(bool sourceIsPrimed, bool sourceTimelineValid, bool isAppAudioSource,
                                  bool sawPreStartPackets = false, bool sourceEpochClosed = false) {
    return sourceIsPrimed || sourceEpochClosed ||
           IsOptionalUnstartedAppAudioSource(isAppAudioSource, sourceTimelineValid, sawPreStartPackets);
}

inline bool IsSourceBootstrapReady(bool sourceBootstrapComplete, bool sourceTimelineValid, bool sourceIsPrimed,
                                   bool isAppAudioSource, size_t bufferedRealSamples, size_t requiredRealSamples,
                                   bool sawPreStartPackets = false, bool sourceEpochClosed = false) {
    if (sourceBootstrapComplete || sourceEpochClosed) {
        return true;
    }

    if (IsOptionalUnstartedAppAudioSource(isAppAudioSource, sourceTimelineValid, sawPreStartPackets)) {
        return true;
    }

    if (!sourceTimelineValid) {
        return false;
    }

    return sourceIsPrimed || bufferedRealSamples >= requiredRealSamples;
}

inline bool IsSourceBootstrapTimelineReady(bool sourceBootstrapComplete, bool optionalUnstartedSource, bool sourceReady,
                                           bool packetlessSilenceReady, size_t bufferedTimelineSamples,
                                           int64_t targetTimelineSamples, bool sourceEpochClosed = false) {
    if (!sourceReady && !packetlessSilenceReady) {
        return false;
    }

    // Already-established, genuinely packetless/optional, and epoch-closed sources have no
    // additional current-epoch samples coming. Waiting for them to cover targetTimelineSamples
    // would deadlock bootstrap (and, under a pending epoch reset, prevent draining the tail
    // required to acknowledge the next epoch). A live started source with buffered audio must
    // cover the first requested range so bootstrap cannot manufacture a short silence notch.
    if (sourceBootstrapComplete || optionalUnstartedSource || packetlessSilenceReady || sourceEpochClosed ||
        targetTimelineSamples <= 0) {
        return true;
    }

    return bufferedTimelineSamples >= static_cast<size_t>(targetTimelineSamples);
}

// Maximum CFR target lead that track bootstrap may wait for a live source that saw pre-start
// packets or a short startup burst and then stopped delivering before covering the first pull.
// Settling after this bound preserves all buffered audio on every source without trimming.
constexpr int64_t kMaxCfrBootstrapWaitMs = 500;

inline bool ShouldReleaseStalledBootstrapSource(bool isCfrRecording, bool sourceBootstrapComplete,
                                                int64_t targetTimelineSamples, int64_t maxBootstrapWaitSamples) {
    return isCfrRecording && !sourceBootstrapComplete && maxBootstrapWaitSamples > 0 &&
           targetTimelineSamples >= maxBootstrapWaitSamples;
}

inline size_t ComputeRequiredBootstrapRealSamples(int64_t targetTimelineSamples, size_t minimumRealSamples) {
    (void)targetTimelineSamples;
    return minimumRealSamples;
}

inline size_t ComputeBufferedRealAudioSamples(size_t bufferedSamples, uint64_t syntheticBufferedSamples) {
    if (syntheticBufferedSamples >= bufferedSamples) {
        return 0;
    }
    return bufferedSamples - static_cast<size_t>(syntheticBufferedSamples);
}

inline uint64_t ConsumeSyntheticBufferedSamples(uint64_t& syntheticBufferedSamples, uint64_t consumedSamples) {
    const uint64_t syntheticConsumed = std::min<uint64_t>(syntheticBufferedSamples, consumedSamples);
    syntheticBufferedSamples -= syntheticConsumed;
    return syntheticConsumed;
}

inline int64_t ResolveSourceTimelineWriteCursor(uint64_t qpcAlignedWrittenSamples, int64_t encodedCursorSamples) {
    return std::max<int64_t>(static_cast<int64_t>(qpcAlignedWrittenSamples),
                             std::max<int64_t>(0, encodedCursorSamples));
}

inline bool IsAudioCaptureEpochTransition(uint64_t previousEpoch, uint64_t packetEpoch) {
    return previousEpoch != 0 && packetEpoch != 0 && packetEpoch != previousEpoch;
}

inline bool IsAppAudioCaptureEpochTransition(bool isAppAudioSource, uint64_t previousEpoch, uint64_t packetEpoch) {
    return isAppAudioSource && IsAudioCaptureEpochTransition(previousEpoch, packetEpoch);
}

// A process-loopback source whose first packet arrives after the recording has advanced
// joins at the live edge (the current track cursor): the absence behind that edge is not
// backfilled into this source's ring. The join never moves past the live edge. Under a CFR
// active content delay a live packet is placed ahead of the track cursor by that delay, and
// the regular timeline placement materializes the lead as silence. Jumping the write cursor
// to the packet instead (the pre-2026-09-26 behavior) discarded the lead: the ring is a FIFO
// read from the encoded cursor, so the late source was encoded one content delay early
// (Fortnite joined 28 min into session 20260926_012955 r0002 and led the video by ~317 ms).
inline LateAppSourceJoin ComputeLateAppSourceJoin(bool isAppAudioSource, bool firstTimelinePacket,
                                                  bool sawPreStartPackets, int64_t packetStartSamples,
                                                  int64_t trackCursorSamples, int64_t sourceWriteCursorSamples,
                                                  int64_t lateJoinThresholdSamples) {
    LateAppSourceJoin result{};
    if (!isAppAudioSource || !firstTimelinePacket || sawPreStartPackets) {
        return result;
    }

    const int64_t packetStart = std::max<int64_t>(0, packetStartSamples);
    const int64_t trackCursor = std::max<int64_t>(0, trackCursorSamples);
    const int64_t threshold = std::max<int64_t>(0, lateJoinThresholdSamples);
    if (packetStart <= threshold || trackCursor <= threshold) {
        return result;
    }

    const int64_t sourceWriteCursor = std::max<int64_t>(0, sourceWriteCursorSamples);
    result.joinLive = true;
    result.joinCursorSamples = std::max<int64_t>(trackCursor, sourceWriteCursor);
    // Lead ahead of the live edge: kept, and written as silence by the timeline placement.
    result.preservedGapSamples = std::max<int64_t>(0, packetStart - result.joinCursorSamples);
    // Absence behind the live edge that this join skips instead of materializing.
    result.suppressedGapSamples = std::max<int64_t>(0, result.joinCursorSamples - sourceWriteCursor);
    return result;
}

inline bool ShouldDrainStoppedCaptureQueuesBeforeFinalAudioPull(bool audioThreadRunning, bool audioOnlyRecording,
                                                                int64_t videoTargetDurationUs) {
    return audioThreadRunning && !audioOnlyRecording && videoTargetDurationUs > 0;
}

inline bool ShouldDeferCfrAudioPullForSourceBuffer(bool isCfrRecording, bool forceDrain, bool optionalUnstartedSource,
                                                   bool sparseStartedSourceMaySilence, int64_t requestedSamples,
                                                   size_t bufferedTimelineSamples) {
    if (!isCfrRecording || forceDrain || optionalUnstartedSource || sparseStartedSourceMaySilence ||
        requestedSamples <= 0) {
        return false;
    }

    return bufferedTimelineSamples < static_cast<size_t>(requestedSamples);
}

inline bool ShouldWaitForFinalCfrSourceCatchup(bool isCfrRecording, bool strictSource, bool optionalUnstartedSource,
                                               bool sparseStartedSourceMaySilence, int64_t requestedSamples,
                                               size_t bufferedTimelineSamples) {
    if (!isCfrRecording || !strictSource || optionalUnstartedSource || sparseStartedSourceMaySilence ||
        requestedSamples <= 0) {
        return false;
    }

    return bufferedTimelineSamples < static_cast<size_t>(requestedSamples);
}

inline bool ShouldTreatSparseStartedSourceAsSilence(bool isCfrRecording, bool sourceTimelineValid,
                                                    bool sourceBootstrapComplete, bool optionalUnstartedSource,
                                                    bool finalStopDrain = false) {
    (void)finalStopDrain;
    // WASAPI loopback and microphone clients may legally produce no packets
    // while silent.  Once their shared timeline is valid and bootstrap has
    // completed, the missing interval is silence for every source type, not a
    // reason to block a co-mixed track indefinitely.
    return isCfrRecording && sourceTimelineValid && sourceBootstrapComplete && !optionalUnstartedSource;
}

}  // namespace ce::audio

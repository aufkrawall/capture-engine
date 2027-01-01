#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace ce::mux {

enum class HeaderValidationIssue : uint8_t {
    kNone = 0,
    kMissingStream,
    kMissingCodecParams,
    kInvalidTimeBase,
};

enum class VideoOutputDisposition : uint8_t {
    kPublish = 0,
    kDiscardCancelled,
    kDiscardNoVideo,
    // The trailer or the final close reported an error (or the duration
    // accounting broke), but committed video packets are already on disk. The
    // recording is kept: see below.
    kPublishAfterFinalizeFailure,
    // Cancellation arrived after video packets were already on disk. Kept for
    // the same reason as finalize failures: committed content is never deleted.
    kPublishAfterCancel,
};

// Committed video packets are never deleted, whatever the exit path. FFmpeg's
// av_write_trailer returns the AVIOContext's sticky error, so a single
// transient write failure anywhere in a multi-hour recording - or a full disk
// while the final cues are written - used to delete the entire file. A
// cancellation after live output (and a one-packet HDR metadata failure that
// used to mark the whole session cancelled) had the same effect. Everything
// written before the fault is still playable (Matroska without cues seeks
// slower, but plays and remuxes), and deleting it is the one outcome the user
// can never recover from. Disc deletion therefore requires exactly zero
// committed video packets.
inline VideoOutputDisposition SelectVideoOutputDisposition(bool cancellationRequested, int trailerResult,
                                                           int closeResult, int64_t finalDurationUs,
                                                           uint64_t writtenVideoPackets) {
    if (writtenVideoPackets == 0) {
        // Without committed video there is nothing to save, cancel or not.
        return cancellationRequested ? VideoOutputDisposition::kDiscardCancelled
                                     : VideoOutputDisposition::kDiscardNoVideo;
    }
    if (cancellationRequested) {
        return VideoOutputDisposition::kPublishAfterCancel;
    }
    if (trailerResult < 0 || closeResult < 0 || finalDurationUs <= 0) {
        return VideoOutputDisposition::kPublishAfterFinalizeFailure;
    }
    return VideoOutputDisposition::kPublish;
}

// An output I/O deadline (0 = no blocking output operation in flight) has
// passed. The one expiry rule shared by FFmpeg's interrupt callback, which can
// only refuse the NEXT transfer, and the synchronous-I/O cancellation that
// breaks a write already blocked in the kernel (a dead network share or a
// dying disk never returns to FFmpeg's interrupt check on its own).
inline bool IsOutputIoDeadlineExpired(uint64_t deadlineMs, uint64_t nowMs) {
    return deadlineMs != 0 && nowMs >= deadlineMs;
}

// A live stream that cannot write for 5 s has lost its bounded-latency
// contract. A local file gets longer - a slow disk can legitimately stall on a
// large keyframe flush - but never unbounded: a hung write (dead network share,
// dying disk) must not wedge the writer thread forever.
inline constexpr uint64_t kLiveOutputIoTimeoutMs = 5000;
inline constexpr uint64_t kLocalOutputIoTimeoutMs = 30000;

// A flush makes a network drive send everything it has cached, which takes a slow one far longer than one write.
// The local output sink arms its flushes with this deadline.
inline constexpr uint64_t kTargetFlushTimeoutMs = 300000ull;

// How long Stop() keeps waiting on an async writer that has stopped advancing.
// Every blocking output operation is already bounded by its own deadline and cancelled when it expires, so a writer
// that stalls longer than the longest deadline plus the time to fail that operation and finish is genuinely hung.
// The longest is the sink's flush above: a slow network drive legitimately takes minutes to send what it cached,
// and Stop() must not report a writer inside that permitted flush as a finalize timeout.
inline constexpr uint64_t kWriterFinalizeStallTimeoutMs = kTargetFlushTimeoutMs + kLocalOutputIoTimeoutMs + 15000;

// Finalize wait that judges the writer by progress, not by total duration.
// The writer drains everything queued at stop before the trailer, so on a slow
// target (a network share draining ~1 MB/s with tens of MB queued) a correct
// finalize can take far longer than any fixed budget; abandoning it early made
// Stop() report a failed recording that the writer published moments later.
// `progress` is any counter the writer advances when an output operation
// completes or its finalize phase changes.
class WriterFinalizeProgressWatch {
public:
    void Begin(uint64_t progress, uint64_t nowMs) {
        lastProgress_ = progress;
        lastProgressTickMs_ = nowMs;
    }

    // Milliseconds since the writer last advanced.
    uint64_t Observe(uint64_t progress, uint64_t nowMs) {
        if (progress != lastProgress_) {
            lastProgress_ = progress;
            lastProgressTickMs_ = nowMs;
        }
        return nowMs >= lastProgressTickMs_ ? nowMs - lastProgressTickMs_ : 0;
    }

private:
    uint64_t lastProgress_ = 0;
    uint64_t lastProgressTickMs_ = 0;
};

inline bool IsWriterFinalizeStalled(uint64_t idleMs) {
    return idleMs >= kWriterFinalizeStallTimeoutMs;
}

// Whether the last finalized output must be reported as degraded. A writer
// that had not finished finalizing when Stop() gave up owns the trailer, close
// and CFR coverage check that would report a loss; their outcome is unknown at
// completion time, so a clean-save claim would be a guess.
inline bool IsFinalizedOutputDegraded(uint32_t muxOutputErrors, uint32_t hdrMetadataDrops,
                                      bool cfrCoverageIncomplete, bool finalizeTimedOut) {
    return muxOutputErrors > 0 || hdrMetadataDrops > 0 || cfrCoverageIncomplete || finalizeTimedOut;
}

inline bool ShouldPublishVideoOutput(VideoOutputDisposition disposition) {
    return disposition == VideoOutputDisposition::kPublish ||
           disposition == VideoOutputDisposition::kPublishAfterFinalizeFailure ||
           disposition == VideoOutputDisposition::kPublishAfterCancel;
}

// Audio-only recordings follow the same rule: once packets are committed, a
// failed trailer or close keeps the file instead of deleting it. Without any
// committed packet the old contract stands (publish only a cleanly finalized
// file).
inline bool ShouldPublishAudioOnlyOutput(bool trailerSucceeded, bool closeSucceeded, uint64_t writtenPackets) {
    return writtenPackets > 0 || (trailerSucceeded && closeSucceeded);
}

inline const char* VideoOutputDispositionToString(VideoOutputDisposition disposition) {
    switch (disposition) {
        case VideoOutputDisposition::kPublish:
            return "publish";
        case VideoOutputDisposition::kDiscardCancelled:
            return "cancelled-before-live";
        case VideoOutputDisposition::kPublishAfterFinalizeFailure:
            return "publish-after-finalize-failure";
        case VideoOutputDisposition::kPublishAfterCancel:
            return "publish-after-cancel";
        case VideoOutputDisposition::kDiscardNoVideo:
            return "no-video-packets";
    }
    return "unknown";
}

inline HeaderValidationIssue ValidateStreamForHeader(bool hasStream, bool hasCodecParams, int timeBaseNum,
                                                     int timeBaseDen) {
    if (!hasStream) {
        return HeaderValidationIssue::kMissingStream;
    }
    if (!hasCodecParams) {
        return HeaderValidationIssue::kMissingCodecParams;
    }
    if (timeBaseNum <= 0 || timeBaseDen <= 0) {
        return HeaderValidationIssue::kInvalidTimeBase;
    }
    return HeaderValidationIssue::kNone;
}

inline const char* HeaderValidationIssueToString(HeaderValidationIssue issue) {
    switch (issue) {
        case HeaderValidationIssue::kNone:
            return "none";
        case HeaderValidationIssue::kMissingStream:
            return "missing stream";
        case HeaderValidationIssue::kMissingCodecParams:
            return "missing codec parameters";
        case HeaderValidationIssue::kInvalidTimeBase:
            return "invalid time base";
    }
    return "unknown";
}

inline int64_t ComputeDurationDeltaUs(int64_t lhsUs, int64_t rhsUs) {
    return lhsUs >= rhsUs ? (lhsUs - rhsUs) : (rhsUs - lhsUs);
}

inline bool IsDurationWithinToleranceUs(int64_t lhsUs, int64_t rhsUs, int64_t toleranceUs = 0) {
    if (toleranceUs < 0) {
        toleranceUs = 0;
    }
    return ComputeDurationDeltaUs(lhsUs, rhsUs) <= toleranceUs;
}

inline int64_t CeilDurationUnitUs(int64_t numerator, int64_t denominator) {
    if (numerator <= 0 || denominator <= 0) {
        return 0;
    }
    return (numerator * 1000000LL + denominator - 1) / denominator;
}

inline int64_t ComputeAudioMuxRoundingToleranceUs(int sampleRate, int timeBaseNum, int timeBaseDen) {
    int64_t toleranceUs = 1;
    if (sampleRate > 0) {
        toleranceUs = std::max<int64_t>(toleranceUs, CeilDurationUnitUs(1, sampleRate));
    }
    if (timeBaseNum > 0 && timeBaseDen > 0) {
        toleranceUs = std::max<int64_t>(toleranceUs, CeilDurationUnitUs(timeBaseNum, timeBaseDen));
    }
    return toleranceUs;
}

inline int64_t ComputeAudioPaddingDurationUs(uint64_t samples, int sampleRate) {
    if (samples == 0 || sampleRate <= 0) {
        return 0;
    }
    return static_cast<int64_t>((samples * 1000000ULL + static_cast<uint64_t>(sampleRate) / 2ULL) /
                                static_cast<uint64_t>(sampleRate));
}

inline int64_t ComputeDecodedAudioDurationUs(int64_t packetCoverageDurationUs, int sampleRate,
                                             uint64_t initialPaddingSamples, uint64_t terminalPaddingSamples) {
    if (packetCoverageDurationUs <= 0) {
        return 0;
    }
    const int64_t paddingUs = ComputeAudioPaddingDurationUs(initialPaddingSamples + terminalPaddingSamples, sampleRate);
    return std::max<int64_t>(0, packetCoverageDurationUs - paddingUs);
}

// The container duration of a stream is the end of its last packet (pts + duration). A drained tail packet that
// is shorter than the codec frame (libopus marks it with its real-sample count and an end skip of
// frame - duration) therefore already excludes that part, so only the skip beyond it still has to come off the
// duration. Full-length packets carry their whole skip.
inline uint64_t ComputeResidualTerminalDiscardSamples(uint64_t endSkipSamples, int64_t terminalPacketDurationSamples,
                                                      int64_t frameSamples) {
    if (terminalPacketDurationSamples <= 0 || frameSamples <= terminalPacketDurationSamples) {
        return endSkipSamples;
    }
    const uint64_t impliedByDuration = static_cast<uint64_t>(frameSamples - terminalPacketDurationSamples);
    return endSkipSamples > impliedByDuration ? endSkipSamples - impliedByDuration : 0;
}

inline int64_t ComputeCfrAudioLatticeFrameQuantum(int fps, const std::vector<int>& sampleRates) {
    if (fps <= 0) {
        return 0;
    }
    int64_t quantum = 1;
    for (int sampleRate : sampleRates) {
        if (sampleRate <= 0) {
            continue;
        }
        const int64_t rateQuantum = fps / std::gcd(fps, sampleRate);
        const int64_t divisor = std::gcd(quantum, rateQuantum);
        if (quantum > std::numeric_limits<int64_t>::max() / (rateQuantum / divisor)) {
            return 0;
        }
        quantum *= rateQuantum / divisor;
    }
    return quantum;
}

inline int64_t ComputeCfrAudioLatticeExtensionFrames(int64_t frameCount, int64_t frameQuantum) {
    if (frameCount < 0 || frameQuantum <= 0) {
        return 0;
    }
    const int64_t remainder = frameCount % frameQuantum;
    return remainder == 0 ? 0 : frameQuantum - remainder;
}

inline int64_t ChoosePostMuxStreamStartUs(int64_t streamStartUs, bool hasStreamStart, int64_t firstPacketStartUs,
                                          bool hasFirstPacketStart) {
    if (hasStreamStart && hasFirstPacketStart) {
        return std::min(streamStartUs, firstPacketStartUs);
    }
    if (hasStreamStart) {
        return streamStartUs;
    }
    if (hasFirstPacketStart) {
        return firstPacketStartUs;
    }
    return 0;
}

// Packets come in decode order: with B-frames a frame may follow others that are shown after it. More starts than any
// encoder reorders wait here until they are compared in the order they are shown.
class PresentationGapMeter {
public:
    void Observe(int64_t startUs) {
        if (waiting_ == starts_.size())
            Show(starts_[--waiting_]);
        size_t at = waiting_++;  // latest first
        for (; at > 0 && starts_[at - 1] < startUs; --at)
            starts_[at] = starts_[at - 1];
        starts_[at] = startUs;
    }
    // The longest distance between the starts of two frames shown one after the other.
    int64_t LargestGapUs() const {
        PresentationGapMeter rest = *this;
        while (rest.waiting_ > 0)
            rest.Show(rest.starts_[--rest.waiting_]);
        return rest.largestUs_;
    }

private:
    void Show(int64_t startUs) {
        if (shown_)
            largestUs_ = std::max(largestUs_, startUs - lastShownUs_);
        lastShownUs_ = shown_ ? std::max(lastShownUs_, startUs) : startUs;
        shown_ = true;
    }
    std::array<int64_t, 16> starts_{};
    size_t waiting_ = 0;
    bool shown_ = false;
    int64_t lastShownUs_ = 0;
    int64_t largestUs_ = 0;
};

// Whether the encoder's packets come in the order a muxer needs. With reordering (B-frames) the presentation times step
// back at every group by design, and the first decode times lie before zero; only the decode times have to advance then.
class PacketOrderCheck {
public:
    struct Verdict {
        bool negative = false;
        bool backwards = false;
        int64_t previous = 0;  // of the clock that went backwards
        int64_t current = 0;
    };
    Verdict Observe(int64_t pts, int64_t dts, bool reordered) {
        Verdict verdict;
        verdict.negative = pts < 0 || (!reordered && dts < 0);
        verdict.current = reordered ? dts : pts;
        verdict.previous = seen_ ? last_ : verdict.current;
        verdict.backwards = verdict.current < verdict.previous;
        last_ = verdict.current;
        seen_ = true;
        return verdict;
    }
    void Reset() {
        *this = {};
    }

private:
    bool seen_ = false;
    int64_t last_ = 0;
};

struct PacketTimelineStats {
    bool seen = false;
    uint32_t packetCount = 0;
    int64_t firstStartUs = 0;
    int64_t lastStartUs = 0;
    int64_t lastEndUs = 0;
    int64_t lastDecodedEndUs = 0;
    PresentationGapMeter gaps;
    int64_t maxPacketDurationSamples = 0;
};

inline int64_t ComputePacketEndUs(int64_t packetStartUs, int64_t packetDurationUs) {
    return std::max<int64_t>(0, packetStartUs) + std::max<int64_t>(0, packetDurationUs);
}

inline void ObservePacketTimeline(PacketTimelineStats& stats, int64_t packetStartUs, int64_t packetDurationUs,
                                  int64_t terminalDiscardUs = 0) {
    const int64_t clampedStartUs = std::max<int64_t>(0, packetStartUs);
    const int64_t packetEndUs = ComputePacketEndUs(packetStartUs, packetDurationUs);
    if (!stats.seen) {
        stats.seen = true;
        stats.firstStartUs = clampedStartUs;
    }
    stats.lastStartUs = std::max(stats.lastStartUs, clampedStartUs);
    stats.gaps.Observe(clampedStartUs);
    stats.packetCount++;
    stats.lastEndUs = std::max(stats.lastEndUs, packetEndUs);
    stats.lastDecodedEndUs =
        std::max(stats.lastDecodedEndUs, std::max<int64_t>(0, packetEndUs - std::max<int64_t>(0, terminalDiscardUs)));
}

inline bool PacketTimelineExceedsTarget(const PacketTimelineStats& stats, int64_t targetDurationUs,
                                        int64_t toleranceUs = 0) {
    if (!stats.seen) {
        return false;
    }
    return stats.lastEndUs > targetDurationUs + std::max<int64_t>(0, toleranceUs);
}

}  // namespace ce::mux

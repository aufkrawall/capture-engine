#include <gtest/gtest.h>

#include "mediaengine/mux/matroska_timing.h"
#include "mediaengine/mux/mux_invariants.h"
#include "source_fragment_reader.h"

namespace {

using ce::mux::ChoosePostMuxStreamStartUs;
using ce::mux::ComputeAudioMuxRoundingToleranceUs;
using ce::mux::ComputeAudioPaddingDurationUs;
using ce::mux::ComputeCfrAudioLatticeExtensionFrames;
using ce::mux::ComputeCfrAudioLatticeFrameQuantum;
using ce::mux::ComputeDecodedAudioDurationUs;
using ce::mux::ComputeResidualTerminalDiscardSamples;
using ce::mux::ComputeDurationDeltaUs;
using ce::mux::ComputePacketEndUs;
using ce::mux::HeaderValidationIssue;
using ce::mux::HeaderValidationIssueToString;
using ce::mux::IsDurationWithinToleranceUs;
using ce::mux::ObservePacketTimeline;
using ce::mux::PacketTimelineExceedsTarget;
using ce::mux::PacketTimelineStats;
using ce::mux::ValidateStreamForHeader;
using ce::mux::SelectVideoOutputDisposition;
using ce::mux::VideoOutputDisposition;

}  // namespace

TEST(MuxInvariantTest, BundledMatroskaMuxerRequiresAndReportsMicrosecondPrecision) {
    AVFormatContext* formatContext = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&formatContext, nullptr, "matroska", nullptr), 0);
    ASSERT_NE(formatContext, nullptr);
    EXPECT_TRUE(ce::media::IsMatroskaMuxer(formatContext));
    EXPECT_TRUE(ce::media::RequireMicrosecondMatroskaTimestampPrecision(formatContext));
    avformat_free_context(formatContext);
}

TEST(MuxInvariantTest, VideoOutputPublishesOnlyCommittedVideo) {
    EXPECT_EQ(SelectVideoOutputDisposition(false, 0, 0, 16667, 1), VideoOutputDisposition::kPublish);
    EXPECT_EQ(SelectVideoOutputDisposition(true, 0, 0, 16667, 1),
              VideoOutputDisposition::kPublishAfterCancel);
    EXPECT_EQ(SelectVideoOutputDisposition(false, 0, 0, 0, 1), VideoOutputDisposition::kPublishAfterFinalizeFailure);
    EXPECT_EQ(SelectVideoOutputDisposition(false, 0, 0, 16667, 0), VideoOutputDisposition::kDiscardNoVideo);
    EXPECT_TRUE(ce::mux::ShouldPublishVideoOutput(VideoOutputDisposition::kPublish));
    EXPECT_FALSE(ce::mux::ShouldPublishVideoOutput(VideoOutputDisposition::kDiscardCancelled));
    EXPECT_FALSE(ce::mux::ShouldPublishVideoOutput(VideoOutputDisposition::kDiscardNoVideo));
}

// Regression: a cancellation after live output (and the one-packet HDR metadata
// failure that used to mark the whole session cancelled) deleted recordings
// with hours of committed packets. Committed video survives every exit path;
// only a recording with exactly zero committed video packets is deleted.
TEST(MuxInvariantTest, CommittedVideoSurvivesEveryNonEmptyExitPath) {
    constexpr int64_t kTwoHoursUs = 2LL * 60 * 60 * 1000000;
    EXPECT_EQ(SelectVideoOutputDisposition(true, 0, 0, kTwoHoursUs, 432000),
              VideoOutputDisposition::kPublishAfterCancel);
    EXPECT_EQ(SelectVideoOutputDisposition(true, -1, -1, kTwoHoursUs, 432000),
              VideoOutputDisposition::kPublishAfterCancel);
    EXPECT_EQ(SelectVideoOutputDisposition(false, 0, 0, 0, 432000),
              VideoOutputDisposition::kPublishAfterFinalizeFailure);
    EXPECT_TRUE(ce::mux::ShouldPublishVideoOutput(VideoOutputDisposition::kPublishAfterCancel));
    EXPECT_STREQ(ce::mux::VideoOutputDispositionToString(VideoOutputDisposition::kPublishAfterCancel),
                 "publish-after-cancel");
}

// Regression: av_write_trailer returns the AVIOContext's sticky error, so one
// transient write failure anywhere in a long recording, or a full disk while the
// final index is written, used to delete the whole recording.
TEST(MuxInvariantTest, FinalizeFailureKeepsCommittedVideo) {
    constexpr int64_t kTwoHoursUs = 2LL * 60 * 60 * 1000000;
    EXPECT_EQ(SelectVideoOutputDisposition(false, -28, 0, kTwoHoursUs, 432000),
              VideoOutputDisposition::kPublishAfterFinalizeFailure);
    EXPECT_EQ(SelectVideoOutputDisposition(false, 0, -5, 16667, 1),
              VideoOutputDisposition::kPublishAfterFinalizeFailure);
    EXPECT_TRUE(ce::mux::ShouldPublishVideoOutput(VideoOutputDisposition::kPublishAfterFinalizeFailure));
    EXPECT_STREQ(ce::mux::VideoOutputDispositionToString(VideoOutputDisposition::kPublishAfterFinalizeFailure),
                 "publish-after-finalize-failure");

    // Without committed video there is nothing to save, finalize failure or not;
    // with committed video a cancellation keeps the file (CommittedVideoSurvives
    // EveryNonEmptyExitPath pins the full matrix).
    EXPECT_EQ(SelectVideoOutputDisposition(false, -1, -1, 16667, 0), VideoOutputDisposition::kDiscardNoVideo);
    EXPECT_EQ(SelectVideoOutputDisposition(true, -1, -1, kTwoHoursUs, 432000),
              VideoOutputDisposition::kPublishAfterCancel);
}

TEST(MuxInvariantTest, AudioOnlyFinalizeFailureKeepsCommittedPackets) {
    EXPECT_TRUE(ce::mux::ShouldPublishAudioOnlyOutput(true, true, 0));
    EXPECT_TRUE(ce::mux::ShouldPublishAudioOnlyOutput(false, true, 1200));
    EXPECT_TRUE(ce::mux::ShouldPublishAudioOnlyOutput(true, false, 1200));
    EXPECT_FALSE(ce::mux::ShouldPublishAudioOnlyOutput(false, true, 0));
    EXPECT_FALSE(ce::mux::ShouldPublishAudioOnlyOutput(true, false, 0));
}

TEST(MuxInvariantTest, HeaderValidationAcceptsStreamsWithCodecParamsAndTimeBase) {
    EXPECT_EQ(ValidateStreamForHeader(true, true, 1, 1000), HeaderValidationIssue::kNone);
}

TEST(MuxInvariantTest, HeaderValidationRejectsMissingStream) {
    EXPECT_EQ(ValidateStreamForHeader(false, false, 0, 0), HeaderValidationIssue::kMissingStream);
    EXPECT_STREQ(HeaderValidationIssueToString(HeaderValidationIssue::kMissingStream), "missing stream");
}

TEST(MuxInvariantTest, HeaderValidationRejectsMissingCodecParameters) {
    EXPECT_EQ(ValidateStreamForHeader(true, false, 1, 1000), HeaderValidationIssue::kMissingCodecParams);
    EXPECT_STREQ(HeaderValidationIssueToString(HeaderValidationIssue::kMissingCodecParams), "missing codec parameters");
}

TEST(MuxInvariantTest, HeaderValidationRejectsInvalidTimeBase) {
    EXPECT_EQ(ValidateStreamForHeader(true, true, 0, 1000), HeaderValidationIssue::kInvalidTimeBase);
    EXPECT_EQ(ValidateStreamForHeader(true, true, 1, 0), HeaderValidationIssue::kInvalidTimeBase);
    EXPECT_STREQ(HeaderValidationIssueToString(HeaderValidationIssue::kInvalidTimeBase), "invalid time base");
}

TEST(MuxInvariantTest, DurationDeltaAndToleranceAreAbsolute) {
    EXPECT_EQ(ComputeDurationDeltaUs(1000, 900), 100);
    EXPECT_EQ(ComputeDurationDeltaUs(900, 1000), 100);
    EXPECT_TRUE(IsDurationWithinToleranceUs(1000, 1001, 1));
    EXPECT_FALSE(IsDurationWithinToleranceUs(1000, 1002, 1));
    EXPECT_TRUE(IsDurationWithinToleranceUs(1000, 1000, -1));
    EXPECT_FALSE(IsDurationWithinToleranceUs(1000, 1002, -1));
}

TEST(MuxInvariantTest, AudioMuxRoundingToleranceCoversOneSampleOrTimebaseTick) {
    EXPECT_EQ(ComputeAudioMuxRoundingToleranceUs(48000, 1, 1000000), 21);
    EXPECT_EQ(ComputeAudioMuxRoundingToleranceUs(0, 1, 1000000), 1);
    EXPECT_EQ(ComputeAudioMuxRoundingToleranceUs(48000, 1, 1000), 1000);
    EXPECT_EQ(ComputeAudioMuxRoundingToleranceUs(0, 0, 0), 1);
}

TEST(MuxInvariantTest, AacPacketCoverageExcludesCodecPrimingAndTerminalPadding) {
    EXPECT_EQ(ComputeAudioPaddingDurationUs(1024, 48000), 21333);
    EXPECT_EQ(ComputeDecodedAudioDurationUs(16938666, 48000, 1024, 32), 16916666);
    EXPECT_EQ(ComputeDecodedAudioDurationUs(33770666, 48000, 1024, 768), 33733333);
    EXPECT_EQ(ComputeDecodedAudioDurationUs(1000, 0, 1024, 32), 1000);
}

TEST(MuxInvariantTest, CfrEndpointExtendsOnlyToTheMinimumCommonAudioLattice) {
    EXPECT_EQ(ComputeCfrAudioLatticeFrameQuantum(120, {48000}), 1);
    EXPECT_EQ(ComputeCfrAudioLatticeFrameQuantum(144, {48000}), 3);
    EXPECT_EQ(ComputeCfrAudioLatticeFrameQuantum(144, {44100, 48000}), 12);
    EXPECT_EQ(ComputeCfrAudioLatticeExtensionFrames(100, 3), 2);
    EXPECT_EQ(ComputeCfrAudioLatticeExtensionFrames(102, 3), 0);
    EXPECT_EQ(ComputeCfrAudioLatticeExtensionFrames(109, 12), 11);
}

TEST(MuxInvariantTest, PostMuxStartUsesPrimingStartBeforeFirstReadablePacket) {
    EXPECT_EQ(ChoosePostMuxStreamStartUs(-6500, true, 13500, true), -6500);
    EXPECT_EQ(ChoosePostMuxStreamStartUs(0, true, 33333, true), 0);
    EXPECT_EQ(ChoosePostMuxStreamStartUs(0, false, 33333, true), 33333);
    EXPECT_EQ(ChoosePostMuxStreamStartUs(0, false, 0, false), 0);
}

TEST(MuxInvariantTest, PacketTimelineTracksActualPacketEnd) {
    PacketTimelineStats stats;
    ObservePacketTimeline(stats, 0, 8333);
    ObservePacketTimeline(stats, 8333, 8334);

    EXPECT_TRUE(stats.seen);
    EXPECT_EQ(stats.packetCount, 2u);
    EXPECT_EQ(stats.firstStartUs, 0);
    EXPECT_EQ(stats.lastStartUs, 8333);
    EXPECT_EQ(stats.lastEndUs, 16667);
    EXPECT_EQ(stats.gaps.LargestGapUs(), 8333);
}

TEST(MuxInvariantTest, PacketTimelineFindsTheMissingFrameInDecodeOrder) {
    PacketTimelineStats stats;
    ObservePacketTimeline(stats, 0, 8333);
    ObservePacketTimeline(stats, 8333, 8333);
    ObservePacketTimeline(stats, 33333, 8333);
    ObservePacketTimeline(stats, 25000, 8333);

    EXPECT_EQ(stats.gaps.LargestGapUs(), 16667) << "nothing is shown at 16667";
    EXPECT_EQ(stats.lastStartUs, 33333);
}

// HEVC and H.264 write each P-frame before the B-frames shown in front of it. That is no gap: such recordings used to
// be reported as degraded although every frame was there.
TEST(MuxInvariantTest, PacketTimelineTakesReorderedBFramesAsComplete) {
    constexpr int64_t kTickUs = 10'000;
    const auto largestGapTicks = [](int bFrames, int64_t missingSlot) {
        PacketTimelineStats stats;
        const auto observe = [&](int64_t slot) {
            if (slot != missingSlot)
                ObservePacketTimeline(stats, slot * kTickUs, kTickUs);
        };
        observe(0);
        for (int64_t anchor = bFrames + 1; anchor < 500; anchor += bFrames + 1) {
            observe(anchor);
            observe(anchor - (bFrames + 1) / 2);  // the B-frame the others refer to
            for (int64_t slot = anchor - bFrames; slot < anchor; ++slot) {
                if (slot != anchor - (bFrames + 1) / 2)
                    observe(slot);
            }
        }
        return stats.gaps.LargestGapUs() / kTickUs;
    };
    for (int bFrames = 1; bFrames <= 4; ++bFrames) {
        EXPECT_EQ(largestGapTicks(bFrames, -1), 1) << bFrames;
        for (const int64_t missing : {7, 101, 102, 103, 104, 105})
            EXPECT_EQ(largestGapTicks(bFrames, missing), 2) << bFrames << " missing " << missing;
    }
}

// Every recording with B-frames in H.264 or HEVC used to log 30-40 warnings a second about times that were right.
TEST(MuxInvariantTest, ReorderedPacketsAreJudgedByTheirDecodeTimes) {
    ce::mux::PacketOrderCheck order;
    const int64_t pts[] = {0, 3, 1, 2, 6, 4, 5};
    for (int64_t packet = 0; packet < 7; ++packet) {
        const auto verdict = order.Observe(pts[packet], packet - 1, true);
        EXPECT_FALSE(verdict.backwards) << packet;
        EXPECT_FALSE(verdict.negative) << "the first decode time lies before zero: " << packet;
    }
    const auto verdict = order.Observe(9, 4, true);
    EXPECT_TRUE(verdict.backwards) << "a decode time that steps back is wrong in any stream";
    EXPECT_EQ(verdict.previous, 5);
    EXPECT_EQ(verdict.current, 4);
    EXPECT_TRUE(order.Observe(-1, 7, true).negative);

    order.Reset();
    EXPECT_FALSE(order.Observe(0, 0, false).backwards) << "a new recording starts over";
    EXPECT_FALSE(order.Observe(2, 2, false).backwards);
    EXPECT_TRUE(order.Observe(1, 3, false).backwards) << "without B-frames the shown times have to advance";
    EXPECT_TRUE(order.Observe(3, -1, false).negative);
}

TEST(MuxInvariantTest, PacketTimelineDetectsAudioPastMetadataTarget) {
    PacketTimelineStats stats;
    ObservePacketTimeline(stats, 102485333, 85333);

    EXPECT_EQ(ComputePacketEndUs(102485333, 85333), 102570666);
    EXPECT_TRUE(PacketTimelineExceedsTarget(stats, 102183333, 1000));
    EXPECT_FALSE(PacketTimelineExceedsTarget(stats, 102570000, 1000));
}

TEST(MuxInvariantTest, PacketTimelineExcludesTerminalDiscardFromDecodedEndpoint) {
    PacketTimelineStats stats;
    ObservePacketTimeline(stats, 16896000, 21333, 667);

    EXPECT_EQ(stats.lastEndUs, 16917333);
    EXPECT_EQ(stats.lastDecodedEndUs, 16916666);
}

TEST(MuxInvariantTest, OutputIoDeadlineExpiresOnlyWhileArmed) {
    EXPECT_FALSE(ce::mux::IsOutputIoDeadlineExpired(0, 0));
    EXPECT_FALSE(ce::mux::IsOutputIoDeadlineExpired(0, 123456));
    EXPECT_FALSE(ce::mux::IsOutputIoDeadlineExpired(5000, 4999));
    EXPECT_TRUE(ce::mux::IsOutputIoDeadlineExpired(5000, 5000));
    EXPECT_TRUE(ce::mux::IsOutputIoDeadlineExpired(5000, 90000));
}

// A finalize Stop() stopped waiting for has an unknown outcome: it must never
// be reported as a clean save.
TEST(MuxInvariantTest, UnfinishedFinalizeIsReportedDegraded) {
    EXPECT_FALSE(ce::mux::IsFinalizedOutputDegraded(0, 0, false, false));
    EXPECT_TRUE(ce::mux::IsFinalizedOutputDegraded(0, 0, false, true));
    EXPECT_TRUE(ce::mux::IsFinalizedOutputDegraded(1, 0, false, false));
    EXPECT_TRUE(ce::mux::IsFinalizedOutputDegraded(0, 1, false, false));
    EXPECT_TRUE(ce::mux::IsFinalizedOutputDegraded(0, 0, true, false));
}

// Regression (session 20261002_092450): a 6 s 4K recording to a network share
// queued 34 MB that drained at ~1 MB/s. Stop() gave up after a fixed 30 s,
// reported the recording failed, and the writer published a complete file
// 12 s later. A writer that keeps advancing is never abandoned.
TEST(MuxInvariantTest, SlowButAdvancingWriterFinalizeIsNeverStalled) {
    ce::mux::WriterFinalizeProgressWatch watch;
    watch.Begin(0, 1000);
    uint64_t progress = 0;
    uint64_t worstIdleMs = 0;
    // 120 s of finalize with one completed write every 2.2 s (the worst single
    // stall in that session) - far past any fixed budget.
    for (uint64_t nowMs = 1000; nowMs <= 121000; nowMs += 250) {
        if ((nowMs - 1000) % 2250 == 0) {
            ++progress;
        }
        const uint64_t idleMs = watch.Observe(progress, nowMs);
        worstIdleMs = std::max(worstIdleMs, idleMs);
        ASSERT_FALSE(ce::mux::IsWriterFinalizeStalled(idleMs)) << "nowMs=" << nowMs;
    }
    EXPECT_LE(worstIdleMs, 2250u);
}

TEST(MuxInvariantTest, WriterFinalizeStallsOnlyAfterNoProgressForTheStallTimeout) {
    constexpr uint64_t kStall = ce::mux::kWriterFinalizeStallTimeoutMs;
    ce::mux::WriterFinalizeProgressWatch watch;
    watch.Begin(7, 10000);
    EXPECT_EQ(watch.Observe(7, 10000), 0u);
    EXPECT_FALSE(ce::mux::IsWriterFinalizeStalled(watch.Observe(7, 10000 + kStall - 1)));
    // Progress just before the deadline restarts the idle clock.
    const uint64_t resumedMs = 10000 + kStall - 1;
    EXPECT_EQ(watch.Observe(8, resumedMs), 0u);
    EXPECT_FALSE(ce::mux::IsWriterFinalizeStalled(watch.Observe(8, resumedMs + kStall - 1)));
    EXPECT_TRUE(ce::mux::IsWriterFinalizeStalled(watch.Observe(8, resumedMs + kStall)));
}

// A single blocked output operation is cancelled at its I/O deadline; the
// writer then fails it and moves on. Stop() must not abandon the writer before
// that cancellation had a chance to unblock it. The longest permitted operation
// is the local sink's flush, which a slow network drive may take minutes over -
// a writer inside one is not stalled.
TEST(MuxInvariantTest, WriterFinalizeStallTimeoutOutlastsTheOutputIoDeadline) {
    EXPECT_GT(ce::mux::kWriterFinalizeStallTimeoutMs, ce::mux::kLocalOutputIoTimeoutMs);
    EXPECT_GT(ce::mux::kWriterFinalizeStallTimeoutMs, ce::mux::kLiveOutputIoTimeoutMs);
    EXPECT_GT(ce::mux::kWriterFinalizeStallTimeoutMs, ce::mux::kTargetFlushTimeoutMs);
}

// libopus marks its drained tail packet with its real-sample count and an end skip of frame - duration, so
// pts + duration already excludes that part; subtracting the whole skip again made the post-mux probe report a
// 13.5 ms shortfall on files that decode to the exact target.
TEST(MuxInvariantTest, ResidualTerminalDiscardCountsOnlyTheSkipBeyondTheShortTailPacket) {
    // Opus: 960-sample frame, 312-sample tail packet, encoder skip 648 plus 160 added by the recorder.
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(808, 312, 960), 160u);
    // Tail packet that needs no additional trim.
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(648, 312, 960), 0u);
    // A full-length final packet (AAC, or the Opus packet before a dropped tail) carries its whole skip.
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(320, 1024, 1024), 320u);
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(488, 960, 960), 488u);
    // Unknown durations fall back to the signalled skip.
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(808, 0, 960), 808u);
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(808, 312, 0), 808u);
    // A skip smaller than the shortfall the duration already implies cannot go negative.
    EXPECT_EQ(ComputeResidualTerminalDiscardSamples(100, 312, 960), 0u);
}

TEST(MuxInvariantsTest, WrittenPacketDiagnosticsUseOnlyResidualDiscardOnShortEncoderTails) {
    const auto source = ce::test_source::ReadFile(ce::test_source::FindSource("mediaengine", "video_encoder_finalize.cpp"));
    const auto begin = source.find("void VideoEncoder::RecordWrittenPacketTimeline(");
    const auto end = source.find("void VideoEncoder::LogPacketTimelineSummary", begin);
    ASSERT_NE(begin, std::string::npos);
    const auto body = source.substr(begin, end - begin);
    EXPECT_NE(body.find("ComputeResidualTerminalDiscardSamples"), std::string::npos);
    EXPECT_EQ(body.find("ComputeAudioPaddingDurationUs(terminalDiscardSamples"), std::string::npos);
    ce::mux::PacketTimelineStats stats;
    const auto discard = ce::mux::ComputeResidualTerminalDiscardSamples(825, 135, 960);
    ce::mux::ObservePacketTimeline(stats, 1000000, 2813,
                                  ce::mux::ComputeAudioPaddingDurationUs(discard, 48000));
    EXPECT_EQ(stats.lastDecodedEndUs, 1002813);
}

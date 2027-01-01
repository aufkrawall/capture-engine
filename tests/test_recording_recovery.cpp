#include <gtest/gtest.h>

#include "hang_limit.h"
#include "mediaengine/mux/crash_safe_muxing.h"
#include "mediaengine/mux/matroska_timing.h"
#include "mediaengine/engine/mediaengine.h"
#include "mediaengine/mux/recording_recovery.h"
#include "mediaengine/mux/repair_progress.h"
#include "mediaengine/mux/resilient_output_sink.h"
#include "tests/recording_fixture.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
}

// The recording recovery repairs what a crash leaves: a staging file with header and closed clusters (or fragments),
// no index, and tracks that end at different times (libcengine 11, part 3). The fixtures are written the way a crash
// leaves them: packets muxed with the crash-safe options, then the file closed without a trailer, so FFmpeg's open
// cluster or fragment is lost exactly as it is when the process dies.
namespace {
using ce::media::RecoveryOutcome;
using ce::media::RecoveryReport;
using namespace ce::test::recording;

bool SpoolExists(const std::filesystem::path& staging, const std::filesystem::path& spoolDirectory) {
    return std::filesystem::exists(ce::mux::SpoolPathForStaging(staging, spoolDirectory));
}

class RecordingRecoveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        directory_ = std::filesystem::temp_directory_path() /
                     (L"recording_recovery_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                      std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(directory_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }
    std::filesystem::path Staging(const wchar_t* extension) const {
        return directory_ / (std::wstring(L"capture_stage_1700000000000_p1_s1.") + extension);
    }
    std::filesystem::path directory_;
};

void ExpectEveryTrackEndsAt(const std::vector<TrackEnd>& ends, int64_t endUs) {
    const int64_t endSamples = av_rescale(endUs, kSampleRate, 1000000);
    for (size_t i = 0; i < ends.size(); ++i) {
        SCOPED_TRACE("stream " + std::to_string(i) + " " + ends[i].last + " endSamples=" +
                     std::to_string(ends[i].endSamples) + " expected=" + std::to_string(endSamples));
        if (ends[i].video) {
            EXPECT_EQ(ends[i].endUs, endUs);
        } else {
            // To the sample: the common end converted to samples rounds within one sample.
            EXPECT_LE(std::llabs(ends[i].endSamples - endSamples), 1);
        }
    }
}

TEST_F(RecordingRecoveryTest, AnInterruptedMkvIsRepairedWithAnIndexAndEqualTrackEnds) {
    const std::filesystem::path staging = Staging(L"mkv");
    std::string skip;
    // Tracks of different lengths: what a crash leaves after FFmpeg's interleaving and the lost open cluster.
    if (!WriteCrashedRecording(staging, "matroska", ce::config::Mp4Mode::kHybrid,
                               {{"libsvtav1", 3.0}, {"aac", 3.4}, {"flac", 2.7}, {"pcm_s16le", 3.2}}, &skip)) {
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(report.detail, "") << "a recording that was cut off is not a damaged one";
    EXPECT_FALSE(std::filesystem::exists(staging)) << "the repaired staging file is removed";
    ASSERT_TRUE(std::filesystem::exists(report.output));
    EXPECT_EQ(report.output.filename().wstring().rfind(L"capture_recovered_", 0), 0u);
    EXPECT_EQ(report.streams, 4u);
    // The fixture keeps more than a second of every track and its tracks end apart: the cut really trimmed.
    EXPECT_GT(report.endUs, 1000000);
    EXPECT_GT(report.longestTailUs, 0);
    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(report.output, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 4u);
    ExpectEveryTrackEndsAt(ends, report.endUs);
    EXPECT_GT(durationUs, 0) << "the repaired file states its duration";
    EXPECT_TRUE(seekable) << "the repaired file has an index";
}

TEST_F(RecordingRecoveryTest, AnInterruptedAudioOnlyMkaEndsEveryTrackTogether) {
    const std::filesystem::path staging = Staging(L"mka");
    std::string skip;
    if (!WriteCrashedRecording(staging, "matroska", ce::config::Mp4Mode::kHybrid, {{"libopus", 2.6}, {"pcm_s16le", 2.9}, {"aac", 2.2}},
                               &skip)) {
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(report.detail, "") << "a recording that was cut off is not a damaged one";
    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(report.output, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 3u);
    ExpectEveryTrackEndsAt(ends, report.endUs);
}

TEST_F(RecordingRecoveryTest, AnInterruptedFragmentedMp4BecomesARegularMp4WithEqualTrackEnds) {
    const std::filesystem::path staging = Staging(L"mp4");
    std::string skip;
    if (!WriteCrashedRecording(staging, "mp4", ce::config::Mp4Mode::kFragmented, {{"libsvtav1", 3.0}, {"aac", 3.3}}, &skip)) {
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(report.detail, "") << "a recording that was cut off is not a damaged one";
    EXPECT_EQ(report.output.extension(), L".mp4");
    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(report.output, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 2u);
    EXPECT_EQ(ends[0].endUs, report.endUs);
    EXPECT_GT(durationUs, 0);
}

TEST_F(RecordingRecoveryTest, AnEmptyStagingFileIsRemoved) {
    const std::filesystem::path staging = Staging(L"mkv");
    std::ofstream(staging).close();
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    EXPECT_EQ(report.outcome, RecoveryOutcome::kDiscardedEmpty);
    EXPECT_FALSE(std::filesystem::exists(staging));
}

TEST_F(RecordingRecoveryTest, UnreadableBytesAreKeptUnderAnIncompleteName) {
    const std::filesystem::path staging = Staging(L"mkv");
    {
        std::ofstream out(staging, std::ios::binary);
        const std::string garbage(4096, 'x');
        out.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kKeptIncomplete);
    EXPECT_FALSE(std::filesystem::exists(staging));
    ASSERT_TRUE(std::filesystem::exists(report.output));
    EXPECT_EQ(report.output.filename().wstring().rfind(L"capture_incomplete_", 0), 0u);
    EXPECT_EQ(std::filesystem::file_size(report.output), 4096u) << "no user data is deleted";
}

// The client's process repairs without a media pipeline, so no process-wide log sink is set there: 23 minutes of a
// repair (session itsab2, 2027-01-01) left no line behind.
TEST_F(RecordingRecoveryTest, TheRepairsLinesGoToItsCaller) {
    const std::filesystem::path staging = Staging(L"mkv");
    std::ofstream(staging, std::ios::binary) << std::string(64 * 1024, 'x');
    std::vector<std::string> lines;
    wchar_t output[MAX_PATH] = {};
    int64_t endUs = 0;
    MediaEngine_RecoverRecording(
        staging.c_str(), output, MAX_PATH, &endUs, nullptr,
        [](void* context, const char* line) { static_cast<std::vector<std::string>*>(context)->push_back(line); },
        &lines, nullptr, nullptr);
    EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return line.rfind("[RecordingRecovery] staging=", 0) == 0 && line.find("outcome=") != std::string::npos;
    }));
}

TEST(RepairProgressTest, ALongRepairReportsAtIntervalsAndAShortOneDoesNot) {
    using ce::media::RepairProgress;
    RepairProgress progress(145ull << 30, 1000);
    EXPECT_FALSE(progress.Due(1000));
    EXPECT_FALSE(progress.Due(1000 + RepairProgress::kIntervalMs - 1));
    EXPECT_TRUE(progress.Due(1000 + RepairProgress::kIntervalMs));
    EXPECT_FALSE(progress.Due(1001 + RepairProgress::kIntervalMs)) << "once per interval";
    EXPECT_TRUE(progress.Due(1000 + 2 * RepairProgress::kIntervalMs));
    EXPECT_EQ(progress.Percent(0), 0u);
    EXPECT_EQ(progress.Percent((145ull << 30) / 2), 50u);
    EXPECT_EQ(progress.Percent(200ull << 30), 100u);
    EXPECT_EQ(progress.ElapsedMs(61000), 60000u);
}

TEST_F(RecordingRecoveryTest, AFileStillHeldByItsWriterIsLeftAlone) {
    const std::filesystem::path staging = Staging(L"mkv");
    std::ofstream(staging, std::ios::binary) << "data";
    // The writer's reservation: read access, sharing read and write, as ReservedCaptureOutput holds it.
    HANDLE reservation = CreateFileW(staging.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(reservation, INVALID_HANDLE_VALUE);
    int announced = 0;
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(
        staging, nullptr, {}, {}, [&] { ++announced; });
    CloseHandle(reservation);
    EXPECT_EQ(report.outcome, RecoveryOutcome::kWriterAlive);
    EXPECT_TRUE(std::filesystem::exists(staging));
    EXPECT_EQ(announced, 0) << "no repair starts, so nothing announces one";
}

TEST_F(RecordingRecoveryTest, AMissingFileIsReportedMissing) {
    int announced = 0;
    EXPECT_EQ(ce::media::RecoverInterruptedRecording(Staging(L"mkv"), nullptr, {}, {}, [&] { ++announced; })
                  .outcome,
              RecoveryOutcome::kMissing);
    EXPECT_EQ(announced, 0);
}

// The commencement signal fires once, when the repair actually starts: the writer is gone and the content to repair
// is established. A pass that merely looks for files announces nothing.
TEST_F(RecordingRecoveryTest, ARepairSignalsItsCommencementOnce) {
    const std::filesystem::path staging = Staging(L"mkv");
    std::string skip;
    if (!WriteCrashedRecording(staging, "matroska", ce::config::Mp4Mode::kHybrid, {{"pcm_s16le", 2.5}}, &skip)) {
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    int announced = 0;
    const RecoveryReport report =
        ce::media::RecoverInterruptedRecording(staging, nullptr, {}, {}, [&] { ++announced; });
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(announced, 1);
}

TEST_F(RecordingRecoveryTest, ACanceledRunLeavesTheStagingFileUntouched) {
    const std::filesystem::path staging = Staging(L"mka");
    std::string skip;
    if (!WriteCrashedRecording(staging, "matroska", ce::config::Mp4Mode::kHybrid, {{"pcm_s16le", 2.5}}, &skip)) {
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    const uintmax_t size = std::filesystem::file_size(staging);
    volatile long cancel = 1;
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, &cancel);
    EXPECT_EQ(report.outcome, RecoveryOutcome::kFailed);
    EXPECT_TRUE(std::filesystem::exists(staging));
    EXPECT_EQ(std::filesystem::file_size(staging), size);
    EXPECT_FALSE(ce::media::RecoveryIsTerminal(report.outcome)) << "a canceled file stays in the journal";
}

TEST_F(RecordingRecoveryTest, TheCrashSafeOptionsAreAcceptedByTheMuxers) {
    for (const char* muxer : {"matroska", "mp4", "mov"}) {
        SCOPED_TRACE(muxer);
        for (const ce::config::Mp4Mode mode : {ce::config::Mp4Mode::kHybrid, ce::config::Mp4Mode::kRegular,
                                               ce::config::Mp4Mode::kFragmented}) {
            SCOPED_TRACE(ce::config::Mp4ModeName(mode));
            AVFormatContext* format = nullptr;
            ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, muxer, "unused"), 0);
            EXPECT_TRUE(ce::media::ApplyCrashSafeMuxing(format, mode));
            avformat_free_context(format);
        }
    }
}

TEST_F(RecordingRecoveryTest, ResilientOutputSinkReplaysSpooledTailAndTrailerWhenTargetReturnsBeforeClose) {
    const std::filesystem::path staging = Staging(L"mkv");
    const std::filesystem::path spoolDir = directory_ / L"spool";
    std::ofstream(staging, std::ios::binary).close();

    AVFormatContext* format = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, "matroska", Utf8(staging).c_str()), 0);
    std::string skip;
    std::vector<EncodedTrack> tracks(2);
    if (!EncodeTrack(format, {"libsvtav1", 2.0}, &tracks[0], &skip) ||
        !EncodeTrack(format, {"pcm_s16le", 2.0}, &tracks[1], &skip)) {
        avformat_free_context(format);
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    ce::media::RequireMicrosecondMatroskaTimestampPrecision(format);
    ce::media::ApplyCrashSafeMuxing(format);

    ce::mux::ResilientOutputSink sink;
    ce::mux::ResilientOutputSink::Options options;
    options.spoolDirectory = spoolDir;
    options.reconnectProbeIntervalMs = 0;
    ASSERT_EQ(sink.Open(staging, &format->pb, options), 0);
    ASSERT_GE(avformat_write_header(format, nullptr), 0);
    avio_flush(format->pb);

    const std::vector<AVPacket*> order = InterleaveForMuxer(tracks);

    HANDLE blocker = INVALID_HANDLE_VALUE;
    for (size_t i = 0; i < order.size(); ++i) {
        if (i == order.size() / 2) {
            avio_flush(format->pb);
            blocker = CreateFileW(staging.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
            ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
            ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
        }
        ASSERT_GE(av_interleaved_write_frame(format, order[i]), 0);
    }
    avio_flush(format->pb);
    EXPECT_TRUE(sink.WaitUntilTargetIdle(ce::test_support::kHangLimitMs));
    EXPECT_TRUE(sink.IsSpooling());
    EXPECT_GT(sink.SpooledPayloadBytes(), 0u);
    ASSERT_GE(av_write_trailer(format), 0);

    // Target share comes back online right before Close(): the spool (including trailer seek-backs) is replayed.
    if (blocker != INVALID_HANDLE_VALUE) {
        UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
        CloseHandle(blocker);
    }
    EXPECT_EQ(sink.Close(&format->pb), 0);
    avformat_free_context(format);

    EXPECT_TRUE(sink.UsedSpool());
    EXPECT_FALSE(sink.HasPendingSpool());
    EXPECT_FALSE(SpoolExists(staging, spoolDir));

    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(staging, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 2u);
    EXPECT_EQ(ends[0].endUs, 2000000);
    EXPECT_EQ(ends[1].endSamples, 93 * 1024);
    EXPECT_GT(durationUs, 0);
    EXPECT_TRUE(seekable);
}

TEST_F(RecordingRecoveryTest, UnreachableTargetAtCloseKeepsFinalizedSpoolAndRecoveryCompletesFileLater) {
    const std::filesystem::path staging = Staging(L"mkv");
    const std::filesystem::path spoolDir = directory_ / L"spool";
    std::ofstream(staging, std::ios::binary).close();

    AVFormatContext* format = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, "matroska", Utf8(staging).c_str()), 0);
    std::string skip;
    std::vector<EncodedTrack> tracks(2);
    if (!EncodeTrack(format, {"libsvtav1", 2.0}, &tracks[0], &skip) ||
        !EncodeTrack(format, {"pcm_s16le", 2.0}, &tracks[1], &skip)) {
        avformat_free_context(format);
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    ce::media::RequireMicrosecondMatroskaTimestampPrecision(format);
    ce::media::ApplyCrashSafeMuxing(format);

    ce::mux::ResilientOutputSink sink;
    ce::mux::ResilientOutputSink::Options options;
    options.spoolDirectory = spoolDir;
    options.reconnectProbeIntervalMs = 0;
    ASSERT_EQ(sink.Open(staging, &format->pb, options), 0);
    ASSERT_GE(avformat_write_header(format, nullptr), 0);
    avio_flush(format->pb);

    const std::vector<AVPacket*> order = InterleaveForMuxer(tracks);

    HANDLE blocker = INVALID_HANDLE_VALUE;
    for (size_t i = 0; i < order.size(); ++i) {
        if (i == order.size() / 3) {
            avio_flush(format->pb);
            blocker = CreateFileW(staging.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
            ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
            ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
        }
        ASSERT_GE(av_interleaved_write_frame(format, order[i]), 0);
    }
    ASSERT_GE(av_write_trailer(format), 0);

    // Keep target unreachable during Close(): the finalized .spool stays on local disk for recovery.
    EXPECT_EQ(sink.Close(&format->pb), 0);
    avformat_free_context(format);
    EXPECT_TRUE(sink.HasPendingSpool());
    EXPECT_TRUE(SpoolExists(staging, spoolDir));

    if (blocker != INVALID_HANDLE_VALUE) {
        UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
        CloseHandle(blocker);
    }

    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, spoolDir);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(report.detail, "") << "a recording that was cut off is not a damaged one";
    EXPECT_FALSE(std::filesystem::exists(staging));
    EXPECT_FALSE(SpoolExists(staging, spoolDir));
    ASSERT_TRUE(std::filesystem::exists(report.output));

    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(report.output, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 2u);
    ExpectEveryTrackEndsAt(ends, report.endUs);
    EXPECT_GT(report.endUs, 1900000);
    EXPECT_GT(durationUs, 0);
    EXPECT_TRUE(seekable);
}

TEST_F(RecordingRecoveryTest, OfflineParentDirectoryReportsRetryableFailureInsteadOfMissing) {
    const std::filesystem::path offlineStaging = directory_ / L"offline_share" / L"capture_stage_1.mkv";
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(offlineStaging);
    EXPECT_EQ(report.outcome, RecoveryOutcome::kFailed);
    EXPECT_FALSE(ce::media::RecoveryIsTerminal(report.outcome))
        << "an offline network share must stay in the journal until the share reconnects";
}

TEST_F(RecordingRecoveryTest, LiveSpoolBudgetExhaustionSignalsStopWhileAllowingTrailerIntoFinalizeReserve) {
    const std::filesystem::path staging = Staging(L"mkv");
    const std::filesystem::path spoolDir = directory_ / L"spool";
    std::ofstream(staging, std::ios::binary).close();

    AVFormatContext* format = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, "matroska", Utf8(staging).c_str()), 0);
    std::string skip;
    std::vector<EncodedTrack> tracks(1);
    if (!EncodeTrack(format, {"pcm_s16le", 1.5}, &tracks[0], &skip)) {
        avformat_free_context(format);
        if (!skip.empty())
            GTEST_SKIP() << skip;
        FAIL() << "fixture";
    }
    ce::media::RequireMicrosecondMatroskaTimestampPrecision(format);
    ce::media::ApplyCrashSafeMuxing(format);

    ce::mux::ResilientOutputSink sink;
    ce::mux::ResilientOutputSink::Options options;
    options.spoolDirectory = spoolDir;
    options.maxLiveSpoolBytes = 4096;
    options.finalizeReserveBytes = 4 * 1024 * 1024;
    options.reconnectProbeIntervalMs = 0;
    ASSERT_EQ(sink.Open(staging, &format->pb, options), 0);
    ASSERT_GE(avformat_write_header(format, nullptr), 0);
    avio_flush(format->pb);

    HANDLE blocker = CreateFileW(staging.c_str(), GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
    ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));

    for (PacketPtr& packet : tracks[0].packets) {
        av_packet_rescale_ts(packet.get(), tracks[0].timeBase, tracks[0].stream->time_base);
        ASSERT_GE(av_interleaved_write_frame(format, packet.get()), 0);
    }
    avio_flush(format->pb);
    EXPECT_TRUE(sink.WaitUntilTargetIdle(ce::test_support::kHangLimitMs));
    EXPECT_TRUE(sink.SpoolExhausted());

    sink.EnterFinalizePhase();
    EXPECT_GE(av_write_trailer(format), 0);
    UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
    CloseHandle(blocker);
    EXPECT_EQ(sink.Close(&format->pb), 0);
    avformat_free_context(format);

    int64_t durationUs = 0;
    bool seekable = false;
    const std::vector<TrackEnd> ends = TrackEnds(staging, &durationUs, &seekable);
    ASSERT_EQ(ends.size(), 1u);
    EXPECT_GT(durationUs, 0);
    EXPECT_TRUE(seekable);
}

}  // namespace

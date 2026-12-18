// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The probe_media body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 1) over synthetic media.
//
// Every fixture here is generated into the test's own temporary folder and none is checked in: the muxers this project
// already ships write the file, and no frame is ever encoded, because the body reads the container's header and no
// media data. A packet therefore only carries a timestamp, a duration and some bytes, which keeps each expectation
// exact and keeps these rows free of an encoder, a GPU and a decoder.
//
// What each row pins, and the revert it catches:
//   - AnswersTheDurationTheSizeTheStreamsAndTheContainer: a Matroska file with a picture and a sound. Reporting
//     microseconds, seconds or 0 instead of milliseconds fails here, as does reading the fields in another order,
//     dropping the two stream flags, answering the container by its file extension instead of by the demuxer, and
//     answering the caller's spelling of the path instead of the canonical one.
//   - AnswersAVideoOnlyFile: an MP4 file with one picture. Catches setting the audio flag from "the file has streams"
//     and catches a width/height read from a stream that is not the video one.
//   - AnswersAnAudioOnlyFile: a Matroska audio file. Catches a body that answers width and height from stream 0 even
//     when stream 0 is audio.
//   - ListsOneRecordPerAudioTrackInTheFilesOrder: three tracks, three records "ordinal|codec|channels|rate|language"
//     in the file's own order. Catches a list built from the container's stream indices rather than from the audio
//     ordinals media_segment takes.
//   - TruncatesTheTrackListAtTheBound: ten tracks answer eight records and a count of eight. Catches a refusal where the
//     contract says truncation, and catches a count that disagrees with the records beside it.
//   - AgentAudioTrackRecordTest.WritesWhatItsOwnReaderReadsBack: the record rule both ends share, over a layout a file
//     never named, a rate it never named and language tags with the alphabet's own separators. Catches a reader with bounds
//     of its own, which would refuse a record the probe really answers.
//   - AnswersZeroDurationWhenTheContainerCarriesNone: a Matroska file written without a trailer, the shape the
//     crash-safe muxer leaves behind. Catches estimating a duration from the bit rate and catches treating a missing
//     duration as a refusal.
//   - NamesTheContainerThatWasReadAndNotTheExtension: Matroska bytes in a file named .mp4. Catches a container name
//     taken from the path's extension.
//   - RefusesAFileThatIsNotMedia, RefusesATruncatedHeader: the same failed open, split by the file's own first bytes.
//     Catches answering "damaged" for a text file and "not media" for a cut-off capture.
//   - RefusesAMissingFile, RefusesAFolder, RefusesAPathOutsideTheRoots: the admission this op shares with the file
//     operations. Catches a second path rule and catches an op that probes a folder.
//   - RefusesAFileTooLargeToBeACapture: the bound, named in the sentence. Catches a body that opens the file first.
//   - RefusesARequestWithoutAPath: the shape check.
//   - WritesNoPathInAnyLine, FoldsRepeatedRefusalsWithTheInjectedClock: the log contract - one gated line per refusal
//     reason, one line per probe, and never a path in either.
//   - PutsTheDemuxerLogLevelBack: FFmpeg's own diagnostics may name a file, so the level borrowed for a probe must be
//     restored even when the probe fails.
#include "frontend/agent/agent_probe_media.h"
#include "mediaengine/mux/track_title.h"

#include <gtest/gtest.h>

#include <windows.h>
#include <winioctl.h>

// The FFmpeg headers this build ships carry no extern "C" guard of their own, so the fixtures wrap them the way the
// mediaengine units do.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
}

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentProbeMedia;
using ce::frontend::agent::AgentProbeMediaOptions;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::EncodeAgentFrame;
using ce::frontend::agent::kMaxAudioTracks;
using ce::frontend::agent::kMaxProbeBytes;
using ce::frontend::agent::ResolvePickedFolder;
using ce::frontend::agent::WideToUtf8;

AgentFrame Request(std::vector<std::string> strings) {
    AgentFrame frame;
    frame.request_id = 21;
    frame.op = AgentOp::ProbeMedia;
    frame.status = AgentStatus::Ok;
    frame.strings = std::move(strings);
    return frame;
}

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    WideToUtf8(path.wstring(), text);
    return text;
}

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

// The reply must be a frame the agent can actually send: this is what catches a body whose container name or path came
// out empty, since the row's reply requires a string of at least one byte.
void ExpectOk(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    std::string bytes;
    ce::frontend::agent::AgentCodecError error = ce::frontend::agent::AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, ce::frontend::agent::AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

void ExpectRefused(const AgentFrame& reply, std::string_view sentence_part = {}) {
    EXPECT_EQ(reply.status, AgentStatus::Refused);
    ASSERT_EQ(reply.strings.size(), 1u);
    ASSERT_TRUE(reply.fields.empty());
    EXPECT_FALSE(reply.strings[0].empty());
    if (!sentence_part.empty())
        EXPECT_NE(reply.strings[0].find(sentence_part), std::string::npos) << reply.strings[0];
    std::string bytes;
    ce::frontend::agent::AgentCodecError error = ce::frontend::agent::AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, ce::frontend::agent::AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

// One synthetic track. Only what a demuxer reads the row's fields from is filled in, plus the extradata the muxer
// needs to write the track at all.
struct TrackSpec {
    AVMediaType type = AVMEDIA_TYPE_VIDEO;
    AVCodecID codec = AV_CODEC_ID_H264;
    int width = 0;
    int height = 0;
    int sample_rate = 0;
    int channels = 2;
    int64_t duration_ms = 0;
    const uint8_t* extradata = nullptr;
    int extradata_size = 0;
    std::string title;
};

// An AVC decoder configuration record holding one SPS and one PPS: what the MP4 muxer writes as its `avcC` box. It is
// never decoded by anything here.
constexpr uint8_t kAvcConfig[] = {0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64,
                                  0x00, 0x1f, 0x01, 0x00, 0x04, 0x68, 0xee, 0x3c, 0x80};
// The AudioSpecificConfigs of the two rates the fixtures write: AAC-LC stereo, at 48 kHz and at 44.1 kHz. A demuxer reads
// a track's rate out of this record as often as out of the container's own field, so the two have to agree or the
// fixture is the thing the row measures.
constexpr uint8_t kAacConfig48k[] = {0x11, 0x90};
constexpr uint8_t kAacConfig44k[] = {0x12, 0x10};

TrackSpec Video(int width, int height, int64_t duration_ms) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_VIDEO;
    spec.codec = AV_CODEC_ID_H264;
    spec.width = width;
    spec.height = height;
    spec.duration_ms = duration_ms;
    spec.extradata = kAvcConfig;
    spec.extradata_size = sizeof(kAvcConfig);
    return spec;
}

TrackSpec Audio(int sample_rate, int64_t duration_ms) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_AUDIO;
    spec.codec = AV_CODEC_ID_AAC;
    spec.sample_rate = sample_rate;
    spec.duration_ms = duration_ms;
    if (sample_rate != 44100) {
        spec.extradata = kAacConfig48k;
        spec.extradata_size = sizeof(kAacConfig48k);
    } else {
        spec.extradata = kAacConfig44k;
        spec.extradata_size = sizeof(kAacConfig44k);
    }
    return spec;
}

// Two packets per track whose durations add up to the track's span, written in the stream's own time base: the muxer
// then writes a container duration of exactly that span, so an expectation in milliseconds does not depend on rounding.
bool WriteSyntheticMedia(const std::filesystem::path& path, const char* muxer, const std::vector<TrackSpec>& specs,
                         bool write_trailer, std::string& failure) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, muxer, path.string().c_str()) < 0 || format == nullptr) {
        failure = "avformat_alloc_output_context2";
        return false;
    }
    std::vector<AVStream*> streams;
    for (const TrackSpec& spec : specs) {
        AVStream* stream = avformat_new_stream(format, nullptr);
        if (stream == nullptr) {
            failure = "avformat_new_stream";
            avformat_free_context(format);
            return false;
        }
        stream->codecpar->codec_type = spec.type;
        stream->codecpar->codec_id = spec.codec;
        ce::mux::SetTrackTitle(format, stream, spec.title);
        if (spec.extradata_size > 0) {
            const size_t padding = static_cast<size_t>(spec.extradata_size) + AV_INPUT_BUFFER_PADDING_SIZE;
            stream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(padding));
            if (stream->codecpar->extradata == nullptr) {
                failure = "extradata";
                avformat_free_context(format);
                return false;
            }
            std::memcpy(stream->codecpar->extradata, spec.extradata, static_cast<size_t>(spec.extradata_size));
            stream->codecpar->extradata_size = spec.extradata_size;
        }
        if (spec.type == AVMEDIA_TYPE_VIDEO) {
            stream->codecpar->width = spec.width;
            stream->codecpar->height = spec.height;
            stream->codecpar->format = AV_PIX_FMT_YUV420P;
            // Milliseconds, so the span below is the duration the container will carry.
            stream->time_base = AVRational{1, 1000};
        } else {
            stream->codecpar->sample_rate = spec.sample_rate;
            stream->codecpar->frame_size = 1024;
            stream->codecpar->format = AV_SAMPLE_FMT_FLTP;
            av_channel_layout_default(&stream->codecpar->ch_layout, spec.channels);
            stream->time_base = AVRational{1, spec.sample_rate};
        }
        streams.push_back(stream);
    }
    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 || format->pb == nullptr) {
        failure = "avio_open";
        avformat_free_context(format);
        return false;
    }
    if (avformat_write_header(format, nullptr) < 0) {
        failure = "avformat_write_header";
        avio_closep(&format->pb);
        avformat_free_context(format);
        return false;
    }
    for (size_t index = 0; index < streams.size(); ++index) {
        AVStream* stream = streams[index];
        const int64_t span = av_rescale(specs[index].duration_ms, stream->time_base.den, 1000);
        const int64_t half = span / 2;
        for (int part = 0; part < 2; ++part) {
            AVPacket* packet = av_packet_alloc();
            if (packet == nullptr || av_new_packet(packet, 64) < 0) {
                failure = "av_new_packet";
                av_packet_free(&packet);
                avio_closep(&format->pb);
                avformat_free_context(format);
                return false;
            }
            std::memset(packet->data, 0x5a, 64);
            packet->stream_index = stream->index;
            packet->pts = part == 0 ? 0 : half;
            packet->dts = packet->pts;
            packet->duration = part == 0 ? half : span - half;
            packet->flags = part == 0 ? AV_PKT_FLAG_KEY : 0;
            const int written = av_interleaved_write_frame(format, packet);
            av_packet_free(&packet);
            if (written < 0) {
                failure = "av_interleaved_write_frame";
                avio_closep(&format->pb);
                avformat_free_context(format);
                return false;
            }
        }
    }
    if (write_trailer) {
        if (av_write_trailer(format) < 0) {
            failure = "av_write_trailer";
            avio_closep(&format->pb);
            avformat_free_context(format);
            return false;
        }
    }
    avio_closep(&format->pb);
    avformat_free_context(format);
    return true;
}

// A file whose recorded length the file system extends without storing the bytes: the only way to hand the size bound a
// file it has to refuse without writing one. False when the volume cannot record the length.
bool MakeExtendedFile(const std::filesystem::path& path, uint64_t size_bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    // Mark the file sparse before setting its logical length so NTFS records 128 GiB without allocating 128 GiB of
    // clusters (otherwise SetEndOfFile fails with ERROR_DISK_FULL on any volume with less free space).
    DWORD bytes_returned = 0;
    (void)DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes_returned, nullptr);
    LARGE_INTEGER end = {};
    end.QuadPart = static_cast<LONGLONG>(size_bytes);
    bool ok = SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) != FALSE && SetEndOfFile(handle) != FALSE;
    LARGE_INTEGER recorded = {};
    ok = ok && GetFileSizeEx(handle, &recorded) != FALSE && recorded.QuadPart == end.QuadPart;
    CloseHandle(handle);
    return ok;
}

// The tree: "<base>/out" is the only root and "<base>/outside" is a real folder outside it. Expectations are built from
// the root's canonical spelling, because %TEMP% may itself be reached through a short name or a link.
class AgentProbeMediaTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("agent_probe_media." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        out_ = base_ / "out";
        outside_ = base_ / "outside";
        for (const std::filesystem::path& folder : {out_, outside_, out_ / "sub"})
            ASSERT_TRUE(std::filesystem::create_directories(folder));
        ASSERT_TRUE(WriteBytes(outside_ / "secret.mp4", "not media either"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        ASSERT_TRUE(roots_.Add(out_.wstring(), refusal)) << AgentPathRefusalName(refusal);
        const auto base_answer = ResolvePickedFolder(base_.wstring());
        ASSERT_TRUE(base_answer.ok()) << AgentPathRefusalName(base_answer.refusal);
        canonical_out_ = base_answer.canonical + L"\\out";
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    // The canonical spelling of a path under the root, which is what every reply carries.
    std::string ExpectedWire(const std::wstring& relative) const {
        std::wstring text = canonical_out_;
        if (!relative.empty())
            text += L"\\" + relative;
        std::string wire;
        WideToUtf8(text, wire);
        return wire;
    }

    // Writes one fixture and fails the row when the muxer cannot produce it, naming the step.
    void Write(const std::filesystem::path& path, const char* muxer, const std::vector<TrackSpec>& tracks,
               bool write_trailer = true) {
        std::string failure;
        ASSERT_TRUE(WriteSyntheticMedia(path, muxer, tracks, write_trailer, failure)) << failure;
    }

    std::unique_ptr<AgentProbeMedia> MakeOps() {
        AgentProbeMediaOptions options;
        options.roots = roots_;
        options.log = [this](int32_t, const std::string& line) { log_lines.push_back(line); };
        options.now_ms = [this] { return clock_ms; };
        return std::make_unique<AgentProbeMedia>(std::move(options));
    }

    std::filesystem::path base_;
    std::filesystem::path out_;
    std::filesystem::path outside_;
    std::wstring canonical_out_;
    AgentRoots roots_;
    std::vector<std::string> log_lines;
    int64_t clock_ms = 0;
};

TEST_F(AgentProbeMediaTest, AnswersTheDurationTheSizeTheStreamsAndTheContainer) {
    const std::filesystem::path file = out_ / "capture.mkv";
    Write(file, "matroska", {Video(1280, 720, 1500), Audio(48000, 1500)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 6u);
    ASSERT_EQ(reply.strings.size(), 3u) << "the two facts and one record per audio track";
    // Milliseconds, not microseconds and not seconds. The container's own span is exact; the tolerance is there because
    // a muxer is free to round a sample duration to its own time scale.
    EXPECT_NEAR(static_cast<double>(reply.fields[0]), 1500.0, 5.0) << reply.fields[0];
    EXPECT_EQ(reply.fields[1], 1280);
    EXPECT_EQ(reply.fields[2], 720);
    EXPECT_EQ(reply.fields[3], 1);
    EXPECT_EQ(reply.fields[4], 1);
    EXPECT_EQ(reply.fields[5], 1) << "one audio track, and the reply lists it";
    // The canonical path, not the spelling the request carried.
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"capture.mkv"));
    EXPECT_EQ(reply.strings[1], "mkv");
    // The record the page's switcher is built from: the ordinal media_segment takes, the codec, the channel count, the
    // rate and the language tag the file names (none here, which is "und" rather than an empty part).
    EXPECT_EQ(reply.strings[2], "0|aac|2|48000|und|");
}

TEST_F(AgentProbeMediaTest, AnswersAVideoOnlyFile) {
    const std::filesystem::path file = out_ / "video.mp4";
    Write(file, "mp4", {Video(640, 360, 2000)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 6u);
    EXPECT_NEAR(static_cast<double>(reply.fields[0]), 2000.0, 5.0) << reply.fields[0];
    EXPECT_EQ(reply.fields[1], 640);
    EXPECT_EQ(reply.fields[2], 360);
    EXPECT_EQ(reply.fields[3], 1);
    EXPECT_EQ(reply.fields[4], 0);
    EXPECT_EQ(reply.fields[5], 0) << "no audio stream, so no track is listed";
    ASSERT_EQ(reply.strings.size(), 2u);
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"video.mp4"));
    // The mov demuxer claims "mp4" among its extensions.
    EXPECT_EQ(reply.strings[1], "mp4");
}

TEST_F(AgentProbeMediaTest, AnswersAnAudioOnlyFile) {
    const std::filesystem::path file = out_ / "sound.mka";
    Write(file, "matroska", {Audio(48000, 1000)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 6u);
    EXPECT_NEAR(static_cast<double>(reply.fields[0]), 1000.0, 5.0) << reply.fields[0];
    // No video stream, so no size - and not the audio stream's own numbers.
    EXPECT_EQ(reply.fields[1], 0);
    EXPECT_EQ(reply.fields[2], 0);
    EXPECT_EQ(reply.fields[3], 0);
    EXPECT_EQ(reply.fields[4], 1);
    EXPECT_EQ(reply.fields[5], 1);
    ASSERT_EQ(reply.strings.size(), 3u);
    EXPECT_EQ(reply.strings[1], "mka");
    EXPECT_EQ(reply.strings[2], "0|aac|2|48000|und|");
}

// A file with more than one audio track: one record per track, in the file's own order, and each one's ordinal is the
// number media_segment's field 4 takes. A page that listed these in another order would ask for the wrong sound.
TEST_F(AgentProbeMediaTest, ListsOneRecordPerAudioTrackInTheFilesOrder) {
    TrackSpec mono = Audio(44100, 1500);
    mono.channels = 1;
    const std::filesystem::path file = out_ / "multi.mkv";
    Write(file, "matroska", {Video(640, 360, 1500), Audio(48000, 1500), mono, Audio(48000, 1500)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 6u);
    EXPECT_EQ(reply.fields[5], 3);
    ASSERT_EQ(reply.strings.size(), 5u);
    EXPECT_EQ(reply.strings[2], "0|aac|2|48000|und|");
    EXPECT_EQ(reply.strings[3], "1|aac|1|44100|und|");
    EXPECT_EQ(reply.strings[4], "2|aac|2|48000|und|");
}

// The titles a recording gives its tracks come back from every container, and what another program's writer leaves in an
// MP4 is not one of them.
TEST_F(AgentProbeMediaTest, ATrackIsCalledWhatTheRecordingCallsIt) {
    TrackSpec titled = Audio(48000, 1500);
    titled.title = "System audio";
    for (const char* muxer : {"matroska", "mp4"}) {
        const std::filesystem::path file = out_ / (std::string("titled.") + muxer);
        Write(file, muxer, {Video(640, 360, 1500), titled, Audio(48000, 1500)});
        const AgentFrame reply = MakeOps()->ProbeMedia(Request({Wire(file)}));
        ExpectOk(reply);
        ASSERT_EQ(reply.strings.size(), 4u) << muxer;
        EXPECT_TRUE(reply.strings[2].ends_with("|System audio")) << muxer << ": " << reply.strings[2];
        EXPECT_TRUE(reply.strings[3].ends_with("|")) << muxer << ": " << reply.strings[3];
    }
}

// One record rule for both ends, driven over the tracks a real file can hold: the probe writes through
// FormatAudioTrackRecord and the Library route reads through ReadAudioTrackRecord, so whatever one writes the other reads
// back with the same values. Revert: a reader with a rule of its own - a channel count starting at 1, a language without
// '_' or '.', a sample rate starting at 1 - refuses a record the probe really answers, and the page answers "unreadable"
// for a whole recording the segmenter could still play.
TEST(AgentAudioTrackRecordTest, WritesWhatItsOwnReaderReadsBack) {
    using ce::frontend::agent::AgentAudioTrack;
    using ce::frontend::agent::FormatAudioTrackRecord;
    using ce::frontend::agent::kMaxAudioTrackBytes;
    using ce::frontend::agent::ReadAudioTrackRecord;
    // A layout the file never named is 0 channels, a rate it never named is 0, and a language tag carries the record's own
    // separators - the three shapes that a second set of bounds on the reader used to refuse.
    const AgentAudioTrack unnamed_layout{0, "aac", 0, 48000, "und", ""};
    EXPECT_EQ(FormatAudioTrackRecord(unnamed_layout), "0|aac|0|48000|und|");
    const AgentAudioTrack tagged{1, "pcm_s16le", 2, 0, "eng_us", ""};
    EXPECT_EQ(FormatAudioTrackRecord(tagged), "1|pcm_s16le|2|0|eng_us|");
    const AgentAudioTrack dotted{7, "flac", 6, 192000, "zh-Hant.tw", "System audio + Micr\xC3\xB6phone | 2"};
    EXPECT_EQ(FormatAudioTrackRecord(dotted), "7|flac|6|192000|zh-Hant.tw|System audio + Micr\xC3\xB6phone | 2");
    for (const AgentAudioTrack& written : {unnamed_layout, tagged, dotted}) {
        const std::string record = FormatAudioTrackRecord(written);
        EXPECT_LE(record.size(), kMaxAudioTrackBytes) << record;
        AgentAudioTrack read;
        ASSERT_TRUE(ReadAudioTrackRecord(record, read)) << record;
        EXPECT_EQ(read.ordinal, written.ordinal) << record;
        EXPECT_EQ(read.codec, written.codec) << record;
        EXPECT_EQ(read.channels, written.channels) << record;
        EXPECT_EQ(read.sample_rate, written.sample_rate) << record;
        EXPECT_EQ(read.language, written.language) << record;
        EXPECT_EQ(read.title, written.title) << record;
    }
    // What a record cannot say is written as the record's own "not stated" rather than as a part the reader refuses: a
    // codec name that is no token, a language with a separator in it, and numbers past the bounds of what a capture holds.
    const AgentAudioTrack unspellable{0, "not a codec", 1000000, -1, "no|separator", "broken \xFF"};
    EXPECT_EQ(FormatAudioTrackRecord(unspellable), "0|other|0|0|und|");
    AgentAudioTrack read;
    ASSERT_TRUE(ReadAudioTrackRecord("0|other|0|0|und|", read));
    // A title is one line, and one that is too long ends on a whole character: 119 bytes fit, the two of an umlaut do not.
    EXPECT_EQ(FormatAudioTrackRecord({0, "aac", 2, 48000, "und", "a\tb\nc"}), "0|aac|2|48000|und|a b c");
    const std::string cut = FormatAudioTrackRecord({0, "aac", 2, 48000, "und", std::string(119, 'x') + "\xC3\xB6y"});
    EXPECT_EQ(cut, "0|aac|2|48000|und|" + std::string(119, 'x'));
    EXPECT_TRUE(ReadAudioTrackRecord(cut, read));
    EXPECT_FALSE(ReadAudioTrackRecord("0|aac|2|48000|und|" + std::string(121, 'x'), read));
    EXPECT_FALSE(ReadAudioTrackRecord("0|aac|2|48000|und|two\nlines", read)) << "never written like that";
    EXPECT_FALSE(ReadAudioTrackRecord("0|aac|2|48000|und|\xff\xfe", read)) << "no UTF-8";
    // And the reader is not a guess: a part outside the alphabet, a value past its bound and a record of another shape are
    // all refused, so the route still answers a frame this build did not write.
    for (const char* broken : {"0|aac|2|48000||", "0|aac|65|48000|und|", "0|aac|2|768001|und|", "8|aac|2|48000|und|",
                               "0|aac|2|48000|e n|g", "0|aac|2|48000|und", "0|aac", "0|a ac|2|48000|und|"})
        EXPECT_FALSE(ReadAudioTrackRecord(broken, read)) << broken;
}

// More tracks than the bound: a truncated list rather than a refusal, and its own count is what the page offers - so no
// page can hand back an ordinal the op would refuse.
TEST_F(AgentProbeMediaTest, TruncatesTheTrackListAtTheBound) {
    std::vector<TrackSpec> tracks;
    tracks.push_back(Video(320, 240, 800));
    for (size_t index = 0; index < kMaxAudioTracks + 2; ++index)
        tracks.push_back(Audio(48000, 800));
    const std::filesystem::path file = out_ / "many.mkv";
    Write(file, "matroska", tracks);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 6u);
    EXPECT_EQ(reply.fields[4], 1) << "the file really holds audio";
    EXPECT_EQ(reply.fields[5], static_cast<int64_t>(kMaxAudioTracks)) << "truncated, not refused";
    EXPECT_EQ(reply.strings.size(), 2u + kMaxAudioTracks);
    // The log line says the list was cut, so a reader is not left thinking the file holds exactly eight tracks.
    ASSERT_FALSE(log_lines.empty());
    EXPECT_NE(log_lines[0].find("tracks=8+"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesAMatroskaWhoseTrailerNeverLanded) {
    // Written without a trailer, which is what a process death mid-recording leaves behind. Measured rather than
    // assumed: libavformat cannot open this file at all - the trailer is what finishes the segment the header starts -
    // so it arrives as a damaged capture, not as a zero-length one. The zero-duration behaviour still exists for a
    // container that opens and reports no span; this fixture cannot express that state, and inventing a file that
    // pretends to would test the fixture rather than the demuxer.
    const std::filesystem::path file = out_ / "crashed.mkv";
    Write(file, "matroska", {Video(640, 360, 2000)}, false);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectRefused(reply, "damaged");
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_NE(reply.strings[0].find("could not be read"), std::string::npos) << reply.strings[0];
}

TEST_F(AgentProbeMediaTest, NamesTheContainerThatWasReadAndNotTheExtension) {
    // Matroska bytes under an .mp4 name: "mp4" is not one of the Matroska demuxer's extensions, so the answer is that
    // demuxer's first name rather than the name the file happens to carry.
    const std::filesystem::path file = out_ / "renamed.mp4";
    Write(file, "matroska", {Video(320, 240, 500)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ProbeMedia(Request({Wire(file)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 2u);
    EXPECT_EQ(reply.strings[1], "matroska");
    EXPECT_EQ(reply.fields[1], 320);
}

TEST_F(AgentProbeMediaTest, RefusesAFileThatIsNotMedia) {
    const std::filesystem::path file = out_ / "notes.dat";
    ASSERT_TRUE(WriteBytes(file, "This is a text file a person dropped into the folder."));
    const auto ops = MakeOps();
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})), "not a media file");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: not_media"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesATruncatedHeader) {
    // Eight bytes: the size word and `ftyp` of an ISO base-media file, and then nothing. The demuxer is selected by
    // that signature and cannot read a header behind it, which is a damaged recording rather than a foreign file.
    const std::filesystem::path file = out_ / "cut.mp4";
    ASSERT_TRUE(WriteBytes(file, std::string_view("\x00\x00\x00\x20\x66\x74\x79\x70", 8)));
    const auto ops = MakeOps();
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})), "damaged");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: corrupt"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesAMissingFile) {
    const auto ops = MakeOps();
    // Admitted by path, then not there: the admission's own sentence with Windows' code behind it.
    ExpectRefused(ops->ProbeMedia(Request({ExpectedWire(L"gone.mp4")})), "could not be opened");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: open_failed"), std::string::npos) << log_lines[0];
    EXPECT_NE(log_lines[0].find("Win32 2"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesAFolder) {
    const auto ops = MakeOps();
    // The same admission the file operations use: this op asks for a file, so a folder is refused as a folder instead
    // of being probed as if a demuxer could describe it.
    ExpectRefused(ops->ProbeMedia(Request({Wire(out_ / "sub")})), "is a folder");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: not_a_file"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesAPathOutsideTheRoots) {
    const auto ops = MakeOps();
    // A second admission would be the bug this row catches: media outside the configured folders is not probed.
    ExpectRefused(ops->ProbeMedia(Request({Wire(outside_ / "secret.mp4")})), "not inside one of the folders");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: outside_roots"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesAFileTooLargeToBeACapture) {
    const std::filesystem::path file = out_ / "vm.img";
    if (!MakeExtendedFile(file, kMaxProbeBytes + 1))
        GTEST_SKIP() << "this volume cannot record a 128 GiB file length";
    const auto ops = MakeOps();
    // The sentence names the bound, and the bound is the constant the body refuses on.
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})), "larger than 128 GiB");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: too_large"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, RefusesARequestWithoutAPath) {
    const auto ops = MakeOps();
    ExpectRefused(ops->ProbeMedia(Request({})), "did not carry the path");
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("refused: shape"), std::string::npos) << log_lines[0];
}

TEST_F(AgentProbeMediaTest, WritesOneLinePerProbeAndNeverAPath) {
    const std::filesystem::path file = out_ / "capture.mkv";
    Write(file, "matroska", {Video(1920, 1080, 2500), Audio(48000, 2500)});
    ASSERT_TRUE(WriteBytes(out_ / "secret-notes.dat", "text"));
    const std::filesystem::path cut = out_ / "secret-cut.mp4";
    ASSERT_TRUE(WriteBytes(cut, std::string_view("\x00\x00\x00\x20\x66\x74\x79\x70", 8)));
    const auto ops = MakeOps();
    ExpectOk(ops->ProbeMedia(Request({Wire(file)})));
    ASSERT_EQ(log_lines.size(), 1u);
    // One line per probe, carrying the reply's own numbers and nothing else.
    EXPECT_NE(log_lines[0].find("probe_media ok: "), std::string::npos) << log_lines[0];
    EXPECT_NE(log_lines[0].find(" ms, 1920x1080, streams=video+audio, container=mkv, tracks=1"), std::string::npos)
        << log_lines[0];
    // Two refusals, two reasons, two lines - and a refusal is never silent.
    ExpectRefused(ops->ProbeMedia(Request({Wire(out_ / "secret-notes.dat")})));
    ExpectRefused(ops->ProbeMedia(Request({Wire(cut)})));
    ASSERT_EQ(log_lines.size(), 3u);
    // The rule the agent keeps for every op: no line names the file it worked on. A separator is the one thing a path
    // cannot be written without, and the probe line never carries one.
    for (const std::string& line : log_lines) {
        EXPECT_EQ(line.find('\\'), std::string::npos) << line;
        EXPECT_EQ(line.find("secret"), std::string::npos) << line;
    }
}

TEST_F(AgentProbeMediaTest, FoldsRepeatedRefusalsWithTheInjectedClock) {
    const std::filesystem::path file = out_ / "cut.mp4";
    ASSERT_TRUE(WriteBytes(file, std::string_view("\x00\x00\x00\x20\x66\x74\x79\x70", 8)));
    const auto ops = MakeOps();
    // A page that retries the same refusal is not an event: one line per reason and minute, and the fold is counted.
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})));
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})));
    ASSERT_EQ(log_lines.size(), 1u);
    // The heartbeat: the same refusal is written again once a minute has passed on the injected clock.
    clock_ms += 60001;
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})));
    ASSERT_EQ(log_lines.size(), 2u);
    // The line that was written carries the count of the ones that were folded, so suppression loses no report.
    EXPECT_NE(log_lines[1].find("(+1 unchanged)"), std::string::npos) << log_lines[1];
}

TEST_F(AgentProbeMediaTest, PutsTheDemuxerLogLevelBack) {
    const std::filesystem::path file = out_ / "cut.mp4";
    ASSERT_TRUE(WriteBytes(file, std::string_view("\x00\x00\x00\x20\x66\x74\x79\x70", 8)));
    const int previous = av_log_get_level();
    const auto ops = MakeOps();
    // FFmpeg's own diagnostics name the file they could not read, so the level borrowed for a probe has to come back -
    // on a refused probe as much as on a successful one.
    ExpectRefused(ops->ProbeMedia(Request({Wire(file)})));
    EXPECT_EQ(av_log_get_level(), previous);
    ASSERT_TRUE(WriteBytes(out_ / "notes.dat", "text"));
    ExpectRefused(ops->ProbeMedia(Request({Wire(out_ / "notes.dat")})));
    EXPECT_EQ(av_log_get_level(), previous);
}

}  // namespace

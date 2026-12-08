// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The media_segment body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 2) over synthetic media.
//
// Every fixture is generated into the test's own temporary folder by the muxers this project already ships, and no
// encoder, decoder or GPU is involved: the packets only carry a timestamp, a duration, a keyframe flag and some bytes,
// which is exactly as much as a stream-copy re-mux needs. The bodies read the same files the agent would.
//
// What each row pins, and the revert it catches:
//   - AnswersTheInitSegmentAsTheMovieBox: index 0 is the `ftyp`/`moov` prefix and no media. Catches a body that answers
//     a media segment for index 0, and catches an init that carries no movie box at all.
//   - AMediaSegmentIsTheSliceAfterTheInit: index 1 of four over a two-second file starts at a `moof` box and does not
//     repeat the init. Catches a body that sends the whole file (the fragment prefix is what a player must not receive
//     twice) and catches an empty answer.
//   - AMediaSegmentReachesItsSliceAndSaysSo: the sealed flag is 1 for a slice the recording covers and 0 is only for a
//     slice past its end - the last of which is a refusal here, so the row pins the covered case.
//   - ASlicePastTheEndOfTheRecordingIsRefused: an eight-way split of a four-second ask over a two-second file. Catches
//   a
//     body that answers an empty success, which a player would take as "nothing more to fetch" for a live range.
//   - RefusesAPathOutsideTheRoots, RefusesAFolder: the admission this body shares with the file operations.
//   - RefusesBoundsBeforeTheFileIsTouched: count, index, range and span, each named in its sentence.
//   - RefusesAContainerItCannotRead: a text file under a .mkv name.
//   - CopiesOnlyTheCodecsABrowserPlays: the whole audio policy as one function - AAC, Opus and FLAC are copied, ALAC,
//     PCM and everything else is encoded to AAC - so a codec added to the copy list without a reason fails here.
//   - CopiesTheChosenTrackAndKeepsItsCodec: two tracks in one file, the Opus one chosen, and the segment's audio stream
//     is Opus. Catches a body that ignores field 4 and always carries the first track, and one that re-encodes a codec it
//     could have copied.
//   - EncodesATrackTheBrowserCannotPlay: a PCM track copied would be an MP4 a browser refuses, so the segment's audio is
//     AAC. Catches a body that copies every track and leaves the page with a picture that has no sound.
//   - MixesEveryTrackIntoOneStream: -2 over two PCM tracks is one AAC stream whose decoded length is the range's.
//     Catches a mix that answers one of the inputs, an empty audio track, and a sample count that drifts from the range.
//   - RefusesATrackOrdinalPastTheLastTrack, RefusesAFileWithNoAudioWhenOneIsChosen: the two audio refusals, each with its
//     own sentence; and a file with no audio and no selection is still a picture-only segment, which is what it always
//     was.
//   - TheSameRequestFindsTheSameFile, CreatesItsCacheFolder, SweepsASegmentOlderThanAnHour: the cache contract - one
//     name per request, the folder made on first use, and an expired file gone before the next one is written.
//   - FoldsRepeatedRefusalsWithTheInjectedClock: one line per reason and minute, and never a path in either.
//   - AnswersAFrameTheAgentCanSend: the Ok reply passes the protocol's own shape check.
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_segment_audio.h"

#include <gtest/gtest.h>

#include <windows.h>

// The FFmpeg headers this build ships carry no extern "C" guard of their own, so the fixtures wrap them the way the
// mediaengine units do.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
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

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentMediaSegment;
using ce::frontend::agent::AgentMediaSegmentOptions;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::EncodeAgentFrame;
using ce::frontend::agent::kMaxSegmentCount;
using ce::frontend::agent::kMaxSegmentSpanMs;
using ce::frontend::agent::WideToUtf8;

AgentFrame Request(std::vector<int64_t> fields, std::vector<std::string> strings) {
    AgentFrame frame;
    frame.request_id = 7;
    frame.op = AgentOp::MediaSegment;
    frame.status = AgentStatus::Ok;
    frame.fields = std::move(fields);
    frame.strings = std::move(strings);
    return frame;
}

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    WideToUtf8(path.wstring(), text);
    return text;
}

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

std::string ReadAll(const std::filesystem::path& path) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    std::string bytes;
    char buffer[4096];
    DWORD read = 0;
    while (::ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) != FALSE && read > 0)
        bytes.append(buffer, read);
    CloseHandle(handle);
    return bytes;
}

// What a segment carries, read back with the demuxer this project already ships: the init segment's movie box and the
// media segment's fragments, written into one file exactly as a player appends them to one SourceBuffer. The audio
// stream's codec and its length are then facts of the file rather than of a comment, which is what the audio rows below
// are about - and no row has to assume that an encoder was reached.
struct SegmentMedia {
    int video_streams = 0;
    int audio_streams = 0;
    AVCodecID audio_codec = AV_CODEC_ID_NONE;
    int audio_rate = 0;
    int64_t audio_samples = 0;
    int audio_packets = 0;

    // The audio the segment carries, in milliseconds: summed from the fragments' own packet durations.
    double AudioMs() const { return audio_rate > 0 ? static_cast<double>(audio_samples) * 1000.0 / audio_rate : 0.0; }
};

bool ReadSegmentMedia(const std::filesystem::path& init, const std::filesystem::path& media,
                      const std::filesystem::path& combined, SegmentMedia& out, std::string& failure) {
    const std::string bytes = ReadAll(init) + ReadAll(media);
    if (bytes.empty() || !WriteBytes(combined, bytes)) {
        failure = "combined";
        return false;
    }
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, combined.string().c_str(), nullptr, nullptr) < 0 || input == nullptr) {
        failure = "open";
        return false;
    }
    if (avformat_find_stream_info(input, nullptr) < 0) {
        failure = "stream_info";
        avformat_close_input(&input);
        return false;
    }
    int audio_index = -1;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        const AVCodecParameters* parameters = input->streams[index]->codecpar;
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++out.video_streams;
        } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++out.audio_streams;
            if (audio_index < 0) {
                audio_index = static_cast<int>(index);
                out.audio_codec = parameters->codec_id;
                out.audio_rate = parameters->sample_rate;
            }
        }
    }
    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        failure = "packet";
        avformat_close_input(&input);
        return false;
    }
    while (audio_index >= 0 && av_read_frame(input, packet) >= 0) {
        if (packet->stream_index == audio_index && packet->duration > 0) {
            const AVStream* stream = input->streams[audio_index];
            ++out.audio_packets;
            out.audio_samples +=
                av_rescale_q(packet->duration, stream->time_base, AVRational{1, out.audio_rate});
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&input);
    return true;
}

void ExpectOk(const AgentFrame& reply) {    EXPECT_EQ(reply.status, AgentStatus::Ok);
    // A reply the agent's own encoder accepts: the op's shape has two fields and two strings.
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error))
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
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

// One synthetic track: enough of a codec configuration for the muxer to write a stream a re-mux can copy. A PCM track
// carries `pcm_bits` and real samples instead, because the transcode rows need a track a decoder can actually read - and
// the encoder's job is then measured rather than assumed.
struct TrackSpec {
    AVMediaType type = AVMEDIA_TYPE_VIDEO;
    AVCodecID codec = AV_CODEC_ID_H264;
    int width = 0;
    int height = 0;
    int sample_rate = 0;
    int channels = 2;
    int pcm_bits = 0;
    int64_t duration_ms = 0;
    const uint8_t* extradata = nullptr;
    int extradata_size = 0;
};

// An AVC decoder configuration record holding one SPS and one PPS: what the MP4 muxer writes as its `avcC` box. It is
// never decoded by anything here, and the muxer needs it to write a stream the copy can carry.
constexpr uint8_t kAvcConfig[] = {0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64,
                                  0x00, 0x1f, 0x01, 0x00, 0x04, 0x68, 0xee, 0x3c, 0x80};
// An AudioSpecificConfig: AAC-LC, 48 kHz, stereo.
constexpr uint8_t kAacConfig[] = {0x12, 0x10};
// An OpusHead: version 1, two channels, a 0x3800 pre-skip, 48 kHz input, no gain, mapping family 0. The muxer needs it to
// write a track at all, and the segment's copy carries it through into the MP4's `dOps` box.
constexpr uint8_t kOpusHead[] = {0x4f, 0x70, 0x75, 0x73, 0x48, 0x65, 0x61, 0x64, 0x01, 0x02,
                                 0x00, 0x38, 0x80, 0xbb, 0x00, 0x00, 0x00, 0x00, 0x00};
// A FLAC STREAMINFO: 4096-sample blocks, 48 kHz, two channels, 16 bits, no frames and no MD5. Matroska carries it as the
// track's codec private data, and an MP4 muxer writes it back out as the `dfLa` box.
constexpr uint8_t kFlacStreamInfo[] = {0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0xb8,
                                       0x02, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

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
    spec.extradata = kAacConfig;
    spec.extradata_size = sizeof(kAacConfig);
    return spec;
}

// A PCM track: the one audio codec whose packets carry the samples themselves, so the segmenter's decoder and encoder are
// driven over real audio rather than over bytes nothing can decode.
TrackSpec Pcm(int sample_rate, int64_t duration_ms, int channels = 2) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_AUDIO;
    spec.codec = AV_CODEC_ID_PCM_S16LE;
    spec.sample_rate = sample_rate;
    spec.channels = channels;
    spec.pcm_bits = 16;
    spec.duration_ms = duration_ms;
    return spec;
}

// One second of a tone, sampled at `rate` and interleaved: distinct amplitudes, so a resampler that dropped or repeated a
// block would change what a decoder reads back.
void FillPcm(uint8_t* bytes, int samples, int channels) {
    auto* values = reinterpret_cast<int16_t*>(bytes);
    for (int sample = 0; sample < samples; ++sample) {
        const auto value = static_cast<int16_t>((sample % 480) * 60 - 14400);
        for (int channel = 0; channel < channels; ++channel)
            values[sample * channels + channel] = value;
    }
}

// Four packets per track, each a quarter of the span and every second one a keyframe, so a segment boundary can land on
// a keyframe and the segmenter has something to seek to. The mirror of the probe's fixture writer, kept here because
// this body reads packets where the probe reads a header: the two would drift the moment one fixture changed shape.
bool WriteSyntheticMedia(const std::filesystem::path& path, const char* muxer, const std::vector<TrackSpec>& specs,
                         std::string& failure) {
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
            stream->time_base = AVRational{1, 1000};
        } else {
            stream->codecpar->sample_rate = spec.sample_rate;
            stream->codecpar->frame_size = 1024;
            // A PCM track's packets are the samples themselves, so its parameters say what they really are; a compressed
            // track only needs a format the muxer accepts.
            stream->codecpar->format = spec.pcm_bits == 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_FLTP;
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
    constexpr int kParts = 4;
    for (size_t index = 0; index < streams.size(); ++index) {
        AVStream* stream = streams[index];
        const int64_t span = av_rescale(specs[index].duration_ms, stream->time_base.den, 1000);
        const int64_t part = span / kParts;
        for (int piece = 0; piece < kParts; ++piece) {
            const int64_t duration = piece + 1 == kParts ? span - part * piece : part;
            // A PCM packet carries the samples its duration names, which is what gives the transcode rows a track whose
            // audio a decoder and an encoder can be held to. Every other track only needs bytes for the muxer to frame.
            // The duration is in the stream's *current* time base: the muxer rewrites it to its own during the header
            // write, so the sample count is converted rather than assumed to be in 1/sample_rate.
            const int64_t samples =
                av_rescale_q(duration, stream->time_base, AVRational{1, specs[index].sample_rate});
            const int bytes = specs[index].pcm_bits > 0
                                  ? static_cast<int>(samples * specs[index].channels * (specs[index].pcm_bits / 8))
                                  : 64;
            AVPacket* packet = av_packet_alloc();
            if (packet == nullptr || av_new_packet(packet, bytes) < 0) {
                failure = "av_new_packet";
                av_packet_free(&packet);
                avio_closep(&format->pb);
                avformat_free_context(format);
                return false;
            }
            if (specs[index].pcm_bits > 0)
                FillPcm(packet->data, static_cast<int>(samples), specs[index].channels);
            else
                std::memset(packet->data, 0x5a, static_cast<size_t>(bytes));
            packet->stream_index = stream->index;
            packet->pts = part * piece;
            packet->dts = packet->pts;
            packet->duration = duration;
            packet->flags = piece % 2 == 0 ? AV_PKT_FLAG_KEY : 0;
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
    if (av_write_trailer(format) < 0) {
        failure = "av_write_trailer";
        avio_closep(&format->pb);
        avformat_free_context(format);
        return false;
    }
    avio_closep(&format->pb);
    avformat_free_context(format);
    return true;
}

// The tree: "<base>/out" is the only root, "<base>/outside" is a real folder outside it, and "<base>/cache" is where
// the agent is told to write its segments. Expectations are built from the root's canonical spelling, because %TEMP%
// may itself be reached through a short name or a link.
class AgentMediaSegmentTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("agent_media_segment." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        out_ = base_ / "out";
        outside_ = base_ / "outside";
        cache_ = base_ / "cache";
        for (const std::filesystem::path& folder : {out_, outside_})
            ASSERT_TRUE(std::filesystem::create_directories(folder));
        ASSERT_TRUE(WriteBytes(outside_ / "secret.mkv", "not media"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        ASSERT_TRUE(roots_.Add(out_.wstring(), refusal)) << AgentPathRefusalName(refusal);
        const auto base_answer = ce::frontend::agent::ResolvePickedFolder(base_.wstring());
        ASSERT_TRUE(base_answer.ok()) << AgentPathRefusalName(base_answer.refusal);
        canonical_out_ = base_answer.canonical + L"\\out";
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    std::string ExpectedWire(const std::wstring& relative) const {
        std::wstring text = canonical_out_;
        if (!relative.empty())
            text += L"\\" + relative;
        std::string wire;
        WideToUtf8(text, wire);
        return wire;
    }

    void Write(const std::filesystem::path& path, const char* muxer, const std::vector<TrackSpec>& tracks) {
        std::string failure;
        ASSERT_TRUE(WriteSyntheticMedia(path, muxer, tracks, failure)) << failure;
    }

    std::unique_ptr<AgentMediaSegment> MakeOps() {
        AgentMediaSegmentOptions options;
        options.roots = roots_;
        options.cache_dir = cache_.wstring();
        options.log = [this](int32_t, const std::string& line) { log_lines.push_back(line); };
        options.now_ms = [this] { return clock_ms; };
        return std::make_unique<AgentMediaSegment>(std::move(options));
    }

    std::filesystem::path base_;
    std::filesystem::path out_;
    std::filesystem::path outside_;
    std::filesystem::path cache_;
    std::wstring canonical_out_;
    AgentRoots roots_;
    std::vector<std::string> log_lines;
    int64_t clock_ms = 0;
};

// Index 0 is the movie box and no media: the bytes a Media Source player appends before anything else. Revert: a body
// that answered a media segment here would fail the first byte, and one that wrote nothing would fail the size.
TEST_F(AgentMediaSegmentTest, AnswersTheInitSegmentAsTheMovieBox) {
    Write(out_ / "capture.mkv", "matroska", {Video(1280, 720, 2000), Audio(48000, 2000)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->MediaSegment(Request({0, 2000, 0, 4}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 2u);
    ASSERT_EQ(reply.strings.size(), 2u);
    EXPECT_GT(reply.fields[0], 0);
    EXPECT_EQ(reply.fields[1], 0) << "an init segment covers no time, so it is never sealed";
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"capture.mkv")) << "the canonical path, not the spelling that was sent";
    const std::string bytes = ReadAll(std::filesystem::path(reply.strings[1]));
    ASSERT_EQ(bytes.size(), static_cast<size_t>(reply.fields[0])) << "the reply's count is what the file holds";
    EXPECT_EQ(bytes.compare(4, 4, "ftyp"), 0) << bytes.substr(0, 12);
    EXPECT_NE(bytes.find("moov"), std::string::npos) << "the movie box is the init segment";
    EXPECT_EQ(bytes.find("moof"), std::string::npos) << "no media in the init segment";
}

// One media segment is the slice after the init prefix: a `moof` box first, and no second copy of the movie the player
// already appended. Revert: not skipping the init bytes would put `ftyp` at the front of every segment.
TEST_F(AgentMediaSegmentTest, AMediaSegmentIsTheSliceAfterTheInit) {
    Write(out_ / "capture.mkv", "matroska", {Video(640, 360, 2000)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->MediaSegment(Request({0, 2000, 1, 4}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(reply);
    EXPECT_GT(reply.fields[0], 0);
    EXPECT_EQ(reply.fields[1], 1) << "the slice is inside the recording, so it reached its end";
    const std::string bytes = ReadAll(std::filesystem::path(reply.strings[1]));
    ASSERT_EQ(bytes.size(), static_cast<size_t>(reply.fields[0]));
    EXPECT_EQ(bytes.compare(4, 4, "moof"), 0) << bytes.substr(0, 12);
    EXPECT_EQ(bytes.find("ftyp"), std::string::npos) << "the init prefix is the init segment's, not this one's";
}

// A slice past the recording's end has nothing to send, and an empty success would tell a player the range is finished.
// Revert: answering Ok with 0 bytes would pass a player's check and stall the seek instead.
TEST_F(AgentMediaSegmentTest, ASlicePastTheEndOfTheRecordingIsRefused) {
    Write(out_ / "short.mkv", "matroska", {Video(320, 240, 2000)});
    const auto ops = MakeOps();
    const AgentFrame reply = ops->MediaSegment(Request({0, 4000, 8, 8}, {Wire(out_ / "short.mkv")}));
    ExpectRefused(reply, "ends before that range");
}

// The sidecar the body does not own: a path outside the roots is refused by the admission every other op uses.
TEST_F(AgentMediaSegmentTest, RefusesAPathOutsideTheRoots) {
    const auto ops = MakeOps();
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(outside_ / "secret.mkv")})), "not inside");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "missing.mkv")})), "could not be opened");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_)})), "is a folder");
}

// Everything the request can get wrong is answered before the file is opened, with the number that was wrong. Revert: a
// body that clamped a count or a range would answer successfully for a request the page can never have meant.
TEST_F(AgentMediaSegmentTest, RefusesBoundsBeforeTheFileIsTouched) {
    Write(out_ / "capture.mkv", "matroska", {Video(640, 360, 2000)});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "capture.mkv");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 0}, {path})), "1 to " + std::to_string(kMaxSegmentCount));
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, kMaxSegmentCount + 1}, {path})), "1 to ");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 3, 2}, {path})), "init segment");
    ExpectRefused(ops->MediaSegment(Request({2000, 2000, 0, 1}, {path})), "end after it starts");
    ExpectRefused(ops->MediaSegment(Request({-1, 2000, 0, 1}, {path})), "end after it starts");
    ExpectRefused(ops->MediaSegment(Request({0, 2 * kMaxSegmentSpanMs + 1, 0, 1}, {path})),
                  std::to_string(kMaxSegmentSpanMs));
    // A request with no path at all is the shape refusal, not a path rule's.
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1}, {})), "did not carry");
}

// A file whose container no demuxer reads is the body's own refusal, and one sentence rather than the library's text.
TEST_F(AgentMediaSegmentTest, RefusesAContainerItCannotRead) {
    ASSERT_TRUE(WriteBytes(out_ / "notes.mkv", "these are not media bytes"));
    const auto ops = MakeOps();
    ExpectRefused(ops->MediaSegment(Request({0, 1000, 1, 1}, {Wire(out_ / "notes.mkv")})),
                  "container could not be read");
}

// A page that asks twice for one segment gets one file name both times: the tray reads what the reply names, and a
// second name would leave the first file behind for nothing.
TEST_F(AgentMediaSegmentTest, TheSameRequestFindsTheSameFile) {
    Write(out_ / "capture.mkv", "matroska", {Video(640, 360, 2000)});
    const auto ops = MakeOps();
    const AgentFrame first = ops->MediaSegment(Request({0, 2000, 2, 4}, {Wire(out_ / "capture.mkv")}));
    const AgentFrame second = ops->MediaSegment(Request({0, 2000, 2, 4}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(first);
    ExpectOk(second);
    EXPECT_EQ(first.strings[1], second.strings[1]);
    EXPECT_EQ(first.fields, second.fields);
    // A different index is a different piece of media and therefore a different file.
    const AgentFrame other = ops->MediaSegment(Request({0, 2000, 3, 4}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(other);
    EXPECT_NE(other.strings[1], first.strings[1]);
}

// The folder a segment goes into is made on first use: a fresh install has no cache, and a refusal to write is worse
// than the one CreateDirectory that avoids it.
TEST_F(AgentMediaSegmentTest, CreatesItsCacheFolder) {
    Write(out_ / "capture.mkv", "matroska", {Video(640, 360, 2000)});
    AgentMediaSegmentOptions options;
    options.roots = roots_;
    options.cache_dir = (base_ / "cache" / "nested").wstring();
    AgentMediaSegment ops(std::move(options));
    const AgentFrame reply = ops.MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(reply);
    EXPECT_TRUE(std::filesystem::is_directory(base_ / "cache" / "nested")) << "the two missing levels were made";
    EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(reply.strings[1])));
}

// A segment from an earlier session is a file nobody reads again: the next write sweeps what is older than the lifetime
// and leaves anything recent alone.
TEST_F(AgentMediaSegmentTest, SweepsASegmentOlderThanAnHour) {
    Write(out_ / "capture.mkv", "matroska", {Video(640, 360, 2000)});
    ASSERT_TRUE(std::filesystem::create_directories(cache_));
    const std::filesystem::path stale = cache_ / "stale.m4s";
    const std::filesystem::path fresh = cache_ / "fresh.m4s";
    ASSERT_TRUE(WriteBytes(stale, "old"));
    ASSERT_TRUE(WriteBytes(fresh, "new"));
    const uint64_t two_hours = 2ull * 60ull * 60ull * 10000000ull;
    // An absolute time in the past, which is what a file from an earlier session carries.
    SYSTEMTIME then = {};
    GetSystemTime(&then);
    FILETIME stamp = {};
    SystemTimeToFileTime(&then, &stamp);
    ULARGE_INTEGER ticks = {};
    ticks.LowPart = stamp.dwLowDateTime;
    ticks.HighPart = stamp.dwHighDateTime;
    ticks.QuadPart -= two_hours;
    FILETIME old = {};
    old.dwLowDateTime = ticks.LowPart;
    old.dwHighDateTime = ticks.HighPart;
    const HANDLE handle = CreateFileW(stale.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    ASSERT_TRUE(SetFileTime(handle, nullptr, nullptr, &old) != FALSE);
    CloseHandle(handle);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "capture.mkv")}));
    ExpectOk(reply);
    EXPECT_FALSE(std::filesystem::exists(stale)) << "a file past its lifetime is swept";
    EXPECT_TRUE(std::filesystem::exists(fresh)) << "a recent file is left alone";
}

// One line per refusal reason and minute, and the line names the reason rather than the file: the log contract the
// agent's other bodies keep.
TEST_F(AgentMediaSegmentTest, FoldsRepeatedRefusalsWithTheInjectedClock) {
    const auto ops = MakeOps();
    ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "missing.mkv")}));
    ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "missing.mkv")}));
    ASSERT_EQ(log_lines.size(), 1u) << "the second refusal inside the minute is folded away";
    for (const std::string& line : log_lines)
        EXPECT_EQ(line.find("missing.mkv"), std::string::npos) << "a log line never carries a path";
    clock_ms = 60001;
    ops->MediaSegment(Request({0, 2000, 0, 1}, {Wire(out_ / "missing.mkv")}));
    EXPECT_EQ(log_lines.size(), 2u) << "the next minute is a new line";
}

// The audio policy as one function, over every codec this build can meet: the three a browser decodes out of fragmented
// MP4 are copied, and ALAC, PCM and everything else is encoded. Revert: adding a codec to the copy list without a reason,
// which would leave a page with a picture whose sound it cannot play.
TEST(AgentSegmentAudioPolicyTest, CopiesOnlyTheCodecsABrowserPlays) {
    using ce::frontend::agent::SegmentAudioCopies;
    EXPECT_TRUE(SegmentAudioCopies(AV_CODEC_ID_AAC));
    EXPECT_TRUE(SegmentAudioCopies(AV_CODEC_ID_OPUS));
    EXPECT_TRUE(SegmentAudioCopies(AV_CODEC_ID_FLAC));
    EXPECT_FALSE(SegmentAudioCopies(AV_CODEC_ID_ALAC));
    EXPECT_FALSE(SegmentAudioCopies(AV_CODEC_ID_PCM_S16LE));
    EXPECT_FALSE(SegmentAudioCopies(AV_CODEC_ID_PCM_S24LE));
    EXPECT_FALSE(SegmentAudioCopies(AV_CODEC_ID_PCM_F32LE));
    EXPECT_FALSE(SegmentAudioCopies(AV_CODEC_ID_VORBIS));
}

// One file with the three codecs a browser plays, and each ordinal answering a segment whose audio stream is that codec:
// a copy keeps the payload it read. Revert: a body that ignored field 4 would answer AAC three times, and one that
// re-encoded a copyable track would answer AAC where the file held Opus or FLAC.
TEST_F(AgentMediaSegmentTest, CopiesTheChosenTrackAndKeepsItsCodec) {
    TrackSpec opus = Pcm(48000, 2000);  // the shape of a real track is what the muxer needs; the payload is never decoded
    opus.codec = AV_CODEC_ID_OPUS;
    opus.pcm_bits = 0;
    opus.extradata = kOpusHead;
    opus.extradata_size = sizeof(kOpusHead);
    TrackSpec flac = opus;
    flac.codec = AV_CODEC_ID_FLAC;
    flac.extradata = kFlacStreamInfo;
    flac.extradata_size = sizeof(kFlacStreamInfo);
    Write(out_ / "three.mkv", "matroska", {Video(640, 360, 2000), Audio(48000, 2000), opus, flac});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "three.mkv");
    const AVCodecID expected[3] = {AV_CODEC_ID_AAC, AV_CODEC_ID_OPUS, AV_CODEC_ID_FLAC};
    for (int ordinal = 0; ordinal < 3; ++ordinal) {
        const AgentFrame init = ops->MediaSegment(Request({0, 2000, 0, 1, ordinal}, {path}));
        const AgentFrame media = ops->MediaSegment(Request({0, 2000, 1, 1, ordinal}, {path}));
        ExpectOk(init);
        ExpectOk(media);
        SegmentMedia read;
        std::string failure;
        ASSERT_TRUE(ReadSegmentMedia(std::filesystem::path(init.strings[1]), std::filesystem::path(media.strings[1]),
                                     base_ / "combined.mp4", read, failure))
            << failure;
        EXPECT_EQ(read.audio_streams, 1) << "one sound track per segment, whatever the file holds";
        EXPECT_EQ(read.audio_codec, expected[ordinal]) << "track " << ordinal << " is the codec the file wrote";
        EXPECT_EQ(read.video_streams, 1) << "the picture is copied into every segment";
    }
    // A four-field request is the audio the file already holds, which is its first audio stream: the answer track 0 gets.
    // The bytes are not compared - the muxer stamps a creation time into the movie box - so the stream itself is read.
    const AgentFrame own_init = ops->MediaSegment(Request({0, 2000, 0, 1}, {path}));
    const AgentFrame own_media = ops->MediaSegment(Request({0, 2000, 1, 1}, {path}));
    ExpectOk(own_init);
    ExpectOk(own_media);
    SegmentMedia own;
    std::string own_failure;
    ASSERT_TRUE(ReadSegmentMedia(std::filesystem::path(own_init.strings[1]), std::filesystem::path(own_media.strings[1]),
                                 base_ / "own.mp4", own, own_failure))
        << own_failure;
    EXPECT_EQ(own.audio_streams, 1);
    EXPECT_EQ(own.audio_codec, AV_CODEC_ID_AAC) << "a request without the field is the audio the file already holds";
}

// A track no browser plays out of MP4 - PCM here, ALAC by the same rule - is decoded and encoded to AAC. Revert: copying
// it would answer a segment whose sound the page cannot decode, which is the silent picture this field exists to fix.
TEST_F(AgentMediaSegmentTest, EncodesATrackTheBrowserCannotPlay) {
    Write(out_ / "pcm.mkv", "matroska", {Video(640, 360, 2000), Pcm(48000, 2000)});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "pcm.mkv");
    const AgentFrame init = ops->MediaSegment(Request({0, 2000, 0, 1, 0}, {path}));
    const AgentFrame media = ops->MediaSegment(Request({0, 2000, 1, 1, 0}, {path}));
    ExpectOk(init);
    ExpectOk(media);
    SegmentMedia read;
    std::string failure;
    ASSERT_TRUE(ReadSegmentMedia(std::filesystem::path(init.strings[1]), std::filesystem::path(media.strings[1]),
                                 base_ / "combined.mp4", read, failure))
        << failure;
    EXPECT_EQ(read.audio_streams, 1);
    EXPECT_EQ(read.audio_codec, AV_CODEC_ID_AAC) << "PCM is not a codec a browser plays out of MP4";
    EXPECT_EQ(read.audio_rate, 48000) << "the segment's own rate, whatever the source used";
    EXPECT_NEAR(read.AudioMs(), 2000.0, 120.0) << "the encoded sound covers the range it was asked for";
    EXPECT_GT(read.audio_packets, 1) << "the encode produced a stream, not a single packet";
}

// The mix: every track decoded, converted to one format and summed, and the answer is one AAC stream whose length is the
// range's. Revert: answering one of the inputs instead of a sum would leave two streams or the first track's length; a
// window that never emits would answer no sound at all.
TEST_F(AgentMediaSegmentTest, MixesEveryTrackIntoOneStream) {
    Write(out_ / "mix.mkv", "matroska",
          {Video(640, 360, 2000), Pcm(48000, 2000), Pcm(44100, 2000, 1), Pcm(48000, 2000)});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "mix.mkv");
    const AgentFrame init = ops->MediaSegment(Request({0, 2000, 0, 1, -2}, {path}));
    const AgentFrame media = ops->MediaSegment(Request({0, 2000, 1, 1, -2}, {path}));
    ExpectOk(init);
    ExpectOk(media);
    SegmentMedia read;
    std::string failure;
    ASSERT_TRUE(ReadSegmentMedia(std::filesystem::path(init.strings[1]), std::filesystem::path(media.strings[1]),
                                 base_ / "mixed.mp4", read, failure))
        << failure;
    EXPECT_EQ(read.audio_streams, 1) << "three tracks summed into one stream";
    EXPECT_EQ(read.audio_codec, AV_CODEC_ID_AAC);
    EXPECT_EQ(read.audio_rate, 48000);
    EXPECT_NEAR(read.AudioMs(), 2000.0, 120.0) << "the mix is as long as the range it covers";
    EXPECT_GT(read.audio_packets, 1) << "the sum is a stream of frames, not one packet of noise";
}

// A track number the file does not hold is its own refusal, and the sentence names how many it does hold: a page can then
// correct the request or tell the person the file has fewer tracks than the probe said.
TEST_F(AgentMediaSegmentTest, RefusesATrackOrdinalPastTheLastTrack) {
    Write(out_ / "one.mkv", "matroska", {Video(640, 360, 2000), Audio(48000, 2000)});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "one.mkv");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, 1}, {path})), "holds 1 audio track");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, 7}, {path})), "holds 1 audio track");
    // The op's own field bound: a value below -2 names nothing, and the wire's track bound is where an ordinal stops.
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, -3}, {path})), "The audio is");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, 9}, {path})), "The audio is");
}

// A silent recording: choosing a track or a mix of it is refused with its own sentence, while a request that names no
// selection still answers the picture-only segment this op has always answered.
TEST_F(AgentMediaSegmentTest, RefusesAFileWithNoAudioWhenOneIsChosen) {
    Write(out_ / "silent.mkv", "matroska", {Video(640, 360, 2000)});
    const auto ops = MakeOps();
    const std::string path = Wire(out_ / "silent.mkv");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, 0}, {path})), "holds no audio track");
    ExpectRefused(ops->MediaSegment(Request({0, 2000, 0, 1, -2}, {path})), "holds no audio track");
    const AgentFrame init = ops->MediaSegment(Request({0, 2000, 0, 1}, {path}));
    ExpectOk(init);
    const AgentFrame media = ops->MediaSegment(Request({0, 2000, 1, 1, -1}, {path}));
    ExpectOk(media);
    SegmentMedia read;
    std::string failure;
    ASSERT_TRUE(ReadSegmentMedia(std::filesystem::path(init.strings[1]), std::filesystem::path(media.strings[1]),
                                 base_ / "silent.mp4", read, failure))
        << failure;
    EXPECT_EQ(read.audio_streams, 0) << "a file with no audio answers a picture and no sound";
    EXPECT_EQ(read.video_streams, 1);
}

}  // namespace

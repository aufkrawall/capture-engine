// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// How the encoded sound of neighbouring media segments fits together (frontend/agent/agent_segment_audio.h).
//
// A player appends every piece of one recording to one SourceBuffer. For the sound to be one recording rather than a
// row of clips, an encoded piece must start on the same 1024-sample AAC grid its neighbour used, must not hand the
// player the encoder's priming frame (a fade-in that would replace the neighbour's real sound), and must run past its
// slice's end so the next piece's own priming span is covered by real sound. These rows read a piece back the way a
// player does - the init segment and the media segment concatenated, demuxed - and pin those packet times.
//
// What each row pins, and the revert it catches:
//   - AnEncodedPieceStartsOnTheFrameGrid: every packet on a multiple of 1024 from the file's zero, the first one the
//     frame before the one holding the picture's start, the last one past the slice's end by the overlap. Catches an
//     encoder anchored at the slice's first sample (off the grid), the pre-roll or the priming packet kept, and a piece
//     that stops at its slice's end.
//   - TheFirstPieceSoundsFromItsFirstPicture, APieceSoundsFromItsKeyframeBeforeItsSlice: the sound of a piece a player
//     starts on (the first one, the one a seek lands on) begins at or before its first picture, for a track and for a
//     mix. Catches a piece that keeps only from the encoder's second frame, which leaves the player's buffered range
//     (picture and sound intersected) starting 21-42 ms after the time it seeks to.
//   - NeighbouringPiecesOverlapOnOneGrid: the earlier piece's sound runs past where the later one's begins. Catches a
//     piece cut at its slice's end, which leaves the later piece's priming span silent.
//   - TheFilesOwnPcmIsEncoded: -1 over a PCM track answers AAC. Catches -1 copying a codec no browser plays out of MP4.
//   - AGapInsideATrackIsSilenceOnOneTimeline, AMixOfAGappedTrackKeepsOneTimeline: a missing stretch of packets is
//     silence, and the packets stay contiguous. Catches an encoder that re-anchors at every gap.
//   - AMixRefusesATrackWhoseSoundTheFrontAlreadyPassed: a track whose first packet arrives after the window had to
//     move past where its sound begins is the audio_mix refusal. Catches a mix that silently trims the track's head.
//   - AMixWaitsForATrackThatStartsBeforeTheFirstArrival: the second track's first packet sits behind the first track's
//     in the file but begins earlier; the window moves back to it. Catches a mix that trims the earlier track's head (or
//     refuses the piece) because the window had already opened at the first run.
//
// Not pinned by a row: the encoder frame's writability (av_frame_make_writable before a refilled frame). This build's AAC
// encoder copies a frame's samples before avcodec_send_frame returns, so no reachable input shows the corruption a
// shared frame buffer would cause; the call stays because the API contract allows an encoder to keep the reference.
#include "frontend/agent/agent_media_segment.h"

#include <gtest/gtest.h>

#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentMediaSegment;
using ce::frontend::agent::AgentMediaSegmentOptions;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::WideToUtf8;

constexpr uint8_t kAvcConfig[] = {0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64,
                                  0x00, 0x1f, 0x01, 0x00, 0x04, 0x68, 0xee, 0x3c, 0x80};

constexpr int64_t kSpanMs = 4000;
constexpr int64_t kKeyframeMs = 500;  // one keyframe every half second, so a slice boundary always has one
constexpr int64_t kPacketMs = 10;     // one PCM packet: 480 samples
constexpr int kRate = 48000;
constexpr int64_t kGrid = 1024;  // the AAC frame
constexpr int64_t kSamplesPerMs = kRate / 1000;
constexpr int64_t kOverlapSamples = 100 * kSamplesPerMs;  // kSegmentAudioOverlapMs

// One PCM track of the synthetic recording: where its sound begins, an optional stretch without packets, how far
// behind its own time its packets sit in the file (a later position in the file, not a later sound), and an optional
// sine wave (tone_hz > 0) for decoded sample-value assertions instead of the default sawtooth.
struct PcmTrack {
    int64_t start_ms = 0;
    int64_t gap_from_ms = -1;
    int64_t gap_to_ms = -1;
    int64_t file_lag_ms = 0;
    double tone_hz = 0.0;
    double amplitude = 0.0;
};

std::string ReadAll(const std::filesystem::path& path) {
    std::string bytes;
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return bytes;
    char buffer[4096];
    DWORD read = 0;
    while (::ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) != FALSE && read > 0)
        bytes.append(buffer, read);
    CloseHandle(handle);
    return bytes;
}

bool WriteAll(const std::filesystem::path& path, const std::string& bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

// One packet of the recording, in the order the file holds it.
struct Planned {
    int64_t order_ms = 0;
    int stream = 0;
    int64_t pts_ms = 0;
    int64_t duration_ms = 0;
};

// A Matroska recording of kSpanMs: an H.264 picture (bytes nothing decodes, which a copy does not need) and PCM tracks
// whose packets carry a real tone, so the segmenter's decoder, mix and encoder run over real sound.
bool WriteRecording(const std::filesystem::path& path, const std::vector<PcmTrack>& tracks,
                    int64_t span_ms = kSpanMs) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", path.string().c_str()) < 0 || format == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(format, [](AVFormatContext* context) {
        if (context->pb != nullptr)
            avio_closep(&context->pb);
        avformat_free_context(context);
    });
    AVStream* video = avformat_new_stream(format, nullptr);
    if (video == nullptr)
        return false;
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_H264;
    video->codecpar->extradata =
        static_cast<uint8_t*>(av_mallocz(sizeof(kAvcConfig) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (video->codecpar->extradata == nullptr)
        return false;
    std::memcpy(video->codecpar->extradata, kAvcConfig, sizeof(kAvcConfig));
    video->codecpar->extradata_size = sizeof(kAvcConfig);
    video->codecpar->width = 320;
    video->codecpar->height = 180;
    video->codecpar->format = AV_PIX_FMT_YUV420P;
    video->time_base = AVRational{1, 1000};
    for (size_t index = 0; index < tracks.size(); ++index) {
        AVStream* audio = avformat_new_stream(format, nullptr);
        if (audio == nullptr)
            return false;
        audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        audio->codecpar->sample_rate = kRate;
        audio->codecpar->format = AV_SAMPLE_FMT_S16;
        av_channel_layout_default(&audio->codecpar->ch_layout, 2);
        audio->time_base = AVRational{1, kRate};
    }
    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(format, nullptr) < 0)
        return false;
    std::vector<Planned> plan;
    for (int64_t ms = 0; ms < span_ms; ms += kKeyframeMs)
        plan.push_back({ms, 0, ms, kKeyframeMs});
    for (size_t index = 0; index < tracks.size(); ++index) {
        const PcmTrack& track = tracks[index];
        for (int64_t ms = track.start_ms; ms < span_ms; ms += kPacketMs) {
            if (ms >= track.gap_from_ms && ms < track.gap_to_ms)
                continue;
            plan.push_back({ms + track.file_lag_ms, static_cast<int>(index) + 1, ms, kPacketMs});
        }
    }
    std::stable_sort(plan.begin(), plan.end(), [](const Planned& a, const Planned& b) {
        return a.order_ms != b.order_ms ? a.order_ms < b.order_ms : a.stream < b.stream;
    });
    for (const Planned& entry : plan) {
        AVStream* stream = format->streams[entry.stream];
        const bool is_video = entry.stream == 0;
        const int samples = static_cast<int>(entry.duration_ms * kSamplesPerMs);
        const int bytes = is_video ? 64 : samples * 2 * 2;
        AVPacket* packet = av_packet_alloc();
        if (packet == nullptr || av_new_packet(packet, bytes) < 0) {
            av_packet_free(&packet);
            return false;
        }
        if (is_video) {
            std::memset(packet->data, 0x5a, static_cast<size_t>(bytes));
        } else {
            const PcmTrack& track = tracks[static_cast<size_t>(entry.stream - 1)];
            auto* values = reinterpret_cast<int16_t*>(packet->data);
            const int64_t first = entry.pts_ms * kSamplesPerMs;
            constexpr double kTwoPi = 6.283185307179586476925286766559;
            for (int sample = 0; sample < samples; ++sample) {
                int16_t value = 0;
                if (track.tone_hz > 0.0) {
                    const double phase =
                        kTwoPi * track.tone_hz * static_cast<double>(first + sample) / static_cast<double>(kRate);
                    const double scaled = std::clamp(track.amplitude * std::sin(phase), -1.0, 1.0);
                    value = static_cast<int16_t>(std::lround(scaled * 32767.0));
                } else {
                    value = static_cast<int16_t>(((first + sample) % 480) * 40 - 9600);
                }
                values[sample * 2] = value;
                values[sample * 2 + 1] = value;
            }
        }
        packet->stream_index = entry.stream;
        packet->pts = av_rescale_q(entry.pts_ms, AVRational{1, 1000}, stream->time_base);
        packet->dts = packet->pts;
        packet->duration = av_rescale_q(entry.duration_ms, AVRational{1, 1000}, stream->time_base);
        packet->flags = is_video ? AV_PKT_FLAG_KEY : 0;
        // av_write_frame keeps the planned order: a lagging track's packets sit where the plan put them, behind the
        // other track's, which av_interleaved_write_frame would sort back by time.
        const int written = av_write_frame(format, packet);
        av_packet_free(&packet);
        if (written < 0)
            return false;
    }
    return av_write_trailer(format) >= 0;
}

// The audio packets of an init segment followed by one media segment, in samples at 48 kHz.
struct AudioPackets {
    AVCodecID codec = AV_CODEC_ID_NONE;
    std::vector<int64_t> pts;
    std::vector<int64_t> ends;
    int64_t first_picture = INT64_MAX;  // the earliest picture time, in the same samples
};

bool ReadAudio(const std::string& init, const std::string& media, const std::filesystem::path& scratch,
               AudioPackets& out) {
    if (!WriteAll(scratch, init + media))
        return false;
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, scratch.string().c_str(), nullptr, nullptr) < 0 || input == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(input, [](AVFormatContext* context) {
        avformat_close_input(&context);
    });
    if (avformat_find_stream_info(input, nullptr) < 0)
        return false;
    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(input, packet) >= 0) {
        const AVStream* stream = input->streams[packet->stream_index];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && packet->pts != AV_NOPTS_VALUE) {
            out.first_picture =
                std::min(out.first_picture, av_rescale_q(packet->pts, stream->time_base, AVRational{1, kRate}));
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            out.codec = stream->codecpar->codec_id;
            out.pts.push_back(av_rescale_q(packet->pts, stream->time_base, AVRational{1, kRate}));
            out.ends.push_back(av_rescale_q(packet->pts + packet->duration, stream->time_base, AVRational{1, kRate}));
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    return true;
}

// Decodes the audio stream of an init + media segment back to float samples (channel 0) so mix tests verify actual
// summed and clipped waveform values rather than only packet timestamps.
bool DecodeAudioSamples(const std::string& init, const std::string& media, const std::filesystem::path& scratch,
                        std::vector<float>& left_out) {
    left_out.clear();
    if (!WriteAll(scratch, init + media))
        return false;
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, scratch.string().c_str(), nullptr, nullptr) < 0 || input == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> format_owner(
        input, [](AVFormatContext* context) { avformat_close_input(&context); });
    if (avformat_find_stream_info(input, nullptr) < 0)
        return false;
    int audio_index = -1;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        if (input->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_index = static_cast<int>(index);
            break;
        }
    }
    if (audio_index < 0)
        return false;
    const AVCodec* codec = avcodec_find_decoder(input->streams[audio_index]->codecpar->codec_id);
    if (codec == nullptr)
        return false;
    AVCodecContext* decoder = avcodec_alloc_context3(codec);
    if (decoder == nullptr)
        return false;
    std::unique_ptr<AVCodecContext, void (*)(AVCodecContext*)> codec_owner(
        decoder, [](AVCodecContext* context) { avcodec_free_context(&context); });
    if (avcodec_parameters_to_context(decoder, input->streams[audio_index]->codecpar) < 0 ||
        avcodec_open2(decoder, codec, nullptr) < 0)
        return false;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (packet == nullptr || frame == nullptr) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        return false;
    }
    const auto drain = [&]() {
        while (avcodec_receive_frame(decoder, frame) == 0) {
            if (frame->format == AV_SAMPLE_FMT_FLTP && frame->extended_data[0] != nullptr) {
                const auto* channel = reinterpret_cast<const float*>(frame->extended_data[0]);
                left_out.insert(left_out.end(), channel, channel + frame->nb_samples);
            } else if (frame->format == AV_SAMPLE_FMT_FLT && frame->data[0] != nullptr &&
                       frame->ch_layout.nb_channels > 0) {
                const auto* interleaved = reinterpret_cast<const float*>(frame->data[0]);
                const int channels = frame->ch_layout.nb_channels;
                for (int sample = 0; sample < frame->nb_samples; ++sample)
                    left_out.push_back(interleaved[sample * channels]);
            }
            av_frame_unref(frame);
        }
    };
    while (av_read_frame(input, packet) >= 0) {
        if (packet->stream_index == audio_index && avcodec_send_packet(decoder, packet) == 0)
            drain();
        av_packet_unref(packet);
    }
    if (avcodec_send_packet(decoder, nullptr) == 0)
        drain();
    av_packet_free(&packet);
    av_frame_free(&frame);
    return !left_out.empty();
}

struct SteadyStateStats {
    double rms = 0.0;
    float peak = 0.0f;
    float max_delta = 0.0f;
};

SteadyStateStats MeasureSteadyState(const std::vector<float>& samples) {
    SteadyStateStats stats;
    constexpr size_t kMargin = 4096;
    if (samples.size() <= 2 * kMargin)
        return stats;
    double sum_sq = 0.0;
    const size_t begin = kMargin;
    const size_t end = samples.size() - kMargin;
    for (size_t index = begin; index < end; ++index) {
        const float value = samples[index];
        sum_sq += static_cast<double>(value) * static_cast<double>(value);
        stats.peak = std::max(stats.peak, std::fabs(value));
        if (index > begin)
            stats.max_delta = std::max(stats.max_delta, std::fabs(value - samples[index - 1]));
    }
    stats.rms = std::sqrt(sum_sq / static_cast<double>(end - begin));
    return stats;
}

class AgentSegmentAudioGridTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("agent_segment_audio_grid." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_ / "out"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        AgentMediaSegmentOptions options;
        ASSERT_TRUE(options.roots.Add((base_ / "out").wstring(), refusal));
        options.cache_dir = (base_ / "cache").wstring();
        ops_ = std::make_unique<AgentMediaSegment>(std::move(options));
        recording_ = base_ / "out" / "capture.mkv";
    }

    void TearDown() override {
        ops_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    AgentFrame Request(int64_t index, int64_t count, int64_t audio, int64_t span_ms = kSpanMs) {
        AgentFrame request;
        request.request_id = 1;
        request.op = AgentOp::MediaSegment;
        request.status = AgentStatus::Ok;
        request.fields = {0, span_ms, index, count, audio};
        std::string path;
        WideToUtf8(recording_.wstring(), path);
        request.strings = {path};
        return ops_->MediaSegment(request);
    }

    std::string Segment(int64_t index, int64_t count, int64_t audio) {
        const AgentFrame reply = Request(index, count, audio);
        if (reply.status != AgentStatus::Ok || reply.strings.size() < 2) {
            ADD_FAILURE() << "segment " << index << " refused: " << (reply.strings.empty() ? "" : reply.strings[0]);
            return {};
        }
        return ReadAll(std::filesystem::path(reply.strings[1]));
    }

    // The audio packets of piece `index` of `count`, read back behind the init segment.
    AudioPackets Piece(int64_t index, int64_t count, int64_t audio) {
        AudioPackets packets;
        const std::string init = Segment(0, count, audio);
        const std::string media = Segment(index, count, audio);
        EXPECT_FALSE(init.empty());
        EXPECT_FALSE(media.empty());
        EXPECT_TRUE(ReadAudio(init, media, base_ / ("piece" + std::to_string(index) + ".mp4"), packets));
        return packets;
    }

    std::filesystem::path base_;
    std::filesystem::path recording_;
    std::unique_ptr<AgentMediaSegment> ops_;
};

// Every packet on the grid, each one where the previous ended: one timeline with no hole and no repeat.
void ExpectContiguousOnTheGrid(const AudioPackets& packets) {
    for (size_t index = 0; index < packets.pts.size(); ++index) {
        EXPECT_EQ(packets.pts[index] % kGrid, 0) << "packet " << index << " at " << packets.pts[index];
        if (index > 0)
            EXPECT_EQ(packets.pts[index], packets.ends[index - 1]) << "packet " << index << " leaves a hole or repeats";
    }
}

TEST_F(AgentSegmentAudioGridTest, AnEncodedPieceStartsOnTheFrameGrid) {
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}}));
    const AudioPackets packets = Piece(2, 4, 0);  // [1000, 2000), the PCM track encoded
    ASSERT_FALSE(packets.pts.empty());
    EXPECT_EQ(packets.codec, AV_CODEC_ID_AAC);
    ExpectContiguousOnTheGrid(packets);
    const int64_t slice_start = 1000 * kSamplesPerMs;  // a keyframe: the piece's picture starts here
    const int64_t slice_end = 2000 * kSamplesPerMs;
    EXPECT_EQ(packets.first_picture, slice_start);
    EXPECT_EQ(packets.pts.front(), slice_start / kGrid * kGrid - kGrid)
        << "the first kept packet is the frame before the one holding the picture's start, never the pre-roll's head";
    EXPECT_GE(packets.ends.back(), slice_end + kOverlapSamples) << "the sound runs past the slice by the overlap";
    EXPECT_LE(packets.ends.back(), slice_end + kOverlapSamples + kGrid) << "and no further than its last frame";
}

TEST_F(AgentSegmentAudioGridTest, TheFirstPieceSoundsFromItsFirstPicture) {
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}}));
    const AudioPackets packets = Piece(1, 4, 0);  // [0, 1000): no earlier sound to pre-roll on
    ASSERT_FALSE(packets.pts.empty());
    EXPECT_EQ(packets.first_picture, 0);
    EXPECT_EQ(packets.pts.front(), 0) << "a piece a player starts on has sound where its picture begins";
    ExpectContiguousOnTheGrid(packets);
}

TEST_F(AgentSegmentAudioGridTest, APieceSoundsFromItsKeyframeBeforeItsSlice) {
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}}));
    // [800, 1600): the picture begins at the keyframe at 500, before the slice; a seek lands on pieces like this one.
    for (const int64_t audio : {int64_t{0}, int64_t{-2}}) {
        const AudioPackets packets = Piece(2, 5, audio);
        ASSERT_FALSE(packets.pts.empty());
        EXPECT_EQ(packets.first_picture, 500 * kSamplesPerMs);
        EXPECT_LE(packets.pts.front(), packets.first_picture) << "selection " << audio;
        EXPECT_GT(packets.pts.front(), packets.first_picture - 2 * kGrid) << "selection " << audio;
        ExpectContiguousOnTheGrid(packets);
    }
}

TEST_F(AgentSegmentAudioGridTest, NeighbouringPiecesOverlapOnOneGrid) {
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}}));
    const AudioPackets earlier = Piece(2, 4, 0);  // [1000, 2000)
    const AudioPackets later = Piece(3, 4, 0);    // [2000, 3000)
    ASSERT_FALSE(earlier.pts.empty());
    ASSERT_FALSE(later.pts.empty());
    EXPECT_GT(earlier.ends.back(), later.pts.front())
        << "the earlier piece's sound covers the later piece's priming span";
    EXPECT_EQ((later.pts.front() - earlier.pts.front()) % kGrid, 0) << "both pieces encode the same frames";
}

TEST_F(AgentSegmentAudioGridTest, TheFilesOwnPcmIsEncoded) {
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}}));
    const AudioPackets packets = Piece(2, 4, -1);
    ASSERT_FALSE(packets.pts.empty());
    EXPECT_EQ(packets.codec, AV_CODEC_ID_AAC) << "a PCM copy is a piece no browser can sound";
    ExpectContiguousOnTheGrid(packets);
}

TEST_F(AgentSegmentAudioGridTest, AGapInsideATrackIsSilenceOnOneTimeline) {
    PcmTrack gapped;
    gapped.gap_from_ms = 1300;
    gapped.gap_to_ms = 1600;
    ASSERT_TRUE(WriteRecording(recording_, {gapped}));
    const AudioPackets packets = Piece(2, 4, 0);  // [1000, 2000), the gap inside it
    ASSERT_FALSE(packets.pts.empty());
    ExpectContiguousOnTheGrid(packets);
    EXPECT_GE(packets.ends.back(), 2000 * kSamplesPerMs + kOverlapSamples) << "the sound after the gap is written";
}

TEST_F(AgentSegmentAudioGridTest, AMixOfAGappedTrackKeepsOneTimeline) {
    PcmTrack gapped;
    gapped.gap_from_ms = 1300;
    gapped.gap_to_ms = 1600;
    ASSERT_TRUE(WriteRecording(recording_, {gapped, PcmTrack{}}));
    const AudioPackets packets = Piece(2, 4, -2);
    ASSERT_FALSE(packets.pts.empty());
    EXPECT_EQ(packets.codec, AV_CODEC_ID_AAC);
    ExpectContiguousOnTheGrid(packets);
    EXPECT_LE(packets.pts.front(), packets.first_picture);
    EXPECT_GT(packets.pts.front(), packets.first_picture - 2 * kGrid);
    EXPECT_GE(packets.ends.back(), 2000 * kSamplesPerMs + kOverlapSamples);
}

TEST_F(AgentSegmentAudioGridTest, AMixWaitsForATrackThatStartsBeforeTheFirstArrival) {
    PcmTrack late_start;
    late_start.start_ms = 100;
    PcmTrack early_but_behind;  // its sound begins at 0, its packets sit 150 ms further into the file
    early_but_behind.file_lag_ms = 150;
    ASSERT_TRUE(WriteRecording(recording_, {late_start, early_but_behind}));
    const AudioPackets packets = Piece(1, 2, -2);  // [0, 2000)
    ASSERT_FALSE(packets.pts.empty());
    ExpectContiguousOnTheGrid(packets);
    EXPECT_LE(packets.pts.front(), 2 * kGrid)
        << "the mix begins with the earlier track's first sound, not at the first track that arrived (4800)";
}

TEST_F(AgentSegmentAudioGridTest, AMixRefusesATrackWhoseSoundTheFrontAlreadyPassed) {
    // Both tracks sound from 0, but the second one's packets sit 12 s further into the file: the first track fills the
    // 10 s window before the second one's first packet arrives, so the front moves past where the second track begins.
    constexpr int64_t kLongSpanMs = 14000;
    PcmTrack behind;
    behind.file_lag_ms = 12000;
    ASSERT_TRUE(WriteRecording(recording_, {PcmTrack{}, behind}, kLongSpanMs));
    const AgentFrame reply = Request(1, 1, -2, kLongSpanMs);
    EXPECT_EQ(reply.status, AgentStatus::Refused) << "a mix without the second track's first 12 s is not the recording";
    ASSERT_FALSE(reply.strings.empty());
    EXPECT_NE(reply.strings[0].find("too far apart"), std::string::npos) << reply.strings[0];
}

// Decoded sample values prove the mix actually sums both tracks sample-accurately: two identical in-phase tones double
// the steady-state RMS of one track, and two equal opposite-phase tones cancel to near silence.
TEST_F(AgentSegmentAudioGridTest, AMixSumsBothTracksSampleAccurately) {
    PcmTrack positive;
    positive.tone_hz = 1000.0;
    positive.amplitude = 0.25;
    PcmTrack negative;
    negative.tone_hz = 1000.0;
    negative.amplitude = -0.25;

    std::vector<float> single_samples;
    ASSERT_TRUE(WriteRecording(recording_, {positive}));
    ASSERT_TRUE(DecodeAudioSamples(Segment(0, 4, 0), Segment(2, 4, 0), base_ / "single.mp4", single_samples));
    const SteadyStateStats single = MeasureSteadyState(single_samples);
    ASSERT_GT(single.rms, 0.14);
    ASSERT_LT(single.rms, 0.21);

    std::vector<float> summed_samples;
    ASSERT_TRUE(WriteRecording(recording_, {positive, positive}));
    ASSERT_TRUE(DecodeAudioSamples(Segment(0, 4, -2), Segment(2, 4, -2), base_ / "summed.mp4", summed_samples));
    const SteadyStateStats summed = MeasureSteadyState(summed_samples);
    const double ratio = summed.rms / single.rms;
    EXPECT_GT(ratio, 1.85) << "mixing two identical in-phase tracks should double amplitude (single=" << single.rms
                           << ", summed=" << summed.rms << ")";
    EXPECT_LT(ratio, 2.15);

    std::vector<float> cancelled_samples;
    ASSERT_TRUE(WriteRecording(recording_, {positive, negative}));
    ASSERT_TRUE(
        DecodeAudioSamples(Segment(0, 4, -2), Segment(2, 4, -2), base_ / "cancelled.mp4", cancelled_samples));
    const SteadyStateStats cancelled = MeasureSteadyState(cancelled_samples);
    EXPECT_LT(cancelled.rms, 0.02)
        << "equal opposite-phase tracks must cancel when sample-aligned (rms=" << cancelled.rms << ")";
}

// Two loud in-phase tracks whose sum exceeds +/-1.0 clip cleanly at full scale instead of wrapping in sign (which
// would introduce +/-2.0 sample-to-sample jumps).
TEST_F(AgentSegmentAudioGridTest, AMixClipsFullScaleTracksInsteadOfWrapping) {
    PcmTrack loud;
    loud.tone_hz = 500.0;
    loud.amplitude = 0.80;
    ASSERT_TRUE(WriteRecording(recording_, {loud, loud}));
    std::vector<float> clipped_samples;
    ASSERT_TRUE(DecodeAudioSamples(Segment(0, 4, -2), Segment(2, 4, -2), base_ / "clipped.mp4", clipped_samples));
    const SteadyStateStats clipped = MeasureSteadyState(clipped_samples);
    EXPECT_GT(clipped.rms, 0.75) << "clamped full-scale wave keeps high RMS";
    EXPECT_LE(clipped.peak, 1.15f) << "AAC-decoded clipped peaks stay near full scale";
    EXPECT_LT(clipped.max_delta, 0.35f)
        << "smooth clamping has small step deltas; integer wraparound would jump by ~2.0";
}

}  // namespace

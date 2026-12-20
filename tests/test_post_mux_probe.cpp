// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The check of a finished recording must name the end a decoder reaches, in every container: an MP4 states its length
// without codec padding, an MKV with it, and taking the padding off twice called exact files 32 ms short.
#include <gtest/gtest.h>

#include "mediaengine/mux/post_mux_probe.h"
#include "scoped_test_directory.h"
#include "tests/recording_fixture.h"

namespace {

using ce::config::Mp4Mode;
using ce::mux::PostMuxProbeControl;
using ce::mux::ReadRecordingEnds;
using ce::mux::RecordingEnds;
using namespace ce::test::recording;

::testing::AssertionResult WriteRecording(const std::filesystem::path& path, const char* muxer, Mp4Mode mode,
                                          const std::vector<const char*>& audio) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, muxer, Utf8(path).c_str()) < 0)
        return ::testing::AssertionFailure() << "no muxer";
    const std::unique_ptr<AVFormatContext, decltype(&avformat_free_context)> owner(format, &avformat_free_context);
    std::vector<EncodedTrack> tracks(audio.size());
    std::string skip;
    for (size_t i = 0; i < audio.size(); ++i) {
        if (!EncodeTrack(format, {audio[i], 7.3}, &tracks[i], &skip))
            return ::testing::AssertionFailure() << skip;
        FinishAudioTrack(&tracks[i]);
    }
    ce::media::RequireMicrosecondMatroskaTimestampPrecision(format);
    if (!ce::media::ApplyCrashSafeMuxing(format, mode) ||
        avio_open(&format->pb, Utf8(path).c_str(), AVIO_FLAG_WRITE) < 0)
        return ::testing::AssertionFailure() << "cannot open";
    bool written = avformat_write_header(format, nullptr) >= 0;
    for (AVPacket* packet : InterleaveForMuxer(tracks))
        written = written && av_interleaved_write_frame(format, packet) >= 0;
    written = written && av_write_trailer(format) >= 0;
    avio_closep(&format->pb);
    return written ? ::testing::AssertionSuccess() : ::testing::AssertionFailure() << "cannot write";
}

// The end of the last sample a decoder hands out, per track.
std::vector<int64_t> DecodedEndsUs(const std::filesystem::path& path) {
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, Utf8(path).c_str(), nullptr, nullptr) < 0)
        return {};
    avformat_find_stream_info(input, nullptr);
    std::vector<int64_t> ends(input->nb_streams, 0);
    std::vector<std::unique_ptr<AVCodecContext, CodecDeleter>> decoders(input->nb_streams);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVCodecParameters* parameters = input->streams[i]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
        decoders[i].reset(avcodec_alloc_context3(codec));
        avcodec_parameters_to_context(decoders[i].get(), parameters);
        decoders[i]->pkt_timebase = input->streams[i]->time_base;
        EXPECT_GE(avcodec_open2(decoders[i].get(), codec, nullptr), 0);
    }
    const std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    const auto decode = [&](size_t track, const AVPacket* packet) {
        avcodec_send_packet(decoders[track].get(), packet);
        while (avcodec_receive_frame(decoders[track].get(), frame.get()) >= 0) {
            const int64_t startUs = av_rescale_q(frame->pts, input->streams[track]->time_base, AVRational{1, 1000000});
            ends[track] = std::max(ends[track], startUs + av_rescale(frame->nb_samples, 1000000, kSampleRate));
            av_frame_unref(frame.get());
        }
    };
    const PacketPtr packet(av_packet_alloc());
    while (av_read_frame(input, packet.get()) >= 0) {
        decode(static_cast<size_t>(packet->stream_index), packet.get());
        av_packet_unref(packet.get());
    }
    for (size_t i = 0; i < ends.size(); ++i)
        decode(i, nullptr);
    decoders.clear();
    avformat_close_input(&input);
    return ends;
}

TEST(PostMuxProbeTest, EveryAudioTrackEndsWhereADecoderEndsIt) {
    const std::vector<const char*> mp4Audio = {"aac", "alac", "flac", "libopus", "pcm_s16le", "pcm_s24le"};
    const std::vector<const char*> movAudio = {"aac", "alac", "pcm_s16le", "pcm_s24le", "pcm_f32le"};
    const struct {
        const char* muxer;
        Mp4Mode mode;
        std::vector<const char*> audio;
    } cases[] = {{"mp4", Mp4Mode::kHybrid, mp4Audio},     {"mp4", Mp4Mode::kRegular, mp4Audio},
                 {"mp4", Mp4Mode::kFragmented, mp4Audio}, {"mov", Mp4Mode::kHybrid, movAudio},
                 {"mov", Mp4Mode::kRegular, movAudio},    {"matroska", Mp4Mode::kHybrid, mp4Audio}};
    ce::test_support::ScopedTestDirectory directory("post_mux_probe");
    for (const auto& entry : cases) {
        SCOPED_TRACE(std::string(entry.muxer) + " " + ce::config::Mp4ModeName(entry.mode));
        const std::filesystem::path path = directory.path() / "recording.bin";
        ASSERT_TRUE(WriteRecording(path, entry.muxer, entry.mode, entry.audio));
        const std::vector<int64_t> expected = DecodedEndsUs(path);
        RecordingEnds ends;
        ASSERT_TRUE(ReadRecordingEnds(Utf8(path), nullptr, &ends, 7300000)) << ends.note;
        EXPECT_TRUE(ends.tailRead) << ends.note;
        ASSERT_EQ(ends.tracks.size(), entry.audio.size());
        ASSERT_EQ(expected.size(), entry.audio.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            EXPECT_GT(expected[i], 7000000) << entry.audio[i];
            EXPECT_NEAR(ends.tracks[i].endUs, expected[i], ends.tracks[i].toleranceUs)
                << entry.audio[i] << " stated=" << ends.tracks[i].statedEndUs
                << " initial=" << ends.tracks[i].initialPaddingSamples
                << " terminal=" << ends.tracks[i].terminalPaddingSamples;
            EXPECT_LE(ends.tracks[i].toleranceUs, 21);
        }
    }
}

TEST(PostMuxProbeTest, AnUnreadableOrCancelledProbeClaimsNothing) {
    ce::test_support::ScopedTestDirectory directory("post_mux_probe");
    const std::filesystem::path path = directory.path() / "recording.mp4";
    RecordingEnds ends;
    EXPECT_FALSE(ReadRecordingEnds(Utf8(path), nullptr, &ends));
    EXPECT_FALSE(ends.note.empty());

    ASSERT_TRUE(WriteRecording(path, "mp4", Mp4Mode::kHybrid, {"aac"}));
    PostMuxProbeControl control;
    control.cancel = true;
    EXPECT_FALSE(ReadRecordingEnds(Utf8(path), &control, &ends));
    EXPECT_TRUE(ends.tracks.empty());
    EXPECT_FALSE(ends.tailRead);
}

}  // namespace

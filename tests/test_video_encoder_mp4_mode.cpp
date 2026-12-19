// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// [Output] mp4_mode through the recording's own writer: VideoEncoder opens the file, its writer thread muxes the
// packets, and Stop() finishes and publishes it. What the file then is must be what the setting promises.
#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <string>

#include "mediaengine/engine/mediaengine_instance.h"
#include "scoped_test_directory.h"
#include "test_config_shared.h"
#include "tests/recording_fixture.h"
#include "video_encoder_test_access.h"

namespace {

using ce::config::Mp4Mode;

VideoConfig ConfigFor(const std::filesystem::path& outputDirectory, const char* container, const char* mode) {
    const std::filesystem::path path = outputDirectory / "video_encoder_mp4_mode.ini";
    WriteTextFile(path.string(), std::string("[Video]\nfps=60\n[Output]\ncontainer=") + container +
                                     "\nmp4_mode=" + mode + "\n");
    AppConfig config;
    LoadConfig(path.string(), config);
    std::filesystem::remove(path);
    config.video.outputDir = outputDirectory.string();
    return config.video;
}

// Three seconds of packets the muxer takes as they are (MJPEG), so no encoder and no GPU is involved.
std::string RecordAndPublish(const VideoConfig& config) {
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    EXPECT_TRUE(encoder.Init(config, 64, 32, config.fps, [](AVPacket*) {}));
    EXPECT_TRUE(encoder.Start());
    AVFormatContext* format = VideoEncoderTestAccess::FormatContext(encoder);
    AVCodecContext* codec = VideoEncoderTestAccess::CodecContext(encoder);
    if (!format || !codec)
        return {};
    codec->time_base = {1, 60};
    codec->framerate = {60, 1};
    AVStream* stream = avformat_new_stream(format, nullptr);
    stream->time_base = {1, 60};
    stream->avg_frame_rate = {60, 1};
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = AV_CODEC_ID_MJPEG;
    stream->codecpar->format = AV_PIX_FMT_YUVJ420P;
    stream->codecpar->width = 64;
    stream->codecpar->height = 32;
    VideoEncoderTestAccess::SetStream(encoder, stream);
    EXPECT_TRUE(VideoEncoderTestAccess::OpenOutputAndWriteHeader(encoder));
    for (int frame = 0; frame < 180; ++frame) {
        ce::test::recording::PacketPtr packet(av_packet_alloc());
        av_new_packet(packet.get(), 2000);
        std::memset(packet->data, frame, 2000);
        packet->stream_index = stream->index;
        packet->pts = frame;
        packet->dts = frame;
        packet->duration = 1;
        packet->flags |= AV_PKT_FLAG_KEY;
        encoder.WriteFrame(packet.get());
    }
    encoder.Stop();
    EXPECT_TRUE(encoder.WasLastOutputPublished());
    return encoder.PublishedOutputPath();
}

TEST(VideoEncoderMp4ModeTest, TheFinishedRecordingIsWhatTheSettingPromises) {
    const struct {
        const char* container;
        const char* mode;
        const char* boxes;
        bool fragments;
    } cases[] = {
        {"mp4", "hybrid", "ftyp free mdat moov", false},   {"mp4", "regular", "ftyp free mdat moov", false},
        {"mp4", "fragmented", "ftyp moov moof mdat", true}, {"mov", "hybrid", "ftyp wide mdat moov", false},
        {"mov", "regular", "ftyp wide mdat moov", false},
    };
    for (const auto& entry : cases) {
        SCOPED_TRACE(std::string(entry.container) + " " + entry.mode);
        ce::test_support::ScopedTestDirectory directory("video_encoder_mp4_mode");
        const std::string published = RecordAndPublish(ConfigFor(directory.path(), entry.container, entry.mode));
        ASSERT_FALSE(published.empty());
        const ce::test::recording::Bytes file = ce::test::recording::ReadBytes(published);
        const std::string boxes = ce::test::recording::BoxTypes(file);
        EXPECT_EQ(boxes.rfind(entry.boxes, 0), 0u) << boxes;
        if (!entry.fragments)
            EXPECT_EQ(boxes, entry.boxes);
        // Hybrid wrote fragments on the way: their index boxes are still inside the media box. Regular never did.
        const std::string text(file.begin(), file.end());
        EXPECT_EQ(text.find("moof") != std::string::npos, std::string(entry.mode) != "regular");

        int64_t durationUs = 0;
        bool seekable = false;
        const auto ends = ce::test::recording::TrackEnds(published, &durationUs, &seekable);
        ASSERT_EQ(ends.size(), 1u);
        EXPECT_EQ(ends[0].endUs, 3000000);
        EXPECT_TRUE(seekable);
    }
}

}  // namespace

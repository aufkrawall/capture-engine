// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What a recording calls its audio tracks, and that a player can read it back from the file.

#include <gtest/gtest.h>

extern "C" {
#include <libavformat/avformat.h>
}

#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "mediaengine/audio/track_titles.h"
#include "mediaengine/mux/track_title.h"
#include "tests/scoped_test_directory.h"

namespace {

AudioConfig Source(AudioConfig::SourceType type, const char* selector, std::vector<int> tracks) {
    AudioConfig source;
    source.enabled = true;
    source.sourceType = type;
    (type == AudioConfig::AppAudio ? source.processName : source.device) = selector;
    source.tracks = std::move(tracks);
    return source;
}

using Titles = std::map<int, std::string>;

Titles TitlesOf(const std::vector<AudioConfig>& sources) {
    const std::map<std::string, std::string> connected = {{"{id-1}", "Headphones (Anna's AirPods)"},
                                                          {"USB Mic", "Microphone (2- USB Mic)"},
                                                          {"TV (HDMI)", "TV (HDMI)"}};
    return ce::audio::TrackTitles(ce::audio::PlanAudioRoutes(sources), sources, [&](const AudioConfig& source) {
        const auto found = connected.find(source.device);
        return found == connected.end() ? std::string() : found->second;
    });
}

constexpr auto kOutput = AudioConfig::SystemAudio;
constexpr auto kMicrophone = AudioConfig::Microphone;
constexpr auto kProgram = AudioConfig::AppAudio;

TEST(TrackTitlesTest, ATrackIsCalledAfterWhatItRecords) {
    EXPECT_EQ(TitlesOf({Source(kOutput, "", {1}), Source(kMicrophone, "", {2}),
                        Source(kOutput, "communications", {11}), Source(kProgram, "C:\\Games\\Witcher3.EXE", {3})}),
              (Titles{{1, "System audio"}, {2, "Microphone"}, {3, "Witcher3"}, {11, "Communications audio"}}));
    EXPECT_EQ(TitlesOf({Source(kOutput, "", {1}), Source(kMicrophone, "", {1, 2}), Source(kProgram, "a.exe", {1})}),
              (Titles{{1, "System audio + Microphone + a"}, {2, "Microphone"}}))
        << "a mixed track names its parts";
}

TEST(TrackTitlesTest, ADeviceIsNamedWithoutWhoseItIs) {
    EXPECT_EQ(TitlesOf({Source(kOutput, "{id-1}", {1}), Source(kMicrophone, "USB Mic", {2}),
                        Source(kOutput, "Speakers (Old Card)", {3}), Source(kOutput, "{gone}", {4}),
                        Source(kMicrophone, "{gone}", {5})}),
              (Titles{{1, "Headphones"}, {2, "Microphone"}, {3, "Speakers"}, {4, "Output device"}, {5, "Microphone 2"}}))
        << "what stands in brackets can be a person's name, and an id says nothing";
    EXPECT_EQ(ce::audio::EndpointDescription("(odd)"), "(odd)");
    EXPECT_EQ(ce::audio::EndpointDescription("Line In"), "Line In");
}

TEST(TrackTitlesTest, TracksOfOneNameAreNumberedAndManyProgramsAreNotListed) {
    EXPECT_EQ(TitlesOf({Source(kMicrophone, "USB Mic", {1}), Source(kMicrophone, "Microphone (Desk)", {2, 3}),
                        Source(kMicrophone, "{gone}", {1})}),
              (Titles{{1, "Microphone"}, {2, "Microphone 2"}, {3, "Microphone 3"}}));
    EXPECT_EQ(TitlesOf({Source(kProgram, "a.exe", {3}), Source(kProgram, "b.exe", {3}), Source(kOutput, "", {3})}),
              (Titles{{3, "System audio + a + b"}}));
    EXPECT_EQ(TitlesOf({Source(kProgram, "a.exe", {3}), Source(kProgram, "b.exe", {3}), Source(kProgram, "c.exe", {3})}),
              (Titles{{3, "Application audio"}}))
        << "only the ones that run are recorded, and the title cannot know which";
    EXPECT_EQ(TitlesOf({Source(kProgram, "", {4})}), (Titles{{4, "Application audio"}}));
    EXPECT_TRUE(TitlesOf({}).empty());
}

// Writes one second of silence on two titled tracks and answers the titles a demuxer reads, "title|handler_name" each.
std::vector<std::string> ReadBack(const std::filesystem::path& path, const char* muxer) {
    std::vector<std::string> read;
    const std::string name = path.string();
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, muxer, name.c_str()) < 0)
        return read;
    for (const char* title : {"System audio", "Mikrofon \xC3\xBC"}) {
        AVStream* stream = avformat_new_stream(format, nullptr);
        stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        stream->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        stream->codecpar->sample_rate = 48000;
        stream->codecpar->format = AV_SAMPLE_FMT_S16;
        stream->codecpar->bits_per_coded_sample = 16;
        stream->codecpar->block_align = 4;
        av_channel_layout_default(&stream->codecpar->ch_layout, 2);
        stream->time_base = AVRational{1, 48000};
        ce::mux::SetTrackTitle(format, stream, title);
    }
    if (avio_open(&format->pb, name.c_str(), AVIO_FLAG_WRITE) < 0 || avformat_write_header(format, nullptr) < 0) {
        avio_closep(&format->pb);
        avformat_free_context(format);
        return read;
    }
    for (int index = 0; index < 2; ++index) {
        AVPacket* packet = av_packet_alloc();
        av_new_packet(packet, 4800 * 4);
        std::memset(packet->data, 0, static_cast<size_t>(packet->size));
        packet->stream_index = index;
        packet->pts = packet->dts = 0;
        packet->duration = av_rescale_q(4800, AVRational{1, 48000}, format->streams[index]->time_base);
        av_interleaved_write_frame(format, packet);
        av_packet_free(&packet);
    }
    av_write_trailer(format);
    avio_closep(&format->pb);
    avformat_free_context(format);

    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, name.c_str(), nullptr, nullptr) < 0)
        return read;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        std::string line;
        for (const char* key : {"title", "handler_name"}) {
            const AVDictionaryEntry* entry = av_dict_get(input->streams[index]->metadata, key, nullptr, 0);
            line += std::string(line.empty() ? "" : "|") + (entry ? entry->value : "-");
        }
        read.push_back(line);
    }
    avformat_close_input(&input);
    return read;
}

TEST(TrackTitlesTest, EveryContainerGivesTheTitleBack) {
    const ce::test_support::ScopedTestDirectory directory("track_titles");
    EXPECT_EQ(ReadBack(directory.path() / "a.mkv", "matroska"),
              (std::vector<std::string>{"System audio|-", "Mikrofon \xC3\xBC|-"}));
    for (const char* muxer : {"mp4", "mov"}) {
        EXPECT_EQ(ReadBack(directory.path() / (std::string("a.") + muxer), muxer),
                  (std::vector<std::string>{"-|System audio", "-|Mikrofon \xC3\xBC"}))
            << muxer << ": a title alone would be lost";
    }
}

}  // namespace

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Audio-only recordings from start to finished file, with the engine's own worker thread and simulated devices
// (audio_device_simulation.h).

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio_device_simulation.h"
#include "hang_limit.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {

using namespace ce::audio_sim;

struct TemporaryDirectory {
    TemporaryDirectory() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("ce_audio_only_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++counter));
        std::filesystem::create_directories(path);
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::vector<std::filesystem::path> Files() const {
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(path))
            files.push_back(entry.path());
        return files;
    }
    std::filesystem::path path;
};

struct DecodedTrack {
    int rate = 0;
    int64_t samples = 0;
};

// What a player gets out of every track, priming and end padding removed as the file says.
std::vector<DecodedTrack> Decode(const std::filesystem::path& file) {
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, file.string().c_str(), nullptr, nullptr) < 0) {
        ADD_FAILURE() << "cannot open " << file.filename();
        return {};
    }
    EXPECT_GE(avformat_find_stream_info(input, nullptr), 0);
    std::vector<DecodedTrack> tracks(input->nb_streams);
    std::vector<AVCodecContext*> decoders(input->nb_streams, nullptr);
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        const AVCodecParameters* parameters = input->streams[index]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
        decoders[index] = avcodec_alloc_context3(codec);
        EXPECT_GE(avcodec_parameters_to_context(decoders[index], parameters), 0);
        decoders[index]->pkt_timebase = input->streams[index]->time_base;
        EXPECT_GE(avcodec_open2(decoders[index], codec, nullptr), 0) << avcodec_get_name(parameters->codec_id);
    }
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    const auto receive = [&](unsigned index) {
        while (avcodec_receive_frame(decoders[index], frame) >= 0) {
            tracks[index].rate = frame->sample_rate;
            tracks[index].samples += frame->nb_samples;
            av_frame_unref(frame);
        }
    };
    while (av_read_frame(input, packet) >= 0) {
        const auto index = static_cast<unsigned>(packet->stream_index);
        EXPECT_GE(avcodec_send_packet(decoders[index], packet), 0);
        av_packet_unref(packet);
        receive(index);
    }
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        avcodec_send_packet(decoders[index], nullptr);
        receive(index);
        avcodec_free_context(&decoders[index]);
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    avformat_close_input(&input);
    return tracks;
}

struct Recorder {
    Recorder(const std::filesystem::path& directory, std::vector<AudioConfig> sources, std::vector<Device> devices) {
        auto simulated = std::make_unique<Machine>();
        machine = simulated.get();
        for (Device& device : devices)
            machine->Add(std::move(device));
        instance.audioBackend = std::move(simulated);
        instance.runAudioAside = [](const std::function<void()>& task) { task(); };
        config.video.outputDir = directory.string();
        config.audioSources = std::move(sources);
        engine = std::make_unique<MediaEngine>(instance);
        engine->SetAudioOnly(true);
        initialized = engine->Init(&config);
    }
    // Lets the engine's worker record this much of every track.
    void Record(int64_t samples) {
        const auto started = std::chrono::steady_clock::now();
        while (MediaEngineAudioTestAccess::Recorded(*engine) < samples) {
            ASSERT_LT(std::chrono::steady_clock::now() - started, ce::test_support::kHangLimit);
            std::this_thread::yield();
        }
    }

    Machine* machine = nullptr;
    MediaEngineInstance instance;
    AppConfig config;
    std::unique_ptr<MediaEngine> engine;
    bool initialized = false;
};

AudioConfig WithFormat(AudioConfig source, const std::string& codec, const std::string& rate) {
    source.codec = codec;
    source.sampleRate = rate;
    if (codec != "pcm")
        source.bitDepth = "16";
    return source;
}

// The tracks used to be made equal by comparing how many samples their encoders had submitted: a 96 kHz track was taken
// for twice as long as a 48 kHz one, and what AAC, Opus and FLAC still held back for a full frame did not count.
TEST(AudioOnlyRecordingTest, TracksOfEveryCodecAndRateEndTogether) {
    TemporaryDirectory directory;
    std::vector<AudioConfig> sources;
    std::vector<Device> devices;
    const std::vector<std::pair<const char*, const char*>> formats = {
        {"pcm", "48000"}, {"pcm", "96000"}, {"pcm", "44100"}, {"alac", "48000"},
        {"flac", "96000"}, {"aac", "48000"}, {"opus", "48000"}};
    for (size_t index = 0; index < formats.size(); ++index) {
        const std::string device = "output " + std::to_string(index);
        devices.push_back({.id = device});
        sources.push_back(
            WithFormat(Output(device, {static_cast<int>(index) + 1}), formats[index].first, formats[index].second));
    }
    Recorder recorder(directory.path, std::move(sources), std::move(devices));
    ASSERT_TRUE(recorder.initialized);
    ASSERT_TRUE(recorder.engine->StartRecording());
    recorder.Record(kRate / 4);
    ASSERT_TRUE(recorder.engine->StopRecording(false));

    const auto files = directory.Files();
    ASSERT_EQ(files.size(), 1u);
    const auto tracks = Decode(files.front());
    ASSERT_EQ(tracks.size(), formats.size());
    ASSERT_GE(tracks.front().samples, kRate / 4);
    const double seconds = static_cast<double>(tracks.front().samples) / tracks.front().rate;
    for (size_t index = 0; index < tracks.size(); ++index) {
        SCOPED_TRACE(::testing::Message() << formats[index].first << " " << formats[index].second);
        EXPECT_EQ(tracks[index].rate, std::stoi(formats[index].second));
        EXPECT_NEAR(static_cast<double>(tracks[index].samples), seconds * tracks[index].rate, 1.0);
    }
}

TEST(AudioOnlyRecordingTest, WithoutASingleCaptureNothingIsRecordedAndNothingStaysBehind) {
    TemporaryDirectory directory;
    Recorder recorder(directory.path, {Output("speakers", {1}), WithFormat(Input("mic", {2}), "opus", "48000")},
                      {{.id = "speakers"}, {.id = "mic", .input = true, .channels = 1}});
    ASSERT_TRUE(recorder.initialized);
    recorder.machine->refused = {"speakers", "mic"};
    EXPECT_FALSE(recorder.engine->StartRecording());
    EXPECT_TRUE(directory.Files().empty());
    EXPECT_FALSE(recorder.engine->StopRecording(false)) << "nothing is running";
}

TEST(AudioOnlyRecordingTest, OneMissingCaptureOfTwoIsRecordedAndReported) {
    for (const bool refuse : {false, true}) {
        SCOPED_TRACE(refuse);
        TemporaryDirectory directory;
        Recorder recorder(directory.path, {Output("speakers", {1}), Input("mic", {2})},
                          {{.id = "speakers"}, {.id = "mic", .input = true, .channels = 1}});
        ASSERT_TRUE(recorder.initialized);
        if (refuse)
            recorder.machine->refused = {"mic"};
        ASSERT_TRUE(recorder.engine->StartRecording());
        ASSERT_TRUE(recorder.engine->StopRecording(false));
        EXPECT_EQ(directory.Files().size(), 1u);
        EXPECT_EQ(recorder.engine->GetLastOutputDegradedFlags() != 0, refuse);
    }
}

}  // namespace

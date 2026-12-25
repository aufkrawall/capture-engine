// A whole recording through VideoEncoder on the real GPU: conversion on CE's device, the encoder thread with its queue
// (encoder_submit_queue.h), AV1 repeats without an encode, the writer. Whatever the threads do, the file must hold every
// output slot exactly once and in order. Skips without an NVENC GPU that supports the codec.
#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/engine/mediaengine_handles.h"
#include "mediaengine/engine/mediaengine_instance.h"
#include "scoped_test_directory.h"
#include "test_config_shared.h"
#include "tests/recording_fixture.h"
#include "video_encoder_test_access.h"

namespace {

using Texture = ce::ComGuard<ID3D11Texture2D>;

struct Source {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    std::vector<Texture> pictures;
    UINT width = 0;
    UINT height = 0;

    bool Create(UINT pictureWidth, UINT pictureHeight, size_t count) {
        width = pictureWidth;
        height = pictureHeight;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, device.addressof(), nullptr, context.addressof())))
            return false;
        ce::ComGuard<ID3D10Multithread> multithread;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(multithread.addressof()))))
            multithread->SetMultithreadProtected(TRUE);
        // A gradient that moves by a few pixels per picture, with noise in one half.
        std::mt19937 random(1);
        std::vector<uint32_t> noise(static_cast<size_t>(width) * height);
        for (uint32_t& value : noise)
            value = random() & 0x3f3f3f;
        std::vector<uint32_t> pixels(noise.size());
        for (size_t index = 0; index < count; ++index) {
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const size_t at = static_cast<size_t>(y) * width + x;
                    const uint32_t shade = (x + static_cast<UINT>(index) * 6 + y) & 0x7f;
                    pixels[at] = 0xff000000u + shade * 0x010101u +
                                 (x < width / 2 ? noise[(at + index * 6) % noise.size()] : 0u);
                }
            }
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            const D3D11_SUBRESOURCE_DATA data = {pixels.data(), width * 4, 0};
            Texture texture;
            if (FAILED(device->CreateTexture2D(&desc, &data, texture.addressof())))
                return false;
            pictures.push_back(std::move(texture));
        }
        return true;
    }
};

VideoConfig ConfigFor(const std::filesystem::path& outputDirectory, const std::string& ini) {
    const std::filesystem::path path = outputDirectory / "nvenc_recording.ini";
    WriteTextFile(path.string(), ini);
    AppConfig config;
    LoadConfig(path.string(), config);
    std::filesystem::remove(path);
    config.video.outputDir = outputDirectory.string();
    return config.video;
}

struct VideoTrack {
    std::vector<int64_t> slots;  // presentation order
    size_t bytes = 0;
};

VideoTrack ReadVideo(const std::string& path, int fps) {
    VideoTrack track;
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0)
        return track;
    avformat_find_stream_info(format, nullptr);
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(format, packet) == 0) {
        const AVStream* stream = format->streams[packet->stream_index];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            track.slots.push_back(av_rescale_q_rnd(packet->pts, stream->time_base, {1, fps}, AV_ROUND_NEAR_INF));
            track.bytes += static_cast<size_t>(packet->size);
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&format);
    std::sort(track.slots.begin(), track.slots.end());
    return track;
}

constexpr int kFps = 120;

int64_t SlotUs(int64_t slot) {
    return slot * 1'000'000 / kFps;
}

// The engine's log of one recording, from every thread that works for it.
class EngineLog {
public:
    bool Contains(const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_.find(text) != std::string::npos;
    }
    size_t Count(const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t count = 0;
        for (size_t at = text_.find(text); at != std::string::npos; at = text_.find(text, at + text.size()))
            ++count;
        return count;
    }
    std::string Text() {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

private:
    static void Append(void* context, const char* line) {
        auto* log = static_cast<EngineLog*>(context);
        std::lock_guard<std::mutex> lock(log->mutex_);
        log->text_ += std::string(line) + "\n";
    }
    std::mutex mutex_;
    std::string text_;
    MediaEngineLogRouteScope scope_{MediaEngineLogRoute{&EngineLog::Append, this}};
};

// Whether this GPU has the encoder at all; a failure past this point is ours.
bool EncoderOpens(const char* name) {
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    AVCodecContext* context = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!context)
        return false;
    context->width = 640;
    context->height = 360;
    context->time_base = {1, 60};
    context->framerate = {60, 1};
    context->pix_fmt = AV_PIX_FMT_NV12;
    const bool opens = avcodec_open2(context, codec, nullptr) >= 0;
    avcodec_free_context(&context);
    return opens;
}

struct Case {
    const char* name;
    const char* encoder;
    const char* video;
    const char* nvenc;
    bool repeats;  // every third slot has no new picture
};

class NvencRecordingTest : public testing::TestWithParam<Case> {};

TEST_P(NvencRecordingTest, HoldsEveryOutputSlotExactlyOnce) {
    if (!EncoderOpens(GetParam().encoder))
        GTEST_SKIP() << GetParam().encoder << " unavailable on this GPU";
    EngineLog log;
    Source source;
    ASSERT_TRUE(source.Create(1280, 720, 6));
    ce::test_support::ScopedTestDirectory directory("nvenc_recording");
    const VideoConfig config =
        ConfigFor(directory.path(), std::string("[Video]\nfps=120\nbitrate=20Mbps\nmax_bitrate=40Mbps\nencoder=") +
                                        GetParam().encoder + "\n" + GetParam().video + "[NVENC]\n" + GetParam().nvenc + "[Output]\ncontainer=mkv\n");
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    ASSERT_TRUE(encoder.Init(config, 0, 0, kFps, [&](AVPacket* packet) { encoder.WriteFrame(packet); }));
    ASSERT_TRUE(encoder.Start()) << log.Text();
    ASSERT_TRUE(encoder.PrepareFrameD3D11(source.pictures[0].get(), source.width, source.height, false)) << log.Text();
    // As fast as the encoder takes them: the queue fills and blocks on the way.
    constexpr int64_t kSlots = 360;
    for (int64_t slot = 0; slot < kSlots; ++slot) {
        const bool repeat = GetParam().repeats && slot % 3 == 2;
        const bool accepted =
            repeat ? encoder.RepeatLastFrame(SlotUs(slot), true)
                   : encoder.EncodeFrameD3D11(source.pictures[static_cast<size_t>(slot) % source.pictures.size()].get(),
                                              SlotUs(slot), source.width, source.height, false, 0, 0, true);
        ASSERT_TRUE(accepted) << "slot " << slot << "\n" << log.Text();
    }
    encoder.Stop();
    EXPECT_EQ(encoder.GetEncoderInFlightFrames(), 0u);
    ASSERT_TRUE(encoder.WasLastOutputPublished()) << log.Text();
    const std::string nvenc = GetParam().nvenc;
    EXPECT_FALSE(log.Contains("WARNING: Unused encoder option")) << log.Text();
    if (nvenc.find("_aq=true") != std::string::npos) {
        // Every frame, not most of them: a readback right after the fence must not be refused.
        EXPECT_TRUE(log.Contains("[OwnRateWork] CE computes the block QPs")) << log.Text();
        EXPECT_TRUE(log.Contains("[OwnRateWork] 360 of 360 frames carried")) << log.Text();
    }
    if (nvenc.find("lookahead=") != std::string::npos)
        EXPECT_TRUE(log.Contains(nvenc.find("lookahead=2\n") != std::string::npos ? "lookahead=2, " : "lookahead=4, "))
            << log.Text();
    EXPECT_FALSE(log.Contains("[OwnRateWork] Motion search:") && !log.Contains(" 0 failed")) << log.Text();
    if (nvenc.find("multipass=qres") != std::string::npos) {
        // A repeat shows a picture that was measured already, and the first one has none before it.
        EXPECT_TRUE(log.Contains(GetParam().repeats ? "Motion search: 239 frames, 0 failed" : "Motion search: 359 frames, 0 failed"))
            << log.Text();
    }
    if (std::string(GetParam().video).find("b_frames=") != std::string::npos)
        EXPECT_TRUE(log.Contains("B-frames are put into coding order by FFmpeg")) << log.Text();
    EXPECT_FALSE(encoder.WasLastOutputDegraded()) << log.Text();
    EXPECT_FALSE(log.Contains("non-monotonic packet")) << log.Text();
    // Its lines go where the recording's log goes.
    EXPECT_TRUE(log.Contains("[EncoderQueue] Encoder thread started"));
    const VideoTrack video = ReadVideo(encoder.PublishedOutputPath(), kFps);
    ASSERT_EQ(video.slots.size(), static_cast<size_t>(kSlots));
    for (int64_t slot = 0; slot < kSlots; ++slot)
        ASSERT_EQ(video.slots[static_cast<size_t>(slot)], slot);
}

INSTANTIATE_TEST_SUITE_P(
    Configs, NvencRecordingTest,
    testing::Values(Case{"Av1", "av1_nvenc", "", "", false},
                    Case{"Av1Repeats", "av1_nvenc", "", "", true},
                    Case{"Av1TenBitLookaheadBFrames", "av1_nvenc", "bit_depth=10\nb_frames=2\n", "lookahead=20\n",
                         true},
                    Case{"Av1OwnAq", "av1_nvenc", "bit_depth=10\n", "spatial_aq=true\nlookahead=20\n", false},
                    Case{"HevcOwnAq", "hevc_nvenc", "", "spatial_aq=true\naq_strength=15\n", false},
                    Case{"H264OwnAq", "h264_nvenc", "", "spatial_aq=true\n", false},
                    Case{"Av1OwnEverything", "av1_nvenc", "bit_depth=10\nb_frames=4\n",
                         "spatial_aq=true\ntemporal_aq=true\nmultipass=qres\nlookahead=20\nb_ref_mode=middle\n", true},
                    Case{"HevcOwnEverything", "hevc_nvenc", "b_frames=3\n",
                         "spatial_aq=true\ntemporal_aq=true\nmultipass=qres\n", true},
                    Case{"H264OwnEverything", "h264_nvenc", "b_frames=2\n",
                         "spatial_aq=true\ntemporal_aq=true\nmultipass=qres\n", true},
                    Case{"Av1LookaheadAlone", "av1_nvenc", "", "lookahead=auto\n", true},
                    Case{"HevcLookaheadCq", "hevc_nvenc", "rate_control=cq\nqp=28\n", "lookahead=2\n", false},
                    Case{"H264LookaheadBFrames", "h264_nvenc", "b_frames=1\n", "lookahead=20\nmultipass=qres\n", true},
                    Case{"Av1FirstPassAlone", "av1_nvenc", "rate_control=cbr\n", "multipass=qres\n", false},
                    Case{"HevcTemporalAqAlone", "hevc_nvenc", "bit_depth=10\n", "temporal_aq=true\n", false},
                    Case{"HevcRepeats", "hevc_nvenc", "", "", true},
                    Case{"H264Repeats", "h264_nvenc", "", "", true}),
    [](const auto& info) { return std::string(info.param.name); });

// Revert: CE's adaptive quantization raised the QP of 0 (HEVC 13 % smaller, H.264 19 %), and NVENC's own does not open.
TEST(NvencRecordingOpenTest, LosslessStaysLosslessWithAdaptiveQuantization) {
    for (const char* name : {"hevc_nvenc", "h264_nvenc"}) {
        if (!EncoderOpens(name))
            continue;
        Source source;
        ASSERT_TRUE(source.Create(640, 360, 6));
        size_t bytes[2] = {};
        for (const bool aq : {false, true}) {
            EngineLog log;
            ce::test_support::ScopedTestDirectory directory("nvenc_lossless");
            const VideoConfig config = ConfigFor(
                directory.path(), std::string("[Video]\nfps=120\nbitrate=20Mbps\nencoder=") + name +
                                      "\n[NVENC]\ntuning=lossless\n" +
                                      (aq ? "spatial_aq=true\ntemporal_aq=true\n" : "") + "[Output]\ncontainer=mkv\n");
            ASSERT_EQ(config.tuning, "lossless");
            ASSERT_EQ(config.spatialAq, aq);
            MediaEngineInstance instance;
            VideoEncoder encoder(instance);
            ASSERT_TRUE(encoder.Init(config, 0, 0, kFps, [&](AVPacket* packet) { encoder.WriteFrame(packet); }));
            ASSERT_TRUE(encoder.Start()) << log.Text();
            for (int64_t slot = 0; slot < 30; ++slot) {
                ASSERT_TRUE(encoder.EncodeFrameD3D11(source.pictures[static_cast<size_t>(slot) % 6].get(), SlotUs(slot),
                                                     source.width, source.height, false, 0, 0, true))
                    << name << " slot " << slot << "\n" << log.Text();
            }
            encoder.Stop();
            const VideoTrack video = ReadVideo(encoder.PublishedOutputPath(), kFps);
            ASSERT_EQ(video.slots.size(), 30u) << log.Text();
            bytes[aq ? 1 : 0] = video.bytes;
        }
        EXPECT_EQ(bytes[0], bytes[1]) << name;
    }
}

// Revert: the motion search's extra NVENC session took the last one the driver allows and the recording failed.
TEST(NvencRecordingOpenTest, TriesOnceMoreWithoutTheMotionSearch) {
    if (!EncoderOpens("h264_nvenc"))
        GTEST_SKIP() << "h264_nvenc unavailable on this GPU";
    EngineLog log;
    Source source;
    ASSERT_TRUE(source.Create(1280, 720, 1));
    ce::test_support::ScopedTestDirectory directory("nvenc_open_retry");
    // Level 1 is far too low for this picture: an open that fails with and without the motion search.
    const VideoConfig config = ConfigFor(
        directory.path(), "[Video]\nfps=120\nbitrate=20Mbps\nencoder=h264_nvenc\ncustom_options=level=1\n[NVENC]\n"
                          "lookahead=4\n[Output]\ncontainer=mkv\n");
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    ASSERT_TRUE(encoder.Init(config, 0, 0, kFps, [](AVPacket*) {}));
    ASSERT_TRUE(encoder.Start()) << log.Text();
    EXPECT_FALSE(encoder.PrepareFrameD3D11(source.pictures[0].get(), source.width, source.height, false));
    EXPECT_EQ(log.Count("CE compares frames at"), 1u) << log.Text();
    EXPECT_EQ(log.Count("trying once more without it"), 1u) << log.Text();
    EXPECT_EQ(log.Count("Failed to open codec"), 2u) << log.Text();
    encoder.Stop();
}

// Revert: once the motion search was given up for one encoder, encoder=auto opened every other one without it, although the
// first had not opened without it either.
TEST(NvencRecordingOpenTest, AutoGivesTheNextEncoderItsMotionSearchBack) {
    if (!EncoderOpens("h264_nvenc") || !EncoderOpens("hevc_nvenc"))
        GTEST_SKIP() << "needs two NVENC encoders";
    EngineLog log;
    Source source;
    ASSERT_TRUE(source.Create(1280, 720, 1));
    ce::test_support::ScopedTestDirectory directory("nvenc_auto_retry");
    // The probe leaves custom options out, so every candidate is chosen and then fails its real open.
    const VideoConfig config = ConfigFor(
        directory.path(), "[Video]\nfps=120\nbitrate=20Mbps\nencoder=auto\ncustom_options=level=1\n[NVENC]\n"
                          "lookahead=4\n[Output]\ncontainer=mkv\n");
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    ASSERT_TRUE(encoder.Init(config, 0, 0, kFps, [](AVPacket*) {}));
    ASSERT_TRUE(encoder.Start()) << log.Text();
    encoder.PrepareFrameD3D11(source.pictures[0].get(), source.width, source.height, false);
    const size_t retired = log.Count("failed its real open");
    ASSERT_GE(retired, 1u) << log.Text();
    EXPECT_GE(log.Count("CE compares frames at"), 2u) << log.Text();
    EXPECT_GE(log.Count("trying once more without it"), retired) << log.Text();
    encoder.Stop();
}

std::string Environment(const char* name, const char* fallback) {
    char* value = nullptr;
    size_t length = 0;
    const bool found = _dupenv_s(&value, &length, name) == 0 && value;
    std::string text = found ? value : fallback;
    std::free(value);
    return text;
}

int EnvironmentNumber(const char* name, const char* fallback) {
    return static_cast<int>(std::strtol(Environment(name, fallback).c_str(), nullptr, 10));
}

// Not a pass/fail test: how many 4K120 slots CE's encoder path loses while something else fills the GPU. Start the load,
// then: CE_BENCH_NVENC="spatial_aq=true;lookahead=20" CE_BENCH_VIDEO="b_frames=0" CE_BENCH_SECONDS=10
// unit_tests.exe --gtest_also_run_disabled_tests --gtest_filter=*KeepsUpWithTheClockUnderLoad*
TEST(NvencRecordingBenchmark, DISABLED_KeepsUpWithTheClockUnderLoad) {
    // The config reader takes a key's first value, so what the environment sets has to stand before the defaults.
    const auto section = [](const char* name, std::string wanted, const char* defaults) {
        std::replace(wanted.begin(), wanted.end(), ';', '\n');
        return "[" + std::string(name) + "]\n" + wanted + "\n" + defaults;
    };
    const int seconds = std::max(1, EnvironmentNumber("CE_BENCH_SECONDS", "10"));
    // Slower than the recording: the slots between two pictures repeat the last one.
    const int64_t gameFps = std::clamp(EnvironmentNumber("CE_BENCH_GAME_FPS", "120"), 1, kFps);
    Source source;
    ASSERT_TRUE(source.Create(3840, 2160, 12));
    EngineLog log;
    ce::test_support::ScopedTestDirectory directory("nvenc_benchmark");
    const VideoConfig config = ConfigFor(
        directory.path(), section("Video", Environment("CE_BENCH_VIDEO", ""),
                                  "fps=120\nencoder=av1_nvenc\nbit_depth=10\nbitrate=125Mbps\nmax_bitrate=200Mbps\n") +
                              section("NVENC", Environment("CE_BENCH_NVENC", ""), "preset=p5\n") +
                              "[Output]\ncontainer=mkv\n");
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    ASSERT_TRUE(encoder.Init(config, 0, 0, kFps, [&](AVPacket* packet) { encoder.WriteFrame(packet); }));
    ASSERT_TRUE(encoder.Start()) << log.Text();
    ASSERT_TRUE(encoder.PrepareFrameD3D11(source.pictures[0].get(), source.width, source.height, false));

    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    const auto now = [&] {
        LARGE_INTEGER value = {};
        QueryPerformanceCounter(&value);
        return static_cast<double>(value.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    };
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ASSERT_NE(timer, nullptr);
    // The CFR scheduler's slack: a slot this late is gone.
    constexpr double kFrameMs = 1000.0 / kFps;
    constexpr double kSlackMs = 8 * kFrameMs;
    const int64_t slots = static_cast<int64_t>(seconds) * kFps;
    int64_t lost = 0;
    int64_t lostRun = 0;
    int64_t lostRunMax = 0;
    double callMax = 0.0;
    double firstCall = 0.0;
    uint64_t inFlightPeak = 0;
    const double start = now() + 20.0;
    for (int64_t slot = 0; slot < slots; ++slot) {
        const double due = start + static_cast<double>(slot) * kFrameMs;
        while (true) {
            const double left = due - now();
            if (left <= 0.0)
                break;
            if (left > 0.8) {
                LARGE_INTEGER wait = {};
                wait.QuadPart = -static_cast<LONGLONG>((left - 0.6) * 10000.0);
                SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 50);
            } else {
                YieldProcessor();
            }
        }
        const double begin = now();
        if (begin - due > kSlackMs) {
            ++lost;
            lostRunMax = std::max(lostRunMax, ++lostRun);
            continue;
        }
        lostRun = 0;
        const int64_t picture = slot * gameFps / kFps;
        if (slot > 0 && picture == (slot - 1) * gameFps / kFps) {
            ASSERT_TRUE(encoder.RepeatLastFrame(SlotUs(slot), true));
        } else {
            ASSERT_TRUE(
                encoder.EncodeFrameD3D11(source.pictures[static_cast<size_t>(picture) % source.pictures.size()].get(),
                                         SlotUs(slot), source.width, source.height, false, 0, 0, true));
        }
        const double took = now() - begin;
        (slot == 0 ? firstCall : callMax) = std::max(slot == 0 ? firstCall : callMax, took);
        inFlightPeak = std::max(inFlightPeak, encoder.GetEncoderInFlightFrames());
    }
    CloseHandle(timer);
    encoder.Stop();
    const VideoTrack video = ReadVideo(encoder.PublishedOutputPath(), kFps);
    if (Environment("CE_BENCH_LOG", "0") == "1")
        std::cout << log.Text();
    // With the settings that were really used: a run must not be read as one it was not.
    std::cout << "{\"used\":\"" << config.encoder << ' ' << config.preset << ' ' << config.bitrate << " b"
              << config.bFrames << " la=" << config.lookahead << " saq=" << config.spatialAq << " taq=" << config.temporalAq
              << " mp=" << config.multipass << "\",\"lost\":" << lost << ",\"of\":" << slots << ",\"lostrun\":" << lostRunMax << ",\"packets\":"
              << video.slots.size() << ",\"firstcall\":" << firstCall << ",\"callmax\":" << callMax
              << ",\"inflightpeak\":" << inFlightPeak << ",\"mbps\":"
              << static_cast<double>(video.bytes) * 8.0 / seconds / 1e6 << "}" << std::endl;
}

}  // namespace

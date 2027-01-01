#include <gtest/gtest.h>

#include <d3d10.h>
#include <d3d11.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/engine/mediaengine_instance.h"
#include "scoped_test_directory.h"
#include "test_config_shared.h"
#include "video_encoder_test_access.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
}

// The bitrate reserve in real recordings on the local GPU (skips without the
// encoder): a still part, then a picture that takes whatever it gets. A custom
// `rc` option keeps the reserve out, which gives the same recording without it.

namespace {

constexpr int kFps = 120;
constexpr int kStillSeconds = 14;
constexpr int kBusySeconds = 24;
constexpr UINT kWidth = 640;
constexpr UINT kHeight = 360;
constexpr int kSceneStart = 24;
constexpr int kReplaySeconds = 30;  // reaches back into the quiet part
constexpr double kMaximum = 8e6;

// FFmpeg registering an NVENC codec says nothing about this GPU: on a machine without the codec's support the
// recording below would fail its hardware assertions instead of skipping. The picture-order tests probe the same
// way, by opening the encoder. nullptr when it opens, else why it is confirmed unavailable. An unexpected
// initialization error fails the test here, with FFmpeg's answer as the diagnostics, instead of skipping.
//
// The bare error code says little, so the probe classifies what avcodec_open2 answered into explicit outcome
// classes. FFmpeg reports unsupported devices, params, codecs and capabilities as AVERROR(ENOSYS); the pinned
// dynamic loader answers a missing nvcuda.dll or NVENC runtime with its error result -1 and a "Cannot load ..."
// line (ffnvcodec/dynlink_loader.h) - its "Cannot load optional ..." debug lines are not failures; zero CUDA
// devices come back as AVERROR_EXTERNAL with the log line "No CUDA capable devices found" (nvenc.c), and a CUDA
// init that reports CUDA_ERROR_NO_DEVICE as AVERROR_UNKNOWN with that diagnostic. "No capable devices found" alone
// proves nothing - device enumeration discards the individual errors (nvenc.c), so it also follows unrelated
// per-device initialization failures. Only the explicit per-device refusals behind it count as confirmed
// unsupported - among them "Codec not supported", which a GPU without the codec logs per device although the
// enumeration still ends in "No capable devices found" with AVERROR_EXTERNAL. A refusal line counts only together
// with that enumeration result: a GPU that passes the checks logs "supports NVENC" (nvenc.c), and the open then
// fails in nvenc_setup_encoder with that GPU's own initialization error, which an earlier GPU's refusal must not
// mask. An unexpected failure on one GPU next to another GPU's refusal fails the probe with the diagnostics
// instead of skipping.
enum class NvencProbeOutcome {
    kAvailable,              // the encoder opened
    kUnsupported,            // ENOSYS, or an explicit per-device refusal
    kMissingDriverOrRuntime, // the loader could not load the CUDA or NVENC library
    kNoDevice,               // confirmed: no CUDA device at all
    kUnexpectedError,        // anything else: fail the test with the diagnostics
};

// A "Cannot load ..." line proves a missing runtime only as a real load failure: LOAD_SYMBOL_OPT logs
// "Cannot load optional ..." at debug level and continues (ffnvcodec/dynlink_loader.h), and only a real failure
// comes back as the loader's error result, which avcodec_open2 returns unchanged (nvenc.c).
bool HasGenuineLoadFailureLine(const std::string& log) {
    size_t pos = 0;
    while ((pos = log.find("Cannot load ", pos)) != std::string::npos) {
        if (log.compare(pos, sizeof("Cannot load optional ") - 1, "Cannot load optional ") != 0)
            return true;
        pos += sizeof("Cannot load ") - 1;
    }
    return false;
}

// Unexpected failure lines that an explicit per-device refusal must not mask on a machine with several GPUs: any
// CUDA error other than CUDA_ERROR_NO_DEVICE (ff_cuda_check logs "<call> failed -> CUDA_ERROR_...: ...",
// libavutil/cuda_check.h) and an OpenEncodeSessionEx failure whose status is not the unsupported-device refusal
// (nvenc_print_error, nvenc.c).
bool HasUnexpectedFailureLine(const std::string& log) {
    size_t pos = 0;
    while ((pos = log.find("CUDA_ERROR_", pos)) != std::string::npos) {
        if (log.compare(pos, sizeof("CUDA_ERROR_NO_DEVICE") - 1, "CUDA_ERROR_NO_DEVICE") != 0)
            return true;
        pos += sizeof("CUDA_ERROR_") - 1;
    }
    pos = 0;
    while ((pos = log.find("OpenEncodeSessionEx failed: ", pos)) != std::string::npos) {
        if (log.compare(pos, sizeof("OpenEncodeSessionEx failed: unsupported device") - 1,
                        "OpenEncodeSessionEx failed: unsupported device") != 0)
            return true;
        pos += sizeof("OpenEncodeSessionEx failed: ") - 1;
    }
    return false;
}

NvencProbeOutcome ClassifyNvencProbeFailure(int opened, const std::string& log) {
    if (opened >= 0)
        return NvencProbeOutcome::kAvailable;
    // A missing CUDA or NVENC runtime: the loader's error result plus a real load failure line. An optional-symbol
    // debug line is not a failure and must not hide an unrelated initialization error behind a skip.
    if (opened == -1 && HasGenuineLoadFailureLine(log))
        return NvencProbeOutcome::kMissingDriverOrRuntime;
    // An unexpected failure anywhere in the diagnostics fails the probe even next to skip-class lines: on several
    // GPUs one device's explicit refusal must not mask another device's initialization failure.
    if (HasUnexpectedFailureLine(log))
        return NvencProbeOutcome::kUnexpectedError;
    if (log.find("No CUDA capable devices found") != std::string::npos ||
        log.find("CUDA_ERROR_NO_DEVICE") != std::string::npos)
        return NvencProbeOutcome::kNoDevice;
    if (opened == AVERROR(ENOSYS))
        return NvencProbeOutcome::kUnsupported;
    // A per-device refusal confirms "unsupported" only with the enumeration result behind it: every device
    // refused, so the open answered AVERROR_EXTERNAL with "No capable devices found" (nvenc.c). A GPU that passed
    // logs "supports NVENC" and the open then fails with that GPU's own initialization error, which an earlier
    // GPU's refusal must not mask.
    if (opened == AVERROR_EXTERNAL && log.find("No capable devices found") != std::string::npos &&
        (log.find("does not support NVENC") != std::string::npos ||
         log.find("doesn't support required NVENC features") != std::string::npos ||
         log.find("OpenEncodeSessionEx failed: unsupported device") != std::string::npos ||
         log.find("Codec not supported") != std::string::npos))
        return NvencProbeOutcome::kUnsupported;
    return NvencProbeOutcome::kUnexpectedError;
}

const char* NvencProbeOutcomeName(NvencProbeOutcome outcome) {
    switch (outcome) {
        case NvencProbeOutcome::kAvailable:
            return "available";
        case NvencProbeOutcome::kUnsupported:
            return "unsupported on this GPU";
        case NvencProbeOutcome::kMissingDriverOrRuntime:
            return "NVIDIA driver or NVENC runtime missing";
        case NvencProbeOutcome::kNoDevice:
            return "no CUDA device found";
        case NvencProbeOutcome::kUnexpectedError:
            return "probe error";
    }
    return "probe error";
}

// The av_log callback capture is process-global and FFmpeg can log from its own threads, so every access to the
// accumulator takes the mutex.
std::mutex g_nvencProbeLogMutex;
std::string g_nvencProbeLog;
void NvencProbeLogCallback(void*, int, const char* fmt, va_list vl) {
    char line[1024];
    vsnprintf(line, sizeof(line), fmt, vl);
    std::lock_guard<std::mutex> lock(g_nvencProbeLogMutex);
    g_nvencProbeLog += line;
}

const char* NvencEncoderUnavailable(const char* name) {
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec)
        return "not built";
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (!context) {
        ADD_FAILURE() << name << ": avcodec_alloc_context3 failed (out of memory) - that is not an unavailable GPU";
        return "probe could not run";
    }
    context->width = static_cast<int>(kWidth);
    context->height = static_cast<int>(kHeight);
    context->time_base = {1, kFps};
    context->framerate = {kFps, 1};
    context->pix_fmt = AV_PIX_FMT_NV12;
    context->bit_rate = 4'000'000;
    context->rc_max_rate = 8'000'000;
    context->gop_size = kFps;
    {
        std::lock_guard<std::mutex> lock(g_nvencProbeLogMutex);
        g_nvencProbeLog.clear();
    }
    av_log_set_callback(&NvencProbeLogCallback);
    const int opened = avcodec_open2(context, codec, nullptr);
    av_log_set_callback(&av_log_default_callback);
    std::string log;
    {
        std::lock_guard<std::mutex> lock(g_nvencProbeLogMutex);
        log = g_nvencProbeLog;
        g_nvencProbeLog.clear();
    }
    avcodec_free_context(&context);
    const NvencProbeOutcome outcome = ClassifyNvencProbeFailure(opened, log);
    if (outcome == NvencProbeOutcome::kAvailable)
        return nullptr;
    if (outcome != NvencProbeOutcome::kUnexpectedError)
        return NvencProbeOutcomeName(outcome);
    char error[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(opened, error, sizeof(error));
    ADD_FAILURE() << name << ": avcodec_open2 failed unexpectedly (" << opened << ": " << error
                  << ") - that is not an unavailable GPU. FFmpeg said: " << log;
    return "probe error";
}

// Every outcome class of the probe classifier, with the answer the pinned FFmpeg gives for it (nvenc.c and
// ffnvcodec/dynlink_loader.h). Pure classification, so it needs no GPU.
TEST(NvencProbeClassificationTest, OutcomeClasses) {
    struct Case {
        const char* name;
        int opened;
        const char* log;
        NvencProbeOutcome expected;
    };
    const Case cases[] = {
        {"opened", 0, "", NvencProbeOutcome::kAvailable},
        {"unsupported param or capability", AVERROR(ENOSYS), "", NvencProbeOutcome::kUnsupported},
        {"driver too old for the required nvenc API", AVERROR(ENOSYS),
         "Driver does not support the required nvenc API version. Required: 12.1 Found: 12.0\n",
         NvencProbeOutcome::kUnsupported},
        {"missing nvcuda.dll", -1, "Cannot load nvcuda.dll\n", NvencProbeOutcome::kMissingDriverOrRuntime},
        {"missing NVENC runtime", -1,
         "Cannot load nvEncodeAPI64.dll\nThe minimum required Nvidia driver for nvenc is 471.41 or newer\n",
         NvencProbeOutcome::kMissingDriverOrRuntime},
        {"missing loader symbol", -1, "Cannot load cuInit\n", NvencProbeOutcome::kMissingDriverOrRuntime},
        {"optional symbol debug line is not a loader failure", AVERROR_UNKNOWN,
         "Cannot load optional cuDeviceGetUuid\ncuInit failed -> CUDA_ERROR_UNKNOWN: unknown error\n",
         NvencProbeOutcome::kUnexpectedError},
        {"optional symbol line next to a real load failure", -1,
         "Cannot load optional cuDeviceGetUuid\nCannot load nvcuda.dll\n",
         NvencProbeOutcome::kMissingDriverOrRuntime},
        {"no CUDA devices", AVERROR_EXTERNAL, "No CUDA capable devices found\n", NvencProbeOutcome::kNoDevice},
        {"CUDA init reports no device", AVERROR_UNKNOWN,
         "cuInit failed -> CUDA_ERROR_NO_DEVICE: no CUDA-capable device is detected\n", NvencProbeOutcome::kNoDevice},
        {"device too old for NVENC", AVERROR_EXTERNAL,
         "[ GPU #0 - < GeForce > has Compute SM 3.0 ]\ndoes not support NVENC\nNo capable devices found\n",
         NvencProbeOutcome::kUnsupported},
        {"device refuses the required capabilities", AVERROR_EXTERNAL,
         "Provided device doesn't support required NVENC features\nNo capable devices found\n",
         NvencProbeOutcome::kUnsupported},
        {"runtime refuses the device", AVERROR_EXTERNAL,
         "OpenEncodeSessionEx failed: unsupported device (8): (no details)\nNo capable devices found\n",
         NvencProbeOutcome::kUnsupported},
        {"codec not supported by the GPU", AVERROR_EXTERNAL,
         "[ GPU #0 - < GeForce > has Compute SM 8.9 ]\nCodec not supported\nNo capable devices found\n",
         NvencProbeOutcome::kUnsupported},
        {"no capable devices after an unrelated init failure", AVERROR_EXTERNAL,
         "cuCtxCreate failed -> CUDA_ERROR_OUT_OF_MEMORY: out of memory\nNo capable devices found\n",
         NvencProbeOutcome::kUnexpectedError},
        {"one GPU's codec refusal must not mask another GPU's CUDA failure", AVERROR_EXTERNAL,
         "[ GPU #0 - < GeForce A > has Compute SM 8.9 ]\nCodec not supported\n"
         "[ GPU #1 - < GeForce B > has Compute SM 8.9 ]\n"
         "cuCtxCreate failed -> CUDA_ERROR_OUT_OF_MEMORY: out of memory\nNo capable devices found\n",
         NvencProbeOutcome::kUnexpectedError},
        {"one GPU's codec refusal must not mask another GPU's session open failure", AVERROR_EXTERNAL,
         "Codec not supported\nOpenEncodeSessionEx failed: out of memory (10): (no details)\n"
         "No capable devices found\n",
         NvencProbeOutcome::kUnexpectedError},
        {"one GPU's codec refusal must not mask another GPU's encoder init failure", AVERROR(ENOMEM),
         "[ GPU #0 - < GeForce A > has Compute SM 8.9 ]\nCodec not supported\n"
         "[ GPU #1 - < GeForce B > has Compute SM 8.9 ]\nsupports NVENC\n"
         "InitializeEncoder failed: out of memory (10): (no details)\n",
         NvencProbeOutcome::kUnexpectedError},
        {"bare no-capable-devices line proves nothing", AVERROR_EXTERNAL, "No capable devices found\n",
         NvencProbeOutcome::kUnexpectedError},
        {"CUDA init failed unexpectedly", AVERROR_UNKNOWN, "cuInit failed -> CUDA_ERROR_UNKNOWN: unknown error\n",
         NvencProbeOutcome::kUnexpectedError},
        {"CUDA init reports an insufficient driver", AVERROR_UNKNOWN,
         "cuInit failed -> CUDA_ERROR_INSUFFICIENT_DRIVER: insufficient driver\n",
         NvencProbeOutcome::kUnexpectedError},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        EXPECT_EQ(ClassifyNvencProbeFailure(c.opened, c.log), c.expected);
    }
}

struct Pictures {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    std::vector<ce::ComGuard<ID3D11Texture2D>> textures;

    // Black, eight of an easy menu, the rest a picture that takes whatever it gets.
    static constexpr int kMenu = 1;
    static constexpr int kBusy = 9;
    static constexpr int kCount = 33;
    ID3D11Texture2D* At(int slot, bool menu) const {
        int index = 0;
        if (slot >= kStillSeconds * kFps)
            index = kBusy + slot % (kCount - kBusy);
        else if (menu)
            index = kMenu + slot / 12 % (kBusy - kMenu);
        return textures[static_cast<size_t>(index)].get();
    }

    bool Create() {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, device.addressof(), nullptr, context.addressof())))
            return false;
        ce::ComGuard<ID3D10Multithread> multithread;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(multithread.addressof()))))
            multithread->SetMultithreadProtected(TRUE);
        // NOLINTNEXTLINE(bugprone-random-generator-seed) - a fixed seed keeps the test deterministic
        std::mt19937 random(7);
        std::vector<uint32_t> pixels(static_cast<size_t>(kWidth) * kHeight);
        std::vector<uint32_t> grain(pixels.size());
        for (int index = 0; index < kCount; ++index) {
            for (uint32_t& value : grain)
                value = random() & 31u;
            for (UINT y = 0; y < kHeight; ++y) {
                for (UINT x = 0; x < kWidth; ++x) {
                    const bool moves = index >= kBusy || (index >= kMenu && x < kWidth / 2 && y < kHeight / 2);
                    const uint32_t shade = index == 0 ? 0u : ((x / 8) * 5 + (y / 8) * 3) & 0x7f;
                    const uint32_t noise = moves ? grain[static_cast<size_t>(y / 2) * kWidth + x / 2] : 16u;
                    pixels[static_cast<size_t>(y) * kWidth + x] = 0xff000000u + (shade + noise) * 0x010101u;
                }
            }
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = kWidth;
            desc.Height = kHeight;
            desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            const D3D11_SUBRESOURCE_DATA data = {pixels.data(), kWidth * 4, 0};
            ce::ComGuard<ID3D11Texture2D> texture;
            if (FAILED(device->CreateTexture2D(&desc, &data, texture.addressof())))
                return false;
            textures.push_back(std::move(texture));
        }
        return true;
    }
};

struct Recording {
    std::vector<double> bits = std::vector<double>(kStillSeconds + kBusySeconds, 0.0);  // by second
    double stillQp = 0.0;
    double stillWorstQp = 0.0;  // after the first two seconds
    int stillPackets = 0;
    double sceneStartQp = 0.0;  // of the busy part's first kSceneStart frames
    int keys = 0;
    int decoded = -1;  // pictures an independent decoder got out of the file, -1 without one
    int packets = 0;   // in that file
    std::string log;
    std::mutex mutex;

    void Observe(const AVPacket* packet) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto second = static_cast<size_t>(std::max<int64_t>(0, packet->pts) / kFps);
        if (second < bits.size())
            bits[second] += packet->size * 8.0;
        keys += (packet->flags & AV_PKT_FLAG_KEY) != 0 ? 1 : 0;
        size_t size = 0;
        const uint8_t* stats = av_packet_get_side_data(packet, AV_PKT_DATA_QUALITY_STATS, &size);
        if (!stats || size < 4)
            return;
        const double qp = static_cast<double>(AV_RL32(stats)) / FF_QP2LAMBDA;
        const int64_t busyFrame = packet->pts - int64_t{kStillSeconds} * kFps;
        if (busyFrame < 0) {
            stillQp += qp;
            ++stillPackets;
            if (second >= 2)
                stillWorstQp = std::max(stillWorstQp, qp);
        } else if (busyFrame < kSceneStart) {
            sceneStartQp += qp / kSceneStart;
        }
    }
    static void Append(void* context, const char* line) {
        auto* self = static_cast<Recording*>(context);
        std::lock_guard<std::mutex> lock(self->mutex);
        self->log += std::string(line) + "\n";
    }
    // Seconds of the busy part near the maximum, and what that part took above the average.
    int SecondsNearMaximum() const {
        return static_cast<int>(std::count_if(bits.begin() + kStillSeconds, bits.end(),
                                              [](double rate) { return rate > 0.85 * kMaximum; }));
    }
    double BusyAverage() const {
        double sum = 0.0;
        for (size_t second = kStillSeconds; second < bits.size(); ++second)
            sum += bits[second];
        return sum / kBusySeconds;
    }
    double StillQp() const {
        return stillPackets > 0 ? stillQp / stillPackets : 0.0;
    }
};

struct Case {
    const char* name;
    const char* encoder;
    const char* video;
    const char* nvenc;
    bool menu = false;    // the quiet part is an easy menu, not black
    bool replay = false;  // a clip of the replay buffer instead of a file
    bool startsEmpty = false;  // the last new start falls on the scene's first frame
};

// Every picture has to come out, without the decoder finding fault with one.
int CountDecodedPictures(const std::string& path, int* packets) {
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0)
        return 0;
    avformat_find_stream_info(format, nullptr);
    const int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const AVCodec* decoder = index >= 0 ? avcodec_find_decoder(format->streams[index]->codecpar->codec_id) : nullptr;
    AVCodecContext* context = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    int pictures = -1;
    if (context && avcodec_parameters_to_context(context, format->streams[index]->codecpar) >= 0) {
        context->err_recognition = AV_EF_CAREFUL | AV_EF_EXPLODE;
        context->thread_count = 0;
        if (avcodec_open2(context, decoder, nullptr) >= 0) {
            pictures = 0;
            AVPacket* packet = av_packet_alloc();
            AVFrame* frame = av_frame_alloc();
            const auto receive = [&] {
                while (avcodec_receive_frame(context, frame) == 0)
                    pictures += frame->decode_error_flags == 0 ? 1 : 0;
            };
            while (av_read_frame(format, packet) == 0) {
                if (packet->stream_index == index) {
                    ++*packets;
                    avcodec_send_packet(context, packet);
                    receive();
                }
                av_packet_unref(packet);
            }
            avcodec_send_packet(context, nullptr);
            receive();
            av_frame_free(&frame);
            av_packet_free(&packet);
        }
    }
    avcodec_free_context(&context);
    avformat_close_input(&format);
    return pictures;
}

void Record(const Case& test, bool withReserve, Pictures& pictures, Recording* out) {
    MediaEngineLogRouteScope scope{MediaEngineLogRoute{&Recording::Append, out}};
    ce::test_support::ScopedTestDirectory directory("nvenc_reserve");
    const std::filesystem::path ini = directory.path() / "reserve.ini";
    WriteTextFile(ini.string(), std::string("[Video]\nfps=120\nbitrate=4Mbps\nmax_bitrate=8Mbps\nencoder=") +
                                    test.encoder + "\n" + test.video + (withReserve ? "" : "custom_options=rc=vbr\n") +
                                    "[NVENC]\n" + test.nvenc + "[ReplayBuffer]\nduration_seconds=" +
                                    std::to_string(kReplaySeconds) + "\n[Output]\ncontainer=mkv\n");
    AppConfig config;
    LoadConfig(ini.string(), config);
    config.video.outputDir = directory.path().string();
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    encoder.SetReplayBufferMode(test.replay);
    ASSERT_TRUE(encoder.Init(config.video, 0, 0, kFps, [&](AVPacket* packet) {
        out->Observe(packet);
        encoder.WriteFrame(packet);
    }));
    ASSERT_TRUE(encoder.Start()) << out->log;
    ASSERT_TRUE(encoder.PrepareFrameD3D11(pictures.At(0, test.menu), kWidth, kHeight, false)) << out->log;
    constexpr int kSlots = (kStillSeconds + kBusySeconds) * kFps;
    for (int slot = 0; slot < kSlots; ++slot) {
        ASSERT_TRUE(encoder.EncodeFrameD3D11(pictures.At(slot, test.menu), int64_t{slot} * 1'000'000 / kFps, kWidth,
                                             kHeight, false, 0, 0, true))
            << "slot " << slot;
    }
    if (test.replay)
        ASSERT_TRUE(encoder.SaveReplay()) << out->log;
    encoder.Stop();  // waits for the clip
    std::string path = encoder.PublishedOutputPath();
    if (test.replay) {
        char clip[1024] = {};
        int32_t status = -1;
        uint32_t sequence = 0;
        encoder.GetReplaySaveResult(&sequence, &status, nullptr, clip, sizeof(clip));
        ASSERT_EQ(status, 0) << out->log;
        ASSERT_EQ(sequence, 1u) << out->log;
        path = clip;
    } else {
        ASSERT_TRUE(encoder.WasLastOutputPublished()) << out->log;
    }
    if (withReserve)
        out->decoded = CountDecodedPictures(path, &out->packets);
}

class NvencBitrateReserveTest : public testing::TestWithParam<Case> {};

TEST_P(NvencBitrateReserveTest, AStillPartPaysForSecondsAtTheMaximum) {
    if (const char* why = NvencEncoderUnavailable(GetParam().encoder))
        GTEST_SKIP() << GetParam().encoder << " " << why;
    Pictures pictures;
    ASSERT_TRUE(pictures.Create());
    Recording before;
    Recording after;
    ASSERT_NO_FATAL_FAILURE(Record(GetParam(), false, pictures, &before));
    ASSERT_NO_FATAL_FAILURE(Record(GetParam(), true, pictures, &after));
    for (const Recording* run : {&before, &after}) {
        std::printf("[NVENC reserve] %s %s: near max %d s, busy average %.2f Mbps, quiet QP %.1f (highest %.0f), "
                    "scene start QP %.1f, keys %d, decoded %d, kbps:",
                    GetParam().name, run == &before ? "without" : "with", run->SecondsNearMaximum(),
                    run->BusyAverage() / 1e6, run->StillQp(), run->stillWorstQp, run->sceneStartQp, run->keys, run->decoded);
        for (double rate : run->bits)
            std::printf(" %.0f", rate / 1000);
        std::printf("\n");
    }
    EXPECT_EQ(before.log.find("[BitrateReserve]"), std::string::npos) << before.log;
    EXPECT_NE(after.log.find("[BitrateReserve] enabled"), std::string::npos) << after.log;
    EXPECT_EQ(after.log.find("NVENC refused"), std::string::npos) << after.log;
    EXPECT_NE(after.log.find("[BitrateReserve] summary: restarts="), std::string::npos);
    EXPECT_EQ(after.log.find("[BitrateReserve] summary: restarts=0"), std::string::npos) << "nothing was bounded";
    EXPECT_GE(before.SecondsNearMaximum(), GetParam().menu ? 6 : 11) << "without the reserve the savings should last";
    EXPECT_GE(after.SecondsNearMaximum(), GetParam().startsEmpty ? 0 : 1) << "a hard scene has to get its burst";
    EXPECT_LE(after.SecondsNearMaximum(), 8);
    EXPECT_LT(after.BusyAverage(), 0.95 * before.BusyAverage());
    EXPECT_EQ(after.keys, before.keys) << "the new start has to use a keyframe that is due";
    // AV1 counts to 255, the others to 51.
    const double scale = std::string(GetParam().encoder) == "av1_nvenc" ? 5.0 : 1.0;
    // Without savings it starts like a recording that begins there, still far from the coarsest QP.
    EXPECT_LE(after.sceneStartQp, before.sceneStartQp + (GetParam().startsEmpty ? 7.0 : 3.0) * scale)
        << "the first frames of the scene were starved";
    EXPECT_LE(after.StillQp(), before.StillQp() + 1.0 * scale) << "the quiet part got worse";
    EXPECT_LE(after.stillWorstQp, 22.0 * scale) << "a new start is visible in the quiet part";
    if (after.decoded >= 0)
        EXPECT_EQ(after.decoded, after.packets);
    if (GetParam().replay)
        EXPECT_GE(after.packets, (kReplaySeconds - 1) * kFps);
    else
        EXPECT_EQ(after.packets, (kStillSeconds + kBusySeconds) * kFps);
}

INSTANTIATE_TEST_SUITE_P(
    Codecs, NvencBitrateReserveTest,
    testing::Values(Case{"Av1", "av1_nvenc", "", ""},
                    Case{"Av1Replay", "av1_nvenc", "", "", false, true},
                    Case{"HevcReplay", "hevc_nvenc", "b_frames=3\n", "", false, true},
                    Case{"Av1StartsEmpty", "av1_nvenc", "keyframe_interval=7\n", "", false, false, true},
                    Case{"HevcStartsEmpty", "hevc_nvenc", "keyframe_interval=7\n", "", false, false, true},
                    Case{"H264StartsEmpty", "h264_nvenc", "keyframe_interval=7\n", "", false, false, true},
                    Case{"Hevc", "hevc_nvenc", "", ""},
                    Case{"H264", "h264_nvenc", "", ""},
                    Case{"HevcMenu", "hevc_nvenc", "", "", true},
                    Case{"H264Menu", "h264_nvenc", "", "", true},
                    Case{"Av1OwnEverything", "av1_nvenc", "bit_depth=10\nb_frames=4\n",
                         "preset=p3\nspatial_aq=true\ntemporal_aq=true\nmultipass=qres\nlookahead=auto\n"
                         "b_ref_mode=middle\n"},
                    Case{"H264BFrames", "h264_nvenc", "b_frames=2\n", ""},
                    Case{"HevcBFrames", "hevc_nvenc", "b_frames=3\n", "lookahead=auto\nmultipass=qres\n"}),
    [](const auto& info) { return std::string(info.param.name); });

// The writer cannot keep up: half the slots repeat a frame, and the bitrate has to follow. Left alone, the rate control
// gives the other half twice the bits and the file stays as large (session 20261230_040042).
class NvencByteShareTest : public testing::TestWithParam<Case> {};

TEST_P(NvencByteShareTest, HalfTheFreshFramesTakeHalfTheBytesAndTheFormerRateReturns) {
    if (const char* why = NvencEncoderUnavailable(GetParam().encoder))
        GTEST_SKIP() << GetParam().encoder << " " << why;
    constexpr int kPartSeconds = 8;
    constexpr double kShare = 0.5;
    Pictures pictures;
    ASSERT_TRUE(pictures.Create());
    const auto record = [&](bool follow, Recording* out) {
        MediaEngineLogRouteScope scope{MediaEngineLogRoute{&Recording::Append, out}};
        ce::test_support::ScopedTestDirectory directory("nvenc_byte_share");
        const std::filesystem::path ini = directory.path() / "share.ini";
        WriteTextFile(ini.string(), std::string("[Video]\nfps=120\nbitrate=4Mbps\nmax_bitrate=8Mbps\nencoder=") +
                                        GetParam().encoder + "\n" + GetParam().video + "[NVENC]\n" + GetParam().nvenc +
                                        "[Output]\ncontainer=mkv\n");
        AppConfig config;
        LoadConfig(ini.string(), config);
        config.video.outputDir = directory.path().string();
        MediaEngineInstance instance;
        VideoEncoder encoder(instance);
        ASSERT_TRUE(encoder.Init(config.video, 0, 0, kFps, [&](AVPacket* packet) {
            out->Observe(packet);
            encoder.WriteFrame(packet);
        }));
        ASSERT_TRUE(encoder.Start()) << out->log;
        const auto picture = [&](int slot) {
            const bool braked = slot / (kPartSeconds * kFps) == 1;
            const int shown = braked ? slot / 2 * 2 : slot;
            const int index = Pictures::kBusy + shown % (Pictures::kCount - Pictures::kBusy);
            return pictures.textures[static_cast<size_t>(index)].get();
        };
        ASSERT_TRUE(encoder.PrepareFrameD3D11(picture(0), kWidth, kHeight, false)) << out->log;
        for (int slot = 0; slot < 3 * kPartSeconds * kFps; ++slot) {
            if (follow && slot % (kPartSeconds * kFps) == 0)
                encoder.SetOutputByteShare(slot / (kPartSeconds * kFps) == 1 ? kShare : 1.0);
            ASSERT_TRUE(encoder.EncodeFrameD3D11(picture(slot), int64_t{slot} * 1'000'000 / kFps, kWidth, kHeight, false,
                                                 0, 0, true))
                << "slot " << slot;
        }
        encoder.Stop();
        ASSERT_TRUE(encoder.WasLastOutputPublished()) << out->log;
        out->decoded = CountDecodedPictures(encoder.PublishedOutputPath(), &out->packets);
    };
    Recording left;
    Recording followed;
    ASSERT_NO_FATAL_FAILURE(record(false, &left));
    ASSERT_NO_FATAL_FAILURE(record(true, &followed));
    // Without the seconds the change needs: a keyframe interval, and what the rate control takes to settle.
    const auto rateOf = [](const Recording& run, int part) {
        double sum = 0.0;
        for (int second = part * kPartSeconds + 4; second < (part + 1) * kPartSeconds; ++second)
            sum += run.bits[static_cast<size_t>(second)] / (kPartSeconds - 4);
        return sum;
    };
    for (const Recording* run : {&left, &followed}) {
        std::printf("[NVENC byte share] %s %s: %.2f, %.2f, %.2f Mbps, keys %d, decoded %d of %d\n", GetParam().name,
                    run == &left ? "left alone" : "following", rateOf(*run, 0) / 1e6, rateOf(*run, 1) / 1e6,
                    rateOf(*run, 2) / 1e6, run->keys, run->decoded, run->packets);
    }
    EXPECT_GT(rateOf(left, 1), 0.8 * rateOf(left, 0)) << "the fewer frames take the whole bitrate";
    EXPECT_NEAR(rateOf(followed, 1) / rateOf(followed, 0), kShare, 0.15);
    EXPECT_GT(rateOf(followed, 2), 0.8 * rateOf(followed, 0));
    EXPECT_EQ(followed.keys, left.keys) << "the change has to use a keyframe that is due";
    EXPECT_EQ(followed.packets, 3 * kPartSeconds * kFps);
    if (followed.decoded >= 0)
        EXPECT_EQ(followed.decoded, followed.packets);
}

INSTANTIATE_TEST_SUITE_P(Codecs, NvencByteShareTest,
                         testing::Values(Case{"Av1BFrames", "av1_nvenc", "b_frames=4\n",
                                              "preset=p3\nmultipass=qres\nlookahead=auto\nb_ref_mode=middle\n"},
                                         Case{"Hevc", "hevc_nvenc", "", ""},
                                         Case{"H264BFrames", "h264_nvenc", "b_frames=2\n", ""}),
                         [](const auto& info) { return std::string(info.param.name); });

}  // namespace

// bit_depth=auto with a 10-bit SDR source and an encoder that has no 10-bit mode: the recording is 8-bit instead of
// not starting. An explicit 10 stays literal and HDR is never turned into SDR unasked. Records through VideoEncoder on
// the real GPU with Windows' own encoders, which every vendor's driver provides; skips where none opens.
#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <mmsystem.h>

#include <filesystem>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/engine/mediaengine_handles.h"
#include "mediaengine/engine/mediaengine_instance.h"
#include "scoped_test_directory.h"
#include "test_config_shared.h"
#include "tests/recording_fixture.h"
#include "video_encoder_test_access.h"

namespace {

constexpr UINT kWidth = 1280;
constexpr UINT kHeight = 720;
constexpr int kFps = 60;

struct Source {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ce::ComGuard<ID3D11Texture2D> picture;

    bool Create(DXGI_FORMAT format) {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, device.addressof(), nullptr, context.addressof())))
            return false;
        ce::ComGuard<ID3D10Multithread> multithread;
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(multithread.addressof()))))
            multithread->SetMultithreadProtected(TRUE);
        const std::vector<uint32_t> pixels(static_cast<size_t>(kWidth) * kHeight, 0xE0080200u);
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        const D3D11_SUBRESOURCE_DATA data = {pixels.data(), kWidth * 4, 0};
        return SUCCEEDED(device->CreateTexture2D(&desc, &data, picture.addressof()));
    }
};

VideoConfig ConfigFor(const std::filesystem::path& directory, const std::string& video) {
    const std::filesystem::path path = directory / "auto_depth.ini";
    WriteTextFile(path.string(), "[Video]\nfps=60\nbitrate=20Mbps\nmax_bitrate=40Mbps\n" + video +
                                     "[Output]\ncontainer=mkv\n");
    AppConfig config;
    LoadConfig(path.string(), config);
    std::filesystem::remove(path);
    config.video.outputDir = directory.string();
    return config.video;
}

struct Outcome {
    bool prepared = false;
    AVPixelFormat frames = AV_PIX_FMT_NONE;  // what the encoder was opened for
    size_t packets = 0;                      // in the published file
};

Outcome Record(DXGI_FORMAT format, const std::string& video, bool hdr = false) {
    Outcome outcome;
    Source source;
    if (!source.Create(format))
        return outcome;
    ce::test_support::ScopedTestDirectory directory("auto_depth");
    const VideoConfig config = ConfigFor(directory.path(), video);
    MediaEngineInstance instance;
    VideoEncoder encoder(instance);
    if (!encoder.Init(config, 0, 0, kFps, [&](AVPacket* packet) { encoder.WriteFrame(packet); }) || !encoder.Start())
        return outcome;
    outcome.prepared = encoder.PrepareFrameD3D11(source.picture.get(), kWidth, kHeight, hdr);
    if (!outcome.prepared) {
        encoder.Stop();
        return outcome;
    }
    const AVCodecContext* codec = VideoEncoderTestAccess::CodecContext(encoder);
    if (codec && codec->hw_frames_ctx)
        outcome.frames = reinterpret_cast<const AVHWFramesContext*>(codec->hw_frames_ctx->data)->sw_format;
    for (int64_t slot = 0; slot < 30; ++slot)
        EXPECT_TRUE(encoder.EncodeFrameD3D11(source.picture.get(), slot * 1'000'000 / kFps, kWidth, kHeight, hdr, 0, 0,
                                             true));
    encoder.Stop();
    AVFormatContext* file = nullptr;
    if (avformat_open_input(&file, encoder.PublishedOutputPath().c_str(), nullptr, nullptr) < 0)
        return outcome;
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(file, packet) == 0) {
        ++outcome.packets;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&file);
    return outcome;
}

}  // namespace

// Revert: the option plan refused 10-bit and the recording did not start.
TEST(AutoDepthRecordingTest, ATenBitSdrSourceIsRecordedInEightBitWithoutATenBitEncoder) {
    size_t recorded = 0;
    for (const char* encoder : {"h264_mf", "hevc_mf"}) {
        SCOPED_TRACE(encoder);
        const std::string named = std::string("encoder=") + encoder + "\n";
        if (!Record(DXGI_FORMAT_B8G8R8A8_UNORM, named).prepared)
            continue;  // this GPU's driver has no such encoder
        ++recorded;
        const Outcome automatic = Record(DXGI_FORMAT_R10G10B10A2_UNORM, named);
        EXPECT_TRUE(automatic.prepared);
        EXPECT_EQ(AV_PIX_FMT_NV12, automatic.frames);
        EXPECT_EQ(30u, automatic.packets);
        EXPECT_FALSE(Record(DXGI_FORMAT_R10G10B10A2_UNORM, named + "bit_depth=10\n").prepared)
            << "an explicit 10-bit is not changed";
        EXPECT_FALSE(Record(DXGI_FORMAT_R10G10B10A2_UNORM, named, true).prepared)
            << "HDR is not turned into SDR unasked";
        const Outcome tone_mapped = Record(DXGI_FORMAT_R10G10B10A2_UNORM, named + "color_space=bt709\n", true);
        EXPECT_TRUE(tone_mapped.prepared) << "SDR of an HDR source was asked for";
        EXPECT_EQ(AV_PIX_FMT_NV12, tone_mapped.frames);
    }
    if (recorded == 0)
        GTEST_SKIP() << "no Media Foundation encoder opens on this GPU";
}

TEST(AutoDepthRecordingTest, ATenBitEncoderStaysTenBit) {
    const Outcome outcome = Record(DXGI_FORMAT_R10G10B10A2_UNORM, "encoder=hevc_nvenc\n");
    if (!outcome.prepared)
        GTEST_SKIP() << "hevc_nvenc unavailable on this GPU";
    EXPECT_EQ(AV_PIX_FMT_P010, outcome.frames);
    EXPECT_EQ(30u, outcome.packets);
}

// The reservoir of a window or monitor recording is converted before the encoder opens, so it needs the same answer.
TEST(AutoDepthRecordingTest, TheRetainedReservoirIsLaidOutForTheSameDepth) {
    ce::test_support::ScopedTestDirectory directory("auto_depth_route");
    MediaEngineInstance instance;
    const auto route = [&](const std::string& video, bool hdr) {
        VideoEncoder encoder(instance);
        EXPECT_TRUE(encoder.Init(ConfigFor(directory.path(), video), 0, 0, kFps, [](AVPacket*) {}));
        MediaEngineRetainedFrameQuery query;
        query.sourceFormat = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
        query.width = kWidth;
        query.height = kHeight;
        query.sourceIsHdr = hdr;
        query.sameDevice = true;
        MediaEngineRetainedFrameRoute answer;
        encoder.ResolveRetainedFrameRoute(query, &answer);
        return answer.yuvFormat;
    };
    EXPECT_EQ(static_cast<uint32_t>(DXGI_FORMAT_NV12), route("encoder=hevc_mf\n", false));
    EXPECT_EQ(static_cast<uint32_t>(DXGI_FORMAT_P010), route("encoder=hevc_nvenc\n", false));
    EXPECT_EQ(static_cast<uint32_t>(DXGI_FORMAT_NV12), route("encoder=hevc_amf\nrate_control=CQ\n", false));
    EXPECT_EQ(static_cast<uint32_t>(DXGI_FORMAT_P010), route("encoder=hevc_amf\n", false));
}

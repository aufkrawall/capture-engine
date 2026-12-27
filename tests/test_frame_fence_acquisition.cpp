// The fence of an injected frame, on a real (WARP) device: a frame is only read once its own fence says that the
// producer's GPU has finished it (mediaengine/video/video_encoder_frame_fence.cpp, VideoEncoder::WaitForFrameFence).

#include <gtest/gtest.h>

#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "hang_limit.h"
#include "mediaengine/engine/mediaengine_instance.h"
#include "test_config_shared.h"
#include "video_encoder_test_access.h"

namespace {

using Microsoft::WRL::ComPtr;

struct SharedFence {
    ComPtr<ID3D11Fence> fence;
    HANDLE handle = nullptr;
    ~SharedFence() {
        if (handle)
            CloseHandle(handle);
    }
};

struct Resolved {
    bool ok = false;
    bool deferred = false;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Fence> fence;
};

class FrameFenceAcquisitionTest : public ::testing::Test {
protected:
    void SetUp() override {
        ComPtr<ID3D11Device> base;
        ComPtr<ID3D11DeviceContext> baseContext;
        ASSERT_TRUE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                &base, nullptr, &baseContext)));
        ASSERT_TRUE(SUCCEEDED(base.As(&device_)));
        ASSERT_TRUE(SUCCEEDED(baseContext.As(&context_)));
        VideoEncoderTestAccess::SetDevice(encoder_, device_.Get(), context_.Get());

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = 16;
        desc.MipLevels = desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        ASSERT_TRUE(SUCCEEDED(device_->CreateTexture2D(&desc, nullptr, &texture_)));
        ComPtr<IDXGIResource1> resource;
        ASSERT_TRUE(SUCCEEDED(texture_.As(&resource)));
        ASSERT_TRUE(SUCCEEDED(resource->CreateSharedHandle(
            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &textureHandle_)));
        notAFence_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ASSERT_NE(notAFence_, nullptr);
    }
    void TearDown() override {
        for (const HANDLE handle : {textureHandle_, notAFence_}) {
            if (handle)
                CloseHandle(handle);
        }
    }

    void Create(SharedFence& shared) {
        ASSERT_TRUE(SUCCEEDED(device_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared.fence))));
        ASSERT_TRUE(SUCCEEDED(shared.fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared.handle)));
    }
    // The producer's GPU reaches `value`.
    void Complete(const SharedFence& shared, uint64_t value) {
        ASSERT_TRUE(SUCCEEDED(context_->Signal(shared.fence.Get(), value)));
        context_->Flush();
        const auto started = std::chrono::steady_clock::now();
        while (shared.fence->GetCompletedValue() < value) {
            ASSERT_LT(std::chrono::steady_clock::now() - started, ce::test_support::kHangLimit);
            std::this_thread::yield();
        }
    }
    Resolved Resolve(HANDLE fence, uint64_t value, uint32_t producer = GetCurrentProcessId()) {
        Resolved resolved;
        resolved.ok = VideoEncoderTestAccess::ResolveFrameInput(encoder_, textureHandle_, fence, value,
                                                                producer, &resolved.texture, &resolved.fence);
        resolved.deferred = encoder_.WasLastFrameDeferred();
        return resolved;
    }
    // Whether a frame that waits for `value` would be read now.
    bool ReadsNow(const SharedFence& shared, uint64_t value) {
        shared.fence->AddRef();
        texture_->AddRef();
        const bool reads =
            VideoEncoderTestAccess::WaitForFrameFence(encoder_, shared.fence.Get(), value, texture_.Get());
        EXPECT_NE(reads, encoder_.WasLastFrameDeferred());
        if (reads)
            texture_->Release();
        return reads;
    }

    MediaEngineInstance instance_;
    VideoEncoder encoder_{instance_};
    ComPtr<ID3D11Device5> device_;
    ComPtr<ID3D11DeviceContext4> context_;
    ComPtr<ID3D11Texture2D> texture_;
    HANDLE textureHandle_ = nullptr;
    HANDLE notAFence_ = nullptr;
};

TEST_F(FrameFenceAcquisitionTest, AnEarlierValueNeverMakesALaterFrameReady) {
    SharedFence shared;
    Create(shared);
    EXPECT_FALSE(ReadsNow(shared, 1));  // asked while pending ...
    Complete(shared, 1);                // ... and completed afterwards, which used to leave an event set
    EXPECT_TRUE(ReadsNow(shared, 1));
    EXPECT_FALSE(ReadsNow(shared, 2)) << "the GPU is still drawing this one";
    EXPECT_FALSE(ReadsNow(shared, 2));
    Complete(shared, 2);
    EXPECT_TRUE(ReadsNow(shared, 2));
}

TEST_F(FrameFenceAcquisitionTest, AFrameWithoutAFenceNeedsNone) {
    SharedFence shared;
    Create(shared);
    ASSERT_TRUE(Resolve(shared.handle, 1).ok);
    for (const Resolved& frame : {Resolve(nullptr, 5), Resolve(INVALID_HANDLE_VALUE, 5), Resolve(shared.handle, 0)}) {
        EXPECT_TRUE(frame.ok);
        EXPECT_TRUE(frame.texture);
        EXPECT_FALSE(frame.fence) << "the previous frame's fence is not this one's";
    }
}

TEST_F(FrameFenceAcquisitionTest, AnOpenedTextureGetsTheFenceItsFrameNames) {
    SharedFence first;
    SharedFence second;
    Create(first);
    Create(second);
    Complete(second, 7);
    const Resolved before = Resolve(first.handle, 1);
    ASSERT_TRUE(before.ok);
    ASSERT_TRUE(before.fence);
    EXPECT_EQ(before.fence->GetCompletedValue(), 0u);
    const Resolved again = Resolve(first.handle, 2);
    EXPECT_EQ(again.fence.Get(), before.fence.Get()) << "opened once";
    EXPECT_EQ(again.texture.Get(), before.texture.Get());

    const Resolved after = Resolve(second.handle, 7);
    ASSERT_TRUE(after.ok);
    EXPECT_EQ(after.texture.Get(), before.texture.Get());
    ASSERT_TRUE(after.fence);
    EXPECT_EQ(after.fence->GetCompletedValue(), 7u);
}

TEST_F(FrameFenceAcquisitionTest, AFrameWhoseFenceCannotBeOpenedIsDeferredNotRead) {
    const auto refused = [&] {
        const Resolved frame = Resolve(notAFence_, 3);
        EXPECT_FALSE(frame.ok);
        EXPECT_TRUE(frame.deferred);
        EXPECT_FALSE(frame.texture);
        EXPECT_FALSE(frame.fence);
    };
    for (int attempt = 0; attempt < 6; ++attempt)
        refused();  // a texture that was never opened

    // The failures belong to that handle, not to the next one Windows gives the same value for a duplicate.
    SharedFence shared;
    Create(shared);
    const Resolved recovered = Resolve(shared.handle, 1);
    EXPECT_TRUE(recovered.ok);
    EXPECT_TRUE(recovered.fence);
    refused();  // the texture is open now, and so is another fence
    EXPECT_TRUE(Resolve(shared.handle, 1).ok);
}

// A handle is a number that means something in its own process only. When the producer's could not be duplicated, the
// same number was opened here: it named this process's own fence, long finished, and the frame was read too early.
TEST_F(FrameFenceAcquisitionTest, AnotherProcesssHandleIsNeverTakenForOneOfThisProcess) {
    SharedFence own;
    Create(own);
    Complete(own, 9);
    ASSERT_TRUE(Resolve(own.handle, 1).ok) << "the number is a fence in this process";

    constexpr uint32_t kSystemProcess = 4;  // nobody may duplicate its handles
    for (const uint32_t producer : {kSystemProcess, 0u}) {
        SCOPED_TRACE(producer);
        const Resolved frame = Resolve(own.handle, 1, producer);
        EXPECT_FALSE(frame.ok);
        EXPECT_TRUE(frame.deferred);
        EXPECT_FALSE(frame.texture);
        EXPECT_FALSE(frame.fence);
    }
    EXPECT_TRUE(Resolve(own.handle, 1).ok);
}

// The prewarm wrote the file's header from the first warm-up frame's description alone. When that frame could not be read
// and the next one was HDR or of another size, the recording kept what nobody had seen.
TEST_F(FrameFenceAcquisitionTest, ThePrewarmOpensTheOutputOnlyForAFrameThatCanBeRead) {
    namespace fs = std::filesystem;
    using ce::media::InjectVideoPreparation;
    const fs::path directory = fs::path(MakeTestPath("inject_prewarm_output"));
    std::error_code ec;
    fs::remove_all(directory, ec);
    ASSERT_TRUE(fs::create_directories(directory, ec) || fs::exists(directory));
    const std::string ini = MakeTestPath("inject_prewarm_output.ini");
    WriteTextFile(ini, "[Video]\n");
    AppConfig config;
    LoadConfig(ini, config);
    DeleteFileA(ini.c_str());
    config.video.outputDir = directory.string();
    config.video.container = "mkv";
    config.video.captureCursor = false;

    SharedFence shared;
    Create(shared);
    {
        MediaEngineInstance instance;
        VideoEncoder encoder(instance);
        ASSERT_TRUE(encoder.Init(config.video, 16, 16, config.video.fps, [](AVPacket*) {}));
        ASSERT_TRUE(encoder.Start());
        // As after a real codec open, with a stream a muxer accepts.
        AVFormatContext* format = VideoEncoderTestAccess::FormatContext(encoder);
        ASSERT_NE(format, nullptr);
        ASSERT_NE(VideoEncoderTestAccess::CodecContext(encoder), nullptr);
        VideoEncoderTestAccess::CodecContext(encoder)->time_base = {1, 60};
        AVStream* stream = avformat_new_stream(format, nullptr);
        ASSERT_NE(stream, nullptr);
        stream->time_base = {1, 60};
        stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        stream->codecpar->codec_id = AV_CODEC_ID_MJPEG;
        stream->codecpar->format = AV_PIX_FMT_YUVJ420P;
        stream->codecpar->width = stream->codecpar->height = 16;
        VideoEncoderTestAccess::SetStream(encoder, stream);
        VideoEncoderTestAccess::SetDevice(encoder, device_.Get(), context_.Get());
        VideoEncoderTestAccess::SetInitDone(encoder, true);

        VideoFrameSubmissionDesc frame;
        frame.textureHandle = reinterpret_cast<uint64_t>(textureHandle_);
        frame.fenceHandle = reinterpret_cast<uint64_t>(shared.handle);
        frame.fenceValue = 1;
        frame.sourcePid = GetCurrentProcessId();
        frame.width = frame.height = 16;
        frame.format = DXGI_FORMAT_B8G8R8A8_UNORM;

        const auto awaitsAnother = [&](const VideoFrameSubmissionDesc& candidate) {
            EXPECT_EQ(encoder.PrepareInjectVideo(candidate), InjectVideoPreparation::AwaitingFrame);
            EXPECT_FALSE(VideoEncoderTestAccess::OutputOpen(encoder));
            EXPECT_FALSE(encoder.WasLastFrameDeferred());
            EXPECT_TRUE(fs::is_empty(directory));
        };
        VideoFrameSubmissionDesc unreadable = frame;
        unreadable.textureHandle = 0;
        awaitsAnother(unreadable);
        unreadable = frame;
        unreadable.fenceHandle = reinterpret_cast<uint64_t>(notAFence_);
        awaitsAnother(unreadable);
        awaitsAnother(frame);  // the GPU still draws it

        Complete(shared, 1);
        EXPECT_EQ(encoder.PrepareInjectVideo(frame), InjectVideoPreparation::Prepared);
        EXPECT_TRUE(VideoEncoderTestAccess::OutputOpen(encoder));

        VideoEncoderTestAccess::SetInitDone(encoder, false);
        encoder.Cancel();
        encoder.Stop();
    }
    fs::remove_all(directory, ec);
}

}  // namespace

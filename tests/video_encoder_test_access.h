#pragma once

// The one definition of VideoEncoder's test friend: every test unit that needs
// it includes this header, so the friend struct stays ODR-consistent.

#include <atomic>
#include <chrono>
#include <string>

#include "mediaengine/video/video_encoder.h"
#include "mediaengine/video/video_encoder_internal.h"

struct VideoEncoderTestAccess {
    static void SetPreviousDeferral(VideoEncoder& encoder) {
        encoder.lastFrameDeferred.store(true, std::memory_order_relaxed);
    }
    // The inject first-frame path: initDone is still false, so Init runs again.
    static bool InitializeFirstInjectFrame(VideoEncoder& encoder, int width, int height) {
        return encoder.ReinitForFormatModeChange(encoder.currentIsHDR, encoder.currentUse10BitInput, width, height);
    }
    static ce::media::AutoEncoderBinding& AutoEncoder(VideoEncoder& encoder) { return encoder.autoEncoder; }
    static const std::string& EncoderName(const VideoEncoder& encoder) { return encoder.savedConfig.encoder; }
    static AVFormatContext* FormatContext(const VideoEncoder& encoder) { return encoder.fmtCtx; }
    static AVCodecContext* CodecContext(const VideoEncoder& encoder) { return encoder.codecCtx; }
    static AVStream* Stream(const VideoEncoder& encoder) { return encoder.stream; }
    static void SetStream(VideoEncoder& encoder, AVStream* stream) { encoder.stream = stream; }
    static void SetInitDone(VideoEncoder& encoder, bool done) { encoder.initDone = done; }
    static bool RecordingRequested(const VideoEncoder& encoder) {
        return encoder.recordingRequested.load(std::memory_order_acquire);
    }
    static bool OutputOpen(const VideoEncoder& encoder) { return encoder.fileOpened; }
    static bool OpenOutputAndWriteHeader(VideoEncoder& encoder) { return encoder.OpenOutputAndWriteHeader(); }
    static HandleFailureCache& HandleFailures(VideoEncoder& encoder) { return encoder.diagnostics.handleFailures; }
    static auto& FrameAnalysis(VideoEncoder& encoder) { return encoder.diagnostics.frameAnalysis; }
    // The inject input path on a device of the test's own.
    static void SetDevice(VideoEncoder& encoder, ID3D11Device5* device, ID3D11DeviceContext4* context) {
        device->AddRef();
        context->AddRef();
        encoder.d3d11Device = device;
        encoder.d3d11Context = context;
    }
    static bool ResolveFrameInput(VideoEncoder& encoder, HANDLE texture, HANDLE fence, uint64_t fenceValue,
                                  uint32_t sourcePid, ID3D11Texture2D** outTexture, ID3D11Fence** outFence) {
        encoder.lastFrameDeferred.store(false, std::memory_order_relaxed);
        return encoder.ResolveFrameInput(texture, fence, fenceValue, sourcePid, 0, false, 0, outTexture, outFence);
    }
    // Takes over the references of both, as EncodeFrame's fence step does; the texture is only kept on success.
    static bool WaitForFrameFence(VideoEncoder& encoder, ID3D11Fence* fence, uint64_t fenceValue,
                                  ID3D11Texture2D* texture) {
        FrameStats stats;
        std::chrono::high_resolution_clock::time_point afterFence;
        encoder.lastFrameDeferred.store(false, std::memory_order_relaxed);
        return encoder.WaitForFrameFence(fence, fenceValue, texture, stats, afterFence, nullptr, 0);
    }
};

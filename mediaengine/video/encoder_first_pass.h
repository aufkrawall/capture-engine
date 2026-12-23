#pragma once

// CE's own first pass for NVENC, in place of multipass=qres.
//
// NVENC's quarter-resolution first pass shrinks every frame on the 3D engine
// and evaluates the small encode there again, and the real encode waits for
// both. While a game fills the GPU, each turn can take a whole game frame
// (llm-wiki/nvenc-encoding.md "Own first pass"). Here CE draws the small frame
// in the GPU turn of the frame's conversion, and a second NVENC session (H.264,
// fastest preset, constant QP) encodes it on the encoder's own engine alone.
// The size of its packet says how hard the frame is compared to the last half
// second, and that moves the QP of the whole frame through the map NVENC takes
// anyway (FFmpeg patch 0010).
//
// Draw() runs on the capture thread under the caller's lock on the context,
// Submit() and TakeOffset() on the encoder thread, once per submitted frame and
// in the same order.

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "encoder_device_bridge.h"

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace ce::media {

// From the size of a frame in the first pass to the QP offset of the real one.
class FirstPassRateModel {
public:
    // `perOctave` is the offset of a frame twice as hard as the recent ones.
    FirstPassRateModel(double perOctave, int fps);
    int OffsetFor(double bits);
    // For a frame that shows the same picture again.
    int LastOffset() const {
        return last_;
    }

private:
    double perOctave_;
    double weight_;
    double mean_ = 0.0;
    int frames_ = 0;
    bool afterSpike_ = false;
    int last_ = 0;
};
double FirstPassQpPerOctave(const char* encoderName);

class EncoderFirstPass {
public:
    EncoderFirstPass() = default;
    ~EncoderFirstPass();
    EncoderFirstPass(const EncoderFirstPass&) = delete;
    EncoderFirstPass& operator=(const EncoderFirstPass&) = delete;

    // For frames of `frameFormat` (NV12 or P010) with D3D11_BIND_SHADER_RESOURCE on `workDevice`.
    bool Init(ID3D11Device* workDevice, const char* encoderName, DXGI_FORMAT frameFormat, int width, int height,
              int fps, std::string* error);
    void Release();
    bool Active() const {
        return codec_ != nullptr;
    }
    // The device of the small encode, nullptr while inactive.
    ID3D11Device* EncoderDevice() const {
        return bridge_.EncoderDevice();
    }
    int Width() const {
        return width_;
    }
    int Height() const {
        return height_;
    }

    // Queues the small version of `frame` behind everything drawn into it so far. The caller owns the result, nullptr
    // on failure.
    AVFrame* Draw(ID3D11DeviceContext* context, ID3D11Texture2D* frame);
    // Hands a small frame, whose drawing is complete, to NVENC.
    bool Submit(AVFrame* smallFrame);
    // The QP offset of the oldest submitted frame. Waits for its encode, which needs no turn on the 3D engine.
    int TakeOffset();
    int LastOffset() const {
        return model_.LastOffset();
    }

    // Read after the encoder thread ended.
    struct Summary {
        uint64_t frames = 0;
        uint64_t failed = 0;
        double bits = 0.0;
        int lowestOffset = 0;
        int highestOffset = 0;
        uint64_t waitedUs = 0;
        uint64_t waitedMaxUs = 0;
    };
    const Summary& Totals() const {
        return summary_;
    }

private:
    struct Target {
        ID3D11Texture2D* encoderTexture = nullptr;
        ID3D11Texture2D* workTexture = nullptr;
        ID3D11RenderTargetView* luma = nullptr;
    };
    bool OpenCodec(int fps, std::string* error);
    ID3D11RenderTargetView* TargetFor(ID3D11DeviceContext* context, ID3D11Texture2D* encoderTexture);

    // A device of its own: on the real encoder's, each result comes about 3 ms later and both encodes get 2% slower.
    EncoderDeviceBridge bridge_;
    ID3D11Device* workDevice_ = nullptr;
    ID3D11VertexShader* vertexShader_ = nullptr;
    ID3D11PixelShader* pixelShader_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    DXGI_FORMAT viewFormat_ = DXGI_FORMAT_UNKNOWN;
    int width_ = 0;
    int height_ = 0;
    std::vector<Target> targets_;  // capture thread

    AVBufferRef* frames_ = nullptr;
    AVCodecContext* codec_ = nullptr;
    AVPacket* packet_ = nullptr;
    int64_t nextPts_ = 0;  // from here on: encoder thread
    FirstPassRateModel model_{0.0, 0};
    Summary summary_;
};

}  // namespace ce::media

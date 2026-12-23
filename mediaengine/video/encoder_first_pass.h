#pragma once

// CE's own first pass for NVENC, in place of multipass=qres and of the analysis
// behind NVENC's lookahead.
//
// NVENC's quarter-resolution first pass shrinks every frame on the 3D engine
// and evaluates the small encode there again, and the real encode waits for
// both. While a game fills the GPU, each turn can take a whole game frame
// (llm-wiki/nvenc-encoding.md "Own first pass"). Here CE draws the small frame
// in the GPU turn of the frame's conversion, and a second NVENC session (H.264,
// fastest preset, constant QP) encodes it on the encoder's own engine alone.
// The size of its packet says how hard the frame is compared to the last half
// second, and that moves the QP of the whole frame through the map NVENC takes
// anyway (FFmpeg patch 0010). What prediction left over in each block (patch
// 0013, RTX 40 and later) says for the lookahead how much of the frames before
// is still in use; NVENC's own evaluates every frame on the 3D engine.
//
// Draw() runs on the capture thread under the caller's lock on the context,
// Submit() and Take() on the encoder thread, once per submitted frame and in
// the same order.

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "encoder_block_activity.h"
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
    struct Settings {
        int fps = 0;
        bool frameOffsets = true;  // multipass=qres
        size_t framesAhead = 0;    // lookahead; 0: none
        size_t framesAtOnce = 8;   // small frames drawn or encoding at the same time, at most kMaxFramesAtOnce
    };
    static constexpr size_t kMaxFramesAtOnce = 56;  // FFmpeg allows 64 surfaces
    struct Forecast {
        int frameOffset = 0;
        FollowingCosts following;
    };

    EncoderFirstPass() = default;
    ~EncoderFirstPass();
    EncoderFirstPass(const EncoderFirstPass&) = delete;
    EncoderFirstPass& operator=(const EncoderFirstPass&) = delete;

    // For frames of `frameFormat` (NV12 or P010) with D3D11_BIND_SHADER_RESOURCE on `workDevice`. Where NVENC does not
    // report what blocks cost, FramesAhead() is 0 afterwards.
    bool Init(ID3D11Device* workDevice, const char* encoderName, DXGI_FORMAT frameFormat, int width, int height,
              const Settings& settings, std::string* error);
    void Release();
    bool Active() const {
        return codec_ != nullptr;
    }
    // The device of the small encode, nullptr while inactive.
    ID3D11Device* EncoderDevice() const {
        return bridge_.EncoderDevice();
    }
    size_t FramesAhead() const {
        return settings_.framesAhead;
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
    // Hands a small frame, whose drawing is complete, to NVENC. nullptr stands for a frame without one, which shows the
    // picture of the frame before it.
    void Submit(AVFrame* smallFrame);
    // For the oldest frame not taken yet, from it and up to FramesAhead() submitted after it. Waits for their encodes,
    // which need no turn on the 3D engine.
    Forecast Take();

    // Read after the encoder thread ended.
    struct Summary {
        uint64_t frames = 0;
        uint64_t failed = 0;
        int lastError = 0;  // FFmpeg's, of a failed frame
        size_t openedLate = 0;  // textures Init() had not opened yet: each can hold up the capture thread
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
        ID3D11RenderTargetView* chroma = nullptr;  // until the first Draw() has made it grey
    };
    // A submitted frame until its Take().
    struct Pending {
        bool encoding = false;  // its packet is still to come
        double bits = 0.0;      // 0: the frame before it once more
        std::shared_ptr<const std::vector<float>> costs;
    };
    bool OpenCodec(std::string* error);
    void WarmUp();
    void Receive(Pending& frame);
    Target* TargetFor(ID3D11Texture2D* encoderTexture);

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
    Settings settings_;
    int64_t nextPts_ = 0;  // from here on: encoder thread
    std::deque<Pending> pending_;
    FirstPassRateModel model_{0.0, 0};
    Summary summary_;
};

}  // namespace ce::media

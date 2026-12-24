#pragma once

// CE's own first pass for NVENC, in place of multipass=qres and of the analysis
// behind NVENC's lookahead.
//
// NVENC's quarter-resolution first pass shrinks every frame on the 3D engine
// and evaluates the small encode there again, and the real encode waits for
// both: two turns on an engine a game may keep busy for a whole game frame
// (measurements: llm-wiki/nvenc-encoding.md "Own first pass"). Here the small
// frame is drawn in the turn of the frame's conversion, and NVENC compares it
// with the one before on its own engine alone (nvenc_motion_search.h). What
// prediction leaves over in total says how hard the frame is compared to the
// last half second, and that moves the QP of the whole frame through the map
// NVENC takes anyway (FFmpeg patch 0010). What it leaves over in each block
// says for the lookahead how much of the frames before is still in use; NVENC's
// own evaluates every frame on the 3D engine.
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
#include "nvenc_motion_search.h"

struct AVBufferRef;
struct AVFrame;

namespace ce::media {

// From how hard a frame is in the first pass to the QP offset of the real one.
class FirstPassRateModel {
public:
    // `perOctave` is the offset of a frame twice as hard as the recent ones.
    FirstPassRateModel(double perOctave, int fps);
    // `effort` in any unit that doubles with the bits a frame needs.
    int OffsetFor(double effort);
    // For a frame that shows the same picture again.
    int LastOffset() const {
        return last_;
    }

private:
    double perOctave_;
    double weight_;
    double mean_ = 0.0;  // 0: no frame yet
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
        size_t framesAtOnce = 8;   // small frames drawn or compared at the same time
    };
    struct Forecast {
        int frameOffset = 0;
        FollowingCosts following;
    };

    EncoderFirstPass();  // with NvencMotionSearch
    explicit EncoderFirstPass(std::unique_ptr<MotionSearch> search);
    ~EncoderFirstPass();
    EncoderFirstPass(const EncoderFirstPass&) = delete;
    EncoderFirstPass& operator=(const EncoderFirstPass&) = delete;

    // For frames of `frameFormat` (NV12 or P010) with D3D11_BIND_SHADER_RESOURCE on `workDevice`.
    // False also when the motion search opens but not one search works.
    bool Init(ID3D11Device* workDevice, const char* encoderName, DXGI_FORMAT frameFormat, int width, int height,
              const Settings& settings, std::string* error);
    void Release();
    bool Active() const {
        return search_->Active();
    }
    // The device of the small frames, nullptr while inactive.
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
    // Starts the comparison of a small frame, whose drawing is complete, with the one before. nullptr stands for a frame
    // without one, which shows the picture of the frame before it.
    void Submit(AVFrame* smallFrame);
    // For the oldest frame not taken yet, from it and up to FramesAhead() submitted after it. Waits for NVENC,
    // which needs no turn on the 3D engine for them.
    Forecast Take();

    // Read after the encoder thread ended.
    struct Summary {
        uint64_t frames = 0;  // compared: neither the first one nor repeats
        uint64_t failed = 0;
        int lastError = 0;  // NVENC's status for a failed one
        size_t openedLate = 0;  // textures Init() had not opened yet: each can hold up the capture thread
        double left = 0.0;  // per pixel, summed over the frames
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
    using SmallFrame = std::shared_ptr<AVFrame>;
    // A submitted frame until its Take().
    struct Pending {
        bool searching = false;
        SmallFrame picture;  // both stay as they are until the search is done
        SmallFrame reference;
        double effort = 0.0;  // 0: the frame before it once more
        std::shared_ptr<const std::vector<float>> costs;
    };
    bool CreateSmallFrames(std::string* error);
    bool WarmUp();
    void Receive(Pending& frame);
    void CountFailure();
    Target* TargetFor(ID3D11Texture2D* encoderTexture);

    // A device of its own: on the real encoder's, results came about 3 ms later and slowed it down by 2%.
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
    Settings settings_;
    std::unique_ptr<MotionSearch> search_;  // never null; from here on: encoder thread
    SmallFrame previous_;
    std::deque<Pending> pending_;
    FirstPassRateModel model_{0.0, 0};
    Summary summary_;
};

}  // namespace ce::media

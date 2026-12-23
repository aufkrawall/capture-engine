#pragma once

// CE's own adaptive quantization for NVENC, spatial and temporal, and the map
// its lookahead ends in.
//
// NVENC computes its AQ on the 3D/compute engine for every frame, and the
// encode waits for it. While a game fills the GPU that turn comes late or once
// per game frame, and the encoder starves although its own engine is idle
// (measurements: llm-wiki/nvenc-encoding.md "Own adaptive quantization"). What
// AQ decides is simple. Spatial: finer steps for flat blocks, coarser ones
// where detail hides the difference. Temporal: finer steps for detail that
// stays, because the following frames are predicted from it. So CE measures
// both in one small draw right behind the frame's conversion, in the same GPU
// turn, and hands NVENC finished per-block QP deltas (FFmpeg patch 0010), which
// cost no GPU turn. With the costs of the next frames (encoder_first_pass.h)
// blocks they still use get finer steps as well: NVENC's lookahead without its
// work on the 3D engine.
//
// Measure() runs on the capture thread, TakeQpMap() on the encoder thread once
// the frame's fence is complete, both under the caller's lock on the context.

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct AVBufferRef;
struct AVFrame;

namespace ce::media {

// The blocks NVENC takes one QP delta for: AV1 64x64, HEVC 32x32, H.264 16x16.
struct QpMapGrid {
    int block = 0;  // 0: not an NVENC encoder
    int columns = 0;
    int rows = 0;
    size_t Size() const {
        return static_cast<size_t>(columns) * static_cast<size_t>(rows);
    }
};
QpMapGrid QpMapGridFor(const char* encoderName, int width, int height);

// How far the measurements move a block's QP. 0 switches a part off.
struct AqWeights {
    double perActivity = 0.0;  // per doubling of a block's variance
    double perChange = 0.0;    // per doubling of a block's change against what its detail allows
    double perUse = 0.0;       // per doubling of the frames that use a block, itself included
};
// `aqStrength` is NVENC's scale for the spatial part (1..15, 8 is its default; 0 chooses the default). NVENC has none
// for the temporal part and the lookahead.
AqWeights AqWeightsFor(const char* encoderName, bool spatial, int aqStrength, bool temporal, bool lookahead = false);

struct BlockMeasurement {
    float activity;  // mean log2 variance
    float change;    // mean absolute difference to the previous frame, 10-bit codes
};
// What prediction from the frame before left over in the next frames, per 64x64 pixels: mean absolute transformed
// difference per pixel of the small first pass, whose prediction follows motion.
struct FollowingCosts {
    static constexpr int kCell = 64;
    int columns = 0;
    int rows = 0;
    // In display order. nullptr: a frame that shows the same picture again, all of it used.
    std::vector<std::shared_ptr<const std::vector<float>>> frames;
};
// Deltas around the frame's mean, so the rate control's own QP stays the average, plus `frameOffset` for all.
// `blocks` holds grid.rows rows, `rowPitch` bytes apart. A frame without a predecessor has no change to go by.
// Returns the doublings of a block's uses, the frame's mean; 0 without a lookahead.
double BlocksToQpDeltas(const BlockMeasurement* blocks, size_t rowPitch, const QpMapGrid& grid, const AqWeights& weights,
                      bool hasPrevious, int frameOffset, const FollowingCosts& following, int8_t* deltas);

// A map that moves the whole frame by `delta`, for AVFrame.opaque_ref. nullptr when out of memory.
AVBufferRef* UniformQpMap(const QpMapGrid& grid, int delta);

class EncoderBlockActivity {
public:
    static constexpr int kNoMeasurement = -1;

    EncoderBlockActivity() = default;
    ~EncoderBlockActivity();
    EncoderBlockActivity(const EncoderBlockActivity&) = delete;
    EncoderBlockActivity& operator=(const EncoderBlockActivity&) = delete;

    // For frames of `frameFormat` (NV12 or P010), whose textures need
    // D3D11_BIND_SHADER_RESOURCE. Compiles nothing in a normal build.
    bool Init(ID3D11Device* device, const char* encoderName, DXGI_FORMAT frameFormat, int width, int height,
              const AqWeights& weights, std::string* error);
    void Release();
    bool Active() const {
        return pixelShader_ != nullptr;
    }

    // Queues the measurement of `frame` behind everything drawn into it so far. The id goes to exactly one of
    // TakeQpMap() and Discard(); kNoMeasurement on failure, which both accept. `owner` keeps the texture from being
    // written again: with a temporal part a reference is held until the next frame was compared with it.
    int Measure(ID3D11DeviceContext* context, ID3D11Texture2D* frame, const AVFrame* owner);
    // The last measurement once more, for a frame that repeats the same picture. Compared with its own source it would
    // look like a still scene.
    int MeasureRepeat(ID3D11DeviceContext* context);
    // Frames this object keeps out of the encoder's pool.
    size_t HeldFrames() const {
        return previousOwner_ ? 1 : 0;
    }
    // The map for AVFrame.opaque_ref, owned by the caller. nullptr when there is none: the frame then encodes
    // without deltas.
    AVBufferRef* TakeQpMap(ID3D11DeviceContext* context, int measurement, int frameOffset = 0,
                           const FollowingCosts& following = {});
    void Discard(int measurement);
    // The longest TakeQpMap() waited for the finished measurement. Read it after the encoder thread ended.
    uint64_t ReadbackMaxUs() const {
        return readbackMaxUs_;
    }
    // How many frames use a block on average, by the lookahead; 1 without one. Read it after the encoder thread ended.
    double MeanUses() const;

private:
    struct Readback {
        ID3D11Texture2D* texture = nullptr;
        bool hasPrevious = false;
    };
    int QueueReadback(ID3D11DeviceContext* context);
    void KeepAsPrevious(ID3D11ShaderResourceView* view, const AVFrame* owner);

    ID3D11Device* device_ = nullptr;
    ID3D11VertexShader* vertexShader_ = nullptr;
    ID3D11PixelShader* pixelShader_ = nullptr;
    ID3D11Texture2D* target_ = nullptr;
    ID3D11RenderTargetView* targetView_ = nullptr;
    DXGI_FORMAT viewFormat_ = DXGI_FORMAT_UNKNOWN;
    QpMapGrid grid_;
    AqWeights weights_;
    ID3D11ShaderResourceView* previousView_ = nullptr;  // capture thread
    AVFrame* previousOwner_ = nullptr;
    bool hasMeasured_ = false;
    bool measuredWithPrevious_ = false;  // what target_ holds
    uint64_t readbackMaxUs_ = 0;  // these three: encoder thread
    double usesSum_ = 0.0;
    uint64_t mapped_ = 0;

    std::mutex mutex_;  // readbacks_, free_: measured on one thread, taken on another
    std::vector<Readback> readbacks_;
    std::vector<int> free_;
};

}  // namespace ce::media

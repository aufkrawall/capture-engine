#pragma once

// CE's own spatial adaptive quantization for NVENC.
//
// NVENC computes its AQ on the 3D/compute engine for every frame, and the
// encode waits for it. While a game fills the GPU that turn comes late or once
// per game frame, and the encoder starves although its own engine is idle
// (measurements: llm-wiki/nvenc-encoding.md "Own adaptive quantization"). What
// AQ decides is simple: finer steps for flat blocks, coarser ones where detail
// hides the difference. So CE measures the detail itself in one small draw
// right behind the frame's conversion, in the same GPU turn, and hands NVENC
// finished per-block QP deltas (FFmpeg patch 0010), which cost no GPU turn.
//
// Measure() runs on the capture thread, TakeQpMap() on the encoder thread once
// the frame's fence is complete, both under the caller's lock on the context.

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct AVBufferRef;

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

// QP steps per doubling of a block's variance. `aqStrength` is NVENC's scale
// (1..15, 8 is its default; 0 chooses the default).
double QpDeltaPerActivity(const char* encoderName, int aqStrength);

// Deltas around the frame's mean, so the rate control's own QP stays the
// average. `activity` holds grid.rows rows of floats, `rowPitch` bytes apart.
void ActivityToQpDeltas(const float* activity, size_t rowPitch, const QpMapGrid& grid, double deltaPerActivity,
                        int8_t* deltas);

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
              int aqStrength, std::string* error);
    void Release();
    bool Active() const {
        return pixelShader_ != nullptr;
    }

    // Queues the measurement of `frame` behind everything drawn into it so far. The id goes to exactly one of
    // TakeQpMap() and Discard(); kNoMeasurement on failure, which both accept.
    int Measure(ID3D11DeviceContext* context, ID3D11Texture2D* frame);
    // The map for AVFrame.opaque_ref, owned by the caller. nullptr when there is none: the frame then encodes
    // without deltas.
    AVBufferRef* TakeQpMap(ID3D11DeviceContext* context, int measurement);
    void Discard(int measurement);
    // The longest TakeQpMap() waited for the finished measurement. Read it after the encoder thread ended.
    uint64_t ReadbackMaxUs() const {
        return readbackMaxUs_;
    }

private:
    int AcquireReadback();

    ID3D11Device* device_ = nullptr;
    ID3D11VertexShader* vertexShader_ = nullptr;
    ID3D11PixelShader* pixelShader_ = nullptr;
    ID3D11Texture2D* target_ = nullptr;
    ID3D11RenderTargetView* targetView_ = nullptr;
    DXGI_FORMAT viewFormat_ = DXGI_FORMAT_UNKNOWN;
    QpMapGrid grid_;
    double deltaPerActivity_ = 0.0;
    uint64_t readbackMaxUs_ = 0;  // encoder thread

    std::mutex mutex_;  // readbacks_, free_
    std::vector<ID3D11Texture2D*> readbacks_;
    std::vector<int> free_;
};

}  // namespace ce::media

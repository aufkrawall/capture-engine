#include "encoder_block_activity.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "encoder_block_activity_shader.h"
#include "runtime_shader_compiler.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

namespace ce::media {

namespace {

constexpr int kDefaultStrength = 8;  // NVENC's own default
// A block differs from the frame's mean by at most this many doublings of its variance, and of its change.
constexpr double kMaxActivityOffset = 15.0;
constexpr double kMaxChangeOffset = 4.0;
// Changes far below one 8-bit code are capture noise and rounding, not motion.
constexpr double kChangeFloor = 2.5;
// What is left of a block in the small first pass when nothing of it could be predicted, per 10-bit code of its
// deviation. Measured at scene cuts.
constexpr double kCostOfDetail = 0.5;
constexpr double kCostFloor = 1.25;

template <typename T>
void SafeRelease(T*& object) {
    if (object) {
        object->Release();
        object = nullptr;
    }
}

bool Fail(std::string* error, const char* what, HRESULT hr) {
    if (error) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s HR=0x%08lX", what, static_cast<unsigned long>(hr));
        *error = text;
    }
    return false;
}

int BlockSize(const char* encoderName) {
    const std::string name = encoderName ? encoderName : "";
    return name == "av1_nvenc" ? 64 : name == "hevc_nvenc" ? 32 : name == "h264_nvenc" ? 16 : 0;
}

// The view that reads a frame's luma plane.
DXGI_FORMAT LumaViewFormat(DXGI_FORMAT frameFormat) {
    switch (frameFormat) {
        case DXGI_FORMAT_NV12:
            return DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_P010:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

const char* PixelShaderEntry(int block, bool withChange) {
    if (withChange)
        return block == 64 ? "PS_Change64" : block == 32 ? "PS_Change32" : "PS_Change16";
    return block == 64 ? "PS_Activity64" : block == 32 ? "PS_Activity32" : "PS_Activity16";
}

// How much more a block changes than its detail makes likely: an error in detail that stays is copied into every
// following frame, one in a block that changes anyway is replaced.
double ChangeAgainstDetail(const BlockMeasurement& block) {
    return std::log2(block.change + kChangeFloor) - 0.5 * block.activity;
}

// How many frames use a block, itself included, as a power of two. A following frame uses as much of it as its
// prediction saved: what is left over there against the most a block of this detail can cost.
double LogUses(const BlockMeasurement& block, const QpMapGrid& grid, int x, int y, const FollowingCosts& following) {
    const int column = std::min(x * grid.block / FollowingCosts::kCell, following.columns - 1);
    const int row = std::min(y * grid.block / FollowingCosts::kCell, following.rows - 1);
    const size_t cell = static_cast<size_t>(row) * static_cast<size_t>(following.columns) + static_cast<size_t>(column);
    const double unpredicted = kCostOfDetail * std::exp2(0.5 * block.activity) + kCostFloor;
    double kept = 1.0;
    double uses = 1.0;
    for (const auto& costs : following.frames) {
        if (costs)
            kept *= std::max(0.0, 1.0 - (*costs)[cell] / unpredicted);
        uses += kept;
    }
    return std::log2(uses);
}

}  // namespace

QpMapGrid QpMapGridFor(const char* encoderName, int width, int height) {
    QpMapGrid grid;
    grid.block = BlockSize(encoderName);
    if (grid.block == 0 || width <= 0 || height <= 0)
        return {};
    grid.columns = (width + grid.block - 1) / grid.block;
    grid.rows = (height + grid.block - 1) / grid.block;
    return grid;
}

AqWeights AqWeightsFor(const char* encoderName, bool spatial, int aqStrength, bool temporal, bool lookahead) {
    // AV1's deltas count in steps of its 0..255 quantizer index, HEVC's and H.264's in QP (0..51). The spatial part does
    // as much for flat areas as NVENC's AQ at its default strength; H.264's small blocks differ more from each other.
    // The temporal part is where the picture gained most at the same bitrate (llm-wiki/nvenc-encoding.md).
    const int block = BlockSize(encoderName);
    AqWeights weights;
    if (block != 0 && spatial) {
        const int strength = aqStrength <= 0 ? kDefaultStrength : std::min(aqStrength, 15);
        weights.perActivity = (block == 64 ? 4.0 : block == 32 ? 0.5 : 0.25) * strength / kDefaultStrength;
    }
    if (block != 0 && temporal)
        weights.perChange = block == 64 ? 8.0 : block == 32 ? 1.0 : 0.5;
    if (block != 0 && lookahead)
        weights.perUse = block == 64 ? 12.0 : block == 32 ? 2.0 : 1.0;
    return weights;
}

double BlocksToQpDeltas(const BlockMeasurement* blocks, size_t rowPitch, const QpMapGrid& grid, const AqWeights& weights,
                      bool hasPrevious, int frameOffset, const FollowingCosts& following, int8_t* deltas) {
    const auto row = [&](int index) {
        return reinterpret_cast<const BlockMeasurement*>(reinterpret_cast<const uint8_t*>(blocks) +
                                                         static_cast<size_t>(index) * rowPitch);
    };
    const double perChange = hasPrevious ? weights.perChange : 0.0;
    const bool ahead = weights.perUse != 0.0 && !following.frames.empty() && following.columns > 0 && following.rows > 0;
    std::vector<double> uses(ahead ? grid.Size() : 0);
    double activitySum = 0.0;
    double changeSum = 0.0;
    double usesSum = 0.0;
    size_t index = 0;
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.columns; ++x) {
            activitySum += row(y)[x].activity;
            if (perChange != 0.0)
                changeSum += ChangeAgainstDetail(row(y)[x]);
            if (ahead)
                usesSum += uses[index++] = LogUses(row(y)[x], grid, x, y, following);
        }
    }
    const double count = static_cast<double>(std::max<size_t>(grid.Size(), 1));
    const double meanActivity = activitySum / count;
    const double meanChange = changeSum / count;
    const double meanUses = usesSum / count;
    index = 0;
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.columns; ++x) {
            const BlockMeasurement& block = row(y)[x];
            double delta = weights.perActivity *
                           std::clamp(block.activity - meanActivity, -kMaxActivityOffset, kMaxActivityOffset);
            if (perChange != 0.0)
                delta += perChange *
                         std::clamp(ChangeAgainstDetail(block) - meanChange, -kMaxChangeOffset, kMaxChangeOffset);
            if (ahead)
                delta -= weights.perUse * (uses[index++] - meanUses);
            *deltas++ = static_cast<int8_t>(std::clamp<long>(std::lround(delta) + frameOffset, -127, 127));
        }
    }
    return meanUses;
}

AVBufferRef* UniformQpMap(const QpMapGrid& grid, int delta) {
    AVBufferRef* map = grid.Size() > 0 ? av_buffer_alloc(grid.Size()) : nullptr;
    if (map)
        std::memset(map->data, static_cast<int8_t>(std::clamp(delta, -127, 127)), grid.Size());
    return map;
}

EncoderBlockActivity::~EncoderBlockActivity() {
    Release();
}

void EncoderBlockActivity::Release() {
    SafeRelease(previousView_);
    av_frame_free(&previousOwner_);
    hasMeasured_ = false;
    std::lock_guard<std::mutex> lock(mutex_);
    for (Readback& readback : readbacks_)
        SafeRelease(readback.texture);
    readbacks_.clear();
    free_.clear();
    SafeRelease(targetView_);
    SafeRelease(target_);
    SafeRelease(pixelShader_);
    SafeRelease(vertexShader_);
    SafeRelease(device_);
    grid_ = {};
}

bool EncoderBlockActivity::Init(ID3D11Device* device, const char* encoderName, DXGI_FORMAT frameFormat, int width,
                                int height, const AqWeights& weights, std::string* error) {
    Release();
    viewFormat_ = LumaViewFormat(frameFormat);
    const QpMapGrid grid = QpMapGridFor(encoderName, width, height);
    if (!device || grid.Size() == 0 || viewFormat_ == DXGI_FORMAT_UNKNOWN)
        return Fail(error, "unsupported encoder, size or frame format", E_INVALIDARG);
    weights_ = weights;
    readbackMaxUs_ = 0;
    usesSum_ = 0.0;
    mapped_ = 0;
    device->AddRef();
    device_ = device;

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(grid.columns);
    desc.Height = static_cast<UINT>(grid.rows);
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &target_);
    if (SUCCEEDED(hr))
        hr = device->CreateRenderTargetView(target_, nullptr, &targetView_);
    if (FAILED(hr)) {
        Release();
        return Fail(error, "activity target", hr);
    }
    const ce::video_color::RuntimeShaderEntry entries[] = {{"VS_Activity", "vs_4_0"},
                                                           {PixelShaderEntry(grid.block, weights.perChange != 0.0), "ps_4_0"}};
    const bool created = ce::video_color::PrepareShaderBytecode(
        kEncoderBlockActivityShaderSource, std::strlen(kEncoderBlockActivityShaderSource), entries, 2, "BlockActivity",
        [&](const ce::video_color::ShaderBytecodeView* shaders) {
            hr = device->CreateVertexShader(shaders[0].data, shaders[0].size, nullptr, &vertexShader_);
            if (SUCCEEDED(hr))
                hr = device->CreatePixelShader(shaders[1].data, shaders[1].size, nullptr, &pixelShader_);
            return SUCCEEDED(hr);
        });
    if (!created) {
        Release();
        return Fail(error, "activity shaders", hr);
    }
    grid_ = grid;
    return true;
}

int EncoderBlockActivity::QueueReadback(ID3D11DeviceContext* context) {
    int index = kNoMeasurement;
    ID3D11Texture2D* texture = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (free_.empty()) {
            D3D11_TEXTURE2D_DESC desc = {};
            target_->GetDesc(&desc);
            desc.BindFlags = 0;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture)))
                return kNoMeasurement;
            readbacks_.push_back({texture, false});
            free_.push_back(static_cast<int>(readbacks_.size()) - 1);
        }
        index = free_.back();
        free_.pop_back();
        Readback& readback = readbacks_[static_cast<size_t>(index)];
        readback.hasPrevious = measuredWithPrevious_;
        texture = readback.texture;
    }
    context->CopyResource(texture, target_);
    return index;
}

int EncoderBlockActivity::Measure(ID3D11DeviceContext* context, ID3D11Texture2D* frame, const AVFrame* owner) {
    if (!Active() || !context || !frame)
        return kNoMeasurement;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = viewFormat_;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(device_->CreateShaderResourceView(frame, &viewDesc, &view)))
        return kNoMeasurement;

    // Every pass on this context sets what it uses, so nothing is restored but the bindings of the frames.
    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(grid_.columns);
    viewport.Height = static_cast<float>(grid_.rows);
    viewport.MaxDepth = 1.0f;
    ID3D11ShaderResourceView* views[] = {view, previousView_};
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &viewport);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetRenderTargets(1, &targetView_, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(vertexShader_, nullptr, 0);
    context->PSSetShader(pixelShader_, nullptr, 0);
    context->PSSetShaderResources(0, 2, views);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* noViews[] = {nullptr, nullptr};
    ID3D11RenderTargetView* noTarget = nullptr;
    context->PSSetShaderResources(0, 2, noViews);
    context->OMSetRenderTargets(1, &noTarget, nullptr);
    hasMeasured_ = true;
    measuredWithPrevious_ = previousView_ != nullptr;

    if (weights_.perChange != 0.0)
        KeepAsPrevious(view, owner);
    view->Release();
    return QueueReadback(context);
}

int EncoderBlockActivity::MeasureRepeat(ID3D11DeviceContext* context) {
    return Active() && context && hasMeasured_ ? QueueReadback(context) : kNoMeasurement;
}

// Without its own reference the frame's texture goes back to the pool once the encoder has read it.
void EncoderBlockActivity::KeepAsPrevious(ID3D11ShaderResourceView* view, const AVFrame* owner) {
    SafeRelease(previousView_);
    av_frame_free(&previousOwner_);
    previousOwner_ = owner ? av_frame_clone(owner) : nullptr;
    if (previousOwner_) {
        view->AddRef();
        previousView_ = view;
    }
}

AVBufferRef* EncoderBlockActivity::TakeQpMap(ID3D11DeviceContext* context, int measurement, int frameOffset,
                                             const FollowingCosts& following) {
    if (measurement == kNoMeasurement)
        return nullptr;
    Readback readback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        readback = readbacks_[static_cast<size_t>(measurement)];
    }
    AVBufferRef* map = nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    // The frame's fence is past the copy, so there is no GPU work left to wait for. D3D11_MAP_FLAG_DO_NOT_WAIT would
    // still refuse one frame in twenty: the driver's own record of the submission follows the fence a moment later.
    const auto start = std::chrono::steady_clock::now();
    const HRESULT hr = context->Map(readback.texture, 0, D3D11_MAP_READ, 0, &mapped);
    readbackMaxUs_ = std::max(readbackMaxUs_, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - start)
                                                  .count()));
    if (SUCCEEDED(hr)) {
        map = av_buffer_alloc(grid_.Size());
        if (map) {
            usesSum_ += BlocksToQpDeltas(static_cast<const BlockMeasurement*>(mapped.pData), mapped.RowPitch, grid_,
                                         weights_, readback.hasPrevious, frameOffset, following,
                                         reinterpret_cast<int8_t*>(map->data));
            ++mapped_;
        }
        context->Unmap(readback.texture, 0);
    }
    Discard(measurement);
    return map;
}

double EncoderBlockActivity::MeanUses() const {
    return mapped_ > 0 ? std::exp2(usesSum_ / static_cast<double>(mapped_)) : 1.0;
}

void EncoderBlockActivity::Discard(int measurement) {
    if (measurement == kNoMeasurement)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    free_.push_back(measurement);
}

}  // namespace ce::media

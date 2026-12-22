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
}

namespace ce::media {

namespace {

constexpr int kDefaultStrength = 8;  // NVENC's own default
// A block differs from the frame's mean by at most this many doublings of its variance.
constexpr double kMaxActivityOffset = 15.0;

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

const char* ActivityEntry(int block) {
    return block == 64 ? "PS_Activity64" : block == 32 ? "PS_Activity32" : "PS_Activity16";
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

double QpDeltaPerActivity(const char* encoderName, int aqStrength) {
    // AV1's deltas count in steps of its 0..255 quantizer index, HEVC's and H.264's in QP (0..51). Chosen to do as much
    // for flat areas as NVENC's AQ at its default strength; H.264's small blocks differ more from each other.
    const int block = BlockSize(encoderName);
    const double atDefault = block == 64 ? 4.0 : block == 32 ? 0.5 : 0.25;
    const int strength = aqStrength <= 0 ? kDefaultStrength : std::min(aqStrength, 15);
    return atDefault * strength / kDefaultStrength;
}

void ActivityToQpDeltas(const float* activity, size_t rowPitch, const QpMapGrid& grid, double deltaPerActivity,
                        int8_t* deltas) {
    const auto row = [&](int index) {
        return reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(activity) +
                                              static_cast<size_t>(index) * rowPitch);
    };
    double sum = 0.0;
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.columns; ++x)
            sum += row(y)[x];
    }
    const double mean = sum / static_cast<double>(std::max<size_t>(grid.Size(), 1));
    for (int y = 0; y < grid.rows; ++y) {
        for (int x = 0; x < grid.columns; ++x) {
            const double offset = std::clamp(row(y)[x] - mean, -kMaxActivityOffset, kMaxActivityOffset);
            const long delta = std::lround(offset * deltaPerActivity);
            *deltas++ = static_cast<int8_t>(std::clamp<long>(delta, -127, 127));
        }
    }
}

EncoderBlockActivity::~EncoderBlockActivity() {
    Release();
}

void EncoderBlockActivity::Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (ID3D11Texture2D*& readback : readbacks_)
        SafeRelease(readback);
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
                                int height, int aqStrength, std::string* error) {
    Release();
    viewFormat_ = LumaViewFormat(frameFormat);
    const QpMapGrid grid = QpMapGridFor(encoderName, width, height);
    if (!device || grid.Size() == 0 || viewFormat_ == DXGI_FORMAT_UNKNOWN)
        return Fail(error, "unsupported encoder, size or frame format", E_INVALIDARG);
    deltaPerActivity_ = QpDeltaPerActivity(encoderName, aqStrength);
    readbackMaxUs_ = 0;
    device->AddRef();
    device_ = device;

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(grid.columns);
    desc.Height = static_cast<UINT>(grid.rows);
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &target_);
    if (SUCCEEDED(hr))
        hr = device->CreateRenderTargetView(target_, nullptr, &targetView_);
    if (FAILED(hr)) {
        Release();
        return Fail(error, "activity target", hr);
    }
    const ce::video_color::RuntimeShaderEntry entries[] = {{"VS_Activity", "vs_4_0"},
                                                           {ActivityEntry(grid.block), "ps_4_0"}};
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

int EncoderBlockActivity::AcquireReadback() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!free_.empty()) {
        const int index = free_.back();
        free_.pop_back();
        return index;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    target_->GetDesc(&desc);
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* readback = nullptr;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &readback)))
        return kNoMeasurement;
    readbacks_.push_back(readback);
    return static_cast<int>(readbacks_.size()) - 1;
}

int EncoderBlockActivity::Measure(ID3D11DeviceContext* context, ID3D11Texture2D* frame) {
    if (!Active() || !context || !frame)
        return kNoMeasurement;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = viewFormat_;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(device_->CreateShaderResourceView(frame, &viewDesc, &view)))
        return kNoMeasurement;
    const int measurement = AcquireReadback();
    if (measurement == kNoMeasurement) {
        view->Release();
        return kNoMeasurement;
    }

    // Every pass on this context sets what it uses, so nothing is restored but the bindings of the frame.
    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(grid_.columns);
    viewport.Height = static_cast<float>(grid_.rows);
    viewport.MaxDepth = 1.0f;
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &viewport);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetRenderTargets(1, &targetView_, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(vertexShader_, nullptr, 0);
    context->PSSetShader(pixelShader_, nullptr, 0);
    context->PSSetShaderResources(0, 1, &view);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* noView = nullptr;
    ID3D11RenderTargetView* noTarget = nullptr;
    context->PSSetShaderResources(0, 1, &noView);
    context->OMSetRenderTargets(1, &noTarget, nullptr);
    view->Release();

    ID3D11Texture2D* readback = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        readback = readbacks_[static_cast<size_t>(measurement)];
    }
    context->CopyResource(readback, target_);
    return measurement;
}

AVBufferRef* EncoderBlockActivity::TakeQpMap(ID3D11DeviceContext* context, int measurement) {
    if (measurement == kNoMeasurement)
        return nullptr;
    ID3D11Texture2D* readback = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        readback = readbacks_[static_cast<size_t>(measurement)];
    }
    AVBufferRef* map = nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    // The frame's fence is past the copy, so there is no GPU work left to wait for. D3D11_MAP_FLAG_DO_NOT_WAIT would
    // still refuse one frame in twenty: the driver's own record of the submission follows the fence a moment later.
    const auto start = std::chrono::steady_clock::now();
    const HRESULT hr = context->Map(readback, 0, D3D11_MAP_READ, 0, &mapped);
    readbackMaxUs_ = std::max(readbackMaxUs_, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - start)
                                                  .count()));
    if (SUCCEEDED(hr)) {
        map = av_buffer_alloc(grid_.Size());
        if (map)
            ActivityToQpDeltas(static_cast<const float*>(mapped.pData), mapped.RowPitch, grid_, deltaPerActivity_,
                               reinterpret_cast<int8_t*>(map->data));
        context->Unmap(readback, 0);
    }
    Discard(measurement);
    return map;
}

void EncoderBlockActivity::Discard(int measurement) {
    if (measurement == kNoMeasurement)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    free_.push_back(measurement);
}

}  // namespace ce::media

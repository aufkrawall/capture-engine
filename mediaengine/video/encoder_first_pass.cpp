#include "encoder_first_pass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "encoder_first_pass_shader.h"
#include "encoder_pool_frame.h"
#include "runtime_shader_compiler.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

namespace ce::media {

namespace {

constexpr int kShrink = 4;
constexpr double kMaxOctaves = 3.0;
constexpr double kSpike = 2.2;               // times the mean: a scene cut, no new level
constexpr double kMeanSeconds = 0.5;
constexpr int kMinWidth = 160;               // NVENC's H.264 minimum is 145x49
constexpr int kMinHeight = 64;
static_assert(FollowingCosts::kCell == kShrink * NvencMotionSearch::kBlock);
// With this much left per pixel a block costs an encode next to nothing. What goes beyond follows the size of the same
// frame in a fast H.264 encode at QP 28 one to one, in moving, still and cut pictures.
constexpr float kFreeCost = 1.0f;
constexpr double kEmptyFrameEffort = 0.03;    // per block: that encode's size when nothing changes

template <typename T>
void SafeRelease(T*& object) {
    if (object) {
        object->Release();
        object = nullptr;
    }
}

bool Fail(std::string* error, const char* what, long code) {
    if (error) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s (0x%08lX)", what, static_cast<unsigned long>(code));
        *error = text;
    }
    return false;
}

DXGI_FORMAT LumaViewFormat(DXGI_FORMAT frameFormat) {
    return frameFormat == DXGI_FORMAT_NV12   ? DXGI_FORMAT_R8_UNORM
           : frameFormat == DXGI_FORMAT_P010 ? DXGI_FORMAT_R16_UNORM
                                             : DXGI_FORMAT_UNKNOWN;
}

void FreeFrame(AVFrame* frame) {
    av_frame_free(&frame);
}

ID3D11Texture2D* TextureOf(const AVFrame& frame) {
    return reinterpret_cast<ID3D11Texture2D*>(frame.data[0]);
}

// A quarter, rounded up to the even number 4:2:0 needs.
int Shrunk(int size) {
    return (size + 2 * kShrink - 1) / (2 * kShrink) * 2;
}

}  // namespace

double FirstPassQpPerOctave(const char* encoderName) {
    // AV1 counts in steps of its 0..255 quantizer index, HEVC and H.264 in QP. Lower bitrate peaks than NVENC's own
    // passes at no loss in quality (llm-wiki/nvenc-encoding.md "Own first pass").
    const std::string name = encoderName ? encoderName : "";
    return name == "av1_nvenc" ? 6.0 : name == "hevc_nvenc" || name == "h264_nvenc" ? 1.5 : 0.0;
}

FirstPassRateModel::FirstPassRateModel(double perOctave, int fps)
    : perOctave_(perOctave), weight_(1.0 / std::max(kMeanSeconds * fps, 8.0)) {}

int FirstPassRateModel::OffsetFor(double effort) {
    effort = std::max(effort, 1e-6);
    if (mean_ == 0.0) {
        mean_ = effort;
        return last_ = 0;
    }
    last_ = static_cast<int>(std::lround(perOctave_ * std::clamp(std::log2(effort / mean_), -kMaxOctaves, kMaxOctaves)));
    // A single hard frame is a scene cut and says nothing about the next ones; a second one is a new level.
    const bool spike = effort > kSpike * mean_;
    if (!spike || afterSpike_)
        mean_ += (effort - mean_) * weight_;
    afterSpike_ = spike;
    return last_;
}

EncoderFirstPass::EncoderFirstPass() : EncoderFirstPass(std::make_unique<NvencMotionSearch>()) {}

EncoderFirstPass::EncoderFirstPass(std::unique_ptr<MotionSearch> search) : search_(std::move(search)) {}

EncoderFirstPass::~EncoderFirstPass() {
    Release();
}

void EncoderFirstPass::Release() {
    search_->Close();
    pending_.clear();
    previous_.reset();
    av_buffer_unref(&frames_);
    for (Target& target : targets_) {
        SafeRelease(target.chroma);
        SafeRelease(target.luma);
        SafeRelease(target.workTexture);
        SafeRelease(target.encoderTexture);
    }
    targets_.clear();
    settings_ = {};
    SafeRelease(sampler_);
    SafeRelease(pixelShader_);
    SafeRelease(vertexShader_);
    SafeRelease(workDevice_);
    bridge_.Reset();
}

bool EncoderFirstPass::Init(ID3D11Device* workDevice, const char* encoderName, DXGI_FORMAT frameFormat, int width,
                            int height, const Settings& settings, std::string* error) {
    Release();
    viewFormat_ = LumaViewFormat(frameFormat);
    const double perOctave = FirstPassQpPerOctave(encoderName);
    width_ = Shrunk(width);
    height_ = Shrunk(height);
    if (!workDevice || perOctave == 0.0 || viewFormat_ == DXGI_FORMAT_UNKNOWN)
        return Fail(error, "unsupported encoder or frame format", E_INVALIDARG);
    if (width_ < kMinWidth || height_ < kMinHeight)
        return Fail(error, "frame too small", E_INVALIDARG);
    if (!bridge_.Create(workDevice, error))
        return false;
    workDevice->AddRef();
    workDevice_ = workDevice;
    settings_ = settings;
    settings_.framesAtOnce = std::max(settings.framesAtOnce, settings.framesAhead + 2);
    model_ = FirstPassRateModel(settings.frameOffsets ? perOctave : 0.0, settings.fps);
    summary_ = {};

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - every enum is set below
    D3D11_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    HRESULT hr = workDevice->CreateSamplerState(&sampler, &sampler_);
    const ce::video_color::RuntimeShaderEntry entries[] = {{"VS_FirstPass", "vs_4_0"}, {"PS_FirstPass", "ps_4_0"}};
    const bool created =
        SUCCEEDED(hr) &&
        ce::video_color::PrepareShaderBytecode(
            kEncoderFirstPassShaderSource, std::strlen(kEncoderFirstPassShaderSource), entries, 2, "FirstPass",
            [&](const ce::video_color::ShaderBytecodeView* shaders) {
                hr = workDevice->CreateVertexShader(shaders[0].data, shaders[0].size, nullptr, &vertexShader_);
                if (SUCCEEDED(hr))
                    hr = workDevice->CreatePixelShader(shaders[1].data, shaders[1].size, nullptr, &pixelShader_);
                return SUCCEEDED(hr);
            });
    if (!created) {
        Release();
        return Fail(error, "first pass shaders", hr);
    }
    if (!CreateSmallFrames(error)) {
        Release();
        return false;
    }
    if (!WarmUp()) {
        const int status = search_->LastError();
        Release();
        return Fail(error, "motion search opens but does not work, NVENC status", status);
    }
    return true;
}

bool EncoderFirstPass::CreateSmallFrames(std::string* error) {
    AVBufferRef* device = WrapEncoderDevice(bridge_.EncoderDevice());
    if (device)
        frames_ = AllocateD3D11FramesContext(device, AV_PIX_FMT_NV12, width_, height_, kEncoderBridgePoolMiscFlags);
    av_buffer_unref(&device);  // the frames keep it
    if (!frames_)
        return Fail(error, "small frames for NVENC", E_OUTOFMEMORY);
    return search_->Open(bridge_.EncoderDevice(), width_, height_, settings_.framesAtOnce, error);
}

// Before the recording's first frame NVENC sees every texture once. The first search takes a turn on the 3D engine, and
// opening a texture on CE's device while NVENC works kept the capture thread for up to 98 ms beside a full GPU.
// False when no search worked: the caller then leaves the work to NVENC instead of recording without it.
bool EncoderFirstPass::WarmUp() {
    std::vector<SmallFrame> textures;  // held until all are there: the pool would hand out the same one again
    while (textures.size() <= settings_.framesAtOnce) {  // one more: the reference of the oldest
        AVFrame* frame = av_frame_alloc();
        const bool taken = frame && GetEncoderPoolFrame(frames_, frame) >= 0;
        SmallFrame texture(frame, FreeFrame);
        if (!taken || !TargetFor(TextureOf(*frame)))
            break;
        textures.push_back(std::move(texture));
    }
    size_t searching = 0;
    size_t worked = 0;
    for (size_t index = 1; index < textures.size(); ++index)
        searching += search_->Start(TextureOf(*textures[index]), TextureOf(*textures[index - 1]));
    for (; searching > 0; --searching)
        worked += search_->Finish(nullptr);
    return worked > 0;
}

// The render target of a pool texture, made once and kept with a reference on both sides.
EncoderFirstPass::Target* EncoderFirstPass::TargetFor(ID3D11Texture2D* encoderTexture) {
    for (Target& target : targets_) {
        if (target.encoderTexture == encoderTexture)
            return &target;
    }
    Target target;
    target.workTexture = bridge_.OpenOnWorkDevice(encoderTexture, nullptr);
    if (!target.workTexture)
        return nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC desc = {};
    desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    desc.Format = DXGI_FORMAT_R8G8_UNORM;
    HRESULT hr = workDevice_->CreateRenderTargetView(target.workTexture, &desc, &target.chroma);
    desc.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr))
        hr = workDevice_->CreateRenderTargetView(target.workTexture, &desc, &target.luma);
    if (FAILED(hr)) {
        SafeRelease(target.chroma);
        SafeRelease(target.luma);
        SafeRelease(target.workTexture);
        return nullptr;
    }
    encoderTexture->AddRef();
    target.encoderTexture = encoderTexture;
    targets_.push_back(target);
    return &targets_.back();
}

AVFrame* EncoderFirstPass::Draw(ID3D11DeviceContext* context, ID3D11Texture2D* frame) {
    if (!Active() || !context || !frame)
        return nullptr;
    const size_t opened = targets_.size();
    AVFrame* small = av_frame_alloc();
    Target* target = small && GetEncoderPoolFrame(frames_, small) >= 0 ? TargetFor(TextureOf(*small)) : nullptr;
    summary_.openedLate += targets_.size() - opened;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = viewFormat_;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* view = nullptr;
    if (!target || FAILED(workDevice_->CreateShaderResourceView(frame, &viewDesc, &view))) {
        av_frame_free(&small);
        return nullptr;
    }
    if (target->chroma) {
        const float grey[] = {128.0f / 255.0f, 128.0f / 255.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(target->chroma, grey);
        SafeRelease(target->chroma);
    }
    // Every pass on this context sets what it uses, so nothing is restored but the bindings of the frames.
    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(width_);
    viewport.Height = static_cast<float>(height_);
    viewport.MaxDepth = 1.0f;
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &viewport);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetRenderTargets(1, &target->luma, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(vertexShader_, nullptr, 0);
    context->PSSetShader(pixelShader_, nullptr, 0);
    context->PSSetSamplers(0, 1, &sampler_);
    context->PSSetShaderResources(0, 1, &view);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* noView = nullptr;
    ID3D11RenderTargetView* noTarget = nullptr;
    context->PSSetShaderResources(0, 1, &noView);
    context->OMSetRenderTargets(1, &noTarget, nullptr);
    view->Release();
    return small;
}

void EncoderFirstPass::Submit(AVFrame* smallFrame) {
    if (!Active())
        return;
    Pending frame;
    if (smallFrame) {
        frame.picture = SmallFrame(av_frame_clone(smallFrame), FreeFrame);
        frame.reference = std::exchange(previous_, frame.picture);
        if (frame.picture && frame.reference) {
            frame.searching = search_->Start(TextureOf(*frame.picture), TextureOf(*frame.reference));
            if (!frame.searching)
                CountFailure();
        }
    }
    pending_.push_back(std::move(frame));
}

void EncoderFirstPass::CountFailure() {
    ++summary_.failed;
    summary_.lastError = search_->LastError();
}

void EncoderFirstPass::Receive(Pending& frame) {
    auto costs = std::make_shared<std::vector<float>>();
    const auto start = std::chrono::steady_clock::now();
    const bool found = search_->Finish(costs.get()) && !costs->empty();
    const auto waitedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    summary_.waitedUs += waitedUs;
    summary_.waitedMaxUs = std::max(summary_.waitedMaxUs, waitedUs);
    frame.searching = false;
    frame.picture.reset();
    frame.reference.reset();
    if (!found)
        return CountFailure();
    double left = 0.0;
    double effort = 0.0;
    for (const float cost : *costs) {
        left += cost;
        effort += std::max(cost - kFreeCost, 0.0f);
    }
    const auto blocks = static_cast<double>(costs->size());
    frame.effort = effort / blocks + kEmptyFrameEffort;
    frame.costs = std::move(costs);
    ++summary_.frames;
    summary_.left += left / blocks;
}

EncoderFirstPass::Forecast EncoderFirstPass::Take() {
    Forecast forecast;
    if (pending_.empty())
        return forecast;
    const size_t needed = std::min(pending_.size(), settings_.framesAhead + 1);
    for (size_t index = 0; index < needed; ++index) {
        if (pending_[index].searching)
            Receive(pending_[index]);
    }
    const double effort = pending_.front().effort;
    forecast.frameOffset = effort > 0.0 ? model_.OffsetFor(effort) : model_.LastOffset();
    summary_.lowestOffset = std::min(summary_.lowestOffset, forecast.frameOffset);
    summary_.highestOffset = std::max(summary_.highestOffset, forecast.frameOffset);
    pending_.pop_front();
    forecast.following.columns = NvencMotionSearch::Blocks(width_);
    forecast.following.rows = NvencMotionSearch::Blocks(height_);
    for (size_t index = 0; index + 1 < needed; ++index)
        forecast.following.frames.push_back(pending_[index].costs);
    return forecast;
}

}  // namespace ce::media

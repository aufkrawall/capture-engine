#include "encoder_first_pass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "encoder_first_pass_shader.h"
#include "encoder_pool_frame.h"
#include "runtime_shader_compiler.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

namespace ce::media {

namespace {

constexpr int kShrink = 4;
constexpr int kPassQp = 28;                  // of the small encode, which only has to rank frames
constexpr int kGopSize = 0x3FFFFFFF;         // a key frame would look like a hard frame
constexpr double kMaxOctaves = 3.0;
constexpr double kSpike = 2.2;               // times the mean: a scene cut, no new level
constexpr double kMeanSeconds = 0.5;
constexpr int kMinWidth = 160;               // NVENC's H.264 minimum is 145x49
constexpr int kMinHeight = 64;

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

int FirstPassRateModel::OffsetFor(double bits) {
    bits = std::max(bits, 1.0);
    // The first frame is the only one the small encode has no reference for. The second one starts the mean.
    if (frames_ < 2) {
        ++frames_;
        mean_ = bits;
        return last_ = 0;
    }
    last_ = static_cast<int>(std::lround(perOctave_ * std::clamp(std::log2(bits / mean_), -kMaxOctaves, kMaxOctaves)));
    // A single hard frame is a scene cut and says nothing about the next ones; a second one is a new level.
    const bool spike = bits > kSpike * mean_;
    if (!spike || afterSpike_)
        mean_ += (bits - mean_) * weight_;
    afterSpike_ = spike;
    return last_;
}

EncoderFirstPass::~EncoderFirstPass() {
    Release();
}

void EncoderFirstPass::Release() {
    avcodec_free_context(&codec_);
    av_packet_free(&packet_);
    av_buffer_unref(&frames_);
    for (Target& target : targets_) {
        SafeRelease(target.luma);
        SafeRelease(target.workTexture);
        SafeRelease(target.encoderTexture);
    }
    targets_.clear();
    SafeRelease(sampler_);
    SafeRelease(pixelShader_);
    SafeRelease(vertexShader_);
    SafeRelease(workDevice_);
    bridge_.Reset();
}

bool EncoderFirstPass::Init(ID3D11Device* workDevice, const char* encoderName, DXGI_FORMAT frameFormat, int width,
                            int height, int fps, std::string* error) {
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
    model_ = FirstPassRateModel(perOctave, fps);
    summary_ = {};
    nextPts_ = 0;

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
    if (!OpenCodec(fps, error)) {
        Release();
        return false;
    }
    return true;
}

bool EncoderFirstPass::OpenCodec(int fps, std::string* error) {
    const AVCodec* encoder = avcodec_find_encoder_by_name("h264_nvenc");
    AVBufferRef* device = WrapEncoderDevice(bridge_.EncoderDevice());
    if (device)
        frames_ = AllocateD3D11FramesContext(device, AV_PIX_FMT_NV12, width_, height_, kEncoderBridgePoolMiscFlags);
    av_buffer_unref(&device);  // the frames keep it
    AVCodecContext* codec = encoder && frames_ ? avcodec_alloc_context3(encoder) : nullptr;
    packet_ = av_packet_alloc();
    if (!codec || !packet_) {
        avcodec_free_context(&codec);
        return Fail(error, "small frames for NVENC", E_OUTOFMEMORY);
    }
    codec->width = width_;
    codec->height = height_;
    codec->time_base = {1, std::max(fps, 1)};
    codec->framerate = {std::max(fps, 1), 1};
    codec->pix_fmt = AV_PIX_FMT_D3D11;
    codec->sw_pix_fmt = AV_PIX_FMT_NV12;
    codec->max_b_frames = 0;
    codec->gop_size = kGopSize;
    codec->hw_frames_ctx = av_buffer_ref(frames_);
    AVDictionary* options = nullptr;
    // The wait for a packet belongs into TakeOffset(): a submit must return while the encode runs (FFmpeg patch 0012).
    av_dict_parse_string(&options,
                         "preset=p1:tune=ll:rc=constqp:multipass=disabled:rc-lookahead=0:surfaces=8:output_on_request=1",
                         "=", ":", 0);
    av_dict_set_int(&options, "qp", kPassQp, 0);
    const int result = avcodec_open2(codec, encoder, &options);
    const int opened = result >= 0 && av_dict_count(options) > 0 ? AVERROR_OPTION_NOT_FOUND : result;
    av_dict_free(&options);
    if (opened < 0) {
        avcodec_free_context(&codec);
        char text[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(opened, text, sizeof(text));
        if (error)
            *error = std::string("second NVENC session: ") + text;
        return false;
    }
    codec_ = codec;
    return true;
}

// The render target of a pool texture, made once and kept with a reference on both sides.
ID3D11RenderTargetView* EncoderFirstPass::TargetFor(ID3D11DeviceContext* context, ID3D11Texture2D* encoderTexture) {
    for (const Target& target : targets_) {
        if (target.encoderTexture == encoderTexture)
            return target.luma;
    }
    Target target;
    target.workTexture = bridge_.OpenOnWorkDevice(encoderTexture, nullptr);
    if (!target.workTexture)
        return nullptr;
    D3D11_RENDER_TARGET_VIEW_DESC desc = {};
    desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    desc.Format = DXGI_FORMAT_R8G8_UNORM;
    ID3D11RenderTargetView* chroma = nullptr;
    HRESULT hr = workDevice_->CreateRenderTargetView(target.workTexture, &desc, &chroma);
    desc.Format = DXGI_FORMAT_R8_UNORM;
    if (SUCCEEDED(hr))
        hr = workDevice_->CreateRenderTargetView(target.workTexture, &desc, &target.luma);
    if (SUCCEEDED(hr)) {
        const float grey[] = {128.0f / 255.0f, 128.0f / 255.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(chroma, grey);
        encoderTexture->AddRef();
        target.encoderTexture = encoderTexture;
        targets_.push_back(target);
    } else {
        SafeRelease(target.luma);
        SafeRelease(target.workTexture);
    }
    SafeRelease(chroma);
    return target.luma;
}

AVFrame* EncoderFirstPass::Draw(ID3D11DeviceContext* context, ID3D11Texture2D* frame) {
    if (!Active() || !context || !frame)
        return nullptr;
    AVFrame* small = av_frame_alloc();
    ID3D11RenderTargetView* target =
        small && GetEncoderPoolFrame(frames_, small) >= 0
            ? TargetFor(context, reinterpret_cast<ID3D11Texture2D*>(small->data[0]))
            : nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = viewFormat_;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* view = nullptr;
    if (!target || FAILED(workDevice_->CreateShaderResourceView(frame, &viewDesc, &view))) {
        av_frame_free(&small);
        return nullptr;
    }
    // Every pass on this context sets what it uses, so nothing is restored but the bindings of the frames.
    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(width_);
    viewport.Height = static_cast<float>(height_);
    viewport.MaxDepth = 1.0f;
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &viewport);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    context->OMSetRenderTargets(1, &target, nullptr);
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

bool EncoderFirstPass::Submit(AVFrame* smallFrame) {
    if (!Active() || !smallFrame)
        return false;
    smallFrame->pts = nextPts_++;
    const bool sent = avcodec_send_frame(codec_, smallFrame) >= 0;
    summary_.failed += !sent;
    return sent;
}

int EncoderFirstPass::TakeOffset() {
    const auto start = std::chrono::steady_clock::now();
    const int received = avcodec_receive_packet(codec_, packet_);
    const auto waitedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    if (received < 0) {
        ++summary_.failed;
        return model_.LastOffset();
    }
    const double bits = 8.0 * packet_->size;
    av_packet_unref(packet_);
    const int offset = model_.OffsetFor(bits);
    ++summary_.frames;
    summary_.bits += bits;
    summary_.lowestOffset = std::min(summary_.lowestOffset, offset);
    summary_.highestOffset = std::max(summary_.highestOffset, offset);
    summary_.waitedUs += waitedUs;
    summary_.waitedMaxUs = std::max(summary_.waitedMaxUs, waitedUs);
    return offset;
}

}  // namespace ce::media

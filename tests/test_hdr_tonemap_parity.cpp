#include "captureengine/media/screenshot_encoding.h"
#include "captureengine/media/screenshot_encoding_internal.h"
#include "common/graphics/hdr_tonemap_policy.h"
#include "common/platform/raii_helpers.h"
#include "mediaengine/video/video_color_conversion_shader.h"
#include "mediaengine/video/video_format_policy.h"

#include <gtest/gtest.h>

// clang-format off
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
// clang-format on

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

uint16_t FloatToHalf(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent <= 0) {
        if (exponent < -10)
            return static_cast<uint16_t>(sign);
        const uint32_t subnormal = (mantissa | 0x800000u) >> (14 - exponent);
        return static_cast<uint16_t>(sign | subnormal);
    }
    if (exponent >= 31)
        return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exponent) << 10) | ((mantissa + 0x1000u) >> 13));
}

uint32_t PackPqRec2020Nits(double rNits, double gNits, double bNits) {
    const auto q10 = [](double nits) -> uint32_t {
        return static_cast<uint32_t>(std::lround(std::clamp(ce::hdr_tonemap::EncodeSt2084(nits), 0.0, 1.0) * 1023.0));
    };
    return q10(rNits) | (q10(gNits) << 10) | (q10(bNits) << 20);
}

bool CreateTestD3D11Device(ce::ComGuard<ID3D11Device>& device, ce::ComGuard<ID3D11DeviceContext>& context) {
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - output parameter written by D3D11CreateDevice
        D3D_FEATURE_LEVEL featureLevel = {};
        const HRESULT hr = D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                             D3D11_SDK_VERSION, device.addressof(), &featureLevel, context.addressof());
        if (SUCCEEDED(hr) && featureLevel >= D3D_FEATURE_LEVEL_11_0)
            return true;
        device.reset();
        context.reset();
    }
    return false;
}

bool RunHlslNormalizeRow(ID3D11Device* device, ID3D11DeviceContext* context, DXGI_FORMAT sourceFormat,
                         const void* sourceBytes, UINT pixelStride, UINT width, uint32_t colorTransform,
                         float sdrWhiteNits, std::vector<uint32_t>& outPackedRgb10, float hdrPeakNits = 0.0f) {
    D3D11_TEXTURE2D_DESC sourceDesc = {};
    sourceDesc.Width = width;
    sourceDesc.Height = 1;
    sourceDesc.MipLevels = 1;
    sourceDesc.ArraySize = 1;
    sourceDesc.Format = sourceFormat;
    sourceDesc.SampleDesc.Count = 1;
    sourceDesc.Usage = D3D11_USAGE_IMMUTABLE;
    sourceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sourceData = {};
    sourceData.pSysMem = sourceBytes;
    sourceData.SysMemPitch = width * pixelStride;
    ce::ComGuard<ID3D11Texture2D> sourceTexture;
    if (FAILED(device->CreateTexture2D(&sourceDesc, &sourceData, sourceTexture.addressof())))
        return false;

    D3D11_TEXTURE2D_DESC outputDesc = sourceDesc;
    outputDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ce::ComGuard<ID3D11Texture2D> outputTexture;
    if (FAILED(device->CreateTexture2D(&outputDesc, nullptr, outputTexture.addressof())))
        return false;

    ce::ComGuard<ID3D11ShaderResourceView> sourceView;
    ce::ComGuard<ID3D11RenderTargetView> outputView;
    if (FAILED(device->CreateShaderResourceView(sourceTexture.get(), nullptr, sourceView.addressof())) ||
        FAILED(device->CreateRenderTargetView(outputTexture.get(), nullptr, outputView.addressof()))) {
        return false;
    }

    ce::ComGuard<ID3DBlob> vertexBlob;
    ce::ComGuard<ID3DBlob> pixelBlob;
    ce::ComGuard<ID3DBlob> errors;
    if (FAILED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                          sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr, nullptr,
                          "VS_Main", "vs_4_0", 0, 0, vertexBlob.addressof(), errors.addressof()))) {
        return false;
    }
    errors.reset();
    if (FAILED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                          sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr, nullptr,
                          "PS_Main", "ps_4_0", 0, 0, pixelBlob.addressof(), errors.addressof()))) {
        return false;
    }
    ce::ComGuard<ID3D11VertexShader> vertexShader;
    ce::ComGuard<ID3D11PixelShader> pixelShader;
    if (FAILED(device->CreateVertexShader(vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize(), nullptr,
                                          vertexShader.addressof())) ||
        FAILED(device->CreatePixelShader(pixelBlob->GetBufferPointer(), pixelBlob->GetBufferSize(), nullptr,
                                         pixelShader.addressof()))) {
        return false;
    }

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; fields assigned below
    D3D11_SAMPLER_DESC samplerDesc = {};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ce::ComGuard<ID3D11SamplerState> sampler;
    if (FAILED(device->CreateSamplerState(&samplerDesc, sampler.addressof())))
        return false;

    struct CopyConstants {
        uint32_t colorTransform;
        uint32_t yuvFlags;
        float outputInvWidth;
        float outputInvHeight;
        float hdrPeakNits;
        float sdrWhiteNits;
        float padding[2];
    };
    const CopyConstants constants = {colorTransform, 0u, 1.0f / static_cast<float>(width), 1.0f, hdrPeakNits,
                                     sdrWhiteNits,   {0.0f, 0.0f}};
    D3D11_BUFFER_DESC constantsDesc = {};
    constantsDesc.ByteWidth = sizeof(constants);
    constantsDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantsData = {};
    constantsData.pSysMem = &constants;
    ce::ComGuard<ID3D11Buffer> constantsBuffer;
    if (FAILED(device->CreateBuffer(&constantsDesc, &constantsData, constantsBuffer.addressof())))
        return false;

    D3D11_VIEWPORT viewport = {0.0f, 0.0f, static_cast<float>(width), 1.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* outputViewRaw = outputView.get();
    ID3D11ShaderResourceView* sourceViewRaw = sourceView.get();
    ID3D11SamplerState* samplerRaw = sampler.get();
    ID3D11Buffer* constantsRaw = constantsBuffer.get();
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, &outputViewRaw, nullptr);
    context->VSSetShader(vertexShader.get(), nullptr, 0);
    context->PSSetShader(pixelShader.get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &sourceViewRaw);
    context->PSSetSamplers(0, 1, &samplerRaw);
    context->PSSetConstantBuffers(0, 1, &constantsRaw);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->OMSetRenderTargets(1, &nullRtv, nullptr);
    context->PSSetShaderResources(0, 1, &nullSrv);

    D3D11_TEXTURE2D_DESC stagingDesc = outputDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ce::ComGuard<ID3D11Texture2D> stagingTexture;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.addressof())))
        return false;
    context->CopyResource(stagingTexture.get(), outputTexture.get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context->Map(stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    outPackedRgb10.resize(width);
    std::memcpy(outPackedRgb10.data(), mapped.pData, static_cast<size_t>(width) * sizeof(uint32_t));
    context->Unmap(stagingTexture.get(), 0);
    return true;
}

int UnpackRgb10ChannelToSrgb8(uint32_t packed, int shift) {
    const double normalized = static_cast<double>((packed >> shift) & 0x3FFu) / 1023.0;
    return static_cast<int>(std::lround(normalized * 255.0));
}

}  // namespace

TEST(HdrTonemapPolicyTest, Pq10LutMatchesExactSt2084DecodeForAll1024Codes) {
    for (uint32_t code = 0; code < 1024u; ++code) {
        const double expected = ce::hdr_tonemap::DecodeSt2084(static_cast<double>(code) / 1023.0);
        EXPECT_NEAR(ce::hdr_tonemap::DecodeSt2084Code10(code), expected, 1e-12) << "code=" << code;
    }
}

TEST(HdrTonemapPolicyTest, Srgb8ThresholdLutMatchesReferenceLinearToSrgb) {
    EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(-0.25), 0);
    EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(0.0), 0);
    EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(1.0), 255);
    EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(1.5), 255);
    EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(std::numeric_limits<double>::quiet_NaN()), 0);

    for (int i = 0; i <= 10000; ++i) {
        const double linear = static_cast<double>(i) / 10000.0;
        const uint8_t reference = static_cast<uint8_t>(std::lround(ce::hdr_tonemap::LinearToSrgb(linear) * 255.0));
        EXPECT_EQ(ce::hdr_tonemap::QuantizeLinearToSrgb8(linear), reference) << "linear=" << linear;
    }
}

TEST(HdrTonemapPolicyTest, KeepsMiddleGreyStableAndTheFullRampOrderedAtEveryPeak) {
    using namespace ce::hdr_tonemap;
    for (double peak : {203.0, 250.0, 500.0, 1000.0, 4000.0, 10000.0}) {
        SCOPED_TRACE(peak);
        const auto map = [peak](double nits) {
            return ToneMapRec709NitsToLinearSdr({nits, nits, nits}, 203.0, peak).r;
        };
        EXPECT_EQ(map(0.0), 0.0);
        EXPECT_NEAR(map(203.0 * 0.18), 0.18, 0.002);
        EXPECT_NEAR(map(peak), 1.0, 1e-12);
        double previous = 0.0;
        for (int step = 1; step <= 4096; ++step) {
            const double nits = peak * step / 4096.0;
            const double mapped = map(nits);
            ASSERT_GT(mapped, previous) << step;
            if (peak == 203.0)
                ASSERT_NEAR(mapped, nits / peak, 1e-12);
            previous = mapped;
        }
    }
}

TEST(HdrTonemapParityTest, ForcedSdrHlslMatchesScreenshotCpuForHdr10AndScRgb) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    // Diverse Rec.709 nits swatches spanning shadows, 18% grey, daylight sky/sand/hair,
    // diffuse white, bright highlights, over-peak speculars, and saturated fire.
    struct NitsSwatch {
        const char* name;
        float rNits;
        float gNits;
        float bNits;
    };
    const std::array<NitsSwatch, 13> scRgbSwatches = {{
        {"black", 0.0f, 0.0f, 0.0f},
        {"deep_shadow", 1.0f, 1.0f, 1.0f},
        {"shadow_5nit", 5.0f, 5.0f, 5.0f},
        {"mid_grey_18pct", 36.54f, 36.54f, 36.54f},
        {"daylight_median", 51.0f, 51.0f, 51.0f},
        {"daylight_sky", 75.0f, 168.5f, 266.8f},
        {"diffuse_white", 203.0f, 203.0f, 203.0f},
        {"highlight_400", 400.0f, 400.0f, 400.0f},
        {"highlight_500", 500.0f, 500.0f, 500.0f},
        {"sunlit_sand", 516.0f, 345.0f, 181.0f},
        {"fire_orange", 800.0f, 250.0f, 20.0f},
        {"peak_1000", 1000.0f, 1000.0f, 1000.0f},
        {"over_peak", 1500.0f, 400.0f, 100.0f},
    }};

    for (float whiteNits : {203.0f, 320.0f}) {
        std::vector<uint16_t> fp16Pixels;
        fp16Pixels.reserve(scRgbSwatches.size() * 4);
        for (const auto& swatch : scRgbSwatches) {
            fp16Pixels.push_back(FloatToHalf(swatch.rNits / 80.0f));
            fp16Pixels.push_back(FloatToHalf(swatch.gNits / 80.0f));
            fp16Pixels.push_back(FloatToHalf(swatch.bNits / 80.0f));
            fp16Pixels.push_back(FloatToHalf(0.0f));
        }

        std::vector<uint32_t> gpuRow;
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, fp16Pixels.data(),
                                        8u, static_cast<UINT>(scRgbSwatches.size()), 3u, whiteNits, gpuRow));
        ASSERT_EQ(gpuRow.size(), scRgbSwatches.size());

        for (size_t i = 0; i < scRgbSwatches.size(); ++i) {
            ce::screenshot::Bgra8Pixel cpu{};
            ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
                ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(&fp16Pixels[i * 4]), whiteNits, cpu));
            EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuRow[i], 0), cpu.r, 1)
                << "scRGB R swatch=" << scRgbSwatches[i].name << " white=" << whiteNits;
            EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuRow[i], 10), cpu.g, 1)
                << "scRGB G swatch=" << scRgbSwatches[i].name << " white=" << whiteNits;
            EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuRow[i], 20), cpu.b, 1)
                << "scRGB B swatch=" << scRgbSwatches[i].name << " white=" << whiteNits;
            EXPECT_EQ(gpuRow[i] >> 30, 3u) << "scRGB alpha swatch=" << scRgbSwatches[i].name;
            EXPECT_EQ(cpu.a, 255);
        }
    }

    // Native HDR10 (R10G10B10A2 BT.2020/PQ), including wide-gamut Rec.2020 primaries
    // that produce negative Rec.709 channels before gamut pull and the overlay green fixture.
    // Pass 320 nits as sdrWhiteNits in the shader constant buffer to verify both paths ignore
    // the Windows desktop slider for HDR10 and lock to BT.2408 203 nits.
    std::vector<uint32_t> hdr10Pixels;
    for (const auto& swatch : scRgbSwatches) {
        const ce::hdr_tonemap::RgbLinear p2020 =
            ce::hdr_tonemap::Rec709ToRec2020({swatch.rNits, swatch.gNits, swatch.bNits});
        hdr10Pixels.push_back(PackPqRec2020Nits(p2020.r, p2020.g, p2020.b));
    }
    hdr10Pixels.push_back(PackPqRec2020Nits(400.0, 0.0, 0.0));    // Wide-gamut Rec.2020 red
    hdr10Pixels.push_back(PackPqRec2020Nits(0.0, 320.0, 0.0));    // Wide-gamut Rec.2020 green
    hdr10Pixels.push_back(PackPqRec2020Nits(0.0, 0.0, 260.0));    // Wide-gamut Rec.2020 blue
    hdr10Pixels.push_back(0x18c9ea0du);                           // 320-nit HDR10 overlay green

    std::vector<uint32_t> gpuHdr10Row;
    ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R10G10B10A2_UNORM, hdr10Pixels.data(), 4u,
                                    static_cast<UINT>(hdr10Pixels.size()), 4u, 320.0f, gpuHdr10Row));
    ASSERT_EQ(gpuHdr10Row.size(), hdr10Pixels.size());

    for (size_t i = 0; i < hdr10Pixels.size(); ++i) {
        ce::screenshot::Bgra8Pixel cpu{};
        ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
            ScreenshotPixelFormat::R10G10B10A2, reinterpret_cast<const uint8_t*>(&hdr10Pixels[i]),
            ce::hdr_tonemap::kReferenceDiffuseWhiteNitsF, cpu));
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuHdr10Row[i], 0), cpu.r, 1) << "HDR10 R index=" << i;
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuHdr10Row[i], 10), cpu.g, 1) << "HDR10 G index=" << i;
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuHdr10Row[i], 20), cpu.b, 1) << "HDR10 B index=" << i;
        EXPECT_EQ(gpuHdr10Row[i] >> 30, 3u) << "HDR10 alpha index=" << i;
        EXPECT_EQ(cpu.a, 255);
    }
}

TEST(HdrTonemapPolicyTest, ScreenshotPeakSelectionHandlesSdrDesktopNormalHdrHighPeakAndOutliers) {
    const auto peakNits = [](double sdrWhite, double frameP999, bool dwmComposed) {
        return ce::hdr_tonemap::SelectScreenshotToneMapParams(sdrWhite, frameP999, dwmComposed).peakNits;
    };
    // Pure-SDR scRGB desktop (p99.9 <= 1.05 * white) maps 1:1 (#FFFFFF stays #FFFFFF).
    EXPECT_DOUBLE_EQ(peakNits(240.0, 240.0, true), 240.0);
    EXPECT_DOUBLE_EQ(peakNits(203.0, 203.0 * 1.05, true), 203.0);
    // Slightly above 1.05 * white ramps continuously instead of jumping straight to 1000 nits.
    const double justAboveSdr = peakNits(203.0, 215.0, true);
    const double midRamp = peakNits(203.0, 260.0, true);
    EXPECT_GT(justAboveSdr, 203.0);
    EXPECT_LT(justAboveSdr, 250.0);
    EXPECT_GT(midRamp, justAboveSdr);
    EXPECT_LT(midRamp, 1000.0);
    // Real scRGB HDR (>= 1.50 * white, e.g. 400-500 nit daylight) keeps the full 1000-nit floor.
    EXPECT_DOUBLE_EQ(peakNits(203.0, 203.0 * 1.50, true), 1000.0);
    EXPECT_DOUBLE_EQ(peakNits(203.0, 480.0, true), 1000.0);
    // Dark HDR10 cave stays at 1000-nit floor (never artificially brightened).
    EXPECT_DOUBLE_EQ(peakNits(203.0, 140.0, false), 1000.0);
    // Normal 1000-nit HDR scene stays at 1000 nits even with bright outliers (p99.9 = 480).
    EXPECT_DOUBLE_EQ(peakNits(203.0, 480.0, false), 1000.0);
    // Genuine high-peak HDR scene extends upward to p99.9.
    EXPECT_DOUBLE_EQ(peakNits(203.0, 3000.0, false), 3000.0);
    EXPECT_DOUBLE_EQ(peakNits(203.0, 12000.0, true), 10000.0);

    // Session 20261222_091900: WGC scRGB capture of an HDR game on a 400-nit Windows SDR
    // slider (or an 80-nit / 480-nit slider) must switch BOTH white and peak to BT.2408
    // 203-nit / 1000-nit absolute HDR so WGC matches inject HDR10 instead of darkening
    // with white=400 / peak=1600.
    const auto wgcHdrHighSlider = ce::hdr_tonemap::SelectScreenshotToneMapParams(400.0, 639.7, true);
    EXPECT_DOUBLE_EQ(wgcHdrHighSlider.whiteNits, 203.0);
    EXPECT_DOUBLE_EQ(wgcHdrHighSlider.peakNits, 1000.0);
    const auto wgcHdrLowSlider = ce::hdr_tonemap::SelectScreenshotToneMapParams(80.0, 639.7, true);
    EXPECT_DOUBLE_EQ(wgcHdrLowSlider.whiteNits, 203.0);
    EXPECT_DOUBLE_EQ(wgcHdrLowSlider.peakNits, 1000.0);
    const auto wgcHdrMaxSlider = ce::hdr_tonemap::SelectScreenshotToneMapParams(480.0, 630.0, true);
    EXPECT_DOUBLE_EQ(wgcHdrMaxSlider.whiteNits, 203.0);
    EXPECT_DOUBLE_EQ(wgcHdrMaxSlider.peakNits, 1000.0);
    // Pure-SDR desktop at 400 nits (including FP16 upper-bin rounding ~410 nits) stays 1:1.
    const auto sdr400 = ce::hdr_tonemap::SelectScreenshotToneMapParams(400.0, 410.0, true);
    EXPECT_DOUBLE_EQ(sdr400.whiteNits, 400.0);
    EXPECT_DOUBLE_EQ(sdr400.peakNits, 400.0);
    // Smooth transition band at 400-nit slider interpolates both white and peak cleanly.
    const auto mid400 = ce::hdr_tonemap::SelectScreenshotToneMapParams(400.0, 470.0, true);
    EXPECT_GT(mid400.whiteNits, 203.0);
    EXPECT_LT(mid400.whiteNits, 400.0);
    EXPECT_GT(mid400.peakNits, 400.0);
    EXPECT_LT(mid400.peakNits, 1000.0);
    EXPECT_GT(mid400.peakNits, mid400.whiteNits);
    // Known absolute HDR (hook HDR10/scRGB or WGC targeting a known HDR game) ignores the
    // Windows SDR slider even in a dark cave (p99.9 = 140 nits < 400-nit desktop slider).
    const auto knownHdrCave = ce::hdr_tonemap::SelectScreenshotToneMapParams(400.0, 140.0, false);
    EXPECT_DOUBLE_EQ(knownHdrCave.whiteNits, 203.0);
    EXPECT_DOUBLE_EQ(knownHdrCave.peakNits, 1000.0);
}

TEST(HdrTonemapPolicyTest, WgcScRgbHdrScreenshotMatchesInjectHdr10AcrossWindowsSdrSliders) {
    // Reproduces 20261222_091900 (Witcher 3 HDR10 vs WGC scRGB on a 400-nit Windows SDR
    // slider): the same physical-nit HDR scene captured as R10G10B10A2 BT.2020/PQ (inject)
    // and as RGBA16F LinearScRGB (WGC) must tone-map to the same SDR values regardless of
    // whether the Windows SDR brightness slider is 80, 203, or 400 nits.
    constexpr uint32_t kDim = 32;
    constexpr uint32_t kPixels = kDim * kDim;
    const std::array<float, 5> swatchNits = {51.0f, 203.0f, 400.0f, 500.0f, 640.0f};

    std::vector<uint32_t> pqPixels(kPixels, PackPqRec2020Nits(51.0, 51.0, 51.0));
    std::vector<uint16_t> scRgbPixels(kPixels * 4);
    auto writeScRgb = [&](uint32_t index, float nits) {
        const uint16_t half = FloatToHalf(nits / 80.0f);
        scRgbPixels[index * 4 + 0] = half;
        scRgbPixels[index * 4 + 1] = half;
        scRgbPixels[index * 4 + 2] = half;
        scRgbPixels[index * 4 + 3] = FloatToHalf(1.0f);
    };
    for (uint32_t i = 0; i < kPixels; ++i)
        writeScRgb(i, 51.0f);
    for (size_t i = 0; i < swatchNits.size(); ++i) {
        pqPixels[i] = PackPqRec2020Nits(swatchNits[i], swatchNits[i], swatchNits[i]);
        writeScRgb(static_cast<uint32_t>(i), swatchNits[i]);
    }
    // Give ~2% of pixels 640-nit sky highlights so p99.9 = 640 nits (like Witcher 3).
    for (uint32_t i = 10; i < 30; ++i) {
        pqPixels[i] = PackPqRec2020Nits(640.0, 640.0, 640.0);
        writeScRgb(i, 640.0f);
    }

    ce::screenshot::RawScreenshot rawPq;
    ce::screenshot::RawScreenshot rawScRgb;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pqPixels.data()), kDim, kDim,
                                                  kDim * 4, ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, rawPq));
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(scRgbPixels.data()), kDim, kDim,
                                                  kDim * 8, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, rawScRgb));

    ce::screenshot::RawScreenshot convertedPq;
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(
        rawPq, 203.0f, convertedPq, ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr));
    const auto* bgraPq = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedPq.pixels.data());

    for (float sliderNits : {80.0f, 203.0f, 400.0f}) {
        ce::screenshot::RawScreenshot convertedWgc;
        ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(
            rawScRgb, sliderNits, convertedWgc, ce::screenshot::ScreenshotHdrCalibration::DwmComposedAuto));
        const auto* bgraWgc = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedWgc.pixels.data());
        for (size_t i = 0; i < swatchNits.size(); ++i) {
            EXPECT_NEAR(bgraWgc[i].r, bgraPq[i].r, 1) << "slider=" << sliderNits << " nits=" << swatchNits[i];
            EXPECT_NEAR(bgraWgc[i].g, bgraPq[i].g, 1) << "slider=" << sliderNits << " nits=" << swatchNits[i];
            EXPECT_NEAR(bgraWgc[i].b, bgraPq[i].b, 1) << "slider=" << sliderNits << " nits=" << swatchNits[i];
        }
    }

    // Dark HDR cave (p99.9 = 140 nits < 400-nit slider) captured with AbsoluteHdr calibration
    // (known HDR game via hook scRGB or WGC targeting an active injected HDR game) must also
    // match inject HDR10 instead of being treated as a dark 400-nit SDR desktop.
    std::vector<uint32_t> darkPq(kPixels, PackPqRec2020Nits(40.0, 40.0, 40.0));
    std::vector<uint16_t> darkScRgb(kPixels * 4);
    for (uint32_t i = 0; i < kPixels; ++i) {
        const float nits = (i < 20) ? 140.0f : 40.0f;
        darkPq[i] = PackPqRec2020Nits(nits, nits, nits);
        const uint16_t half = FloatToHalf(nits / 80.0f);
        darkScRgb[i * 4 + 0] = half;
        darkScRgb[i * 4 + 1] = half;
        darkScRgb[i * 4 + 2] = half;
        darkScRgb[i * 4 + 3] = FloatToHalf(1.0f);
    }
    ce::screenshot::RawScreenshot rawDarkPq;
    ce::screenshot::RawScreenshot rawDarkScRgb;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(darkPq.data()), kDim, kDim, kDim * 4,
                                                  ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, rawDarkPq));
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(darkScRgb.data()), kDim, kDim,
                                                  kDim * 8, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, rawDarkScRgb));
    ce::screenshot::RawScreenshot convertedDarkPq;
    ce::screenshot::RawScreenshot convertedDarkWgc;
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(
        rawDarkPq, 203.0f, convertedDarkPq, ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr));
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(
        rawDarkScRgb, 400.0f, convertedDarkWgc, ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr));
    const auto* bgraDarkPq = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedDarkPq.pixels.data());
    const auto* bgraDarkWgc = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedDarkWgc.pixels.data());
    EXPECT_NEAR(bgraDarkWgc[0].r, bgraDarkPq[0].r, 1);
    EXPECT_NEAR(bgraDarkWgc[25].r, bgraDarkPq[25].r, 1);

    // Pure-SDR desktop on a 400-nit slider (with 1-pixel 10,000-nit outlier) must still stay 1:1.
    std::vector<uint16_t> sdr400Desktop(kPixels * 4);
    for (uint32_t i = 0; i < kPixels; ++i) {
        const float nits = (i == 0) ? 72.0f : (i == 2 ? 10000.0f : 400.0f);
        const uint16_t half = FloatToHalf(nits / 80.0f);
        sdr400Desktop[i * 4 + 0] = half;
        sdr400Desktop[i * 4 + 1] = half;
        sdr400Desktop[i * 4 + 2] = half;
        sdr400Desktop[i * 4 + 3] = FloatToHalf(1.0f);
    }
    ce::screenshot::RawScreenshot rawSdr400;
    ce::screenshot::RawScreenshot convertedSdr400;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(sdr400Desktop.data()), kDim, kDim,
                                                  kDim * 8, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, rawSdr400));
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(
        rawSdr400, 400.0f, convertedSdr400, ce::screenshot::ScreenshotHdrCalibration::DwmComposedAuto));
    const auto* bgraSdr400 = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedSdr400.pixels.data());
    EXPECT_NEAR(bgraSdr400[0].r, 118, 1);
    EXPECT_EQ(bgraSdr400[1].r, 255);
}

TEST(HdrTonemapParityTest, SaturatedHighlightsSetTheSamePeakForPackedAndLinearScreenshotsAndVideo) {
    using namespace ce::screenshot;
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    // Orange expands in Rec.709, cyan needs a gamut pull. Half as bright must remain distinct in both.
    for (const auto highlight : {PackPqRec2020Nits(1250, 300, 150), PackPqRec2020Nits(100, 2100, 1800)}) {
        SCOPED_TRACE(highlight);
        const auto decode = [](uint32_t code) { return ce::hdr_tonemap::DecodeSt2084Code10(code); };
        const double r = decode(highlight);
        const double g = decode(highlight >> 10);
        const double b = decode(highlight >> 20);
        const std::array<uint32_t, 4> pq = {highlight, PackPqRec2020Nits(r / 2, g / 2, b / 2),
                                            PackPqRec2020Nits(1000, 1000, 1000), PackPqRec2020Nits(50, 50, 50)};
        std::vector<uint16_t> linear;
        for (const auto pixel : pq) {
            const auto rgb =
                ce::hdr_tonemap::Rec2020ToRec709({decode(pixel), decode(pixel >> 10), decode(pixel >> 20)});
            for (double channel : {rgb.r, rgb.g, rgb.b, 0.0})
                linear.push_back(FloatToHalf(static_cast<float>(channel / 80.0)));
        }
        RawScreenshot packed;
        RawScreenshot screen;
        RawScreenshot png;
        RawScreenshot screenPng;
        ASSERT_TRUE(MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pq.data()), 4, 1, 16,
                                      ScreenshotPixelFormat::R10G10B10A2, ScreenshotColorEncoding::BT2020_PQ, packed));
        ASSERT_TRUE(MakeRawScreenshot(reinterpret_cast<const uint8_t*>(linear.data()), 4, 1, 32,
                                      ScreenshotPixelFormat::RGBA16F, ScreenshotColorEncoding::LinearScRGB, screen));
        ASSERT_TRUE(ConvertHdrToSdrScreenshot(packed, 203, png, ScreenshotHdrCalibration::AbsoluteHdr));
        ASSERT_TRUE(ConvertHdrToSdrScreenshot(screen, 400, screenPng, ScreenshotHdrCalibration::AbsoluteHdr));

        auto peakRgb = ce::hdr_tonemap::Rec2020ToRec709({r, g, b});
        ce::hdr_tonemap::PullNegativeRec709Gamut(peakRgb);
        const float peak = static_cast<float>(std::max({peakRgb.r, peakRgb.g, peakRgb.b}));
        std::vector<uint32_t> video;
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R10G10B10A2_UNORM, pq.data(), 4u,
                                        4u, 4u, 203.0f, video, peak));
        std::vector<uint32_t> screenVideo;
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, linear.data(),
                                        8u, 4u, 3u, 203.0f, screenVideo, peak));
        for (size_t i = 0; i < pq.size(); ++i) {
            for (int c = 0; c < 3; ++c) {
                const int reference = UnpackRgb10ChannelToSrgb8(video[i], 10 * (2 - c));
                const size_t offset = 4 * i + static_cast<size_t>(c);
                EXPECT_NEAR(png.pixels[offset], reference, 1) << i << "/" << c;
                EXPECT_NEAR(screenPng.pixels[offset], reference, 1) << i << "/" << c;
                EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(screenVideo[i], 10 * (2 - c)), reference, 1) << i << "/" << c;
            }
        }
    }
}

TEST(HdrTonemapPolicyTest, ConvertHdrToSdrScreenshotPreservesPureSdrDesktopWhiteAndExtendsHighPeak) {
    // 1. Pure-SDR scRGB desktop frame (white = 240 nits, 18% grey = 43.2 nits) with a single
    // 10,000-nit outlier pixel: p99.9 ignores the outlier so white windows still stay #FFFFFF.
    constexpr uint32_t kDim = 32;
    std::vector<uint16_t> sdrDesktop(kDim * kDim * 4);
    for (uint32_t i = 0; i < kDim * kDim; ++i) {
        const float sc = (i == 0) ? (43.2f / 80.0f) : (i == 2 ? (10000.0f / 80.0f) : (240.0f / 80.0f));
        sdrDesktop[i * 4 + 0] = FloatToHalf(sc);
        sdrDesktop[i * 4 + 1] = FloatToHalf(sc);
        sdrDesktop[i * 4 + 2] = FloatToHalf(sc);
        sdrDesktop[i * 4 + 3] = FloatToHalf(1.0f);
    }
    ce::screenshot::RawScreenshot rawDesktop;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(sdrDesktop.data()), kDim, kDim,
                                                  kDim * 8, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, rawDesktop));
    ce::screenshot::RawScreenshot convertedDesktop;
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(rawDesktop, 240.0f, convertedDesktop));
    const auto* bgraDesktop = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedDesktop.pixels.data());
    EXPECT_NEAR(bgraDesktop[0].r, 118, 1);  // 18% grey stays 1:1 SDR (~118/255)
    EXPECT_EQ(bgraDesktop[1].r, 255);       // Pure white window stays #FFFFFF (not #BFBFBF)
    EXPECT_EQ(bgraDesktop[1].g, 255);
    EXPECT_EQ(bgraDesktop[1].b, 255);

    // 2. High-peak 3000-nit HDR10 frame (20/1024 pixels >= 3000 nits -> p99.9 = 3000).
    std::vector<uint32_t> highPeak(kDim * kDim, PackPqRec2020Nits(203.0, 203.0, 203.0));
    highPeak[0] = PackPqRec2020Nits(1000.0, 1000.0, 1000.0);
    highPeak[1] = PackPqRec2020Nits(2000.0, 2000.0, 2000.0);
    for (uint32_t i = 2; i < 22; ++i)
        highPeak[i] = PackPqRec2020Nits(3000.0, 3000.0, 3000.0);
    ce::screenshot::RawScreenshot rawHighPeak;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(highPeak.data()), kDim, kDim,
                                                  kDim * 4, ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, rawHighPeak));
    ce::screenshot::RawScreenshot convertedHighPeak;
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(rawHighPeak, 203.0f, convertedHighPeak));
    const auto* bgraHigh = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedHighPeak.pixels.data());
    EXPECT_LT(bgraHigh[0].r, bgraHigh[1].r);  // 1000 nits < 2000 nits (not clipped flat at 1000)
    EXPECT_LT(bgraHigh[1].r, bgraHigh[2].r);  // 2000 nits < 3000 nits
    EXPECT_EQ(bgraHigh[2].r, 255);            // 3000-nit peak reaches full SDR white

    // 3. Single 10,000-nit outlier in a 2048-pixel 1000-nit frame must not raise the ceiling.
    std::vector<uint32_t> outlierFrame(64 * 32, PackPqRec2020Nits(203.0, 203.0, 203.0));
    outlierFrame[0] = PackPqRec2020Nits(10000.0, 10000.0, 10000.0);
    outlierFrame[1] = PackPqRec2020Nits(1000.0, 1000.0, 1000.0);
    ce::screenshot::RawScreenshot rawOutlier;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(outlierFrame.data()), 64, 32,
                                                  64 * 4, ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, rawOutlier));
    ce::screenshot::RawScreenshot convertedOutlier;
    ASSERT_TRUE(ce::screenshot::ConvertHdrToSdrScreenshot(rawOutlier, 203.0f, convertedOutlier));
    const auto* bgraOutlier = reinterpret_cast<const ce::screenshot::Bgra8Pixel*>(convertedOutlier.pixels.data());
    EXPECT_EQ(bgraOutlier[1].r, 255);  // 1000 nits still reaches 255 despite single 10000-nit outlier
}

TEST(HdrTonemapParityTest, ForcedSdrHlslHonorsConfiguredHdrPeakAndMatchesCpu) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    constexpr float kConfiguredPeakNits = 4000.0f;
    const std::array<float, 4> testNits = {203.0f, 1000.0f, 2000.0f, 4000.0f};
    std::vector<uint32_t> hdr10Pixels;
    hdr10Pixels.reserve(testNits.size());
    for (float nits : testNits)
        hdr10Pixels.push_back(PackPqRec2020Nits(nits, nits, nits));

    std::vector<uint32_t> gpuRow;
    ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R10G10B10A2_UNORM, hdr10Pixels.data(), 4u,
                                    static_cast<UINT>(hdr10Pixels.size()), 4u, 203.0f, gpuRow, kConfiguredPeakNits));
    ASSERT_EQ(gpuRow.size(), hdr10Pixels.size());

    const int s1000 = UnpackRgb10ChannelToSrgb8(gpuRow[1], 0);
    const int s2000 = UnpackRgb10ChannelToSrgb8(gpuRow[2], 0);
    const int s4000 = UnpackRgb10ChannelToSrgb8(gpuRow[3], 0);
    EXPECT_LT(s1000, s2000);
    EXPECT_LT(s2000, s4000);
    EXPECT_EQ(s4000, 255);

    for (size_t i = 0; i < hdr10Pixels.size(); ++i) {
        ce::screenshot::Bgra8Pixel cpu{};
        ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
            ScreenshotPixelFormat::R10G10B10A2, reinterpret_cast<const uint8_t*>(&hdr10Pixels[i]),
            ce::hdr_tonemap::kReferenceDiffuseWhiteNitsF, cpu, kConfiguredPeakNits));
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(gpuRow[i], 0), cpu.r, 1) << "peak=4000 index=" << i;
    }
}

// A forced-SDR recording of the desktop: DWM puts an SDR window's white at the Windows slider, so the slider's white is
// white. The curve for absolute HDR made it #BFBFBF and darkened everything below.
TEST(HdrTonemapParityTest, ForcedSdrVideoKeepsTheDesktopAsItIs) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    const std::array<int, 6> codes = {0, 16, 64, 118, 200, 255};
    for (const double slider : {80.0, 200.0, 240.0, 480.0}) {
        for (const double configuredPeak : {400.0, 1000.0, 4000.0}) {
            const ce::hdr_tonemap::ToneMapParams params =
                ce::hdr_tonemap::SelectVideoToneMapParams(false, slider, configuredPeak);
            std::vector<uint16_t> pixels;
            for (const int code : codes) {
                const auto scRgb = static_cast<float>(ce::hdr_tonemap::SrgbToLinear(code / 255.0) * slider / 80.0);
                pixels.insert(pixels.end(), {FloatToHalf(scRgb), FloatToHalf(scRgb), FloatToHalf(scRgb), 0});
            }
            const uint16_t highlight = FloatToHalf(static_cast<float>(slider * 3.0 / 80.0));
            pixels.insert(pixels.end(), {highlight, highlight, highlight, 0});

            std::vector<uint32_t> row;
            ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, pixels.data(),
                                            8u, static_cast<UINT>(codes.size() + 1), 3u,
                                            static_cast<float>(params.whiteNits), row,
                                            static_cast<float>(params.peakNits)));
            for (size_t i = 0; i < codes.size(); ++i)
                EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(row[i], 0), codes[i], 1) << "slider=" << slider;
            EXPECT_EQ(UnpackRgb10ChannelToSrgb8(row[codes.size()], 0), 255);
        }
    }
}

// The same HDR game recorded as SDR looks the same through a screen grab (scRGB) as through inject capture (HDR10),
// wherever the Windows slider stands.
TEST(HdrTonemapParityTest, ForcedSdrVideoOfAnHdrGameDoesNotDependOnTheRouteOrTheSlider) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    const std::array<float, 6> nits = {5.0f, 36.54f, 100.0f, 203.0f, 600.0f, 1000.0f};
    std::vector<uint16_t> scRgb;
    std::vector<uint32_t> hdr10;
    for (const float value : nits) {
        const uint16_t half = FloatToHalf(value / 80.0f);
        scRgb.insert(scRgb.end(), {half, half, half, 0});
        hdr10.push_back(PackPqRec2020Nits(value, value, value));
    }
    for (const double slider : {80.0, 203.0, 400.0}) {
        const ce::hdr_tonemap::ToneMapParams params = ce::hdr_tonemap::SelectVideoToneMapParams(true, slider, 1000.0);
        std::vector<uint32_t> grabbed;
        std::vector<uint32_t> injected;
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, scRgb.data(), 8u,
                                        static_cast<UINT>(nits.size()), 3u, static_cast<float>(params.whiteNits),
                                        grabbed, static_cast<float>(params.peakNits)));
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R10G10B10A2_UNORM, hdr10.data(), 4u,
                                        static_cast<UINT>(nits.size()), 4u, static_cast<float>(params.whiteNits),
                                        injected, static_cast<float>(params.peakNits)));
        for (size_t i = 0; i < nits.size(); ++i)
            EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(grabbed[i], 0), UnpackRgb10ChannelToSrgb8(injected[i], 0), 1)
                << "nits=" << nits[i] << " slider=" << slider;
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(grabbed[1], 0), 118, 1);
        EXPECT_NEAR(UnpackRgb10ChannelToSrgb8(grabbed[3], 0), 194, 1);
        EXPECT_EQ(UnpackRgb10ChannelToSrgb8(grabbed[5], 0), 255);
    }
}

// A game that leaves HDR during an HDR recording looks as Windows shows SDR content on an HDR desktop: white at the
// brightness set there, colours unchanged.
TEST(HdrTonemapParityTest, SdrInAnHdrRecordingSitsAtTheWindowsSdrWhite) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestD3D11Device(device, context));

    const std::array<uint32_t, 5> codes = {0u, 64u, 128u, 200u, 255u};
    std::vector<uint32_t> srgb;
    std::vector<uint16_t> linear;
    for (const uint32_t code : codes) {
        srgb.push_back(code | (code << 8) | (code << 16) | 0xFF000000u);
        const uint16_t half = FloatToHalf(static_cast<float>(ce::hdr_tonemap::SrgbToLinear(code / 255.0)));
        linear.insert(linear.end(), {half, half, half, 0});
    }
    const uint16_t aboveWhite = FloatToHalf(4.0f);
    linear.insert(linear.end(), {aboveWhite, aboveWhite, aboveWhite, 0});

    using ce::video_format::RgbColorTransform;
    for (const float white : {80.0f, 200.0f, 480.0f}) {
        SCOPED_TRACE(white);
        std::vector<uint32_t> fromSrgb;
        std::vector<uint32_t> fromLinear;
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R8G8B8A8_UNORM, srgb.data(), 4u,
                                        static_cast<UINT>(codes.size()),
                                        static_cast<uint32_t>(RgbColorTransform::kSrgbToHdr10), white, fromSrgb));
        ASSERT_TRUE(RunHlslNormalizeRow(device.get(), context.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, linear.data(), 8u,
                                        static_cast<UINT>(codes.size() + 1),
                                        static_cast<uint32_t>(RgbColorTransform::kLinearSdrToHdr10), white,
                                        fromLinear));
        for (size_t i = 0; i < codes.size(); ++i) {
            const double nits = ce::hdr_tonemap::SrgbToLinear(codes[i] / 255.0) * white;
            const uint32_t expected = PackPqRec2020Nits(nits, nits, nits);
            for (const unsigned shift : {0u, 10u, 20u}) {
                EXPECT_NEAR((fromSrgb[i] >> shift) & 1023u, (expected >> shift) & 1023u, 2) << "code=" << codes[i];
                EXPECT_NEAR((fromLinear[i] >> shift) & 1023u, (expected >> shift) & 1023u, 2) << "code=" << codes[i];
            }
        }
        EXPECT_EQ(fromLinear[codes.size()] & 1023u, fromLinear[codes.size() - 1] & 1023u) << "cut off at white";
    }
}

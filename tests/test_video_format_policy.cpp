#include <gtest/gtest.h>

#include "mediaengine/video/video_format_policy.h"

namespace vf = ce::video_format;

TEST(VideoFormatPolicyTest, ExplicitBt709ForcesSdrWhileAutoAndBt2020FollowHdrSource) {
    EXPECT_FALSE(vf::ShouldEncodeHdrOutput(false, "auto"));
    EXPECT_FALSE(vf::ShouldEncodeHdrOutput(false, "bt2020"));
    EXPECT_TRUE(vf::ShouldEncodeHdrOutput(true, ""));
    EXPECT_TRUE(vf::ShouldEncodeHdrOutput(true, "auto"));
    EXPECT_TRUE(vf::ShouldEncodeHdrOutput(true, "bt2020"));
    EXPECT_FALSE(vf::ShouldEncodeHdrOutput(true, "bt709"));
    EXPECT_FALSE(vf::ShouldEncodeHdrOutput(true, "BT709"));
}

TEST(VideoFormatPolicyTest, Fp16SourcesUseTypedFp16ShaderResourceViews) {
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_R16G16B16A16_FLOAT), DXGI_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_R16G16B16A16_TYPELESS), DXGI_FORMAT_R16G16B16A16_FLOAT);
}

TEST(VideoFormatPolicyTest, R10SourcesUseTypedR10ShaderResourceViews) {
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_R10G10B10A2_UNORM), DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_R10G10B10A2_TYPELESS), DXGI_FORMAT_R10G10B10A2_UNORM);
}

TEST(VideoFormatPolicyTest, CommonRgbTypelessFormatsUseTypedUnormViews) {
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_B8G8R8A8_TYPELESS), DXGI_FORMAT_B8G8R8A8_UNORM);
    EXPECT_EQ(vf::GetRgbShaderResourceViewFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS), DXGI_FORMAT_R8G8B8A8_UNORM);
}

TEST(VideoFormatPolicyTest, ShaderResourceViewPolicyNeverReturnsTypelessFormats) {
    const DXGI_FORMAT formats[] = {
        DXGI_FORMAT_R16G16B16A16_FLOAT,   DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM,        DXGI_FORMAT_B8G8R8A8_TYPELESS,
        DXGI_FORMAT_R8G8B8A8_UNORM,       DXGI_FORMAT_R8G8B8A8_TYPELESS,
    };

    for (const DXGI_FORMAT format : formats) {
        const DXGI_FORMAT srvFormat = vf::GetRgbShaderResourceViewFormat(format);
        EXPECT_NE(srvFormat, DXGI_FORMAT_UNKNOWN) << static_cast<int>(format);
        EXPECT_FALSE(vf::IsTypelessDxgiFormat(srvFormat)) << static_cast<int>(format);
    }
}

// The cursor and face-camera renderers draw both onto RGB frames and into the
// retained-YUV overlay layer; a layer format they cannot target drops both
// overlays from every retained NV12/P010 frame without an error.
TEST(VideoFormatPolicyTest, OverlayRenderTargetsCoverFramesAndTheRetainedYuvLayer) {
    EXPECT_EQ(vf::GetOverlayRenderTargetViewFormat(vf::kRetainedYuvOverlayLayerFormat),
              DXGI_FORMAT_R32G32B32A32_FLOAT);
    EXPECT_EQ(vf::GetOverlayRenderTargetViewFormat(DXGI_FORMAT_R32G32B32A32_TYPELESS), DXGI_FORMAT_R32G32B32A32_FLOAT);
    const DXGI_FORMAT frameFormats[] = {
        DXGI_FORMAT_R16G16B16A16_FLOAT,   DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM,        DXGI_FORMAT_B8G8R8A8_TYPELESS,
        DXGI_FORMAT_R8G8B8A8_UNORM,       DXGI_FORMAT_R8G8B8A8_TYPELESS,
    };
    for (const DXGI_FORMAT format : frameFormats)
        EXPECT_EQ(vf::GetOverlayRenderTargetViewFormat(format), vf::GetRgbShaderResourceViewFormat(format))
            << static_cast<int>(format);
    EXPECT_EQ(vf::GetOverlayRenderTargetViewFormat(DXGI_FORMAT_NV12), DXGI_FORMAT_UNKNOWN);
}

TEST(VideoFormatPolicyTest, SdrFp16FallbackRequestsGammaEncoding) {
    EXPECT_TRUE(vf::ShouldApplySdrLinearToSrgbBeforeRgb10(DXGI_FORMAT_R16G16B16A16_FLOAT, false));
    EXPECT_TRUE(vf::ShouldApplySdrLinearToSrgbBeforeRgb10(DXGI_FORMAT_R16G16B16A16_TYPELESS, false));
    EXPECT_FALSE(vf::ShouldApplySdrLinearToSrgbBeforeRgb10(DXGI_FORMAT_R16G16B16A16_FLOAT, true));
    EXPECT_FALSE(vf::ShouldApplySdrLinearToSrgbBeforeRgb10(DXGI_FORMAT_R10G10B10A2_UNORM, false));
}

TEST(VideoFormatPolicyTest, HdrFp16DesktopCaptureRequiresExplicitScRgbToHdr10Conversion) {
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_FLOAT, true),
              vf::RgbColorTransform::kScRgbToHdr10);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_TYPELESS, true),
              vf::RgbColorTransform::kScRgbToHdr10);
    EXPECT_STREQ(vf::DescribeRgbColorTransform(vf::RgbColorTransform::kScRgbToHdr10),
                 "scRGB-linear-P709-to-PQ-P2020");
}

TEST(VideoFormatPolicyTest, RgbTransformDistinguishesScRgbFromPackedPresentationFormats) {
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_FLOAT, false),
              vf::RgbColorTransform::kLinearToSrgb);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_UNORM, true), vf::RgbColorTransform::kNone);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_UNORM, false), vf::RgbColorTransform::kNone);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_B8G8R8A8_UNORM, true), vf::RgbColorTransform::kNone);
}

TEST(VideoFormatPolicyTest, SdrSourceInAnHdrRecordingIsConvertedToHdr10) {
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_B8G8R8A8_UNORM, false, true), vf::RgbColorTransform::kSrgbToHdr10);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_UNORM, false, true),
              vf::RgbColorTransform::kSrgbToHdr10);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_FLOAT, false, true),
              vf::RgbColorTransform::kLinearSdrToHdr10);
    EXPECT_TRUE(vf::IsSdrToHdr10(vf::RgbColorTransform::kSrgbToHdr10));
    EXPECT_TRUE(vf::IsSdrToHdr10(vf::RgbColorTransform::kLinearSdrToHdr10));
    EXPECT_FALSE(vf::IsSdrToHdr10(vf::RgbColorTransform::kScRgbToHdr10));
    EXPECT_FALSE(vf::IsSdrToHdr10(vf::RgbColorTransform::kNone));
    EXPECT_FALSE(vf::NeedsSdrWhiteLevelForConversion(false, false));
    EXPECT_TRUE(vf::NeedsSdrWhiteLevelForConversion(false, true));
    EXPECT_TRUE(vf::NeedsSdrWhiteLevelForConversion(true, false));
    EXPECT_TRUE(vf::NeedsSdrWhiteLevelForConversion(true, true));
}

TEST(VideoFormatPolicyTest, ForcedSdrOutputToneMapsBothHdrSourceContracts) {
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_FLOAT, true, false),
              vf::RgbColorTransform::kScRgbToSdr);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R16G16B16A16_TYPELESS, true, false),
              vf::RgbColorTransform::kScRgbToSdr);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_UNORM, true, false),
              vf::RgbColorTransform::kHdr10ToSdr);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_TYPELESS, true, false),
              vf::RgbColorTransform::kHdr10ToSdr);
    EXPECT_EQ(vf::GetRgbColorTransform(DXGI_FORMAT_R10G10B10A2_UNORM, true, true), vf::RgbColorTransform::kNone);
    EXPECT_STREQ(vf::DescribeRgbColorTransform(vf::RgbColorTransform::kScRgbToSdr),
                 "scRGB-linear-P709-tone-map-to-SDR-P709");
    EXPECT_STREQ(vf::DescribeRgbColorTransform(vf::RgbColorTransform::kHdr10ToSdr),
                 "PQ-P2020-tone-map-to-SDR-P709");
}

TEST(VideoFormatPolicyTest, AutomaticDepthIsTenBitWhereTheEncoderHasItAndLiteralOtherwise) {
    struct Case {
        const char* configured;
        bool source10Bit;
        bool hdrOutput;
        bool encoderHasTenBit;
        bool expected;
    };
    const Case cases[] = {
        {"auto", true, false, true, true},   {"auto", true, false, false, false}, {"auto", false, false, true, false},
        {"", true, false, false, false},     {"", true, false, true, true},
        {"auto", true, true, false, true},  // HDR has no 8-bit form: the encoder has to refuse it
        {"10", false, false, false, true},  // an explicit choice is never changed
        {"8", true, false, true, false},     {"8", true, true, true, false},
    };
    for (const Case& c : cases) {
        EXPECT_EQ(c.expected, ce::video_format::Use10BitOutput(c.configured, c.source10Bit, c.hdrOutput,
                                                               [&c] { return c.encoderHasTenBit; }))
            << "'" << c.configured << "' source10=" << c.source10Bit << " hdr=" << c.hdrOutput
            << " encoder10=" << c.encoderHasTenBit;
    }
}

TEST(VideoFormatPolicyTest, HdrOutputRequiresTenBitEncoding) {
    EXPECT_TRUE(vf::IsOutputBitDepthCompatibleWithHdr(false, false));
    EXPECT_TRUE(vf::IsOutputBitDepthCompatibleWithHdr(false, true));
    EXPECT_TRUE(vf::IsOutputBitDepthCompatibleWithHdr(true, true));
    EXPECT_FALSE(vf::IsOutputBitDepthCompatibleWithHdr(true, false));
}

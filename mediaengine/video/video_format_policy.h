#pragma once

#include <dxgiformat.h>
#include <cstdint>
#include <string_view>

#include "common/capture/packed_p010_layout.h"

namespace ce::video_format {

enum class RgbColorTransform : uint32_t {
    kNone = 0,
    kLinearToSrgb = 1,
    kScRgbToHdr10 = 2,
    kScRgbToSdr = 3,
    kHdr10ToSdr = 4,
    // SDR shown in a recording that is HDR: its white is the "SDR content brightness" of Windows, as on the screen.
    kSrgbToHdr10 = 5,
    kLinearSdrToHdr10 = 6,
};

inline bool EqualsAsciiCaseInsensitive(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const char lhsChar = lhs[i] >= 'A' && lhs[i] <= 'Z' ? static_cast<char>(lhs[i] - 'A' + 'a') : lhs[i];
        const char rhsChar = rhs[i] >= 'A' && rhs[i] <= 'Z' ? static_cast<char>(rhs[i] - 'A' + 'a') : rhs[i];
        if (lhsChar != rhsChar) {
            return false;
        }
    }
    return true;
}

inline bool ShouldEncodeHdrOutput(bool sourceIsHdr, std::string_view configuredColorSpace) {
    return sourceIsHdr && !EqualsAsciiCaseInsensitive(configuredColorSpace, "bt709");
}

inline bool IsTypelessDxgiFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return true;
        default:
            return false;
    }
}

inline bool IsFp16RgbInputFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

inline bool IsHdr10RgbInputFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R10G10B10A2_TYPELESS;
}

inline bool IsHighPrecisionRgbInputFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
           IsFp16RgbInputFormat(format);
}

inline DXGI_FORMAT GetRgbShaderResourceViewFormat(DXGI_FORMAT textureFormat) {
    switch (textureFormat) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

// The FP32 layer the retained NV12/P010 route has the cursor and face-camera
// renderers draw each overlay alone into before it patches them in YUV.
inline constexpr DXGI_FORMAT kRetainedYuvOverlayLayerFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;

// Storage formats of the retained WGC/DXGI reservoir's encoder YUV: NV12,
// P010, or P010 codes packed into R16_UINT (common/capture/packed_p010_layout.h).
inline bool IsRetainedYuvFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010 || ce::packed_p010::IsSlotFormat(format);
}

// The encoder input format a retained slot reconstructs.
inline DXGI_FORMAT RetainedYuvEncoderFormat(DXGI_FORMAT format) {
    return ce::packed_p010::IsSlotFormat(format) ? DXGI_FORMAT_P010 : format;
}

// Typed render-target format for an overlay renderer's target: every RGB frame
// it composites onto in place, plus the retained-YUV overlay layer.
inline DXGI_FORMAT GetOverlayRenderTargetViewFormat(DXGI_FORMAT textureFormat) {
    switch (textureFormat) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default:
            return GetRgbShaderResourceViewFormat(textureFormat);
    }
}

inline bool ShouldApplySdrLinearToSrgbBeforeRgb10(DXGI_FORMAT textureFormat, bool isHdr) {
    return !isHdr && IsFp16RgbInputFormat(textureFormat);
}

// Whether a recording is 10-bit. An explicit bit_depth is taken literally, so an encoder that lacks it fails with its
// reason. "auto" follows a 10-bit source where the encoder can record it and is 8-bit otherwise. HDR has no 8-bit form
// and is never tone-mapped unasked: there "auto" stays 10-bit, and the encoder says why it cannot.
template <typename EncoderHasTenBit>
bool Use10BitOutput(std::string_view configuredBitDepth, bool sourceIs10Bit, bool hdrOutput,
                    const EncoderHasTenBit& encoderHasTenBit) {
    if (configuredBitDepth == "10" || configuredBitDepth == "8") {
        return configuredBitDepth == "10";
    }
    return sourceIs10Bit && (hdrOutput || encoderHasTenBit());
}

inline bool IsOutputBitDepthCompatibleWithHdr(bool isHdr, bool use10Bit) {
    return !isHdr || use10Bit;
}

inline RgbColorTransform GetRgbColorTransform(DXGI_FORMAT textureFormat, bool sourceIsHdr, bool outputIsHdr) {
    if (!sourceIsHdr) {
        if (outputIsHdr) {
            return IsFp16RgbInputFormat(textureFormat) ? RgbColorTransform::kLinearSdrToHdr10
                                                       : RgbColorTransform::kSrgbToHdr10;
        }
        return IsFp16RgbInputFormat(textureFormat) ? RgbColorTransform::kLinearToSrgb : RgbColorTransform::kNone;
    }
    if (outputIsHdr) {
        return IsFp16RgbInputFormat(textureFormat) ? RgbColorTransform::kScRgbToHdr10 : RgbColorTransform::kNone;
    }
    if (IsFp16RgbInputFormat(textureFormat)) {
        return RgbColorTransform::kScRgbToSdr;
    }
    if (IsHdr10RgbInputFormat(textureFormat)) {
        return RgbColorTransform::kHdr10ToSdr;
    }
    return RgbColorTransform::kNone;
}

inline bool IsSdrToHdr10(RgbColorTransform transform) {
    return transform == RgbColorTransform::kSrgbToHdr10 || transform == RgbColorTransform::kLinearSdrToHdr10;
}

inline bool NeedsSdrWhiteLevelForConversion(bool sourceIsHdr, bool outputIsHdr) {
    return sourceIsHdr || outputIsHdr;
}

inline RgbColorTransform GetRgbColorTransform(DXGI_FORMAT textureFormat, bool isHdr) {
    if (!IsFp16RgbInputFormat(textureFormat)) {
        return RgbColorTransform::kNone;
    }
    return GetRgbColorTransform(textureFormat, isHdr, isHdr);
}

inline const char* DescribeRgbColorTransform(RgbColorTransform transform) {
    switch (transform) {
        case RgbColorTransform::kLinearToSrgb:
            return "scRGB-linear-to-sRGB";
        case RgbColorTransform::kScRgbToHdr10:
            return "scRGB-linear-P709-to-PQ-P2020";
        case RgbColorTransform::kScRgbToSdr:
            return "scRGB-linear-P709-tone-map-to-SDR-P709";
        case RgbColorTransform::kHdr10ToSdr:
            return "PQ-P2020-tone-map-to-SDR-P709";
        case RgbColorTransform::kSrgbToHdr10:
            return "sRGB-at-Windows-SDR-white-to-PQ-P2020";
        case RgbColorTransform::kLinearSdrToHdr10:
            return "linear-SDR-at-Windows-SDR-white-to-PQ-P2020";
        case RgbColorTransform::kNone:
        default:
            return "passthrough";
    }
}

}  // namespace ce::video_format

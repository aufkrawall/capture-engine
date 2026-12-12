#pragma once

#include <dxgi1_6.h>

#include "presentation_color.h"

namespace ce::presentation_color {

inline bool IsDxgiSrgbFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

inline Encoding ResolveDXGI(DXGI_FORMAT format, bool hasColorSpace, DXGI_COLOR_SPACE_TYPE colorSpace) {
    // DXGI defines RGB_FULL_G22_NONE_P709 as the default swapchain color
    // space. Missing tracking therefore fails closed to SDR instead of treating
    // an HDR-capable storage format as proof of HDR content. (An untracked FP16
    // chain stays out of the HDR contract on purpose: video capture records it
    // as linear SDR, video_format_policy's SdrFp16 route.)
    if (!hasColorSpace) {
        colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }

    switch (colorSpace) {
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
        case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
            switch (format) {
                case DXGI_FORMAT_B8G8R8A8_UNORM:
                case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                case DXGI_FORMAT_B8G8R8X8_UNORM:
                case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
                case DXGI_FORMAT_R8G8B8A8_UNORM:
                case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                case DXGI_FORMAT_R10G10B10A2_UNORM:
                    return Encoding::Sdr709;
                default:
                    return Encoding::Unsupported;
            }

        case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
            return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? Encoding::LinearScRgb : Encoding::Unsupported;

        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
            return format == DXGI_FORMAT_R10G10B10A2_UNORM ? Encoding::Hdr10Pq : Encoding::Unsupported;

        default:
            return Encoding::Unsupported;
    }
}

// How much CE knows about a swapchain's colour space (DXGIShared::QuerySwapChainColorSpaceKnowledge).
enum class ColorSpaceKnowledge {
    kTracked,  // CE saw SetColorSpace1 (or the wrapper's forward) set it
    kDefault,  // CE saw every Present since the first: never set, so DXGI's default is certain
    kUnknown,  // presented before CE attached and never set since: whatever it was set to is invisible
};

// `presentCountAtFirstSight` is IDXGISwapChain::GetLastPresentCount() the first time CE intercepted a Present
// on the swapchain; `firstSightRecorded` is false for a swapchain CE never intercepted (nothing to tell, the
// default stands as it always did).
inline ColorSpaceKnowledge ClassifyColorSpaceKnowledge(bool tracked, bool firstSightRecorded,
                                                       unsigned presentCountAtFirstSight) {
    if (tracked)
        return ColorSpaceKnowledge::kTracked;
    if (!firstSightRecorded || presentCountAtFirstSight == 0)
        return ColorSpaceKnowledge::kDefault;
    return ColorSpaceKnowledge::kUnknown;
}

// Only R10G10B10A2 carries either SDR or HDR10 depending on a colour space CE may not have seen. 8-bit
// formats are SDR whatever was set, and FP16 is only ever scRGB (the one colour space DXGI accepts for it).
inline bool IsColorSpaceAmbiguous(DXGI_FORMAT format, ColorSpaceKnowledge knowledge) {
    return knowledge == ColorSpaceKnowledge::kUnknown && format == DXGI_FORMAT_R10G10B10A2_UNORM;
}

inline const char* DescribeColorSpaceKnowledge(ColorSpaceKnowledge knowledge) {
    switch (knowledge) {
        case ColorSpaceKnowledge::kTracked:
            return "tracked";
        case ColorSpaceKnowledge::kDefault:
            return "default";
        case ColorSpaceKnowledge::kUnknown:
        default:
            return "unknown";
    }
}

// A wrapped swapchain owns publication for calls that it forwards to the real
// IDXGISwapChain3. If the real method is also inline-hooked, the detour still
// forwards through its trampoline but must not publish the same transition a
// second time. Unwrapped calls are owned by the detour.
inline bool ShouldRecordDetouredColorSpaceChange(unsigned wrapperForwardDepth) {
    return wrapperForwardDepth == 0;
}

}  // namespace ce::presentation_color

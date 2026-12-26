#pragma once

#include <dxgi1_6.h>

#include "presentation_color.h"

namespace ce::presentation_color {

inline bool IsDxgiSrgbFormat(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

inline Encoding ResolveDXGI(DXGI_FORMAT format, bool hasColorSpace, DXGI_COLOR_SPACE_TYPE colorSpace) {
    // What Windows takes the pixels for when nothing was declared: FP16 is
    // linear scRGB, everything else sRGB. An HDR-capable 10-bit format is
    // therefore no proof of HDR content. scRGB is shown as HDR on an HDR display
    // only, so an undeclared FP16 chain is reported as such and media decides
    // (PresentedColor::UndeclaredScRgb).
    if (!hasColorSpace) {
        colorSpace = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                              : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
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
    kDefault,  // CE would have seen it set since before the first Present: never set, so DXGI's default is certain
    kUnknown,  // presented before CE could see it set, and never set since: whatever it was set to is invisible
};

// `presentCountAtFirstSight` is IDXGISwapChain::GetLastPresentCount() when CE first met the swapchain, and
// `watchedAtFirstSight` whether CE saw SetColorSpace1 calls on it by then. `firstSightRecorded` is false for a
// swapchain CE never met (nothing to tell, the default stands as it always did).
inline ColorSpaceKnowledge ClassifyColorSpaceKnowledge(bool tracked, bool firstSightRecorded,
                                                       unsigned presentCountAtFirstSight, bool watchedAtFirstSight) {
    if (tracked)
        return ColorSpaceKnowledge::kTracked;
    if (!firstSightRecorded || (presentCountAtFirstSight == 0 && watchedAtFirstSight))
        return ColorSpaceKnowledge::kDefault;
    return ColorSpaceKnowledge::kUnknown;
}

// Whether the format alone leaves open if the picture is HDR. R10G10B10A2 carries SDR or HDR10, depending on a
// colour space CE may not have seen. FP16 is only ever scRGB, but without a declaration it depends on the display
// whether that is HDR. 8-bit formats are SDR whatever was set.
inline bool IsColorSpaceAmbiguous(DXGI_FORMAT format, ColorSpaceKnowledge knowledge) {
    return (format == DXGI_FORMAT_R10G10B10A2_UNORM && knowledge == ColorSpaceKnowledge::kUnknown) ||
           (format == DXGI_FORMAT_R16G16B16A16_FLOAT && knowledge != ColorSpaceKnowledge::kTracked);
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

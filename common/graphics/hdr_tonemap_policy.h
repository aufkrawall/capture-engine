#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// Single source of truth for Capture Engine's HDR-to-SDR tone-mapping contract
// (shared by CPU screenshot conversion and verified for pixel parity against
// mediaengine/video/video_color_conversion_shader.h).
namespace ce::hdr_tonemap {

// ITU-R BT.2408 diffuse white reference for absolute HDR10 (BT.2020/PQ) content.
inline constexpr double kReferenceDiffuseWhiteNits = 203.0;
inline constexpr float kReferenceDiffuseWhiteNitsF = 203.0f;
inline constexpr double kMinWhiteNits = 80.0;
inline constexpr double kMaxWhiteNits = 1000.0;
inline constexpr double kMinSourcePeakNits = 1000.0;
inline constexpr double kSourcePeakWhiteMultiplier = 4.0;
inline constexpr double kScRgbUnitNits = 80.0;
inline constexpr const char* kCurveLogName = "reinhard-ext-maxrgb-grey18";

// SMPTE ST 2084 (PQ) constants.
inline constexpr double kPqM1 = 2610.0 / 16384.0;
inline constexpr double kPqM2 = 2523.0 / 32.0;
inline constexpr double kPqC1 = 3424.0 / 4096.0;
inline constexpr double kPqC2 = 2413.0 / 128.0;
inline constexpr double kPqC3 = 2392.0 / 128.0;
inline constexpr double kPqPeakNits = 10000.0;

struct RgbLinear {
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
};

inline double ClampWhiteNits(double whiteNits) {
    return std::clamp(std::isfinite(whiteNits) ? whiteNits : kReferenceDiffuseWhiteNits, kMinWhiteNits, kMaxWhiteNits);
}

inline double ResolveSourcePeakNits(double whiteNits, double configuredPeakNits = 0.0) {
    const double floorPeak = std::max(kMinSourcePeakNits, whiteNits * kSourcePeakWhiteMultiplier);
    if (std::isfinite(configuredPeakNits) && configuredPeakNits > 0.0)
        return std::max(floorPeak, std::clamp(configuredPeakNits, 100.0, kPqPeakNits));
    return floorPeak;
}

struct ToneMapParams {
    double whiteNits = kReferenceDiffuseWhiteNits;
    double peakNits = kMinSourcePeakNits;
};

// Selects both diffuse-white calibration and peak ceiling for screenshot tone-mapping:
// - Known absolute-luminance HDR sources (allowSdrDesktopCalibration == false:
//   native HDR10 PQ, native scRGB HDR swapchains, or WGC targeting a known HDR
//   game) calibrate against ITU-R BT.2408 203-nit diffuse white independent of
//   Windows' desktop SDR brightness slider, keeping the static 1000-nit floor
//   and extending upward to p99.9 for >1000-nit HDR scenes.
// - DWM-composed scRGB captures whose content may be SDR desktop or HDR
//   (allowSdrDesktopCalibration == true: WGC desktop/window/retake) keep
//   pure-SDR frames (p99.9 <= sdrWhite * 1.05, ignoring stray 1-pixel outliers)
//   at exact 1:1 SDR calibrated to sdrWhite (#FFFFFF stays #FFFFFF), ramp both
//   white and peak smoothly across (1.05 * sdrWhite, hdrFloorThreshold), and
//   switch to BT.2408 203-nit absolute HDR calibration once p99.9 proves real
//   HDR content (>= hdrFloorThreshold), matching inject HDR10 screenshots
//   regardless of Windows' SDR content brightness slider.
inline ToneMapParams SelectScreenshotToneMapParams(double windowsSdrWhiteNits, double frameP999Nits,
                                                   bool allowSdrDesktopCalibration) {
    const double hdrWhite = kReferenceDiffuseWhiteNits;
    const double hdrBasePeak = ResolveSourcePeakNits(hdrWhite);
    const double hdrPeak = (std::isfinite(frameP999Nits) && frameP999Nits > hdrBasePeak)
                               ? std::min(frameP999Nits, kPqPeakNits)
                               : hdrBasePeak;
    if (!allowSdrDesktopCalibration || !std::isfinite(frameP999Nits) || frameP999Nits < 0.0)
        return {hdrWhite, hdrPeak};

    const double sdrWhite = ClampWhiteNits(windowsSdrWhiteNits);
    const double sdrCeilingNits = sdrWhite * 1.05;
    const double hdrFloorThresholdNits = sdrCeilingNits + std::min(sdrWhite * 0.45, 100.0);
    if (frameP999Nits <= sdrCeilingNits)
        return {sdrWhite, sdrWhite};
    if (frameP999Nits < hdrFloorThresholdNits) {
        const double blend = (frameP999Nits - sdrCeilingNits) / (hdrFloorThresholdNits - sdrCeilingNits);
        return {sdrWhite + blend * (hdrWhite - sdrWhite), sdrWhite + blend * (hdrPeak - sdrWhite)};
    }
    return {hdrWhite, hdrPeak};
}

// The same choice for a recording made as SDR. It never looks at a frame's own brightness, which would make the picture
// pulse, but goes by what is being captured:
// - an HDR game's picture (inject capture, HDR10 of any origin, or a screen grab the game fills) is in absolute nits and
//   gets the BT.2408 white and the configured nominal peak, whatever the Windows SDR slider says;
// - anything else is the desktop DWM composed, where the slider's white is white: 1:1, so #FFFFFF stays #FFFFFF. HDR
//   highlights shown on that desktop are cut off at that white, as on an SDR monitor.
inline ToneMapParams SelectVideoToneMapParams(bool absoluteHdr, double windowsSdrWhiteNits, double configuredPeakNits) {
    if (absoluteHdr)
        return {kReferenceDiffuseWhiteNits, ResolveSourcePeakNits(kReferenceDiffuseWhiteNits, configuredPeakNits)};
    const double white = ClampWhiteNits(windowsSdrWhiteNits);
    return {white, white};
}

inline double EncodeSt2084(double nits) {
    const double normalized = std::clamp(nits, 0.0, kPqPeakNits) / kPqPeakNits;
    const double powered = std::pow(normalized, kPqM1);
    return std::pow((kPqC1 + kPqC2 * powered) / (1.0 + kPqC3 * powered), kPqM2);
}

inline double DecodeSt2084(double pq) {
    const double powered = std::pow(std::clamp(pq, 0.0, 1.0), 1.0 / kPqM2);
    const double denominator = std::max(kPqC2 - kPqC3 * powered, 0.000001);
    return std::pow(std::max(powered - kPqC1, 0.0) / denominator, 1.0 / kPqM1) * kPqPeakNits;
}

// Exact 1024-entry LUT for 10-bit ST 2084 codes (0..1023), eliminating three
// std::pow calls per pixel on R10G10B10A2 HDR10 screenshots.
inline double DecodeSt2084Code10(uint32_t code10) {
    static const std::array<double, 1024> kTable = []() {
        std::array<double, 1024> table{};
        for (uint32_t code = 0; code < 1024u; ++code) {
            table[code] = DecodeSt2084(static_cast<double>(code) / 1023.0);
        }
        return table;
    }();
    return kTable[code10 & 0x3FFu];
}

inline double LinearToSrgb(double value) {
    value = std::max(value, 0.0);
    return value < 0.0031308 ? value * 12.92 : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
}

inline double SrgbToLinear(double value) {
    value = std::clamp(value, 0.0, 1.0);
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

// Bit-exact 8-bit sRGB quantization via the 255 monotone midpoint thresholds
// SrgbToLinear((k + 0.5) / 255.0), avoiding std::pow on the pixel hot path.
inline uint8_t QuantizeLinearToSrgb8(double linear) {
    if (!(linear > 0.0))
        return 0;
    if (linear >= 1.0)
        return 255;
    static const std::array<double, 255> kThresholds = []() {
        std::array<double, 255> table{};
        for (size_t code = 0; code < 255; ++code) {
            table[code] = SrgbToLinear((static_cast<double>(code) + 0.5) / 255.0);
        }
        return table;
    }();
    size_t low = 0;
    size_t high = 255;
    while (low < high) {
        const size_t mid = (low + high) >> 1;
        if (linear >= kThresholds[mid])
            low = mid + 1;
        else
            high = mid;
    }
    return static_cast<uint8_t>(low);
}

inline RgbLinear Rec709ToRec2020(RgbLinear rec709) {
    constexpr double kRr = 0.6274038959;
    constexpr double kRg = 0.3292830384;
    constexpr double kGr = 0.0690972894;
    constexpr double kGg = 0.9195403951;
    constexpr double kBr = 0.0163914389;
    constexpr double kBg = 0.0880133079;
    return {kRr * rec709.r + kRg * rec709.g + (1.0 - kRr - kRg) * rec709.b,
            kGr * rec709.r + kGg * rec709.g + (1.0 - kGr - kGg) * rec709.b,
            kBr * rec709.r + kBg * rec709.g + (1.0 - kBr - kBg) * rec709.b};
}

inline RgbLinear Rec2020ToRec709(RgbLinear rec2020) {
    return {1.6604910 * rec2020.r - 0.5876411 * rec2020.g - 0.0728499 * rec2020.b,
            -0.1245505 * rec2020.r + 1.1328999 * rec2020.g - 0.0083494 * rec2020.b,
            -0.0181508 * rec2020.r - 0.1005789 * rec2020.g + 1.1187297 * rec2020.b};
}

inline void PullNegativeRec709Gamut(RgbLinear& rgb) {
    const double luminance = std::max(0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b, 0.0);
    const double minimum = std::min(rgb.r, std::min(rgb.g, rgb.b));
    if (minimum < 0.0) {
        const double scale = std::clamp(luminance / std::max(luminance - minimum, 0.000001), 0.0, 1.0);
        rgb.r = luminance + (rgb.r - luminance) * scale;
        rgb.g = luminance + (rgb.g - luminance) * scale;
        rgb.b = luminance + (rgb.b - luminance) * scale;
    }
    rgb.r = std::max(rgb.r, 0.0);
    rgb.g = std::max(rgb.g, 0.0);
    rgb.b = std::max(rgb.b, 0.0);
}

// Extended Reinhard on the brightest linear RGB channel. Restore middle grey with a lift proportional
// to the cube of remaining headroom. At a distant peak the coefficient for grey g is g*(1+g)^3
// (~0.296 for 18%). Fade it out as peak approaches white so SDR desktops stay exactly 1:1.
inline double ToneMapReinhardExtended(double nits, double whiteNits, double srcPeakNits) {
    if (nits <= 0.0 || whiteNits <= 0.0)
        return 0.0;
    const double x = nits / whiteNits;
    const double ratio = whiteNits / std::max(srcPeakNits, whiteNits);
    const double invPeakSquared = ratio * ratio;
    const double base = std::min(x * (1.0 + x * invPeakSquared) / (1.0 + x), 1.0);
    const double room = 1.0 - base;
    return base + 0.296 * (1.0 - invPeakSquared) * base * room * room * room;
}

inline double GamutMappedPeakNits(RgbLinear& rec709Nits) {
    if (!std::isfinite(rec709Nits.r))
        rec709Nits.r = 0.0;
    if (!std::isfinite(rec709Nits.g))
        rec709Nits.g = 0.0;
    if (!std::isfinite(rec709Nits.b))
        rec709Nits.b = 0.0;

    PullNegativeRec709Gamut(rec709Nits);
    return std::max(rec709Nits.r, std::max(rec709Nits.g, rec709Nits.b));
}

inline RgbLinear ToneMapRec709NitsToLinearSdr(RgbLinear rec709Nits, double sdrWhiteNits,
                                              double overrideSourcePeakNits = 0.0) {
    const double whiteNits = ClampWhiteNits(sdrWhiteNits);
    const double maxChannelNits = GamutMappedPeakNits(rec709Nits);
    if (maxChannelNits <= 0.000001)
        return {};
    const double srcPeakNits =
        (std::isfinite(overrideSourcePeakNits) && overrideSourcePeakNits > 0.0)
            ? std::clamp(overrideSourcePeakNits, whiteNits, kPqPeakNits)
            : ResolveSourcePeakNits(whiteNits);
    const double mappedLinear = ToneMapReinhardExtended(maxChannelNits, whiteNits, srcPeakNits);
    const double scale = mappedLinear / maxChannelNits;
    return {std::clamp(rec709Nits.r * scale, 0.0, 1.0), std::clamp(rec709Nits.g * scale, 0.0, 1.0),
            std::clamp(rec709Nits.b * scale, 0.0, 1.0)};
}

}  // namespace ce::hdr_tonemap

#pragma once

// Private surface shared between screenshot_encoding.cpp (raw-file handling,
// the SDR path, the PQ/ST-2084 maths and the public entry points) and
// screenshot_hdr_encoding.cpp (parallel HDR conversion and AVIF encoding).
// Include screenshot_encoding.h for the public API.

#include "screenshot_encoding.h"

#include "common/capture/reserved_capture_output.h"
#include "common/graphics/hdr_tonemap_policy.h"

#include <filesystem>
#include <string>

namespace ce::screenshot {

using ce::capture_output::OutputNameSeed;
using ce::capture_output::ReservedCaptureOutput;

// Defined in screenshot_encoding.cpp.
bool FlushPath(const std::filesystem::path& path);
float HalfToFloat(uint16_t half);

inline ce::hdr_tonemap::RgbLinear PackedPqToRec709Nits(uint32_t packed) {
    using namespace ce::hdr_tonemap;
    return Rec2020ToRec709({DecodeSt2084Code10(packed), DecodeSt2084Code10(packed >> 10),
                            DecodeSt2084Code10(packed >> 20)});
}

inline ce::hdr_tonemap::RgbLinear ScRgbToRec709Nits(const uint16_t* components) {
    using ce::hdr_tonemap::kScRgbUnitNits;
    return {HalfToFloat(components[0]) * kScRgbUnitNits, HalfToFloat(components[1]) * kScRgbUnitNits,
            HalfToFloat(components[2]) * kScRgbUnitNits};
}

ReservedCaptureOutput ReserveScreenshotStaging(const std::filesystem::path& outputDirectory);

// Defined in screenshot_hdr_encoding.cpp. A non-null nameSeed publishes under a
// caller-chosen name so both variants of one capture share it.
bool ConvertHdrToSdrScreenshot(const RawScreenshot& screenshot, float sdrWhiteNits, RawScreenshot& converted,
                               ScreenshotHdrCalibration hdrCalibration = ScreenshotHdrCalibration::DwmComposedAuto);
bool SaveHdrAvif(const std::filesystem::path& outputDirectory, const RawScreenshot& screenshot,
                 const OutputNameSeed* nameSeed, std::filesystem::path& publishedPath);

}  // namespace ce::screenshot

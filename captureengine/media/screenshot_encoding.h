#pragma once

#include "display_color.h"
#include "common/ipc/shared_defs.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ce::screenshot {

constexpr uint32_t kMaximumScreenshotDimension = 16384;

struct RawScreenshot {
    ScreenshotRawHeaderV2 header{};
    std::vector<uint8_t> pixels;
};

struct Yuv10Pixel {
    uint16_t y = 0;
    uint16_t u = 0;
    uint16_t v = 0;
};

struct Bgra8Pixel {
    uint8_t b = 0;
    uint8_t g = 0;
    uint8_t r = 0;
    uint8_t a = 255;
};
static_assert(sizeof(Bgra8Pixel) == 4, "BGRA screenshot pixels must be tightly packed");

enum class ScreenshotOutputColorSpace : uint8_t {
    PreserveSource = 0,
    Bt709 = 1,
    // Publish both variants of one capture: the preserved HDR AVIF and the
    // tone-mapped SDR PNG. An SDR source has no second variant to publish and
    // still yields exactly one PNG.
    SourceAndBt709 = 2,
};

enum class ScreenshotHdrCalibration : uint8_t {
    // DWM-composed scRGB (WGC / desktop readback) that may hold either pure-SDR
    // desktop windows scaled by Windows' SDR slider or absolute-nit HDR content.
    DwmComposedAuto = 0,
    // Known absolute-luminance HDR (native HDR10 PQ, native scRGB HDR swapchain,
    // or WGC targeting an active HDR game): always use BT.2408 203-nit white.
    AbsoluteHdr = 1,
};

enum class ScreenshotCaptureMethod : uint8_t {
    Auto = 0,
    WgcMonitor = 1,
    WgcWindow = 2,
};

inline ScreenshotCaptureMethod ResolveScreenshotCaptureMethod(const std::string& captureMethod) {
    if (captureMethod == "wgc_monitor")
        return ScreenshotCaptureMethod::WgcMonitor;
    if (captureMethod == "wgc_window")
        return ScreenshotCaptureMethod::WgcWindow;
    return ScreenshotCaptureMethod::Auto;
}

// What a single capture actually published. An unused variant stays empty.
struct ScreenshotPublication {
    std::filesystem::path hdrPath;  // 10-bit 4:4:4 BT.2020/PQ AVIF
    std::filesystem::path sdrPath;  // BT.709/sRGB PNG

    bool Any() const {
        return !hdrPath.empty() || !sdrPath.empty();
    }
};

std::string WideToUtf8(const std::wstring& text);

// UTF-8 paths of what a capture published: the HDR variant first, then the SDR one. Empty when nothing
// was published. A path that cannot be converted to UTF-8 is left out rather than reported wrong.
std::vector<std::string> PublishedScreenshotPaths(const ScreenshotPublication& published);

struct AvifEncodingPlan {
    uint32_t threadCount = 1;
    uint32_t tileColumnsLog2 = 0;
    uint32_t tileRowsLog2 = 0;
};

uint32_t BytesPerPixel(ScreenshotPixelFormat format);
AvifEncodingPlan SelectAvifEncodingPlan(uint32_t width, uint32_t height, uint32_t hardwareThreads);
bool IsValidFormatEncoding(ScreenshotPixelFormat format, ScreenshotColorEncoding encoding);
bool ValidateRawHeader(const ScreenshotRawHeaderV2& header, uint64_t fileSize, uint64_t expectedRequestId);
bool ReadRawScreenshot(const std::filesystem::path& path, uint64_t expectedRequestId, RawScreenshot& screenshot);
bool MakeRawScreenshot(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t rowPitch,
                       ScreenshotPixelFormat format, ScreenshotColorEncoding encoding, RawScreenshot& screenshot);
bool ConvertHdrPixelToYuv10(ScreenshotPixelFormat format, const uint8_t* pixel, Yuv10Pixel& converted);
bool ConvertHdrPixelToSdrBgra(ScreenshotPixelFormat format, const uint8_t* pixel, float sdrWhiteNits,
                              Bgra8Pixel& converted, float sourcePeakNits = 0.0f);
// The hook could not see how the game set its colour space (it attached after the game did), so the image's
// encoding is DXGI's default guess - SDR for 10-bit storage that may well hold HDR10 (session 20261212_092059:
// a washed-out PNG). On an HDR display the composed desktop has the true colours, so the capture is retaken
// from there; on an SDR display the guess stands. FP16 pixels are always retaken: what the game did not declare as
// HDR is HDR or not depending on the display, and the desktop is composed for the display.
inline bool ShouldRetakeHookScreenshotFromComposedDesktop(const ScreenshotRawHeaderV2& header,
                                                          ce::display_color::Mode display) {
    return (header.flags & ScreenshotRawHeaderV2::kFlagColorSpaceUnknown) != 0 &&
           (display != ce::display_color::Mode::kSdr ||
            header.pixelFormat == static_cast<uint32_t>(ScreenshotPixelFormat::RGBA16F));
}

// Settles the encoding of such an image when it is saved after all, because the retake failed. FP16 pixels are known
// then: Windows shows them as HDR on an HDR display and cuts them off at white on an SDR one. The hook marks them as HDR
// either way. False for 10-bit pixels, and without knowing the display: the encoding stays a guess.
inline bool SettleUndeclaredScRgb(ScreenshotRawHeaderV2& header, ce::display_color::Mode display) {
    if (display == ce::display_color::Mode::kUnknown || (header.flags & ScreenshotRawHeaderV2::kFlagColorSpaceUnknown) == 0 ||
        header.pixelFormat != static_cast<uint32_t>(ScreenshotPixelFormat::RGBA16F)) {
        return false;
    }
    header.colorEncoding = static_cast<uint32_t>(display == ce::display_color::Mode::kHdr
                                                     ? ScreenshotColorEncoding::LinearScRGB
                                                     : ScreenshotColorEncoding::LinearScRGBSdr);
    header.flags &= ~ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    return true;
}

// True when the payload carries genuine HDR content, which is the only case in
// which a second, HDR-preserving variant exists to publish.
bool IsHdrScreenshotSource(const RawScreenshot& screenshot);
bool SaveRawScreenshot(const std::filesystem::path& outputDirectory, const RawScreenshot& screenshot,
                       ScreenshotPublication& published,
                       ScreenshotOutputColorSpace outputColorSpace = ScreenshotOutputColorSpace::PreserveSource,
                       float sdrWhiteNits = 203.0f,
                       ScreenshotHdrCalibration hdrCalibration = ScreenshotHdrCalibration::DwmComposedAuto);

}  // namespace ce::screenshot

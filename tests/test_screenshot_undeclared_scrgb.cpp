#include <gtest/gtest.h>

#include <windows.h>

#include <array>
#include <filesystem>
#include <string>

#include "captureengine/media/screenshot_encoding.h"
#include "common/platform/raii_helpers.h"
#include "source_fragment_reader.h"

// A game that presents FP16 pixels and declares nothing: the hook marks its image as linear scRGB of an unknown colour
// space. Cover when to retake it from the desktop and what to save if that fails.

using ce::display_color::Mode;
using ce::screenshot::RawScreenshot;
using ce::screenshot::ScreenshotOutputColorSpace;
using ce::screenshot::SettleUndeclaredScRgb;

namespace {

constexpr uint32_t kScRgb = static_cast<uint32_t>(ScreenshotColorEncoding::LinearScRGB);
constexpr uint32_t kScRgbSdr = static_cast<uint32_t>(ScreenshotColorEncoding::LinearScRGBSdr);

RawScreenshot UndeclaredHookImage() {
    // Black, and twice the white of an SDR display.
    const std::array<uint16_t, 8> pixels{0u, 0u, 0u, 0x3C00u, 0x4000u, 0x4000u, 0x4000u, 0x3C00u};
    RawScreenshot screenshot;
    EXPECT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pixels.data()), 2, 1, 16,
                                                  ScreenshotPixelFormat::RGBA16F, ScreenshotColorEncoding::LinearScRGB,
                                                  screenshot));
    screenshot.header.flags = ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    return screenshot;
}

}  // namespace

TEST(ScreenshotRawHeaderTest, OnlyAnUnknownColourSpaceOnAnHdrDisplayIsRetaken) {
    ScreenshotRawHeaderV2 header{};
    header.pixelFormat = static_cast<uint32_t>(ScreenshotPixelFormat::BGRA8);
    EXPECT_FALSE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, Mode::kHdr))
        << "a colour space the hook saw is trusted";
    header.flags = ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, Mode::kHdr));
    EXPECT_FALSE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, Mode::kSdr));
    EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, Mode::kUnknown))
        << "a display nobody described may be an HDR one";
    const auto fp16 = UndeclaredHookImage();
    for (Mode display : {Mode::kSdr, Mode::kHdr, Mode::kUnknown})
        EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(fp16.header, display));
}

TEST(ScreenshotUndeclaredScRgbTest, OnAnSdrDisplayTheHooksImageIsOnePng) {
    RawScreenshot screenshot = UndeclaredHookImage();
    ASSERT_TRUE(ce::screenshot::IsHdrScreenshotSource(screenshot)) << "what the hook calls it";
    EXPECT_TRUE(SettleUndeclaredScRgb(screenshot.header, Mode::kSdr));
    EXPECT_EQ(screenshot.header.colorEncoding, kScRgbSdr);
    EXPECT_FALSE(ce::screenshot::IsHdrScreenshotSource(screenshot));

    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("ce_undeclared_scrgb_" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    ASSERT_TRUE(std::filesystem::create_directories(directory));
    const auto cleanUp = ce::make_scope_guard([&directory] {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    });
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(com) || com == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(directory, screenshot, published,
                                                         ScreenshotOutputColorSpace::SourceAndBt709, 203.0f,
                                                         ce::screenshot::ScreenshotHdrCalibration::AbsoluteHdr);
    if (SUCCEEDED(com))
        CoUninitialize();
    EXPECT_TRUE(saved);
    EXPECT_TRUE(published.hdrPath.empty()) << "an SDR picture has no HDR variant";
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));
}

TEST(ScreenshotUndeclaredScRgbTest, OnAnHdrDisplayItStaysHdr) {
    RawScreenshot screenshot = UndeclaredHookImage();
    EXPECT_TRUE(SettleUndeclaredScRgb(screenshot.header, Mode::kHdr));
    EXPECT_EQ(screenshot.header.colorEncoding, kScRgb);
    EXPECT_EQ(screenshot.header.flags, 0u) << "nothing is left open";
}

TEST(ScreenshotUndeclaredScRgbTest, OnlyWhatTheHookLeftOpenIsSettled) {
    ScreenshotRawHeaderV2 declared = UndeclaredHookImage().header;
    declared.flags = 0;
    EXPECT_FALSE(SettleUndeclaredScRgb(declared, Mode::kSdr)) << "the game said scRGB";
    EXPECT_EQ(declared.colorEncoding, kScRgb);

    ScreenshotRawHeaderV2 tenBit = UndeclaredHookImage().header;
    tenBit.pixelFormat = static_cast<uint32_t>(ScreenshotPixelFormat::R10G10B10A2);
    tenBit.colorEncoding = static_cast<uint32_t>(ScreenshotColorEncoding::BT709_G22);
    EXPECT_FALSE(SettleUndeclaredScRgb(tenBit, Mode::kHdr)) << "SDR or HDR10, the display does not tell";
    EXPECT_NE(tenBit.flags, 0u);

    ScreenshotRawHeaderV2 noDisplay = UndeclaredHookImage().header;
    EXPECT_FALSE(SettleUndeclaredScRgb(noDisplay, Mode::kUnknown)) << "Windows described no display";
    EXPECT_NE(noDisplay.flags, 0u);
}

// The desktop could not be captured here; TakeScreenshot has to settle the image before it saves it, and only by a
// display Windows described.
TEST(ScreenshotUndeclaredScRgbTest, AFailedRetakeSettlesTheImageBeforeItIsSaved) {
    const std::string source = ce::test_source::ReadFile("captureengine/media/screenshot.cpp");
    const size_t retake = source.find("ShouldRetakeHookScreenshotFromComposedDesktop(screenshot.header, display)");
    ASSERT_NE(retake, std::string::npos);
    const size_t settle =
        source.find("colorUnverified = !ce::screenshot::SettleUndeclaredScRgb(screenshot.header, display)", retake);
    ASSERT_NE(settle, std::string::npos);
    EXPECT_LT(settle, source.find("SaveRawScreenshot(outputDirectory, screenshot, published", retake));
}

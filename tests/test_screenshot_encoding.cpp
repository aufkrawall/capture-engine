#include <gtest/gtest.h>

#include "captureengine/media/screenshot_encoding.h"
#include "common/logging/logging.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixfmt.h>
}

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace {

ScreenshotRawHeaderV2 ValidHeader() {
    ScreenshotRawHeaderV2 header;
    header.pixelFormat = static_cast<uint32_t>(ScreenshotPixelFormat::BGRA8);
    header.colorEncoding = static_cast<uint32_t>(ScreenshotColorEncoding::SRGB);
    header.width = 2;
    header.height = 2;
    header.rowPitch = 8;
    header.payloadSize = 16;
    header.totalSize = sizeof(header) + header.payloadSize;
    header.requestId = 42;
    return header;
}

std::filesystem::path UniqueRawPath() {
    static std::atomic<uint32_t> sequence{1};
    return std::filesystem::temp_directory_path() /
           (L"ce_screenshot_raw_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed)) + L".ready");
}

class TemporaryRawFile {
public:
    TemporaryRawFile() : path_(UniqueRawPath()) {}
    ~TemporaryRawFile() {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }
    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty())
        return {};
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                             static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0)
        return {};
    std::string result(static_cast<size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(),
                            required, nullptr, nullptr) != required) {
        return {};
    }
    return result;
}

struct DecodedAvifInfo {
    bool decoded = false;
    int width = 0;
    int height = 0;
    AVPixelFormat format = AV_PIX_FMT_NONE;
    AVColorPrimaries colorPrimaries = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic colorTransfer = AVCOL_TRC_UNSPECIFIED;
    AVColorSpace colorSpace = AVCOL_SPC_UNSPECIFIED;
    AVColorRange colorRange = AVCOL_RANGE_UNSPECIFIED;
    std::array<ce::screenshot::Yuv10Pixel, 4> firstRow{};
};

DecodedAvifInfo DecodeAvif(const std::filesystem::path& path) {
    DecodedAvifInfo info;
    AVFormatContext* formatContext = nullptr;
    AVCodecContext* codecContext = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    const std::string utf8Path = WideToUtf8(path.wstring());

    do {
        if (utf8Path.empty() || avformat_open_input(&formatContext, utf8Path.c_str(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(formatContext, nullptr) < 0) {
            break;
        }
        const int streamIndex = av_find_best_stream(formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (streamIndex < 0)
            break;
        AVStream* stream = formatContext->streams[streamIndex];
        const AVCodec* decoder = avcodec_find_decoder_by_name("libaom-av1");
        codecContext = avcodec_alloc_context3(decoder);
        if (!decoder || !codecContext || avcodec_parameters_to_context(codecContext, stream->codecpar) < 0 ||
            avcodec_open2(codecContext, decoder, nullptr) < 0) {
            break;
        }
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!packet || !frame)
            break;

        auto receiveFrame = [&]() {
            for (;;) {
                const int receiveResult = avcodec_receive_frame(codecContext, frame);
                if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
                    return false;
                if (receiveResult < 0)
                    return false;
                info.decoded = true;
                info.width = frame->width;
                info.height = frame->height;
                info.format = static_cast<AVPixelFormat>(frame->format);
                info.colorPrimaries = frame->color_primaries;
                info.colorTransfer = frame->color_trc;
                info.colorSpace = frame->colorspace;
                info.colorRange = frame->color_range;
                if (frame->format == AV_PIX_FMT_YUV444P10LE && frame->width >= 4) {
                    const auto* yPlane = reinterpret_cast<const uint16_t*>(frame->data[0]);
                    const auto* uPlane = reinterpret_cast<const uint16_t*>(frame->data[1]);
                    const auto* vPlane = reinterpret_cast<const uint16_t*>(frame->data[2]);
                    for (size_t index = 0; index < info.firstRow.size(); ++index)
                        info.firstRow[index] = {yPlane[index], uPlane[index], vPlane[index]};
                }
                return true;
            }
        };

        while (!info.decoded && av_read_frame(formatContext, packet) >= 0) {
            if (packet->stream_index == streamIndex && avcodec_send_packet(codecContext, packet) >= 0)
                receiveFrame();
            av_packet_unref(packet);
        }
        if (!info.decoded && avcodec_send_packet(codecContext, nullptr) >= 0)
            receiveFrame();
    } while (false);

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codecContext);
    avformat_close_input(&formatContext);
    return info;
}

// Decodes a PNG through WIC into tightly packed 32bpp BGRA; COM must be initialized.
bool DecodePngBgra(const std::filesystem::path& path, UINT width, UINT height, uint8_t* pixels, size_t size) {
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    UINT actualWidth = 0;
    UINT actualHeight = 0;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory))) &&
           SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                        WICDecodeMetadataCacheOnDemand, &decoder)) &&
           SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&actualWidth, &actualHeight)) &&
           actualWidth == width && actualHeight == height && SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
           SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                           nullptr, 0.0, WICBitmapPaletteTypeCustom)) &&
           SUCCEEDED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(size), pixels));
}

}  // namespace

TEST(ScreenshotAvifPlanTest, UsesBoundedParallelTilesForLargeImagesOnly) {
    const ce::screenshot::AvifEncodingPlan fourK = ce::screenshot::SelectAvifEncodingPlan(3840, 2160, 32);
    EXPECT_EQ(fourK.threadCount, 16u);
    EXPECT_EQ(fourK.tileColumnsLog2, 2u);
    EXPECT_EQ(fourK.tileRowsLog2, 1u);

    const ce::screenshot::AvifEncodingPlan fullHd = ce::screenshot::SelectAvifEncodingPlan(1920, 1080, 8);
    EXPECT_EQ(fullHd.threadCount, 8u);
    EXPECT_EQ(fullHd.tileColumnsLog2, 1u);
    EXPECT_EQ(fullHd.tileRowsLog2, 0u);

    const ce::screenshot::AvifEncodingPlan tiny = ce::screenshot::SelectAvifEncodingPlan(4, 4, 32);
    EXPECT_EQ(tiny.threadCount, 4u);
    EXPECT_EQ(tiny.tileColumnsLog2, 0u);
    EXPECT_EQ(tiny.tileRowsLog2, 0u);

    const ce::screenshot::AvifEncodingPlan singleThreaded =
        ce::screenshot::SelectAvifEncodingPlan(3840, 2160, 0);
    EXPECT_EQ(singleThreaded.threadCount, 1u);
    EXPECT_EQ(singleThreaded.tileColumnsLog2, 0u);
    EXPECT_EQ(singleThreaded.tileRowsLog2, 0u);
}

TEST(ScreenshotRawHeaderTest, AcceptsExactVersionedPayload) {
    const ScreenshotRawHeaderV2 header = ValidHeader();
    EXPECT_TRUE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
}

TEST(ScreenshotRawHeaderTest, RejectsStaleMalformedAndTruncatedMetadata) {
    ScreenshotRawHeaderV2 header = ValidHeader();
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId + 1));
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize - 1, header.requestId));

    header = ValidHeader();
    header.magic ^= 1;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
    header = ValidHeader();
    header.version++;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
    header = ValidHeader();
    header.headerSize--;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
    header = ValidHeader();
    header.reserved64 = 1;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
}

// The hook marks a capture whose colour space it could not see (a late attach) in the header's flags; a flag this
// build does not know is still a malformed header.
TEST(ScreenshotRawHeaderTest, AcceptsTheColourSpaceUnknownFlagOnly) {
    ScreenshotRawHeaderV2 header = ValidHeader();
    header.flags = ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    EXPECT_TRUE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
    header.flags = 1u << 1;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
}

// Session 20261212_092059: HDR10 content the hook took for SDR was saved as a washed-out PNG. On an HDR display the
// composed desktop has the true colours; on an SDR one the hook's default stands.
TEST(ScreenshotRawHeaderTest, OnlyAnUnknownColourSpaceOnAnHdrDisplayIsRetaken) {
    ScreenshotRawHeaderV2 header = ValidHeader();
    EXPECT_FALSE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, /*sourceMonitorIsHdr=*/true))
        << "a colour space the hook saw is trusted";
    header.flags = ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, true));
    EXPECT_FALSE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, false));
}

// Undeclared FP16 pixels are HDR on an HDR display and cut off at white on an SDR one. The hook's image would be saved
// as HDR either way.
TEST(ScreenshotRawHeaderTest, UndeclaredFp16IsRetakenOnEveryDisplay) {
    ScreenshotRawHeaderV2 header = ValidHeader();
    header.pixelFormat = static_cast<uint32_t>(ScreenshotPixelFormat::RGBA16F);
    EXPECT_FALSE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, false)) << "declared scRGB";
    header.flags = ScreenshotRawHeaderV2::kFlagColorSpaceUnknown;
    EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, false));
    EXPECT_TRUE(ce::screenshot::ShouldRetakeHookScreenshotFromComposedDesktop(header, true));
}

TEST(ScreenshotRawHeaderTest, RejectsInvalidDimensionsFormatsAndRowPitch) {
    ScreenshotRawHeaderV2 header = ValidHeader();
    header.width = ce::screenshot::kMaximumScreenshotDimension + 1;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));

    header = ValidHeader();
    header.colorEncoding = static_cast<uint32_t>(ScreenshotColorEncoding::BT2020_PQ);
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));

    header = ValidHeader();
    header.rowPitch = 7;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));

    header = ValidHeader();
    header.width = 1;
    header.rowPitch = 65540;
    header.payloadSize = static_cast<uint64_t>(header.rowPitch) * header.height;
    header.totalSize = sizeof(header) + header.payloadSize;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));

    header = ValidHeader();
    header.payloadSize++;
    EXPECT_FALSE(ce::screenshot::ValidateRawHeader(header, header.totalSize, header.requestId));
}

TEST(ScreenshotRawHeaderTest, ReadsExactPayloadAndRejectsTruncation) {
    TemporaryRawFile file;
    const ScreenshotRawHeaderV2 header = ValidHeader();
    const std::array<uint8_t, 16> pixels{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    {
        std::ofstream output(file.Path(), std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.good());
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        output.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
        ASSERT_TRUE(output.good());
    }

    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::ReadRawScreenshot(file.Path(), header.requestId, screenshot));
    EXPECT_EQ(screenshot.pixels, std::vector<uint8_t>(pixels.begin(), pixels.end()));

    {
        std::ofstream output(file.Path(), std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(output.good());
        output.write(reinterpret_cast<const char*>(&header), sizeof(header));
        output.write(reinterpret_cast<const char*>(pixels.data()), pixels.size() - 1);
    }
    EXPECT_FALSE(ce::screenshot::ReadRawScreenshot(file.Path(), header.requestId, screenshot));
}

TEST(ScreenshotRawHeaderTest, CreatesOnlySupportedCheckedLayouts) {
    std::array<uint8_t, 32> pixels{};
    ce::screenshot::RawScreenshot screenshot;
    EXPECT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::BGRA8,
                                                  ScreenshotColorEncoding::SRGB, screenshot));
    EXPECT_EQ(screenshot.header.payloadSize, 16u);
    EXPECT_FALSE(ce::screenshot::MakeRawScreenshot(pixels.data(), ce::screenshot::kMaximumScreenshotDimension + 1, 1, 8,
                                                   ScreenshotPixelFormat::BGRA8, ScreenshotColorEncoding::SRGB,
                                                   screenshot));
    EXPECT_FALSE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 7, ScreenshotPixelFormat::BGRA8,
                                                   ScreenshotColorEncoding::SRGB, screenshot));
    EXPECT_FALSE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::BGRA8,
                                                   ScreenshotColorEncoding::BT2020_PQ, screenshot));
    EXPECT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8,
                                                  ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT709_G22, screenshot));
    EXPECT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 16,
                                                  ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGBSdr, screenshot));
}

TEST(ScreenshotRawHeaderTest, SavesTenBitSdrPresentationAsRegularPng) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    ASSERT_FALSE(error);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    const std::array<uint32_t, 2> pixels{0u, 0x3FFFFFFFu};
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(
        reinterpret_cast<const uint8_t*>(pixels.data()), 2, 1, 8, ScreenshotPixelFormat::R10G10B10A2,
        ScreenshotColorEncoding::BT709_G22, screenshot));
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(directory, screenshot, published);
    if (SUCCEEDED(comResult))
        CoUninitialize();
    EXPECT_TRUE(saved);
    EXPECT_TRUE(published.hdrPath.empty());
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));

    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotRawHeaderTest, SavesLinearFp16SdrPresentationAsRegularPng) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    ASSERT_FALSE(error);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    const std::array<uint16_t, 8> pixels{0u, 0u, 0u, 0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u};
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(
        reinterpret_cast<const uint8_t*>(pixels.data()), 2, 1, 16, ScreenshotPixelFormat::RGBA16F,
        ScreenshotColorEncoding::LinearScRGBSdr, screenshot));
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(directory, screenshot, published);
    if (SUCCEEDED(comResult))
        CoUninitialize();
    EXPECT_TRUE(saved);
    EXPECT_TRUE(published.hdrPath.empty());
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));

    std::filesystem::remove_all(directory, error);
}

// A swapchain's alpha is not part of the image. BioShock Infinite (20261018_020443) left stale
// loading-screen text in it, and the PNG carried it as transparency: washed-out, ghost text.
TEST(ScreenshotRawHeaderTest, SavesEightBitSourcesOpaqueWhateverTheirAlpha) {
    for (const ScreenshotPixelFormat format : {ScreenshotPixelFormat::BGRA8, ScreenshotPixelFormat::RGBA8}) {
        std::filesystem::path directory = UniqueRawPath();
        directory.replace_extension();
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        ASSERT_FALSE(error);
        ASSERT_TRUE(std::filesystem::create_directories(directory));

        // Two pixels with distinct channels and translucent / zero alpha.
        const std::array<uint8_t, 8> pixels{10, 20, 30, 0x10, 200, 150, 100, 0x00};
        ce::screenshot::RawScreenshot screenshot;
        ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 1, 8, format, ScreenshotColorEncoding::SRGB,
                                                      screenshot));
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
        ce::screenshot::ScreenshotPublication published;
        const bool saved = ce::screenshot::SaveRawScreenshot(directory, screenshot, published);
        std::array<uint8_t, 8> decoded{};
        const bool read = saved && DecodePngBgra(published.sdrPath, 2, 1, decoded.data(), decoded.size());
        if (SUCCEEDED(comResult))
            CoUninitialize();
        ASSERT_TRUE(saved);
        ASSERT_TRUE(read) << "the published PNG decodes as a 2x1 image";

        const bool bgra = format == ScreenshotPixelFormat::BGRA8;
        for (size_t pixel = 0; pixel < 2; ++pixel) {
            const uint8_t* in = pixels.data() + pixel * 4;
            const uint8_t* out = decoded.data() + pixel * 4;
            EXPECT_EQ(out[0], bgra ? in[0] : in[2]) << "blue, pixel " << pixel;
            EXPECT_EQ(out[1], in[1]) << "green, pixel " << pixel;
            EXPECT_EQ(out[2], bgra ? in[2] : in[0]) << "red, pixel " << pixel;
            EXPECT_EQ(out[3], 255) << "alpha, pixel " << pixel;
        }
        std::filesystem::remove_all(directory, error);
    }
}

TEST(ScreenshotRawHeaderTest, RefusesToEncodeAnInconsistentInMemoryPayload) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    std::array<uint8_t, 16> pixels{};
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::BGRA8,
                                                  ScreenshotColorEncoding::SRGB, screenshot));
    screenshot.header.payloadSize++;
    ce::screenshot::ScreenshotPublication published;
    published.sdrPath = directory / L"must-not-exist.png";
    EXPECT_FALSE(ce::screenshot::SaveRawScreenshot(directory, screenshot, published));
    EXPECT_FALSE(published.Any());
    EXPECT_TRUE(std::filesystem::is_empty(directory));

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotColorTest, ConvertsFullRangeBt2020PqR10Fixtures) {
    const std::array<uint32_t, 3> fixtures{
        0u,
        0x3FFFFFFFu,
        0x000003FFu,
    };
    const std::array<ce::screenshot::Yuv10Pixel, 3> expected{
        ce::screenshot::Yuv10Pixel{0, 512, 512},
        ce::screenshot::Yuv10Pixel{1023, 512, 512},
        ce::screenshot::Yuv10Pixel{269, 369, 1023},
    };
    for (size_t index = 0; index < fixtures.size(); ++index) {
        ce::screenshot::Yuv10Pixel converted{};
        ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToYuv10(
            ScreenshotPixelFormat::R10G10B10A2, reinterpret_cast<const uint8_t*>(&fixtures[index]), converted));
        EXPECT_EQ(converted.y, expected[index].y);
        EXPECT_EQ(converted.u, expected[index].u);
        EXPECT_EQ(converted.v, expected[index].v);
    }
}

TEST(ScreenshotColorTest, ConvertsLinearScRgbAtEightyNitsPerUnit) {
    const std::array<uint16_t, 4> linearGray{0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u};
    ce::screenshot::Yuv10Pixel converted{};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToYuv10(ScreenshotPixelFormat::RGBA16F,
                                                       reinterpret_cast<const uint8_t*>(linearGray.data()), converted));
    EXPECT_EQ(converted.y, 497);
    EXPECT_EQ(converted.u, 512);
    EXPECT_EQ(converted.v, 512);
}

TEST(ScreenshotColorTest, SanitizesNonFiniteScRgbAndRejectsUnsupportedInput) {
    const std::array<uint16_t, 4> nanPixel{0x7E00u, 0x7E00u, 0x7E00u, 0x3C00u};
    ce::screenshot::Yuv10Pixel converted{};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToYuv10(ScreenshotPixelFormat::RGBA16F,
                                                       reinterpret_cast<const uint8_t*>(nanPixel.data()), converted));
    EXPECT_EQ(converted.y, 0);
    EXPECT_EQ(converted.u, 512);
    EXPECT_EQ(converted.v, 512);
    EXPECT_FALSE(ce::screenshot::ConvertHdrPixelToYuv10(ScreenshotPixelFormat::BGRA8,
                                                        reinterpret_cast<const uint8_t*>(nanPixel.data()), converted));
    EXPECT_FALSE(ce::screenshot::ConvertHdrPixelToYuv10(ScreenshotPixelFormat::RGBA16F, nullptr, converted));
}

TEST(ScreenshotColorTest, ToneMapsHdrToSdrWithExtendedReinhardPreservingMidtonesAndHighlightHeadroom) {
    // 18% middle grey at BT.2408 203-nit diffuse white (36.54 nits = 0.45675 scRGB)
    // stays close to linear SDR 18% grey (~109/255 vs 118 linear, not darkened to ~98).
    const std::array<uint16_t, 4> midGray{0x374Eu, 0x374Eu, 0x374Eu, 0x3C00u};
    ce::screenshot::Bgra8Pixel converted{};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(midGray.data()), 203.0f, converted));
    EXPECT_NEAR(converted.r, 109, 1);
    EXPECT_NEAR(converted.g, 109, 1);
    EXPECT_NEAR(converted.b, 109, 1);
    EXPECT_EQ(converted.a, 255);

    // 203-nit diffuse white and 400/500-nit daylight highlights retain clear
    // headroom below 1000-nit peak white (unlike BT.2390 crushing 400..1000 into 250..255).
    const std::array<uint16_t, 4> diffuseWhite{0x4113u, 0x4113u, 0x4113u, 0x3C00u};  // ~203 nits
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(diffuseWhite.data()), 203.0f, converted));
    EXPECT_NEAR(converted.r, 191, 2);
    EXPECT_EQ(converted.r, converted.g);
    EXPECT_EQ(converted.g, converted.b);
    const std::array<uint16_t, 4> highlight400{0x4500u, 0x4500u, 0x4500u, 0x3C00u};  // 400 nits
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(highlight400.data()), 203.0f, converted));
    EXPECT_NEAR(converted.r, 220, 2);
    EXPECT_LE(converted.r, 230);
    const std::array<uint16_t, 4> highlight500{0x4640u, 0x4640u, 0x4640u, 0x3C00u};  // 500 nits
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(highlight500.data()), 203.0f, converted));
    EXPECT_NEAR(converted.r, 229, 2);
    const std::array<uint16_t, 4> peak1000{0x4A40u, 0x4A40u, 0x4A40u, 0x3C00u};  // 1000 nits
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(peak1000.data()), 203.0f, converted));
    EXPECT_EQ(converted.r, 255);
    EXPECT_EQ(converted.g, 255);
    EXPECT_EQ(converted.b, 255);

    // Saturated bright HDR fire (800, 250, 20 nits = 10.0, 3.125, 0.25 scRGB) keeps
    // vivid orange chroma via maxRGB scaling instead of desaturating toward grey-white.
    const std::array<uint16_t, 4> fireOrange{0x4900u, 0x4240u, 0x3400u, 0x3C00u};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(fireOrange.data()), 203.0f, converted));
    EXPECT_GE(converted.r, 245);
    EXPECT_LE(converted.g, 155);
    EXPECT_LE(converted.b, 50);

    const std::array<uint16_t, 4> nanPixel{0x7E00u, 0x7E00u, 0x7E00u, 0x3C00u};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::RGBA16F, reinterpret_cast<const uint8_t*>(nanPixel.data()), 203.0f, converted));
    EXPECT_EQ(converted.r, 0);
    EXPECT_EQ(converted.g, 0);
    EXPECT_EQ(converted.b, 0);
    EXPECT_FALSE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::BGRA8, reinterpret_cast<const uint8_t*>(midGray.data()), 203.0f, converted));
    EXPECT_FALSE(ce::screenshot::ConvertHdrPixelToSdrBgra(ScreenshotPixelFormat::RGBA16F, nullptr, 203.0f,
                                                          converted));
}

TEST(ScreenshotColorTest, ToneMapsCorrectlyEncodedHdrOverlayGreenWithoutLosingChroma) {
    // Rec.709 green at 320 nits, transformed to Rec.2020 then PQ/RGB10 by the
    // HDR10 overlay shader. Under both 203-nit BT.2408 HDR10 reference white and
    // 320-nit white, maxRGB Extended Reinhard preserves saturated green without washout.
    constexpr uint32_t kHdr10OverlayGreen = 0x18c9ea0du;
    ce::screenshot::Bgra8Pixel converted{};
    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::R10G10B10A2, reinterpret_cast<const uint8_t*>(&kHdr10OverlayGreen), 320.0f,
        converted));
    EXPECT_NEAR(converted.r, 0, 1);
    EXPECT_NEAR(converted.g, 193, 2);
    EXPECT_NEAR(converted.b, 1, 1);
    EXPECT_EQ(converted.a, 255);

    ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToSdrBgra(
        ScreenshotPixelFormat::R10G10B10A2, reinterpret_cast<const uint8_t*>(&kHdr10OverlayGreen), 203.0f,
        converted));
    EXPECT_NEAR(converted.r, 0, 1);
    EXPECT_NEAR(converted.g, 211, 2);
    EXPECT_NEAR(converted.b, 1, 1);
    EXPECT_EQ(converted.a, 255);
}

TEST(ScreenshotColorTest, ExplicitBt709PublishesAnHdrSourceAsPng) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    std::vector<uint16_t> pixels(4 * 4 * 4, 0x3C00u);
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pixels.data()), 4, 4, 32,
                                                  ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, screenshot));

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(
        directory, screenshot, published, ce::screenshot::ScreenshotOutputColorSpace::Bt709, 80.0f);
    if (SUCCEEDED(comResult))
        CoUninitialize();
    EXPECT_TRUE(saved);
    EXPECT_TRUE(published.hdrPath.empty());
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));
    if (std::filesystem::exists(published.sdrPath))
        EXPECT_GT(std::filesystem::file_size(published.sdrPath), 64u);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotAvifTest, SourceBuiltLibaomEncodesTenBit444WithHdrMetadata) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    std::vector<uint32_t> pixels(16, 0x3FFFFFFFu);
    pixels[0] = 0;
    pixels[1] = 0x000003FFu;
    pixels[2] = 0x000FFC00u;
    pixels[3] = 0x3FF00000u;
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pixels.data()), 4, 4, 16,
                                                  ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, screenshot));

    ce::screenshot::ScreenshotPublication published;
    const std::filesystem::path logPath = directory / L"encode.log";
    Log_Init(WideToUtf8(logPath.wstring()), LogLevel::Debug);
    const bool saved = ce::screenshot::SaveRawScreenshot(directory, screenshot, published);
    Log_Shutdown();
    std::ifstream logInput(logPath, std::ios::binary);
    const std::string encodeLog((std::istreambuf_iterator<char>(logInput)), std::istreambuf_iterator<char>());
    EXPECT_TRUE(saved) << encodeLog;
    EXPECT_TRUE(published.sdrPath.empty());
    EXPECT_EQ(published.hdrPath.extension(), L".avif");
    EXPECT_TRUE(std::filesystem::exists(published.hdrPath));

    const DecodedAvifInfo decoded = DecodeAvif(published.hdrPath);
    EXPECT_TRUE(decoded.decoded);
    EXPECT_EQ(decoded.width, 4);
    EXPECT_EQ(decoded.height, 4);
    EXPECT_EQ(decoded.format, AV_PIX_FMT_YUV444P10LE);
    EXPECT_EQ(decoded.colorPrimaries, AVCOL_PRI_BT2020);
    EXPECT_EQ(decoded.colorTransfer, AVCOL_TRC_SMPTE2084);
    EXPECT_EQ(decoded.colorSpace, AVCOL_SPC_BT2020_NCL);
    EXPECT_EQ(decoded.colorRange, AVCOL_RANGE_JPEG);
    for (size_t index = 0; index < decoded.firstRow.size(); ++index) {
        ce::screenshot::Yuv10Pixel expected{};
        ASSERT_TRUE(ce::screenshot::ConvertHdrPixelToYuv10(ScreenshotPixelFormat::R10G10B10A2,
                                                           reinterpret_cast<const uint8_t*>(&pixels[index]), expected));
        const auto error = [](uint16_t actual, uint16_t reference) {
            return actual > reference ? actual - reference : reference - actual;
        };
        EXPECT_LE(error(decoded.firstRow[index].y, expected.y), 32u);
        EXPECT_LE(error(decoded.firstRow[index].u, expected.u), 32u);
        EXPECT_LE(error(decoded.firstRow[index].v, expected.v), 32u);
    }

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotColorTest, ClassifiesOnlyGenuineHdrPayloadsAsHdrSources) {
    std::array<uint8_t, 32> pixels{};
    ce::screenshot::RawScreenshot screenshot;

    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, screenshot));
    EXPECT_TRUE(ce::screenshot::IsHdrScreenshotSource(screenshot));
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 16, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, screenshot));
    EXPECT_TRUE(ce::screenshot::IsHdrScreenshotSource(screenshot));

    // Ten-bit storage and FP16 storage are not evidence of HDR content: a
    // combined request must not invent an AVIF for an SDR presentation.
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT709_G22, screenshot));
    EXPECT_FALSE(ce::screenshot::IsHdrScreenshotSource(screenshot));
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 16, ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGBSdr, screenshot));
    EXPECT_FALSE(ce::screenshot::IsHdrScreenshotSource(screenshot));
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 2, 8, ScreenshotPixelFormat::BGRA8,
                                                  ScreenshotColorEncoding::SRGB, screenshot));
    EXPECT_FALSE(ce::screenshot::IsHdrScreenshotSource(screenshot));
}

TEST(ScreenshotColorTest, CombinedModePublishesPairedHdrAndSdrVariantsOfOneCapture) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    std::vector<uint32_t> pixels(16, 0x3FFFFFFFu);
    pixels[0] = 0;
    pixels[1] = 0x000003FFu;
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pixels.data()), 4, 4, 16,
                                                  ScreenshotPixelFormat::R10G10B10A2,
                                                  ScreenshotColorEncoding::BT2020_PQ, screenshot));

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const std::filesystem::path logPath = directory / L"encode.log";
    Log_Init(WideToUtf8(logPath.wstring()), LogLevel::Debug);
    const bool saved = ce::screenshot::SaveRawScreenshot(
        directory, screenshot, published, ce::screenshot::ScreenshotOutputColorSpace::SourceAndBt709, 200.0f);
    Log_Shutdown();
    if (SUCCEEDED(comResult))
        CoUninitialize();
    std::ifstream logInput(logPath, std::ios::binary);
    const std::string encodeLog((std::istreambuf_iterator<char>(logInput)), std::istreambuf_iterator<char>());

    EXPECT_TRUE(saved) << encodeLog;
    EXPECT_EQ(published.hdrPath.extension(), L".avif");
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_TRUE(std::filesystem::exists(published.hdrPath));
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));
    // One capture, one name: the pair must differ only by extension so the two
    // variants stay recognizable as the same screenshot.
    EXPECT_EQ(published.hdrPath.parent_path(), directory);
    EXPECT_EQ(published.hdrPath.stem(), published.sdrPath.stem());

    // Exactly the two published variants beside this test's own log file: no
    // staging placeholder and no third output survives the publication.
    size_t publishedFiles = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path() != logPath)
            ++publishedFiles;
    }
    EXPECT_EQ(publishedFiles, 2u) << encodeLog;

    const DecodedAvifInfo decoded = DecodeAvif(published.hdrPath);
    EXPECT_TRUE(decoded.decoded);
    EXPECT_EQ(decoded.format, AV_PIX_FMT_YUV444P10LE);
    EXPECT_EQ(decoded.colorTransfer, AVCOL_TRC_SMPTE2084);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotColorTest, CombinedModePublishesBothVariantsOfAnScRgbHdrCapture) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    std::vector<uint16_t> pixels(4 * 4 * 4, 0x3C00u);
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(reinterpret_cast<const uint8_t*>(pixels.data()), 4, 4, 32,
                                                  ScreenshotPixelFormat::RGBA16F,
                                                  ScreenshotColorEncoding::LinearScRGB, screenshot));

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(
        directory, screenshot, published, ce::screenshot::ScreenshotOutputColorSpace::SourceAndBt709, 80.0f);
    if (SUCCEEDED(comResult))
        CoUninitialize();

    EXPECT_TRUE(saved);
    EXPECT_EQ(published.hdrPath.extension(), L".avif");
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_EQ(published.hdrPath.stem(), published.sdrPath.stem());
    EXPECT_TRUE(std::filesystem::exists(published.hdrPath));
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

TEST(ScreenshotColorTest, CombinedModePublishesOnlyOnePngForAnSdrSource) {
    std::filesystem::path directory = UniqueRawPath();
    directory.replace_extension();
    std::error_code staleCleanupError;
    std::filesystem::remove_all(directory, staleCleanupError);
    ASSERT_FALSE(staleCleanupError);
    ASSERT_TRUE(std::filesystem::create_directories(directory));

    const std::array<uint8_t, 8> pixels{0, 0, 0, 255, 255, 255, 255, 255};
    ce::screenshot::RawScreenshot screenshot;
    ASSERT_TRUE(ce::screenshot::MakeRawScreenshot(pixels.data(), 2, 1, 8, ScreenshotPixelFormat::BGRA8,
                                                  ScreenshotColorEncoding::SRGB, screenshot));

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ASSERT_TRUE(SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE);
    ce::screenshot::ScreenshotPublication published;
    const bool saved = ce::screenshot::SaveRawScreenshot(
        directory, screenshot, published, ce::screenshot::ScreenshotOutputColorSpace::SourceAndBt709, 200.0f);
    if (SUCCEEDED(comResult))
        CoUninitialize();

    // Windows and the game are not in HDR mode, so there is no HDR variant to
    // publish: a combined request must not fabricate one from SDR pixels.
    EXPECT_TRUE(saved);
    EXPECT_TRUE(published.hdrPath.empty());
    EXPECT_EQ(published.sdrPath.extension(), L".png");
    EXPECT_TRUE(std::filesystem::exists(published.sdrPath));
    size_t publishedFiles = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file())
            ++publishedFiles;
    }
    EXPECT_EQ(publishedFiles, 1u);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

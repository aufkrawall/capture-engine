#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/encoder_block_activity.h"

extern "C" {
#include <libavutil/buffer.h>
}

// CE's own adaptive quantization (encoder_block_activity.h): the shader against a plain C++ version of what it is meant
// to compute, on WARP, and the deltas it leads to. That NVENC applies them block by block is NvencQpDeltaMapTest.

namespace {

using ce::media::EncoderBlockActivity;
using ce::media::QpMapGrid;

TEST(EncoderBlockActivityTest, GridFollowsTheCodecsBlocksAndCoversPartialOnes) {
    const QpMapGrid av1 = ce::media::QpMapGridFor("av1_nvenc", 3840, 2160);
    EXPECT_EQ(av1.block, 64);
    EXPECT_EQ(av1.columns, 60);
    EXPECT_EQ(av1.rows, 34) << "2160 is 33.75 blocks";
    EXPECT_EQ(av1.Size(), 2040u);
    EXPECT_EQ(ce::media::QpMapGridFor("hevc_nvenc", 1920, 1080).Size(), 60u * 34u);
    EXPECT_EQ(ce::media::QpMapGridFor("h264_nvenc", 1920, 1080).Size(), 120u * 68u);
    EXPECT_EQ(ce::media::QpMapGridFor("av1_amf", 1920, 1080).Size(), 0u);
    EXPECT_EQ(ce::media::QpMapGridFor(nullptr, 1920, 1080).Size(), 0u);
    EXPECT_EQ(ce::media::QpMapGridFor("av1_nvenc", 0, 1080).Size(), 0u);
}

TEST(EncoderBlockActivityTest, StrengthScalesAroundNvencsDefault) {
    using ce::media::QpDeltaPerActivity;
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("av1_nvenc", 8), 4.0);
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("av1_nvenc", 0), 4.0) << "auto";
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("av1_nvenc", 4), 2.0);
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("av1_nvenc", 99), QpDeltaPerActivity("av1_nvenc", 15));
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("hevc_nvenc", 8), 0.5);
    EXPECT_DOUBLE_EQ(QpDeltaPerActivity("h264_nvenc", 8), 0.25);
}

TEST(EncoderBlockActivityTest, DeltasCentreOnTheFrameAndGiveFlatBlocksFinerSteps) {
    QpMapGrid grid;
    grid.block = 64;
    grid.columns = 3;
    grid.rows = 2;
    // Rows are padded, as a mapped texture's are.
    const std::vector<float> activity = {0.0f, 2.0f, 4.0f, 99.0f, 6.0f, 8.0f, 10.0f, 99.0f};
    std::vector<int8_t> deltas(grid.Size());
    ce::media::ActivityToQpDeltas(activity.data(), 4 * sizeof(float), grid, 4.0, deltas.data());
    EXPECT_EQ(deltas, (std::vector<int8_t>{-20, -12, -4, 4, 12, 20}));
    // A uniform frame leaves everything to the rate control.
    const std::vector<float> uniform(8, 7.5f);
    ce::media::ActivityToQpDeltas(uniform.data(), 4 * sizeof(float), grid, 4.0, deltas.data());
    EXPECT_EQ(deltas, std::vector<int8_t>(6, 0));
    // Whatever comes in, a delta stays in range.
    const std::vector<float> wild = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1e6f, 0.0f};
    ce::media::ActivityToQpDeltas(wild.data(), 4 * sizeof(float), grid, 7.5, deltas.data());
    EXPECT_EQ(deltas[5], 113);
    EXPECT_EQ(deltas[0], -113);
}

struct Picture {
    int width;
    int height;
    std::vector<uint16_t> codes;  // 10-bit luma
    int At(int x, int y) const {
        return codes[static_cast<size_t>(std::min(y, height - 1)) * width + std::min(x, width - 1)];
    }
};

// Left third flat, middle third a gradient, right third noise.
Picture TestPicture(int width, int height) {
    Picture picture{width, height, {}};
    picture.codes.resize(static_cast<size_t>(width) * height);
    std::mt19937 random(7);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int code = x < width / 3 ? 400 : x < 2 * width / 3 ? 200 + (x + y) % 256 : 100 + static_cast<int>(random() % 800);
            picture.codes[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(code & ~3);  // exact in 8 bits too
        }
    }
    return picture;
}

std::vector<float> ReferenceActivity(const Picture& picture, const QpMapGrid& grid, double codeScale) {
    std::vector<float> activity;
    for (int row = 0; row < grid.rows; ++row) {
        for (int column = 0; column < grid.columns; ++column) {
            double sum = 0.0;
            int parts = 0;
            for (int y = 0; y < grid.block; y += 8) {
                for (int x = 0; x < grid.block; x += 8, ++parts) {
                    double mean = 0.0;
                    double square = 0.0;
                    for (int m = 0; m < 4; ++m) {
                        for (int n = 0; n < 4; ++n) {
                            const double code = codeScale * picture.At(column * grid.block + x + n * 2 + (m & 1),
                                                                       row * grid.block + y + m * 2);
                            mean += code / 16.0;
                            square += code * code / 16.0;
                        }
                    }
                    sum += std::log2(std::max(square - mean * mean, 0.0) + 1.0);
                }
            }
            activity.push_back(static_cast<float>(sum / parts));
        }
    }
    return activity;
}

class BlockActivityOnWarp : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, device_.addressof(), nullptr, context_.addressof())));
    }
    ce::ComGuard<ID3D11Texture2D> Upload(const Picture& picture, DXGI_FORMAT format) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = static_cast<UINT>(picture.width);
        desc.Height = static_cast<UINT>(picture.height);
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        const size_t pixels = picture.codes.size();
        std::vector<uint8_t> bytes;
        UINT pitch = 0;
        if (format == DXGI_FORMAT_NV12) {
            pitch = desc.Width;
            bytes.assign(pixels * 3 / 2, 0x80);
            for (size_t index = 0; index < pixels; ++index)
                bytes[index] = static_cast<uint8_t>(picture.codes[index] >> 2);
        } else {
            pitch = desc.Width * 2;
            bytes.assign(pixels * 3, 0x80);
            for (size_t index = 0; index < pixels; ++index) {
                const auto word = static_cast<uint16_t>(picture.codes[index] << 6);
                std::memcpy(&bytes[index * 2], &word, 2);
            }
        }
        const D3D11_SUBRESOURCE_DATA data = {bytes.data(), pitch, 0};
        ce::ComGuard<ID3D11Texture2D> texture;
        EXPECT_TRUE(SUCCEEDED(device_->CreateTexture2D(&desc, &data, texture.addressof())));
        return texture;
    }
    void WaitForGpu() {
        const D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
        ce::ComGuard<ID3D11Query> query;
        ASSERT_TRUE(SUCCEEDED(device_->CreateQuery(&desc, query.addressof())));
        context_->End(query.get());
        context_->Flush();
        while (context_->GetData(query.get(), nullptr, 0, 0) == S_FALSE)
            SwitchToThread();
    }

    ce::ComGuard<ID3D11Device> device_;
    ce::ComGuard<ID3D11DeviceContext> context_;
};

TEST_F(BlockActivityOnWarp, TheShaderMeasuresWhatTheReferenceDoes) {
    // Neither size is a multiple of every block: the last row and column are partial.
    const Picture picture = TestPicture(328, 184);
    const struct {
        DXGI_FORMAT format;
        double codeScale;  // a full-scale code reads as 1023
    } formats[] = {{DXGI_FORMAT_NV12, 1023.0 / 1020.0}, {DXGI_FORMAT_P010, 1023.0 * 64.0 / 65535.0}};
    for (const char* encoder : {"av1_nvenc", "hevc_nvenc", "h264_nvenc"}) {
        const QpMapGrid grid = ce::media::QpMapGridFor(encoder, picture.width, picture.height);
        for (const auto& [format, codeScale] : formats) {
            SCOPED_TRACE(std::string(encoder) + " format " + std::to_string(format));
            const ce::ComGuard<ID3D11Texture2D> texture = Upload(picture, format);
            EncoderBlockActivity activity;
            std::string error;
            ASSERT_TRUE(activity.Init(device_.get(), encoder, format, picture.width, picture.height, 8, &error)) << error;
            const int measurement = activity.Measure(context_.get(), texture.get());
            ASSERT_NE(measurement, EncoderBlockActivity::kNoMeasurement);
            WaitForGpu();
            AVBufferRef* map = activity.TakeQpMap(context_.get(), measurement);
            ASSERT_NE(map, nullptr);
            ASSERT_EQ(map->size, grid.Size());

            const std::vector<float> reference = ReferenceActivity(picture, grid, codeScale);
            std::vector<int8_t> expected(grid.Size());
            ce::media::ActivityToQpDeltas(reference.data(), static_cast<size_t>(grid.columns) * sizeof(float), grid,
                                          ce::media::QpDeltaPerActivity(encoder, 8), expected.data());
            const auto* deltas = reinterpret_cast<const int8_t*>(map->data);
            for (size_t block = 0; block < grid.Size(); ++block)
                EXPECT_NEAR(deltas[block], expected[block], 1) << "block " << block;
            // Flat on the left, noise on the right.
            EXPECT_LT(deltas[0], 0);
            EXPECT_GT(deltas[grid.columns - 2], 0);
            av_buffer_unref(&map);
        }
    }
}

TEST_F(BlockActivityOnWarp, OverlappingFramesKeepTheirOwnMeasurements) {
    const Picture busy = TestPicture(640, 384);
    Picture flat = busy;
    std::fill(flat.codes.begin(), flat.codes.end(), static_cast<uint16_t>(400));
    const ce::ComGuard<ID3D11Texture2D> busyTexture = Upload(busy, DXGI_FORMAT_NV12);
    const ce::ComGuard<ID3D11Texture2D> flatTexture = Upload(flat, DXGI_FORMAT_NV12);
    EncoderBlockActivity activity;
    ASSERT_TRUE(activity.Init(device_.get(), "hevc_nvenc", DXGI_FORMAT_NV12, 640, 384, 15, nullptr));
    // Three frames wait for the encoder at once.
    const int first = activity.Measure(context_.get(), busyTexture.get());
    const int second = activity.Measure(context_.get(), flatTexture.get());
    const int third = activity.Measure(context_.get(), busyTexture.get());
    EXPECT_NE(first, second);
    EXPECT_NE(second, third);
    EXPECT_NE(first, third);
    WaitForGpu();
    AVBufferRef* firstMap = activity.TakeQpMap(context_.get(), first);
    AVBufferRef* secondMap = activity.TakeQpMap(context_.get(), second);
    ASSERT_NE(firstMap, nullptr);
    ASSERT_NE(secondMap, nullptr);
    const auto energy = [](const AVBufferRef* map) {
        return std::accumulate(map->data, map->data + map->size, 0,
                               [](int sum, uint8_t value) { return sum + std::abs(static_cast<int8_t>(value)); });
    };
    EXPECT_GT(energy(firstMap), 0);
    EXPECT_EQ(energy(secondMap), 0);
    av_buffer_unref(&firstMap);
    av_buffer_unref(&secondMap);
    // Taken and discarded readbacks are used again.
    activity.Discard(third);
    const int reused = activity.Measure(context_.get(), busyTexture.get());
    EXPECT_TRUE(reused == first || reused == second || reused == third);
    activity.Discard(reused);
    activity.Discard(EncoderBlockActivity::kNoMeasurement);
    EXPECT_EQ(activity.TakeQpMap(context_.get(), EncoderBlockActivity::kNoMeasurement), nullptr);
}

TEST_F(BlockActivityOnWarp, RefusesWhatItCannotRead) {
    EncoderBlockActivity activity;
    std::string error;
    EXPECT_FALSE(activity.Init(device_.get(), "av1_nvenc", DXGI_FORMAT_B8G8R8A8_UNORM, 640, 360, 8, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(activity.Init(device_.get(), "av1_amf", DXGI_FORMAT_NV12, 640, 360, 8, &error));
    EXPECT_FALSE(activity.Active());
    EXPECT_EQ(activity.Measure(context_.get(), nullptr), EncoderBlockActivity::kNoMeasurement);
}

}  // namespace

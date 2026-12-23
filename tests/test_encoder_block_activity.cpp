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
#include <memory>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/encoder_block_activity.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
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
    const auto spatial = [](const char* encoder, int strength) {
        const ce::media::AqWeights weights = ce::media::AqWeightsFor(encoder, true, strength, false);
        EXPECT_DOUBLE_EQ(weights.perChange, 0.0);
        return weights.perActivity;
    };
    EXPECT_DOUBLE_EQ(spatial("av1_nvenc", 8), 4.0);
    EXPECT_DOUBLE_EQ(spatial("av1_nvenc", 0), 4.0) << "auto";
    EXPECT_DOUBLE_EQ(spatial("av1_nvenc", 4), 2.0);
    EXPECT_DOUBLE_EQ(spatial("av1_nvenc", 99), spatial("av1_nvenc", 15));
    EXPECT_DOUBLE_EQ(spatial("hevc_nvenc", 8), 0.5);
    EXPECT_DOUBLE_EQ(spatial("h264_nvenc", 8), 0.25);
    // The temporal part has no setting of its own and works without the spatial one.
    const ce::media::AqWeights temporal = ce::media::AqWeightsFor("av1_nvenc", false, 15, true);
    EXPECT_DOUBLE_EQ(temporal.perActivity, 0.0);
    EXPECT_DOUBLE_EQ(temporal.perChange, 8.0);
    EXPECT_DOUBLE_EQ(ce::media::AqWeightsFor("av1_amf", true, 8, true).perChange, 0.0);
}

using ce::media::BlockMeasurement;

std::vector<int8_t> Deltas(const std::vector<BlockMeasurement>& blocks, size_t stride, const QpMapGrid& grid,
                           const ce::media::AqWeights& weights, bool hasPrevious = false, int frameOffset = 0,
                           const ce::media::FollowingCosts& following = {}) {
    std::vector<int8_t> deltas(grid.Size());
    ce::media::BlocksToQpDeltas(blocks.data(), stride * sizeof(BlockMeasurement), grid, weights, hasPrevious, frameOffset,
                                following, deltas.data());
    return deltas;
}

TEST(EncoderBlockActivityTest, DeltasCentreOnTheFrameAndGiveFlatBlocksFinerSteps) {
    QpMapGrid grid;
    grid.block = 64;
    grid.columns = 3;
    grid.rows = 2;
    // Rows are padded, as a mapped texture's are.
    const std::vector<BlockMeasurement> blocks = {{0.0f, 0}, {2.0f, 0}, {4.0f, 0},  {99.0f, 0},
                                                  {6.0f, 0}, {8.0f, 0}, {10.0f, 0}, {99.0f, 0}};
    EXPECT_EQ(Deltas(blocks, 4, grid, {4.0, 0.0}), (std::vector<int8_t>{-20, -12, -4, 4, 12, 20}));
    // The first pass moves the whole frame.
    EXPECT_EQ(Deltas(blocks, 4, grid, {4.0, 0.0}, false, 7), (std::vector<int8_t>{-13, -5, 3, 11, 19, 27}));
    // A uniform frame leaves everything to the rate control.
    EXPECT_EQ(Deltas(std::vector<BlockMeasurement>(8, {7.5f, 3.0f}), 4, grid, {4.0, 8.0}, true),
              std::vector<int8_t>(6, 0));
    // Whatever comes in, a delta stays in range.
    std::vector<BlockMeasurement> wild(8, {0.0f, 0.0f});
    wild[6] = {1e6f, 0.0f};
    const std::vector<int8_t> bounded = Deltas(wild, 4, grid, {7.5, 0.0});
    EXPECT_EQ(bounded[5], 113);
    EXPECT_EQ(bounded[0], -113);
    EXPECT_EQ(Deltas(wild, 4, grid, {7.5, 0.0}, false, 100)[5], 127);
}

using ce::media::FollowingCosts;

std::shared_ptr<const std::vector<float>> Costs(std::vector<float> values) {
    return std::make_shared<const std::vector<float>>(std::move(values));
}

TEST(EncoderBlockActivityTest, BlocksTheNextFramesStillUseGetFinerSteps) {
    QpMapGrid grid;
    grid.block = 64;
    grid.columns = 2;
    grid.rows = 1;
    const std::vector<BlockMeasurement> blocks(2, {8.0f, 0.0f});
    const ce::media::AqWeights weights = ce::media::AqWeightsFor("av1_nvenc", false, 0, false, true);
    EXPECT_GT(weights.perUse, 0.0);
    EXPECT_DOUBLE_EQ(ce::media::AqWeightsFor("av1_nvenc", true, 8, true).perUse, 0.0) << "only with lookahead";
    // The left block is predicted without a rest, the right one not at all.
    FollowingCosts following{2, 1, {Costs({0.0f, 100.0f})}};
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{-6, 6}));
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 3, following), (std::vector<int8_t>{-3, 9}));
    // Three frames that use it count as four uses.
    following.frames.assign(3, Costs({0.0f, 100.0f}));
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{-12, 12}));
    // Nothing gets through a frame that could not use the block.
    following.frames = {Costs({100.0f, 100.0f}), Costs({0.0f, 100.0f}), Costs({0.0f, 100.0f})};
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{0, 0}));
    // A frame that shows the same picture again uses all that is left, here twice as much on the left.
    following.frames = {Costs({0.0f, 100.0f}), nullptr, nullptr};
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{-12, 12}));
    following.frames = {nullptr};
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{0, 0}));
    // The last frame of a stream has nothing ahead.
    following.frames.clear();
    EXPECT_EQ(Deltas(blocks, 2, grid, weights, false, 0, following), (std::vector<int8_t>{0, 0}));
}

TEST(EncoderBlockActivityTest, SmallBlocksTakeTheCostOfTheirPlaceInTheFrame) {
    QpMapGrid grid;
    grid.block = 32;
    grid.columns = 5;  // the last column lies past the cells of a frame that is not a multiple of 64
    grid.rows = 3;
    const std::vector<BlockMeasurement> blocks(15, {8.0f, 0.0f});
    const FollowingCosts following{2, 1, {Costs({0.0f, 100.0f})}};
    const std::vector<int8_t> deltas = Deltas(blocks, 5, grid, {0.0, 0.0, 10.0}, false, 0, following);
    for (size_t index = 0; index < deltas.size(); ++index)
        EXPECT_EQ(deltas[index] < 0, index % 5 < 2) << index;
}

TEST(EncoderBlockActivityTest, DetailThatStaysGetsFinerStepsThanDetailThatChanges) {
    QpMapGrid grid;
    grid.block = 32;
    grid.columns = 4;
    grid.rows = 1;
    // Still and moving detail, still and flickering flat area.
    const std::vector<BlockMeasurement> blocks = {{12.0f, 0.0f}, {12.0f, 60.0f}, {2.0f, 0.0f}, {2.0f, 60.0f}};
    const std::vector<int8_t> temporal = Deltas(blocks, 4, grid, {0.0, 8.0}, true);
    EXPECT_LT(temporal[0], temporal[1]);
    EXPECT_LT(temporal[2], temporal[3]);
    EXPECT_LT(temporal[0], temporal[2]) << "an error in still detail is carried on longest";
    EXPECT_LT(temporal[0], 0);
    EXPECT_GE(temporal[0], -32) << "at most four doublings";
    // Nothing to compare the first frame with.
    EXPECT_EQ(Deltas(blocks, 4, grid, {0.0, 8.0}, false), std::vector<int8_t>(4, 0));
}

TEST(EncoderBlockActivityTest, AUniformMapMovesTheWholeFrame) {
    const QpMapGrid grid = ce::media::QpMapGridFor("av1_nvenc", 1920, 1080);
    AVBufferRef* map = ce::media::UniformQpMap(grid, -9);
    ASSERT_NE(map, nullptr);
    EXPECT_EQ(std::vector<int8_t>(map->data, map->data + map->size), std::vector<int8_t>(grid.Size(), -9));
    av_buffer_unref(&map);
    EXPECT_EQ(ce::media::UniformQpMap({}, 3), nullptr);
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

std::vector<BlockMeasurement> ReferenceBlocks(const Picture& picture, const Picture& previous, const QpMapGrid& grid,
                                              double codeScale) {
    std::vector<BlockMeasurement> blocks;
    for (int row = 0; row < grid.rows; ++row) {
        for (int column = 0; column < grid.columns; ++column) {
            double sum = 0.0;
            double change = 0.0;
            int parts = 0;
            for (int y = 0; y < grid.block; y += 8) {
                for (int x = 0; x < grid.block; x += 8, ++parts) {
                    double mean = 0.0;
                    double square = 0.0;
                    for (int m = 0; m < 4; ++m) {
                        for (int n = 0; n < 4; ++n) {
                            const int px = column * grid.block + x + n * 2 + (m & 1);
                            const int py = row * grid.block + y + m * 2;
                            const double code = codeScale * picture.At(px, py);
                            change += std::abs(code - codeScale * previous.At(px, py)) / 16.0;
                            mean += code / 16.0;
                            square += code * code / 16.0;
                        }
                    }
                    sum += std::log2(std::max(square - mean * mean, 0.0) + 1.0);
                }
            }
            blocks.push_back({static_cast<float>(sum / parts), static_cast<float>(change / parts)});
        }
    }
    return blocks;
}

// Stands for the pool frame whose texture is measured: only its reference counts.
AVFrame* PoolFrame() {
    AVFrame* frame = av_frame_alloc();
    frame->format = AV_PIX_FMT_NV12;
    frame->width = frame->height = 16;
    EXPECT_EQ(av_frame_get_buffer(frame, 0), 0);
    return frame;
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
    const Picture previous = TestPicture(328, 184);
    Picture picture = previous;
    for (int y = 0; y < picture.height / 2; ++y) {
        for (int x = 0; x < picture.width; ++x)
            picture.codes[static_cast<size_t>(y) * picture.width + x] =
                static_cast<uint16_t>(previous.At(x + 5, y) + 4 * (x & 3));
    }
    const struct {
        DXGI_FORMAT format;
        double codeScale;  // a full-scale code reads as 1023
    } formats[] = {{DXGI_FORMAT_NV12, 1023.0 / 1020.0}, {DXGI_FORMAT_P010, 1023.0 * 64.0 / 65535.0}};
    for (const char* encoder : {"av1_nvenc", "hevc_nvenc", "h264_nvenc"}) {
        const QpMapGrid grid = ce::media::QpMapGridFor(encoder, picture.width, picture.height);
        for (const auto& [format, codeScale] : formats) {
            const ce::ComGuard<ID3D11Texture2D> previousTexture = Upload(previous, format);
            const ce::ComGuard<ID3D11Texture2D> texture = Upload(picture, format);
            const std::vector<BlockMeasurement> reference = ReferenceBlocks(picture, previous, grid, codeScale);
            for (const bool temporal : {false, true}) {
                SCOPED_TRACE(std::string(encoder) + " format " + std::to_string(format) + (temporal ? " temporal" : ""));
                const ce::media::AqWeights weights = ce::media::AqWeightsFor(encoder, true, 8, temporal);
                EncoderBlockActivity activity;
                std::string error;
                ASSERT_TRUE(activity.Init(device_.get(), encoder, format, picture.width, picture.height, weights, &error))
                    << error;
                AVFrame* owner = PoolFrame();
                activity.Discard(activity.Measure(context_.get(), previousTexture.get(), owner));
                EXPECT_EQ(activity.HeldFrames(), temporal ? 1u : 0u);
                const int measurement = activity.Measure(context_.get(), texture.get(), owner);
                av_frame_free(&owner);
                ASSERT_NE(measurement, EncoderBlockActivity::kNoMeasurement);
                WaitForGpu();
                AVBufferRef* map = activity.TakeQpMap(context_.get(), measurement, 3);
                ASSERT_NE(map, nullptr);
                ASSERT_EQ(map->size, grid.Size());
                const std::vector<int8_t> expected =
                    Deltas(reference, static_cast<size_t>(grid.columns), grid, weights, true, 3);
                const auto* deltas = reinterpret_cast<const int8_t*>(map->data);
                for (size_t block = 0; block < grid.Size(); ++block)
                    EXPECT_NEAR(deltas[block], expected[block], 1) << "block " << block;
                if (!temporal) {
                    // Flat on the left, noise on the right.
                    const size_t lastRow = grid.Size() - static_cast<size_t>(grid.columns);
                    EXPECT_LT(deltas[lastRow], 3);
                    EXPECT_GT(deltas[lastRow + static_cast<size_t>(grid.columns) - 2], 3);
                }
                av_buffer_unref(&map);
            }
        }
    }
}

TEST_F(BlockActivityOnWarp, ARepeatedPictureKeepsTheMapOfItsSource) {
    const Picture still = TestPicture(640, 384);
    Picture moved = still;
    for (int y = 0; y < moved.height; ++y) {
        for (int x = 0; x < moved.width / 2; ++x)
            moved.codes[static_cast<size_t>(y) * moved.width + x] = static_cast<uint16_t>(still.At(x, y) ^ 0x80);
    }
    const ce::ComGuard<ID3D11Texture2D> stillTexture = Upload(still, DXGI_FORMAT_NV12);
    const ce::ComGuard<ID3D11Texture2D> movedTexture = Upload(moved, DXGI_FORMAT_NV12);
    EncoderBlockActivity activity;
    ASSERT_TRUE(activity.Init(device_.get(), "hevc_nvenc", DXGI_FORMAT_NV12, 640, 384,
                              ce::media::AqWeightsFor("hevc_nvenc", true, 8, true), nullptr));
    EXPECT_EQ(activity.MeasureRepeat(context_.get()), EncoderBlockActivity::kNoMeasurement) << "nothing measured yet";
    AVFrame* owner = PoolFrame();
    const auto map = [&](int measurement) {
        WaitForGpu();
        AVBufferRef* taken = activity.TakeQpMap(context_.get(), measurement);
        std::vector<int8_t> deltas;
        if (taken)
            deltas.assign(taken->data, taken->data + taken->size);
        av_buffer_unref(&taken);
        return deltas;
    };
    activity.Discard(activity.Measure(context_.get(), stillTexture.get(), owner));
    const std::vector<int8_t> source = map(activity.Measure(context_.get(), movedTexture.get(), owner));
    const std::vector<int8_t> repeat = map(activity.MeasureRepeat(context_.get()));
    const std::vector<int8_t> measuredAgain = map(activity.Measure(context_.get(), movedTexture.get(), owner));
    ASSERT_FALSE(source.empty());
    EXPECT_EQ(repeat, source);
    EXPECT_NE(measuredAgain, source) << "against itself the picture stands still";
    av_frame_free(&owner);
}

TEST_F(BlockActivityOnWarp, OverlappingFramesKeepTheirOwnMeasurements) {
    const Picture busy = TestPicture(640, 384);
    Picture flat = busy;
    std::fill(flat.codes.begin(), flat.codes.end(), static_cast<uint16_t>(400));
    const ce::ComGuard<ID3D11Texture2D> busyTexture = Upload(busy, DXGI_FORMAT_NV12);
    const ce::ComGuard<ID3D11Texture2D> flatTexture = Upload(flat, DXGI_FORMAT_NV12);
    EncoderBlockActivity activity;
    ASSERT_TRUE(activity.Init(device_.get(), "hevc_nvenc", DXGI_FORMAT_NV12, 640, 384,
                              ce::media::AqWeightsFor("hevc_nvenc", true, 15, false), nullptr));
    // Three frames wait for the encoder at once.
    const int first = activity.Measure(context_.get(), busyTexture.get(), nullptr);
    const int second = activity.Measure(context_.get(), flatTexture.get(), nullptr);
    const int third = activity.Measure(context_.get(), busyTexture.get(), nullptr);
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
    const int reused = activity.Measure(context_.get(), busyTexture.get(), nullptr);
    EXPECT_TRUE(reused == first || reused == second || reused == third);
    activity.Discard(reused);
    activity.Discard(EncoderBlockActivity::kNoMeasurement);
    EXPECT_EQ(activity.TakeQpMap(context_.get(), EncoderBlockActivity::kNoMeasurement), nullptr);
}

TEST_F(BlockActivityOnWarp, RefusesWhatItCannotRead) {
    EncoderBlockActivity activity;
    std::string error;
    EXPECT_FALSE(activity.Init(device_.get(), "av1_nvenc", DXGI_FORMAT_B8G8R8A8_UNORM, 640, 360, {4.0, 0.0}, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(activity.Init(device_.get(), "av1_amf", DXGI_FORMAT_NV12, 640, 360, {4.0, 0.0}, &error));
    EXPECT_FALSE(activity.Active());
    EXPECT_EQ(activity.Measure(context_.get(), nullptr, nullptr), EncoderBlockActivity::kNoMeasurement);
}

}  // namespace

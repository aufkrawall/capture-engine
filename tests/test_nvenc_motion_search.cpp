#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/nvenc_motion_search.h"

// NVENC's motion search (nvenc_motion_search.h) on an NVIDIA GPU. The layout of the results and the unit of the costs
// are the driver's: what CE makes of them rests on these.

namespace {

using ce::media::NvencMotionSearch;

class NvencMotionSearchTest : public testing::Test {
protected:
    static constexpr int kWidth = 320;
    static constexpr int kHeight = 182;  // no multiple of 16, like a quarter of 1280x728
    static constexpr int kColumns = NvencMotionSearch::Blocks(kWidth);
    static constexpr int kRows = NvencMotionSearch::Blocks(kHeight);

    void SetUp() override {
        std::string error;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     device_.addressof(), nullptr, nullptr)))
            GTEST_SKIP() << "no hardware device";
        if (!search_.Open(device_.get(), kWidth, kHeight, 2, &error))
            GTEST_SKIP() << error;
    }
    // Noise in 4x4 blocks from `seed`, moved right by `shift`, its right half replaced by that of `rightSeed`.
    ce::ComGuard<ID3D11Texture2D> Picture(uint32_t seed, int shift = 0, uint32_t rightSeed = 0) {
        std::vector<uint8_t> bytes(static_cast<size_t>(kWidth) * kHeight * 3 / 2, 128);
        const auto value = [](uint32_t from, int x, int y) {
            std::seed_seq place{from, static_cast<uint32_t>(y / 4), static_cast<uint32_t>((x + 400) / 4)};
            uint32_t bits = 0;
            place.generate(&bits, &bits + 1);
            return static_cast<uint8_t>(64 + bits % 128);
        };
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x)
                bytes[static_cast<size_t>(y) * kWidth + x] =
                    value(rightSeed != 0 && x >= kWidth / 2 ? rightSeed : seed, x - shift, y);
        }
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        const D3D11_SUBRESOURCE_DATA data = {bytes.data(), kWidth, 0};
        ce::ComGuard<ID3D11Texture2D> texture;
        EXPECT_TRUE(SUCCEEDED(device_->CreateTexture2D(&desc, &data, texture.addressof())));
        return texture;
    }
    static float Mean(const std::vector<float>& costs, int firstColumn, int lastColumn) {
        float sum = 0.0f;
        int blocks = 0;
        for (int row = 1; row < kRows - 2; ++row) {
            for (int column = firstColumn; column < lastColumn; ++column, ++blocks)
                sum += costs[static_cast<size_t>(row) * kColumns + static_cast<size_t>(column)];
        }
        return sum / static_cast<float>(std::max(blocks, 1));
    }

    ce::ComGuard<ID3D11Device> device_;
    NvencMotionSearch search_;
};

TEST_F(NvencMotionSearchTest, WhatIsStillThereCostsNothingEvenWhereItMoved) {
    const auto before = Picture(1);
    const auto moved = Picture(1, 12);
    const auto halfNew = Picture(1, 0, 2);
    std::vector<float> costs;
    ASSERT_TRUE(search_.Start(moved.get(), before.get())) << search_.LastError();
    ASSERT_TRUE(search_.Finish(&costs)) << search_.LastError();
    ASSERT_EQ(costs.size(), static_cast<size_t>(kColumns) * kRows);
    EXPECT_LT(Mean(costs, 2, kColumns - 2), 2.0f) << "the search follows motion";

    ASSERT_TRUE(search_.Start(halfNew.get(), before.get()));
    ASSERT_TRUE(search_.Finish(&costs));
    EXPECT_LT(Mean(costs, 1, kColumns / 2 - 1), 1.0f);
    EXPECT_GT(Mean(costs, kColumns / 2 + 1, kColumns - 1), 10.0f) << "row by row, from the left";
}

TEST_F(NvencMotionSearchTest, RefusesASizeOrDeviceThatCannotBe) {
    std::string error;
    NvencMotionSearch search;
    EXPECT_FALSE(search.Open(device_.get(), 0, kHeight, 2, &error));
    EXPECT_FALSE(search.Open(device_.get(), kWidth, -1, 2, &error));
    EXPECT_FALSE(search.Open(nullptr, kWidth, kHeight, 2, &error));
    EXPECT_NE(error.find("device or size"), std::string::npos) << error;
    EXPECT_NE(search.LastError(), 0);
    EXPECT_FALSE(search.Active());
}

TEST_F(NvencMotionSearchTest, SeveralRunAtOnceAndFinishInOrder) {
    const auto first = Picture(1);
    const auto same = Picture(1);
    const auto other = Picture(3);
    // `same` is the picture of one search and the reference of the next.
    ASSERT_TRUE(search_.Start(same.get(), first.get()));
    ASSERT_TRUE(search_.Start(other.get(), same.get()));
    EXPECT_FALSE(search_.Start(first.get(), other.get())) << "two at once were agreed";
    EXPECT_NE(search_.LastError(), 0);
    std::vector<float> costs;
    ASSERT_TRUE(search_.Finish(&costs));
    EXPECT_LT(Mean(costs, 1, kColumns - 1), 1.0f);
    ASSERT_TRUE(search_.Finish(&costs));
    EXPECT_GT(Mean(costs, 1, kColumns - 1), 10.0f);
    EXPECT_FALSE(search_.Finish(&costs)) << "none is left";
    // Close() with one still running.
    ASSERT_TRUE(search_.Start(first.get(), other.get()));
    search_.Close();
    EXPECT_FALSE(search_.Active());
    EXPECT_FALSE(search_.Start(first.get(), other.get()));
}

}  // namespace

// The source frames that share a timestamp with the frame before: whether CE can tell a new picture from a repeated
// one, and whether it places them correctly next to the holes of the source. The pictures are real textures on WARP.

#include <gtest/gtest.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

#include "captureengine/media/same_stamp_frames.h"

namespace {

using ce::wgc::SameStampFrames;
using Microsoft::WRL::ComPtr;

constexpr int64_t kQpcFrequency = 10'000'000;
constexpr int64_t kRefresh = kQpcFrequency / 144;
constexpr int64_t kStart = 1'000'000'000;
constexpr UINT kWidth = 64;
constexpr UINT kHeight = 160;

class SameStampFramesTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &device, nullptr, &context)));
    }

    // A one-coloured picture; changedRow differs from the rest.
    ComPtr<ID3D11Texture2D> Picture(uint32_t color, int changedRow = -1, UINT height = kHeight,
                                    DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM) {
        std::vector<uint32_t> pixels(static_cast<size_t>(kWidth) * height, color);
        if (changedRow >= 0) {
            pixels[static_cast<size_t>(changedRow) * kWidth + kWidth - 1] ^= 1u;
        }
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = kWidth;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data = {pixels.data(), kWidth * 4, 0};
        ComPtr<ID3D11Texture2D> texture;
        EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)));
        return texture;
    }

    void Show(int64_t stamp, const ComPtr<ID3D11Texture2D>& picture) {
        frames.Observe(stamp, kQpcFrequency, device.Get(), context.Get(), picture.Get());
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    SameStampFrames frames{/*waitForReads=*/true};
};

TEST_F(SameStampFramesTest, TellsANewPictureFromARepeatedOne) {
    const auto red = Picture(0xFFFF0000);
    const auto redAgain = Picture(0xFFFF0000);
    const auto blue = Picture(0xFF0000FF);
    Show(kStart, red);
    Show(kStart, redAgain);
    Show(kStart + kRefresh, red);
    Show(kStart + kRefresh, blue);
    Show(kStart + 2 * kRefresh, red);
    Show(kStart + 3 * kRefresh, red);

    const auto& counts = frames.Counts();
    EXPECT_EQ(counts.frames, 4u);
    EXPECT_EQ(counts.pairs, 2u);
    EXPECT_EQ(counts.compared, 2u);
    EXPECT_EQ(counts.newPicture, 1u);
    EXPECT_EQ(counts.shownNext, 0u);  // blue was never shown again: dropping it lost a picture
    EXPECT_NE(frames.Describe().find("newPicture=1 samePicture=1"), std::string::npos) << frames.Describe();
}

TEST_F(SameStampFramesTest, ANewPictureShownAgainByTheNextFrameIsNotLost) {
    Show(kStart, Picture(1));
    Show(kStart, Picture(2));
    Show(kStart + kRefresh, Picture(2));
    Show(kStart + 2 * kRefresh, Picture(3));
    EXPECT_EQ(frames.Counts().newPicture, 1u);
    EXPECT_EQ(frames.Counts().shownNext, 1u);
}

TEST_F(SameStampFramesTest, OneChangedPixelInAComparedRowIsANewPicture) {
    // The middle row of each of the 16 strips is compared.
    const int row = static_cast<int>(3 * kHeight / (2 * SameStampFrames::kRows));
    Show(kStart, Picture(7));
    Show(kStart, Picture(7, row));
    Show(kStart + kRefresh, Picture(7));
    EXPECT_EQ(frames.Counts().compared, 1u);
    EXPECT_EQ(frames.Counts().newPicture, 1u);
}

TEST_F(SameStampFramesTest, SaysOnWhichSideOfAPairTheSourceHasAHole) {
    int64_t stamp = kStart;
    for (int i = 0; i < 20; ++i, stamp += kRefresh) {
        frames.Observe(stamp, kQpcFrequency, nullptr, nullptr, nullptr);
    }
    const auto show = [&](int64_t at) { frames.Observe(at, kQpcFrequency, nullptr, nullptr, nullptr); };
    show(stamp);
    show(stamp);
    show(stamp += 2 * kRefresh);  // hole after the pair
    show(stamp += kRefresh);
    show(stamp += 2 * kRefresh);  // hole before the pair
    show(stamp);
    show(stamp += kRefresh);
    show(stamp += 2 * kRefresh);  // hole without a pair

    const auto& counts = frames.Counts();
    EXPECT_EQ(counts.pairs, 2u);
    EXPECT_EQ(counts.holesAfter, 1u);
    EXPECT_EQ(counts.holesBefore, 1u);
    EXPECT_EQ(counts.holes, 3u);
    EXPECT_EQ(counts.compared, 0u);
}

TEST_F(SameStampFramesTest, LooksAtOneSecondOutOfEightAndCountsTheRest) {
    const auto first = Picture(1);
    const auto second = Picture(2);
    Show(kStart, first);
    for (int second10th = 1; second10th < 200; ++second10th) {
        const int64_t stamp = kStart + second10th * kQpcFrequency / 10;
        Show(stamp, first);
        Show(stamp, second);
    }
    // Seconds 0, 8 and 16 of the 20: 9 pairs in the first (its first frame has no partner) and 10 in each other one.
    EXPECT_EQ(frames.Counts().pairs, 199u);
    EXPECT_EQ(frames.Counts().compared, 29u);
    EXPECT_EQ(frames.Counts().newPicture, 29u);
}

TEST_F(SameStampFramesTest, FollowsANewSourceSizeWithoutComparingAcrossIt) {
    Show(kStart, Picture(1));
    Show(kStart, Picture(2, -1, kHeight * 2));
    Show(kStart + kRefresh, Picture(1, -1, kHeight * 2));
    Show(kStart + kRefresh, Picture(1, -1, kHeight * 2));
    Show(kStart + 2 * kRefresh, Picture(1, -1, kHeight * 2));
    EXPECT_EQ(frames.Counts().pairs, 2u);
    EXPECT_EQ(frames.Counts().compared, 1u);
    EXPECT_EQ(frames.Counts().newPicture, 0u);
}

TEST_F(SameStampFramesTest, AnUnknownFormatIsCountedButNotCompared) {
    const auto picture = Picture(1, -1, kHeight, DXGI_FORMAT_R32_FLOAT);
    Show(kStart, picture);
    Show(kStart, picture);
    Show(kStart + kRefresh, picture);
    EXPECT_EQ(frames.Counts().pairs, 1u);
    EXPECT_EQ(frames.Counts().compared, 0u);
}

TEST_F(SameStampFramesTest, ResetForgetsEverything) {
    const auto picture = Picture(1);
    Show(kStart, picture);
    Show(kStart, picture);
    Show(kStart + kRefresh, picture);
    ASSERT_EQ(frames.Counts().compared, 1u);
    frames.Reset();
    EXPECT_TRUE(frames.Describe().empty());
    // Frames without a stamp, or older than the last one, say nothing.
    Show(0, picture);
    Show(kStart, picture);
    Show(kStart - kRefresh, picture);
    EXPECT_EQ(frames.Counts().frames, 1u);
    EXPECT_EQ(frames.Counts().pairs, 0u);
}

TEST_F(SameStampFramesTest, AnUncomparedPairDoesNotInheritAnEarlierPairsResult) {
    // First pair is new and not shown again; second pair's first frame has no readback (size changed? no, skipped via
    // null texture), so the pair cannot be compared. The frame after it must not reuse the earlier pair's flag.
    Show(kStart, Picture(1));
    Show(kStart, Picture(2));
    Show(kStart + kRefresh, Picture(3));
    ASSERT_EQ(frames.Counts().newPicture, 1u);
    ASSERT_EQ(frames.Counts().shownNext, 0u);

    Show(kStart + 2 * kRefresh, Picture(1));
    Show(kStart + 2 * kRefresh, Picture(2));
    Show(kStart + 3 * kRefresh, Picture(2));
    Show(kStart + 4 * kRefresh, Picture(4));
    ASSERT_EQ(frames.Counts().newPicture, 2u);
    ASSERT_EQ(frames.Counts().shownNext, 1u);

    frames.Observe(kStart + 5 * kRefresh, kQpcFrequency, device.Get(), context.Get(), nullptr);
    Show(kStart + 5 * kRefresh, Picture(5));
    Show(kStart + 6 * kRefresh, Picture(5));
    Show(kStart + 7 * kRefresh, Picture(6));
    EXPECT_EQ(frames.Counts().compared, 2u);
    EXPECT_EQ(frames.Counts().shownNext, 1u);
    EXPECT_NE(frames.Describe().find("pairs=3 of 11"), std::string::npos) << frames.Describe();
}

}  // namespace

#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <mmsystem.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/encoder_first_pass.h"

extern "C" {
#include <libavutil/frame.h>
}

// CE's own first pass (encoder_first_pass.h): the rate model alone, and the whole path on an NVENC GPU.

namespace {

using ce::media::FirstPassRateModel;

FirstPassRateModel SettledModel(double bits, int frames = 200) {
    FirstPassRateModel model(6.0, 120);
    for (int index = 0; index < frames; ++index)
        model.OffsetFor(bits);
    return model;
}

TEST(FirstPassRateModelTest, AFrameIsJudgedAgainstTheRecentOnes) {
    FirstPassRateModel model = SettledModel(100'000);
    EXPECT_EQ(model.OffsetFor(100'000), 0);
    EXPECT_EQ(model.OffsetFor(200'000), 6) << "twice as hard";
    EXPECT_EQ(model.LastOffset(), 6) << "a repeat of that frame";
    EXPECT_EQ(model.OffsetFor(50'000), -6);
    EXPECT_EQ(model.OffsetFor(1e9), 18) << "at most three doublings";
    EXPECT_EQ(model.OffsetFor(0), -18);
}

TEST(FirstPassRateModelTest, StartsAtZeroAndIgnoresTheFirstFrameWhichHasNoReference) {
    FirstPassRateModel model(6.0, 120);
    EXPECT_EQ(model.OffsetFor(5'000'000), 0);
    EXPECT_EQ(model.OffsetFor(100'000), 0);
    EXPECT_EQ(model.OffsetFor(100'000), 0) << "the first frame's size would have made this one look easy";
}

TEST(FirstPassRateModelTest, ASceneCutLeavesTheMeanAloneAndANewLevelBecomesNormal) {
    FirstPassRateModel cut = SettledModel(100'000);
    EXPECT_EQ(cut.OffsetFor(800'000), 18);
    EXPECT_EQ(cut.OffsetFor(100'000), 0);
    // From a still picture to motion: hard frames must not stay exceptions for good.
    FirstPassRateModel level = SettledModel(1'000);
    EXPECT_EQ(level.OffsetFor(400'000), 18);
    int offset = 0;
    for (int index = 0; index < 5 * 60; ++index)
        offset = level.OffsetFor(400'000);
    EXPECT_NEAR(offset, 0, 1);
}

TEST(FirstPassRateModelTest, TheMeanCoversTheSameTimeAtEveryFrameRate) {
    const auto offsetAfterHalfASecond = [](int fps) {
        FirstPassRateModel model(6.0, fps);
        for (int index = 0; index < 10 * fps; ++index)
            model.OffsetFor(100'000);
        int offset = 0;
        for (int index = 0; index < fps / 2; ++index)
            offset = model.OffsetFor(200'000);
        return offset;
    };
    EXPECT_NEAR(offsetAfterHalfASecond(60), offsetAfterHalfASecond(240), 1);
    EXPECT_LT(offsetAfterHalfASecond(120), 6);
}

TEST(FirstPassRateModelTest, OnlyNvencEncodersHaveAStrength) {
    EXPECT_GT(ce::media::FirstPassQpPerOctave("av1_nvenc"), ce::media::FirstPassQpPerOctave("hevc_nvenc"));
    EXPECT_GT(ce::media::FirstPassQpPerOctave("h264_nvenc"), 0.0);
    EXPECT_EQ(ce::media::FirstPassQpPerOctave("av1_amf"), 0.0);
    EXPECT_EQ(ce::media::FirstPassQpPerOctave(nullptr), 0.0);
}

class FirstPassOnNvenc : public testing::Test {
protected:
    static constexpr int kWidth = 1280;
    static constexpr int kHeight = 728;  // its quarter is not a multiple of 16

    void SetUp() override {
        std::string error;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                     device_.addressof(), nullptr, context_.addressof())) ||
            !bridge_.Create(device_.get(), &error))
            GTEST_SKIP() << "no hardware device " << error;
        if (!pass_.Init(device_.get(), "av1_nvenc", DXGI_FORMAT_NV12, kWidth, kHeight, 120, &error))
            GTEST_SKIP() << error;
    }
    // Noise of `strength` in blocks of 8x8, so that it survives the shrinking.
    ce::ComGuard<ID3D11Texture2D> Picture(int strength, uint32_t seed) {
        std::mt19937 random(seed);
        std::vector<uint8_t> bytes(static_cast<size_t>(kWidth) * kHeight * 3 / 2, 128);
        for (int y = 0; y < kHeight; y += 8) {
            for (int x = 0; x < kWidth; x += 8) {
                const auto value = static_cast<uint8_t>(128 - strength / 2 + static_cast<int>(random() % (strength + 1)));
                for (int row = y; row < y + 8; ++row)
                    std::fill_n(bytes.begin() + static_cast<ptrdiff_t>(row) * kWidth + x, 8, value);
            }
        }
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        const D3D11_SUBRESOURCE_DATA data = {bytes.data(), kWidth, 0};
        ce::ComGuard<ID3D11Texture2D> texture;
        EXPECT_TRUE(SUCCEEDED(device_->CreateTexture2D(&desc, &data, texture.addressof())));
        return texture;
    }
    int OffsetOf(const ce::ComGuard<ID3D11Texture2D>& picture) {
        AVFrame* small = pass_.Draw(context_.get(), picture.get());
        EXPECT_NE(small, nullptr);
        const uint64_t fence = bridge_.SignalWorkDone(context_.get());
        EXPECT_EQ(bridge_.Wait(fence, 5000), ce::media::EncoderDeviceBridge::WaitResult::Complete);
        EXPECT_TRUE(pass_.Submit(small));
        av_frame_free(&small);
        return pass_.TakeOffset();
    }

    ce::ComGuard<ID3D11Device> device_;
    ce::ComGuard<ID3D11DeviceContext> context_;
    ce::media::EncoderDeviceBridge bridge_;  // only for its fence
    ce::media::EncoderFirstPass pass_;
};

TEST_F(FirstPassOnNvenc, HardFramesGetACoarserQpAndEasyOnesAFinerOne) {
    EXPECT_EQ(pass_.Width(), 320);
    EXPECT_EQ(pass_.Height(), 182);
    // Every picture is new, so its size in the pass follows the noise in it.
    for (uint32_t index = 0; index < 40; ++index)
        OffsetOf(Picture(40, index));
    EXPECT_NEAR(OffsetOf(Picture(40, 100)), 0, 1);
    EXPECT_GE(OffsetOf(Picture(255, 101)), 3);
    OffsetOf(Picture(40, 102));
    const auto still = Picture(40, 103);
    OffsetOf(still);
    EXPECT_LE(OffsetOf(still), -12) << "the same picture again costs next to nothing";
    EXPECT_EQ(pass_.Totals().frames, 45u);
    EXPECT_EQ(pass_.Totals().failed, 0u);
}

TEST_F(FirstPassOnNvenc, ResultsComeInTheOrderOfSubmission) {
    const auto still = Picture(40, 1);
    for (int index = 0; index < 20; ++index)
        OffsetOf(still);
    const auto hard = Picture(255, 2);
    AVFrame* first = pass_.Draw(context_.get(), still.get());
    AVFrame* second = pass_.Draw(context_.get(), hard.get());
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const uint64_t fence = bridge_.SignalWorkDone(context_.get());
    ASSERT_EQ(bridge_.Wait(fence, 5000), ce::media::EncoderDeviceBridge::WaitResult::Complete);
    ASSERT_TRUE(pass_.Submit(first));
    ASSERT_TRUE(pass_.Submit(second));
    av_frame_free(&first);
    av_frame_free(&second);
    EXPECT_LE(pass_.TakeOffset(), 1);
    EXPECT_EQ(pass_.TakeOffset(), 18);
}

}  // namespace

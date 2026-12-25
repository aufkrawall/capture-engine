#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/encoder_first_pass.h"
#include "tests/hang_limit.h"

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

TEST(FirstPassRateModelTest, StartsAtZeroWithTheFirstFrameAsTheMean) {
    FirstPassRateModel model(6.0, 120);
    EXPECT_EQ(model.OffsetFor(100'000), 0);
    EXPECT_EQ(model.OffsetFor(100'000), 0);
    EXPECT_EQ(model.OffsetFor(200'000), 6);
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

// A driver that offers the motion search. Needs no NVIDIA GPU.
class DriverStandIn final : public ce::media::MotionSearch {
public:
    enum class Broken { Nothing, Start, Finish };
    explicit DriverStandIn(Broken broken) : broken_(broken) {}

    bool Open(ID3D11Device*, int, int, size_t, std::string*) override {
        return open_ = true;
    }
    void Close() override {
        open_ = false;
    }
    bool Active() const override {
        return open_;
    }
    bool Start(ID3D11Texture2D*, ID3D11Texture2D*) override {
        return broken_ != Broken::Start;
    }
    bool Finish(std::vector<float>*) override {
        return broken_ != Broken::Finish;
    }
    int LastError() const override {
        return broken_ == Broken::Nothing ? 0 : 8;
    }

private:
    Broken broken_;
    bool open_ = false;
};

// Such a pass did nothing for the whole recording, and NVENC's own did not take its place.
TEST(FirstPassWarmUpTest, AMotionSearchThatOpensButDoesNotWorkIsRefused) {
    ce::ComGuard<ID3D11Device> device;
    ce::media::EncoderDeviceBridge bridge;
    std::string error;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 device.addressof(), nullptr, nullptr)) ||
        !bridge.Create(device.get(), &error))
        GTEST_SKIP() << "no hardware device " << error;
    using Broken = DriverStandIn::Broken;
    for (const Broken broken : {Broken::Nothing, Broken::Start, Broken::Finish}) {
        SCOPED_TRACE(static_cast<int>(broken));
        error.clear();
        ce::media::EncoderFirstPass pass(std::make_unique<DriverStandIn>(broken));
        const bool works = pass.Init(device.get(), "av1_nvenc", DXGI_FORMAT_NV12, 1280, 720, {120, true, 0}, &error);
        EXPECT_EQ(works, broken == Broken::Nothing) << error;
        EXPECT_EQ(pass.Active(), works);
        if (!works)
            EXPECT_NE(error.find("0x00000008"), std::string::npos) << error;
    }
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
        if (!pass_.Init(device_.get(), "av1_nvenc", DXGI_FORMAT_NV12, kWidth, kHeight, settings_, &error))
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
        EXPECT_EQ(bridge_.Wait(fence, ce::test_support::kHangLimitMs),
                  ce::media::EncoderDeviceBridge::WaitResult::Complete);
        pass_.Submit(small);
        av_frame_free(&small);
        return pass_.Take().frameOffset;
    }

    ce::media::EncoderFirstPass::Settings settings_{120, true, 0};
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
    EXPECT_EQ(pass_.Totals().frames, 44u) << "the first one has nothing to be compared with";
    EXPECT_EQ(pass_.Totals().failed, 0u);
}

class LookaheadOnNvenc : public FirstPassOnNvenc {
protected:
    LookaheadOnNvenc() {
        settings_.framesAhead = 2;
        settings_.frameOffsets = false;
    }
    void Submit(const ce::ComGuard<ID3D11Texture2D>& picture) {
        AVFrame* small = pass_.Draw(context_.get(), picture.get());
        ASSERT_NE(small, nullptr);
        ASSERT_EQ(bridge_.Wait(bridge_.SignalWorkDone(context_.get()), 5000),
                  ce::media::EncoderDeviceBridge::WaitResult::Complete);
        pass_.Submit(small);
        av_frame_free(&small);
    }
    static double Mean(const std::vector<float>& values) {
        return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(std::max<size_t>(values.size(), 1));
    }
};

TEST_F(LookaheadOnNvenc, SaysWhatTheNextFramesCouldNotPredict) {
    const auto first = Picture(120, 1);
    const auto other = Picture(120, 2);
    Submit(first);
    Submit(first);
    Submit(other);
    pass_.Submit(nullptr);  // a repeat of it
    const ce::media::EncoderFirstPass::Forecast start = pass_.Take();
    EXPECT_EQ(start.frameOffset, 0) << "only with multipass=qres";
    EXPECT_EQ(start.following.columns, (kWidth + 63) / 64);
    EXPECT_EQ(start.following.rows, (kHeight + 63) / 64);
    ASSERT_EQ(start.following.frames.size(), 2u);
    ASSERT_NE(start.following.frames[0], nullptr);
    ASSERT_NE(start.following.frames[1], nullptr);
    EXPECT_EQ(start.following.frames[0]->size(), static_cast<size_t>(start.following.columns * start.following.rows));
    EXPECT_LT(Mean(*start.following.frames[0]) * 3.0, Mean(*start.following.frames[1]))
        << "the same picture is predicted, another one is not";
    const ce::media::EncoderFirstPass::Forecast second = pass_.Take();
    ASSERT_EQ(second.following.frames.size(), 2u);
    EXPECT_EQ(second.following.frames[0], start.following.frames[1]);
    EXPECT_EQ(second.following.frames[1], nullptr) << "the repeat";
    EXPECT_EQ(pass_.Take().following.frames.size(), 1u);
    EXPECT_TRUE(pass_.Take().following.frames.empty());
    EXPECT_TRUE(pass_.Take().following.frames.empty()) << "nothing submitted";
    EXPECT_EQ(pass_.Totals().frames, 2u);
}

// Opening one while NVENC works held up the capture thread for up to 98 ms.
TEST_F(FirstPassOnNvenc, TheTexturesAreOpenBeforeTheFirstFrame) {
    const auto picture = Picture(40, 1);
    std::vector<AVFrame*> held;
    held.reserve(settings_.framesAtOnce);
    for (size_t index = 0; index < settings_.framesAtOnce; ++index)
        held.push_back(pass_.Draw(context_.get(), picture.get()));
    EXPECT_EQ(pass_.Totals().openedLate, 0u);
    for (int more = 0; more < 2; ++more)  // the first takes the texture kept for the reference
        held.push_back(pass_.Draw(context_.get(), picture.get()));
    EXPECT_EQ(pass_.Totals().openedLate, 1u) << "more at once than announced still works";
    for (AVFrame*& frame : held) {
        EXPECT_NE(frame, nullptr);
        av_frame_free(&frame);
    }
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
    ASSERT_EQ(bridge_.Wait(fence, ce::test_support::kHangLimitMs),
              ce::media::EncoderDeviceBridge::WaitResult::Complete);
    pass_.Submit(first);
    pass_.Submit(second);
    av_frame_free(&first);
    av_frame_free(&second);
    EXPECT_LE(pass_.Take().frameOffset, 1);
    EXPECT_EQ(pass_.Take().frameOffset, 18);
}

}  // namespace

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "mediaengine/video/av1_show_existing_session.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
}

// The rates of an AV1 session with free repeats are decided on the capture
// thread and applied on the encoder thread, with frames queued in between
// (av1_show_existing_session.h). Runs on an unopened av1_nvenc context, so it
// needs no GPU: the test plays the encoder that counts refused rates.

namespace {

using ce::media::Av1ShowExistingSession;
using ce::media::Av1SubmitRates;

constexpr int64_t kBitRate = 10'000'000;
constexpr int64_t kMaxRate = 20'000'000;

class Av1ShowExistingRatesTest : public testing::Test {
protected:
    void SetUp() override {
        const AVCodec* codec = avcodec_find_encoder_by_name("av1_nvenc");
        if (!codec)
            GTEST_SKIP() << "av1_nvenc not built";
        context_ = avcodec_alloc_context3(codec);
        ASSERT_NE(context_, nullptr);
        context_->gop_size = 240;
        context_->bit_rate = kBitRate;
        context_->rc_max_rate = kMaxRate;
        ce::media::Av1ShowExistingInputs inputs;
        inputs.encoder = "av1_nvenc";
        inputs.fps = 120;
        inputs.keyframeIntervalSeconds = 2;
        AVDictionary* options = nullptr;
        session_.Configure(inputs, codec, &options);
        av_dict_free(&options);
        // Read-only options: what an opened encoder reports.
        SetReported("dyn_bitrate_supported", 1);
        session_.Start(context_, 4);
        frame_ = av_frame_alloc();
    }
    void TearDown() override {
        session_.Stop();
        av_frame_free(&frame_);
        avcodec_free_context(&context_);
    }
    void SetReported(const char* name, int value) {
        const AVOption* option = av_opt_find(context_->priv_data, name, nullptr, 0, 0);
        ASSERT_NE(option, nullptr) << name;
        *reinterpret_cast<int*>(static_cast<uint8_t*>(context_->priv_data) + option->offset) = value;
    }
    Av1SubmitRates Prepare() {
        frame_->pts = nextPts_++;
        return session_.PrepareSubmit(frame_);
    }
    void Send(const Av1SubmitRates& rates, bool refuse = false) {
        session_.BeforeSend(context_, rates);
        if (refuse)
            SetReported("bitrate_reconfig_failures", ++failures_);
        session_.AfterSend(context_);
    }

    Av1ShowExistingSession session_;
    AVCodecContext* context_ = nullptr;
    AVFrame* frame_ = nullptr;
    int64_t nextPts_ = 0;
    int failures_ = 0;
};

TEST_F(Av1ShowExistingRatesTest, EveryFrameCarriesItsRatesAndOnlyTheSendAppliesThem) {
    const Av1SubmitRates base = Prepare();
    EXPECT_EQ(base, (Av1SubmitRates{kBitRate, kMaxRate}));
    // A queued frame may carry other rates; the context changes with its send, not before.
    const Av1SubmitRates raised{kBitRate * 2, kMaxRate * 2};
    EXPECT_EQ(context_->bit_rate, kBitRate);
    Send(raised);
    EXPECT_EQ(context_->bit_rate, raised.bitRate);
    EXPECT_EQ(context_->rc_max_rate, raised.maxRate);
    // The next frame brings its own again, also after a frame that was lost on the way.
    Send(base);
    EXPECT_EQ(context_->bit_rate, kBitRate);
    EXPECT_EQ(context_->rc_max_rate, kMaxRate);
    Send({});
    EXPECT_EQ(context_->bit_rate, kBitRate) << "no rates leave the encoder as it is";
}

TEST_F(Av1ShowExistingRatesTest, RefusedRatesAreTriedOnceHoweverManyQueuedFramesCarryThem) {
    Send(Prepare());
    const Av1SubmitRates refused{kBitRate * 3, kMaxRate * 3};
    Send(refused, true);
    EXPECT_EQ(context_->bit_rate, kBitRate) << "FFmpeg would retry the refused rates with every frame";
    EXPECT_EQ(context_->rc_max_rate, kMaxRate);
    for (int queued = 0; queued < 5; ++queued) {
        session_.BeforeSend(context_, refused);
        EXPECT_EQ(context_->bit_rate, kBitRate);
        session_.AfterSend(context_);
    }
    // Other rates still go through.
    const Av1SubmitRates lower{kBitRate * 2, kMaxRate * 2};
    Send(lower);
    EXPECT_EQ(context_->bit_rate, lower.bitRate);
}

}  // namespace

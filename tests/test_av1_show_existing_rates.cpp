#include <gtest/gtest.h>

#include <cstdint>
#include <string>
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
// needs no GPU: the test plays the encoder that counts applied and refused
// rate reconfigurations.

namespace {

using ce::media::Av1ShowExistingSession;
using ce::media::Av1SubmitRates;

constexpr int64_t kBitRate = 10'000'000;
constexpr int64_t kMaxRate = 20'000'000;

// Read-only options: what an opened encoder reports.
void SetReportedOption(AVCodecContext* context, const char* name, int value) {
    const AVOption* option = av_opt_find(context->priv_data, name, nullptr, 0, 0);
    ASSERT_NE(option, nullptr) << name;
    *reinterpret_cast<int*>(static_cast<uint8_t*>(context->priv_data) + option->offset) = value;
}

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
        SetReportedOption(context_, name, value);
    }
    Av1SubmitRates Prepare() {
        frame_->pts = nextPts_++;
        return session_.PrepareSubmit(frame_);
    }
    // Plays the encoder around the send: FFmpeg reconfigures inside it when the context's rates differ from what
    // NVENC holds, and the outcome shows in the counters (tools/patches/ffmpeg/0005). `pending` leaves both
    // counters untouched: the submission stays inside the encoder although the send returned success (a full
    // surface pool makes avcodec_send_frame swallow EAGAIN before the reconfiguration runs, encode.c).
    void Send(const Av1SubmitRates& rates, bool refuse = false, bool sent = true, bool pending = false) {
        session_.BeforeSend(context_, rates);
        if (sent && !pending &&
            (context_->bit_rate != applied_.bitRate || context_->rc_max_rate != applied_.maxRate)) {
            if (refuse) {
                SetReported("bitrate_reconfig_failures", ++failures_);
            } else {
                SetReported("bitrate_reconfigs", ++reconfigs_);
                applied_ = {context_->bit_rate, context_->rc_max_rate};
            }
        }
        session_.AfterSend(context_, sent);
    }
    // Plays a drain of encoder packets or the finalization flush: a receive pushes a submission that was still
    // pending inside the encoder (encode.c), so its reconfiguration completes here rather than in a send. Like
    // DrainEncoderPackets and the finalize flush, the session observes the counters afterwards.
    void Drain(bool refuse = false) {
        if (context_->bit_rate != applied_.bitRate || context_->rc_max_rate != applied_.maxRate) {
            if (refuse) {
                SetReported("bitrate_reconfig_failures", ++failures_);
            } else {
                SetReported("bitrate_reconfigs", ++reconfigs_);
                applied_ = {context_->bit_rate, context_->rc_max_rate};
            }
        }
        session_.ObserveOutstandingChange(context_);
    }
    // Advances the success counter without any observation: the reconfiguration completed between two observation
    // points (a drain between submissions), and the next observation must attribute the advance to the change the
    // context held when it ran.
    void AdvanceUnobserved() {
        SetReported("bitrate_reconfigs", ++reconfigs_);
        applied_ = {context_->bit_rate, context_->rc_max_rate};
    }

    Av1ShowExistingSession session_;
    AVCodecContext* context_ = nullptr;
    AVFrame* frame_ = nullptr;
    int64_t nextPts_ = 0;
    int failures_ = 0;
    int reconfigs_ = 0;
    Av1SubmitRates applied_{kBitRate, kMaxRate};  // the rates the played encoder holds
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
        session_.AfterSend(context_, true);
    }
    // Other rates still go through.
    const Av1SubmitRates lower{kBitRate * 2, kMaxRate * 2};
    Send(lower);
    EXPECT_EQ(context_->bit_rate, lower.bitRate);
}

// Without dynamic bitrate support FFmpeg skips rate reconfigurations, so a reduced share must not be followed (and
// published as working): the CFR budget would wait for reductions that never reach the encoder.
TEST(Av1ShowExistingRatesCapabilityTest, NoDynamicBitrateMeansTheByteShareIsNotFollowed) {
    const AVCodec* codec = avcodec_find_encoder_by_name("av1_nvenc");
    if (!codec)
        GTEST_SKIP() << "av1_nvenc not built";
    AVCodecContext* context = avcodec_alloc_context3(codec);
    ASSERT_NE(context, nullptr);
    context->gop_size = 240;
    context->bit_rate = kBitRate;
    context->rc_max_rate = kMaxRate;
    ce::media::Av1ShowExistingInputs inputs;
    inputs.encoder = "av1_nvenc";
    inputs.fps = 120;
    inputs.keyframeIntervalSeconds = 2;
    AVDictionary* options = nullptr;
    Av1ShowExistingSession session;
    session.Configure(inputs, codec, &options);
    av_dict_free(&options);
    SetReportedOption(context, "dyn_bitrate_supported", 0);
    session.Start(context, 4);
    EXPECT_FALSE(session.FollowsByteShare());
    session.SetByteShare(0.5);
    AVFrame* frame = av_frame_alloc();
    ASSERT_NE(frame, nullptr);
    frame->pts = 0;
    // The first frame is a keyframe, but no reduction is asked for without the capability.
    EXPECT_EQ(session.PrepareSubmit(frame), Av1SubmitRates{});
    EXPECT_FALSE(session.ByteShareReduced());
    av_frame_free(&frame);
    session.Stop();
    avcodec_free_context(&context);
}

// Constant QP skips bitrate reconfiguration entirely (reconfig_encoder in nvenc.c), and the rc option holds the
// effective mode once open derived it. A custom rc=constqp override can leave a positive configured bitrate that
// NVENC never applies, so such a session must not follow the byte share or scale its rates.
TEST(Av1ShowExistingRatesCapabilityTest, ConstantQpMeansNothingIsFollowed) {
    const AVCodec* codec = avcodec_find_encoder_by_name("av1_nvenc");
    if (!codec)
        GTEST_SKIP() << "av1_nvenc not built";
    AVCodecContext* context = avcodec_alloc_context3(codec);
    ASSERT_NE(context, nullptr);
    context->gop_size = 240;
    context->bit_rate = kBitRate;
    context->rc_max_rate = kMaxRate;
    ce::media::Av1ShowExistingInputs inputs;
    inputs.encoder = "av1_nvenc";
    inputs.fps = 120;
    inputs.keyframeIntervalSeconds = 2;
    AVDictionary* options = nullptr;
    Av1ShowExistingSession session;
    session.Configure(inputs, codec, &options);
    av_dict_free(&options);
    SetReportedOption(context, "rc", 0);  // NV_ENC_PARAMS_RC_CONSTQP, as open leaves the option
    SetReportedOption(context, "dyn_bitrate_supported", 1);
    session.Start(context, 4);
    EXPECT_FALSE(session.FollowsByteShare());
    session.SetByteShare(0.5);
    AVFrame* frame = av_frame_alloc();
    ASSERT_NE(frame, nullptr);
    frame->pts = 0;
    EXPECT_EQ(session.PrepareSubmit(frame), Av1SubmitRates{}) << "constant QP scales no rates";
    EXPECT_FALSE(session.ByteShareReduced());
    av_frame_free(&frame);
    session.Stop();
    avcodec_free_context(&context);
}

TEST_F(Av1ShowExistingRatesTest, ARefusedRateChangeEndsByteShareFollowing) {
    ASSERT_TRUE(session_.FollowsByteShare());
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();  // the first frame is a keyframe: the reduction is applied
    EXPECT_EQ(reduced, (Av1SubmitRates{kBitRate / 2, kMaxRate / 2}));
    Send(reduced, true);
    EXPECT_FALSE(session_.FollowsByteShare()) << "no further reduction is asked for after a refusal";
    EXPECT_FALSE(session_.ByteShareReduced()) << "a refused reduction never reached the encoder";
}

// A send returns success while its submission is still pending inside the encoder, so neither reconfiguration
// counter moves. That confirms nothing: acceptance is an observed successful reconfiguration, not the absence of
// a failure.
TEST_F(Av1ShowExistingRatesTest, ASendWithoutACounterAdvanceConfirmsNothing) {
    ASSERT_TRUE(session_.FollowsByteShare());
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();  // the first frame is a keyframe: the reduction goes out with its rates
    Send(reduced, false, true, /*pending=*/true);
    EXPECT_FALSE(session_.ByteShareReduced()) << "no observed reconfiguration, nothing reached NVENC";
    EXPECT_TRUE(session_.FollowsByteShare()) << "a pending change is not a refusal";
    EXPECT_EQ(context_->bit_rate, reduced.bitRate) << "the context keeps the outstanding rates";
}

// The pending submission completes around a later send: the success counter advances and confirms the outstanding
// rates, whose reduced share is published only now.
TEST_F(Av1ShowExistingRatesTest, APendingChangeIsConfirmedWhenTheSuccessCounterLaterAdvances) {
    ASSERT_TRUE(session_.FollowsByteShare());
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();
    Send(reduced, false, true, /*pending=*/true);
    EXPECT_FALSE(session_.ByteShareReduced());
    Send(Prepare());  // the played encoder applies the outstanding rates this time
    EXPECT_TRUE(session_.ByteShareReduced()) << "the observed reconfiguration confirmed the outstanding rates";
    EXPECT_TRUE(session_.FollowsByteShare()) << "a confirmation is not a refusal";
}

// A reconfiguration can complete between two submissions: a drain pushes a submission that was still pending inside
// the encoder (encode.c), so its counter advance lands after the send's own observation. BeforeSend must settle that
// advance against the change the context still holds before installing new rates - otherwise the outstanding
// change's outcome is attributed to the rates installed next, and a reduced share is published that never reached
// NVENC.
TEST_F(Av1ShowExistingRatesTest, AnAdvanceBetweenSubmissionsIsAttributedToTheChangeThatCausedIt) {
    ASSERT_TRUE(session_.FollowsByteShare());
    // A: an unreduced change whose send left the submission pending inside the encoder (neither counter moved).
    const Av1SubmitRates changeA{kBitRate * 2, kMaxRate * 2};
    Send(changeA, false, true, /*pending=*/true);
    EXPECT_EQ(context_->bit_rate, changeA.bitRate);
    // A drain applies A after that send already looked: the success counter advances between the submissions.
    AdvanceUnobserved();
    // B: a reduced change installed while A's advance is still unobserved.
    session_.SetByteShare(0.5);
    const Av1SubmitRates changeB = Prepare();  // the first submit is a keyframe: the reduction goes out with its rates
    Send(changeB, false, true, /*pending=*/true);
    EXPECT_FALSE(session_.ByteShareReduced()) << "A carried no reduced share; its confirmation publishes nothing";
    EXPECT_TRUE(session_.FollowsByteShare()) << "a confirmation is not a refusal";
    EXPECT_EQ(context_->bit_rate, changeB.bitRate) << "B is installed and still outstanding";
    // B's own reconfiguration confirms it and only now publishes the reduced share.
    Send(changeB);
    EXPECT_TRUE(session_.ByteShareReduced());
}

// A refusal observed after an advance between submissions must roll back to the rates the advance confirmed, not to
// the rates preceding them.
TEST_F(Av1ShowExistingRatesTest, ARefusalAfterAnAdvanceBetweenSubmissionsRollsBackToTheConfirmedRates) {
    ASSERT_TRUE(session_.FollowsByteShare());
    const Av1SubmitRates changeA{kBitRate * 2, kMaxRate * 2};
    Send(changeA, false, true, /*pending=*/true);
    AdvanceUnobserved();  // a drain applied A after the send already looked
    const Av1SubmitRates changeB{kBitRate / 2, kMaxRate / 2, true};
    Send(changeB, /*refuse=*/true);
    EXPECT_EQ(context_->bit_rate, changeA.bitRate) << "the rollback restores A's accepted rates";
    EXPECT_EQ(context_->rc_max_rate, changeA.maxRate);
    EXPECT_FALSE(session_.FollowsByteShare()) << "the refusal ends bitrate-following";
    EXPECT_FALSE(session_.ByteShareReduced()) << "A carried no reduced share and B was refused";
    // The refused rates are not retried with the next frame.
    session_.BeforeSend(context_, changeB);
    EXPECT_EQ(context_->bit_rate, changeA.bitRate);
    session_.AfterSend(context_, true);
}

// A drain between two submissions observes the advance itself (DrainEncoderPackets does this after every drain),
// while the context still holds the rates that caused it: the confirmation belongs to the outstanding change, and a
// reduced share installed afterwards publishes only when its own reconfiguration is observed.
TEST_F(Av1ShowExistingRatesTest, ADrainBetweenSubmissionsConfirmsTheOutstandingChange) {
    ASSERT_TRUE(session_.FollowsByteShare());
    const Av1SubmitRates changeA{kBitRate * 2, kMaxRate * 2};
    Send(changeA, false, true, /*pending=*/true);
    Drain();  // the trailing drain applies A and observes it
    EXPECT_FALSE(session_.ByteShareReduced()) << "A carried no reduced share";
    session_.SetByteShare(0.5);
    const Av1SubmitRates changeB = Prepare();
    Send(changeB, false, true, /*pending=*/true);
    EXPECT_FALSE(session_.ByteShareReduced()) << "B is still outstanding; A's confirmation published nothing";
    Send(changeB);
    EXPECT_TRUE(session_.ByteShareReduced()) << "B's own confirmation publishes its reduced share";
}

// The finalization flush drains the encoder after the last send. A reduction whose reconfiguration completes there
// must still publish, although no send follows to observe it.
TEST_F(Av1ShowExistingRatesTest, AReductionConfirmedDuringTheLastDrainStillPublishes) {
    ASSERT_TRUE(session_.FollowsByteShare());
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();  // the first submit is a keyframe: the reduction goes out with its rates
    Send(reduced, false, true, /*pending=*/true);
    EXPECT_FALSE(session_.ByteShareReduced());
    Drain();  // the flush pushes the pending submission and observes the counters, like video_encoder_lifecycle.cpp
    EXPECT_TRUE(session_.ByteShareReduced()) << "the reduction reached NVENC during the last drain";
    EXPECT_TRUE(session_.FollowsByteShare());
}

// A drain can refuse the outstanding change as well: the refusal is observed outside any send.
TEST_F(Av1ShowExistingRatesTest, ADrainCanAlsoRefuseTheOutstandingChange) {
    ASSERT_TRUE(session_.FollowsByteShare());
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();
    Send(reduced, false, true, /*pending=*/true);
    Drain(/*refuse=*/true);
    EXPECT_FALSE(session_.FollowsByteShare()) << "the drain observed the refusal";
    EXPECT_FALSE(session_.ByteShareReduced());
    EXPECT_EQ(context_->bit_rate, kBitRate) << "rolled back to the last accepted rates";
    EXPECT_EQ(context_->rc_max_rate, kMaxRate);
}

TEST_F(Av1ShowExistingRatesTest, ByteShareReducedOnlyOnceTheEncoderConfirmsIt) {
    EXPECT_FALSE(session_.ByteShareReduced());
    session_.SetByteShare(0.5);
    EXPECT_FALSE(session_.ByteShareReduced()) << "a requested share applies nothing before the next keyframe";
    const Av1SubmitRates reduced = Prepare();  // the first frame is a keyframe: the reduction goes out with its rates
    EXPECT_FALSE(session_.ByteShareReduced()) << "handing the rates over applies nothing by itself";
    Send(reduced);
    EXPECT_TRUE(session_.ByteShareReduced()) << "the encoder confirmed the send that carried the reduced rates";
    session_.SetByteShare(1.0);
    EXPECT_TRUE(session_.ByteShareReduced()) << "once a reduction reached the encoder, the mark is sticky";
}

TEST_F(Av1ShowExistingRatesTest, ADroppedReductionIsNotPublished) {
    session_.SetByteShare(0.5);
    const Av1SubmitRates reduced = Prepare();  // the first frame is a keyframe: the reduction goes out with its rates
    // The hand-over fails before the encoder thread sees the frame.
    session_.OnSubmitDropped(frame_->pts);
    EXPECT_FALSE(session_.ByteShareReduced());
    // A send that never reached the encoder confirms nothing either; what it armed stays outstanding.
    Send(reduced, false, false);
    session_.OnSubmitDropped(frame_->pts);
    EXPECT_FALSE(session_.ByteShareReduced());
    // The next submit carries the same reduced rates; its confirmed send publishes them.
    Send(Prepare());
    EXPECT_TRUE(session_.ByteShareReduced());
}

// The session class steers the rate control of every NVENC codec despite its name (av1_show_existing_session.h), so
// the capability and the reconfiguration counters must be readable through each codec's own option table -
// tools/patches/ffmpeg/0005 exposes them. Runs on unopened contexts, so it needs no GPU.
class NvencCodecRateOptionsTest : public testing::TestWithParam<const char*> {};

TEST_P(NvencCodecRateOptionsTest, CapabilityAndRejectionCountersAreExposed) {
    const AVCodec* codec = avcodec_find_encoder_by_name(GetParam());
    if (!codec)
        GTEST_SKIP() << GetParam() << " not built";
    AVCodecContext* context = avcodec_alloc_context3(codec);
    ASSERT_NE(context, nullptr);
    context->gop_size = 240;
    context->bit_rate = kBitRate;
    context->rc_max_rate = kMaxRate;
    for (const char* name : {"dyn_bitrate_supported", "bitrate_reconfigs", "bitrate_reconfig_failures"})
        EXPECT_NE(av_opt_find(context->priv_data, name, nullptr, 0, 0), nullptr) << name;
    ce::media::Av1ShowExistingInputs inputs;
    inputs.encoder = GetParam();
    inputs.fps = 120;
    inputs.keyframeIntervalSeconds = 2;
    AVDictionary* options = nullptr;
    Av1ShowExistingSession session;
    session.Configure(inputs, codec, &options);
    av_dict_free(&options);
    SetReportedOption(context, "dyn_bitrate_supported", 1);
    session.Start(context, 4);
    EXPECT_TRUE(session.FollowsByteShare()) << "the capability is read through this codec's options";
    // A refused reconfiguration must be countable through this codec's options too.
    session.SetByteShare(0.5);
    AVFrame* frame = av_frame_alloc();
    ASSERT_NE(frame, nullptr);
    frame->pts = 0;
    const Av1SubmitRates reduced = session.PrepareSubmit(frame);
    session.BeforeSend(context, reduced);
    SetReportedOption(context, "bitrate_reconfig_failures", 1);
    session.AfterSend(context, true);
    EXPECT_FALSE(session.FollowsByteShare()) << "the refusal counter is read through this codec's options";
    EXPECT_FALSE(session.ByteShareReduced()) << "the refused reduction never reached the encoder";
    av_frame_free(&frame);
    session.Stop();
    avcodec_free_context(&context);
}

INSTANTIATE_TEST_SUITE_P(Codecs, NvencCodecRateOptionsTest,
                         testing::Values("av1_nvenc", "hevc_nvenc", "h264_nvenc"),
                         [](const auto& info) { return std::string(info.param); });

}  // namespace

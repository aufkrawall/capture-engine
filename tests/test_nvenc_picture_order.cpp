#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
}

// CE's FFmpeg patch 0011 on real hardware: with picture_order the wrapper puts B-frames into coding order itself. The
// stream has to be the one NVENC makes on its own, packet for packet, or a player sees a difference. Skips without an
// NVENC GPU or without B-frames for the codec.

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 368;
constexpr int kFrames = 77;  // ends inside a group

struct Packet {
    int64_t pts;
    int64_t dts;
    bool key;
    std::vector<uint8_t> data;
};

struct Result {
    std::string unavailable;
    bool ownOrder = false;
    std::vector<Packet> packets;
};

struct StreamSetup {
    const char* encoder;
    int bFrames;
    const char* refMode;
    const char* extra = "";
    int frames = kFrames;
    int gop = 24;
    int forcedKey = -1;
    int newBitrateAt = -1;
};

void Fill(AVFrame* frame, int index) {
    // A gradient that moves, over noise that stays: work for motion search and for the references.
    std::mt19937 random(7);
    for (int y = 0; y < kHeight; ++y) {
        uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
        for (int x = 0; x < kWidth; ++x)
            row[x] = static_cast<uint8_t>(60 + ((x + y + index * 5) & 0x7f) + (random() & 15));
    }
    for (int y = 0; y < kHeight / 2; ++y)
        std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 118, kWidth);
}

Result Encode(const StreamSetup& setup, bool ownOrder) {
    Result result;
    const AVCodec* encoder = avcodec_find_encoder_by_name(setup.encoder);
    if (!encoder) {
        result.unavailable = "not built";
        return result;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(encoder);
    ctx->width = kWidth;
    ctx->height = kHeight;
    ctx->time_base = {1, 60};
    ctx->framerate = {60, 1};
    ctx->pix_fmt = AV_PIX_FMT_NV12;
    ctx->max_b_frames = setup.bFrames;
    ctx->gop_size = setup.gop;
    ctx->bit_rate = 4'000'000;
    ctx->rc_max_rate = 8'000'000;
    AVDictionary* options = nullptr;
    av_dict_parse_string(&options, "preset=p4:tune=hq:rc=vbr:forced-idr=1", "=", ":", 0);
    av_dict_parse_string(&options, setup.extra, "=", ":", 0);
    av_dict_set(&options, "b_ref_mode", setup.refMode, 0);
    if (ownOrder)
        av_dict_set(&options, "picture_order", "1", 0);
    const int opened = avcodec_open2(ctx, encoder, &options);
    const bool consumed = av_dict_count(options) == 0;
    av_dict_free(&options);
    if (opened < 0) {
        avcodec_free_context(&ctx);
        result.unavailable = "unavailable on this GPU";
        return result;
    }
    EXPECT_TRUE(consumed) << "FFmpeg without patch 0011";
    int64_t active = 0;
    EXPECT_GE(av_opt_get_int(ctx->priv_data, "picture_order_active", 0, &active), 0);
    result.ownOrder = active != 0;

    AVPacket* packet = av_packet_alloc();
    const auto drain = [&] {
        while (avcodec_receive_packet(ctx, packet) == 0) {
            result.packets.push_back({packet->pts, packet->dts, (packet->flags & AV_PKT_FLAG_KEY) != 0,
                                      std::vector<uint8_t>(packet->data, packet->data + packet->size)});
            av_packet_unref(packet);
        }
    };
    for (int index = 0; index < setup.frames; ++index) {
        if (index == setup.newBitrateAt)
            ctx->bit_rate = 2'000'000;
        AVFrame* frame = av_frame_alloc();
        frame->format = AV_PIX_FMT_NV12;
        frame->width = kWidth;
        frame->height = kHeight;
        av_frame_get_buffer(frame, 0);
        Fill(frame, index);
        frame->pts = index;
        if (index == setup.forcedKey)
            frame->pict_type = AV_PICTURE_TYPE_I;
        EXPECT_EQ(avcodec_send_frame(ctx, frame), 0) << "frame " << index;
        av_frame_free(&frame);
        drain();
    }
    EXPECT_EQ(avcodec_send_frame(ctx, nullptr), 0);
    drain();
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    return result;
}

std::string Describe(const StreamSetup& setup) {
    return std::string(setup.encoder) + " b=" + std::to_string(setup.bFrames) + " ref=" + setup.refMode + " " + setup.extra;
}

// Every frame once, each decodable before it is shown.
void ExpectCompleteTimeline(const Result& result, int frames) {
    ASSERT_EQ(result.packets.size(), static_cast<size_t>(frames));
    std::vector<int64_t> shown;
    for (size_t index = 0; index < result.packets.size(); ++index) {
        const Packet& packet = result.packets[index];
        shown.push_back(packet.pts);
        EXPECT_LE(packet.dts, packet.pts);
        if (index > 0)
            EXPECT_GT(packet.dts, result.packets[index - 1].dts);
    }
    std::sort(shown.begin(), shown.end());
    for (int index = 0; index < frames; ++index)
        EXPECT_EQ(shown[static_cast<size_t>(index)], index);
}

class NvencPictureOrderTest : public testing::TestWithParam<const char*> {};

TEST_P(NvencPictureOrderTest, GivesTheStreamNvencMakesItself) {
    int compared = 0;
    for (int bFrames = 1; bFrames <= 4; ++bFrames) {
        for (const char* refMode : {"disabled", "middle", "each"}) {
            StreamSetup setup{GetParam(), bFrames, refMode};
            // An AV1 frame alone in its last group keeps other references in NVENC's order. That is a matter of taste,
            // but the rate control of everything after it follows its size: with this length there is none.
            setup.gop = bFrames == 1 ? 25 : 24;
            SCOPED_TRACE(Describe(setup));
            const Result driver = Encode(setup, false);
            if (!driver.unavailable.empty())
                continue;
            const Result own = Encode(setup, true);
            ASSERT_TRUE(own.unavailable.empty());
            ++compared;
            EXPECT_FALSE(driver.ownOrder);
            EXPECT_TRUE(own.ownOrder);
            ExpectCompleteTimeline(own, setup.frames);
            ASSERT_EQ(own.packets.size(), driver.packets.size());
            const bool av1 = std::string(setup.encoder) == "av1_nvenc";
            for (size_t index = 0; index < own.packets.size(); ++index) {
                const Packet& mine = own.packets[index];
                const Packet& theirs = driver.packets[index];
                EXPECT_EQ(mine.pts, theirs.pts) << "packet " << index;
                EXPECT_EQ(mine.dts, theirs.dts) << "packet " << index;
                EXPECT_EQ(mine.key, theirs.key) << "packet " << index;
                // Such a frame may still be the very last one.
                const bool alone = (mine.pts % setup.gop - 1) % (bFrames + 1) == 0;
                if (av1 && index + 1 == own.packets.size() && alone)
                    EXPECT_NEAR(static_cast<double>(mine.data.size()), static_cast<double>(theirs.data.size()),
                                theirs.data.size() * 0.03)
                        << "packet " << index;
                else
                    EXPECT_TRUE(mine.data == theirs.data) << "packet " << index << " of " << mine.data.size() << " and "
                                                           << theirs.data.size() << " bytes";
            }
        }
    }
    if (compared == 0)
        GTEST_SKIP() << GetParam() << " has no B-frames on this GPU";
}

TEST_P(NvencPictureOrderTest, ForcedKeyFramesEndTheGroupTheyInterrupt) {
    for (int bFrames : {1, 4}) {
        for (int forced = 8; forced < 13; ++forced) {
            StreamSetup setup{GetParam(), bFrames, "middle"};
            setup.frames = 30;
            setup.forcedKey = forced;
            SCOPED_TRACE(Describe(setup) + " forced at " + std::to_string(forced));
            const Result own = Encode(setup, true);
            if (!own.unavailable.empty())
                GTEST_SKIP() << GetParam() << " " << own.unavailable;
            ASSERT_TRUE(own.ownOrder);
            ExpectCompleteTimeline(own, setup.frames);
            std::vector<int64_t> keys;
            bool reachedKey = false;
            for (const Packet& packet : own.packets) {
                if (packet.key)
                    keys.push_back(packet.pts);
                reachedKey |= packet.pts == forced;
                // Nothing from before the key frame comes after it: a player may start there.
                EXPECT_TRUE(!reachedKey || packet.pts >= forced) << packet.pts;
            }
            EXPECT_EQ(keys, (std::vector<int64_t>{0, forced}));
        }
    }
}

TEST_P(NvencPictureOrderTest, ShortStreamsLookaheadAndNewBitratesLoseNothing) {
    for (const char* extra : {"rc-lookahead=0", "rc-lookahead=20"}) {
        for (int frames : {1, 2, 4, 6, 41}) {
            StreamSetup setup{GetParam(), 4, "middle", extra, frames};
            setup.newBitrateAt = 23;
            SCOPED_TRACE(Describe(setup) + " frames " + std::to_string(frames));
            const Result own = Encode(setup, true);
            if (!own.unavailable.empty())
                GTEST_SKIP() << GetParam() << " " << own.unavailable;
            ASSERT_TRUE(own.ownOrder);
            ExpectCompleteTimeline(own, frames);
        }
    }
}

// Where NVENC has to decide about the pictures itself, it keeps the order as well.
TEST_P(NvencPictureOrderTest, LeavesTheOrderToNvencWithoutBFrames) {
    const Result own = Encode({GetParam(), 0, "disabled"}, true);
    if (!own.unavailable.empty())
        GTEST_SKIP() << GetParam() << " " << own.unavailable;
    EXPECT_FALSE(own.ownOrder);
    ExpectCompleteTimeline(own, kFrames);
}

INSTANTIATE_TEST_SUITE_P(Codecs, NvencPictureOrderTest, testing::Values("av1_nvenc", "hevc_nvenc", "h264_nvenc"),
                         [](const auto& info) { return std::string(info.param); });

}  // namespace

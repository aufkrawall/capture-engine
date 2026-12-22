#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
}

// CE's FFmpeg patch 0010 on real hardware: a per-block QP map attached to a
// frame reaches NVENC in raster order with the codec's block size, a frame
// without one encodes normally in the same session, and a buffer of another
// size is no map. Constant QP, so packet sizes show the map and nothing else.
// Skips without an NVENC GPU or without support for the codec.

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 368;  // not a multiple of 64 or 32: the last row of blocks is partial

struct Codec {
    const char* name;
    int block;
    int delta;  // about the same visual step: AV1 maps the 0..255 qindex, HEVC/H.264 the 0..51 QP
};

// Noise in the top half, flat grey below: only deltas on the top half matter.
void FillTopNoise(AVFrame* frame, uint32_t seed) {
    std::mt19937 random(seed);
    for (int y = 0; y < kHeight; ++y) {
        uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
        for (int x = 0; x < kWidth; ++x)
            row[x] = y < kHeight / 2 ? static_cast<uint8_t>(64 + random() % 128) : 128;
    }
    for (int y = 0; y < kHeight / 2; ++y)
        std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 128, kWidth);
}

enum class Map { None, Zero, TopFiner, BottomFiner, WrongSize };

struct Result {
    std::string unavailable;
    size_t bytes = 0;
    int packets = 0;
    int64_t mapped = 0;
};

Result Encode(const Codec& codec, bool enabled, const std::vector<Map>& maps) {
    Result result;
    const AVCodec* encoder = avcodec_find_encoder_by_name(codec.name);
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
    ctx->max_b_frames = 0;
    AVDictionary* options = nullptr;
    const bool av1 = codec.block == 64;
    av_dict_parse_string(&options, av1 ? "preset=p5:tune=hq:rc=constqp:qp=120" : "preset=p5:tune=hq:rc=constqp:qp=30",
                         "=", ":", 0);
    if (enabled)
        av_dict_set(&options, "qp_delta_map", "1", 0);
    const int opened = avcodec_open2(ctx, encoder, &options);
    const bool consumed = av_dict_count(options) == 0;
    av_dict_free(&options);
    if (opened < 0) {
        avcodec_free_context(&ctx);
        result.unavailable = "unavailable on this GPU";
        return result;
    }
    EXPECT_TRUE(consumed) << "FFmpeg without patch 0010";

    AVPacket* packet = av_packet_alloc();
    const auto drain = [&] {
        while (avcodec_receive_packet(ctx, packet) == 0) {
            result.bytes += static_cast<size_t>(packet->size);
            ++result.packets;
            av_packet_unref(packet);
        }
    };
    const int columns = (kWidth + codec.block - 1) / codec.block;
    const int rows = (kHeight + codec.block - 1) / codec.block;
    for (size_t index = 0; index < maps.size(); ++index) {
        AVFrame* frame = av_frame_alloc();
        frame->format = AV_PIX_FMT_NV12;
        frame->width = kWidth;
        frame->height = kHeight;
        av_frame_get_buffer(frame, 0);
        FillTopNoise(frame, static_cast<uint32_t>(index + 1));
        frame->pts = static_cast<int64_t>(index);
        if (maps[index] != Map::None) {
            const size_t size = static_cast<size_t>(columns) * rows + (maps[index] == Map::WrongSize ? 1 : 0);
            frame->opaque_ref = av_buffer_allocz(size);
            for (int row = 0; row < rows; ++row) {
                // The block row over the content edge belongs to neither half.
                const bool top = (row + 1) * codec.block <= kHeight / 2;
                const bool bottom = row * codec.block >= kHeight / 2;
                if ((maps[index] == Map::TopFiner && top) || (maps[index] == Map::BottomFiner && bottom))
                    std::memset(frame->opaque_ref->data + static_cast<ptrdiff_t>(row) * columns, -codec.delta,
                                static_cast<size_t>(columns));
            }
        }
        EXPECT_EQ(avcodec_send_frame(ctx, frame), 0) << codec.name << " frame " << index;
        av_frame_free(&frame);  // the encoder holds its own reference
        drain();
    }
    EXPECT_EQ(avcodec_send_frame(ctx, nullptr), 0);
    drain();
    EXPECT_GE(av_opt_get_int(ctx->priv_data, "qp_delta_map_frames", 0, &result.mapped), 0);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    return result;
}

class NvencQpDeltaMapTest : public testing::TestWithParam<Codec> {};

TEST_P(NvencQpDeltaMapTest, DeltasReachTheBlocksTheyWereMadeFor) {
    constexpr size_t kFrames = 12;
    const auto run = [&](bool enabled, Map map) { return Encode(GetParam(), enabled, std::vector<Map>(kFrames, map)); };
    const Result plain = run(false, Map::None);
    if (!plain.unavailable.empty())
        GTEST_SKIP() << GetParam().name << " " << plain.unavailable;
    const Result zero = run(true, Map::Zero);
    const Result top = run(true, Map::TopFiner);
    const Result bottom = run(true, Map::BottomFiner);
    for (const Result* result : {&plain, &zero, &top, &bottom})
        EXPECT_EQ(result->packets, static_cast<int>(kFrames));
    EXPECT_EQ(plain.mapped, 0);
    EXPECT_EQ(top.mapped, static_cast<int64_t>(kFrames));
    EXPECT_NEAR(static_cast<double>(zero.bytes), static_cast<double>(plain.bytes), plain.bytes * 0.02);
    // Finer blocks where the noise is cost bits; on flat blocks they do not.
    EXPECT_GT(top.bytes, zero.bytes * 11 / 10);
    EXPECT_LT(bottom.bytes, zero.bytes * 102 / 100);
}

TEST_P(NvencQpDeltaMapTest, FramesWithoutAUsableMapEncodeUnchanged) {
    std::vector<Map> maps;
    for (int index = 0; index < 12; ++index)
        maps.push_back(index % 3 == 0 ? Map::TopFiner : index % 3 == 1 ? Map::None : Map::WrongSize);
    const Result mixed = Encode(GetParam(), true, maps);
    if (!mixed.unavailable.empty())
        GTEST_SKIP() << GetParam().name << " " << mixed.unavailable;
    EXPECT_EQ(mixed.packets, 12);
    EXPECT_EQ(mixed.mapped, 4);
    // Off by default: the same buffers without the option change nothing.
    const Result off = Encode(GetParam(), false, maps);
    const Result plain = Encode(GetParam(), false, std::vector<Map>(12, Map::None));
    EXPECT_EQ(off.mapped, 0);
    EXPECT_EQ(off.bytes, plain.bytes);
    EXPECT_GT(mixed.bytes, plain.bytes);
}

INSTANTIATE_TEST_SUITE_P(Codecs, NvencQpDeltaMapTest,
                         testing::Values(Codec{"av1_nvenc", 64, 40}, Codec{"hevc_nvenc", 32, 8},
                                         Codec{"h264_nvenc", 16, 8}),
                         [](const auto& info) { return std::string(info.param.name); });

}  // namespace

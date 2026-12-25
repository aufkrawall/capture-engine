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

// What the encodes of one comparison have in common.
struct EncodeSetup {
    int width = kWidth;  // a multiple of 8
    int height = kHeight;
    bool noiseBelow = false;
    int bFrames = 0;              // in CE's own order (FFmpeg patch 0011)
    const char* split = nullptr;  // FFmpeg's split_encode_mode
};

// Noise in one half, flat grey in the other: only deltas on the half with the noise matter.
void FillHalfWithNoise(AVFrame* frame, uint32_t seed, bool below) {
    std::mt19937_64 random(seed);
    const auto width = static_cast<size_t>(frame->width);
    for (int y = 0; y < frame->height; ++y) {
        uint8_t* row = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
        if ((y >= frame->height / 2) != below) {
            std::memset(row, 128, width);
            continue;
        }
        for (size_t x = 0; x < width; x += sizeof(uint64_t)) {
            const uint64_t pixels = (random() & 0x7f7f7f7f7f7f7f7fULL) + 0x4040404040404040ULL;  // 64 to 191 each
            std::memcpy(row + x, &pixels, sizeof(pixels));
        }
    }
    for (int y = 0; y < frame->height / 2; ++y)
        std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 128, width);
}

enum class Map { None, Zero, TopFiner, BottomFiner, WrongSize };

struct Result {
    std::string unavailable;
    size_t bytes = 0;
    int packets = 0;
    int64_t mapped = 0;
};

Result Encode(const Codec& codec, bool enabled, const std::vector<Map>& maps, const EncodeSetup& setup = {}) {
    Result result;
    const AVCodec* encoder = avcodec_find_encoder_by_name(codec.name);
    if (!encoder) {
        result.unavailable = "not built";
        return result;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(encoder);
    ctx->width = setup.width;
    ctx->height = setup.height;
    ctx->time_base = {1, 60};
    ctx->framerate = {60, 1};
    ctx->pix_fmt = AV_PIX_FMT_NV12;
    ctx->max_b_frames = setup.bFrames;
    AVDictionary* options = nullptr;
    const bool av1 = codec.block == 64;
    av_dict_parse_string(&options, av1 ? "preset=p5:tune=hq:rc=constqp:qp=120" : "preset=p5:tune=hq:rc=constqp:qp=30",
                         "=", ":", 0);
    if (enabled)
        av_dict_set(&options, "qp_delta_map", "1", 0);
    if (setup.bFrames > 0) {
        ctx->gop_size = 24;
        av_dict_set(&options, "picture_order", "1", 0);
        av_dict_set(&options, "b_ref_mode", "middle", 0);
    }
    if (setup.split)
        av_dict_set(&options, "split_encode_mode", setup.split, 0);
    const int opened = avcodec_open2(ctx, encoder, &options);
    const bool consumed = av_dict_count(options) == 0;
    av_dict_free(&options);
    if (opened < 0) {
        avcodec_free_context(&ctx);
        result.unavailable = "unavailable on this GPU";
        return result;
    }
    EXPECT_TRUE(consumed) << "FFmpeg without patch 0010";
    if (setup.bFrames > 0) {
        int64_t ownOrder = 0;
        EXPECT_GE(av_opt_get_int(ctx->priv_data, "picture_order_active", 0, &ownOrder), 0);
        EXPECT_EQ(ownOrder, 1);
    }

    AVPacket* packet = av_packet_alloc();
    const auto drain = [&] {
        while (avcodec_receive_packet(ctx, packet) == 0) {
            result.bytes += static_cast<size_t>(packet->size);
            ++result.packets;
            av_packet_unref(packet);
        }
    };
    const int columns = (setup.width + codec.block - 1) / codec.block;
    const int rows = (setup.height + codec.block - 1) / codec.block;
    for (size_t index = 0; index < maps.size(); ++index) {
        AVFrame* frame = av_frame_alloc();
        frame->format = AV_PIX_FMT_NV12;
        frame->width = setup.width;
        frame->height = setup.height;
        av_frame_get_buffer(frame, 0);
        FillHalfWithNoise(frame, static_cast<uint32_t>(index + 1), setup.noiseBelow);
        frame->pts = static_cast<int64_t>(index);
        if (maps[index] != Map::None) {
            const size_t size = static_cast<size_t>(columns) * rows + (maps[index] == Map::WrongSize ? 1 : 0);
            frame->opaque_ref = av_buffer_allocz(size);
            for (int row = 0; row < rows; ++row) {
                // The block row over the content edge belongs to neither half.
                const bool top = (row + 1) * codec.block <= setup.height / 2;
                const bool bottom = row * codec.block >= setup.height / 2;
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
    maps.reserve(12);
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

// Split encoding gives every NVENC engine a strip of the frame, and the driver has to give it the rows of the map that
// belong there. NVIDIA does not document that it does. A lower strip with the first rows of the map instead would take
// the deltas of the upper half, so noise below is what shows it. A GPU with one engine never splits: there this only
// shows that asking for it is harmless (NvencEnginesTest prints the number).
TEST_P(NvencQpDeltaMapTest, StripsOfASplitFrameFollowTheirOwnRows) {
    if (GetParam().block == 16)
        GTEST_SKIP() << "H.264 is never split";
    constexpr size_t kFrames = 11;
    struct Scene {
        bool noiseBelow;
        int bFrames;
    };
    for (const Scene& scene : {Scene{false, 0}, Scene{true, 0}, Scene{true, 4}}) {
        SCOPED_TRACE(std::string(scene.noiseBelow ? "noise below" : "noise above") + ", B-frames " +
                     std::to_string(scene.bFrames));
        const Map onNoise = scene.noiseBelow ? Map::BottomFiner : Map::TopFiner;
        const Map onGrey = scene.noiseBelow ? Map::TopFiner : Map::BottomFiner;
        const auto run = [&](const char* split, Map map) {
            EncodeSetup setup;
            setup.width = 3840;
            setup.height = 2160;
            setup.noiseBelow = scene.noiseBelow;
            setup.bFrames = scene.bFrames;
            setup.split = split;
            return Encode(GetParam(), true, std::vector<Map>(kFrames, map), setup);
        };
        const Result whole = run("disabled", Map::Zero);
        if (!whole.unavailable.empty())
            GTEST_SKIP() << GetParam().name << " " << whole.unavailable;
        const Result wholeOnNoise = run("disabled", onNoise);
        const Result split = run("forced", Map::Zero);
        const Result splitOnNoise = run("forced", onNoise);
        const Result splitOnGrey = run("forced", onGrey);
        for (const Result* result : {&whole, &wholeOnNoise, &split, &splitOnNoise, &splitOnGrey}) {
            ASSERT_EQ(result->unavailable, "") << "NVENC refuses the map or the B-frame order together with splitting";
            EXPECT_EQ(result->packets, static_cast<int>(kFrames));
            EXPECT_EQ(result->mapped, static_cast<int64_t>(kFrames));
        }
        const double expected = static_cast<double>(wholeOnNoise.bytes) - static_cast<double>(whole.bytes);
        const double added = static_cast<double>(splitOnNoise.bytes) - static_cast<double>(split.bytes);
        EXPECT_GT(expected, whole.bytes * 0.1);
        EXPECT_NEAR(added, expected, expected * 0.2) << "bytes the finer half adds, split and whole";
        EXPECT_LT(splitOnGrey.bytes, split.bytes * 102 / 100);
    }
}

INSTANTIATE_TEST_SUITE_P(Codecs, NvencQpDeltaMapTest,
                         testing::Values(Codec{"av1_nvenc", 64, 40}, Codec{"hevc_nvenc", 32, 8},
                                         Codec{"h264_nvenc", 16, 8}),
                         [](const auto& info) { return std::string(info.param.name); });

}  // namespace

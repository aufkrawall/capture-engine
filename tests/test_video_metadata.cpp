#include <gtest/gtest.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mem.h>
}

#include <atomic>
#include <cstring>
#include <filesystem>
#include <map>
#include <process.h>
#include <string>
#include <vector>

#include "av1_test_bitstream.h"
#include "mediaengine/video/av1_obu.h"
#include "mediaengine/video/video_metadata.h"

namespace {

void ExpectNominalMasteringMetadata(const AVMasteringDisplayMetadata* mastering, int peak) {
    ASSERT_NE(mastering, nullptr);
    EXPECT_EQ(mastering->display_primaries[0][0].num, 17);
    EXPECT_EQ(mastering->display_primaries[0][0].den, 25);
    EXPECT_EQ(mastering->display_primaries[0][1].num, 8);
    EXPECT_EQ(mastering->display_primaries[0][1].den, 25);
    EXPECT_EQ(mastering->display_primaries[1][0].num, 53);
    EXPECT_EQ(mastering->display_primaries[1][0].den, 200);
    EXPECT_EQ(mastering->display_primaries[1][1].num, 69);
    EXPECT_EQ(mastering->display_primaries[1][1].den, 100);
    EXPECT_EQ(mastering->display_primaries[2][0].num, 3);
    EXPECT_EQ(mastering->display_primaries[2][0].den, 20);
    EXPECT_EQ(mastering->display_primaries[2][1].num, 3);
    EXPECT_EQ(mastering->display_primaries[2][1].den, 50);
    EXPECT_EQ(mastering->white_point[0].num, 3127);
    EXPECT_EQ(mastering->white_point[0].den, 10000);
    EXPECT_EQ(mastering->white_point[1].num, 329);
    EXPECT_EQ(mastering->white_point[1].den, 1000);
    EXPECT_EQ(mastering->min_luminance.num, 0);
    EXPECT_EQ(mastering->max_luminance.num, peak);
    EXPECT_EQ(mastering->max_luminance.den, 1);
    EXPECT_EQ(mastering->has_primaries, 1);
    EXPECT_EQ(mastering->has_luminance, 1);
}

void ExpectNominalContentLightMetadata(const AVContentLightMetadata* light, int peak) {
    ASSERT_NE(light, nullptr);
    EXPECT_EQ(light->MaxCLL, peak);
    EXPECT_EQ(light->MaxFALL, peak);
}

AVCodecParameters* MakeCodecParameters(AVCodecID codecId, const uint8_t* extradata, size_t extradataSize) {
    AVCodecParameters* parameters = avcodec_parameters_alloc();
    if (!parameters) {
        return nullptr;
    }
    parameters->extradata = static_cast<uint8_t*>(av_mallocz(extradataSize + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!parameters->extradata) {
        avcodec_parameters_free(&parameters);
        return nullptr;
    }
    std::memcpy(parameters->extradata, extradata, extradataSize);
    parameters->extradata_size = static_cast<int>(extradataSize);
    parameters->codec_type = AVMEDIA_TYPE_VIDEO;
    parameters->codec_id = codecId;
    return parameters;
}

// Minimal valid H.264 High 4:2:0 16x16 Annex-B SPS + PPS with VUI absent.
constexpr uint8_t kH264Extradata[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x1F, 0xAC, 0xB4, 0xF2,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x38, 0x80,
};

constexpr uint8_t kHevcExtradata[] = {
    0x01, 0x02, 0x20, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
    0xfd, 0xfa, 0xfa, 0x00, 0x00, 0x0f, 0x03, 0x20, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
    0xff, 0xff, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0x95, 0x98, 0x09, 0x21, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00,
    0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x88, 0x44, 0xd9, 0x65,
    0x66, 0xab, 0xca, 0xf0, 0x16, 0x80, 0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00,
    0x84, 0x22, 0x00, 0x01, 0x00, 0x06, 0x44, 0x01, 0xc1, 0x73, 0xd0, 0x89,
};

constexpr uint8_t kAv1Extradata[] = {
    0x81, 0x00, 0x4c, 0x00, 0x0a, 0x0a, 0x00, 0x00, 0x00, 0x01, 0x9f, 0xf9, 0xb5, 0xf2, 0x80, 0x80,
};

constexpr size_t kAv1ConfigRecordSize = 4;

void ParseAv1ExtradataSequenceHeader(const uint8_t* extradata, int extradataSize, ce::media::av1::SequenceHeader* seq) {
    ASSERT_NE(extradata, nullptr);
    ASSERT_GT(extradataSize, 0);
    size_t offset = 0;
    if (extradataSize > static_cast<int>(kAv1ConfigRecordSize) && extradata[0] == 0x81)
        offset = kAv1ConfigRecordSize;
    bool found = false;
    ASSERT_EQ(ce::media::av1::FindSequenceHeader(extradata + offset, static_cast<size_t>(extradataSize) - offset,
                                                 &found, seq)
                  .status,
              ce::media::av1::ParseStatus::Ok);
    ASSERT_TRUE(found);
    ASSERT_TRUE(seq->colorConfig.valid);
}

void FillNeutralYuvFrame(AVFrame* frame) {
    if (frame->format == AV_PIX_FMT_NV12) {
        for (int y = 0; y < frame->height; ++y)
            std::memset(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0], 128,
                        static_cast<size_t>(frame->width));
        for (int y = 0; y < frame->height / 2; ++y)
            std::memset(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], 128,
                        static_cast<size_t>(frame->width));
    } else if (frame->format == AV_PIX_FMT_P010) {
        for (int y = 0; y < frame->height; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0]);
            for (int x = 0; x < frame->width; ++x)
                row[x] = 512u << 6;
        }
        for (int y = 0; y < frame->height / 2; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1]);
            for (int x = 0; x < frame->width; ++x)
                row[x] = 512u << 6;
        }
    }
}

struct ScopedTempFile {
    std::filesystem::path path;
    explicit ScopedTempFile(std::filesystem::path p) : path(std::move(p)) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~ScopedTempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
};

std::filesystem::path MakeUniqueTempMp4Path(const char* caseName) {
    static std::atomic<uint64_t> s_counter{0};
    const uint64_t id = s_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return std::filesystem::temp_directory_path() /
           ("ce_chroma_meta_" + std::to_string(_getpid()) + "_" + std::to_string(id) + "_" + caseName + ".mp4");
}

void ExpectDecodedMp4ColorMetadata(const std::filesystem::path& mp4Path, AVColorRange expectedRange,
                                   AVColorPrimaries expectedPrimaries, AVColorTransferCharacteristic expectedTrc,
                                   AVColorSpace expectedSpace, AVChromaLocation expectedChroma,
                                   uint8_t expectedAv1Csp) {
    struct FormatCloser {
        AVFormatContext* ctx = nullptr;
        ~FormatCloser() {
            if (ctx)
                avformat_close_input(&ctx);
        }
    } inFmt;
    ASSERT_EQ(avformat_open_input(&inFmt.ctx, mp4Path.string().c_str(), nullptr, nullptr), 0);
    ASSERT_NE(inFmt.ctx, nullptr);
    ASSERT_GE(avformat_find_stream_info(inFmt.ctx, nullptr), 0);
    ASSERT_EQ(inFmt.ctx->nb_streams, 1u);
    AVStream* st = inFmt.ctx->streams[0];
    EXPECT_EQ(st->codecpar->color_range, expectedRange);
    EXPECT_EQ(st->codecpar->color_primaries, expectedPrimaries);
    EXPECT_EQ(st->codecpar->color_trc, expectedTrc);
    EXPECT_EQ(st->codecpar->color_space, expectedSpace);

    if (st->codecpar->codec_id == AV_CODEC_ID_AV1) {
        // CE's minimized FFmpeg disables the AV1 parser and libaomdec omits
        // chroma_sample_location, so verify the actual av1C and in-band
        // keyframe OBU_SEQUENCE_HEADER bytes that mpv/dav1d/av1dec consume.
        ce::media::av1::SequenceHeader extradataSeq;
        ParseAv1ExtradataSequenceHeader(st->codecpar->extradata, st->codecpar->extradata_size, &extradataSeq);
        EXPECT_EQ(extradataSeq.colorConfig.chromaSamplePosition, expectedAv1Csp);
        EXPECT_EQ(extradataSeq.colorConfig.fullRange, expectedRange == AVCOL_RANGE_JPEG);
        EXPECT_EQ(extradataSeq.colorConfig.colorPrimaries, static_cast<uint8_t>(expectedPrimaries));
        EXPECT_EQ(extradataSeq.colorConfig.transferCharacteristics, static_cast<uint8_t>(expectedTrc));
        EXPECT_EQ(extradataSeq.colorConfig.matrixCoefficients, static_cast<uint8_t>(expectedSpace));

        struct PacketGuard {
            AVPacket* pkt = av_packet_alloc();
            ~PacketGuard() { av_packet_free(&pkt); }
        } pkt;
        ASSERT_NE(pkt.pkt, nullptr);
        ASSERT_EQ(av_read_frame(inFmt.ctx, pkt.pkt), 0);
        EXPECT_NE(pkt.pkt->flags & AV_PKT_FLAG_KEY, 0);
        ce::media::av1::SequenceHeader pktSeq;
        bool foundInband = false;
        ASSERT_EQ(
            ce::media::av1::FindSequenceHeader(pkt.pkt->data, static_cast<size_t>(pkt.pkt->size), &foundInband, &pktSeq)
                .status,
            ce::media::av1::ParseStatus::Ok);
        ASSERT_TRUE(foundInband);
        ASSERT_TRUE(pktSeq.colorConfig.valid);
        EXPECT_EQ(pktSeq.colorConfig.chromaSamplePosition, expectedAv1Csp);
        EXPECT_EQ(pktSeq.colorConfig.fullRange, expectedRange == AVCOL_RANGE_JPEG);
        EXPECT_EQ(pktSeq.colorConfig.colorPrimaries, static_cast<uint8_t>(expectedPrimaries));
        EXPECT_EQ(pktSeq.colorConfig.transferCharacteristics, static_cast<uint8_t>(expectedTrc));
        EXPECT_EQ(pktSeq.colorConfig.matrixCoefficients, static_cast<uint8_t>(expectedSpace));
        return;
    }

    EXPECT_EQ(st->codecpar->chroma_location, expectedChroma);

    const AVCodec* decoder = avcodec_find_decoder(st->codecpar->codec_id);
    ASSERT_NE(decoder, nullptr);
    struct CodecGuard {
        AVCodecContext* ctx = nullptr;
        explicit CodecGuard(const AVCodec* codec) : ctx(avcodec_alloc_context3(codec)) {}
        ~CodecGuard() { avcodec_free_context(&ctx); }
    } dec(decoder);
    ASSERT_NE(dec.ctx, nullptr);
    ASSERT_EQ(avcodec_parameters_to_context(dec.ctx, st->codecpar), 0);
    ASSERT_EQ(avcodec_open2(dec.ctx, decoder, nullptr), 0);

    struct PacketFrameGuard {
        AVPacket* pkt = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        ~PacketFrameGuard() {
            av_frame_free(&frame);
            av_packet_free(&pkt);
        }
    } io;
    ASSERT_NE(io.pkt, nullptr);
    ASSERT_NE(io.frame, nullptr);
    bool gotFrame = false;
    while (!gotFrame && av_read_frame(inFmt.ctx, io.pkt) >= 0) {
        ASSERT_EQ(avcodec_send_packet(dec.ctx, io.pkt), 0);
        av_packet_unref(io.pkt);
        if (avcodec_receive_frame(dec.ctx, io.frame) == 0)
            gotFrame = true;
    }
    if (!gotFrame) {
        ASSERT_EQ(avcodec_send_packet(dec.ctx, nullptr), 0);
        if (avcodec_receive_frame(dec.ctx, io.frame) == 0)
            gotFrame = true;
    }
    ASSERT_TRUE(gotFrame);
    EXPECT_EQ(io.frame->color_range, expectedRange);
    EXPECT_EQ(io.frame->color_primaries, expectedPrimaries);
    EXPECT_EQ(io.frame->color_trc, expectedTrc);
    EXPECT_EQ(io.frame->colorspace, expectedSpace);
    EXPECT_EQ(io.frame->chroma_location, expectedChroma);
}

}  // namespace

TEST(VideoMetadataTest, NominalPeakIsBoundedToDocumentedRange) {
    EXPECT_EQ(ce::video_metadata::ClampHdrNominalPeakNits(1), 100);
    EXPECT_EQ(ce::video_metadata::ClampHdrNominalPeakNits(1600), 1600);
    EXPECT_EQ(ce::video_metadata::ClampHdrNominalPeakNits(20000), 10000);
}

TEST(VideoMetadataTest, EncoderAndFrameUseTheSameNominalP3Metadata) {
    AVCodecContext* codec = avcodec_alloc_context3(nullptr);
    ASSERT_NE(codec, nullptr);
    ASSERT_EQ(ce::video_metadata::AddNominalHdrMetadataToCodecContext(codec, 1600), 0);

    const AVFrameSideData* codecMastering = av_frame_side_data_get(
        codec->decoded_side_data, codec->nb_decoded_side_data, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    const AVFrameSideData* codecLight = av_frame_side_data_get(
        codec->decoded_side_data, codec->nb_decoded_side_data, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    ASSERT_NE(codecMastering, nullptr);
    ASSERT_NE(codecLight, nullptr);
    ExpectNominalMasteringMetadata(reinterpret_cast<const AVMasteringDisplayMetadata*>(codecMastering->data), 1600);
    ExpectNominalContentLightMetadata(reinterpret_cast<const AVContentLightMetadata*>(codecLight->data), 1600);

    AVFrame* frame = av_frame_alloc();
    ASSERT_NE(frame, nullptr);
    ASSERT_EQ(ce::video_metadata::AddNominalHdrMetadataToFrame(frame, 1600), 0);
    const AVFrameSideData* frameMastering = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    const AVFrameSideData* frameLight = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    ASSERT_NE(frameMastering, nullptr);
    ASSERT_NE(frameLight, nullptr);
    ExpectNominalMasteringMetadata(reinterpret_cast<const AVMasteringDisplayMetadata*>(frameMastering->data), 1600);
    ExpectNominalContentLightMetadata(reinterpret_cast<const AVContentLightMetadata*>(frameLight->data), 1600);

    av_frame_free(&frame);
    avcodec_free_context(&codec);
}

TEST(VideoMetadataTest, ContainerParametersCarryMasteringAndContentLightSideData) {
    AVCodecParameters* parameters = avcodec_parameters_alloc();
    ASSERT_NE(parameters, nullptr);
    ASSERT_EQ(ce::video_metadata::AddNominalHdrMetadataToCodecParameters(parameters, 1000), 0);

    const AVPacketSideData* masteringSideData = av_packet_side_data_get(
        parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    const AVPacketSideData* lightSideData = av_packet_side_data_get(
        parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
    ASSERT_NE(masteringSideData, nullptr);
    ASSERT_NE(lightSideData, nullptr);
    ExpectNominalMasteringMetadata(reinterpret_cast<const AVMasteringDisplayMetadata*>(masteringSideData->data), 1000);
    ExpectNominalContentLightMetadata(reinterpret_cast<const AVContentLightMetadata*>(lightSideData->data), 1000);

    ASSERT_EQ(ce::video_metadata::AddNominalHdrMetadataToCodecParameters(parameters, 2000), 0);
    EXPECT_EQ(parameters->nb_coded_side_data, 2);
    masteringSideData = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                                AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    lightSideData = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data,
                                            AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
    ExpectNominalMasteringMetadata(reinterpret_cast<const AVMasteringDisplayMetadata*>(masteringSideData->data), 2000);
    ExpectNominalContentLightMetadata(reinterpret_cast<const AVContentLightMetadata*>(lightSideData->data), 2000);

    avcodec_parameters_free(&parameters);
}

TEST(VideoMetadataTest, HdrAndSdrGlobalHeadersAreNormalizedAcrossH264HevcAndAv1) {
    struct EncoderCase {
        const char* name;
        AVCodecID codecId;
        const uint8_t* extradata;
        size_t extradataSize;
        AVColorRange range;
        AVColorPrimaries primaries;
        AVColorTransferCharacteristic trc;
        AVColorSpace space;
        AVChromaLocation chroma;
        uint8_t expectedAv1Csp;
    };
    const EncoderCase cases[] = {
        {"H264_SDR_Full_Left", AV_CODEC_ID_H264, kH264Extradata, sizeof(kH264Extradata), AVCOL_RANGE_JPEG,
         AVCOL_PRI_BT709, AVCOL_TRC_BT709, AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 0},
        {"HEVC_SDR_Full_Left", AV_CODEC_ID_HEVC, kHevcExtradata, sizeof(kHevcExtradata), AVCOL_RANGE_JPEG,
         AVCOL_PRI_BT709, AVCOL_TRC_BT709, AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 0},
        {"HEVC_HDR_Limited_TopLeft", AV_CODEC_ID_HEVC, kHevcExtradata, sizeof(kHevcExtradata), AVCOL_RANGE_MPEG,
         AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084, AVCOL_SPC_BT2020_NCL, AVCHROMA_LOC_TOPLEFT, 0},
        {"AV1_SDR_Full_Left", AV_CODEC_ID_AV1, kAv1Extradata, sizeof(kAv1Extradata), AVCOL_RANGE_JPEG, AVCOL_PRI_BT709,
         AVCOL_TRC_BT709, AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 1},
        {"AV1_HDR_Limited_TopLeft", AV_CODEC_ID_AV1, kAv1Extradata, sizeof(kAv1Extradata), AVCOL_RANGE_MPEG,
         AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084, AVCOL_SPC_BT2020_NCL, AVCHROMA_LOC_TOPLEFT, 2},
    };

    for (const EncoderCase& encoderCase : cases) {
        SCOPED_TRACE(encoderCase.name);
        EXPECT_TRUE(ce::video_metadata::SupportsCodecColorHeaderNormalization(encoderCase.codecId));
        AVCodecParameters* parameters =
            MakeCodecParameters(encoderCase.codecId, encoderCase.extradata, encoderCase.extradataSize);
        ASSERT_NE(parameters, nullptr);
        const std::vector<uint8_t> originalExtradata(parameters->extradata,
                                                     parameters->extradata + parameters->extradata_size);
        parameters->color_range = encoderCase.range;
        parameters->color_primaries = encoderCase.primaries;
        parameters->color_trc = encoderCase.trc;
        parameters->color_space = encoderCase.space;
        parameters->chroma_location = encoderCase.chroma;

        ASSERT_EQ(ce::video_metadata::NormalizeCodecColorExtradata(parameters, AVRational{1, 60}), 0);
        EXPECT_EQ(parameters->chroma_location, encoderCase.chroma);
        EXPECT_TRUE(parameters->extradata_size != static_cast<int>(originalExtradata.size()) ||
                    std::memcmp(parameters->extradata, originalExtradata.data(), originalExtradata.size()) != 0);

        if (encoderCase.codecId == AV_CODEC_ID_AV1) {
            ce::media::av1::SequenceHeader seq;
            ParseAv1ExtradataSequenceHeader(parameters->extradata, parameters->extradata_size, &seq);
            EXPECT_EQ(seq.colorConfig.colorPrimaries, static_cast<uint8_t>(encoderCase.primaries));
            EXPECT_EQ(seq.colorConfig.transferCharacteristics, static_cast<uint8_t>(encoderCase.trc));
            EXPECT_EQ(seq.colorConfig.matrixCoefficients, static_cast<uint8_t>(encoderCase.space));
            EXPECT_EQ(seq.colorConfig.fullRange, encoderCase.range == AVCOL_RANGE_JPEG);
            EXPECT_EQ(seq.colorConfig.chromaSamplePosition, encoderCase.expectedAv1Csp);
        }
        avcodec_parameters_free(&parameters);
    }

    // AV1 syntax cannot represent center/JPEG chroma siting; fail closed.
    AVCodecParameters* invalidAv1 = MakeCodecParameters(AV_CODEC_ID_AV1, kAv1Extradata, sizeof(kAv1Extradata));
    ASSERT_NE(invalidAv1, nullptr);
    invalidAv1->color_range = AVCOL_RANGE_JPEG;
    invalidAv1->color_primaries = AVCOL_PRI_BT709;
    invalidAv1->color_trc = AVCOL_TRC_BT709;
    invalidAv1->color_space = AVCOL_SPC_BT709;
    invalidAv1->chroma_location = AVCHROMA_LOC_CENTER;
    EXPECT_EQ(ce::video_metadata::NormalizeCodecColorExtradata(invalidAv1, AVRational{1, 60}), AVERROR(EINVAL));
    ASSERT_EQ(invalidAv1->extradata_size, static_cast<int>(sizeof(kAv1Extradata))) << "an SDR recording keeps using it";
    EXPECT_EQ(std::memcmp(invalidAv1->extradata, kAv1Extradata, sizeof(kAv1Extradata)), 0);
    avcodec_parameters_free(&invalidAv1);
}

TEST(VideoMetadataTest, PacketCarriedAndInbandAv1HeadersAreNormalizedWhenNeeded) {
    AVCodecParameters* parameters = avcodec_parameters_alloc();
    ASSERT_NE(parameters, nullptr);
    parameters->codec_type = AVMEDIA_TYPE_VIDEO;
    parameters->codec_id = AV_CODEC_ID_AV1;
    parameters->color_range = AVCOL_RANGE_JPEG;
    parameters->color_primaries = AVCOL_PRI_BT709;
    parameters->color_trc = AVCOL_TRC_BT709;
    parameters->color_space = AVCOL_SPC_BT709;
    parameters->chroma_location = AVCHROMA_LOC_LEFT;

    // QSV AV1 has no open-time extradata. That is a valid deferred-header
    // contract, not a reason to reject the encoder before its first packet.
    EXPECT_EQ(ce::video_metadata::NormalizeCodecColorExtradata(parameters, AVRational{1, 60}), 0);

    AVPacket* ordinaryPacket = av_packet_alloc();
    ASSERT_NE(ordinaryPacket, nullptr);
    ASSERT_EQ(av_new_packet(ordinaryPacket, 1), 0);
    ordinaryPacket->data[0] = 0x12;
    EXPECT_EQ(ce::video_metadata::NormalizePacketColorMetadata(ordinaryPacket, parameters, AVRational{1, 60}), 0);
    av_packet_free(&ordinaryPacket);

    const uint8_t* sequenceHeader = kAv1Extradata + kAv1ConfigRecordSize;
    const size_t sequenceHeaderSize = sizeof(kAv1Extradata) - kAv1ConfigRecordSize;
    const std::vector<uint8_t> originalHeader(sequenceHeader, sequenceHeader + sequenceHeaderSize);

    // 1. Deferred NEW_EXTRADATA packet (QSV AV1 style) is normalized for SDR too.
    AVPacket* headerPacket = av_packet_alloc();
    ASSERT_NE(headerPacket, nullptr);
    ASSERT_EQ(av_new_packet(headerPacket, static_cast<int>(sequenceHeaderSize)), 0);
    std::memcpy(headerPacket->data, sequenceHeader, sequenceHeaderSize);
    uint8_t* newExtradata = static_cast<uint8_t*>(av_memdup(sequenceHeader, sequenceHeaderSize));
    ASSERT_NE(newExtradata, nullptr);
    ASSERT_EQ(av_packet_add_side_data(headerPacket, AV_PKT_DATA_NEW_EXTRADATA, newExtradata, sequenceHeaderSize), 0);

    ASSERT_EQ(ce::video_metadata::NormalizePacketColorMetadata(headerPacket, parameters, AVRational{1, 60}), 1);
    size_t normalizedSideDataSize = 0;
    const uint8_t* normalizedSideData =
        av_packet_get_side_data(headerPacket, AV_PKT_DATA_NEW_EXTRADATA, &normalizedSideDataSize);
    ASSERT_NE(normalizedSideData, nullptr);
    EXPECT_TRUE(headerPacket->size != static_cast<int>(originalHeader.size()) ||
                std::memcmp(headerPacket->data, originalHeader.data(), originalHeader.size()) != 0);
    EXPECT_TRUE(normalizedSideDataSize != originalHeader.size() ||
                std::memcmp(normalizedSideData, originalHeader.data(), originalHeader.size()) != 0);

    // 2. An in-band AV1 keyframe whose sequence header has CSP_UNKNOWN (0) is rewritten to CSP_VERTICAL (1).
    AVPacket* mismatchedKey = av_packet_alloc();
    ASSERT_NE(mismatchedKey, nullptr);
    ASSERT_EQ(av_new_packet(mismatchedKey, static_cast<int>(sequenceHeaderSize)), 0);
    std::memcpy(mismatchedKey->data, sequenceHeader, sequenceHeaderSize);
    mismatchedKey->flags = AV_PKT_FLAG_KEY;
    ASSERT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mismatchedKey, parameters, AVRational{1, 60}), 1);
    ce::media::av1::SequenceHeader rewrittenSeq;
    bool foundRewritten = false;
    ASSERT_EQ(ce::media::av1::FindSequenceHeader(mismatchedKey->data, static_cast<size_t>(mismatchedKey->size),
                                                 &foundRewritten, &rewrittenSeq)
                  .status,
              ce::media::av1::ParseStatus::Ok);
    ASSERT_TRUE(foundRewritten);
    ASSERT_TRUE(rewrittenSeq.colorConfig.valid);
    EXPECT_EQ(rewrittenSeq.colorConfig.colorPrimaries, static_cast<uint8_t>(AVCOL_PRI_BT709));
    EXPECT_EQ(rewrittenSeq.colorConfig.transferCharacteristics, static_cast<uint8_t>(AVCOL_TRC_BT709));
    EXPECT_EQ(rewrittenSeq.colorConfig.matrixCoefficients, static_cast<uint8_t>(AVCOL_SPC_BT709));
    EXPECT_TRUE(rewrittenSeq.colorConfig.fullRange);
    EXPECT_EQ(rewrittenSeq.colorConfig.chromaSamplePosition, 1u);

    // 3. Running again on the already-matching keyframe packet is a zero-cost no-op (returns 0).
    EXPECT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mismatchedKey, parameters, AVRational{1, 60}), 0);

    // 4. Non-key AV1 packets carrying an in-band sequence header (e.g. intra-only/switch) are also normalized.
    AVPacket* mismatchedNonKey = av_packet_alloc();
    ASSERT_NE(mismatchedNonKey, nullptr);
    ASSERT_EQ(av_new_packet(mismatchedNonKey, static_cast<int>(sequenceHeaderSize)), 0);
    std::memcpy(mismatchedNonKey->data, sequenceHeader, sequenceHeaderSize);
    mismatchedNonKey->flags = 0;
    ASSERT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mismatchedNonKey, parameters, AVRational{1, 60}), 1);
    EXPECT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mismatchedNonKey, parameters, AVRational{1, 60}), 0);
    av_packet_free(&mismatchedNonKey);

    // 5. A packet containing an earlier mismatched OBU_SEQUENCE_HEADER followed by a matching one
    // must still trigger normalization so every sequence header in the packet matches.
    AVPacket* mixedSeqPkt = av_packet_alloc();
    ASSERT_NE(mixedSeqPkt, nullptr);
    const size_t mixedSize = sequenceHeaderSize + static_cast<size_t>(mismatchedKey->size);
    ASSERT_EQ(av_new_packet(mixedSeqPkt, static_cast<int>(mixedSize)), 0);
    std::memcpy(mixedSeqPkt->data, sequenceHeader, sequenceHeaderSize);
    std::memcpy(mixedSeqPkt->data + sequenceHeaderSize, mismatchedKey->data, static_cast<size_t>(mismatchedKey->size));
    mixedSeqPkt->flags = AV_PKT_FLAG_KEY;
    ASSERT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mixedSeqPkt, parameters, AVRational{1, 60}), 1);
    EXPECT_EQ(ce::video_metadata::NormalizePacketColorMetadata(mixedSeqPkt, parameters, AVRational{1, 60}), 0);
    av_packet_free(&mixedSeqPkt);

    // 6. A packet the bitstream filter cannot read stays whole: an SDR recording writes it as it is, and for AV1 it is a
    // keyframe. The filter used to take it along when it failed.
    AVPacket* unreadable = av_packet_alloc();
    ASSERT_NE(unreadable, nullptr);
    std::vector<uint8_t> unreadableBytes = originalHeader;
    unreadableBytes.insert(unreadableBytes.end(), {0x32, 0x7F, 0x00});  // a frame OBU that claims more than there is
    ASSERT_EQ(av_new_packet(unreadable, static_cast<int>(unreadableBytes.size())), 0);
    std::memcpy(unreadable->data, unreadableBytes.data(), unreadableBytes.size());
    unreadable->flags = AV_PKT_FLAG_KEY;
    unreadable->pts = 42;
    EXPECT_LT(ce::video_metadata::NormalizePacketColorMetadata(unreadable, parameters, AVRational{1, 60}), 0);
    ASSERT_EQ(unreadable->size, static_cast<int>(unreadableBytes.size()));
    EXPECT_EQ(std::memcmp(unreadable->data, unreadableBytes.data(), unreadableBytes.size()), 0);
    EXPECT_EQ(unreadable->flags, AV_PKT_FLAG_KEY);
    EXPECT_EQ(unreadable->pts, 42);
    av_packet_free(&unreadable);

    av_packet_free(&mismatchedKey);
    av_packet_free(&headerPacket);
    avcodec_parameters_free(&parameters);
}

TEST(VideoMetadataNvencTest, NvencSignalsExactChromaLocationInMp4ForSdrFullAndHdr) {
    struct NvencCase {
        const char* name;
        const char* encoderName;
        AVPixelFormat pixFmt;
        AVColorRange range;
        AVColorPrimaries primaries;
        AVColorTransferCharacteristic trc;
        AVColorSpace space;
        AVChromaLocation chroma;
        uint8_t expectedAv1Csp;
    };
    const NvencCase cases[] = {
        {"av1_sdr_full_left", "av1_nvenc", AV_PIX_FMT_P010, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709,
         AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 1},
        {"av1_sdr_limited_left", "av1_nvenc", AV_PIX_FMT_NV12, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709,
         AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 1},
        {"av1_hdr_full_topleft", "av1_nvenc", AV_PIX_FMT_P010, AVCOL_RANGE_JPEG, AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084,
         AVCOL_SPC_BT2020_NCL, AVCHROMA_LOC_TOPLEFT, 2},
        {"hevc_sdr_full_left", "hevc_nvenc", AV_PIX_FMT_NV12, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709,
         AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 0},
        {"hevc_hdr_limited_topleft", "hevc_nvenc", AV_PIX_FMT_P010, AVCOL_RANGE_MPEG, AVCOL_PRI_BT2020,
         AVCOL_TRC_SMPTE2084, AVCOL_SPC_BT2020_NCL, AVCHROMA_LOC_TOPLEFT, 0},
        {"h264_sdr_full_left", "h264_nvenc", AV_PIX_FMT_NV12, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_BT709,
         AVCOL_SPC_BT709, AVCHROMA_LOC_LEFT, 0},
    };

    int ranCount = 0;
    std::map<std::string, int> openedByCodec;
    std::map<std::string, std::vector<std::string>> failedByCodec;
    for (const NvencCase& c : cases) {
        SCOPED_TRACE(c.name);
        const AVCodec* encoder = avcodec_find_encoder_by_name(c.encoderName);
        if (!encoder) {
            failedByCodec[c.encoderName].push_back(std::string(c.name) + " (encoder not found)");
            continue;
        }
        struct EncGuard {
            AVCodecContext* ctx = nullptr;
            explicit EncGuard(const AVCodec* codec) : ctx(avcodec_alloc_context3(codec)) {}
            ~EncGuard() { avcodec_free_context(&ctx); }
        } encGuard(encoder);
        AVCodecContext* enc = encGuard.ctx;
        ASSERT_NE(enc, nullptr);
        enc->width = 256;
        enc->height = 144;
        enc->time_base = {1, 60};
        enc->framerate = {60, 1};
        enc->pix_fmt = c.pixFmt;
        enc->max_b_frames = 0;
        enc->gop_size = 60;
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        enc->color_range = c.range;
        enc->color_primaries = c.primaries;
        enc->color_trc = c.trc;
        enc->colorspace = c.space;
        enc->chroma_sample_location = c.chroma;

        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "preset", "p1", 0);
        if (std::strcmp(c.encoderName, "av1_nvenc") == 0)
            av_dict_set(&opts, "s12m_tc", "0", 0);
        const int opened = avcodec_open2(enc, encoder, &opts);
        av_dict_free(&opts);
        if (opened < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(opened, errBuf, sizeof(errBuf));
            failedByCodec[c.encoderName].push_back(std::string(c.name) + ": " + errBuf);
            continue;
        }
        ++ranCount;
        ++openedByCodec[c.encoderName];

        // Verify NVENC wrote chroma_sample_position natively into AV1 extradata before any BSF.
        if (enc->codec_id == AV_CODEC_ID_AV1 && enc->extradata && enc->extradata_size > 0) {
            ce::media::av1::SequenceHeader seq;
            ParseAv1ExtradataSequenceHeader(enc->extradata, enc->extradata_size, &seq);
            EXPECT_EQ(seq.colorConfig.chromaSamplePosition, c.expectedAv1Csp);
        }

        // Declared before FFmpeg mux resources so handles close before the temp file is unlinked.
        const ScopedTempFile tempMp4(MakeUniqueTempMp4Path(c.name));
        {
            struct MuxGuard {
                AVFormatContext* fmt = nullptr;
                AVFrame* frame = nullptr;
                AVPacket* pkt = nullptr;
                ~MuxGuard() {
                    av_frame_free(&frame);
                    av_packet_free(&pkt);
                    if (fmt) {
                        if (fmt->pb)
                            avio_closep(&fmt->pb);
                        avformat_free_context(fmt);
                    }
                }
            } mux;

            ASSERT_EQ(avformat_alloc_output_context2(&mux.fmt, nullptr, "mp4", tempMp4.path.string().c_str()), 0);
            AVStream* stream = avformat_new_stream(mux.fmt, encoder);
            ASSERT_NE(stream, nullptr);
            ASSERT_EQ(avcodec_parameters_from_context(stream->codecpar, enc), 0);
            stream->codecpar->chroma_location = enc->chroma_sample_location;
            ASSERT_EQ(ce::video_metadata::NormalizeCodecColorExtradata(stream->codecpar, enc->time_base), 0);
            stream->time_base = enc->time_base;

            ASSERT_GE(avio_open(&mux.fmt->pb, tempMp4.path.string().c_str(), AVIO_FLAG_WRITE), 0);
            ASSERT_GE(avformat_write_header(mux.fmt, nullptr), 0);

            mux.frame = av_frame_alloc();
            mux.pkt = av_packet_alloc();
            ASSERT_NE(mux.frame, nullptr);
            ASSERT_NE(mux.pkt, nullptr);
            mux.frame->format = c.pixFmt;
            mux.frame->width = enc->width;
            mux.frame->height = enc->height;
            mux.frame->color_range = enc->color_range;
            mux.frame->color_primaries = enc->color_primaries;
            mux.frame->color_trc = enc->color_trc;
            mux.frame->colorspace = enc->colorspace;
            mux.frame->chroma_location = enc->chroma_sample_location;
            ASSERT_EQ(av_frame_get_buffer(mux.frame, 0), 0);
            FillNeutralYuvFrame(mux.frame);

            auto drain = [&]() {
                while (avcodec_receive_packet(enc, mux.pkt) == 0) {
                    // Patched NVENC already writes exact in-band AV1 sequence headers (returns 0).
                    const int normRc =
                        ce::video_metadata::NormalizePacketColorMetadata(mux.pkt, stream->codecpar, enc->time_base);
                    EXPECT_EQ(normRc, 0);
                    if (enc->codec_id == AV_CODEC_ID_AV1 && (mux.pkt->flags & AV_PKT_FLAG_KEY) != 0) {
                        ce::media::av1::SequenceHeader pktSeq;
                        bool foundInband = false;
                        ASSERT_EQ(
                            ce::media::av1::FindSequenceHeader(mux.pkt->data, static_cast<size_t>(mux.pkt->size),
                                                               &foundInband, &pktSeq)
                                .status,
                            ce::media::av1::ParseStatus::Ok);
                        if (foundInband) {
                            ASSERT_TRUE(pktSeq.colorConfig.valid);
                            EXPECT_EQ(pktSeq.colorConfig.chromaSamplePosition, c.expectedAv1Csp);
                        }
                    }
                    mux.pkt->stream_index = stream->index;
                    av_packet_rescale_ts(mux.pkt, enc->time_base, stream->time_base);
                    ASSERT_EQ(av_interleaved_write_frame(mux.fmt, mux.pkt), 0);
                    av_packet_unref(mux.pkt);
                }
            };

            for (int i = 0; i < 3; ++i) {
                mux.frame->pts = i;
                ASSERT_EQ(avcodec_send_frame(enc, mux.frame), 0);
                drain();
            }
            ASSERT_EQ(avcodec_send_frame(enc, nullptr), 0);
            drain();

            ASSERT_EQ(av_write_trailer(mux.fmt), 0);
            ASSERT_EQ(avio_closep(&mux.fmt->pb), 0);
        }

        ExpectDecodedMp4ColorMetadata(tempMp4.path, c.range, c.primaries, c.trc, c.space, c.chroma, c.expectedAv1Csp);
    }

    if (ranCount == 0)
        GTEST_SKIP() << "NVENC hardware encoders unavailable on this host";

    // Catch partial regressions on NVENC-capable hardware: an encoder that opened for one case
    // must not silently fail on another case, and H.264 NV12 must succeed whenever HEVC/AV1 did.
    for (const auto& [codecName, failures] : failedByCodec) {
        if (openedByCodec[codecName] > 0) {
            ADD_FAILURE() << codecName << " opened for " << openedByCodec[codecName]
                          << " case(s) but failed for: " << failures.front();
        }
    }
    if (openedByCodec["h264_nvenc"] == 0 && (openedByCodec["hevc_nvenc"] > 0 || openedByCodec["av1_nvenc"] > 0)) {
        ADD_FAILURE() << "h264_nvenc failed while newer NVENC codecs opened";
    }
}

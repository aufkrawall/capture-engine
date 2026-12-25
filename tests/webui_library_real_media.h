// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Synthetic, decodable multi-track Matroska recording for the Library page's real-segmenter browser E2E test.
//
// Produces a 12-second 160x96 20 fps High-profile H.264 stream (I_PCM IDR every 1 s + skip P-frames, no B-frame
// reordering) with two PCM_S16LE audio tracks (mono 440 Hz "und" and stereo 880 Hz "eng"), so Chromium's real
// MediaSource H.264 + AAC pipeline decodes multiple pieces, buffered seeks, single-track transcodes and CPU mixes
// produced by the real AgentProbeMedia and AgentMediaSegment bodies.
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace ce::test_webui_library_browser {

namespace detail {

class H264Bits {
public:
    void U(int count, uint32_t value) {
        for (int bit = count - 1; bit >= 0; --bit)
            Bit(static_cast<int>((value >> bit) & 1u));
    }
    void Ue(uint32_t value) {
        const uint32_t coded = value + 1;
        int width = 0;
        for (uint32_t rest = coded; rest > 1; rest >>= 1)
            ++width;
        U(width, 0);
        U(width + 1, coded);
    }
    void Align() {
        while (count_ % 8 != 0)
            Bit(0);
    }
    std::string FinishRbsp(uint8_t header) {
        Bit(1);
        Align();
        std::string nal(1, static_cast<char>(header));
        int zeros = 0;
        for (const uint8_t byte : bytes_) {
            if (zeros >= 2 && byte <= 3) {
                nal.push_back(3);
                zeros = 0;
            }
            nal.push_back(static_cast<char>(byte));
            zeros = byte == 0 ? zeros + 1 : 0;
        }
        return nal;
    }
    std::string FinishFramed(uint8_t header) {
        const std::string nal = FinishRbsp(header);
        const auto size = static_cast<uint32_t>(nal.size());
        std::string framed = {static_cast<char>(size >> 24), static_cast<char>(size >> 16),
                              static_cast<char>(size >> 8), static_cast<char>(size)};
        return framed + nal;
    }

private:
    void Bit(int bit) {
        current_ = static_cast<uint8_t>((current_ << 1) | bit);
        if (++count_ % 8 == 0) {
            bytes_.push_back(current_);
            current_ = 0;
        }
    }
    std::vector<uint8_t> bytes_;
    uint8_t current_ = 0;
    int count_ = 0;
};

constexpr int kRealWidth = 160;
constexpr int kRealHeight = 96;
constexpr int kRealMbs = (kRealWidth / 16) * (kRealHeight / 16);  // 60 macroblocks

inline std::string BuildSps() {
    H264Bits bits;
    bits.U(8, 100);  // High profile
    bits.U(8, 0);
    bits.U(8, 31);  // Level 3.1
    bits.Ue(0);     // seq_parameter_set_id
    bits.Ue(1);     // chroma_format_idc = 4:2:0
    bits.Ue(0);     // bit_depth_luma_minus8
    bits.Ue(0);     // bit_depth_chroma_minus8
    bits.U(1, 0);   // qpprime_y_zero_transform_bypass_flag
    bits.U(1, 0);   // seq_scaling_matrix_present_flag
    bits.Ue(1);     // log2_max_frame_num_minus4 = 1 (5-bit frame_num, 0..31)
    bits.Ue(0);     // pic_order_cnt_type = 0
    bits.Ue(2);     // log2_max_pic_order_cnt_lsb_minus4 = 2 (6-bit poc_lsb, 0..63)
    bits.Ue(1);     // max_num_ref_frames = 1
    bits.U(1, 0);   // gaps_in_frame_num_value_allowed_flag
    bits.Ue(kRealWidth / 16 - 1);
    bits.Ue(kRealHeight / 16 - 1);
    bits.U(1, 1);   // frame_mbs_only_flag
    bits.U(1, 1);   // direct_8x8_inference_flag
    bits.U(1, 0);   // frame_cropping_flag (exact multiple of 16)
    bits.U(1, 1);   // vui_parameters_present_flag
    bits.U(4, 0);   // no aspect ratio, overscan, video signal, or chroma loc
    bits.U(1, 0);   // no timing_info
    bits.U(2, 0);   // no HRD
    bits.U(1, 0);   // no pic_struct
    bits.U(1, 1);   // bitstream_restriction_flag
    bits.U(1, 1);   // motion_vectors_over_pic_boundaries_flag
    bits.Ue(0);     // max_bytes_per_pic_denom
    bits.Ue(0);     // max_bits_per_mb_denom
    bits.Ue(16);    // log2_max_mv_length_horizontal
    bits.Ue(16);    // log2_max_mv_length_vertical
    bits.Ue(0);     // max_num_reorder_frames = 0
    bits.Ue(1);     // max_dec_frame_buffering = 1
    return bits.FinishRbsp(0x67);
}

inline std::string BuildPps() {
    H264Bits bits;
    bits.Ue(0);    // pic_parameter_set_id
    bits.Ue(0);    // seq_parameter_set_id
    bits.U(1, 0);  // entropy_coding_mode_flag = CAVLC
    bits.U(1, 0);  // bottom_field_pic_order_in_frame_present_flag
    bits.Ue(0);    // num_slice_groups_minus1
    bits.Ue(0);    // num_ref_idx_l0_default_active_minus1
    bits.Ue(0);    // num_ref_idx_l1_default_active_minus1
    bits.U(1, 0);  // weighted_pred_flag
    bits.U(2, 0);  // weighted_bipred_idc
    bits.Ue(0);    // pic_init_qp_minus26
    bits.Ue(0);    // pic_init_qs_minus26
    bits.Ue(0);    // chroma_qp_index_offset
    bits.U(1, 1);  // deblocking_filter_control_present_flag
    bits.U(1, 0);  // constrained_intra_pred_flag
    bits.U(1, 0);  // redundant_pic_cnt_present_flag
    return bits.FinishRbsp(0x68);
}

inline std::string BuildSlice(bool idr, uint32_t frame_num, uint32_t poc_lsb) {
    H264Bits bits;
    bits.Ue(0);             // first_mb_in_slice
    bits.Ue(idr ? 7 : 5);   // I (all-I) or P (all-P)
    bits.Ue(0);             // pic_parameter_set_id
    bits.U(5, frame_num);   // 5-bit frame_num
    if (idr)
        bits.Ue(0);         // idr_pic_id
    bits.U(6, poc_lsb);     // 6-bit poc_lsb
    if (!idr) {
        bits.U(1, 0);       // num_ref_idx_active_override_flag
        bits.U(1, 0);       // ref_pic_list_modification_flag_l0
    }
    bits.U(idr ? 2 : 1, 0);  // dec_ref_pic_marking
    bits.Ue(0);              // slice_qp_delta
    bits.Ue(1);              // disable_deblocking_filter_idc = 1
    if (idr) {
        for (int mb = 0; mb < kRealMbs; ++mb) {
            bits.Ue(25);  // I_PCM
            bits.Align();
            for (int sample = 0; sample < 256; ++sample)
                bits.U(8, 0x60);  // mid-dark luma
            for (int sample = 0; sample < 128; ++sample)
                bits.U(8, 0x80);  // neutral chroma
        }
    } else {
        bits.Ue(kRealMbs);  // mb_skip_run over the whole frame
    }
    return bits.FinishFramed(idr ? 0x65 : 0x41);
}

}  // namespace detail

inline bool WriteRealReplayMkv(const std::filesystem::path& path) {
    constexpr int64_t kDurationMs = 12000;
    constexpr int64_t kFrameMs = 50;  // 20 fps
    constexpr int kGopFrames = 20;    // 1 keyframe per second
    constexpr int kRate = 48000;
    constexpr int kAudioPacketMs = 20;  // 960 samples per packet

    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", path.string().c_str()) < 0 || format == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(format, [](AVFormatContext* context) {
        if (context->pb != nullptr)
            avio_closep(&context->pb);
        avformat_free_context(context);
    });

    const std::string sps = detail::BuildSps();
    const std::string pps = detail::BuildPps();
    std::string avcc = {1, 100, 0, 31, static_cast<char>(0xff), static_cast<char>(0xe1)};
    avcc += {static_cast<char>(sps.size() >> 8), static_cast<char>(sps.size())};
    avcc += sps;
    avcc += {1, static_cast<char>(pps.size() >> 8), static_cast<char>(pps.size())};
    avcc += pps;

    AVStream* video = avformat_new_stream(format, nullptr);
    if (video == nullptr)
        return false;
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_H264;
    video->codecpar->extradata =
        static_cast<uint8_t*>(av_mallocz(avcc.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (video->codecpar->extradata == nullptr)
        return false;
    std::memcpy(video->codecpar->extradata, avcc.data(), avcc.size());
    video->codecpar->extradata_size = static_cast<int>(avcc.size());
    video->codecpar->width = detail::kRealWidth;
    video->codecpar->height = detail::kRealHeight;
    video->codecpar->format = AV_PIX_FMT_YUV420P;
    video->time_base = AVRational{1, 1000};
    video->avg_frame_rate = AVRational{20, 1};

    const struct TrackCfg {
        int channels;
        double hz;
        const char* language;
    } audio_tracks[2] = {{1, 440.0, nullptr}, {2, 880.0, "eng"}};

    AVStream* audio_streams[2] = {nullptr, nullptr};
    for (int index = 0; index < 2; ++index) {
        AVStream* audio = avformat_new_stream(format, nullptr);
        if (audio == nullptr)
            return false;
        audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        audio->codecpar->sample_rate = kRate;
        audio->codecpar->format = AV_SAMPLE_FMT_S16;
        av_channel_layout_default(&audio->codecpar->ch_layout, audio_tracks[index].channels);
        audio->time_base = AVRational{1, kRate};
        if (audio_tracks[index].language != nullptr)
            av_dict_set(&audio->metadata, "language", audio_tracks[index].language, 0);
        audio_streams[index] = audio;
    }

    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(format, nullptr) < 0)
        return false;

    const std::string idr_bytes = detail::BuildSlice(true, 0, 0);
    constexpr double kTwoPi = 6.283185307179586476925286766559;
    int64_t next_audio_ms = 0;
    const int64_t total_frames = kDurationMs / kFrameMs;
    for (int64_t frame = 0; frame < total_frames; ++frame) {
        const int64_t pts_ms = frame * kFrameMs;
        const uint32_t gop_pos = static_cast<uint32_t>(frame % kGopFrames);
        const bool is_idr = gop_pos == 0;
        const std::string slice = is_idr ? idr_bytes : detail::BuildSlice(false, gop_pos, gop_pos * 2);
        AVPacket* pkt = av_packet_alloc();
        if (pkt == nullptr || av_new_packet(pkt, static_cast<int>(slice.size())) < 0) {
            av_packet_free(&pkt);
            return false;
        }
        std::memcpy(pkt->data, slice.data(), slice.size());
        pkt->stream_index = video->index;
        pkt->pts = av_rescale_q(pts_ms, AVRational{1, 1000}, video->time_base);
        pkt->dts = pkt->pts;
        pkt->duration = av_rescale_q(kFrameMs, AVRational{1, 1000}, video->time_base);
        pkt->flags = is_idr ? AV_PKT_FLAG_KEY : 0;
        const int written = av_interleaved_write_frame(format, pkt);
        av_packet_free(&pkt);
        if (written < 0)
            return false;

        while (next_audio_ms < pts_ms + kFrameMs && next_audio_ms < kDurationMs) {
            const int samples = kRate * kAudioPacketMs / 1000;
            const int64_t first_sample = next_audio_ms * (kRate / 1000);
            for (int track = 0; track < 2; ++track) {
                const int channels = audio_tracks[track].channels;
                AVPacket* apkt = av_packet_alloc();
                if (apkt == nullptr || av_new_packet(apkt, samples * channels * 2) < 0) {
                    av_packet_free(&apkt);
                    return false;
                }
                auto* out = reinterpret_cast<int16_t*>(apkt->data);
                for (int sample = 0; sample < samples; ++sample) {
                    const double phase = kTwoPi * audio_tracks[track].hz *
                                         static_cast<double>(first_sample + sample) / static_cast<double>(kRate);
                    const auto value = static_cast<int16_t>(std::lround(0.25 * std::sin(phase) * 32767.0));
                    for (int ch = 0; ch < channels; ++ch)
                        out[sample * channels + ch] = value;
                }
                apkt->stream_index = audio_streams[track]->index;
                apkt->pts = av_rescale_q(first_sample, AVRational{1, kRate}, audio_streams[track]->time_base);
                apkt->dts = apkt->pts;
                apkt->duration = av_rescale_q(samples, AVRational{1, kRate}, audio_streams[track]->time_base);
                const int awritten = av_interleaved_write_frame(format, apkt);
                av_packet_free(&apkt);
                if (awritten < 0)
                    return false;
            }
            next_audio_ms += kAudioPacketMs;
        }
    }
    return av_write_trailer(format) >= 0;
}

}  // namespace ce::test_webui_library_browser

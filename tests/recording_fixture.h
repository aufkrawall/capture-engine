// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Recordings for the muxing and recovery tests: tracks encoded with this build's software encoders, written the way a
// recording writes them, finished normally or left the way a crash leaves them, and read back.
#pragma once

#include "mediaengine/mux/crash_safe_muxing.h"
#include "mediaengine/mux/matroska_timing.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
}

namespace ce::test::recording {

inline constexpr int kSampleRate = 48000;
inline constexpr uint32_t kEndTrimSamples = 300;  // cut off the last audio packet, the way a recording ends every track

struct PacketDeleter {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
struct CodecDeleter {
    void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct FrameDeleter {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

inline std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

struct TrackSpec {
    const char* encoder;
    double seconds;
};

struct EncodedTrack {
    std::vector<PacketPtr> packets;  // in the encoder's time base
    AVRational timeBase{1, 1};       // the encoder's; the muxer may pick another at write_header
    AVStream* stream = nullptr;
};

// Encodes `seconds` of silence (audio) or gray frames (video) and keeps the packets.
inline bool EncodeTrack(AVFormatContext* format, const TrackSpec& spec, EncodedTrack* out, std::string* skipReason) {
    const AVCodec* codec = avcodec_find_encoder_by_name(spec.encoder);
    if (!codec) {
        *skipReason = std::string(spec.encoder) + " is not in this FFmpeg build";
        return false;
    }
    std::unique_ptr<AVCodecContext, CodecDeleter> context(avcodec_alloc_context3(codec));
    const bool video = codec->type == AVMEDIA_TYPE_VIDEO;
    int frameSamples = 0;
    if (video) {
        context->width = 64;
        context->height = 64;
        context->pix_fmt = AV_PIX_FMT_YUV420P;
        context->time_base = AVRational{1, 30};
        context->framerate = AVRational{30, 1};
        context->gop_size = 30;
        av_opt_set(context->priv_data, "preset", "12", 0);
    } else {
        context->sample_rate = kSampleRate;
        av_channel_layout_default(&context->ch_layout, 2);
        const void* formats = nullptr;
        int count = 0;
        if (avcodec_get_supported_config(context.get(), codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &formats, &count) >=
                0 &&
            formats && count > 0)
            context->sample_fmt = static_cast<const AVSampleFormat*>(formats)[0];
        else
            context->sample_fmt = AV_SAMPLE_FMT_S16;
        context->time_base = AVRational{1, kSampleRate};
    }
    if (format->oformat->flags & AVFMT_GLOBALHEADER)
        context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(context.get(), codec, nullptr) < 0) {
        *skipReason = std::string(spec.encoder) + " cannot open";
        return false;
    }
    AVStream* stream = avformat_new_stream(format, nullptr);
    avcodec_parameters_from_context(stream->codecpar, context.get());
    stream->time_base = context->time_base;
    out->stream = stream;
    out->timeBase = context->time_base;
    if (!video)
        frameSamples = context->frame_size > 0 ? context->frame_size : 1024;
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    const int64_t total = video ? static_cast<int64_t>(spec.seconds * 30.0)
                                : static_cast<int64_t>(spec.seconds * kSampleRate) / frameSamples;
    PacketPtr packet(av_packet_alloc());
    auto drain = [&]() {
        while (avcodec_receive_packet(context.get(), packet.get()) >= 0) {
            packet->stream_index = stream->index;
            out->packets.emplace_back(av_packet_clone(packet.get()));
            av_packet_unref(packet.get());
        }
    };
    for (int64_t i = 0; i < total; ++i) {
        av_frame_unref(frame.get());
        if (video) {
            frame->format = context->pix_fmt;
            frame->width = context->width;
            frame->height = context->height;
            frame->pts = i;
        } else {
            frame->format = context->sample_fmt;
            av_channel_layout_copy(&frame->ch_layout, &context->ch_layout);
            frame->sample_rate = kSampleRate;
            frame->nb_samples = frameSamples;
            frame->pts = i * frameSamples;
        }
        if (av_frame_get_buffer(frame.get(), 0) < 0)
            return false;
        if (video) {
            for (int plane = 0; plane < 3; ++plane)
                memset(frame->data[plane], 128, static_cast<size_t>(frame->linesize[plane]) * (plane ? 32 : 64));
        } else {
            av_samples_set_silence(frame->extended_data, 0, frameSamples, frame->ch_layout.nb_channels,
                                   static_cast<AVSampleFormat>(frame->format));
        }
        if (avcodec_send_frame(context.get(), frame.get()) < 0)
            return false;
        drain();
    }
    avcodec_send_frame(context.get(), nullptr);
    drain();
    return !out->packets.empty();
}

// Finishes an audio track the way CE's audio encoder does: every PCM packet states its length, and the last packet of
// another codec states the samples to cut, on top of what the codec already cuts.
inline void FinishAudioTrack(EncodedTrack* track) {
    const AVCodecParameters* parameters = track->stream->codecpar;
    if (track->packets.empty())
        return;
    if (parameters->frame_size <= 0) {
        const int bytesPerFrame = av_get_bits_per_sample(parameters->codec_id) / 8 * parameters->ch_layout.nb_channels;
        for (PacketPtr& packet : track->packets)
            packet->duration = packet->size / bytesPerFrame;
        return;
    }
    AVPacket* last = track->packets.back().get();
    size_t size = 0;
    uint8_t* side = av_packet_get_side_data(last, AV_PKT_DATA_SKIP_SAMPLES, &size);
    if (!side || size < 10) {
        side = av_packet_new_side_data(last, AV_PKT_DATA_SKIP_SAMPLES, 10);
        std::memset(side, 0, 10);
    }
    AV_WL32(side + 4, AV_RL32(side + 4) + kEndTrimSamples);
}

// Every track's packets in the order a recording hands them to the muxer, in the time bases the muxer chose at
// write_header. The packets stay owned by `tracks`.
inline std::vector<AVPacket*> InterleaveForMuxer(std::vector<EncodedTrack>& tracks) {
    std::vector<std::pair<int64_t, AVPacket*>> order;
    for (EncodedTrack& track : tracks) {
        for (PacketPtr& packet : track.packets) {
            av_packet_rescale_ts(packet.get(), track.timeBase, track.stream->time_base);
            order.emplace_back(av_rescale_q(packet->dts, track.stream->time_base, AVRational{1, 1000000}),
                               packet.get());
        }
    }
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<AVPacket*> packets;
    packets.reserve(order.size());
    for (const auto& entry : order)
        packets.push_back(entry.second);
    return packets;
}

// Writes the tracks interleaved with the crash-safe options, then closes without a trailer (a crash).
inline bool WriteCrashedRecording(const std::filesystem::path& path, const char* muxer, ce::config::Mp4Mode mode,
                                  const std::vector<TrackSpec>& specs, std::string* skipReason) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, muxer, Utf8(path).c_str()) < 0)
        return false;
    std::vector<EncodedTrack> tracks(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        if (!EncodeTrack(format, specs[i], &tracks[i], skipReason)) {
            avformat_free_context(format);
            return false;
        }
    }
    ce::media::RequireMicrosecondMatroskaTimestampPrecision(format);
    ce::media::ApplyCrashSafeMuxing(format, mode);
    if (avio_open(&format->pb, Utf8(path).c_str(), AVIO_FLAG_WRITE) < 0 || avformat_write_header(format, nullptr) < 0) {
        avformat_free_context(format);
        return false;
    }
    for (AVPacket* packet : InterleaveForMuxer(tracks))
        av_write_frame(format, packet);
    avio_flush(format->pb);
    avio_closep(&format->pb);  // no trailer: the open cluster/fragment is lost, as in a crash
    avformat_free_context(format);
    return true;
}

struct TrackEnd {
    bool video = false;
    int64_t endUs = 0;       // video, and audio in microseconds
    int64_t endSamples = 0;  // audio: the last sample a decoder outputs
    std::string last;        // the last packet, for failure messages
};

// Where every track of `path` ends, with each audio packet's end trim applied (what a decoder outputs).
inline std::vector<TrackEnd> TrackEnds(const std::filesystem::path& path, int64_t* durationUs, bool* seekable) {
    AVFormatContext* input = nullptr;
    std::vector<TrackEnd> ends;
    if (avformat_open_input(&input, Utf8(path).c_str(), nullptr, nullptr) < 0)
        return ends;
    avformat_find_stream_info(input, nullptr);
    *durationUs = input->duration;
    ends.resize(input->nb_streams);
    for (unsigned i = 0; i < input->nb_streams; ++i)
        ends[i].video = input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    PacketPtr packet(av_packet_alloc());
    while (av_read_frame(input, packet.get()) >= 0) {
        const AVStream* stream = input->streams[packet->stream_index];
        const int64_t start = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        TrackEnd& end = ends[packet->stream_index];
        if (end.video) {
            int64_t duration = packet->duration;
            if (duration <= 0 && stream->avg_frame_rate.num > 0)
                duration = av_rescale_q(1, av_inv_q(stream->avg_frame_rate), stream->time_base);
            end.endUs = std::max(end.endUs, av_rescale_q(start + duration, stream->time_base, AVRational{1, 1000000}));
        } else {
            const int64_t startSamples = av_rescale_q(start, stream->time_base, AVRational{1, kSampleRate});
            int64_t samples = av_rescale_q(packet->duration, stream->time_base, AVRational{1, kSampleRate});
            if (stream->codecpar->block_align > 0 && stream->codecpar->codec_id == AV_CODEC_ID_PCM_S16LE)
                samples = packet->size / stream->codecpar->block_align;
            size_t size = 0;
            const uint8_t* skip = av_packet_get_side_data(packet.get(), AV_PKT_DATA_SKIP_SAMPLES, &size);
            if (skip && size >= 10)
                samples -= AV_RL32(skip + 4);
            end.endSamples = std::max(end.endSamples, startSamples + samples);
            end.endUs = av_rescale(end.endSamples, 1000000, kSampleRate);
            end.last = "start=" + std::to_string(startSamples) + " duration=" + std::to_string(packet->duration) +
                       " samples=" + std::to_string(samples) +
                       " skip=" + std::to_string(skip && size >= 10 ? AV_RL32(skip + 4) : 0);
        }
        av_packet_unref(packet.get());
    }
    *seekable = av_seek_frame(input, -1, 0, AVSEEK_FLAG_BACKWARD) >= 0;
    avformat_close_input(&input);
    return ends;
}

using Bytes = std::vector<uint8_t>;

inline Bytes ReadBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// The boxes an mp4/mov file consists of; the last one may claim more than the file holds.
struct Box {
    std::string type;
    uint64_t offset = 0;
    uint64_t size = 0;
};

inline std::vector<Box> TopLevelBoxes(const Bytes& file) {
    std::vector<Box> boxes;
    uint64_t offset = 0;
    while (offset + 8 <= file.size()) {
        uint64_t size = AV_RB32(file.data() + offset);
        const std::string type(reinterpret_cast<const char*>(file.data() + offset + 4), 4);
        if (size == 1 && offset + 16 <= file.size())
            size = AV_RB64(file.data() + offset + 8);
        if (size < 8)
            break;
        boxes.push_back({type, offset, size});
        offset += size;
    }
    return boxes;
}

// "ftyp free mdat moov"
inline std::string BoxTypes(const Bytes& file) {
    std::string types;
    for (const Box& box : TopLevelBoxes(file))
        types += (types.empty() ? "" : " ") + box.type;
    return types;
}

}  // namespace ce::test::recording

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The synthetic recording the segmenter's rows are written over: one track spec, the codec configurations the muxers
// need to write a stream a re-mux can copy, and the writer that turns them into a real container. It lives beside the
// rows rather than inside them (tests/test_webui_agent_media_segment.cpp) because that unit is at the file-size ceiling
// and the fixture is the half a second reader could use without changing a line of it.

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

// The FFmpeg headers this build ships carry no extern "C" guard of their own, so the fixtures wrap them the way the
// mediaengine units do.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

// One synthetic track: enough of a codec configuration for the muxer to write a stream a re-mux can copy. A PCM track
// carries `pcm_bits` and real samples instead, because the transcode rows need a track a decoder can actually read - and
// the encoder's job is then measured rather than assumed.
struct TrackSpec {
    AVMediaType type = AVMEDIA_TYPE_VIDEO;
    AVCodecID codec = AV_CODEC_ID_H264;
    int width = 0;
    int height = 0;
    int sample_rate = 0;
    int channels = 2;
    int pcm_bits = 0;
    int64_t duration_ms = 0;
    // Where this track's own first packet sits on the file's timeline. A track that begins after a slice ends holds no
    // packet the segmenter ever reads, which is the shape a track that contributes nothing to a piece has.
    int64_t start_ms = 0;
    const uint8_t* extradata = nullptr;
    int extradata_size = 0;
};

// An AVC decoder configuration record holding one SPS and one PPS: what the MP4 muxer writes as its `avcC` box. It is
// never decoded by anything here, and the muxer needs it to write a stream the copy can carry.
constexpr uint8_t kAvcConfig[] = {0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64,
                                  0x00, 0x1f, 0x01, 0x00, 0x04, 0x68, 0xee, 0x3c, 0x80};
// An AudioSpecificConfig: AAC-LC, 48 kHz, stereo.
constexpr uint8_t kAacConfig[] = {0x12, 0x10};
// An OpusHead: version 1, two channels, a 0x3800 pre-skip, 48 kHz input, no gain, mapping family 0. The muxer needs it to
// write a track at all, and the segment's copy carries it through into the MP4's `dOps` box.
constexpr uint8_t kOpusHead[] = {0x4f, 0x70, 0x75, 0x73, 0x48, 0x65, 0x61, 0x64, 0x01, 0x02,
                                 0x00, 0x38, 0x80, 0xbb, 0x00, 0x00, 0x00, 0x00, 0x00};
// A FLAC STREAMINFO: 4096-sample blocks, 48 kHz, two channels, 16 bits, no frames and no MD5. Matroska carries it as the
// track's codec private data, and an MP4 muxer writes it back out as the `dfLa` box.
constexpr uint8_t kFlacStreamInfo[] = {0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0xb8,
                                       0x02, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

TrackSpec Video(int width, int height, int64_t duration_ms) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_VIDEO;
    spec.codec = AV_CODEC_ID_H264;
    spec.width = width;
    spec.height = height;
    spec.duration_ms = duration_ms;
    spec.extradata = kAvcConfig;
    spec.extradata_size = sizeof(kAvcConfig);
    return spec;
}

TrackSpec Audio(int sample_rate, int64_t duration_ms) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_AUDIO;
    spec.codec = AV_CODEC_ID_AAC;
    spec.sample_rate = sample_rate;
    spec.duration_ms = duration_ms;
    spec.extradata = kAacConfig;
    spec.extradata_size = sizeof(kAacConfig);
    return spec;
}

// A PCM track: the one audio codec whose packets carry the samples themselves, so the segmenter's decoder and encoder are
// driven over real audio rather than over bytes nothing can decode.
TrackSpec Pcm(int sample_rate, int64_t duration_ms, int channels = 2) {
    TrackSpec spec;
    spec.type = AVMEDIA_TYPE_AUDIO;
    spec.codec = AV_CODEC_ID_PCM_S16LE;
    spec.sample_rate = sample_rate;
    spec.channels = channels;
    spec.pcm_bits = 16;
    spec.duration_ms = duration_ms;
    return spec;
}

// One second of a tone, sampled at `rate` and interleaved: distinct amplitudes, so a resampler that dropped or repeated a
// block would change what a decoder reads back.
void FillPcm(uint8_t* bytes, int samples, int channels) {
    auto* values = reinterpret_cast<int16_t*>(bytes);
    for (int sample = 0; sample < samples; ++sample) {
        const auto value = static_cast<int16_t>((sample % 480) * 60 - 14400);
        for (int channel = 0; channel < channels; ++channel)
            values[sample * channels + channel] = value;
    }
}

// Four packets per track, each a quarter of the span and every second one a keyframe, so a segment boundary can land on
// a keyframe and the segmenter has something to seek to. The mirror of the probe's fixture writer, kept here because
// this body reads packets where the probe reads a header: the two would drift the moment one fixture changed shape.
bool WriteSyntheticMedia(const std::filesystem::path& path, const char* muxer, const std::vector<TrackSpec>& specs,
                         std::string& failure) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, muxer, path.string().c_str()) < 0 || format == nullptr) {
        failure = "avformat_alloc_output_context2";
        return false;
    }
    std::vector<AVStream*> streams;
    for (const TrackSpec& spec : specs) {
        AVStream* stream = avformat_new_stream(format, nullptr);
        if (stream == nullptr) {
            failure = "avformat_new_stream";
            avformat_free_context(format);
            return false;
        }
        stream->codecpar->codec_type = spec.type;
        stream->codecpar->codec_id = spec.codec;
        if (spec.extradata_size > 0) {
            const size_t padding = static_cast<size_t>(spec.extradata_size) + AV_INPUT_BUFFER_PADDING_SIZE;
            stream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(padding));
            if (stream->codecpar->extradata == nullptr) {
                failure = "extradata";
                avformat_free_context(format);
                return false;
            }
            std::memcpy(stream->codecpar->extradata, spec.extradata, static_cast<size_t>(spec.extradata_size));
            stream->codecpar->extradata_size = spec.extradata_size;
        }
        if (spec.type == AVMEDIA_TYPE_VIDEO) {
            stream->codecpar->width = spec.width;
            stream->codecpar->height = spec.height;
            stream->codecpar->format = AV_PIX_FMT_YUV420P;
            stream->time_base = AVRational{1, 1000};
        } else {
            stream->codecpar->sample_rate = spec.sample_rate;
            stream->codecpar->frame_size = 1024;
            // A PCM track's packets are the samples themselves, so its parameters say what they really are; a compressed
            // track only needs a format the muxer accepts.
            stream->codecpar->format = spec.pcm_bits == 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_FLTP;
            av_channel_layout_default(&stream->codecpar->ch_layout, spec.channels);
            stream->time_base = AVRational{1, spec.sample_rate};
        }
        streams.push_back(stream);
    }
    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 || format->pb == nullptr) {
        failure = "avio_open";
        avformat_free_context(format);
        return false;
    }
    if (avformat_write_header(format, nullptr) < 0) {
        failure = "avformat_write_header";
        avio_closep(&format->pb);
        avformat_free_context(format);
        return false;
    }
    constexpr int kParts = 4;
    for (size_t index = 0; index < streams.size(); ++index) {
        AVStream* stream = streams[index];
        const int64_t span = av_rescale(specs[index].duration_ms, stream->time_base.den, 1000);
        const int64_t offset = av_rescale(specs[index].start_ms, stream->time_base.den, 1000);
        const int64_t part = span / kParts;
        for (int piece = 0; piece < kParts; ++piece) {
            const int64_t duration = piece + 1 == kParts ? span - part * piece : part;
            // A PCM packet carries the samples its duration names, which is what gives the transcode rows a track whose
            // audio a decoder and an encoder can be held to. Every other track only needs bytes for the muxer to frame.
            // The duration is in the stream's *current* time base: the muxer rewrites it to its own during the header
            // write, so the sample count is converted rather than assumed to be in 1/sample_rate.
            const int64_t samples =
                av_rescale_q(duration, stream->time_base, AVRational{1, specs[index].sample_rate});
            const int bytes = specs[index].pcm_bits > 0
                                  ? static_cast<int>(samples * specs[index].channels * (specs[index].pcm_bits / 8))
                                  : 64;
            AVPacket* packet = av_packet_alloc();
            if (packet == nullptr || av_new_packet(packet, bytes) < 0) {
                failure = "av_new_packet";
                av_packet_free(&packet);
                avio_closep(&format->pb);
                avformat_free_context(format);
                return false;
            }
            if (specs[index].pcm_bits > 0)
                FillPcm(packet->data, static_cast<int>(samples), specs[index].channels);
            else
                std::memset(packet->data, 0x5a, static_cast<size_t>(bytes));
            packet->stream_index = stream->index;
            packet->pts = offset + part * piece;
            packet->dts = packet->pts;
            packet->duration = duration;
            packet->flags = piece % 2 == 0 ? AV_PKT_FLAG_KEY : 0;
            const int written = av_interleaved_write_frame(format, packet);
            av_packet_free(&packet);
            if (written < 0) {
                failure = "av_interleaved_write_frame";
                avio_closep(&format->pb);
                avformat_free_context(format);
                return false;
            }
        }
    }
    if (av_write_trailer(format) < 0) {
        failure = "av_write_trailer";
        avio_closep(&format->pb);
        avformat_free_context(format);
        return false;
    }
    avio_closep(&format->pb);
    avformat_free_context(format);
    return true;
}

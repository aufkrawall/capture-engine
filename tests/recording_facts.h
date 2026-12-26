// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// What a reader learns from a recording, in a form two files can be compared by: tracks, every packet, decoded audio.
#pragma once

#include "tests/recording_fixture.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/samplefmt.h>
}

namespace ce::test::recording {

inline uint64_t Hash(const uint8_t* data, size_t size) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}

struct TrackFacts {
    std::string summary;               // codec, time base, start, length, frame count
    std::vector<std::string> packets;  // timestamps, flags, bytes and trims, in file order of the track
    int64_t decodedSamples = 0;
    uint64_t decodedHash = 14695981039346656037ull;
    bool operator==(const TrackFacts&) const = default;
};

struct FileFacts {
    std::vector<TrackFacts> tracks;
};

inline void DecodeAudio(AVCodecContext* decoder, const AVPacket* packet, TrackFacts* facts) {
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    if (avcodec_send_packet(decoder, packet) < 0)
        return;
    while (avcodec_receive_frame(decoder, frame.get()) >= 0) {
        facts->decodedSamples += frame->nb_samples;
        const auto sample = static_cast<AVSampleFormat>(frame->format);
        const bool planar = av_sample_fmt_is_planar(sample) != 0;
        const size_t bytes = static_cast<size_t>(frame->nb_samples) * av_get_bytes_per_sample(sample) *
                             (planar ? 1 : frame->ch_layout.nb_channels);
        for (int plane = 0; plane < (planar ? frame->ch_layout.nb_channels : 1); ++plane)
            facts->decodedHash ^= Hash(frame->extended_data[plane], bytes) * 31;
        av_frame_unref(frame.get());
    }
}

// Everything a reader learns from the file: no stream probing, so only what its boxes say.
inline FileFacts ReadFacts(const std::filesystem::path& path) {
    FileFacts facts;
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, Utf8(path).c_str(), nullptr, nullptr) < 0)
        return facts;
    facts.tracks.resize(input->nb_streams);
    std::vector<std::unique_ptr<AVCodecContext, CodecDeleter>> decoders(input->nb_streams);
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVStream* stream = input->streams[i];
        facts.tracks[i].summary = std::string(avcodec_get_name(stream->codecpar->codec_id)) +
                                  " tb=" + std::to_string(stream->time_base.num) + "/" +
                                  std::to_string(stream->time_base.den) + " start=" +
                                  std::to_string(stream->start_time) + " length=" + std::to_string(stream->duration) +
                                  " frames=" + std::to_string(stream->nb_frames) +
                                  " padding=" + std::to_string(stream->codecpar->initial_padding);
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || !codec)
            continue;
        decoders[i].reset(avcodec_alloc_context3(codec));
        avcodec_parameters_to_context(decoders[i].get(), stream->codecpar);
        decoders[i]->pkt_timebase = stream->time_base;
        if (avcodec_open2(decoders[i].get(), codec, nullptr) < 0)
            decoders[i].reset();
    }
    PacketPtr packet(av_packet_alloc());
    while (av_read_frame(input, packet.get()) >= 0) {
        TrackFacts& track = facts.tracks[static_cast<size_t>(packet->stream_index)];
        size_t size = 0;
        const uint8_t* skip = av_packet_get_side_data(packet.get(), AV_PKT_DATA_SKIP_SAMPLES, &size);
        track.packets.push_back("pts=" + std::to_string(packet->pts) + " dts=" + std::to_string(packet->dts) +
                                " duration=" + std::to_string(packet->duration) +
                                " flags=" + std::to_string(packet->flags) + " bytes=" + std::to_string(packet->size) +
                                " hash=" + std::to_string(Hash(packet->data, static_cast<size_t>(packet->size))) +
                                (skip && size >= 10 ? " skip=" + std::to_string(AV_RL32(skip)) + "/" +
                                                          std::to_string(AV_RL32(skip + 4))
                                                    : ""));
        if (AVCodecContext* decoder = decoders[static_cast<size_t>(packet->stream_index)].get())
            DecodeAudio(decoder, packet.get(), &track);
        av_packet_unref(packet.get());
    }
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        if (decoders[i])
            DecodeAudio(decoders[i].get(), nullptr, &facts.tracks[i]);
    }
    avformat_close_input(&input);
    return facts;
}

inline void ExpectSameTracks(const FileFacts& actual, const FileFacts& expected) {
    ASSERT_EQ(actual.tracks.size(), expected.tracks.size());
    for (size_t i = 0; i < expected.tracks.size(); ++i) {
        SCOPED_TRACE("track " + std::to_string(i) + ": " + expected.tracks[i].summary);
        EXPECT_EQ(actual.tracks[i].summary, expected.tracks[i].summary);
        EXPECT_EQ(actual.tracks[i].decodedSamples, expected.tracks[i].decodedSamples);
        EXPECT_EQ(actual.tracks[i].decodedHash, expected.tracks[i].decodedHash);
        ASSERT_EQ(actual.tracks[i].packets.size(), expected.tracks[i].packets.size());
        for (size_t p = 0; p < expected.tracks[i].packets.size(); ++p)
            ASSERT_EQ(actual.tracks[i].packets[p], expected.tracks[i].packets[p]) << "packet " << p;
    }
}

}  // namespace ce::test::recording

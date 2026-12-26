// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Real FFmpeg end-to-end replay saves: encoded video plus the project's own AudioEncoder packets go through the ring,
// a clip is written to .mkv/.mp4/.mov, and every track is demuxed and decoded again. The assertions are the ones the
// project invariant is stated in: the clip opens on a keyframe, the video ends where the buffer says, and every audio
// track decodes to the same exact sample count.

#include <gtest/gtest.h>

#include "mediaengine/audio/audio_encoder.h"
#include "mediaengine/mux/replay_buffer_internal.h"
#include "scoped_test_directory.h"
#include "tests/recording_fixture.h"

#include <mmreg.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace {

namespace fs = std::filesystem;

constexpr int kFps = 30;
constexpr int kSampleRate = 48000;
constexpr int kGopFrames = 30;
constexpr int64_t kMicrosPerSecond = 1000000;

struct PacketDeleter {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct FormatDeleter {
    void operator()(AVFormatContext* context) const {
        if (context)
            avformat_free_context(context);
    }
};
using FormatPtr = std::unique_ptr<AVFormatContext, FormatDeleter>;

// A template stream description only: the muxer context is never opened, it just gives the streams a well-formed home
// (avformat_new_stream() expects an output format).
FormatPtr NewTemplateContext() {
    AVFormatContext* raw = nullptr;
    if (avformat_alloc_output_context2(&raw, nullptr, "matroska", nullptr) < 0 || !raw)
        return FormatPtr(nullptr);
    return FormatPtr(raw);
}

struct CodecDeleter {
    void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
using CodecPtr = std::unique_ptr<AVCodecContext, CodecDeleter>;

struct FrameDeleter {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

std::string Utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

int64_t ToUs(int64_t value, AVRational timeBase) {
    return av_rescale_q(value, timeBase, AVRational{1, AV_TIME_BASE});
}

std::vector<float> MakeDeterministicSignal(int samples) {
    std::vector<float> signal(static_cast<size_t>(samples) * 2u);
    uint32_t noiseState = 0x12345678u;
    for (int sample = 0; sample < samples; ++sample) {
        noiseState = noiseState * 1664525u + 1013904223u;
        const float noise = (static_cast<float>((noiseState >> 8) & 0xffffu) / 32767.5f) - 1.0f;
        const double time = static_cast<double>(sample) / kSampleRate;
        const float value = static_cast<float>(0.22 * std::sin(2.0 * 3.141592653589793 * 437.0 * time) +
                                               0.11 * std::sin(2.0 * 3.141592653589793 * 1231.0 * time) +
                                               0.025 * noise);
        signal[static_cast<size_t>(sample) * 2] = value;
        signal[static_cast<size_t>(sample) * 2 + 1] = value;
    }
    return signal;
}

// One encoded track of the fixture: its template stream and the packets in the stream's time base.
struct EncodedTrack {
    std::string codec;
    std::unique_ptr<AudioEncoder> encoder;
    std::vector<PacketPtr> packets;
    int streamIndex = -1;
};

struct Recording {
    FormatPtr context;
    CodecPtr videoEncoder;
    int videoStream = -1;
    std::vector<PacketPtr> videoPackets;
    std::vector<std::unique_ptr<EncodedTrack>> audioTracks;
};

const char* PickVideoEncoder(const char* container) {
    const bool isMov = container && std::string(container) == "mov";
    // FFmpeg's mov muxer rejects AV1 ("av1 only supported in MP4 and AVIF"), so prefer an H.264/MPEG-4 encoder for
    // MOV before falling back to libsvtav1. Windows MediaFoundation's software H.264 MFT (h264_mf, hw_encoding=0) is
    // built into Windows and compiled into this FFmpeg tree.
    const std::initializer_list<const char*> candidates =
        isMov ? std::initializer_list<const char*>{"mpeg4", "libx264", "h264_mf", "libsvtav1"}
              : std::initializer_list<const char*>{"mpeg4", "libx264", "libsvtav1", "h264_mf"};
    for (const char* name : candidates) {
        if (avcodec_find_encoder_by_name(name))
            return name;
    }
    return nullptr;
}

bool EncodeVideo(Recording* recording, double seconds, const char* container = "mkv") {
    const char* name = PickVideoEncoder(container);
    if (!name)
        return false;
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    recording->videoEncoder.reset(avcodec_alloc_context3(codec));
    AVCodecContext* encoder = recording->videoEncoder.get();
    if (!encoder)
        return false;
    const bool isMf = std::string(name) == "h264_mf";
    encoder->width = isMf ? 128 : 64;
    encoder->height = isMf ? 128 : 64;
    encoder->pix_fmt = isMf ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    encoder->time_base = AVRational{1, kFps};
    encoder->framerate = AVRational{kFps, 1};
    encoder->gop_size = kGopFrames;
    encoder->max_b_frames = 0;
    // A muxed track carries its codec configuration out of band. Matroska refuses an AV1 track without the av1C, so
    // ask the encoder for extradata instead of relying on the in-band sequence header of a raw stream.
    encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (std::string(name) == "libsvtav1")
        av_opt_set(encoder->priv_data, "preset", "12", 0);
    if (isMf) {
        av_opt_set(encoder->priv_data, "hw_encoding", "0", 0);
        encoder->bit_rate = 500000;
    }
    if (avcodec_open2(encoder, codec, nullptr) < 0)
        return false;

    AVStream* stream = avformat_new_stream(recording->context.get(), nullptr);
    if (!stream || avcodec_parameters_from_context(stream->codecpar, encoder) < 0)
        return false;
    stream->time_base = AVRational{1, kFps};
    stream->avg_frame_rate = AVRational{kFps, 1};
    recording->videoStream = stream->index;

    FramePtr frame(av_frame_alloc());
    PacketPtr packet(av_packet_alloc());
    if (!frame || !packet)
        return false;
    const int total = static_cast<int>(seconds * kFps);
    const int planeCount = isMf ? 2 : 3;
    for (int index = 0; index < total; ++index) {
        av_frame_unref(frame.get());
        frame->format = encoder->pix_fmt;
        frame->width = encoder->width;
        frame->height = encoder->height;
        frame->pts = index;
        if (av_frame_get_buffer(frame.get(), 0) < 0)
            return false;
        for (int plane = 0; plane < planeCount; ++plane) {
            const int rows = plane == 0 ? encoder->height : (encoder->height / 2);
            std::memset(frame->data[plane], 128, static_cast<size_t>(frame->linesize[plane]) * rows);
        }
        if (avcodec_send_frame(encoder, frame.get()) < 0)
            return false;
        while (avcodec_receive_packet(encoder, packet.get()) >= 0) {
            PacketPtr copy(av_packet_clone(packet.get()));
            av_packet_unref(packet.get());
            if (!copy)
                return false;
            av_packet_rescale_ts(copy.get(), encoder->time_base, stream->time_base);
            copy->stream_index = recording->videoStream;
            recording->videoPackets.push_back(std::move(copy));
        }
    }
    if (avcodec_send_frame(encoder, nullptr) < 0)
        return false;
    while (avcodec_receive_packet(encoder, packet.get()) >= 0) {
        PacketPtr copy(av_packet_clone(packet.get()));
        av_packet_unref(packet.get());
        if (!copy)
            return false;
        av_packet_rescale_ts(copy.get(), encoder->time_base, stream->time_base);
        copy->stream_index = recording->videoStream;
        recording->videoPackets.push_back(std::move(copy));
    }
    // AV1 encoders only publish their codec configuration once the first frame has been encoded, so the parameters
    // copied before encoding carry no extradata. The replay buffer describes its streams from this one and a Matroska
    // AV1 track without an av1C is refused, so take the parameters again now that they are complete.
    if (avcodec_parameters_from_context(stream->codecpar, encoder) < 0)
        return false;
    stream->time_base = AVRational{1, kFps};
    stream->avg_frame_rate = AVRational{kFps, 1};
    return !recording->videoPackets.empty();
}

bool EncodeAudioTrack(Recording* recording, const std::string& codecName, const std::vector<float>& signal,
                      double seconds) {
    auto track = std::make_unique<EncodedTrack>();
    track->codec = codecName;
    track->encoder = std::make_unique<AudioEncoder>();
    EncodedTrack* stable = track.get();
    AudioConfig config;
    config.enabled = true;
    config.codec = codecName;
    config.bitrate = 192;
    config.sampleRate = std::to_string(kSampleRate);
    config.bitDepth = "24";
    config.outputChannels = 2;
    config.outputChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    if (!track->encoder->Init(config, [stable](AVPacket* packet) {
            AVPacket* copy = av_packet_clone(packet);
            if (copy)
                stable->packets.emplace_back(copy);
        }))
        return false;

    AVStream* stream = avformat_new_stream(recording->context.get(), nullptr);
    if (!stream || avcodec_parameters_from_context(stream->codecpar, track->encoder->GetCodecContext()) < 0)
        return false;
    stream->time_base = AVRational{1, kSampleRate};
    track->streamIndex = stream->index;
    track->encoder->SetStreamIndex(stream->index);
    if (!track->encoder->ResetForRecordingStart(0, 1))
        return false;
    const AudioEncoder::EncodeResult result = track->encoder->EncodeSamples(
        reinterpret_cast<const uint8_t*>(signal.data()), static_cast<int>(signal.size() * sizeof(float)), 2,
        kSampleRate, 32, 32, 8, true, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT, 0);
    if (result.failed)
        return false;
    track->encoder->SetRecordingEndUs(static_cast<int64_t>(seconds * kMicrosPerSecond));
    track->encoder->Stop();
    for (PacketPtr& packet : track->packets)
        packet->stream_index = track->streamIndex;
    recording->audioTracks.push_back(std::move(track));
    return true;
}

// Merges every track by decode time, the order a muxer feeds the ring.
std::vector<AVPacket*> Interleave(const Recording& recording) {
    struct Entry {
        int64_t dtsUs;
        AVPacket* packet;
    };
    std::vector<Entry> entries;
    auto add = [&entries, &recording](const std::vector<PacketPtr>& packets, int streamIndex) {
        if (streamIndex < 0 || static_cast<size_t>(streamIndex) >= recording.context->nb_streams)
            return;
        const AVRational timeBase = recording.context->streams[streamIndex]->time_base;
        for (const PacketPtr& packet : packets) {
            const int64_t dts = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
            entries.push_back(Entry{dts == AV_NOPTS_VALUE ? 0 : ToUs(dts, timeBase), packet.get()});
        }
    };
    add(recording.videoPackets, recording.videoStream);
    for (const std::unique_ptr<EncodedTrack>& track : recording.audioTracks)
        add(track->packets, track->streamIndex);
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return left.dtsUs < right.dtsUs;
    });
    std::vector<AVPacket*> ordered;
    ordered.reserve(entries.size());
    for (const Entry& entry : entries)
        ordered.push_back(entry.packet);
    return ordered;
}

struct AudioProbe {
    int64_t samples = 0;
    // The first decoded frame whose timestamp is not where the samples before it end, as "sample N is stamped M".
    std::string misplaced;
    std::string failure;
};

bool ProbeAudio(const fs::path& path, int ordinal, AudioProbe* probe) {
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, Utf8(path).c_str(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(input, nullptr) < 0) {
        avformat_close_input(&input);
        return false;
    }
    int selected = -1;
    int seen = 0;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        if (input->streams[index]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        if (seen++ == ordinal) {
            selected = static_cast<int>(index);
            break;
        }
    }
    if (selected < 0) {
        probe->failure = "audio track not found";
        avformat_close_input(&input);
        return false;
    }
    const AVCodec* decoder = avcodec_find_decoder(input->streams[selected]->codecpar->codec_id);
    CodecPtr context(decoder ? avcodec_alloc_context3(decoder) : nullptr);
    if (!decoder || !context || avcodec_parameters_to_context(context.get(), input->streams[selected]->codecpar) < 0 ||
        avcodec_open2(context.get(), decoder, nullptr) < 0) {
        probe->failure = "decoder unavailable";
        avformat_close_input(&input);
        return false;
    }
    // With the stream's time base the decoder stamps a frame it cut the priming from with the time of what is left.
    const AVRational timeBase = input->streams[selected]->time_base;
    context->pkt_timebase = timeBase;
    auto drain = [&probe, &context, timeBase]() {
        FramePtr frame(av_frame_alloc());
        if (!frame)
            return false;
        while (true) {
            const int received = avcodec_receive_frame(context.get(), frame.get());
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF)
                return true;
            if (received < 0)
                return false;
            // Sample N of a track belongs N samples after the clip start. Two samples cover the containers' rounding.
            const int64_t stamped = frame->pts == AV_NOPTS_VALUE
                                        ? AV_NOPTS_VALUE
                                        : av_rescale_q(frame->pts, timeBase, AVRational{1, frame->sample_rate});
            if (probe->misplaced.empty() &&
                (stamped == AV_NOPTS_VALUE || std::llabs(stamped - probe->samples) > 2)) {
                probe->misplaced =
                    "sample " + std::to_string(probe->samples) + " is stamped " + std::to_string(stamped);
            }
            probe->samples += frame->nb_samples;
            av_frame_unref(frame.get());
        }
    };
    bool ok = true;
    PacketPtr packet(av_packet_alloc());
    if (!packet)
        ok = false;
    while (ok && av_read_frame(input, packet.get()) >= 0) {
        if (packet->stream_index == selected) {
            ok = avcodec_send_packet(context.get(), packet.get()) >= 0 && drain();
        }
        av_packet_unref(packet.get());
    }
    if (ok) {
        avcodec_send_packet(context.get(), nullptr);
        ok = drain();
    }
    if (!ok)
        probe->failure = "decode failed";
    avformat_close_input(&input);
    return ok;
}

struct VideoProbe {
    bool firstPacketKeyframe = false;
    int64_t firstPts = AV_NOPTS_VALUE;
    int64_t firstPtsUs = 0;
    int64_t endUs = 0;
    uint64_t frames = 0;
    std::string failure;
};

bool ProbeVideo(const fs::path& path, VideoProbe* probe) {
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, Utf8(path).c_str(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(input, nullptr) < 0) {
        avformat_close_input(&input);
        return false;
    }
    int selected = -1;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        if (input->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            selected = static_cast<int>(index);
            break;
        }
    }
    if (selected < 0) {
        probe->failure = "video stream not found";
        avformat_close_input(&input);
        return false;
    }
    const AVRational timeBase = input->streams[selected]->time_base;
    const AVCodec* decoder = avcodec_find_decoder(input->streams[selected]->codecpar->codec_id);
    CodecPtr context(decoder ? avcodec_alloc_context3(decoder) : nullptr);
    bool ok = decoder && context &&
              avcodec_parameters_to_context(context.get(), input->streams[selected]->codecpar) >= 0 &&
              avcodec_open2(context.get(), decoder, nullptr) >= 0;
    bool first = true;
    PacketPtr packet(av_packet_alloc());
    FramePtr frame(av_frame_alloc());
    if (ok && (!packet || !frame))
        ok = false;
    while (ok && av_read_frame(input, packet.get()) >= 0) {
        if (packet->stream_index == selected) {
            const int64_t start = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            if (first) {
                first = false;
                probe->firstPacketKeyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
                probe->firstPts = start;
                probe->firstPtsUs = start == AV_NOPTS_VALUE ? 0 : ToUs(start, timeBase);
            }
            if (start != AV_NOPTS_VALUE) {
                const int64_t duration = packet->duration > 0 ? packet->duration : 1;
                probe->endUs = std::max(probe->endUs, ToUs(start + duration, timeBase));
            }
            if (avcodec_send_packet(context.get(), packet.get()) >= 0) {
                while (avcodec_receive_frame(context.get(), frame.get()) >= 0) {
                    ++probe->frames;
                    av_frame_unref(frame.get());
                }
            }
        }
        av_packet_unref(packet.get());
    }
    if (ok) {
        avcodec_send_packet(context.get(), nullptr);
        while (avcodec_receive_frame(context.get(), frame.get()) >= 0) {
            ++probe->frames;
            av_frame_unref(frame.get());
        }
    }
    if (!ok)
        probe->failure = "video decode failed";
    avformat_close_input(&input);
    return ok;
}

struct SaveFixture {
    ce::test_support::ScopedTestDirectory directory{"replay_mux"};
    Recording recording;
    ce::mux::ReplayBuffer buffer;

    fs::path OutputDirectory() const {
        std::error_code error;
        const fs::path output = directory.path() / "out";
        fs::create_directories(output, error);
        return output;
    }
};

// A container refuses a video codec it cannot carry (MOV has a fixed codec tag list and no AV1 entry). Neither
// avformat_query_codec() nor the muxer's tag table answers that reliably - Matroska muxes AV1 by codec id and its
// query table simply does not list it - so ask the container itself: offer it the real track layout and see whether
// it accepts the header.
bool ContainerAcceptsTrackLayout(const char* container, const AVFormatContext* source) {
    AVFormatContext* output = nullptr;
    if (avformat_alloc_output_context2(&output, nullptr, container, nullptr) < 0 || !output)
        return true;  // cannot probe; let the save itself report the problem
    bool accepted = true;
    for (unsigned index = 0; index < source->nb_streams && accepted; ++index) {
        AVStream* stream = avformat_new_stream(output, nullptr);
        if (!stream || avcodec_parameters_copy(stream->codecpar, source->streams[index]->codecpar) < 0) {
            accepted = false;
            break;
        }
        stream->codecpar->codec_tag = 0;
        stream->time_base = source->streams[index]->time_base;
        stream->avg_frame_rate = source->streams[index]->avg_frame_rate;
    }
    if (accepted) {
        AVIOContext* buffer = nullptr;
        if (avio_open_dyn_buf(&buffer) >= 0 && buffer) {
            output->pb = buffer;
            output->flags |= AVFMT_FLAG_CUSTOM_IO;
            accepted = avformat_write_header(output, nullptr) >= 0;
            output->pb = nullptr;
            uint8_t* payload = nullptr;
            avio_close_dyn_buf(buffer, &payload);
            av_free(payload);
        }
    }
    avformat_free_context(output);
    return accepted;
}

// Builds the fixture, pushes every packet, saves one clip and verifies every track of the result.
void ExpectExactReplayClip(const std::vector<const char*>& codecs, const char* container, bool diskMode,
                          double bufferedSeconds = 3.0, uint32_t windowSeconds = 4) {
    SaveFixture fixture;
    fixture.recording.context = NewTemplateContext();
    ASSERT_TRUE(fixture.recording.context != nullptr);
    if (!EncodeVideo(&fixture.recording, bufferedSeconds, container)) {
        GTEST_SKIP() << "no usable software video encoder in this FFmpeg build";
    }
    const std::vector<float> signal = MakeDeterministicSignal(static_cast<int>(bufferedSeconds * kSampleRate));
    for (const char* codec : codecs) {
        if (!EncodeAudioTrack(&fixture.recording, codec, signal, bufferedSeconds))
            GTEST_SKIP() << codec << " cannot be encoded in this FFmpeg build";
    }
    if (!ContainerAcceptsTrackLayout(container, fixture.recording.context.get())) {
        GTEST_SKIP() << "the " << container
                     << " muxer refuses this track layout: the only software video encoder in this FFmpeg build "
                        "produces a codec the container cannot carry";
    }

    ce::mux::ReplayBuffer::Config config;
    config.durationSeconds = windowSeconds;
    config.storage = diskMode ? ce::replay::StorageMode::kDisk : ce::replay::StorageMode::kRam;
    config.maxMemoryBytes = 256ull * 1024ull * 1024ull;
    config.bufferDirectory = fixture.directory.path() / "chunks";
    config.diskFreeSafetyReserveBytes = 0;
    ASSERT_TRUE(fixture.buffer.Configure(config, fixture.recording.context.get(), fixture.recording.videoStream));
    for (AVPacket* packet : Interleave(fixture.recording))
        ASSERT_TRUE(fixture.buffer.PushPacket(packet)) << "packet rejected by the ring";

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(fixture.buffer.SnapshotForSave(snapshot));
    ASSERT_TRUE(snapshot != nullptr);

    ce::mux::ReplayBuffer::SaveOptions options;
    options.outputDirectory = fixture.OutputDirectory();
    options.container = container;
    options.configuredFps = kFps;
    const ce::mux::ReplayBuffer::SaveResult result =
        ce::mux::ReplayBuffer::WriteSnapshotToFile(std::move(snapshot), options);
    ASSERT_TRUE(result.saved) << result.errorDetail;
    ASSERT_FALSE(result.empty);
    ASSERT_FALSE(result.outputPath.empty());
    const fs::path output = fs::path(result.outputPath);
    ASSERT_TRUE(fs::exists(output)) << result.outputPath;
    EXPECT_EQ(output.filename().wstring().rfind(L"capture_replay", 0), 0u) << "published under the replay name";
    if (std::string(container) != "mkv") {
        // Hybrid, the default mp4_mode: its fragments only serve a recording that can be interrupted, not a clip.
        const std::string boxes = ce::test::recording::BoxTypes(ce::test::recording::ReadBytes(output));
        EXPECT_EQ(boxes, std::string(container) == "mov" ? "ftyp wide mdat moov" : "ftyp free mdat moov");
    }
    EXPECT_GT(result.durationUs, 0);
    EXPECT_LE(result.durationUs, static_cast<int64_t>(windowSeconds) * kMicrosPerSecond);
    EXPECT_FALSE(result.audioDegraded) << container;

    VideoProbe video;
    ASSERT_TRUE(ProbeVideo(output, &video)) << video.failure;
    EXPECT_TRUE(video.firstPacketKeyframe) << container << ": the clip opens on a keyframe";
    EXPECT_LT(std::llabs(video.firstPtsUs), 200000) << container
        << ": the clip origin is the keyframe (at most one codec reorder delay late)";
    EXPECT_GT(video.frames, 0u);
    EXPECT_NEAR(static_cast<double>(video.endUs), static_cast<double>(result.durationUs),
                static_cast<double>(kMicrosPerSecond) / kFps + 1000.0)
        << container << ": the video ends where the clip ends";

    const int64_t expectedSamples =
        (result.durationUs * kSampleRate + kMicrosPerSecond / 2) / kMicrosPerSecond;
    std::vector<int64_t> sampleCounts;
    for (size_t index = 0; index < codecs.size(); ++index) {
        AudioProbe probe;
        ASSERT_TRUE(ProbeAudio(output, static_cast<int>(index), &probe))
            << container << "/" << codecs[index] << ": " << probe.failure;
        SCOPED_TRACE(std::string(container) + "/" + codecs[index]);
        // Exact, not approximate: the clip's own duration in samples is the only length any track may decode to,
        // for PCM, the lossless codecs and the overlap-add codecs alike.
        EXPECT_EQ(probe.samples, expectedSamples)
            << container << "/" << codecs[index] << ": " << probe.samples << " decoded samples for a "
            << result.durationUs << " us clip (expected " << expectedSamples << ")";
        EXPECT_EQ(probe.misplaced, "") << "every sample plays when it was heard";
        sampleCounts.push_back(probe.samples);
    }
    ASSERT_FALSE(sampleCounts.empty());
    for (size_t index = 1; index < sampleCounts.size(); ++index) {
        EXPECT_EQ(sampleCounts[index], sampleCounts[0])
            << container << ": " << codecs[index] << " and " << codecs[0] << " must decode to the same length";
    }

    fixture.buffer.Reset();
    if (diskMode) {
        size_t chunks = 0;
        std::error_code error;
        for (const fs::directory_entry& entry : fs::directory_iterator(config.bufferDirectory, error)) {
            if (entry.path().extension() == L".rbuf")
                ++chunks;
        }
        EXPECT_EQ(chunks, 0u) << "a finished save and a reset leave no chunk behind";
    }
}

}  // namespace

TEST(ReplayBufferMuxTest, MatroskaClipDecodesAllFiveAudioCodecsToTheSameExactLength) {
    ExpectExactReplayClip({"aac", "alac", "flac", "opus", "pcm"}, "mkv", false);
}

TEST(ReplayBufferMuxTest, MatroskaClipStartsAtAKeyframeInTheMiddleOfTheBuffer) {
    // A three second window over six seconds of packets: the clip opens on a keyframe that is not the recording start,
    // and the audio of every track still has to be cut to that exact instant.
    ExpectExactReplayClip({"aac", "flac", "opus", "pcm"}, "mkv", false, 6.0, 3);
}

TEST(ReplayBufferMuxTest, Mp4ClipDecodesAacAlacFlacAndOpusToTheSameExactLength) {
    ExpectExactReplayClip({"aac", "alac", "flac", "opus"}, "mp4", false);
}

TEST(ReplayBufferMuxTest, MovClipDecodesAacAlacAndPcmToTheSameExactLength) {
    ExpectExactReplayClip({"aac", "alac", "pcm"}, "mov", false);
}

TEST(ReplayBufferMuxTest, Mp4ClipStartsAtAKeyframeInTheMiddleOfTheBuffer) {
    ExpectExactReplayClip({"aac", "alac", "flac", "opus"}, "mp4", false, 6.0, 3);
}

TEST(ReplayBufferMuxTest, MovClipStartsAtAKeyframeInTheMiddleOfTheBuffer) {
    ExpectExactReplayClip({"aac", "alac", "pcm"}, "mov", false, 6.0, 3);
}

TEST(ReplayBufferMuxTest, DiskModeClipIsSavedFromPinnedChunks) {
    ExpectExactReplayClip({"aac", "pcm"}, "mkv", true);
}

TEST(ReplayBufferMuxTest, MatroskaClipWithoutAudioKeepsTheVideoExact) {
    SaveFixture fixture;
    fixture.recording.context = NewTemplateContext();
    ASSERT_TRUE(fixture.recording.context != nullptr);
    if (!EncodeVideo(&fixture.recording, 2.0))
        GTEST_SKIP() << "no usable software video encoder in this FFmpeg build";

    ce::mux::ReplayBuffer::Config config;
    config.durationSeconds = 3;
    config.maxMemoryBytes = 128ull * 1024ull * 1024ull;
    config.bufferDirectory = fixture.directory.path() / "never";
    ASSERT_TRUE(fixture.buffer.Configure(config, fixture.recording.context.get(), fixture.recording.videoStream));
    for (AVPacket* packet : Interleave(fixture.recording))
        ASSERT_TRUE(fixture.buffer.PushPacket(packet));

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(fixture.buffer.SnapshotForSave(snapshot));
    ce::mux::ReplayBuffer::SaveOptions options;
    options.outputDirectory = fixture.OutputDirectory();
    options.container = "mkv";
    options.configuredFps = kFps;
    const ce::mux::ReplayBuffer::SaveResult result =
        ce::mux::ReplayBuffer::WriteSnapshotToFile(std::move(snapshot), options);
    ASSERT_TRUE(result.saved) << result.errorDetail;
    VideoProbe video;
    ASSERT_TRUE(ProbeVideo(fs::path(result.outputPath), &video)) << video.failure;
    EXPECT_TRUE(video.firstPacketKeyframe);
    EXPECT_LT(std::llabs(video.firstPtsUs), 200000);
    EXPECT_NEAR(static_cast<double>(video.endUs), static_cast<double>(result.durationUs),
                static_cast<double>(kMicrosPerSecond) / kFps + 1000.0);
    EXPECT_FALSE(fs::exists(fixture.directory.path() / "never")) << "kRam never touches its buffer path";
}

TEST(ReplayBufferMuxTest, ConcurrentPushDuringASaveKeepsTheFileComplete) {
    SaveFixture fixture;
    fixture.recording.context = NewTemplateContext();
    ASSERT_TRUE(fixture.recording.context != nullptr);
    if (!EncodeVideo(&fixture.recording, 3.0))
        GTEST_SKIP() << "no usable software video encoder in this FFmpeg build";
    const std::vector<float> signal = MakeDeterministicSignal(3 * kSampleRate);
    if (!EncodeAudioTrack(&fixture.recording, "aac", signal, 3.0))
        GTEST_SKIP() << "aac cannot be encoded in this FFmpeg build";

    ce::mux::ReplayBuffer::Config config;
    config.durationSeconds = 3;
    config.maxMemoryBytes = 256ull * 1024ull * 1024ull;
    config.bufferDirectory = fixture.directory.path() / "never";
    ASSERT_TRUE(fixture.buffer.Configure(config, fixture.recording.context.get(), fixture.recording.videoStream));
    const std::vector<AVPacket*> ordered = Interleave(fixture.recording);
    for (AVPacket* packet : ordered)
        ASSERT_TRUE(fixture.buffer.PushPacket(packet));

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(fixture.buffer.SnapshotForSave(snapshot));

    // Keep pushing the same window while the save runs: the snapshot must not depend on the live ring any more.
    std::atomic<bool> stop{false};
    std::thread pusher([&fixture, &ordered, &stop] {
        for (int iteration = 0; iteration < 12 && !stop.load(std::memory_order_relaxed); ++iteration) {
            for (AVPacket* packet : ordered) {
                if (stop.load(std::memory_order_relaxed))
                    break;
                fixture.buffer.PushPacket(packet);
            }
        }
    });
    ce::mux::ReplayBuffer::SaveOptions options;
    options.outputDirectory = fixture.OutputDirectory();
    options.container = "mkv";
    options.configuredFps = kFps;
    const ce::mux::ReplayBuffer::SaveResult result =
        ce::mux::ReplayBuffer::WriteSnapshotToFile(std::move(snapshot), options);
    stop.store(true, std::memory_order_relaxed);
    pusher.join();

    ASSERT_TRUE(result.saved) << result.errorDetail;
    VideoProbe video;
    ASSERT_TRUE(ProbeVideo(fs::path(result.outputPath), &video)) << video.failure;
    EXPECT_TRUE(video.firstPacketKeyframe);
    AudioProbe probe;
    ASSERT_TRUE(ProbeAudio(fs::path(result.outputPath), 0, &probe)) << probe.failure;
    const int64_t expectedSamples = (result.durationUs * kSampleRate + kMicrosPerSecond / 2) / kMicrosPerSecond;
    EXPECT_EQ(probe.samples, expectedSamples);
}

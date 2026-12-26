// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// [Output] mp4_mode: what an mp4/mov recording is while it runs, after a normal stop, and after an interruption at any
// point - a cut-off file, a stop that only got part of its index out, a destination that went away and came back.
//
// The yardstick for hybrid is the regular file made from the same packets: after a normal stop the two must read the
// same, packet by packet, with the same lengths and the same decoded audio. Everything a player or an editor sees of a
// hybrid file is then something it already knew from a regular one.
#include <gtest/gtest.h>

#include "mediaengine/mux/crash_safe_muxing.h"
#include "mediaengine/mux/recording_recovery.h"
#include "mediaengine/mux/resilient_output_sink.h"
#include "scoped_test_directory.h"
#include "tests/recording_fixture.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>
}

namespace {

using ce::config::Mp4Mode;
using ce::media::FirstFragmentWatch;
using ce::media::RecoveryOutcome;
using ce::media::RecoveryReport;
using namespace ce::test::recording;

constexpr int kAvioBufferBytes = 32 * 1024;  // the size of the recording's own output buffer

// Parameter sets of 64x64 streams (x264, x265); the packets behind them are made up, as no muxer reads pictures.
constexpr uint8_t kH264Headers[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xda, 0x10, 0x9a,
                                    0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0,
                                    0xf1, 0x22, 0x6a, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8};
constexpr uint8_t kHevcHeaders[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90,
    0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0x95, 0x94, 0x09, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01,
    0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0,
    0x20, 0x81, 0x05, 0x96, 0x56, 0x54, 0xa4, 0xc2, 0xe6, 0x80, 0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00,
    0x00, 0x0f, 0x04, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc0, 0x73, 0xc0, 0x89};

enum class Video { kH264, kH264Vfr, kHevc, kAv1 };

const char* VideoName(Video video) {
    switch (video) {
        case Video::kH264:
            return "h264 with B-frames";
        case Video::kH264Vfr:
            return "h264 with uneven frame times";
        case Video::kHevc:
            return "hevc with B-frames";
        case Video::kAv1:
            break;
    }
    return "av1";
}

// 60 fps, a keyframe every two seconds, two B-frames between references, so decode order and display order differ and
// the first decode timestamps are negative. Uneven: frames come 10 to 25 ms apart while each still states one frame.
void AddMadeUpVideo(AVFormatContext* format, Video video, double seconds, EncodedTrack* out) {
    const bool hevc = video == Video::kHevc;
    const bool uneven = video == Video::kH264Vfr;
    AVStream* stream = avformat_new_stream(format, nullptr);
    AVCodecParameters* parameters = stream->codecpar;
    parameters->codec_type = AVMEDIA_TYPE_VIDEO;
    parameters->codec_id = hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    parameters->width = 64;
    parameters->height = 64;
    parameters->format = AV_PIX_FMT_YUV420P;
    const uint8_t* headers = hevc ? kHevcHeaders : kH264Headers;
    const size_t headerBytes = hevc ? sizeof(kHevcHeaders) : sizeof(kH264Headers);
    parameters->extradata = static_cast<uint8_t*>(av_mallocz(headerBytes + AV_INPUT_BUFFER_PADDING_SIZE));
    std::memcpy(parameters->extradata, headers, headerBytes);
    parameters->extradata_size = static_cast<int>(headerBytes);
    out->stream = stream;
    out->timeBase = uneven ? AVRational{1, 1000} : AVRational{1, 60};
    stream->time_base = out->timeBase;
    stream->avg_frame_rate = AVRational{60, 1};

    const int frames = static_cast<int>(seconds * 60.0);
    const auto shownAt = [uneven](int index) -> int64_t {
        static constexpr int kOffsetsMs[] = {0, 10, 33, 58};
        return uneven ? index / 4 * 68 + kOffsetsMs[index % 4] : index;
    };
    // Every third frame is a reference (the keyframes are among them) and is decoded before the two shown ahead of it.
    std::vector<int> decodeOrder;
    for (int reference = 0; reference < frames; reference += 3) {
        decodeOrder.push_back(reference);
        for (int between = std::max(reference - 2, 1); between < reference; ++between)
            decodeOrder.push_back(between);
    }
    for (int tail = (frames - 1) / 3 * 3 + 1; tail < frames; ++tail)
        decodeOrder.push_back(tail);
    for (int position = 0; position < static_cast<int>(decodeOrder.size()); ++position) {
        const int index = decodeOrder[static_cast<size_t>(position)];
        const bool key = index % 120 == 0;
        PacketPtr packet(av_packet_alloc());
        const int bytes = 40 + index * 37 % 900 + (key ? 3000 : 0);
        av_new_packet(packet.get(), bytes);
        for (int i = 0; i < bytes; ++i)
            packet->data[i] = static_cast<uint8_t>(0x10 + (index * 7 + i * 13) % 0xe0);
        AV_WB32(packet->data, 1);
        if (hevc) {
            packet->data[4] = key ? 0x26 : 0x02;
            packet->data[5] = 0x01;
        } else {
            packet->data[4] = key ? 0x65 : 0x41;
        }
        packet->stream_index = stream->index;
        packet->pts = shownAt(index);
        packet->dts = position >= 1 ? shownAt(position - 1) : shownAt(0) - (uneven ? 16 : 1);
        packet->duration = uneven ? 17 : 1;
        if (key)
            packet->flags |= AV_PKT_FLAG_KEY;
        out->packets.push_back(std::move(packet));
    }
}

// What a muxer writes, write by write, so a file can be rebuilt as it was at any moment.
struct RecordedOutput {
    struct Write {
        int64_t offset = 0;
        Bytes bytes;
    };
    std::vector<Write> writes;
    size_t writesBeforeTrailer = 0;
    int64_t position = 0;
    int64_t end = 0;

    Bytes FileAfter(size_t count) const {
        Bytes file;
        for (size_t i = 0; i < std::min(count, writes.size()); ++i) {
            const Write& write = writes[i];
            const size_t writeEnd = static_cast<size_t>(write.offset) + write.bytes.size();
            if (file.size() < writeEnd)
                file.resize(writeEnd);
            std::copy(write.bytes.begin(), write.bytes.end(), file.begin() + static_cast<ptrdiff_t>(write.offset));
        }
        return file;
    }
    Bytes Finished() const { return FileAfter(writes.size()); }

    static int Write_(void* opaque, const uint8_t* data, int size) {
        auto* self = static_cast<RecordedOutput*>(opaque);
        self->writes.push_back({self->position, Bytes(data, data + size)});
        self->position += size;
        self->end = std::max(self->end, self->position);
        return size;
    }
    static int64_t Seek(void* opaque, int64_t offset, int whence) {
        auto* self = static_cast<RecordedOutput*>(opaque);
        if (whence & AVSEEK_SIZE)
            return self->end;
        self->position = (whence & ~AVSEEK_FORCE) == SEEK_SET ? offset : self->position + offset;
        return self->position;
    }
};

struct OutputContext {
    AVFormatContext* format = nullptr;
    bool ownsIo = false;
    ~OutputContext() {
        if (!format)
            return;
        if (ownsIo && format->pb) {
            av_freep(static_cast<void*>(&format->pb->buffer));
            avio_context_free(&format->pb);
        }
        avformat_free_context(format);
    }
};

// The audio codecs a recording can put into this container. FFmpeg writes FLAC, Opus and AV1 to mp4 only.
std::vector<const char*> AudioEncodersFor(const std::string& muxer) {
    if (muxer == "mov")
        return {"aac", "alac", "pcm_s16le", "pcm_s24le", "pcm_f32le"};
    return {"aac", "alac", "flac", "libopus", "pcm_s16le", "pcm_s24le"};
}

struct RecordingSpec {
    const char* muxer = "mp4";
    Mp4Mode mode = Mp4Mode::kHybrid;
    Video video = Video::kH264;
    std::vector<const char*> audio;
    double seconds = 3.4;
    int64_t fragmentUs = 0;  // 0 = the product's length
};

// Creates the streams and their packets. The packets are the same for every mode.
bool BuildTracks(const RecordingSpec& spec, AVFormatContext* format, std::vector<EncodedTrack>* tracks) {
    tracks->resize(1 + spec.audio.size());
    std::string skip;
    if (spec.video == Video::kAv1) {
        if (!EncodeTrack(format, {"libsvtav1", spec.seconds}, &tracks->front(), &skip))
            return false;
    } else {
        AddMadeUpVideo(format, spec.video, spec.seconds, &tracks->front());
    }
    for (size_t i = 0; i < spec.audio.size(); ++i) {
        EncodedTrack& track = (*tracks)[i + 1];
        if (!EncodeTrack(format, {spec.audio[i], spec.seconds}, &track, &skip))
            return false;
        FinishAudioTrack(&track);
    }
    return true;
}

// A recording from header to trailer through the interleaving the product uses.
::testing::AssertionResult Record(const RecordingSpec& spec, RecordedOutput* output) {
    OutputContext context;
    if (avformat_alloc_output_context2(&context.format, nullptr, spec.muxer, nullptr) < 0)
        return ::testing::AssertionFailure() << "no " << spec.muxer << " muxer";
    std::vector<EncodedTrack> tracks;
    if (!BuildTracks(spec, context.format, &tracks))
        return ::testing::AssertionFailure() << "fixture packets";
    if (!ce::media::ApplyCrashSafeMuxing(context.format, spec.mode))
        return ::testing::AssertionFailure() << "muxer options refused";
    if (spec.fragmentUs > 0)
        av_opt_set_int(context.format->priv_data, "frag_duration", spec.fragmentUs, 0);
    auto* buffer = static_cast<unsigned char*>(av_malloc(kAvioBufferBytes));
    context.format->pb = avio_alloc_context(buffer, kAvioBufferBytes, 1, output, nullptr, &RecordedOutput::Write_,
                                            &RecordedOutput::Seek);
    context.ownsIo = true;
    if (avformat_write_header(context.format, nullptr) < 0)
        return ::testing::AssertionFailure() << "header";
    for (AVPacket* packet : InterleaveForMuxer(tracks)) {
        if (av_interleaved_write_frame(context.format, packet) < 0)
            return ::testing::AssertionFailure() << "packet";
    }
    av_interleaved_write_frame(context.format, nullptr);  // the packets FFmpeg still holds for interleaving
    avio_flush(context.format->pb);
    output->writesBeforeTrailer = output->writes.size();
    if (av_write_trailer(context.format) < 0)
        return ::testing::AssertionFailure() << "trailer";
    avio_flush(context.format->pb);
    return ::testing::AssertionSuccess();
}

std::string MajorBrand(const Bytes& file) {
    return file.size() >= 12 ? std::string(reinterpret_cast<const char*>(file.data() + 8), 4) : std::string();
}

uint64_t Hash(const uint8_t* data, size_t size) {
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

void DecodeAudio(AVCodecContext* decoder, const AVPacket* packet, TrackFacts* facts) {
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
FileFacts ReadFacts(const std::filesystem::path& path) {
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

class Mp4ModeTest : public ::testing::Test {
protected:
    std::filesystem::path Save(const Bytes& file, const std::wstring& name) const {
        const std::filesystem::path path = directory_.path() / name;
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(file.data()),
                                                    static_cast<std::streamsize>(file.size()));
        return path;
    }

    ce::test_support::ScopedTestDirectory directory_{"mp4_mode_test"};
};

void ExpectSameTracks(const FileFacts& actual, const FileFacts& expected) {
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

TEST_F(Mp4ModeTest, AFinishedHybridFileReadsExactlyLikeARegularOne) {
    for (const char* muxer : {"mp4", "mov"}) {
        for (const Video video : {Video::kH264, Video::kH264Vfr, Video::kHevc, Video::kAv1}) {
            if (video == Video::kAv1 && std::string(muxer) == "mov")
                continue;
            SCOPED_TRACE(std::string(muxer) + ", " + VideoName(video));
            RecordingSpec spec;
            spec.muxer = muxer;
            spec.video = video;
            spec.audio = AudioEncodersFor(muxer);
            RecordedOutput regular;
            spec.mode = Mp4Mode::kRegular;
            ASSERT_TRUE(Record(spec, &regular));
            const Bytes regularFile = regular.Finished();
            const FileFacts expected = ReadFacts(Save(regularFile, L"regular.mp4"));
            ASSERT_EQ(expected.tracks.size(), 1 + spec.audio.size());
            spec.mode = Mp4Mode::kHybrid;
            // Also so short that many fragments lack a track and end on any track's packet.
            for (const int64_t fragmentUs : {int64_t{0}, int64_t{20000}}) {
                SCOPED_TRACE("fragment us " + std::to_string(fragmentUs));
                spec.fragmentUs = fragmentUs;
                RecordedOutput hybrid;
                ASSERT_TRUE(Record(spec, &hybrid));
                const Bytes hybridFile = hybrid.Finished();
                EXPECT_EQ(BoxTypes(hybridFile), BoxTypes(regularFile));
                EXPECT_EQ(BoxTypes(hybridFile).find("moof"), std::string::npos);
                EXPECT_EQ(MajorBrand(hybridFile), MajorBrand(regularFile));

                const FileFacts actual = ReadFacts(Save(hybridFile, L"hybrid.mp4"));
                ExpectSameTracks(actual, expected);
                for (size_t i = 1; i < actual.tracks.size(); ++i)
                    EXPECT_GT(actual.tracks[i].decodedSamples, 3 * kSampleRate) << actual.tracks[i].summary;
            }
        }
    }
}

// A crash keeps everything up to the last finished fragment, wherever in the file it hits - also inside a fragment's
// index, where FFmpeg refuses the whole file until the recovery has cut that rest off.
TEST_F(Mp4ModeTest, AnInterruptedFileIsRepairedWhereverItWasCutOff) {
    const struct {
        const char* muxer;
        Mp4Mode mode;
        const char* boxes;
        int64_t fragmentUs;
    } cases[] = {{"mp4", Mp4Mode::kHybrid, "ftyp free free moov moof mdat moof", 0},
                 {"mp4", Mp4Mode::kHybrid, "ftyp free free moov moof mdat moof", 1000000},
                 {"mov", Mp4Mode::kHybrid, "ftyp wide wide moov moof mdat moof", 0},
                 {"mp4", Mp4Mode::kFragmented, "ftyp moov moof mdat moof", 0}};
    for (const auto& entry : cases) {
        const char* muxer = entry.muxer;
        SCOPED_TRACE(std::string(muxer) + " " + ce::config::Mp4ModeName(entry.mode));
        RecordingSpec spec;
        spec.muxer = muxer;
        spec.mode = entry.mode;
        spec.fragmentUs = entry.fragmentUs;
        spec.video = Video::kHevc;
        spec.audio = {"aac", "alac"};
        RecordedOutput output;
        ASSERT_TRUE(Record(spec, &output));
        const Bytes running = output.FileAfter(output.writesBeforeTrailer);
        ASSERT_EQ(BoxTypes(running).rfind(entry.boxes, 0), 0u) << BoxTypes(running);

        uint64_t firstFragmentEnd = 0;
        std::vector<size_t> cuts;
        for (const Box& box : TopLevelBoxes(running)) {
            if (box.type == "mdat" && firstFragmentEnd == 0)
                firstFragmentEnd = box.offset + box.size;
            for (const uint64_t cut : {box.offset + 4, box.offset + 12, box.offset + box.size / 2,
                                       box.offset + box.size - 1, box.offset + box.size})
                cuts.push_back(static_cast<size_t>(std::min<uint64_t>(cut, running.size())));
        }
        ASSERT_GT(firstFragmentEnd, 0u);
        std::sort(cuts.begin(), cuts.end());
        int64_t previousEndUs = 0;
        for (const size_t cut : cuts) {
            SCOPED_TRACE("cut at " + std::to_string(cut) + " of " + std::to_string(running.size()));
            const Bytes cutOff(running.begin(), running.begin() + static_cast<ptrdiff_t>(cut));
            const std::filesystem::path staging = Save(
                cutOff, std::string(muxer) == "mov" ? L"capture_stage_1_p1_s1.mov" : L"capture_stage_1_p1_s1.mp4");
            const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
            if (cut < firstFragmentEnd) {
                EXPECT_NE(report.outcome, RecoveryOutcome::kFailed) << report.detail;
                continue;
            }
            ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
            EXPECT_EQ(report.detail, "") << "a recording that was cut off is not a damaged one";
            EXPECT_FALSE(std::filesystem::exists(staging));
            EXPECT_EQ(report.streams, 3u);
            EXPECT_GE(report.endUs, previousEndUs) << "a longer file never keeps less";
            previousEndUs = report.endUs;
            EXPECT_EQ(BoxTypes(ReadBytes(report.output)).find("moof"), std::string::npos)
                << "repaired into a regular file";
        }
        EXPECT_GT(previousEndUs, 2000000) << "only the open fragment is lost";
    }
}

TEST_F(Mp4ModeTest, AFragmentIndexCutOffInsideItsExtendedSizeHeaderIsStillRepaired) {
    RecordingSpec spec;
    spec.mode = Mp4Mode::kHybrid;
    spec.video = Video::kHevc;
    spec.audio = {"aac"};
    RecordedOutput output;
    ASSERT_TRUE(Record(spec, &output));
    Bytes running = output.FileAfter(output.writesBeforeTrailer);
    // Append a 12-byte truncated 64-bit extended-size moof header (size=1, type="moof", partial largesize).
    const uint8_t partialMoof[12] = {0, 0, 0, 1, 'm', 'o', 'o', 'f', 0, 0, 0, 0};
    running.insert(running.end(), std::begin(partialMoof), std::end(partialMoof));
    const std::filesystem::path staging = Save(running, L"capture_stage_ext_moof.mp4");
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging);
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(BoxTypes(ReadBytes(report.output)).find("moof"), std::string::npos);

    // Also drop a corrupt 16-byte extended-size moof header whose largesize (< 16) is impossible.
    Bytes corruptExt = output.FileAfter(output.writesBeforeTrailer);
    const uint8_t badExtMoof[16] = {0, 0, 0, 1, 'm', 'o', 'o', 'f', 0, 0, 0, 0, 0, 0, 0, 8};
    corruptExt.insert(corruptExt.end(), std::begin(badExtMoof), std::end(badExtMoof));
    const RecoveryReport corruptReport =
        ce::media::RecoverInterruptedRecording(Save(corruptExt, L"capture_stage_bad_ext_moof.mp4"));
    ASSERT_EQ(corruptReport.outcome, RecoveryOutcome::kRecovered) << corruptReport.detail;
    EXPECT_EQ(BoxTypes(ReadBytes(corruptReport.output)).find("moof"), std::string::npos);
}

// The stop writes the index behind the fragments and then patches one size in front of them. Ended by force between any
// two of these writes, the file must still be readable in full.
TEST_F(Mp4ModeTest, AStopInterruptedBetweenAnyTwoWritesLosesNothing) {
    RecordingSpec spec;
    spec.audio = {"aac", "flac"};
    RecordedOutput output;
    ASSERT_TRUE(Record(spec, &output));
    ASSERT_GT(output.writes.size(), output.writesBeforeTrailer + 1);
    EXPECT_LT(output.writes.back().offset, 256) << "the last write is the patch at the front";

    const std::filesystem::path finished = Save(output.Finished(), L"finished.mp4");
    const FileFacts expected = ReadFacts(finished);
    const RecoveryReport whole = ce::media::RecoverInterruptedRecording(Save(output.Finished(), L"whole.mp4"));
    ASSERT_EQ(whole.outcome, RecoveryOutcome::kRecovered) << whole.detail;

    // The first trailer write that completes the last fragment is where nothing may be missing any more.
    const Bytes finishedFile = output.Finished();
    const std::vector<Box> finishedBoxes = TopLevelBoxes(finishedFile);
    ASSERT_EQ(finishedBoxes.back().type, "moov");
    const uint64_t mediaEnd = finishedBoxes.back().offset;
    const auto expectEverything = [&](const Bytes& partial) {
        const RecoveryReport report = ce::media::RecoverInterruptedRecording(Save(partial, L"partial.mp4"));
        ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
        EXPECT_EQ(report.endUs, whole.endUs);
        EXPECT_EQ(report.streams, expected.tracks.size());
    };
    int checked = 0;
    for (size_t count = output.writesBeforeTrailer; count < output.writes.size(); ++count) {
        const Bytes partial = output.FileAfter(count);
        if (partial.size() < mediaEnd)
            continue;
        SCOPED_TRACE("after write " + std::to_string(count) + " of " + std::to_string(output.writes.size()));
        ++checked;
        expectEverything(partial);
    }
    EXPECT_GT(checked, 0) << "the index and the patch are separate writes";
    // A long recording's index is many writes, so it can also end in the middle.
    const Bytes unpatched = output.FileAfter(output.writes.size() - 1);
    const uint64_t indexBytes = unpatched.size() - mediaEnd;
    for (const uint64_t written : {uint64_t{4}, uint64_t{12}, indexBytes / 2, indexBytes - 1}) {
        SCOPED_TRACE(std::to_string(written) + " bytes of the index");
        expectEverything(Bytes(unpatched.begin(), unpatched.begin() + static_cast<ptrdiff_t>(mediaEnd + written)));
    }
}

// A destination that stops answering in the middle of the recording: the rest, the index and the patch at the front go
// to the local spool and are applied when it is back. The result is the file that would have been written directly.
TEST_F(Mp4ModeTest, AHybridFileSurvivesALostDestinationByteForByte) {
    RecordingSpec spec;
    spec.audio = {"aac", "alac"};
    RecordedOutput direct;
    ASSERT_TRUE(Record(spec, &direct));

    for (const bool returnsBeforeClose : {true, false}) {
        SCOPED_TRACE(returnsBeforeClose ? "back before the stop ends" : "back after the stop");
        const std::filesystem::path staging = Save({}, L"capture_stage_1_p1_s1.mp4");
        const std::filesystem::path spoolDirectory = directory_.path() / L"spool";
        ce::mux::ResilientOutputSink sink;
        ce::mux::ResilientOutputSink::Options options;
        options.spoolDirectory = spoolDirectory;
        options.reconnectProbeIntervalMs = 0;
        AVIOContext* io = nullptr;
        ASSERT_EQ(sink.Open(staging, &io, options), 0);

        HANDLE blocker = INVALID_HANDLE_VALUE;
        const auto release = [&blocker] {
            UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
            CloseHandle(blocker);
        };
        for (size_t i = 0; i < direct.writes.size(); ++i) {
            if (i == direct.writesBeforeTrailer / 2) {
                blocker = CreateFileW(staging.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
                ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
            }
            const RecordedOutput::Write& write = direct.writes[i];
            if (avio_tell(io) != write.offset)
                ASSERT_EQ(avio_seek(io, write.offset, SEEK_SET), write.offset);
            avio_write(io, write.bytes.data(), static_cast<int>(write.bytes.size()));
            avio_flush(io);
            ASSERT_GE(io->error, 0);
        }
        EXPECT_TRUE(sink.IsSpooling());
        if (returnsBeforeClose) {
            release();
            EXPECT_EQ(sink.Close(&io), 0);
            EXPECT_FALSE(sink.HasPendingSpool());
        } else {
            EXPECT_EQ(sink.Close(&io), 0);
            EXPECT_TRUE(sink.HasPendingSpool());
            release();
            EXPECT_EQ(ce::mux::ReplaySpoolForStaging(staging, spoolDirectory).outcome,
                      ce::mux::SpoolReplayOutcome::kReplayed);
        }
        EXPECT_TRUE(ReadBytes(staging) == direct.Finished());
    }
}

// What the compatibility choice "fragmented" is and stays: fragments, the same pictures and sound at the same times,
// and an end that is at most one audio frame late.
TEST_F(Mp4ModeTest, AFinishedFragmentedFileHoldsTheSameMediaInFragments) {
    RecordingSpec spec;
    spec.audio = {"aac", "flac"};
    RecordedOutput regular;
    RecordedOutput fragmented;
    spec.mode = Mp4Mode::kRegular;
    ASSERT_TRUE(Record(spec, &regular));
    spec.mode = Mp4Mode::kFragmented;
    ASSERT_TRUE(Record(spec, &fragmented));
    EXPECT_EQ(BoxTypes(fragmented.Finished()).rfind("ftyp moov moof mdat moof mdat", 0), 0u)
        << BoxTypes(fragmented.Finished());
    const FileFacts expected = ReadFacts(Save(regular.Finished(), L"regular.mp4"));
    const FileFacts actual = ReadFacts(Save(fragmented.Finished(), L"fragmented.mp4"));
    ASSERT_EQ(actual.tracks.size(), expected.tracks.size());
    for (size_t i = 0; i < expected.tracks.size(); ++i) {
        SCOPED_TRACE(expected.tracks[i].summary);
        EXPECT_EQ(actual.tracks[i].packets.size(), expected.tracks[i].packets.size());
        EXPECT_GE(actual.tracks[i].decodedSamples, expected.tracks[i].decodedSamples);
        EXPECT_LE(actual.tracks[i].decodedSamples, expected.tracks[i].decodedSamples + 4096);
    }
}

// What reaches the file while one packet is handed over is what the writer thread waits for. At 120 fps and 200 Mbit/s
// a fragment of a second was 25 MB of it.
TEST_F(Mp4ModeTest, AHighBitrateReachesTheFileInSmallPieces) {
    constexpr int kFrameBytes = 208 * 1024;
    for (const Mp4Mode mode : {Mp4Mode::kHybrid, Mp4Mode::kFragmented}) {
        SCOPED_TRACE(ce::config::Mp4ModeName(mode));
        RecordedOutput output;
        OutputContext context;
        ASSERT_GE(avformat_alloc_output_context2(&context.format, nullptr, "mp4", nullptr), 0);
        AVStream* stream = avformat_new_stream(context.format, nullptr);
        stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        stream->codecpar->codec_id = AV_CODEC_ID_MPEG4;  // copied unread; MJPEG would make every frame a keyframe
        stream->codecpar->width = 64;
        stream->codecpar->height = 64;
        stream->time_base = AVRational{1, 120};
        ASSERT_TRUE(ce::media::ApplyCrashSafeMuxing(context.format, mode));
        context.format->pb = avio_alloc_context(static_cast<unsigned char*>(av_malloc(kAvioBufferBytes)),
                                                kAvioBufferBytes, 1, &output, nullptr, &RecordedOutput::Write_,
                                                &RecordedOutput::Seek);
        context.ownsIo = true;
        ASSERT_GE(avformat_write_header(context.format, nullptr), 0);
        int64_t largest = 0;
        for (int i = 0; i < 240; ++i) {
            PacketPtr packet(av_packet_alloc());
            ASSERT_GE(av_new_packet(packet.get(), kFrameBytes), 0);
            std::memset(packet->data, i, kFrameBytes);
            packet->pts = packet->dts = av_rescale_q(i, AVRational{1, 120}, stream->time_base);
            packet->duration = av_rescale_q(1, AVRational{1, 120}, stream->time_base);
            if (i == 0)
                packet->flags |= AV_PKT_FLAG_KEY;
            const int64_t before = output.end;
            ASSERT_GE(av_interleaved_write_frame(context.format, packet.get()), 0);
            largest = std::max(largest, output.end - before);
        }
        EXPECT_GT(largest, 0);
        EXPECT_LE(largest, int64_t{200} * 1000 * 1000 / 8 * 3 / 10);
        ASSERT_GE(av_write_trailer(context.format), 0);
    }
}

// Past 4 GiB the media box needs the long size form, whose room the muxer reserves in front of the fragments.
TEST_F(Mp4ModeTest, AHybridFileLargerThanFourGigabytesHasItsWholeIndex) {
    // Keeps only the parts of the output that are not zero, so the file costs no memory.
    struct SparseOutput {
        std::map<int64_t, Bytes> parts;
        int64_t position = 0;
        int64_t end = 0;
        static int Write(void* opaque, const uint8_t* data, int size) {
            auto* self = static_cast<SparseOutput*>(opaque);
            if (data[0] != 0 || std::memcmp(data, data + 1, static_cast<size_t>(size) - 1) != 0)
                self->parts[self->position] = Bytes(data, data + size);
            self->position += size;
            self->end = std::max(self->end, self->position);
            return size;
        }
        static int64_t Seek(void* opaque, int64_t offset, int whence) {
            auto* self = static_cast<SparseOutput*>(opaque);
            if (whence & AVSEEK_SIZE)
                return self->end;
            self->position = (whence & ~AVSEEK_FORCE) == SEEK_SET ? offset : self->position + offset;
            return self->position;
        }
        static int Read(void* opaque, uint8_t* data, int size) {
            auto* self = static_cast<SparseOutput*>(opaque);
            const int64_t wanted = std::min<int64_t>(size, self->end - self->position);
            if (wanted <= 0)
                return AVERROR_EOF;
            std::memset(data, 0, static_cast<size_t>(wanted));
            auto part = self->parts.upper_bound(self->position);
            if (part != self->parts.begin())
                --part;
            for (; part != self->parts.end() && part->first < self->position + wanted; ++part) {
                const int64_t from = std::max(part->first, self->position);
                const int64_t to =
                    std::min(part->first + static_cast<int64_t>(part->second.size()), self->position + wanted);
                if (from < to)
                    std::memcpy(data + (from - self->position), part->second.data() + (from - part->first),
                                static_cast<size_t>(to - from));
            }
            self->position += wanted;
            return static_cast<int>(wanted);
        }
    } output;

    constexpr int kPacketBytes = 96 * 1024 * 1024;
    constexpr int kPackets = 46;  // 4.3 GiB
    AVFormatContext* format = nullptr;
    ASSERT_GE(avformat_alloc_output_context2(&format, nullptr, "mp4", nullptr), 0);
    AVStream* stream = avformat_new_stream(format, nullptr);
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = AV_CODEC_ID_MJPEG;  // the muxer copies its packets without looking inside
    stream->codecpar->width = 64;
    stream->codecpar->height = 64;
    stream->time_base = AVRational{1, 2};
    ASSERT_TRUE(ce::media::ApplyCrashSafeMuxing(format, Mp4Mode::kHybrid));
    format->pb = avio_alloc_context(static_cast<unsigned char*>(av_malloc(1 << 20)), 1 << 20, 1, &output, nullptr,
                                    &SparseOutput::Write, &SparseOutput::Seek);
    ASSERT_GE(avformat_write_header(format, nullptr), 0);
    PacketPtr packet(av_packet_alloc());
    ASSERT_GE(av_new_packet(packet.get(), kPacketBytes), 0);
    std::memset(packet->data, 0, kPacketBytes);
    for (int i = 0; i < kPackets; ++i) {
        PacketPtr copy(av_packet_clone(packet.get()));
        av_packet_make_writable(packet.get());
        AV_WB32(packet->data, 0xCE000000u + static_cast<uint32_t>(i));
        copy->data = packet->data;
        copy->pts = copy->dts = av_rescale_q(i, AVRational{1, 2}, stream->time_base);
        copy->duration = av_rescale_q(1, AVRational{1, 2}, stream->time_base);
        copy->flags |= AV_PKT_FLAG_KEY;
        ASSERT_GE(av_write_frame(format, copy.get()), 0);
    }
    ASSERT_GE(av_write_trailer(format), 0);
    avio_flush(format->pb);
    av_freep(static_cast<void*>(&format->pb->buffer));
    avio_context_free(&format->pb);
    avformat_free_context(format);
    ASSERT_GT(output.end, 4ll * 1024 * 1024 * 1024);

    AVFormatContext* input = avformat_alloc_context();
    output.position = 0;
    input->pb = avio_alloc_context(static_cast<unsigned char*>(av_malloc(1 << 16)), 1 << 16, 0, &output,
                                   &SparseOutput::Read, nullptr, &SparseOutput::Seek);
    AVIOContext* io = input->pb;
    ASSERT_GE(avformat_open_input(&input, nullptr, nullptr, nullptr), 0);
    ASSERT_EQ(input->nb_streams, 1u);
    EXPECT_EQ(input->streams[0]->nb_frames, kPackets);
    ASSERT_EQ(avformat_index_get_entries_count(input->streams[0]), kPackets);
    for (int i = 0; i < kPackets; ++i) {
        const AVIndexEntry* entry = avformat_index_get_entry(input->streams[0], i);
        EXPECT_EQ(entry->size, kPacketBytes);
        ASSERT_EQ(avio_seek(io, entry->pos, SEEK_SET), entry->pos);
        EXPECT_EQ(avio_rb32(io), 0xCE000000u + static_cast<uint32_t>(i)) << "packet " << i << " at " << entry->pos;
    }
    avformat_close_input(&input);
    av_freep(static_cast<void*>(&io->buffer));
    avio_context_free(&io);
}

TEST(FirstFragmentWatchTest, ReportsTheFirstFragmentOrThatNoneCame) {
    FirstFragmentWatch watch;
    EXPECT_EQ(watch.Observe(1000, 5), FirstFragmentWatch::Event::kNone) << "not armed";
    watch.Arm(false, 48, 100);
    EXPECT_EQ(watch.Observe(1000, 1000000), FirstFragmentWatch::Event::kNone) << "a muxer without fragments";

    watch.Arm(true, 48, 100);
    EXPECT_EQ(watch.Observe(48, 100), FirstFragmentWatch::Event::kNone);
    EXPECT_EQ(watch.Observe(48, 100 + FirstFragmentWatch::kLateAfterMs - 1), FirstFragmentWatch::Event::kNone);
    EXPECT_EQ(watch.Observe(48, 100 + FirstFragmentWatch::kLateAfterMs), FirstFragmentWatch::Event::kLate);
    EXPECT_EQ(watch.Observe(48, 100 + 2 * FirstFragmentWatch::kLateAfterMs), FirstFragmentWatch::Event::kNone)
        << "said once";
    EXPECT_EQ(watch.Observe(49, 100 + 3 * FirstFragmentWatch::kLateAfterMs), FirstFragmentWatch::Event::kWritten);
    EXPECT_FALSE(watch.Waiting());
    EXPECT_EQ(watch.Observe(5000, 100 + 4 * FirstFragmentWatch::kLateAfterMs), FirstFragmentWatch::Event::kNone);
}

// The muxer's rule behind the warning: no fragment before every track has a packet.
TEST_F(Mp4ModeTest, ATrackWithoutPacketsKeepsTheFragmentsBack) {
    for (const bool audioArrives : {true, false}) {
        SCOPED_TRACE(audioArrives ? "both tracks" : "video only");
        OutputContext context;
        ASSERT_GE(avformat_alloc_output_context2(&context.format, nullptr, "mp4", nullptr), 0);
        RecordingSpec spec;
        spec.audio = {"aac"};
        std::vector<EncodedTrack> tracks;
        ASSERT_TRUE(BuildTracks(spec, context.format, &tracks));
        ASSERT_TRUE(ce::media::ApplyCrashSafeMuxing(context.format, Mp4Mode::kHybrid));
        RecordedOutput output;
        context.format->pb = avio_alloc_context(static_cast<unsigned char*>(av_malloc(kAvioBufferBytes)),
                                                kAvioBufferBytes, 1, &output, nullptr, &RecordedOutput::Write_,
                                                &RecordedOutput::Seek);
        context.ownsIo = true;
        ASSERT_GE(avformat_write_header(context.format, nullptr), 0);
        FirstFragmentWatch watch;
        watch.Arm(ce::media::WritesMp4Fragments(context.format, Mp4Mode::kHybrid), avio_tell(context.format->pb), 0);
        ASSERT_TRUE(watch.Waiting());
        bool written = false;
        for (AVPacket* packet : InterleaveForMuxer(tracks)) {
            if (!audioArrives && packet->stream_index != 0)
                continue;
            ASSERT_GE(av_write_frame(context.format, packet), 0);
            written = written ||
                      watch.Observe(avio_tell(context.format->pb), 1) == FirstFragmentWatch::Event::kWritten;
        }
        EXPECT_EQ(written, audioArrives);
    }
}

}  // namespace

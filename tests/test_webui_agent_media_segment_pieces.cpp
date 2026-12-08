// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// How the media segments the desktop-user agent writes fit together (frontend/agent/agent_media_segment.h).
//
// A Media Source player appends every piece of one recording to one SourceBuffer, and a SourceBuffer places a fragment at
// the time its own `tfdt` names. So the one property that makes the pieces a recording rather than a stack of clips is
// that each piece carries the recording's own times: the slice that begins at 2 s must play at 2 s. These rows read a
// piece back the way a player does - the init segment and the media segment concatenated, demuxed - and pin the first
// picture's and the first sound's times against the slice the piece was asked for.
//
// What each row pins, and the revert it catches:
//   - ALaterSliceKeepsTheRecordingsOwnTimes: the muxer's default shifts every output to start at zero
//     (avoid_negative_ts=make_zero), and frag_discont is what makes a fresh muxer write a fragment's real decode time.
//     Revert either and the piece for [2 s, 3 s) plays at 0 s.
//   - TwoNeighbouringSlicesDoNotOverlap: the second piece begins where the first ended, so appending both leaves one
//     timeline without a hole. Catches a body that answers every piece at the same time, and one that keeps the single
//     tick a Matroska demuxer invents as the duration of a piece's last picture.
//   - TwoAudioSelectionsAreTwoFiles: the same range with another sound is another cache file, so the second request
//     cannot overwrite the piece the first reply named before the tray read it.
//
// The fixture is written here rather than shared with test_webui_agent_media_segment.cpp on purpose: it needs eight
// keyframes, one per half second, so a slice boundary always has a keyframe to start from, which the other file's four-
// packet fixture does not have.
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_segment_audio.h"

#include <gtest/gtest.h>

#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentMediaSegment;
using ce::frontend::agent::AgentMediaSegmentOptions;
using ce::frontend::agent::kSegmentAudioPrerollMs;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::WideToUtf8;

constexpr uint8_t kAvcConfig[] = {0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64,
                                  0x00, 0x1f, 0x01, 0x00, 0x04, 0x68, 0xee, 0x3c, 0x80};
constexpr uint8_t kAacConfig[] = {0x12, 0x10};  // AAC-LC, 48 kHz, stereo

constexpr int64_t kSpanMs = 4000;
constexpr int64_t kFrameMs = 500;     // one keyframe every half second
constexpr int kAacFrame = 1024;       // samples per AAC packet
constexpr int kRate = 48000;

std::string ReadAll(const std::filesystem::path& path) {
    std::string bytes;
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return bytes;
    char buffer[4096];
    DWORD read = 0;
    while (::ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) != FALSE && read > 0)
        bytes.append(buffer, read);
    CloseHandle(handle);
    return bytes;
}

bool WriteAll(const std::filesystem::path& path, const std::string& bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

AVStream* AddStream(AVFormatContext* format, AVMediaType type, AVCodecID codec, const uint8_t* extradata, int size) {
    AVStream* stream = avformat_new_stream(format, nullptr);
    if (stream == nullptr)
        return nullptr;
    stream->codecpar->codec_type = type;
    stream->codecpar->codec_id = codec;
    stream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE));
    if (stream->codecpar->extradata == nullptr)
        return nullptr;
    std::memcpy(stream->codecpar->extradata, extradata, static_cast<size_t>(size));
    stream->codecpar->extradata_size = size;
    return stream;
}

bool WritePacket(AVFormatContext* format, int stream_index, int64_t pts, int64_t duration, bool key) {
    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr || av_new_packet(packet, 64) < 0) {
        av_packet_free(&packet);
        return false;
    }
    std::memset(packet->data, 0x5a, 64);
    packet->stream_index = stream_index;
    packet->pts = pts;
    packet->dts = pts;
    packet->duration = duration;
    packet->flags = key ? AV_PKT_FLAG_KEY : 0;
    const int written = av_interleaved_write_frame(format, packet);
    av_packet_free(&packet);
    return written >= 0;
}

// A Matroska recording of kSpanMs: an H.264 picture with a keyframe every kFrameMs, and an AAC track in 1024-sample
// packets. The payloads are bytes nothing decodes; a re-mux only needs their times, sizes and keyframe flags.
bool WriteRecording(const std::filesystem::path& path) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", path.string().c_str()) < 0 || format == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(format, [](AVFormatContext* context) {
        if (context->pb != nullptr)
            avio_closep(&context->pb);
        avformat_free_context(context);
    });
    AVStream* video = AddStream(format, AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_H264, kAvcConfig, sizeof(kAvcConfig));
    AVStream* audio = AddStream(format, AVMEDIA_TYPE_AUDIO, AV_CODEC_ID_AAC, kAacConfig, sizeof(kAacConfig));
    if (video == nullptr || audio == nullptr)
        return false;
    video->codecpar->width = 320;
    video->codecpar->height = 180;
    video->codecpar->format = AV_PIX_FMT_YUV420P;
    video->time_base = AVRational{1, 1000};
    audio->codecpar->sample_rate = kRate;
    audio->codecpar->frame_size = kAacFrame;
    audio->codecpar->format = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&audio->codecpar->ch_layout, 2);
    audio->time_base = AVRational{1, kRate};
    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(format, nullptr) < 0)
        return false;
    // Interleaved by time, the way a capture writes them.
    int64_t next_audio = 0;
    const int64_t audio_end = kSpanMs * kRate / 1000;
    for (int64_t picture_ms = 0; picture_ms < kSpanMs; picture_ms += kFrameMs) {
        const int64_t picture = av_rescale_q(picture_ms, AVRational{1, 1000}, video->time_base);
        if (!WritePacket(format, video->index, picture, av_rescale_q(kFrameMs, AVRational{1, 1000}, video->time_base),
                         true))
            return false;
        const int64_t until = (picture_ms + kFrameMs) * kRate / 1000;
        for (; next_audio < until && next_audio < audio_end; next_audio += kAacFrame) {
            const int64_t stamp = av_rescale_q(next_audio, AVRational{1, kRate}, audio->time_base);
            const int64_t duration = av_rescale_q(kAacFrame, AVRational{1, kRate}, audio->time_base);
            if (!WritePacket(format, audio->index, stamp, duration, true))
                return false;
        }
    }
    return av_write_trailer(format) >= 0;
}

// The bits of one H.264 NAL unit, written MSB first, with the Exp-Golomb codes the syntax uses.
class NalBits {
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
    // The RBSP's stop bit and alignment, then the NAL unit with its header and emulation prevention, length-prefixed
    // the way an avcC stream carries it.
    std::string Finish(uint8_t header) {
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
        const auto size = static_cast<uint32_t>(nal.size());
        std::string framed = {static_cast<char>(size >> 24), static_cast<char>(size >> 16), static_cast<char>(size >> 8),
                              static_cast<char>(size)};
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

// A 320x180 High-profile stream that FFmpeg's decoder accepts: the SPS states two reordered frames, the PPS codes with
// CAVLC, an IDR picture is all I_PCM macroblocks and every other picture is skipped whole - so a probe decodes it and
// learns the reorder depth exactly as it does for a real B-frame encode.
constexpr int kMacroblocks = 20 * 12;
std::string SpsNal() {
    NalBits bits;
    bits.U(8, 100);  // High
    bits.U(8, 0);
    bits.U(8, 31);
    bits.Ue(0);  // seq_parameter_set_id
    bits.Ue(1);  // 4:2:0
    bits.Ue(0);  // 8-bit luma
    bits.Ue(0);  // 8-bit chroma
    bits.U(1, 0);
    bits.U(1, 0);  // no scaling matrix
    bits.Ue(0);    // log2_max_frame_num_minus4: frame_num is 4 bits
    bits.Ue(0);    // pic_order_cnt_type 0
    bits.Ue(2);    // log2_max_pic_order_cnt_lsb_minus4: the POC LSB is 6 bits
    bits.Ue(2);    // max_num_ref_frames
    bits.U(1, 0);
    bits.Ue(19);  // 20 macroblocks wide
    bits.Ue(11);  // 12 high
    bits.U(1, 1);  // frame_mbs_only
    bits.U(1, 1);  // direct_8x8_inference
    bits.U(1, 1);  // cropped to 180 lines
    bits.Ue(0);
    bits.Ue(0);
    bits.Ue(0);
    bits.Ue(6);
    bits.U(1, 1);  // VUI
    bits.U(4, 0);  // no aspect ratio, overscan, signal type or chroma location
    bits.U(1, 0);  // no timing
    bits.U(2, 0);  // no HRD
    bits.U(1, 0);  // no pic_struct
    bits.U(1, 1);  // bitstream_restriction
    bits.U(1, 1);
    bits.Ue(0);
    bits.Ue(0);
    bits.Ue(16);
    bits.Ue(16);
    bits.Ue(2);  // max_num_reorder_frames
    bits.Ue(3);  // max_dec_frame_buffering
    return bits.Finish(0x67);
}

std::string PpsNal() {
    NalBits bits;
    bits.Ue(0);
    bits.Ue(0);
    bits.U(1, 0);  // CAVLC
    bits.U(1, 0);
    bits.Ue(0);  // one slice group
    bits.Ue(0);  // one L0 reference
    bits.Ue(0);  // one L1 reference
    bits.U(1, 0);
    bits.U(2, 0);
    bits.Ue(0);  // pic_init_qp_minus26, se(0)
    bits.Ue(0);  // pic_init_qs_minus26, se(0)
    bits.Ue(0);  // chroma_qp_index_offset, se(0)
    bits.U(1, 1);  // deblocking_filter_control_present
    bits.U(1, 0);
    bits.U(1, 0);
    return bits.Finish(0x68);
}

enum class Picture { Idr, P, B };

// One picture's slice. `frame_num` and `poc_lsb` are the decoder's own counters for it.
std::string SliceNal(Picture picture, uint32_t frame_num, uint32_t poc_lsb) {
    NalBits bits;
    bits.Ue(0);  // first_mb_in_slice
    bits.Ue(picture == Picture::Idr ? 7 : picture == Picture::P ? 5 : 6);
    bits.Ue(0);  // pic_parameter_set_id
    bits.U(4, frame_num);
    if (picture == Picture::Idr)
        bits.Ue(0);  // idr_pic_id
    bits.U(6, poc_lsb);
    if (picture == Picture::B)
        bits.U(1, 1);  // direct_spatial_mv_pred
    if (picture != Picture::Idr) {
        bits.U(1, 0);  // num_ref_idx_active_override
        bits.U(1, 0);  // ref_pic_list_modification_l0
        if (picture == Picture::B)
            bits.U(1, 0);  // ref_pic_list_modification_l1
    }
    if (picture != Picture::B)
        bits.U(picture == Picture::Idr ? 2 : 1, 0);  // dec_ref_pic_marking: sliding window
    bits.Ue(0);  // slice_qp_delta, se(0)
    bits.Ue(1);  // deblocking off
    if (picture == Picture::Idr) {
        for (int macroblock = 0; macroblock < kMacroblocks; ++macroblock) {
            bits.Ue(25);  // I_PCM
            bits.Align();
            for (int sample = 0; sample < 384; ++sample)
                bits.U(8, 0x80);
        }
    } else {
        bits.Ue(kMacroblocks);  // mb_skip_run over the whole picture
    }
    const uint8_t header = picture == Picture::Idr ? 0x65 : picture == Picture::P ? 0x41 : 0x01;
    return bits.Finish(header);
}

// A Matroska recording of kSpanMs whose picture is reordered the way a B-frame encoder writes it: 25 frames a second in
// GOPs of 12, decoded I P B B P B B P B B P P, so the presentation times run 0, 120, 40, 80, 240, 160, 200, ...
// Matroska stores presentation times only: FFmpeg rebuilds the decode times once it holds two pictures, so the first two
// after every seek reach the segmenter without one.
constexpr int64_t kReorderedFrameMs = 40;
bool WriteReorderedRecording(const std::filesystem::path& path) {
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", path.string().c_str()) < 0 || format == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(format, [](AVFormatContext* context) {
        if (context->pb != nullptr)
            avio_closep(&context->pb);
        avformat_free_context(context);
    });
    const std::string sps = SpsNal().substr(4);
    const std::string pps = PpsNal().substr(4);
    std::string avcc = {1, 100, 0, 31, static_cast<char>(0xff), static_cast<char>(0xe1)};
    avcc += {static_cast<char>(sps.size() >> 8), static_cast<char>(sps.size())};
    avcc += sps;
    avcc += {1, static_cast<char>(pps.size() >> 8), static_cast<char>(pps.size())};
    avcc += pps;
    AVStream* video = AddStream(format, AVMEDIA_TYPE_VIDEO, AV_CODEC_ID_H264,
                                reinterpret_cast<const uint8_t*>(avcc.data()), static_cast<int>(avcc.size()));
    if (video == nullptr)
        return false;
    video->codecpar->width = 320;
    video->codecpar->height = 180;
    video->codecpar->format = AV_PIX_FMT_YUV420P;
    video->codecpar->video_delay = 2;
    video->time_base = AVRational{1, 1000};
    video->avg_frame_rate = AVRational{25, 1};
    if (avio_open(&format->pb, path.string().c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(format, nullptr) < 0)
        return false;
    constexpr int kGop = 12;
    const int64_t frames = kSpanMs / kReorderedFrameMs;
    uint32_t frame_num = 0;
    for (int64_t decode = 0; decode < frames; ++decode) {
        const int64_t gop = decode / kGop * kGop;
        const int64_t step = decode % kGop;
        int64_t display = step;
        Picture picture = step == 0 ? Picture::Idr : Picture::P;
        if (step > 0 && step < 10) {
            display = step % 3 == 1 ? step + 2 : step - 1;
            picture = step % 3 == 1 ? Picture::P : Picture::B;
        }
        if (picture == Picture::Idr)
            frame_num = 0;
        const std::string slice = SliceNal(picture, frame_num, static_cast<uint32_t>(display * 2));
        if (picture != Picture::B)
            frame_num = (frame_num + 1) % 16;
        AVPacket* packet = av_packet_alloc();
        if (packet == nullptr || av_new_packet(packet, static_cast<int>(slice.size())) < 0) {
            av_packet_free(&packet);
            return false;
        }
        std::memcpy(packet->data, slice.data(), slice.size());
        packet->stream_index = video->index;
        packet->pts = (gop + display) * kReorderedFrameMs;
        packet->dts = (decode - 2) * kReorderedFrameMs;
        packet->duration = kReorderedFrameMs;
        packet->flags = picture == Picture::Idr ? AV_PKT_FLAG_KEY : 0;
        const int written = av_write_frame(format, packet);
        av_packet_free(&packet);
        if (written < 0)
            return false;
    }
    return av_write_trailer(format) >= 0;
}

// The first presentation time of each kind of stream, in milliseconds, of an init segment followed by one media segment:
// what a SourceBuffer that received exactly those two appends would place first.
struct FirstTimes {
    double video_ms = -1.0;
    double audio_ms = -1.0;
    double video_end_ms = -1.0;  // the last picture's end
};

bool ReadFirstTimes(const std::string& init, const std::string& media, const std::filesystem::path& scratch,
                    FirstTimes& out) {
    if (!WriteAll(scratch, init + media))
        return false;
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, scratch.string().c_str(), nullptr, nullptr) < 0 || input == nullptr)
        return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(input, [](AVFormatContext* context) {
        avformat_close_input(&context);
    });
    if (avformat_find_stream_info(input, nullptr) < 0)
        return false;
    AVPacket* packet = av_packet_alloc();
    while (packet != nullptr && av_read_frame(input, packet) >= 0) {
        const AVStream* stream = input->streams[packet->stream_index];
        const double ms = static_cast<double>(av_rescale_q(packet->pts, stream->time_base, AVRational{1, 1000000})) /
                          1000.0;
        const double end = static_cast<double>(av_rescale_q(packet->pts + packet->duration, stream->time_base,
                                                            AVRational{1, 1000000})) /
                           1000.0;
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (out.video_ms < 0.0)
                out.video_ms = ms;
            out.video_end_ms = end;
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && out.audio_ms < 0.0) {
            out.audio_ms = ms;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    return true;
}

class AgentMediaSegmentPiecesTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("agent_media_segment_pieces." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_ / "out"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        AgentMediaSegmentOptions options;
        ASSERT_TRUE(options.roots.Add((base_ / "out").wstring(), refusal));
        options.cache_dir = (base_ / "cache").wstring();
        ops_ = std::make_unique<AgentMediaSegment>(std::move(options));
        recording_ = base_ / "out" / "capture.mkv";
        ASSERT_TRUE(WriteRecording(recording_));
    }

    void TearDown() override {
        ops_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    // The bytes of one segment of [0, kSpanMs) split `count` ways, or empty when the agent refused. `file`, when given,
    // receives the cache file the reply named.
    std::string Segment(int64_t index, int64_t count, int64_t audio = -1, std::string* file = nullptr) {
        AgentFrame request;
        request.request_id = 1;
        request.op = AgentOp::MediaSegment;
        request.status = AgentStatus::Ok;
        request.fields = {0, kSpanMs, index, count, audio};
        std::string path;
        WideToUtf8(recording_.wstring(), path);
        request.strings = {path};
        const AgentFrame reply = ops_->MediaSegment(request);
        if (reply.status != AgentStatus::Ok || reply.strings.size() < 2) {
            ADD_FAILURE() << "segment " << index << " refused: " << (reply.strings.empty() ? "" : reply.strings[0]);
            return {};
        }
        if (file != nullptr)
            *file = reply.strings[1];
        return ReadAll(std::filesystem::path(reply.strings[1]));
    }

    std::filesystem::path base_;
    std::filesystem::path recording_;
    std::unique_ptr<AgentMediaSegment> ops_;
};

TEST_F(AgentMediaSegmentPiecesTest, ALaterSliceKeepsTheRecordingsOwnTimes) {
    const std::string init = Segment(0, 4);
    const std::string third = Segment(3, 4);  // [2000, 3000)
    ASSERT_FALSE(init.empty());
    ASSERT_FALSE(third.empty());
    FirstTimes times;
    ASSERT_TRUE(ReadFirstTimes(init, third, base_ / "third.mp4", times));
    EXPECT_NEAR(times.video_ms, 2000.0, 1.0) << "the piece for [2 s, 3 s) begins at its keyframe at 2 s, not at 0";
    // A copied track carries the pre-roll as it stands - the same packets the previous piece holds - so a decoder that
    // starts on this piece after a seek has settled by the time its picture begins.
    EXPECT_LE(times.audio_ms, times.video_ms) << "its sound begins no later than its picture";
    EXPECT_GE(times.audio_ms, times.video_ms - kSegmentAudioPrerollMs - 1000.0 * kAacFrame / kRate)
        << "and no earlier than the pre-roll";
}

TEST_F(AgentMediaSegmentPiecesTest, TwoNeighbouringSlicesDoNotOverlap) {
    const std::string init = Segment(0, 4);
    const std::string second = Segment(2, 4);  // [1000, 2000)
    const std::string third = Segment(3, 4);   // [2000, 3000)
    FirstTimes earlier;
    FirstTimes later;
    ASSERT_TRUE(ReadFirstTimes(init, second, base_ / "second.mp4", earlier));
    ASSERT_TRUE(ReadFirstTimes(init, third, base_ / "third.mp4", later));
    EXPECT_NEAR(earlier.video_ms, 1000.0, 1.0);
    EXPECT_NEAR(earlier.video_end_ms, later.video_ms, 1.0) << "the second piece ends where the third begins";
}

TEST_F(AgentMediaSegmentPiecesTest, TwoAudioSelectionsAreTwoFiles) {
    std::string own;
    std::string first;
    std::string again;
    ASSERT_FALSE(Segment(2, 4, -1, &own).empty());
    ASSERT_FALSE(Segment(2, 4, 0, &first).empty());
    ASSERT_FALSE(Segment(2, 4, 0, &again).empty());
    EXPECT_NE(own, first) << "the file's own audio and track 0 are two pieces, so two names";
    EXPECT_EQ(first, again) << "the same request still finds the same file";
}

TEST_F(AgentMediaSegmentPiecesTest, AReorderedPictureKeepsOneFramesDurationPerPicture) {
    ASSERT_TRUE(WriteReorderedRecording(recording_));
    const std::string init = Segment(0, 4);
    const std::string second = Segment(2, 4);  // [1000, 2000): the GOP at 960 and the ones after it
    ASSERT_FALSE(init.empty());
    ASSERT_FALSE(second.empty());
    ASSERT_TRUE(WriteAll(base_ / "second.mp4", init + second));
    AVFormatContext* input = nullptr;
    ASSERT_GE(avformat_open_input(&input, (base_ / "second.mp4").string().c_str(), nullptr, nullptr), 0);
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> owner(input, [](AVFormatContext* context) {
        avformat_close_input(&context);
    });
    ASSERT_GE(avformat_find_stream_info(input, nullptr), 0);
    AVPacket* packet = av_packet_alloc();
    ASSERT_NE(packet, nullptr);
    int pictures = 0;
    while (av_read_frame(input, packet) >= 0) {
        const AVStream* stream = input->streams[packet->stream_index];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            const int64_t duration_ms = av_rescale_q(packet->duration, stream->time_base, AVRational{1, 1000});
            // A picture is one frame long whatever its place in decode order: the successor's presentation time would
            // make an I-frame followed by its P-frame three frames long.
            EXPECT_EQ(duration_ms, kReorderedFrameMs) << "picture " << pictures << " at "
                                                      << av_rescale_q(packet->pts, stream->time_base, {1, 1000});
            ++pictures;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    EXPECT_GT(pictures, 20);
}

}  // namespace

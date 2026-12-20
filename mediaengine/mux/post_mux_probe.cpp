// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "post_mux_probe.h"

#include "mediaengine/mux/mux_invariants.h"

#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

namespace ce::mux {
namespace {

// Both scans are bounded by count, and every blocking read by the caller's deadline.
constexpr int kPostMuxProbeMaxPackets = 512;
constexpr int kPostMuxProbeMaxTailPackets = 16384;
constexpr int64_t kTailUs = 5000000;
constexpr AVRational kMicroseconds{1, 1000000};
constexpr int64_t kUnknown = std::numeric_limits<int64_t>::min();

struct InputCloser {
    void operator()(AVFormatContext* context) const { avformat_close_input(&context); }
};
struct PacketDeleter {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
using InputPtr = std::unique_ptr<AVFormatContext, InputCloser>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct TrackTail {
    int64_t lastPts = kUnknown;
    int64_t lastDuration = 0;
    uint32_t discardSamples = 0;
    int64_t lastPacketSamples = 0;
    int64_t longestPacketSamples = 0;
};

int PostMuxProbeInterrupt(void* opaque) {
    return static_cast<const PostMuxProbeControl*>(opaque)->ShouldCancel() ? 1 : 0;
}

std::string ErrorText(int error) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, text, sizeof(text));
    return text;
}

bool HasTimeBase(const AVStream* stream) {
    return stream->time_base.num > 0 && stream->time_base.den > 0;
}

bool IsMatroskaInput(const AVFormatContext* input) {
    return input && input->iformat && input->iformat->name && std::strstr(input->iformat->name, "matroska") != nullptr;
}

// "00:00:16.938666667"
int64_t ParseDurationTagUs(const char* value) {
    if (!value || !*value)
        return 0;
    char* end = nullptr;
    const long long hours = std::strtoll(value, &end, 10);
    if (!end || *end != ':')
        return 0;
    const long long minutes = std::strtoll(end + 1, &end, 10);
    if (!end || *end != ':')
        return 0;
    const double seconds = std::strtod(end + 1, &end);
    if (seconds < 0.0 || hours < 0 || minutes < 0)
        return 0;
    return std::llround((static_cast<double>(hours * 3600LL + minutes * 60LL) + seconds) * 1000000.0);
}

int64_t TaggedDurationUs(const AVStream* stream) {
    const AVDictionaryEntry* tag = av_dict_get(stream->metadata, "DURATION", nullptr, 0);
    return tag ? ParseDurationTagUs(tag->value) : 0;
}

int64_t StatedStartUs(const AVStream* stream, int64_t firstPacketUs) {
    const bool stated = stream->start_time != AV_NOPTS_VALUE;
    return ChoosePostMuxStreamStartUs(stated ? av_rescale_q(stream->start_time, stream->time_base, kMicroseconds) : 0,
                                      stated, firstPacketUs == kUnknown ? 0 : firstPacketUs,
                                      firstPacketUs != kUnknown);
}

// Where a track starts when it does not say so itself.
std::vector<int64_t> ReadFirstPackets(AVFormatContext* input, const PostMuxProbeControl* control) {
    std::vector<int64_t> first(input->nb_streams, kUnknown);
    const auto allKnown = [&] {
        for (unsigned i = 0; i < input->nb_streams; ++i) {
            const AVStream* stream = input->streams[i];
            if (stream->codecpar->codec_type != AVMEDIA_TYPE_UNKNOWN && stream->start_time == AV_NOPTS_VALUE &&
                first[i] == kUnknown)
                return false;
        }
        return true;
    };
    if (allKnown())
        return first;
    av_seek_frame(input, -1, 0, AVSEEK_FLAG_BACKWARD);
    const PacketPtr packet(av_packet_alloc());
    for (int read = 0; packet && read < kPostMuxProbeMaxPackets && !allKnown(); ++read) {
        if ((control && control->ShouldCancel()) || av_read_frame(input, packet.get()) < 0)
            break;
        const size_t index = static_cast<size_t>(packet->stream_index);
        if (index < first.size() && packet->pts != AV_NOPTS_VALUE && HasTimeBase(input->streams[index])) {
            const int64_t startUs = av_rescale_q(packet->pts, input->streams[index]->time_base, kMicroseconds);
            first[index] = first[index] == kUnknown ? startUs : std::min(first[index], startUs);
        }
        av_packet_unref(packet.get());
    }
    return first;
}

// The last packet of every audio track. False when the end of the file was not reached.
bool ReadTails(AVFormatContext* input, int64_t expectedEndUs, const PostMuxProbeControl* control,
               std::vector<TrackTail>* tails, std::string* note) {
    tails->assign(input->nb_streams, {});
    int result = avformat_seek_file(input, -1, std::numeric_limits<int64_t>::min(),
                                    std::max<int64_t>(0, expectedEndUs - kTailUs),
                                    std::numeric_limits<int64_t>::max(), AVSEEK_FLAG_BACKWARD);
    const PacketPtr packet(av_packet_alloc());
    int read = 0;
    while (result >= 0 && packet && read < kPostMuxProbeMaxTailPackets && !(control && control->ShouldCancel())) {
        result = av_read_frame(input, packet.get());
        if (result < 0)
            break;
        ++read;
        const size_t index = static_cast<size_t>(packet->stream_index);
        if (index < tails->size() && packet->pts != AV_NOPTS_VALUE && packet->pts >= (*tails)[index].lastPts) {
            const AVStream* stream = input->streams[index];
            const int rate = stream->codecpar->sample_rate;
            if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && rate > 0 && HasTimeBase(stream)) {
                TrackTail& tail = (*tails)[index];
                tail.lastPts = packet->pts;
                tail.lastDuration = std::max<int64_t>(0, packet->duration);
                tail.discardSamples = TerminalDiscardSamples(packet.get());
                tail.lastPacketSamples = av_rescale_q(tail.lastDuration, stream->time_base, AVRational{1, rate});
                tail.longestPacketSamples = std::max(tail.longestPacketSamples, tail.lastPacketSamples);
            }
        }
        av_packet_unref(packet.get());
    }
    if (result == AVERROR_EOF)
        return true;
    *note = "the end of the file was not reached: result=" + std::to_string(result) +
            " packets=" + std::to_string(read) + " limit=" + std::to_string(kPostMuxProbeMaxTailPackets);
    return false;
}

ProbedTrack ProbeAudio(const AVStream* stream, int64_t statedStartUs, int64_t statedUs, bool matroskaTagged,
                       const TrackTail* tail) {
    ProbedTrack track;
    const int rate = stream->codecpar->sample_rate;
    track.statedEndUs = statedStartUs + statedUs;
    track.endUs = track.statedEndUs;
    track.initialPaddingSamples = static_cast<uint64_t>(std::max(0, stream->codecpar->initial_padding));
    track.toleranceUs = ComputeAudioMuxRoundingToleranceUs(rate, stream->time_base.num, stream->time_base.den);
    if (!tail)
        return track;
    track.terminalPaddingSamples =
        ComputeResidualTerminalDiscardSamples(tail->discardSamples, tail->lastPacketSamples, tail->longestPacketSamples);
    if (matroskaTagged) {
        track.endUs = std::max<int64_t>(0, statedStartUs) +
                      ComputeDecodedAudioDurationUs(statedUs, rate, track.initialPaddingSamples,
                                                    track.terminalPaddingSamples);
    } else if (tail->lastPts != kUnknown && rate > 0) {
        const int64_t discard = av_rescale_q(static_cast<int64_t>(track.terminalPaddingSamples), AVRational{1, rate},
                                             stream->time_base);
        track.endUs = av_rescale_q(tail->lastPts + tail->lastDuration - discard, stream->time_base, kMicroseconds);
    }
    return track;
}

}  // namespace

bool PostMuxProbeControl::ShouldCancel() const {
    return cancel.load(std::memory_order_acquire) || (deadlineTickMs > 0 && GetTickCount64() >= deadlineTickMs);
}

uint32_t TerminalDiscardSamples(const AVPacket* packet) {
    if (!packet)
        return 0;
    size_t size = 0;
    const uint8_t* skip = av_packet_get_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    return skip && size >= 8 ? AV_RL32(skip + 4) : 0;
}

bool ReadRecordingEnds(const std::string& filename, const PostMuxProbeControl* control, RecordingEnds* ends,
                       int64_t expectedDurationUs) {
    *ends = {};
    AVFormatContext* probeCtx = avformat_alloc_context();
    if (!probeCtx) {
        ends->note = "no memory";
        return false;
    }
    if (control) {
        probeCtx->interrupt_callback.callback = PostMuxProbeInterrupt;
        probeCtx->interrupt_callback.opaque = const_cast<PostMuxProbeControl*>(control);
    }
    int result = avformat_open_input(&probeCtx, filename.c_str(), nullptr, nullptr);
    if (result < 0) {  // FFmpeg has freed the context
        ends->note = "open failed: " + ErrorText(result);
        return false;
    }
    const InputPtr input(probeCtx);
    result = avformat_find_stream_info(input.get(), nullptr);
    if (result < 0) {
        ends->note = "no stream info: " + ErrorText(result);
        return false;
    }

    const std::vector<int64_t> firstPackets = ReadFirstPackets(input.get(), control);
    const int64_t tailHintUs =
        expectedDurationUs > 0 ? expectedDurationUs : (input->duration == AV_NOPTS_VALUE ? 0 : input->duration);
    std::vector<TrackTail> tails;
    ends->tailRead = ReadTails(input.get(), tailHintUs, control, &tails, &ends->note);
    if (control && control->ShouldCancel()) {
        ends->note = "cancelled";
        return false;
    }
    const bool isMatroska = IsMatroskaInput(input.get());
    for (unsigned i = 0; i < input->nb_streams; ++i) {
        const AVStream* stream = input->streams[i];
        const AVMediaType type = stream->codecpar->codec_type;
        if (!HasTimeBase(stream) || (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO))
            continue;
        const int64_t taggedUs = isMatroska ? TaggedDurationUs(stream) : 0;
        const int64_t statedUs =
            taggedUs > 0 ? taggedUs
                         : (stream->duration > 0 ? av_rescale_q(stream->duration, stream->time_base, kMicroseconds) : 0);
        if (statedUs <= 0)
            continue;
        const int64_t startUs = StatedStartUs(stream, firstPackets[i]);
        if (type == AVMEDIA_TYPE_AUDIO) {
            ends->tracks.push_back(
                ProbeAudio(stream, startUs, statedUs, isMatroska && taggedUs > 0, ends->tailRead ? &tails[i] : nullptr));
            continue;
        }
        ProbedTrack track;
        track.video = true;
        track.statedEndUs = startUs + statedUs;
        track.endUs = track.statedEndUs;
        ends->tracks.push_back(track);
    }
    return true;
}

}  // namespace ce::mux

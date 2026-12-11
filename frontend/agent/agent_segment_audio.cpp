// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The audio half of the media_segment body (see agent_segment_audio.h for what it owes and why).
#include "frontend/agent/agent_segment_audio.h"

#if CE_WEBUI_MEDIA_SEGMENT

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

namespace ce::frontend::agent {
namespace {

// The bit rate one channel group carries. 96 kbit/s is transparent for a mono microphone and 160 kbit/s for the stereo
// mix at 48 kHz - the two layouts this unit writes - and both are far inside what a browser decodes.
constexpr int64_t kMonoBitRate = 96000;
constexpr int64_t kStereoBitRate = 160000;
// The encoder's frame when the one it opens names none: AAC-LC's own 1024 samples, and the widest source a decoder may
// hand over - a capture is mono, stereo or 5.1, and anything wider is refused rather than read past its planes.
constexpr int kDefaultFrameSize = 1024;
constexpr int kMaxSourceChannels = 32;

struct PacketCloser {
    void operator()(AVPacket* packet) const {
        if (packet != nullptr)
            av_packet_free(&packet);
    }
};
using Packet = std::unique_ptr<AVPacket, PacketCloser>;

// The layout a segment's sound is written and summed in: mono stays mono, everything else is a stereo pair, and a 5.1
// source is downmixed by swresample rather than refused.
AVChannelLayout LayoutFor(int channels) {
    AVChannelLayout layout = AV_CHANNEL_LAYOUT_MONO;
    if (channels != 1)
        av_channel_layout_default(&layout, 2);
    return layout;
}

int ChannelsOf(const AVCodecParameters& parameters) {
    if (parameters.ch_layout.nb_channels > 0)
        return parameters.ch_layout.nb_channels;
    return 1;  // a demuxer that named no layout: one channel is what a decoder can always open
}

}  // namespace

bool SegmentAudioCopies(AVCodecID codec) {
    // The three codecs the fragmented MP4 muxer writes and every browser family decodes out of MP4. ALAC and PCM are
    // deliberately absent: an ALAC or PCM track in MP4 is a file a page cannot play, so such a track is encoded instead.
    return codec == AV_CODEC_ID_AAC || codec == AV_CODEC_ID_OPUS || codec == AV_CODEC_ID_FLAC;
}

SegmentAudio::SegmentAudio() = default;

SegmentAudio::~SegmentAudio() { Close(); }

void SegmentAudio::Close() {
    for (Track& track : tracks_) {
        if (track.frame != nullptr)
            av_frame_free(&track.frame);
        if (track.resampler != nullptr)
            swr_free(&track.resampler);
        if (track.decoder != nullptr)
            avcodec_free_context(&track.decoder);
    }
    tracks_.clear();
    if (encoder_.frame != nullptr)
        av_frame_free(&encoder_.frame);
    if (encoder_.context != nullptr)
        avcodec_free_context(&encoder_.context);
    window_.clear();
    window_.shrink_to_fit();
    window_capacity_ = 0;
}

bool SegmentAudio::AddCopyStream(const AVStream& stream, SegmentAudioFailure& failure) {
    AVStream* target = avformat_new_stream(output_, nullptr);
    if (target == nullptr || avcodec_parameters_copy(target->codecpar, stream.codecpar) < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    // A copied stream's tag describes the demuxer that read it; the muxer picks its own for the container it writes.
    target->codecpar->codec_tag = 0;
    target->time_base = stream.time_base;
    output_index_ = target->index;
    copied_stream_ = stream.index;
    return true;
}

bool SegmentAudio::AddEncoderStream(SegmentAudioFailure& failure) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == nullptr) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    encoder_.context = avcodec_alloc_context3(codec);
    if (encoder_.context == nullptr) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    AVChannelLayout layout = LayoutFor(channels_);
    encoder_.context->sample_rate = kSegmentAudioSampleRate;
    encoder_.context->sample_fmt = AV_SAMPLE_FMT_FLTP;  // what the AAC encoder takes, and what swresample writes
    encoder_.context->bit_rate = channels_ == 1 ? kMonoBitRate : kStereoBitRate;
    encoder_.context->time_base = AVRational{1, kSegmentAudioSampleRate};
    // The muxer writes the AudioSpecificConfig from the stream's own extradata, so the encoder has to put it there.
    encoder_.context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (av_channel_layout_copy(&encoder_.context->ch_layout, &layout) < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    const int opened = avcodec_open2(encoder_.context, codec, nullptr);
    if (opened < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = opened;
        return false;
    }
    AVStream* target = avformat_new_stream(output_, nullptr);
    if (target == nullptr || avcodec_parameters_from_context(target->codecpar, encoder_.context) < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    target->codecpar->codec_tag = 0;
    target->time_base = encoder_.context->time_base;
    output_index_ = target->index;
    encoder_.frame = av_frame_alloc();
    if (encoder_.frame == nullptr) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    encoder_.frame->format = encoder_.context->sample_fmt;
    encoder_.frame->sample_rate = encoder_.context->sample_rate;
    encoder_.frame_size = encoder_.context->frame_size > 0 ? encoder_.context->frame_size : kDefaultFrameSize;
    encoder_.frame->nb_samples = encoder_.frame_size;
    if (av_channel_layout_copy(&encoder_.frame->ch_layout, &encoder_.context->ch_layout) < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    const int allocated = av_frame_get_buffer(encoder_.frame, 0);
    if (allocated < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = allocated;
        return false;
    }
    return true;
}

bool SegmentAudio::OpenTrack(const AVStream& stream, int stream_index, SegmentAudioFailure& failure) {
    const AVCodec* codec = avcodec_find_decoder(stream.codecpar->codec_id);
    if (codec == nullptr) {
        // A codec this build has no decoder for is a track that cannot be played at all, which is what the Encoder
        // outcome's sentence says; it is never a silent second half of a segment.
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    tracks_.push_back(Track());
    Track& track = tracks_.back();
    track.stream_index = stream_index;
    track.decoder = avcodec_alloc_context3(codec);
    track.frame = av_frame_alloc();
    if (track.decoder == nullptr || track.frame == nullptr) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    int result = avcodec_parameters_to_context(track.decoder, stream.codecpar);
    if (result < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = result;
        return false;
    }
    // The frames a decoder hands back carry the times of the packets it was given, in this time base.
    track.decoder->pkt_timebase = stream.time_base;
    result = avcodec_open2(track.decoder, codec, nullptr);
    if (result < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = result;
        return false;
    }
    AVChannelLayout in_layout = stream.codecpar->ch_layout;
    if (!av_channel_layout_check(&in_layout))
        av_channel_layout_default(&in_layout, ChannelsOf(*stream.codecpar));
    AVChannelLayout out_layout = LayoutFor(channels_);
    // The channel count the converter was opened with is the one a decoded frame carries, so it is what one frame's
    // planes are read as; more channels than a capture has are refused rather than read past.
    track.in_channels = in_layout.nb_channels;
    if (track.in_channels < 1 || track.in_channels > kMaxSourceChannels) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    const int64_t tick = av_rescale_q(1, stream.time_base, AVRational{1, kSegmentAudioSampleRate});
    track.tolerance = std::max<int64_t>(2 * tick, kSegmentAudioSampleRate / 1000);
    result = swr_alloc_set_opts2(&track.resampler, &out_layout, AV_SAMPLE_FMT_FLTP, kSegmentAudioSampleRate, &in_layout,
                                 track.decoder->sample_fmt, track.decoder->sample_rate, 0, nullptr);
    if (result < 0 || track.resampler == nullptr) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = result;
        return false;
    }
    result = swr_init(track.resampler);
    if (result < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = result;
        return false;
    }
    return true;
}

SegmentAudioOutcome SegmentAudio::Configure(AVFormatContext& input, AVFormatContext& output, int64_t selection,
                                            int64_t end_ms, SegmentAudioFailure& failure) {
    input_ = &input;
    output_ = &output;
    end_position_ = end_ms > 0 ? (end_ms + kSegmentAudioOverlapMs) * (kSegmentAudioSampleRate / 1000) : 0;
    failure.outcome = SegmentAudioOutcome::Ok;
    failure.code = 0;
    std::vector<int> audio;
    for (unsigned index = 0; index < input.nb_streams; ++index) {
        const AVCodecParameters* parameters = input.streams[index]->codecpar;
        if (parameters != nullptr && parameters->codec_type == AVMEDIA_TYPE_AUDIO)
            audio.push_back(static_cast<int>(index));
    }
    // -1 is the audio the file already holds, so a file that holds none answers a picture-only segment instead of a
    // refusal: that is the answer this op gave before the field existed, and a silent recording is not an error.
    if (selection == -1 && audio.empty())
        return SegmentAudioOutcome::Ok;
    if (audio.empty()) {
        failure.outcome = SegmentAudioOutcome::NoAudio;
        return failure.outcome;
    }
    if (selection < -2 || selection >= static_cast<int64_t>(audio.size())) {
        failure.outcome = SegmentAudioOutcome::OutOfRange;
        failure.available = static_cast<int64_t>(audio.size());
        return failure.outcome;
    }
    // -1 is the file's own first audio stream. A codec a browser plays is copied, and so is one this build has no
    // decoder for: that is the plain re-mux a four-field request always answered, and the field must not have made it a
    // refusal. A codec this build decodes but a browser does not (ALAC, PCM - the runtime's lossless choices) takes the
    // encode path like an ordinal does, because a copy of it is a piece no player can sound.
    if (selection == -1) {
        const AVStream& own = *input.streams[audio.front()];
        if (SegmentAudioCopies(own.codecpar->codec_id) || avcodec_find_decoder(own.codecpar->codec_id) == nullptr)
            return AddCopyStream(own, failure) ? SegmentAudioOutcome::Ok : failure.outcome;
    }
    mixing_ = selection == -2;
    std::vector<int> chosen;
    if (mixing_) {
        chosen = audio;
    } else {
        chosen.push_back(audio[selection == -1 ? 0 : static_cast<size_t>(selection)]);
    }
    channels_ = 1;
    for (const int index : chosen) {
        if (ChannelsOf(*input.streams[index]->codecpar) > 1)
            channels_ = 2;
    }
    if (!mixing_ && SegmentAudioCopies(input.streams[chosen.front()]->codecpar->codec_id))
        return AddCopyStream(*input.streams[chosen.front()], failure) ? SegmentAudioOutcome::Ok : failure.outcome;
    if (!AddEncoderStream(failure))
        return failure.outcome;
    for (const int index : chosen) {
        if (!OpenTrack(*input.streams[index], index, failure))
            return failure.outcome;
    }
    return SegmentAudioOutcome::Ok;
}

void SegmentAudio::SetStart(int64_t stamp, AVRational time_base) {
    start_position_ = av_rescale_q(stamp, time_base, AVRational{1, kSegmentAudioSampleRate});
}

bool SegmentAudio::Wants(int stream_index) const {
    if (copied_stream_ >= 0)
        return stream_index == copied_stream_;
    for (const Track& track : tracks_) {
        if (track.stream_index == stream_index)
            return true;
    }
    return false;
}

bool SegmentAudio::Feed(const AVPacket& packet, SegmentAudioFailure& failure) {
    if (output_index_ < 0)
        return true;  // no sound track at all: the segment is a picture
    if (copied_stream_ >= 0) {
        if (packet.stream_index != copied_stream_)
            return true;
        const AVStream* source = input_->streams[copied_stream_];
        // The pre-roll in front of the piece's picture is the previous piece's sound (SetStart).
        if (start_position_ != INT64_MIN && packet.pts != AV_NOPTS_VALUE &&
            av_rescale_q(packet.pts, source->time_base, AVRational{1, kSegmentAudioSampleRate}) < start_position_)
            return true;
        // The copy keeps the source's own payload: the packet is referenced rather than cloned, and the muxer takes the
        // reference when the write succeeds.
        Packet copy(av_packet_alloc());
        if (!copy || av_packet_ref(copy.get(), &packet) < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            return false;
        }
        av_packet_rescale_ts(copy.get(), source->time_base, output_->streams[output_index_]->time_base);
        copy->stream_index = output_index_;
        const int written = av_interleaved_write_frame(output_, copy.get());
        if (written < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = written;
            return false;
        }
        return true;
    }
    for (Track& track : tracks_) {
        if (track.stream_index != packet.stream_index)
            continue;
        int sent = avcodec_send_packet(track.decoder, &packet);
        if (sent == AVERROR(EAGAIN)) {
            // The decoder holds frames it has not handed out yet: those are read first, and then the packet is sent
            // again - dropping it would be a gap in the sound.
            if (!ReadFrames(track, failure))
                return false;
            sent = avcodec_send_packet(track.decoder, &packet);
        }
        if (sent < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = sent;
            return false;
        }
        return ReadFrames(track, failure);
    }
    return true;
}

bool SegmentAudio::ReadFrames(Track& track, SegmentAudioFailure& failure) {
    for (;;) {
        const int received = avcodec_receive_frame(track.decoder, track.frame);
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF)
            return true;
        if (received < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = received;
            return false;
        }
        const bool framed = OnFrame(track, track.frame, failure);
        av_frame_unref(track.frame);
        if (!framed)
            return false;
    }
}

bool SegmentAudio::OnFrame(Track& track, AVFrame* frame, SegmentAudioFailure& failure) {
    const int capacity = swr_get_out_samples(track.resampler, frame->nb_samples);
    if (capacity <= 0)
        return true;
    track.planar.assign(static_cast<size_t>(capacity) * static_cast<size_t>(channels_), 0.0f);
    uint8_t* out[8] = {};
    for (int channel = 0; channel < channels_; ++channel)
        out[channel] = reinterpret_cast<uint8_t*>(track.planar.data() + static_cast<size_t>(channel) * capacity);
    // What the converter still holds from earlier frames comes out ahead of this frame's samples, so the run it answers
    // begins that much before this frame's own time.
    const int64_t delay = swr_get_delay(track.resampler, kSegmentAudioSampleRate);
    // The frame's own plane pointers: one per channel for a planar format, a single interleaved one for a packed format
    // - swr_convert reads exactly as many as the format it was opened with has, which is what extended_data holds.
    const auto* const* planes = const_cast<const uint8_t* const*>(frame->extended_data);
    const int produced = swr_convert(track.resampler, out, capacity, const_cast<const uint8_t**>(planes),
                                     frame->nb_samples);
    if (produced < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = produced;
        return false;
    }
    if (produced == 0)
        return true;
    // The first frame places the track on the output timeline, at the time it carries - a negative one included, which
    // is a codec's own priming and part of the file's timeline. Every later frame continues where the previous one ended
    // unless its own time strays further than the time base's rounding: then a packet was lost or the capture's clock
    // was reset, and following the timestamp is what keeps the track beside the picture and the other tracks.
    if (frame->pts != AV_NOPTS_VALUE) {
        const int64_t stamp =
            av_rescale_q(frame->pts, track.decoder->pkt_timebase, AVRational{1, kSegmentAudioSampleRate}) - delay;
        const int64_t drift = stamp - track.position;
        if (!track.started || drift > track.tolerance || drift < -track.tolerance)
            track.position = stamp;
    }
    track.started = true;
    return PlaceRun(track, produced, capacity, failure);
}

bool SegmentAudio::PlaceRun(Track& track, int produced, int capacity, SegmentAudioFailure& failure) {
    const int64_t position = track.position;
    // The sound of one piece is the range it was asked for: whatever a converter answers with past that end - its own
    // delay, a packet that a container's timestamps put beyond the slice - is dropped rather than written, because what
    // a player appends to the next piece begins where this one stops.
    if (end_position_ > 0 && position >= end_position_)
        return true;
    int samples = produced;
    if (end_position_ > 0 && position + samples > end_position_)
        samples = static_cast<int>(end_position_ - position);
    if (samples <= 0)
        return true;
    SampleRun run;
    run.channel_count = channels_;
    run.samples = samples;
    run.position = position;
    for (int channel = 0; channel < channels_; ++channel)
        run.channels[channel] = track.planar.data() + static_cast<size_t>(channel) * capacity;
    track.position += produced;
    track.covered = std::max(track.covered, position + samples);
    const bool first = !track.placed;
    track.placed = true;
    if (mixing_)
        return MixIn(run, first, failure);
    return Write(run, failure);
}

bool SegmentAudio::FlushTrack(Track& track, SegmentAudioFailure& failure) {
    if (track.resampler == nullptr)
        return true;
    for (;;) {
        const int capacity = swr_get_out_samples(track.resampler, 0);
        if (capacity <= 0)
            return true;
        track.planar.assign(static_cast<size_t>(capacity) * static_cast<size_t>(channels_), 0.0f);
        uint8_t* out[8] = {};
        for (int channel = 0; channel < channels_; ++channel)
            out[channel] = reinterpret_cast<uint8_t*>(track.planar.data() + static_cast<size_t>(channel) * capacity);
        // A null input is the converter's own flush: it answers with the samples its delay still holds, and 0 when it
        // holds none.
        const int produced = swr_convert(track.resampler, out, capacity, nullptr, 0);
        if (produced < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = produced;
            return false;
        }
        if (produced == 0)
            return true;
        if (!track.started)
            return true;  // a converter that never saw a frame has no place on the timeline to answer at
        if (!PlaceRun(track, produced, capacity, failure))
            return false;
    }
}

void SegmentAudio::OpenWindow(int64_t start) {
    window_capacity_ = std::max<int64_t>(4096, kMaxMixWindowMs * kSegmentAudioSampleRate / 1000);
    // The buffer is cleared as the window opens: the emitted blocks are moved down and their slots zeroed again, so
    // every sample past the front is silence that a track may add to.
    window_.assign(static_cast<size_t>(window_capacity_) * static_cast<size_t>(channels_), 0.0f);
    window_start_ = start;
    window_end_ = start;
    window_open_ = true;
}

bool SegmentAudio::MixIn(const SampleRun& input, bool first, SegmentAudioFailure& failure) {
    SampleRun run = input;
    // The window opens once, at the first run, and stays open: it is allocated once per piece, and its front stays the
    // place every track continues from - a window re-opened at a later track's run would put an earlier track's next
    // samples behind it.
    if (!window_open_)
        OpenWindow(run.position);
    if (run.position < window_start_) {
        const int64_t behind = window_start_ - run.position;
        if (!mix_emitted_ && window_end_ - run.position <= window_capacity_) {
            // Nothing has been written yet, so a track whose sound starts before the first run that arrived moves the
            // window back to it: the samples already summed move up, and the front is this run's first sample.
            const int64_t held = window_end_ - window_start_;
            for (int channel = 0; channel < channels_; ++channel) {
                float* base = window_.data() + static_cast<size_t>(channel) * window_capacity_;
                std::memmove(base + behind, base, static_cast<size_t>(held) * sizeof(float));
                std::memset(base, 0, static_cast<size_t>(behind) * sizeof(float));
            }
            window_start_ = run.position;
        } else {
            if (first) {
                // A track's first sound behind the front: the front passed it while it had not started, which only a
                // full window does, so the tracks lie further apart than one window and the samples already written
                // lack this one. Trimming its head would hand the player a mix that is not the recording.
                failure.outcome = SegmentAudioOutcome::Mix;
                return false;
            }
            // A track that is already in the mix and stepped back - its timestamps strayed and the track followed them:
            // the part of this run behind the front is gone, and the rest is summed where it lies.
            if (behind >= run.samples)
                return EmitMix(0, failure);
            for (int channel = 0; channel < channels_; ++channel)
                run.channels[channel] += behind;
            run.samples -= static_cast<int>(behind);
            run.position = window_start_;
        }
    }
    const int64_t position = run.position;
    const int64_t end = position + run.samples;
    if (end > window_start_ + window_capacity_) {
        // The window cannot take this run: the front has to move, which is the one thing a track that has not started
        // cannot be waited for any longer.
        if (!EmitMix(end - window_start_ - window_capacity_, failure))
            return false;
        if (end > window_start_ + window_capacity_) {
            // Two tracks further apart than the window: one segment cannot hold both, and a truncated mix would be a
            // different recording from the one that was asked for.
            failure.outcome = SegmentAudioOutcome::Mix;
            return false;
        }
    }
    if (position > window_end_) {
        // A gap is silence in a mix, not a discontinuity: a track begins where it begins.
        for (int64_t sample = window_end_ - window_start_; sample < position - window_start_; ++sample) {
            for (int channel = 0; channel < channels_; ++channel)
                window_[static_cast<size_t>(channel) * window_capacity_ + static_cast<size_t>(sample)] = 0.0f;
        }
    }
    for (int channel = 0; channel < channels_; ++channel) {
        float* target = window_.data() + static_cast<size_t>(channel) * window_capacity_ + (position - window_start_);
        const float* source = run.channels[channel];
        for (int sample = 0; sample < run.samples; ++sample)
            target[sample] += source[sample];
    }
    window_end_ = std::max(window_end_, end);
    return EmitMix(0, failure);
}

bool SegmentAudio::EmitMix(int64_t required, SegmentAudioFailure& failure) {
    for (;;) {
        if (!window_open_)
            return true;
        // The front is the least advanced sample of every track that can still contribute to this window. A track that
        // has ended contributes silence from wherever it stopped, so it never holds the front back. A track that has
        // started holds the front at its own covered sample, which is what keeps two tracks that begin at different
        // times in step. A track that has not started yet is waited for - its first sound may still be coming, and
        // writing past it would cut that sound off - but only while that wait is free: while the window still has room
        // for it (`required` is 0) rather than for a run the window has to make room for. A track whose packets all lie
        // outside this slice never starts at all, and its silence must not cost the piece its answer.
        int64_t limit = window_end_;
        const bool room = window_end_ < window_start_ + window_capacity_;
        for (const Track& track : tracks_) {
            if (track.ended)
                continue;
            if (!track.started) {
                if (required == 0 && room)
                    limit = window_start_;
                continue;
            }
            limit = std::min(limit, std::max(track.covered, window_start_));
        }
        const int64_t block = limit - window_start_;
        if (block <= 0)
            return true;
        mix_emitted_ = true;
        // Full scale is the edge of a sample, so the sum is clamped where it leaves the window: two tracks that both
        // sit at full scale clip, rather than wrapping into noise or dragging every other track down by a gain.
        for (int channel = 0; channel < channels_; ++channel) {
            float* base = window_.data() + static_cast<size_t>(channel) * window_capacity_;
            for (int64_t sample = 0; sample < block; ++sample) {
                if (base[sample] > 1.0f)
                    base[sample] = 1.0f;
                else if (base[sample] < -1.0f)
                    base[sample] = -1.0f;
            }
        }
        SampleRun run;
        run.channel_count = channels_;
        run.samples = static_cast<int>(block);
        run.position = window_start_;
        for (int channel = 0; channel < channels_; ++channel)
            run.channels[channel] = window_.data() + static_cast<size_t>(channel) * window_capacity_;
        if (!Write(run, failure))
            return false;
        const int64_t remaining = window_end_ - window_start_ - block;
        for (int channel = 0; channel < channels_; ++channel) {
            float* base = window_.data() + static_cast<size_t>(channel) * window_capacity_;
            if (remaining > 0)
                std::memmove(base, base + block, static_cast<size_t>(remaining) * sizeof(float));
            // The freed slots are the only ones the next run may write into, so they are the only ones that have to be
            // clear again - everything past them was already zero when the window opened.
            std::memset(base + remaining, 0, static_cast<size_t>(block) * sizeof(float));
        }
        window_start_ += block;
        window_end_ = window_start_ + remaining;
    }
}

bool SegmentAudio::EnsureWritable(SegmentAudioFailure& failure) {
    if (encoder_.filled != 0)
        return true;  // this frame's buffer was made writable when its first sample went in
    const int writable = av_frame_make_writable(encoder_.frame);
    if (writable < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = writable;
        return false;
    }
    return true;
}

bool SegmentAudio::PadTo(int64_t position, SegmentAudioFailure& failure) {
    while (encoder_.position + encoder_.filled < position) {
        if (!EnsureWritable(failure))
            return false;
        const int room = encoder_.frame_size - encoder_.filled;
        const int chunk = static_cast<int>(std::min<int64_t>(room, position - encoder_.position - encoder_.filled));
        for (int channel = 0; channel < channels_; ++channel) {
            auto* target = reinterpret_cast<float*>(encoder_.frame->data[channel]) + encoder_.filled;
            std::memset(target, 0, static_cast<size_t>(chunk) * sizeof(float));
        }
        encoder_.filled += chunk;
        if (encoder_.filled >= encoder_.frame_size && !SendFrame(failure))
            return false;
    }
    return true;
}

bool SegmentAudio::Write(const SampleRun& run, SegmentAudioFailure& failure) {
    if (encoder_.frame == nullptr || run.samples <= 0)
        return true;
    const int64_t bound = kMaxMixWindowMs * kSegmentAudioSampleRate / 1000;
    if (!encoder_.started || run.position - (encoder_.position + encoder_.filled) > bound) {
        // The encoder starts on the frame grid - the multiples of its frame size from the file's zero - so two pieces
        // that cover the same time encode the same frames and the player's SourceBuffer replaces one with the other
        // exactly. A piece whose picture start is known starts at the grid sample at or before the earlier of that
        // start and this run, padding silence up to the run, and keeps from the first frame that begins at or after the
        // picture's start: the pre-roll in front of it is what the encoder primed on. A piece without one starts at the
        // first grid sample this run reaches and keeps from the frame after it. A jump no capture makes (past a whole
        // window) drops the half frame in the buffer and re-anchors on the next grid sample rather than writing seconds
        // of silence.
        const int64_t size = encoder_.frame_size;
        const auto floor_grid = [size](int64_t sample) {
            return sample >= 0 ? sample / size * size : -((-sample + size - 1) / size * size);
        };
        const auto ceil_grid = [size](int64_t sample) {
            return sample >= 0 ? (sample + size - 1) / size * size : -((-sample) / size * size);
        };
        int64_t grid = ceil_grid(run.position);
        if (!encoder_.started && start_position_ != INT64_MIN) {
            grid = floor_grid(std::min(run.position, start_position_));
            keep_from_ = ceil_grid(start_position_);
        } else if (!encoder_.started) {
            keep_from_ = grid + size;
        }
        encoder_.position = grid;
        encoder_.filled = 0;
        encoder_.started = true;
    }
    const int64_t expected = encoder_.position + encoder_.filled;
    int skip = 0;
    int samples = run.samples;
    if (run.position > expected) {
        // A gap inside one stream is silence: the encoder writes a continuous timeline, so the frames either side of a
        // missing packet stay where their timestamps put them.
        if (!PadTo(run.position, failure))
            return false;
    } else if (run.position < expected) {
        skip = static_cast<int>(std::min<int64_t>(expected - run.position, samples));
        samples -= skip;
        if (samples <= 0)
            return true;
    }
    // One decoded run is as long as the decoder made it - a packet of a PCM capture is thousands of samples - and the
    // encoder takes a fixed frame, so the run is written frame by frame and each full one is sent as it fills.
    while (samples > 0) {
        if (!EnsureWritable(failure))
            return false;
        const int chunk = std::min(encoder_.frame_size - encoder_.filled, samples);
        for (int channel = 0; channel < channels_; ++channel) {
            auto* target = reinterpret_cast<float*>(encoder_.frame->data[channel]) + encoder_.filled;
            std::memcpy(target, run.channels[channel] + skip, static_cast<size_t>(chunk) * sizeof(float));
        }
        encoder_.filled += chunk;
        skip += chunk;
        samples -= chunk;
        if (encoder_.filled >= encoder_.frame_size && !SendFrame(failure))
            return false;
    }
    return true;
}

bool SegmentAudio::SendFrame(SegmentAudioFailure& failure) {
    if (encoder_.context == nullptr || encoder_.frame == nullptr || encoder_.filled <= 0)
        return true;
    if (encoder_.filled < encoder_.frame_size) {
        // A short frame is padded with silence: an AAC frame is a fixed number of samples, and this happens only at the
        // end of a segment, where the padding is the last few milliseconds of a slice that is ending anyway.
        for (int channel = 0; channel < channels_; ++channel) {
            auto* target = reinterpret_cast<float*>(encoder_.frame->data[channel]);
            std::memset(target + encoder_.filled, 0,
                        static_cast<size_t>(encoder_.frame_size - encoder_.filled) * sizeof(float));
        }
        encoder_.filled = encoder_.frame_size;
    }
    encoder_.frame->pts = encoder_.position;
    encoder_.frame->nb_samples = encoder_.frame_size;
    const int sent = avcodec_send_frame(encoder_.context, encoder_.frame);
    if (sent < 0) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = sent;
        return false;
    }
    encoder_.filled = 0;
    // The next frame of this stream begins where this one ended, which is what keeps a stream's own timeline continuous
    // however the runs that filled it were cut.
    encoder_.position += encoder_.frame_size;
    return ReadEncoderPackets(failure);
}

bool SegmentAudio::ReadEncoderPackets(SegmentAudioFailure& failure) {
    Packet packet(av_packet_alloc());
    if (!packet) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        return false;
    }
    for (;;) {
        const int received = avcodec_receive_packet(encoder_.context, packet.get());
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF)
            return true;
        if (received < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = received;
            return false;
        }
        // The encoder's priming frame and the pre-roll before the piece's picture: the previous piece already carries
        // that time (kSegmentAudioOverlapMs), so these packets would only replace its sound with a fade-in.
        if (packet->pts != AV_NOPTS_VALUE && packet->pts < keep_from_) {
            av_packet_unref(packet.get());
            continue;
        }
        // The muxer may have chosen another time base for the stream than the encoder's when it wrote the header.
        av_packet_rescale_ts(packet.get(), encoder_.context->time_base, output_->streams[output_index_]->time_base);
        packet->stream_index = output_index_;
        const int written = av_interleaved_write_frame(output_, packet.get());
        av_packet_unref(packet.get());
        if (written < 0) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = written;
            return false;
        }
    }
}

bool SegmentAudio::Drain(SegmentAudioFailure& failure) {
    if (copied_stream_ >= 0 || output_index_ < 0)
        return true;  // a copy has nothing of its own to flush, and a silent segment has nothing at all
    for (Track& track : tracks_) {
        if (track.decoder == nullptr)
            continue;
        const int sent = avcodec_send_packet(track.decoder, nullptr);
        if (sent < 0 && sent != AVERROR_EOF && sent != AVERROR(EAGAIN)) {
            failure.outcome = SegmentAudioOutcome::Encoder;
            failure.code = sent;
            return false;
        }
        if (!ReadFrames(track, failure))
            return false;
        // The converter holds its own delay: the last samples of this range are still inside it, and a decoder that
        // answered with every frame it had would leave them behind.
        if (!FlushTrack(track, failure))
            return false;
    }
    for (Track& track : tracks_)
        track.ended = true;
    if (mixing_ && !EmitMix(0, failure))
        return false;
    if (encoder_.filled > 0 && !SendFrame(failure))
        return false;
    return FlushEncoder(failure);
}

bool SegmentAudio::FlushEncoder(SegmentAudioFailure& failure) {
    // What the encoder itself still holds: its own delay, which a player would otherwise hear as a gap before the next
    // slice's sound begins.
    const int sent = avcodec_send_frame(encoder_.context, nullptr);
    if (sent < 0 && sent != AVERROR_EOF) {
        failure.outcome = SegmentAudioOutcome::Encoder;
        failure.code = sent;
        return false;
    }
    return ReadEncoderPackets(failure);
}

}  // namespace ce::frontend::agent

#endif  // CE_WEBUI_MEDIA_SEGMENT

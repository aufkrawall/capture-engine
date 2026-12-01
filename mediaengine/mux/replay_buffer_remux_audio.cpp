// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Sample-exact audio cutting for a replay clip.
//
// The clip is [clipStartUs, clipEndUs). Every audio track has to decode to exactly
// `clipEndSamples - clipStartSamples` samples so all tracks (and the video) end together and stay in sync.
//
// Timeline convention of the source stream (the one the audio encoder writes): a packet's pts counts decoded
// samples, and the stream's own `initial_padding` says how many of the first decoded samples are codec priming.
// Audible sample A therefore sits in the packet with pts <= A + priming < pts + duration.
//
// Two mechanisms carry the cut, the same pair the recording path uses:
//   * PCM: exact byte slices. block_align bytes per sample, so leading and trailing samples are cut from the
//     payloads themselves; no container metadata is involved and the result is bit-exact.
//   * Compressed: container-level priming for the head and a discard for the tail.
//       - `initial_padding` (Matroska CodecDelay, MP4/MOV edit-list media_time) drops `frontSkipSamples` decoded
//         samples from the head of the track. The first written packet's pts is 0, so the first *audible* sample of
//         the track is the clip start. For AAC/Opus one preroll packet precedes the straddling one and its samples
//         are simply part of that front skip, which is what gives the decoder the history the first kept frame
//         needs (no start pop/click).
//       - `AV_PKT_DATA_SKIP_SAMPLES` end skip on the last packet (Matroska DiscardPadding) plus
//         `trailing_padding` (the second MP4/MOV edit-list entry) drops `tailSkipSamples` samples from the tail.
//     Both skips stay smaller than one codec frame, which is what the containers can express: an end discard of a
//     whole frame or more is never signalled, the packet is dropped instead.

#include "mediaengine/mux/replay_buffer_internal.h"

#include <algorithm>
#include <limits>

namespace ce::mux {

namespace replay_detail {

namespace {

int64_t PacketDuration(const AudioPacketTiming& timing) {
    return std::max<int64_t>(0, timing.durationSamples);
}

int64_t PacketEnd(const AudioPacketTiming& timing) {
    return timing.samples + PacketDuration(timing);
}

}  // namespace

bool PlanAudioTrack(const StreamDescriptor& stream, const std::vector<AudioPacketTiming>& timings, int64_t clipStartUs,
                    int64_t clipEndUs, AudioTrackPlan* plan) {
    if (!plan || !stream.codecpar || timings.empty())
        return false;
    const int sampleRate = stream.sampleRate > 0 ? stream.sampleRate : stream.codecpar->sample_rate;
    if (sampleRate <= 0)
        return false;

    *plan = AudioTrackPlan{};
    plan->streamIndex = stream.index;
    plan->sampleRate = sampleRate;
    plan->pcm = IsPcmCodec(stream.codecpar);
    plan->clipStartSamples = UsToSamples(clipStartUs, sampleRate);
    plan->clipEndSamples = UsToSamples(clipEndUs, sampleRate);
    if (plan->clipStartSamples == AV_NOPTS_VALUE || plan->clipEndSamples == AV_NOPTS_VALUE)
        return false;
    plan->targetSamples = plan->clipEndSamples - plan->clipStartSamples;
    if (plan->targetSamples <= 0)
        return false;
    // Priming beyond one second is a broken stream description, not a codec delay.
    plan->sourcePriming = plan->pcm ? 0 : std::clamp<int64_t>(stream.codecpar->initial_padding, 0, sampleRate);
    // In decoded-sample space the clip starts `sourcePriming` samples after the audible cut (PCM has no priming).
    const int64_t cutStart = plan->clipStartSamples + plan->sourcePriming;
    const int64_t cutEnd = plan->clipEndSamples + plan->sourcePriming;

    // The packet that contains the clip start. Packets are contiguous, so the search is a scan of the track.
    size_t first = timings.size();
    for (size_t index = 0; index < timings.size(); ++index) {
        const AudioPacketTiming& timing = timings[index];
        if (timing.samples == AV_NOPTS_VALUE || timing.durationSamples <= 0)
            continue;
        if (timing.samples > cutStart)
            break;  // a gap: nothing covers the clip start
        if (PacketEnd(timing) > cutStart) {
            first = index;
            break;
        }
    }
    if (first == timings.size()) {
        // The buffered audio starts after the clip start: fall back to the first packet at or after it, which
        // shortens the front skip but keeps the track usable.
        for (size_t index = 0; index < timings.size(); ++index) {
            if (timings[index].samples >= cutStart) {
                first = index;
                break;
            }
        }
        if (first == timings.size())
            return false;
    }
    // Overlap-add codecs need their predecessor's history for the first kept frame.
    if (!plan->pcm && NeedsDecoderPrerollPacket(stream.codecpar->codec_id) && first > 0)
        --first;

    // The packet that contains the last sample the clip keeps (cutEnd - 1).
    const int64_t lastSample = cutEnd - 1;
    size_t last = timings.size();
    for (size_t index = first; index < timings.size(); ++index) {
        const AudioPacketTiming& timing = timings[index];
        if (timing.durationSamples <= 0)
            continue;
        if (timing.samples > lastSample)
            break;
        if (PacketEnd(timing) > lastSample) {
            last = index;
            break;
        }
    }
    if (last == timings.size()) {
        // The buffered audio ends before the clip does (the encoder trimmed its terminal packet): keep every
        // packet that starts before the end and report the track as inexact.
        for (size_t index = first; index < timings.size(); ++index) {
            if (timings[index].samples != AV_NOPTS_VALUE && timings[index].samples < cutEnd)
                last = index;
            else
                break;
        }
        if (last == timings.size())
            return false;
    }

    plan->firstPacket = first;
    plan->lastPacket = last;
    plan->frontSkipSamples = static_cast<int>(
        std::clamp<int64_t>(cutStart - timings[first].samples, 0, std::numeric_limits<int>::max()));
    plan->tailSkipSamples = std::max<int64_t>(0, PacketEnd(timings[last]) - cutEnd);
    // Shrink the tail until the discard fits inside the last packet, so no container has to discard a whole frame
    // (Matroska DiscardPadding is a within-block discard and the MP4 edit list is a per-track duration).
    while (plan->lastPacket > plan->firstPacket &&
           (timings[plan->lastPacket].samples >= cutEnd ||
            plan->tailSkipSamples >= std::max<int64_t>(timings[plan->lastPacket].durationSamples, 1))) {
        --plan->lastPacket;
        plan->tailSkipSamples = std::max<int64_t>(0, PacketEnd(timings[plan->lastPacket]) - cutEnd);
    }
    plan->structExact = timings[plan->firstPacket].samples <= cutStart &&
                        timings[plan->lastPacket].samples < cutEnd &&
                        PacketEnd(timings[plan->lastPacket]) >= cutEnd &&
                        plan->tailSkipSamples < std::max<int64_t>(timings[plan->lastPacket].durationSamples, 1);
    return true;
}

// Turns a track plan into one action per packet, indexed by the packet's position in the snapshot stream.
void ApplyAudioPlan(const StreamDescriptor& stream, const AudioTrackPlan& plan,
                    const std::vector<AudioPacketTiming>& timings, std::vector<PacketAction>* actions) {
    if (!actions || timings.empty() || plan.streamIndex < 0)
        return;
    const int blockAlign = stream.codecpar ? stream.codecpar->block_align : 0;
    const int64_t firstSamples = timings[plan.firstPacket].samples;
    for (size_t index = 0; index < timings.size(); ++index) {
        const AudioPacketTiming& timing = timings[index];
        if (timing.globalIndex >= actions->size())
            continue;
        PacketAction& action = (*actions)[timing.globalIndex];
        if (index < plan.firstPacket || index > plan.lastPacket || timing.samples == AV_NOPTS_VALUE) {
            action = PacketAction{};
            continue;
        }
        if (plan.pcm) {
            if (blockAlign <= 0 || timing.durationSamples <= 0) {
                action = PacketAction{};
                continue;
            }
            const int64_t keptStart = std::max<int64_t>(timing.samples, plan.clipStartSamples);
            const int64_t keptEnd = std::min<int64_t>(PacketEnd(timing), plan.clipEndSamples);
            const int64_t keepSamples = keptEnd - keptStart;
            if (keepSamples <= 0) {
                action = PacketAction{};
                continue;
            }
            const int64_t leadSamples = keptStart - timing.samples;
            const int64_t keepBytes = std::min<int64_t>(keepSamples * blockAlign, std::max(timing.size, 0));
            action.kind = PacketActionKind::kPcmTrim;
            action.leadBytes = leadSamples * blockAlign;
            action.keepBytes = keepBytes;
            action.pts = keptStart - plan.clipStartSamples;
            const int64_t dtsSamples = timing.dts == AV_NOPTS_VALUE ? timing.samples : timing.dts;
            action.dts = std::max<int64_t>(0, dtsSamples + leadSamples - plan.clipStartSamples);
            action.duration = keepSamples;
            continue;
        }
        action.kind = PacketActionKind::kWrite;
        action.pts = timing.samples - firstSamples;
        const int64_t dtsSamples = timing.dts == AV_NOPTS_VALUE ? timing.samples : timing.dts;
        action.dts = std::max<int64_t>(0, dtsSamples - firstSamples);
        action.duration = std::max<int64_t>(timing.durationSamples, 0);
        if (index == plan.lastPacket && plan.tailSkipSamples > 0)
            action.tailSkipSamples = plan.tailSkipSamples;
    }
}

}  // namespace replay_detail

}  // namespace ce::mux

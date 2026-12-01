// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Pass 1 of a replay save: read every snapshot packet's timestamps, find the common end all tracks are cut to
// (the same decode-order prefix rule recording_recovery.cpp::PlanCut uses), and turn that into one action per
// packet. Nothing is decoded and no payload is read: the plan only needs timestamps, durations and sizes.

#include "mediaengine/mux/replay_buffer_internal.h"

#include "mediaengine/engine/mediaengine.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace ce::mux {

namespace replay_detail {

namespace {

constexpr int64_t kNoEnd = std::numeric_limits<int64_t>::max();

bool Canceled(const volatile long* cancel) {
    return cancel && *cancel != 0;
}

struct SnapshotPacketInfo {
    int streamIndex = -1;
    int64_t pts = AV_NOPTS_VALUE;
    int64_t dts = AV_NOPTS_VALUE;
    int64_t duration = 0;
    int64_t startUs = AV_NOPTS_VALUE;
    int64_t endUs = AV_NOPTS_VALUE;
    int64_t samples = AV_NOPTS_VALUE;
    int64_t dtsSamples = AV_NOPTS_VALUE;
    int64_t durationSamples = 0;
    int size = 0;
};

int AudioSampleRate(const StreamDescriptor& descriptor) {
    if (descriptor.sampleRate > 0)
        return descriptor.sampleRate;
    return descriptor.codecpar ? descriptor.codecpar->sample_rate : 0;
}

}  // namespace

PlanStatus BuildRemuxPlan(ReplaySnapshot& snapshot, std::vector<PacketAction>* actions,
                          std::vector<AudioTrackPlan>* audioPlans, int64_t* clipStartUs, int64_t* commonEndUs,
                          uint64_t* videoPackets, std::string* detail, const volatile long* cancel) {
    if (!actions || !audioPlans || !clipStartUs || !commonEndUs || !videoPackets || !detail)
        return PlanStatus::kFailed;
    actions->clear();
    audioPlans->clear();
    *videoPackets = 0;
    const size_t streamCount = snapshot.streams.size();
    if (snapshot.videoStreamIndex < 0 || static_cast<size_t>(snapshot.videoStreamIndex) >= streamCount ||
        !snapshot.streams[snapshot.videoStreamIndex].video) {
        *detail = "no video stream in the snapshot";
        return PlanStatus::kFailed;
    }

    std::vector<SnapshotPacketInfo> infos;
    std::vector<std::vector<size_t>> perStream(streamCount);
    SnapshotPacketSource source(snapshot);
    while (true) {
        if (Canceled(cancel)) {
            *detail = "canceled";
            return PlanStatus::kCanceled;
        }
        SnapshotPacketView view;
        std::string readDetail;
        if (!source.Next(false, &view, &readDetail)) {
            if (!readDetail.empty()) {
                *detail = readDetail;
                return PlanStatus::kFailed;
            }
            break;
        }
        if (view.streamIndex < 0 || static_cast<size_t>(view.streamIndex) >= streamCount)
            continue;
        const StreamDescriptor& descriptor = snapshot.streams[static_cast<size_t>(view.streamIndex)];
        if (!descriptor.codecpar || (!descriptor.video && !descriptor.audio))
            continue;
        if (descriptor.video && view.sourceIndex < snapshot.firstClipSource)
            continue;  // the carried-over GOP before the clip start only contributes the head audio packet
        SnapshotPacketInfo info;
        info.streamIndex = view.streamIndex;
        info.pts = view.pts;
        info.dts = view.dts;
        info.duration = view.duration;
        info.size = view.size;
        info.startUs = StartUsFromTimestamps(view.pts, view.dts, descriptor.timeBase);
        if (info.startUs == AV_NOPTS_VALUE)
            continue;  // nothing can place this packet on the timeline
        info.endUs = EndUsFromTimestamps(view.pts, view.dts, view.duration, descriptor.timeBase, descriptor.video,
                                         descriptor.avgFrameRate);
        if (info.endUs == AV_NOPTS_VALUE)
            info.endUs = info.startUs;
        if (descriptor.audio) {
            const int sampleRate = AudioSampleRate(descriptor);
            info.samples = TimestampToSamples(view.pts != AV_NOPTS_VALUE ? view.pts : view.dts, descriptor.timeBase,
                                              sampleRate);
            info.dtsSamples = TimestampToSamples(view.dts != AV_NOPTS_VALUE ? view.dts : view.pts, descriptor.timeBase,
                                                 sampleRate);
            info.durationSamples = view.duration > 0
                                       ? std::max<int64_t>(0, TimestampToSamples(view.duration, descriptor.timeBase,
                                                                                sampleRate))
                                       : 0;
        }
        perStream[static_cast<size_t>(view.streamIndex)].push_back(infos.size());
        infos.push_back(info);
    }
    if (infos.empty()) {
        *detail = "no media packets in the snapshot";
        return PlanStatus::kEmpty;
    }

    // Every track that carries packets has to survive the cut: the common end is the earliest track end (the same
    // rule a recovered recording is cut with).
    int64_t commonEnd = kNoEnd;
    for (size_t index = 0; index < streamCount; ++index) {
        const StreamDescriptor& descriptor = snapshot.streams[index];
        if (!descriptor.codecpar || (!descriptor.video && !descriptor.audio))
            continue;
        int64_t streamEndUs = AV_NOPTS_VALUE;
        for (size_t position : perStream[index]) {
            if (infos[position].endUs != AV_NOPTS_VALUE)
                streamEndUs = streamEndUs == AV_NOPTS_VALUE ? infos[position].endUs
                                                            : std::max(streamEndUs, infos[position].endUs);
        }
        if (streamEndUs != AV_NOPTS_VALUE)
            commonEnd = std::min(commonEnd, streamEndUs);
    }
    if (commonEnd == kNoEnd) {
        *detail = "no media packets in the snapshot";
        return PlanStatus::kEmpty;
    }

    // Video ends on a complete frame: the decode-order prefix whose frames all end by the common end. The audio is
    // cut to that frame boundary, so every track ends at the same instant.
    const std::vector<size_t>& videoOrder = perStream[static_cast<size_t>(snapshot.videoStreamIndex)];
    int64_t prefixEndUs = AV_NOPTS_VALUE;
    size_t prefixCount = 0;
    for (size_t position : videoOrder) {
        if (infos[position].endUs > commonEnd)
            break;
        prefixEndUs = prefixEndUs == AV_NOPTS_VALUE ? infos[position].endUs
                                                    : std::max(prefixEndUs, infos[position].endUs);
        ++prefixCount;
    }
    if (prefixEndUs == AV_NOPTS_VALUE) {
        *detail = "no complete video frame before the common end";
        return PlanStatus::kEmpty;
    }
    commonEnd = std::min(commonEnd, prefixEndUs);
    if (commonEnd <= snapshot.clipStartUs) {
        *detail = "clip range is empty";
        return PlanStatus::kEmpty;
    }

    actions->assign(infos.size(), PacketAction{});

    // Video: the decode-order prefix from the keyframe, rebased so the keyframe's pts is 0. The distance between the
    // keyframe's pts and dts (a B-frame reorder delay) is kept, so the container's uniform negative-timestamp shift
    // still lands audio and video on one origin.
    const int64_t videoBase = snapshot.clipStartPts != AV_NOPTS_VALUE ? snapshot.clipStartPts : 0;
    for (size_t order = 0; order < videoOrder.size(); ++order) {
        const size_t position = videoOrder[order];
        const SnapshotPacketInfo& info = infos[position];
        PacketAction& action = (*actions)[position];
        if (order >= prefixCount) {
            action = PacketAction{};
            continue;
        }
        if (info.pts != AV_NOPTS_VALUE && info.pts < videoBase) {
            // A frame decoded after the keyframe but presented before it cannot open the clip.
            action = PacketAction{};
            continue;
        }
        action.kind = PacketActionKind::kWrite;
        action.pts = info.pts - videoBase;
        action.dts = (info.dts != AV_NOPTS_VALUE ? info.dts : info.pts) - videoBase;
        action.duration = info.duration;
        ++(*videoPackets);
    }
    if (*videoPackets == 0) {
        *detail = "no video packet inside the clip range";
        return PlanStatus::kEmpty;
    }

    // Audio: every track is planned to the same common end, so all of them decode to the same sample count.
    for (size_t index = 0; index < streamCount; ++index) {
        const StreamDescriptor& descriptor = snapshot.streams[index];
        if (!descriptor.audio || perStream[index].empty())
            continue;
        const int sampleRate = AudioSampleRate(descriptor);
        if (sampleRate <= 0)
            continue;
        std::vector<AudioPacketTiming> timings;
        timings.reserve(perStream[index].size());
        for (size_t position : perStream[index]) {
            const SnapshotPacketInfo& info = infos[position];
            AudioPacketTiming timing;
            timing.globalIndex = position;
            timing.samples = info.samples;
            timing.dts = info.dtsSamples;
            timing.durationSamples = info.durationSamples;
            timing.size = info.size;
            timings.push_back(timing);
        }
        AudioTrackPlan plan;
        if (!PlanAudioTrack(descriptor, timings, snapshot.clipStartUs, commonEnd, &plan)) {
            DLL_Log("[ReplayBuffer] WARN: audio stream %d could not be cut to the clip range (packets=%zu)",
                    descriptor.index, timings.size());
            AudioTrackPlan degraded;
            degraded.streamIndex = descriptor.index;
            degraded.sampleRate = sampleRate;
            degraded.structExact = false;
            audioPlans->push_back(degraded);
            continue;
        }
        ApplyAudioPlan(descriptor, plan, timings, actions);
        audioPlans->push_back(plan);
    }

    *clipStartUs = snapshot.clipStartUs;
    *commonEndUs = commonEnd;
    return PlanStatus::kPlanned;
}

}  // namespace replay_detail

}  // namespace ce::mux

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Snapshot selection and lifetime: which GOP opens the clip, the ref-counted share of every packet the clip will
// carry, and the out-of-line pImpl handle the public header exposes. The work under the ring mutex is a few pointer
// copies and one av_packet_clone per packet - no payload is copied, and in disk mode only the chunk guards are
// pinned, so live buffering continues while a save streams out.

#include "mediaengine/mux/replay_buffer_internal.h"

#include "mediaengine/engine/mediaengine.h"

#include <algorithm>
#include <utility>

namespace ce::mux {

namespace replay_detail {

namespace {

// The GOP whose keyframe is the latest one at or before the target start. Buffering less than the configured window
// means every buffered GOP belongs to the clip, so the oldest keyframe opens it.
size_t SelectStartGop(const std::vector<BufferedGop>& gops, int64_t latestEndUs, int64_t durationUs) {
    const int64_t targetStartUs = std::max<int64_t>(0, latestEndUs - durationUs);
    for (size_t index = gops.size(); index-- > 0;) {
        const int64_t startUs = gops[index].videoStartUs;
        if (startUs != AV_NOPTS_VALUE && startUs <= targetStartUs)
            return index;
    }
    return 0;
}

}  // namespace

bool BufferState::SnapshotForSave(std::unique_ptr<ReplaySnapshot>& outSnapshot) {
    outSnapshot.reset();
    if (!configured || gops.empty() || latestVideoEndUs == AV_NOPTS_VALUE) {
        DLL_Log("[ReplayBuffer] snapshot refused: no complete video keyframe is buffered yet");
        return false;
    }
    const size_t firstIndex = SelectStartGop(gops, latestVideoEndUs, durationUs);

    auto snapshot = std::make_unique<ReplaySnapshot>();
    if (!snapshot || !snapshot->impl)
        return false;
    ReplaySnapshot::Impl& state = *snapshot->impl;
    state.streams.reserve(streams.size());
    for (const StreamDescriptor& descriptor : streams) {
        StreamDescriptor copy;
        if (!CloneStreamDescriptor(descriptor, &copy)) {
            DLL_Log("[ReplayBuffer] ERROR: snapshot stream metadata could not be cloned");
            return false;
        }
        state.streams.push_back(std::move(copy));
    }
    state.videoStreamIndex = videoStreamIndex;
    state.clipStartUs = gops[firstIndex].videoStartUs;
    state.clipStartPts = gops[firstIndex].videoStartPts;
    state.latestEndUs = latestVideoEndUs;
    state.durationUs = std::max<int64_t>(0, latestVideoEndUs - state.clipStartUs);
    state.diskBacked = diskMode;

    uint64_t bytes = 0;
    uint64_t packets = 0;
    // One GOP before the clip start comes along: the audio packet that straddles the keyframe was pushed while that
    // GOP was active, and without it the clip's first audio frame (and the exact head trim) would be missing. The
    // remux plan only takes audio from it; its video is never written.
    const size_t sourceStart = firstIndex > 0 ? firstIndex - 1 : 0;
    for (size_t index = sourceStart; index < gops.size(); ++index) {
        if (index == firstIndex)
            state.firstClipSource = state.sources.size();
        const BufferedGop& gop = gops[index];
        ReplaySnapshot::Impl::Source source;
        if (gop.chunk) {
            source.chunk = gop.chunk;  // the chunk file outlives eviction and reset until this snapshot lets go
            bytes += gop.chunkBytes;
            packets += gop.packetCount;
        }
        for (const BufferedPacket& buffered : gop.packets) {
            AVPacket* clone = av_packet_clone(buffered.packet);
            if (!clone) {
                DLL_Log("[ReplayBuffer] ERROR: snapshot packet could not be retained (out of memory)");
                return false;  // `snapshot` releases every share and pin taken so far
            }
            source.packets.push_back(clone);
            bytes += buffered.bytes;
            ++packets;
        }
        if (source.chunk || !source.packets.empty())
            state.sources.push_back(std::move(source));
    }
    state.bytes = bytes;
    state.packetCount = packets;
    if (state.sources.empty() || state.durationUs <= 0) {
        DLL_Log("[ReplayBuffer] snapshot refused: the selected window is empty (gops=%zu start_ms=%lld end_ms=%lld)",
                gops.size(), static_cast<long long>(state.clipStartUs / 1000),
                static_cast<long long>(state.latestEndUs / 1000));
        return false;
    }

    DLL_Log("[ReplayBuffer] snapshot_taken storage=%s clip_start_ms=%lld duration_ms=%lld packets=%llu bytes=%llu "
            "sources=%zu clip_source=%zu disk_backed=%d clear_after_save=%d",
            diskMode ? "disk" : "ram", static_cast<long long>(state.clipStartUs / 1000),
            static_cast<long long>(state.durationUs / 1000), static_cast<unsigned long long>(state.packetCount),
            static_cast<unsigned long long>(state.bytes), state.sources.size(), state.firstClipSource,
            state.diskBacked ? 1 : 0, config.clearAfterSave ? 1 : 0);
    outSnapshot = std::move(snapshot);
    if (config.clearAfterSave)
        ClearBuffered();
    return true;
}

}  // namespace replay_detail

// The public pImpl handle. Defined here so replay_buffer.h stays a complete-but-opaque type for every other TU.
ReplaySnapshot::ReplaySnapshot() : impl(std::make_unique<Impl>()) {}

ReplaySnapshot::~ReplaySnapshot() {
    if (!impl)
        return;
    for (Impl::Source& source : impl->sources) {
        for (AVPacket* packet : source.packets)
            av_packet_free(&packet);
        source.packets.clear();
        source.chunk.reset();  // deletes the .rbuf file when this was the last owner
    }
    impl->sources.clear();
    for (replay_detail::StreamDescriptor& descriptor : impl->streams)
        descriptor.Release();
    impl->streams.clear();
}

ReplaySnapshot::ReplaySnapshot(ReplaySnapshot&& other) noexcept : impl(std::move(other.impl)) {}

ReplaySnapshot& ReplaySnapshot::operator=(ReplaySnapshot&& other) noexcept {
    if (this != &other)
        impl = std::move(other.impl);  // the previous Impl is destroyed, releasing its packets and chunk pins
    return *this;
}

}  // namespace ce::mux

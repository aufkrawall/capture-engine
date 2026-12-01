// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Disk-mode ring behaviour: closing a GOP into an immutable chunk, enforcing the byte budget and the free-space
// reserve, and streaming a snapshot's chunks back out. Only the GOP that is still accumulating stays in RAM.

#include <windows.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include "common/logging/log_meter.h"
#include "mediaengine/engine/mediaengine.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace ce::mux {

namespace replay_detail {

namespace {

AVPacket* MaterializeChunkPacket(const ChunkFileImage& image, const ChunkPacketRecord& record, std::string* detail) {
    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        *detail = "out of memory";
        return nullptr;
    }
    if (av_new_packet(packet, record.size) < 0) {
        av_packet_free(&packet);
        *detail = "packet allocation failed";
        return nullptr;
    }
    if (record.size > 0)
        std::memcpy(packet->data, image.bytes.data() + record.payloadOffset, static_cast<size_t>(record.size));
    packet->stream_index = record.streamIndex;
    packet->flags = record.flags;
    packet->pts = record.pts;
    packet->dts = record.dts;
    packet->duration = record.duration;
    for (const ChunkSideData& sideData : record.sideData) {
        if (sideData.data.empty())
            continue;
        uint8_t* target =
            av_packet_new_side_data(packet, static_cast<AVPacketSideDataType>(sideData.type), sideData.data.size());
        if (!target) {
            *detail = "side data allocation failed";
            av_packet_free(&packet);
            return nullptr;
        }
        std::memcpy(target, sideData.data.data(), sideData.data.size());
    }
    return packet;
}

}  // namespace

// -----------------------------------------------------------------------------------------------------------------
// Sealing
// -----------------------------------------------------------------------------------------------------------------

bool BufferState::SealGop(BufferedGop& gop) {
    if (gop.sealed)
        return true;
    if (!diskMode || directory.empty())
        return false;
    if (gop.packets.empty()) {
        gop.sealed = true;
        return true;
    }
    const std::filesystem::path file = ChunkFilePath(directory, processId, sessionId, gop.gopId);
    uint64_t bytes = 0;
    std::string detail;
    if (!WriteChunkFile(file, processId, sessionId, gop.gopId, gop.videoStartPts, gop.videoStartUs, gop.packets, &bytes,
                        &detail)) {
        // The data stays in RAM and the snapshot path still reads it from there: a full or dead volume degrades the
        // buffer into a RAM ring instead of losing the window.
        storageWriteError = true;
        if (ce::log_meter::ShouldLogCadence(++writeErrorLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] ERROR: replay chunk write failed file=%s gop=%u packets=%zu reason=%s "
                    "(the GOP stays in RAM)",
                    LogPath(file).c_str(), gop.gopId, gop.packets.size(), detail.c_str());
        }
        return false;
    }
    gop.chunk = std::make_shared<DiskChunkGuard>(file, bytes);
    gop.sealed = true;
    gop.chunkBytes = bytes;
    diskBytes += bytes;
    for (BufferedPacket& buffered : gop.packets) {
        ramBytes -= std::min<uint64_t>(ramBytes, buffered.bytes);
        ReleasePacket(buffered);
    }
    gop.packets.clear();
    gop.bytes = 0;
    return true;
}

void BufferState::CloseActiveGop() {
    if (!diskMode || gops.empty())
        return;
    // Every GOP present when a new keyframe arrives is closed: its packets become an immutable chunk.
    for (BufferedGop& gop : gops) {
        if (!gop.sealed)
            SealGop(gop);
    }
    EnforceDiskCaps(true);
}

void BufferState::EnforceDiskCaps(bool forceProbe) {
    if (!diskMode)
        return;
    bool trimmed = false;
    auto evictFrontChunk = [this]() -> bool {
        if (gops.size() < 2)
            return false;  // the active GOP is never evicted
        const BufferedGop& front = gops.front();
        if (!front.sealed || !front.chunk)
            return false;
        if (front.chunk.use_count() > 1)
            return false;  // a running save pinned it; its data cannot vanish under that reader
        DropOldestGop();
        return true;
    };

    if (config.maxDiskBytes > 0) {
        while (diskBytes > config.maxDiskBytes) {
            if (!evictFrontChunk())
                break;
            trimmed = true;
        }
    }

    const uint64_t nowMs = GetTickCount64();
    const bool probe = forceProbe || lastFreeSpaceProbeMs == 0 ||
                       nowMs - lastFreeSpaceProbeMs >= kDiskFreeSpaceProbeIntervalMs;
    if (probe && config.diskFreeSafetyReserveBytes > 0) {
        lastFreeSpaceProbeMs = nowMs;
        uint64_t freeBytes = 0;
        if (!QueryFreeBytes(directory, &freeBytes)) {
            if (ce::log_meter::ShouldLogCadence(++diskCapLogs, 3, 64)) {
                DLL_Log("[ReplayBuffer] WARN: free space of the replay buffer volume is unknown: %s",
                        LogPath(directory).c_str());
            }
        } else {
            while (freeBytes < config.diskFreeSafetyReserveBytes) {
                const uint64_t before = diskBytes;
                if (!evictFrontChunk())
                    break;
                trimmed = true;
                freeBytes += before - diskBytes;
            }
        }
    }

    if (trimmed) {
        trimmedByDiskCap = true;
        if (ce::log_meter::ShouldLogCadence(++diskCapLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] WARNING: disk budget reached cap_bytes=%llu buffered_bytes=%llu chunks=%zu "
                    "free_reserve_bytes=%llu (the replay window is shorter than configured)",
                    static_cast<unsigned long long>(config.maxDiskBytes),
                    static_cast<unsigned long long>(diskBytes), gops.size(),
                    static_cast<unsigned long long>(config.diskFreeSafetyReserveBytes));
        }
    }
}

// -----------------------------------------------------------------------------------------------------------------
// Snapshot packet source
// -----------------------------------------------------------------------------------------------------------------

SnapshotPacketSource::SnapshotPacketSource(ReplaySnapshot& snapshot) : snapshot_(snapshot) {}

SnapshotPacketSource::~SnapshotPacketSource() {
    ReleaseImage();
}

void SnapshotPacketSource::ReleaseImage() {
    image_.Clear();
    imageLoaded_ = false;
    if (packet_)
        av_packet_free(&packet_);
}

void SnapshotPacketSource::Rewind() {
    ReleaseImage();
    sourceIndex_ = 0;
    packetIndex_ = 0;
}

bool SnapshotPacketSource::LoadCurrentChunk(std::string* detail) {
    if (sourceIndex_ >= snapshot_.sources.size())
        return false;
    const ReplaySnapshot::Source& source = snapshot_.sources[sourceIndex_];
    if (!source.chunk)
        return false;
    std::string reason;
    if (!LoadChunkFile(source.chunk->path, &image_, &reason)) {
        *detail = "chunk " + LogPath(source.chunk->path) + ": " + (reason.empty() ? "unreadable" : reason);
        return false;
    }
    imageLoaded_ = true;
    packetIndex_ = 0;
    return true;
}

bool SnapshotPacketSource::Next(bool materialize, SnapshotPacketView* out, std::string* detail) {
    if (!out)
        return false;
    while (sourceIndex_ < snapshot_.sources.size()) {
        ReplaySnapshot::Source& source = snapshot_.sources[sourceIndex_];
        if (source.chunk) {
            if (!imageLoaded_ && !LoadCurrentChunk(detail))
                return false;
            if (packetIndex_ < image_.packets.size()) {
                const ChunkPacketRecord& record = image_.packets[packetIndex_++];
                *out = SnapshotPacketView{};
                out->streamIndex = record.streamIndex;
                out->flags = record.flags;
                out->pts = record.pts;
                out->dts = record.dts;
                out->duration = record.duration;
                out->size = record.size;
                out->sourceIndex = sourceIndex_;
                if (materialize) {
                    if (packet_)
                        av_packet_free(&packet_);
                    packet_ = MaterializeChunkPacket(image_, record, detail);
                    if (!packet_)
                        return false;
                    out->packet = packet_;
                }
                return true;
            }
            ReleaseImage();
            ++sourceIndex_;
            packetIndex_ = 0;
            continue;
        }
        if (packetIndex_ < source.packets.size()) {
            AVPacket* packet = source.packets[packetIndex_++];
            *out = SnapshotPacketView{};
            out->streamIndex = packet->stream_index;
            out->flags = packet->flags;
            out->pts = packet->pts;
            out->dts = packet->dts;
            out->duration = packet->duration;
            out->size = packet->size;
            out->sourceIndex = sourceIndex_;
            if (materialize)
                out->packet = packet;
            return true;
        }
        ++sourceIndex_;
        packetIndex_ = 0;
    }
    return false;
}

}  // namespace replay_detail

}  // namespace ce::mux

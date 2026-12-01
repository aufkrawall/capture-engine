// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Disk-mode ring behaviour: closing a GOP into an immutable chunk, publishing the chunk files a writer produced
// outside the ring mutex, enforcing the byte budget and the free-space reserve, and streaming a snapshot's chunks
// back out. Only the GOP that is still accumulating stays in RAM; chunk writes and free-space queries run outside
// the ring mutex.

#include <windows.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include "common/logging/log_meter.h"
#include "mediaengine/engine/mediaengine.h"

#include <algorithm>
#include <cstring>
#include <utility>

extern "C" {
#include <libavutil/intreadwrite.h>
}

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

// AV_PKT_DATA_SKIP_SAMPLES carries a 32-bit start skip then a 32-bit end skip. Only the end skip is a packing fact
// the plan has to know before it can read a packet's payload: it is the samples the encoder trimmed off the packet's
// declared duration.
int64_t EndSkipSamplesOf(const std::vector<ChunkSideData>& sideData) {
    for (const ChunkSideData& entry : sideData) {
        if (entry.type == AV_PKT_DATA_SKIP_SAMPLES && entry.data.size() >= 10)
            return AV_RL32(entry.data.data() + 4);
    }
    return 0;
}

int64_t EndSkipSamplesOf(const AVPacket& packet) {
    size_t size = 0;
    const uint8_t* skip = av_packet_get_side_data(&packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    return skip && size >= 10 ? AV_RL32(skip + 4) : 0;
}

}  // namespace

// -----------------------------------------------------------------------------------------------------------------
// Sealing: queued under the lock, written outside it, published under the lock again
// -----------------------------------------------------------------------------------------------------------------

void BufferState::QueueSeal(BufferedGop& gop) {
    if (!diskMode || directory.empty() || gop.sealed || gop.sealing || gop.packets.empty())
        return;
    PendingChunkSeal seal;
    seal.gopId = gop.gopId;
    seal.processId = processId;
    seal.sessionId = sessionId;
    seal.generation = bufferGeneration;
    seal.videoStartPts = gop.videoStartPts;
    seal.videoStartUs = gop.videoStartUs;
    seal.file = ChunkFilePath(directory, processId, sessionId, gop.gopId);
    seal.packets.reserve(gop.packets.size());
    for (const BufferedPacket& buffered : gop.packets) {
        AVPacket* share = av_packet_clone(buffered.packet);  // a ref, never a payload copy
        if (!share) {
            for (AVPacket* taken : seal.packets)
                av_packet_free(&taken);
            seal.packets.clear();
            storageWriteError = true;
            return;
        }
        seal.packets.push_back(share);
    }
    // The GOP keeps its own packets until the writer reports: a snapshot taken in the meantime still sees them.
    gop.sealing = true;
    pendingSeals.push_back(std::move(seal));
}

std::vector<PendingChunkSeal> BufferState::TakePendingSeals() {
    std::vector<PendingChunkSeal> seals;
    seals.swap(pendingSeals);
    return seals;
}

void BufferState::CompleteSeals(std::vector<PendingChunkSeal>& seals) {
    for (PendingChunkSeal& seal : seals) {
        BufferedGop* gop = nullptr;
        for (BufferedGop& candidate : gops) {
            if (candidate.gopId == seal.gopId) {
                gop = &candidate;
                break;
            }
        }
        const bool obsolete = seal.generation != bufferGeneration || gop == nullptr || gop->sealed;
        if (!seal.written) {
            // A full or dead volume turns the disk ring into a RAM ring instead of losing the window: the packets
            // stay where they are and the next keyframe retries the seal.
            storageWriteError = true;
            if (gop)
                gop->sealing = false;
            if (ce::log_meter::ShouldLogCadence(++writeErrorLogs, 3, 64)) {
                DLL_Log("[ReplayBuffer] ERROR: replay chunk write failed file=%s gop=%u packets=%zu reason=%s "
                        "(the GOP stays in RAM)",
                        LogPath(seal.file).c_str(), seal.gopId, seal.packets.size(), seal.detail.c_str());
            }
        } else if (obsolete) {
            // The ring was reset or cleared, or this GOP is no longer the one that asked: the freshly written file
            // belongs to nobody and must never be attached to a live ring.
            DeleteFileW(seal.file.c_str());
        } else {
            gop->chunk = std::make_shared<DiskChunkGuard>(seal.file, seal.bytes);
            gop->sealed = true;
            gop->sealing = false;
            gop->chunkBytes = seal.bytes;
            diskBytes += seal.bytes;
            for (BufferedPacket& buffered : gop->packets) {
                ramBytes -= std::min<uint64_t>(ramBytes, buffered.bytes);
                ReleasePacket(buffered);
            }
            gop->packets.clear();
            gop->bytes = 0;
        }
        for (AVPacket* packet : seal.packets)
            av_packet_free(&packet);
        seal.packets.clear();
    }
    EnforceDiskCaps();
}

void BufferState::CloseActiveGop() {
    if (!diskMode || gops.empty())
        return;
    // Every GOP present when a new keyframe arrives is closed: its packets become an immutable chunk.
    for (BufferedGop& gop : gops) {
        if (!gop.sealed)
            QueueSeal(gop);
    }
}

void BufferState::EnforceDiskCaps() {
    if (!diskMode || config.maxDiskBytes == 0)
        return;
    bool trimmed = false;
    while (diskBytes > config.maxDiskBytes) {
        if (gops.size() < 2)
            break;  // the active GOP is never evicted
        const BufferedGop& front = gops.front();
        if (!front.sealed || !front.chunk)
            break;
        if (front.chunk.use_count() > 1)
            break;  // a running save pinned it; its data cannot vanish under that reader
        DropOldestGop();
        trimmed = true;
    }
    if (trimmed) {
        trimmedByDiskCap = true;
        if (ce::log_meter::ShouldLogCadence(++diskCapLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] WARNING: disk budget reached cap_bytes=%llu buffered_bytes=%llu chunks=%zu "
                    "(the replay window is shorter than configured)",
                    static_cast<unsigned long long>(config.maxDiskBytes),
                    static_cast<unsigned long long>(diskBytes), gops.size());
        }
    }
}

void BufferState::ApplyFreeSpaceReserve(bool queried, uint64_t freeBytes) {
    if (!diskMode || config.diskFreeSafetyReserveBytes == 0)
        return;
    if (!queried) {
        if (ce::log_meter::ShouldLogCadence(++diskCapLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] WARN: free space of the replay buffer volume is unknown: %s",
                    LogPath(directory).c_str());
        }
        return;
    }
    bool trimmed = false;
    while (freeBytes < config.diskFreeSafetyReserveBytes) {
        if (gops.size() < 2)
            break;  // the active GOP is never evicted
        const BufferedGop& front = gops.front();
        if (!front.sealed || !front.chunk || front.chunk.use_count() > 1)
            break;
        const uint64_t before = diskBytes;
        DropOldestGop();
        trimmed = true;
        freeBytes += before - diskBytes;
    }
    if (trimmed) {
        trimmedByDiskCap = true;
        if (ce::log_meter::ShouldLogCadence(++diskCapLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] WARNING: free-space reserve reached reserve_bytes=%llu buffered_bytes=%llu "
                    "chunks=%zu free_bytes=%llu (the replay window is shorter than configured)",
                    static_cast<unsigned long long>(config.diskFreeSafetyReserveBytes),
                    static_cast<unsigned long long>(diskBytes), gops.size(),
                    static_cast<unsigned long long>(freeBytes));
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
    if (!snapshot_.impl)
        return false;
    const std::vector<ReplaySnapshot::Impl::Source>& sources = snapshot_.impl->sources;
    if (sourceIndex_ >= sources.size())
        return false;
    const ReplaySnapshot::Impl::Source& source = sources[sourceIndex_];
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
    if (!out || !snapshot_.impl)
        return false;
    const std::vector<ReplaySnapshot::Impl::Source>& sources = snapshot_.impl->sources;
    while (sourceIndex_ < sources.size()) {
        const ReplaySnapshot::Impl::Source& source = sources[sourceIndex_];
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
                out->endSkipSamples = EndSkipSamplesOf(record.sideData);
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
            out->endSkipSamples = EndSkipSamplesOf(*packet);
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

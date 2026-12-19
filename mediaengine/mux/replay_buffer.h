// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include "common/config/mp4_mode.h"
#include "common/config/replay_buffer_config.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace ce::mux {

// Snapshot taken from a live ReplayBuffer for asynchronous remuxing to disk.
// In RAM mode, packets hold ref-counted AVBufferRef shares (zero payload copy);
// in Disk mode, immutable GOP chunk files are pinned until this snapshot is destroyed.
//
// A complete, movable pImpl handle: every TU that includes only this header can own a
// std::unique_ptr<ReplaySnapshot> (std::default_delete needs a complete type), while the fields stay private in
// replay_buffer_internal.h. The destructor, constructor and moves are defined out-of-line in
// replay_buffer_snapshot.cpp.
struct ReplaySnapshot {
    struct Impl;
    ReplaySnapshot();
    ~ReplaySnapshot();
    ReplaySnapshot(ReplaySnapshot&&) noexcept;
    ReplaySnapshot& operator=(ReplaySnapshot&&) noexcept;
    ReplaySnapshot(const ReplaySnapshot&) = delete;
    ReplaySnapshot& operator=(const ReplaySnapshot&) = delete;

    std::unique_ptr<Impl> impl;
};

class ReplayBuffer {
public:
    struct Config {
        uint32_t durationSeconds = ce::replay::kDefaultDurationSeconds;
        ce::replay::StorageMode storage = ce::replay::StorageMode::kRam;
        // Directory for temporary disk-backed ring chunks (used only when storage == kDisk).
        // Never touched in kRam mode.
        std::filesystem::path bufferDirectory;
        // Hard RAM cap in bytes (kRam mode). Oldest GOPs are evicted to stay within budget;
        // kRam mode NEVER spills to disk.
        uint64_t maxMemoryBytes = 1024ULL * 1024ULL * 1024ULL;
        // Optional hard disk cap in bytes (kDisk mode, 0 = duration-bounded + free-space safety reserve).
        uint64_t maxDiskBytes = 0;
        // Minimum free space preserved on the buffer drive in kDisk mode.
        uint64_t diskFreeSafetyReserveBytes = ce::replay::kDiskFreeSafetyReserveBytes;
        bool clearAfterSave = false;
    };

    struct SaveOptions {
        std::filesystem::path outputDirectory;
        std::string container = "mkv";
        std::string activeProfile;
        ce::config::Mp4Mode mp4Mode = ce::config::kDefaultMp4Mode;
        int configuredFps = 0;
        bool useVfr = false;
    };

    struct Stats {
        int64_t bufferedDurationUs = 0;
        uint64_t bufferedBytes = 0;
        uint32_t gopCount = 0;
        uint64_t packetCount = 0;
        uint32_t diskChunkCount = 0;
        bool trimmedByMemoryCap = false;
        bool trimmedByDiskCap = false;
        bool storageWriteError = false;
    };

    struct SaveResult {
        bool saved = false;
        bool empty = false;
        bool videoDegraded = false;
        bool audioDegraded = false;
        std::string outputPath;
        int64_t durationUs = 0;
        uint64_t videoPackets = 0;
        std::string errorDetail;
    };

    ReplayBuffer();
    ~ReplayBuffer();
    ReplayBuffer(const ReplayBuffer&) = delete;
    ReplayBuffer& operator=(const ReplayBuffer&) = delete;

    // Configures stream metadata from `templateCtx` (codecpar, time_base, avg_frame_rate, metadata)
    // and prepares the RAM or Disk backing store. In kRam mode no filesystem paths are touched.
    // Returns false if parameters are invalid or (in kDisk mode) the buffer directory cannot be created.
    bool Configure(const Config& config, const AVFormatContext* templateCtx, int videoStreamIndex);

    // Pushes one already-encoded packet whose timestamps are in `templateCtx->streams[packet->stream_index]->time_base`.
    // Thread-safe with SnapshotForSave() and GetStats().
    bool PushPacket(const AVPacket* packet);

    // Takes an instantaneous snapshot of the last `durationSeconds` ending at the latest common A/V point,
    // starting at a video keyframe boundary. Returns false if no complete video keyframe is buffered yet.
    // When config.clearAfterSave is true, clears the rolling buffer after taking the snapshot.
    bool SnapshotForSave(std::unique_ptr<ReplaySnapshot>& outSnapshot);

    // Remuxes a snapshot into an atomically published collision-safe output file (`capture_replay_*` or
    // `<Profile>_replay_*`). Safe to run concurrently on a background worker thread while PushPacket continues.
    // Guarantees clean keyframe start, decode-order video prefix, and sample-exact matching start/end across
    // all audio codecs (AAC, ALAC, FLAC, Opus, PCM) in MKV, MP4, and MOV containers.
    static SaveResult WriteSnapshotToFile(std::unique_ptr<ReplaySnapshot> snapshot, const SaveOptions& options,
                                          const volatile long* cancel = nullptr);

    Stats GetStats() const;
    bool IsConfigured() const;

    // Releases all buffered packets and removes any temporary disk chunks owned by this buffer.
    // Safe to call even while a previously taken ReplaySnapshot is still being saved (pinned chunks
    // are deleted when the snapshot releases them).
    void Reset();

    // Deletes orphaned temporary disk-buffer files (`ce_replay_buf_p<pid>_*`) left behind by dead processes.
    // Never touches files belonging to live processes. Returns number of removed files.
    static uint32_t CleanupStaleDiskBuffers(const std::filesystem::path& bufferDirectory);

    // Default buffer directory used when [ReplayBuffer] buffer_dir is empty in kDisk mode.
    static std::filesystem::path DefaultDiskBufferDirectory();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ce::mux

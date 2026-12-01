// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace ce::replay {

enum class StorageMode : uint8_t {
    kRam = 0,
    kDisk = 1,
};

inline constexpr uint32_t kMinDurationSeconds = 5;
inline constexpr uint32_t kMaxDurationSeconds = 3600;
inline constexpr uint32_t kDefaultDurationSeconds = 30;

inline constexpr uint32_t kMinMemoryMb = 64;
inline constexpr uint32_t kMaxMemoryMb = 65536;
inline constexpr uint32_t kAutoMemoryFloorMb = 256;
inline constexpr uint32_t kAutoMemoryCeilingMb = 4096;

inline constexpr uint32_t kMinDiskMb = 256;
inline constexpr uint32_t kMaxDiskMb = 1048576;
inline constexpr uint64_t kDiskFreeSafetyReserveBytes = 1024ULL * 1024ULL * 1024ULL;  // 1 GiB

inline constexpr int kDefaultReplayKeyframeIntervalSeconds = 2;

struct Config {
    bool autoStart = false;
    uint32_t durationSeconds = kDefaultDurationSeconds;
    StorageMode storage = StorageMode::kRam;
    // Disk buffer directory (used only when storage == kDisk). Empty = default temp subfolder.
    std::string bufferDir;
    // Output directory for saved replay clips. Empty = inherit [Output] output_dir.
    std::string outputDir;
    // RAM cap (used when storage == kRam). When auto, derived from physical & available RAM.
    bool maxMemoryAuto = true;
    uint32_t maxMemoryMb = 0;
    // Disk cap (used when storage == kDisk). When auto, bounded by duration + free-space safety reserve.
    bool maxDiskAuto = true;
    uint32_t maxDiskMb = 0;
    // Clear the rolling buffer after saving a clip so consecutive saves do not overlap.
    bool clearAfterSave = false;
    // Automatically resume replay buffering after a regular recording finishes if it was active before.
    bool resumeAfterRecording = true;

    bool operator==(const Config& other) const = default;
    bool operator!=(const Config& other) const = default;
};

inline const char* StorageModeToString(StorageMode mode) {
    return mode == StorageMode::kDisk ? "disk" : "ram";
}

inline bool TryParseStorageMode(std::string_view raw, StorageMode& out) {
    std::string lowered;
    lowered.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (!std::isspace(ch))
            lowered.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lowered == "ram" || lowered == "memory" || lowered == "mem") {
        out = StorageMode::kRam;
        return true;
    }
    if (lowered == "disk" || lowered == "file" || lowered == "storage") {
        out = StorageMode::kDisk;
        return true;
    }
    return false;
}

// Safe automatic RAM ceiling for replay buffering: min(25% total physical RAM, 50% currently available RAM),
// clamped to [kAutoMemoryFloorMb, kAutoMemoryCeilingMb] so a high-bitrate replay buffer never starves the game
// or forces paging onto the SSD.
inline uint32_t ComputeAutoMaxMemoryMb(uint64_t totalPhysBytes, uint64_t availPhysBytes) {
    constexpr uint64_t kBytesPerMb = 1024ULL * 1024ULL;
    const uint64_t quarterTotalMb = (totalPhysBytes / 4ULL) / kBytesPerMb;
    const uint64_t halfAvailMb = (availPhysBytes / 2ULL) / kBytesPerMb;
    const uint64_t candidate = availPhysBytes > 0 ? std::min(quarterTotalMb, halfAvailMb) : quarterTotalMb;
    if (candidate < kAutoMemoryFloorMb)
        return kAutoMemoryFloorMb;
    if (candidate > kAutoMemoryCeilingMb)
        return kAutoMemoryCeilingMb;
    return static_cast<uint32_t>(candidate);
}

// Resolve effective RAM budget in bytes. Always returns at least kMinMemoryMb * 1 MiB.
inline uint64_t ResolveMaxMemoryBytes(const Config& cfg, uint64_t totalPhysBytes, uint64_t availPhysBytes) {
    constexpr uint64_t kBytesPerMb = 1024ULL * 1024ULL;
    const uint32_t mb = cfg.maxMemoryAuto ? ComputeAutoMaxMemoryMb(totalPhysBytes, availPhysBytes)
                                          : std::clamp(cfg.maxMemoryMb, kMinMemoryMb, kMaxMemoryMb);
    return static_cast<uint64_t>(mb) * kBytesPerMb;
}

// Resolve explicit disk budget in bytes, or 0 when auto (meaning duration-bounded + free-space reserve).
inline uint64_t ResolveMaxDiskBytes(const Config& cfg) {
    if (cfg.maxDiskAuto || cfg.maxDiskMb == 0)
        return 0;
    constexpr uint64_t kBytesPerMb = 1024ULL * 1024ULL;
    return static_cast<uint64_t>(std::clamp(cfg.maxDiskMb, kMinDiskMb, kMaxDiskMb)) * kBytesPerMb;
}

// Rough upper-bound estimate of encoded bytes for `durationSeconds` (+1 GOP margin) at the given bitrates,
// used for startup diagnostics and RAM-pressure advisories.
inline uint64_t EstimateBufferBytes(uint32_t durationSeconds, int64_t videoBitsPerSecond, uint32_t audioTrackCount,
                                    int64_t audioBitsPerSecondPerTrack = 320000,
                                    uint32_t keyframeIntervalSeconds = kDefaultReplayKeyframeIntervalSeconds) {
    const uint64_t effectiveSeconds =
        static_cast<uint64_t>(std::clamp(durationSeconds, kMinDurationSeconds, kMaxDurationSeconds)) +
        static_cast<uint64_t>(std::clamp(keyframeIntervalSeconds, 1u, 10u));
    const uint64_t videoBps = videoBitsPerSecond > 0 ? static_cast<uint64_t>(videoBitsPerSecond) : 0ULL;
    const uint64_t audioBps = audioBitsPerSecondPerTrack > 0
                                  ? static_cast<uint64_t>(audioBitsPerSecondPerTrack) * audioTrackCount
                                  : 0ULL;
    const uint64_t totalBytesPerSec = (videoBps + audioBps + 7ULL) / 8ULL;
    return totalBytesPerSec * effectiveSeconds;
}

// Replay buffering needs periodic keyframes so saved clips can start cleanly within one GOP of the requested
// duration. When [Video] keyframe_interval=0 ("encoder decides"), use 2 seconds for replay sessions.
inline int ResolveReplayKeyframeIntervalSeconds(int configuredKeyframeInterval) {
    return configuredKeyframeInterval > 0 ? configuredKeyframeInterval : kDefaultReplayKeyframeIntervalSeconds;
}

}  // namespace ce::replay

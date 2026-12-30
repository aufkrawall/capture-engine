// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// How long each sensor read of the sensors helper takes, for whoever wants to look (the web UI's Sensor read times card).
// A mapping of its own, named after the controller, because no game needs it: the shared memory of the hook stays as it is.
// The helper creates and writes it, the runtime opens it for one look at a time. A look also asks for readings while no
// game runs: `wantedUntilMs`, which the helper compares with its own clock (GetTickCount64 is the same in every process).

#include "common/ipc/shared_defs_detail/abi_constants_and_config.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>

namespace ce::sensor_times {

// One read of the helper. The first ones are the metrics of sensor_selection_policy.h, in its order, when a value is read
// on its own; then what is read together, and the usage values.
enum class Read : uint32_t {
    CpuTemperature = 0,
    GpuTemperature,
    CpuPackagePower,
    GpuPackagePower,
    GpuFan,
    CpuCoreClock,
    GpuCoreClock,
    GpuMemoryClock,
    GpuVoltage,
    GpuHotspotTemperature,
    GpuMemoryTemperature,
    CpuMaxCoreClock,
    LibraryCpu,      // everything LibreHardwareMonitor reads of the CPU
    LibraryGpu,      // everything it reads of the GPUs
    LibraryHotspot,  // the hotspot of RTX 50 cards through PawnIO
    CpuUsage,
    CoreUsage,
    MemoryUsage,
    GpuUsage,
    GpuEngines,  // the per-process GPU counters
    VramUsage,
    Count
};
inline constexpr size_t kReadCount = static_cast<size_t>(Read::Count);
inline constexpr size_t kMetricReads = static_cast<size_t>(Read::LibraryCpu);

inline constexpr const char* kReadNames[] = {
    "cpu_temperature",  "gpu_temperature",  "cpu_package_power", "gpu_package_power",
    "gpu_fan",          "cpu_core_clock",   "gpu_core_clock",    "gpu_memory_clock",
    "gpu_voltage",      "gpu_hotspot_temperature", "gpu_memory_temperature", "cpu_max_core_clock",
    "library_cpu",      "library_gpu",      "library_hotspot",   "cpu_usage",
    "core_usage",       "memory_usage",     "gpu_usage",         "gpu_engines",
    "vram_usage",
};
static_assert(std::size(kReadNames) == kReadCount);

enum class Source : uint32_t { Windows = 0, Nvml, Nvapi, Library, Count };
inline constexpr const char* kSourceNames[] = {"windows", "nvml", "nvapi", "library"};
static_assert(std::size(kSourceNames) == static_cast<size_t>(Source::Count));

struct Times {
    uint32_t samples = 0;  // of the last kWindow reads; 0: never read
    uint32_t lastUs = 0;
    uint32_t typicalUs = 0;  // the median of them
    uint32_t highestUs = 0;
    uint32_t source = 0;   // Source
    uint32_t metrics = 0;  // bit per metric: the values this read serves; 0 for the usage values
};

struct Snapshot {
    uint64_t updatedMs = 0;  // GetTickCount64 of the last publication
    uint32_t pollIntervalMs = 0;
    uint32_t reserved = 0;
    std::array<Times, kReadCount> reads{};
};

// The last reads of each kind. One thread.
class Recorder {
public:
    static constexpr size_t kWindow = 60;

    void Add(Read read, Source source, uint32_t metrics, uint32_t us) {
        const size_t index = static_cast<size_t>(read);
        if (index >= kReadCount)
            return;
        History& history = histories_[index];
        history.us[history.next] = us;
        history.next = (history.next + 1) % kWindow;
        history.count = (std::min)(history.count + 1, kWindow);
        Times& times = times_[index];
        times.samples = static_cast<uint32_t>(history.count);
        times.lastUs = us;
        times.source = static_cast<uint32_t>(source);
        times.metrics = metrics;
    }

    // Forgets every read, for a set of sensors that is opened anew.
    void Clear() { *this = Recorder(); }

    std::array<Times, kReadCount> Current() const {
        std::array<Times, kReadCount> result = times_;
        for (size_t index = 0; index < kReadCount; ++index) {
            const History& history = histories_[index];
            if (history.count == 0)
                continue;
            std::array<uint32_t, kWindow> sorted = history.us;
            std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(history.count));
            result[index].typicalUs = sorted[(history.count - 1) / 2];
            result[index].highestUs = sorted[history.count - 1];
        }
        return result;
    }

private:
    struct History {
        std::array<uint32_t, kWindow> us{};
        size_t next = 0;
        size_t count = 0;
    };
    std::array<History, kReadCount> histories_{};
    std::array<Times, kReadCount> times_{};
};

// "gpu_fan=300/900 ..." for the log.
inline std::string Describe(const Recorder& recorder) {
    std::string text;
    const auto reads = recorder.Current();
    for (size_t index = 0; index < kReadCount; ++index) {
        if (reads[index].samples == 0)
            continue;
        text += (text.empty() ? "" : " ") + std::string(kReadNames[index]) + "=" +
                std::to_string(reads[index].typicalUs) + "/" + std::to_string(reads[index].highestUs);
    }
    return text.empty() ? "none" : text;
}

// The mapping. A reader that meets a publication half-way reads again.
struct SharedBlock {
    static constexpr uint32_t kMagic = 0x54534543;  // "CEST"
    static constexpr uint32_t kVersion = 1;
    std::atomic<uint32_t> magic{0};
    uint32_t version = 0;
    uint32_t size = 0;
    std::atomic<uint32_t> sequence{0};  // odd while a publication is written
    std::atomic<uint64_t> wantedUntilMs{0};
    Snapshot snapshot;
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

inline void GenerateMappingName(wchar_t* name, size_t capacity, uint32_t controllerPid) {
    swprintf(name, capacity, CE_SESSION_NAMESPACE L"SensorTimes_%08X", controllerPid);
}

// The mapping behind both ends below.
class Mapping {
public:
    Mapping() = default;
    ~Mapping() {
        if (block_)
            UnmapViewOfFile(block_);
        if (handle_)
            CloseHandle(handle_);
    }
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;

    bool Open(uint32_t controllerPid, bool create) {
        wchar_t name[64];
        GenerateMappingName(name, std::size(name), controllerPid);
        handle_ = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedBlock), name)
                         : OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
        if (!handle_)
            return false;
        block_ = static_cast<SharedBlock*>(
            MapViewOfFile(handle_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SharedBlock)));
        return block_ != nullptr;
    }
    SharedBlock* Block() const { return block_; }

private:
    HANDLE handle_ = nullptr;
    SharedBlock* block_ = nullptr;
};

// The helper's end.
class Publisher {
public:
    explicit Publisher(uint32_t controllerPid) {
        if (!mapping_.Open(controllerPid, true))
            return;
        SharedBlock& block = *mapping_.Block();
        block.version = SharedBlock::kVersion;
        block.size = sizeof(SharedBlock);
        // A helper that was ended half-way through a publication leaves an odd number to its successor.
        if (block.sequence.load(std::memory_order_relaxed) & 1u)
            block.sequence.fetch_add(1, std::memory_order_release);
        block.magic.store(SharedBlock::kMagic, std::memory_order_release);
    }
    bool Ready() const { return mapping_.Block() != nullptr; }
    void Publish(const Recorder& recorder, uint32_t pollIntervalMs, uint64_t nowMs) {
        SharedBlock* block = mapping_.Block();
        if (!block)
            return;
        Snapshot next;
        next.updatedMs = nowMs;
        next.pollIntervalMs = pollIntervalMs;
        next.reads = recorder.Current();
        block->sequence.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&block->snapshot, &next, sizeof(next));
        block->sequence.fetch_add(1, std::memory_order_release);
    }
    // Somebody is looking.
    bool Wanted(uint64_t nowMs) const {
        const SharedBlock* block = mapping_.Block();
        return block && nowMs < block->wantedUntilMs.load(std::memory_order_acquire);
    }

private:
    Mapping mapping_;
};

// One look, which asks for readings until `wantedUntilMs`. False while no helper publishes.
inline bool Look(uint32_t controllerPid, uint64_t wantedUntilMs, Snapshot& out) {
    Mapping mapping;
    if (!mapping.Open(controllerPid, false))
        return false;
    SharedBlock& block = *mapping.Block();
    if (block.magic.load(std::memory_order_acquire) != SharedBlock::kMagic || block.version != SharedBlock::kVersion ||
        block.size != sizeof(SharedBlock))
        return false;
    block.wantedUntilMs.store(wantedUntilMs, std::memory_order_release);
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const uint32_t before = block.sequence.load(std::memory_order_acquire);
        if (before & 1u) {
            YieldProcessor();
            continue;
        }
        std::memcpy(&out, &block.snapshot, sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (block.sequence.load(std::memory_order_relaxed) == before)
            return true;
    }
    return false;
}

// Times one read with the clock of the machine.
class Stopwatch {
public:
    Stopwatch() { QueryPerformanceCounter(&start_); }
    uint32_t ElapsedUs() const {
        LARGE_INTEGER now;
        LARGE_INTEGER frequency;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        const int64_t us = (now.QuadPart - start_.QuadPart) * 1'000'000 / frequency.QuadPart;
        return static_cast<uint32_t>((std::clamp<int64_t>)(us, 0, UINT32_MAX - 1));
    }

private:
    LARGE_INTEGER start_{};
};

}  // namespace ce::sensor_times

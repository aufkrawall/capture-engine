#pragma once

#include <atomic>
#include <cstdint>

#pragma pack(push, 8)

// System metrics, host to hook. The host collects them so that nothing in the game does (anti-cheat).
struct SharedSystemMetrics {
    // Even while stable, odd while the host is publishing a new snapshot.
    std::atomic<uint32_t> publicationSequence{0};
    std::atomic<float> cpuUsage{0.0f};
    std::atomic<float> ramUsage{0.0f};  // GB
    std::atomic<float> gpuUsage{0.0f};
    std::atomic<float> vramUsage{0.0f};    // MB
    std::atomic<uint64_t> vramTotal{0};    // Bytes
    std::atomic<uint32_t> maxCoreLoad{0};  // NEW: Max single core load
    std::atomic<float> cpuTemperatureC{0.0f};
    std::atomic<float> gpuTemperatureC{0.0f};
    std::atomic<float> cpuPackagePowerW{0.0f};
    std::atomic<float> gpuPackagePowerW{0.0f};
    std::atomic<float> gpuFanRpm{0.0f};
    std::atomic<float> cpuCoreClockMhz{0.0f};
    std::atomic<float> gpuCoreClockMhz{0.0f};
    std::atomic<float> gpuMemoryClockMhz{0.0f};
    std::atomic<float> gpuCoreVoltageV{0.0f};
    std::atomic<uint32_t> validityMask{0};
    std::atomic<uint32_t> sourcePid{0};
    std::atomic<int32_t> adapterLuidLow{0};
    std::atomic<int32_t> adapterLuidHigh{0};
    std::atomic<uint32_t> adapterSource{0};
    std::atomic<float> cpuMaxCoreClockMhz{0.0f};
    std::atomic<float> gpuHotspotTemperatureC{0.0f};
    std::atomic<float> gpuMemoryTemperatureC{0.0f};
};

#pragma pack(pop)

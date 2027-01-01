// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// GPU values of a single NVIDIA GPU straight from NVAPI: fan, core voltage, hotspot, memory temperature, and the board
// power where NVML refuses it. LibreHardwareMonitor asks NVAPI the same questions, but every update of it also runs
// calls nobody wants here, among them power in percent and PCIe throughput, which take many milliseconds each.
// The functions beyond fan and temperature are undocumented; a driver that refuses one leaves the value unavailable.

#include "native_sensors.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace ce::hardware_sensors {

namespace nvapi {

inline constexpr size_t kMaximumGpus = 64;    // NVAPI_MAX_PHYSICAL_GPUS
inline constexpr size_t kNameCharacters = 64;  // NvAPI_ShortString

template <typename T>
constexpr uint32_t StructVersion(uint32_t version) {
    return static_cast<uint32_t>(sizeof(T)) | (version << 16);
}

struct FanCoolersStatus {
    uint32_t version = 0;
    uint32_t count = 0;
    uint32_t reserved[8] = {};
    struct Item {
        uint32_t coolerId;
        uint32_t rpm;
        uint32_t minimumLevel;
        uint32_t maximumLevel;
        uint32_t level;
        uint32_t reserved[8];
    } items[32] = {};
};
static_assert(sizeof(FanCoolersStatus) == 0x6A8);

struct VoltRailsStatus {
    uint32_t version = 0;
    uint32_t reserved[9] = {};
    uint32_t coreMicrovolts = 0;
    uint32_t reservedTail[8] = {};
};
static_assert(sizeof(VoltRailsStatus) == 0x4C && offsetof(VoltRailsStatus, coreMicrovolts) == 0x28);

struct ThermalSensors {
    uint32_t version = 0;
    uint32_t mask = 0;
    int32_t reserved[8] = {};
    int32_t temperatures[32] = {};  // 1/256 degree Celsius
};
static_assert(sizeof(ThermalSensors) == 0xA8);

struct PowerMonitorInfo {
    uint32_t version = 0;
    uint8_t supported = 0;
    uint8_t reserved[0xAA8 - 5] = {};
};
static_assert(sizeof(PowerMonitorInfo) == 0xAA8);

struct PowerMonitorStatus {
    uint32_t version = 0;
    uint32_t channelMask = 0;  // the total needs none
    uint32_t totalMilliwatts = 0;
    uint32_t reserved[4] = {};
    uint32_t channels[32][11] = {};
};
static_assert(sizeof(PowerMonitorStatus) == 0x59C);

}  // namespace nvapi

// The function table, injectable for tests. LoadSystemNvapi() resolves the driver's library or returns an empty table.
// A single function may be missing: its metric is then unavailable.
struct NvapiSensorApi {
    int (*initialize)() = nullptr;
    int (*enumPhysicalGpus)(void**, uint32_t*) = nullptr;
    int (*getFullName)(void*, char*) = nullptr;
    int (*fanCoolersStatus)(void*, nvapi::FanCoolersStatus*) = nullptr;
    int (*tachReading)(void*, uint32_t*) = nullptr;
    int (*voltRailsStatus)(void*, nvapi::VoltRailsStatus*) = nullptr;
    int (*thermalSensors)(void*, nvapi::ThermalSensors*) = nullptr;
    int (*powerMonitorInfo)(void*, nvapi::PowerMonitorInfo*) = nullptr;
    int (*powerMonitorStatus)(void*, nvapi::PowerMonitorStatus*) = nullptr;
};
// The driver's own table, resolved once per process and returned by reference: a single intentional library reference
// that is never released, and an initialization that is repeated only until it once succeeds, so that repeated sensor
// lifecycles neither pile library references up nor repeat NVAPI's process-wide initialization.
const NvapiSensorApi& LoadSystemNvapi();

// Serves the `wanted` metrics listed above, under the same single-GPU rule as OpenNvmlProvider. It serves them also on
// a card that refuses one: LibreHardwareMonitor has no other way to read it, so handing it over would only cost its
// full update. The one exception is the hotspot of Blackwell cards, which the bridge reads through PawnIO. `chosen`
// metrics, whose selector names NVAPI, are served beside other vendors' GPUs too, as in OpenNvmlProvider.
std::unique_ptr<NativeSensorProvider> OpenNvapiProvider(const NvapiSensorApi& api, unsigned int hardwareAdapters,
                                                        MetricMask wanted, MetricMask chosen = 0);

}  // namespace ce::hardware_sensors

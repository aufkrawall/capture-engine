#pragma once

#include "common/config/config.h"
#include "sensor_selection_policy.h"

#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>

namespace ce::hardware_sensors {

class SensorBrokerBackend;

struct SensorValue {
    float value = 0.0f;
    bool valid = false;
    std::string identifier;
};

// How long the bridge took for one sample, in microseconds, by what it reads at once.
struct BridgeReadTimes {
    static constexpr uint32_t kNotRead = UINT32_MAX;
    uint32_t cpuUs = kNotRead;
    uint32_t gpuUs = kNotRead;
    uint32_t hotspotUs = kNotRead;  // the hotspot through PawnIO, not part of gpuUs
};

struct HardwareSensorSnapshot {
    SensorValue cpuTemperature;
    SensorValue gpuTemperature;
    SensorValue cpuPackagePower;
    SensorValue gpuPackagePower;
    SensorValue gpuFan;
    SensorValue cpuCoreClock;
    SensorValue gpuCoreClock;
    SensorValue gpuMemoryClock;
    SensorValue gpuVoltage;
    SensorValue gpuHotspotTemperature;
    SensorValue gpuMemoryTemperature;
    SensorValue cpuMaxCoreClock;
    uint32_t sequence = 0;
    uint64_t receivedTickMs = 0;
    BridgeReadTimes readTimes;  // only from the bridge
};

// The snapshot member and the configured selector behind each entry of policy::kMetrics, in that order. Everything that
// walks the metrics (bridge launcher, parser, elevation service, native sources, diagnostics) reads these two tables.
inline constexpr SensorValue HardwareSensorSnapshot::* kSnapshotFields[] = {
    &HardwareSensorSnapshot::cpuTemperature,        &HardwareSensorSnapshot::gpuTemperature,
    &HardwareSensorSnapshot::cpuPackagePower,       &HardwareSensorSnapshot::gpuPackagePower,
    &HardwareSensorSnapshot::gpuFan,                &HardwareSensorSnapshot::cpuCoreClock,
    &HardwareSensorSnapshot::gpuCoreClock,          &HardwareSensorSnapshot::gpuMemoryClock,
    &HardwareSensorSnapshot::gpuVoltage,            &HardwareSensorSnapshot::gpuHotspotTemperature,
    &HardwareSensorSnapshot::gpuMemoryTemperature,  &HardwareSensorSnapshot::cpuMaxCoreClock,
};
static_assert(std::size(kSnapshotFields) == policy::kMetricCount,
              "Snapshot members and metric definitions must describe the same wire order");

inline constexpr std::string HardwareSensorsConfig::* kSelectorFields[] = {
    &HardwareSensorsConfig::cpuTemperature,       &HardwareSensorsConfig::gpuTemperature,
    &HardwareSensorsConfig::cpuPackagePower,      &HardwareSensorsConfig::gpuPackagePower,
    &HardwareSensorsConfig::gpuFan,               &HardwareSensorsConfig::cpuCoreClock,
    &HardwareSensorsConfig::gpuCoreClock,         &HardwareSensorsConfig::gpuMemoryClock,
    &HardwareSensorsConfig::gpuVoltage,           &HardwareSensorsConfig::gpuHotspotTemperature,
    &HardwareSensorsConfig::gpuMemoryTemperature,
};
static_assert(std::size(kSelectorFields) == policy::kSelectorCount,
              "Configured selectors and metric definitions must describe the same wire order");

enum class BridgeMessageKind : uint8_t {
    Invalid = 0,
    Ready,
    Sample,
    Error,
    // A state worth one log line; samples continue.
    Notice,
    // The read times of the sample that follows, in snapshot.readTimes.
    ReadTimes,
};

struct BridgeMessage {
    BridgeMessageKind kind = BridgeMessageKind::Invalid;
    std::string detail;
    HardwareSensorSnapshot snapshot;
};

// Parses the deliberately small, tab-delimited protocol emitted by the
// first-party native bridge. Every field is bounded before it reaches IPC.
bool ParseBridgeMessage(std::string_view line, BridgeMessage& message);
// The protocol line of `times`; the elevation service appends it to its sample as well.
std::string BuildReadTimesLine(const BridgeReadTimes& times);
bool IsSnapshotFresh(const HardwareSensorSnapshot& snapshot, uint64_t nowTickMs, uint32_t pollIntervalMs);

class LibreHardwareMonitorPlugin {
public:
    explicit LibreHardwareMonitorPlugin(const HardwareSensorsConfig& config);
    ~LibreHardwareMonitorPlugin();

    LibreHardwareMonitorPlugin(const LibreHardwareMonitorPlugin&) = delete;
    LibreHardwareMonitorPlugin& operator=(const LibreHardwareMonitorPlugin&) = delete;

    bool Start();
    void Poll();
    HardwareSensorSnapshot GetSnapshot() const;
    // Called for every sample the bridge accepts, before it replaces the stored snapshot: a poll that drains several
    // queued samples must not overwrite the earlier ones unseen, read times included.
    void SetSampleListener(std::function<void(const HardwareSensorSnapshot&)> listener);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
#ifndef CE_ELEVATION_SERVICE
    std::unique_ptr<SensorBrokerBackend> broker_;
    bool brokerActive_ = false;
#endif
};

}  // namespace ce::hardware_sensors

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Native hardware sensors (libcengine 11, part 7): GPU values straight from the NVIDIA driver (NVML here, NVAPI in
// nvapi_sensors.h) and CPU clocks from Windows, without LibreHardwareMonitor's .NET bridge. HardwareSensorSources combines them with the bridge:
// [HardwareSensors] backend=auto reads natively what a provider on this machine can serve and hands only the rest to
// LibreHardwareMonitor (which is not started at all when nothing is left); native never starts the bridge; lhm is the
// previous behavior. A selector that names its source is read there and nowhere else. Every value keeps the snapshot
// contract of sensor_plugin.h (invalid, never a fake zero).

#include "sensor_plugin.h"
#include "sensor_selection_policy.h"
#include "common/config/hardware_sensor_source.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct HardwareSensorsConfig;

namespace ce::sensor_times {
class Recorder;
}

namespace ce::hardware_sensors {

// Bit per metric index of policy::kMetrics (cpu_max_core_clock included).
using MetricMask = uint32_t;
inline constexpr MetricMask MetricBit(size_t metric) { return MetricMask{1} << metric; }

// What the native providers are asked for: the values on "auto", and those whose selector names one provider.
struct NativeRequest {
    MetricMask automatic = 0;
    MetricMask nvml = 0;
    MetricMask nvapi = 0;
    MetricMask windows = 0;
    MetricMask All() const { return automatic | nvml | nvapi | windows; }
};

class NativeSensorProvider {
public:
    virtual ~NativeSensorProvider() = default;
    virtual const char* Name() const = 0;
    // The word a selector names this provider with; None for one that only serves values on "auto".
    virtual SourceChoice Source() const { return SourceChoice::None; }
    // The metrics this provider reads on this machine (decided when it opened).
    virtual MetricMask Metrics() const = 0;
    // Reads the `wanted` ones of its metrics, and nothing else, into `snapshot`; a failed read leaves a value invalid.
    // Returns the metrics actually attempted: a provider that skips a read under its own backoff names none of them,
    // and only attempts are worth a time.
    virtual MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) = 0;
    // The metrics one read yields together with `metric`: asked for one by one they would cost it several times.
    virtual MetricMask ReadTogether(size_t metric) const { return MetricBit(metric); }
    // The bridge sensor of a metric this provider does not read but whose place it knows, else empty. Naming it spares
    // the bridge the search through all of the GPU's sensors.
    virtual std::string BridgeSensor(size_t metric) const {
        (void)metric;
        return {};
    }
};

// NVIDIA through NVML (nvml.dll from the driver): temperature, board power, core and memory clock. The function table
// is injectable for tests; LoadSystemNvml() resolves the driver's library or returns an empty table.
struct NvmlApi {
    void* module = nullptr;
    int (*init)() = nullptr;
    int (*shutdown)() = nullptr;
    int (*deviceGetCount)(unsigned int*) = nullptr;
    int (*deviceGetHandleByIndex)(unsigned int, void**) = nullptr;
    int (*deviceGetName)(void*, char*, unsigned int) = nullptr;
    int (*deviceGetTemperature)(void*, int, unsigned int*) = nullptr;
    int (*deviceGetPowerUsage)(void*, unsigned int*) = nullptr;
    int (*deviceGetClockInfo)(void*, int, unsigned int*) = nullptr;
};
NvmlApi LoadSystemNvml();
// Serves only a machine whose one hardware GPU is the one NVIDIA GPU: with several GPUs the bridge keeps choosing the
// busiest, as it always has. `hardwareAdapters` counts DXGI adapters that are not software (CountHardwareAdapters).
// Only `wanted` metrics are probed and served. The `chosen` ones, whose selector names NVML, are served beside other
// vendors' GPUs too: the user has said which card is meant. With two NVIDIA GPUs that is still open, so none is.
std::unique_ptr<NativeSensorProvider> OpenNvmlProvider(const NvmlApi& api, unsigned int hardwareAdapters,
                                                       MetricMask wanted, MetricMask chosen = 0);
unsigned int CountHardwareAdapters();

// CPU clocks from Windows performance counters: Processor Frequency (nominal MHz) x % Processor Performance per
// logical processor, the effective clock Task Manager shows; no driver and no elevation needed. Like the bridge's
// policy (cpu_clock_policy.h) the average covers the performance cores of a hybrid CPU, the maximum every core.
struct CpuClockSample {
    bool valid = false;
    float averageMHz = 0.0f;
    float maximumMHz = 0.0f;
};
struct LogicalProcessorPerformance {
    uint16_t group = 0;
    uint8_t number = 0;
    uint8_t efficiencyClass = 0;  // higher = faster cores (GetSystemCpuSetInformation)
    double performancePercent = 0.0;
};
// "<group>,<number>" as the Processor Information counter names a logical processor; false for totals.
bool ParseProcessorInstance(const wchar_t* name, uint16_t* group, uint8_t* number);
CpuClockSample ReduceCpuClocks(double nominalMHz, const std::vector<LogicalProcessorPerformance>& processors);
std::unique_ptr<NativeSensorProvider> OpenCpuClockProvider(std::function<CpuClockSample()> read = {});

// Where each metric comes from.
enum class MetricSource : uint8_t { Off, Native, Bridge, Unavailable };
struct SourcePlan {
    std::array<MetricSource, policy::kMetricCount> sources{};
    std::array<int, policy::kMetricCount> provider{};  // index into the providers for Native, else -1
    bool bridgeNeeded = false;
};

// Pure: the metrics native providers may serve while sensors are on: those set to "auto" unless backend is lhm, and those
// that name a native source.
NativeRequest NativelyWantedMetrics(const HardwareSensorsConfig& config);

// Pure: `config` without the metrics of a hidden CPU or GPU display, which nothing would show.
HardwareSensorsConfig WithoutHiddenSensors(HardwareSensorsConfig config, bool showCpu, bool showGpu);

struct ProviderOffer {
    MetricMask metrics = 0;
    SourceChoice source = SourceChoice::None;
};

// Pure: backend (auto|native|lhm), the requested selectors and what the providers serve -> the plan, plus the
// selectors handed to the bridge (natively served metrics are turned off there). backend decides about "auto" only.
SourcePlan PlanSources(const HardwareSensorsConfig& config, const std::vector<ProviderOffer>& offers,
                       HardwareSensorsConfig* bridgeSelectors);
std::string DescribeSourcePlan(const SourcePlan& plan, const std::vector<std::string>& providerNames);

// The read times of one accepted bridge sample, recorded as it arrives - on the local parser and on the broker's
// drain alike, before the stored snapshot overwrites it, so a poll that drains several queued samples loses none of
// them. Called once per accepted sample: a restarted bridge begins again at sequence 1, and each of its samples is a
// new reading, so nothing here may dedup by sequence. `bridgedCpu`/`bridgedGpu` are the metrics the bridge's CPU and
// GPU reads serve.
void RecordBridgeReadTimes(ce::sensor_times::Recorder* times, MetricMask bridgedCpu, MetricMask bridgedGpu,
                           const HardwareSensorSnapshot& snapshot);

class HardwareSensorSources {
public:
    using ProviderFactory = std::function<std::vector<std::unique_ptr<NativeSensorProvider>>(const NativeRequest&)>;
    // `times`, when given, learns how long every read takes and must outlive this object.
    explicit HardwareSensorSources(const HardwareSensorsConfig& config, ProviderFactory factory = {},
                                   ce::sensor_times::Recorder* times = nullptr);
    ~HardwareSensorSources();
    HardwareSensorSources(const HardwareSensorSources&) = delete;
    HardwareSensorSources& operator=(const HardwareSensorSources&) = delete;

    // Opens the native providers and, when the plan needs it, the bridge. True when any source runs.
    bool Start();
    // Takes the bridge's messages, and reads the native values once per configured poll interval however often it is
    // called.
    void Poll();
    void PollAt(uint64_t nowMs);
    // The latest native values over the bridge's latest snapshot.
    HardwareSensorSnapshot GetSnapshot() const;
    const SourcePlan& Plan() const { return plan_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    SourcePlan plan_;
};

}  // namespace ce::hardware_sensors

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "nvapi_sensors.h"

#include "common/logging/logging.h"
#include "gpu_hotspot.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace ce::hardware_sensors {
namespace {

constexpr int kOk = 0;
constexpr int kNoImplementation = -3;  // NVAPI_NO_IMPLEMENTATION, also reported here for a function that is missing

constexpr size_t kGpuPackagePower = 3;
constexpr size_t kGpuFan = 4;
constexpr size_t kGpuVoltage = 8;
constexpr size_t kGpuHotspot = policy::kGpuHotspotMetric;
constexpr size_t kGpuMemoryTemperature = 10;
constexpr MetricMask kServedMetrics = MetricBit(kGpuPackagePower) | MetricBit(kGpuFan) | MetricBit(kGpuVoltage) |
                                      MetricBit(kGpuHotspot) | MetricBit(kGpuMemoryTemperature);

constexpr uint32_t kHotspotSensor = 1;
constexpr float kThermalUnitsPerDegree = 256.0f;

struct Reading {
    int status = kNoImplementation;
    float value = 0.0f;
};

std::string_view WithoutVendor(std::string_view name) {
    constexpr std::string_view kVendor = "NVIDIA ";
    return name.substr(0, kVendor.size()) == kVendor ? name.substr(kVendor.size()) : name;
}

bool IsGeForceSeries(std::string_view name, std::string_view series) {
    name = WithoutVendor(name);
    return name.substr(0, series.size()) == series;
}

bool IsBlackwell(std::string_view name) {
    return IsGeForceSeries(name, "GeForce RTX 50") || name.find("Blackwell") != std::string_view::npos;
}

// Where a card keeps its memory temperature; the assignment LibreHardwareMonitor uses.
uint32_t MemorySensor(std::string_view name) {
    if (IsGeForceSeries(name, "GeForce RTX 50"))
        return 2;
    return IsGeForceSeries(name, "GeForce RTX 40") ? 7 : 9;
}

class NvapiProvider final : public NativeSensorProvider {
public:
    NvapiProvider(const NvapiSensorApi& api, void* gpu, const std::string& name, MetricMask metrics,
                  bool onlyGpu)
        : api_(api), gpu_(gpu), name_(name), identifier_("native:nvapi:" + name), metrics_(metrics),
          onlyGpu_(onlyGpu) {}

    const char* Name() const override { return "nvapi"; }
    SourceChoice Source() const override { return SourceChoice::Nvapi; }
    MetricMask Metrics() const override { return metrics_; }

    std::string BridgeSensor(size_t metric) const override {
        // The only GPU is LibreHardwareMonitor's first one. Among several the bridge follows the busiest.
        if (!onlyGpu_ || metric != kGpuHotspot || !IsBlackwell(name_))
            return {};
        return GpuHotspotReader::SensorIdentifier("/gpu-nvidia/0");
    }

    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        MetricMask attempted = 0;
        for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
            if (!(wanted & metrics_ & MetricBit(metric)))
                continue;
            History& history = history_[metric];
            // A card that never answers is asked only now and then; a sleeping laptop GPU answers again once awake.
            if (history.failures >= kPatience && ++history.skipped < kRetryInterval)
                continue;
            history.skipped = 0;
            attempted |= MetricBit(metric);
            const Reading reading = Read(metric);
            const policy::MetricDefinition& definition = policy::kMetrics[metric];
            const bool readable = reading.status == kOk && reading.value <= definition.maximum &&
                                  reading.value >= 0.0f && !(definition.rejectZero && reading.value <= 0.0f);
            Report(metric, history, reading, readable);
            history.failures = readable ? 0 : (std::min)(history.failures + 1, kPatience);
            if (!readable)
                continue;
            SensorValue& value = snapshot.*kSnapshotFields[metric];
            value.value = reading.value;
            value.valid = true;
            value.identifier = identifier_;
        }
        return attempted;
    }

private:
    static constexpr uint32_t kPatience = 3;
    static constexpr uint32_t kRetryInterval = 30;
    static constexpr uint32_t kMaximumReports = 6;

    struct History {
        uint32_t failures = 0;
        uint32_t skipped = 0;
        uint32_t reports = 0;
        int status = kOk;
        bool readable = false;
    };

    // Once per change of the outcome, a bounded number of times.
    void Report(size_t metric, History& history, const Reading& reading, bool readable) const {
        const bool changed =
            history.reports == 0 || history.readable != readable || history.status != reading.status;
        if (!changed || history.reports >= kMaximumReports)
            return;
        ++history.reports;
        history.readable = readable;
        history.status = reading.status;
        LogInfo("[Sensors:NVAPI] %s: %s (status=%d value=%.2f)", policy::kMetrics[metric].key,
                readable ? "readable" : "not reported by this card or driver", reading.status, reading.value);
    }

    Reading Read(size_t metric) {
        switch (metric) {
            case kGpuPackagePower:
                return ReadPower();
            case kGpuFan:
                return ReadFan();
            case kGpuVoltage:
                return ReadVoltage();
            case kGpuHotspot:
                return ReadThermal(kHotspotSensor);
            case kGpuMemoryTemperature:
                return ReadThermal(MemorySensor(name_));
            default:
                return {};
        }
    }

    Reading ReadPower() {
        if (!powerSupported_) {
            if (!api_.powerMonitorInfo || !api_.powerMonitorStatus)
                return {};
            nvapi::PowerMonitorInfo info;
            info.version = nvapi::StructVersion<nvapi::PowerMonitorInfo>(1);
            const int status = api_.powerMonitorInfo(gpu_, &info);
            if (status != kOk || !info.supported)
                return {status != kOk ? status : kNoImplementation, 0.0f};
            powerSupported_ = true;
        }
        nvapi::PowerMonitorStatus power;
        power.version = nvapi::StructVersion<nvapi::PowerMonitorStatus>(1);
        const int status = api_.powerMonitorStatus(gpu_, &power);
        return {status, static_cast<float>(power.totalMilliwatts) / 1000.0f};
    }

    Reading ReadFan() const {
        if (api_.fanCoolersStatus) {
            nvapi::FanCoolersStatus coolers;
            coolers.version = nvapi::StructVersion<nvapi::FanCoolersStatus>(1);
            // The first fan, like the bridge's policy: following the fastest would alternate between two idle fans.
            if (api_.fanCoolersStatus(gpu_, &coolers) == kOk && coolers.count > 0)
                return {kOk, static_cast<float>(coolers.items[0].rpm)};
        }
        if (!api_.tachReading)
            return {};
        uint32_t rpm = 0;
        const int status = api_.tachReading(gpu_, &rpm);
        return {status, static_cast<float>(rpm)};
    }

    Reading ReadVoltage() const {
        if (!api_.voltRailsStatus)
            return {};
        nvapi::VoltRailsStatus rails;
        rails.version = nvapi::StructVersion<nvapi::VoltRailsStatus>(1);
        const int status = api_.voltRailsStatus(gpu_, &rails);
        return {status, static_cast<float>(rails.coreMicrovolts) / 1'000'000.0f};
    }

    Reading ReadThermal(uint32_t sensor) const {
        if (!api_.thermalSensors)
            return {};
        nvapi::ThermalSensors thermal;
        thermal.version = nvapi::StructVersion<nvapi::ThermalSensors>(2);
        thermal.mask = 1u << sensor;
        const int status = api_.thermalSensors(gpu_, &thermal);
        return {status, static_cast<float>(thermal.temperatures[sensor]) / kThermalUnitsPerDegree};
    }

    NvapiSensorApi api_;
    void* gpu_;
    std::string name_;
    std::string identifier_;
    MetricMask metrics_;
    bool onlyGpu_;
    bool powerSupported_ = false;
    std::array<History, policy::kMetricCount> history_{};
};

}  // namespace

namespace {
// NVAPI's initialization is process-wide state, so the system table hands out a caching entry point in place of the
// driver's own: a repeated sensor lifecycle must not repeat it. Until one attempt succeeds, each new lifecycle may
// try again - a driver that was not ready yet can answer later.
int (*systemInitialize)() = nullptr;

int InitializeSystemNvapiOnce() {
    static bool initialized = false;
    if (!initialized) {
        const int status = systemInitialize();
        if (status != kOk)
            return status;
        initialized = true;
    }
    return kOk;
}
}  // namespace

const NvapiSensorApi& LoadSystemNvapi() {
    // Resolved once per process: the single library reference below is intentional and never released (the driver's
    // library keeps threads and state of its own); loading it again for every sensor lifecycle would only pile
    // references up and repeat NVAPI's initialization.
    static const NvapiSensorApi api = [] {
        NvapiSensorApi resolved;
        const HMODULE module = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            return resolved;
        using QueryInterface = void*(__cdecl*)(uint32_t);
        const auto query = reinterpret_cast<QueryInterface>(GetProcAddress(module, "nvapi_QueryInterface"));
        if (!query)
            return resolved;
        const auto resolve = [query](uint32_t id, auto* function) {
            *function = reinterpret_cast<std::remove_pointer_t<decltype(function)>>(query(id));
        };
        resolve(0x0150E828, &resolved.initialize);
        resolve(0xE5AC921F, &resolved.enumPhysicalGpus);
        resolve(0xCEEE8E9F, &resolved.getFullName);
        resolve(0x35AED5E8, &resolved.fanCoolersStatus);    // NvAPI_GPU_ClientFanCoolersGetStatus
        resolve(0x5F608315, &resolved.tachReading);         // NvAPI_GPU_GetTachReading
        resolve(0x465F9BCF, &resolved.voltRailsStatus);     // NvAPI_GPU_ClientVoltRailsGetStatus
        resolve(0x65FE3AAD, &resolved.thermalSensors);      // NvAPI_GPU_GetThermalSensors
        resolve(0xC12EB19E, &resolved.powerMonitorInfo);    // NvAPI_GPU_PowerMonitorGetInfo
        resolve(0xF40238EF, &resolved.powerMonitorStatus);  // NvAPI_GPU_PowerMonitorGetStatus
        if (resolved.initialize) {
            systemInitialize = resolved.initialize;
            resolved.initialize = &InitializeSystemNvapiOnce;
        }
        return resolved;
    }();
    return api;
}

std::unique_ptr<NativeSensorProvider> OpenNvapiProvider(const NvapiSensorApi& api, unsigned int hardwareAdapters,
                                                        MetricMask wanted, MetricMask chosen) {
    const bool onlyGpu = hardwareAdapters == 1;
    wanted = ((onlyGpu ? wanted : 0) | chosen) & kServedMetrics;
    if (wanted == 0 || !api.initialize || !api.enumPhysicalGpus || api.initialize() != kOk)
        return nullptr;
    void* gpus[nvapi::kMaximumGpus] = {};
    uint32_t count = 0;
    if (api.enumPhysicalGpus(gpus, &count) != kOk || count != 1) {
        if (count > 1)
            LogInfo("[Sensors] NVAPI not used: nvidia_gpus=%u (which one is meant is open)", count);
        return nullptr;
    }
    char name[nvapi::kNameCharacters] = {};
    if (!api.getFullName || api.getFullName(gpus[0], name) != kOk)
        name[0] = '\0';
    name[sizeof(name) - 1] = '\0';
    const std::string gpuName = name[0] ? name : "GPU 0";
    if (IsBlackwell(gpuName))
        wanted &= ~MetricBit(kGpuHotspot);
    LogInfo("[Sensors] NVAPI opened: device='%s' metrics=0x%x", gpuName.c_str(), wanted);
    return std::make_unique<NvapiProvider>(api, gpus[0], gpuName, wanted, onlyGpu);
}

}  // namespace ce::hardware_sensors

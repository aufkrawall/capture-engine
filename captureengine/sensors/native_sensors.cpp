// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "native_sensors.h"
#include "nvapi_sensors.h"

#include "common/config/config.h"
#include "common/ipc/sensor_read_times.h"
#include "common/logging/logging.h"

#include <windows.h>
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <bit>
#include <cwchar>
#include <cwctype>
#include <string_view>
#include <utility>

namespace ce::hardware_sensors {
namespace {

constexpr int kNvmlSuccess = 0;
constexpr int kNvmlTemperatureGpu = 0;
constexpr int kNvmlClockGraphics = 0;
constexpr int kNvmlClockMemory = 2;

constexpr size_t kGpuTemperature = 1;
constexpr size_t kGpuPackagePower = 3;
constexpr size_t kCpuCoreClock = policy::kCpuCoreClockMetric;
constexpr size_t kGpuCoreClock = 6;
constexpr size_t kGpuMemoryClock = 7;
constexpr size_t kCpuMaxCoreClock = policy::kCpuMaxCoreClockMetric;
static_assert(policy::kMetricCount <= 32, "MetricMask holds one bit per metric");
constexpr MetricMask kNvmlMetrics =
    MetricBit(kGpuTemperature) | MetricBit(kGpuPackagePower) | MetricBit(kGpuCoreClock) | MetricBit(kGpuMemoryClock);
constexpr MetricMask kCpuClockMetrics = MetricBit(kCpuCoreClock) | MetricBit(kCpuMaxCoreClock);

SensorValue& ValueOf(HardwareSensorSnapshot& snapshot, size_t metric) {
    return snapshot.*kSnapshotFields[metric];
}

// The selector a metric follows; the fastest core has none of its own and follows the average's.
std::string& SelectorOf(HardwareSensorsConfig& config, size_t metric) {
    return config.*kSelectorFields[metric == kCpuMaxCoreClock ? kCpuCoreClock : metric];
}

void SetValue(SensorValue& value, float reading, const std::string& identifier) {
    value.value = reading;
    value.valid = true;
    value.identifier = identifier;
}

class NvmlProvider final : public NativeSensorProvider {
public:
    NvmlProvider(NvmlApi api, void* device, const std::string& name, MetricMask metrics)
        : api_(api), device_(device), identifier_("native:nvml:" + name), metrics_(metrics) {}
    ~NvmlProvider() override {
        api_.shutdown();
        if (api_.module)
            FreeLibrary(static_cast<HMODULE>(api_.module));
    }
    const char* Name() const override { return "nvml"; }
    SourceChoice Source() const override { return SourceChoice::Nvml; }
    MetricMask Metrics() const override { return metrics_; }
    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        wanted &= metrics_;
        unsigned int value = 0;
        if ((wanted & MetricBit(kGpuTemperature)) &&
            api_.deviceGetTemperature(device_, kNvmlTemperatureGpu, &value) == kNvmlSuccess)
            SetValue(snapshot.gpuTemperature, static_cast<float>(value), identifier_);
        if ((wanted & MetricBit(kGpuPackagePower)) && api_.deviceGetPowerUsage(device_, &value) == kNvmlSuccess)
            SetValue(snapshot.gpuPackagePower, static_cast<float>(value) / 1000.0f, identifier_);  // mW -> W
        if ((wanted & MetricBit(kGpuCoreClock)) &&
            api_.deviceGetClockInfo(device_, kNvmlClockGraphics, &value) == kNvmlSuccess)
            SetValue(snapshot.gpuCoreClock, static_cast<float>(value), identifier_);
        if ((wanted & MetricBit(kGpuMemoryClock)) &&
            api_.deviceGetClockInfo(device_, kNvmlClockMemory, &value) == kNvmlSuccess)
            SetValue(snapshot.gpuMemoryClock, static_cast<float>(value), identifier_);
        return wanted;  // every wanted metric gets its driver call, whatever it answers
    }

private:
    NvmlApi api_;
    void* device_;
    std::string identifier_;
    MetricMask metrics_;
};

class CpuClockProvider final : public NativeSensorProvider {
public:
    explicit CpuClockProvider(std::function<CpuClockSample()> read) : read_(std::move(read)) {}
    const char* Name() const override { return "pdh"; }
    SourceChoice Source() const override { return SourceChoice::Windows; }
    MetricMask Metrics() const override { return kCpuClockMetrics; }
    MetricMask ReadTogether(size_t) const override { return kCpuClockMetrics; }
    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        const MetricMask attempted = wanted & Metrics();
        if (!attempted)
            return 0;
        // One counter read serves both clocks, and it happened whether it answered or not.
        const CpuClockSample sample = read_();
        if (sample.valid) {
            SetValue(snapshot.cpuCoreClock, sample.averageMHz, "native:pdh:average");
            if (sample.maximumMHz > 0.0f)
                SetValue(snapshot.cpuMaxCoreClock, sample.maximumMHz, "native:pdh:maximum");
        }
        return attempted;
    }

private:
    std::function<CpuClockSample()> read_;
};

// The efficiency class of every logical processor, keyed by group and number.
std::vector<LogicalProcessorPerformance> LogicalProcessors() {
    std::vector<LogicalProcessorPerformance> processors;
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    if (bytes == 0)
        return processors;
    std::vector<BYTE> buffer(bytes);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes, &bytes,
                                    GetCurrentProcess(), 0))
        return processors;
    for (ULONG offset = 0; offset + sizeof(DWORD) * 2 <= bytes;) {
        const auto* entry = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
        if (entry->Size == 0)
            break;
        if (entry->Type == CpuSetInformation) {
            LogicalProcessorPerformance processor;
            processor.group = entry->CpuSet.Group;
            processor.number = entry->CpuSet.LogicalProcessorIndex;
            processor.efficiencyClass = entry->CpuSet.EfficiencyClass;
            processors.push_back(processor);
        }
        offset += entry->Size;
    }
    return processors;
}

class PdhCpuClocks {
public:
    PdhCpuClocks() : processors_(LogicalProcessors()) {
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
            query_ = nullptr;
            return;
        }
        if (PdhAddEnglishCounterW(query_, L"\\Processor Information(*)\\% Processor Performance", 0, &performance_) !=
                ERROR_SUCCESS ||
            PdhAddEnglishCounterW(query_, L"\\Processor Information(_Total)\\Processor Frequency", 0, &frequency_) !=
                ERROR_SUCCESS) {
            PdhCloseQuery(query_);
            query_ = nullptr;
            return;
        }
        PdhCollectQueryData(query_);  // the rate counter's first sample
    }
    ~PdhCpuClocks() {
        if (query_)
            PdhCloseQuery(query_);
    }
    explicit operator bool() const { return query_ != nullptr; }
    CpuClockSample Read() {
        if (!query_ || PdhCollectQueryData(query_) != ERROR_SUCCESS)
            return {};
        PDH_FMT_COUNTERVALUE frequency{};
        if (PdhGetFormattedCounterValue(frequency_, PDH_FMT_DOUBLE, nullptr, &frequency) != ERROR_SUCCESS)
            return {};
        DWORD bytes = 0;
        DWORD count = 0;
        const PDH_STATUS sizing = PdhGetFormattedCounterArrayW(performance_, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
        if (sizing != static_cast<PDH_STATUS>(PDH_MORE_DATA))
            return {};
        std::vector<BYTE> buffer(bytes);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(performance_, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS)
            return {};
        std::vector<LogicalProcessorPerformance> readings;
        readings.reserve(count);
        for (DWORD i = 0; i < count; ++i) {
            LogicalProcessorPerformance reading;
            if (!ParseProcessorInstance(items[i].szName, &reading.group, &reading.number))
                continue;
            for (const LogicalProcessorPerformance& known : processors_) {
                if (known.group == reading.group && known.number == reading.number)
                    reading.efficiencyClass = known.efficiencyClass;
            }
            reading.performancePercent = items[i].FmtValue.doubleValue;
            readings.push_back(reading);
        }
        return ReduceCpuClocks(frequency.doubleValue, readings);
    }

private:
    std::vector<LogicalProcessorPerformance> processors_;
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER performance_ = nullptr;
    PDH_HCOUNTER frequency_ = nullptr;
};

template <typename T>
void Resolve(HMODULE module, const char* name, T* out) {
    *out = reinterpret_cast<T>(GetProcAddress(module, name));
}

}  // namespace

NvmlApi LoadSystemNvml() {
    NvmlApi api;
    // The driver installs nvml.dll in System32; older drivers only below Program Files (NVSMI). Full paths only.
    HMODULE module = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        wchar_t programFiles[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(L"ProgramW6432", programFiles, MAX_PATH);
        if (length > 0 && length < MAX_PATH) {
            const std::wstring path = std::wstring(programFiles) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
            module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
    if (!module)
        return api;
    api.module = module;
    Resolve(module, "nvmlInit_v2", &api.init);
    Resolve(module, "nvmlShutdown", &api.shutdown);
    Resolve(module, "nvmlDeviceGetCount_v2", &api.deviceGetCount);
    Resolve(module, "nvmlDeviceGetHandleByIndex_v2", &api.deviceGetHandleByIndex);
    Resolve(module, "nvmlDeviceGetName", &api.deviceGetName);
    Resolve(module, "nvmlDeviceGetTemperature", &api.deviceGetTemperature);
    Resolve(module, "nvmlDeviceGetPowerUsage", &api.deviceGetPowerUsage);
    Resolve(module, "nvmlDeviceGetClockInfo", &api.deviceGetClockInfo);
    return api;
}

unsigned int CountHardwareAdapters() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
        return 0;
    unsigned int count = 0;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        if (adapter && SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
            ++count;
        if (adapter)
            adapter->Release();
        adapter = nullptr;
    }
    factory->Release();
    return count;
}

std::unique_ptr<NativeSensorProvider> OpenNvmlProvider(const NvmlApi& api, unsigned int hardwareAdapters,
                                                       MetricMask wanted, MetricMask chosen) {
    const auto release = [&api]() {
        if (api.module)
            FreeLibrary(static_cast<HMODULE>(api.module));
    };
    if (!api.init || !api.shutdown || !api.deviceGetCount || !api.deviceGetHandleByIndex ||
        !api.deviceGetTemperature || !api.deviceGetPowerUsage || !api.deviceGetClockInfo ||
        !((wanted | chosen) & kNvmlMetrics)) {
        release();
        return nullptr;
    }
    if (api.init() != kNvmlSuccess) {
        release();
        return nullptr;
    }
    unsigned int count = 0;
    void* device = nullptr;
    const bool counted = api.deviceGetCount(&count) == kNvmlSuccess;
    wanted = ((hardwareAdapters == 1 ? wanted : 0) | chosen) & kNvmlMetrics;
    if (!counted || count != 1 || wanted == 0 ||
        api.deviceGetHandleByIndex(0, &device) != kNvmlSuccess || !device) {
        if (count != 0)
            LogInfo("[Sensors] NVML not used: nvidia_gpus=%u hardware_gpus=%u (the bridge chooses among several)%s",
                    count, hardwareAdapters, chosen ? "; values that name NVML stay unavailable" : "");
        api.shutdown();
        release();
        return nullptr;
    }
    char name[96] = "GPU 0";
    if (api.deviceGetName)
        api.deviceGetName(device, name, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    // A metric the driver refuses at open is left to the next source; the log keeps the driver's reason.
    MetricMask metrics = 0;
    std::string refused;
    const auto probe = [&](size_t metric, auto&& read) {
        if (!(wanted & MetricBit(metric)))
            return;
        unsigned int value = 0;
        const int status = read(&value);
        if (status == kNvmlSuccess)
            metrics |= MetricBit(metric);
        else
            refused += std::string(refused.empty() ? "" : ",") + policy::kMetrics[metric].key + ":" +
                       std::to_string(status);
    };
    probe(kGpuTemperature,
          [&](unsigned int* value) { return api.deviceGetTemperature(device, kNvmlTemperatureGpu, value); });
    probe(kGpuPackagePower, [&](unsigned int* value) { return api.deviceGetPowerUsage(device, value); });
    probe(kGpuCoreClock,
          [&](unsigned int* value) { return api.deviceGetClockInfo(device, kNvmlClockGraphics, value); });
    probe(kGpuMemoryClock,
          [&](unsigned int* value) { return api.deviceGetClockInfo(device, kNvmlClockMemory, value); });
    if (metrics == 0) {
        LogInfo("[Sensors] NVML not used: device='%s' refuses every metric (%s)", name, refused.c_str());
        api.shutdown();
        release();
        return nullptr;
    }
    LogInfo("[Sensors] NVML opened: device='%s' metrics=0x%x refused=%s", name, metrics,
            refused.empty() ? "none" : refused.c_str());
    return std::make_unique<NvmlProvider>(api, device, name, metrics);
}

bool ParseProcessorInstance(const wchar_t* name, uint16_t* group, uint8_t* number) {
    if (!name || !iswdigit(name[0]))
        return false;
    wchar_t* end = nullptr;
    const unsigned long groupValue = wcstoul(name, &end, 10);
    if (!end || *end != L',' || !iswdigit(end[1]) || groupValue > 0xFFFF)
        return false;
    const wchar_t* numberText = end + 1;
    const unsigned long numberValue = wcstoul(numberText, &end, 10);
    if (!end || *end != L'\0' || numberValue > 0xFF)
        return false;
    *group = static_cast<uint16_t>(groupValue);
    *number = static_cast<uint8_t>(numberValue);
    return true;
}

CpuClockSample ReduceCpuClocks(double nominalMHz, const std::vector<LogicalProcessorPerformance>& processors) {
    CpuClockSample sample;
    if (nominalMHz <= 0.0 || processors.empty())
        return sample;
    uint8_t fastestClass = 0;
    uint8_t slowestClass = 0xFF;
    for (const LogicalProcessorPerformance& processor : processors) {
        fastestClass = std::max(fastestClass, processor.efficiencyClass);
        slowestClass = std::min(slowestClass, processor.efficiencyClass);
    }
    double total = 0.0;
    size_t averaged = 0;
    double maximum = 0.0;
    for (const LogicalProcessorPerformance& processor : processors) {
        const double mhz = nominalMHz * processor.performancePercent / 100.0;
        maximum = std::max(maximum, mhz);
        // A hybrid CPU averages its performance cores only, like the bridge's P-core average.
        if (fastestClass != slowestClass && processor.efficiencyClass != fastestClass)
            continue;
        total += mhz;
        ++averaged;
    }
    if (averaged == 0 || total <= 0.0)
        return sample;
    sample.averageMHz = static_cast<float>(total / static_cast<double>(averaged));
    sample.maximumMHz = static_cast<float>(maximum);
    sample.valid = true;
    return sample;
}

std::unique_ptr<NativeSensorProvider> OpenCpuClockProvider(std::function<CpuClockSample()> read) {
    if (read)
        return std::make_unique<CpuClockProvider>(std::move(read));
    auto clocks = std::make_shared<PdhCpuClocks>();
    if (!*clocks) {
        LogInfo("[Sensors] CPU clock counters unavailable; the bridge reads CPU clocks");
        return nullptr;
    }
    return std::make_unique<CpuClockProvider>([clocks]() { return clocks->Read(); });
}

NativeRequest NativelyWantedMetrics(const HardwareSensorsConfig& config) {
    NativeRequest wanted;
    if (config.enabled == "off")
        return wanted;
    HardwareSensorsConfig selectors = config;
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        // An exact LibreHardwareMonitor identifier names a bridge sensor.
        const std::string& selector = SelectorOf(selectors, metric);
        if (selector == "auto" && config.backend != "lhm")
            wanted.automatic |= MetricBit(metric);
        switch (ChosenSource(selector)) {
            case SourceChoice::Nvml:
                wanted.nvml |= MetricBit(metric);
                break;
            case SourceChoice::Nvapi:
                wanted.nvapi |= MetricBit(metric);
                break;
            case SourceChoice::Windows:
                wanted.windows |= MetricBit(metric);
                break;
            case SourceChoice::Library:
            case SourceChoice::None:
                break;
        }
    }
    return wanted;
}

HardwareSensorsConfig WithoutHiddenSensors(HardwareSensorsConfig config, bool showCpu, bool showGpu) {
    for (size_t metric = 0; metric < policy::kSelectorCount; ++metric) {
        const bool cpu = policy::kMetrics[metric].scope == policy::MetricScope::Cpu;
        if (!(cpu ? showCpu : showGpu))
            SelectorOf(config, metric) = "off";
    }
    return config;
}

SourcePlan PlanSources(const HardwareSensorsConfig& config, const std::vector<ProviderOffer>& offers,
                       HardwareSensorsConfig* bridgeSelectors) {
    SourcePlan plan;
    plan.provider.fill(-1);
    HardwareSensorsConfig requested = config;
    HardwareSensorsConfig bridge = config;
    const bool enabled = config.enabled != "off";
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        const std::string& selector = SelectorOf(requested, metric);
        MetricSource source = MetricSource::Off;
        if (enabled && selector != "off") {
            int provider = -1;
            const SourceChoice chosen = ChosenSource(selector);
            const bool native = chosen != SourceChoice::None && chosen != SourceChoice::Library;
            // Only "auto" and a native source's own word: an exact LibreHardwareMonitor identifier names a bridge sensor.
            if (native || (config.backend != "lhm" && selector == "auto")) {
                for (size_t i = 0; i < offers.size(); ++i) {
                    if ((offers[i].metrics & MetricBit(metric)) && (!native || offers[i].source == chosen)) {
                        provider = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (provider >= 0) {
                source = MetricSource::Native;
                plan.provider[metric] = provider;
            } else if (native) {
                // Another source's value under the chosen one's name would mislead.
                source = MetricSource::Unavailable;
            } else {
                source = config.backend == "native" && chosen != SourceChoice::Library ? MetricSource::Unavailable
                                                                                       : MetricSource::Bridge;
            }
        }
        plan.sources[metric] = source;
        if (source == MetricSource::Bridge)
            plan.bridgeNeeded = true;
    }
    // The bridge keeps a selector only for a metric it serves; the CPU clock selector serves the average and the
    // fastest core alike.
    for (size_t metric = 0; metric < policy::kSelectorCount; ++metric) {
        bool bridged = plan.sources[metric] == MetricSource::Bridge;
        if (metric == kCpuCoreClock)
            bridged = bridged || plan.sources[kCpuMaxCoreClock] == MetricSource::Bridge;
        if (!bridged)
            SelectorOf(bridge, metric) = "off";
        else if (ChosenSource(SelectorOf(bridge, metric)) == SourceChoice::Library)
            SelectorOf(bridge, metric) = "auto";  // the bridge and the elevation service know no source words
    }
    if (bridgeSelectors)
        *bridgeSelectors = std::move(bridge);
    return plan;
}

std::string DescribeSourcePlan(const SourcePlan& plan, const std::vector<std::string>& providerNames) {
    std::string text;
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        if (!text.empty())
            text += ' ';
        text += policy::kMetrics[metric].key;
        text += '=';
        switch (plan.sources[metric]) {
            case MetricSource::Off:
                text += "off";
                break;
            case MetricSource::Native: {
                const int provider = plan.provider[metric];
                text += provider >= 0 && static_cast<size_t>(provider) < providerNames.size() ? providerNames[provider]
                                                                                              : "native";
                break;
            }
            case MetricSource::Bridge:
                text += "lhm";
                break;
            case MetricSource::Unavailable:
                text += "unavailable";
                break;
        }
    }
    return text;
}

namespace {

// Nothing is loaded or opened for a metric that is switched off.
std::vector<std::unique_ptr<NativeSensorProvider>> OpenSystemProviders(const NativeRequest& wanted) {
    std::vector<std::unique_ptr<NativeSensorProvider>> providers;
    MetricMask left = wanted.automatic & ~kCpuClockMetrics;
    if (left | wanted.nvml | wanted.nvapi) {
        const unsigned int adapters = CountHardwareAdapters();
        if ((left | wanted.nvml) & kNvmlMetrics) {
            if (auto nvml = OpenNvmlProvider(LoadSystemNvml(), adapters, left, wanted.nvml)) {
                left &= ~nvml->Metrics();
                providers.push_back(std::move(nvml));
            }
        }
        if (auto nvapi = OpenNvapiProvider(LoadSystemNvapi(), adapters, left, wanted.nvapi))
            providers.push_back(std::move(nvapi));
    }
    if ((wanted.automatic | wanted.windows) & kCpuClockMetrics) {
        if (auto cpu = OpenCpuClockProvider())
            providers.push_back(std::move(cpu));
    }
    return providers;
}

ce::sensor_times::Source TimedSource(std::string_view provider) {
    return provider == "nvml"    ? ce::sensor_times::Source::Nvml
           : provider == "nvapi" ? ce::sensor_times::Source::Nvapi
                                 : ce::sensor_times::Source::Windows;
}

static_assert(ce::sensor_times::kMetricReads == policy::kMetricCount, "the reads begin with the metrics");

}  // namespace

struct HardwareSensorSources::Impl {
    HardwareSensorsConfig config;
    ProviderFactory factory;
    std::vector<std::unique_ptr<NativeSensorProvider>> providers;
    // Per provider, the metrics the plan takes from it.
    std::vector<MetricMask> assigned;
    std::unique_ptr<LibreHardwareMonitorPlugin> bridge;
    HardwareSensorSnapshot nativeSnapshot;
    bool sampled = false;
    uint64_t nextSampleMs = 0;
    ce::sensor_times::Recorder* times = nullptr;
    // What the bridge's CPU and GPU reads serve.
    MetricMask bridgedCpu = 0;
    MetricMask bridgedGpu = 0;
};

HardwareSensorSources::HardwareSensorSources(const HardwareSensorsConfig& config, ProviderFactory factory,
                                             ce::sensor_times::Recorder* times)
    : impl_(std::make_unique<Impl>()) {
    impl_->config = config;
    impl_->factory = std::move(factory);
    impl_->times = times;
}

void RecordBridgeReadTimes(ce::sensor_times::Recorder* times, MetricMask bridgedCpu, MetricMask bridgedGpu,
                           const HardwareSensorSnapshot& snapshot) {
    using ce::sensor_times::Read;
    using ce::sensor_times::Source;
    // Once per accepted sample, from the listener Start() registered; a restarted bridge begins again at sequence 1,
    // so no sequence-keyed dedup may drop a sample here.
    if (!times || snapshot.sequence == 0)
        return;
    const BridgeReadTimes& read = snapshot.readTimes;
    const bool ownHotspot = read.hotspotUs != BridgeReadTimes::kNotRead;
    const MetricMask hotspot = MetricBit(policy::kGpuHotspotMetric);
    if (read.cpuUs != BridgeReadTimes::kNotRead)
        times->Add(Read::LibraryCpu, Source::Library, bridgedCpu, read.cpuUs);
    if (read.gpuUs != BridgeReadTimes::kNotRead)
        times->Add(Read::LibraryGpu, Source::Library, ownHotspot ? bridgedGpu & ~hotspot : bridgedGpu, read.gpuUs);
    if (ownHotspot)
        times->Add(Read::LibraryHotspot, Source::Library, hotspot, read.hotspotUs);
}

HardwareSensorSources::~HardwareSensorSources() = default;

bool HardwareSensorSources::Start() {
    if (const NativeRequest wanted = NativelyWantedMetrics(impl_->config); wanted.All() != 0)
        impl_->providers = impl_->factory ? impl_->factory(wanted) : OpenSystemProviders(wanted);
    std::vector<ProviderOffer> offers;
    std::vector<std::string> names;
    for (const auto& provider : impl_->providers) {
        offers.push_back(provider ? ProviderOffer{provider->Metrics(), provider->Source()} : ProviderOffer{});
        names.emplace_back(provider ? provider->Name() : "-");
    }
    HardwareSensorsConfig bridgeSelectors;
    plan_ = PlanSources(impl_->config, offers, &bridgeSelectors);
    impl_->assigned.assign(impl_->providers.size(), 0);
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        if (plan_.sources[metric] == MetricSource::Native)
            impl_->assigned[static_cast<size_t>(plan_.provider[metric])] |= MetricBit(metric);
        if (plan_.sources[metric] == MetricSource::Bridge) {
            const bool cpu = policy::kMetrics[metric].scope == policy::MetricScope::Cpu;
            (cpu ? impl_->bridgedCpu : impl_->bridgedGpu) |= MetricBit(metric);
        }
        if (plan_.sources[metric] != MetricSource::Bridge || metric >= policy::kSelectorCount ||
            SelectorOf(bridgeSelectors, metric) != "auto") {
            continue;
        }
        for (const auto& provider : impl_->providers) {
            if (const std::string sensor = provider ? provider->BridgeSensor(metric) : std::string(); !sensor.empty())
                SelectorOf(bridgeSelectors, metric) = sensor;
        }
    }
    LogInfo("[Sensors] sources (backend=%s): %s", impl_->config.backend.c_str(),
            DescribeSourcePlan(plan_, names).c_str());
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        const std::string& selector = SelectorOf(impl_->config, metric);
        if (plan_.sources[metric] == MetricSource::Unavailable && ChosenSource(selector) != SourceChoice::None)
            LogWarn("[Sensors] %s: the chosen source %s cannot read it on this PC; the value stays blank",
                    policy::kMetrics[metric].key, selector.c_str());
    }
    bool bridgeActive = false;
    if (plan_.bridgeNeeded) {
        impl_->bridge = std::make_unique<LibreHardwareMonitorPlugin>(bridgeSelectors);
        // Every sample the bridge accepts is timed as it arrives, before the stored snapshot overwrites it, so a poll
        // that drains a queue of samples loses none of their read times.
        impl_->bridge->SetSampleListener([impl = impl_.get()](const HardwareSensorSnapshot& snapshot) {
            RecordBridgeReadTimes(impl->times, impl->bridgedCpu, impl->bridgedGpu, snapshot);
        });
        bridgeActive = impl_->bridge->Start();
    }
    const bool nativeActive = std::any_of(plan_.sources.begin(), plan_.sources.end(),
                                          [](MetricSource source) { return source == MetricSource::Native; });
    return nativeActive || bridgeActive;
}

void HardwareSensorSources::Poll() {
    PollAt(GetTickCount64());
}

void HardwareSensorSources::PollAt(uint64_t nowMs) {
    // The bridge times every sample it accepts through the listener Start() registered, before its snapshot overwrites
    // the previous one.
    if (impl_->bridge)
        impl_->bridge->Poll();
    if (impl_->sampled && nowMs < impl_->nextSampleMs)
        return;
    // On a fixed grid, so that a caller waking up a little late does not stretch the interval.
    const uint64_t interval = impl_->config.pollIntervalMs;
    impl_->nextSampleMs = impl_->sampled ? impl_->nextSampleMs + interval : nowMs + interval;
    if (impl_->nextSampleMs <= nowMs)
        impl_->nextSampleMs = nowMs + interval;
    impl_->sampled = true;

    HardwareSensorSnapshot& native = impl_->nativeSnapshot;
    const uint32_t sequence = native.sequence;
    native = HardwareSensorSnapshot{};
    bool anyValue = false;
    for (size_t index = 0; index < impl_->providers.size(); ++index) {
        if (impl_->assigned[index] == 0)
            continue;
        HardwareSensorSnapshot sampled;
        // One read at a time, so that each has a time of its own.
        for (MetricMask left = impl_->assigned[index]; left != 0;) {
            const size_t metric = static_cast<size_t>(std::countr_zero(left));
            const MetricMask together = (impl_->providers[index]->ReadTogether(metric) | MetricBit(metric)) & left;
            left &= ~together;
            const ce::sensor_times::Stopwatch watch;
            const MetricMask attempted = impl_->providers[index]->Sample(together, sampled);
            // Only a read that was attempted costs time; a skipped one must not pose as a zero-duration read.
            if (impl_->times && attempted) {
                const size_t first = static_cast<size_t>(std::countr_zero(attempted));
                impl_->times->Add(static_cast<ce::sensor_times::Read>(first),
                                  TimedSource(impl_->providers[index]->Name()), attempted, watch.ElapsedUs());
            }
        }
        for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
            if (!(impl_->assigned[index] & MetricBit(metric)))
                continue;
            ValueOf(native, metric) = ValueOf(sampled, metric);
            anyValue = anyValue || ValueOf(sampled, metric).valid;
        }
    }
    native.sequence = anyValue ? sequence + 1 : sequence;
    native.receivedTickMs = anyValue ? nowMs : 0;
}

HardwareSensorSnapshot HardwareSensorSources::GetSnapshot() const {
    // Without the bridge the native snapshot carries its own sequence and time.
    if (!impl_->bridge)
        return impl_->nativeSnapshot;
    HardwareSensorSnapshot snapshot = impl_->bridge->GetSnapshot();
    for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
        if (plan_.sources[metric] == MetricSource::Native)
            ValueOf(snapshot, metric) = ValueOf(impl_->nativeSnapshot, metric);
    }
    return snapshot;
}

}  // namespace ce::hardware_sensors

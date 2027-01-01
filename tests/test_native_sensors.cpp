// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include "captureengine/sensors/native_sensors.h"
#include "common/config/config.h"
#include "common/ipc/sensor_read_times.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

// Native hardware sensors (libcengine 11, part 7): the source plan, the NVML provider against a fake driver table,
// the CPU clock provider and the merge with the LibreHardwareMonitor bridge.
namespace {
using namespace ce::hardware_sensors;

constexpr size_t kCpuTemperature = 0;
constexpr size_t kGpuTemperature = 1;
constexpr size_t kGpuPackagePower = 3;
constexpr size_t kGpuFan = 4;
constexpr size_t kCpuCoreClock = 5;
constexpr size_t kGpuCoreClock = 6;
constexpr size_t kGpuMemoryClock = 7;
constexpr size_t kGpuVoltage = 8;
constexpr size_t kGpuHotspotTemperature = 9;
constexpr size_t kGpuMemoryTemperature = 10;
constexpr size_t kCpuMaxCoreClock = 11;

constexpr MetricMask kNvmlMetrics =
    MetricBit(kGpuTemperature) | MetricBit(kGpuPackagePower) | MetricBit(kGpuCoreClock) | MetricBit(kGpuMemoryClock);
constexpr MetricMask kCpuClockMetrics = MetricBit(kCpuCoreClock) | MetricBit(kCpuMaxCoreClock);
constexpr ProviderOffer kNvmlOffer{kNvmlMetrics, SourceChoice::Nvml};
constexpr ProviderOffer kClockOffer{kCpuClockMetrics, SourceChoice::Windows};

HardwareSensorsConfig Config(const char* backend) {
    HardwareSensorsConfig config;
    config.backend = backend;
    return config;
}

TEST(NativeSensorPlanTest, AutoReadsNativelyWhatAProviderServesAndBridgesTheRest) {
    HardwareSensorsConfig bridge;
    const SourcePlan plan = PlanSources(Config("auto"), {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuTemperature], MetricSource::Native);
    EXPECT_EQ(plan.provider[kGpuTemperature], 0);
    EXPECT_EQ(plan.sources[kCpuCoreClock], MetricSource::Native);
    EXPECT_EQ(plan.provider[kCpuCoreClock], 1);
    EXPECT_EQ(plan.sources[kCpuMaxCoreClock], MetricSource::Native);
    EXPECT_EQ(plan.sources[kCpuTemperature], MetricSource::Bridge);
    EXPECT_EQ(plan.sources[kGpuFan], MetricSource::Bridge);
    EXPECT_EQ(plan.sources[kGpuVoltage], MetricSource::Bridge);
    EXPECT_TRUE(plan.bridgeNeeded);
    // The bridge reads only what is left.
    EXPECT_EQ(bridge.gpuTemperature, "off");
    EXPECT_EQ(bridge.cpuCoreClock, "off");
    EXPECT_EQ(bridge.cpuTemperature, "auto");
    EXPECT_EQ(bridge.gpuVoltage, "auto");
}

// Without NVAPI these two come from the bridge: NVML has neither.
TEST(NativeSensorPlanTest, TheExtraGpuTemperaturesAreOffUntilAskedForAndThenBridged) {
    HardwareSensorsConfig bridge;
    HardwareSensorsConfig config = Config("auto");
    SourcePlan plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuHotspotTemperature], MetricSource::Off);
    EXPECT_EQ(plan.sources[kGpuMemoryTemperature], MetricSource::Off);
    config.gpuHotspotTemperature = "auto";
    config.gpuMemoryTemperature = "/gpu-nvidia/0/temperature/3";
    plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuHotspotTemperature], MetricSource::Bridge);
    EXPECT_EQ(plan.sources[kGpuMemoryTemperature], MetricSource::Bridge);
    EXPECT_EQ(plan.sources[kGpuTemperature], MetricSource::Native);
    EXPECT_EQ(bridge.gpuHotspotTemperature, "auto");
    EXPECT_EQ(bridge.gpuMemoryTemperature, "/gpu-nvidia/0/temperature/3");
    EXPECT_EQ(bridge.gpuTemperature, "off");
    config.backend = "native";
    plan = PlanSources(config, {kNvmlOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuHotspotTemperature], MetricSource::Unavailable);
}

TEST(NativeSensorPlanTest, NoBridgeWhenEverythingRequestedIsNative) {
    HardwareSensorsConfig config = Config("auto");
    config.cpuTemperature = "off";
    config.cpuPackagePower = "off";
    config.gpuFan = "off";
    config.gpuVoltage = "off";
    HardwareSensorsConfig bridge;
    const SourcePlan plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_FALSE(plan.bridgeNeeded);
}

TEST(NativeSensorPlanTest, NativeNeverBridgesAndLhmNeverReadsNatively) {
    HardwareSensorsConfig bridge;
    const SourcePlan native = PlanSources(Config("native"), {kNvmlOffer}, &bridge);
    EXPECT_FALSE(native.bridgeNeeded);
    EXPECT_EQ(native.sources[kGpuTemperature], MetricSource::Native);
    EXPECT_EQ(native.sources[kCpuTemperature], MetricSource::Unavailable);
    const SourcePlan lhm = PlanSources(Config("lhm"), {kNvmlOffer}, &bridge);
    EXPECT_EQ(lhm.sources[kGpuTemperature], MetricSource::Bridge);
    EXPECT_EQ(bridge.gpuTemperature, "auto");
}

TEST(NativeSensorPlanTest, AnExactLibreHardwareMonitorIdentifierStaysOnTheBridge) {
    HardwareSensorsConfig config = Config("auto");
    config.gpuTemperature = "/gpu-nvidia/0/temperature/0";
    HardwareSensorsConfig bridge;
    const SourcePlan plan = PlanSources(config, {kNvmlOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuTemperature], MetricSource::Bridge);
    EXPECT_EQ(bridge.gpuTemperature, "/gpu-nvidia/0/temperature/0");
}

// The selector's own source goes before the backend, in both directions.
TEST(NativeSensorPlanTest, AChosenSourceGoesBeforeTheBackend) {
    HardwareSensorsConfig bridge;
    HardwareSensorsConfig config = Config("native");
    config.gpuTemperature = "lhm";
    SourcePlan plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuTemperature], MetricSource::Bridge);
    EXPECT_EQ(bridge.gpuTemperature, "auto") << "the bridge knows no source words";
    EXPECT_EQ(plan.sources[kCpuTemperature], MetricSource::Unavailable) << "auto still follows the backend";
    EXPECT_EQ(bridge.cpuTemperature, "off");

    config = Config("lhm");
    config.gpuTemperature = "nvml";
    config.cpuCoreClock = "windows";
    plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuTemperature], MetricSource::Native);
    EXPECT_EQ(plan.sources[kCpuCoreClock], MetricSource::Native);
    EXPECT_EQ(plan.sources[kCpuMaxCoreClock], MetricSource::Native) << "the fastest core follows the clock's source";
    EXPECT_EQ(plan.sources[kGpuCoreClock], MetricSource::Bridge);
    EXPECT_EQ(bridge.gpuTemperature, "off");
    EXPECT_EQ(bridge.cpuCoreClock, "off");

    const NativeRequest wanted = NativelyWantedMetrics(config);
    EXPECT_EQ(wanted.automatic, 0u);
    EXPECT_EQ(wanted.nvml, MetricBit(kGpuTemperature));
    EXPECT_EQ(wanted.nvapi, 0u);
    EXPECT_EQ(wanted.windows, kCpuClockMetrics);
}

TEST(NativeSensorPlanTest, OnlyTheChosenSourceIsTried) {
    constexpr ProviderOffer nvapi{MetricBit(kGpuPackagePower), SourceChoice::Nvapi};
    HardwareSensorsConfig bridge;
    HardwareSensorsConfig config = Config("auto");
    config.gpuPackagePower = "nvapi";
    SourcePlan plan = PlanSources(config, {kNvmlOffer, nvapi}, &bridge);
    EXPECT_EQ(plan.provider[kGpuPackagePower], 1) << "NVML serves it as well, and comes first";
    plan = PlanSources(config, {kNvmlOffer}, &bridge);
    EXPECT_EQ(plan.sources[kGpuPackagePower], MetricSource::Unavailable);
    EXPECT_EQ(bridge.gpuPackagePower, "off") << "the library must not step in";
}

TEST(NativeSensorPlanTest, DisabledSensorsReadNothing) {
    HardwareSensorsConfig config = Config("auto");
    config.enabled = "off";
    HardwareSensorsConfig bridge;
    const SourcePlan plan = PlanSources(config, {kNvmlOffer, kClockOffer}, &bridge);
    for (size_t metric = 0; metric < ce::hardware_sensors::policy::kMetricCount; ++metric)
        EXPECT_EQ(plan.sources[metric], MetricSource::Off) << metric;
    EXPECT_FALSE(plan.bridgeNeeded);
}

TEST(NativeSensorPlanTest, TheDescriptionNamesEverySource) {
    HardwareSensorsConfig bridge;
    const SourcePlan plan = PlanSources(Config("auto"), {kNvmlOffer}, &bridge);
    const std::string text = DescribeSourcePlan(plan, {"nvml"});
    EXPECT_NE(text.find("gpu_temperature=nvml"), std::string::npos) << text;
    EXPECT_NE(text.find("cpu_temperature=lhm"), std::string::npos) << text;
}

// A fake NVML: a fixed reading per call; a refused metric returns NVML_ERROR_NOT_SUPPORTED (3).
struct FakeNvml {
    static inline int initResult = 0;
    static inline unsigned int deviceCount = 1;
    static inline bool powerSupported = true;
    static inline int shutdowns = 0;
    static inline int inits = 0;
    static inline int temperatureReads = 0;
    static inline int powerReads = 0;
    static inline int clockReads = 0;
    static int Init() {
        ++inits;
        return initResult;
    }
    static int Shutdown() {
        ++shutdowns;
        return 0;
    }
    static int Count(unsigned int* count) {
        *count = deviceCount;
        return 0;
    }
    static int Handle(unsigned int, void** device) {
        *device = reinterpret_cast<void*>(0x1);
        return 0;
    }
    static int Name(void*, char* name, unsigned int size) {
        strncpy_s(name, size, "NVIDIA Test GPU", _TRUNCATE);
        return 0;
    }
    static int Temperature(void*, int, unsigned int* value) {
        ++temperatureReads;
        *value = 61;
        return 0;
    }
    static int Power(void*, unsigned int* value) {
        ++powerReads;
        if (!powerSupported)
            return 3;
        *value = 215500;  // mW
        return 0;
    }
    static int Clock(void*, int type, unsigned int* value) {
        ++clockReads;
        *value = type == 0 ? 2610 : 10501;
        return 0;
    }
    static NvmlApi Api() {
        NvmlApi api;
        api.init = &Init;
        api.shutdown = &Shutdown;
        api.deviceGetCount = &Count;
        api.deviceGetHandleByIndex = &Handle;
        api.deviceGetName = &Name;
        api.deviceGetTemperature = &Temperature;
        api.deviceGetPowerUsage = &Power;
        api.deviceGetClockInfo = &Clock;
        return api;
    }
};

TEST(NativeSensorNvmlTest, ReadsTemperaturePowerAndClocksOfGpuZero) {
    FakeNvml::initResult = 0;
    FakeNvml::deviceCount = 1;
    FakeNvml::powerSupported = true;
    std::unique_ptr<NativeSensorProvider> provider = OpenNvmlProvider(FakeNvml::Api(), 1, kNvmlMetrics);
    ASSERT_TRUE(provider);
    EXPECT_STREQ(provider->Name(), "nvml");
    EXPECT_EQ(provider->Metrics(), kNvmlMetrics);
    HardwareSensorSnapshot snapshot;
    provider->Sample(kNvmlMetrics, snapshot);
    EXPECT_TRUE(snapshot.gpuTemperature.valid);
    EXPECT_FLOAT_EQ(snapshot.gpuTemperature.value, 61.0f);
    EXPECT_FLOAT_EQ(snapshot.gpuPackagePower.value, 215.5f);  // watts
    EXPECT_FLOAT_EQ(snapshot.gpuCoreClock.value, 2610.0f);
    EXPECT_FLOAT_EQ(snapshot.gpuMemoryClock.value, 10501.0f);
    EXPECT_EQ(snapshot.gpuTemperature.identifier, "native:nvml:NVIDIA Test GPU");
    EXPECT_FALSE(snapshot.gpuFan.valid) << "not read natively";
}

TEST(NativeSensorNvmlTest, AMetricTheDriverRefusesIsLeftToTheBridge) {
    FakeNvml::initResult = 0;
    FakeNvml::deviceCount = 1;
    FakeNvml::powerSupported = false;
    std::unique_ptr<NativeSensorProvider> provider = OpenNvmlProvider(FakeNvml::Api(), 1, kNvmlMetrics);
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics() & MetricBit(kGpuPackagePower), 0u);
    FakeNvml::powerSupported = true;
}

// A value that is switched off costs no driver call, neither at the start nor later.
TEST(NativeSensorNvmlTest, OnlyWantedMetricsAreEverRead) {
    FakeNvml::initResult = 0;
    FakeNvml::deviceCount = 1;
    FakeNvml::powerSupported = true;
    FakeNvml::temperatureReads = FakeNvml::powerReads = FakeNvml::clockReads = 0;
    std::unique_ptr<NativeSensorProvider> provider =
        OpenNvmlProvider(FakeNvml::Api(), 1, MetricBit(kGpuTemperature) | MetricBit(kGpuFan));
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics(), MetricBit(kGpuTemperature));
    HardwareSensorSnapshot snapshot;
    provider->Sample(~MetricMask{0}, snapshot);
    EXPECT_TRUE(snapshot.gpuTemperature.valid);
    EXPECT_FALSE(snapshot.gpuPackagePower.valid);
    EXPECT_EQ(FakeNvml::temperatureReads, 2) << "one probe, one sample";
    EXPECT_EQ(FakeNvml::powerReads, 0);
    EXPECT_EQ(FakeNvml::clockReads, 0);
    provider.reset();
    FakeNvml::inits = 0;
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 1, MetricBit(kGpuFan)));
    EXPECT_EQ(FakeNvml::inits, 0) << "nothing for NVML to read";
}

TEST(NativeSensorNvmlTest, NoNvidiaGpuOrNoDriverMeansNoProvider) {
    FakeNvml::shutdowns = 0;
    FakeNvml::initResult = 9;  // NVML_ERROR_DRIVER_NOT_LOADED
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 1, kNvmlMetrics));
    FakeNvml::initResult = 0;
    FakeNvml::deviceCount = 0;
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 1, kNvmlMetrics));
    EXPECT_EQ(FakeNvml::shutdowns, 1) << "an initialized NVML is shut down again";
    FakeNvml::deviceCount = 1;
    EXPECT_FALSE(OpenNvmlProvider(NvmlApi{}, 1, kNvmlMetrics)) << "an empty table (no nvml.dll)";
}

// With several GPUs LibreHardwareMonitor keeps choosing the busiest one, as before: NVML serves only a machine whose
// one hardware GPU is its one NVIDIA GPU.
TEST(NativeSensorNvmlTest, SeveralGpusLeaveTheChoiceToTheBridge) {
    FakeNvml::initResult = 0;
    FakeNvml::powerSupported = true;
    FakeNvml::shutdowns = 0;
    FakeNvml::deviceCount = 1;
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 2, kNvmlMetrics)) << "an NVIDIA GPU beside an integrated one";
    FakeNvml::deviceCount = 2;
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 2, kNvmlMetrics)) << "two NVIDIA GPUs";
    EXPECT_EQ(FakeNvml::shutdowns, 2) << "every refused open shuts NVML down again";
    FakeNvml::deviceCount = 1;
    EXPECT_TRUE(OpenNvmlProvider(FakeNvml::Api(), 1, kNvmlMetrics));
}

// Naming NVML says which card is meant, so an integrated GPU beside it no longer matters; two NVIDIA cards do.
TEST(NativeSensorNvmlTest, AChosenValueIsReadBesideAnIntegratedGpuAndTheAutomaticOnesAreNot) {
    FakeNvml::initResult = 0;
    FakeNvml::powerSupported = true;
    FakeNvml::deviceCount = 1;
    const auto provider = OpenNvmlProvider(FakeNvml::Api(), 2, kNvmlMetrics, MetricBit(kGpuTemperature));
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics(), MetricBit(kGpuTemperature));
    FakeNvml::deviceCount = 2;
    EXPECT_FALSE(OpenNvmlProvider(FakeNvml::Api(), 2, 0, MetricBit(kGpuTemperature)));
    FakeNvml::deviceCount = 1;
}

// The words a setting may name (hardware_sensor_source.h) against what the providers read.
TEST(NativeSensorNvmlTest, TheSourceTableNamesWhatNvmlAndWindowsRead) {
    FakeNvml::initResult = 0;
    FakeNvml::powerSupported = true;
    FakeNvml::deviceCount = 1;
    const auto nvml = OpenNvmlProvider(FakeNvml::Api(), 1, ~MetricMask{0});
    const auto windows = OpenCpuClockProvider([] { return CpuClockSample{}; });
    ASSERT_TRUE(nvml && windows);
    ASSERT_EQ(kMetricSources.size(), policy::kSelectorCount);
    for (size_t metric = 0; metric < policy::kSelectorCount; ++metric) {
        const char* key = policy::kMetrics[metric].key;
        EXPECT_EQ(kMetricSources[metric].key, key);
        EXPECT_EQ(SourceReads(key, SourceChoice::Nvml), (nvml->Metrics() & MetricBit(metric)) != 0) << key;
        EXPECT_EQ(SourceReads(key, SourceChoice::Windows), (windows->Metrics() & MetricBit(metric)) != 0) << key;
        EXPECT_TRUE(SourceReads(key, SourceChoice::Library)) << key;
        EXPECT_FALSE(SourceReads(key, SourceChoice::None)) << key;
    }
}

TEST(NativeSensorCpuClockTest, ProcessorInstancesParseOnlyGroupAndNumber) {
    uint16_t group = 0;
    uint8_t number = 0;
    ASSERT_TRUE(ParseProcessorInstance(L"1,17", &group, &number));
    EXPECT_EQ(group, 1u);
    EXPECT_EQ(number, 17u);
    for (const wchar_t* name : {L"_Total", L"0,_Total", L"0,", L",3", L"0,3x", L"0,300", L""})
        EXPECT_FALSE(ParseProcessorInstance(name, &group, &number)) << static_cast<const void*>(name);
    EXPECT_FALSE(ParseProcessorInstance(nullptr, &group, &number));
}

// Effective clock = nominal x performance. A hybrid CPU averages its performance cores (the highest efficiency
// class), like the bridge's P-core average; the maximum covers every core.
TEST(NativeSensorCpuClockTest, AHybridCpuAveragesItsPerformanceCoresAndTakesTheMaximumOfAll) {
    const std::vector<LogicalProcessorPerformance> hybrid = {
        {0, 0, 1, 200.0},  // P-core at 2x nominal
        {0, 1, 1, 180.0},  // P-core
        {0, 2, 0, 250.0},  // E-core: fastest of all, but not in the average
        {0, 3, 0, 100.0},
    };
    const CpuClockSample sample = ReduceCpuClocks(2000.0, hybrid);
    ASSERT_TRUE(sample.valid);
    EXPECT_FLOAT_EQ(sample.averageMHz, 3800.0f);
    EXPECT_FLOAT_EQ(sample.maximumMHz, 5000.0f);

    const std::vector<LogicalProcessorPerformance> uniform = {{0, 0, 0, 150.0}, {0, 1, 0, 50.0}};
    const CpuClockSample all = ReduceCpuClocks(4000.0, uniform);
    ASSERT_TRUE(all.valid);
    EXPECT_FLOAT_EQ(all.averageMHz, 4000.0f) << "one class: every core counts";
    EXPECT_FLOAT_EQ(all.maximumMHz, 6000.0f);

    EXPECT_FALSE(ReduceCpuClocks(0.0, uniform).valid) << "no nominal frequency, no clock";
    EXPECT_FALSE(ReduceCpuClocks(4000.0, {}).valid);
    EXPECT_FALSE(ReduceCpuClocks(4000.0, {{0, 0, 0, 0.0}}).valid) << "a zero reading is no reading";
}

TEST(NativeSensorCpuClockTest, TheFirstRateSampleIsInvalidThenAverageAndMaximumArrive) {
    int reads = 0;
    std::unique_ptr<NativeSensorProvider> provider = OpenCpuClockProvider([&reads]() {
        CpuClockSample sample;
        if (++reads > 1) {
            sample.valid = true;
            sample.averageMHz = 4100.0f;
            sample.maximumMHz = 5600.0f;
        }
        return sample;
    });
    ASSERT_TRUE(provider);
    HardwareSensorSnapshot first;
    provider->Sample(kCpuClockMetrics, first);
    EXPECT_FALSE(first.cpuCoreClock.valid);
    HardwareSensorSnapshot second;
    provider->Sample(kCpuClockMetrics, second);
    EXPECT_FLOAT_EQ(second.cpuCoreClock.value, 4100.0f);
    EXPECT_FLOAT_EQ(second.cpuMaxCoreClock.value, 5600.0f);
}

class FixedProvider final : public NativeSensorProvider {
public:
    const char* Name() const override { return "fixed"; }
    MetricMask Metrics() const override { return MetricBit(kGpuTemperature); }
    MetricMask Sample(MetricMask, HardwareSensorSnapshot& snapshot) override {
        snapshot.gpuTemperature.value = 55.0f;
        snapshot.gpuTemperature.valid = true;
        snapshot.gpuTemperature.identifier = "native:fixed";
        snapshot.cpuTemperature.value = 99.0f;  // not this provider's metric: must not leak into the merge
        snapshot.cpuTemperature.valid = true;
        return Metrics();
    }
};

TEST(NativeSensorSourcesTest, OnlyAssignedNativeMetricsReachTheSnapshotAndItIsFresh) {
    HardwareSensorsConfig config = Config("native");
    HardwareSensorSources sources(config, [](const NativeRequest&) {
        std::vector<std::unique_ptr<NativeSensorProvider>> providers;
        providers.push_back(std::make_unique<FixedProvider>());
        return providers;
    });
    EXPECT_TRUE(sources.Start());
    EXPECT_FALSE(sources.Plan().bridgeNeeded);
    sources.Poll();
    const HardwareSensorSnapshot snapshot = sources.GetSnapshot();
    EXPECT_TRUE(snapshot.gpuTemperature.valid);
    EXPECT_FLOAT_EQ(snapshot.gpuTemperature.value, 55.0f);
    EXPECT_FALSE(snapshot.cpuTemperature.valid);
    EXPECT_GT(snapshot.receivedTickMs, 0u);
    EXPECT_GT(snapshot.sequence, 0u);
}

// Counts its reads and remembers what it was asked for.
class CountingProvider final : public NativeSensorProvider {
public:
    CountingProvider(MetricMask metrics, int* samples, MetricMask* asked)
        : metrics_(metrics), samples_(samples), asked_(asked) {}
    const char* Name() const override { return "counting"; }
    MetricMask Metrics() const override { return metrics_; }
    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        ++*samples_;
        *asked_ |= wanted;
        snapshot.gpuTemperature.value = static_cast<float>(*samples_);
        snapshot.gpuTemperature.valid = true;
        return wanted;
    }

private:
    MetricMask metrics_;
    int* samples_;
    MetricMask* asked_;
};

TEST(NativeSensorSourcesTest, AProviderIsAskedOnlyForTheMetricsTakenFromIt) {
    HardwareSensorsConfig config = Config("native");
    config.gpuPackagePower = "off";
    config.gpuCoreClock = "/gpu-nvidia/0/clock/0";
    int samples = 0;
    int unusedSamples = 0;
    MetricMask asked = 0;
    MetricMask unusedAsked = 0;
    MetricMask wanted = 0;
    HardwareSensorSources sources(config, [&](const NativeRequest& request) {
        wanted = request.All();
        std::vector<std::unique_ptr<NativeSensorProvider>> providers;
        providers.push_back(std::make_unique<CountingProvider>(kNvmlMetrics, &samples, &asked));
        providers.push_back(std::make_unique<CountingProvider>(MetricBit(kGpuPackagePower), &unusedSamples,
                                                               &unusedAsked));
        return providers;
    });
    ASSERT_TRUE(sources.Start());
    EXPECT_FALSE(wanted & (MetricBit(kGpuPackagePower) | MetricBit(kGpuCoreClock)));
    sources.PollAt(1000);
    EXPECT_EQ(asked, MetricBit(kGpuTemperature) | MetricBit(kGpuMemoryClock));
    EXPECT_EQ(unusedSamples, 0) << "a provider nothing is taken from is not read at all";
}

TEST(NativeSensorSourcesTest, NativeValuesAreReadOncePerConfiguredInterval) {
    HardwareSensorsConfig config = Config("native");
    config.pollIntervalMs = 1000;
    int samples = 0;
    MetricMask asked = 0;
    HardwareSensorSources sources(config, [&](const NativeRequest&) {
        std::vector<std::unique_ptr<NativeSensorProvider>> providers;
        providers.push_back(std::make_unique<CountingProvider>(MetricBit(kGpuTemperature), &samples, &asked));
        return providers;
    });
    ASSERT_TRUE(sources.Start());
    sources.PollAt(10'000);
    EXPECT_EQ(samples, 1);
    sources.PollAt(10'500);
    EXPECT_EQ(samples, 1);
    EXPECT_FLOAT_EQ(sources.GetSnapshot().gpuTemperature.value, 1.0f) << "the last value stays between two reads";
    EXPECT_EQ(sources.GetSnapshot().sequence, 1u);
    sources.PollAt(11'030);
    EXPECT_EQ(samples, 2);
    sources.PollAt(12'010);
    EXPECT_EQ(samples, 3) << "waking up late must not stretch the interval";
    sources.PollAt(20'000);
    sources.PollAt(20'500);
    EXPECT_EQ(samples, 4) << "missed reads are not made up for";
    EXPECT_EQ(sources.GetSnapshot().sequence, 4u);
    EXPECT_EQ(sources.GetSnapshot().receivedTickMs, 20'000u);
}

class SeveralReadsProvider final : public NativeSensorProvider {
public:
    SeveralReadsProvider(const char* name, MetricMask metrics, MetricMask together, std::vector<MetricMask>* reads)
        : name_(name), metrics_(metrics), together_(together), reads_(reads) {}
    const char* Name() const override { return name_; }
    MetricMask Metrics() const override { return metrics_; }
    MetricMask ReadTogether(size_t metric) const override {
        return (together_ & MetricBit(metric)) ? together_ : MetricBit(metric);
    }
    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        reads_->push_back(wanted);
        for (size_t metric = 0; metric < policy::kMetricCount; ++metric) {
            if (wanted & MetricBit(metric))
                snapshot.*kSnapshotFields[metric] = {static_cast<float>(metric + 1), true, name_};
        }
        return wanted;
    }

private:
    const char* name_;
    MetricMask metrics_;
    MetricMask together_;
    std::vector<MetricMask>* reads_;
};

TEST(NativeSensorSourcesTest, EveryReadHasItsOwnTimeAndWhatIsReadTogetherOnlyOne) {
    namespace times = ce::sensor_times;
    std::vector<MetricMask> gpu;
    std::vector<MetricMask> cpu;
    times::Recorder recorder;
    HardwareSensorSources sources(
        Config("native"),
        [&](const NativeRequest&) {
            std::vector<std::unique_ptr<NativeSensorProvider>> providers;
            providers.push_back(std::make_unique<SeveralReadsProvider>(
                "nvml", MetricBit(kGpuTemperature) | MetricBit(kGpuPackagePower), 0, &gpu));
            providers.push_back(
                std::make_unique<SeveralReadsProvider>("pdh", kCpuClockMetrics, kCpuClockMetrics, &cpu));
            return providers;
        },
        &recorder);
    ASSERT_TRUE(sources.Start());
    sources.PollAt(1000);
    EXPECT_EQ(gpu, (std::vector<MetricMask>{MetricBit(kGpuTemperature), MetricBit(kGpuPackagePower)}));
    EXPECT_EQ(cpu, (std::vector<MetricMask>{kCpuClockMetrics})) << "two values of one read must not cost two";
    const auto snapshot = sources.GetSnapshot();
    EXPECT_TRUE(snapshot.gpuTemperature.valid);
    EXPECT_TRUE(snapshot.gpuPackagePower.valid);
    EXPECT_TRUE(snapshot.cpuMaxCoreClock.valid);

    const auto reads = recorder.Current();
    const auto& temperature = reads[static_cast<size_t>(times::Read::GpuTemperature)];
    EXPECT_EQ(temperature.samples, 1u);
    EXPECT_EQ(temperature.source, static_cast<uint32_t>(times::Source::Nvml));
    EXPECT_EQ(temperature.metrics, MetricBit(kGpuTemperature));
    const auto& clocks = reads[static_cast<size_t>(times::Read::CpuCoreClock)];
    EXPECT_EQ(clocks.samples, 1u);
    EXPECT_EQ(clocks.source, static_cast<uint32_t>(times::Source::Windows));
    EXPECT_EQ(clocks.metrics, kCpuClockMetrics);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::CpuMaxCoreClock)].samples, 0u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::GpuFan)].samples, 0u) << "nobody read it";
}

// A provider that skips a read under its own backoff, the way the NVAPI provider asks a refusing card only now and
// then: the skip attempts nothing and must not be timed.
class SkippingProvider final : public NativeSensorProvider {
public:
    const char* Name() const override { return "skipping"; }
    MetricMask Metrics() const override { return MetricBit(kGpuTemperature); }
    MetricMask Sample(MetricMask wanted, HardwareSensorSnapshot& snapshot) override {
        if (skip)
            return 0;
        snapshot.gpuTemperature.value = 41.0f;
        snapshot.gpuTemperature.valid = true;
        return wanted;
    }
    bool skip = false;
};

TEST(NativeSensorSourcesTest, ASkippedReadIsNotTimedAsAZeroDurationOne) {
    namespace times = ce::sensor_times;
    times::Recorder recorder;
    SkippingProvider* provider = nullptr;
    HardwareSensorsConfig config = Config("native");
    config.pollIntervalMs = 1000;
    HardwareSensorSources sources(
        config,
        [&](const NativeRequest&) {
            std::vector<std::unique_ptr<NativeSensorProvider>> providers;
            auto owned = std::make_unique<SkippingProvider>();
            provider = owned.get();
            providers.push_back(std::move(owned));
            return providers;
        },
        &recorder);
    ASSERT_TRUE(sources.Start());
    sources.PollAt(1000);
    EXPECT_EQ(recorder.Current()[static_cast<size_t>(times::Read::GpuTemperature)].samples, 1u);
    provider->skip = true;
    sources.PollAt(2000);
    sources.PollAt(3000);
    const auto reads = recorder.Current();
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::GpuTemperature)].samples, 1u)
        << "a skipped read attempts nothing and is not timed";
    EXPECT_FALSE(sources.GetSnapshot().gpuTemperature.valid) << "the skipped read leaves the value invalid";
    provider->skip = false;
    sources.PollAt(4000);
    EXPECT_EQ(recorder.Current()[static_cast<size_t>(times::Read::GpuTemperature)].samples, 2u)
        << "a read attempted again is timed again";
}

TEST(NativeSensorSourcesTest, NothingIsOpenedWhenSensorsAreOffOrLeftToTheLibrary) {
    for (const bool off : {true, false}) {
        HardwareSensorsConfig config = Config(off ? "auto" : "lhm");
        if (off)
            config.enabled = "off";
        EXPECT_EQ(NativelyWantedMetrics(config).All(), 0u);
    }
}

TEST(NativeSensorPlanTest, AHiddenDisplaySwitchesAllOfItsSensorsOff) {
    HardwareSensorsConfig config = Config("auto");
    config.gpuHotspotTemperature = "auto";
    const MetricMask cpu = MetricBit(kCpuTemperature) | MetricBit(2) | kCpuClockMetrics;
    EXPECT_EQ(NativelyWantedMetrics(WithoutHiddenSensors(config, true, false)).All(), cpu);
    EXPECT_EQ(NativelyWantedMetrics(WithoutHiddenSensors(config, false, true)).All() & cpu, 0u);
    EXPECT_EQ(NativelyWantedMetrics(WithoutHiddenSensors(config, false, false)).All(), 0u);
    EXPECT_EQ(NativelyWantedMetrics(WithoutHiddenSensors(config, true, true)).All(), NativelyWantedMetrics(config).All());
}

// Every accepted bridge sample is timed as it arrives, on the local parser and on the broker's drain alike. A
// restarted bridge begins again at sequence 1: its samples are new readings and are recorded even when their
// sequences repeat an earlier generation's - a sequence-keyed dedup would drop them.
TEST(NativeSensorSourcesTest, BridgeTimesAreRecordedPerAcceptedSampleEvenAcrossARestart) {
    namespace times = ce::sensor_times;
    times::Recorder recorder;
    const MetricMask bridgedCpu = MetricBit(kCpuTemperature);
    const MetricMask bridgedGpu = MetricBit(kGpuTemperature);
    HardwareSensorSnapshot sample;
    sample.sequence = 1;
    sample.readTimes.cpuUs = 120;
    sample.readTimes.gpuUs = 340;
    RecordBridgeReadTimes(&recorder, bridgedCpu, bridgedGpu, sample);
    auto reads = recorder.Current();
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryCpu)].samples, 1u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryCpu)].lastUs, 120u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryCpu)].metrics, bridgedCpu);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryGpu)].samples, 1u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryGpu)].lastUs, 340u);
    // The bridge restarts and begins again at sequence 1: the repeated sequence is a new sample, recorded again.
    RecordBridgeReadTimes(&recorder, bridgedCpu, bridgedGpu, sample);
    reads = recorder.Current();
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryCpu)].samples, 2u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryGpu)].samples, 2u);
    // Sequence 0 marks "no sample yet" and records nothing; without a recorder nothing is recorded anywhere.
    const HardwareSensorSnapshot none;
    RecordBridgeReadTimes(&recorder, bridgedCpu, bridgedGpu, none);
    RecordBridgeReadTimes(nullptr, bridgedCpu, bridgedGpu, sample);
    EXPECT_EQ(recorder.Current()[static_cast<size_t>(times::Read::LibraryCpu)].samples, 2u);
    EXPECT_EQ(recorder.Current()[static_cast<size_t>(times::Read::LibraryGpu)].samples, 2u);
}

// The hotspot read through PawnIO is timed on its own and excluded from the GPU read it is not part of.
TEST(NativeSensorSourcesTest, TheHotspotTimeIsRecordedApartFromTheGpuRead) {
    namespace times = ce::sensor_times;
    times::Recorder recorder;
    const MetricMask bridgedGpu = MetricBit(kGpuTemperature) | MetricBit(kGpuHotspotTemperature);
    HardwareSensorSnapshot sample;
    sample.sequence = 7;
    sample.readTimes.gpuUs = 500;
    sample.readTimes.hotspotUs = 60;
    RecordBridgeReadTimes(&recorder, 0, bridgedGpu, sample);
    const auto reads = recorder.Current();
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryGpu)].metrics, MetricBit(kGpuTemperature));
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryGpu)].lastUs, 500u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryHotspot)].metrics, MetricBit(kGpuHotspotTemperature));
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryHotspot)].lastUs, 60u);
    EXPECT_EQ(reads[static_cast<size_t>(times::Read::LibraryCpu)].samples, 0u) << "cpuUs was not read";
}

}  // namespace

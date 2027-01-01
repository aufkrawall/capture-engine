// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include "captureengine/sensors/gpu_hotspot.h"
#include "captureengine/sensors/nvapi_sensors.h"
#include "common/config/config.h"

#include <array>
#include <cstring>
#include <memory>
#include <string>

// The NVAPI provider against a fake driver table that counts every call.
namespace {
using namespace ce::hardware_sensors;

constexpr size_t kGpuPackagePower = 3;
constexpr size_t kGpuFan = 4;
constexpr size_t kGpuVoltage = 8;
constexpr size_t kGpuHotspot = 9;
constexpr size_t kGpuMemoryTemperature = 10;
constexpr MetricMask kAll = ~MetricMask{0};
constexpr MetricMask kServed = MetricBit(kGpuPackagePower) | MetricBit(kGpuFan) | MetricBit(kGpuVoltage) |
                               MetricBit(kGpuHotspot) | MetricBit(kGpuMemoryTemperature);
constexpr int kNotSupported = -104;

struct FakeNvapiState {
    const char* name = "NVIDIA GeForce GTX 1050 Ti";
    uint32_t gpus = 1;
    int coolerStatus = 0;
    int powerStatus = 0;
    int thermalStatus = 0;
    bool powerSupported = true;
    uint32_t milliwatts = 48'250;
    uint32_t microvolts = 1'043'000;
    int initializeCalls = 0;
    int fanCalls = 0;
    int tachCalls = 0;
    int voltageCalls = 0;
    int thermalCalls = 0;
    int infoCalls = 0;
    int powerCalls = 0;
};

struct FakeNvapi {
    using State = FakeNvapiState;
    static inline State state;

    static int Initialize() {
        ++state.initializeCalls;
        return 0;
    }
    static int Enumerate(void** gpus, uint32_t* count) {
        gpus[0] = reinterpret_cast<void*>(0x1);
        *count = state.gpus;
        return 0;
    }
    static int Name(void*, char* name) {
        strncpy_s(name, nvapi::kNameCharacters, state.name, _TRUNCATE);
        return 0;
    }
    static int Fan(void*, nvapi::FanCoolersStatus* status) {
        ++state.fanCalls;
        EXPECT_EQ(status->version, 0x106A8u);
        status->count = 2;
        status->items[0].rpm = 1210;
        status->items[1].rpm = 1900;
        return state.coolerStatus;
    }
    static int Tach(void*, uint32_t* rpm) {
        ++state.tachCalls;
        *rpm = 0;
        return 0;
    }
    static int Voltage(void*, nvapi::VoltRailsStatus* status) {
        ++state.voltageCalls;
        EXPECT_EQ(status->version, 0x1004Cu);
        status->coreMicrovolts = state.microvolts;
        return 0;
    }
    static int Thermal(void*, nvapi::ThermalSensors* status) {
        ++state.thermalCalls;
        EXPECT_EQ(status->version, 0x200A8u);
        for (int sensor = 0; sensor < 32; ++sensor)
            status->temperatures[sensor] = (status->mask >> sensor) & 1u ? (50 + sensor) * 256 : 255 * 256;
        return state.thermalStatus;
    }
    static int PowerInfo(void*, nvapi::PowerMonitorInfo* info) {
        ++state.infoCalls;
        EXPECT_EQ(info->version, 0x10AA8u);
        info->supported = state.powerSupported ? 1 : 0;
        return 0;
    }
    static int Power(void*, nvapi::PowerMonitorStatus* status) {
        ++state.powerCalls;
        EXPECT_EQ(status->version, 0x1059Cu);
        status->totalMilliwatts = state.milliwatts;
        return state.powerStatus;
    }
    static NvapiSensorApi Api() {
        return {&Initialize, &Enumerate, &Name, &Fan, &Tach, &Voltage, &Thermal, &PowerInfo, &Power};
    }
};

class NvapiSensorTest : public ::testing::Test {
protected:
    void SetUp() override { FakeNvapi::state = {}; }
    static HardwareSensorSnapshot Sample(NativeSensorProvider& provider, MetricMask wanted = kAll,
                                         MetricMask* attempted = nullptr) {
        HardwareSensorSnapshot snapshot;
        const MetricMask mask = provider.Sample(wanted, snapshot);
        if (attempted)
            *attempted = mask;
        return snapshot;
    }
};

TEST_F(NvapiSensorTest, ReadsPowerFanVoltageAndTemperatures) {
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, kAll);
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics(), kServed);
    const HardwareSensorSnapshot snapshot = Sample(*provider);
    EXPECT_FLOAT_EQ(snapshot.gpuPackagePower.value, 48.25f);
    EXPECT_FLOAT_EQ(snapshot.gpuFan.value, 1210.0f) << "the first fan, not the fastest";
    EXPECT_FLOAT_EQ(snapshot.gpuVoltage.value, 1.043f);
    EXPECT_FLOAT_EQ(snapshot.gpuHotspotTemperature.value, 51.0f);
    EXPECT_FLOAT_EQ(snapshot.gpuMemoryTemperature.value, 59.0f);
    EXPECT_EQ(snapshot.gpuPackagePower.identifier, "native:nvapi:NVIDIA GeForce GTX 1050 Ti");
    EXPECT_FALSE(snapshot.gpuTemperature.valid);
}

// The driver calls per setting: a value that is switched off costs none, at the start and at every sample.
TEST_F(NvapiSensorTest, EverySettingCostsOnlyItsOwnDriverCalls) {
    struct Case {
        size_t metric;
        int fan, voltage, thermal, power;
    };
    for (const Case& test : {Case{kGpuPackagePower, 0, 0, 0, 1}, Case{kGpuFan, 1, 0, 0, 0},
                             Case{kGpuVoltage, 0, 1, 0, 0}, Case{kGpuHotspot, 0, 0, 1, 0},
                             Case{kGpuMemoryTemperature, 0, 0, 1, 0}}) {
        SCOPED_TRACE(policy::kMetrics[test.metric].key);
        FakeNvapi::state = {};
        const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, MetricBit(test.metric));
        ASSERT_TRUE(provider);
        Sample(*provider);
        const FakeNvapi::State& state = FakeNvapi::state;
        EXPECT_EQ(state.fanCalls, test.fan);
        EXPECT_EQ(state.voltageCalls, test.voltage);
        EXPECT_EQ(state.thermalCalls, test.thermal);
        EXPECT_EQ(state.powerCalls, test.power);
        EXPECT_EQ(state.infoCalls, test.power);
        EXPECT_EQ(state.tachCalls, 0);
        Sample(*provider, 0);
        EXPECT_EQ(state.fanCalls + state.voltageCalls + state.thermalCalls + state.powerCalls, 1);
    }
}

TEST_F(NvapiSensorTest, NothingIsOpenedWithoutAnythingToReadOrWithSeveralGpus) {
    EXPECT_FALSE(OpenNvapiProvider(FakeNvapi::Api(), 1, MetricBit(1) | MetricBit(6)));
    EXPECT_FALSE(OpenNvapiProvider(FakeNvapi::Api(), 2, kAll));
    EXPECT_EQ(FakeNvapi::state.initializeCalls, 0);
    FakeNvapi::state.gpus = 2;
    EXPECT_FALSE(OpenNvapiProvider(FakeNvapi::Api(), 1, kAll));
    EXPECT_FALSE(OpenNvapiProvider(NvapiSensorApi{}, 1, kAll)) << "no NVIDIA driver";
}

TEST_F(NvapiSensorTest, AChosenValueIsReadBesideAnIntegratedGpuAndTheAutomaticOnesAreNot) {
    FakeNvapi::state.name = "NVIDIA GeForce RTX 5070";
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 2, kAll, MetricBit(kGpuFan));
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics(), MetricBit(kGpuFan));
    EXPECT_TRUE(provider->BridgeSensor(kGpuHotspot).empty()) << "among several GPUs the bridge follows the busiest";
    FakeNvapi::state.gpus = 2;
    EXPECT_FALSE(OpenNvapiProvider(FakeNvapi::Api(), 2, 0, MetricBit(kGpuFan)));
}

TEST_F(NvapiSensorTest, TheSourceTableNamesWhatNvapiReads) {
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, kAll);
    ASSERT_TRUE(provider);
    for (size_t metric = 0; metric < policy::kSelectorCount; ++metric) {
        const char* key = policy::kMetrics[metric].key;
        EXPECT_EQ(SourceReads(key, SourceChoice::Nvapi), (provider->Metrics() & MetricBit(metric)) != 0) << key;
    }
}

TEST_F(NvapiSensorTest, ACardThatRefusesAValueKeepsItUnavailableAndIsAskedRarely) {
    FakeNvapi::state.powerStatus = kNotSupported;
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, MetricBit(kGpuPackagePower));
    ASSERT_TRUE(provider);
    EXPECT_EQ(provider->Metrics(), MetricBit(kGpuPackagePower)) << "the library could not read it either";
    for (int sample = 0; sample < 32; ++sample) {
        MetricMask attempted = ~MetricMask{0};
        EXPECT_FALSE(Sample(*provider, kAll, &attempted).gpuPackagePower.valid);
        EXPECT_EQ(attempted, sample < 3 ? MetricBit(kGpuPackagePower) : MetricMask{0})
            << "only an attempted read is named; the backoff's skipped polls attempt nothing";
    }
    EXPECT_EQ(FakeNvapi::state.powerCalls, 3);
    FakeNvapi::state.powerStatus = 0;
    MetricMask attempted = 0;
    EXPECT_TRUE(Sample(*provider, kAll, &attempted).gpuPackagePower.valid) << "a card that wakes up is read again";
    EXPECT_EQ(attempted, MetricBit(kGpuPackagePower));
    EXPECT_TRUE(Sample(*provider).gpuPackagePower.valid);
    EXPECT_EQ(FakeNvapi::state.powerCalls, 5);
}

TEST_F(NvapiSensorTest, AnUnsupportedPowerMonitorIsNeverSampled) {
    FakeNvapi::state.powerSupported = false;
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, MetricBit(kGpuPackagePower));
    ASSERT_TRUE(provider);
    EXPECT_FALSE(Sample(*provider).gpuPackagePower.valid);
    EXPECT_EQ(FakeNvapi::state.powerCalls, 0);
}

TEST_F(NvapiSensorTest, ZeroIsAReadingOnlyForTheFan) {
    FakeNvapi::state.coolerStatus = kNotSupported;
    FakeNvapi::state.microvolts = 0;
    FakeNvapi::state.milliwatts = 0;
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, kAll);
    ASSERT_TRUE(provider);
    const HardwareSensorSnapshot snapshot = Sample(*provider);
    EXPECT_TRUE(snapshot.gpuFan.valid) << "a stopped fan, read through the older function";
    EXPECT_FLOAT_EQ(snapshot.gpuFan.value, 0.0f);
    EXPECT_EQ(FakeNvapi::state.tachCalls, 1);
    EXPECT_FALSE(snapshot.gpuVoltage.valid);
    EXPECT_FALSE(snapshot.gpuPackagePower.valid);
}

TEST_F(NvapiSensorTest, AMissingFunctionLeavesOnlyItsValueOut) {
    NvapiSensorApi api = FakeNvapi::Api();
    api.powerMonitorStatus = nullptr;
    api.voltRailsStatus = nullptr;
    const auto provider = OpenNvapiProvider(api, 1, kAll);
    ASSERT_TRUE(provider);
    const HardwareSensorSnapshot snapshot = Sample(*provider);
    EXPECT_FALSE(snapshot.gpuPackagePower.valid);
    EXPECT_FALSE(snapshot.gpuVoltage.valid);
    EXPECT_TRUE(snapshot.gpuFan.valid);
}

TEST_F(NvapiSensorTest, TheMemorySensorFollowsTheSeries) {
    struct Case {
        const char* name;
        float memory;
        bool hotspot;
    };
    for (const Case& test : {Case{"NVIDIA GeForce RTX 5070", 52.0f, false}, Case{"GeForce RTX 5090", 52.0f, false},
                             Case{"NVIDIA GeForce RTX 4070 Laptop GPU", 57.0f, true},
                             Case{"NVIDIA GeForce RTX 3080", 59.0f, true},
                             Case{"NVIDIA RTX PRO 6000 Blackwell Workstation Edition", 59.0f, false}}) {
        SCOPED_TRACE(test.name);
        FakeNvapi::state = {};
        FakeNvapi::state.name = test.name;
        const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, kAll);
        ASSERT_TRUE(provider);
        const HardwareSensorSnapshot snapshot = Sample(*provider);
        EXPECT_FLOAT_EQ(snapshot.gpuMemoryTemperature.value, test.memory);
        EXPECT_EQ(snapshot.gpuHotspotTemperature.valid, test.hotspot);
        EXPECT_EQ(provider->BridgeSensor(kGpuHotspot).empty(), test.hotspot);
        EXPECT_TRUE(provider->BridgeSensor(kGpuFan).empty());
    }
}

// The default settings on a single GeForce card leave the library nothing to read of the GPU.
TEST_F(NvapiSensorTest, NoGpuMetricIsLeftForTheLibraryOnASingleGeForceCard) {
    HardwareSensorsConfig config;
    const MetricMask nvml = MetricBit(1) | MetricBit(6) | MetricBit(7);
    const auto provider = OpenNvapiProvider(FakeNvapi::Api(), 1, NativelyWantedMetrics(config).automatic & ~nvml);
    ASSERT_TRUE(provider);
    HardwareSensorsConfig bridge;
    PlanSources(config, {{nvml, SourceChoice::Nvml}, {provider->Metrics(), provider->Source()}}, &bridge);
    for (size_t metric = 0; metric < policy::kSelectorCount; ++metric) {
        if (policy::kMetrics[metric].scope == policy::MetricScope::Gpu)
            EXPECT_EQ(bridge.*kSelectorFields[metric], "off") << policy::kMetrics[metric].key;
    }
}

}  // namespace

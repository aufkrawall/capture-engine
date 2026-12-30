// The GPU hotspot of Blackwell cards (captureengine/sensors/gpu_hotspot.h), over a fake driver and a fake NVAPI list.
#include "captureengine/sensors/gpu_hotspot.h"

#include <gtest/gtest.h>

#include "captureengine/sensors/sensor_plugin.h"
#include "captureengine/sensors/sensor_selection_policy.h"

namespace {

using ce::hardware_sensors::DecodeHotspot;
using ce::hardware_sensors::GpuHotspotReader;
using ce::hardware_sensors::HotspotBackend;
using ce::hardware_sensors::HotspotChannels;
using ce::hardware_sensors::HotspotOnlyHardware;
using ce::hardware_sensors::HotspotState;
using ce::hardware_sensors::NvidiaAdapterIndex;
using ce::hardware_sensors::PciAddress;

// Read from an RTX 5070 at idle: 33.19, 31.00, 30.88, 35.41, 35.41 and 31.84 degrees, core temperature 31.
constexpr HotspotChannels kRtx5070 = {0x40002130, 0x40001F00, 0x40001EE0, 0x40002368, 0x40002368, 0x40001FD8};

struct FakeGpu {
    HotspotState opened = HotspotState::Active;
    std::vector<PciAddress> adapters = {{6, 0, 0}};
    HotspotChannels channels = kRtx5070;
    bool answers = true;
    int opens = 0;
    std::vector<uint32_t> busesRead;

    HotspotBackend Backend() {
        HotspotBackend backend;
        backend.open = [this] {
            ++opens;
            return opened;
        };
        backend.adapters = [this] { return adapters; };
        backend.read = [this](const PciAddress& address, HotspotChannels& raw) {
            busesRead.push_back(address.bus);
            raw = channels;
            return answers;
        };
        return backend;
    }
};

TEST(GpuHotspotOnlyTest, TheLibrarysGpuPartStaysOffWhenOnlyThePawnIoHotspotIsWanted) {
    std::array<std::string, ce::hardware_sensors::policy::kMetricCount> selectors;
    selectors.fill("off");
    selectors[0] = "auto";  // the CPU temperature does not matter
    selectors[ce::hardware_sensors::policy::kGpuHotspotMetric] = GpuHotspotReader::SensorIdentifier("/gpu-nvidia/0");
    ASSERT_TRUE(HotspotOnlyHardware(selectors));
    EXPECT_EQ(*HotspotOnlyHardware(selectors), "/gpu-nvidia/0");
    selectors[4] = "auto";
    EXPECT_FALSE(HotspotOnlyHardware(selectors)) << "the library is needed for the fan";
    selectors[4] = "off";
    for (const char* other : {"auto", "off", "/gpu-nvidia/0/temperature/2", "/gpu-amd/0/temperature/pawnio-hotspot",
                              "/temperature/pawnio-hotspot"}) {
        selectors[ce::hardware_sensors::policy::kGpuHotspotMetric] = other;
        EXPECT_FALSE(HotspotOnlyHardware(selectors)) << other;
    }
}

}  // namespace

TEST(GpuHotspotTest, DecodesTheHighestChannelOfARealReading) {
    const auto value = DecodeHotspot(kRtx5070);
    if (!value)
        FAIL() << "value has no value";
    EXPECT_FLOAT_EQ(*value, 35.40625f);
}

TEST(GpuHotspotTest, IgnoresChannelsWithoutTheValidBit) {
    HotspotChannels raw = kRtx5070;
    raw[3] = raw[4] = 0x00005A00;  // 90 degrees, but not valid
    const auto value = DecodeHotspot(raw);
    if (!value)
        FAIL() << "value has no value";
    EXPECT_FLOAT_EQ(*value, 33.1875f);
    EXPECT_FALSE(DecodeHotspot({}).has_value());
}

TEST(GpuHotspotTest, AGpuThatFellOffTheBusIsNotTwoHundredFiftySixDegrees) {
    HotspotChannels raw;
    raw.fill(0xFFFFFFFFull);
    EXPECT_FALSE(DecodeHotspot(raw).has_value());
}

TEST(GpuHotspotTest, OnlyNvidiaHardwareIdentifiersHaveAnAdapterIndex) {
    EXPECT_EQ(NvidiaAdapterIndex("/gpu-nvidia/0"), 0u);
    EXPECT_EQ(NvidiaAdapterIndex("/gpu-nvidia/12"), 12u);
    for (const char* other : {"/gpu-amd/0", "/gpu-nvidia/", "/gpu-nvidia/0/temperature/0", "/gpu-nvidia/x", "/gpu-nvidia/-1",
                              "/gpu-nvidia/99999999999", ""}) {
        EXPECT_FALSE(NvidiaAdapterIndex(other).has_value()) << other;
    }
}

TEST(GpuHotspotTest, ReadsTheGpuTheIdentifierNames) {
    FakeGpu gpu;
    gpu.adapters = {{1, 0, 0}, {6, 0, 0}};
    GpuHotspotReader reader(gpu.Backend());
    EXPECT_TRUE(reader.Read("/gpu-nvidia/1").has_value());
    EXPECT_TRUE(reader.Read("/gpu-nvidia/0").has_value());
    EXPECT_EQ(gpu.busesRead, (std::vector<uint32_t>{6, 1}));
    EXPECT_EQ(gpu.opens, 1);
}

TEST(GpuHotspotTest, TheDriverIsNotOpenedForAnotherVendorsCard) {
    FakeGpu gpu;
    GpuHotspotReader reader(gpu.Backend());
    EXPECT_FALSE(reader.Read("/gpu-amd/0").has_value());
    EXPECT_EQ(gpu.opens, 0);
    EXPECT_FALSE(reader.TakeStateChange().has_value());
}

TEST(GpuHotspotTest, AFailedOpenIsReportedOnceAndNotRepeated) {
    FakeGpu gpu;
    gpu.opened = HotspotState::NeedsElevation;
    GpuHotspotReader reader(gpu.Backend());
    for (int sample = 0; sample < 5; ++sample)
        EXPECT_FALSE(reader.Read("/gpu-nvidia/0").has_value());
    EXPECT_EQ(gpu.opens, 1);
    EXPECT_TRUE(gpu.busesRead.empty());
    EXPECT_EQ(reader.TakeStateChange(), HotspotState::NeedsElevation);
    EXPECT_FALSE(reader.TakeStateChange().has_value());
}

TEST(GpuHotspotTest, AGpuOutsideTheNvapiListIsReported) {
    FakeGpu gpu;
    gpu.adapters.clear();
    GpuHotspotReader reader(gpu.Backend());
    EXPECT_FALSE(reader.Read("/gpu-nvidia/0").has_value());
    EXPECT_EQ(reader.TakeStateChange(), HotspotState::AdapterUnknown);
}

TEST(GpuHotspotTest, ACardWithoutTheSensorIsAskedRarelyAndRecoversWhenItAnswers) {
    FakeGpu gpu;
    gpu.answers = false;
    GpuHotspotReader reader(gpu.Backend());
    for (uint32_t sample = 0; sample < GpuHotspotReader::kPatience; ++sample) {
        EXPECT_FALSE(reader.TakeStateChange().has_value()) << "one missed sample is not worth a log line";
        EXPECT_FALSE(reader.Read("/gpu-nvidia/0").has_value());
    }
    EXPECT_EQ(reader.TakeStateChange(), HotspotState::ReadFailed);
    ASSERT_EQ(gpu.busesRead.size(), GpuHotspotReader::kPatience);

    gpu.answers = true;  // the laptop's GPU woke up
    for (uint32_t sample = 1; sample < GpuHotspotReader::kRetryInterval; ++sample)
        EXPECT_FALSE(reader.Read("/gpu-nvidia/0").has_value());
    EXPECT_EQ(gpu.busesRead.size(), GpuHotspotReader::kPatience);
    EXPECT_TRUE(reader.Read("/gpu-nvidia/0").has_value());
    EXPECT_TRUE(reader.Read("/gpu-nvidia/0").has_value()) << "back to every sample";
    EXPECT_EQ(reader.TakeStateChange(), HotspotState::Active);
}

TEST(GpuHotspotTest, ItsSensorIdentifierCanBeConfiguredAndReported) {
    const std::string identifier = GpuHotspotReader::SensorIdentifier("/gpu-nvidia/0");
    EXPECT_TRUE(ce::hardware_sensors::policy::IsValidSensorIdentifier(identifier));
    EXPECT_STREQ(ce::hardware_sensors::policy::kMetrics[ce::hardware_sensors::policy::kGpuHotspotMetric].key,
                 "gpu_hotspot_temperature");
}

TEST(GpuHotspotTest, EveryStateReachesTheLogThroughTheBridgeProtocol) {
    for (const HotspotState state :
         {HotspotState::Active, HotspotState::DriverMissing, HotspotState::NeedsElevation, HotspotState::ModuleMissing,
          HotspotState::ModuleRejected, HotspotState::AdapterUnknown, HotspotState::ReadFailed}) {
        const std::string token = ce::hardware_sensors::HotspotStateToken(state);
        ce::hardware_sensors::BridgeMessage message;
        ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage("CE_LHM_NOTICE\t" + token, message)) << token;
        EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Notice);
        EXPECT_EQ(message.detail, token);
        EXPECT_NE(ce::hardware_sensors::DescribeHotspotToken(token), nullptr) << token;
    }
    EXPECT_EQ(ce::hardware_sensors::DescribeHotspotToken("Other"), nullptr);
    ce::hardware_sensors::BridgeMessage message;
    for (const char* invalid : {"CE_LHM_NOTICE", "CE_LHM_NOTICE\t", "CE_LHM_NOTICE\tA\tB", "CE_LHM_NOTICE\tA B"})
        EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(invalid, message)) << invalid;
}

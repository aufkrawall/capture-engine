#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "captureengine/sensors/sensor_bridge_host.h"
#include "captureengine/sensors/sensor_plugin.h"
#include "captureengine/sensors/sensor_selection_policy.h"
#include "common/overlay/overlay_layout_policy.h"

namespace {

std::string ReadProjectFile(const std::filesystem::path& relativePath) {
    const std::filesystem::path path = std::filesystem::current_path() / relativePath;
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

size_t CountOccurrences(const std::string& text, const std::string& needle) {
    size_t count = 0;
    for (size_t offset = 0; (offset = text.find(needle, offset)) != std::string::npos; offset += needle.size())
        ++count;
    return count;
}

}  // namespace

TEST(HardwareSensorBridgeTest, ParsesCompleteAndUnavailableSamples) {
    ce::hardware_sensors::BridgeMessage message;
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(
        "CE_LHM_SAMPLE\t17\t58.25\t/cpu/0/temperature/0\t63\t/gpu-nvidia/0/temperature/0\t95.5\t"
        "/cpu/0/power/0\t241.5\t/gpu-nvidia/0/power/0\t1450\t/gpu-nvidia/0/fan/0\t4800\t/cpu/0/clock/1\t"
        "2700\t/gpu-nvidia/0/clock/0\t810\t/gpu-nvidia/0/clock/4\t0.805\t/gpu-nvidia/0/voltage/0\t"
        "81.5\t/gpu-nvidia/0/temperature/2\t88\t/gpu-nvidia/0/temperature/3\t5300\t/ce/cpu/clock/maximum",
        message));
    ASSERT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Sample);
    EXPECT_EQ(message.snapshot.sequence, 17u);
    EXPECT_TRUE(message.snapshot.cpuTemperature.valid);
    EXPECT_FLOAT_EQ(message.snapshot.cpuTemperature.value, 58.25f);
    EXPECT_TRUE(message.snapshot.cpuPackagePower.valid);
    EXPECT_FLOAT_EQ(message.snapshot.cpuPackagePower.value, 95.5f);
    EXPECT_TRUE(message.snapshot.gpuFan.valid);
    EXPECT_EQ(message.snapshot.gpuFan.identifier, "/gpu-nvidia/0/fan/0");
    EXPECT_TRUE(message.snapshot.cpuCoreClock.valid);
    EXPECT_FLOAT_EQ(message.snapshot.cpuCoreClock.value, 4800.0f);
    ASSERT_TRUE(message.snapshot.cpuMaxCoreClock.valid);
    EXPECT_FLOAT_EQ(message.snapshot.cpuMaxCoreClock.value, 5300.0f);
    EXPECT_TRUE(message.snapshot.gpuCoreClock.valid);
    EXPECT_EQ(message.snapshot.gpuCoreClock.identifier, "/gpu-nvidia/0/clock/0");
    EXPECT_TRUE(message.snapshot.gpuMemoryClock.valid);
    EXPECT_FLOAT_EQ(message.snapshot.gpuMemoryClock.value, 810.0f);
    EXPECT_TRUE(message.snapshot.gpuVoltage.valid);
    EXPECT_FLOAT_EQ(message.snapshot.gpuVoltage.value, 0.805f);
    EXPECT_TRUE(message.snapshot.gpuHotspotTemperature.valid);
    EXPECT_FLOAT_EQ(message.snapshot.gpuHotspotTemperature.value, 81.5f);
    EXPECT_EQ(message.snapshot.gpuHotspotTemperature.identifier, "/gpu-nvidia/0/temperature/2");
    EXPECT_TRUE(message.snapshot.gpuMemoryTemperature.valid);
    EXPECT_FLOAT_EQ(message.snapshot.gpuMemoryTemperature.value, 88.0f);

    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(
        "CE_LHM_SAMPLE\t18\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-", message));
    EXPECT_FALSE(message.snapshot.cpuTemperature.valid);
    EXPECT_FALSE(message.snapshot.gpuTemperature.valid);
    EXPECT_FALSE(message.snapshot.cpuPackagePower.valid);
    EXPECT_FALSE(message.snapshot.gpuPackagePower.valid);
    EXPECT_FALSE(message.snapshot.gpuFan.valid);
    EXPECT_FALSE(message.snapshot.cpuCoreClock.valid);
    EXPECT_FALSE(message.snapshot.gpuCoreClock.valid);
    EXPECT_FALSE(message.snapshot.gpuMemoryClock.valid);
    EXPECT_FALSE(message.snapshot.gpuVoltage.valid);
    EXPECT_FALSE(message.snapshot.gpuHotspotTemperature.valid);
    EXPECT_FALSE(message.snapshot.gpuMemoryTemperature.valid);
    EXPECT_FALSE(message.snapshot.cpuMaxCoreClock.valid);
}

TEST(HardwareSensorBridgeTest, BoundsTheMaximumClockAndRejectsTheOldTenMetricFormat) {
    std::string prefix = "CE_LHM_SAMPLE\t21";
    for (size_t index = 0; index < 9; ++index)
        prefix += "\t-\t-";
    ce::hardware_sensors::BridgeMessage message;
    // Before the GPU hotspot and memory temperatures the maximum clock was the tenth pair, not the twelfth.
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(prefix + "\t5000\t/ce/cpu/clock/maximum", message));
    prefix += "\t-\t-\t-\t-";
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(prefix, message));
    for (const char* invalid : {"0", "-1", "20001", "nan", "inf", "-"}) {
        EXPECT_FALSE(
            ce::hardware_sensors::ParseBridgeMessage(prefix + "\t" + invalid + "\t/ce/cpu/clock/maximum", message));
    }
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(prefix + "\t5000\tinvalid", message));
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(prefix + "\t5000\t/ce/cpu/clock/maximum", message));
    EXPECT_FALSE(message.snapshot.cpuCoreClock.valid);
    EXPECT_TRUE(message.snapshot.cpuMaxCoreClock.valid);
    EXPECT_FLOAT_EQ(message.snapshot.cpuMaxCoreClock.value, 5000.0f);
}

// Without elevation LibreHardwareMonitor cannot open its kernel driver and every
// CPU power and clock rail reads exactly 0, which used to reach the overlay as a
// confident "0 W". The bridge now suppresses those rails to "-", and a zero that
// still arrives carrying an identifier is malformed for every metric except a
// fan, which really can be stopped.
TEST(HardwareSensorBridgeTest, RejectsUnreadableZeroRailsButKeepsAStoppedFan) {
    ce::hardware_sensors::BridgeMessage message;
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(
        "CE_LHM_SAMPLE\t19\t-\t-\t41\t/gpu-nvidia/0/temperature/0\t-\t-\t180.25\t/gpu-nvidia/0/power/0\t"
        "0\t/gpu-nvidia/0/fan/1\t-\t-\t210\t/gpu-nvidia/0/clock/0\t810\t/gpu-nvidia/0/clock/4\t0.72\t"
        "/gpu-nvidia/0/voltage/0\t-\t-\t-\t-\t-\t-",
        message));
    ASSERT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Sample);
    EXPECT_TRUE(message.snapshot.gpuFan.valid);
    EXPECT_FLOAT_EQ(message.snapshot.gpuFan.value, 0.0f);
    EXPECT_EQ(message.snapshot.gpuFan.identifier, "/gpu-nvidia/0/fan/1");
    EXPECT_FALSE(message.snapshot.cpuTemperature.valid);
    EXPECT_FALSE(message.snapshot.cpuPackagePower.valid);
    EXPECT_FALSE(message.snapshot.cpuCoreClock.valid);
    EXPECT_TRUE(message.snapshot.gpuTemperature.valid);
    EXPECT_TRUE(message.snapshot.gpuCoreClock.valid);
    EXPECT_TRUE(message.snapshot.gpuVoltage.valid);

    for (const char* line : {
             "CE_LHM_SAMPLE\t20\t0\t/cpu/0/temperature/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t0\t/cpu/0/power/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t0\t/gpu-nvidia/0/power/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t0\t/amdcpu/0/clock/1\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t0\t/gpu-nvidia/0/voltage/0\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t0\t/gpu-nvidia/0/temperature/2\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t0\t/gpu-nvidia/0/temperature/3\t-\t-",
         }) {
        SCOPED_TRACE(line);
        EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(line, message));
        EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Invalid);
    }

    // The same zero on the fan is a real stopped-fan reading, not a rejection.
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(
        "CE_LHM_SAMPLE\t20\t-\t-\t-\t-\t-\t-\t-\t-\t0\t/gpu-nvidia/0/fan/1\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-", message));
    EXPECT_TRUE(message.snapshot.gpuFan.valid);
}

TEST(HardwareSensorBridgeTest, ReadTimesTravelInALineOfTheirOwn) {
    ce::hardware_sensors::BridgeReadTimes times;
    times.cpuUs = 12400;
    times.hotspotUs = 0;
    const std::string line = ce::hardware_sensors::BuildReadTimesLine(times);
    EXPECT_EQ(line, "CE_LHM_TIMES\t12400\t-\t0");
    ce::hardware_sensors::BridgeMessage message;
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage(line, message));
    EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::ReadTimes);
    EXPECT_EQ(message.snapshot.readTimes.cpuUs, 12400u);
    EXPECT_EQ(message.snapshot.readTimes.gpuUs, ce::hardware_sensors::BridgeReadTimes::kNotRead);
    EXPECT_EQ(message.snapshot.readTimes.hotspotUs, 0u);
    for (const char* invalid : {"CE_LHM_TIMES\t1\t2", "CE_LHM_TIMES\t1\t2\t3\t4", "CE_LHM_TIMES\t-1\t2\t3",
                                "CE_LHM_TIMES\t1\tx\t3", "CE_LHM_TIMES\t1\t2\t99999999999"}) {
        EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(invalid, message)) << invalid;
        EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Invalid);
    }
}

// A shorter line is the previous five-metric wire format. It must be rejected
// outright rather than parsed into shifted fields.
TEST(HardwareSensorBridgeTest, RejectsTheSupersededNarrowerSampleFormat) {
    ce::hardware_sensors::BridgeMessage message;
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(
        "CE_LHM_SAMPLE\t17\t58.25\t/cpu/0/temperature/0\t63\t/gpu-nvidia/0/temperature/0\t"
        "95.5\t/cpu/0/power/0\t241.5\t/gpu-nvidia/0/power/0\t1450\t/gpu-nvidia/0/fan/0",
        message));
    EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Invalid);
}

TEST(HardwareSensorBridgeTest, RejectsMalformedOrUnboundedSamples) {
    ce::hardware_sensors::BridgeMessage message;
    for (const char* line : {
             "CE_LHM_SAMPLE\t0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\tnan\t/cpu/0/temperature/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t251\t/cpu/0/temperature/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t50\t/\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t50\t/cpu/\xC3\xA4\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t50\t../unsafe\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t0\t/cpu/0/temperature/0\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t-\t-\t-\t-\t-\t-\t-\t-\t-\t-\t20001\t/cpu/0/clock/1\t-\t-\t-\t-\t-\t-\t-\t-",
             "CE_LHM_SAMPLE\t1\t50\t/cpu/0/temperature/0\t-\t-\t-\t-\t-\t-",
             "arbitrary output",
         }) {
        SCOPED_TRACE(line);
        EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(line, message));
        EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Invalid);
    }
}

TEST(HardwareSensorBridgeTest, BoundsControlMessagesAndStaleSamples) {
    ce::hardware_sensors::BridgeMessage message;
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage("CE_LHM_READY\t0.9.6.0", message));
    EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Ready);
    EXPECT_EQ(message.detail, "0.9.6.0");
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage("CE_LHM_ERROR\tFileLoadException", message));
    EXPECT_EQ(message.kind, ce::hardware_sensors::BridgeMessageKind::Error);
    ASSERT_TRUE(ce::hardware_sensors::ParseBridgeMessage("CE_LHM_ERROR\tLibraryLoadFailed-0x80131515", message));
    EXPECT_EQ(message.detail, "LibraryLoadFailed-0x80131515");
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage("CE_LHM_ERROR\tpath leaked!", message));
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(std::string(4097, 'A'), message));
    std::string embeddedNull = "CE_LHM_READY\t0.9.6.0";
    embeddedNull.push_back('\0');
    EXPECT_FALSE(ce::hardware_sensors::ParseBridgeMessage(embeddedNull, message));

    ce::hardware_sensors::HardwareSensorSnapshot snapshot;
    snapshot.receivedTickMs = 1000;
    EXPECT_TRUE(ce::hardware_sensors::IsSnapshotFresh(snapshot, 6000, 1000));
    EXPECT_FALSE(ce::hardware_sensors::IsSnapshotFresh(snapshot, 6001, 1000));
    EXPECT_TRUE(ce::hardware_sensors::IsSnapshotFresh(snapshot, 30999, 10000));
    EXPECT_FALSE(ce::hardware_sensors::IsSnapshotFresh(snapshot, 31001, 10000));
    EXPECT_FALSE(ce::hardware_sensors::IsSnapshotFresh(snapshot, 999, 1000));
}

TEST(HardwareSensorOverlayTest, FormatsOptionalSuffixesOnTheUsageRows) {
    char value[96] = {};
    ce::overlay_layout::FormatCpuMetricsValue(value, sizeof(value), 12.4f, 44.4f, true, 58.2f, true, 65.1f);
    EXPECT_STREQ(value, "12% (44%)  58 C  65 W");

    ce::overlay_layout::FormatGpuMetricsValue(value, sizeof(value), true, 98.6f, true, 62.0f, true, 240.0f, true,
                                              1450.0f);
    EXPECT_STREQ(value, "99%  62 C  240 W  1450 RPM");

    ce::overlay_layout::FormatGpuMetricsValue(value, sizeof(value), false, 0.0f, false, 0.0f, false, 0.0f, false,
                                              0.0f);
    EXPECT_STREQ(value, "--");

    ce::overlay_layout::FormatGpuMetricsValue(value, sizeof(value), false, 0.0f, false, 0.0f, false, 0.0f, true,
                                              0.0f);
    EXPECT_STREQ(value, "--  0 RPM");
}

// The load span and the appended readings are colored separately, so the split
// offset must land exactly after the percentage and must still be well defined
// when nothing is appended.
TEST(HardwareSensorOverlayTest, ReportsWhereTheLoadColoredSpanEnds) {
    char value[96] = {};
    size_t sensorOffset = 0;
    ce::overlay_layout::FormatGpuMetricsValue(value, sizeof(value), true, 98.6f, true, 62.0f, true, 240.0f, true,
                                              1450.0f, &sensorOffset);
    EXPECT_STREQ(value, "99%  62 C  240 W  1450 RPM");
    ASSERT_LT(sensorOffset, strlen(value));
    EXPECT_EQ(std::string(value, sensorOffset), "99%");
    EXPECT_EQ(std::string(value + sensorOffset), "  62 C  240 W  1450 RPM");

    sensorOffset = 0;
    ce::overlay_layout::FormatGpuMetricsValue(value, sizeof(value), true, 98.6f, false, 0.0f, false, 0.0f, false,
                                              0.0f, &sensorOffset);
    EXPECT_STREQ(value, "99%");
    EXPECT_EQ(sensorOffset, strlen(value));

    sensorOffset = 0;
    ce::overlay_layout::FormatCpuMetricsValue(value, sizeof(value), 12.4f, 44.4f, true, 58.2f, true, 65.1f,
                                              &sensorOffset);
    EXPECT_EQ(std::string(value, sensorOffset), "12% (44%)");
}

TEST(HardwareSensorOverlayTest, FormatsTheClockRowsAndOmitsUnreadableValues) {
    char value[64] = {};
    ce::overlay_layout::FormatGpuClocksValue(value, sizeof(value), true, 2700.0f, true, 810.0f, true, 0.805f);
    EXPECT_STREQ(value, "2700 MHz  810 MHz  0.805 V");

    ce::overlay_layout::FormatGpuClocksValue(value, sizeof(value), false, 0.0f, true, 810.0f, false, 0.0f);
    EXPECT_STREQ(value, "810 MHz");

    ce::overlay_layout::FormatGpuClocksValue(value, sizeof(value), false, 0.0f, false, 0.0f, false, 0.0f);
    EXPECT_STREQ(value, "");

    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), true, 4825.0f, false, 0.0f);
    EXPECT_STREQ(value, "4825 MHz");

    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), true, 4825.0f, true, 5200.0f);
    EXPECT_STREQ(value, "4825 MHz (5200 MHz)");

    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), false, 0.0f, true, 5200.0f);
    EXPECT_STREQ(value, "-- (5200 MHz)");

    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), false, 0.0f, false, 0.0f);
    EXPECT_STREQ(value, "");
}

TEST(HardwareSensorOverlayTest, ClockFormattingBoundsOutputAndHandlesUnreadableTransitions) {
    char value[48] = {};
    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), true, 20000.0f, true, 20000.0f);
    EXPECT_STREQ(value, "20000 MHz (20000 MHz)");
    ce::overlay_layout::FormatCpuClocksValue(value, sizeof(value), false, 0.0f, false, 0.0f);
    EXPECT_STREQ(value, "");
    char tiny[2] = {'x', 'x'};
    ce::overlay_layout::FormatCpuClocksValue(tiny, sizeof(tiny), true, 5000.0f, true, 5200.0f);
    EXPECT_EQ(tiny[1], '\0');
    ce::overlay_layout::FormatCpuClocksValue(nullptr, 0, true, 5000.0f, true, 5200.0f);
}

// An unelevated run reads no CPU clock at all; reserving the row anyway would
// leave a labelled blank line in the overlay.
TEST(HardwareSensorOverlayTest, ReservesAClockRowOnlyWhenItHasAValue) {
    ce::overlay_layout::RowInputs inputs = {};
    inputs.showGPU = true;
    inputs.showCPU = true;
    uint32_t mask = ce::overlay_layout::BuildOverlayRowMask(inputs);
    EXPECT_EQ(mask & ce::overlay_layout::kRowGPUClocks, 0u);
    EXPECT_EQ(mask & ce::overlay_layout::kRowCPUClocks, 0u);

    inputs.showGPUClocks = true;
    inputs.showCPUClocks = true;
    mask = ce::overlay_layout::BuildOverlayRowMask(inputs);
    EXPECT_NE(mask & ce::overlay_layout::kRowGPUClocks, 0u);
    EXPECT_NE(mask & ce::overlay_layout::kRowCPUClocks, 0u);

    // The clock rows follow their usage row, so hiding CPU or GPU hides both.
    inputs.showGPU = false;
    inputs.showCPU = false;
    mask = ce::overlay_layout::BuildOverlayRowMask(inputs);
    EXPECT_EQ(mask & ce::overlay_layout::kRowGPUClocks, 0u);
    EXPECT_EQ(mask & ce::overlay_layout::kRowCPUClocks, 0u);
}

TEST(HardwareSensorOverlayTest, FormatsOnlyWhenTheCachedOverlayLayoutRefreshes) {
    const std::string implementation = ReadProjectFile("hook/overlay/overlay_adapter_render.cpp");
    ASSERT_FALSE(implementation.empty());
    EXPECT_EQ(CountOccurrences(implementation, "FormatCpuMetricsValue("), 1u);
    EXPECT_EQ(CountOccurrences(implementation, "FormatGpuMetricsValue("), 1u);
    EXPECT_EQ(CountOccurrences(implementation, "FormatGpuClocksValue("), 1u);
    EXPECT_EQ(CountOccurrences(implementation, "FormatCpuClocksValue("), 1u);
    EXPECT_NE(implementation.find("if (refreshLayout)"), std::string::npos);
    EXPECT_NE(implementation.find("cachedCpuMetricsText"), std::string::npos);
    EXPECT_NE(implementation.find("cachedGpuMetricsText"), std::string::npos);
    EXPECT_NE(implementation.find("cachedGpuClocksText"), std::string::npos);
    EXPECT_NE(implementation.find("cachedCpuClocksText"), std::string::npos);
}

// The bridge used to be a PowerShell script beside the executable. It is native
// now, so the invariants that script carried have to hold in the C++ role: only
// the CPU and GPU visitors are enabled, the poll wait stays interruptible, and
// no interpreter is involved anywhere.
TEST(HardwareSensorBridgeTest, NativeBridgeUsesDirectCpuGpuVisitorsAndAnInterruptibleWait) {
    const std::string bridge = ReadProjectFile("captureengine/sensors/sensor_bridge_lhm.cpp");
    const std::string host = ReadProjectFile("captureengine/sensors/sensor_bridge_host.cpp");
    ASSERT_FALSE(bridge.empty());
    ASSERT_FALSE(host.empty());
    EXPECT_NE(bridge.find("IsCpuEnabled"), std::string::npos);
    EXPECT_NE(bridge.find("IsGpuEnabled"), std::string::npos);
    EXPECT_EQ(bridge.find("IsMotherboardEnabled"), std::string::npos);
    EXPECT_EQ(bridge.find("IsStorageEnabled"), std::string::npos);
    EXPECT_EQ(bridge.find("IsNetworkEnabled"), std::string::npos);
    // The root hardware list is a constructed generic type the runtime refuses
    // to marshal, so the roots arrive through the public lifecycle events.
    EXPECT_NE(bridge.find("add_HardwareAdded"), std::string::npos);
    EXPECT_NE(bridge.find("add_HardwareRemoved"), std::string::npos);
    EXPECT_NE(bridge.find("CreateDelegate"), std::string::npos);
    // Enum ordinals come from the loaded library's metadata, never a constant,
    // and an unresolvable scope fails with a reason instead of going quiet.
    EXPECT_NE(bridge.find("ResolveEnumMember"), std::string::npos);
    EXPECT_NE(bridge.find("CpuHardwareTypeUnknown"), std::string::npos);
    EXPECT_NE(bridge.find("GpuHardwareTypeUnknown"), std::string::npos);
    EXPECT_NE(bridge.find("NoHardwareDiscovered"), std::string::npos);
    EXPECT_NE(host.find("WaitForSingleObject(shutdownEvent, arguments.pollIntervalMs)"), std::string::npos);
    EXPECT_NE(host.find("CE_LHM_SAMPLE"), std::string::npos);
    EXPECT_NE(host.find("COINIT_MULTITHREADED"), std::string::npos);
}

// Nothing in the shipped tree may reintroduce an interpreted bridge: the
// integration must need no file beyond the user-supplied library.
TEST(HardwareSensorBridgeTest, NoInterpretedBridgeRemainsAnywhere) {
    const std::string implementation = ReadProjectFile("captureengine/sensors/sensor_plugin.cpp");
    const std::string finalize = ReadProjectFile("tools/build/build_project_finalize.py");
    const std::string packaging = ReadProjectFile("tools/build/build_packaging.py");
    ASSERT_FALSE(implementation.empty());
    ASSERT_FALSE(finalize.empty());
    ASSERT_FALSE(packaging.empty());
    EXPECT_TRUE(ReadProjectFile("plugins/LibreHardwareMonitor/CaptureEngine.LibreHardwareMonitor.ps1").empty());
    for (const std::string& source : {implementation, finalize, packaging}) {
        EXPECT_EQ(source.find(".ps1"), std::string::npos);
        EXPECT_EQ(source.find("powershell"), std::string::npos);
        EXPECT_EQ(source.find("PowerShell"), std::string::npos);
    }
    // The bridge role is the product executable itself.
    EXPECT_NE(implementation.find("captureengine.exe"), std::string::npos);
    EXPECT_NE(implementation.find("kSensorBridgeCommand"), std::string::npos);
}

// CaptureEngine must never become a loose .sys extractor or arbitrary downloader.
// It bundles the official Microsoft-signed PawnIO installer and verifies its
// Authenticode signature and pinned SHA-256 digest before executing under UAC.
TEST(HardwareSensorBridgeTest, PawnIoSetupVerifiesBundledInstallerLocally) {
    const std::string setup = ReadProjectFile("captureengine/sensors/pawnio_setup.cpp");
    ASSERT_FALSE(setup.empty());
    EXPECT_EQ(setup.find(".sys"), std::string::npos);
    EXPECT_EQ(setup.find("urlopen"), std::string::npos);
    EXPECT_EQ(setup.find("URLDownload"), std::string::npos);
    EXPECT_EQ(setup.find("WinHttp"), std::string::npos);
    EXPECT_EQ(setup.find(".ps1"), std::string::npos);
    EXPECT_EQ(setup.find("powershell"), std::string::npos);
    EXPECT_NE(setup.find("PawnIO_setup.exe"), std::string::npos);
    EXPECT_NE(setup.find("VerifyPawnIoSetupBinary"), std::string::npos);
    EXPECT_NE(setup.find("ComputeFileSha256"), std::string::npos);
    EXPECT_EQ(setup.find(".detach()"), std::string::npos);
}

// The tray prompt is gone; the setup API's driver offer records "don't ask again" per user, and the process itself
// runs as invoker: elevation is requested only for the setup action.
TEST(HardwareSensorBridgeTest, PawnIoSetupPersistsOnlySuppressionPerUserAndRunsAsInvoker) {
    const std::string setup = ReadProjectFile("captureengine/sensors/pawnio_setup.cpp");
    const std::string manifest = ReadProjectFile("captureengine/captureengine.manifest");
    ASSERT_FALSE(setup.empty());
    ASSERT_FALSE(manifest.empty());
    EXPECT_NE(setup.find("SuppressPrompt()"), std::string::npos);
    EXPECT_NE(setup.find("HKEY_CURRENT_USER"), std::string::npos);
    EXPECT_NE(manifest.find("level=\"asInvoker\""), std::string::npos);
}

// The CLR is reached through frozen mscorlib COM contracts rather than name
// based IDispatch, which the runtime answers with E_NOTIMPL for these types and
// which LibreHardwareMonitor's internal hardware classes do not expose at all.
TEST(HardwareSensorBridgeTest, ClrInteropBindsOnlyTheFrozenMscorlibContracts) {
    const std::string interop = ReadProjectFile("captureengine/sensors/clr_interop.cpp");
    ASSERT_FALSE(interop.empty());
    EXPECT_NE(interop.find("CLRCreateInstance"), std::string::npos);
    EXPECT_NE(interop.find("v4.0.30319"), std::string::npos);
    EXPECT_NE(interop.find("UnsafeLoadFrom"), std::string::npos);
    EXPECT_NE(interop.find("InvokeMember"), std::string::npos);
    EXPECT_NE(interop.find("Unwrap"), std::string::npos);
    EXPECT_EQ(interop.find("GetIDsOfNames"), std::string::npos);
    // Reserved-slot placeholders are what keep the hand-declared vtables aligned
    // with the published interfaces; losing them silently shifts every call.
    EXPECT_EQ(CountOccurrences(interop, "CE_CLR_RESERVED_SLOT(56)"), 1u);
    EXPECT_EQ(CountOccurrences(interop, "CE_CLR_RESERVED_SLOT(36)"), 2u);
}

TEST(HardwareSensorBridgeTest, NativeHostContainsTheChildAndRestrictsInheritedHandles) {
    const std::string implementation = ReadProjectFile("captureengine/sensors/sensor_plugin.cpp");
    const std::string service = ReadProjectFile("captureengine/sensors/sensor_service.cpp");
    ASSERT_FALSE(implementation.empty());
    ASSERT_FALSE(service.empty());
    EXPECT_NE(implementation.find("JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE"), std::string::npos);
    EXPECT_NE(implementation.find("CREATE_SUSPENDED"), std::string::npos);
    EXPECT_NE(implementation.find("AssignProcessToJobObject"), std::string::npos);
    EXPECT_NE(implementation.find("PROC_THREAD_ATTRIBUTE_HANDLE_LIST"), std::string::npos);
    // Selector option names are derived from the shared metric table, so the
    // launcher spells them the same way the bridge parses them.
    EXPECT_NE(implementation.find("MetricSelectorOption(metric)"), std::string::npos);
    for (size_t metric = 0; metric < ce::hardware_sensors::policy::kSelectorCount; ++metric) {
        SCOPED_TRACE(ce::hardware_sensors::policy::kMetrics[metric].key);
        const std::wstring option = ce::hardware_sensors::MetricSelectorOption(metric);
        EXPECT_FALSE(option.empty());
        EXPECT_EQ(option.substr(0, 2), L"--");
        EXPECT_EQ(option.back(), L'=');
        EXPECT_EQ(option.find(L'_'), std::wstring::npos);
    }
    EXPECT_TRUE(ce::hardware_sensors::MetricSelectorOption(
        ce::hardware_sensors::policy::kCpuMaxCoreClockMetric).empty());
    EXPECT_NE(implementation.find("STARTF_FORCEOFFFEEDBACK"), std::string::npos);
    EXPECT_NE(service.find("OpenProcess(SYNCHRONIZE, FALSE, controllerPid)"), std::string::npos);
    EXPECT_NE(service.find("WaitForMultipleObjects"), std::string::npos);
}

TEST(HardwareSensorBridgeTest, RuntimeAndSetupAgreeOnTheFourInstalledFiles) {
    const std::string implementation = ReadProjectFile("captureengine/sensors/sensor_plugin.cpp");
    const std::string setup = ReadProjectFile("plugins/LibreHardwareMonitor/README.txt");
    const std::string fetch = ReadProjectFile("tools/build/build_lhm_plugin.py");
    ASSERT_FALSE(implementation.empty());
    ASSERT_FALSE(setup.empty());
    ASSERT_FALSE(fetch.empty());
    // The runtime's presence check, the acquisition allowlist and the setup
    // notes must name exactly the same closure.
    for (const char* filename : {
             "LibreHardwareMonitorLib.dll",
             "System.Memory.dll",
             "System.Numerics.Vectors.dll",
             "System.Runtime.CompilerServices.Unsafe.dll",
         }) {
        SCOPED_TRACE(filename);
        EXPECT_NE(implementation.find(filename), std::string::npos);
        EXPECT_NE(setup.find(filename), std::string::npos);
        EXPECT_NE(fetch.find(filename), std::string::npos);
    }
    // Everything else in the upstream release stays out of the plugin
    // directory, out of the package, and out of the documentation.
    for (const char* filename : {
             "Aga.Controls.dll",
             "BlackSharp.Core.dll",
             "DiskInfoToolkit.dll",
             "HidSharp.dll",
             "RAMSPDToolkit-NDD.dll",
             "System.Buffers.dll",
         }) {
        SCOPED_TRACE(filename);
        EXPECT_EQ(implementation.find(filename), std::string::npos);
        EXPECT_EQ(setup.find(filename), std::string::npos);
        EXPECT_EQ(fetch.find(filename), std::string::npos);
    }
    // The acquisition path must stay pinned and verified.
    EXPECT_NE(fetch.find("LHM_ARCHIVE_SHA256"), std::string::npos);
    EXPECT_NE(fetch.find("pe_has_authenticode_certificate"), std::string::npos);
}

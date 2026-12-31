#include "test_config_shared.h"

#include "runtime/core/service_policy.h"

#include <filesystem>

// The selectors default to auto: the bridge now reports a metric it cannot
// actually read as unavailable rather than as a zero, so an unreadable sensor
// costs nothing but a hidden value. The two extra GPU temperatures are opt-in.
TEST_F(ConfigTest, HardwareSensorsDefaultToAutoAndTheExtraGpuTemperaturesToOff) {
    WriteConfig("[Overlay]\nshow_cpu=true\nshow_gpu=true\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_EQ(config.hardwareSensors.enabled, "auto");
    EXPECT_EQ(config.hardwareSensors.pollIntervalMs, 1000u);
    EXPECT_EQ(config.hardwareSensors.backend, "auto");
    EXPECT_EQ(config.hardwareSensors.cpuTemperature, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuTemperature, "auto");
    EXPECT_EQ(config.hardwareSensors.cpuPackagePower, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuPackagePower, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuFan, "auto");
    EXPECT_EQ(config.hardwareSensors.cpuCoreClock, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuCoreClock, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuMemoryClock, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuVoltage, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuHotspotTemperature, "off");
    EXPECT_EQ(config.hardwareSensors.gpuMemoryTemperature, "off");
}

// [HardwareSensors] backend chooses between the native providers and the LibreHardwareMonitor bridge.
TEST_F(ConfigTest, HardwareSensorsBackendAcceptsAutoNativeAndLhm) {
    for (const auto& [text, expected] : {std::pair<const char*, const char*>{"NATIVE", "native"},
                                         {"lhm", "lhm"},
                                         {"auto", "auto"},
                                         {"bridge", "auto"},
                                         {"", "auto"}}) {
        SCOPED_TRACE(text);
        WriteConfig(std::string("[HardwareSensors]\nbackend=") + text + "\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_EQ(config.hardwareSensors.backend, expected);
    }
}

TEST(HardwareSensorServicePolicyTest, ABackendChangeRestartsTheSensorService) {
    AppConfig previous{};
    AppConfig current{};
    EXPECT_TRUE(ce::engine::HardwareSensorServiceConfigEquals(previous, current));
    current.hardwareSensors.backend = "lhm";
    EXPECT_FALSE(ce::engine::HardwareSensorServiceConfigEquals(previous, current))
        << "a backend change must restart the sensor service, or the old sources stay until the next launch";
}

TEST(HardwareSensorServicePolicyTest, SwitchingAnExtraGpuTemperatureRestartsTheSensorService) {
    for (std::string HardwareSensorsConfig::* selector :
         {&HardwareSensorsConfig::gpuHotspotTemperature, &HardwareSensorsConfig::gpuMemoryTemperature}) {
        AppConfig previous{};
        AppConfig current{};
        current.hardwareSensors.*selector = "auto";
        EXPECT_FALSE(ce::engine::HardwareSensorServiceConfigEquals(previous, current));
    }
}

TEST_F(ConfigTest, HardwareSensorsAcceptModesIntervalsAndExactIdentifiers) {
    WriteConfig(
        "[HardwareSensors]\n"
        "enabled=ON\n"
        "poll_interval_ms=250\n"
        "cpu_temperature=/cpu/0/temperature/3\n"
        "gpu_temperature=off\n"
        "cpu_package_power=/cpu-amd/0/power/0\n"
        "gpu_package_power=auto\n"
        "gpu_fan=/gpu-nvidia/0/fan/0\n"
        "cpu_core_clock=/amdcpu/0/clock/1\n"
        "gpu_core_clock=off\n"
        "gpu_memory_clock=/gpu-nvidia/0/clock/4\n"
        "gpu_voltage=auto\n"
        "gpu_hotspot_temperature=AUTO\n"
        "gpu_memory_temperature=/gpu-amd/0/temperature/1\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_EQ(config.hardwareSensors.enabled, "on");
    EXPECT_EQ(config.hardwareSensors.pollIntervalMs, 250u);
    EXPECT_EQ(config.hardwareSensors.cpuTemperature, "/cpu/0/temperature/3");
    EXPECT_EQ(config.hardwareSensors.gpuTemperature, "off");
    EXPECT_EQ(config.hardwareSensors.cpuPackagePower, "/cpu-amd/0/power/0");
    EXPECT_EQ(config.hardwareSensors.gpuPackagePower, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuFan, "/gpu-nvidia/0/fan/0");
    EXPECT_EQ(config.hardwareSensors.cpuCoreClock, "/amdcpu/0/clock/1");
    EXPECT_EQ(config.hardwareSensors.gpuCoreClock, "off");
    EXPECT_EQ(config.hardwareSensors.gpuMemoryClock, "/gpu-nvidia/0/clock/4");
    EXPECT_EQ(config.hardwareSensors.gpuVoltage, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuHotspotTemperature, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuMemoryTemperature, "/gpu-amd/0/temperature/1");
}

TEST_F(ConfigTest, ASensorNamesOnlyASourceThatCanReadIt) {
    WriteConfig(
        "[HardwareSensors]\n"
        "cpu_temperature=lhm\n"
        "gpu_temperature=NVML\n"
        "gpu_package_power=nvapi\n"
        "cpu_core_clock=windows\n"
        "gpu_fan=nvml\n"
        "gpu_voltage=windows\n"
        "gpu_hotspot_temperature=nvml\n"
        "gpu_memory_temperature=nvapi\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.hardwareSensors.cpuTemperature, "lhm");
    EXPECT_EQ(config.hardwareSensors.gpuTemperature, "nvml");
    EXPECT_EQ(config.hardwareSensors.gpuPackagePower, "nvapi");
    EXPECT_EQ(config.hardwareSensors.cpuCoreClock, "windows");
    EXPECT_EQ(config.hardwareSensors.gpuMemoryTemperature, "nvapi");
    // NVML has no fan speed and no hotspot, Windows no GPU voltage: the default, like any unknown word.
    EXPECT_EQ(config.hardwareSensors.gpuFan, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuVoltage, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuHotspotTemperature, "off");
}

TEST_F(ConfigTest, HardwareSensorsRejectUnsafeOrOutOfRangeValues) {
    WriteConfig(
        "[HardwareSensors]\n"
        "enabled=maybe\n"
        "poll_interval_ms=249\n"
        "cpu_temperature=/\n"
        "gpu_temperature=/gpu/0/temperature/0;Write-Host\n"
        "cpu_package_power=/cpu/0/power/0 with-space\n"
        "gpu_package_power=/gpu/\xC3\xA4\n"
        "gpu_fan=auto\n"
        "cpu_core_clock=/amdcpu/0/clock/1;rm\n"
        "gpu_voltage=\n"
        "gpu_hotspot_temperature=/gpu/0/temperature/7;rm\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_EQ(config.hardwareSensors.enabled, "auto");
    EXPECT_EQ(config.hardwareSensors.pollIntervalMs, 1000u);
    EXPECT_EQ(config.hardwareSensors.cpuTemperature, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuTemperature, "auto");
    // Each rejected selector falls back to its own default independently.
    EXPECT_EQ(config.hardwareSensors.cpuPackagePower, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuPackagePower, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuFan, "auto");
    EXPECT_EQ(config.hardwareSensors.cpuCoreClock, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuVoltage, "auto");
    EXPECT_EQ(config.hardwareSensors.gpuHotspotTemperature, "off");
}

TEST_F(ConfigTest, DefaultTemplateDocumentsEveryHardwareSensorControl) {
    const std::string configTemplate = ReadTextFile(DefaultTemplatePath());
    ASSERT_FALSE(configTemplate.empty());
    for (const char* text : {
             "[HardwareSensors]",
             "enabled=auto",
             "poll_interval_ms=1000",
             "backend=auto",
             "cpu_temperature=auto",
             "gpu_temperature=auto",
             "cpu_package_power=auto",
             "gpu_package_power=auto",
             "gpu_fan=auto",
             "cpu_core_clock=auto",
             "gpu_core_clock=auto",
             "gpu_memory_clock=auto",
             "gpu_voltage=auto",
             "gpu_hotspot_temperature=off",
             "gpu_memory_temperature=off",
             "dedicated sensor service",
             "administrator",
         }) {
        SCOPED_TRACE(text);
        EXPECT_NE(configTemplate.find(text), std::string::npos);
    }
}

TEST_F(ConfigTest, HardwareSensorChangesRestartTheLongLivedSensorService) {
    const std::string mainInternal =
        ReadTextFile((std::filesystem::current_path() / "runtime" / "core" / "service_policy.h").string());
    const std::string mainEntry =
        ReadTextFile((std::filesystem::current_path() / "runtime" / "core" / "engine_lifecycle.cpp").string());
    ASSERT_FALSE(mainInternal.empty());
    ASSERT_FALSE(mainEntry.empty());
    EXPECT_NE(mainInternal.find("HardwareSensorServiceConfigEquals"), std::string::npos);
    EXPECT_NE(mainEntry.find("ReconfigureServices("), std::string::npos);
    // A selector left out of the comparison would stay latched until the next
    // application launch.
    for (const char* member : {
             "cpuCoreClock",
             "gpuCoreClock",
             "gpuMemoryClock",
             "gpuVoltage",
         }) {
        SCOPED_TRACE(member);
        EXPECT_NE(mainInternal.find(member), std::string::npos);
    }
    EXPECT_NE(mainEntry.find("!HardwareSensorServiceConfigEquals(previous, current)"), std::string::npos);

    const std::string sensorService =
        ReadTextFile((std::filesystem::current_path() / "captureengine" / "sensors" / "sensor_service.cpp").string());
    ASSERT_FALSE(sensorService.empty());
    EXPECT_NE(sensorService.find("hardwareSensorPluginActive && effectiveHardwareSensors.pollIntervalMs < 500"),
              std::string::npos);
    EXPECT_NE(sensorService.find("sensorLifecycle.WaitMs("), std::string::npos);
}

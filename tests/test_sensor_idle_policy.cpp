// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "captureengine/sensors/sensor_idle_policy.h"
#include "tests/source_fragment_reader.h"

using ce::hardware_sensors::idle_policy::IdleLifecycle;
using ce::hardware_sensors::idle_policy::kIdleRetentionMs;
using ce::hardware_sensors::idle_policy::kIdleServiceWaitMs;
using ce::hardware_sensors::idle_policy::LifecycleAction;

// Regression: starting the hardware sensor bridge and polling NVML/PDH/LHM before any game connects
// left a 68 MB CLR child polling at ~2.8% of a CPU core on an idle desktop and discarding every sample.
TEST(SensorIdlePolicyTest, IdleStartupNeverStartsOrSamplesHardwareSensors) {
    IdleLifecycle lifecycle;
    EXPECT_FALSE(lifecycle.Active());
    EXPECT_EQ(lifecycle.Step(false, 1000), LifecycleAction::None);
    EXPECT_EQ(lifecycle.Step(false, 60000), LifecycleAction::None);
    EXPECT_FALSE(lifecycle.Active());
    EXPECT_FALSE(lifecycle.ShouldSample(false));
    EXPECT_EQ(lifecycle.WaitMs(false, 60000, 250), kIdleServiceWaitMs);
}

TEST(SensorIdlePolicyTest, TargetArrivalStartsImmediatelyAndIdleRetentionStopsCleanly) {
    IdleLifecycle lifecycle(15'000);
    EXPECT_EQ(lifecycle.Step(true, 10'000), LifecycleAction::Start);
    EXPECT_TRUE(lifecycle.Active());
    EXPECT_TRUE(lifecycle.ShouldSample(true));
    EXPECT_EQ(lifecycle.WaitMs(true, 10'000, 250), 250u);

    // Continued target activity never restarts.
    EXPECT_EQ(lifecycle.Step(true, 11'000), LifecycleAction::None);
    EXPECT_TRUE(lifecycle.ShouldSample(true));

    // Target exit stops sampling immediately while retaining the warm bridge across the grace window.
    EXPECT_EQ(lifecycle.Step(false, 20'000), LifecycleAction::None);
    EXPECT_TRUE(lifecycle.Active());
    EXPECT_FALSE(lifecycle.ShouldSample(false));
    EXPECT_EQ(lifecycle.WaitMs(false, 20'000, 250), kIdleServiceWaitMs);

    // Near the end of the retention window, the wait clamps to the remaining time.
    EXPECT_EQ(lifecycle.Step(false, 34'600), LifecycleAction::None);
    EXPECT_EQ(lifecycle.WaitMs(false, 34'600, 250), 400u);

    // Once retention expires, sources tear down and idle returns to the steady 1 s cadence.
    EXPECT_EQ(lifecycle.Step(false, 35'000), LifecycleAction::Stop);
    EXPECT_FALSE(lifecycle.Active());
    EXPECT_FALSE(lifecycle.ShouldSample(false));
    EXPECT_EQ(lifecycle.WaitMs(false, 35'000, 250), kIdleServiceWaitMs);

    // Subsequent idle ticks remain quiet.
    EXPECT_EQ(lifecycle.Step(false, 50'000), LifecycleAction::None);
}

TEST(SensorIdlePolicyTest, ReturningTargetWithinRetentionCancelsPendingStop) {
    IdleLifecycle lifecycle(15'000);
    EXPECT_EQ(lifecycle.Step(true, 1'000), LifecycleAction::Start);
    EXPECT_EQ(lifecycle.Step(false, 5'000), LifecycleAction::None);
    EXPECT_EQ(lifecycle.Step(false, 19'000), LifecycleAction::None);

    // A quick game restart or launcher handoff keeps the warm sensor bridge without restarting it.
    EXPECT_EQ(lifecycle.Step(true, 19'500), LifecycleAction::None);
    EXPECT_TRUE(lifecycle.Active());
    EXPECT_TRUE(lifecycle.ShouldSample(true));

    // Leaving idle again starts a fresh retention window from the new exit time.
    EXPECT_EQ(lifecycle.Step(false, 25'000), LifecycleAction::None);
    EXPECT_EQ(lifecycle.Step(false, 39'999), LifecycleAction::None);
    EXPECT_TRUE(lifecycle.Active());
    EXPECT_EQ(lifecycle.Step(false, 40'000), LifecycleAction::Stop);
    EXPECT_FALSE(lifecycle.Active());
}

TEST(SensorIdlePolicyTest, ZeroRetentionStopsOnTheFirstIdleTick) {
    IdleLifecycle lifecycle(0);
    EXPECT_EQ(lifecycle.Step(true, 100), LifecycleAction::Start);
    EXPECT_EQ(lifecycle.Step(false, 100), LifecycleAction::Stop);
    EXPECT_FALSE(lifecycle.Active());
}

TEST(SensorIdlePolicyTest, SensorServicePollsHardwareSensorsOnlyAfterConfirmingActiveTarget) {
    const std::string source =
        ce::test_source::ReadFile(std::filesystem::current_path() / "captureengine" / "sensors" / "sensor_service.cpp");
    ASSERT_FALSE(source.empty());
    const size_t activeCheck = source.find("const bool anyTargetActive =");
    const size_t pollCall = source.find("hardwareSensorPlugin->Poll();");
    ASSERT_NE(activeCheck, std::string::npos);
    ASSERT_NE(pollCall, std::string::npos);
    EXPECT_LT(activeCheck, pollCall) << "hardware sensor polling must not run before active-target discovery";
    EXPECT_NE(source.find("sensorLifecycle.Step(anyHardwareSensorTargetActive"), std::string::npos);
    EXPECT_NE(source.find("sensorLifecycle.ShouldSample(anyHardwareSensorTargetActive)"), std::string::npos);
    EXPECT_NE(source.find("TargetNeedsHardwareSensors("), std::string::npos);
}

TEST(SensorIdlePolicyTest, ScreenGrabTargetsDoNotActivateHardwareSensors) {
    using ce::hardware_sensors::idle_policy::TargetNeedsHardwareSensors;
    EXPECT_FALSE(TargetNeedsHardwareSensors(false, false));
    EXPECT_FALSE(TargetNeedsHardwareSensors(false, true));
    EXPECT_FALSE(TargetNeedsHardwareSensors(true, true));
    EXPECT_TRUE(TargetNeedsHardwareSensors(true, false));
}

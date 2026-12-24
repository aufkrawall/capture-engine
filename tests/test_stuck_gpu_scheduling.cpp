// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>
#include <windows.h>

#include <string>

#include "runtime/core/stuck_gpu_scheduling.h"

namespace {

using ce::engine::StuckGpuScheduling;
using ce::engine::VolatileRegistryMemory;

// What Windows keeps until the restart; it outlives the objects that use it, as it outlives CaptureEngine.
struct FakePc {
    bool kept = false;
    int recalls = 0;
    int keeps = 0;
    StuckGpuScheduling::UntilRestart Memory() {
        return {[this] {
                    ++recalls;
                    return kept;
                },
                [this] {
                    ++keeps;
                    kept = true;
                    return true;
                }};
    }
};

}  // namespace

TEST(StuckGpuSchedulingTest, AFindingStaysWhateverLaterRecordingsSay) {
    FakePc pc;
    StuckGpuScheduling scheduling(pc.Memory());
    EXPECT_FALSE(scheduling.Since(false));
    EXPECT_TRUE(scheduling.Since(true));
    EXPECT_TRUE(scheduling.Since(false)) << "a light scene looks healthy in the stuck state too";
    EXPECT_TRUE(scheduling.Since(true));
    EXPECT_EQ(pc.recalls, 1) << "asked per sample it would cost a registry access each time";
    EXPECT_EQ(pc.keeps, 1);
}

TEST(StuckGpuSchedulingTest, AnotherStartOfCaptureEngineStillKnowsItAndARestartedPcDoesNot) {
    FakePc pc;
    StuckGpuScheduling(pc.Memory()).Since(true);
    EXPECT_TRUE(StuckGpuScheduling(pc.Memory()).Since(false));
    FakePc restarted;
    EXPECT_FALSE(StuckGpuScheduling(restarted.Memory()).Since(false));
}

TEST(StuckGpuSchedulingTest, WhatCannotBeKeptIsStillKnownWhileCaptureEngineRuns) {
    StuckGpuScheduling scheduling({[] { return false; }, [] { return false; }});
    EXPECT_TRUE(scheduling.Since(true));
    EXPECT_TRUE(scheduling.Since(false));
}

// The real registry, under a key of the test's own. That Windows drops the entry at the restart is what "volatile" means;
// the test sees it in that nothing lasting can be created below it, and that the application's own key stays an ordinary one.
TEST(StuckGpuSchedulingTest, TheRegistryKeepsItInAKeyThatDoesNotSurviveARestart) {
    const std::wstring application = L"CaptureEngineTest" + std::to_wstring(GetCurrentProcessId());
    const std::wstring path = L"Software\\" + application;
    const auto memory = VolatileRegistryMemory(application.c_str());
    EXPECT_FALSE(memory.recall());
    ASSERT_TRUE(memory.keep());
    EXPECT_TRUE(memory.recall());
    EXPECT_TRUE(VolatileRegistryMemory(application.c_str()).recall());

    HKEY child = nullptr;
    EXPECT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, (path + L"\\UntilRestart\\Lasting").c_str(), 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &child, nullptr),
              ERROR_CHILD_MUST_BE_VOLATILE);
    EXPECT_EQ(RegCreateKeyExW(HKEY_CURRENT_USER, (path + L"\\Lasting").c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                              KEY_WRITE, nullptr, &child, nullptr),
              ERROR_SUCCESS);
    if (child)
        RegCloseKey(child);
    EXPECT_EQ(RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str()), ERROR_SUCCESS);
}

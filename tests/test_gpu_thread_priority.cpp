#include <gtest/gtest.h>

#include <vector>

#include "common/platform/gpu_thread_priority.h"

namespace {

using ce::platform::GpuThreadPriorityResult;
using ce::platform::kTopGpuThreadPriority;
using ce::platform::SetGpuThreadPriority;

struct FakeDevice {
    bool refusesAbsolute = false;
    INT readsBack = 0;
    std::vector<INT> calls;

    HRESULT SetGPUThreadPriority(INT priority) {
        calls.push_back(priority);
        if (priority > 7 || priority < -7)
            return refusesAbsolute ? DXGI_ERROR_INVALID_CALL : S_OK;
        readsBack = priority;
        return S_OK;
    }
    HRESULT GetGPUThreadPriority(INT* priority) {
        *priority = readsBack;
        return S_OK;
    }
};

TEST(GpuThreadPriorityTest, TheHighestLevelIsAnAbsolutePriority) {
    FakeDevice device;
    const GpuThreadPriorityResult top = SetGpuThreadPriority(device, 7);
    EXPECT_TRUE(top.absolute);
    EXPECT_TRUE(top.Applied(7)) << "it reads back as 0";
    EXPECT_EQ(device.calls, (std::vector<INT>{kTopGpuThreadPriority}));
    // Below the real-time range, which Windows refuses without administrator rights.
    EXPECT_EQ(kTopGpuThreadPriority & 0xFF, 15);
}

TEST(GpuThreadPriorityTest, EveryOtherLevelStaysRelative) {
    FakeDevice device;
    for (const int priority : {-7, 0, 1, 6}) {
        const GpuThreadPriorityResult result = SetGpuThreadPriority(device, priority);
        EXPECT_FALSE(result.absolute);
        EXPECT_TRUE(result.Applied(priority));
        EXPECT_EQ(result.actual, priority);
    }
    EXPECT_EQ(device.calls, (std::vector<INT>{-7, 0, 1, 6}));
    EXPECT_EQ(SetGpuThreadPriority(device, -100).actual, -7);
}

TEST(GpuThreadPriorityTest, ARefusedAbsolutePriorityFallsBackToTheRelativeOne) {
    FakeDevice device;
    device.refusesAbsolute = true;
    const GpuThreadPriorityResult result = SetGpuThreadPriority(device, 7);
    EXPECT_FALSE(result.absolute);
    EXPECT_TRUE(result.Applied(7));
    EXPECT_EQ(device.calls, (std::vector<INT>{kTopGpuThreadPriority, 7}));
}

}  // namespace

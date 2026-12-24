#include <gtest/gtest.h>

#include "common/capture/gpu_scheduling_policy.h"

using namespace ce::gpu_scheduling;

TEST(GpuSchedulingPolicyTest, AutomaticPriorityUsesHighOnlyForConfirmedHags) {
    HagsStatus status;
    status.querySucceeded = true;
    status.enabled = true;
    EXPECT_EQ(ResolveAutomaticProcessSchedulingPriority(status), kSchedulingPriorityHigh);

    status.enabled = false;
    EXPECT_EQ(ResolveAutomaticProcessSchedulingPriority(status), kSchedulingPriorityAboveNormal);
}

TEST(GpuSchedulingPolicyTest, AutomaticPriorityFallsBackWhenQueryIsUnavailable) {
    HagsStatus status;
    status.querySucceeded = false;
    status.enabled = true;
    EXPECT_EQ(ResolveAutomaticProcessSchedulingPriority(status), kSchedulingPriorityAboveNormal);

    status.querySucceeded = true;
    status.supportState = HagsSupportState::kUnsupported;
    EXPECT_STREQ(HagsSupportStateName(status.supportState), "unsupported");
    status.supportState = HagsSupportState::kStable;
    EXPECT_STREQ(HagsSupportStateName(status.supportState), "stable");
}

// A restart is only advised where the state it ends is known to exist.
TEST(GpuSchedulingPolicyTest, ARestartIsOnlyAdvisedWithHardwareSchedulingOnAnNvidiaCard) {
    HagsStatus status;
    status.querySucceeded = true;
    status.enabled = true;
    EXPECT_TRUE(RestartRestoresGpuTurns(status, 0x10DE));
    EXPECT_FALSE(RestartRestoresGpuTurns(status, 0x1002));
    status.enabled = false;
    EXPECT_FALSE(RestartRestoresGpuTurns(status, 0x10DE));
    status.enabled = true;
    status.querySucceeded = false;
    EXPECT_FALSE(RestartRestoresGpuTurns(status, 0x10DE));
}

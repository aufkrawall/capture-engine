#include <gtest/gtest.h>

#include "hook/d3d12/dx12_overlay_policy.h"

namespace {

using ce::fg_runtime::RuntimeMode;

// The final-output renderer's state is keyed by the presented FFX swapchain, so an explicit Streamline enable
// while the live FSR runtime owns that swapchain must retire all suspend-overlay states before the FFX
// teardown begins. Any other runtime/ownership combination is ordinary steady state and must stay untouched.
TEST(FSRFinalOutputRendererPolicyTest, RetiresSuspendOverlayStatesOnlyForLiveFSROwnedStreamlineEnable) {
    EXPECT_TRUE(ce::dx12_overlay_policy::ShouldRetireNativeFSRSuspendOverlayStatesBeforeStreamlineEnable(
        RuntimeMode::kFSRFG, true));
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldRetireNativeFSRSuspendOverlayStatesBeforeStreamlineEnable(
        RuntimeMode::kFSRFG, false));
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldRetireNativeFSRSuspendOverlayStatesBeforeStreamlineEnable(
        RuntimeMode::kDLSSFG, true));
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldRetireNativeFSRSuspendOverlayStatesBeforeStreamlineEnable(
        RuntimeMode::kStreamlineNoFG, true));
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldRetireNativeFSRSuspendOverlayStatesBeforeStreamlineEnable(
        RuntimeMode::kOff, true));
}

}  // namespace

#include <gtest/gtest.h>

#include <cstdint>

#include "common/overlay/custom_overlay.h"

// RendererBackend::SetMirrorRenderTargets names a held clean copy in each API's own handle type. A Vulkan
// non-dispatchable handle is 64 bits wide in a 32-bit process too, so the set must carry 64 bits on every
// architecture; a uintptr_t store truncated it in the x86 layer.
namespace {

using CustomOverlay::MirrorTargets;

static_assert(sizeof(MirrorTargets{}.targets[0]) == sizeof(uint64_t),
              "mirror targets must hold a 64-bit Vulkan handle in a 32-bit process");

TEST(OverlayMirrorTargets, ASixtyFourBitHandleSurvivesTheRoundTrip) {
    MirrorTargets targets;
    const uint64_t vulkanFramebuffer = 0xFEDCBA9876543210ull;
    EXPECT_TRUE(targets.AddHandle(vulkanFramebuffer));
    EXPECT_EQ(targets.HandleAt<uint64_t>(0), vulkanFramebuffer);
}

TEST(OverlayMirrorTargets, PointerAndNameHandlesRoundTrip) {
    MirrorTargets targets;
    int surface = 0;
    const uint32_t framebufferName = 7;
    EXPECT_TRUE(targets.AddHandle(&surface));
    EXPECT_TRUE(targets.AddHandle(framebufferName));
    EXPECT_EQ(targets.HandleAt<int*>(0), &surface);
    EXPECT_EQ(targets.HandleAt<uint32_t>(1), framebufferName);
    // Two held copies at most: the recording's and a screenshot's.
    EXPECT_FALSE(targets.AddHandle(uint32_t{9}));
    EXPECT_EQ(targets.count, 2u);
}

TEST(OverlayMirrorTargets, ANullHandleIsNoTarget) {
    MirrorTargets targets;
    EXPECT_FALSE(targets.AddHandle(static_cast<int*>(nullptr)));
    EXPECT_FALSE(targets.AddHandle(uint64_t{0}));
    EXPECT_TRUE(targets.Empty());
}

}  // namespace

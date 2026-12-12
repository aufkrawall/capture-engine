#include <gtest/gtest.h>

#include <windows.h>

#include <filesystem>
#include <string>

#include "hook/d3d12/dx12_overlay_policy.h"
#include "hook/present/dxgi_shared.h"
#include "hook/present/present_pacing_policy.h"
#include "source_fragment_reader.h"

// Regression coverage for the DOOM Eternal (Vulkan) startup deadlock,
// session installed/captureengine/logs/20260819_020933.
//
// NVIDIA's Vulkan ICD backs VkSwapchainKHR with a DXGI flip swapchain that it
// creates from the game's window thread and presents from a driver-owned
// thread. CE saw that DXGI create, added the frame-latency waitable flag, called
// SetMaximumFrameLatency(1) on it, and then blocked the driver's presenter
// thread in WaitForSingleObject(..., INFINITE) inside Present1. The game
// destroyed the Vulkan swapchain from its window thread, where the ICD joins
// that presenter thread, so the join could never complete; the render thread was
// already blocked in SendMessage to the window thread, and the whole process
// wedged after exactly one presented frame.
//
// CE had already decided the right thing 11 s earlier ("Vulkan layer ownership
// established, skipping D3D/DXGI hooks"). The pacing paths just did not honour
// that decision.

namespace {

using ce::present_pacing_policy::kFlipQueuePacingWaitCeilingMs;
using ce::present_pacing_policy::ShouldApplyCePresentationPolicy;
using ce::present_pacing_policy::ShouldDisablePacingAfterWait;
using ce::present_pacing_policy::ShouldWaitForFlipQueueRoom;
using ce::present_pacing_policy::SlowestHealthyPacingWaitMs;

// RAII restore for the process-global present-path flag.
class ScopedVulkanPresentFlag {
public:
    ScopedVulkanPresentFlag() : previous_(DXGIShared::IsVulkanActive()) {}
    ~ScopedVulkanPresentFlag() { DXGIShared::SetVulkanActiveForDXGIPresentPath(previous_); }

private:
    bool previous_;
};

std::string ReadProjectSource(const char* relativePath) {
    namespace fs = std::filesystem;
    const fs::path source = fs::current_path() / relativePath;
    if (!fs::exists(source))
        return {};
    return ce::test_source::ReadFile(source);
}

}  // namespace

TEST(PresentPacingPolicyTest, VulkanLayerOwnedPresentationSuppressesFlipQueuePacing) {
    // The exact DOOM Eternal configuration: backbuffer_count=2 is active and the
    // CE Vulkan layer owns presentation. Waiting here blocks the ICD's presenter
    // thread, which vkDestroySwapchainKHR joins.
    EXPECT_FALSE(ShouldWaitForFlipQueueRoom(/*backbufferCountOverrideActive=*/true,
                                            /*graphicsRuntimeOwnsPresentation=*/true,
                                            /*pacingLatchedOff=*/false, /*ceAddedWaitableObject=*/true));
    EXPECT_FALSE(ShouldApplyCePresentationPolicy(/*graphicsRuntimeOwnsPresentation=*/true));
}

TEST(PresentPacingPolicyTest, D3DPresentationStillPaced) {
    // The override must keep working for the games it was written for; the fix
    // may not turn backbuffer_count into a no-op.
    EXPECT_TRUE(ShouldWaitForFlipQueueRoom(/*backbufferCountOverrideActive=*/true,
                                           /*graphicsRuntimeOwnsPresentation=*/false,
                                           /*pacingLatchedOff=*/false, /*ceAddedWaitableObject=*/true));
    EXPECT_TRUE(ShouldApplyCePresentationPolicy(/*graphicsRuntimeOwnsPresentation=*/false));
}

TEST(PresentPacingPolicyTest, NoPacingWithoutTheOverride) {
    EXPECT_FALSE(ShouldWaitForFlipQueueRoom(/*backbufferCountOverrideActive=*/false,
                                            /*graphicsRuntimeOwnsPresentation=*/false,
                                            /*pacingLatchedOff=*/false, /*ceAddedWaitableObject=*/true));
}

TEST(PresentPacingPolicyTest, LatchedOffPacingStaysOff) {
    EXPECT_FALSE(ShouldWaitForFlipQueueRoom(/*backbufferCountOverrideActive=*/true,
                                            /*graphicsRuntimeOwnsPresentation=*/false,
                                            /*pacingLatchedOff=*/true, /*ceAddedWaitableObject=*/true));
}

TEST(PresentPacingPolicyTest, WaitCeilingIsFiniteAndAboveEveryHealthyWait) {
    EXPECT_NE(kFlipQueuePacingWaitCeilingMs, INFINITE)
        << "an unbounded pacing wait can hold a present thread the graphics runtime joins";

    // The slowest presentation Windows drives is a 24 Hz mode (~42 ms per
    // frame); backbuffer_count accepts at most 6 queued frames.
    const DWORD slowestHealthyWaitMs = SlowestHealthyPacingWaitMs(/*presentationIntervalMs=*/42,
                                                                 /*configuredQueueDepth=*/6);
    EXPECT_TRUE(ce::present_pacing_policy::IsPacingCeilingAboveHealthyWait(kFlipQueuePacingWaitCeilingMs,
                                                                          slowestHealthyWaitMs))
        << "commit ccbdeac5's 16 ms ceiling sat below a healthy wait, so the pacing silently "
           "escaped whenever the game was GPU- or vblank-bound";
    EXPECT_FALSE(ce::present_pacing_policy::IsPacingCeilingAboveHealthyWait(16, slowestHealthyWaitMs));
}

TEST(PresentPacingPolicyTest, MissedCeilingRetiresThePacingSource) {
    EXPECT_TRUE(ShouldDisablePacingAfterWait(WAIT_TIMEOUT));
    EXPECT_TRUE(ShouldDisablePacingAfterWait(WAIT_FAILED));
    EXPECT_TRUE(ShouldDisablePacingAfterWait(WAIT_ABANDONED));
    EXPECT_FALSE(ShouldDisablePacingAfterWait(WAIT_OBJECT_0))
        << "a satisfied wait is the normal case and must keep pacing enabled";
}

TEST(PresentPacingPolicyTest, SharedWaitAcceptsSignalledObjectAndRejectsMissingOne) {
    EXPECT_FALSE(DXGIShared::WaitFlipQueuePacingObject(nullptr, "unit-test"));
    EXPECT_FALSE(DXGIShared::WaitFlipQueuePacingObject(INVALID_HANDLE_VALUE, "unit-test"));

    // A semaphore that already has room behaves exactly like a healthy DXGI
    // frame-latency object: the wait is satisfied without blocking.
    HANDLE room = CreateSemaphoreW(nullptr, 1, 1, nullptr);
    ASSERT_NE(room, nullptr);
    EXPECT_TRUE(DXGIShared::WaitFlipQueuePacingObject(room, "unit-test"));
    CloseHandle(room);
}

TEST(PresentPacingPolicyTest, VulkanWsiCreateKeepsTheRuntimeDescriptor) {
    // Adding the waitable flag behind a graphics runtime's back is the same
    // class of mistake for a Vulkan ICD as it is for an FG runtime.
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldApplySwapchainDescriptorOverridesForCreate(
        /*callerFromThirdPartyOverlay=*/false, /*authoritativeFrameGenerationRuntimeCreator=*/false,
        /*vulkanLayerOwnsPresentation=*/true));
    EXPECT_TRUE(ce::dx12_overlay_policy::ShouldApplySwapchainDescriptorOverridesForCreate(
        /*callerFromThirdPartyOverlay=*/false, /*authoritativeFrameGenerationRuntimeCreator=*/false,
        /*vulkanLayerOwnsPresentation=*/false));
}

TEST(PresentPacingPolicySourceTest, NoUnboundedFlipQueuePacingWaitRemains) {
    // Commit ccbdeac5 fixed this freeze once; commit dd30a5b6 reverted the
    // ceiling to INFINITE and it came back in DOOM Eternal. Assert the shape so
    // a third round cannot land silently.
    const std::string pacing = ReadProjectSource("hook/present/dxgi_shared_present_pacing.cpp");
    ASSERT_FALSE(pacing.empty());
    const size_t wait = pacing.find("WaitForSingleObject(");
    ASSERT_NE(wait, std::string::npos);
    EXPECT_EQ(wait, pacing.rfind("WaitForSingleObject("))
        << "the pacing wait must exist exactly once, in WaitFlipQueuePacingObject";
    EXPECT_NE(pacing.find("kFlipQueuePacingWaitCeilingMs", wait), std::string::npos)
        << "the one pacing wait must carry the shared ceiling";
    EXPECT_EQ(pacing.find(", INFINITE)"), std::string::npos);

    // The two transports that used to carry their own copy must delegate now:
    // one kept an INFINITE wait, the other a 16 ms ceiling that sat below a
    // healthy wait and silently escaped the pacing.
    const std::string original = ReadProjectSource("hook/present/dxgi_shared_original.cpp");
    ASSERT_FALSE(original.empty());
    EXPECT_EQ(original.find("GetFrameLatencyWaitableObject"), std::string::npos)
        << "CallOriginalPresent must pace through WaitBackbufferFrameLatency";
    EXPECT_NE(original.find("WaitBackbufferFrameLatency(pSwapChain)"), std::string::npos);

    const std::string wrapper = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_frame_latency.cpp");
    ASSERT_FALSE(wrapper.empty());
    EXPECT_EQ(wrapper.find(", INFINITE)"), std::string::npos);
    const size_t waitFrameLatency = wrapper.find("void CWrapDXGISwapChain::WaitFrameLatency()");
    ASSERT_NE(waitFrameLatency, std::string::npos);
    const size_t waitFrameLatencyEnd = wrapper.find("HANDLE CWrapDXGISwapChain::EnsureFrameLatencyWaitable",
                                                    waitFrameLatency);
    ASSERT_NE(waitFrameLatencyEnd, std::string::npos);
    const std::string waitFrameLatencyBody =
        wrapper.substr(waitFrameLatency, waitFrameLatencyEnd - waitFrameLatency);
    EXPECT_NE(waitFrameLatencyBody.find("DXGIShared::WaitFlipQueuePacingObject"), std::string::npos);
    EXPECT_EQ(waitFrameLatencyBody.find("WaitForSingleObject("), std::string::npos);
}

TEST(PresentPacingPolicySourceTest, PacingHonoursThePublishedVulkanDecision) {
    const std::string pacing = ReadProjectSource("hook/present/dxgi_shared_present_pacing.cpp");
    ASSERT_FALSE(pacing.empty());
    EXPECT_NE(pacing.find("ShouldWaitForFlipQueueRoom"), std::string::npos);
    EXPECT_NE(pacing.find("ShouldApplyCePresentationPolicy"), std::string::npos)
        << "SetMaximumFrameLatency on the Vulkan runtime's transport swapchain is what shrank its "
           "flip queue to a depth the pacing wait could block on";

    const std::string resize = ReadProjectSource("hook/present/dxgi_shared_resize.cpp");
    ASSERT_FALSE(resize.empty());
    EXPECT_NE(resize.find("ShouldApplyCePresentationPolicy"), std::string::npos);
}

TEST(PresentPacingPolicySourceTest, SwapchainCreateFeedsTheVulkanDecisionIntoTheDescriptorRule) {
    const std::string ffxStartup = ReadProjectSource("hook/d3d12/dx12_hook_ffx_startup.cpp");
    ASSERT_FALSE(ffxStartup.empty());
    const size_t rule = ffxStartup.find("ShouldApplySwapchainDescriptorOverridesForCreate(\n");
    ASSERT_NE(rule, std::string::npos);
    EXPECT_NE(ffxStartup.find("DXGIShared::IsVulkanActive()", rule), std::string::npos)
        << "the create-time descriptor rule must know when the CE Vulkan layer owns presentation";
}

TEST(PresentPacingPolicyTest, PublishedVulkanDecisionDrivesTheRuntimePredicate) {
    ScopedVulkanPresentFlag restore;
    DXGIShared::SetVulkanActiveForDXGIPresentPath(false);
    EXPECT_TRUE(ShouldApplyCePresentationPolicy(DXGIShared::IsVulkanActive()));
    DXGIShared::SetVulkanActiveForDXGIPresentPath(true);
    EXPECT_FALSE(ShouldApplyCePresentationPolicy(DXGIShared::IsVulkanActive()));
}

TEST(PresentPacingPolicyTest, NativeFGOutputVSyncRequiresBothOwnershipAndTheSourceHook) {
    using ce::present_pacing_policy::ShouldPreserveNativeFGOutputVSync;
    for (const bool owns : {false, true}) {
        for (const bool hooked : {false, true}) {
            for (const bool dlss : {false, true}) {
                EXPECT_EQ(ShouldPreserveNativeFGOutputVSync(owns, hooked, dlss),
                          owns && hooked && !dlss);
            }
        }
    }
    // Suspended FG still owns outstanding/passthrough output. Native recovery does not.
    EXPECT_TRUE(ShouldPreserveNativeFGOutputVSync(true, true, false));
    EXPECT_FALSE(ShouldPreserveNativeFGOutputVSync(false, true, false));
}

TEST(PresentPacingPolicySourceTest, NativeFGReceivesVSyncBeforeEitherProxyPresentForward) {
    const std::string proxy = ReadProjectSource("hook/d3d12/dx12_hook_ffx_proxy_present.cpp");
    for (const char* method : {"DX12_FFXProxyDetourPresent(", "DX12_FFXProxyDetourPresent1("}) {
        const size_t start = proxy.find(method);
        ASSERT_NE(start, std::string::npos);
        const size_t policy = proxy.find("DX12_ApplyFFXProxyVSyncOverride(SyncInterval, Flags);", start);
        const size_t forward = proxy.find("const HRESULT hr = original(self, SyncInterval, Flags", start);
        ASSERT_NE(policy, std::string::npos);
        ASSERT_NE(forward, std::string::npos);
        EXPECT_LT(policy, forward);
        EXPECT_NE(proxy.substr(start, policy - start).find("outermost && !HookIsShuttingDown()"), std::string::npos);
    }
    EXPECT_NE(proxy.find("(flags & DXGI_PRESENT_TEST) != 0"), std::string::npos);
}

TEST(PresentPacingPolicySourceTest, AllInnerDXGIVSyncPathsRespectNativeFGOutputOwnership) {
    for (const char* file : {"hook/present/dxgi_shared_present_core.cpp",
                             "hook/present/dxgi_shared_present_routing.cpp",
                             "hook/present/dxgi_shared_present1.cpp",
                             "hook/wrappers/dxgi_swapchain_wrap_present.cpp"}) {
        const std::string source = ReadProjectSource(file);
        ASSERT_FALSE(source.empty());
        EXPECT_EQ(source.find("ProcessVSyncOverride("), std::string::npos) << file;
        EXPECT_NE(source.find("ProcessPresentVSyncOverride("), std::string::npos) << file;
    }
    const std::string pacing = ReadProjectSource("hook/present/dxgi_shared_present_pacing.cpp");
    const size_t policy = pacing.find("FinalPresentVSyncRoute StateFinalPresentVSync(");
    ASSERT_NE(policy, std::string::npos);
    const size_t preserve = pacing.find("ShouldPreserveNativeFGOutputVSync(", policy);
    const size_t unchanged = pacing.find("return FinalPresentVSyncRoute::kRuntimeOutput;", preserve);
    const size_t apply = pacing.find("ProcessVSyncOverride(syncInterval, flags);", policy);
    ASSERT_NE(preserve, std::string::npos);
    ASSERT_NE(unchanged, std::string::npos);
    ASSERT_NE(apply, std::string::npos);
    EXPECT_LT(unchanged, apply);
}

// Strange Brigade DX12, session installed/captureengine/logs/20260913_122208:
// the game presented ~130 fps against a 90 fps cap with alternating short/long
// frame times while the limiter's own stats read a perfect
// "waited=120 late=0 avgFps=90.0". The game renders a frame in 1-2 ms, so a
// genuine next present kept landing inside the limiter's 2 ms duplicate-present
// window and reached the swapchain completely unpaced (46 escapes/s, exactly
// the 130-90 gap).
//
// The DXGI detours and the swapchain wrapper are mutually exclusive
// (IsInWrapperPresent) and guarded by IsRecursivePresent(), so a second Apply()
// for one presented frame structurally cannot reach them. They must therefore
// declare the unique-application-present contract and let the cadence grid gate
// every entry, instead of letting a wall-clock window decide what a duplicate
// is. The detours choose that contract, or kRuntimeOutputPresent for a Present
// the FG runtime's callback proved to be one output, via ResolveDxgiPresentSite.
TEST(PresentPacingPolicySourceTest, DXGIPresentBoundariesGateEveryApplyOnTheCadenceGrid) {
    struct Boundary {
        const char* path;
        int expectedSites;
    };
    const Boundary boundaries[] = {
        {"hook/present/dxgi_shared_present_core.cpp", 1},
        {"hook/present/dxgi_shared_present1.cpp", 1},
        {"hook/wrappers/dxgi_swapchain_wrap_present.cpp", 2},
    };

    for (const Boundary& boundary : boundaries) {
        const std::string source = ReadProjectSource(boundary.path);
        ASSERT_FALSE(source.empty()) << boundary.path;

        int sites = 0;
        for (const char* site :
             {"PresentSite::kUniqueApplicationPresent", "ResolveDxgiPresentSite(", "ResolveWrapperPresentSite("}) {
            for (size_t pos = source.find(site); pos != std::string::npos; pos = source.find(site, pos + 1)) {
                ++sites;
            }
        }
        EXPECT_EQ(sites, boundary.expectedSites)
            << boundary.path << " must pace its top-level present through the cadence grid";
    }
}

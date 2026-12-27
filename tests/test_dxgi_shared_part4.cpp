#include "test_dxgi_shared_shared.h"

TEST(DXGISharedSourceTest, GetStateFirstPostFSRComebackClearsStaleNativeOwnershipOnExplicitUpgrade) {
    namespace fs = std::filesystem;
    const std::string streamline =
        ce::test_source::ReadLogicalSource(fs::current_path() / "hook" / "streamline" / "streamline_hook.cpp");
    const std::string dx12 =
        ce::test_source::ReadLogicalSource(fs::current_path() / "hook" / "d3d12" / "dx12_hook.cpp");
    ASSERT_FALSE(streamline.empty());
    ASSERT_FALSE(dx12.empty());

    const size_t upgrade = streamline.find(
        "if (!previousExplicitSetOptionsActivation && updatedExplicitSetOptionsActivation && "
        "signalUpdate.effectiveActive");
    const size_t ownershipRefresh =
        streamline.find("DX12_OnStreamlineExplicitSetOptionsActivationConfirmed();", upgrade);
    const size_t ordinaryEdge = streamline.find("if (previousSignalObserved != signalUpdate.effectiveActive)", upgrade);
    ASSERT_NE(upgrade, std::string::npos);
    ASSERT_NE(ownershipRefresh, std::string::npos);
    ASSERT_NE(ordinaryEdge, std::string::npos);
    EXPECT_LT(ownershipRefresh, ordinaryEdge)
        << "an in-place GetState-to-SetOptions provenance upgrade has no second ON edge";

    const size_t staleOwnershipHelper = dx12.find(
        "bool explicitSetOptionsActivation, bool authoritativeStreamlineHandoff, const char* source) {");
    const size_t staleOwnershipPolicy = dx12.find(
        "ShouldClearStaleNativeFGPresentOwnershipOnStreamlineComeback(", staleOwnershipHelper);
    const size_t noCallbackOwnershipProof =
        dx12.find("DX12_IsNativeFSRInternalNoCallbackCompositionActive()", staleOwnershipHelper);
    const size_t clearNoCallback = dx12.find("ForceClearNativeFSRInternalNoCallbackComposition(", staleOwnershipPolicy);
    const size_t implementation =
        dx12.find("void DX12_OnStreamlineExplicitSetOptionsActivationConfirmed() {");
    const size_t helperCall =
        dx12.find("ClearStaleNativeFGPresentOwnershipForStreamlineComebackLocked(", implementation);
    ASSERT_NE(staleOwnershipHelper, std::string::npos);
    ASSERT_NE(staleOwnershipPolicy, std::string::npos);
    ASSERT_NE(noCallbackOwnershipProof, std::string::npos);
    ASSERT_NE(clearNoCallback, std::string::npos);
    EXPECT_LT(noCallbackOwnershipProof, staleOwnershipPolicy);
    ASSERT_NE(implementation, std::string::npos);
    ASSERT_NE(helperCall, std::string::npos);
}

TEST(DXGISharedSourceTest, ExactPostSLOffKeepAliveRunsBeforeEveryTopLevelDX12PresentRoute) {
    namespace fs = std::filesystem;
    const std::string text =
        ce::test_source::ReadLogicalSource(fs::current_path() / "hook" / "present" / "dxgi_shared.cpp");
    ASSERT_FALSE(text.empty());

    const size_t present = text.find(
        "HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags) {");
    const size_t presentScope = text.find("BeginPostSLOffKeepAlivePresentScope();", present);
    const size_t presentKeepAlive = text.find("\"DXGIShared::DetourPresent pre-routing\"", presentScope);
    const size_t presentRouting = text.find("const void* detourCallerAddress", presentScope);
    ASSERT_NE(present, std::string::npos);
    ASSERT_NE(presentScope, std::string::npos);
    ASSERT_NE(presentKeepAlive, std::string::npos);
    ASSERT_NE(presentRouting, std::string::npos);
    EXPECT_LT(presentScope, presentKeepAlive);
    EXPECT_LT(presentKeepAlive, presentRouting);

    const size_t present1 = text.find(
        "HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain* pSwapChain, UINT SyncInterval, UINT Flags,",
        presentRouting);
    const size_t present1Scope = text.find("BeginPostSLOffKeepAlivePresentScope();", present1);
    const size_t present1KeepAlive = text.find("\"DXGIShared::DetourPresent1 pre-routing\"", present1Scope);
    const size_t present1Routing = text.find("const void* detourCallerAddress", present1Scope);
    ASSERT_NE(present1, std::string::npos);
    ASSERT_NE(present1Scope, std::string::npos);
    ASSERT_NE(present1KeepAlive, std::string::npos);
    ASSERT_NE(present1Routing, std::string::npos);
    EXPECT_LT(present1Scope, present1KeepAlive);
    EXPECT_LT(present1KeepAlive, present1Routing);
}

TEST(DXGISharedTest, RealPostSLPresentsUseFinalClockOnlyWhileDlssGenerationRuns) {
    using Route = ce::dx12_overlay_policy::PostSLPresentedCaptureRoute;
    using ce::dx12_overlay_policy::ChoosePostSLPresentedCaptureRoute;

    EXPECT_EQ(ChoosePostSLPresentedCaptureRoute(false, false), Route::kNone);
    EXPECT_EQ(ChoosePostSLPresentedCaptureRoute(false, true), Route::kNone)
        << "retained startup service draws are not output frames";
    EXPECT_EQ(ChoosePostSLPresentedCaptureRoute(true, true), Route::kFinalGeneratedOutput);
    EXPECT_EQ(ChoosePostSLPresentedCaptureRoute(true, false), Route::kSuspendedBaseOutput)
        << "a cutscene suspension must return to the base-present timestamp domain";
}

TEST(DXGISharedTest, SuspendedPostSLScreenshotOwnershipRequiresThisPresentEvidence) {
    using ce::dx12_overlay_policy::ShouldPostSLOwnScreenshotOrdering;

    EXPECT_TRUE(ShouldPostSLOwnScreenshotOrdering(true, true, true, true, false, false));
    EXPECT_TRUE(ShouldPostSLOwnScreenshotOrdering(true, true, true, false, true, false))
        << "the actual suspended-output callback owns its before/after ordering";
    EXPECT_TRUE(ShouldPostSLOwnScreenshotOrdering(true, true, true, false, false, true))
        << "ProcessFrame must yield after a proven pre-routing draw";
    EXPECT_TRUE(ShouldPostSLOwnScreenshotOrdering(true, false, false, false, true, false))
        << "reaching a real callback's submit chunk is stronger than not-yet-published confirmation";
    EXPECT_FALSE(ShouldPostSLOwnScreenshotOrdering(true, true, true, false, false, false))
        << "stale active/confirmed latches must not strand a screenshot after a cooldown miss";
    EXPECT_FALSE(ShouldPostSLOwnScreenshotOrdering(false, true, true, true, true, true));
    EXPECT_FALSE(ShouldPostSLOwnScreenshotOrdering(true, false, true, true, false, true));
    EXPECT_FALSE(ShouldPostSLOwnScreenshotOrdering(true, true, false, true, false, true));
}

TEST(DXGISharedTest, LiveNoCallbackNativeFSRSuspensionToggleSkipsTransitionCooldown) {
    using ce::fg_runtime::RuntimeMode;

    // Suspend and resume edges of a live no-callback native-FSR session flip
    // only the FG flag; the draw cooldown would blank the overlay for ~60
    // frames at every menu-style toggle.
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldStartFrameGenerationTransitionCooldown(
        RuntimeMode::kFSRFG, RuntimeMode::kOff, true, false, false, false, true));
    EXPECT_FALSE(ce::dx12_overlay_policy::ShouldStartFrameGenerationTransitionCooldown(
        RuntimeMode::kOff, RuntimeMode::kFSRFG, false, true, false, false, true));

    // The same transitions without the live no-callback suspension shape keep
    // the protective cooldown.
    EXPECT_TRUE(ce::dx12_overlay_policy::ShouldStartFrameGenerationTransitionCooldown(
        RuntimeMode::kFSRFG, RuntimeMode::kOff, true, false, false, false, false));
    EXPECT_TRUE(ce::dx12_overlay_policy::ShouldStartFrameGenerationTransitionCooldown(
        RuntimeMode::kOff, RuntimeMode::kFSRFG, false, true, false, false, false));
}

TEST(DXGISharedTest, LiveNoCallbackNativeFSRSuspensionToggleRequiresExactShape) {
    using ce::dx12_overlay_policy::IsLiveNoCallbackNativeFSRSuspensionToggle;
    using ce::fg_runtime::RuntimeMode;

    EXPECT_TRUE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, true, true,
                                                          true, true, true));
    EXPECT_TRUE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kOff, RuntimeMode::kFSRFG, false, true, true,
                                                          true, true, true));

    // Streamline running, missing latch, missing ownership, missing queue,
    // uninitialized backend, or a backend on a different queue (early enable
    // edge before the FFX swapchain goes live) must all keep the cooldown.
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, true, true, true,
                                                           true, true, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, false, true,
                                                           true, true, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, true, false,
                                                           true, true, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, true, true,
                                                           false, true, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, true, true,
                                                           true, false, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kOff, false, true, true,
                                                           true, true, false));

    // Only FSR_FG <-> Off toggles qualify; DLSS transitions keep their paths.
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kFSRFG, RuntimeMode::kDLSSFG, false, true, true,
                                                           true, true, true));
    EXPECT_FALSE(IsLiveNoCallbackNativeFSRSuspensionToggle(RuntimeMode::kDLSSFG, RuntimeMode::kOff, false, true, true,
                                                           true, true, true));
}

// ---------------------------------------------------------------------------
// FSR-FG passthrough overlay visibility. Runtime-owned suspension and protected
// disabled startup arming both present the proxy backbuffer without consuming the
// registered UI resource. The proxy-present prework must draw onto that buffer on
// the target-compatible owner queue. Usually that is the exact FFX descriptor
// queue; a proven Streamline wrapper resolves to CE's validated underlying real
// game queue. Queue ordering then provides completion without a foreign queue or
// per-frame CPU wait.
// ---------------------------------------------------------------------------
TEST(DXGISharedSourceTest, ProxyBackbufferOverlayUsesTargetCompatibleOwnerQueueForPassthroughRoutes) {
    namespace fs = std::filesystem;
    const fs::path source = fs::current_path() / "hook" / "d3d12" / "dx12_hook.cpp";
    ASSERT_TRUE(fs::exists(source));
    const std::string text = ce::test_source::ReadLogicalSource(source);
    ASSERT_FALSE(text.empty());

    const size_t prework = text.find("DX12_RunFFXProxyPrePresentWork(");
    ASSERT_NE(prework, std::string::npos);
    const size_t startupGate = text.find("ShouldUseProtectedOfficialFFXStartupProxyBackbufferRoute(", prework);
    const size_t suspensionGate = text.find("DX12_IsNativeFSRFGSuspendedDisablePending()", prework);
    // No registered UI resource: the overlay rides the proxy backbuffer AMD interpolates until the final-batch route
    // is proven (FG flow test FlowFSR; the route choice itself: FFXOutputFramesPolicyTest).
    const size_t noUiResourceGate = text.find("DX12_IsFFXUiResourceCachedForBundle()", prework);
    const size_t routeChoice = text.find("ChooseFFXProxyPreworkRoute(", prework);
    const size_t backbufferCall = text.find("DX12_CompositeOverlayOntoSuspendBackbuffer(", prework);
    ASSERT_NE(startupGate, std::string::npos);
    ASSERT_NE(suspensionGate, std::string::npos);
    ASSERT_NE(noUiResourceGate, std::string::npos);
    ASSERT_NE(routeChoice, std::string::npos);
    ASSERT_NE(backbufferCall, std::string::npos);
    EXPECT_LT(startupGate, backbufferCall);
    EXPECT_LT(suspensionGate, backbufferCall);
    EXPECT_LT(noUiResourceGate, backbufferCall);
    EXPECT_LT(routeChoice, backbufferCall);

    // The backbuffer composite must resolve against the actual target resource and use the selected owner
    // queue. It must not use the foreign dedicated-queue path or wait on the CPU.
    const size_t fn = text.find("bool DX12_CompositeOverlayOntoSuspendBackbuffer(IDXGISwapChain* proxy, "
                                "const char* routeName, bool overlayAtPresent) {");
    ASSERT_NE(fn, std::string::npos);
    size_t fnEnd = text.find("\n}\n", fn);
    if (fnEnd == std::string::npos) {
        // Source checkouts use either LF or CRLF depending on Git's Windows
        // line-ending policy; keep this structural test invariant to both.
        fnEnd = text.find("\n}\r\n", fn);
    }
    ASSERT_NE(fnEnd, std::string::npos);
    const std::string body = text.substr(fn, fnEnd - fn);
    EXPECT_NE(body.find("AcquireNativeFSRSwapchainPresentationQueue(proxy, backBuffer)"), std::string::npos);
    EXPECT_NE(body.find("request.presentationQueue = ownerQueue.queue"), std::string::npos);
    EXPECT_NE(body.find("SubmitNativeFSROwnerQueueOverlayCommandList"), std::string::npos);
    EXPECT_NE(body.find("no target-compatible"), std::string::npos);
    EXPECT_EQ(body.find("g_FFXUiCompositeQueue"), std::string::npos);
    EXPECT_EQ(body.find("WaitForSingleObject"), std::string::npos);
}

TEST(DXGISharedSourceTest, ProtectedFFXStartupNestedPresentNeverSubmitsOnStagedInternalQueue) {
    namespace fs = std::filesystem;
    const fs::path source = fs::current_path() / "hook" / "d3d12" / "dx12_hook.cpp";
    const std::string text = ce::test_source::ReadLogicalSource(source);

    const size_t processFrameQueueRouting = text.find("FSR FG: FSR creates a NEW swapchain");
    ASSERT_NE(processFrameQueueRouting, std::string::npos);
    const size_t normalRoute = text.find("gameQueue = nullptr;", processFrameQueueRouting);
    ASSERT_NE(normalRoute, std::string::npos);
    const size_t protectedBranch = text.find("if (protectedOfficialFFXStartupOverlayOnly) {", normalRoute);
    const size_t protectedReturn = text.find("return ProcessFrameFlow::kReturn;", protectedBranch);
    const size_t normalRouting = text.find("DecideSwapchainOverlayRouting(", protectedBranch);
    ASSERT_NE(protectedBranch, std::string::npos);
    ASSERT_NE(protectedReturn, std::string::npos);
    ASSERT_NE(normalRouting, std::string::npos);
    EXPECT_LT(protectedReturn, normalRouting)
        << "the nested real-swapchain path must return tracking-only before normal overlay queue selection";
    EXPECT_EQ(text.find("gameQueue = protectedOfficialFFXStartupQueueRef"), std::string::npos)
        << "the staged nested DXGI create queue is AMD's internal presenter and is evidence only";
}

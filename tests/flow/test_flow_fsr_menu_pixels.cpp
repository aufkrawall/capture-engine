// Pixel observations through DLSS -> retained FSR proxy transitions, menu suspension,
// callback/direct FSR topologies, panel single-blend alpha, text updates, and graph motion.
#include "tests/flow/flow_panel_pixels.h"
#include "tests/flow/flow_test_support.h"

namespace {
using namespace ce::flow;
using ce::flow::fake::OutputPanelObservation;

TEST(FlowFSRMenuPixels, NestedPresenterKeepsOverlayAndHudAcrossSuspension) {
    SetEnvironmentVariableA("CE_FLOW_FFX_COMPOSE_UI", "1");
    SetEnvironmentVariableA("CE_FLOW_MAGENTA_GRAPH", "1");
    FlowGame game(CurrentTestName());
    GameOptions options;
    UsePixelOracleGeometry(options);
    options.streamline = true;
    options.swapchain = SwapchainKind::kNative;
    options.fsrNestedPresenter = true;
    options.fsrUi = FSRUiResource::kFullSizeWithSuspendedPlaceholder;
    options.fsrUiBuffering = FSRUiBuffering::kSwapchainCopy;
    options.fsrTestHudWindow = true;
    options.frameIntervalSpikePeriod = 70;
    options.frameIntervalSpikeDuration = 3;
    options.frameIntervalSpikeMicroseconds = 22000;
    options.presentChainOverlays = {{OverlayStandIn::kReShade, 0}};
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();

    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kStreamline)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(90)) << game.Error();
    ExpectPublished(game, 1, 2, "DLSS FG on");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.UnloadDLSSG()) << game.Error();
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kFidelityFX)) << game.Error();

    const HMODULE plugin = GetModuleHandleW(L"sl.dlss_g.dll");
    ASSERT_NE(plugin, nullptr);
    const auto lookup = reinterpret_cast<void* (*)(const char*)>(GetProcAddress(plugin, "slGetPluginFunction"));
    ASSERT_NE(lookup, nullptr);
    const auto enable = reinterpret_cast<void (*)(bool)>(lookup("flowSampleNestedOutput"));
    const auto setPoint = reinterpret_cast<void (*)(UINT, UINT)>(lookup("flowSetNestedHistoryPoint"));
    const auto setRegion = reinterpret_cast<void (*)(UINT, UINT, UINT, UINT)>(lookup("flowSetNestedHistoryRegion"));
    const auto readObs = reinterpret_cast<uint64_t (*)(uint64_t, OutputPanelObservation*)>(
        lookup("flowReadNestedObservation"));
    ASSERT_NE(enable, nullptr);
    ASSERT_NE(setPoint, nullptr);
    ASSERT_NE(setRegion, nullptr);
    ASSERT_NE(readObs, nullptr);
    setPoint(kHudPointX, kHudPointY);
    setRegion(kPanelRegion[0], kPanelRegion[1], kPanelRegion[2], kPanelRegion[3]);
    enable(true);

    PixelOracleReader oracle{readObs};
    uint64_t cursor = 0;

    // 1. Initial protected FSR startup (configured disabled).
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    OutputPanelObservation dummy{};
    uint64_t end = readObs(0, &dummy);
    VerifyPhasePixels("fsr-startup-disabled", oracle.Collect(cursor, end), false, false, false);
    cursor = end;

    // 2. Active FSR FG.
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 2, 2, "FSR FG active before menu");
    end = readObs(0, &dummy);
    VerifyPhasePixels("fsr-active-1", oracle.Collect(cursor, end), true, false, true, 12);
    cursor = end;

    // 3. Retained proxy menu suspension (>= 160 frames crosses multiple 500ms text intervals & 3-buffer wraps;
    //    mix Present and Present1).
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(85, FlowGame::PresentMethod::kPresent1)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(80, FlowGame::PresentMethod::kPresent)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 0, 1, "FSR FG suspended in menu");
    end = readObs(0, &dummy);
    VerifyPhasePixels("fsr-menu-suspend-1", oracle.Collect(cursor, end), false, true, true);
    cursor = end;

    // 4. Resume FSR FG on the same proxy.
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(85)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 2, 2, "FSR FG resumed");
    end = readObs(0, &dummy);
    VerifyPhasePixels("fsr-resume-1", oracle.Collect(cursor, end), true, true, true, 12);
    cursor = end;

    // 5. Second suspend -> resume cycle + draining after disable.
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(85, FlowGame::PresentMethod::kPresent1)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    end = readObs(0, &dummy);
    VerifyPhasePixels("fsr-menu-suspend-2", oracle.Collect(cursor, end), false, false, true);
    cursor = end;

    ASSERT_TRUE(game.SetFSRFrameGeneration(true, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(50)) << game.Error();
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    end = readObs(0, &dummy);
    ASSERT_GT(end, cursor);
    VerifyPhasePixels("fsr-drain-off", oracle.Collect(end - 20, end), false, false, false);

    enable(false);
    ASSERT_TRUE(game.LoadDLSSG()) << game.Error();
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kStreamline)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(90)) << game.Error();
    ExpectPublished(game, 1, 2, "DLSS FG resumed");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kNative)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    ExpectPublished(game, 0, 1, "all FG off");
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowFSRMenuPixels, DirectAndCallbackFSRKeepFreshOverlayAcrossSuspension) {
    SetEnvironmentVariableA("CE_FLOW_FFX_COMPOSE_UI", "1");
    SetEnvironmentVariableA("CE_FLOW_MAGENTA_GRAPH", "1");
    FlowGame game(CurrentTestName());
    GameOptions options;
    UsePixelOracleGeometry(options);
    options.swapchain = SwapchainKind::kFidelityFX;
    options.fsrNestedPresenter = false;
    options.probeRuntimeOutput = true;
    options.fsrUi = FSRUiResource::kFullSizeWithSuspendedPlaceholder;
    options.fsrUiBuffering = FSRUiBuffering::kSwapchainCopy;
    options.fsrTestHudWindow = true;
    options.frameIntervalSpikePeriod = 70;
    options.frameIntervalSpikeDuration = 3;
    options.frameIntervalSpikeMicroseconds = 22000;
    options.presentChainOverlays = {{OverlayStandIn::kReShade, 0}};
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();

    auto& probe = RuntimeOutputProbe();
    const auto readObs = [&probe](uint64_t ordinal, OutputPanelObservation* out) {
        return probe.ReadObservation(ordinal, out);
    };
    probe.SetHistoryPoint(kHudPointX, kHudPointY);
    probe.SetHistoryRegion(kPanelRegion[0], kPanelRegion[1], kPanelRegion[2], kPanelRegion[3]);
    probe.Enable(true);

    PixelOracleReader oracle{readObs};
    OutputPanelObservation dummy{};
    uint64_t cursor = 0;

    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    uint64_t end = readObs(0, &dummy);
    VerifyPhasePixels("direct-fsr-startup", oracle.Collect(cursor, end), false, false, false);
    cursor = end;

    ASSERT_TRUE(game.SetFSRFrameGeneration(true, false)) << game.Error();
    // Past the scenario's first frame-time spike (frame 70): a flat graph shows no motion.
    ASSERT_TRUE(game.RenderFrames(100)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 2, 2, "Direct FSR FG active");
    end = readObs(0, &dummy);
    VerifyPhasePixels("direct-fsr-active", oracle.Collect(cursor, end), true, false, true, 12);
    cursor = end;

    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(160, FlowGame::PresentMethod::kPresent1)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 0, 1, "Direct FSR FG suspended");
    end = readObs(0, &dummy);
    VerifyPhasePixels("direct-fsr-suspend", oracle.Collect(cursor, end), false, true, true);
    cursor = end;

    ASSERT_TRUE(game.SetFSRFrameGeneration(true, true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ASSERT_GT(game.FSRAppPresentCallbackCalls(), 0u);
    ExpectPublished(game, 2, 2, "Callback FSR FG active");
    end = readObs(0, &dummy);
    // PresentCallback copies backbuffer without fake UI composition, so only check panel & single-blend.
    for (uint64_t i = cursor; i < end; ++i) {
        OutputPanelObservation obs{};
        readObs(i, &obs);
        ASSERT_EQ(obs.hasPanel, 1u) << "missing overlay panel on callback FSR frame " << obs.frame << " corner=0x"
                                    << std::hex << obs.sceneCorner << " bg=0x" << obs.bgPixel << std::dec
                                    << " changed=" << obs.regionChanged;
        ASSERT_EQ(obs.bgDoubleBlended, 0u) << "double-blend on callback FSR frame " << obs.frame;
    }

    probe.Enable(false);
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(25)) << game.Error();
    ASSERT_TRUE(game.WaitForFSRPresents()) << game.Error();
    ExpectPublished(game, 0, 1, "Direct FSR off");
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}
}  // namespace

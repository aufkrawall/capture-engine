// A tool serving the game's DLSS-G API in Streamline's place (fake tool module, tests/flow/fakes/tool), the two
// OptiScaler runs of session 20261023_221541:
// - the tool wraps a DLSS-G that runs (Streamline's proxy presents every frame): DLSS FG must be shown and drawn
//   like any DLSS-G. CE had taken the foreign-served API alone for a front and kept DLSS FG off; the overlay was gone
//   once generation started.
// - the tool answers the calls itself and generates with its own FidelityFX copy: the game's DLSS-G "enable" is a
//   front, never DLSS FG, and must not retire the FFX swapchain's startup. CE had retired it, drawn the FFX swapchain
//   from the game queue and removed the device (0x887A002B).

#include "tests/flow/flow_test_support.h"

#include <fstream>
#include <iterator>

namespace {

using namespace ce::flow;

TEST(FlowDLSSGApiTool, AToolWrappingARunningDLSSGStaysDLSSFG) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    options.dlssgApiTool = DLSSGApiTool::kForwards;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();
    ExpectPublished(game, 1, 2, "DLSS FG on through the tool's wrapper");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 0, 1, "DLSS FG off through the tool's wrapper");
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowDLSSGApiTool, AnEnableTheToolAnswersLeavesItsFSRFrameGeneration) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kFidelityFX;
    options.fsrToolRuntimeCopy = true;
    options.dlssgApiTool = DLSSGApiTool::kAnswers;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    // The game turns "DLSS-G" on; the tool answers and starts its FSR frame generation.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    ExpectPublished(game, 0, 1, "the tool's DLSS-G enable, no generation yet");
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, /*presentCallback=*/false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();
    ExpectPublished(game, 2, 2, "the tool's FSR FG");
    // The title sends its DLSS-G options every frame even though the tool generates with FSR. These are inputs,
    // never a request to tear down the live FSR renderer or begin a DLSS-G UI activation.
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 2, 2, "the repeated DLSS-G inputs leave FSR FG active");
    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    ASSERT_TRUE(log.is_open());
    const std::string text{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
    EXPECT_EQ(text.find("Preparing for Streamline FG enable while live FSR runtime owns the swapchain"), std::string::npos);
    EXPECT_EQ(text.find("Streamline UI bootstrap overlay armed"), std::string::npos);
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, false)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 0, 1, "the tool's FSR FG off");
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// The game enables DLSS-G through the tool's wrapper before its first frame (a saved setting). Until Streamline
// presents, the signal is indistinguishable from a front and CE holds it; Streamline's first present proves the
// DLSS-G real. CE had saved the request and never applied it: DLSS-G generated while CE published FG off.
TEST(FlowDLSSGApiTool, AWrappedDLSSGEnabledBeforeTheFirstPresentIsDLSSFG) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    options.dlssgApiTool = DLSSGApiTool::kForwards;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();
    ExpectPublished(game, 1, 2, "DLSS FG enabled before Streamline's first present");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 0, 1, "DLSS FG off");
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// The tool wraps a running DLSS-G, then the game switches to the tool's FSR FG (the tool answers the DLSS-G calls
// from then on) and keeps sending its DLSS-G options every frame. Streamline's presents of the last window were on
// the swapchain FFX replaced: these inputs are a front from the FFX create on. CE had read them as a running DLSS-G
// for 240 more presents, torn the FSR route down and never published FSR FG.
TEST(FlowDLSSGApiTool, AToolsFSRAfterItsWrappedDLSSGStaysFSRUnderDLSSGInputs) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    options.dlssgApiTool = DLSSGApiTool::kForwards;
    options.fsrToolRuntimeCopy = true;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 1, 2, "DLSS FG through the tool's wrapper");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(SetEnvironmentVariableA("CE_FLOW_DLSSG_API_TOOL_MODE", "answer"));
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kFidelityFX)) << game.Error();
    game.ServiceHookThread();
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, /*presentCallback=*/false)) << game.Error();
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 2, 2, "the tool's FSR FG right after its wrapped DLSS-G");
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 2, 2, "the tool's FSR FG settled");
    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    ASSERT_TRUE(log.is_open());
    const std::string text{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
    EXPECT_EQ(text.find("Preparing for Streamline FG enable while live FSR runtime owns the swapchain"), std::string::npos);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// Alan Wake 2 + OptiScaler (`FG Input=DLSSG via Streamline`, `FG Output=DLSSG (FFX + Enabler)`, 2x/3x/4x MFG):
// Streamline's proxy swapchain presents every output while OptiScaler drives AMD's FFX DLL purely as a compute-only
// interpolator (`effectId=0x20000`, no FFX swapchain context, `swapChain=null`, `presentCallback=null`) for 2x and 4x
// modes, tearing those contexts down either after pausing into menus (`SL OFF`) or right after resuming (`SL ON`).
// CE must keep PostSL rendering live with zero uncovered frames and publish the exact DLSS-G multiplier throughout.
TEST(FlowDLSSGApiTool, StreamlineHostedComputeOnlyFFXPreservesOverlayAcross2x3x4xModes) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    options.dlssgApiTool = DLSSGApiTool::kForwards;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(180)) << game.Error();

    // 2x FG gameplay with compute-only FFX interpolation enabled on every game frame.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/1)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(120)) << game.Error();
    // Advance past the 3 s Streamline startup transition window so ffxConfigure runs its full routing path.
    game.AdvanceVirtualClock(4'000'000);
    ASSERT_TRUE(game.CreateAuxiliaryComputeFFXContext()) << game.Error();
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(game.ConfigureAuxiliaryComputeFFX(true)) << game.Error();
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/1)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 1, 2, "2x DLSS-G with compute-only auxiliary FFX stays DLSS FG 2x");

    // Pause menu (SL OFF) followed by delayed auxiliary FFX context destruction.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false, /*framesToGenerate=*/1)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ASSERT_TRUE(game.DestroyAuxiliaryComputeFFXContext()) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ExpectPublished(game, 0, 1, "menu pause after 2x auxiliary FFX");

    // 4x MFG gameplay with compute-only FFX interpolation.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(120)) << game.Error();
    game.AdvanceVirtualClock(4'000'000);
    ASSERT_TRUE(game.CreateAuxiliaryComputeFFXContext()) << game.Error();
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(game.ConfigureAuxiliaryComputeFFX(true)) << game.Error();
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 1, 4, "4x DLSS-G with compute-only auxiliary FFX stays DLSS FG 4x");

    // Quick menu pause -> resume 4x MFG where the previous auxiliary FFX context is destroyed AFTER SL turns back ON.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(20)) << game.Error();
    ASSERT_TRUE(game.DestroyAuxiliaryComputeFFXContext()) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    game.AdvanceVirtualClock(4'000'000);
    ASSERT_TRUE(game.CreateAuxiliaryComputeFFXContext()) << game.Error();
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(game.ConfigureAuxiliaryComputeFFX(true)) << game.Error();
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 1, 4, "4x DLSS-G survives overlapping auxiliary FFX destroy and recreate");

    // Switch to 3x MFG (pure Streamline, no FFX context) and back to menu.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
    ASSERT_TRUE(game.DestroyAuxiliaryComputeFFXContext()) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/2)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(120)) << game.Error();
    ExpectPublished(game, 1, 3, "3x DLSS-G after 2x/4x auxiliary FFX");
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false, /*framesToGenerate=*/2)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(90)) << game.Error();
    ExpectPublished(game, 0, 1, "final menu off");

    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    ASSERT_TRUE(log.is_open());
    const std::string text{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
    EXPECT_NE(text.find("Treating compute-only ffxConfigure"), std::string::npos) << "logs: " << game.LogDirectory();
    EXPECT_EQ(text.find("OVERLAY VISIBILITY] INTERRUPTED"), std::string::npos) << "logs: " << game.LogDirectory();
    EXPECT_EQ(text.find("FG transition prev_mode=DLSS_FG next_mode=FSR_FG"), std::string::npos)
        << "logs: " << game.LogDirectory();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// Same OptiScaler + DLSS Enabler topology when the tool loads its own `optiscaler\amd_fidelityfx_framegeneration_dx12.dll`
// alongside the game's copy and resolves exports straight from the tool copy's export table (bypassing GetProcAddress).
// Verifies both (1) compute-only 2x/4x interpolation under Streamline keeps PostSL live and (2) later switching to a
// real FFX swapchain on the same tool copy still activates native FSR FG cleanly.
TEST(FlowDLSSGApiTool, StreamlineHostedToolCopyComputeOnlyFFXAndSwitchToNativeFSR) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    options.dlssgApiTool = DLSSGApiTool::kForwards;
    options.fsrToolRuntimeCopy = true;
    options.fsrToolFFXInputs = true;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(180)) << game.Error();

    // 4x MFG via Streamline with tool-copy compute-only FFX running alongside it.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(120)) << game.Error();
    game.AdvanceVirtualClock(4'000'000);
    ASSERT_TRUE(game.CreateAuxiliaryComputeFFXContext()) << game.Error();
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(game.ConfigureAuxiliaryComputeFFX(true)) << game.Error();
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/3)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(1)) << game.Error();
    }
    ExpectPublished(game, 1, 4, "4x DLSS-G with tool-copy compute-only FFX stays DLSS FG 4x");

    // Pause, destroy compute-only FFX, then switch to real tool-copy native FSR FG (with FFX swapchain).
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false, /*framesToGenerate=*/3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ASSERT_TRUE(game.DestroyAuxiliaryComputeFFXContext()) << game.Error();
    ASSERT_TRUE(SetEnvironmentVariableA("CE_FLOW_DLSSG_API_TOOL_MODE", "answer"));
    ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kFidelityFX)) << game.Error();
    game.ServiceHookThread();
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, /*presentCallback=*/false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ExpectPublished(game, 2, 2, "real native FSR FG after compute-only FFX teardown");
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, /*presentCallback=*/false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(120)) << game.Error();
    ExpectPublished(game, 0, 1, "native FSR FG off");

    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    ASSERT_TRUE(log.is_open());
    const std::string text{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
    EXPECT_NE(text.find("Treating compute-only ffxConfigure"), std::string::npos) << "logs: " << game.LogDirectory();
    EXPECT_EQ(text.find("OVERLAY VISIBILITY] INTERRUPTED"), std::string::npos) << "logs: " << game.LogDirectory();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

}  // namespace

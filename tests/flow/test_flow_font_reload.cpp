#include "common/ipc/shared_defs.h"
#include "tests/flow/flow_test_support.h"

#include <cstddef>
#include <fstream>
#include <string>

// [Overlay] scale, font, weight and outline reload the font atlas while the game runs. The atlas in use is sampled by
// frames the GPU has not finished, so it is replaced and released later. These scenarios show that the overlay stays on
// every present and that each replaced atlas is released at all; WARP finishes too fast to show a release that comes too
// early, which test_retired_font_atlases.cpp covers.
namespace {

using namespace ce::flow;

void SetScale(const FlowGame& game, int percent) {
    auto* memory = game.CaptureMemory();
    memory->BeginWriteOverlayConfig();
    memory->overlayConfig.scalePercent = percent;
    memory->EndWriteOverlayConfig();
}

size_t CountLogLines(const FlowGame& game, const char* text) {
    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    size_t count = 0;
    for (std::string line; std::getline(log, line);)
        count += line.find(text) != std::string::npos ? 1 : 0;
    return count;
}

// A frame the panel fits at every scale below.
GameOptions ReloadOptions() {
    GameOptions options;
    options.width = 640;
    options.height = 480;
    return options;
}

// Eight changes, each while frames with the previous atlas are in flight.
void ChangeScaleRepeatedly(FlowGame& game) {
    for (const int percent : {90, 80, 95, 70, 85, 75, 90, 80}) {
        SetScale(game, percent);
        ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
    }
}

TEST(FlowFontReload, NativePresentsReleaseEveryReplacedAtlas) {
    FlowGame game(CurrentTestName());
    GameOptions options = ReloadOptions();
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ChangeScaleRepeatedly(game);
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
    const size_t reloads = CountLogLines(game, "[Overlay] Font reloaded:");
    EXPECT_GE(reloads, 8u) << "logs: " << game.LogDirectory();
    EXPECT_EQ(CountLogLines(game, "replaced font atlas released"), reloads) << "logs: " << game.LogDirectory();
}

TEST(FlowFontReload, FSRCallbackOutputsKeepTheOverlayAcrossReloads) {
    FlowGame game(CurrentTestName());
    GameOptions options = ReloadOptions();
    options.swapchain = SwapchainKind::kFidelityFX;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetFSRFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(80)) << game.Error();
    ChangeScaleRepeatedly(game);
    ASSERT_TRUE(game.SetFSRFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
    EXPECT_GE(CountLogLines(game, "[Overlay] Font reloaded:"), 8u) << "logs: " << game.LogDirectory();
    EXPECT_GE(CountLogLines(game, "replaced font atlas released"), 7u) << "logs: " << game.LogDirectory();
}

TEST(FlowFontReload, DLSSFrameGenerationKeepsTheOverlayAcrossReloads) {
    FlowGame game(CurrentTestName());
    GameOptions options = ReloadOptions();
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(400)) << game.Error();
    ChangeScaleRepeatedly(game);
    ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
    EXPECT_GE(CountLogLines(game, "[Overlay] Font reloaded:"), 8u) << "logs: " << game.LogDirectory();
    EXPECT_GE(CountLogLines(game, "replaced font atlas released"), 7u) << "logs: " << game.LogDirectory();
}

}  // namespace

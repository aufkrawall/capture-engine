// CE's overlay above other overlays under FSR frame generation. Steam's, Ubisoft Connect's, RTSS' and ReShade's draws
// run inside the runtime's Present, after its composition, so an overlay CE draws while the runtime composes ends up
// below them - with the game's present callback and without one. The stand-ins here lie over CE's panel
// (PresentChainOverlay::coversPanel): an output shows the panel only when CE was drawn last. The panel must also stay
// what it is without them: on every output, blended once, its graph moving evenly.

#include "tests/flow/flow_capture_reader.h"
#include "tests/flow/flow_panel_pixels.h"
#include "tests/flow/flow_test_support.h"
#include "common/platform/raii_helpers.h"

namespace {
using namespace ce::flow;

// The presented outputs, read back after every overlay drew: below the scenario's overlays, or - under a nested
// presenter - by that presenter after its own Present, since a probe above the native swapchain would be its presenter.
class PanelWatch {
public:
    explicit PanelWatch(FlowGame& game, bool nestedPresenter = false) : game_(game) {
        if (nestedPresenter)
            AttachToNestedPresenter();
        else
            AttachToRuntime();
        if (enable_)
            enable_(true);
    }
    ~PanelWatch() {
        if (enable_)
            enable_(false);
    }

    // The outputs since the last call.
    std::vector<OutputPanelObservation> Take() {
        EXPECT_TRUE(game_.WaitForFSRPresents()) << game_.Error();
        OutputPanelObservation ignored{};
        const uint64_t end = read_ ? read_(0, &ignored) : 0;
        const PixelOracleReader reader{read_};
        std::vector<OutputPanelObservation> outputs = reader.Collect(cursor_, end);
        cursor_ = end;
        return outputs;
    }

private:
    void AttachToRuntime() {
        ce::flow::fake::OutputPixelProbe& probe = RuntimeOutputProbe();
        probe.SetHistoryPoint(kHudPointX, kHudPointY);
        probe.SetHistoryRegion(kPanelRegion[0], kPanelRegion[1], kPanelRegion[2], kPanelRegion[3]);
        enable_ = [&probe](bool enabled) { probe.Enable(enabled); };
        read_ = [&probe](uint64_t ordinal, OutputPanelObservation* out) { return probe.ReadObservation(ordinal, out); };
    }
    void AttachToNestedPresenter() {
        const HMODULE plugin = GetModuleHandleW(L"sl.dlss_g.dll");
        const auto lookup = reinterpret_cast<void* (*)(const char*)>(
            plugin ? GetProcAddress(plugin, "slGetPluginFunction") : nullptr);
        ASSERT_NE(lookup, nullptr);
        const auto setPoint = reinterpret_cast<void (*)(UINT, UINT)>(lookup("flowSetNestedHistoryPoint"));
        const auto setRegion = reinterpret_cast<void (*)(UINT, UINT, UINT, UINT)>(lookup("flowSetNestedHistoryRegion"));
        const auto enable = reinterpret_cast<void (*)(bool)>(lookup("flowSampleNestedOutput"));
        const auto read = reinterpret_cast<uint64_t (*)(uint64_t, OutputPanelObservation*)>(
            lookup("flowReadNestedObservation"));
        ASSERT_TRUE(setPoint && setRegion && enable && read);
        setPoint(kHudPointX, kHudPointY);
        setRegion(kPanelRegion[0], kPanelRegion[1], kPanelRegion[2], kPanelRegion[3]);
        enable_ = enable;
        read_ = read;
    }

    FlowGame& game_;
    std::function<void(bool)> enable_;
    std::function<uint64_t(uint64_t, OutputPanelObservation*)> read_;
    uint64_t cursor_ = 0;
};

// The scenario's name, with CE's frame-time graph in the colour the pixel probe reads (before the hook starts).
std::string PixelScenarioName() {
    SetEnvironmentVariableA("CE_FLOW_MAGENTA_GRAPH", "1");
    return CurrentTestName();
}

GameOptions PixelGame(std::vector<PresentChainOverlay> overlays) {
    GameOptions options;
    UsePixelOracleGeometry(options);
    options.swapchain = SwapchainKind::kFidelityFX;
    options.probeRuntimeOutput = true;
    options.frameIntervalSpikePeriod = 70;
    options.frameIntervalSpikeDuration = 3;
    options.frameIntervalSpikeMicroseconds = 22000;
    options.presentChainOverlays = std::move(overlays);
    return options;
}

// An overlay that starts to draw is above CE until CE saw it once more: the output it first drew on and the one after
// it, where CE learns whose queue it is. Without a present callback the UI baseline draws until the final-batch route
// proved itself (make before break), below the Present chain as the game's own UI is.
constexpr size_t kOutputsUntilLastWithCallback = 2;
constexpr size_t kOutputsUntilLastWithoutCallback = 14;

// Without the last output: the game waits for it instead of rendering on, so no newer display sample exists for its
// graph to scroll into and it may stand still, with or without other overlays.
std::vector<OutputPanelObservation> WhileTheGameRuns(std::vector<OutputPanelObservation> outputs) {
    if (!outputs.empty())
        outputs.pop_back();
    return outputs;
}

// From some output on - no later than `latest` - the panel is on top of every output, for good.
void ExpectPanelOnTop(const char* phase, std::vector<OutputPanelObservation> outputs, size_t latest,
                      bool checkGraphMotion = true) {
    size_t first = 0;
    while (first < outputs.size() && outputs[first].hasPanel == 0)
        ++first;
    EXPECT_LE(first, latest) << phase << ": another overlay covers CE's";
    ASSERT_LT(first, outputs.size()) << phase << ": CE's overlay is below another overlay on all " << outputs.size()
                                     << " outputs";
    outputs.erase(outputs.begin(), outputs.begin() + static_cast<std::ptrdiff_t>(first));
    VerifyPhasePixels(phase, outputs, false, false, false);
    if (checkGraphMotion)
        VerifyPhasePixels(phase, WhileTheGameRuns(std::move(outputs)), false, false, true);
}

std::string HookLog(const FlowGame& game) {
    std::ifstream log(game.LogDirectory() + "/hook_debug.log");
    return {std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
}

constexpr const char* kDrawnLast = "is submitted at the Present now";
constexpr const char* kBackInComposition = "is back in the runtime's composition";
constexpr const char* kLostOutput = "an output was shown without the overlay";

void ExpectSound(const FlowGame& game) {
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
    EXPECT_EQ(HookLog(game).find(kLostOutput), std::string::npos) << "logs: " << game.LogDirectory();
}

void ExpectPanelOnTopWhileActive(bool presentCallback, const GameOptions& options) {
    FlowGame game(PixelScenarioName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    PanelWatch watch(game, options.fsrNestedPresenter);
    for (int cycle = 0; cycle < 2; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(100)) << game.Error();
        ExpectPublished(game, 2, 2, "FSR FG on");
        ExpectPanelOnTop("active", watch.Take(),
                         presentCallback ? kOutputsUntilLastWithCallback : kOutputsUntilLastWithoutCallback);
        ASSERT_TRUE(game.SetFSRFrameGeneration(false, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
        ExpectPublished(game, 0, 1, "FSR FG off");
        (void)watch.Take();
    }
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, WithAPresentCallbackCEStaysAboveSteam) {
    ExpectPanelOnTopWhileActive(true, PixelGame({{OverlayStandIn::kSteam, 0, true}}));
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackCEStaysAboveSteam) {
    ExpectPanelOnTopWhileActive(false, PixelGame({{OverlayStandIn::kSteam, 0, true}}));
}

// ReShade hands out queue objects of its own: the runtime's composition reaches the native queue through them.
TEST(FlowFSRLayerOrder, WithAPresentCallbackCEStaysAboveAStackWithReShade) {
    ExpectPanelOnTopWhileActive(true, PixelGame({{OverlayStandIn::kSteam, 0, true},
                                                 {OverlayStandIn::kUbisoft, 0, false},
                                                 {OverlayStandIn::kReShade, 0, true}}));
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackCEStaysAboveAStackWithReShade) {
    ExpectPanelOnTopWhileActive(false, PixelGame({{OverlayStandIn::kRockstar, 0, true},
                                                  {OverlayStandIn::kEpic, 0, false},
                                                  {OverlayStandIn::kReShade, 0, true}}));
}

// GTA V Enhanced after DLSS FG -> FSR FG: AMD presents to Streamline's DLSS-G plugin, whose copy into the native back
// buffer is the composition CE joins; the other overlays draw below the plugin.
GameOptions NestedPixelGame() {
    GameOptions options = PixelGame({{OverlayStandIn::kSteam, 0, true}, {OverlayStandIn::kReShade, 0, true}});
    options.streamline = true;
    options.fsrNestedPresenter = true;
    options.probeRuntimeOutput = false;
    return options;
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackCEStaysOnTopUnderANestedPresenter) {
    ExpectPanelOnTopWhileActive(false, NestedPixelGame());
}

// A toast that ends: CE goes back into the runtime's composition. Neither edge may cost an output its panel or blend
// it twice, and the graph moves on through both.
void ExpectPanelThroughAToast(bool presentCallback) {
    FlowGame game(PixelScenarioName());
    constexpr uint32_t kToastOutputs = 120;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(PixelGame({{OverlayStandIn::kSteam, kToastOutputs, true}}))) << game.Error();
    ASSERT_TRUE(game.RenderFrames(4)) << game.Error();
    PanelWatch watch(game);
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(150)) << game.Error();
    ExpectPanelOnTop("toast", watch.Take(),
                     presentCallback ? kOutputsUntilLastWithCallback : kOutputsUntilLastWithoutCallback);
    const std::string log = HookLog(game);
    EXPECT_NE(log.find(kDrawnLast), std::string::npos) << "logs: " << game.LogDirectory();
    EXPECT_NE(log.find(kBackInComposition), std::string::npos) << "logs: " << game.LogDirectory();
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, WithAPresentCallbackAToastThatEndsLeavesThePanelOnEveryOutput) {
    ExpectPanelThroughAToast(true);
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackAToastThatEndsLeavesThePanelOnEveryOutput) {
    ExpectPanelThroughAToast(false);
}

// Without another overlay nothing changes: no submission of CE's own reaches the runtime's queue.
void ExpectCompositionKeepsTheOverlay(bool presentCallback) {
    FlowGame game(PixelScenarioName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(PixelGame({}))) << game.Error();
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    PanelWatch watch(game);
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(100)) << game.Error();
    const std::vector<OutputPanelObservation> outputs = watch.Take();
    VerifyPhasePixels("active", outputs, false, false, false);
    VerifyPhasePixels("active", WhileTheGameRuns(outputs), false, false, true, presentCallback ? 0 : 12);
    EXPECT_EQ(HookLog(game).find(kDrawnLast), std::string::npos) << "logs: " << game.LogDirectory();
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, WithAPresentCallbackAndNoOtherOverlayTheCompositionDraws) {
    ExpectCompositionKeepsTheOverlay(true);
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackAndNoOtherOverlayTheCompositionDraws) {
    ExpectCompositionKeepsTheOverlay(false);
}

// Every direction between the two FSR routes, DLSS and no frame generation while an overlay covers the panel.
TEST(FlowFSRLayerOrder, SwitchingBetweenFSRRoutesDLSSAndOffKeepsCEOnTop) {
    FlowGame game(PixelScenarioName());
    GameOptions options = PixelGame({{OverlayStandIn::kSteam, 0, true}, {OverlayStandIn::kReShade, 0, true}});
    options.streamline = true;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    PanelWatch watch(game);
    const auto dlss = [&] {
        ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kStreamline)) << game.Error();
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
        ExpectPublished(game, 1, 2, "DLSS FG on");
        ASSERT_TRUE(game.SetDLSSFrameGeneration(false)) << game.Error();
    };
    const auto off = [&] {
        ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kNative)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
        ExpectPublished(game, 0, 1, "all FG off");
    };
    const auto fsr = [&](bool presentCallback, bool newSwapchain) {
        if (newSwapchain) {
            ASSERT_TRUE(game.UseSwapchain(SwapchainKind::kFidelityFX)) << game.Error();
        }
        (void)watch.Take();
        ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
        ExpectPublished(game, 2, 2, "FSR FG on");
        ExpectPanelOnTop(presentCallback ? "FSR with a callback" : "FSR without a callback", watch.Take(),
                         presentCallback ? kOutputsUntilLastWithCallback : kOutputsUntilLastWithoutCallback, false);
    };
    ASSERT_NO_FATAL_FAILURE(fsr(true, false));
    ASSERT_NO_FATAL_FAILURE(fsr(false, false));  // the game drops its callback while frame generation runs
    ASSERT_NO_FATAL_FAILURE(fsr(true, false));
    ASSERT_NO_FATAL_FAILURE(dlss());
    ASSERT_NO_FATAL_FAILURE(fsr(true, true));
    ASSERT_NO_FATAL_FAILURE(off());
    ASSERT_NO_FATAL_FAILURE(fsr(false, true));
    ASSERT_NO_FATAL_FAILURE(dlss());
    ASSERT_NO_FATAL_FAILURE(off());
    ASSERT_NO_FATAL_FAILURE(dlss());
    ASSERT_NO_FATAL_FAILURE(fsr(false, true));
    ASSERT_NO_FATAL_FAILURE(off());
    ASSERT_NO_FATAL_FAILURE(fsr(true, true));
    ASSERT_TRUE(game.SetFSRFrameGeneration(false, true)) << game.Error();
    ASSERT_NO_FATAL_FAILURE(off());
    ExpectSound(game);
}

// The runtime presents its first outputs from the game's thread before its presenter takes over.
void ExpectPanelAfterThePresenterChanged(bool presentCallback) {
    FlowGame game(PixelScenarioName());
    GameOptions options = PixelGame({{OverlayStandIn::kSteam, 0, true}});
    options.fsrPassthroughFramesAfterEnable = 8;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    for (int cycle = 0; cycle < 2; ++cycle) {
        ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(40)) << game.Error();
        PanelWatch watch(game);
        ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
        ExpectPanelOnTop("active", watch.Take(), 0);
        ASSERT_TRUE(game.SetFSRFrameGeneration(false, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    }
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, WithAPresentCallbackAPresenterThatChangesThreadsKeepsCEOnTop) {
    ExpectPanelAfterThePresenterChanged(true);
}

TEST(FlowFSRLayerOrder, WithoutAPresentCallbackAPresenterThatChangesThreadsKeepsCEOnTop) {
    ExpectPanelAfterThePresenterChanged(false);
}

// HDR outputs: the pixel probe reads SDR only, so these hold the coverage, the debug layer and the route.
void ExpectSoundInHDR(DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE colorSpace, bool presentCallback) {
    FlowGame game(PixelScenarioName());
    GameOptions options = PixelGame({{OverlayStandIn::kSteam, 200, true}, {OverlayStandIn::kReShade, 0, true}});
    options.probeRuntimeOutput = false;
    options.backBufferFormat = format;
    options.colorSpace = colorSpace;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();
    for (int cycle = 0; cycle < 2; ++cycle) {
        ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(90)) << game.Error();
        ExpectPublished(game, 2, 2, "FSR FG on");
        ASSERT_TRUE(game.SetFSRFrameGeneration(false, presentCallback)) << game.Error();
        ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    }
    EXPECT_NE(HookLog(game).find(kDrawnLast), std::string::npos) << "logs: " << game.LogDirectory();
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, HDR10WithAPresentCallback) {
    ExpectSoundInHDR(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, true);
}

TEST(FlowFSRLayerOrder, HDR10WithoutAPresentCallback) {
    ExpectSoundInHDR(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, false);
}

TEST(FlowFSRLayerOrder, ScRGBWithAPresentCallback) {
    ExpectSoundInHDR(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, true);
}

TEST(FlowFSRLayerOrder, ScRGBWithoutAPresentCallback) {
    ExpectSoundInHDR(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, false);
}

// What the recording shows where the stand-in and CE's panel overlap. Blue tells the three apart: the stand-in's own
// colour, CE's panel over it, and CE's panel over the game's image.
struct RecordedImages {
    uint64_t total = 0;
    uint64_t panelOverLayer = 0;
    uint64_t panelOverGame = 0;
    uint64_t layerOnly = 0;
    uint32_t lastOther = 0;

    void Judge(const uint32_t* pixels, size_t stride, UINT, UINT) {
        const uint32_t beside = pixels[22 * stride + 2];   // left of the panel: the stand-in or the game
        const uint32_t inside = pixels[22 * stride + 24];  // the panel's background
        const auto blue = [](uint32_t pixel) { return static_cast<int>((pixel >> 16) & 255u); };
        const bool layer = blue(beside) > 190;
        const bool panel = blue(inside) * 100 < blue(beside) * 60;
        ++total;
        panelOverLayer += layer && panel ? 1 : 0;
        panelOverGame += !layer && panel ? 1 : 0;
        layerOnly += layer && !panel ? 1 : 0;
        if (!panel)
            lastOther = inside;
    }
};

enum class Recorded { kEverything, kWithoutOtherOverlays };

void RecordUnderALayer(bool presentCallback, Recorded recorded) {
    FlowGame game(PixelScenarioName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(PixelGame({{OverlayStandIn::kSteam, 0, true}}))) << game.Error();
    ASSERT_TRUE(game.RenderFrames(12)) << game.Error();
    SharedMemoryLayout* const memory = game.CaptureMemory();
    ASSERT_NE(memory, nullptr);
    memory->BeginWriteOverlayConfig();
    memory->overlayConfig.captureIncludeOverlay = true;
    memory->overlayConfig.captureIncludeThirdPartyOverlays = recorded == Recorded::kEverything;
    memory->EndWriteOverlayConfig();
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, presentCallback)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    PanelWatch watch(game);

    const auto capture = reinterpret_cast<void (*)(bool)>(
        GetProcAddress(GetModuleHandleW(L"capture_hook_x64.dll"), "CEFlow_SetInjectCapture"));
    ASSERT_NE(capture, nullptr);
    capture(true);
    const auto stopCapture = ce::make_scope_guard([&] { capture(false); });
    memory->fpsLimiter.SetCaptureFps(0);  // every output
    CaptureReader reader(game);
    RecordedImages images;
    reader.onImage = [&images](const uint32_t* pixels, size_t stride, UINT width, UINT height) {
        images.Judge(pixels, stride, width, height);
    };
    constexpr int kFrames = 40;
    for (int i = 0; i < kFrames; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << "logs: " << game.LogDirectory();
    }
    EXPECT_GE(images.total, static_cast<uint64_t>(2 * kFrames - 6)) << "logs: " << game.LogDirectory();
    const uint64_t expected = recorded == Recorded::kEverything ? images.panelOverLayer : images.panelOverGame;
    // The recording's first outputs were composed before CE saw it start.
    EXPECT_GE(expected + 2, images.total)
        << "panel over the other overlay " << images.panelOverLayer << ", panel over the game " << images.panelOverGame
        << ", other overlay only " << images.layerOnly << " of " << images.total << " (last without a panel 0x"
        << std::hex << images.lastOther << "); logs: " << game.LogDirectory();
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double outputUs = 1000000.0 / 144.0 / 2;
    for (size_t i = 2; i < reader.timeline.size(); ++i) {
        const double us = static_cast<double>(reader.timeline[i] - reader.timeline[i - 1]) * 1e6 /
                          static_cast<double>(frequency.QuadPart);
        EXPECT_GE(us, outputUs * 0.5) << "output " << i << "; logs: " << game.LogDirectory();
    }
    // Recording must not change what the screen shows.
    ExpectPanelOnTop("on screen while recording", watch.Take(), 0, false);
    ExpectSound(game);
}

TEST(FlowFSRLayerOrder, ARecordingWithAPresentCallbackShowsBothInScreenOrder) {
    RecordUnderALayer(true, Recorded::kEverything);
}

TEST(FlowFSRLayerOrder, ARecordingWithoutAPresentCallbackShowsBothInScreenOrder) {
    RecordUnderALayer(false, Recorded::kEverything);
}

// The recording gets CE's overlay over the game's image alone, while CE stays on top of both on screen.
TEST(FlowFSRLayerOrder, ARecordingWithAPresentCallbackLeavesTheOtherOverlayOut) {
    RecordUnderALayer(true, Recorded::kWithoutOtherOverlays);
}

TEST(FlowFSRLayerOrder, ARecordingWithoutAPresentCallbackLeavesTheOtherOverlayOut) {
    RecordUnderALayer(false, Recorded::kWithoutOtherOverlays);
}

}  // namespace

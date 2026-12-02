// Recording with capture_include_third_party_overlays=false under a third-party overlay that, like RTSS and Steam, hooks
// both swap-chain creation and Present: the game's swap chain is created through the stand-in RTSSHooks64.dll, which
// then patches the chain's Present entry above CE's body hook and draws its OSD before it forwards each Present.
// Strange Brigade DX12 with RTSS and Steam (20261202_084223) recorded ~10 frames in 25 s this way: DXGI's own present
// command list, created inside Steam's creation hook, was taken for Steam's, so DXGI's submission inside every Present
// claimed the next frame's capture and the video repeated one frame. Every game frame must reach the recording exactly
// once, and none may carry the OSD - drawn natively from the overlay's own command list, or through D3D11On12 the way
// RTSS draws on D3D12.
//
// With capture_include_overlay=true CE's own overlay belongs in every one of those frames as well. It composites after
// the clean copy (CE's Present is below the overlay's chain), and 0.1.7574 recorded the clean frames without it
// (20261202_092925: "capture_include_overlay is not applied to this recording"). A screenshot with
// screenshot_include_third_party_overlays=false and screenshot_include_overlay=true is held the same way.

#include "tests/flow/flow_capture_reader.h"
#include "tests/flow/flow_screenshot_request.h"
#include "tests/flow/flow_test_support.h"
#include "common/platform/raii_helpers.h"

#include <cstdlib>
#include <filesystem>

namespace {

using namespace ce::flow;

using EntryWriter = bool (*)(void*, const void*, const void*, size_t);
using CreateSwapchainThrough = HRESULT (*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                           IDXGISwapChain1**);

// The stand-in's OSD box (kOsdBox in third_party_overlay_stand_in.cpp).
constexpr D3D12_RECT kStandInOsd = {24, 24, 56, 40};

// A game whose swap chain the stand-in overlay created and whose Present it hooked above CE's, drawing its OSD on
// every frame: the setup both the recording and the screenshot scenarios run under. Fatal failures end the
// scenario through `ready`.
struct GameWithOverlayOsd {
    GameWithOverlayOsd(bool throughD3D11On12, bool includeOwnOverlay) : game(CurrentTestName()) {
        Start(throughD3D11On12, includeOwnOverlay);
    }
    ~GameWithOverlayOsd() {
        if (remove && installed)
            EXPECT_TRUE(remove());
        if (overlay)
            FreeLibrary(overlay);
        if (!standIn.empty())
            std::filesystem::remove(standIn);
    }

    void Start(bool throughD3D11On12, bool includeOwnOverlay) {
        const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
        const auto writer = reinterpret_cast<EntryWriter>(GetProcAddress(hook, "CEFlow_WritePresentEntry"));
        tracked = reinterpret_cast<size_t (*)()>(GetProcAddress(hook, "CEFlow_TrackedOverlayCommandLists"));
        ASSERT_NE(writer, nullptr);
        ASSERT_NE(tracked, nullptr);

        // The overlay is in the process before the game creates its swap chain, as RTSS and Steam are.
        standIn = std::filesystem::path(game.LogDirectory()) / "RTSSHooks64.dll";
        ASSERT_TRUE(std::filesystem::copy_file("third_party\\RTSSHooks64.dll", standIn));
        overlay = LoadLibraryW(standIn.c_str());
        ASSERT_NE(overlay, nullptr);
        const auto install = reinterpret_cast<bool (*)(void*, EntryWriter, ID3D12CommandQueue*, bool)>(
            GetProcAddress(overlay, "CEFakeOverlay_InstallOsdPresent"));
        remove = reinterpret_cast<bool (*)()>(GetProcAddress(overlay, "CEFakeOverlay_RemoveOsdPresent"));
        draws = reinterpret_cast<uint32_t (*)()>(GetProcAddress(overlay, "CEFakeOverlay_OsdDraws"));
        ASSERT_NE(install, nullptr);
        ASSERT_NE(remove, nullptr);
        ASSERT_NE(draws, nullptr);

        GameOptions options;
        options.fullPostProcess = true;  // every recorded pixel is judged (flow_capture_reader.h)
        // Room for CE's overlay (about 180x130 pixels) in the bottom-left corner, apart from the OSD in the top-left.
        options.width = 640;
        options.height = 400;
        options.createSwapchainThrough = reinterpret_cast<CreateSwapchainThrough>(
            GetProcAddress(overlay, "CEFakeOverlay_ForwardCreateSwapChainForHwnd"));
        ASSERT_NE(options.createSwapchainThrough, nullptr);
        ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
        EXPECT_EQ(tracked(), 0u) << "DXGI's lists for the swap chain are not the overlay's; logs: "
                                 << game.LogDirectory();
        ASSERT_TRUE(game.RenderFrames(4)) << game.Error();
        Configure(includeOwnOverlay);

        ComPtr<IDXGISwapChain4> native;
        ASSERT_EQ(game.RetainUnderlyingGameSwapchain().As(&native), S_OK);
        game.ReleasePresentVTableHooks();
        void** const vtable = *reinterpret_cast<void***>(native.Get());
        ASSERT_TRUE(install(vtable[8], writer, game.RetainGameQueue().Get(), throughD3D11On12));
        installed = true;
        ASSERT_TRUE(game.RenderFrames(8)) << game.Error();
        EXPECT_GT(tracked(), 0u) << "the OSD's command lists are the overlay's; logs: " << game.LogDirectory();
        ready = true;
    }

    // The configuration is in place long before the user records or takes a screenshot.
    void Configure(bool includeOwnOverlay) {
        auto* memory = game.CaptureMemory();
        memory->BeginWriteOverlayConfig();
        memory->overlayConfig.captureIncludeOverlay = includeOwnOverlay;
        memory->overlayConfig.screenshotIncludeOverlay = includeOwnOverlay;
        memory->overlayConfig.captureIncludeThirdPartyOverlays = false;
        memory->overlayConfig.screenshotIncludeThirdPartyOverlays = false;
        // Away from the OSD, so each overlay is judged on its own pixels.
        memory->overlayConfig.position = OverlayPosition::BottomLeft;
        memory->EndWriteOverlayConfig();
    }

    FlowGame game;
    std::filesystem::path standIn;
    HMODULE overlay = nullptr;
    size_t (*tracked)() = nullptr;
    bool (*remove)() = nullptr;
    uint32_t (*draws)() = nullptr;
    bool installed = false;
    bool ready = false;
};

// `osdCostUs` is the virtual time the OSD spends between its submission and forwarding the Present.
// `forwardGameSubmits` routes the game's own submissions through the overlay module from the recording on, as RTSS's
// ExecuteCommandLists hook does once it is injected into a running game.
void RecordGameWithOverlayOsd(bool throughD3D11On12, bool includeOwnOverlay, int64_t osdCostUs = 0,
                              bool forwardGameSubmits = false) {
    GameWithOverlayOsd scenario(throughD3D11On12, includeOwnOverlay);
    ASSERT_TRUE(scenario.ready);
    FlowGame& game = scenario.game;
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    const auto capture = reinterpret_cast<void (*)(bool)>(GetProcAddress(hook, "CEFlow_SetInjectCapture"));
    ASSERT_NE(capture, nullptr);
    const auto setOsdCost =
        reinterpret_cast<void (*)(int64_t)>(GetProcAddress(scenario.overlay, "CEFakeOverlay_SetOsdCost"));
    ASSERT_NE(setOsdCost, nullptr);
    setOsdCost(osdCostUs);
    if (forwardGameSubmits) {
        const auto forward = reinterpret_cast<FlowGame::SubmitForwarder>(
            GetProcAddress(scenario.overlay, "CEFakeOverlay_ForwardExecuteCommandLists"));
        ASSERT_NE(forward, nullptr);
        game.SubmitThrough(forward);
    }
    const CEFlowOverlayCoverage coverageBefore = game.Coverage();

    capture(true);
    const auto stopCapture = ce::make_scope_guard([&] { capture(false); });
    game.CaptureMemory()->fpsLimiter.SetCaptureFps(120);  // the shipped cadence gate, below the 144 Hz game rate
    CaptureReader reader(game);
    reader.foreignRegion = kStandInOsd;
    constexpr int kRecordedFrames = 24;
    const uint32_t drawsBefore = scenario.draws();
    for (int i = 0; i < kRecordedFrames; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << "logs: " << game.LogDirectory();
    }
    EXPECT_EQ(scenario.draws() - drawsBefore, static_cast<uint32_t>(kRecordedFrames)) << "the overlay drew on every frame";
    const CEFlowOverlayCoverage coverage = game.Coverage();
    EXPECT_EQ(coverage.uncovered - coverageBefore.uncovered, 0u)
        << "CE's overlay is missing from presented frames; logs: " << game.LogDirectory();
    EXPECT_GE(coverage.draws - coverageBefore.draws, static_cast<uint64_t>(kRecordedFrames))
        << "CE drew its overlay on every frame; logs: " << game.LogDirectory();
    EXPECT_EQ(reader.frames, static_cast<uint64_t>(kRecordedFrames))
        << "every game frame must reach the recording once; logs: " << game.LogDirectory();
    EXPECT_EQ(reader.framesWithForeignRegionTouched, 0u)
        << "a recorded frame carries the overlay's OSD (changed pixels span " << reader.changedBounds.left << ","
        << reader.changedBounds.top << " - " << reader.changedBounds.right << "," << reader.changedBounds.bottom
        << "); logs: " << game.LogDirectory();
    if (includeOwnOverlay) {
        EXPECT_EQ(reader.framesWithOverlayOutsideForeignRegion, static_cast<uint64_t>(kRecordedFrames))
            << "every recorded frame carries CE's own overlay; logs: " << game.LogDirectory();
    } else {
        EXPECT_EQ(reader.framesWithOverlay, 0u) << "a recorded frame carries an overlay; logs: " << game.LogDirectory();
    }
    ExpectNoDebugLayerErrors();
}

// What a screenshot holds besides the game's flat frame: pixels that differ from its background (the bottom-right
// pixel, which no overlay covers) inside the OSD's box and outside it.
struct ScreenshotOverlays {
    bool osd = false;
    bool outsideOsd = false;
};

ScreenshotOverlays JudgeScreenshot(const ScreenshotResult& shot) {
    ScreenshotOverlays found;
    const uint32_t width = shot.header.width;
    const uint32_t height = shot.header.height;
    const uint32_t pitch = shot.header.rowPitch;
    if (width == 0 || height == 0 || shot.pixels.size() < static_cast<size_t>(pitch) * height)
        return found;
    const uint8_t* background = shot.pixels.data() + static_cast<size_t>(height - 1) * pitch + (width - 1) * 4;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* pixel = shot.pixels.data() + static_cast<size_t>(y) * pitch + x * 4;
            bool changed = false;
            for (int channel = 0; channel < 3; ++channel)
                changed = changed || std::abs(static_cast<int>(pixel[channel]) - background[channel]) > 3;
            if (!changed)
                continue;
            const bool inOsd = static_cast<LONG>(x) >= kStandInOsd.left && static_cast<LONG>(x) < kStandInOsd.right &&
                               static_cast<LONG>(y) >= kStandInOsd.top && static_cast<LONG>(y) < kStandInOsd.bottom;
            found.osd = found.osd || inOsd;
            found.outsideOsd = found.outsideOsd || !inOsd;
        }
    }
    return found;
}

// screenshot_include_third_party_overlays=false under the same overlay: the screenshot is the frame before the OSD
// drew, and with screenshot_include_overlay=true CE's own overlay is in it - drawn onto the clean copy on the GPU
// before the readback (dx12_held_screenshot.cpp). Until 2026-12-02 the exclusion took CE's overlay with it.
void ScreenshotGameWithOverlayOsd(bool throughD3D11On12, bool includeOwnOverlay) {
    GameWithOverlayOsd scenario(throughD3D11On12, includeOwnOverlay);
    ASSERT_TRUE(scenario.ready);
    for (uint64_t requestId = 1; requestId <= 2; ++requestId) {
        const ScreenshotResult shot = TakeScreenshot(scenario.game, requestId);
        ASSERT_EQ(static_cast<uint32_t>(shot.status), static_cast<uint32_t>(ScreenshotRequestStatus::Succeeded))
            << "error " << shot.error << "; logs: " << scenario.game.LogDirectory();
        ASSERT_EQ(shot.header.width, 640u);
        ASSERT_EQ(shot.header.height, 400u);
        const ScreenshotOverlays found = JudgeScreenshot(shot);
        EXPECT_FALSE(found.osd) << "the screenshot carries the overlay's OSD; logs: " << scenario.game.LogDirectory();
        EXPECT_EQ(found.outsideOsd, includeOwnOverlay)
            << (includeOwnOverlay ? "CE's own overlay is missing from" : "an overlay is in")
            << " screenshot " << requestId << "; logs: " << scenario.game.LogDirectory();
    }
    ExpectNoDebugLayerErrors();
}

TEST(FlowThirdPartyCapture, AnOsdFromTheOverlaysOwnCommandListStaysOutOfEveryRecordedFrame) {
    RecordGameWithOverlayOsd(false, false);
}

TEST(FlowThirdPartyCapture, AnOsdDrawnThroughD3D11On12StaysOutOfEveryRecordedFrame) {
    RecordGameWithOverlayOsd(true, false);
}

TEST(FlowThirdPartyCapture, CEsOwnOverlayStaysInEveryFrameRecordedWithoutTheOsd) {
    RecordGameWithOverlayOsd(false, true);
}

TEST(FlowThirdPartyCapture, CEsOwnOverlayStaysInEveryFrameRecordedWithoutAD3D11On12Osd) {
    RecordGameWithOverlayOsd(true, true);
}

// RTSS's D3D11On12 OSD took about 3.5 ms of each 5.2 ms frame in Strange Brigade (20261202_152459), and the recording
// kept ~60 of 190 frames per second, frozen for up to 17 output ticks at a time. The clean copy charged the capture
// cadence gate at the OSD's submission, and CE's Present site, reached that long after it, asked the gate again: past
// its minimum spacing, the gate opened and re-charged at the Present, so the next frame's clean copy came too soon
// after it and was skipped. The OSD here spends most of the 144 Hz frame the same way.
TEST(FlowThirdPartyCapture, ASlowOsdStillLeavesEveryFrameInTheRecording) {
    RecordGameWithOverlayOsd(true, true, 5500);
}

// RTSS injected into a running Strange Brigade (20261203_000959) hooked ExecuteCommandLists behind CE's intact entry
// patch, so every game submission reached CE with RTSS as the immediate caller. CE took them all for RTSS's own work,
// counted no game frame, and skipped its overlay on every Present (`zero-ecl-skip`).
TEST(FlowThirdPartyCapture, AnOverlayForwardingTheGamesSubmissionsLeavesCEsOverlayAndTheRecordingIntact) {
    RecordGameWithOverlayOsd(true, true, 0, true);
}

TEST(FlowThirdPartyCapture, AScreenshotWithoutTheOsdKeepsCEsOwnOverlay) {
    ScreenshotGameWithOverlayOsd(false, true);
}

TEST(FlowThirdPartyCapture, AScreenshotWithoutAD3D11On12OsdKeepsCEsOwnOverlay) {
    ScreenshotGameWithOverlayOsd(true, true);
}

TEST(FlowThirdPartyCapture, AScreenshotWithoutTheOsdAndWithoutCEsOverlayIsTheBareFrame) {
    ScreenshotGameWithOverlayOsd(false, false);
}

}  // namespace

// capture_include_third_party_overlays=false with capture_include_overlay=true under frame generation: the stand-in
// overlay (RTSSHooks64.dll, tests/flow/fakes/overlay) hooks the Present of the swap chain that reaches the screen and
// draws its OSD on every output, real and generated. On each route - Streamline with DLSS frame generation off and
// on, FSR frame generation with and without a present callback, XeFG - every recorded output must carry CE's own
// overlay and none the OSD. The FG routes capture inside the runtime's present, before the swap chain's Present an
// overlay like RTSS hooks; these scenarios hold them to that.

#include "tests/flow/flow_capture_reader.h"
#include "tests/flow/flow_test_support.h"
#include "common/platform/raii_helpers.h"

#include <filesystem>

namespace {

using namespace ce::flow;

using EntryWriter = bool (*)(void*, const void*, const void*, size_t);

// The stand-in's OSD box (kOsdBox in third_party_overlay_stand_in.cpp).
constexpr D3D12_RECT kStandInOsd = {24, 24, 56, 40};

enum class FGRoute { kStreamlineOff, kDLSS, kFSRCallback, kFSRNoCallback, kXeFG };

GameOptions OptionsFor(FGRoute route) {
    GameOptions options;
    options.fullPostProcess = true;  // every recorded pixel is judged (flow_capture_reader.h)
    // Room for CE's overlay (about 180x130 pixels) in the bottom-left corner, apart from the OSD in the top-left.
    options.width = 640;
    options.height = 400;
    switch (route) {
        case FGRoute::kStreamlineOff:
        case FGRoute::kDLSS:
            options.streamline = true;
            options.swapchain = SwapchainKind::kStreamline;
            break;
        case FGRoute::kFSRCallback:
            options.swapchain = SwapchainKind::kFidelityFX;
            options.fsrUi = FSRUiResource::kNone;
            break;
        case FGRoute::kFSRNoCallback:
            options.swapchain = SwapchainKind::kFidelityFX;
            options.fsrUi = FSRUiResource::kPlaceholder;
            break;
        case FGRoute::kXeFG:
            options.swapchain = SwapchainKind::kXeFG;
            break;
    }
    return options;
}

bool EnableFrameGeneration(FlowGame& game, FGRoute route) {
    switch (route) {
        case FGRoute::kStreamlineOff:
            return true;
        case FGRoute::kDLSS:
            return game.SetDLSSFrameGeneration(true, 1);
        case FGRoute::kFSRCallback:
            return game.SetFSRFrameGeneration(true, true);
        case FGRoute::kFSRNoCallback:
            return game.SetFSRFrameGeneration(true, false);
        case FGRoute::kXeFG:
            return game.SetXeFGFrameGeneration(true, 1);
    }
    return false;
}

void RecordUnderOsd(FGRoute route) {
    FlowGame game(CurrentTestName());
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    const auto writer = reinterpret_cast<EntryWriter>(GetProcAddress(hook, "CEFlow_WritePresentEntry"));
    const auto capture = reinterpret_cast<void (*)(bool)>(GetProcAddress(hook, "CEFlow_SetInjectCapture"));
    ASSERT_NE(writer, nullptr);
    ASSERT_NE(capture, nullptr);

    // The overlay is in the process before the game creates its swap chain, as RTSS and Steam are.
    const auto standIn = std::filesystem::path(game.LogDirectory()) / "RTSSHooks64.dll";
    ASSERT_TRUE(std::filesystem::copy_file("third_party\\RTSSHooks64.dll", standIn));
    const auto removeStandIn = ce::make_scope_guard([&] { std::filesystem::remove(standIn); });
    const HMODULE overlay = LoadLibraryW(standIn.c_str());
    ASSERT_NE(overlay, nullptr);
    const auto unloadOverlay = ce::make_scope_guard([&] { FreeLibrary(overlay); });
    const auto install = reinterpret_cast<bool (*)(void*, EntryWriter, ID3D12CommandQueue*, bool)>(
        GetProcAddress(overlay, "CEFakeOverlay_InstallOsdPresent"));
    const auto remove = reinterpret_cast<bool (*)()>(GetProcAddress(overlay, "CEFakeOverlay_RemoveOsdPresent"));
    const auto draws = reinterpret_cast<uint32_t (*)()>(GetProcAddress(overlay, "CEFakeOverlay_OsdDraws"));
    ASSERT_NE(install, nullptr);
    ASSERT_NE(remove, nullptr);
    ASSERT_NE(draws, nullptr);

    ASSERT_TRUE(game.CreateDeviceAndSwapchain(OptionsFor(route))) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    auto* memory = game.CaptureMemory();
    ASSERT_NE(memory, nullptr);
    memory->BeginWriteOverlayConfig();
    memory->overlayConfig.captureIncludeOverlay = true;
    memory->overlayConfig.captureIncludeThirdPartyOverlays = false;
    memory->overlayConfig.position = OverlayPosition::BottomLeft;
    memory->EndWriteOverlayConfig();
    ASSERT_TRUE(EnableFrameGeneration(game, route)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();

    // The OSD hooks DXGI's own Present entry, the one every swap chain reaching the screen presents through - below
    // every FG runtime's own present.
    const auto entry = reinterpret_cast<void* (*)()>(GetProcAddress(hook, "CEFlow_PresentEntryAddress"));
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(entry(), nullptr);
    game.ReleasePresentVTableHooks();
    ASSERT_TRUE(install(entry(), writer, game.RetainGameQueue().Get(), false)) << "logs: " << game.LogDirectory();
    const auto detach = ce::make_scope_guard([&] { EXPECT_TRUE(remove()); });
    ASSERT_TRUE(game.RenderFrames(30)) << game.Error();

    capture(true);
    const auto stopCapture = ce::make_scope_guard([&] { capture(false); });
    memory->fpsLimiter.SetCaptureFps(0);  // every output, independently of the CFR cadence gate
    CaptureReader reader(game);
    reader.foreignRegion = kStandInOsd;
    constexpr int kRecordedFrames = 40;
    const uint32_t drawsBefore = draws();
    for (int i = 0; i < kRecordedFrames; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << "logs: " << game.LogDirectory();
    }
    EXPECT_GE(draws() - drawsBefore, static_cast<uint32_t>(kRecordedFrames)) << "the overlay drew on every output";
    EXPECT_GE(reader.frames, static_cast<uint64_t>(kRecordedFrames - 2)) << "logs: " << game.LogDirectory();
    EXPECT_EQ(reader.framesWithForeignRegionTouched, 0u)
        << "a recorded output carries the overlay's OSD (changed pixels span " << reader.changedBounds.left << ","
        << reader.changedBounds.top << " - " << reader.changedBounds.right << "," << reader.changedBounds.bottom
        << "); logs: " << game.LogDirectory();
    EXPECT_GE(reader.framesWithOverlayOutsideForeignRegion + 2, reader.frames)
        << "recorded outputs without CE's own overlay; logs: " << game.LogDirectory();
    // Each output once, in presentation order, half a game frame apart at 2x: an adopted copy keeps the timing the
    // route would have stamped. FSR without a callback composes (and CE copies) an output before AMD's pacing wait
    // for its Present; stamped at the copy, every generated output took the time of the real one before it
    // (DX12_PublishCaptureAtPresent, 2026-12-02).
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double outputUs = 1000000.0 / 144.0 / (route == FGRoute::kStreamlineOff ? 1 : 2);
    for (size_t i = 2; i < reader.timeline.size(); ++i) {
        const double us = static_cast<double>(reader.timeline[i] - reader.timeline[i - 1]) * 1e6 /
                          static_cast<double>(frequency.QuadPart);
        EXPECT_GE(us, outputUs * 0.5) << "output " << i << " stamped with the one before it; logs: "
                                      << game.LogDirectory();
        EXPECT_LE(us, outputUs * 1.5) << "output " << i << " stamped late; logs: " << game.LogDirectory();
    }
    ExpectNoDebugLayerErrors();
}

TEST(FlowThirdPartyCaptureFG, StreamlineWithFrameGenerationOffRecordsCEsOverlayWithoutTheOsd) {
    RecordUnderOsd(FGRoute::kStreamlineOff);
}

TEST(FlowThirdPartyCaptureFG, DLSSFrameGenerationRecordsCEsOverlayWithoutTheOsd) {
    RecordUnderOsd(FGRoute::kDLSS);
}

TEST(FlowThirdPartyCaptureFG, FSRWithAPresentCallbackRecordsCEsOverlayWithoutTheOsd) {
    RecordUnderOsd(FGRoute::kFSRCallback);
}

TEST(FlowThirdPartyCaptureFG, FSRWithoutAPresentCallbackRecordsCEsOverlayWithoutTheOsd) {
    RecordUnderOsd(FGRoute::kFSRNoCallback);
}

TEST(FlowThirdPartyCaptureFG, XeFGRecordsCEsOverlayWithoutTheOsd) {
    RecordUnderOsd(FGRoute::kXeFG);
}

}  // namespace

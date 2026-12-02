// Recording with capture_include_third_party_overlays=false under a third-party overlay that, like RTSS and Steam, hooks
// both swap-chain creation and Present: the game's swap chain is created through the stand-in RTSSHooks64.dll, which
// then patches the chain's Present entry above CE's body hook and draws its OSD before it forwards each Present.
// Strange Brigade DX12 with RTSS and Steam (20261202_084223) recorded ~10 frames in 25 s this way: DXGI's own present
// command list, created inside Steam's creation hook, was taken for Steam's, so DXGI's submission inside every Present
// claimed the next frame's capture and the video repeated one frame. Every game frame must reach the recording exactly
// once, and none may carry the OSD - drawn natively from the overlay's own command list, or through D3D11On12 the way
// RTSS draws on D3D12.

#include "tests/flow/flow_capture_reader.h"
#include "tests/flow/flow_test_support.h"
#include "common/platform/raii_helpers.h"

#include <filesystem>

namespace {

using namespace ce::flow;

using EntryWriter = bool (*)(void*, const void*, const void*, size_t);
using CreateSwapchainThrough = HRESULT (*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                           IDXGISwapChain1**);

void RecordGameWithOverlayOsd(bool throughD3D11On12) {
    FlowGame game(CurrentTestName());
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    const auto writer = reinterpret_cast<EntryWriter>(GetProcAddress(hook, "CEFlow_WritePresentEntry"));
    const auto capture = reinterpret_cast<void (*)(bool)>(GetProcAddress(hook, "CEFlow_SetInjectCapture"));
    const auto tracked = reinterpret_cast<size_t (*)()>(GetProcAddress(hook, "CEFlow_TrackedOverlayCommandLists"));
    ASSERT_NE(writer, nullptr);
    ASSERT_NE(capture, nullptr);
    ASSERT_NE(tracked, nullptr);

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

    GameOptions options;
    options.fullPostProcess = true;  // the capture reader judges every recorded pixel (flow_capture_reader.h)
    options.createSwapchainThrough = reinterpret_cast<CreateSwapchainThrough>(
        GetProcAddress(overlay, "CEFakeOverlay_ForwardCreateSwapChainForHwnd"));
    ASSERT_NE(options.createSwapchainThrough, nullptr);
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    EXPECT_EQ(tracked(), 0u) << "DXGI's lists for the swap chain are not the overlay's; logs: " << game.LogDirectory();
    ASSERT_TRUE(game.RenderFrames(4)) << game.Error();

    // The configuration is in place long before the user starts recording.
    auto* memory = game.CaptureMemory();
    ASSERT_NE(memory, nullptr);
    memory->BeginWriteOverlayConfig();
    memory->overlayConfig.captureIncludeOverlay = false;
    memory->overlayConfig.captureIncludeThirdPartyOverlays = false;
    memory->EndWriteOverlayConfig();

    ComPtr<IDXGISwapChain4> native;
    ASSERT_EQ(game.RetainUnderlyingGameSwapchain().As(&native), S_OK);
    game.ReleasePresentVTableHooks();
    void** const vtable = *reinterpret_cast<void***>(native.Get());
    ASSERT_TRUE(install(vtable[8], writer, game.RetainGameQueue().Get(), throughD3D11On12));
    const auto detach = ce::make_scope_guard([&] { EXPECT_TRUE(remove()); });
    ASSERT_TRUE(game.RenderFrames(8)) << game.Error();
    EXPECT_GT(tracked(), 0u) << "the OSD's command lists are the overlay's; logs: " << game.LogDirectory();

    capture(true);
    const auto stopCapture = ce::make_scope_guard([&] { capture(false); });
    memory->fpsLimiter.SetCaptureFps(120);  // the shipped cadence gate, below the scenario's 144 Hz game rate
    CaptureReader reader(game);
    constexpr int kRecordedFrames = 24;
    const uint32_t drawsBefore = draws();
    for (int i = 0; i < kRecordedFrames; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << "logs: " << game.LogDirectory();
    }
    EXPECT_EQ(draws() - drawsBefore, static_cast<uint32_t>(kRecordedFrames)) << "the overlay drew on every frame";
    EXPECT_EQ(reader.frames, static_cast<uint64_t>(kRecordedFrames))
        << "every game frame must reach the recording once; logs: " << game.LogDirectory();
    EXPECT_EQ(reader.framesWithOverlay, 0u) << "a recorded frame carries the overlay's OSD; logs: "
                                            << game.LogDirectory();
    ExpectNoDebugLayerErrors();
}

TEST(FlowThirdPartyCapture, AnOsdFromTheOverlaysOwnCommandListStaysOutOfEveryRecordedFrame) {
    RecordGameWithOverlayOsd(false);
}

TEST(FlowThirdPartyCapture, AnOsdDrawnThroughD3D11On12StaysOutOfEveryRecordedFrame) {
    RecordGameWithOverlayOsd(true);
}

}  // namespace

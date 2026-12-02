// Screenshot requests as the screenshot code in CaptureEngine sends them, served by the hook on a running game, with
// and without frame generation, with and without the overlay in the picture. W3 with its overlay stack (session
// 20261106_195839) failed every in-game request at the device identity check and fell back to desktop capture: the
// back buffer and the queue gave two interfaces of one device. The device-view scenarios reproduce that shape.

#include "tests/flow/flow_test_support.h"
#include "tests/flow/device_view_answers.h"
#include "tests/flow/flow_screenshot_request.h"

#include "common/ipc/shared_defs.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {

using namespace ce::flow;

void ExpectACapturedFrame(const ScreenshotResult& result, uint64_t requestId, FlowGame& game) {
    EXPECT_EQ(static_cast<uint32_t>(result.status), static_cast<uint32_t>(ScreenshotRequestStatus::Succeeded))
        << "error " << result.error << "; logs: " << game.LogDirectory();
    EXPECT_EQ(static_cast<uint32_t>(result.payload), static_cast<uint32_t>(ScreenshotPayloadKind::RawV2));
    EXPECT_EQ(result.header.requestId, requestId);
    EXPECT_EQ(result.header.width, kFrameWidth);
    EXPECT_EQ(result.header.height, kFrameHeight);
    ASSERT_EQ(result.pixels.size(), result.header.payloadSize);
    ASSERT_FALSE(result.pixels.empty());
    bool anyPixel = false;
    for (uint8_t byte : result.pixels)
        anyPixel = anyPixel || byte != 0;
    EXPECT_TRUE(anyPixel) << "the frame's pixels never reached the file";
}

void SetOverlayInScreenshots(FlowGame& game, bool include) {
    SharedMemoryLayout* memory = game.CaptureMemory();
    memory->BeginWriteOverlayConfig();
    memory->overlayConfig.screenshotIncludeOverlay = include;
    memory->EndWriteOverlayConfig();
}

GameOptions StreamlineGameOptions() {
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    return options;
}

void StartDLSSGame(FlowGame& game) {
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(StreamlineGameOptions())) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, 3)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();
}

void DLSSScreenshot(bool includeOverlay) {
    FlowGame game(CurrentTestName());
    StartDLSSGame(game);
    SetOverlayInScreenshots(game, includeOverlay);
    ExpectACapturedFrame(TakeScreenshot(game, 1), 1, game);
    ExpectACapturedFrame(TakeScreenshot(game, 2), 2, game);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowScreenshot, NativeSwapchainServesTheRequest) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain()) << game.Error();
    ASSERT_TRUE(game.RenderFrames(60)) << game.Error();
    ExpectACapturedFrame(TakeScreenshot(game, 1), 1, game);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowScreenshot, DLSSFrameGenerationServesAnOverlayRequest) { DLSSScreenshot(true); }
TEST(FlowScreenshot, DLSSFrameGenerationServesAnOverlayFreeRequest) { DLSSScreenshot(false); }

void DeviceViewOfBackBuffer(bool includeOverlay) {
    FlowGame game(CurrentTestName());
    StartDLSSGame(game);
    SetOverlayInScreenshots(game, includeOverlay);
    ComPtr<ID3D12Device> device;
    ASSERT_EQ(game.RetainGameQueue()->GetDevice(IID_PPV_ARGS(&device)), S_OK);
    ComPtr<ID3D12Resource> backBuffer;
    ASSERT_EQ(game.RetainUnderlyingGameSwapchain()->GetBuffer(0, IID_PPV_ARGS(&backBuffer)), S_OK);
    ScreenshotResult result;
    {
        DeviceViewAnswers view(backBuffer.Get(), device.Get());
        result = TakeScreenshot(game, 1);
    }
    ExpectACapturedFrame(result, 1, game);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowScreenshot, ABackBufferReachedThroughADeviceViewStillServesAnOverlayRequest) { DeviceViewOfBackBuffer(true); }
TEST(FlowScreenshot, ABackBufferReachedThroughADeviceViewStillServesAnOverlayFreeRequest) {
    DeviceViewOfBackBuffer(false);
}

TEST(FlowScreenshot, AQueueReachedThroughADeviceViewBuildsTheReadbackFromThatView) {
    FlowGame game(CurrentTestName());
    StartDLSSGame(game);
    ComPtr<ID3D12Device> device;
    const auto queue = game.RetainGameQueue();
    ASSERT_EQ(queue->GetDevice(IID_PPV_ARGS(&device)), S_OK);
    ScreenshotResult result;
    {
        DeviceViewAnswers view(queue.Get(), device.Get());
        result = TakeScreenshot(game, 1);
    }
    ExpectACapturedFrame(result, 1, game);
    ExpectNoDebugLayerErrors();
}

void NoCallbackFSRScreenshot(bool queueDeviceView) {
    FlowGame game(CurrentTestName());
    GameOptions options;
    options.swapchain = SwapchainKind::kFidelityFX;
    options.fsrUi = FSRUiResource::kPlaceholder;
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(options)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetFSRFrameGeneration(true, false)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(80)) << game.Error();
    SetOverlayInScreenshots(game, true);
    ScreenshotResult result;
    if (queueDeviceView) {
        const auto queue = game.RetainGameQueue();
        ComPtr<ID3D12Device> device;
        ASSERT_EQ(queue->GetDevice(IID_PPV_ARGS(&device)), S_OK);
        DeviceViewAnswers view(queue.Get(), device.Get());
        result = TakeScreenshot(game, 1);
    } else {
        result = TakeScreenshot(game, 1);
    }
    ExpectACapturedFrame(result, 1, game);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowScreenshot, NoCallbackFSRServesTheRequest) { NoCallbackFSRScreenshot(false); }
TEST(FlowScreenshot, NoCallbackFSRServesTheRequestThroughAQueueDeviceView) { NoCallbackFSRScreenshot(true); }

}  // namespace

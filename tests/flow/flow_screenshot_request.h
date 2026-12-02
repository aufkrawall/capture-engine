#pragma once

// A screenshot request as the screenshot code in CaptureEngine sends it, served by the hook on a running flow game.

#include "tests/flow/flow_host.h"

#include "common/ipc/shared_defs.h"

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace ce::flow {

inline constexpr int kFramesToServeARequest = 240;

struct ScreenshotResult {
    ScreenshotRequestStatus status = ScreenshotRequestStatus::Idle;
    ScreenshotPayloadKind payload = ScreenshotPayloadKind::None;
    uint32_t error = 0;
    ScreenshotRawHeaderV2 header{};
    std::vector<uint8_t> pixels;
};

// Publishes a request in the protocol's order, renders until the hook completes it and reads the published payload.
inline ScreenshotResult TakeScreenshot(FlowGame& game, uint64_t requestId) {
    ScreenshotResult result;
    SharedMemoryLayout* memory = game.CaptureMemory();
    auto& state = memory->runtimeState;
    const std::filesystem::path directory = std::filesystem::path(game.LogDirectory()) / "screenshots";
    std::filesystem::create_directories(directory);
    const std::filesystem::path partPath = directory / ("request" + std::to_string(requestId) + ".raw.part");
    const std::string partPathText = partPath.string();
    char eventName[128]{};
    snprintf(eventName, sizeof(eventName), "Local\\CEFlow_Screenshot_%08lX_%llu", GetCurrentProcessId(),
             static_cast<unsigned long long>(requestId));
    const HANDLE completion = CreateEventA(nullptr, FALSE, FALSE, eventName);
    if (!completion || partPathText.size() >= sizeof(state.screenshotPath)) {
        ADD_FAILURE() << "could not prepare the request";
        return result;
    }
    state.screenshotRequestId.store(0, std::memory_order_release);
    std::memset(state.screenshotPath, 0, sizeof(state.screenshotPath));
    std::memcpy(state.screenshotPath, partPathText.data(), partPathText.size());
    std::memset(state.screenshotCompletionEventName, 0, sizeof(state.screenshotCompletionEventName));
    std::memcpy(state.screenshotCompletionEventName, eventName, std::strlen(eventName));
    state.screenshotError.store(ERROR_SUCCESS, std::memory_order_relaxed);
    state.screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None), std::memory_order_relaxed);
    state.screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Pending), std::memory_order_release);
    state.screenshotRequestId.store(requestId, std::memory_order_release);

    bool completed = false;
    for (int frame = 0; frame < kFramesToServeARequest && !completed; ++frame) {
        if (!game.RenderFrame()) {
            ADD_FAILURE() << game.Error();
            break;
        }
        completed = WaitForSingleObject(completion, 0) == WAIT_OBJECT_0;
    }
    // The readback may still be on its way from the GPU once the frames stopped.
    if (!completed)
        completed = WaitForSingleObject(completion, 20000) == WAIT_OBJECT_0;
    CloseHandle(completion);
    EXPECT_TRUE(completed) << "the hook never completed the request; logs: " << game.LogDirectory();

    result.status = static_cast<ScreenshotRequestStatus>(state.screenshotStatus.load(std::memory_order_acquire));
    result.payload = static_cast<ScreenshotPayloadKind>(state.screenshotPayloadKind.load(std::memory_order_acquire));
    result.error = state.screenshotError.load(std::memory_order_acquire);
    state.screenshotRequestId.store(0, std::memory_order_release);
    std::filesystem::path readyPath = partPath;
    readyPath.replace_extension(".ready");
    std::ifstream file(readyPath, std::ios::binary);
    if (file.read(reinterpret_cast<char*>(&result.header), sizeof(result.header))) {
        result.pixels.resize(static_cast<size_t>(result.header.payloadSize));
        file.read(reinterpret_cast<char*>(result.pixels.data()), static_cast<std::streamsize>(result.pixels.size()));
    }
    return result;
}

}  // namespace ce::flow

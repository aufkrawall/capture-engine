// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "common/ipc/shared_defs.h"
#include "hook/runtime/target_telemetry_publisher.h"
#include "include/cengine/cengine.h"
#include "source_fragment_reader.h"

// The graphics API and presented rate the hook publishes for the runtime's "Active game" figures (Home showed
// "Graphics API: None" and "Framerate: 0 fps" for a hooked, rendering game: nothing published either).
namespace {

using ce::target_telemetry::GraphicsApi;

constexpr uint32_t kGamePid = 15088;
constexpr uint32_t kOtherPid = 4304;

TEST(TargetTelemetryTest, TheApiEnumerationIsTheCApisConstants) {
    EXPECT_EQ(static_cast<int>(GraphicsApi::kNone), CE_GRAPHICS_API_NONE);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kD3D8), CE_GRAPHICS_API_D3D8);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kD3D9), CE_GRAPHICS_API_D3D9);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kD3D10), CE_GRAPHICS_API_D3D10);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kD3D11), CE_GRAPHICS_API_D3D11);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kD3D12), CE_GRAPHICS_API_D3D12);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kVulkan), CE_GRAPHICS_API_VULKAN);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kOpenGL), CE_GRAPHICS_API_OPENGL);
    EXPECT_EQ(static_cast<int>(GraphicsApi::kDirectDraw), CE_GRAPHICS_API_DDRAW);
}

TEST(TargetTelemetryTest, EveryOverlayLabelIsReducedToTheApplicationsApi) {
    using ce::target_telemetry::ClassifyLabel;
    // Native labels.
    EXPECT_EQ(ClassifyLabel("DX8"), GraphicsApi::kD3D8);
    EXPECT_EQ(ClassifyLabel("DX9"), GraphicsApi::kD3D9);
    EXPECT_EQ(ClassifyLabel("DX9Ex"), GraphicsApi::kD3D9);
    EXPECT_EQ(ClassifyLabel("DX10"), GraphicsApi::kD3D10);
    EXPECT_EQ(ClassifyLabel("DX10.1"), GraphicsApi::kD3D10);
    EXPECT_EQ(ClassifyLabel("DX11"), GraphicsApi::kD3D11);
    EXPECT_EQ(ClassifyLabel("DX11.4"), GraphicsApi::kD3D11);
    EXPECT_EQ(ClassifyLabel("DX12"), GraphicsApi::kD3D12);
    EXPECT_EQ(ClassifyLabel("Vulkan"), GraphicsApi::kVulkan);
    EXPECT_EQ(ClassifyLabel("OpenGL 4.6 Core"), GraphicsApi::kOpenGL);
    EXPECT_EQ(ClassifyLabel("OpenGL"), GraphicsApi::kOpenGL);
    EXPECT_EQ(ClassifyLabel("DirectDraw7"), GraphicsApi::kDirectDraw);
    EXPECT_EQ(ClassifyLabel("DX6"), GraphicsApi::kDirectDraw);
    EXPECT_EQ(ClassifyLabel("DX7"), GraphicsApi::kDirectDraw);
    // Translated pipelines name the application first: the session that showed "None" was DXUP's "DX11 -> DX12".
    EXPECT_EQ(ClassifyLabel("DX11 -> DX12 (DXUP)"), GraphicsApi::kD3D11);
    EXPECT_EQ(ClassifyLabel("DX9 -> DX11 -> DX12 (DXUP)"), GraphicsApi::kD3D9);
    EXPECT_EQ(ClassifyLabel("DX8 -> Vk (DXVK)"), GraphicsApi::kD3D8);
    EXPECT_EQ(ClassifyLabel("DX11.1 -> Vk (DXVK)"), GraphicsApi::kD3D11);
    EXPECT_EQ(ClassifyLabel("DX12 -> Vk (VKD3D-Proton)"), GraphicsApi::kD3D12);
    EXPECT_EQ(ClassifyLabel("DirectDraw -> DX12 (DXUP)"), GraphicsApi::kDirectDraw);
    // "Not reported" is never a guess.
    EXPECT_EQ(ClassifyLabel(nullptr), GraphicsApi::kNone);
    EXPECT_EQ(ClassifyLabel(""), GraphicsApi::kNone);
    EXPECT_EQ(ClassifyLabel("DX"), GraphicsApi::kNone);
    EXPECT_EQ(ClassifyLabel("DX99"), GraphicsApi::kNone);
    EXPECT_EQ(ClassifyLabel("Metal"), GraphicsApi::kNone);
}

TEST(TargetTelemetryTest, ThePublicationIsReadOnlyForItsPublisher) {
    CaptureState state;
    state.injectTarget.Publish(kGamePid, GraphicsApi::kD3D11, 59'940, 10'000);

    const auto own = state.injectTarget.ReadForProcess(kGamePid, 0, 10'100);
    EXPECT_TRUE(own.belongsToProcess);
    EXPECT_EQ(own.graphicsApi, GraphicsApi::kD3D11);
    EXPECT_EQ(own.fpsMilli, 59'940u);

    // The previous game's leftovers are nothing for the next one, and nothing is read for pid 0.
    const auto other = state.injectTarget.ReadForProcess(kOtherPid, 0, 10'100);
    EXPECT_FALSE(other.belongsToProcess);
    EXPECT_EQ(other.graphicsApi, GraphicsApi::kNone);
    EXPECT_EQ(other.fpsMilli, 0u);
    EXPECT_FALSE(state.injectTarget.ReadForProcess(0, 0, 10'100).belongsToProcess);

    // Nothing published yet.
    CaptureState fresh;
    const auto empty = fresh.injectTarget.ReadForProcess(kGamePid, 0, 10'100);
    EXPECT_FALSE(empty.belongsToProcess);
    EXPECT_EQ(empty.fpsMilli, 0u);

    // A publisher without a PID publishes nothing.
    CaptureState anonymous;
    anonymous.injectTarget.Publish(0, GraphicsApi::kD3D12, 1'000, 5);
    EXPECT_FALSE(anonymous.injectTarget.ReadForProcess(0, 0, 5).belongsToProcess);
}

TEST(TargetTelemetryTest, ARateOfAGameThatStoppedPresentingIsNotKept) {
    CaptureState state;
    state.injectTarget.Publish(kGamePid, GraphicsApi::kD3D12, 143'000, 50'000);

    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 50'000 + ce::target_telemetry::kRateMaxAgeMs).fpsMilli,
              143'000u);
    const auto stale = state.injectTarget.ReadForProcess(kGamePid, 0, 50'000 + ce::target_telemetry::kRateMaxAgeMs + 1);
    EXPECT_EQ(stale.fpsMilli, 0u);
    // The API is a property of the process, not of the last frame: it stays.
    EXPECT_EQ(stale.graphicsApi, GraphicsApi::kD3D12);
    EXPECT_TRUE(stale.belongsToProcess);

    // A rate stamped a moment after the reader read its clock is fresh, not 49 days old.
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 49'995).fpsMilli, 143'000u);
}

TEST(TargetTelemetryTest, TheRateAgeSurvivesTheTickCountersWrap) {
    CaptureState state;
    state.injectTarget.Publish(kGamePid, GraphicsApi::kD3D11, 60'000, 0xFFFFFF00u);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 0x100u).fpsMilli, 60'000u);  // 512 ms later
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 0x1000u).fpsMilli, 0u);      // 4.3 s later
}

TEST(TargetTelemetryTest, AnUnknownLabelKeepsTheApiAlreadyPublished) {
    CaptureState state;
    state.injectTarget.Publish(kGamePid, GraphicsApi::kVulkan, 90'000, 100);
    state.injectTarget.Publish(kGamePid, GraphicsApi::kNone, 91'000, 400);
    const auto read = state.injectTarget.ReadForProcess(kGamePid, 0, 450);
    EXPECT_EQ(read.graphicsApi, GraphicsApi::kVulkan);
    EXPECT_EQ(read.fpsMilli, 91'000u);
}

TEST(TargetTelemetryTest, ASplitVulkanRendererIsReadForTheProfiledClient) {
    constexpr uint32_t clientPid = 13356;
    constexpr uint32_t rendererPid = 18340;
    CaptureState state;
    state.PublishVulkanLayerClaim(rendererPid, clientPid);
    state.injectTarget.Publish(rendererPid, GraphicsApi::kVulkan, 75'000, 1'000);

    const uint64_t claim = state.vulkanLayerClaim.load();
    const auto client = state.injectTarget.ReadForProcess(clientPid, claim, 1'100);
    EXPECT_TRUE(client.belongsToProcess);
    EXPECT_EQ(client.graphicsApi, GraphicsApi::kVulkan);
    EXPECT_EQ(client.fpsMilli, 75'000u);
    // An unrelated game is not part of that tree, claim or not.
    EXPECT_FALSE(state.injectTarget.ReadForProcess(kOtherPid, claim, 1'100).belongsToProcess);
    // Without the claim the renderer's publication is nobody else's either.
    EXPECT_FALSE(state.injectTarget.ReadForProcess(clientPid, 0, 1'100).belongsToProcess);
}

TEST(TargetTelemetryTest, APublicationOfOneGameNeverPairsWithAnothersRateTick) {
    CaptureState state;
    state.injectTarget.Publish(kOtherPid, GraphicsApi::kD3D9, 30'000, 1'000);
    // The new game has published its rate, but its tick has not landed yet.
    state.injectTarget.presentRate.store(ce::owned_publication::Make(kGamePid, 144'000));
    const auto read = state.injectTarget.ReadForProcess(kGamePid, 0, 1'050);
    EXPECT_EQ(read.fpsMilli, 0u);
}

TEST(TargetTelemetryPublisherTest, PublishesTheFirstFrameThenAtMostOncePerInterval) {
    CaptureState state;
    ce::target_telemetry::Publisher publisher;
    constexpr uint32_t interval = ce::target_telemetry::Publisher::kPublishIntervalMs;

    EXPECT_TRUE(publisher.Due(5'000));
    EXPECT_EQ(publisher.OnFrame(state, kGamePid, "DX11 -> DX12 (DXUP)", 21.4, 5'000), GraphicsApi::kD3D11);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 5'000).fpsMilli, 21'400u);

    // In between nothing is written, whatever the frame says.
    EXPECT_FALSE(publisher.Due(5'000 + interval - 1));
    EXPECT_EQ(publisher.OnFrame(state, kGamePid, "DX12", 144.0, 5'000 + interval - 1), GraphicsApi::kNone);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 5'000 + interval - 1).fpsMilli, 21'400u);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 5'000 + interval - 1).graphicsApi, GraphicsApi::kD3D11);

    // Due again: the new rate, and a changed API is reported once.
    EXPECT_TRUE(publisher.Due(5'000 + interval));
    EXPECT_EQ(publisher.OnFrame(state, kGamePid, "DX12", 144.0, 5'000 + interval), GraphicsApi::kD3D12);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 5'000 + interval).fpsMilli, 144'000u);
    EXPECT_EQ(publisher.OnFrame(state, kGamePid, "DX12", 143.0, 5'000 + 2 * interval), GraphicsApi::kNone);
}

TEST(TargetTelemetryPublisherTest, ImplausibleRatesAndMissingLabelsAreReportedAsNotMeasured) {
    CaptureState state;
    ce::target_telemetry::Publisher publisher;
    constexpr uint32_t interval = ce::target_telemetry::Publisher::kPublishIntervalMs;

    EXPECT_EQ(publisher.OnFrame(state, kGamePid, "", 0.0, 1'000), GraphicsApi::kNone);
    auto read = state.injectTarget.ReadForProcess(kGamePid, 0, 1'000);
    EXPECT_EQ(read.graphicsApi, GraphicsApi::kNone);
    EXPECT_EQ(read.fpsMilli, 0u);

    publisher.OnFrame(state, kGamePid, "Vulkan", 1.0e9, 1'000 + interval);
    read = state.injectTarget.ReadForProcess(kGamePid, 0, 1'000 + interval);
    EXPECT_EQ(read.graphicsApi, GraphicsApi::kVulkan);
    EXPECT_EQ(read.fpsMilli, 0u);

    publisher.OnFrame(state, kGamePid, "Vulkan", -3.0, 1'000 + 2 * interval);
    EXPECT_EQ(state.injectTarget.ReadForProcess(kGamePid, 0, 1'000 + 2 * interval).fpsMilli, 0u);

    // A process without a PID publishes nothing and is never "due" work.
    CaptureState untouched;
    ce::target_telemetry::Publisher anonymous;
    EXPECT_EQ(anonymous.OnFrame(untouched, 0, "DX11", 60.0, 1'000), GraphicsApi::kNone);
    EXPECT_FALSE(untouched.injectTarget.ReadForProcess(kGamePid, 0, 1'000).belongsToProcess);
}

// Every API's overlay route renders through OverlayAdapter, so this one call is the whole publication; it has to run
// before the "overlay is not shown" return, or a hidden overlay would leave Home at None / 0 fps.
TEST(TargetTelemetrySourceTest, TheOverlayAdapterPublishesBeforeItsVisibilityReturn) {
    const std::string source = ce::test_source::ReadLogicalSource(
        std::filesystem::current_path() / "hook/overlay/overlay_adapter_render_frame.cpp");
    ASSERT_FALSE(source.empty());
    const size_t publish = source.find("targetPublisher.OnFrame(sharedMem->runtimeState");
    const size_t hidden = source.find("early return - showOverlay is false");
    ASSERT_NE(publish, std::string::npos);
    ASSERT_NE(hidden, std::string::npos);
    EXPECT_LT(publish, hidden);
    EXPECT_NE(source.find("[TargetTelemetry] graphics api published"), std::string::npos);
}

}  // namespace

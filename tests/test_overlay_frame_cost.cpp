#include <gtest/gtest.h>

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "hook/metrics/performance_metrics.h"
#include "common/overlay/overlay_position.h"
#include "hook/overlay/overlay_adapter.h"
#include "hook/runtime/ipc_client.h"
#include "hook/runtime/hook_clock.h"

namespace {

struct BackendCounts {
    int renders = 0;
    int dataChanges = 0;
    int fontUpdates = 0;
    bool allowFontUpdate = true;
    size_t vertices = 0;
    size_t commands = 0;
    std::vector<CustomOverlay::DrawVertex> lastVertices;
    std::vector<CustomOverlay::DrawCommand> lastCommands;
};

class CountingBackend final : public CustomOverlay::RendererBackend {
public:
    explicit CountingBackend(BackendCounts& counts) : counts_(counts) {}
    bool Initialize(int, int, const uint8_t*) override {
        return true;
    }
    bool UpdateFontTexture(int, int, const uint8_t*) override {
        if (!counts_.allowFontUpdate)
            return false;
        ++counts_.fontUpdates;
        return true;
    }
    void Shutdown() override {}
    void OnDrawDataChanged() override {
        ++counts_.dataChanges;
    }
    void Render(const std::vector<CustomOverlay::DrawVertex>& vertices, const std::vector<uint16_t>&,
                const std::vector<CustomOverlay::DrawCommand>& commands, int, int) override {
        ++counts_.renders;
        counts_.vertices = vertices.size();
        counts_.commands = commands.size();
        counts_.lastVertices = vertices;
        counts_.lastCommands = commands;
    }

private:
    BackendCounts& counts_;
};

struct OverlayHarness {
    explicit OverlayHarness(bool frameTimeGraph, FrameTimeSource source = FrameTimeSource::Presentation) {
        OverlayConfig cfg{};
        cfg.showOverlay = true;
        cfg.showFPS = true;
        cfg.showFrameTime = frameTimeGraph;
        cfg.frameTimeSource = source;
        cfg.showCPU = true;
        cfg.showGPU = true;
        cfg.showRAM = true;
        cfg.showVRAM = true;
        cfg.showRecording = true;
        cfg.showFG = true;
        cfg.textUpdateInterval = 500;
        shm->BeginWriteOverlayConfig();
        shm->overlayConfig = cfg;
        shm->EndWriteOverlayConfig();
        ipc.AttachIsolatedHostMemory(shm.get());
        initialized = adapter.InitCustom(new CountingBackend(counts), OverlayBackendType::DX11);
        adapter.SetIPCClient(&ipc);
        adapter.SetMetrics(&metrics);
    }
    ~OverlayHarness() {
        adapter.Shutdown();
    }
    // Frame times without drawing, so the graph has a line from the first frame on.
    void Feed(int presents) {
        for (int i = 0; i < presents; ++i) {
            clockUs += 1600;
            metrics.Update(clockUs);
        }
    }
    // Present-to-present at 625 FPS, then one overlay frame.
    void Frame(int width = 3840, int height = 2160) {
        clockUs += 1600;
        metrics.Update(clockUs);
        adapter.RenderOverlay(width, height);
    }

    std::unique_ptr<SharedMemoryLayout> shm = std::make_unique<SharedMemoryLayout>();
    IPCClient ipc;
    PerformanceMetrics metrics;
    OverlayAdapter adapter;
    BackendCounts counts;
    int64_t clockUs = 1'000'000;
    bool initialized = false;
};

// The graph moves every frame; the rows change at the text update interval (500 ms). Every frame
// used to rebuild all of the overlay's geometry while the graph was shown (Mirror's Edge on DXUP at
// 630 FPS, 20261018_151515: 12.9 us per frame here against 0.3 us for a cached one).
TEST(OverlayFrameCostTest, TheGraphAloneMovingRedrawsOnlyTheGraph) {
    OverlayHarness harness(true);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    harness.Frame();  // the first frame is a full build
    ASSERT_EQ(harness.adapter.FullFramesForTest(), 1u);
    const std::vector<CustomOverlay::DrawVertex> builtVertices = harness.counts.lastVertices;
    const std::vector<CustomOverlay::DrawCommand> builtCommands = harness.counts.lastCommands;
    ASSERT_GE(builtCommands.size(), 2u) << "rows, then the graph line last";
    const CustomOverlay::DrawCommand graph = builtCommands.back();
    ASSERT_FALSE(graph.useTexture);

    for (int i = 0; i < 200; ++i)
        harness.Frame();
    // The 2 s labels and the scale stay put within this run, so every later frame is graph-only.
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 1u);
    EXPECT_EQ(harness.adapter.GraphOnlyFramesForTest(), 200u);
    // The rows' geometry is exactly the full build's; the graph line is redrawn in its place.
    ASSERT_EQ(harness.counts.lastCommands.size(), builtCommands.size());
    ASSERT_GE(harness.counts.lastVertices.size(), graph.vertexOffset);
    EXPECT_EQ(std::memcmp(harness.counts.lastVertices.data(), builtVertices.data(),
                          graph.vertexOffset * sizeof(CustomOverlay::DrawVertex)),
              0);
    for (size_t i = 0; i + 1 < builtCommands.size(); ++i) {
        EXPECT_EQ(harness.counts.lastCommands[i].indexOffset, builtCommands[i].indexOffset) << i;
        EXPECT_EQ(harness.counts.lastCommands[i].indexCount, builtCommands[i].indexCount) << i;
    }
    EXPECT_EQ(harness.counts.lastCommands.back().vertexOffset, graph.vertexOffset);
    EXPECT_FALSE(harness.counts.lastCommands.back().useTexture);
    EXPECT_EQ(harness.counts.dataChanges, 201) << "each redraw still uploads its new geometry";
}

// The scale label is formatted only when the scale it shows changes, and a new scale still
// rebuilds the rows that carry it at once.
TEST(OverlayFrameCostTest, ANewGraphScaleRebuildsWithItsLabel) {
    OverlayHarness harness(true);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    harness.Frame();
    harness.Frame();
    ASSERT_EQ(harness.adapter.FullFramesForTest(), 1u);
    ASSERT_EQ(harness.adapter.GraphOnlyFramesForTest(), 1u);
    // 40 ms frames lift the scale past its 33 ms floor once they fill the graph.
    for (int i = 0; i < 400; ++i) {
        harness.clockUs += 40'000;
        harness.metrics.Update(harness.clockUs);
        harness.adapter.RenderOverlay(3840, 2160);
    }
    const uint64_t fullAfterSlowdown = harness.adapter.FullFramesForTest();
    EXPECT_GT(fullAfterSlowdown, 1u) << "the cached label hid a new scale";
    for (int i = 0; i < 20; ++i) {
        harness.clockUs += 40'000;
        harness.metrics.Update(harness.clockUs);
        harness.adapter.RenderOverlay(3840, 2160);
    }
    EXPECT_EQ(harness.adapter.FullFramesForTest(), fullAfterSlowdown) << "a steady scale stays graph-only";
}

struct VirtualOverlayClock {
    VirtualOverlayClock() { ce::hook_clock::EnableVirtual(); }
    ~VirtualOverlayClock() { ce::hook_clock::Virtual().enabled.store(false, std::memory_order_release); }
    static int64_t NowUs() {
        LARGE_INTEGER now{}, frequency{};
        ce::hook_clock::QueryCounter(&now);
        QueryPerformanceFrequency(&frequency);
        return DisplayTimingQpcToUs(now.QuadPart, frequency.QuadPart);
    }
};

void PublishDisplayLine(SharedDisplayTiming& timing, int samples) {
    const int64_t now = VirtualOverlayClock::NowUs();
    for (int i = 0; i <= samples; ++i)
        timing.Publish(now - 30'000 - (samples - i) * 7'000, now);
}

// The font is only ever read when the renderer is created, so it must already come from the config there.
TEST(OverlayFontConfigTest, TheConfiguredFontReachesTheAtlasAndAMissingOneFallsBack) {
    for (const auto& [configured, expected] :
         {std::pair<const char*, const char*>{"Arial", "Arial"}, {"CE No Such Font Face", "Bahnschrift SemiBold"}}) {
        auto shm = std::make_unique<SharedMemoryLayout>();
        OverlayConfig cfg{};
        cfg.showOverlay = true;
        std::snprintf(cfg.fontName, sizeof(cfg.fontName), "%s", configured);
        cfg.fontWeight = 400;
        cfg.scalePercent = 130;
        shm->BeginWriteOverlayConfig();
        shm->overlayConfig = cfg;
        shm->EndWriteOverlayConfig();
        IPCClient ipc;
        ipc.AttachIsolatedHostMemory(shm.get());
        BackendCounts counts;
        OverlayAdapter adapter;
        adapter.SetIPCClient(&ipc);
        ASSERT_TRUE(adapter.InitCustom(new CountingBackend(counts), OverlayBackendType::DX11));
        const std::string face = adapter.FontFaceForTest();
        adapter.Shutdown();
        // A system without Bahnschrift falls through the same chain to Segoe UI.
        if (std::string(expected) == "Arial")
            EXPECT_EQ(face, expected);
        else
            EXPECT_NE(face, configured);
    }
}

TEST(OverlayFontConfigTest, LiveScaleAndFontChangesReloadAtlasImmediately) {
    OverlayHarness harness(false);
    ASSERT_TRUE(harness.initialized);
    harness.Frame(1920, 1080);
    EXPECT_EQ(harness.counts.fontUpdates, 0);
    RECT bounds100{};
    ASSERT_TRUE(harness.adapter.GetLastRenderedBounds(1920, 1080, bounds100));
    const LONG width100 = bounds100.right - bounds100.left;

    // Enlarging scale to 150% reloads the font atlas live and grows the rendered panel immediately.
    harness.shm->BeginWriteOverlayConfig();
    harness.shm->overlayConfig.scalePercent = 150;
    harness.shm->EndWriteOverlayConfig();
    harness.Frame(1920, 1080);
    EXPECT_EQ(harness.counts.fontUpdates, 1);
    RECT bounds150{};
    ASSERT_TRUE(harness.adapter.GetLastRenderedBounds(1920, 1080, bounds150));
    EXPECT_GT(bounds150.right - bounds150.left, width100);

    // Repeating with the same scale triggers no extra font reload.
    harness.Frame(1920, 1080);
    EXPECT_EQ(harness.counts.fontUpdates, 1);

    // Shrinking below 100% reloads live and shrinks below 100% width.
    harness.shm->BeginWriteOverlayConfig();
    harness.shm->overlayConfig.scalePercent = 70;
    harness.shm->EndWriteOverlayConfig();
    harness.Frame(1920, 1080);
    EXPECT_EQ(harness.counts.fontUpdates, 2);
    RECT bounds70{};
    ASSERT_TRUE(harness.adapter.GetLastRenderedBounds(1920, 1080, bounds70));
    EXPECT_LT(bounds70.right - bounds70.left, width100);

    // A rejected backend texture upload preserves the previous atlas cleanly.
    harness.counts.allowFontUpdate = false;
    harness.shm->BeginWriteOverlayConfig();
    harness.shm->overlayConfig.scalePercent = 200;
    harness.shm->EndWriteOverlayConfig();
    harness.Frame(1920, 1080);
    EXPECT_EQ(harness.counts.fontUpdates, 2);
    RECT boundsAfterFailedUpdate{};
    ASSERT_TRUE(harness.adapter.GetLastRenderedBounds(1920, 1080, boundsAfterFailedUpdate));
    EXPECT_EQ(boundsAfterFailedUpdate.right - boundsAfterFailedUpdate.left, bounds70.right - bounds70.left);
}

// The layouts change what is drawn, never how cheaply: rectangles, then text, then the graph alone.
TEST(OverlayLayoutSelectionTest, EveryLayoutKeepsTheGraphOnlyPathAndSwitchesAtOnce) {
    OverlayHarness harness(true);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    uint64_t fullFrames = 0;
    float lastPanelWidth = 0.0f;
    for (const OverlayLayout layout :
         {OverlayLayout::Hero, OverlayLayout::List, OverlayLayout::Meters, OverlayLayout::Strip,
          OverlayLayout::StripVertical}) {
        SCOPED_TRACE(static_cast<int>(layout));
        auto cfg = harness.shm->ReadOverlayConfig();
        cfg.layout = layout;
        harness.shm->BeginWriteOverlayConfig();
        harness.shm->overlayConfig = cfg;
        harness.shm->EndWriteOverlayConfig();

        harness.Frame();
        EXPECT_EQ(harness.adapter.FullFramesForTest(), ++fullFrames) << "a new layout does not wait for the text interval";
        ASSERT_FALSE(harness.counts.lastCommands.empty());
        EXPECT_FALSE(harness.counts.lastCommands.back().useTexture) << "the graph is drawn last";
        const float panelWidth = harness.counts.lastVertices[1].x - harness.counts.lastVertices[0].x;
        EXPECT_NE(panelWidth, lastPanelWidth) << "the layout took effect";
        lastPanelWidth = panelWidth;

        const uint64_t graphOnly = harness.adapter.GraphOnlyFramesForTest();
        for (int i = 0; i < 3; ++i)
            harness.Frame();
        EXPECT_EQ(harness.adapter.FullFramesForTest(), fullFrames);
        EXPECT_EQ(harness.adapter.GraphOnlyFramesForTest(), graphOnly + 3);
    }
}

// A backend that cannot merge shapes with text pays one draw call per switch, so all rectangles come first.
TEST(OverlayLayoutSelectionTest, TheRowsStayInFewDrawCalls) {
    OverlayHarness harness(true);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    for (const OverlayLayout layout :
         {OverlayLayout::Hero, OverlayLayout::List, OverlayLayout::Meters, OverlayLayout::Strip,
          OverlayLayout::StripVertical}) {
        auto cfg = harness.shm->ReadOverlayConfig();
        cfg.layout = layout;
        harness.shm->BeginWriteOverlayConfig();
        harness.shm->overlayConfig = cfg;
        harness.shm->EndWriteOverlayConfig();
        harness.Frame();
        EXPECT_EQ(harness.counts.lastCommands.size(), 3u)
            << static_cast<int>(layout) << ": rectangles, text and the graph";
    }
}

TEST(OverlayLayoutSelectionTest, NarrowViewportsKeepTheGraphTailAndHonorEveryCorner) {
    OverlayHarness harness(true);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    harness.shm->runtimeState.isRecording.store(true, std::memory_order_release);
    for (OverlayLayout layout : {OverlayLayout::Hero, OverlayLayout::List, OverlayLayout::Meters}) {
        for (OverlayPosition corner :
             {OverlayPosition::TopLeft, OverlayPosition::TopCenter, OverlayPosition::TopRight,
              OverlayPosition::LeftCenter, OverlayPosition::RightCenter, OverlayPosition::BottomLeft,
              OverlayPosition::BottomCenter, OverlayPosition::BottomRight}) {
            auto cfg = harness.shm->ReadOverlayConfig();
            cfg.layout = layout;
            cfg.position = corner;
            cfg.padding = 10;
            harness.shm->BeginWriteOverlayConfig();
            harness.shm->overlayConfig = cfg;
            harness.shm->EndWriteOverlayConfig();
            harness.Frame(320, 2160);
            ASSERT_FALSE(harness.counts.lastVertices.empty());
            for (const auto& vertex : harness.counts.lastVertices) {
                EXPECT_GE(vertex.x, 0) << static_cast<int>(layout);
                EXPECT_LE(vertex.x, 320) << static_cast<int>(layout);
            }
            const uint64_t full = harness.adapter.FullFramesForTest();
            const uint64_t graphOnly = harness.adapter.GraphOnlyFramesForTest();
            harness.Frame(320, 2160);
            EXPECT_EQ(harness.adapter.FullFramesForTest(), full);
            EXPECT_EQ(harness.adapter.GraphOnlyFramesForTest(), graphOnly + 1);
            EXPECT_EQ(harness.counts.lastCommands.size(), 3u);
        }
    }
}

TEST(OverlayPositionOriginTest, ResolvesAllEightAnchorsAndClampsOversizedPanels) {
    using ce::overlay::ParseOverlayPosition;
    using ce::overlay::ResolveOverlayOrigin;

    EXPECT_EQ(ParseOverlayPosition("TopLeft"), OverlayPosition::TopLeft);
    EXPECT_EQ(ParseOverlayPosition("TopCenter"), OverlayPosition::TopCenter);
    EXPECT_EQ(ParseOverlayPosition("TopRight"), OverlayPosition::TopRight);
    EXPECT_EQ(ParseOverlayPosition("LeftCenter"), OverlayPosition::LeftCenter);
    EXPECT_EQ(ParseOverlayPosition("RightCenter"), OverlayPosition::RightCenter);
    EXPECT_EQ(ParseOverlayPosition("BottomLeft"), OverlayPosition::BottomLeft);
    EXPECT_EQ(ParseOverlayPosition("BottomCenter"), OverlayPosition::BottomCenter);
    EXPECT_EQ(ParseOverlayPosition("BottomRight"), OverlayPosition::BottomRight);
    EXPECT_EQ(ParseOverlayPosition("topcenter"), OverlayPosition::TopLeft);

    const auto tl = ResolveOverlayOrigin(OverlayPosition::TopLeft, 1920.0f, 1080.0f, 300.0f, 120.0f, 12.0f);
    EXPECT_FLOAT_EQ(tl.x, 12.0f);
    EXPECT_FLOAT_EQ(tl.y, 12.0f);

    const auto tc = ResolveOverlayOrigin(OverlayPosition::TopCenter, 1920.0f, 1080.0f, 300.0f, 120.0f, 12.0f);
    EXPECT_FLOAT_EQ(tc.x, 810.0f);
    EXPECT_FLOAT_EQ(tc.y, 12.0f);

    const auto bc = ResolveOverlayOrigin(OverlayPosition::BottomCenter, 1920.0f, 1080.0f, 300.0f, 120.0f, 12.0f);
    EXPECT_FLOAT_EQ(bc.x, 810.0f);
    EXPECT_FLOAT_EQ(bc.y, 948.0f);

    const auto lc = ResolveOverlayOrigin(OverlayPosition::LeftCenter, 1920.0f, 1080.0f, 300.0f, 120.0f, 12.0f);
    EXPECT_FLOAT_EQ(lc.x, 12.0f);
    EXPECT_FLOAT_EQ(lc.y, 480.0f);

    const auto rc = ResolveOverlayOrigin(OverlayPosition::RightCenter, 1920.0f, 1080.0f, 300.0f, 120.0f, 12.0f);
    EXPECT_FLOAT_EQ(rc.x, 1608.0f);
    EXPECT_FLOAT_EQ(rc.y, 480.0f);

    const auto clamped = ResolveOverlayOrigin(OverlayPosition::BottomCenter, 200.0f, 100.0f, 400.0f, 200.0f, 12.0f);
    EXPECT_FLOAT_EQ(clamped.x, 0.0f);
    EXPECT_FLOAT_EQ(clamped.y, 0.0f);
}

TEST(OverlayFrameCostTest, DisplayStartupWaitsWithoutPlottingWarmPresentationHistory) {
    VirtualOverlayClock clock;
    OverlayHarness harness(true, FrameTimeSource::DisplayChange);
    ASSERT_TRUE(harness.initialized);
    harness.shm->displayTiming.Reset(42, 0, DisplayTimingStatus::Starting);
    harness.Feed(300);
    harness.Frame();
    ASSERT_FALSE(harness.counts.lastCommands.empty());
    EXPECT_TRUE(harness.counts.lastCommands.back().useTexture) << "only labels while display timing starts";
    const auto waitingVertices = harness.counts.lastVertices.size();
    harness.Frame();
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 1u);
    EXPECT_EQ(harness.adapter.GraphOnlyFramesForTest(), 1u);

    PublishDisplayLine(harness.shm->displayTiming, 64);
    harness.Frame();
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 2u) << "labels change without waiting for text refresh";
    EXPECT_FALSE(harness.counts.lastCommands.back().useTexture) << "the actual display line is drawn";
    EXPECT_GT(harness.counts.lastVertices.size(), waitingVertices);
    EXPECT_NEAR(harness.metrics.GetCurrentFPS(), 1000.0 / 7.0, 0.1);
    harness.Frame();
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 2u);
    EXPECT_EQ(harness.adapter.GraphOnlyFramesForTest(), 2u);
}

TEST(OverlayFrameCostTest, SourceLabelsFitInsideAMinimalGraphPanel) {
    VirtualOverlayClock clock;
    OverlayHarness harness(true, FrameTimeSource::DisplayChange);
    ASSERT_TRUE(harness.initialized);
    auto cfg = harness.shm->ReadOverlayConfig();
    cfg.showFPS = cfg.showCPU = cfg.showGPU = cfg.showRAM = cfg.showVRAM = cfg.showFG = cfg.showRecording = false;
    harness.shm->BeginWriteOverlayConfig();
    harness.shm->overlayConfig = cfg;
    harness.shm->EndWriteOverlayConfig();
    harness.Feed(300);
    for (const auto status : {DisplayTimingStatus::Starting, DisplayTimingStatus::Failed}) {
        harness.shm->displayTiming.Reset(42, 0, status);
        harness.Frame();
        ASSERT_GE(harness.counts.lastVertices.size(), 4u);
        const float left = harness.counts.lastVertices[0].x;
        const float right = harness.counts.lastVertices[1].x;
        for (const auto& command : harness.counts.lastCommands) {
            if (!command.useTexture)
                continue;
            for (uint32_t i = 0; i < command.vertexCount; ++i) {
                const auto& vertex = harness.counts.lastVertices[command.vertexOffset + i];
                EXPECT_GE(vertex.x, left);
                EXPECT_LE(vertex.x, right);
            }
        }
    }
}

TEST(OverlayFrameCostTest, FallbackReasonAndNewHistoryRefreshLabelsImmediately) {
    VirtualOverlayClock clock;
    OverlayHarness harness(true, FrameTimeSource::DisplayChange);
    ASSERT_TRUE(harness.initialized);
    harness.Feed(300);
    auto& timing = harness.shm->displayTiming;
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    PublishDisplayLine(timing, 64);
    harness.Frame();
    ASSERT_EQ(harness.adapter.FullFramesForTest(), 1u);
    const auto firstIdentity = harness.metrics.GetHistoryIdentity();

    // More samples than before: a reset cannot be inferred from count alone.
    timing.Reset(42, 0, DisplayTimingStatus::Starting);
    PublishDisplayLine(timing, 128);
    harness.Frame();
    EXPECT_NE(harness.metrics.GetHistoryIdentity(), firstIdentity);
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 2u);
    timing.SetStatus(DisplayTimingStatus::Failed);
    harness.Frame();
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 3u);
    timing.SetStatus(DisplayTimingStatus::Starting);
    timing.lastPublishQpcUs.store(VirtualOverlayClock::NowUs() - 3'000'000);
    harness.Frame();
    EXPECT_EQ(harness.adapter.FullFramesForTest(), 4u) << "the fallback reason changed within one text interval";
}

}  // namespace

namespace {
// FNV-1a over the bytes of the graph's geometry, so a faster polyline must emit exactly the same.
uint64_t GraphGeometryHash(const CustomOverlay::Renderer& renderer) {
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](const void* data, size_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < bytes; ++i)
            hash = (hash ^ p[i]) * 1099511628211ull;
    };
    mix(renderer.GetVertices().data(), renderer.GetVertices().size() * sizeof(CustomOverlay::DrawVertex));
    mix(renderer.GetIndices().data(), renderer.GetIndices().size() * sizeof(uint16_t));
    return hash;
}

// The polyline was rewritten for speed (one normal per segment, no per-element push_back: 6.4 us ->
// 1.7 us per graph here). Its geometry must stay byte for byte what it was; these are the hashes of
// the previous implementation. A deliberate visual change re-records them.
TEST(OverlayFrameCostTest, GraphGeometryIsByteIdenticalToThePreviousPolyline) {
    BackendCounts counts;
    CountingBackend backend(counts);
    CustomOverlay::Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.25f));
    // Leading empty samples, a spread of frame times and spikes past the scale (bevel joins).
    float data[182];
    for (int i = 0; i < 182; ++i)
        data[i] =
            i < 5 ? 0.0f : 1.6f + 9.0f * static_cast<float>((i * 7919) % 13) / 13.0f + (i % 37 == 0 ? 30.0f : 0.0f);
    const struct {
        float offset;
        uint64_t hash;
        size_t vertices;
        size_t indices;
    } expected[] = {{0.0f, 0x974bfb62d5da89fbull, 928, 4158},
                    {0.37f, 0x258458b2c8dece70ull, 932, 4176},
                    {0.99f, 0xa29e813bb6bc5fe5ull, 932, 4176}};
    for (const auto& frame : expected) {
        SCOPED_TRACE(frame.offset);
        renderer.BeginFrame(3840, 2160);
        renderer.DrawFrameTimeGraph(10.5f, 10.25f, 300.0f, 36.0f, data, 182, 0.4f, 33.0f, 0xFF00FFFF, frame.offset);
        EXPECT_EQ(renderer.GetVertices().size(), frame.vertices);
        EXPECT_EQ(renderer.GetIndices().size(), frame.indices);
        EXPECT_EQ(GraphGeometryHash(renderer), frame.hash);
    }
    renderer.Shutdown();
}
}  // namespace

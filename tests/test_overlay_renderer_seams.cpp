#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>

#include "common/overlay/overlay_renderer_seams.h"
#include "common/overlay/custom_overlay.h"

// The renderer used to call HookLogImportant() and IsProcessTerminating() from hook_common.h, which
// tied the whole overlay core to the hook. These tests pin what replaced them: an installed sink
// receives exactly the text the hook was handed, an uninstalled one receives nothing, and the
// lifecycle query decides whether a destructor may still release device objects.

namespace {

std::vector<std::string> g_Lines;
int g_SinkCalls = 0;
bool g_ProcessAliveAnswer = true;
int g_ProcessAliveQueries = 0;

void CaptureLine(const char* line) {
    g_Lines.emplace_back(line);
}

void CountLine(const char*) {
    ++g_SinkCalls;
}

bool AnswerLifecycle() {
    ++g_ProcessAliveQueries;
    return g_ProcessAliveAnswer;
}

// Only the calls the renderer makes on it are asserted: whether a font atlas rasterizes is the
// machine's business, whether it is released is the seam's.
class CountingBackend final : public CustomOverlay::RendererBackend {
public:
    bool Initialize(int, int, const uint8_t*) override {
        return true;
    }
    void Shutdown() override {
        ++shutdowns;
    }
    void Render(const std::vector<CustomOverlay::DrawVertex>&, const std::vector<uint16_t>&,
                const std::vector<CustomOverlay::DrawCommand>&, int, int) override {}

    int shutdowns = 0;
};

class OverlayRendererSeamsTest : public ::testing::Test {
protected:
    // A global install is what the hook does at init, so every test must leave the seams as it
    // found them: the rest of the suite runs against the defaults.
    void TearDown() override {
        ce::overlay_renderer_seams::InstallLogSink(nullptr);
        ce::overlay_renderer_seams::InstallProcessAliveQuery(nullptr);
        g_Lines.clear();
        g_SinkCalls = 0;
        g_ProcessAliveAnswer = true;
        g_ProcessAliveQueries = 0;
    }
};

TEST_F(OverlayRendererSeamsTest, NothingInstalledLogsNothingAndAssumesTheProcessIsAlive) {
    ASSERT_FALSE(ce::overlay_renderer_seams::HasLogSink());
    EXPECT_TRUE(ce::overlay_renderer_seams::ProcessAlive()) << "no query installed counts as alive";
    // The same call the renderer makes; it must neither crash nor reach anything.
    ce::overlay_renderer_seams::LogLine("[Overlay] Font '%s' is not installed; using the default", "nowhere");
    EXPECT_FALSE(ce::overlay_renderer_seams::HasLogSink());
}

TEST_F(OverlayRendererSeamsTest, TheInstalledSinkReceivesTheLinesTheHookWasHanded) {
    ce::overlay_renderer_seams::InstallLogSink(&CaptureLine);
    ASSERT_TRUE(ce::overlay_renderer_seams::HasLogSink());

    CountingBackend backend;
    CustomOverlay::Renderer renderer;
    CustomOverlay::FontRequest font;
    // No such face is installed, so the requested font fails and the atlas falls back through the
    // default chain: both of Initialize's lines are emitted.
    font.face = "CaptureEngine No Such Face";
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f, font));

    ASSERT_EQ(g_Lines.size(), 2u) << "the fallback notice, then the atlas summary";
    EXPECT_EQ(g_Lines[0], "[Overlay] Font 'CaptureEngine No Such Face' is not installed; using the default");

    // The summary's numbers are the atlas' own; the format around them is the one the hook got.
    const CustomOverlay::FontAtlas* atlas = renderer.GetFont();
    char expected[256];
    std::snprintf(expected, sizeof(expected), "[Overlay] Font: face='%s' weight=%d pixels=%d/%d/%d atlas=%dx%d outline=0.00",
                  atlas->GetFaceName().c_str(), atlas->GetWeight(),
                  atlas->GetMetrics(CustomOverlay::TextSize::Base).pixelSize,
                  atlas->GetMetrics(CustomOverlay::TextSize::Small).pixelSize,
                  atlas->GetMetrics(CustomOverlay::TextSize::Hero).pixelSize, atlas->GetTextureWidth(),
                  atlas->GetTextureHeight());
    EXPECT_EQ(g_Lines[1], expected);
    renderer.Shutdown();
}

TEST_F(OverlayRendererSeamsTest, AnUninstalledSinkReceivesNothing) {
    ce::overlay_renderer_seams::InstallLogSink(&CountLine);
    ce::overlay_renderer_seams::LogLine("line %d", 1);
    ASSERT_EQ(g_SinkCalls, 1);

    ce::overlay_renderer_seams::InstallLogSink(nullptr);
    ASSERT_FALSE(ce::overlay_renderer_seams::HasLogSink());
    ce::overlay_renderer_seams::LogLine("nobody listens to line %d", 2);
    EXPECT_EQ(g_SinkCalls, 1) << "a renderer nobody wired up is silent, not crashed";

    // The renderer's own logging path is the one that must stay quiet.
    CountingBackend backend;
    CustomOverlay::Renderer renderer;
    EXPECT_TRUE(renderer.Initialize(&backend, 1.0f));
    EXPECT_EQ(g_SinkCalls, 1) << "the summary line was dropped before it was formatted";
    renderer.Shutdown();
}

TEST_F(OverlayRendererSeamsTest, ALongLineReachesTheSinkWhole) {
    ce::overlay_renderer_seams::InstallLogSink(&CaptureLine);
    // Longer than the seam's stack buffer, so it takes the second, sized pass.
    const std::string longFace(1536, 'F');
    ce::overlay_renderer_seams::LogLine("[Overlay] Font '%s' is not installed; using the default", longFace.c_str());
    ASSERT_EQ(g_Lines.size(), 1u);
    EXPECT_EQ(g_Lines[0], "[Overlay] Font '" + longFace + "' is not installed; using the default");
}

TEST_F(OverlayRendererSeamsTest, TheLifecycleQueryDecidesWhetherTeardownReleasesTheBackend) {
    ce::overlay_renderer_seams::InstallProcessAliveQuery(&AnswerLifecycle);

    CountingBackend terminating;
    g_ProcessAliveAnswer = false;
    {
        CustomOverlay::Renderer renderer;
        ASSERT_TRUE(renderer.Initialize(&terminating, 1.0f));
    }
    EXPECT_EQ(g_ProcessAliveQueries, 1) << "the destructor asks exactly once";
    EXPECT_EQ(terminating.shutdowns, 0) << "an exiting process has already released the device";

    CountingBackend alive;
    g_ProcessAliveAnswer = true;
    g_ProcessAliveQueries = 0;
    {
        CustomOverlay::Renderer renderer;
        ASSERT_TRUE(renderer.Initialize(&alive, 1.0f));
    }
    EXPECT_EQ(g_ProcessAliveQueries, 1);
    EXPECT_EQ(alive.shutdowns, 1);

    // Nothing installed falls back to the answer that releases the backend: no query is no reason
    // to leak, and the process running a renderer outside the hook is alive by definition.
    ce::overlay_renderer_seams::InstallProcessAliveQuery(nullptr);
    CountingBackend unqueried;
    g_ProcessAliveQueries = 0;
    {
        CustomOverlay::Renderer renderer;
        ASSERT_TRUE(renderer.Initialize(&unqueried, 1.0f));
    }
    EXPECT_EQ(g_ProcessAliveQueries, 0);
    EXPECT_EQ(unqueried.shutdowns, 1);
}

}  // namespace

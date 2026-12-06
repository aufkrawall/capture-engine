#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "common/overlay/custom_overlay.h"

// Text and solid shapes used to alternate commands, so an overlay frame took four draw calls and a
// texture and stage setup for each switch, all on the game's thread (Borderlands 2, session
// 20261103_194318: 9.2 us of draw per frame). A backend whose textured path reproduces a vertex color
// exactly on opaque white has shapes sample the atlas' white block instead, and one command is left.
namespace {

using CustomOverlay::DrawCommand;
using CustomOverlay::DrawVertex;
using CustomOverlay::Renderer;
using CustomOverlay::RendererBackend;

class RecordingBackend : public RendererBackend {
public:
    bool Initialize(int, int, const uint8_t*) override {
        return true;
    }
    void Shutdown() override {}
    void Render(const std::vector<DrawVertex>&, const std::vector<uint16_t>&, const std::vector<DrawCommand>&, int,
                int) override {
        ++renders;
    }
    int renders = 0;
};

class FontTextureShapesBackend final : public RecordingBackend {
public:
    bool DrawsShapesWithFontTexture() const override {
        return true;
    }
};

constexpr uint32_t kColor = 0xFF102030;

void DrawMixedFrame(Renderer& renderer) {
    constexpr int kSamples = 8;
    const float samples[kSamples] = {4, 5, 6, 5, 7, 6, 5, 6};
    renderer.BeginFrame(640, 480);
    renderer.DrawRectFilled(0, 0, 100, 100, kColor);
    renderer.DrawText(4, 4, "FPS", kColor);
    renderer.DrawLine(0, 50, 100, 50, kColor);
    renderer.DrawText(4, 60, "CPU", kColor);
    renderer.DrawFrameTimeGraph(0, 70, 100, 20, samples, kSamples, 0.0f, 10.0f, kColor);
    renderer.EndFrame();
}

// A vertex is a shape's when it does not sample a glyph; the text in these frames has none at this UV.
size_t CountAtUV(const std::vector<DrawVertex>& vertices, float u, float v) {
    size_t count = 0;
    for (const DrawVertex& vertex : vertices) {
        if (vertex.u == u && vertex.v == v)
            ++count;
    }
    return count;
}

}  // namespace

TEST(OverlayShapeBatchingTest, ShapesAndTextShareOneCommandThatSamplesTheWhiteBlock) {
    FontTextureShapesBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    DrawMixedFrame(renderer);

    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    const DrawCommand& command = renderer.GetCommands().front();
    EXPECT_TRUE(command.useTexture);
    EXPECT_EQ(command.indexCount, renderer.GetIndices().size());

    const float u = renderer.GetFont()->GetWhiteU();
    const float v = renderer.GetFont()->GetWhiteV();
    const size_t shapeVertices = CountAtUV(renderer.GetVertices(), u, v);
    EXPECT_GE(shapeVertices, 8u) << "the rect and the line, at least";
    EXPECT_EQ(CountAtUV(renderer.GetVertices(), 0.0f, 0.0f), 0u) << "no shape may sample the atlas' empty corner";
    EXPECT_LT(shapeVertices, renderer.GetVertices().size()) << "the glyphs keep their own coordinates";

    // Where that UV lands: opaque white, whichever neighbor a linear filter picks.
    const CustomOverlay::FontAtlas& atlas = *renderer.GetFont();
    const int centerX = static_cast<int>(std::lround(u * static_cast<float>(atlas.GetTextureWidth())));
    const int centerY = static_cast<int>(std::lround(v * static_cast<float>(atlas.GetTextureHeight())));
    for (int y = centerY - 1; y <= centerY; ++y) {
        for (int x = centerX - 1; x <= centerX; ++x) {
            const size_t index = (static_cast<size_t>(y) * static_cast<size_t>(atlas.GetTextureWidth()) +
                                  static_cast<size_t>(x)) *
                                 4u;
            const uint8_t* texel = atlas.GetTextureData() + index;
            EXPECT_EQ(texel[0], 255);
            EXPECT_EQ(texel[1], 255);
            EXPECT_EQ(texel[2], 255);
            EXPECT_EQ(texel[3], 255) << x << "," << y;
        }
    }
}

TEST(OverlayShapeBatchingTest, ABackendThatDidNotOptInKeepsItsSolidCommands) {
    RecordingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    DrawMixedFrame(renderer);

    EXPECT_GT(renderer.GetCommands().size(), 1u);
    bool sawSolid = false;
    for (const DrawCommand& command : renderer.GetCommands())
        sawSolid = sawSolid || !command.useTexture;
    EXPECT_TRUE(sawSolid);
    EXPECT_GE(CountAtUV(renderer.GetVertices(), 0.0f, 0.0f), 8u) << "solid geometry samples nothing";
}

// The tail merges into the command before it, so rewinding must give that command its old size back.
TEST(OverlayShapeBatchingTest, RewindingARowsAndGraphFrameShrinksTheMergedCommand) {
    FontTextureShapesBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(640, 480);
    renderer.DrawText(4, 4, "FPS", kColor);
    renderer.MarkTail();
    const uint32_t rowIndices = static_cast<uint32_t>(renderer.GetIndices().size());
    renderer.DrawRectFilled(0, 0, 10, 10, kColor);
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    ASSERT_EQ(renderer.GetCommands().front().indexCount, rowIndices + 6u);

    ASSERT_TRUE(renderer.RewindToTail());
    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    EXPECT_EQ(renderer.GetCommands().front().indexCount, rowIndices);
    renderer.DrawRectFilled(5, 5, 10, 10, kColor);
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    EXPECT_EQ(renderer.GetCommands().front().indexCount, rowIndices + 6u);
    EXPECT_EQ(backend.renders, 2);
}

namespace {

class TailRecordingBackend final : public RecordingBackend {
public:
    void OnDrawDataChanged() override {
        ++wholeChanges;
    }
    void OnDrawDataTailChanged(uint32_t vertices, uint32_t indices) override {
        ++tailChanges;
        unchangedVertices = vertices;
        unchangedIndices = indices;
    }
    int wholeChanges = 0;
    int tailChanges = 0;
    uint32_t unchangedVertices = 0;
    uint32_t unchangedIndices = 0;
};

class WholeOnlyBackend final : public RecordingBackend {
public:
    void OnDrawDataChanged() override {
        ++wholeChanges;
    }
    int wholeChanges = 0;
};

}  // namespace

// A backend that can keep geometry on the GPU has to hear exactly what stayed the same.
TEST(OverlayTailUploadTest, ARewoundFrameReportsWhatPrecedesTheMark) {
    TailRecordingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));

    renderer.BeginFrame(640, 480);
    renderer.DrawText(4, 4, "FPS", kColor);
    renderer.MarkTail();
    const uint32_t rowVertices = static_cast<uint32_t>(renderer.GetVertices().size());
    const uint32_t rowIndices = static_cast<uint32_t>(renderer.GetIndices().size());
    ASSERT_GT(rowVertices, 0u);
    renderer.DrawRectFilled(0, 0, 10, 10, kColor);
    renderer.EndFrame();
    EXPECT_EQ(backend.wholeChanges, 1);
    EXPECT_EQ(backend.tailChanges, 0);

    for (int frame = 0; frame < 2; ++frame) {
        ASSERT_TRUE(renderer.RewindToTail());
        renderer.DrawRectFilled(5, 5, 10, 10, kColor);
        renderer.EndFrame();
    }
    EXPECT_EQ(backend.wholeChanges, 1);
    EXPECT_EQ(backend.tailChanges, 2);
    EXPECT_EQ(backend.unchangedVertices, rowVertices);
    EXPECT_EQ(backend.unchangedIndices, rowIndices);

    // A cached frame changes nothing.
    EXPECT_TRUE(renderer.RenderCachedFrame(640, 480));
    EXPECT_EQ(backend.wholeChanges, 1);
    EXPECT_EQ(backend.tailChanges, 2);

    // A rebuilt frame is all new, also when the last frame was a rewound one.
    renderer.BeginFrame(640, 480);
    renderer.DrawText(4, 4, "CPU", kColor);
    renderer.MarkTail();
    renderer.EndFrame();
    EXPECT_EQ(backend.wholeChanges, 2);
    EXPECT_EQ(backend.tailChanges, 2);
}

TEST(OverlayTailUploadTest, ABackendWithoutResidentGeometryHearsOfAChangedFrame) {
    WholeOnlyBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(640, 480);
    renderer.DrawText(4, 4, "FPS", kColor);
    renderer.MarkTail();
    renderer.DrawRectFilled(0, 0, 10, 10, kColor);
    renderer.EndFrame();
    ASSERT_TRUE(renderer.RewindToTail());
    renderer.DrawRectFilled(5, 5, 10, 10, kColor);
    renderer.EndFrame();
    EXPECT_EQ(backend.wholeChanges, 2);
}

// 32-bit D3D12 draws text as solid spans because sampling CE's font texture hung the GPU
// (llm-wiki/handoff-dx12-32bit-crash.md). One quad per run per pixel row made 64,000 vertices of a normal
// overlay in Mirror's Edge at 1.5 DPI scale (20261103_213712), which overflowed 16-bit indices.
TEST(OverlaySolidTextTest, EqualRunsInConsecutiveRowsShareAQuad) {
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        for (const char* fontName : {"Segoe UI"}) {
            CustomOverlay::FontAtlas atlas;
            ASSERT_TRUE(atlas.Initialize(fontName, 14, scale));
            size_t quads = 0;
            size_t rowRuns = 0;
            for (char c = 32; c < 127; ++c) {
                for (const CustomOverlay::GlyphSpan& span : atlas.GetGlyphSpans(c)) {
                    ++quads;
                    rowRuns += span.height;
                }
            }
            std::printf("[solid text] %s scale %.2f: %zu quads for %zu row runs\n", fontName, scale, quads, rowRuns);
            EXPECT_LT(quads, rowRuns) << fontName << " at " << scale;
        }
    }
}

namespace {

class ChunkingBackend final : public RecordingBackend {
public:
    bool PreferSolidTextGeometry() const override {
        return true;
    }
    bool DrawsVertexChunks() const override {
        return true;
    }
};

// Every index of the frame resolves inside the vertex list, and each rectangle's corners are its own.
void ExpectIndicesResolve(const Renderer& renderer) {
    const std::vector<DrawVertex>& vertices = renderer.GetVertices();
    const std::vector<uint16_t>& indices = renderer.GetIndices();
    size_t covered = 0;
    for (const DrawCommand& command : renderer.GetCommands()) {
        EXPECT_EQ(command.indexOffset, covered) << "commands cover the index list in order";
        covered += command.indexCount;
        for (uint32_t i = 0; i < command.indexCount; ++i) {
            ASSERT_LT(command.baseVertex + indices[command.indexOffset + i], vertices.size());
        }
    }
    EXPECT_EQ(covered, indices.size());
}

}  // namespace

// 20261103_213712: 461 rate-limited "skipped quad" lines, about 91,000 dropped quads in 22 s.
TEST(OverlayVertexChunkTest, GeometryBeyondSixteenBitIndicesStartsANewChunkAndNothingIsDropped) {
    ChunkingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    constexpr int kRects = 20000;  // 80000 vertices
    renderer.BeginFrame(640, 480);
    for (int rect = 0; rect < kRects; ++rect)
        renderer.DrawRectFilled(static_cast<float>(rect), 0, 1, 1, kColor);
    renderer.EndFrame();

    ASSERT_EQ(renderer.GetVertices().size(), 4u * kRects);
    ASSERT_EQ(renderer.GetCommands().size(), 2u);
    EXPECT_EQ(renderer.GetCommands()[0].baseVertex, 0u);
    EXPECT_EQ(renderer.GetCommands()[1].baseVertex, 65536u);
    ExpectIndicesResolve(renderer);

    // The last rectangle's first corner, through its own chunk's base.
    const DrawCommand& last = renderer.GetCommands()[1];
    const uint16_t index = renderer.GetIndices()[last.indexOffset + last.indexCount - 6];
    EXPECT_FLOAT_EQ(renderer.GetVertices()[last.baseVertex + index].x, static_cast<float>(kRects - 1));
}

TEST(OverlayVertexChunkTest, TextFromAChunkingBackendIsNeverCutOff) {
    ChunkingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.5f));
    renderer.BeginFrame(640, 480);
    size_t oneRow = 0;
    for (int row = 0; row < 400; ++row) {
        const size_t before = renderer.GetVertices().size();
        renderer.DrawTextWithShadow(4, 4, "The quick brown fox jumps", kColor, 0xFF000000);
        const size_t added = renderer.GetVertices().size() - before;
        if (row == 0)
            oneRow = added;
        EXPECT_EQ(added, oneRow) << "row " << row << " lost glyphs";
    }
    renderer.EndFrame();
    EXPECT_GT(renderer.GetVertices().size(), 65536u) << "the test must cross the limit";
    EXPECT_GT(renderer.GetCommands().size(), 1u);
    ExpectIndicesResolve(renderer);
}

TEST(OverlayVertexChunkTest, ABackendWithoutChunksStopsAtTheLimitWithValidIndices) {
    RecordingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(640, 480);
    for (int rect = 0; rect < 20000; ++rect)
        renderer.DrawRectFilled(static_cast<float>(rect), 0, 1, 1, kColor);
    renderer.EndFrame();
    EXPECT_EQ(renderer.GetVertices().size(), 65536u);
    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    EXPECT_EQ(renderer.GetCommands()[0].baseVertex, 0u);
    ExpectIndicesResolve(renderer);
}

// A graph-only frame reopens the frame at the mark: a chunk its tail started must leave with it.
TEST(OverlayVertexChunkTest, RewindingAcrossAChunkRestoresTheChunkOfTheMark) {
    ChunkingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(640, 480);
    for (int rect = 0; rect < 16383; ++rect)  // 65532 vertices: one more rectangle fits
        renderer.DrawRectFilled(static_cast<float>(rect), 0, 1, 1, kColor);
    renderer.MarkTail();
    const size_t markVertices = renderer.GetVertices().size();
    renderer.DrawRectFilled(0, 10, 1, 1, kColor);  // the last one in this chunk
    renderer.DrawRectFilled(0, 20, 1, 1, kColor);  // a new chunk
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 2u);
    EXPECT_EQ(renderer.GetCommands()[1].baseVertex, 65536u);

    ASSERT_TRUE(renderer.RewindToTail());
    ASSERT_EQ(renderer.GetCommands().size(), 1u);
    ASSERT_EQ(renderer.GetVertices().size(), markVertices);
    renderer.DrawRectFilled(0, 30, 1, 1, kColor);
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 1u) << "merged back into the first chunk";
    EXPECT_EQ(renderer.GetCommands()[0].baseVertex, 0u);
    ExpectIndicesResolve(renderer);
}

TEST(OverlayVertexChunkTest, AGraphThatDoesNotFitMovesToTheNextChunkWhole) {
    ChunkingBackend backend;
    Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(640, 480);
    for (int rect = 0; rect < 16383; ++rect)
        renderer.DrawRectFilled(static_cast<float>(rect), 0, 1, 1, kColor);
    constexpr int kSamples = 8;
    const float samples[kSamples] = {4, 5, 6, 5, 7, 6, 5, 6};
    renderer.DrawFrameTimeGraph(0, 70, 100, 20, samples, kSamples, 0.0f, 10.0f, kColor);
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 2u);
    EXPECT_EQ(renderer.GetCommands()[1].baseVertex, 65532u);
    EXPECT_GT(renderer.GetVertices().size(), 65532u);
    ExpectIndicesResolve(renderer);
}

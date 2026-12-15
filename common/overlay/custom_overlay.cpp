/**
 * Custom Overlay Renderer Implementation
 */

#include "custom_overlay.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include "common/overlay/overlay_renderer_seams.h"
#include "overlay_font_policy.h"

namespace CustomOverlay {

namespace {

uint32_t ApplyCoverageAlpha(uint32_t color, uint8_t coverage) {
    const uint32_t alpha = (color >> 24) & 0xFFu;
    const uint32_t coveredAlpha = (alpha * (uint32_t)coverage + 127u) / 255u;
    return (color & 0x00FFFFFFu) | (coveredAlpha << 24);
}

}  // namespace

Renderer::Renderer() {}

Renderer::~Renderer() {
    // An exiting process has usually released the device already, and releasing its objects again
    // from here is what crashed in nvwgf2umx. Only the host can know that, so ask it.
    if (!ce::overlay_renderer_seams::ProcessAlive())
        return;
    Shutdown();
}

bool Renderer::BuildFontAtlas(FontAtlas& target, float scale, const FontRequest& font, const char* logTag) {
    namespace overlay_font = ce::overlay_font;
    const int basePixels =
        font.basePixelSize >= 1.0f
            ? std::clamp(static_cast<int>(std::lround(font.basePixelSize)), overlay_font::kMinBasePixelSize,
                         overlay_font::kMaxBasePixelSize)
            : overlay_font::kDefaultBasePixelSize;
    const bool faceRequested = font.face && font.face[0];
    bool fontReady = faceRequested && target.Initialize(font.face, basePixels, scale, font.weight, false,
                                                        font.outlineThickness);
    if (faceRequested && !fontReady)
        ce::overlay_renderer_seams::LogLine("[Overlay] Font '%s' is not installed; using the default", font.face);
    if (!fontReady)
        fontReady = target.Initialize(overlay_font::AutomaticFace(font.weight), basePixels, scale, font.weight,
                                      false, font.outlineThickness);
    for (const char* face : overlay_font::kDefaultFaces)
        fontReady = fontReady || target.Initialize(face, basePixels, scale, font.weight, false, font.outlineThickness);
    if (!fontReady && !target.Initialize("Arial", basePixels, scale, font.weight, true, font.outlineThickness))
        return false;
    ce::overlay_renderer_seams::LogLine("[Overlay] %s: face='%s' weight=%d pixels=%d/%d/%d atlas=%dx%d outline=%.2f",
                                        logTag, target.GetFaceName().c_str(), target.GetWeight(),
                                        target.GetMetrics(TextSize::Base).pixelSize,
                                        target.GetMetrics(TextSize::Small).pixelSize,
                                        target.GetMetrics(TextSize::Hero).pixelSize, target.GetTextureWidth(),
                                        target.GetTextureHeight(), font.outlineThickness);
    return true;
}

bool Renderer::Initialize(RendererBackend* backendPtr, float scale, const FontRequest& font) {
    if (initialized)
        return true;
    if (!backendPtr)
        return false;

    backend = backendPtr;
    if (!BuildFontAtlas(fontAtlas, scale, font, "Font"))
        return false;
    if (!backend->Initialize(fontAtlas.GetTextureWidth(), fontAtlas.GetTextureHeight(), fontAtlas.GetTextureData())) {
        fontAtlas.Shutdown();
        return false;
    }
    shapesUseFontTexture = backend->DrawsShapesWithFontTexture();
    fontAtlasGeneration = 0;
    ApplyActiveFontState(scale, font);
    backend->SetFontAtlasGeneration(fontAtlasGeneration);
    vertexChunks = backend->DrawsVertexChunks();
    vertices.reserve(4096);
    indices.reserve(8192);
    commands.reserve(32);
    initialized = true;
    return true;
}

bool Renderer::ReloadFont(float scale, const FontRequest& font) {
    if (!initialized || !backend)
        return false;
    if (MatchesActiveFont(scale, font))
        return true;
    FontAtlas nextAtlas;
    if (!BuildFontAtlas(nextAtlas, scale, font, "Font reloaded"))
        return false;
    if (!backend->UpdateFontTexture(nextAtlas.GetTextureWidth(), nextAtlas.GetTextureHeight(),
                                    nextAtlas.GetTextureData())) {
        return false;
    }
    fontAtlas = std::move(nextAtlas);
    ApplyActiveFontState(scale, font);
    backend->SetFontAtlasGeneration(fontAtlasGeneration);
    return true;
}

void Renderer::Shutdown() {
    if (!initialized)
        return;
    if (backend && !skipDeviceRelease) {
        backend->Shutdown();
    }
    fontAtlas.Shutdown();
    vertices.clear();
    indices.clear();
    commands.clear();
    tailMark.valid = false;
    initialized = false;
}

void Renderer::BeginFrame(int width, int height) {
    if (!initialized)
        return;

    viewportWidth = width;
    viewportHeight = height;

    vertices.clear();
    indices.clear();
    commands.clear();
    tailMark.valid = false;
    rewoundToTail = false;
    chunkBaseVertex = 0;

    frameStarted = true;

    currentBatchVertexOffset = 0;
    currentBatchIndexOffset = 0;
}

void Renderer::EndFrame() {
    if (!initialized || !frameStarted)
        return;

    if (backend) {
        if (rewoundToTail) {
            backend->OnDrawDataTailChanged(static_cast<uint32_t>(tailMark.vertices),
                                           static_cast<uint32_t>(tailMark.indices));
        } else {
            backend->OnDrawDataChanged();
        }
    }
    rewoundToTail = false;

    // Render accumulated geometry
    if (!commands.empty() && backend) {
        backend->Render(vertices, indices, commands, viewportWidth, viewportHeight);
    }

    frameStarted = false;
}

bool Renderer::GetDrawBounds(float& minX, float& minY, float& maxX, float& maxY) const {
    if (vertices.empty() || commands.empty())
        return false;

    minX = vertices[0].x;
    minY = vertices[0].y;
    maxX = vertices[0].x;
    maxY = vertices[0].y;
    for (const DrawVertex& vertex : vertices) {
        if (vertex.x < minX)
            minX = vertex.x;
        if (vertex.y < minY)
            minY = vertex.y;
        if (vertex.x > maxX)
            maxX = vertex.x;
        if (vertex.y > maxY)
            maxY = vertex.y;
    }
    return maxX > minX && maxY > minY;
}

void Renderer::MarkTail() {
    tailMark.valid = frameStarted;
    tailMark.vertices = vertices.size();
    tailMark.indices = indices.size();
    tailMark.commands = commands.size();
    tailMark.chunkBaseVertex = chunkBaseVertex;
    tailMark.lastCommand = commands.empty() ? DrawCommand{} : commands.back();
}

bool Renderer::RewindToTail() {
    if (!initialized || !tailMark.valid || tailMark.vertices > vertices.size() || tailMark.commands > commands.size())
        return false;
    vertices.resize(tailMark.vertices);
    indices.resize(tailMark.indices);
    commands.resize(tailMark.commands);
    if (!commands.empty())
        commands.back() = tailMark.lastCommand;
    currentBatchVertexOffset = static_cast<uint32_t>(vertices.size());
    currentBatchIndexOffset = static_cast<uint32_t>(indices.size());
    chunkBaseVertex = tailMark.chunkBaseVertex;
    frameStarted = true;
    rewoundToTail = true;
    return true;
}

bool Renderer::RenderCachedFrame(int width, int height) {
    if (!initialized || !backend || commands.empty())
        return false;

    viewportWidth = width;
    viewportHeight = height;
    backend->Render(vertices, indices, commands, viewportWidth, viewportHeight);
    return true;
}

bool Renderer::ReserveVertices(size_t count) {
    if (vertices.size() - chunkBaseVertex + count <= 0x10000u)
        return true;
    if (!vertexChunks)
        return false;
    if (currentBatchVertexOffset < vertices.size())
        FlushBatch(false);
    chunkBaseVertex = static_cast<uint32_t>(vertices.size());
    return true;
}

void Renderer::AddQuad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, uint32_t color) {
    if (!ReserveVertices(4)) {
        static std::atomic<int> s_overflowLogCount{0};
        const int logN = s_overflowLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logN < 4 || (logN % 200) == 0) {
            ce::overlay_renderer_seams::LogLine(
                "Overlay renderer: skipped quad because 16-bit vertex indices would overflow (verts=%zu)",
                vertices.size());
        }
        return;
    }

    uint16_t baseIdx = (uint16_t)(vertices.size() - chunkBaseVertex);

    // Add vertices (4 corners)
    vertices.push_back({x, y, u0, v0, color});
    vertices.push_back({x + w, y, u1, v0, color});
    vertices.push_back({x + w, y + h, u1, v1, color});
    vertices.push_back({x, y + h, u0, v1, color});

    // Add indices (2 triangles)
    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 1);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 3);
}

void Renderer::AddTextQuads(float x, float y, const char* text, uint32_t color, TextSize size, Shape shape) {
    if (!text)
        return;

    float atlasW = (float)fontAtlas.GetTextureWidth();
    float atlasH = (float)fontAtlas.GetTextureHeight();

    // Snap origin to nearest integer pixel so each glyph samples its atlas texel
    // center exactly under linear filtering — prevents sub-pixel blur.
    const float originX = roundf(x);
    float px = originX;
    float py = roundf(y);

    while (*text) {
        char c = *text++;

        if (c == '\n') {
            px = originX;
            py += static_cast<float>(fontAtlas.GetLineHeight(size));
            continue;
        }

        const Glyph* g = fontAtlas.GetGlyph(c, size);
        if (!g || g->width == 0)
            continue;
        const int advance = g->xAdvance;
        if (shape == Shape::Outline)
            g = fontAtlas.GetOutline(c, size);  // Empty for a space, and for a border the atlas had no room for.

        float gx = px + static_cast<float>(g->xOffset);
        float gy = py + static_cast<float>(g->yOffset);
        float gw = (float)g->width;
        float gh = (float)g->height;

        float u0 = static_cast<float>(g->x) / atlasW;
        float u1 = static_cast<float>(g->x + g->width) / atlasW;
        float v0 = static_cast<float>(g->y) / atlasH;
        float v1 = static_cast<float>(g->y + g->height) / atlasH;

        if (g->width > 0)
            AddQuad(gx, gy, gw, gh, u0, v0, u1, v1, color);

        px += static_cast<float>(advance);
    }
}

void Renderer::AddTextSolidQuads(float x, float y, const char* text, uint32_t color, TextSize size, Shape shape) {
    if (!text)
        return;

    const float originX = roundf(x);
    float px = originX;
    float py = roundf(y);

    while (*text) {
        char c = *text++;

        if (c == '\n') {
            px = originX;
            py += static_cast<float>(fontAtlas.GetLineHeight(size));
            continue;
        }

        const Glyph* g = fontAtlas.GetGlyph(c, size);
        if (!g || g->width == 0)
            continue;
        const int advance = g->xAdvance;
        if (shape == Shape::Outline)
            g = fontAtlas.GetOutline(c, size);  // Empty for a space, and for a border the atlas had no room for.

        const auto& spans =
            shape == Shape::Outline ? fontAtlas.GetOutlineSpans(c, size) : fontAtlas.GetGlyphSpans(c, size);
        if (!spans.empty()) {
            const float gx = px + static_cast<float>(g->xOffset);
            const float gy = py + static_cast<float>(g->yOffset);

            for (const auto& span : spans) {
                const uint32_t spanColor = ApplyCoverageAlpha(color, span.alpha);
                if ((spanColor & 0xFF000000u) == 0)
                    continue;

                AddQuad(gx + (float)span.x, gy + (float)span.y, (float)span.width, (float)span.height, 0.0f, 0.0f, 0.0f,
                        0.0f, spanColor);
            }
        }

        px += static_cast<float>(advance);
    }
}

void Renderer::FlushBatch(bool useTexture) {
    if (vertices.empty())
        return;

    // Save current batch starting offsets before clearing
    uint32_t batchVertexStart = currentBatchVertexOffset;
    uint32_t batchIndexStart = currentBatchIndexOffset;
    uint32_t batchVertexCount = (uint32_t)vertices.size() - batchVertexStart;
    uint32_t batchIndexCount = (uint32_t)indices.size() - batchIndexStart;

    // Check if we can merge with previous command
    if (!commands.empty() && commands.back().useTexture == useTexture &&
        commands.back().baseVertex == chunkBaseVertex) {
        // Extend previous command - keep its original offsets but add our counts
        commands.back().vertexCount += batchVertexCount;
        commands.back().indexCount += batchIndexCount;
    } else {
        // New command
        DrawCommand cmd = {};
        cmd.vertexOffset = batchVertexStart;
        cmd.vertexCount = batchVertexCount;
        cmd.indexOffset = batchIndexStart;
        cmd.indexCount = batchIndexCount;
        cmd.useTexture = useTexture;
        cmd.baseVertex = chunkBaseVertex;
        commands.push_back(cmd);
    }

    // Update batch offsets for next AddX call
    currentBatchVertexOffset = (uint32_t)vertices.size();
    currentBatchIndexOffset = (uint32_t)indices.size();
}

void Renderer::DrawText(float x, float y, const char* text, uint32_t color) {
    if (!initialized || !text)
        return;

    size_t prevVertCount = vertices.size();
    const bool solidText = backend && backend->PreferSolidTextGeometry();
    if (solidText) {
        AddTextSolidQuads(x, y, text, color);
    } else {
        AddTextQuads(x, y, text, color);
    }

    if (vertices.size() > prevVertCount) {
        FlushBatch(!solidText);
    }
}

void Renderer::DrawTextWithShadow(float x, float y, const char* text, uint32_t color, uint32_t shadowColor,
                                  float shadowOffset) {
    if (!initialized || !text)
        return;

    // Snap once, then derive both origins from that same physical-pixel anchor.
    // Independently rounded origins can alternate between a 1px and 2px shadow
    // at fractional DPI and resemble a stray underline.
    const float originX = roundf(x);
    const float originY = roundf(y);
    float off = roundf(shadowOffset * dpiScale);
    const bool solidText = backend && backend->PreferSolidTextGeometry();
    size_t prevVertCount = vertices.size();
    if (solidText) {
        AddTextSolidQuads(originX + off, originY + off, text, shadowColor);
        AddTextSolidQuads(originX, originY, text, color);
    } else {
        AddTextQuads(originX + off, originY + off, text, shadowColor);
        AddTextQuads(originX, originY, text, color);
    }
    if (vertices.size() > prevVertCount) {
        FlushBatch(!solidText);
    }
}

void Renderer::DrawSizedText(float x, float y, const char* text, uint32_t color, TextSize size, uint32_t outlineColor) {
    if (!initialized || !text)
        return;

    const bool solidText = backend && backend->PreferSolidTextGeometry();
    const size_t prevVertCount = vertices.size();
    // The whole string's borders first: one drawn after its neighbour's glyph would cut into it.
    if (solidText) {
        if (outlineColor != 0)
            AddTextSolidQuads(x, y, text, outlineColor, size, Shape::Outline);
        AddTextSolidQuads(x, y, text, color, size);
    } else {
        if (outlineColor != 0)
            AddTextQuads(x, y, text, outlineColor, size, Shape::Outline);
        AddTextQuads(x, y, text, color, size);
    }
    if (vertices.size() > prevVertCount) {
        FlushBatch(!solidText);
    }
}

void Renderer::CalcTextSize(const char* text, float* outWidth, float* outHeight) const {
    fontAtlas.CalcTextSize(text, outWidth, outHeight);
}

float Renderer::TextWidth(const char* text, TextSize size) const {
    float width = 0.0f;
    fontAtlas.CalcTextSize(text, &width, nullptr, size);
    return width;
}

void Renderer::DrawRect(float x, float y, float w, float h, uint32_t color) {
    // Draw outline as 4 thin rectangles
    float thickness = dpiScale;
    DrawRectFilled(x, y, w, thickness, color);                  // Top
    DrawRectFilled(x, y + h - thickness, w, thickness, color);  // Bottom
    DrawRectFilled(x, y, thickness, h, color);                  // Left
    DrawRectFilled(x + w - thickness, y, thickness, h, color);  // Right
}

void Renderer::DrawRectFilled(float x, float y, float w, float h, uint32_t color) {
    if (!initialized)
        return;

    AddQuad(x, y, w, h, shapeU, shapeV, shapeU, shapeV, color);
    FlushBatch(shapesUseFontTexture);
}

void Renderer::DrawRoundedRectFilled(float x, float y, float w, float h, float radius, uint32_t color) {
    if (!initialized)
        return;
    radius = (std::min)(radius, (std::min)(w, h) * 0.5f);
    if (!(radius >= 0.5f)) {
        DrawRectFilled(x, y, w, h, color);
        return;
    }

    // The outline as a ring of points, each with its outward normal. A chord stays within a tenth of a pixel of the
    // arc.
    constexpr float kQuarterTurn = 1.57079632679f;
    constexpr float kChordError = 0.1f;
    constexpr int kMaxSegments = 24;
    const float step = 2.0f * std::acos(1.0f - (std::min)(kChordError / radius, 1.0f));
    const int segments = std::clamp(static_cast<int>(std::ceil(kQuarterTurn / step)), 2, kMaxSegments);
    const int points = (segments + 1) * 4;
    if (!ReserveVertices(static_cast<size_t>(points) * 2u))
        return;

    const auto base = static_cast<uint16_t>(vertices.size() - chunkBaseVertex);
    const uint32_t clear = color & 0x00FFFFFFu;
    // Clockwise from the top left corner's left end. The color runs out over the pixel the edge lies in: full half a
    // pixel inside, gone half a pixel outside, which leaves the straight sides on whole pixels exactly as sharp.
    const float centerX[4] = {x + radius, x + w - radius, x + w - radius, x + radius};
    const float centerY[4] = {y + radius, y + radius, y + h - radius, y + h - radius};
    for (int corner = 0; corner < 4; ++corner) {
        for (int i = 0; i <= segments; ++i) {
            const float angle = kQuarterTurn * (2.0f + static_cast<float>(corner) +
                                                static_cast<float>(i) / static_cast<float>(segments));
            const float nx = std::cos(angle);
            const float ny = std::sin(angle);
            const float px = centerX[corner] + nx * radius;
            const float py = centerY[corner] + ny * radius;
            vertices.push_back({px - nx * 0.5f, py - ny * 0.5f, shapeU, shapeV, color});
            vertices.push_back({px + nx * 0.5f, py + ny * 0.5f, shapeU, shapeV, clear});
        }
    }
    const auto quad = [&](int a, int b, int c, int d) {
        for (const int index : {a, b, c, a, c, d})
            indices.push_back(static_cast<uint16_t>(base + index));
    };
    // The inside as a fan of quads (the ring has an even number of points), then the blended rim.
    for (int i = 1; i + 2 < points; i += 2)
        quad(0, i * 2, (i + 1) * 2, (i + 2) * 2);
    for (int i = 0; i < points; ++i) {
        const int next = (i + 1) % points;
        quad(i * 2, i * 2 + 1, next * 2 + 1, next * 2);
    }
    FlushBatch(shapesUseFontTexture);
}

void Renderer::DrawLine(float x0, float y0, float x1, float y1, uint32_t color, float thickness) {
    if (!initialized)
        return;

    // Calculate perpendicular direction for line thickness
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.001f)
        return;

    // Normalize and get perpendicular
    float nx = -dy / len * (thickness * 0.5f);
    float ny = dx / len * (thickness * 0.5f);

    // Create quad vertices for the line
    if (!ReserveVertices(4))
        return;
    uint16_t baseIdx = (uint16_t)(vertices.size() - chunkBaseVertex);
    vertices.push_back({x0 + nx, y0 + ny, shapeU, shapeV, color});
    vertices.push_back({x0 - nx, y0 - ny, shapeU, shapeV, color});
    vertices.push_back({x1 - nx, y1 - ny, shapeU, shapeV, color});
    vertices.push_back({x1 + nx, y1 + ny, shapeU, shapeV, color});

    // Two triangles for the quad
    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 1);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 0);
    indices.push_back(baseIdx + 2);
    indices.push_back(baseIdx + 3);

    FlushBatch(shapesUseFontTexture);
}

void Renderer::DrawGraphPolyline(const float* xs, const float* ys, int count, uint32_t color, float thickness) {
    if (count < 2)
        return;

    // Geometry coordinates are already physical backbuffer pixels. Keep the AA
    // fringe exactly one pixel at every Windows DPI setting.
    constexpr float AA_SIZE = 1.0f;
    const float halfThick = thickness * 0.5f;
    const uint32_t colorAA = color & 0x00FFFFFFu;

    struct CrossSection {
        float x, y;
        float nx, ny;
        bool endpoint;
    };
    constexpr int kMaxSections = 2048;
    CrossSection sections[kMaxSections];
    int sectionCount = 0;

    // One normal per segment; every interior point joins two of them. The graph is redrawn every
    // frame, so each was computed twice and this function was most of a frame's overlay CPU time.
    constexpr int kMaxSegments = 1024;
    if (count - 1 > kMaxSegments)
        count = kMaxSegments + 1;
    float segmentNx[kMaxSegments];
    float segmentNy[kMaxSegments];
    for (int s = 0; s + 1 < count; ++s) {
        const float dx = xs[s + 1] - xs[s];
        const float dy = ys[s + 1] - ys[s];
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.001f) {
            segmentNx[s] = 0.0f;
            segmentNy[s] = 1.0f;
        } else {
            segmentNx[s] = -dy / len;
            segmentNy[s] = dx / len;
        }
    }
    auto addSection = [&](int point, float nx, float ny, bool endpoint) {
        if (sectionCount < kMaxSections) {
            sections[sectionCount++] = {xs[point], ys[point], nx, ny, endpoint};
        }
    };

    constexpr float kMiterLimit = 2.0f;
    for (int i = 0; i < count; ++i) {
        if (i == 0) {
            addSection(i, segmentNx[0], segmentNy[0], true);
            continue;
        }
        if (i == count - 1) {
            addSection(i, segmentNx[i - 1], segmentNy[i - 1], true);
            continue;
        }

        const float n0x = segmentNx[i - 1], n0y = segmentNy[i - 1];
        const float n1x = segmentNx[i], n1y = segmentNy[i];
        float mx = n0x + n1x;
        float my = n0y + n1y;
        const float miterLength = std::sqrt(mx * mx + my * my);
        bool useMiter = false;
        float miterX = n1x;
        float miterY = n1y;
        if (miterLength > 0.001f) {
            mx /= miterLength;
            my /= miterLength;
            const float denominator = mx * n1x + my * n1y;
            if (denominator > 0.001f) {
                const float scale = 1.0f / denominator;
                if (scale <= kMiterLimit) {
                    miterX = mx * scale;
                    miterY = my * scale;
                    useMiter = true;
                }
            }
        }

        if (useMiter) {
            addSection(i, miterX, miterY, false);
        } else {
            // Two coincident cross-sections form a true bevel wedge while still
            // remaining part of the same solid draw command.
            addSection(i, n0x, n0y, false);
            addSection(i, n1x, n1y, false);
        }
    }

    if (sectionCount < 2 || !ReserveVertices((size_t)sectionCount * 4u))
        return;

    // Build 4 vertices per point (outer+, inner+, inner-, outer-) so that
    // adjacent segments SHARE the joint vertices instead of duplicating them.
    // This eliminates double-alpha at joints that causes brightness flickering.
    //
    // At endpoints (first/last), the AA fringe is suppressed to prevent the
    // perpendicular normal from extending the fringe inward into the graph,
    // which would make the edges appear thicker than the interior segments.
    const size_t firstVertex = vertices.size();
    const uint16_t firstIdx = (uint16_t)(firstVertex - chunkBaseVertex);
    vertices.resize(firstVertex + (size_t)sectionCount * 4u);
    DrawVertex* out = vertices.data() + firstVertex;
    for (int i = 0; i < sectionCount; i++) {
        const CrossSection& section = sections[i];
        const float nx = section.nx;
        const float ny = section.ny;
        const bool isEndpoint = section.endpoint;
        if (isEndpoint) {
            // No AA fringe at endpoints - just core vertices (flat cap)
            *out++ = {section.x + nx * halfThick, section.y + ny * halfThick, shapeU, shapeV, color};
            *out++ = {section.x + nx * halfThick, section.y + ny * halfThick, shapeU, shapeV, color};
            *out++ = {section.x - nx * halfThick, section.y - ny * halfThick, shapeU, shapeV, color};
            *out++ = {section.x - nx * halfThick, section.y - ny * halfThick, shapeU, shapeV, color};
        } else {
            const float outer = halfThick + AA_SIZE;
            *out++ = {section.x + nx * outer, section.y + ny * outer, shapeU, shapeV, colorAA};
            *out++ = {section.x + nx * halfThick, section.y + ny * halfThick, shapeU, shapeV, color};
            *out++ = {section.x - nx * halfThick, section.y - ny * halfThick, shapeU, shapeV, color};
            *out++ = {section.x - nx * outer, section.y - ny * outer, shapeU, shapeV, colorAA};
        }
    }

    // 3 quads per segment (top fringe, core, bottom fringe) referencing the
    // shared per-point vertices of adjacent points.
    const size_t firstIndex = indices.size();
    indices.resize(firstIndex + (size_t)(sectionCount - 1) * 18u);
    uint16_t* idx = indices.data() + firstIndex;
    for (int i = 0; i < sectionCount - 1; i++) {
        const uint16_t p0 = firstIdx + (uint16_t)(i * 4);
        const uint16_t p1 = firstIdx + (uint16_t)((i + 1) * 4);
        const uint16_t quad[18] = {
            // Top AA fringe (outer+ → inner+)
            (uint16_t)(p0 + 0), (uint16_t)(p0 + 1), (uint16_t)(p1 + 1), (uint16_t)(p0 + 0), (uint16_t)(p1 + 1),
            (uint16_t)(p1 + 0),
            // Core band (inner+ → inner-)
            (uint16_t)(p0 + 1), (uint16_t)(p0 + 2), (uint16_t)(p1 + 2), (uint16_t)(p0 + 1), (uint16_t)(p1 + 2),
            (uint16_t)(p1 + 1),
            // Bottom AA fringe (inner- → outer-)
            (uint16_t)(p0 + 2), (uint16_t)(p0 + 3), (uint16_t)(p1 + 3), (uint16_t)(p0 + 2), (uint16_t)(p1 + 3),
            (uint16_t)(p1 + 2)};
        std::memcpy(idx, quad, sizeof(quad));
        idx += 18;
    }

    FlushBatch(shapesUseFontTexture);
}

void Renderer::DrawFrameTimeGraph(float x, float y, float width, float height, const float* frameTimes, int count,
                                  float minVal, float maxVal, uint32_t color, float scrollOffset) {
    if (!initialized || !frameTimes || count < 4)
        return;

    float range = maxVal - minVal;
    if (range < 0.001f)
        range = 33.33f;

    // Pre-compute screen positions into stack-allocated arrays.
    constexpr int kMaxPoints = 1024;
    if (count > kMaxPoints)
        count = kMaxPoints;

    // Interpolate between exact endpoints. Rounding the step made 180 samples
    // overrun narrow panels and then collapse onto the clamped right edge.
    const float edgeInset = (std::min)(2.0f, width * 0.25f);
    const float firstX = x + edgeInset;
    const float lastX = x + width - edgeInset;
    // The first and last samples are guards that sit outside the span; the
    // slots between them are what the panel shows.
    const int visibleSlots = count - 2;
    const float stepX = (lastX - firstX) / (float)visibleSlots;

    // A sub-slot shift is what makes the plot scroll at display rate rather
    // than jumping whenever a burst of samples lands. The guards keep the span
    // covered at both ends for every offset in [0,1).
    const float offset = (std::max)(0.0f, (std::min)(1.0f, scrollOffset));

    float xs[kMaxPoints], ys[kMaxPoints];
    const float invRange = 1.0f / range;

    for (int i = 0; i < count; i++) {
        float val = frameTimes[i];
        val = (std::max)(minVal, (std::min)(maxVal, val));
        xs[i] = lastX - ((float)(visibleSlots - i) + offset) * stepX;
        ys[i] = y + height - ((val - minVal) * invRange) * height;
    }

    // Skip leading zero-value samples (unfilled ring buffer at startup).
    int firstValid = 0;
    while (firstValid < count - 1 && frameTimes[firstValid] <= 0.0f)
        firstValid++;
    if (count - firstValid < 2)
        return;

    // Clip to the visible span so the curve fills it edge to edge at every
    // offset instead of ending short of it. Both boundary crossings are
    // interpolated, so nothing is drawn outside the panel and nothing is
    // missing inside it.
    float cxs[kMaxPoints], cys[kMaxPoints];
    int clipped = 0;
    for (int i = firstValid; i < count; i++) {
        const float px = xs[i];
        if (px < firstX) {
            // Carry the crossing forward; the next point inside decides it.
            if (i + 1 < count && xs[i + 1] > firstX) {
                const float t = (firstX - px) / (xs[i + 1] - px);
                cxs[clipped] = firstX;
                cys[clipped] = ys[i] + (ys[i + 1] - ys[i]) * t;
                clipped++;
            }
            continue;
        }
        if (px > lastX) {
            // At offset zero the last visible sample already sits exactly on the
            // edge; interpolating the guard would add a coincident point and a
            // zero-length segment for the join geometry to divide by.
            if (clipped > 0 && cxs[clipped - 1] < lastX) {
                const float prevX = cxs[clipped - 1];
                const float t = (lastX - prevX) / (px - prevX);
                cxs[clipped] = lastX;
                cys[clipped] = cys[clipped - 1] + (ys[i] - cys[clipped - 1]) * t;
                clipped++;
            }
            break;
        }
        cxs[clipped] = px;
        cys[clipped] = ys[i];
        clipped++;
    }
    if (clipped < 2)
        return;

    // Connected polyline with bounded miter/bevel joins + 1px AA fringe.
    // 0.75 logical pixels at every DPI (e.g. 100%->0.75px, 200%->1.5px physical = same visual size).
    const float lineThickness = 0.75f * dpiScale;
    DrawGraphPolyline(cxs, cys, clipped, color, lineThickness);
}

}  // namespace CustomOverlay

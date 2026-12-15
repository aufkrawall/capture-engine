/**
 * Custom Overlay Renderer
 *
 * Lightweight overlay rendering system to replace ImGui.
 * Provides a simple API for drawing text and basic shapes.
 *
 * Each graphics API (DX11, DX12, Vulkan, etc.) implements a backend
 * that converts draw commands to native rendering calls.
 */

#pragma once

#include <windows.h>
#include <cstdint>
#include <type_traits>
#include <vector>
#include "custom_font.h"

namespace CustomOverlay {

// Forward declarations
class RendererBackend;
class DX12Backend;

// Text alignment
enum class TextAlign { Left, Center, Right };

// Overlay position (matches ImGui positions)
enum class Position { TopLeft, TopRight, BottomLeft, BottomRight };

// Draw vertex for rendering
struct DrawVertex {
    float x, y;      // Position
    float u, v;      // Texture coords
    uint32_t color;  // ABGR color
};

// Draw command - batch of vertices to render
struct DrawCommand {
    uint32_t vertexOffset;
    uint32_t vertexCount;
    uint32_t indexOffset;
    uint32_t indexCount;
    bool useTexture;  // True for text, false for solid shapes
    // Added to every index: 16-bit indices address 65536 vertices, one chunk's worth. Zero except on a
    // backend that draws chunks (RendererBackend::DrawsVertexChunks).
    uint32_t baseVertex = 0;
};

// Render targets an overlay pass mirrors its draws into (RendererBackend::SetMirrorRenderTargets): one per held
// clean copy of the frame - the recording's and a screenshot's. Each API names a target its own way: D3D12 a CPU
// descriptor handle's ptr, D3D11 an ID3D11RenderTargetView*, D3D10 an ID3D10RenderTargetView*, D3D9 and D3D8 a
// render-target surface, OpenGL a framebuffer object name, Vulkan a VkFramebuffer of the overlay's render pass.
// Stored as 64 bits: a Vulkan non-dispatchable handle is 64 bits wide in a 32-bit process too.
struct MirrorTargets {
    static constexpr uint32_t kMax = 2;
    uint64_t targets[kMax] = {};
    uint32_t count = 0;

    bool Add(uint64_t target) {
        if (target == 0 || count >= kMax)
            return false;
        targets[count++] = target;
        return true;
    }
    // A pointer or an integral handle, without truncation on either side.
    template <typename Handle>
    bool AddHandle(Handle handle) {
        if constexpr (std::is_pointer_v<Handle>) {
            return Add(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle)));
        } else {
            return Add(static_cast<uint64_t>(handle));
        }
    }
    template <typename Handle>
    Handle HandleAt(uint32_t index) const {
        if constexpr (std::is_pointer_v<Handle>) {
            return reinterpret_cast<Handle>(static_cast<uintptr_t>(targets[index]));
        } else {
            return static_cast<Handle>(targets[index]);
        }
    }
    bool Empty() const {
        return count == 0;
    }
};

// The font the atlas is rasterized from. An empty face or one that is not installed falls back through
// ce::overlay_font::kDefaultFaces. A weight or size of 0 means automatic.
struct FontRequest {
    const char* face = nullptr;
    int weight = 0;
    float basePixelSize = 0.0f;
    float outlineThickness = 0.0f;  // Pixels at 100% scale; 0 makes an atlas without borders.
};

// Overlay renderer - main API
class Renderer {
public:
    Renderer();
    ~Renderer();

    // Initialize with a graphics backend
    bool Initialize(RendererBackend* backend, float dpiScale = 1.0f, const FontRequest& font = {});
    // Live-rebuilds the font atlas and uploads it to the active backend when scale or font settings change.
    // Returns true if unchanged or reloaded; false leaves the previous atlas intact.
    bool ReloadFont(float dpiScale, const FontRequest& font);
    void Shutdown();
    void SetSkipDeviceRelease(bool skip) {
        skipDeviceRelease = skip;
    }
    bool IsInitialized() const {
        return initialized;
    }

    // Frame lifecycle
    void BeginFrame(int viewportWidth, int viewportHeight);
    void EndFrame();
    bool RenderCachedFrame(int viewportWidth, int viewportHeight);
    // The geometry drawn after MarkTail is the part that changes every frame (the frame-time
    // graph): RewindToTail drops only that part and reopens the frame, so the rest is not rebuilt.
    void MarkTail();
    bool RewindToTail();

    // Text rendering
    void DrawText(float x, float y, const char* text, uint32_t color);
    void DrawTextWithShadow(float x, float y, const char* text, uint32_t color, uint32_t shadowColor,
                            float shadowOffset = 1.0f);
    // One of the atlas' sizes, over its border (FontRequest::outlineThickness); an outline color of 0 draws none.
    void DrawSizedText(float x, float y, const char* text, uint32_t color, TextSize size, uint32_t outlineColor = 0);

    // Calculate text size
    void CalcTextSize(const char* text, float* outWidth, float* outHeight) const;
    float TextWidth(const char* text, TextSize size) const;

    // Basic shapes
    void DrawRect(float x, float y, float w, float h, uint32_t color);
    void DrawRectFilled(float x, float y, float w, float h, uint32_t color);
    // With smoothed corners; the radius is limited to half the shorter side.
    void DrawRoundedRectFilled(float x, float y, float w, float h, float radius, uint32_t color);
    void DrawLine(float x0, float y0, float x1, float y1, uint32_t color, float thickness = 1.0f);

    // Frame time graph. `frameTimes` carries one guard sample past each edge of
    // the visible span, so `count - 2` slots are drawn and `scrollOffset` (in
    // slots, [0,1)) slides the plot smoothly between them without ever leaving
    // the span short of a curve.
    void DrawFrameTimeGraph(float x, float y, float width, float height, const float* frameTimes, int count,
                            float minVal, float maxVal, uint32_t color, float scrollOffset = 0.0f);

    // Debug
    void ValidateCommands();

    // Font access
    FontAtlas* GetFont() {
        return &fontAtlas;
    }
    float GetDpiScale() const {
        return dpiScale;
    }
    uint64_t GetFontAtlasGeneration() const {
        return fontAtlasGeneration;
    }
    int GetLineHeight() const {
        return fontAtlas.GetLineHeight();
    }
    const TextSizeMetrics& GetTextMetrics(TextSize size) const {
        return fontAtlas.GetMetrics(size);
    }

    // Bounding box of the geometry the last built frame emitted, in viewport
    // pixels. Legacy compatibility routes composite through a CPU round trip
    // and must move only the pixels the overlay can actually touch. False when
    // nothing was drawn.
    bool GetDrawBounds(float& minX, float& minY, float& maxX, float& maxY) const;

    // Get draw data for backend to render
    const std::vector<DrawVertex>& GetVertices() const {
        return vertices;
    }
    const std::vector<uint16_t>& GetIndices() const {
        return indices;
    }
    const std::vector<DrawCommand>& GetCommands() const {
        return commands;
    }

private:
    enum class Shape : uint8_t { Glyph, Outline };
    void AddTextQuads(float x, float y, const char* text, uint32_t color, TextSize size = TextSize::Base,
                      Shape shape = Shape::Glyph);
    void AddTextSolidQuads(float x, float y, const char* text, uint32_t color, TextSize size = TextSize::Base,
                           Shape shape = Shape::Glyph);
    void AddQuad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, uint32_t color);
    void FlushBatch(bool useTexture);
    // Whether 16-bit indices can address `count` more vertices, in a new chunk if the backend draws chunks.
    bool ReserveVertices(size_t count);
    // Renders a connected polyline with miter joins and AA fringe
    void DrawGraphPolyline(const float* xs, const float* ys, int count, uint32_t color, float thickness);

    bool BuildFontAtlas(FontAtlas& target, float scale, const FontRequest& font, const char* logTag);
    void ApplyActiveFontState(float scale, const FontRequest& font) {
        dpiScale = scale;
        activeFontFace = (font.face && font.face[0]) ? font.face : "";
        activeFontWeight = font.weight;
        activeFontBasePixels = font.basePixelSize;
        activeFontOutline = font.outlineThickness;
        ++fontAtlasGeneration;
        shapeU = shapesUseFontTexture ? fontAtlas.GetWhiteU() : 0.0f;
        shapeV = shapesUseFontTexture ? fontAtlas.GetWhiteV() : 0.0f;
    }
    bool MatchesActiveFont(float scale, const FontRequest& font) const {
        const char* face = (font.face && font.face[0]) ? font.face : "";
        return dpiScale == scale && activeFontFace == face && activeFontWeight == font.weight &&
               activeFontBasePixels == font.basePixelSize && activeFontOutline == font.outlineThickness;
    }

    FontAtlas fontAtlas;
    RendererBackend* backend = nullptr;

    std::vector<DrawVertex> vertices;
    std::vector<uint16_t> indices;
    std::vector<DrawCommand> commands;

    int viewportWidth = 0;
    int viewportHeight = 0;
    float dpiScale = 1.0f;
    std::string activeFontFace;
    int activeFontWeight = 0;
    float activeFontBasePixels = 0.0f;
    float activeFontOutline = 0.0f;
    uint64_t fontAtlasGeneration = 0;

    bool initialized = false;
    bool frameStarted = false;
    bool skipDeviceRelease = false;

    // What solid geometry samples: nothing, or the atlas' white block on a backend that draws it
    // through the font texture (RendererBackend::DrawsShapesWithFontTexture).
    bool shapesUseFontTexture = false;
    float shapeU = 0.0f;
    float shapeV = 0.0f;
    bool vertexChunks = false;
    uint32_t chunkBaseVertex = 0;

    // Track current batch starting offsets for correct command creation
    uint32_t currentBatchVertexOffset = 0;
    uint32_t currentBatchIndexOffset = 0;

    // MarkTail's sizes, and the last command as it was: the tail may have been merged into it.
    struct TailMark {
        bool valid = false;
        size_t vertices = 0;
        size_t indices = 0;
        size_t commands = 0;
        uint32_t chunkBaseVertex = 0;
        DrawCommand lastCommand = {};
    } tailMark;
    // The frame being built reopened the last one at the mark, so what precedes the mark is unchanged.
    bool rewoundToTail = false;
};

// Abstract backend interface - implement for each graphics API
class RendererBackend {
public:
    virtual ~RendererBackend() = default;

    // Initialize backend resources (create shaders, buffers, etc.)
    virtual bool Initialize(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) = 0;
    // Replaces the font atlas texture live on an initialized backend (no device/PSO rebuild).
    virtual bool UpdateFontTexture(int /*fontTextureWidth*/, int /*fontTextureHeight*/,
                                   const uint8_t* /*fontTextureData*/) {
        return false;
    }
    void SetFontAtlasGeneration(uint64_t generation) {
        fontAtlasGeneration = generation;
    }
    uint64_t GetFontAtlasGeneration() const {
        return fontAtlasGeneration;
    }
    virtual void Shutdown() = 0;

    // Set HDR rendering parameters (call before Render)
    // hdrMode: 0=SDR (UNORM), 1=scRGB/FP16, 2=HDR10/PQ, 3=SDR (sRGB render target)
    virtual void SetHDRParams(int mode, float paperWhite) {
        this->hdrMode = mode;
        this->paperWhiteNits = paperWhite;
    }

    // Render the accumulated draw commands
    virtual void OnDrawDataChanged() {}
    // The draw data differs from what the last Render received only behind its first vertices and
    // indices. A backend with geometry resident on the GPU can keep those and upload the rest.
    virtual void OnDrawDataTailChanged(uint32_t /*unchangedVertices*/, uint32_t /*unchangedIndices*/) {
        OnDrawDataChanged();
    }
    virtual void Render(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                        const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight) = 0;

    // Some backends prefer glyph coverage as solid geometry instead of font SRV sampling.
    virtual bool PreferSolidTextGeometry() const {
        return false;
    }

    // Whether the textured path reproduces a vertex color exactly where the atlas is opaque white.
    // Solid shapes then sample its white block and merge with the text into one draw call, instead of
    // alternating with it and changing the bound texture and its setup at each switch.
    virtual bool DrawsShapesWithFontTexture() const {
        return false;
    }

    // Whether Render honors DrawCommand::baseVertex, for geometry beyond 16-bit indices: only solid text gets
    // that large, so chunks hold solid geometry only. Anything else is dropped at the limit, with a log.
    virtual bool DrawsVertexChunks() const {
        return false;
    }

    // Explicit APIs can couple persistently mapped upload storage to the
    // command allocator whose completion was proved by the caller.
    virtual void SetNextUploadSlot(int) {}

    // Copies of the frame that must carry the overlay too - a clean capture taken before a third-party overlay
    // drew (third_party_capture_policy.h ShouldHoldCleanFrameForOwnOverlay). Every Render also draws into each of
    // them, right after its own target, with the same geometry, pipeline and viewport: no second layout pass and
    // no copy. The caller keeps them valid, of the overlay target's size and in the state its API draws into,
    // until it clears them again.
    virtual void SetMirrorRenderTargets(const MirrorTargets&) {}

    // API identity alone does not imply the texture renderer's concrete type.
    virtual DX12Backend* AsTextureDX12Backend() { return nullptr; }

    // The D3D11 backend draws into this render-target view (ID3D11RenderTargetView*), bound inside
    // the pipeline-state save and restore it does anyway; null leaves the bound target alone.
    virtual void SetExternalRenderTarget(void*) {}

    // Teardown leaves the backend's device objects unreleased (the device may already be gone).
    // Virtual for the same reason as AsTextureDX12Backend: the DX11 label proves no DX11Backend.
    virtual void SetSkipRelease(bool) {}

protected:
    int hdrMode = 0;
    float paperWhiteNits = 200.0f;
    uint64_t fontAtlasGeneration = 0;
};

// Predefined colors (matches common overlay colors)
namespace Colors {
constexpr uint32_t White = 0xFFFFFFFF;
constexpr uint32_t Black = 0xFF000000;
constexpr uint32_t Red = 0xFF0000FF;
constexpr uint32_t Green = 0xFF00FF00;
constexpr uint32_t Blue = 0xFFFF0000;
constexpr uint32_t Yellow = 0xFF00FFFF;
constexpr uint32_t Cyan = 0xFFFFFF00;
constexpr uint32_t Magenta = 0xFFFF00FF;
constexpr uint32_t Orange = 0xFF00A5FF;
constexpr uint32_t Gray = 0xFF808080;
constexpr uint32_t DarkGray = 0xFF404040;
constexpr uint32_t Transparent = 0x00000000;

// Semantic colors for overlay
constexpr uint32_t Background = 0xE0282828;  // Dark semi-transparent
constexpr uint32_t FPS = 0xFF00FF00;         // Bright green
constexpr uint32_t CPU = 0xFF00BFFF;         // DeepSkyBlue
constexpr uint32_t GPU = 0xFF32CD32;         // LimeGreen
constexpr uint32_t RAM = 0xFFB8860B;         // DarkGoldenrod
constexpr uint32_t VRAM = 0xFFFF8C00;        // DarkOrange

}  // namespace Colors

}  // namespace CustomOverlay

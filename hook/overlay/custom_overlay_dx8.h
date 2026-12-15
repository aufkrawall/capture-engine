/**
 * Custom Overlay - DX8 Backend
 *
 * Renders overlay using Direct3D 8.
 * Uses the fixed-function pipeline for compatibility with legacy titles.
 */

#pragma once

#include "common/overlay/custom_overlay.h"
#include "legacy_overlay_cache.h"

struct IDirect3DDevice8;
struct IDirect3DTexture8;
struct IDirect3DVertexBuffer8;
struct IDirect3DIndexBuffer8;
struct IDirect3DBaseTexture8;

namespace CustomOverlay {

constexpr size_t DX8_VERTEX_BUFFER_SIZE = 65536 * sizeof(float) * 8;
constexpr size_t DX8_INDEX_BUFFER_SIZE = 131072 * sizeof(uint16_t);

class DX8Backend : public RendererBackend {
public:
    DX8Backend(IDirect3DDevice8* device);
    virtual ~DX8Backend();

    bool Initialize(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    bool UpdateFontTexture(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    void Shutdown() override;
    void OnDrawDataChanged() override {
        geometryUpload.MarkDrawDataChanged();
    }
    void OnDrawDataTailChanged(uint32_t unchangedVertices, uint32_t unchangedIndices) override {
        geometryUpload.MarkTailChanged(unchangedVertices, unchangedIndices);
    }
    // Fixed-function MODULATE with an opaque white texel is the diffuse color.
    bool DrawsShapesWithFontTexture() const override {
        return true;
    }

    void Render(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight) override;

    // The clean copies that carry the overlay too: render-target surfaces of the back buffer's size, drawn with the
    // same geometry and state right after the back buffer.
    void SetMirrorRenderTargets(const MirrorTargets& targets) override {
        mirrorTargets = targets;
    }

private:
    bool ResizeVertexBuffer(size_t requiredBytes);
    bool ResizeIndexBuffer(size_t requiredBytes);

    IDirect3DDevice8* device = nullptr;
    IDirect3DTexture8* fontTexture = nullptr;
    IDirect3DVertexBuffer8* vertexBuffer = nullptr;
    IDirect3DIndexBuffer8* indexBuffer = nullptr;
    // A D3DSBT_ALL block, used only on a pure device (see Render).
    DWORD stateBlock = 0;
    bool pureDevice = false;
    MirrorTargets mirrorTargets;

    size_t vertexBufferSize = 0;
    size_t indexBufferSize = 0;

    IDirect3DBaseTexture8* lastTexture = nullptr;
    LegacyGeometryUploadState geometryUpload;
    LegacyVertexRing vertexRing;
    LegacyIndexUploadState indexUpload;
    // Where the uploaded frame's vertices are in the vertex buffer.
    LegacyFrameLayout frameLayout;
    bool initialized = false;
};

}  // namespace CustomOverlay

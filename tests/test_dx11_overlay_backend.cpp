#include <gtest/gtest.h>

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

#include "hook/overlay/custom_overlay_dx11.h"

// The D3D11 overlay backend on a real WARP device. It binds the overlay's target itself, inside its
// save and restore of the application's state: the D3D11 hook used to bind it first and restore only
// the first render target, unbinding the others. A cached frame draws the geometry the dynamic
// buffers still hold instead of writing it again (each Map is a call through DXUP's translation).
namespace {
using Microsoft::WRL::ComPtr;
using CustomOverlay::DrawCommand;
using CustomOverlay::DrawVertex;
using CustomOverlay::DX11Backend;

constexpr UINT kSize = 16;
constexpr uint32_t kRed = 0xFF0000FF;  // R8G8B8A8: R in the low byte

struct Target {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> view;
};

class DX11OverlayBackendTest : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                    &device_, nullptr, &context_),
                  S_OK);
        backend_ = std::make_unique<DX11Backend>(device_.Get(), context_.Get());
        const std::vector<uint8_t> font(4 * 4 * 4, 0xFF);
        ASSERT_TRUE(backend_->Initialize(4, 4, font.data()));
        // One solid red quad over the top-left 8x8 pixels.
        vertices_ = {{0, 0, 0, 0, kRed}, {8, 0, 0, 0, kRed}, {8, 8, 0, 0, kRed}, {0, 8, 0, 0, kRed}};
        indices_ = {0, 1, 2, 0, 2, 3};
        DrawCommand command = {};
        command.vertexCount = 4;
        command.indexCount = 6;
        command.useTexture = false;
        commands_ = {command};
    }
    void TearDown() override {
        if (backend_)
            backend_->Shutdown();
    }

    Target MakeTarget(DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) {
        Target target;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = kSize;
        desc.Height = kSize;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        EXPECT_EQ(device_->CreateTexture2D(&desc, nullptr, &target.texture), S_OK);
        EXPECT_EQ(device_->CreateRenderTargetView(target.texture.Get(), nullptr, &target.view), S_OK);
        const float clear[4] = {0, 0, 0, 0};
        context_->ClearRenderTargetView(target.view.Get(), clear);
        return target;
    }
    uint32_t Pixel(ID3D11Texture2D* texture, UINT x, UINT y) {
        D3D11_TEXTURE2D_DESC desc = {};
        texture->GetDesc(&desc);
        desc.BindFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &staging)))
            return 0xDEADBEEF;
        context_->CopyResource(staging.Get(), texture);
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return 0xDEADBEEF;
        const uint32_t value =
            *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch + x * 4);
        context_->Unmap(staging.Get(), 0);
        return value;
    }
    void Render() {
        backend_->Render(vertices_, indices_, commands_, kSize, kSize);
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    std::unique_ptr<DX11Backend> backend_;
    std::vector<DrawVertex> vertices_;
    std::vector<uint16_t> indices_;
    std::vector<DrawCommand> commands_;
};

TEST_F(DX11OverlayBackendTest, DrawsIntoItsTargetAndRestoresEveryApplicationBinding) {
    Target overlay = MakeTarget();
    Target game0 = MakeTarget();
    Target game1 = MakeTarget();
    D3D11_TEXTURE2D_DESC depthDesc = {};
    depthDesc.Width = kSize;
    depthDesc.Height = kSize;
    depthDesc.MipLevels = 1;
    depthDesc.ArraySize = 1;
    depthDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthDesc.SampleDesc.Count = 1;
    depthDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> depthView;
    ASSERT_EQ(device_->CreateTexture2D(&depthDesc, nullptr, &depth), S_OK);
    ASSERT_EQ(device_->CreateDepthStencilView(depth.Get(), nullptr, &depthView), S_OK);

    // The application's multiple-render-target binding and two viewports at Present.
    ID3D11RenderTargetView* gameViews[2] = {game0.view.Get(), game1.view.Get()};
    context_->OMSetRenderTargets(2, gameViews, depthView.Get());
    const D3D11_VIEWPORT gameViewports[2] = {{0, 0, 4, 4, 0, 1}, {4, 4, 4, 4, 0, 1}};
    context_->RSSetViewports(2, gameViewports);

    backend_->SetExternalRenderTarget(overlay.view.Get());
    Render();
    backend_->SetExternalRenderTarget(nullptr);

    EXPECT_EQ(Pixel(overlay.texture.Get(), 1, 1), kRed) << "the overlay draws into the target it was given";
    EXPECT_EQ(Pixel(overlay.texture.Get(), 12, 12), 0u);
    EXPECT_EQ(Pixel(game0.texture.Get(), 1, 1), 0u) << "not into the application's bound target";

    ID3D11RenderTargetView* bound[8] = {};
    ComPtr<ID3D11DepthStencilView> boundDepth;
    context_->OMGetRenderTargets(8, bound, &boundDepth);
    EXPECT_EQ(bound[0], game0.view.Get());
    EXPECT_EQ(bound[1], game1.view.Get()) << "the second render target survives the overlay";
    EXPECT_EQ(boundDepth.Get(), depthView.Get());
    for (ID3D11RenderTargetView* view : bound) {
        if (view)
            view->Release();
    }
    UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    context_->RSGetViewports(&viewportCount, viewports);
    ASSERT_EQ(viewportCount, 2u);
    EXPECT_EQ(viewports[1].TopLeftX, 4.0f);
    EXPECT_EQ(viewports[1].Width, 4.0f);
}

// Drawn through the font texture, a shape must look exactly as it does with the solid pixel shader.
TEST_F(DX11OverlayBackendTest, AShapeThroughTheAtlasMatchesTheSolidShaderExactly) {
    Target overlay = MakeTarget();
    DX11Backend atlasBackend(device_.Get(), context_.Get());
    CustomOverlay::Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&atlasBackend, 1.0f));
    atlasBackend.SetExternalRenderTarget(overlay.view.Get());
    backend_->SetExternalRenderTarget(overlay.view.Get());
    constexpr uint32_t kTranslucent = 0x80C06030;
    renderer.BeginFrame(kSize, kSize);
    renderer.DrawRectFilled(0, 0, 4, 4, kTranslucent);
    renderer.DrawText(0, 8, "A", 0xFFFFFFFF);
    renderer.EndFrame();
    ASSERT_EQ(renderer.GetCommands().size(), 1u) << "shapes and text in one draw call";
    ASSERT_TRUE(renderer.GetCommands().front().useTexture);

    // The same rectangle with the solid shader, beside it.
    for (size_t i = 0; i < vertices_.size(); ++i) {
        vertices_[i].x = (i == 1 || i == 2) ? 12.0f : 8.0f;
        vertices_[i].y = (i == 2 || i == 3) ? 4.0f : 0.0f;
        vertices_[i].color = kTranslucent;
    }
    backend_->OnDrawDataChanged();
    Render();
    backend_->SetExternalRenderTarget(nullptr);
    atlasBackend.SetExternalRenderTarget(nullptr);
    EXPECT_EQ(Pixel(overlay.texture.Get(), 2, 2), Pixel(overlay.texture.Get(), 10, 2));
    EXPECT_NE(Pixel(overlay.texture.Get(), 2, 2), 0u);
}

TEST_F(DX11OverlayBackendTest, ACachedFrameDrawsWithoutWritingItsBuffersAgain) {
    Target overlay = MakeTarget();
    backend_->SetExternalRenderTarget(overlay.view.Get());
    backend_->OnDrawDataChanged();
    Render();
    EXPECT_EQ(backend_->GetUploadCounts().geometryUploads, 1u);
    EXPECT_EQ(backend_->GetUploadCounts().constantUploads, 1u);

    // Cached frames: same geometry, same viewport and HDR parameters.
    for (int frame = 0; frame < 3; ++frame) {
        const float clear[4] = {0, 0, 0, 0};
        context_->ClearRenderTargetView(overlay.view.Get(), clear);
        Render();
        EXPECT_EQ(Pixel(overlay.texture.Get(), 1, 1), kRed) << "drawn from the retained buffers, frame " << frame;
    }
    EXPECT_EQ(backend_->GetUploadCounts().geometryUploads, 1u);
    EXPECT_EQ(backend_->GetUploadCounts().geometryReuses, 3u);
    EXPECT_EQ(backend_->GetUploadCounts().constantUploads, 1u);

    // A rebuilt frame and a changed HDR mode are written.
    for (DrawVertex& vertex : vertices_)
        vertex.x += 8;
    backend_->OnDrawDataChanged();
    backend_->SetHDRParams(1, 203.0f);
    const float clear[4] = {0, 0, 0, 0};
    context_->ClearRenderTargetView(overlay.view.Get(), clear);
    backend_->SetHDRParams(0, 203.0f);
    Render();
    EXPECT_EQ(backend_->GetUploadCounts().geometryUploads, 2u);
    EXPECT_EQ(backend_->GetUploadCounts().constantUploads, 2u) << "paper white changed from the default";
    EXPECT_EQ(Pixel(overlay.texture.Get(), 9, 1), kRed);
    EXPECT_EQ(Pixel(overlay.texture.Get(), 1, 1), 0u) << "the new geometry, not the old";
    backend_->SetExternalRenderTarget(nullptr);
}

// Rendering into an _UNORM_SRGB target applies the hardware linear-to-sRGB OETF
// on write. Mode 0 leaves sRGB vertex colors un-linearized (double-gamma washout);
// mode 3 linearizes in the pixel shader so both solid and textured draws land on
// the original sRGB code values.
TEST_F(DX11OverlayBackendTest, SrgbRenderTargetModePreservesSrgbOverlayColors) {
    Target srgbTarget = MakeTarget(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    // GPU green (0x76, 0xE0, 0x94) and VRAM orange (0xFF, 0xA3, 0x66) in R8G8B8A8.
    constexpr uint32_t kGpuGreen = 0xFF94E076;
    constexpr uint32_t kVramOrange = 0xFF66A3FF;
    auto channel = [](uint32_t rgba, int shift) { return static_cast<int>((rgba >> shift) & 0xFFu); };

    backend_->SetExternalRenderTarget(srgbTarget.view.Get());
    for (DrawVertex& vertex : vertices_)
        vertex.color = kGpuGreen;
    commands_[0].useTexture = false;
    backend_->OnDrawDataChanged();

    // Mode 0 (UNORM SDR) double-gamma-encodes mid-tone channels toward white.
    backend_->SetHDRParams(0, 203.0f);
    Render();
    const uint32_t washedOut = Pixel(srgbTarget.texture.Get(), 2, 2);
    EXPECT_GT(channel(washedOut, 0), channel(kGpuGreen, 0) + 40)
        << "hardware sRGB OETF on un-linearized sRGB should noticeably lift mid-tone red";

    // Mode 3 (SDR sRGB target) preserves exact sRGB code values for solid quads.
    const float clear[4] = {0, 0, 0, 0};
    context_->ClearRenderTargetView(srgbTarget.view.Get(), clear);
    backend_->SetHDRParams(3, 203.0f);
    Render();
    const uint32_t solidFixed = Pixel(srgbTarget.texture.Get(), 2, 2);
    EXPECT_NEAR(channel(solidFixed, 0), channel(kGpuGreen, 0), 1);
    EXPECT_NEAR(channel(solidFixed, 8), channel(kGpuGreen, 8), 1);
    EXPECT_NEAR(channel(solidFixed, 16), channel(kGpuGreen, 16), 1);
    EXPECT_EQ(channel(solidFixed, 24), 0xFF);

    // Textured shader (opaque font atlas) must match the same sRGB target contract.
    context_->ClearRenderTargetView(srgbTarget.view.Get(), clear);
    for (DrawVertex& vertex : vertices_)
        vertex.color = kVramOrange;
    commands_[0].useTexture = true;
    backend_->OnDrawDataChanged();
    Render();
    const uint32_t texturedFixed = Pixel(srgbTarget.texture.Get(), 2, 2);
    EXPECT_NEAR(channel(texturedFixed, 0), channel(kVramOrange, 0), 1);
    EXPECT_NEAR(channel(texturedFixed, 8), channel(kVramOrange, 8), 1);
    EXPECT_NEAR(channel(texturedFixed, 16), channel(kVramOrange, 16), 1);
    EXPECT_EQ(channel(texturedFixed, 24), 0xFF);

    backend_->SetExternalRenderTarget(nullptr);
}

}  // namespace

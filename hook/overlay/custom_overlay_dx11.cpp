/**
 * Custom Overlay - DX11 Backend Implementation
 *
 * Optimized version with:
 * - Persistent buffer mapping for reduced driver overhead
 * - Shader caching to avoid redundant state changes
 * - Minimal state save/restore
 */

#include "custom_overlay_dx11.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include "hook/runtime/hook_common.h"
#include "overlay_shader_bytecode.h"

namespace CustomOverlay {

DX11Backend::DX11Backend(ID3D11Device* dev, ID3D11DeviceContext* ctx) : device(dev), context(ctx) {}

DX11Backend::~DX11Backend() {
    if (skipDeviceRelease) {
        vertexShader.Detach();
        pixelShader.Detach();
        pixelShaderSolid.Detach();
        inputLayout.Detach();
        vertexBuffer.Detach();
        indexBuffer.Detach();
        constantBuffer.Detach();
        fontTexture.Detach();
        fontTextureSRV.Detach();
        sampler.Detach();
        blendState.Detach();
        rasterState.Detach();
        depthState.Detach();
        device = nullptr;
        context = nullptr;
        initialized = false;
        return;
    }
    Shutdown();
}

bool DX11Backend::UpdateFontTexture(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) {
    if (!initialized || !device || fontTextureWidth <= 0 || fontTextureHeight <= 0 || !fontTextureData)
        return false;

    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = fontTextureWidth;
    texDesc.Height = fontTextureHeight;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData = {};
    initData.pSysMem = fontTextureData;
    initData.SysMemPitch = fontTextureWidth * 4;

    ComPtr<ID3D11Texture2D> nextTexture;
    HRESULT hr = device->CreateTexture2D(&texDesc, &initData, &nextTexture);
    if (FAILED(hr))
        return false;

    ComPtr<ID3D11ShaderResourceView> nextSrv;
    hr = device->CreateShaderResourceView(nextTexture.Get(), nullptr, &nextSrv);
    if (FAILED(hr))
        return false;

    fontTexture = std::move(nextTexture);
    fontTextureSRV = std::move(nextSrv);
    return true;
}

bool DX11Backend::Initialize(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) {
    if (initialized || !device || !context)
        return false;

    // Create font texture
    D3D11_TEXTURE2D_DESC texDesc = {};
    texDesc.Width = fontTextureWidth;
    texDesc.Height = fontTextureHeight;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_DEFAULT;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData = {};
    initData.pSysMem = fontTextureData;
    initData.SysMemPitch = fontTextureWidth * 4;

    HRESULT hr = device->CreateTexture2D(&texDesc, &initData, &fontTexture);
    if (FAILED(hr))
        return false;

    hr = device->CreateShaderResourceView(fontTexture.Get(), nullptr, &fontTextureSRV);
    if (FAILED(hr))
        return false;

    if (!CreateShaders())
        return false;
    if (!CreateBuffers())
        return false;
    if (!CreateStates())
        return false;

    initialized = true;
    return true;
}

void DX11Backend::Shutdown() {
    if (!initialized)
        return;

    // Unmap persistent buffers
    if (vertexBufferPtr) {
        vertexBufferPtr = nullptr;
    }
    if (indexBufferPtr) {
        indexBufferPtr = nullptr;
    }

    vertexShader.Reset();
    pixelShader.Reset();
    pixelShaderSolid.Reset();
    inputLayout.Reset();
    vertexBuffer.Reset();
    indexBuffer.Reset();
    constantBuffer.Reset();
    fontTexture.Reset();
    fontTextureSRV.Reset();
    sampler.Reset();
    blendState.Reset();
    rasterState.Reset();
    depthState.Reset();

    context = nullptr;
    device = nullptr;
    renderTarget = nullptr;
    drawDataDirty = true;
    constantsValid = false;

    initialized = false;
}

bool DX11Backend::CreateShaders() {
    HRESULT hr = device->CreateVertexShader(g_VS_4_0, sizeof(g_VS_4_0), nullptr, &vertexShader);
    if (FAILED(hr))
        return false;

    hr = device->CreatePixelShader(g_PS_Textured_4_0, sizeof(g_PS_Textured_4_0), nullptr, &pixelShader);
    if (FAILED(hr))
        return false;

    hr = device->CreatePixelShader(g_PS_Solid_4_0, sizeof(g_PS_Solid_4_0), nullptr, &pixelShaderSolid);
    if (FAILED(hr))
        return false;

    D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };

    hr = device->CreateInputLayout(layout, 3, g_VS_4_0, sizeof(g_VS_4_0), &inputLayout);
    if (FAILED(hr))
        return false;

    return true;
}

bool DX11Backend::CreateBuffers() {
    // Constant buffer for viewport size
    D3D11_BUFFER_DESC cbDesc = {};
    cbDesc.ByteWidth = 16;
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT hr = device->CreateBuffer(&cbDesc, nullptr, &constantBuffer);
    if (FAILED(hr))
        return false;

    // Vertex buffer with dynamic usage for mapping
    vertexBufferSize = DX11_VERTEX_BUFFER_SIZE;
    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = (UINT)vertexBufferSize;
    vbDesc.Usage = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = device->CreateBuffer(&vbDesc, nullptr, &vertexBuffer);
    if (FAILED(hr))
        return false;

    // Index buffer with dynamic usage for mapping
    indexBufferSize = DX11_INDEX_BUFFER_SIZE;
    D3D11_BUFFER_DESC ibDesc = {};
    ibDesc.ByteWidth = (UINT)indexBufferSize;
    ibDesc.Usage = D3D11_USAGE_DYNAMIC;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    ibDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = device->CreateBuffer(&ibDesc, nullptr, &indexBuffer);
    if (FAILED(hr))
        return false;

    return true;
}

bool DX11Backend::CreateStates() {
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_SAMPLER_DESC sampDesc = {};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;

    HRESULT hr = device->CreateSamplerState(&sampDesc, &sampler);
    if (FAILED(hr))
        return false;

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_BLEND_DESC blendDesc = {};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    hr = device->CreateBlendState(&blendDesc, &blendState);
    if (FAILED(hr))
        return false;

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_RASTERIZER_DESC rasterDesc = {};
    rasterDesc.FillMode = D3D11_FILL_SOLID;
    rasterDesc.CullMode = D3D11_CULL_NONE;
    rasterDesc.ScissorEnable = FALSE;
    rasterDesc.DepthClipEnable = TRUE;

    hr = device->CreateRasterizerState(&rasterDesc, &rasterState);
    if (FAILED(hr))
        return false;

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_DEPTH_STENCIL_DESC depthDesc = {};
    depthDesc.DepthEnable = FALSE;
    depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;

    hr = device->CreateDepthStencilState(&depthDesc, &depthState);
    if (FAILED(hr))
        return false;

    return true;
}

bool DX11Backend::ResizeVertexBuffer(size_t requiredBytes) {
    if (!device)
        return false;

    size_t newSize = vertexBufferSize * 2;
    while (newSize < requiredBytes)
        newSize *= 2;

    D3D11_BUFFER_DESC vbDesc = {};
    vbDesc.ByteWidth = (UINT)newSize;
    vbDesc.Usage = D3D11_USAGE_DYNAMIC;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    ComPtr<ID3D11Buffer> newBuffer;
    HRESULT hr = device->CreateBuffer(&vbDesc, nullptr, &newBuffer);
    if (FAILED(hr))
        return false;

    vertexBuffer = std::move(newBuffer);
    vertexBufferSize = newSize;

    return true;
}

bool DX11Backend::ResizeIndexBuffer(size_t requiredBytes) {
    if (!device)
        return false;

    size_t newSize = indexBufferSize * 2;
    while (newSize < requiredBytes)
        newSize *= 2;

    D3D11_BUFFER_DESC ibDesc = {};
    ibDesc.ByteWidth = (UINT)newSize;
    ibDesc.Usage = D3D11_USAGE_DYNAMIC;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    ibDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    ComPtr<ID3D11Buffer> newBuffer;
    HRESULT hr = device->CreateBuffer(&ibDesc, nullptr, &newBuffer);
    if (FAILED(hr))
        return false;

    indexBuffer = std::move(newBuffer);
    indexBufferSize = newSize;

    return true;
}

void DX11Backend::Render(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                         const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight) {
    if (!initialized || !device || !context || vertices.empty() || commands.empty())
        return;

    // Resize buffers if needed
    size_t vbSize = vertices.size() * sizeof(DrawVertex);
    if (vbSize > vertexBufferSize) {
        if (!ResizeVertexBuffer(vbSize))
            return;
        drawDataDirty = true;
    }

    size_t ibSize = indices.size() * sizeof(uint16_t);
    if (ibSize > indexBufferSize) {
        if (!ResizeIndexBuffer(ibSize))
            return;
        drawDataDirty = true;
    }

    // Only a rebuilt frame writes the geometry (with DISCARD); a cached one draws what the dynamic
    // buffers already hold. Under a translation layer every Map is a call through it.
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = S_OK;
    if (drawDataDirty) {
        bool written = false;
        hr = context->Map(vertexBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        if (SUCCEEDED(hr)) {
            memcpy(mapped.pData, vertices.data(), vbSize);
            context->Unmap(vertexBuffer.Get(), 0);
            hr = context->Map(indexBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
            if (SUCCEEDED(hr)) {
                memcpy(mapped.pData, indices.data(), ibSize);
                context->Unmap(indexBuffer.Get(), 0);
                written = true;
            }
        }
        // A failed write is retried next frame instead of drawing stale geometry as current.
        drawDataDirty = !written;
        ++uploadCounts.geometryUploads;
    } else {
        ++uploadCounts.geometryReuses;
    }

    // The constant buffer (viewport and HDR parameters) only when they change.
    const float constants[4] = {(float)viewportWidth, (float)viewportHeight, (float)hdrMode, paperWhiteNits};
    if (!constantsValid || !std::equal(std::begin(constants), std::end(constants), lastConstants)) {
        hr = context->Map(constantBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
        constantsValid = SUCCEEDED(hr);
        if (constantsValid) {
            std::memcpy(mapped.pData, constants, sizeof(constants));
            context->Unmap(constantBuffer.Get(), 0);
            std::memcpy(lastConstants, constants, sizeof(constants));
            ++uploadCounts.constantUploads;
        }
    }

    // Save full pipeline state
    ID3D11RasterizerState* oldRasterState = nullptr;
    ID3D11BlendState* oldBlendState = nullptr;
    ID3D11DepthStencilState* oldDepthState = nullptr;
    FLOAT oldBlendFactor[4];
    UINT oldSampleMask, oldStencilRef;
    context->RSGetState(&oldRasterState);
    context->OMGetBlendState(&oldBlendState, oldBlendFactor, &oldSampleMask);
    context->OMGetDepthStencilState(&oldDepthState, &oldStencilRef);

    // Save render targets and depth stencil - must be restored to avoid
    // corrupting the game's output merger state after overlay rendering.
    static constexpr UINT kMaxRTVs = 8;
    ID3D11RenderTargetView* oldRTVs[kMaxRTVs] = {};
    ID3D11DepthStencilView* oldDSV = nullptr;
    context->OMGetRenderTargets(kMaxRTVs, oldRTVs, &oldDSV);

    // Save shaders
    ID3D11VertexShader* oldVS = nullptr;
    ID3D11PixelShader* oldPS = nullptr;
    context->VSGetShader(&oldVS, nullptr, nullptr);
    context->PSGetShader(&oldPS, nullptr, nullptr);
    // A geometry or tessellation shader the application left bound would run
    // on the overlay's triangles (garbled or missing overlay); bind none for
    // the draw and put the application's back afterwards.
    ID3D11GeometryShader* oldGS = nullptr;
    ID3D11HullShader* oldHS = nullptr;
    ID3D11DomainShader* oldDS = nullptr;
    context->GSGetShader(&oldGS, nullptr, nullptr);
    context->HSGetShader(&oldHS, nullptr, nullptr);
    context->DSGetShader(&oldDS, nullptr, nullptr);

    // Save IA state
    ID3D11InputLayout* oldInputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY oldTopology;
    ID3D11Buffer* oldVB = nullptr;
    UINT oldVBStride = 0, oldVBOffset = 0;
    ID3D11Buffer* oldIB = nullptr;
    DXGI_FORMAT oldIBFormat = DXGI_FORMAT_UNKNOWN;
    UINT oldIBOffset = 0;
    context->IAGetInputLayout(&oldInputLayout);
    context->IAGetPrimitiveTopology(&oldTopology);
    context->IAGetVertexBuffers(0, 1, &oldVB, &oldVBStride, &oldVBOffset);
    context->IAGetIndexBuffer(&oldIB, &oldIBFormat, &oldIBOffset);

    // Save VS constant buffer and PS resources
    ID3D11Buffer* oldVSCB = nullptr;
    ID3D11Buffer* oldPSCB = nullptr;
    ID3D11ShaderResourceView* oldPSSRV = nullptr;
    ID3D11SamplerState* oldPSSampler = nullptr;
    context->VSGetConstantBuffers(0, 1, &oldVSCB);
    context->PSGetConstantBuffers(0, 1, &oldPSCB);
    context->PSGetShaderResources(0, 1, &oldPSSRV);
    context->PSGetSamplers(0, 1, &oldPSSampler);

    // Save every bound viewport (multi-viewport renderers bind more than one).
    UINT oldNumViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT oldViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    context->RSGetViewports(&oldNumViewports, oldViewports);

    // Set state. The overlay's target is bound here, inside the save above, so every render target
    // and viewport the application had bound is restored, not only the first.
    if (renderTarget)
        context->OMSetRenderTargets(1, &renderTarget, nullptr);
    float blendFactor[4] = {0, 0, 0, 0};
    context->RSSetState(rasterState.Get());
    context->OMSetBlendState(blendState.Get(), blendFactor, 0xFFFFFFFF);
    context->OMSetDepthStencilState(depthState.Get(), 0);
    context->VSSetShader(vertexShader.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->VSSetConstantBuffers(0, 1, constantBuffer.GetAddressOf());
    context->PSSetConstantBuffers(0, 1, constantBuffer.GetAddressOf());
    context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    context->PSSetShaderResources(0, 1, fontTextureSRV.GetAddressOf());
    context->IASetInputLayout(inputLayout.Get());

    UINT stride = sizeof(DrawVertex);
    UINT offset = 0;
    context->IASetVertexBuffers(0, 1, vertexBuffer.GetAddressOf(), &stride, &offset);
    context->IASetIndexBuffer(indexBuffer.Get(), DXGI_FORMAT_R16_UINT, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Set viewport
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)viewportWidth;
    vp.Height = (float)viewportHeight;
    vp.MaxDepth = 1.0f;
    context->RSSetViewports(1, &vp);

    // Draw with shader caching
    lastPixelShader = nullptr;
    const auto drawCommands = [&]() {
        for (const auto& cmd : commands) {
            ID3D11PixelShader* targetPS = cmd.useTexture ? pixelShader.Get() : pixelShaderSolid.Get();

            // Only switch shader if different from last
            if (targetPS != lastPixelShader) {
                context->PSSetShader(targetPS, nullptr, 0);
                lastPixelShader = targetPS;
            }

            context->DrawIndexed(cmd.indexCount, cmd.indexOffset, 0);
        }
    };
    drawCommands();
    // The clean copies that carry the overlay too (RendererBackend::SetMirrorRenderTargets): the same geometry and
    // state, one render-target bind and the same draws each. The restore below rebinds the application's targets.
    for (uint32_t i = 0; i < mirrorTargets.count; ++i) {
        ID3D11RenderTargetView* mirror = mirrorTargets.HandleAt<ID3D11RenderTargetView*>(i);
        context->OMSetRenderTargets(1, &mirror, nullptr);
        drawCommands();
    }

    // Restore full pipeline state and release raw pointers
    context->RSSetState(oldRasterState);
    context->OMSetBlendState(oldBlendState, oldBlendFactor, oldSampleMask);
    context->OMSetDepthStencilState(oldDepthState, oldStencilRef);
    context->OMSetRenderTargets(kMaxRTVs, oldRTVs, oldDSV);
    context->VSSetShader(oldVS, nullptr, 0);
    context->PSSetShader(oldPS, nullptr, 0);
    context->GSSetShader(oldGS, nullptr, 0);
    context->HSSetShader(oldHS, nullptr, 0);
    context->DSSetShader(oldDS, nullptr, 0);
    context->IASetInputLayout(oldInputLayout);
    context->IASetPrimitiveTopology(oldTopology);
    context->IASetVertexBuffers(0, 1, &oldVB, &oldVBStride, &oldVBOffset);
    context->IASetIndexBuffer(oldIB, oldIBFormat, oldIBOffset);
    context->VSSetConstantBuffers(0, 1, &oldVSCB);
    context->PSSetConstantBuffers(0, 1, &oldPSCB);
    context->PSSetShaderResources(0, 1, &oldPSSRV);
    context->PSSetSamplers(0, 1, &oldPSSampler);
    if (oldNumViewports > 0) {
        context->RSSetViewports(oldNumViewports, oldViewports);
    }

    // Release saved state references
    if (oldRasterState)
        oldRasterState->Release();
    if (oldBlendState)
        oldBlendState->Release();
    if (oldDepthState)
        oldDepthState->Release();
    if (oldVS)
        oldVS->Release();
    if (oldPS)
        oldPS->Release();
    if (oldGS)
        oldGS->Release();
    if (oldHS)
        oldHS->Release();
    if (oldDS)
        oldDS->Release();
    if (oldInputLayout)
        oldInputLayout->Release();
    if (oldVB)
        oldVB->Release();
    if (oldIB)
        oldIB->Release();
    if (oldVSCB)
        oldVSCB->Release();
    if (oldPSCB)
        oldPSCB->Release();
    if (oldPSSRV)
        oldPSSRV->Release();
    if (oldPSSampler)
        oldPSSampler->Release();

    // Release saved render targets and depth stencil
    for (auto* rtv : oldRTVs) {
        if (rtv)
            rtv->Release();
    }
    if (oldDSV)
        oldDSV->Release();

    frameCounter++;
}

}  // namespace CustomOverlay

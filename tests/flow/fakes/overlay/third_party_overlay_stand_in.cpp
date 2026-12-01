// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A module named like a third-party overlay's hook (RivaTuner's RTSSHooks64.dll). Loaded alone it does nothing: the
// loader reports its load to the flow hook, which must report the overlay by name at the end of the scenario.
#include <windows.h>

#include <d3d11.h>
#include <d3d12.h>

// The overlay's own submission, called from this module's code the way RTSS submits its OSD inside Present: the
// immediate caller CE's ExecuteCommandLists detour sees is this module (FlowQueueDispatch).
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) void CEFakeOverlay_SubmitOwnList(
    ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    if (queue && list)
        queue->ExecuteCommandLists(1, &list);
}

// RTSS's D3D12 OSD path: a D3D11On12 device on the game's queue, one clear and a flush. d3d11on12.dll creates and
// submits the D3D12 command lists; this module only appears further up the stack.
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) bool CEFakeOverlay_DrawThroughD3D11On12(
    ID3D12Device* device, ID3D12CommandQueue* queue) {
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT,
                                      ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
    const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const auto create = d3d11 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d11, "D3D11On12CreateDevice")) : nullptr;
    if (!device || !queue || !create)
        return false;
    IUnknown* queues[] = {queue};
    ID3D11Device* device11 = nullptr;
    ID3D11DeviceContext* context = nullptr;
    const HRESULT hr = create(device, 0, nullptr, 0, queues, 1, 0, &device11, &context, nullptr);
    if (FAILED(hr) || !device11 || !context)
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 16;
    desc.Height = 16;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* texture = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    bool drawn = false;
    if (SUCCEEDED(device11->CreateTexture2D(&desc, nullptr, &texture)) &&
        SUCCEEDED(device11->CreateRenderTargetView(texture, nullptr, &rtv))) {
        const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        context->ClearRenderTargetView(rtv, magenta);
        context->Flush();
        drawn = true;
    }
    if (rtv)
        rtv->Release();
    if (texture)
        texture->Release();
    context->ClearState();
    context->Flush();
    context->Release();
    device11->Release();
    return drawn;
}

BOOL WINAPI DllMain(HINSTANCE /*module*/, DWORD /*reason*/, LPVOID /*reserved*/) {
    return TRUE;
}

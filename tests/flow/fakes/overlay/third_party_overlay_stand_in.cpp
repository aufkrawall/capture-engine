// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A module named like a third-party overlay's hook (RivaTuner's RTSSHooks64.dll). Loaded alone it does nothing: the
// loader reports its load to the flow hook, which must report the overlay by name at the end of the scenario.
#include <windows.h>

#include <d3d11_1.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstring>

#include "tests/flow/fakes/fake_clock.h"
#include "tests/flow/fakes/present_queue_tag.h"

// The overlay's own submission, called from this module's code the way RTSS submits its OSD inside Present: the
// immediate caller CE's ExecuteCommandLists detour sees is this module (FlowQueueDispatch).
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) void CEFakeOverlay_SubmitOwnList(
    ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    if (queue && list)
        queue->ExecuteCommandLists(1, &list);
}

// RTSS's D3D12 OSD path: a D3D11On12 device on the game's queue, one clear and a flush. d3d11on12.dll creates and
// submits the D3D12 command lists; this module only appears further up the stack.
// A list this module creates for its own drawing, as an overlay creates its OSD's lists.
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) HRESULT CEFakeOverlay_CreateOwnList(
    ID3D12Device* device, ID3D12CommandAllocator* allocator, ID3D12GraphicsCommandList** list) {
    return device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(list));
}

// The application's submission forwarded by this module, as RTSS's ExecuteCommandLists hook forwards it once RTSS is
// injected into a running game: it hooks the code behind CE's entry patch, so CE's detour sees this module as the
// immediate caller of the game's own lists while its entry stays intact (20261203_000959).
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) void
CEFakeOverlay_ForwardExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    queue->ExecuteCommandLists(count, lists);
}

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

// RTSS and Steam hook swap-chain creation and forward the game's call: DXGI then creates the chain's own D3D12 objects
// - its present command lists among them - with this module further up the stack. Those lists are DXGI's, submitted by
// DXGI inside every Present, never the overlay's draw.
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) HRESULT
CEFakeOverlay_ForwardCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* queue, HWND window,
                                            const DXGI_SWAP_CHAIN_DESC1* desc, IDXGISwapChain1** swapchain) {
    return factory->CreateSwapChainForHwnd(queue, window, desc, nullptr, nullptr, swapchain);
}

// RTSS's OSD inside its Present hook: a box drawn into the back buffer about to be presented, then the original
// Present, with CE's body hook below this module's entry patch. Natively the box comes from this module's own D3D12
// command list on the presenting swap chain's own queue (fakes/present_queue_tag.h) - a frame generation runtime's
// present queue under FG; through D3D11On12 (RTSS's D3D12 route) from a D3D11On12 device that
// wraps the back buffer, so d3d11on12.dll creates and submits the lists. Both are the overlay's pixels, never the
// game's.
namespace {
using EntryWriter = bool (*)(void*, const void*, const void*, size_t);

constexpr D3D12_RECT kOsdBox = {24, 24, 56, 40};

struct OsdPresent {
    void* target = nullptr;
    EntryWriter write = nullptr;
    unsigned char saved[14]{};
    unsigned char patch[14]{};
    bool throughD3D11On12 = false;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    // The list's last submission, waited on before the allocator is reused.
    ID3D12Fence* fence = nullptr;
    uint64_t fenceValue = 0;
    ID3D11Device* device11 = nullptr;
    ID3D11DeviceContext1* context11 = nullptr;
    ID3D11On12Device* on12 = nullptr;
    uint32_t draws = 0;
    // Virtual time the OSD spends between its submission and forwarding the Present (CEFakeOverlay_SetOsdCost).
    int64_t costMicroseconds = 0;
};
OsdPresent g_osd;

template <typename T>
void ReleaseInto(T*& object) {
    if (object)
        object->Release();
    object = nullptr;
}

void ReleaseOsd() {
    // The last OSD list may still run: its allocator goes once the GPU is past it.
    if (g_osd.fence && g_osd.fence->GetCompletedValue() < g_osd.fenceValue)
        g_osd.fence->SetEventOnCompletion(g_osd.fenceValue, nullptr);
    ReleaseInto(g_osd.on12);
    ReleaseInto(g_osd.context11);
    ReleaseInto(g_osd.device11);
    ReleaseInto(g_osd.rtvHeap);
    ReleaseInto(g_osd.fence);
    g_osd.fenceValue = 0;
    ReleaseInto(g_osd.list);
    ReleaseInto(g_osd.allocator);
    ReleaseInto(g_osd.device);
    ReleaseInto(g_osd.queue);
}

__attribute__((noinline, disable_tail_calls)) bool DrawNativeOsd(ID3D12Resource* backBuffer,
                                                                 ID3D12CommandQueue* queue) {
    if (g_osd.fence->GetCompletedValue() < g_osd.fenceValue &&
        FAILED(g_osd.fence->SetEventOnCompletion(g_osd.fenceValue, nullptr)))
        return false;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_osd.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g_osd.device->CreateRenderTargetView(backBuffer, nullptr, rtv);
    if (FAILED(g_osd.allocator->Reset()) || FAILED(g_osd.list->Reset(g_osd.allocator, nullptr)))
        return false;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = backBuffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_osd.list->ResourceBarrier(1, &barrier);
    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
    g_osd.list->ClearRenderTargetView(rtv, magenta, 1, &kOsdBox);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g_osd.list->ResourceBarrier(1, &barrier);
    if (FAILED(g_osd.list->Close()))
        return false;
    ID3D12CommandList* lists[] = {g_osd.list};
    queue->ExecuteCommandLists(1, lists);
    return SUCCEEDED(queue->Signal(g_osd.fence, ++g_osd.fenceValue));
}

__attribute__((noinline, disable_tail_calls)) bool DrawD3D11On12Osd(ID3D12Resource* backBuffer) {
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* wrapped = nullptr;
    if (FAILED(g_osd.on12->CreateWrappedResource(backBuffer, &flags, D3D12_RESOURCE_STATE_PRESENT,
                                                 D3D12_RESOURCE_STATE_PRESENT, IID_PPV_ARGS(&wrapped))))
        return false;
    ID3D11RenderTargetView* rtv = nullptr;
    bool drawn = false;
    ID3D11Resource* resources[] = {wrapped};
    if (SUCCEEDED(g_osd.device11->CreateRenderTargetView(wrapped, nullptr, &rtv))) {
        g_osd.on12->AcquireWrappedResources(resources, 1);
        const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        g_osd.context11->ClearView(rtv, magenta, &kOsdBox, 1);
        g_osd.on12->ReleaseWrappedResources(resources, 1);
        drawn = true;
    }
    if (rtv)
        rtv->Release();
    wrapped->Release();
    g_osd.context11->Flush();
    return drawn;
}

__attribute__((noinline, disable_tail_calls)) bool DrawOsd(IDXGISwapChain* chain) {
    IDXGISwapChain3* chain3 = nullptr;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))))
        return false;
    ID3D12Resource* backBuffer = nullptr;
    const HRESULT hr = chain3->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer));
    chain3->Release();
    if (FAILED(hr))
        return false;
    // The queue the chain presents on - a back buffer may only be written there - as its creation recorded it; the
    // game's own chain presents on the game's queue.
    ID3D12CommandQueue* presentQueue = ce::flow::fake::TaggedPresentQueue(chain);
    if (!presentQueue) {
        presentQueue = g_osd.queue;
        presentQueue->AddRef();
    }
    const bool drawn =
        g_osd.throughD3D11On12 ? DrawD3D11On12Osd(backBuffer) : DrawNativeOsd(backBuffer, presentQueue);
    presentQueue->Release();
    backBuffer->Release();
    return drawn;
}

HRESULT STDMETHODCALLTYPE OsdPresentHook(IDXGISwapChain* chain, UINT interval, UINT flags) {
    if (DrawOsd(chain))
        ++g_osd.draws;
    ce::flow::fake::AdvanceClock(g_osd.costMicroseconds);
    if (!g_osd.write(g_osd.target, g_osd.patch, g_osd.saved, sizeof(g_osd.saved)))
        return E_FAIL;
    const auto original = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT)>(g_osd.target);
    const HRESULT result = original(chain, interval, flags);
    return g_osd.write(g_osd.target, g_osd.saved, g_osd.patch, sizeof(g_osd.saved)) ? result : E_FAIL;
}

__attribute__((noinline, disable_tail_calls)) bool CreateOsdRenderer(ID3D12CommandQueue* queue,
                                                                     bool throughD3D11On12) {
    g_osd.throughD3D11On12 = throughD3D11On12;
    g_osd.queue = queue;
    queue->AddRef();
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g_osd.device))))
        return false;
    if (!throughD3D11On12) {
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.NumDescriptors = 1;
        return SUCCEEDED(g_osd.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&g_osd.rtvHeap))) &&
               SUCCEEDED(g_osd.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                              IID_PPV_ARGS(&g_osd.allocator))) &&
               SUCCEEDED(g_osd.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_osd.allocator,
                                                         nullptr, IID_PPV_ARGS(&g_osd.list))) &&
               SUCCEEDED(g_osd.list->Close()) &&
               SUCCEEDED(g_osd.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_osd.fence)));
    }
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT,
                                      ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
    const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const auto create = d3d11 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d11, "D3D11On12CreateDevice")) : nullptr;
    IUnknown* queues[] = {queue};
    ID3D11DeviceContext* context = nullptr;
    if (!create || FAILED(create(g_osd.device, 0, nullptr, 0, queues, 1, 0, &g_osd.device11, &context, nullptr)))
        return false;
    const HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&g_osd.context11));
    context->Release();
    return SUCCEEDED(hr) && SUCCEEDED(g_osd.device11->QueryInterface(IID_PPV_ARGS(&g_osd.on12)));
}
}  // namespace

// Patches `target` (the swap chain's Present entry, written through the host's ownership-checked writer) so every
// Present first draws the OSD on `queue`.
extern "C" __declspec(dllexport) bool CEFakeOverlay_InstallOsdPresent(void* target, EntryWriter writer,
                                                                      ID3D12CommandQueue* queue,
                                                                      bool throughD3D11On12) {
    if (!target || !writer || !queue || g_osd.target)
        return false;
    if (!CreateOsdRenderer(queue, throughD3D11On12)) {
        ReleaseOsd();
        return false;
    }
    std::memcpy(g_osd.saved, target, sizeof(g_osd.saved));
    const unsigned char header[] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(g_osd.patch, header, sizeof(header));
    void* handler = reinterpret_cast<void*>(&OsdPresentHook);
    std::memcpy(g_osd.patch + sizeof(header), static_cast<const void*>(&handler), sizeof(handler));
    g_osd.write = writer;
    g_osd.draws = 0;
    if (writer(target, g_osd.saved, g_osd.patch, sizeof(g_osd.saved))) {
        g_osd.target = target;
        return true;
    }
    ReleaseOsd();
    return false;
}

extern "C" __declspec(dllexport) bool CEFakeOverlay_RemoveOsdPresent() {
    if (!g_osd.target || !g_osd.write(g_osd.target, g_osd.patch, g_osd.saved, sizeof(g_osd.saved)))
        return false;
    g_osd.target = nullptr;
    ReleaseOsd();
    return true;
}

extern "C" __declspec(dllexport) uint32_t CEFakeOverlay_OsdDraws() {
    return g_osd.draws;
}

// The time the OSD takes from its submission to forwarding the Present, on the scenario's virtual clock: RTSS's
// D3D11On12 OSD took about 3.5 ms of a 5.2 ms frame in Strange Brigade (20261202_152459).
extern "C" __declspec(dllexport) void CEFakeOverlay_SetOsdCost(int64_t microseconds) {
    g_osd.costMicroseconds = microseconds;
}

BOOL WINAPI DllMain(HINSTANCE /*module*/, DWORD /*reason*/, LPVOID /*reserved*/) {
    return TRUE;
}

#include <gtest/gtest.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <new>

#include "hook/capture/capture_swapchain_binding.h"
#include "hook/capture/shared_capture.h"
#include "hook/present/resize_reference_probe.h"
#include "hook/runtime/hook_clock.h"
#include "tests/hang_limit.h"

namespace {

using Microsoft::WRL::ComPtr;

constexpr DWORD kFenceTimeoutMs = ce::test_support::kHangLimitMs;

struct CapturedHandles {
    std::array<HANDLE, SharedCaptureD3D12::kSharedTextureCount> textures{};
    HANDLE fence = nullptr;

    bool operator==(const CapturedHandles& other) const = default;
};

CapturedHandles SnapshotHandles(const SharedCaptureD3D12& capture) {
    CapturedHandles out;
    for (UINT i = 0; i < SharedCaptureD3D12::kSharedTextureCount; ++i) {
        out.textures[i] = capture.GetSharedHandle(static_cast<int>(i));
    }
    out.fence = capture.GetFenceShareHandle();
    return out;
}

bool HasAllHandles(const CapturedHandles& handles) {
    if (!handles.fence) {
        return false;
    }
    for (HANDLE h : handles.textures) {
        if (!h) {
            return false;
        }
    }
    return true;
}

ComPtr<ID3D12Device> CreateWarpDevice() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return {};
    }
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))) {
        return {};
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        return {};
    }
    return device;
}

ComPtr<ID3D12Device> CreateDistinctHardwareDevice(ID3D12Device* warpDevice) {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return {};
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            ComPtr<ID3D12Device> device;
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) &&
                device.Get() != warpDevice) {
                return device;
            }
        }
        adapter.Reset();
    }
    return {};
}

ComPtr<ID3D12CommandQueue> CreateDirectQueue(ID3D12Device* device) {
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)))) {
        return {};
    }
    return queue;
}

ComPtr<ID3D12Resource> CreateBackBuffer(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN,
                                  0, 0};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> resource;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&resource)))) {
        return {};
    }
    return resource;
}

bool DrainQueue(ID3D12Device* device, ID3D12CommandQueue* queue) {
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return false;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) {
        return false;
    }
    const HRESULT signalHr = queue->Signal(fence.Get(), 1);
    const HRESULT eventHr = SUCCEEDED(signalHr) ? fence->SetEventOnCompletion(1, event) : E_FAIL;
    const DWORD wait = SUCCEEDED(eventHr) ? WaitForSingleObject(event, kFenceTimeoutMs) : WAIT_FAILED;
    CloseHandle(event);
    return wait == WAIT_OBJECT_0;
}

// Minimal IDXGISwapChain backed by a real WARP D3D12 resource and a private-data
// store for SwapChainIdentityBinding stamps.
class FakeBackBufferSwapChain final : public IDXGISwapChain {
public:
    explicit FakeBackBufferSwapChain(ComPtr<ID3D12Resource> backBuffer) : backBuffer_(std::move(backBuffer)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain)) {
            AddRef();
            *out = static_cast<IDXGISwapChain*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        if (guid != ce::capture::kCaptureBindingStampGuid || size != sizeof(stamp_) || !data) {
            return E_INVALIDARG;
        }
        std::memcpy(&stamp_, data, sizeof(stamp_));
        hasStamp_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        if (!size || guid != ce::capture::kCaptureBindingStampGuid || !hasStamp_) {
            return DXGI_ERROR_NOT_FOUND;
        }
        if (!data || *size < sizeof(stamp_)) {
            *size = sizeof(stamp_);
            return DXGI_ERROR_MORE_DATA;
        }
        std::memcpy(data, &stamp_, sizeof(stamp_));
        *size = sizeof(stamp_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void** parent) override {
        if (parent) {
            *parent = nullptr;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** device) override {
        if (device) {
            *device = nullptr;
        }
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override {
        if (!surface) {
            return E_POINTER;
        }
        *surface = nullptr;
        if (index != 0 || !backBuffer_) {
            return DXGI_ERROR_INVALID_CALL;
        }
        return backBuffer_->QueryInterface(riid, surface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }

private:
    ComPtr<ID3D12Resource> backBuffer_;
    bool hasStamp_ = false;
    uint64_t stamp_ = 0;
    ULONG refs_ = 1;
};

struct ScopedCaptureEnable {
    bool previous = false;
    ScopedCaptureEnable() : previous(CaptureManager::Get().IsCaptureEnabled()) {
        CaptureManager::Get().SetCaptureEnabled(true);
    }
    ~ScopedCaptureEnable() { CaptureManager::Get().SetCaptureEnabled(previous); }
    ScopedCaptureEnable(const ScopedCaptureEnable&) = delete;
    ScopedCaptureEnable& operator=(const ScopedCaptureEnable&) = delete;
};

struct ScopedVirtualClock {
    bool previousEnabled = false;
    int64_t previousCounter = 0;
    int64_t previousFrequency = 1;
    ScopedVirtualClock() {
        auto& clock = ce::hook_clock::Virtual();
        previousEnabled = clock.enabled.load(std::memory_order_acquire);
        previousCounter = clock.counter.load(std::memory_order_acquire);
        previousFrequency = clock.frequency.load(std::memory_order_relaxed);
        ce::hook_clock::EnableVirtual();
    }
    ~ScopedVirtualClock() {
        auto& clock = ce::hook_clock::Virtual();
        clock.frequency.store(previousFrequency, std::memory_order_relaxed);
        clock.counter.store(previousCounter, std::memory_order_release);
        clock.enabled.store(previousEnabled, std::memory_order_release);
    }
    ScopedVirtualClock(const ScopedVirtualClock&) = delete;
    ScopedVirtualClock& operator=(const ScopedVirtualClock&) = delete;
};

struct WithheldSubmission {
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12CommandList> list;

    bool SubmitAndDrain(ID3D12Device* device) {
        if (!queue || !list) {
            return false;
        }
        ID3D12CommandList* raw[] = {list.Get()};
        queue->ExecuteCommandLists(1, raw);
        list.Reset();
        return DrainQueue(device, queue);
    }
};

WithheldSubmission* g_withheld = nullptr;

void STDMETHODCALLTYPE WithholdExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                   ID3D12CommandList* const* lists) {
    if (g_withheld && count == 1 && lists && lists[0]) {
        g_withheld->queue = queue;
        g_withheld->list = lists[0];
    }
}

void STDMETHODCALLTYPE ForwardExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                  ID3D12CommandList* const* lists) {
    queue->ExecuteCommandLists(count, lists);
}

// {9B43269F-74D3-48F7-9A14-4C9404A98B0A}
constexpr GUID kCommandListSentinelGuid = {
    0x9b43269f, 0x74d3, 0x48f7, {0x9a, 0x14, 0x4c, 0x94, 0x04, 0xa9, 0x8b, 0x0a}};

class LifetimeSentinel final : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (riid == __uuidof(IUnknown)) {
            AddRef();
            *out = static_cast<IUnknown*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }
    ULONG Refs() const { return refs_; }

private:
    ULONG refs_ = 1;
};

struct ObservedCommandList {
    LifetimeSentinel* attachSentinel = nullptr;
    bool attached = false;
    bool sawSentinel = false;
};

ObservedCommandList* g_observedCommandList = nullptr;

void STDMETHODCALLTYPE ObserveAndForwardExecuteCommandLists(ID3D12CommandQueue* queue, UINT count,
                                                            ID3D12CommandList* const* lists) {
    if (g_observedCommandList && count == 1 && lists && lists[0]) {
        ComPtr<IUnknown> existing;
        UINT size = sizeof(existing);
        IUnknown* raw = nullptr;
        if (SUCCEEDED(lists[0]->GetPrivateData(kCommandListSentinelGuid, &size, static_cast<void*>(&raw))) && raw) {
            existing.Attach(raw);
            g_observedCommandList->sawSentinel = true;
        }
        if (g_observedCommandList->attachSentinel && !g_observedCommandList->attached) {
            g_observedCommandList->attached =
                SUCCEEDED(lists[0]->SetPrivateDataInterface(kCommandListSentinelGuid,
                                                            g_observedCommandList->attachSentinel));
        }
    }
    queue->ExecuteCommandLists(count, lists);
}

struct ScopedHiddenWindow {
    HWND hwnd = nullptr;
    ScopedHiddenWindow() {
        hwnd = CreateWindowExW(0, L"STATIC", L"ce_rebind_test", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    }
    ~ScopedHiddenWindow() {
        if (hwnd) {
            DestroyWindow(hwnd);
        }
    }
    ScopedHiddenWindow(const ScopedHiddenWindow&) = delete;
    ScopedHiddenWindow& operator=(const ScopedHiddenWindow&) = delete;
};

ComPtr<IDXGISwapChain3> CreateWarpSwapChain(IDXGIFactory4* factory, ID3D12CommandQueue* queue, HWND hwnd, UINT width,
                                            UINT height, DXGI_FORMAT format) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory->CreateSwapChainForHwnd(queue, hwnd, &desc, nullptr, nullptr, &sc1)) || !sc1) {
        return {};
    }
    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(sc1.As(&sc3))) {
        return {};
    }
    return sc3;
}

TEST(SharedCaptureD3D12Test, RebindsMatchingSwapChainCopyModesAndReusedAddressWithoutReallocating) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue1 = CreateDirectQueue(device.Get());
    auto queue2 = CreateDirectQueue(device.Get());
    auto queue3 = CreateDirectQueue(device.Get());
    ASSERT_NE(queue1, nullptr);
    ASSERT_NE(queue2, nullptr);
    ASSERT_NE(queue3, nullptr);

    auto bbA = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto bbB = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto bbC = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto bbD = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    ASSERT_NE(bbA, nullptr);
    ASSERT_NE(bbB, nullptr);
    ASSERT_NE(bbC, nullptr);
    ASSERT_NE(bbD, nullptr);

    FakeBackBufferSwapChain scA(bbA);
    FakeBackBufferSwapChain scB(bbB);
    SharedCaptureD3D12 capture;

    ASSERT_TRUE(capture.Initialize(device.Get(), &scA, false));
    const CapturedHandles initialHandles = SnapshotHandles(capture);
    ASSERT_TRUE(HasAllHandles(initialHandles));
    ASSERT_TRUE(capture.CaptureFrame(queue1.Get(), &scA, 0));
    ASSERT_TRUE(DrainQueue(device.Get(), queue1.Get()));
    EXPECT_EQ(capture.TryRebind(device.Get(), &scA, false), SharedCaptureD3D12::RebindResult::kAlreadyBound);

    // normal -> embedded on a different swapchain and queue keeps all 16 handles + fence handle.
    EXPECT_EQ(capture.TryRebind(device.Get(), &scB, true), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);
    EXPECT_TRUE(capture.IsInitializedFor(device.Get(), &scB, true));
    EXPECT_FALSE(capture.IsInitializedFor(device.Get(), &scA, false));
    ASSERT_TRUE(capture.CaptureFrame(queue2.Get(), &scB, 0, 0, &ForwardExecuteCommandLists));
    ASSERT_TRUE(DrainQueue(device.Get(), queue2.Get()));
    capture.RefreshEmbeddedCopies();

    // embedded -> normal (FSR proxy -> real swapchain) keeps all handles.
    alignas(FakeBackBufferSwapChain) unsigned char storage[sizeof(FakeBackBufferSwapChain)];
    auto* scC = new (storage) FakeBackBufferSwapChain(bbC);
    EXPECT_EQ(capture.TryRebind(device.Get(), scC, false), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);
    EXPECT_TRUE(capture.IsInitializedFor(device.Get(), scC, false));
    ASSERT_TRUE(capture.CaptureFrame(queue3.Get(), scC, 0));
    ASSERT_TRUE(DrainQueue(device.Get(), queue3.Get()));

    // Destroy scC and placement-new scD at the exact same address without a stamp.
    scC->~FakeBackBufferSwapChain();
    auto* scD = new (storage) FakeBackBufferSwapChain(bbD);
    EXPECT_FALSE(capture.IsInitializedFor(device.Get(), scD, false));
    EXPECT_EQ(capture.TryRebind(device.Get(), scD, false), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);
    EXPECT_TRUE(capture.IsInitializedFor(device.Get(), scD, false));
    ASSERT_TRUE(capture.CaptureFrame(queue1.Get(), scD, 0));
    ASSERT_TRUE(DrainQueue(device.Get(), queue1.Get()));
    scD->~FakeBackBufferSwapChain();
    EXPECT_TRUE(capture.Reset(true));
}

TEST(SharedCaptureD3D12Test, RequiresReinitWhenGeometryFormatDeviceOrStateChanges) {
    ScopedCaptureEnable enable;
    auto device1 = CreateWarpDevice();
    ASSERT_NE(device1, nullptr);
    // D3D12CreateDevice returns the same singleton per adapter, so test cross-device against a
    // non-WARP adapter when one is available.
    auto device2 = CreateDistinctHardwareDevice(device1.Get());

    FakeBackBufferSwapChain scBase(CreateBackBuffer(device1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scWide(CreateBackBuffer(device1.Get(), 128, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scHdr(CreateBackBuffer(device1.Get(), 64, 64, DXGI_FORMAT_R10G10B10A2_UNORM));

    SharedCaptureD3D12 capture;
    EXPECT_EQ(capture.TryRebind(device1.Get(), &scBase, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);

    ASSERT_TRUE(capture.Initialize(device1.Get(), &scBase, false));
    EXPECT_EQ(capture.TryRebind(nullptr, &scBase, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
    EXPECT_EQ(capture.TryRebind(device1.Get(), nullptr, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
    EXPECT_EQ(capture.TryRebind(device1.Get(), &scWide, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
    EXPECT_EQ(capture.TryRebind(device1.Get(), &scHdr, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
    if (device2) {
        ASSERT_NE(device2.Get(), device1.Get());
        FakeBackBufferSwapChain scOtherDevice(CreateBackBuffer(device2.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
        EXPECT_EQ(capture.TryRebind(device2.Get(), &scOtherDevice, false),
                  SharedCaptureD3D12::RebindResult::kRequiresReinit);
    }
    ASSERT_TRUE(capture.Reset(true));
    EXPECT_EQ(capture.TryRebind(device1.Get(), &scBase, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
}

TEST(SharedCaptureD3D12Test, DefersRebindWhileHeldCopyIsPendingThenRebindsAfterRelease) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    FakeBackBufferSwapChain scA(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scB(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    SharedCaptureD3D12 capture;

    ASSERT_TRUE(capture.Initialize(device.Get(), &scA, false));
    const CapturedHandles initialHandles = SnapshotHandles(capture);
    ASSERT_TRUE(capture.CaptureFrame(queue.Get(), &scA, 0, 0, nullptr, SharedCaptureD3D12::Handoff::kHeld));
    ASSERT_TRUE(capture.HasHeldFrame());

    EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);

    SharedFrameDescriptor desc{};
    ASSERT_TRUE(capture.ReleaseHeldFrame(&desc));
    ASSERT_TRUE(DrainQueue(device.Get(), queue.Get()));
    EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);
    EXPECT_TRUE(capture.Reset(true));
}

TEST(SharedCaptureD3D12Test, DefersRebindWhileEmbeddedCopyIsInFlightAndRespectsAttemptAndTimeBudgets) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    FakeBackBufferSwapChain scA(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scB(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));

    // Subcase 1: finishes within the deferral budget -> rebinds cleanly and preserves handles.
    {
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        const CapturedHandles initialHandles = SnapshotHandles(capture);
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);
        ASSERT_NE(withheld.list, nullptr);

        for (int attempt = 0; attempt < 3; ++attempt) {
            EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        }
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
        EXPECT_EQ(SnapshotHandles(capture), initialHandles);
        EXPECT_TRUE(capture.Reset(true));
    }

    // Subcase 2: exceeds the 16-attempt deferral budget -> falls back to kRequiresReinit.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);
        ASSERT_NE(withheld.list, nullptr);

        for (int attempt = 1; attempt <= 16; ++attempt) {
            EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight)
                << "attempt " << attempt;
        }
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        capture.RefreshEmbeddedCopies();
        EXPECT_TRUE(capture.Reset(true));
    }

    // Subcase 3: exceeds the 100 ms deferral budget -> falls back to kRequiresReinit.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);
        ASSERT_NE(withheld.list, nullptr);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        ce::hook_clock::AdvanceMicroseconds(100'000);
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRequiresReinit);
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        capture.RefreshEmbeddedCopies();
        EXPECT_TRUE(capture.Reset(true));
    }
}

TEST(SharedCaptureD3D12Test, ClosesRebindDeferralWhenBoundChainResumesOrCapturesAgain) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    FakeBackBufferSwapChain scA(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scB(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));

    // Subcase 1: A (in-flight) -> deferred B -> A resumes via TryRebind -> minutes later B rebinds in place.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        const CapturedHandles initialHandles = SnapshotHandles(capture);
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);
        ASSERT_NE(withheld.list, nullptr);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        EXPECT_EQ(capture.TryRebind(device.Get(), &scA, true), SharedCaptureD3D12::RebindResult::kAlreadyBound);

        // Minutes later a real switch to B begins while A still has work in flight: it must open
        // a fresh deferral window instead of immediately falling back to kRequiresReinit.
        ce::hook_clock::AdvanceMicroseconds(300'000'000);
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
        EXPECT_EQ(SnapshotHandles(capture), initialHandles);
        EXPECT_TRUE(capture.Reset(true));
    }

    // Subcase 2: A (in-flight) -> deferred B -> A captures directly (CaptureFrame) -> minutes later B rebinds.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        const CapturedHandles initialHandles = SnapshotHandles(capture);
        WithheldSubmission firstWithheld;
        g_withheld = &firstWithheld;
        const bool firstCaptured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(firstCaptured);
        ASSERT_NE(firstWithheld.list, nullptr);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        // Submit the first copy before recording the second (both share m_CommandList).
        ASSERT_TRUE(firstWithheld.SubmitAndDrain(device.Get()));
        WithheldSubmission secondWithheld;
        g_withheld = &secondWithheld;
        const bool secondCaptured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(secondCaptured);
        ASSERT_NE(secondWithheld.list, nullptr);

        ce::hook_clock::AdvanceMicroseconds(300'000'000);
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        ASSERT_TRUE(secondWithheld.SubmitAndDrain(device.Get()));
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
        EXPECT_EQ(SnapshotHandles(capture), initialHandles);
        EXPECT_TRUE(capture.Reset(true));
    }
}

TEST(SharedCaptureD3D12Test, ClosesRebindDeferralWhenRecordingStopsDuringDeferral) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    FakeBackBufferSwapChain scA(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));
    FakeBackBufferSwapChain scB(CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM));

    // Subcase 1: recording stops and restarts minutes later without RefreshEmbeddedCopies in between.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        const CapturedHandles initialHandles = SnapshotHandles(capture);
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        CaptureManager::Get().SetCaptureEnabled(false);
        ce::hook_clock::AdvanceMicroseconds(300'000'000);
        CaptureManager::Get().SetCaptureEnabled(true);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
        EXPECT_EQ(SnapshotHandles(capture), initialHandles);
        EXPECT_TRUE(capture.Reset(true));
    }

    // Subcase 2: RefreshEmbeddedCopies runs while recording is disabled.
    {
        ScopedVirtualClock clock;
        SharedCaptureD3D12 capture;
        ASSERT_TRUE(capture.Initialize(device.Get(), &scA, true));
        const CapturedHandles initialHandles = SnapshotHandles(capture);
        WithheldSubmission withheld;
        g_withheld = &withheld;
        const bool captured = capture.CaptureFrame(queue.Get(), &scA, 0, 0, &WithholdExecuteCommandLists);
        g_withheld = nullptr;
        ASSERT_TRUE(captured);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        CaptureManager::Get().SetCaptureEnabled(false);
        capture.RefreshEmbeddedCopies();
        ce::hook_clock::AdvanceMicroseconds(300'000'000);
        CaptureManager::Get().SetCaptureEnabled(true);

        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kDeferredInFlight);
        ASSERT_TRUE(withheld.SubmitAndDrain(device.Get()));
        EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
        EXPECT_EQ(SnapshotHandles(capture), initialHandles);
        EXPECT_TRUE(capture.Reset(true));
    }
}

TEST(SharedCaptureD3D12Test, RebindDropsOldCommandListAndLeavesOldBackBuffersUnreferenced) {
    ScopedCaptureEnable enable;
    auto device = CreateWarpDevice();
    ASSERT_NE(device, nullptr);
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    auto bbA = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto bbB = CreateBackBuffer(device.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    ASSERT_NE(bbA, nullptr);
    ASSERT_NE(bbB, nullptr);

    FakeBackBufferSwapChain scA(bbA);
    FakeBackBufferSwapChain scB(bbB);
    SharedCaptureD3D12 capture;

    ASSERT_TRUE(capture.Initialize(device.Get(), &scA, false));
    const CapturedHandles initialHandles = SnapshotHandles(capture);
    const ULONG baselineRefs = ce::resize_reference_probe::HeldByOthersBesidesCaller(bbA.Get());
    EXPECT_EQ(baselineRefs, 1u);  // scA's own reference

    LifetimeSentinel sentinel;
    ObservedCommandList beforeRebind;
    beforeRebind.attachSentinel = &sentinel;
    g_observedCommandList = &beforeRebind;
    for (UINT i = 0; i < SharedCaptureD3D12::kSharedTextureCount; ++i) {
        ASSERT_TRUE(capture.CaptureFrame(queue.Get(), &scA, 0, 0, &ObserveAndForwardExecuteCommandLists));
    }
    g_observedCommandList = nullptr;
    ASSERT_TRUE(beforeRebind.attached);
    EXPECT_EQ(sentinel.Refs(), 2u);
    ASSERT_TRUE(DrainQueue(device.Get(), queue.Get()));

    EXPECT_EQ(capture.TryRebind(device.Get(), &scB, false), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);
    // The old command list that recorded copies from scA must have been released on rebind.
    EXPECT_EQ(sentinel.Refs(), 1u);
    EXPECT_EQ(ce::resize_reference_probe::HeldByOthersBesidesCaller(bbA.Get()), baselineRefs);

    ObservedCommandList afterRebind;
    g_observedCommandList = &afterRebind;
    ASSERT_TRUE(capture.CaptureFrame(queue.Get(), &scB, 0, 0, &ObserveAndForwardExecuteCommandLists));
    g_observedCommandList = nullptr;
    EXPECT_FALSE(afterRebind.sawSentinel);
    ASSERT_TRUE(DrainQueue(device.Get(), queue.Get()));
    EXPECT_TRUE(capture.Reset(true));
}

TEST(SharedCaptureD3D12Test, RebindAllowsResizingPreviousRealWarpSwapChainWhileBoundToNewChain) {
    ScopedCaptureEnable enable;
    ComPtr<IDXGIFactory4> factory;
    ASSERT_HRESULT_SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter> adapter;
    ASSERT_HRESULT_SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    ComPtr<ID3D12Device> device;
    ASSERT_HRESULT_SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    auto queue = CreateDirectQueue(device.Get());
    ASSERT_NE(queue, nullptr);

    ScopedHiddenWindow winA;
    ScopedHiddenWindow winB;
    ASSERT_NE(winA.hwnd, nullptr);
    ASSERT_NE(winB.hwnd, nullptr);
    auto scA = CreateWarpSwapChain(factory.Get(), queue.Get(), winA.hwnd, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    auto scB = CreateWarpSwapChain(factory.Get(), queue.Get(), winB.hwnd, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM);
    ASSERT_NE(scA, nullptr);
    ASSERT_NE(scB, nullptr);

    const auto baselineA =
        ce::resize_reference_probe::Probe<ID3D12Resource>(scA.Get(), 2, __uuidof(ID3D12Resource));
    ASSERT_EQ(baselineA.probed, 2u);

    SharedCaptureD3D12 capture;
    ASSERT_TRUE(capture.Initialize(device.Get(), scA.Get(), false));
    const CapturedHandles initialHandles = SnapshotHandles(capture);

    for (UINT i = 0; i < SharedCaptureD3D12::kSharedTextureCount; ++i) {
        ASSERT_TRUE(capture.CaptureFrame(queue.Get(), scA.Get(), scA->GetCurrentBackBufferIndex()));
        ASSERT_HRESULT_SUCCEEDED(scA->Present(0, 0));
    }
    ASSERT_TRUE(DrainQueue(device.Get(), queue.Get()));

    EXPECT_EQ(capture.TryRebind(device.Get(), scB.Get(), false), SharedCaptureD3D12::RebindResult::kRebound);
    EXPECT_EQ(SnapshotHandles(capture), initialHandles);

    // ReleaseForSwapChainResize no longer targets scA once capture rebound to scB; scA must
    // still have no extra back-buffer references and resize cleanly.
    EXPECT_FALSE(capture.ReleaseForSwapChainResize(scA.Get()).targeted);
    const auto afterRebindA =
        ce::resize_reference_probe::Probe<ID3D12Resource>(scA.Get(), 2, __uuidof(ID3D12Resource));
    ASSERT_EQ(afterRebindA.probed, 2u);
    EXPECT_EQ(afterRebindA.heldByOthers[0], baselineA.heldByOthers[0]);
    EXPECT_EQ(afterRebindA.heldByOthers[1], baselineA.heldByOthers[1]);
    EXPECT_HRESULT_SUCCEEDED(scA->ResizeBuffers(2, 128, 128, DXGI_FORMAT_R8G8B8A8_UNORM, 0));

    ASSERT_TRUE(capture.CaptureFrame(queue.Get(), scB.Get(), scB->GetCurrentBackBufferIndex()));
    ASSERT_TRUE(DrainQueue(device.Get(), queue.Get()));
    EXPECT_TRUE(capture.Reset(true));
}

}  // namespace

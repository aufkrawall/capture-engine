#include <d3d11.h>

#include <filesystem>

#include "common/platform/raii_helpers.h"
#include "tests/flow/flow_test_support.h"
#include "tests/flow/queue_dispatch_probe.h"
#include "tests/hang_limit.h"

namespace {
using namespace ce::flow;

TEST(FlowQueueDispatch, UntrackedImplementationUsesItsOwnEntry) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain()) << game.Error();
    ASSERT_TRUE(game.RenderFrame()) << game.Error();
    {
        Microsoft::WRL::ComPtr<FirstQueueDispatchProbe> first;
        Microsoft::WRL::ComPtr<SecondQueueDispatchProbe> second;
        first.Attach(new FirstQueueDispatchProbe(game.RetainGameQueue().Get()));
        second.Attach(new SecondQueueDispatchProbe(game.RetainGameQueue().Get()));
        ASSERT_NE(first->CurrentECL(), second->CurrentECL());
        // Reject the wrong target before invoking it: a native method cannot accept this proxy layout.
        ASSERT_EQ(game.QueueOriginal(first.Get()), first->CurrentECL());
        ASSERT_EQ(game.QueueOriginal(second.Get()), second->CurrentECL());
        game.ForwardQueue(first.Get());
        game.ForwardQueue(second.Get());
        EXPECT_EQ(first->Calls(), 1u);
        EXPECT_EQ(second->Calls(), 1u);
    }
    EXPECT_EQ(g_queueProbeObjects.load(), 0u);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowQueueDispatch, InstalledImplementationsRetainExactOriginals) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain()) << game.Error();
    ASSERT_TRUE(game.RenderFrame()) << game.Error();
    {
        Microsoft::WRL::ComPtr<FirstQueueDispatchProbe> first;
        Microsoft::WRL::ComPtr<SecondQueueDispatchProbe> second;
        first.Attach(new FirstQueueDispatchProbe(game.RetainGameQueue().Get()));
        second.Attach(new SecondQueueDispatchProbe(game.RetainGameQueue().Get()));
        void* firstOriginal = first->CurrentECL();
        void* secondOriginal = second->CurrentECL();
        ASSERT_NE(firstOriginal, secondOriginal);
        game.TrackQueue(first.Get());
        game.TrackQueue(second.Get());
        // Duplicate discovery preserves the predecessor rather than inserting the detour into its own chain.
        game.TrackQueue(first.Get());
        for (int i = 0; i < 16; ++i) {
            ASSERT_EQ(game.QueueOriginal(first.Get()), firstOriginal);
            ASSERT_EQ(game.QueueOriginal(second.Get()), secondOriginal);
            game.ForwardQueue(first.Get());
            game.ForwardQueue(second.Get());
        }
        game.ResetQueueBindings();
        ASSERT_EQ(game.QueueOriginal(first.Get()), firstOriginal);
        ASSERT_EQ(game.QueueOriginal(second.Get()), secondOriginal);
        game.ForwardQueue(first.Get());
        game.ForwardQueue(second.Get());
        EXPECT_EQ(first->Calls(), 17u);
        EXPECT_EQ(second->Calls(), 17u);
    }
    EXPECT_EQ(g_queueProbeObjects.load(), 0u);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

TEST(FlowQueueDispatch, TranslatorDiscoverySubmitsWithoutClaimingTheGameQueue) {
    FlowGame game(CurrentTestName());
    auto hook = GetModuleHandleW(L"capture_hook_x64.dll");
    using SubmitDiscovery = void (*)(ID3D12CommandQueue*, ID3D12CommandList*);
    auto submit = reinterpret_cast<SubmitDiscovery>(GetProcAddress(hook, "CEFlow_SubmitDiscoveryQueue"));
    auto snapshot = reinterpret_cast<CEFlow_GetQueueBinding_t>(GetProcAddress(hook, "CEFlow_GetQueueBinding"));
    ASSERT_NE(submit, nullptr);
    ASSERT_NE(snapshot, nullptr);
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ASSERT_EQ(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), S_OK);
    ASSERT_EQ(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    ASSERT_EQ(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), S_OK);
    D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<ID3D12CommandQueue> native;
    ASSERT_EQ(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&native)), S_OK);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ASSERT_EQ(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), S_OK);
    ASSERT_EQ(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&list)), S_OK);
    ASSERT_EQ(list->Close(), S_OK);
    ComPtr<FirstQueueDispatchProbe> probe;
    probe.Attach(new FirstQueueDispatchProbe(native.Get()));
    game.TrackQueue(probe.Get());
    CEFlowQueueBinding before{}, after{};
    snapshot(&before);
    submit(probe.Get(), list.Get());
    snapshot(&after);
    EXPECT_EQ(probe->Calls(), 2u);
    EXPECT_EQ(after.queue, before.queue);
    EXPECT_EQ(after.device, before.device);
    EXPECT_EQ(after.capturedSwapchain, before.capturedSwapchain);
    EXPECT_EQ(after.successfulPostSLSwapchain, before.successfulPostSLSwapchain);
    // Complete the actual probe submissions before releasing their allocator/device. The game enables
    // the debug layer next; a probe device retained as application state would be invalidated there.
    ComPtr<ID3D12Fence> fence;
    ASSERT_EQ(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), S_OK);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ASSERT_NE(done, nullptr);
    ASSERT_EQ(native->Signal(fence.Get(), 1), S_OK);
    ASSERT_EQ(fence->SetEventOnCompletion(1, done), S_OK);
    const DWORD wait = WaitForSingleObject(done, ce::test_support::kHangLimitMs);
    CloseHandle(done);
    ASSERT_EQ(wait, WAIT_OBJECT_0);
    fence.Reset();
    list.Reset();
    allocator.Reset();
    probe.Reset();
    native.Reset();
    device.Reset();
    EXPECT_EQ(g_queueProbeObjects.load(), 0u);
    ASSERT_TRUE(game.CreateDeviceAndSwapchain()) << game.Error();
    ASSERT_TRUE(game.RenderFrames(3)) << game.Error();
    snapshot(&after);
    EXPECT_NE(after.queue, nullptr);
    EXPECT_NE(after.device, nullptr);
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// ReLimiter 4.0's Streamline GPU handoff and D3D12 queue-based pacer both reject a command queue
// whose vtable[10] (ExecuteCommandLists) or vtable[14] (Signal) has been overwritten outside
// D3D12Core.dll / d3d12.dll. Verify on a real headless WARP D3D12 queue that CE intercepts via
// an inline hook and leaves the class vtable slots pointing inside D3D12Core.dll / d3d12.dll.
TEST(FlowQueueDispatch, NativeD3D12QueueKeepsVTableSlotsInD3D12Core) {
    FlowGame game(CurrentTestName());
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ASSERT_EQ(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), S_OK);
    ASSERT_EQ(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    ASSERT_EQ(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), S_OK);

    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> native;
    ASSERT_EQ(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&native)), S_OK);

    auto isNativeD3D12Address = [](const void* addr) {
        HMODULE mod = nullptr;
        if (!addr ||
            !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCSTR>(addr), &mod) ||
            !mod) {
            return false;
        }
        char path[MAX_PATH] = {};
        if (!GetModuleFileNameA(mod, path, MAX_PATH))
            return false;
        const char* base = std::strrchr(path, '\\');
        base = base ? base + 1 : path;
        return _stricmp(base, "d3d12core.dll") == 0 || _stricmp(base, "d3d12.dll") == 0;
    };

    void** vtbl = *reinterpret_cast<void***>(native.Get());
    ASSERT_NE(vtbl, nullptr);
    void* const eclBefore = vtbl[10];
    void* const signalBefore = vtbl[14];
    ASSERT_TRUE(isNativeD3D12Address(static_cast<const void*>(vtbl)))
        << "expected native D3D12Core.dll command queue vtable";
    ASSERT_TRUE(isNativeD3D12Address(eclBefore)) << "expected native ExecuteCommandLists slot";
    ASSERT_TRUE(isNativeD3D12Address(signalBefore)) << "expected native Signal slot";

    game.TrackQueue(native.Get());

    // VTable slots [10] and [14] must remain unchanged inside D3D12Core.dll / d3d12.dll.
    EXPECT_EQ(vtbl[10], eclBefore);
    EXPECT_EQ(vtbl[14], signalBefore);
    EXPECT_TRUE(isNativeD3D12Address(vtbl[10]));
    EXPECT_TRUE(isNativeD3D12Address(vtbl[14]));

    // Resolved original must be CE's callable inline trampoline (distinct from the inline-hooked
    // native entry), so forwarding never recurses back into DetourExecuteCommandLists.
    void* const resolved = game.QueueOriginal(native.Get());
    ASSERT_NE(resolved, nullptr);
    EXPECT_NE(resolved, eclBefore);

    // Real submission through both the virtual call (hitting CE's inline detour) and the resolved
    // trampoline must complete cleanly on the GPU.
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ASSERT_EQ(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), S_OK);
    ASSERT_EQ(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&list)),
              S_OK);
    ASSERT_EQ(list->Close(), S_OK);
    ID3D12CommandList* lists[] = {list.Get()};
    native->ExecuteCommandLists(1, lists);
    game.ForwardQueue(native.Get());

    // Resetting queue bindings must still recover the exact trampoline rather than looping into
    // the inline-hooked native entry.
    game.ResetQueueBindings();
    EXPECT_EQ(game.QueueOriginal(native.Get()), resolved);
    game.ForwardQueue(native.Get());
    EXPECT_EQ(vtbl[10], eclBefore);

    ComPtr<ID3D12Fence> fence;
    ASSERT_EQ(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), S_OK);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ASSERT_NE(done, nullptr);
    ASSERT_EQ(native->Signal(fence.Get(), 1), S_OK);
    ASSERT_EQ(fence->SetEventOnCompletion(1, done), S_OK);
    const DWORD wait = WaitForSingleObject(done, ce::test_support::kHangLimitMs);
    CloseHandle(done);
    ASSERT_EQ(wait, WAIT_OBJECT_0);
    EXPECT_EQ(device->GetDeviceRemovedReason(), S_OK);
}

// RTSS submits its OSD through the queue's vtable from its own code. With CE's inline hook the slot keeps D3D12Core's
// method, so CE still sits at the live entry and that submission is provably the overlay's own: it is not the game's
// frame work, and it is what third-party capture exclusion copies the frame before. Comparing the slot only against
// CE's detour counted it as the game's and left exclusion off (Strange Brigade DX12 + RTSS recorded the OSD,
// 2026-12-01).
TEST(FlowQueueDispatch, AnOverlaysOwnSubmissionThroughAnInlineHookedQueueIsNotTheGamesWork) {
    FlowGame game(CurrentTestName());
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    using CountFn = int (*)();
    using OwnedFn = const void* (*)(const void*);
    auto gameLists = reinterpret_cast<CountFn>(GetProcAddress(hook, "CEFlow_GameCommandListsThisFrame"));
    auto inlineOwned = reinterpret_cast<OwnedFn>(GetProcAddress(hook, "CEFlow_InlineEclEntryOwnedByDetour"));
    ASSERT_NE(gameLists, nullptr);
    ASSERT_NE(inlineOwned, nullptr);

    // Loaded from the scenario's own folder, so the harness does not report it as an overlay that leaked into the run.
    const auto standIn = std::filesystem::path(game.LogDirectory()) / "RTSSHooks64.dll";
    ASSERT_TRUE(std::filesystem::copy_file("third_party\\RTSSHooks64.dll", standIn));
    const auto removeStandIn = ce::make_scope_guard([&] { std::filesystem::remove(standIn); });
    const HMODULE overlay = LoadLibraryW(standIn.c_str());
    ASSERT_NE(overlay, nullptr);
    const auto unloadOverlay = ce::make_scope_guard([&] { FreeLibrary(overlay); });
    using SubmitFn = void (*)(ID3D12CommandQueue*, ID3D12CommandList*);
    auto overlaySubmit = reinterpret_cast<SubmitFn>(GetProcAddress(overlay, "CEFakeOverlay_SubmitOwnList"));
    ASSERT_NE(overlaySubmit, nullptr);

    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ASSERT_EQ(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), S_OK);
    ASSERT_EQ(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    ASSERT_EQ(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), S_OK);
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> native;
    ASSERT_EQ(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&native)), S_OK);
    void** const vtbl = *reinterpret_cast<void***>(native.Get());
    void* const eclSlot = vtbl[10];
    // D3D12Core's method is shared by every queue, so the harness's own device may already have had it hooked.
    game.TrackQueue(native.Get());
    ASSERT_EQ(vtbl[10], eclSlot) << "the inline hook leaves the slot in D3D12Core";
    EXPECT_EQ(inlineOwned(eclSlot), eclSlot) << "CE's intact inline patch owns the live entry";
    EXPECT_EQ(inlineOwned(reinterpret_cast<const void*>(overlaySubmit)), nullptr)
        << "a method CE never inline-hooked is not CE's entry";

    using CreateOwnListFn = HRESULT (*)(ID3D12Device*, ID3D12CommandAllocator*, ID3D12GraphicsCommandList**);
    const auto createOwnList = reinterpret_cast<CreateOwnListFn>(GetProcAddress(overlay, "CEFakeOverlay_CreateOwnList"));
    ASSERT_NE(createOwnList, nullptr);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> overlayList;
    ComPtr<ID3D12GraphicsCommandList> list;
    ASSERT_EQ(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), S_OK);
    ASSERT_EQ(createOwnList(device.Get(), allocator.Get(), &overlayList), S_OK);
    ASSERT_EQ(overlayList->Close(), S_OK);
    ASSERT_EQ(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&list)),
              S_OK);
    ASSERT_EQ(list->Close(), S_OK);

    const int before = gameLists();
    overlaySubmit(native.Get(), overlayList.Get());
    EXPECT_EQ(gameLists(), before) << "the overlay's own submission must not count as the game's frame work";
    ID3D12CommandList* lists[] = {list.Get()};
    native->ExecuteCommandLists(1, lists);
    EXPECT_EQ(gameLists(), before + 1) << "the game's submission through the same entry still counts";
    // An overlay hooked behind CE's entry forwards the game's own list (RTSS injected late, 20261203_000959).
    overlaySubmit(native.Get(), list.Get());
    EXPECT_EQ(gameLists(), before + 2) << "the game's list forwarded by the overlay is still the game's work";

    ComPtr<ID3D12Fence> fence;
    ASSERT_EQ(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), S_OK);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ASSERT_NE(done, nullptr);
    ASSERT_EQ(native->Signal(fence.Get(), 1), S_OK);
    ASSERT_EQ(fence->SetEventOnCompletion(1, done), S_OK);
    const DWORD wait = WaitForSingleObject(done, ce::test_support::kHangLimitMs);
    CloseHandle(done);
    ASSERT_EQ(wait, WAIT_OBJECT_0);
    EXPECT_EQ(device->GetDeviceRemovedReason(), S_OK);
}

// RTSS draws its D3D12 OSD through D3D11On12 on the game's queue: d3d11on12.dll creates and submits the command lists,
// so neither the creating nor the submitting caller names RTSS and Strange Brigade DX12 recorded the OSD with
// capture_include_third_party_overlays=false (20261201_214437). The lists created for the overlay through the system
// translation layer must be attributed to it; the same layer used by the game's own code must not be.
TEST(FlowQueueDispatch, ListsAnOverlayCreatesThroughD3D11On12AreTheOverlays) {
    FlowGame game(CurrentTestName());
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    using CountFn = size_t (*)();
    auto tracked = reinterpret_cast<CountFn>(GetProcAddress(hook, "CEFlow_TrackedOverlayCommandLists"));
    ASSERT_NE(tracked, nullptr);

    const auto standIn = std::filesystem::path(game.LogDirectory()) / "RTSSHooks64.dll";
    ASSERT_TRUE(std::filesystem::copy_file("third_party\\RTSSHooks64.dll", standIn));
    const auto removeStandIn = ce::make_scope_guard([&] { std::filesystem::remove(standIn); });
    const HMODULE overlay = LoadLibraryW(standIn.c_str());
    ASSERT_NE(overlay, nullptr);
    const auto unloadOverlay = ce::make_scope_guard([&] { FreeLibrary(overlay); });
    using DrawFn = bool (*)(ID3D12Device*, ID3D12CommandQueue*);
    auto overlayDraw = reinterpret_cast<DrawFn>(GetProcAddress(overlay, "CEFakeOverlay_DrawThroughD3D11On12"));
    ASSERT_NE(overlayDraw, nullptr);

    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ASSERT_EQ(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), S_OK);
    ASSERT_EQ(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
    ASSERT_EQ(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), S_OK);
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> native;
    ASSERT_EQ(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&native)), S_OK);
    // Hooks the queue and, through it, the device's command-list creation methods.
    game.TrackQueue(native.Get());
    // The game's first submission: CE adopts the queue and its device here, as it does frames before an overlay
    // creates anything in a real game (adopting a new device forgets every list tracked so far).
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ASSERT_EQ(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), S_OK);
    ASSERT_EQ(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&list)),
              S_OK);
    ASSERT_EQ(list->Close(), S_OK);
    ID3D12CommandList* gameLists[] = {list.Get()};
    native->ExecuteCommandLists(1, gameLists);
    EXPECT_EQ(tracked(), 0u) << "the game's own list is not an overlay's";

    // The game's own D3D11On12 device: the first module above the system frames is this test executable.
    using CreateFn = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT,
                                      ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
    const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    ASSERT_NE(d3d11, nullptr);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(d3d11, "D3D11On12CreateDevice"));
    ASSERT_NE(create, nullptr);
    const size_t beforeGame = tracked();
    {
        IUnknown* queues[] = {native.Get()};
        ComPtr<ID3D11Device> device11;
        ComPtr<ID3D11DeviceContext> context;
        ASSERT_EQ(create(device.Get(), 0, nullptr, 0, queues, 1, 0, &device11, &context, nullptr), S_OK);
        context->ClearState();
        context->Flush();
    }
    EXPECT_EQ(tracked(), beforeGame) << "the game's own D3D11On12 lists are not an overlay's";

    const size_t beforeOverlay = tracked();
    ASSERT_TRUE(overlayDraw(device.Get(), native.Get()));
    EXPECT_GT(tracked(), beforeOverlay) << "D3D11On12 created the overlay's lists on its behalf";

    ComPtr<ID3D12Fence> fence;
    ASSERT_EQ(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), S_OK);
    const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ASSERT_NE(done, nullptr);
    ASSERT_EQ(native->Signal(fence.Get(), 1), S_OK);
    ASSERT_EQ(fence->SetEventOnCompletion(1, done), S_OK);
    const DWORD wait = WaitForSingleObject(done, ce::test_support::kHangLimitMs);
    CloseHandle(done);
    ASSERT_EQ(wait, WAIT_OBJECT_0);
    EXPECT_EQ(device->GetDeviceRemovedReason(), S_OK);
}

}  // namespace

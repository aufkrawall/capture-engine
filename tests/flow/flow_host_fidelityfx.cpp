// The FidelityFX side of a flow-test game, integrated like testapp/dx12_fg_switch_fsr.cpp: the runtime loaded on
// demand, the frame generation swapchain created through ffxCreateContext(FOR_HWND) with the system factory and
// the game queue, a frame generation context, and every frame ffxConfigure (frame ID, enable state, callbacks),
// the UI resource registration (GameOptions::fsrUi) and ffxDispatch(PREPARE_V2). The present
// callback copies the presented image into the swapchain buffer.

#include <atomic>
#include <cstring>
#include <limits>
#include <string>

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include "hook/d3d12/dx12_queue_identity.h"
#include "tests/flow/flow_host.h"
#include "tests/flow/queue_dispatch_probe.h"

namespace ce::flow {

struct FidelityFXGame {
    HMODULE module = nullptr;
    HMODULE gameImage = nullptr;  // GameOptions::fsrToolRuntimeCopy: the game's own image, loaded first and unused
    PfnFfxCreateContext createContext = nullptr;
    PfnFfxDestroyContext destroyContext = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    HMODULE inputTool = nullptr;
    void* savedOriginals[3]{};
    bool foreignInputs = false;
    ffxContext swapchainContext = nullptr;
    ffxContext frameGenerationContext = nullptr;
    ffxContext retiredFrameGenerationContext = nullptr;
    ffxContext auxiliaryComputeContext = nullptr;
    uint64_t auxiliaryFrameId = 1;
    bool enabled = false;
    bool presentCallback = true;
    bool keepProviderConfigureForNextFrame = false;
    std::atomic<unsigned> presentCallbackCalls{0};
    uint64_t frameId = 1;
    // GameOptions::fsrUi (two with FSRUiBuffering::kGameAlternates); read-only for AMD, like a game's HUD texture
    ComPtr<ID3D12Resource> ui[2];
    ComPtr<ID3D12Resource> suspendedUi;
    ComPtr<ID3D12DescriptorHeap> animatedUiRtv;
    ComPtr<ID3D12DescriptorHeap> hudWindowRtv;
    bool emptyUi = false;  // FSRUiResource::kEmpty: registers no resource every frame
    FSRUiBuffering uiBuffering = FSRUiBuffering::kSwapchainCopy;
    bool premultipliedUi = false;
};

namespace {

// The export's address from the image's own export directory: no GetProcAddress, so no route of CE's sees the
// lookup (OptiScaler resolves through the real kernelbase GetProcAddress).
void* ExportFromImage(HMODULE module, const char* name) {
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!directory.VirtualAddress)
        return nullptr;
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        if (std::strcmp(reinterpret_cast<const char*>(base + names[i]), name) == 0)
            return const_cast<uint8_t*>(base + functions[ordinals[i]]);
    }
    return nullptr;
}

// The game's back buffer format as the frame generation context declares it (HDR10 and scRGB included).
uint32_t FFXSurfaceFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
        default:
            return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    }
}

D3D12_RESOURCE_STATES ToD3D12State(uint32_t ffxState) {
    switch (ffxState) {
        case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS:
            return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case FFX_API_RESOURCE_STATE_COMPUTE_READ:
            return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        case FFX_API_RESOURCE_STATE_COPY_SRC:
            return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case FFX_API_RESOURCE_STATE_COPY_DEST:
            return D3D12_RESOURCE_STATE_COPY_DEST;
        case FFX_API_RESOURCE_STATE_RENDER_TARGET:
            return D3D12_RESOURCE_STATE_RENDER_TARGET;
        default:
            return D3D12_RESOURCE_STATE_COMMON;
    }
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    if (before == after)
        return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

ffxReturnCode_t GamePresentCallback(ffxCallbackDescFrameGenerationPresent* params, void* userContext) {
    static_cast<FidelityFXGame*>(userContext)->presentCallbackCalls.fetch_add(1, std::memory_order_relaxed);
    auto* list = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
    auto* source = static_cast<ID3D12Resource*>(params->currentBackBuffer.resource);
    auto* output = static_cast<ID3D12Resource*>(params->outputSwapChainBuffer.resource);
    if (!list || !source || !output || source == output)
        return FFX_API_RETURN_OK;
    const D3D12_RESOURCE_STATES sourceState = ToD3D12State(params->currentBackBuffer.state);
    const D3D12_RESOURCE_STATES outputState = ToD3D12State(params->outputSwapChainBuffer.state);
    Transition(list, source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(list, output, outputState, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(output, source);
    Transition(list, output, D3D12_RESOURCE_STATE_COPY_DEST, outputState);
    Transition(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t GameFrameGenerationCallback(ffxDispatchDescFrameGeneration* params, void* userContext) {
    auto* game = static_cast<FidelityFXGame*>(userContext);
    return game->dispatch(&game->frameGenerationContext, &params->header);
}

// As testapp/dx12_fg_switch_fsr.cpp declares its HUD: read-only, in shader-resource state, double-buffered by
// the swapchain because the game rewrites it every frame (or by the game itself: FSRUiBuffering).
void RegisterUiResource(FidelityFXGame& ffx) {
    if ((!ffx.ui[0] && !ffx.emptyUi) || (!ffx.enabled && !ffx.suspendedUi))
        return;
    const bool alternate = ffx.uiBuffering == FSRUiBuffering::kGameAlternates;
    ID3D12Resource* texture = !ffx.enabled && ffx.suspendedUi
                                  ? ffx.suspendedUi.Get()
                                  : (ffx.emptyUi ? nullptr : ffx.ui[alternate ? ffx.frameId % 2 : 0].Get());
    ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 ui{};
    ui.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12;
    if (texture)
        ui.uiResource = ffxApiGetResourceDX12(texture, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
                                              FFX_API_RESOURCE_USAGE_READ_ONLY);
    ui.flags = ffx.uiBuffering == FSRUiBuffering::kSwapchainCopy
                   ? FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING
                   : 0;
    if (ffx.premultipliedUi)
        ui.flags |= FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA;
    ffx.configure(&ffx.swapchainContext, &ui.header);
}

void ConfigureFrameGeneration(FidelityFXGame& ffx, IDXGISwapChain3* swapchain) {
    if (!ffx.frameGenerationContext)
        return;
    ffxConfigureDescFrameGeneration configure{};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.swapChain = swapchain;
    configure.presentCallback = ffx.presentCallback ? GamePresentCallback : nullptr;
    configure.presentCallbackUserContext = &ffx;
    configure.frameGenerationCallback = GameFrameGenerationCallback;
    configure.frameGenerationCallbackUserContext = &ffx;
    configure.frameGenerationEnabled = ffx.enabled;
    configure.frameID = ffx.frameId;
    ffx.configure(&ffx.frameGenerationContext, &configure.header);
}

}  // namespace

bool FlowGame::EnsureFidelityFXModuleLoaded() {
    if (fidelityfx_) {
        return true;
    }
    fidelityfx_ = new FidelityFXGame();
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string directory(path);
    directory = directory.substr(0, directory.find_last_of('\\'));
    const std::string gameImage = directory + "\\amd_fidelityfx_framegeneration_dx12.dll";
    if (fsrToolRuntimeCopy_) {
        fidelityfx_->gameImage = LoadLibraryA(gameImage.c_str());
        if (!fidelityfx_->gameImage)
            return Fail("LoadLibrary(the game's amd_fidelityfx_framegeneration_dx12.dll)",
                        HRESULT_FROM_WIN32(GetLastError()));
        fidelityfx_->module =
            LoadLibraryA((directory + "\\optiscaler\\amd_fidelityfx_framegeneration_dx12.dll").c_str());
    } else {
        fidelityfx_->module = LoadLibraryA(gameImage.c_str());
    }
    if (!fidelityfx_->module || fidelityfx_->module == fidelityfx_->gameImage)
        return Fail("LoadLibrary(amd_fidelityfx_framegeneration_dx12.dll)", HRESULT_FROM_WIN32(GetLastError()));
    if (fsrToolFFXInputs_) {
        using Installer = bool (*)(void*, void*, void**, unsigned);
        using InstallInputs = bool (*)(void**, Installer);
        const auto pause = reinterpret_cast<void (*)(bool)>(GetProcAddress(hook_, "CEFlow_PauseFFXEntryObservation"));
        const auto installer = reinterpret_cast<Installer>(GetProcAddress(hook_, "CEFlow_InstallForeignFFXEntry"));
        fidelityfx_->inputTool = LoadLibraryA((directory + "\\optiscaler\\dlssg_api_tool.dll").c_str());
        const auto install = reinterpret_cast<InstallInputs>(GetProcAddress(fidelityfx_->inputTool, "CEFake_InstallFFXInputs"));
        void* exports[] = {ExportFromImage(fidelityfx_->module, "ffxCreateContext"),
                           ExportFromImage(fidelityfx_->module, "ffxDestroyContext"),
                           ExportFromImage(fidelityfx_->module, "ffxConfigure")};
        if (!pause || !installer || !install)
            return Fail("resolving the foreign FFX input hook", E_NOINTERFACE);
        pause(true);
        const bool installed = install(exports, installer);
        pause(false);
        fidelityfx_->foreignInputs = true;
        if (!installed)
            return Fail("installing the foreign FFX input hook", E_FAIL);
        ServiceHookThread();
    } else {
        ServiceHookThread();
    }
    // Through GetProcAddress, as games resolve them (CE routes official AMD modules' exports there); a tool
    // reads its own copy's export table.
    const auto resolve = [&](const char* name) {
        if (fsrToolFFXInputs_) {
            const auto get = reinterpret_cast<void* (*)(unsigned)>(
                GetProcAddress(fidelityfx_->inputTool, "CEFake_FFXOriginal"));
            if (std::strcmp(name, "ffxCreateContext") == 0) return fidelityfx_->savedOriginals[0] = get(0);
            if (std::strcmp(name, "ffxDestroyContext") == 0) return fidelityfx_->savedOriginals[1] = get(1);
            if (std::strcmp(name, "ffxConfigure") == 0) return fidelityfx_->savedOriginals[2] = get(2);
        }
        return fsrToolRuntimeCopy_ ? ExportFromImage(fidelityfx_->module, name)
                                   : reinterpret_cast<void*>(GetProcAddress(fidelityfx_->module, name));
    };
    fidelityfx_->createContext = reinterpret_cast<PfnFfxCreateContext>(resolve("ffxCreateContext"));
    fidelityfx_->destroyContext = reinterpret_cast<PfnFfxDestroyContext>(resolve("ffxDestroyContext"));
    fidelityfx_->configure = reinterpret_cast<PfnFfxConfigure>(resolve("ffxConfigure"));
    fidelityfx_->dispatch = reinterpret_cast<PfnFfxDispatch>(resolve("ffxDispatch"));
    if (!fidelityfx_->createContext || !fidelityfx_->destroyContext || !fidelityfx_->configure ||
        !fidelityfx_->dispatch)
        return Fail("resolving the FidelityFX exports", E_NOINTERFACE);
    return true;
}

bool FlowGame::CreateFidelityFXSwapchain(const DXGI_SWAP_CHAIN_DESC1& desc, ComPtr<IDXGISwapChain1>* swapchain) {
    if (!EnsureFidelityFXModuleLoaded()) {
        return false;
    }
    FidelityFXGame& ffx = *fidelityfx_;
    DXGI_SWAP_CHAIN_DESC1 swapchainDesc = desc;
    IDXGISwapChain4* ffxSwapchain = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    create.swapchain = &ffxSwapchain;
    create.hwnd = window_;
    create.desc = &swapchainDesc;
    create.dxgiFactory = nativeFactory_.Get();
    ComPtr<ID3D12CommandQueue> innerQueue;
    ComPtr<ID3D12CommandQueue> outerQueue;
    if (fsrWrappedGameQueue_) {
        innerQueue.Attach(new FFXQueueView(queue_.Get(), ce::dx12_queue_identity::kReShadeNative));
        outerQueue.Attach(new FFXQueueView(innerQueue.Get(), ce::dx12_queue_identity::kStreamlineNative));
    }
    create.gameQueue = outerQueue ? outerQueue.Get() : queue_.Get();
    if (ffx.createContext(&ffx.swapchainContext, &create.header, nullptr) != FFX_API_RETURN_OK || !ffxSwapchain)
        return Fail("ffxCreateContext(frame generation swapchain)", E_FAIL);
    swapchain->Attach(ffxSwapchain);

    ffxCreateContextDescFrameGeneration frameGeneration{};
    frameGeneration.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    frameGeneration.displaySize = {width_, height_};
    frameGeneration.maxRenderSize = {width_, height_};
    frameGeneration.backBufferFormat = FFXSurfaceFormat(backBufferFormat_);
    if (ffx.createContext(&ffx.frameGenerationContext, &frameGeneration.header, nullptr) != FFX_API_RETURN_OK)
        return Fail("ffxCreateContext(frame generation)", E_FAIL);
    ffx.enabled = false;
    ffx.uiBuffering = fsrUiBuffering_;
    ffx.premultipliedUi = fsrTestPremultipliedUi_;
    ffx.emptyUi = fsrUi_ == FSRUiResource::kEmpty;
    if (fsrUi_ != FSRUiResource::kNone && !ffx.emptyUi && !ffx.ui[0]) {
        const bool placeholder = fsrUi_ == FSRUiResource::kPlaceholder;
        const int count = fsrUiBuffering_ == FSRUiBuffering::kGameAlternates ? 2 : 1;
        for (int i = 0; i < count; ++i) {
            ffx.ui[i] = CreateFlowTexture(device_.Get(), placeholder ? 1 : width_, placeholder ? 1 : height_,
                                          DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    if (fsrUi_ == FSRUiResource::kFullSizeWithSuspendedPlaceholder && !ffx.suspendedUi) {
        ffx.suspendedUi = CreateFlowTexture(device_.Get(), 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (fsrTestSolidUi_ && ffx.ui[0]) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = 1;
        ComPtr<ID3D12DescriptorHeap> heap;
        if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
            FAILED(allocator_->Reset()) || FAILED(list_->Reset(allocator_.Get(), nullptr)))
            return Fail("initializing the FSR test UI", E_FAIL);
        const auto view = heap->GetCPUDescriptorHandleForHeapStart();
        device_->CreateRenderTargetView(ffx.ui[0].Get(), nullptr, view);
        constexpr auto readState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Transition(list_.Get(), ffx.ui[0].Get(), readState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float color[] = {ffx.premultipliedUi ? 0.5f : 1.0f, 0.0f, 0.0f, 0.5f};
        list_->ClearRenderTargetView(view, color, 0, nullptr);
        Transition(list_.Get(), ffx.ui[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, readState);
        if (FAILED(list_->Close()))
            return Fail("closing the FSR test UI list", E_FAIL);
        ID3D12CommandList* lists[] = {list_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        WaitForGpu();
    }
    if ((fsrTestAnimatedUi_ || fsrTestHudWindow_) && ffx.ui[0]) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heapDesc.NumDescriptors = 1;
        auto& targetHeap = fsrTestHudWindow_ ? ffx.hudWindowRtv : ffx.animatedUiRtv;
        if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targetHeap))))
            return Fail("creating the FSR UI view", E_FAIL);
        device_->CreateRenderTargetView(ffx.ui[0].Get(), nullptr, targetHeap->GetCPUDescriptorHandleForHeapStart());
    }
    return true;
}

bool FlowGame::DetachForeignFFXInputs() {
    if (!fidelityfx_ || !fidelityfx_->foreignInputs)
        return true;
    const auto get = reinterpret_cast<void* (*)(unsigned)>(GetProcAddress(fidelityfx_->inputTool, "CEFake_FFXOriginal"));
    for (unsigned i = 0; i < 3; ++i) {
        if (get(i) != fidelityfx_->savedOriginals[i])
            return Fail("foreign FFX original pointer was modified", E_FAIL);
    }
    const auto detach = reinterpret_cast<bool (*)()>(GetProcAddress(hook_, "CEFlow_DetachForeignFFXEntries"));
    if (!detach || !detach())
        return Fail("detaching the foreign FFX input hook", E_FAIL);
    fidelityfx_->foreignInputs = false;
    return true;
}

bool FlowGame::WaitForFSRPresents() {
    if (!fidelityfx_ || !fidelityfx_->swapchainContext)
        return Fail("waiting for FidelityFX Presents without a swapchain", E_NOINTERFACE);
    ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait{};
    wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
    if (fidelityfx_->dispatch(&fidelityfx_->swapchainContext, &wait.header) != FFX_API_RETURN_OK)
        return Fail("ffxDispatch(waitForPresents)", E_FAIL);
    return true;
}

bool FlowGame::SetFSRFrameGeneration(bool enabled, bool presentCallback) {
    if (!fidelityfx_ || !fidelityfx_->frameGenerationContext || kind_ != SwapchainKind::kFidelityFX)
        return Fail("SetFSRFrameGeneration without a FidelityFX swapchain", E_NOINTERFACE);
    fidelityfx_->enabled = enabled;
    fidelityfx_->presentCallback = presentCallback;
    ConfigureFrameGeneration(*fidelityfx_, swapchain_.Get());
    return true;
}

bool FlowGame::DestroyFSREffectContextOnly() {
    if (!fidelityfx_ || !fidelityfx_->frameGenerationContext)
        return false;
    const auto result = fidelityfx_->destroyContext(&fidelityfx_->frameGenerationContext, nullptr);
    fidelityfx_->frameGenerationContext = nullptr;
    fidelityfx_->enabled = false;
    return result == FFX_API_RETURN_OK;
}

bool FlowGame::RecreateFSREffectContext() {
    if (!fidelityfx_ || fidelityfx_->frameGenerationContext || !fidelityfx_->createContext)
        return false;
    ffxCreateContextDescFrameGeneration frameGeneration{};
    frameGeneration.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    frameGeneration.displaySize = {width_, height_};
    frameGeneration.maxRenderSize = {width_, height_};
    frameGeneration.backBufferFormat = FFXSurfaceFormat(backBufferFormat_);
    if (fidelityfx_->createContext(&fidelityfx_->frameGenerationContext, &frameGeneration.header, nullptr) != FFX_API_RETURN_OK)
        return false;
    return true;
}

bool FlowGame::ReplaceFSREffectContextKeepingOld() {
    if (!fidelityfx_ || !fidelityfx_->frameGenerationContext || fidelityfx_->retiredFrameGenerationContext ||
        !fidelityfx_->createContext) {
        return false;
    }
    ffxContext replacement = nullptr;
    ffxCreateContextDescFrameGeneration frameGeneration{};
    frameGeneration.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    frameGeneration.displaySize = {width_, height_};
    frameGeneration.maxRenderSize = {width_, height_};
    frameGeneration.backBufferFormat = FFXSurfaceFormat(backBufferFormat_);
    if (fidelityfx_->createContext(&replacement, &frameGeneration.header, nullptr) != FFX_API_RETURN_OK ||
        !replacement) {
        return false;
    }
    fidelityfx_->retiredFrameGenerationContext = fidelityfx_->frameGenerationContext;
    fidelityfx_->frameGenerationContext = replacement;
    return true;
}

bool FlowGame::DestroyRetiredFSREffectContext() {
    if (!fidelityfx_ || !fidelityfx_->retiredFrameGenerationContext || !fidelityfx_->destroyContext)
        return false;
    const auto result = fidelityfx_->destroyContext(&fidelityfx_->retiredFrameGenerationContext, nullptr);
    fidelityfx_->retiredFrameGenerationContext = nullptr;
    return result == FFX_API_RETURN_OK;
}

bool FlowGame::SendRejectedFSRConfigure() {
    if (!fidelityfx_ || !fidelityfx_->frameGenerationContext || !fidelityfx_->configure)
        return false;
    ffxConfigureDescFrameGeneration configure{};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.swapChain = swapchain_.Get();
    // The fake rejects this frame ID before making any change. Send a valid
    // OFF/null-callback descriptor so CE exercises its bridge retirement path.
    configure.frameID = std::numeric_limits<uint64_t>::max();
    fidelityfx_->keepProviderConfigureForNextFrame = true;
    return fidelityfx_->configure(&fidelityfx_->frameGenerationContext, &configure.header) != FFX_API_RETURN_OK;
}

bool FlowGame::CreateAuxiliaryComputeFFXContext() {
    if (!EnsureFidelityFXModuleLoaded())
        return false;
    if (fidelityfx_->auxiliaryComputeContext)
        return true;
    ffxCreateContextDescFrameGeneration frameGeneration{};
    frameGeneration.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    frameGeneration.displaySize = {width_, height_};
    frameGeneration.maxRenderSize = {width_, height_};
    frameGeneration.backBufferFormat = FFXSurfaceFormat(backBufferFormat_);
    if (fidelityfx_->createContext(&fidelityfx_->auxiliaryComputeContext, &frameGeneration.header, nullptr) !=
        FFX_API_RETURN_OK) {
        return Fail("ffxCreateContext(auxiliary compute frame generation)", E_FAIL);
    }
    return true;
}

bool FlowGame::ConfigureAuxiliaryComputeFFX(bool enabled) {
    if (!fidelityfx_ || !fidelityfx_->auxiliaryComputeContext || !fidelityfx_->configure)
        return Fail("ConfigureAuxiliaryComputeFFX without an auxiliary FFX context", E_NOINTERFACE);
    ffxConfigureDescFrameGeneration configure{};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.swapChain = nullptr;
    configure.presentCallback = nullptr;
    configure.presentCallbackUserContext = nullptr;
    configure.frameGenerationCallback = nullptr;
    configure.frameGenerationCallbackUserContext = nullptr;
    configure.frameGenerationEnabled = enabled;
    configure.frameID = fidelityfx_->auxiliaryFrameId++;
    if (fidelityfx_->configure(&fidelityfx_->auxiliaryComputeContext, &configure.header) != FFX_API_RETURN_OK) {
        return Fail("ffxConfigure(auxiliary compute frame generation)", E_FAIL);
    }
    return true;
}

bool FlowGame::DestroyAuxiliaryComputeFFXContext() {
    if (!fidelityfx_ || !fidelityfx_->auxiliaryComputeContext)
        return true;
    const auto result = fidelityfx_->destroyContext(&fidelityfx_->auxiliaryComputeContext, nullptr);
    fidelityfx_->auxiliaryComputeContext = nullptr;
    if (result != FFX_API_RETURN_OK) {
        return Fail("ffxDestroyContext(auxiliary compute frame generation)", E_FAIL);
    }
    return true;
}

unsigned FlowGame::FSRAppPresentCallbackCalls() const {
    return fidelityfx_ ? fidelityfx_->presentCallbackCalls.load(std::memory_order_relaxed) : 0;
}

uint64_t FlowGame::FSRUiRegistrations(bool enabled) const {
    if (!fidelityfx_ || !fidelityfx_->module)
        return 0;
    const auto count = reinterpret_cast<uint64_t (*)(bool)>(GetProcAddress(fidelityfx_->module,
                                                                          "CEFlow_FFXUiRegistrations"));
    return count ? count(enabled) : 0;
}

bool FlowGame::ReloadForeignFFXRuntime() {
    if (!fsrToolFFXInputs_ || !UseSwapchain(SwapchainKind::kNative))
        return false;
    const HMODULE runtime = fidelityfx_->module;
    const HMODULE gameImage = fidelityfx_->gameImage;
    EndFidelityFX();
    if (!FreeLibrary(runtime) || !FreeLibrary(gameImage))
        return Fail("unloading the FidelityFX images", HRESULT_FROM_WIN32(GetLastError()));
    HMODULE remaining = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(runtime), &remaining) && remaining == runtime)
        return Fail("FidelityFX runtime stayed pinned after unload", E_FAIL);
    ServiceHookThread();
    return UseSwapchain(SwapchainKind::kFidelityFX);
}

void FlowGame::SubmitFidelityFXFrame() {
    FidelityFXGame& ffx = *fidelityfx_;
    if ((ffx.animatedUiRtv || ffx.hudWindowRtv) && ffx.ui[0]) {
        constexpr auto readState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Transition(list_.Get(), ffx.ui[0].Get(), readState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (ffx.hudWindowRtv) {
            const auto rtv = ffx.hudWindowRtv->GetCPUDescriptorHandleForHeapStart();
            const float transparent[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            list_->ClearRenderTargetView(rtv, transparent, 0, nullptr);
            const float hudColor[4] = {ffx.premultipliedUi ? 0.5f : 1.0f, 0.0f, 0.0f, 0.5f};
            // A HUD element in the frame's bottom-right corner, half of it past the edge, far from the panel.
            const auto w = static_cast<LONG>(width_), h = static_cast<LONG>(height_);
            const D3D12_RECT hudRect{w - 40, h - 40, w + 40, h + 40};
            list_->ClearRenderTargetView(rtv, hudColor, 1, &hudRect);
        } else {
            const float red = frame_ % 2 == 0 ? 1.0f : 0.0f;
            const float color[] = {red, 0.0f, 0.0f, 0.5f};
            list_->ClearRenderTargetView(ffx.animatedUiRtv->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
        }
        Transition(list_.Get(), ffx.ui[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, readState);
    }
    ++ffx.frameId;
    if (ffx.keepProviderConfigureForNextFrame) {
        ffx.keepProviderConfigureForNextFrame = false;
    } else {
        ConfigureFrameGeneration(ffx, swapchain_.Get());
    }
    RegisterUiResource(ffx);
    ffxDispatchDescFrameGenerationPrepareV2 prepare{};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.frameID = ffx.frameId;
    prepare.commandList = list_.Get();
    prepare.renderSize = {width_, height_};
    prepare.motionVectorScale = {1.0f, 1.0f};
    prepare.frameTimeDelta = 6.9f;
    prepare.cameraNear = 0.1f;
    prepare.cameraFar = 1000.0f;
    prepare.cameraFovAngleVertical = 1.0f;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.depth = ffxApiGetResourceDX12(depth_.Get(), FFX_API_RESOURCE_STATE_COMMON);
    prepare.motionVectors = ffxApiGetResourceDX12(motionVectors_.Get(), FFX_API_RESOURCE_STATE_COMMON);
    if (ffx.frameGenerationContext) {
        ffx.dispatch(&ffx.frameGenerationContext, &prepare.header);
    }
}

void FlowGame::DestroyFidelityFXContexts() {
    if (!fidelityfx_)
        return;
    if (fidelityfx_->auxiliaryComputeContext)
        fidelityfx_->destroyContext(&fidelityfx_->auxiliaryComputeContext, nullptr);
    if (fidelityfx_->retiredFrameGenerationContext)
        fidelityfx_->destroyContext(&fidelityfx_->retiredFrameGenerationContext, nullptr);
    if (fidelityfx_->frameGenerationContext)
        fidelityfx_->destroyContext(&fidelityfx_->frameGenerationContext, nullptr);
    if (fidelityfx_->swapchainContext)
        fidelityfx_->destroyContext(&fidelityfx_->swapchainContext, nullptr);
    fidelityfx_->enabled = false;
}

// The runtime module stays loaded with the hook, as a game keeps it until exit.
void FlowGame::EndFidelityFX() {
    DestroyFidelityFXContexts();
    DetachForeignFFXInputs();
    delete fidelityfx_;
    fidelityfx_ = nullptr;
}

}  // namespace ce::flow

// Exported FidelityFX entry points, included by ffx_framegeneration.cpp.

namespace ce::flow::fake {
namespace {

uint64_t LocalUiRegistrations(bool enabled) {
    std::lock_guard<std::mutex> lock(g_configMutex);
    return enabled ? g_uiRegistrationsEnabled : g_uiRegistrationsDisabled;
}

ffxReturnCode_t LocalCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                   const ffxAllocationCallbacks*) {
    if (!context || !desc)
        return FFX_API_RETURN_ERROR_PARAMETER;
    if (const auto* forHwnd = FindHeader(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12))
        return CreateSwapchainContext(
            context, *reinterpret_cast<const ffxCreateContextDescFrameGenerationSwapChainForHwndDX12*>(forHwnd));
    if (FindHeader(desc, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)) {
        *context = new FrameGenerationContext();
        Log(kModule, "ffxCreateContext(frame generation) -> %p", *context);
        return FFX_API_RETURN_OK;
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t LocalDestroyContext(ffxContext* context, const ffxAllocationCallbacks*) {
    if (!context || !*context)
        return FFX_API_RETURN_ERROR_PARAMETER;
    auto* base = static_cast<Context*>(*context);
    Log(kModule, "ffxDestroyContext(%p kind=%u)", base, static_cast<uint32_t>(base->kind));
    if (base->kind == ContextKind::kSwapchain) {
        std::lock_guard<std::mutex> lock(g_contextMutex);
        if (g_swapchainContext == base) {
            g_swapchainContext = nullptr;
            std::lock_guard<std::mutex> configLock(g_configMutex);
            g_config.ui = {};
            g_config.uiFlags = 0;
            g_config.uiOwner.Reset();
        }
    } else {
        std::lock_guard<std::mutex> lock(g_configMutex);
        // Destroying an effect context stops generation, and any callback associated with the
        // destroyed effect context must not be invoked on subsequent presents.
        g_config.enabled = false;
        g_config.frameGenerationCallback = nullptr;
        g_config.frameGenerationCallbackUserContext = nullptr;
        g_config.presentCallback = nullptr;
        g_config.presentCallbackUserContext = nullptr;
    }
    delete base;
    *context = nullptr;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t LocalConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    if (!context || !*context || !desc)
        return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION) {
        const auto& configure = *reinterpret_cast<const ffxConfigureDescFrameGeneration*>(desc);
        if (configure.frameID == UINT64_MAX)
            return FFX_API_RETURN_ERROR_PARAMETER;
        std::lock_guard<std::mutex> lock(g_configMutex);
        if (configure.frameGenerationEnabled != g_config.enabled ||
            configure.presentCallback != g_config.presentCallback)
            Log(kModule, "ffxConfigure(frame generation) enabled=%d presentCallback=%p (was enabled=%d) frameID=%llu",
                configure.frameGenerationEnabled ? 1 : 0, reinterpret_cast<void*>(configure.presentCallback),
                g_config.enabled ? 1 : 0, static_cast<unsigned long long>(configure.frameID));
        g_config.enabled = configure.frameGenerationEnabled;
        g_config.presentCallback = configure.presentCallback;
        g_config.presentCallbackUserContext = configure.presentCallbackUserContext;
        g_config.frameGenerationCallback = configure.frameGenerationCallback;
        g_config.frameGenerationCallbackUserContext = configure.frameGenerationCallbackUserContext;
        return FFX_API_RETURN_OK;
    }
    if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_REGISTERUIRESOURCE_DX12) {
        const auto& ui = *reinterpret_cast<const ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12*>(desc);
        std::lock_guard<std::mutex> lock(g_configMutex);
        ++(g_config.enabled ? g_uiRegistrationsEnabled : g_uiRegistrationsDisabled);
        if (ui.uiResource.resource != g_config.ui.resource)
            Log(kModule, "ffxConfigure(register UI resource) %p (%ux%u state=0x%X) was %p", ui.uiResource.resource,
                ui.uiResource.description.width, ui.uiResource.description.height, ui.uiResource.state,
                g_config.ui.resource);
        g_config.ui = ui.uiResource;
        g_config.uiOwner = static_cast<ID3D12Resource*>(ui.uiResource.resource);
        g_config.uiFlags = ui.flags;
        return FFX_API_RETURN_OK;
    }
    return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t LocalDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    if (!context || !*context || !desc)
        return FFX_API_RETURN_ERROR_PARAMETER;
    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION) {
        std::lock_guard<std::mutex> lock(g_contextMutex);
        if (!g_swapchainContext || !g_swapchainContext->proxy)
            return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        return g_swapchainContext->proxy->RecordGeneration(
            *reinterpret_cast<const ffxDispatchDescFrameGeneration*>(desc));
    }
    if (desc->type == FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12) {
        auto* base = static_cast<Context*>(*context);
        if (base->kind != ContextKind::kSwapchain)
            return FFX_API_RETURN_ERROR_PARAMETER;
        static_cast<SwapchainContext*>(base)->proxy->WaitForPresents();
    }
    // PREPARE(_V2) and the rest need no work here.
    return FFX_API_RETURN_OK;
}

#ifndef CE_FLOW_FFX_DRIVER_BACKEND_DLL
struct DriverDelegatedBackend {
    using UiRegistrationsFn = uint64_t (*)(bool);
    using CreateContextFn = ffxReturnCode_t (*)(ffxContext*, ffxCreateContextDescHeader*,
                                                const ffxAllocationCallbacks*);
    using DestroyContextFn = ffxReturnCode_t (*)(ffxContext*, const ffxAllocationCallbacks*);
    using ConfigureFn = ffxReturnCode_t (*)(ffxContext*, const ffxConfigureDescHeader*);
    using DispatchFn = ffxReturnCode_t (*)(ffxContext*, const ffxDispatchDescHeader*);

    HMODULE module = nullptr;
    UiRegistrationsFn uiRegistrations = nullptr;
    CreateContextFn createContext = nullptr;
    DestroyContextFn destroyContext = nullptr;
    ConfigureFn configure = nullptr;
    DispatchFn dispatch = nullptr;
    bool attempted = false;
    bool loaded = false;
};

std::mutex g_driverBackendMutex;
DriverDelegatedBackend g_driverBackend;

bool WantsDriverBackend() {
    return ScenarioCount("CE_FLOW_FFX_DRIVER_BACKEND") != 0;
}

const DriverDelegatedBackend* AcquireDriverBackend() {
    std::lock_guard<std::mutex> lock(g_driverBackendMutex);
    if (!g_driverBackend.attempted) {
        g_driverBackend.attempted = true;
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(nullptr, path, MAX_PATH) != 0) {
            std::string dir(path);
            const size_t slash = dir.find_last_of('\\');
            if (slash != std::string::npos) {
                const std::string dllPath = dir.substr(0, slash) + "\\driver\\amdxcffx64.dll";
                g_driverBackend.module = LoadLibraryA(dllPath.c_str());
                if (g_driverBackend.module) {
                    g_driverBackend.uiRegistrations = reinterpret_cast<DriverDelegatedBackend::UiRegistrationsFn>(
                        GetProcAddress(g_driverBackend.module, "CEFlow_AmdxcFfxUiRegistrations"));
                    g_driverBackend.createContext = reinterpret_cast<DriverDelegatedBackend::CreateContextFn>(
                        GetProcAddress(g_driverBackend.module, "CEFlow_AmdxcFfxCreateContext"));
                    g_driverBackend.destroyContext = reinterpret_cast<DriverDelegatedBackend::DestroyContextFn>(
                        GetProcAddress(g_driverBackend.module, "CEFlow_AmdxcFfxDestroyContext"));
                    g_driverBackend.configure = reinterpret_cast<DriverDelegatedBackend::ConfigureFn>(
                        GetProcAddress(g_driverBackend.module, "CEFlow_AmdxcFfxConfigure"));
                    g_driverBackend.dispatch = reinterpret_cast<DriverDelegatedBackend::DispatchFn>(
                        GetProcAddress(g_driverBackend.module, "CEFlow_AmdxcFfxDispatch"));
                    g_driverBackend.loaded = g_driverBackend.uiRegistrations && g_driverBackend.createContext &&
                                             g_driverBackend.destroyContext && g_driverBackend.configure &&
                                             g_driverBackend.dispatch;
                    Log(kModule, "driver-delegated backend %s loaded=%d (%p)", dllPath.c_str(),
                        g_driverBackend.loaded ? 1 : 0, g_driverBackend.module);
                } else {
                    Log(kModule, "failed to load driver-delegated backend %s (err=%lu)", dllPath.c_str(),
                        static_cast<unsigned long>(GetLastError()));
                }
            }
        }
    }
    return g_driverBackend.loaded ? &g_driverBackend : nullptr;
}
#endif

}  // namespace
}  // namespace ce::flow::fake

using namespace ce::flow::fake;

#ifdef CE_FLOW_FFX_DRIVER_BACKEND_DLL

extern "C" __declspec(dllexport) uint64_t CEFlow_AmdxcFfxUiRegistrations(bool enabled) {
    return LocalUiRegistrations(enabled);
}

extern "C" __declspec(dllexport) ffxReturnCode_t CEFlow_AmdxcFfxCreateContext(ffxContext* context,
                                                                              ffxCreateContextDescHeader* desc,
                                                                              const ffxAllocationCallbacks* alloc) {
    return LocalCreateContext(context, desc, alloc);
}

extern "C" __declspec(dllexport) ffxReturnCode_t CEFlow_AmdxcFfxDestroyContext(ffxContext* context,
                                                                               const ffxAllocationCallbacks* alloc) {
    return LocalDestroyContext(context, alloc);
}

extern "C" __declspec(dllexport) ffxReturnCode_t CEFlow_AmdxcFfxConfigure(ffxContext* context,
                                                                          const ffxConfigureDescHeader* desc) {
    return LocalConfigure(context, desc);
}

extern "C" __declspec(dllexport) ffxReturnCode_t CEFlow_AmdxcFfxDispatch(ffxContext* context,
                                                                         const ffxDispatchDescHeader* desc) {
    return LocalDispatch(context, desc);
}

#else

extern "C" __declspec(dllexport) uint64_t CEFlow_FFXUiRegistrations(bool enabled) {
    if (WantsDriverBackend()) {
        if (const auto* backend = AcquireDriverBackend())
            return backend->uiRegistrations(enabled);
        return 0;
    }
    return LocalUiRegistrations(enabled);
}

extern "C" FFX_API_ENTRY ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc,
                                                          const ffxAllocationCallbacks* alloc) {
    if (WantsDriverBackend()) {
        const auto* backend = AcquireDriverBackend();
        return backend ? backend->createContext(context, desc, alloc) : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    return LocalCreateContext(context, desc, alloc);
}

extern "C" FFX_API_ENTRY ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* alloc) {
    if (WantsDriverBackend()) {
        const auto* backend = AcquireDriverBackend();
        return backend ? backend->destroyContext(context, alloc) : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    return LocalDestroyContext(context, alloc);
}

extern "C" FFX_API_ENTRY ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc) {
    if (WantsDriverBackend()) {
        const auto* backend = AcquireDriverBackend();
        return backend ? backend->configure(context, desc) : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    return LocalConfigure(context, desc);
}

extern "C" FFX_API_ENTRY ffxReturnCode_t ffxQuery(ffxContext*, ffxQueryDescHeader*) {
    return FFX_API_RETURN_OK;
}

extern "C" FFX_API_ENTRY ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc) {
    if (WantsDriverBackend()) {
        const auto* backend = AcquireDriverBackend();
        return backend ? backend->dispatch(context, desc) : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    return LocalDispatch(context, desc);
}

#endif

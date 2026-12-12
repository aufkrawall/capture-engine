#include "graphics_driver_transport.h"

#include <dxgi.h>

#include <atomic>

#include "dxgi_shared.h"
#include "hook/present/present_origin.h"
#include "hook/runtime/hook_common.h"
#include "hook/overlay/overlay_compat_detail/module_address_cache.h"
#include "hook/runtime/module_set_generation.h"

namespace DXGIShared {
namespace {

namespace transport = ce::graphics_driver_transport;

// {5C0E7A51-2B7D-4D1E-9F43-6A0C2D9B8E17}
constexpr GUID kGraphicsDriverTransportGuid = {
    0x5c0e7a51, 0x2b7d, 0x4d1e, {0x9f, 0x43, 0x6a, 0x0c, 0x2d, 0x9b, 0x8e, 0x17}};

// Every ICD export kind seen presenting in this process. Zero keeps every query on one relaxed load.
std::atomic<uint8_t> g_observedIcdExports{0};
std::atomic<uint32_t> g_taggedSwapchains{0};

bool ModuleExportsAny(HMODULE module, const char* const* names, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (GetProcAddress(module, names[i]) != nullptr)
            return true;
    }
    return false;
}

const char* IcdExportsName(uint8_t icdExports) {
    const bool vulkan = (icdExports & transport::kVulkanIcdExports) != 0;
    const bool opengl = (icdExports & transport::kOpenGLIcdExports) != 0;
    return vulkan && opengl ? "vulkan+opengl" : vulkan ? "vulkan" : opengl ? "opengl" : "none";
}

}  // namespace

uint8_t ClassifyGraphicsDriverModule(HMODULE module) {
    if (!module)
        return transport::kNoIcdExports;
    uint8_t exports = transport::kNoIcdExports;
    if (ModuleExportsAny(module, transport::kVulkanIcdExportNames, std::size(transport::kVulkanIcdExportNames)))
        exports |= transport::kVulkanIcdExports;
    if (ModuleExportsAny(module, transport::kOpenGLIcdExportNames, std::size(transport::kOpenGLIcdExportNames)))
        exports |= transport::kOpenGLIcdExports;
    return exports;
}

void NotePresentFromGraphicsDriver(IDXGISwapChain* swapchain, uint8_t icdExports, const char* moduleName) {
    if (!swapchain || icdExports == transport::kNoIcdExports)
        return;
    const uint8_t previousExports = g_observedIcdExports.fetch_or(icdExports, std::memory_order_acq_rel);
    uint8_t stored = 0;
    UINT storedSize = sizeof(stored);
    if (SUCCEEDED(swapchain->GetPrivateData(kGraphicsDriverTransportGuid, &storedSize, &stored)) &&
        storedSize == sizeof(stored) && stored == icdExports) {
        return;
    }
    const HRESULT hr = swapchain->SetPrivateData(kGraphicsDriverTransportGuid, sizeof(icdExports), &icdExports);
    const uint32_t tagged = g_taggedSwapchains.fetch_add(1, std::memory_order_relaxed) + 1;
    // One line per swapchain the driver presents (a handful per session); a failed tag says what it costs.
    if (tagged <= 16 || (tagged & (tagged - 1)) == 0) {
        const transport::DriverApi api = ObservedGraphicsDriverTransportApi();
        HookLogImportant(
            "[DRIVER TRANSPORT] sc=%p presented by graphics driver %s (icd=%s api=%s firstInProcess=%d tagged=%u "
            "hr=0x%08lX): CE pacing, frame-latency and buffer-count overrides stay off it; overlay and capture "
            "stay on%s",
            static_cast<void*>(swapchain), moduleName && moduleName[0] ? moduleName : "unknown",
            IcdExportsName(icdExports), transport::PerfApiName(api) ? transport::PerfApiName(api) : "none",
            previousExports == 0 ? 1 : 0, tagged, static_cast<unsigned long>(hr),
            IsVulkanActive() ? " (the CE Vulkan layer owns this process too)"
                             : " (no CE Vulkan layer: CE attached after the game created its Vulkan/GL instance, "
                               "or the layer is not registered for it)");
    }
}

bool IsGraphicsDriverTransportSwapchain(IDXGISwapChain* swapchain) {
    if (!swapchain || g_observedIcdExports.load(std::memory_order_relaxed) == 0)
        return false;
    uint8_t stored = 0;
    UINT storedSize = sizeof(stored);
    return SUCCEEDED(swapchain->GetPrivateData(kGraphicsDriverTransportGuid, &storedSize, &stored)) &&
           storedSize == sizeof(stored) && stored != transport::kNoIcdExports;
}

bool IsPresentationOwnedByGraphicsRuntime(IDXGISwapChain* swapchain) {
    // The cheap process-wide answer first: most presents end here.
    const bool vulkanLayer = IsVulkanActive();
    return transport::IsPresentationOwnedByGraphicsRuntime(
        vulkanLayer, !vulkanLayer && IsGraphicsDriverTransportSwapchain(swapchain));
}

transport::DriverApi ObservedGraphicsDriverTransportApi() {
    const uint8_t exports = g_observedIcdExports.load(std::memory_order_acquire);
    if (exports == transport::kNoIcdExports)
        return transport::DriverApi::kNone;
    // Per frame (overlay label, perf row): the loader lookups are kept until a module comes or goes.
    static std::atomic<unsigned long long> s_vulkanGeneration{0};
    static std::atomic<bool> s_vulkanLoaded{false};
    static std::atomic<unsigned long long> s_openglGeneration{0};
    static std::atomic<bool> s_openglLoaded{false};
    namespace address_cache = ce::overlay_compat::module_address_cache;
    const unsigned long long modules = address_cache::IsEnabled() ? address_cache::ModuleSetGeneration() : 0;
    const bool vulkanLoaded = CachedForModuleSet(modules, s_vulkanGeneration, s_vulkanLoaded,
                                                 [] { return GetModuleHandleA("vulkan-1.dll") != nullptr; });
    const bool openglLoaded = CachedForModuleSet(modules, s_openglGeneration, s_openglLoaded,
                                                 [] { return GetModuleHandleA("opengl32.dll") != nullptr; });
    return transport::ResolveDriverApi(exports, vulkanLoaded, openglLoaded);
}

bool IsSwapchainCreationRequestedByGraphicsDriver() {
    return ResolveIcdExportsOfCurrentCaller() != transport::kNoIcdExports;
}

}  // namespace DXGIShared

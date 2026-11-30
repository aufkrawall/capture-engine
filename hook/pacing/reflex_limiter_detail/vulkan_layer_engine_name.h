#pragma once

// The Vulkan layer's half of the engine-name fact, read back into this DLL.
//
// `inline ReflexLimiter g_ReflexLimiter` is one object per module: the Vulkan layer
// (VK_LAYER_CE_overlay.dll) and the capture hook DLL (capture_hook_x64.dll) each carry their own
// copy. The instance engine name that answers the fact is read in the layer, at vkCreateInstance.
// The only consumer that needs what the fact serves - ArmNgxDrsOverridesIfConfigured ->
// EnsureNvApiQueryInterfaceInterception, gated by IsNvApiConsumerRoutingWanted() - lives in this
// DLL, and in a process that presents on Vulkan no Direct3D device is ever handed over here, so
// ReflexLimiter::Init() would defer until its budget ran out and the requested interception would
// never be installed.
//
// Both orders are covered without polling: the layer pushes the name at vkCreateInstance
// (CEHookNoteVulkanApplicationEngineName, resolved in the layer), which is the usual order, and this
// reads the name the layer stored through its export for the other one - a hook DLL that arrives
// after the instance already exists. Same route as every other reach into the resident layer:
// GetModuleHandle plus GetProcAddress over both arch names, no load, no IPC, no file mapping
// (hook/present/vulkan_layer_metering_bridge.h).
//
// The layer is the provider and must never resolve its own export, so the reader is compiled out of
// layer builds; the storage and the push live in hook/vulkan_layer/vulkan_reflex_limiter.h.

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace ce::vulkan_layer_engine_name {

// The one size the two modules agree on: the layer stores at most this many bytes of
// VkApplicationInfo::pEngineName and the hook DLL offers a buffer of the same size, so a stored name
// always fits. A caller's smaller buffer answers "no name" instead of a truncated one - a cut-off
// "vkd3d" would read as a native engine.
constexpr uint32_t kMaxApplicationEngineNameBytes = 128;

#if !defined(VK_LAYER_CE_OVERLAY)

// The layer's getter (hook/vulkan_layer/layer_wsi_surface_bridge.h): TRUE and the complete
// NUL-terminated name in `buffer` once an instance has named its engine, FALSE otherwise.
using ApplicationEngineNameFn = BOOL (*)(char*, uint32_t);

inline ApplicationEngineNameFn ResolveApplicationEngineNameQuery() {
    HMODULE layer = GetModuleHandleW(L"VK_LAYER_CE_overlay_x86.dll");
    if (!layer)
        layer = GetModuleHandleW(L"VK_LAYER_CE_overlay.dll");
    if (!layer)
        return nullptr;
    return reinterpret_cast<ApplicationEngineNameFn>(
        GetProcAddress(layer, "CEVulkanLayerApplicationEngineName"));
}

// Fails closed: without a resident layer nothing in this process read an engine name, so the caller
// keeps the fact unknown and asks again. Cached once found and re-resolved until then, because a
// cached miss from before the layer was mapped must not hide the answer for the rest of the process.
//
// This is reachable from ReflexLimiter::Init() under the nvapi64.dll load notification, i.e. with
// the loader lock held, so it stays two module lookups on a miss and one cached pointer on a hit -
// no logging, no file I/O, nothing that waits.
inline bool QueryApplicationEngineName(char* buffer, uint32_t capacity) {
    static std::atomic<ApplicationEngineNameFn> query{nullptr};
    ApplicationEngineNameFn resolved = query.load(std::memory_order_acquire);
    if (!resolved) {
        resolved = ResolveApplicationEngineNameQuery();
        if (!resolved)
            return false;
        query.store(resolved, std::memory_order_release);
    }
    return resolved(buffer, capacity) == TRUE;
}

#endif  // VK_LAYER_CE_OVERLAY

}  // namespace ce::vulkan_layer_engine_name

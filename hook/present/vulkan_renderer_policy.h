#pragma once

#include <cstdint>

// Evidence-based Vulkan renderer decision for the DXGI/D3D hook paths.
//
// A process that merely loads vulkan-1.dll is not necessarily a Vulkan app:
// UE5 titles load it as a transitive dependency even when rendering through
// D3D12 (RoboCop: Rogue City session installed/captureengine/logs/20260809_134642
// reproduced exactly this: the DXGI present path latched "Vulkan active" from
// module presence and bypassed the whole DX12 overlay pipeline).  Hook
// installation and the present/resize paths must therefore treat Vulkan as
// active only when there is real Vulkan ownership (VK_LAYER_CE_overlay active)
// or when vulkan-1.dll is loaded without any D3D usage evidence.

namespace ce::vulkan_renderer_policy {

// D3D usage evidence: a real D3D12 device, a D3D11/10 device, legacy D3D
// modules (d3d9/d3d8/ddraw), or presence of the D3D12/D3D11 runtime DLLs.
// DXVK's d3d11.dll is a Vulkan front-end, so under DXVK only a real D3D12
// device counts as D3D evidence.
inline bool HasD3DUsageEvidence(bool dxvkD3D11WrapperLoaded, bool d3d12DeviceCreated,
                                bool d3d11Or10DeviceCreated, bool legacyD3DLoaded,
                                bool d3d12DllPresent, bool d3d11DllPresent) {
    if (dxvkD3D11WrapperLoaded) {
        return d3d12DeviceCreated;
    }
    return d3d12DeviceCreated || d3d11Or10DeviceCreated || legacyD3DLoaded ||
           d3d12DllPresent || d3d11DllPresent;
}

// Whether Vulkan should be treated as the active renderer for DXGI/D3D hook
// and present-path decisions.
inline bool ShouldTreatVulkanAsActiveRenderer(bool vulkanModuleLoaded, bool vulkanLayerOwned,
                                              bool d3dUsageEvidence) {
    if (vulkanLayerOwned) {
        return true;
    }
    if (!vulkanModuleLoaded) {
        return false;
    }
    return !d3dUsageEvidence;
}

// The resident CE Vulkan layer is stronger startup evidence than vulkan-1.dll
// alone.  It has already negotiated into this process and owns the renderer
// before the injected hook's IPC connection and periodic renderer decision are
// available.  Installing speculative D3D/DXGI hooks in that window can mutate
// the Vulkan driver's private WSI-to-DXGI objects.
inline bool ShouldInstallEarlyD3DDXGIHooks(bool vulkanLayerModuleLoaded) {
    return !vulkanLayerModuleLoaded;
}

// Runtime DLL presence is not proof of D3D12 use. A legacy client, a translation
// front-end, or a Vulkan title whose CE Vulkan layer has already negotiated into the
// process (before its first vkCreateSwapchainKHR publishes vulkanLayerClaim) can load
// d3d12.dll transitively or through the ICD's DXGI transport. Do not create a
// speculative DX12 device/swapchain or start the DX12 watchdog in that window;
// confirmed D3D12 device evidence wins.
inline bool ShouldSuppressSpeculativeDX12Bootstrap(bool d3d12DeviceCreated,
                                                   bool nonSystemD3D11Runtime,
                                                   bool nonSystemD3D9Runtime,
                                                   bool vulkanLayerModuleLoaded = false) {
    return !d3d12DeviceCreated &&
           (nonSystemD3D11Runtime || nonSystemD3D9Runtime || vulkanLayerModuleLoaded);
}

// Whether D3D11 hooks should be initialized.
//
// When a confirmed native legacy renderer (such as native D3D9 or DirectDraw) is actively
// creating devices/interfaces in the process, CE's internal legacy capture paths load
// system32\d3d11.dll to provide shared-texture capture interop. That internal load must
// NOT trigger DX11Hook::Init() (which creates a synthetic window, swap chain, and WARP
// device mid-game) unless actual D3D11/10 device creation by the application was observed.
inline bool ShouldInstallD3D11Hooks(bool vulkanActive, bool hookAlreadyInstalled,
                                    bool d3d11Or10DllPresent, bool d3d11Or10DeviceCreated,
                                    bool d3d12DeviceCreated,
                                    bool confirmedNativeLegacyRendererActive) {
    if (vulkanActive || hookAlreadyInstalled || !d3d11Or10DllPresent) {
        return false;
    }
    if (confirmedNativeLegacyRendererActive && !d3d11Or10DeviceCreated) {
        return false;
    }
    return d3d11Or10DeviceCreated || !d3d12DeviceCreated;
}

// Whether DX11Hook::Init may create a synthetic WARP D3D10/D3D11 temp swapchain
// to probe pre-existing DXGI swapchains.
//
// Even when D3D11CreateDeviceAndSwapChain's entry patch is bypassed, d3d11.dll
// still calls DXGI factory CreateSwapChain internally. When a frame-generation
// interposer/runtime (sl.interposer.dll, FidelityFX FG, XeFG) is loaded, or when
// a non-system DXGI proxy is loaded in a D3D12-capable process before any app
// D3D11/10 device exists, that synthetic WARP swapchain enters the interposer or
// proxy during startup (only to be rejected by DXGIShared::InstallHooks as a
// proxy vtable) and risks disrupting runtime/FG initialization (Alan Wake 2 +
// OptiScaler + DLSS Enabler, session dargo4).
//
// Skipping the synthetic probe leaves passive D3D11/D3D10 IAT and export hooks
// active so real application D3D11/10 devices and swapchains are still hooked on
// creation, while pure late-injected D3D11/D3D10 apps keep the WARP probe.
inline bool ShouldRunD3D11TempSwapchainProbe(bool frameGenerationRuntimeLoaded,
                                             bool nonSystemDxgiProxyLoaded,
                                             bool d3d12DllPresent,
                                             bool d3d11Or10DeviceCreated) {
    if (frameGenerationRuntimeLoaded) {
        return false;
    }
    if (nonSystemDxgiProxyLoaded && d3d12DllPresent && !d3d11Or10DeviceCreated) {
        return false;
    }
    return true;
}

// DX9Hook::Init discovers vtable addresses by creating a synthetic D3D9
// factory and device.  That is safe only for the native runtime.  A Vulkan-
// owned or non-system D3D9 translation runtime may initialize a second global
// renderer (RTX Remix is one such split-runtime topology), so those paths must
// use the real-object IAT/Vulkan interception instead of active probing.
inline bool ShouldBootstrapD3D9Hooks(bool vulkanActive, bool nonSystemD3D9Runtime,
                                     bool hookAlreadyInstalled, bool d3d12ActuallyUsed,
                                     bool d3d11DllLoaded, bool d3d9DllLoaded) {
    return !vulkanActive && !nonSystemD3D9Runtime && !hookAlreadyInstalled &&
           !d3d12ActuallyUsed && !d3d11DllLoaded && d3d9DllLoaded;
}

// Split-renderer applications can keep their explicitly profiled client in
// one process while a direct child owns the final Vulkan swapchain. The child
// inherits layer eligibility only from the host's current source PID or the
// exact profile target published before injection, and that parent executable
// must itself still match the published whitelist. Requiring both PID and name
// proof prevents unrelated Vulkan helpers, launchers, and stale PID reuse from
// broadening an executable-name profile.
//
// The PID half is decided first and on its own: the negotiation gate runs in
// every Vulkan process on the machine, and only a process whose parent PID is a
// published identity may spend anything on resolving the parent's name.
inline bool IsParentAPublishedTarget(uint32_t currentParentPid, uint32_t activeSourcePid,
                                     uint32_t profileTargetPid) {
    return currentParentPid != 0 &&
           (currentParentPid == activeSourcePid || currentParentPid == profileTargetPid);
}

inline bool ShouldEnableVulkanLayerForProfile(bool currentProcessWhitelisted,
                                              uint32_t currentParentPid,
                                              uint32_t activeSourcePid,
                                              uint32_t profileTargetPid,
                                              bool parentProcessWhitelisted) {
    if (currentProcessWhitelisted) {
        return true;
    }
    return IsParentAPublishedTarget(currentParentPid, activeSourcePid, profileTargetPid) &&
           parentProcessWhitelisted;
}

// The layer publishes only a child PID whose parent identity passed the proof
// above. The ordinary hook DLL may then initialize process-local graphics
// runtime overrides in that exact renderer without adding its executable name
// to the user's whitelist.
inline bool IsPublishedInheritedRenderer(uint32_t currentProcessPid,
                                         uint32_t publishedRendererPid) {
    return currentProcessPid != 0 && currentProcessPid == publishedRendererPid;
}

// The profiled client remains the capture/config identity in a split process.
// A renderer-side helper hook must never steal sourcePid from that parent.
inline bool ShouldPublishHookAsSource(bool inheritedRenderer) {
    return !inheritedRenderer;
}

// A hook publishes its process once. When the game after it ends, nobody would name the one that still runs: it takes
// the vacant place when its window is in front. A launcher or game in the background leaves it vacant, as the desktop
// is what the user then records.
inline bool ShouldClaimVacantSource(bool inheritedRenderer, uint32_t foregroundPid, uint32_t currentPid) {
    return ShouldPublishHookAsSource(inheritedRenderer) && currentPid != 0 && foregroundPid == currentPid;
}

// Once a child renderer is known, process-local NGX/Streamline work belongs
// there alone. Before that evidence exists, retain the ordinary single-process
// behavior.
//
// The claim only ever speaks for the process tree it was published in, so the
// published client PID is part of the answer: only that exact client stands
// down for its own renderer. A claim left behind by a previous game - the
// publisher is the only party that can clear it, and a terminated renderer
// never runs its layer shutdown - must not disarm the next game's redirect,
// preload, and indicator. A claim without a client PID cannot be scoped, so it
// keeps the conservative pre-scoping answer.
inline bool ShouldApplyProcessLocalRuntimeOverrides(uint32_t currentProcessPid,
                                                    uint32_t publishedRendererPid,
                                                    uint32_t publishedClientPid) {
    if (publishedRendererPid == 0 || currentProcessPid == publishedRendererPid) {
        return true;
    }
    if (publishedClientPid == 0) {
        return false;
    }
    return currentProcessPid != publishedClientPid;
}

} // namespace ce::vulkan_renderer_policy

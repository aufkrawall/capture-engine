#pragma once

// A DXGI swapchain that a Vulkan or OpenGL driver (ICD) created and presents on the game's behalf.
// Header-only so the unit tests drive it directly; the per-process state lives in graphics_driver_transport.h.
//
// NVIDIA's ICD (and others) can back a VkSwapchainKHR or a GL window with a DXGI flip swapchain of its own
// ("Vulkan/OpenGL present method: prefer layered on DXGI"). The game never sees that swapchain. CE's Vulkan
// layer normally owns such a process and the DXGI hooks pass through (IsVulkanActive), but a layer only loads at
// vkCreateInstance: when CE attaches to a running game (late inject) the DXGI hooks are all CE has, and the
// driver's swapchain looked like the game's own D3D12 one (session 20261212_092059: overlay labelled "DX12",
// RTSS "Vulkan"). The presenter is recognised by what its module exports, never by its file name, so every
// vendor's ICD is covered and a translation layer (DXVK, vkd3d) that merely calls into one is not.

#include <cstdint>

namespace ce::graphics_driver_transport {

// What a module exports that only a graphics driver's ICD exports. The loaders (vulkan-1.dll, opengl32.dll),
// Vulkan layers and translation layers export the application-facing entry points, never these.
enum IcdExports : uint8_t {
    kNoIcdExports = 0,
    kVulkanIcdExports = 1u << 0,  // vk_icdGetInstanceProcAddr / vk_icdNegotiateLoaderICDInterfaceVersion
    kOpenGLIcdExports = 1u << 1,  // DrvSetContext / DrvSwapBuffers / DrvPresentBuffers
};

inline constexpr const char* kVulkanIcdExportNames[] = {"vk_icdGetInstanceProcAddr",
                                                         "vk_icdNegotiateLoaderICDInterfaceVersion"};
inline constexpr const char* kOpenGLIcdExportNames[] = {"DrvSetContext", "DrvSwapBuffers", "DrvPresentBuffers"};

enum class DriverApi : uint8_t {
    kNone,
    kVulkan,
    kOpenGL,
    kVulkanOrOpenGL,  // one module is both ICDs (NVIDIA's nvoglv64) and both loaders are mapped
};

// Which API the driver is presenting for. One driver module is often both ICDs, so the loaded loaders decide;
// with both (or neither) mapped the honest answer is "either".
inline DriverApi ResolveDriverApi(uint8_t icdExports, bool vulkanLoaderLoaded, bool openglRuntimeLoaded) {
    const bool vulkan = (icdExports & kVulkanIcdExports) != 0;
    const bool opengl = (icdExports & kOpenGLIcdExports) != 0;
    if (!vulkan && !opengl)
        return DriverApi::kNone;
    if (vulkan && !opengl)
        return DriverApi::kVulkan;
    if (opengl && !vulkan)
        return DriverApi::kOpenGL;
    if (vulkanLoaderLoaded != openglRuntimeLoaded)
        return vulkanLoaderLoaded ? DriverApi::kVulkan : DriverApi::kOpenGL;
    return DriverApi::kVulkanOrOpenGL;
}

// The overlay's API label: the application's API, and that CE only sees the driver's DXGI transport.
inline const char* OverlayApiLabel(DriverApi api) {
    switch (api) {
        case DriverApi::kVulkan:
            return "Vulkan (via DXGI)";
        case DriverApi::kOpenGL:
            return "OpenGL (via DXGI)";
        case DriverApi::kVulkanOrOpenGL:
            return "Vulkan/OpenGL (via DXGI)";
        case DriverApi::kNone:
        default:
            return nullptr;
    }
}

// The perf CSV `api` column (7 characters at most), named like the native paths name it.
inline const char* PerfApiName(DriverApi api) {
    switch (api) {
        case DriverApi::kVulkan:
            return "Vulkan";
        case DriverApi::kOpenGL:
            return "OpenGL";
        case DriverApi::kVulkanOrOpenGL:
            return "VK/GL";
        case DriverApi::kNone:
        default:
            return nullptr;
    }
}

// Whether a graphics runtime other than the game owns the swapchain's presentation: CE's Vulkan layer owns the
// process, or the swapchain is a driver's transport. Either way CE's D3D presentation policy (flip-queue pacing,
// frame-latency and buffer-count overrides) must stay off it: the driver joins its presenter thread inside
// vkDestroySwapchainKHR, so a CE wait there is a deadlock (DOOM Eternal, 20260819_020933), and the user's
// settings belong on the VkSwapchainKHR, not on its transport. Overlay, capture and screenshots stay on.
inline bool IsPresentationOwnedByGraphicsRuntime(bool vulkanLayerOwnsPresentation, bool driverTransportSwapchain) {
    return vulkanLayerOwnsPresentation || driverTransportSwapchain;
}

}  // namespace ce::graphics_driver_transport

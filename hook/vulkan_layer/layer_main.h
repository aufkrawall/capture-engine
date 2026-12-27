/**
 * VK_LAYER_CE_overlay - CaptureEngine Vulkan Layer
 *
 * Main header for the layer.
 * Delegates to VulkanLayerState for state management.
 */

#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>
#include <windows.h>
#include <winver.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <type_traits>

#include "hook/runtime/dll_utils.h"
#include "hook/runtime/ipc_client.h"
#include "common/ipc/shared_defs.h"
#include "vulkan_layer.h"

// One-shot report that a CaptureEngine discovery mapping was found but its
// layout is incompatible with this resident layer image. Nothing else can report
// this: every normal log path is gated on a *valid* discovery mapping, so an
// incompatible layer would otherwise sit dormant and produce no output at all.
void LayerReportIncompatibleDiscovery(const DiscoveryInfo* discovery);

// Forward declarations of IPC functions
bool LayerIPC_Init();
void LayerIPC_Shutdown();
bool LayerIPC_IsConnected();
// Hands a finished line of vulkan_layer.log to the host's logger. False when no host is known to read it.
bool LayerIPC_PushLogLine(const char* line, size_t length);
bool LayerIPC_IsProcessEligibleByCurrentHost(DWORD* inheritedParentPid = nullptr);
// Protect driver WSI creation, retaining ownership only for successful presentation objects.
void LayerIPC_BeginSwapchainCreation();
void LayerIPC_EndSwapchainCreation(VkSwapchainKHR swapchain, VkSwapchainKHR oldSwapchain);
void LayerIPC_SwapchainDestroyed(VkSwapchainKHR swapchain);

// How far the process-local runtime-override hook got in an inherited child
// renderer (layer_renderer_bootstrap.cpp).
enum class InheritedRendererBootstrap {
    // The hook is loaded and finished initializing before Vulkan did.
    Ready,
    // The hook DLL could not be loaded at all: nothing in this process will ever
    // apply the overrides, so the claim that says "this renderer owns them" must
    // not stand.
    HookUnavailable,
    // The hook is loaded but did not report ready in time. It may still finish, so
    // the claim stands.
    NotReady,
};
InheritedRendererBootstrap LayerBootstrapInheritedRendererHook();
void LayerIPC_StartHostLifecycleWatcher();
void LayerIPC_UpdateFrameTiming(uint64_t frameCount, float fps, float avgFps);
bool LayerIPC_ShouldShowOverlay();
bool LayerIPC_IsCaptureRequested();
void LayerIPC_SetCaptureActive(bool active);
void LayerIPC_SetOverlayActive(bool active);
void LayerIPC_Log(const char* fmt, ...);
void LayerIPC_SetLUID(int32_t low, int32_t high);
// Every present, before anything of it is captured or handed to a new host: takes the layer's place back when another
// game had it.
void LayerIPC_ClaimPresentation();
// Once with each present, before the driver call: whether this swapchain may show the game for this Present without
// committing ownership (speaking_swapchain.h). `presentOut` identifies this Present for LayerIPC_CommitPresentedSwapchain.
bool LayerIPC_PresentMayShowGame(uint64_t swapchain, uint64_t pixels, void* window, uint64_t* presentOut);
// After the driver's Present succeeded: commits swapchain ownership and returns whether this swapchain speaks.
bool LayerIPC_CommitPresentedSwapchain(uint64_t swapchain, uint64_t pixels, void* window, uint64_t present);
// The same between two presents: false while another swapchain shows the game.
bool LayerIPC_ShowsGame(uint64_t swapchain);
// Every present of that swapchain that reached the screen: tells the host what this process presents and in which window.
// One that failed, as with a swapchain that is out of date, showed nothing.
void LayerIPC_ReportPresentedColor(uint64_t swapchain, uint64_t pixels, void* window, PresentedColor presents);

// Logging
void LayerLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// A Vulkan handle as a "0x%llx" LayerLog field. Non-dispatchable handles are 64-bit integers in a 32-bit process,
// where passing one for %p shifts every later argument; dispatchable ones are pointers everywhere.
template <typename Handle>
inline unsigned long long LayerLogHandle(Handle handle) {
    if constexpr (std::is_pointer_v<Handle>) {
        return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(handle));
    } else {
        return static_cast<unsigned long long>(handle);
    }
}
// The layer connected to a host: vulkan_layer.log moves to that host's session directory.
void LayerRebindLogFile();

// ============================================================================
// DXVK / VKD3D-Proton Detection Utilities
// ============================================================================

// Shared with the hook DLL; see hook/runtime/dll_utils.h.

// Global IPC Client
extern IPCClient g_IPCClient;

// Layer State (legacy shim or integrated into VulkanLayerState)
// For now, let's keep a simplified version info here if needed
struct CELayerState {
    bool initialized = false;
    std::atomic<bool> whitelisted{false};
    bool overlayEnabled = true;
    bool captureEnabled = false;
    std::string processName;
};
extern CELayerState g_LayerState;
inline std::atomic<uint64_t> g_LayerHostGeneration{0};

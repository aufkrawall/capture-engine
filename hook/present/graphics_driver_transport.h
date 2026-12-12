#pragma once

// Which DXGI swapchains are a Vulkan/OpenGL driver's transport (graphics_driver_transport_policy.h), and whether a
// graphics runtime other than the game owns a swapchain's presentation. The present-origin walk reports the
// presenting module; this module keeps the verdict per swapchain (DXGI private data, so it lives and dies with the
// swapchain and is never inherited by a later chain at the same address) and per process (the overlay label).

#include <windows.h>

#include <cstdint>

#include "graphics_driver_transport_policy.h"

struct IDXGISwapChain;

namespace DXGIShared {

// ICD export bits of `module` (ce::graphics_driver_transport::IcdExports). Not for the loader notification: it
// asks GetProcAddress. Present-path callers cache it per module (present_origin.cpp).
uint8_t ClassifyGraphicsDriverModule(HMODULE module);

// A Present on `swapchain` originated in a driver ICD module (`icdExports` non-zero). Tags the swapchain once and
// logs the first sighting per swapchain; afterwards one private-data lookup per Present in such processes only.
void NotePresentFromGraphicsDriver(IDXGISwapChain* swapchain, uint8_t icdExports, const char* moduleName);

// True for a swapchain a driver ICD presents. One relaxed load in every process that never saw one.
bool IsGraphicsDriverTransportSwapchain(IDXGISwapChain* swapchain);

// The CE Vulkan layer owns the process (IsVulkanActive) or `swapchain` is a driver's transport: CE's D3D
// presentation policy stays off it (graphics_driver_transport_policy.h). Null asks about the process only.
bool IsPresentationOwnedByGraphicsRuntime(IDXGISwapChain* swapchain);

// The API the driver transport presents for, from every transport seen in this process and the loaders mapped
// now; kNone until a driver-originated Present was seen.
ce::graphics_driver_transport::DriverApi ObservedGraphicsDriverTransportApi();

// A swapchain creation the current thread is making is requested by a driver ICD (the first non-system,
// non-overlay, non-CE frame on the stack is one). Creation paths only: it walks the stack.
bool IsSwapchainCreationRequestedByGraphicsDriver();

}  // namespace DXGIShared

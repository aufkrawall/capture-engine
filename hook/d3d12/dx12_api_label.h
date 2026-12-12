#pragma once

// The overlay's API label for every D3D12 overlay path (main, native backend adapter, FFX, Streamline UI).

#include <windows.h>

#include <string>

#include "hook/d3d11/dx11_hook.h"
#include "hook/present/graphics_driver_transport.h"
#include "hook/runtime/dll_utils.h"
#include "hook/runtime/dxup_api_label.h"
#include "hook/runtime/graphics_api_identity.h"
#include "hook/runtime/module_replacement.h"
#include "hook/runtime/module_set_generation.h"

// A DXUP game's native D3D12 output carries the overlay: name the application's API with the
// translator ("DX9 -> DX11 -> DX12 (DXUP)", "DX11.1 -> DX12 (DXUP)"), not the output's "DX12".
// A Vulkan/OpenGL driver's own DXGI transport (a late attach, graphics_driver_transport.h) names the
// application's API too: "Vulkan (via DXGI)", unless vkd3d is the D3D12 the game itself uses.
inline std::string Dx12OverlayApiLabel() {
    thread_local std::string t_label;
    thread_local unsigned long long t_modules = 0;
    thread_local unsigned t_minor = ~0u;
    thread_local unsigned long long t_evidence = ~0ull;
    const unsigned long long modules = LoadedModuleSetGeneration();
    const auto transport = DXGIShared::ObservedGraphicsDriverTransportApi();
    // DxupLabelEvidence() uses bits 0..31; pack `transport` above it instead of adding another thread_local.
    const unsigned long long evidence = DxupLabelEvidence() | (static_cast<unsigned long long>(transport) << 32);
    const unsigned minor = DX11Hook_HighestApplicationMinor();
    if (modules != 0 && modules == t_modules && minor == t_minor && evidence == t_evidence)
        return t_label;

    std::string dxup = DxupOverlayApiLabel(minor, true);
    if (!dxup.empty()) {
        t_label = std::move(dxup);
    } else {
        namespace identity = ce::graphics_api_identity;
        const HMODULE d3d12 = ce::module_replacement::ApplicationModuleByName("d3d12.dll");
        const bool vkd3dProton = d3d12 && !IsModuleInSystem32(d3d12) && ModuleVersionStringContains(d3d12, "vkd3d");
        const bool vkd3dWine =
            GetModuleHandleA("d3d12core.dll") && (GetModuleHandleA("libvkd3d-1.dll") || GetModuleHandleA("vkd3d.dll"));
        const char* transportLabel = ce::graphics_driver_transport::OverlayApiLabel(transport);
        t_label = transportLabel && !vkd3dProton && !vkd3dWine ? std::string(transportLabel)
                                                               : identity::D3D12Label(vkd3dProton, vkd3dWine);
    }
    t_modules = modules;
    t_minor = minor;
    t_evidence = evidence;
    return t_label;
}

#pragma once

// ID3D10Device vtable slots CE patches, counted from d3d10.h's ID3D10DeviceVtbl
// (IUnknown occupies 0-2). The DX10 sampler hook used to write slot 9, which is
// ID3D10Device::Draw, so a D3D10 swapchain would have routed every Draw through
// DetourCreateSamplerState10. DX11HookDiscoveryProbeTest calls through this slot
// on a real device to prove it is CreateSamplerState.
//
// D3D10 publishes no immediate context - the device itself is what the game
// submits through - so the capture-exclusion detours
// (dx11_pre_third_party_capture.cpp) hook the device's own submit slots.
namespace ce::d3d10_vtable_slots {

inline constexpr unsigned kDeviceDrawIndexed = 8;
inline constexpr unsigned kDeviceDraw = 9;
inline constexpr unsigned kDeviceOMSetRenderTargets = 24;
inline constexpr unsigned kDeviceCopySubresourceRegion = 32;
inline constexpr unsigned kDeviceCopyResource = 33;
inline constexpr unsigned kDeviceCreateSamplerState = 86;

}  // namespace ce::d3d10_vtable_slots

// Fake amdxcffx64.dll: AMD's Radeon driver-shipped FidelityFX backend (FSR 4 / FidelityFX SDK 2.0).
// Exports only private backend entry points (never ffxCreateContext, ffxConfigure, or ffxDestroyContext),
// so CE's API hooks stay on amd_fidelityfx_framegeneration_dx12.dll while the proxy swapchain vtable
// (Present / Present1), real DXGI swapchain creation, presenter thread, and queue submissions execute
// from amdxcffx64.dll.

#define CE_FLOW_FFX_DRIVER_BACKEND_DLL 1
#include "tests/flow/fakes/fidelityfx/ffx_framegeneration.cpp"

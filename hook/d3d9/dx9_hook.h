#pragma once
#include "hook/runtime/graphics_hook.h"
#include "hook/runtime/api_translator_modules.h"

// DX9 Hook - captures games using Direct3D 9/9Ex
// Uses D3D11 interop for shared textures since D3D9 shared surfaces
// aren't compatible with modern encoding pipelines
// Shared Overlay Logic (used by both MinHook and Wrapper)
#include <d3d9.h>

void DX9_PresentBegin(IDirect3DDevice9* device, IDirect3DSurface9*& backBuffer);
void DX9_PresentEnd(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, HRESULT presentationResult);
void DX9_RegisterInternalHelperDevice(IDirect3DDevice9* device);

// Whether the application (not CE's own helper) created any D3D9 device.
// Module presence alone says nothing - a DirectDraw title can contain d3d9.dll
// as a transitive dependency - so the DDraw bootstrap decision uses this.
bool WasGameD3D9DeviceCreated();
// Whether one of those devices is D3D9Ex (the API label of a translated D3D9 game).
bool WasGameD3D9ExDeviceCreated();
void DX9_UnregisterInternalHelperDevice(IDirect3DDevice9* device);
// d3d9.dll is a translation runtime from outside System32 (DXVK, DXUP, another replacement); CE does
// not probe it with a synthetic device. ResolveD3D9RuntimeKind (api_translator_modules.h) says which.
bool IsNonSystemD3D9RuntimeLoaded();
ce::api_translator::D3D9RuntimeKind ResolveD3D9RuntimeKind();
void DX9_InstallDeviceHooks(IDirect3DDevice9* device, bool newDevice = false);

class DX9InternalBypassScope {
public:
    DX9InternalBypassScope();
    ~DX9InternalBypassScope();

    DX9InternalBypassScope(const DX9InternalBypassScope&) = delete;
    DX9InternalBypassScope& operator=(const DX9InternalBypassScope&) = delete;
};

class DX9Hook : public GraphicsHook {
public:
    void Init() override;
    void Shutdown() override;
    void OnHostDisconnect() override;
};

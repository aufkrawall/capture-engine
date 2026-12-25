#include "ddraw_hook_internal.h"

#include "ddraw_hook_blit_classification.h"
#include "ddraw_pre_third_party_capture.h"

// Legacy Direct3D (DX6/DX7) device interception: immediate-mode device
// creation, the sampler/render-state reconciliation those devices need, and
// the scene-end hooks that keep the forced-filtering policy applied.


void ReportLegacyD3DUse(unsigned version,  const char* evidence) {


    if (HookIsShuttingDown() || ddraw_hook_g_DDrawBootstrapDepth != 0)
        return;
    const unsigned previous = ddraw_hook_g_LegacyD3DCallbackVersion.exchange(version, std::memory_order_acq_rel);
    ddraw_hook_g_ActiveLegacyD3DVersion.store(version, std::memory_order_release);
    if (previous != version) {
        HookLogImportant("[GraphicsAPI] legacy Direct3D use accepted api=DX%u evidence=%s", version,
                         evidence ? evidence : "unknown");
    }

}

HRESULT STDMETHODCALLTYPE DetourD3D7CreateDevice(IDirect3D7* d3d,  REFCLSID deviceClass, 
                                                        IDirectDrawSurface7* target,  IDirect3DDevice7** ddraw_hook_device) {


    D3D7CreateDevice_t original = nullptr;
    {
        std::lock_guard<std::mutex> lock(ddraw_hook_g_DDrawIdentityMutex);
        const auto it = ddraw_hook_g_D3D7CreateDeviceOriginals.find(d3d ? *(void***)d3d : nullptr);
        if (it != ddraw_hook_g_D3D7CreateDeviceOriginals.end())
            original = it->second;
    }

    const HRESULT hr = original ? original(d3d, deviceClass, target, ddraw_hook_device) : DDERR_GENERIC;
    if (!HookIsShuttingDown() && SUCCEEDED(hr) && ddraw_hook_device && *ddraw_hook_device) {
        InstallLegacyD3DDeviceHooks(ce::legacy_d3d_sampler_state::Api::D3D7, *ddraw_hook_device,
                                    ddraw_hook_g_DDrawBootstrapDepth == 0, "IDirect3D7::CreateDevice");
        if (ddraw_hook_g_DDrawBootstrapDepth == 0) {
            // A device is only safe to bracket with a state block while CE owns
            // a reference to every texture bound to it, and creation is the one
            // moment CE can prove it has seen every binding the device holds.
            ResetLegacyD3D7TextureBindingsForNewDevice(*ddraw_hook_device);
            TrackLegacyD3D7Device(*ddraw_hook_device);
            AssociateLegacyD3DSurface(target, 7);
            ReportLegacyD3DUse(7, "IDirect3D7::CreateDevice");
        }
    }
    return hr;

}

HRESULT STDMETHODCALLTYPE DetourD3D3CreateDevice(IUnknown* d3d,  REFCLSID deviceClass, 
                                                        IDirectDrawSurface4* target,  IUnknown** ddraw_hook_device, 
                                                        IUnknown* ddraw_hook_outer) {


    D3D3CreateDevice_t original = nullptr;
    {
        std::lock_guard<std::mutex> lock(ddraw_hook_g_DDrawIdentityMutex);
        const auto it = ddraw_hook_g_D3D3CreateDeviceOriginals.find(d3d ? *(void***)d3d : nullptr);
        if (it != ddraw_hook_g_D3D3CreateDeviceOriginals.end())
            original = it->second;
    }
    const HRESULT hr = original ? original(d3d, deviceClass, target, ddraw_hook_device, ddraw_hook_outer) : DDERR_GENERIC;
    if (!HookIsShuttingDown() && SUCCEEDED(hr) && ddraw_hook_device && *ddraw_hook_device) {
        InstallLegacyD3DDeviceHooks(ce::legacy_d3d_sampler_state::Api::D3D6, *ddraw_hook_device,
                                    ddraw_hook_g_DDrawBootstrapDepth == 0, "IDirect3D3::CreateDevice");
        if (ddraw_hook_g_DDrawBootstrapDepth == 0) {
            AssociateLegacyD3DSurface(target, 6);
            ReportLegacyD3DUse(6, "IDirect3D3::CreateDevice");
        }
    }
    return hr;

}

HRESULT STDMETHODCALLTYPE DetourSetRenderState7(IDirect3DDevice7* ddraw_hook_device,  DWORD Type,  DWORD ddraw_hook_Value) {


    if (HookIsShuttingDown() || LegacyD3DInternalCallActive())
        return ddraw_hook_oSetRenderState7(ddraw_hook_device, Type, ddraw_hook_Value);
    ReportLegacyD3DUse(7, "IDirect3DDevice7::SetRenderState");
    if (g_IPC) {
        const char* msaa = g_IPC->GetSharedMem()->graphicsConfig.msaaSamples;
        if (msaa[0] != 'd') {
            if (Type == 2 /* D3DRENDERSTATE_ANTIALIAS */) {
                if (strcmp(msaa, "off") == 0)
                    ddraw_hook_Value = 0;  // D3DANTIALIAS_NONE
                else
                    ddraw_hook_Value = 2;  // D3DANTIALIAS_SORTINDEPENDENT
            }
        }
    }
    return ddraw_hook_oSetRenderState7(ddraw_hook_device, Type, ddraw_hook_Value);

}

HRESULT STDMETHODCALLTYPE DetourSetTextureStageState7(IDirect3DDevice7* ddraw_hook_device,  DWORD Stage,  DWORD Type, 
                                                             DWORD ddraw_hook_Value) {


    LegacyD3DSamplerVTableRecord* record =
        ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device);
    auto setState = record ? record->setState.load(std::memory_order_acquire) : nullptr;
    auto getState = record ? record->getState.load(std::memory_order_acquire) : nullptr;
    if (!setState)
        setState = reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(ddraw_hook_oSetTextureStageState7);
    if (!getState)
        getState = reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(ddraw_hook_oGetTextureStageState7);
    if (HookIsShuttingDown() || LegacyD3DInternalCallActive())
        return setState ? setState(ddraw_hook_device, Stage, Type, ddraw_hook_Value) : DDERR_GENERIC;
    ReportLegacyD3DUse(7, "IDirect3DDevice7::SetTextureStageState");
    TrackLegacyD3D7Device(ddraw_hook_device);
    return ce::legacy_d3d_sampler_state::SetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device, Stage, Type, ddraw_hook_Value, setState, getState, QueryD3D7MaxAnisotropy);

}

HRESULT STDMETHODCALLTYPE DetourGetTextureStageState7(IDirect3DDevice7* ddraw_hook_device,  DWORD Stage,  DWORD Type, 
                                                             DWORD* ddraw_hook_pValue) {


    LegacyD3DSamplerVTableRecord* record =
        ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device);
    auto setState = record ? record->setState.load(std::memory_order_acquire) : nullptr;
    auto getState = record ? record->getState.load(std::memory_order_acquire) : nullptr;
    if (!setState)
        setState = reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(ddraw_hook_oSetTextureStageState7);
    if (!getState)
        getState = reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(ddraw_hook_oGetTextureStageState7);
    if (HookIsShuttingDown() || LegacyD3DInternalCallActive())
        return getState ? getState(ddraw_hook_device, Stage, Type, ddraw_hook_pValue) : DDERR_GENERIC;
    ReportLegacyD3DUse(7, "IDirect3DDevice7::GetTextureStageState");
    return ce::legacy_d3d_sampler_state::GetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device, Stage, Type, ddraw_hook_pValue, getState, setState,
        QueryD3D7MaxAnisotropy);

}

HRESULT STDMETHODCALLTYPE DetourSetTextureStageState6(IUnknown* ddraw_hook_device,  DWORD Stage,  DWORD Type,  DWORD ddraw_hook_Value) {


    LegacyD3DSamplerVTableRecord* record =
        ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device);
    auto setState = record ? record->setState.load(std::memory_order_acquire) : nullptr;
    auto getState = record ? record->getState.load(std::memory_order_acquire) : nullptr;
    if (!setState)
        setState = reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(ddraw_hook_oSetTextureStageState6);
    if (!getState)
        getState = reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(ddraw_hook_oGetTextureStageState6);
    if (HookIsShuttingDown())
        return setState ? setState(ddraw_hook_device, Stage, Type, ddraw_hook_Value) : DDERR_GENERIC;
    ReportLegacyD3DUse(6, "IDirect3DDevice3::SetTextureStageState");
    return ce::legacy_d3d_sampler_state::SetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device, Stage, Type, ddraw_hook_Value, setState, getState, QueryD3D6MaxAnisotropy);

}

HRESULT STDMETHODCALLTYPE DetourGetTextureStageState6(IUnknown* ddraw_hook_device,  DWORD Stage,  DWORD Type,  DWORD* ddraw_hook_pValue) {


    LegacyD3DSamplerVTableRecord* record =
        ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device);
    auto setState = record ? record->setState.load(std::memory_order_acquire) : nullptr;
    auto getState = record ? record->getState.load(std::memory_order_acquire) : nullptr;
    if (!setState)
        setState = reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(ddraw_hook_oSetTextureStageState6);
    if (!getState)
        getState = reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(ddraw_hook_oGetTextureStageState6);
    if (HookIsShuttingDown())
        return getState ? getState(ddraw_hook_device, Stage, Type, ddraw_hook_pValue) : DDERR_GENERIC;
    ReportLegacyD3DUse(6, "IDirect3DDevice3::GetTextureStageState");
    return ce::legacy_d3d_sampler_state::GetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device, Stage, Type, ddraw_hook_pValue, getState, setState,
        QueryD3D6MaxAnisotropy);

}

HRESULT STDMETHODCALLTYPE DetourD3D7EndScene(void* ddraw_hook_device) {


    auto* record = ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device);
    auto endScene = record ? record->endScene.load(std::memory_order_acquire) : nullptr;
    if (!endScene)
        return DDERR_GENERIC;
    if (HookIsShuttingDown() || LegacyD3DInternalCallActive())
        return endScene(ddraw_hook_device);
    // Evidence of the API in use: SetTextureStageState, which used to say so on
    // every call, is hooked only with a sampler override now.
    ReportLegacyD3DUse(7, "IDirect3DDevice7::EndScene");
    ArmLegacyD3DSamplerHooksAtEndScene(record);
    ce::legacy_d3d_sampler_state::RefreshConfiguration(
        ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device, record->setState.load(std::memory_order_acquire),
        record->getState.load(std::memory_order_acquire), QueryD3D7MaxAnisotropy);
    // A primary creation drops CE's device reference (see
    // ReleaseDirectDrawChainBeforePrimaryCreation). Every rendered frame ends
    // here, so the next one tracks the device again even in a title that never
    // touches SetTextureStageState after its first frame. Lock-free when
    // unchanged.
    TrackLegacyD3D7Device(static_cast<IDirect3DDevice7*>(ddraw_hook_device));
    // The application is still inside its own scene here. Drawing before the
    // one real EndScene avoids the synthetic scene boundary that confused the
    // co-resident Steam overlay, while keeping every overlay pixel on the GPU.
    //
    // Third-party overlay exclusion reads the frame at the point its configured
    // consumers need: before CE's own native draw for the ones that exclude it,
    // after it for the ones that include it. Both points sit before the
    // forwarded EndScene, where a co-resident overlay draws into this very
    // render target - the last moment the frame is still the application's.
    ce::ddraw_pre_third_party::HandleLegacyEndScene(ddraw_hook_device, reinterpret_cast<void*>(endScene),
                                                    CE_DDRAW_RETURN_ADDRESS(), "D3D7",
                                                    ce::ddraw_pre_third_party::EndScenePoint::BeforeOwnOverlay,
                                                    /*ownOverlayDrawn=*/false);
    const bool nativeOverlayDrawn = DrawNativeLegacyD3DOverlayAtEndScene(ddraw_hook_device);
    // The after-overlay point only serves a consumer when the draw above really
    // put CE's pixels there; without them the presentation site's CPU composite
    // still restores the overlay before it reads the frame.
    ce::ddraw_pre_third_party::HandleLegacyEndScene(ddraw_hook_device, reinterpret_cast<void*>(endScene),
                                                    CE_DDRAW_RETURN_ADDRESS(), "D3D7",
                                                    ce::ddraw_pre_third_party::EndScenePoint::AfterOwnOverlay,
                                                    nativeOverlayDrawn);
    return endScene(ddraw_hook_device);

}

HRESULT STDMETHODCALLTYPE DetourD3D7ApplyStateBlock(void* ddraw_hook_device,  DWORD ddraw_hook_blockHandle) {


    auto* record = ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device);
    auto applyStateBlock = record ? record->applyStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!applyStateBlock)
        return DDERR_GENERIC;
    const HRESULT hr = applyStateBlock(ddraw_hook_device, ddraw_hook_blockHandle);
    if (!HookIsShuttingDown() && !LegacyD3DInternalCallActive() && SUCCEEDED(hr)) {
        ce::legacy_d3d_sampler_state::ReconcileAfterExternalStateChange(
            ce::legacy_d3d_sampler_state::Api::D3D7, ddraw_hook_device, ddraw_hook_blockHandle,
            record->setState.load(std::memory_order_acquire), record->getState.load(std::memory_order_acquire),
            QueryD3D7MaxAnisotropy);
    }
    return hr;

}

namespace {

constexpr auto kD3D7 = ce::legacy_d3d_sampler_state::Api::D3D7;

// CE's own calls (the native overlay sidecar's) are not the application's.
bool ShouldTrackD3D7StateBlockCall() {
    return !HookIsShuttingDown() && !LegacyD3DInternalCallActive();
}

template <typename Fn>
bool HookD3D7StateBlockSlot(void** vtable, int index, void* detour, std::atomic<Fn>& slot) {
    if (slot.load(std::memory_order_acquire))
        return true;
    Fn original = nullptr;
    if (VTableHook::Create(reinterpret_cast<void*>(&vtable[index]), reinterpret_cast<LPVOID>(detour),
                           reinterpret_cast<LPVOID*>(&original)) != VTableHook::Success) {
        return false;
    }
    slot.store(original, std::memory_order_release);
    return true;
}

}  // namespace

HRESULT STDMETHODCALLTYPE DetourD3D7BeginStateBlock(void* ddraw_hook_device) {
    auto* record = ResolveLegacyD3DSamplerVTable(kD3D7, ddraw_hook_device);
    auto original = record ? record->beginStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return DDERR_GENERIC;
    const HRESULT hr = original(ddraw_hook_device);
    // From here the runtime records Set* calls instead of applying them; CE sees
    // them all only if the override hooks are armed already.
    if (SUCCEEDED(hr) && ShouldTrackD3D7StateBlockCall()) {
        ce::legacy_d3d_sampler_state::OnBeginStateBlock(
            kD3D7, ddraw_hook_device,
            ce::sampler_hook_arming::RecordingSnapshotTrusted(record->overridesArmed.load(std::memory_order_acquire)));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D7EndStateBlock(void* ddraw_hook_device, DWORD* ddraw_hook_blockHandle) {
    auto* record = ResolveLegacyD3DSamplerVTable(kD3D7, ddraw_hook_device);
    auto original = record ? record->endStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return DDERR_GENERIC;
    const HRESULT hr = original(ddraw_hook_device, ddraw_hook_blockHandle);
    if (ShouldTrackD3D7StateBlockCall()) {
        // Recording ends either way; only a returned handle gets a snapshot.
        const bool stored = SUCCEEDED(hr) && ddraw_hook_blockHandle;
        ce::legacy_d3d_sampler_state::OnEndStateBlock(kD3D7, ddraw_hook_device, stored,
                                                      stored ? *ddraw_hook_blockHandle : 0);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D7CaptureStateBlock(void* ddraw_hook_device, DWORD ddraw_hook_blockHandle) {
    auto* record = ResolveLegacyD3DSamplerVTable(kD3D7, ddraw_hook_device);
    auto original = record ? record->captureStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return DDERR_GENERIC;
    const HRESULT hr = original(ddraw_hook_device, ddraw_hook_blockHandle);
    if (SUCCEEDED(hr) && ShouldTrackD3D7StateBlockCall())
        ce::legacy_d3d_sampler_state::OnCaptureStateBlock(kD3D7, ddraw_hook_device, ddraw_hook_blockHandle);
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D7DeleteStateBlock(void* ddraw_hook_device, DWORD ddraw_hook_blockHandle) {
    auto* record = ResolveLegacyD3DSamplerVTable(kD3D7, ddraw_hook_device);
    auto original = record ? record->deleteStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return DDERR_GENERIC;
    const HRESULT hr = original(ddraw_hook_device, ddraw_hook_blockHandle);
    if (SUCCEEDED(hr) && ShouldTrackD3D7StateBlockCall())
        ce::legacy_d3d_sampler_state::ForgetStateBlock(kD3D7, ddraw_hook_device, ddraw_hook_blockHandle);
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D7CreateStateBlock(void* ddraw_hook_device, DWORD ddraw_hook_type,
                                                     DWORD* ddraw_hook_blockHandle) {
    auto* record = ResolveLegacyD3DSamplerVTable(kD3D7, ddraw_hook_device);
    auto original = record ? record->createStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return DDERR_GENERIC;
    const HRESULT hr = original(ddraw_hook_device, ddraw_hook_type, ddraw_hook_blockHandle);
    if (SUCCEEDED(hr) && ddraw_hook_blockHandle && ShouldTrackD3D7StateBlockCall()) {
        ce::legacy_d3d_sampler_state::OnCreateStateBlock(kD3D7, ddraw_hook_device, ddraw_hook_type,
                                                         *ddraw_hook_blockHandle);
    }
    return hr;
}

void InstallD3D7StateBlockRecordingHooks(LegacyD3DSamplerVTableRecord* record, void** vtable) {
    if (!record || !vtable)
        return;
    // The recording pair is all or nothing: a BeginStateBlock CE saw without the
    // matching EndStateBlock would leave the shadow "recording" and stop forcing.
    const bool endHooked = HookD3D7StateBlockSlot(vtable, D3D7_VTABLE_ENDSTATEBLOCK,
                                                  reinterpret_cast<void*>(&DetourD3D7EndStateBlock),
                                                  record->endStateBlock);
    const bool beginHooked = endHooked && HookD3D7StateBlockSlot(vtable, D3D7_VTABLE_BEGINSTATEBLOCK,
                                                                 reinterpret_cast<void*>(&DetourD3D7BeginStateBlock),
                                                                 record->beginStateBlock);
    if (!beginHooked) {
        // Recorded blocks then never get a snapshot: their Apply re-reads the device.
        HookLogImportant("DDraw: D3D7 state-block recording hooks FAILED vtable=%p end=%d", vtable,
                         endHooked ? 1 : 0);
    }
}

void InstallD3D7StateBlockTrackingHooks(LegacyD3DSamplerVTableRecord* record, void** vtable) {
    if (!record || !vtable)
        return;
    const bool createHooked = HookD3D7StateBlockSlot(vtable, D3D7_VTABLE_CREATESTATEBLOCK,
                                                     reinterpret_cast<void*>(&DetourD3D7CreateStateBlock),
                                                     record->createStateBlock);
    const bool captureHooked = HookD3D7StateBlockSlot(vtable, D3D7_VTABLE_CAPTURESTATEBLOCK,
                                                      reinterpret_cast<void*>(&DetourD3D7CaptureStateBlock),
                                                      record->captureStateBlock);
    const bool deleteHooked = HookD3D7StateBlockSlot(vtable, D3D7_VTABLE_DELETESTATEBLOCK,
                                                     reinterpret_cast<void*>(&DetourD3D7DeleteStateBlock),
                                                     record->deleteStateBlock);
    if (!(createHooked && captureHooked && deleteHooked)) {
        // Untracked blocks still work: their Apply takes the device re-read path.
        HookLogImportant("DDraw: D3D7 state-block tracking partial vtable=%p create=%d capture=%d delete=%d", vtable,
                         createHooked ? 1 : 0, captureHooked ? 1 : 0, deleteHooked ? 1 : 0);
    }
}

HRESULT STDMETHODCALLTYPE DetourD3D6EndScene(void* ddraw_hook_device) {

    // No third-party overlay exclusion read here: IDirect3DDevice3's render
    // target has no verified vtable contract in this tree (this build has no
    // d3d.h), and locking an unverified slot pointer is a crash, not a
    // fallback. A D3D6 title keeps the presentation-site ordering
    // (ddraw_hook_capture.cpp), which already excludes everything a co-resident
    // overlay draws inside Flip/Blt.

    auto* record = ResolveLegacyD3DSamplerVTable(ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device);
    auto endScene = record ? record->endScene.load(std::memory_order_acquire) : nullptr;
    if (!endScene)
        return DDERR_GENERIC;
    if (HookIsShuttingDown())
        return endScene(ddraw_hook_device);
    ReportLegacyD3DUse(6, "IDirect3DDevice3::EndScene");
    ArmLegacyD3DSamplerHooksAtEndScene(record);
    ce::legacy_d3d_sampler_state::RefreshConfiguration(
        ce::legacy_d3d_sampler_state::Api::D3D6, ddraw_hook_device, record->setState.load(std::memory_order_acquire),
        record->getState.load(std::memory_order_acquire), QueryD3D6MaxAnisotropy);
    return endScene(ddraw_hook_device);

}

HRESULT WINAPI DetourDirectDrawCreate(GUID* lpGuid,  IDirectDraw** lplpDD,  IUnknown* ddraw_hook_pUnkOuter) {


    const HRESULT hr = ddraw_hook_oDirectDrawCreate ? ddraw_hook_oDirectDrawCreate(lpGuid, lplpDD, ddraw_hook_pUnkOuter) : DDERR_GENERIC;
    if (!HookIsShuttingDown() && SUCCEEDED(hr) && lplpDD && *lplpDD)
        HookDirectDrawObject(*lplpDD, IID_IDirectDraw);
    return hr;

}

HRESULT WINAPI DetourDirectDrawCreateEx(GUID* lpGuid,  LPVOID* lplpDD,  REFIID iid,  IUnknown* ddraw_hook_pUnkOuter) {


    HookLog("DDraw: DetourDirectDrawCreateEx called (iidIsDDraw7=%d, iidIsDDraw4=%d, out=%p)",
            IsEqualIID(iid, IID_IDirectDraw7) ? 1 : 0, IsEqualIID(iid, IID_IDirectDraw4) ? 1 : 0, lplpDD);
    HRESULT hr = ddraw_hook_oDirectDrawCreateEx ? ddraw_hook_oDirectDrawCreateEx(lpGuid, lplpDD, iid, ddraw_hook_pUnkOuter) : DDERR_GENERIC;
    HookLog("DDraw: DetourDirectDrawCreateEx returned hr=0x%08lx, object=%p", hr,
            (lplpDD && SUCCEEDED(hr)) ? *lplpDD : nullptr);
    if (!HookIsShuttingDown() && SUCCEEDED(hr) && lplpDD && *lplpDD) {
        HookDirectDrawObject(*lplpDD, iid);
    }
    return hr;

}

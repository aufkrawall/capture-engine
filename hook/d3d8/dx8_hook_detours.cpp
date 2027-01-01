#include "dx8_hook_internal.h"
#include "hook/pacing/application_present_pacing.h"
#include "hook/runtime/hook_clock.h"

#include "hook/present/present_reentry_guard.h"

#include <cstddef>

// GetDeviceCaps writes a D3DCAPS8. D3DCAPS9 has the same prefix through
// MaxAnisotropy and is larger, so it is a safe local storage type without
// importing the D3D8 header into the production translation unit.
static_assert(offsetof(D3DCAPS9, MaxAnisotropy) == 108);
static_assert(sizeof(D3DCAPS9) >= 212);

namespace {

struct Direct3DCreate8Publication {
    Direct3DCreate8_t fallback = nullptr;
};

void PublishDirect3DCreate8Trampoline(void* trampoline, void* context) {
    auto* publication = static_cast<Direct3DCreate8Publication*>(context);
    dx8_hook_oDirect3DCreate8 =
        trampoline ? reinterpret_cast<Direct3DCreate8_t>(trampoline) : publication->fallback;
}

}  // namespace


D3D8SamplerVTableRecord* ResolveD3D8SamplerVTable(IDirect3DDevice8* device) {


    void** vtable = device ? *(void***)device : nullptr;
    if (vtable && dx8_hook_t_D3D8SamplerVTable == vtable)
        return dx8_hook_t_D3D8SamplerRecord;
    std::lock_guard<std::mutex> lock(dx8_hook_g_D3D8SamplerVTableMutex);
    for (const auto& record : dx8_hook_g_D3D8SamplerVTables) {
        if (record->vtable == vtable) {
            dx8_hook_t_D3D8SamplerVTable = vtable;
            dx8_hook_t_D3D8SamplerRecord = record.get();
            return dx8_hook_t_D3D8SamplerRecord;
        }
    }
    return nullptr;

}


UINT QueryD3D8MaxAnisotropy(void* opaqueDevice) {


    if (!opaqueDevice)
        return 1;
    auto* device = static_cast<IDirect3DDevice8*>(opaqueDevice);
    void** vtable = *(void***)device;
    using GetDeviceCaps8_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice8*, D3DCAPS9*);
    auto getCaps = reinterpret_cast<GetDeviceCaps8_t>(vtable[7]);
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3DCAPS9 caps = {};
    return getCaps && SUCCEEDED(getCaps(device, &caps)) ? std::max<UINT>(1, caps.MaxAnisotropy) : 1;

}


namespace {

constexpr auto kD3D8 = ce::legacy_d3d_sampler_state::Api::D3D8;

// CE's own device calls run with the bypass depth raised; they are not the application's.
bool ShouldTrackD3D8StateBlockCall() {
    return !HookIsShuttingDown() && dx8_hook_g_DX8StateHookBypassDepth == 0;
}

template <typename Fn>
bool HookD3D8StateBlockSlot(void** vtable, int index, void* detour, std::atomic<Fn>& slot) {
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

HRESULT STDMETHODCALLTYPE DetourD3D8BeginStateBlock(IDirect3DDevice8* device) {
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const auto original = record ? record->beginStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return E_FAIL;
    const HRESULT hr = original(device);
    // From here the runtime records Set* calls instead of applying them; CE sees
    // them all only if the override hooks are armed already.
    if (SUCCEEDED(hr) && ShouldTrackD3D8StateBlockCall()) {
        ce::legacy_d3d_sampler_state::OnBeginStateBlock(
            kD3D8, device,
            ce::sampler_hook_arming::RecordingSnapshotTrusted(record->overridesArmed.load(std::memory_order_acquire)));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D8EndStateBlock(IDirect3DDevice8* device, DWORD* dx8_hook_pToken) {
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const auto original = record ? record->endStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return E_FAIL;
    const HRESULT hr = original(device, dx8_hook_pToken);
    if (ShouldTrackD3D8StateBlockCall()) {
        // Recording ends either way; only a returned token gets a snapshot.
        const bool stored = SUCCEEDED(hr) && dx8_hook_pToken;
        ce::legacy_d3d_sampler_state::OnEndStateBlock(kD3D8, device, stored, stored ? *dx8_hook_pToken : 0);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D8CaptureStateBlock(IDirect3DDevice8* device, DWORD dx8_hook_Token) {
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const auto original = record ? record->captureStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return E_FAIL;
    const HRESULT hr = original(device, dx8_hook_Token);
    if (SUCCEEDED(hr) && ShouldTrackD3D8StateBlockCall())
        ce::legacy_d3d_sampler_state::OnCaptureStateBlock(kD3D8, device, dx8_hook_Token);
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D8DeleteStateBlock(IDirect3DDevice8* device, DWORD dx8_hook_Token) {
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const auto original = record ? record->deleteStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return E_FAIL;
    const HRESULT hr = original(device, dx8_hook_Token);
    if (SUCCEEDED(hr) && ShouldTrackD3D8StateBlockCall())
        ce::legacy_d3d_sampler_state::ForgetStateBlock(kD3D8, device, dx8_hook_Token);
    return hr;
}

HRESULT STDMETHODCALLTYPE DetourD3D8CreateStateBlock(IDirect3DDevice8* device, DWORD dx8_hook_Type,
                                                     DWORD* dx8_hook_pToken) {
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const auto original = record ? record->createStateBlock.load(std::memory_order_acquire) : nullptr;
    if (!original)
        return E_FAIL;
    const HRESULT hr = original(device, dx8_hook_Type, dx8_hook_pToken);
    if (SUCCEEDED(hr) && dx8_hook_pToken && ShouldTrackD3D8StateBlockCall())
        ce::legacy_d3d_sampler_state::OnCreateStateBlock(kD3D8, device, dx8_hook_Type, *dx8_hook_pToken);
    return hr;
}

// The recording pair, hooked from the start (hook_arming_policy.h). Caller holds
// dx8_hook_g_D3D8SamplerVTableMutex.
void InstallD3D8StateBlockRecordingHooks(D3D8SamplerVTableRecord* record, void** vtable) {
    // The recording pair is all or nothing: a BeginStateBlock CE saw without the
    // matching EndStateBlock would leave the shadow "recording" and stop forcing.
    const bool endHooked = HookD3D8StateBlockSlot(vtable, D3D8_VTABLE_ENDSTATEBLOCK,
                                                  reinterpret_cast<void*>(&DetourD3D8EndStateBlock),
                                                  record->endStateBlock);
    const bool beginHooked = endHooked && HookD3D8StateBlockSlot(vtable, D3D8_VTABLE_BEGINSTATEBLOCK,
                                                                 reinterpret_cast<void*>(&DetourD3D8BeginStateBlock),
                                                                 record->beginStateBlock);
    if (!beginHooked) {
        // Recorded blocks then never get a snapshot: their Apply re-reads the device.
        HookLogImportant("DX8: state-block recording hooks FAILED vtable=%p end=%d", vtable, endHooked ? 1 : 0);
    }
}

// Caller holds dx8_hook_g_D3D8SamplerVTableMutex.
void InstallD3D8StateBlockTrackingHooks(D3D8SamplerVTableRecord* record, void** vtable) {
    const bool createHooked = HookD3D8StateBlockSlot(vtable, D3D8_VTABLE_CREATESTATEBLOCK,
                                                     reinterpret_cast<void*>(&DetourD3D8CreateStateBlock),
                                                     record->createStateBlock);
    const bool captureHooked = HookD3D8StateBlockSlot(vtable, D3D8_VTABLE_CAPTURESTATEBLOCK,
                                                      reinterpret_cast<void*>(&DetourD3D8CaptureStateBlock),
                                                      record->captureStateBlock);
    const bool deleteHooked = HookD3D8StateBlockSlot(vtable, D3D8_VTABLE_DELETESTATEBLOCK,
                                                     reinterpret_cast<void*>(&DetourD3D8DeleteStateBlock),
                                                     record->deleteStateBlock);
    if (!(createHooked && captureHooked && deleteHooked)) {
        // Untracked blocks still work: their Apply takes the device re-read path.
        HookLogImportant("DX8: state-block tracking partial vtable=%p create=%d capture=%d delete=%d", vtable,
                         createHooked ? 1 : 0, captureHooked ? 1 : 0, deleteHooked ? 1 : 0);
    }
}

// The per-draw override hooks. Caller holds dx8_hook_g_D3D8SamplerVTableMutex.
void HookD3D8OverrideSlotsLocked(D3D8SamplerVTableRecord* record, void** vtable) {
    if (!record->setHooked) {
        D3D8SetTextureStageState_t original = record->setState.load(std::memory_order_relaxed);
        if (VTableHook::Create(reinterpret_cast<void*>(&vtable[D3D8_VTABLE_SETTEXTURESTAGESTATE]),
                               reinterpret_cast<LPVOID>(&DetourD3D8SetTextureStageState),
                               reinterpret_cast<LPVOID*>(&original)) == VTableHook::Success) {
            record->setState.store(original, std::memory_order_release);
            record->setHooked = true;
            if (!dx8_hook_oD3D8SetTextureStageState)
                dx8_hook_oD3D8SetTextureStageState = original;
        }
    }
    if (!record->getHooked) {
        D3D8GetTextureStageState_t original = record->getState.load(std::memory_order_relaxed);
        if (VTableHook::Create(reinterpret_cast<void*>(&vtable[D3D8_VTABLE_GETTEXTURESTAGESTATE]),
                               reinterpret_cast<LPVOID>(&DetourD3D8GetTextureStageState),
                               reinterpret_cast<LPVOID*>(&original)) == VTableHook::Success) {
            record->getState.store(original, std::memory_order_release);
            record->getHooked = true;
            if (!dx8_hook_oD3D8GetTextureStageState)
                dx8_hook_oD3D8GetTextureStageState = original;
        }
    }
    if (!record->applyHooked) {
        D3D8ApplyStateBlock_t original = record->applyStateBlock.load(std::memory_order_relaxed);
        if (VTableHook::Create(reinterpret_cast<void*>(&vtable[D3D8_VTABLE_APPLYSTATEBLOCK]),
                               reinterpret_cast<LPVOID>(&DetourD3D8ApplyStateBlock),
                               reinterpret_cast<LPVOID*>(&original)) == VTableHook::Success) {
            record->applyStateBlock.store(original, std::memory_order_release);
            record->applyHooked = true;
            if (!dx8_hook_oD3D8ApplyStateBlock)
                dx8_hook_oD3D8ApplyStateBlock = original;
        }
    }
    InstallD3D8StateBlockTrackingHooks(record, vtable);
    HookLogImportant("DX8: Sampler interception armed for vtable=%p (set=%d get=%d apply=%d)", vtable,
                     record->setHooked ? 1 : 0, record->getHooked ? 1 : 0, record->applyHooked ? 1 : 0);
}

D3D8SamplerVTableRecord* FindOrCreateD3D8SamplerVTableLocked(void** vtable) {
    for (const auto& candidate : dx8_hook_g_D3D8SamplerVTables) {
        if (candidate->vtable == vtable)
            return candidate.get();
    }
    auto newRecord = std::make_unique<D3D8SamplerVTableRecord>();
    newRecord->vtable = vtable;
    // The current implementations: what the shadow calls until (and unless) the
    // override hooks replace them with CE's detours.
    newRecord->setState.store(reinterpret_cast<D3D8SetTextureStageState_t>(vtable[D3D8_VTABLE_SETTEXTURESTAGESTATE]),
                              std::memory_order_relaxed);
    newRecord->getState.store(reinterpret_cast<D3D8GetTextureStageState_t>(vtable[D3D8_VTABLE_GETTEXTURESTAGESTATE]),
                              std::memory_order_relaxed);
    newRecord->applyStateBlock.store(reinterpret_cast<D3D8ApplyStateBlock_t>(vtable[D3D8_VTABLE_APPLYSTATEBLOCK]),
                                     std::memory_order_relaxed);
    D3D8SamplerVTableRecord* record = newRecord.get();
    dx8_hook_g_D3D8SamplerVTables.push_back(std::move(newRecord));
    return record;
}

}  // namespace

bool InstallD3D8SamplerHooks(IDirect3DDevice8* device) {


    if (!device)
        return false;
    void** vtable = *(void***)device;
    bool deferred = false;
    bool armed = false;
    {
        std::lock_guard<std::mutex> lock(dx8_hook_g_D3D8SamplerVTableMutex);
        D3D8SamplerVTableRecord* record = FindOrCreateD3D8SamplerVTableLocked(vtable);
        const ce::sampler_hook_arming::ArmStep step =
            record->arming.OnDeviceHooks(ce::legacy_d3d_sampler_state::OverrideConfigured());
        if (step.lifecycle)
            InstallD3D8StateBlockRecordingHooks(record, vtable);
        if (step.overrides)
            HookD3D8OverrideSlotsLocked(record, vtable);
        armed = record->arming.OverridesArmed();
        record->overridesArmed.store(armed, std::memory_order_release);
        deferred = step.lifecycle && !armed;
        dx8_hook_g_DX8HooksInitialized = true;
    }
    if (deferred) {
        HookLogImportant("DX8: Sampler interception deferred for vtable=%p: no sampler override configured, so "
                         "Get/SetTextureStageState and the state-block hooks stay off (no per-draw cost) until one is",
                         vtable);
    }
    return armed;

}

void ArmD3D8SamplerHooksAtPresent(IDirect3DDevice8* device) {
    if (HookIsShuttingDown() || !device || !ce::legacy_d3d_sampler_state::OverrideConfigured())
        return;
    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    if (!record || record->overridesArmed.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> lock(dx8_hook_g_D3D8SamplerVTableMutex);
        if (!record->arming.OnFrame(true).overrides)
            return;
        HookD3D8OverrideSlotsLocked(record, record->vtable);
        record->overridesArmed.store(true, std::memory_order_release);
    }
    // The shadow is still untracked, so the reconcile that follows bootstraps
    // each stage from what the device holds now.
    HookLogImportant("DX8: Sampler interception armed at Present for vtable=%p (a sampler override was configured "
                     "after device creation)",
                     record->vtable);
}

bool IsD3D8SamplerInterceptionArmed(IDirect3DDevice8* device) {
    const D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    return record && record->overridesArmed.load(std::memory_order_acquire);
}

void InstallD3D8DeviceHooks(IDirect3DDevice8* device) {


    if (!device) {
        return;
    }

    void** deviceVTable = *(void***)device;

    if (VTableHook::Create(reinterpret_cast<void*>(&deviceVTable[D3D8_VTABLE_PRESENT]), (LPVOID)&DetourD3D8Present, (LPVOID*)&dx8_hook_oD3D8Present) ==
        VTableHook::Success) {
        HookLog("DX8: Present hook installed");
    }

    if (VTableHook::Create(reinterpret_cast<void*>(&deviceVTable[D3D8_VTABLE_RESET]), (LPVOID)&DetourD3D8Reset, (LPVOID*)&dx8_hook_oD3D8Reset) ==
        VTableHook::Success) {
        HookLog("DX8: Reset hook installed");
    }

    InstallD3D8SamplerHooks(device);

}


void InstallD3D8CreateDeviceHook(IDirect3D8* d3d8) {


    if (!d3d8) {
        return;
    }

    void** d3d8VTable = *(void***)d3d8;
    if (VTableHook::Create(reinterpret_cast<void*>(&d3d8VTable[D3D8_VTABLE_CREATEDEVICE]), (LPVOID)&DetourD3D8CreateDevice,
                           (LPVOID*)&dx8_hook_oD3D8CreateDevice) == VTableHook::Success) {
        HookLog("DX8: CreateDevice hook installed");
    }

}


void TryInstallDirect3DCreate8Hook(HMODULE d3d8Module) {


    if (!d3d8Module) {
        return;
    }

    std::lock_guard<std::mutex> lock(dx8_hook_g_DX8InitMutex);
    if (dx8_hook_oDirect3DCreate8) {
        dx8_hook_g_HooksInitialized = true;
        return;
    }

    Direct3DCreate8_t direct3DCreate8 =
        reinterpret_cast<Direct3DCreate8_t>(GetProcAddress(d3d8Module, "Direct3DCreate8"));
    if (!direct3DCreate8) {
        HookLog("DX8: Failed to get Direct3DCreate8");
        return;
    }

    Direct3DCreate8Publication publication{dx8_hook_oDirect3DCreate8};
    void* trampoline = nullptr;
    if (!InlineHook::InstallPublished(reinterpret_cast<void*>(direct3DCreate8),
                                      reinterpret_cast<void*>(DetourDirect3DCreate8), &trampoline,
                                      PublishDirect3DCreate8Trampoline, &publication)) {
        HookLog("DX8: Failed to install Direct3DCreate8 hook");
        return;
    }

    dx8_hook_g_HooksInitialized = true;
    HookLog("DX8: Direct3DCreate8 hook installed");

}


IDirect3D8* WINAPI DetourDirect3DCreate8(UINT dx8_hook_sdkVersion) {


    if (!dx8_hook_oDirect3DCreate8) {
        return nullptr;
    }

    IDirect3D8* d3d8 = dx8_hook_oDirect3DCreate8(dx8_hook_sdkVersion);
    if (!HookIsShuttingDown())
        InstallD3D8CreateDeviceHook(d3d8);
    return d3d8;

}


HRESULT STDMETHODCALLTYPE DetourD3D8Present(IDirect3DDevice8* device,  const RECT* pSourceRect,
                                                   const RECT* pDestRect,  HWND hDestWindowOverride,
                                                   const RGNDATA* dx8_hook_pDirtyRegion) {


    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - non-throwing constructor; only registers this entry's thread-state slot
    static const ce::present_reentry::PresentReentryFamily reentryFamily{"DX8 Present", D3D_OK};
    ce::present_reentry::PresentReentryScope reentryScope(reentryFamily);
    if (reentryScope.IsReentrant()) {
        return static_cast<HRESULT>(reentryScope.AnswerNestedPresentation(
            reinterpret_cast<void*>(dx8_hook_oD3D8Present), CE_PRESENT_RETURN_ADDRESS(), nullptr,
            dx8_hook_oD3D8Present, device, pSourceRect, pDestRect, hDestWindowOverride, dx8_hook_pDirtyRegion));
    }
    if (HookIsShuttingDown())
        return dx8_hook_oD3D8Present
                   ? dx8_hook_oD3D8Present(device, pSourceRect, pDestRect, hDestWindowOverride,
                                           dx8_hook_pDirtyRegion)
                   : D3DERR_INVALIDCALL;
    ArmD3D8SamplerHooksAtPresent(device);
    D3D8SamplerVTableRecord* samplerRecord = ResolveD3D8SamplerVTable(device);
    const D3D8SetTextureStageState_t setState = samplerRecord
                                                   ? samplerRecord->setState.load(std::memory_order_acquire)
                                                   : dx8_hook_oD3D8SetTextureStageState;
    const D3D8GetTextureStageState_t getState = samplerRecord
                                                   ? samplerRecord->getState.load(std::memory_order_acquire)
                                                   : dx8_hook_oD3D8GetTextureStageState;
    ce::legacy_d3d_sampler_state::RefreshConfiguration(
        ce::legacy_d3d_sampler_state::Api::D3D8, device,
        reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(setState),
        reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(getState), QueryD3D8MaxAnisotropy);
    // Update performance metrics
    static int64_t qpcFreq = 0;
    if (qpcFreq == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpcFreq = f.QuadPart;
    }
    LARGE_INTEGER qpc;
    ce::hook_clock::QueryCounter(&qpc);
    int64_t us = DisplayTimingQpcToUs(qpc.QuadPart, qpcFreq);
    dx8_hook_g_PerfMetrics.Update(us);

    SharedMemoryLayout* shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    bool captureIncludeOverlay = shm ? shm->overlayConfig.captureIncludeOverlay : true;
    bool shouldDrawOverlay = shm && shm->overlayConfig.showOverlay;
    bool isRecording = g_IPC && g_IPC->IsRecording();
    bool helperRequired = DX8HelperRequired(shm, isRecording);
    HWND targetHwnd = ResolveD3D8TargetWindow(device, hDestWindowOverride);
    if (targetHwnd) {
        dx8_hook_g_CachedHwnd = targetHwnd;
    }
    auto ensureCapture = [&]() {
        if (!targetHwnd) {
            return false;
        }
        if (!dx8_hook_g_DX8Capture.initialized) {
            dx8_hook_g_DX8Capture.Init(device, targetHwnd);
        }
        return dx8_hook_g_DX8Capture.initialized;
    };

    // CPU Prerender Limit
    if (g_IPC && g_IPC->GetSharedMem()->graphicsConfig.prerenderLimit >= 0) {
        ApplyPrerenderLimitDX8(device, g_IPC->GetSharedMem()->graphicsConfig.prerenderLimit);
    }

    // Third-party overlay exclusion: the demand cache is refreshed once per
    // presentation, the BeginScene detour is armed only while an exclusion is
    // configured, and a copy taken before an overlay drew suppresses the one
    // below so a frame is never captured twice.
    ce::dx8_pre_third_party::RefreshDemand(shm, isRecording);
    ce::dx8_pre_third_party::ArmBeginSceneHook(device);
    // Read the marker first: the frame guard below drops it when this
    // presentation ends, so a BeginScene an overlay ran earlier in this frame has
    // to be visible here. A reset ordered before the read answers "nothing
    // copied" and publishes the overlay's pixels a second time.
    const bool capturedBeforeOverlay = ce::dx8_pre_third_party::VideoCapturedBeforeOverlay();
    const bool heldForCeOverlay = ce::dx8_pre_third_party::VideoHeldForCeOverlay();
    const ce::dx8_pre_third_party::FrameGuard frameGuard;
    const ce::dx8_pre_third_party::PresentCapturePlan presentPlan = ce::dx8_pre_third_party::PlanPresentCapture(
        isRecording, shouldDrawOverlay, captureIncludeOverlay,
        !ce::dx8_pre_third_party::CaptureExcludesThirdPartyOverlays(), capturedBeforeOverlay, heldForCeOverlay);

    if (presentPlan.order == ce::dx8_pre_third_party::PresentCaptureOrder::BeforeOverlayDraw && ensureCapture()) {
        dx8_hook_g_DX8Capture.CaptureFrame(device, presentPlan.useFrontBuffer);
    }

    if (shouldDrawOverlay) {
        DrawDX8Overlay(device, targetHwnd);
    }

    if (presentPlan.order == ce::dx8_pre_third_party::PresentCaptureOrder::AfterOverlayDrawBeforePresent &&
        ensureCapture()) {
        dx8_hook_g_DX8Capture.CaptureFrame(device, presentPlan.useFrontBuffer, presentPlan.useHeldCopy);
        if (presentPlan.useHeldCopy)
            ce::dx8_pre_third_party::NoteHeldCopyRead();
    }

    ce::application_present_pacing::PresentPacing presentPacing;
    presentPacing.Begin();
    HRESULT hr = D3D_OK;
    {
        // An overlay whose Present detour runs below CE begins its own scene from
        // inside this call, after CE's own overlay is already in the buffer. The
        // BeginScene detour must not copy that frame again.
        const ce::dx8_pre_third_party::ForwardedPresentGuard forwardedPresent;
        hr = dx8_hook_oD3D8Present(device, pSourceRect, pDestRect, hDestWindowOverride, dx8_hook_pDirtyRegion);
    }

    if (presentPlan.order == ce::dx8_pre_third_party::PresentCaptureOrder::AfterPresent) {
        if (ensureCapture())
            dx8_hook_g_DX8Capture.CaptureFrame(device, presentPlan.useFrontBuffer);
    } else if (!capturedBeforeOverlay && !helperRequired &&
               (dx8_hook_g_DX8Capture.initialized || dx8_hook_g_DX8Capture.d3d9DeviceEx)) {
        dx8_hook_g_DX8Capture.Cleanup();
    }

    // Apply FPS limiter, unless a D3D8-to-D3D9 wrapper's own Present already did
    g_SharedFpsLimiter.SetIPCClient(g_IPC);
    presentPacing.Pace(g_SharedFpsLimiter, false);

    reentryScope.RecordResult(static_cast<long>(hr));
    return hr;

}


HRESULT STDMETHODCALLTYPE DetourD3D8Reset(IDirect3DDevice8* device,  void* dx8_hook_pPresentationParameters) {


    // Also while dormant: Reset fails while a default-pool surface of a retired host generation is alive.
    dx8_hook_g_DX8Capture.ReleaseRetiredHostGeneration(device, "Reset");
    if (HookIsShuttingDown())
        return dx8_hook_oD3D8Reset ? dx8_hook_oD3D8Reset(device, dx8_hook_pPresentationParameters)
                                   : D3DERR_INVALIDCALL;
    HookLog("DX8: Reset called");

    // Cleanup ImGui
    // Cleanup OverlayAdapter
    if (g_OverlayAdapter.IsInitialized()) {
        g_OverlayAdapter.Shutdown();
    }

    // Cleanup capture
    dx8_hook_g_DX8Capture.PrepareForDeviceReset();

    // VSync Override
    if (g_IPC) {
        std::string mode = g_IPC->GetSharedMem()->graphicsConfig.vsyncMode;
        if (mode != "default" && dx8_hook_pPresentationParameters) {
            D3D8_PRESENT_PARAMETERS* pp = (D3D8_PRESENT_PARAMETERS*)dx8_hook_pPresentationParameters;
            if (mode == "off" || mode == "mailbox")
                pp->FullScreen_PresentationInterval = 0x80000000;  // D3DPRESENT_INTERVAL_IMMEDIATE
            else if (mode == "fifo" || mode == "adaptive")
                pp->FullScreen_PresentationInterval = 0x00000001;
        }

        // Backbuffer Count override
        int count = g_IPC->GetSharedMem()->graphicsConfig.backbufferCount;
        if (count >= 2 && count <= 6 && dx8_hook_pPresentationParameters) {
            D3D8_PRESENT_PARAMETERS* pp = (D3D8_PRESENT_PARAMETERS*)dx8_hook_pPresentationParameters;
            pp->BackBufferCount = (UINT)count - 1;
            HookLog("DX8: Reset: Overriding BackBufferCount to %d", count);
        }

        // MSAA override
        if (dx8_hook_pPresentationParameters) {
            // We need the IDirect3D8 object to check support, but Reset doesn't
            // provide it We'll trust the user and just apply it if it's discarded
            // swap effect anyway
            D3D8_PRESENT_PARAMETERS* pp = (D3D8_PRESENT_PARAMETERS*)dx8_hook_pPresentationParameters;
            const char* msaa = g_IPC->GetSharedMem()->graphicsConfig.msaaSamples;
            if (msaa[0] != 'd') {
                DWORD msType = ParseD3D8MSAA(msaa);
                if (msType != 0) {
                    pp->MultiSampleType = msType;
                    pp->SwapEffect = 1;  // DISCARD
                } else if (strcmp(msaa, "off") == 0) {
                    pp->MultiSampleType = 0;
                }
            }
        }
    }

    const HRESULT hr = dx8_hook_oD3D8Reset(device, dx8_hook_pPresentationParameters);
    if (SUCCEEDED(hr)) {
        ce::legacy_d3d_sampler_state::ResetDevice(ce::legacy_d3d_sampler_state::Api::D3D8, device,
                                                  IsD3D8SamplerInterceptionArmed(device));
    }
    return hr;

}


HRESULT STDMETHODCALLTYPE DetourD3D8SetTextureStageState(IDirect3DDevice8* device,  DWORD Stage,  DWORD Type, 
                                                                DWORD dx8_hook_Value) {


    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const D3D8SetTextureStageState_t setState =
        record ? record->setState.load(std::memory_order_acquire) : dx8_hook_oD3D8SetTextureStageState;
    const D3D8GetTextureStageState_t getState =
        record ? record->getState.load(std::memory_order_acquire) : dx8_hook_oD3D8GetTextureStageState;
    if (HookIsShuttingDown() || dx8_hook_g_DX8StateHookBypassDepth > 0) {
        return setState(device, Stage, Type, dx8_hook_Value);
    }
    return ce::legacy_d3d_sampler_state::SetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D8, device, Stage, Type, dx8_hook_Value,
        reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(setState),
        reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(getState), QueryD3D8MaxAnisotropy);

}


HRESULT STDMETHODCALLTYPE DetourD3D8GetTextureStageState(IDirect3DDevice8* device,  DWORD Stage,  DWORD Type, 
                                                                 DWORD* dx8_hook_pValue) {


    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const D3D8SetTextureStageState_t setState =
        record ? record->setState.load(std::memory_order_acquire) : dx8_hook_oD3D8SetTextureStageState;
    const D3D8GetTextureStageState_t getState =
        record ? record->getState.load(std::memory_order_acquire) : dx8_hook_oD3D8GetTextureStageState;
    if (HookIsShuttingDown() || dx8_hook_g_DX8StateHookBypassDepth > 0) {
        return getState(device, Stage, Type, dx8_hook_pValue);
    }
    return ce::legacy_d3d_sampler_state::GetTextureStageState(
        ce::legacy_d3d_sampler_state::Api::D3D8, device, Stage, Type, dx8_hook_pValue,
        reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(getState),
        reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(setState), QueryD3D8MaxAnisotropy);

}


HRESULT STDMETHODCALLTYPE DetourD3D8ApplyStateBlock(IDirect3DDevice8* device,  DWORD dx8_hook_Token) {


    D3D8SamplerVTableRecord* record = ResolveD3D8SamplerVTable(device);
    const D3D8ApplyStateBlock_t applyStateBlock =
        record ? record->applyStateBlock.load(std::memory_order_acquire) : dx8_hook_oD3D8ApplyStateBlock;
    if (!applyStateBlock)
        return E_FAIL;
    const HRESULT hr = applyStateBlock(device, dx8_hook_Token);
    if (!HookIsShuttingDown() && SUCCEEDED(hr) && dx8_hook_g_DX8StateHookBypassDepth == 0) {
        const D3D8SetTextureStageState_t setState =
            record ? record->setState.load(std::memory_order_acquire) : dx8_hook_oD3D8SetTextureStageState;
        const D3D8GetTextureStageState_t getState =
            record ? record->getState.load(std::memory_order_acquire) : dx8_hook_oD3D8GetTextureStageState;
        ce::legacy_d3d_sampler_state::ReconcileAfterExternalStateChange(
            ce::legacy_d3d_sampler_state::Api::D3D8, device, dx8_hook_Token,
            reinterpret_cast<ce::legacy_d3d_sampler_state::SetTextureStageStateFn>(setState),
            reinterpret_cast<ce::legacy_d3d_sampler_state::GetTextureStageStateFn>(getState), QueryD3D8MaxAnisotropy);
    }
    return hr;

}


#include "dx8_hook_internal.h"


HRESULT STDMETHODCALLTYPE DetourD3D8CreateDevice(IDirect3D8* d3d,  UINT Adapter,  UINT DeviceType, 
                                                        HWND hFocusWindow,  DWORD BehaviorFlags, 
                                                        D3D8_PRESENT_PARAMETERS* dx8_hook_pPresentationParameters, 
                                                        IDirect3DDevice8** dx8_hook_ppDevice) {


    if (HookIsShuttingDown()) {
        return dx8_hook_oD3D8CreateDevice
                   ? dx8_hook_oD3D8CreateDevice(d3d, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                                dx8_hook_pPresentationParameters, dx8_hook_ppDevice)
                   : D3DERR_INVALIDCALL;
    }
    if (g_IPC && dx8_hook_pPresentationParameters) {
        std::string mode = g_IPC->GetSharedMem()->graphicsConfig.vsyncMode;
        if (mode != "default") {
            if (mode == "off" || mode == "mailbox")
                dx8_hook_pPresentationParameters->FullScreen_PresentationInterval = 0x80000000;
            else if (mode == "fifo" || mode == "adaptive")
                dx8_hook_pPresentationParameters->FullScreen_PresentationInterval = 0x00000001;
            HookLog("DX8: CreateDevice VSync overridden to %08x",
                    dx8_hook_pPresentationParameters->FullScreen_PresentationInterval);
        }

        // Backbuffer Count override
        int count = g_IPC->GetSharedMem()->graphicsConfig.backbufferCount;
        if (count >= 2 && count <= 6) {
            dx8_hook_pPresentationParameters->BackBufferCount = (UINT)count - 1;
            HookLog("DX8: CreateDevice: Overriding BackBufferCount to %d", count);
        }

        // MSAA override
        ApplyDX8MSAAOverride(d3d, Adapter, DeviceType, dx8_hook_pPresentationParameters);
    }

    HRESULT hr =
        dx8_hook_oD3D8CreateDevice(d3d, Adapter, DeviceType, hFocusWindow, BehaviorFlags, dx8_hook_pPresentationParameters, dx8_hook_ppDevice);

    if (SUCCEEDED(hr) && dx8_hook_ppDevice && *dx8_hook_ppDevice) {
        // Hooks first: whether the override hooks are armed decides how the
        // shadow starts (hook_arming_policy.h).
        InstallD3D8DeviceHooks(*dx8_hook_ppDevice);
        ce::legacy_d3d_sampler_state::RegisterDevice(ce::legacy_d3d_sampler_state::Api::D3D8, *dx8_hook_ppDevice, true,
                                                     IsD3D8SamplerInterceptionArmed(*dx8_hook_ppDevice),
                                                     QueryD3D8MaxAnisotropy);
    }

    return hr;

}


DX8StateHookBypassScope::~DX8StateHookBypassScope() {


        if (dx8_hook_g_DX8StateHookBypassDepth > 0) {
            --dx8_hook_g_DX8StateHookBypassDepth;
        }

}

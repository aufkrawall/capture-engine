#include "dxgi_shared_internal.h"
#include "fullscreen_state_unwrap_policy.h"

// Native SetFullscreenState body boundary: unwraps a CE-wrapped IDXGIOutput
// before it reaches real DXGI, for every chain object the caller holds.
//
// A game can hold a RAW swapchain (D3D10 compatibility mode in
// wrapper_hooks_devices.cpp, preserved identity below a foreign chain or an FG
// bypass in dxgi_factory_wrap.cpp) together with a wrapped output from
// CWrapDXGIAdapter::EnumOutputs, and call SetFullscreenState directly on the raw
// chain. No CE wrapper hop exists on that path, and real DXGI calls vtable slots
// beyond the wrapper's implemented interface set - the BioShock 2007 x86
// Alt+Enter crash with the Steam overlay loaded (real DXGI executing the
// IDXGIOutput6 type-name string at slot +0x84).
//
// The hook follows the resize reconciliation pattern
// (DXGIShared::InstallResizeReconciliationHooks): all DXGI swapchains share one
// CDXGISwapChain vtable, so one body claim covers every chain - including chains
// created before or after the install and chains CE never wraps. The detour
// forwards the chain pointer untouched (raw chain identity and the foreign hook
// chain order are preserved) and unwraps only pTarget. Site policy:
// fullscreen_state_unwrap_policy.h.

namespace DXGIShared {

PFN_SetFullscreenState dxgi_shared_oSetFullscreenStateUnwrap = nullptr;

namespace {

// IDXGISwapChain vtable slot of SetFullscreenState: Present is 8 and GetBuffer 9
// (ce::vtable_slot_owner::kOverlayHookedSwapchainSlots), ResizeBuffers is 13, so
// SetFullscreenState sits at 10, between GetBuffer and GetFullscreenState.
constexpr size_t kSetFullscreenStateSlot = 10;

void** s_fullscreenStateHookedVTable = nullptr;
std::atomic<bool> s_bodyRefusedForGood{false};

// Published before the body patch becomes reachable, so the detour can always
// forward (it fails the call without a predecessor).
void PublishSetFullscreenStateUnwrapTrampoline(void* trampoline, void*) {
    dxgi_shared_oSetFullscreenStateUnwrap = reinterpret_cast<PFN_SetFullscreenState>(trampoline);
}

}  // namespace

HRESULT STDMETHODCALLTYPE DetourSetFullscreenStateUnwrapOnly(IDXGISwapChain* pSwapChain, BOOL Fullscreen,
                                                             IDXGIOutput* pTarget) {
    const PFN_SetFullscreenState original = dxgi_shared_oSetFullscreenStateUnwrap;
    if (!original) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (IsProcessTerminating()) {
        // True process teardown (set by DllMain DLL_PROCESS_DETACH with
        // lpReserved!=NULL, the module's std::atexit handler, or the dynamic-detach
        // path in main_dllmain.cpp): do not QI a possibly foreign output under the
        // loader lock; forward exactly what the caller gave us. Ordinary host
        // disconnection only sets the hook-shutdown flag (RequestHookShutdown in
        // DeactivateHookRuntimeAndWaitForHost) while the game keeps running - that
        // window must STILL unwrap, or the dormant runtime reintroduces the exact
        // crash this detour exists to prevent.
        return original(pSwapChain, Fullscreen, pTarget);
    }
    // Only the output is unwrapped; the chain pointer goes down untouched, so raw
    // chain identity and the foreign hook chain order are preserved. Foreign/raw
    // outputs fail the marker QI and pass through unchanged; null stays null.
    return original(pSwapChain, Fullscreen, DeWrap(pTarget));
}

// One process-wide claim on the native SetFullscreenState body, installed from
// every witness of a real chain (creation detours, the factory wrapper, the
// device-and-swapchain export hooks, the temp bootstrap, the late-attach
// refresh). After the first success every later call early-outs on the latched
// vtable.
bool InstallFullscreenStateUnwrapHook(IDXGISwapChain* pSwapChain, const char* source) {
    if (!pSwapChain) {
        return false;
    }

    std::lock_guard<std::mutex> installLock(g_SharedMutex);

    void** vtable = *(void***)pSwapChain;
    if (!vtable) {
        HookLog("DXGIShared::InstallFullscreenStateUnwrapHook: Invalid vtable (source=%s)",
                source ? source : "unknown");
        return false;
    }
    if (s_fullscreenStateHookedVTable == vtable) {
        return true;
    }
    if (s_fullscreenStateHookedVTable) {
        // The detour uses one predecessor set; replacing it while the old vtable
        // can still reach CE would route in-flight calls through the wrong
        // implementation. The established claim keeps covering its own chains.
        HookLogImportant(
            "DXGIShared::InstallFullscreenStateUnwrapHook: Preserving established fullscreen claim old=%p new=%p "
            "(source=%s)",
            s_fullscreenStateHookedVTable, vtable, source ? source : "unknown");
        return true;
    }

    // Neither the vtable slot nor the entry of the function it points to is CE's
    // to take: a slot-hooking overlay patches those entries. CE hooks below the
    // entry, as it does for Present and the resize reconciliation.
    void* const target = *reinterpret_cast<void* volatile*>(&vtable[kSetFullscreenStateSlot]);
    // The system image, never the loader's base-name match (a game-directory
    // proxy dxgi.dll wins that lookup). This also refuses a CE wrapper vtable,
    // whose slot leads to CWrapDXGISwapChain::SetFullscreenState instead.
    if (!target || !IsAddressInsideSystemDXGI(target)) {
        HookLogImportant(
            "DXGIShared::InstallFullscreenStateUnwrapHook: SetFullscreenState slot %p is not dxgi's own function "
            "(another component owns it, or the chain is not a real DXGI chain) - native unwrap UNAVAILABLE "
            "(source=%s vtable=%p)",
            target, source ? source : "unknown", vtable);
        return false;
    }

    using ce::fullscreen_state_unwrap::Site;
    Site site = Site::kNone;
    const bool overlayLoaded = IsThirdPartyOverlayLoaded();
    // Retried like Present and the resize claim: one strict attempt can lose the
    // body to a transient thread-creation race and take the entry instead.
    if (!s_bodyRefusedForGood.load(std::memory_order_acquire) &&
        InlineHook::InstallDeepHookPublishedWithRetry("DXGIShared::InstallFullscreenStateUnwrapHook",
                                                      "SetFullscreenState", target,
                                                      reinterpret_cast<void*>(DetourSetFullscreenStateUnwrapOnly),
                                                      &PublishSetFullscreenStateUnwrapTrampoline, nullptr,
                                                      ce::resize_reconcile_hook::kAssumedForeignEntryPatchSize)) {
        site = Site::kBodyBelowEntry;
    } else {
        const auto failure = InlineHook::GetLastDeepHookQuiesceFailure();
        if (!ce::hook_patch::IsRetryableQuiesceFailure(failure)) {
            s_bodyRefusedForGood.store(true, std::memory_order_release);
        }
        const Site fallback = ce::fullscreen_state_unwrap::ChooseSiteAfterBodyHookRefused(overlayLoaded);
        void* trampoline = nullptr;
        if (fallback == Site::kEntry &&
            InlineHook::InstallPublished(target, reinterpret_cast<void*>(DetourSetFullscreenStateUnwrapOnly),
                                         &trampoline, &PublishSetFullscreenStateUnwrapTrampoline, nullptr)) {
            site = Site::kEntry;
        } else {
            HookLogImportant(
                "DXGIShared::InstallFullscreenStateUnwrapHook: SetFullscreenState body hook at %p refused (%s)%s",
                target, ce::hook_patch::GetQuiesceFailureName(failure),
                fallback == Site::kNone
                    ? " - a third-party overlay is loaded, so CE leaves the entry to it and takes no site"
                    : " and the entry prepend failed too");
        }
    }
    if (site != Site::kNone) {
        s_fullscreenStateHookedVTable = vtable;
    }
    HookLogImportant(
        "DXGIShared::InstallFullscreenStateUnwrapHook: native SetFullscreenState unwrap %s (source=%s vtable=%p "
        "target=%p overlays=%d)",
        ce::fullscreen_state_unwrap::SiteName(site), source ? source : "unknown", vtable, target,
        overlayLoaded ? 1 : 0);
    return site != Site::kNone;
}

}  // namespace DXGIShared

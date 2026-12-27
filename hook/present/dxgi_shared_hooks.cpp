#include "dxgi_shared_internal.h"
#include "present_vtable_dispatch.h"
#include "hook/runtime/hook_clock.h"
#include "dxgi_color_space_hook_policy.h"
#include "dxgi_present_hook_policy.h"
#include "resize_reconcile_hook_policy.h"
#include "common/logging/log_meter.h"

#include <cstring>

namespace DXGIShared {
bool HasExternalEntryHook(const void* target) {
    const auto* code = static_cast<const uint8_t*>(target);
    if (!IsReadableMemory(code, 16)) {
        return false;
    }
    return code[0] == 0xE9 || (code[0] == 0xFF && code[1] == 0x25);
}
}

namespace DXGIShared {
// Resolves the target of an E9 (near JMP) hook at the given function address.
// Returns the absolute address of the hook handler, or nullptr if no E9 JMP
// is present or the function body is unreadable.
void* ResolveE9JmpTarget(void* funcAddress) {
    if (!funcAddress) {
        return nullptr;
    }
    const auto* code = static_cast<const uint8_t*>(funcAddress);
    if (!IsReadableMemory(code, 5)) {
        return nullptr;
    }
    if (code[0] != 0xE9) {
        return nullptr;
    }
    int32_t relOffset;
    memcpy(&relOffset, code + 1, sizeof(relOffset));
    return static_cast<uint8_t*>(funcAddress) + 5 + relOffset;
}
}

namespace DXGIShared {
void* ResolveFF25JmpTarget(void* funcAddress) {
    if (!funcAddress) {
        return nullptr;
    }
    const auto* code = static_cast<const uint8_t*>(funcAddress);
    if (!IsReadableMemory(code, 14)) {
        return nullptr;
    }
    if (code[0] != 0xFF || code[1] != 0x25) {
        return nullptr;
    }

    int32_t dispOffset = 0;
    memcpy(&dispOffset, code + 2, sizeof(dispOffset));
    const void* targetSlot = code + 6 + dispOffset;
    if (!IsReadableMemory(targetSlot, sizeof(void*))) {
        return nullptr;
    }
    // Foreign hook thunks are byte-packed, so the pointer slot is not guaranteed to be
    // 8-byte aligned; a direct pointer load there is UB (UBSan misaligned-load report).
    void* target = nullptr;
    memcpy(static_cast<void*>(&target), targetSlot, sizeof(target));
    return target;
}
}

namespace DXGIShared {
PFN_Present EnsurePresentBypassTrampoline() {
    if (dxgi_shared_oPresentBypass) {
        return dxgi_shared_oPresentBypass;
    }

    std::lock_guard<std::mutex> lock(g_SharedMutex);
    if (dxgi_shared_oPresentBypass) {
        return dxgi_shared_oPresentBypass;
    }

    const PFN_Present presentOriginal = dxgi_shared_oPresent;
    if (!presentOriginal || presentOriginal == DetourPresent || !HasExternalEntryHook((const void*)presentOriginal)) {
        return nullptr;
    }

    void* bypass = InlineHook::CreateBypassTrampoline((void*)presentOriginal);
    if (!bypass) {
        static int s_bypassFailLogCount = 0;
        if (s_bypassFailLogCount++ < 5) {
            HookLogImportant("DXGIShared: Failed to lazily create Present bypass trampoline from %p", presentOriginal);
        }
        return nullptr;
    }

    dxgi_shared_oPresentBypass = (PFN_Present)bypass;
    HookLogImportant("DXGIShared: Lazily created Present bypass trampoline at %p from %p", bypass, presentOriginal);
    return dxgi_shared_oPresentBypass;
}
}

namespace DXGIShared {
PFN_Present1 EnsurePresent1BypassTrampoline() {
    if (dxgi_shared_oPresent1Bypass) {
        return dxgi_shared_oPresent1Bypass;
    }

    std::lock_guard<std::mutex> lock(g_SharedMutex);
    if (dxgi_shared_oPresent1Bypass) {
        return dxgi_shared_oPresent1Bypass;
    }

    const PFN_Present1 present1Original = dxgi_shared_oPresent1;
    if (!present1Original || present1Original == DetourPresent1 ||
        !HasExternalEntryHook((const void*)present1Original)) {
        return nullptr;
    }

    void* bypass = InlineHook::CreateBypassTrampoline((void*)present1Original);
    if (!bypass) {
        static int s_bypassFailLogCount = 0;
        if (s_bypassFailLogCount++ < 5) {
            HookLogImportant("DXGIShared: Failed to lazily create Present1 bypass trampoline from %p",
                             present1Original);
        }
        return nullptr;
    }

    dxgi_shared_oPresent1Bypass = (PFN_Present1)bypass;
    HookLogImportant("DXGIShared: Lazily created Present1 bypass trampoline at %p from %p", bypass, present1Original);
    return dxgi_shared_oPresent1Bypass;
}
}

namespace DXGIShared {
HRESULT STDMETHODCALLTYPE DetourSetColorSpace1(IDXGISwapChain* pSwapChain, DXGI_COLOR_SPACE_TYPE colorSpace) {
    const PFN_SetColorSpace1 original = dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire);
    if (!original) {
        static std::atomic<int> s_missingTrampolineLogCount{0};
        if (s_missingTrampolineLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
            HookLogImportant(
                "DXGI: SetColorSpace1 detour entered without a published trampoline; failing closed sc=%p cs=%d",
                pSwapChain, static_cast<int>(colorSpace));
        }
        return DXGI_ERROR_UNSUPPORTED;
    }

    const HRESULT result = original(pSwapChain, colorSpace);
    // Also while dormant: a game that switches HDR with CaptureEngine closed is still running when it starts again.
    if (SUCCEEDED(result) &&
        ce::presentation_color::ShouldRecordDetouredColorSpaceChange(dxgi_shared_s_wrapperSetColorSpaceForwardDepth)) {
        bool changed = false;
        if (RecordSwapChainColorSpace(pSwapChain, colorSpace, &changed) && changed) {
            HookLogImportant("DXGI: Swapchain presentation color space changed source=inline sc=%p cs=%d",
                             pSwapChain, static_cast<int>(colorSpace));
        }
    }
    return result;
}
}

namespace DXGIShared {
HRESULT SetSwapChainColorSpaceFromWrapper(IDXGISwapChain3* callableSwapChain, IDXGISwapChain* identitySwapChain,
                                          DXGI_COLOR_SPACE_TYPE colorSpace) {
    if (!callableSwapChain) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    ++dxgi_shared_s_wrapperSetColorSpaceForwardDepth;
    const auto depthGuard = ce::make_scope_guard([]() { --dxgi_shared_s_wrapperSetColorSpaceForwardDepth; });
    const HRESULT result = callableSwapChain->SetColorSpace1(colorSpace);
    if (SUCCEEDED(result)) {
        IDXGISwapChain* identity = identitySwapChain ? identitySwapChain : callableSwapChain;
        bool changed = false;
        if (RecordSwapChainColorSpace(identity, colorSpace, &changed) && changed) {
            HookLogImportant("DXGI: Swapchain presentation color space changed source=wrapper sc=%p cs=%d",
                             identity, static_cast<int>(colorSpace));
        }
    }
    return result;
}
}

namespace DXGIShared {
void* ReadSwapChainSetColorSpace1Method(IDXGISwapChain* swapChain) {
    if (!swapChain) {
        return nullptr;
    }
    IDXGISwapChain3* colorSpaceSwapChain = nullptr;
    if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&colorSpaceSwapChain))) || !colorSpaceSwapChain) {
        return nullptr;
    }
    void** colorSpaceVtable = *reinterpret_cast<void***>(colorSpaceSwapChain);
    void* colorSpaceAddress =
        colorSpaceVtable && IsReadableMemory(reinterpret_cast<const void*>(&colorSpaceVtable[38]), sizeof(void*))
            ? colorSpaceVtable[38]
            : nullptr;
    colorSpaceSwapChain->Release();
    return colorSpaceAddress;
}

void PublishSetColorSpace1Trampoline(void* trampoline, void* target) {
    if (trampoline) {
        dxgi_shared_oSetColorSpace1Target.store(target, std::memory_order_release);
    }
    dxgi_shared_oSetColorSpace1Trampoline.store(reinterpret_cast<PFN_SetColorSpace1>(trampoline),
                                                std::memory_order_release);
    if (!trampoline) {
        dxgi_shared_oSetColorSpace1Target.store(nullptr, std::memory_order_release);
    }
}
}

namespace DXGIShared {
bool InstallSetColorSpace1InlineHook(IDXGISwapChain* pSwapChain, const char* source) {
    if (!pSwapChain) {
        return false;
    }
    if (dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire)) {
        void* const hookedTarget = dxgi_shared_oSetColorSpace1Target.load(std::memory_order_acquire);
        void* const method = ReadSwapChainSetColorSpace1Method(pSwapChain);
        if (method && hookedTarget && (method == hookedTarget || method == reinterpret_cast<void*>(DetourSetColorSpace1))) {
            return true;
        }
        static ce::log_meter::ChangeGate s_unmatchedTargetGate;
        if (const auto verdict = s_unmatchedTargetGate.Observe(ce::log_meter::FieldKey(method, hookedTarget))) {
            HookLogImportant(
                "DXGI: SetColorSpace1 inline hook covers %p, not %s swapchain %p method=%p; leaving it uncertain%s",
                hookedTarget, source ? source : "unknown", pSwapChain, method,
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return false;
    }

    // Inline-hook the real DXGI implementation only. Hooking the wrapper method
    // would make the detour's trampoline call back into the wrapper and recreate
    // the unsafe wrapper/detour composition that this path is designed to avoid.
    if (IsWrappedSwapChainObject(pSwapChain)) {
        static std::atomic<int> s_wrapperTargetLogCount{0};
        if (s_wrapperTargetLogCount.fetch_add(1, std::memory_order_relaxed) < 3) {
            HookLog("DXGI: SetColorSpace1 inline tracking skipped for wrapped %s swapchain %p",
                    source ? source : "unknown", pSwapChain);
        }
        return false;
    }

    std::lock_guard<std::mutex> installLock(dxgi_shared_s_setColorSpace1HookMutex);
    if (dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire)) {
        return true;
    }

    IDXGISwapChain3* colorSpaceSwapChain = nullptr;
    if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&colorSpaceSwapChain))) || !colorSpaceSwapChain) {
        static std::atomic<int> s_unsupportedLogCount{0};
        if (s_unsupportedLogCount.fetch_add(1, std::memory_order_relaxed) < 3) {
            HookLog("DXGI: SetColorSpace1 tracking unavailable for %s swapchain %p (IDXGISwapChain3 unsupported)",
                    source ? source : "unknown", pSwapChain);
        }
        return false;
    }

    void** colorSpaceVtable = *reinterpret_cast<void***>(colorSpaceSwapChain);
    void* colorSpaceAddress =
        colorSpaceVtable && IsReadableMemory(reinterpret_cast<const void*>(&colorSpaceVtable[38]), sizeof(void*)) ? colorSpaceVtable[38] : nullptr;
    colorSpaceSwapChain->Release();
    if (!colorSpaceAddress || colorSpaceAddress == reinterpret_cast<void*>(DetourSetColorSpace1)) {
        HookLogImportant("DXGI: Refusing unsafe SetColorSpace1 hook target source=%s sc=%p target=%p",
                         source ? source : "unknown", pSwapChain, colorSpaceAddress);
        return false;
    }

    char colorSpaceModulePath[MAX_PATH] = {};
    if (ce::overlay_compat::TryGetModulePathFromCodeAddress(colorSpaceAddress, colorSpaceModulePath,
                                                            sizeof(colorSpaceModulePath)) &&
        ce::dxgi_present_hook::IsFrameGenerationProxySwapchainMethodPath(colorSpaceModulePath)) {
        static ce::log_meter::ChangeGate s_fgProxyColorSpaceGate;
        if (const auto verdict =
                s_fgProxyColorSpaceGate.Observe(ce::log_meter::FieldKey(colorSpaceAddress, source ? source : ""))) {
            HookLogImportant(
                "DXGI: Skipping SetColorSpace1 hook on frame-generation proxy method (source=%s sc=%p target=%p "
                "module=%s) — waiting for the native DXGI swapchain%s",
                source ? source : "unknown", pSwapChain, colorSpaceAddress, colorSpaceModulePath,
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return false;
    }

    // A loaded overlay owns the entry even while it still reads clean. Steam follows slot 38's
    // entry jump and cannot decode CE's detour prolog, so take the body view before any prepend.
    const bool foreignEntryJumpVisible = HasExternalEntryHook(colorSpaceAddress);
    const size_t loadedOverlayCount =
        ce::overlay_compat::CountLoadedTrackedOverlayModules(ce::overlay_compat::TrackedOverlaySubset::kOverlay);
    const bool entryForeignOwned =
        ce::dxgi_color_space_hook::IsSetColorSpace1EntryForeignOwned(foreignEntryJumpVisible, loadedOverlayCount);

    void* colorSpaceTrampoline = nullptr;
    if (entryForeignOwned) {
        // Retried like Present: one strict attempt lost the body to a transient thread-creation race and
        // took the entry instead (Talos + Steam, 20261024_124142, `unstable-thread-snapshot` at bootstrap).
        colorSpaceTrampoline = InlineHook::InstallDeepHookPublishedWithRetry(
            "DXGI", "SetColorSpace1", colorSpaceAddress, reinterpret_cast<void*>(DetourSetColorSpace1),
            PublishSetColorSpace1Trampoline, colorSpaceAddress,
            ce::dxgi_color_space_hook::SetColorSpace1BelowChainPatchSpan(foreignEntryJumpVisible, loadedOverlayCount));
    }
    if (!ce::dxgi_color_space_hook::ShouldPrependSetColorSpace1Entry(entryForeignOwned, colorSpaceTrampoline != nullptr)) {
        HookLogImportant(
            "DXGI: SetColorSpace1 body tracking installed source=%s target=%p trampoline=%p loadedOverlays=%zu "
            "foreignJumpVisible=%d; entry left to the foreign overlay chain",
            source ? source : "unknown", colorSpaceAddress, colorSpaceTrampoline, loadedOverlayCount,
            foreignEntryJumpVisible ? 1 : 0);
        return true;
    }
    if (entryForeignOwned) {
        static std::atomic<int> s_bodyFallbackLogCount{0};
        if (s_bodyFallbackLogCount.fetch_add(1, std::memory_order_relaxed) < 3) {
            HookLogImportant(
                "DXGI: SetColorSpace1 body tracking refused source=%s target=%p loadedOverlays=%zu "
                "foreignJumpVisible=%d; falling back to the entry patch",
                source ? source : "unknown", colorSpaceAddress, loadedOverlayCount, foreignEntryJumpVisible ? 1 : 0);
        }
    }
    if (!InlineHook::InstallPublished(colorSpaceAddress, reinterpret_cast<void*>(DetourSetColorSpace1),
                                      &colorSpaceTrampoline, PublishSetColorSpace1Trampoline, colorSpaceAddress)) {
        if (dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire)) {
            return true;
        }
        HookLogImportant(
            "DXGI: SetColorSpace1 inline tracking unavailable source=%s sc=%p target=%p; wrapper tracking remains available",
            source ? source : "unknown", pSwapChain, colorSpaceAddress);
        return false;
    }

    HookLogImportant("DXGI: SetColorSpace1 inline tracking installed source=%s target=%p trampoline=%p",
                     source ? source : "unknown", colorSpaceAddress, colorSpaceTrampoline);
    return true;
}
}

namespace {
// Published before the body patch becomes reachable, so the detour can always
// forward (it fails the call without a predecessor).
void PublishResizeReconcileTrampoline(void* trampoline, void*) {
    DXGIShared::dxgi_shared_oResizeBuffersReconcile = reinterpret_cast<PFN_ResizeBuffers>(trampoline);
}

void PublishResize1ReconcileTrampoline(void* trampoline, void*) {
    DXGIShared::dxgi_shared_oResizeBuffers1Reconcile = reinterpret_cast<PFN_ResizeBuffers1>(trampoline);
}
}  // namespace

namespace DXGIShared {
// CE adds DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT to the
// application's creation descriptor for `backbuffer_count`, and DXGI then
// rejects every application ResizeBuffers call whose flags disagree with the
// created chain in that bit (see swapchain_flag_policy.h). Hiding the flag
// again therefore is not optional, and it must not depend on any of the
// decisions CE makes about Present: a foreign Present chain, a preserved real
// swapchain identity, or a runtime-owned chain all leave the application
// calling ResizeBuffers on the real object.
//
// The ResizeBuffers/ResizeBuffers1 slots are independent of the contested
// Present entry, and all DXGI swapchains in a process share one
// CDXGISwapChain vtable, so one claim covers every chain — including chains
// created before or after this call, and chains CE never wraps.
bool InstallResizeReconciliationHooks(IDXGISwapChain* pSwapChain, const char* source) {
    if (!pSwapChain) {
        return false;
    }

    std::lock_guard<std::mutex> installLock(g_SharedMutex);

    void** vtable = *(void***)pSwapChain;
    if (!vtable) {
        HookLog("DXGIShared::InstallResizeReconciliationHooks: Invalid vtable (source=%s)",
                source ? source : "unknown");
        return false;
    }
    if (dxgi_shared_s_resizeHookedVTable == vtable) {
        return true;
    }
    if (dxgi_shared_s_resizeHookedVTable) {
        // The detours use one predecessor set; replacing it while the old vtable
        // can still reach CE would route in-flight resizes through the wrong
        // implementation. The established claim keeps covering its own chains.
        HookLogImportant(
            "DXGIShared::InstallResizeReconciliationHooks: Preserving established resize claim old=%p new=%p "
            "(source=%s)",
            dxgi_shared_s_resizeHookedVTable, vtable, source ? source : "unknown");
        return true;
    }

    // Neither the vtable slots nor the entries of the functions they point to are
    // CE's to take (see resize_reconcile_hook_policy.h): the Steam overlay patches
    // those entries when the game creates its swapchain, skips one that already
    // jumps into another module, and then never releases the reference it holds
    // on each back buffer - every resize is refused (Talos Reawakened,
    // logs/20260926_192858 with CE in slot 13, logs/20260927_031545 with CE at
    // the entry). CE hooks below the entry, as it does for Present.
    void* const resizeTarget = *reinterpret_cast<void* volatile*>(&vtable[13]);
    void* const resize1Target = *reinterpret_cast<void* volatile*>(&vtable[39]);
    // The system image, never the loader's base-name match: a game-directory proxy dxgi.dll wins
    // that lookup, and the genuine system ResizeBuffers then read as "not dxgi's own function"
    // (The Witcher 3 with a ReShade proxy, logs/witcher3windownotappear: slot ...4B6C30 inside the
    // system dxgi at ...480000, base-name lookup -> the proxy at ...600000).
    const auto inDxgi = [](void* address) { return address && IsAddressInsideSystemDXGI(address); };
    if (!inDxgi(resizeTarget)) {
        HookLogImportant(
            "DXGIShared::InstallResizeReconciliationHooks: ResizeBuffers slot %p is not dxgi's own function (another "
            "component owns it) — reconciliation UNAVAILABLE, backbuffer_count will NOT add the waitable object "
            "(source=%s vtable=%p)",
            resizeTarget, source ? source : "unknown", vtable);
        return false;
    }

    const bool overlayLoaded = IsThirdPartyOverlayLoaded();
    const auto hookSite = [&](void* target, void* detour, void (*publish)(void*, void*), bool alreadyHooked,
                              std::atomic<bool>& bodyRefusedForGood, const char* method) {
        using ce::resize_reconcile_hook::Site;
        if (alreadyHooked) {
            return Site::kBodyBelowEntry;  // an earlier call installed it; the trampoline is published
        }
        // Retried like Present: one strict attempt lost both resize sites for the session in
        // BioShock Infinite (20261017_003122, `unstable-thread-snapshot` at every swapchain event).
        if (!bodyRefusedForGood.load(std::memory_order_acquire) &&
            InlineHook::InstallDeepHookPublishedWithRetry("DXGIShared::InstallResizeReconciliationHooks", method,
                                                          target, detour, publish, nullptr,
                                                          ce::resize_reconcile_hook::kAssumedForeignEntryPatchSize)) {
            return Site::kBodyBelowEntry;
        }
        const auto failure = InlineHook::GetLastDeepHookQuiesceFailure();
        if (!ce::hook_patch::IsRetryableQuiesceFailure(failure)) {
            bodyRefusedForGood.store(true, std::memory_order_release);
        }
        const Site fallback = ce::resize_reconcile_hook::ChooseSiteAfterBodyHookRefused(overlayLoaded);
        void* trampoline = nullptr;
        if (fallback == Site::kEntry && InlineHook::InstallPublished(target, detour, &trampoline, publish, nullptr)) {
            return Site::kEntry;
        }
        HookLogImportant(
            "DXGIShared::InstallResizeReconciliationHooks: %s body hook at %p refused (%s)%s", method, target,
            ce::hook_patch::GetQuiesceFailureName(failure),
            fallback == Site::kNone ? " - a third-party overlay is loaded, so CE leaves the entry to it and takes no "
                                      "site"
                                    : " and the entry prepend failed too");
        return Site::kNone;
    };

    static std::atomic<bool> s_resizeBodyRefusedForGood{false};
    static std::atomic<bool> s_resize1BodyRefusedForGood{false};
    const auto resizeSite =
        hookSite(resizeTarget, reinterpret_cast<void*>(DetourResizeBuffersReconcileOnly),
                 PublishResizeReconcileTrampoline, dxgi_shared_oResizeBuffersReconcile != nullptr,
                 s_resizeBodyRefusedForGood, "ResizeBuffers");
    const bool hasResize1 = inDxgi(resize1Target);
    const auto resize1Site =
        hasResize1 ? hookSite(resize1Target, reinterpret_cast<void*>(DetourResizeBuffers1ReconcileOnly),
                              PublishResize1ReconcileTrampoline, dxgi_shared_oResizeBuffers1Reconcile != nullptr,
                              s_resize1BodyRefusedForGood, "ResizeBuffers1")
                   : ce::resize_reconcile_hook::Site::kNone;
    // Both methods hide the flag, or CE must not add it: an application resizing
    // through the unhooked one would be refused with E_INVALIDARG.
    const bool resizeHooked = resizeSite != ce::resize_reconcile_hook::Site::kNone &&
                              (!hasResize1 || resize1Site != ce::resize_reconcile_hook::Site::kNone);
    if (resizeHooked) {
        dxgi_shared_s_resizeHookedVTable = vtable;
        // Which functions are covered, so a create can ask whether CE also sees this chain's resizes
        // (IsSwapchainResizeCoveredByReconciliationHooks) before it returns the real object.
        dxgi_shared_s_resizeReconcileTarget = resizeTarget;
        dxgi_shared_s_resize1ReconcileTarget = hasResize1 ? resize1Target : nullptr;
    }
    HookLogImportant(
        "DXGIShared::InstallResizeReconciliationHooks: resize flag reconciliation %s (source=%s vtable=%p "
        "ResizeBuffers=%p site=%s ResizeBuffers1=%p site=%s overlayLoaded=%d; vtable slots and function entries left "
        "to slot-hooking overlays) — backbuffer_count may%s add the waitable object to application swapchains",
        resizeHooked ? "ready" : "UNAVAILABLE", source ? source : "unknown", vtable, resizeTarget,
        ce::resize_reconcile_hook::SiteName(resizeSite), resize1Target,
        ce::resize_reconcile_hook::SiteName(resize1Site), overlayLoaded ? 1 : 0, resizeHooked ? "" : " NOT");
    return resizeHooked;
}

bool ReconcilesApplicationResizeFlags() {
    return dxgi_shared_s_resizeHookedVTable != nullptr;
}
}

namespace DXGIShared {
bool InstallHooks(IDXGISwapChain* pSwapChain, bool presentOnly) {
    // NOTE: This function should only be called for DX11/DX10 games.
    // DX12 games use wrapper-based Present interception (CWrapDXGISwapChain).
    // Calling this for DX12 can cause conflicts and stack overflow crashes
    // due to two competing Present interception mechanisms.
    // See: dx12_hook.cpp for the wrapper-based approach.

    if (!pSwapChain)
        return false;

    static std::atomic<int> s_installCount{0};
    int count = s_installCount.fetch_add(1);
    HookLog("DXGIShared::InstallHooks CALLED #%d (swapchain=%p, presentOnly=%d)", count, pSwapChain,
            presentOnly ? 1 : 0);

    InstallSetColorSpace1InlineHook(pSwapChain, "vtable-path");

    // Before any Present decision: the application's resize calls must agree with
    // the creation flags CE gave the chain, and that is true no matter who owns
    // Present. Taken outside the install mutex below because it takes it itself.
    InstallResizeReconciliationHooks(pSwapChain, "InstallHooks");

    // Third-party overlays can install their own DXGI hooks and form recursive
    // Present chains with vtable patching. In that case the wrapper-based path
    // remains active and avoids hook wars.
    const bool overlayLoaded = IsThirdPartyOverlayLoaded();
    const bool keepVTablePristine = IsPresentEntryLeftToForeignChain() &&
        ce::dxgi_present_hook::ShouldKeepVTablePristineForReservedEntry(
            PresentVTableMethodsTargetSystemDXGI(pSwapChain), overlayLoaded);
    if (!DXGIShared::ShouldInstallSwapchainHooksWithThirdPartyOverlay(overlayLoaded,
                                                                      HasPresentDetourHooks(),
                                                                      keepVTablePristine)) {
        HookLogImportant(
            "DXGIShared::InstallHooks: Reserved or foreign-owned Present entry, keeping the swapchain "
            "vtable pristine (deep-body interception)");
        return true;
    }

    return InstallSwapchainPresentVTableHooks(pSwapChain);
}
}

namespace DXGIShared {
// A deep body hook below a foreign Present chain is a full-strength CE Present view: every
// present reaches DetourPresent through it, exactly as with an entry prepend. It must
// therefore count here, or DX12Hook keeps reporting "no Present hooks" and the swapchain
// wrapper keeps running its own second Present path against the same frames.
bool HasPresentInlineHooks() {
    return dxgi_shared_oPresentTrampoline != nullptr || dxgi_shared_oPresent1Trampoline != nullptr ||
           dxgi_shared_oPresentDeepBody != nullptr || dxgi_shared_oPresent1DeepBody != nullptr;
}
}

namespace DXGIShared {
bool HasPresentDetourHooks() {
    return dxgi_shared_s_hookedVTable != nullptr || dxgi_shared_oPresentTrampoline != nullptr ||
           dxgi_shared_oPresent1Trampoline != nullptr || dxgi_shared_oPresentDeepBody != nullptr ||
           dxgi_shared_oPresent1DeepBody != nullptr;
}

PresentMethodViews GetPresentMethodViews() {
    PresentMethodViews views;
    views.presentEntryTrampoline = dxgi_shared_oPresentTrampoline != nullptr;
    views.present1EntryTrampoline = dxgi_shared_oPresent1Trampoline != nullptr;
    views.presentDeepBody = dxgi_shared_oPresentDeepBody != nullptr;
    views.present1DeepBody = dxgi_shared_oPresent1DeepBody != nullptr;
    views.swapchainVTableClaimed = dxgi_shared_s_hookedVTable != nullptr;
    return views;
}

bool HasPresentMethodDetourHook(bool present1) {
    const PresentMethodViews views = GetPresentMethodViews();
    return present1 ? CoversPresent1Method(views) : CoversPresentMethod(views);
}
}

namespace DXGIShared {
HMODULE GetSystemDXGIModuleHandle() {
    // Resolved once: the system image is never unloaded while DXGI is in use, and the lookup
    // takes the loader lock, which must not happen per-present.
    static std::atomic<HMODULE> s_cached{nullptr};
    if (HMODULE cached = s_cached.load(std::memory_order_acquire)) {
        return cached;
    }
    char path[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryA(path, MAX_PATH);
    HMODULE systemModule = nullptr;
    if (length > 0 && length < MAX_PATH - 16) {
        strncat(path, "\\dxgi.dll", MAX_PATH - strlen(path) - 1);
        // A path-qualified name makes the loader compare full paths, so a same-named proxy in
        // the game directory cannot satisfy this lookup.
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, path, &systemModule);
    }
    // A proxy may be loaded before it loads native DXGI. Cache only successful discovery so the
    // early factory installer can retry when the translator creates its native backend.
    if (!systemModule) {
        return nullptr;
    }
    HMODULE expected = nullptr;
    if (!s_cached.compare_exchange_strong(expected, systemModule, std::memory_order_acq_rel)) {
        return expected;
    }
    HookLogImportant("DXGIShared: system dxgi.dll resolved to %p (%s)", (void*)systemModule,
                     path[0] ? path : "(system directory unavailable)");
    return systemModule;
}

bool IsAddressInsideSystemDXGI(const void* address) {
    if (!address) {
        return false;
    }
    HMODULE systemModule = GetSystemDXGIModuleHandle();
    if (!systemModule) {
        return false;
    }
    MODULEINFO info = {};
    if (!GetModuleInformation(GetCurrentProcess(), systemModule, &info, sizeof(info))) {
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(systemModule);
    const uintptr_t value = reinterpret_cast<uintptr_t>(address);
    return value >= base && value < base + info.SizeOfImage;
}
}

namespace DXGIShared {
void NoteOverlayCompositeSite(OverlayCompositeSite site, const char* source) {
    // Multiple sites can be concurrently correct: an FFX callback/UI baseline draws first and the deep Present
    // route observes or composites later. Treating that stable pair as an edge made the site value oscillate twice
    // per output and synchronously wrote thousands of long log lines on AMD's presenter thread. Log each semantic
    // site once; hook-install and route-ownership diagnostics cover later topology changes explicitly.
    static std::atomic<uint32_t> s_loggedSites{0};
    const uint32_t siteBit = 1u << static_cast<unsigned>(site);
    if ((s_loggedSites.fetch_or(siteBit, std::memory_order_relaxed) & siteBit) != 0) {
        return;
    }
    const size_t foreignOverlays =
        ce::overlay_compat::CountLoadedTrackedOverlayModules(ce::overlay_compat::TrackedOverlaySubset::kOverlay);
    const char* siteName =
        site == OverlayCompositeSite::kBelowForeignChain          ? "deep-body-below-foreign-chain"
        : site == OverlayCompositeSite::kSwapchainWrapper         ? "swapchain-wrapper"
        : site == OverlayCompositeSite::kFrameGenerationRuntimeUiComposition
            ? "fg-runtime-ui-composition"
                                                                  : "present-entry-patch";
    // With no foreign overlay loaded there is nothing to be above or below, so say so rather
    // than implying a layering problem that does not exist.
    if (foreignOverlays == 0) {
        HookLogImportant("[OVERLAY LAYER] CE composites at the %s site (source=%s); no third-party overlay is loaded",
                         siteName, source ? source : "unknown");
        return;
    }
    if (site == OverlayCompositeSite::kBelowForeignChain) {
        HookLogImportant(
            "[OVERLAY LAYER] CE composites BELOW the foreign Present chain (site=%s source=%s foreignOverlays=%zu) — "
            "they have all drawn by the time CE runs, so CE's overlay is the topmost layer",
            siteName, source ? source : "unknown", foreignOverlays);
        return;
    }
    if (site == OverlayCompositeSite::kFrameGenerationRuntimeUiComposition) {
        HookLogImportant(
            "[OVERLAY LAYER] CE composites inside the FG runtime's UI composition (site=%s source=%s "
            "foreignOverlays=%zu) — the runtime presents that buffer through DXGI afterwards, so overlays hooking "
            "that present draw ON TOP of CE's overlay. On the app-callback route CE's deep body hook below the "
            "foreign chain adds the topmost composite when it is eligible; otherwise this is the only runtime-safe "
            "channel while the runtime owns presentation (a separate backbuffer submit is the documented AV and "
            "freeze boundary there)",
            siteName, source ? source : "unknown", foreignOverlays);
        return;
    }
    HookLogImportant(
        "[OVERLAY LAYER] CE composites ABOVE the foreign Present chain (site=%s source=%s foreignOverlays=%zu) — "
        "every overlay that hooks Present below CE draws after it and appears ON TOP of CE's overlay",
        siteName, source ? source : "unknown", foreignOverlays);
}
}

namespace DXGIShared {
bool HasPrependedPresentEntryHook() {
    if (IsPresentEntryLeftToForeignChain()) {
        return false;
    }
    return dxgi_shared_oPresentTrampoline != nullptr || dxgi_shared_oPresent1Trampoline != nullptr;
}
}

namespace DXGIShared {
bool CanSafelyInstallExternalPresentDetourPath(bool requiresBypassTrampoline, bool bypassTrampolineAvailable) {
    return !requiresBypassTrampoline || bypassTrampolineAvailable;
}
}

namespace DXGIShared {
void SetPendingSwapChainForLazyHook(IDXGISwapChain* pSwapChain) {
    if (pSwapChain) {
        pSwapChain->AddRef();
    }
    if (dxgi_shared_s_PendingSwapChainForLazyHook) {
        dxgi_shared_s_PendingSwapChainForLazyHook->Release();
    }
    dxgi_shared_s_PendingSwapChainForLazyHook = pSwapChain;
    HookLog("DXGIShared: SetPendingSwapChainForLazyHook called");
}
}

namespace DXGIShared {
void InstallHooksIfPending(IDXGISwapChain* pSwapChain) {
    if (dxgi_shared_s_LazyHooksInstalled.load(std::memory_order_acquire))
        return;

    // Check if this is the pending swapchain
    if (pSwapChain == dxgi_shared_s_PendingSwapChainForLazyHook) {
        HookLog("DXGIShared: Installing hooks lazily on first Present");
        // CRITICAL: Use presentOnly=true to only hook Present/Present1
        // ResizeBuffers hooks can cause stack overflow crashes with some overlays
        InstallHooks(pSwapChain, true);
        dxgi_shared_s_LazyHooksInstalled.store(true, std::memory_order_release);
        if (dxgi_shared_s_PendingSwapChainForLazyHook) {
            dxgi_shared_s_PendingSwapChainForLazyHook->Release();
            dxgi_shared_s_PendingSwapChainForLazyHook = nullptr;
        }
    }
}
}

namespace DXGIShared {
void Init() {
    g_SharedState.lastSwapchainCreation = ce::hook_clock::SteadyNow();
    // Early detection of NVIDIA Smooth Motion module
    g_FGCompat.CheckForNvPresent();
}
}

namespace {
// Sampling schedule for ArmPresentEntryChainStateProbe: one look right after the
// overlay join and then widening gaps, so the samples land at different points of
// a foreign tool's per-present restore/call/re-patch cycle over the five entry
// bytes instead of all inside one phase of it.
constexpr unsigned long long kPresentEntryChainProbeOffsetsMs[] = {0, 250, 750, 1750, 3750};
constexpr unsigned int kPresentEntryChainProbeSamples =
    static_cast<unsigned int>(sizeof(kPresentEntryChainProbeOffsetsMs) / sizeof(kPresentEntryChainProbeOffsetsMs[0]));

std::atomic<bool> g_presentEntryChainProbeArmed{false};
std::atomic<unsigned long long> g_presentEntryChainProbeArmMs{0};
std::atomic<unsigned int> g_presentEntryChainProbeTaken{0};
// Written only while the probe is disarmed, before the release-store that arms it,
// and read only while it is armed (see Arm/Service below).
char g_presentEntryChainProbeTrigger[64] = {};
}  // namespace

namespace DXGIShared {
void ArmPresentEntryChainStateProbe(const char* triggerModule) {
    // Loader-lock caller: fixed-size stores only; the samples themselves run on
    // the hook thread. A probe that is already in flight observes the same entry.
    if (g_presentEntryChainProbeArmed.load(std::memory_order_acquire)) {
        return;
    }
    const char* name = triggerModule ? triggerModule : "";
    size_t i = 0;
    for (; name[i] != '\0' && i + 1 < sizeof(g_presentEntryChainProbeTrigger); ++i) {
        g_presentEntryChainProbeTrigger[i] = name[i];
    }
    g_presentEntryChainProbeTrigger[i] = '\0';
    g_presentEntryChainProbeTaken.store(0, std::memory_order_relaxed);
    g_presentEntryChainProbeArmMs.store(ce::hook_clock::TickCount64(), std::memory_order_relaxed);
    g_presentEntryChainProbeArmed.store(true, std::memory_order_release);
}

void ServicePresentEntryChainStateProbe() {
    if (!g_presentEntryChainProbeArmed.load(std::memory_order_acquire)) {
        return;
    }
    const unsigned int taken = g_presentEntryChainProbeTaken.load(std::memory_order_relaxed);
    if (taken >= kPresentEntryChainProbeSamples) {
        g_presentEntryChainProbeArmed.store(false, std::memory_order_release);
        return;
    }
    const unsigned long long armMs = g_presentEntryChainProbeArmMs.load(std::memory_order_relaxed);
    const unsigned long long nowMs = ce::hook_clock::TickCount64();
    if (nowMs - armMs < kPresentEntryChainProbeOffsetsMs[taken]) {
        return;
    }
    g_presentEntryChainProbeTaken.store(taken + 1, std::memory_order_relaxed);

    // Read-only: the whole point is to observe the shared entry bytes between
    // presents, where a foreign overlay's re-patch is in effect.
    void* entry = dxgi_shared_s_presentEntryAddress
                      ? dxgi_shared_s_presentEntryAddress
                      : reinterpret_cast<void*>(dxgi_shared_s_originalVtable8Present);
    if (!entry) {
        g_presentEntryChainProbeArmed.store(false, std::memory_order_release);
        return;
    }
    unsigned char entryBytes[5] = {};
    std::memcpy(entryBytes, entry, sizeof(entryBytes));
    void* jumpTarget = nullptr;
    const bool ceOwnsEntry = InlineHook::IsInstalledEntryPatchIntact(entry, &jumpTarget);
    // The ownership query resolves only a displaced CE entry. A reserved entry has no
    // such record, and an intact CE patch also leaves the output null; decode both here.
    if (!jumpTarget) {
        jumpTarget = ResolveE9JmpTarget(entry);
        if (!jumpTarget) jumpTarget = ResolveFF25JmpTarget(entry);
    }
    char owner[MAX_PATH] = {};
    const bool ownerResolved =
        jumpTarget != nullptr && ResolveExternalPresentHookOwnerPath(jumpTarget, owner, sizeof(owner));
    HookLogImportant(
        "Present entry chain state: sample %u/%u after %s: entry=%p bytes=%02X%02X%02X%02X%02X "
        "ceOwnsEntry=%d jumpTarget=%p owner=%s trampoline=%p presentView=%s",
        taken + 1, kPresentEntryChainProbeSamples,
        g_presentEntryChainProbeTrigger[0] ? g_presentEntryChainProbeTrigger : "<untracked>", entry, entryBytes[0],
        entryBytes[1], entryBytes[2], entryBytes[3], entryBytes[4], ceOwnsEntry ? 1 : 0, jumpTarget,
        ownerResolved ? owner : (jumpTarget ? "<unresolved thunk>" : "<no jump>"), (void*)dxgi_shared_oPresentTrampoline,
        IsPresentEntryLeftToForeignChain() ? "below-chain"
                                           : (HasPresentDetourHooks() ? "entry+body" : "entry"));
}
}  // namespace DXGIShared

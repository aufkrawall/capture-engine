#include "streamline_hook_internal.h"
#include "streamline_core_reload_policy.h"

void LogStaleStreamlineOriginalBlockedOnce(const char* streamline_hook_functionName,  void* original,  void* validationAddress, 
                                           const char* expectedModuleRole,  DWORD error) {


    static std::mutex s_logMutex;
    static std::unordered_map<std::string, bool> s_loggedOriginals;

    std::string key = streamline_hook_functionName ? streamline_hook_functionName : "<unknown>";
    key += '|';
    key += std::to_string(reinterpret_cast<uintptr_t>(original));
    key += '|';
    key += std::to_string(reinterpret_cast<uintptr_t>(validationAddress));

    {
        std::lock_guard<std::mutex> lock(s_logMutex);
        if (s_loggedOriginals.find(key) != s_loggedOriginals.end()) {
            return;
        }
        s_loggedOriginals.emplace(key, true);
    }

    HookLogImportant(
        "Streamline Hook: Blocking stale original forward for %s original=%p validation=%p expected=%s "
        "ownerLoaded=0 error=%lu",
        streamline_hook_functionName ? streamline_hook_functionName : "<unknown>", original, validationAddress,
        expectedModuleRole ? expectedModuleRole : "loaded Streamline module", static_cast<unsigned long>(error));

}


bool IsSavedStreamlineOriginalCallable(const char* streamline_hook_functionName,  void* original,  void* validationAddress, 
                                       const char* expectedModuleRole) {


    const void* addressToValidate = validationAddress ? validationAddress : original;
    DWORD ownerError = ERROR_SUCCESS;
    const bool ownerLoaded =
        DoesAddressBelongToLoadedModule(const_cast<void*>(addressToValidate), nullptr, nullptr, 0, &ownerError);
    if (ce::streamline_runtime_policy::ShouldForwardSavedStreamlineOriginal(original != nullptr, ownerLoaded)) {
        return true;
    }

    if (original) {
        LogStaleStreamlineOriginalBlockedOnce(streamline_hook_functionName, original, const_cast<void*>(addressToValidate),
                                              expectedModuleRole, ownerError);
    }
    return false;

}


PFN_slGetFeatureFunction GetCallableOriginalGetFeatureFunction() {


    auto original = streamline_hook_g_Original_slGetFeatureFunction;
    return IsSavedStreamlineOriginalCallable("slGetFeatureFunction", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLGetFeatureFunctionTarget.load(std::memory_order_acquire),
                                             "core Streamline module")
               ? original
               : nullptr;

}


PFN_slGetPluginFunction GetCallableOriginalGetPluginFunction() {


    auto original = streamline_hook_g_Original_slGetPluginFunction;
    return IsSavedStreamlineOriginalCallable("slGetPluginFunction", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLGetPluginFunctionTarget.load(std::memory_order_acquire),
                                             "core Streamline module")
               ? original
               : nullptr;

}


PFN_slSetD3DDevice GetCallableOriginalSetD3DDevice() {


    auto original = streamline_hook_g_Original_slSetD3DDevice;
    return IsSavedStreamlineOriginalCallable("slSetD3DDevice", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLSetD3DDeviceTarget.load(std::memory_order_acquire),
                                             "core Streamline module")
               ? original
               : nullptr;

}


PFN_slSetTag GetCallableOriginalSetTag() {


    auto original = streamline_hook_g_Original_slSetTag;
    return IsSavedStreamlineOriginalCallable("slSetTag", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLSetTagTarget.load(std::memory_order_acquire), "core Streamline module")
               ? original
               : nullptr;

}


PFN_slSetTagForFrame GetCallableOriginalSetTagForFrame() {


    auto original = streamline_hook_g_Original_slSetTagForFrame;
    return IsSavedStreamlineOriginalCallable("slSetTagForFrame", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLSetTagForFrameTarget.load(std::memory_order_acquire),
                                             "core Streamline module")
               ? original
               : nullptr;

}


PFN_slEvaluateFeature GetCallableOriginalEvaluateFeature() {


    auto original = streamline_hook_g_Original_slEvaluateFeature;
    return IsSavedStreamlineOriginalCallable("slEvaluateFeature", reinterpret_cast<void*>(original),
                                             streamline_hook_g_SLEvaluateFeatureTarget.load(std::memory_order_acquire),
                                             "core Streamline module")
               ? original
               : nullptr;

}


PFN_slDLSSGSetOptions GetCallableOriginalDLSSGSetOptions() {


    auto original = streamline_hook_g_Original_slDLSSGSetOptions;
    return IsSavedStreamlineOriginalCallable("slDLSSGSetOptions", reinterpret_cast<void*>(original),
                                             streamline_hook_g_DLSSGSetOptionsTarget.load(std::memory_order_acquire),
                                             "DLSSG feature module")
               ? original
               : nullptr;

}


PFN_slDLSSGGetState GetCallableOriginalDLSSGGetState() {


    auto original = streamline_hook_g_Original_slDLSSGGetState;
    return IsSavedStreamlineOriginalCallable("slDLSSGGetState", reinterpret_cast<void*>(original),
                                             streamline_hook_g_DLSSGGetStateTarget.load(std::memory_order_acquire),
                                             "DLSSG feature module")
               ? original
               : nullptr;

}


PFN_slReflexSleep GetCallableOriginalReflexSleep() {


    auto original = streamline_hook_g_Original_slReflexSleep;
    return IsSavedStreamlineOriginalCallable("slReflexSleep", reinterpret_cast<void*>(original),
                                             streamline_hook_g_ReflexSleepTarget.load(std::memory_order_acquire),
                                             "Reflex feature module")
               ? original
               : nullptr;

}


PFN_slReflexSetOptions GetCallableOriginalReflexSetOptions() {


    auto original = streamline_hook_g_Original_slReflexSetOptions;
    return IsSavedStreamlineOriginalCallable("slReflexSetOptions", reinterpret_cast<void*>(original),
                                             streamline_hook_g_ReflexSetOptionsTarget.load(std::memory_order_acquire),
                                             "Reflex feature module")
               ? original
               : nullptr;

}


PFN_slReflexSetConstants GetCallableOriginalReflexSetConstants() {


    auto original = streamline_hook_g_Original_slReflexSetConstants;
    return IsSavedStreamlineOriginalCallable("slReflexSetConstants", reinterpret_cast<void*>(original),
                                             streamline_hook_g_ReflexSetConstantsTarget.load(std::memory_order_acquire),
                                             "Reflex feature module")
               ? original
               : nullptr;

}

namespace {

bool IsCoreModuleAlreadyInspected(HMODULE module) {
    if (!module) {
        return false;
    }
    for (const auto& slot : g_StreamlineHookState.inspectedCoreModules) {
        if (slot.load(std::memory_order_acquire) == static_cast<void*>(module)) {
            return true;
        }
    }
    return false;
}

}  // namespace

void RecordInspectedCoreModule(HMODULE module) {
    if (!module || IsCoreModuleAlreadyInspected(module)) {
        return;
    }
    for (auto& slot : g_StreamlineHookState.inspectedCoreModules) {
        void* expected = nullptr;
        if (slot.compare_exchange_strong(expected, static_cast<void*>(module), std::memory_order_acq_rel)) {
            return;
        }
    }
}

bool ShouldProceedWithInstalledCoreModuleInstall(HMODULE module, const char* moduleBaseName, uint32_t moduleBit) {
    struct CoreSlotView {
        const char* name;
        std::atomic<void*>* target;
        std::atomic<bool>* installed;
        void* volatile* original;
        bool inLoadedCoreModule = false;
    };
    CoreSlotView coreSlots[] = {
        {"slGetFeatureFunction", &streamline_hook_g_SLGetFeatureFunctionTarget, &streamline_hook_g_SLGetFeatureFunctionHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slGetFeatureFunction)},
        {"slGetPluginFunction", &streamline_hook_g_SLGetPluginFunctionTarget, &streamline_hook_g_SLGetPluginFunctionHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slGetPluginFunction)},
        {"slSetD3DDevice", &streamline_hook_g_SLSetD3DDeviceTarget, &streamline_hook_g_SLSetD3DDeviceHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slSetD3DDevice)},
        {"slSetTag", &streamline_hook_g_SLSetTagTarget, &streamline_hook_g_SLSetTagHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slSetTag)},
        {"slSetTagForFrame", &streamline_hook_g_SLSetTagForFrameTarget, &streamline_hook_g_SLSetTagForFrameHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slSetTagForFrame)},
        {"slEvaluateFeature", &streamline_hook_g_SLEvaluateFeatureTarget, &streamline_hook_g_SLEvaluateFeatureHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_slEvaluateFeature)},
        {"vkCreateSwapchainKHR", &streamline_hook_g_VulkanCreateSwapchainTarget, &streamline_hook_g_VulkanCreateSwapchainHooked,
         reinterpret_cast<void* volatile*>(&streamline_hook_g_Original_vkCreateSwapchainKHR)},
    };
    const size_t moduleImageSize = GetModuleImageSizeBytes(module);
    bool anyCoreHookTargetWithinModule = false;
    bool anyCoreHookTargetStale = false;
    bool anyLiveCoreHookForSameRole = false;
    for (CoreSlotView& slot : coreSlots) {
        void* target = slot.target->load(std::memory_order_acquire);
        if (!target) {
            continue;
        }
        if (ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(
                target, nullptr, reinterpret_cast<const void*>(module), moduleImageSize)) {
            anyCoreHookTargetWithinModule = true;
        }
        char ownerPath[MAX_PATH] = {};
        slot.inLoadedCoreModule =
            DoesAddressBelongToLoadedModule(target, nullptr, ownerPath, sizeof(ownerPath), nullptr) &&
            ce::streamline_runtime_policy::IsStreamlineCoreModuleName(ownerPath);
        if (!slot.inLoadedCoreModule) {
            anyCoreHookTargetStale = true;
        } else if (GetModuleMaskBit(GetModuleBaseName(ownerPath)) == moduleBit) {
            anyLiveCoreHookForSameRole = true;
        }
    }

    const auto reloadAction = ce::streamline_core_reload_policy::ResolveCoreModuleReloadAction(
        true, anyCoreHookTargetWithinModule, anyCoreHookTargetStale, anyLiveCoreHookForSameRole,
        IsCoreModuleAlreadyInspected(module));
    if (reloadAction == ce::streamline_core_reload_policy::CoreModuleReloadAction::kSkipAlreadyHooked) {
        return false;
    }
    if (reloadAction == ce::streamline_core_reload_policy::CoreModuleReloadAction::kHealStaleGeneration) {
        int healedSlots = 0;
        int preservedSlots = 0;
        for (CoreSlotView& slot : coreSlots) {
            void* target = slot.target->load(std::memory_order_acquire);
            if (!target) {
                continue;
            }
            if (!ce::streamline_core_reload_policy::ShouldClearCoreHookSlotOnReload(true, slot.inLoadedCoreModule)) {
                ++preservedSlots;
                continue;
            }
            InterlockedExchangePointer(slot.original, nullptr);
            slot.target->store(nullptr, std::memory_order_release);
            slot.installed->store(false, std::memory_order_release);
            ++healedSlots;
        }
        HookLogImportant(
            "Streamline Hook: %s reloaded at %p — cleared %d stale core slot(s), preserved %d live core slot(s), "
            "and re-hooking the fresh instance",
            moduleBaseName, module, healedSlots, preservedSlots);
        streamline_hook_g_InstalledModuleMask.fetch_and(~moduleBit, std::memory_order_acq_rel);
        streamline_hook_g_IATPatchesMask.fetch_and(~moduleBit, std::memory_order_acq_rel);
    } else {
        HookLogImportant(
            "Streamline Hook: Inspecting co-resident %s (%p) once without clearing live core hook slots or import "
            "patches",
            moduleBaseName, module);
    }
    return true;
}


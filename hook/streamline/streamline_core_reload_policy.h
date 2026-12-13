#pragma once

namespace ce::streamline_core_reload_policy {

enum class CoreModuleReloadAction {
    kSkipAlreadyHooked,
    kInspectCoResidentOnce,
    kHealStaleGeneration,
};

// A core Streamline hook slot (slGetFeatureFunction, slSetTagForFrame, etc.) must only be
// cleared during reload self-heal when its recorded target no longer resides in any loaded
// Streamline core module. When two Streamline stacks are simultaneously resident (for example
// a game's sl.interposer.dll/sl.common.dll plus a third-party mod's bundled Streamline stack),
// a live inline hook in the second sl.interposer.dll (such as slSetTagForFrame) would otherwise
// be wiped to null while its entry JMP stayed active, causing every call to return
// eErrorInvalidState.
inline bool ShouldClearCoreHookSlotOnReload(bool hasTarget, bool targetInLoadedCoreModule) {
    return hasTarget && !targetInLoadedCoreModule;
}

// Decides how InstallHooksForModule handles an arriving core Streamline module whose name bit
// is already set in installedModuleMask:
// - If this exact HMODULE already owns a live core hook target, skip it.
// - If any recorded core hook target is stale (unmapped / no longer a loaded core module) OR
//   no live core hook belongs to any loaded module sharing this role, treat the mask as stale
//   and heal only the stale slots before re-hooking.
// - Otherwise, another still-loaded instance of the same role already owns the primary hooks
//   and every recorded core slot is live (a co-resident second Streamline stack): inspect the
//   arriving HMODULE once without wiping live slots or clearing IATPatchesMask (so exports
//   unique to the second runtime, like slSetTagForFrame, can still be hooked), and skip it on
//   subsequent rescans.
inline CoreModuleReloadAction ResolveCoreModuleReloadAction(bool moduleMaskClaimsInstalled,
                                                            bool anyCoreHookTargetWithinModule,
                                                            bool anyCoreHookTargetStale,
                                                            bool anyLiveCoreHookForSameModuleRole,
                                                            bool arrivingModuleAlreadyInspected) {
    if (!moduleMaskClaimsInstalled) {
        return CoreModuleReloadAction::kInspectCoResidentOnce;
    }
    if (anyCoreHookTargetWithinModule) {
        return CoreModuleReloadAction::kSkipAlreadyHooked;
    }
    if (anyCoreHookTargetStale || !anyLiveCoreHookForSameModuleRole) {
        return CoreModuleReloadAction::kHealStaleGeneration;
    }
    return arrivingModuleAlreadyInspected ? CoreModuleReloadAction::kSkipAlreadyHooked
                                          : CoreModuleReloadAction::kInspectCoResidentOnce;
}

}  // namespace ce::streamline_core_reload_policy

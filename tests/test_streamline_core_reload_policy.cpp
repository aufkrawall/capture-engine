#include <gtest/gtest.h>

#include "hook/streamline/streamline_core_reload_policy.h"

namespace {

using ce::streamline_core_reload_policy::CoreModuleReloadAction;
using ce::streamline_core_reload_policy::ResolveCoreModuleReloadAction;
using ce::streamline_core_reload_policy::ShouldClearCoreHookSlotOnReload;

TEST(StreamlineCoreReloadPolicyTest, LiveSlotInAnyLoadedCoreModuleIsPreservedOnReload) {
    // A live inline hook inside a second co-resident sl.interposer.dll (for example
    // slSetTagForFrame in a bundled runtime alongside the game's older interposer)
    // must never be wiped while its owning Streamline core module is still loaded.
    EXPECT_FALSE(ShouldClearCoreHookSlotOnReload(/*hasTarget=*/true, /*targetInLoadedCoreModule=*/true));
    EXPECT_FALSE(ShouldClearCoreHookSlotOnReload(/*hasTarget=*/false, /*targetInLoadedCoreModule=*/false));
    EXPECT_FALSE(ShouldClearCoreHookSlotOnReload(/*hasTarget=*/false, /*targetInLoadedCoreModule=*/true));

    // Only a recorded target whose owning Streamline core module is no longer loaded is stale.
    EXPECT_TRUE(ShouldClearCoreHookSlotOnReload(/*hasTarget=*/true, /*targetInLoadedCoreModule=*/false));
}

TEST(StreamlineCoreReloadPolicyTest, CoResidentSecondCoreStackIsInspectedOnceWithoutHealing) {
    // Second sl.interposer.dll / sl.common.dll arrives while the first instance's core hooks
    // remain live and no slot is stale: inspect once without clearing live slots or IAT patches.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/false,
                                      /*anyLiveCoreHookForSameModuleRole=*/true,
                                      /*arrivingModuleAlreadyInspected=*/false),
        CoreModuleReloadAction::kInspectCoResidentOnce);

    // Subsequent scans of the same co-resident module must skip immediately.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/false,
                                      /*anyLiveCoreHookForSameModuleRole=*/true,
                                      /*arrivingModuleAlreadyInspected=*/true),
        CoreModuleReloadAction::kSkipAlreadyHooked);

    // Once the co-resident module owns a hooked export of its own (e.g. slSetTagForFrame),
    // anyCoreHookTargetWithinModule is true and rescans skip immediately.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/true,
                                      /*anyCoreHookTargetStale=*/false,
                                      /*anyLiveCoreHookForSameModuleRole=*/true,
                                      /*arrivingModuleAlreadyInspected=*/false),
        CoreModuleReloadAction::kSkipAlreadyHooked);
}

TEST(StreamlineCoreReloadPolicyTest, UnloadedGenerationStillTriggersStaleSlotHeal) {
    // True unload/reload without an unload notification: previous slot became unmapped.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/true,
                                      /*anyLiveCoreHookForSameModuleRole=*/false,
                                      /*arrivingModuleAlreadyInspected=*/false),
        CoreModuleReloadAction::kHealStaleGeneration);

    // Even if another co-resident module's slot is still live, any stale slot still heals.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/true,
                                      /*anyLiveCoreHookForSameModuleRole=*/true,
                                      /*arrivingModuleAlreadyInspected=*/true),
        CoreModuleReloadAction::kHealStaleGeneration);

    // Mask set for this role, but zero live slots remain for this role -> heal and re-hook.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/true,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/false,
                                      /*anyLiveCoreHookForSameModuleRole=*/false,
                                      /*arrivingModuleAlreadyInspected=*/true),
        CoreModuleReloadAction::kHealStaleGeneration);

    // First-time load for this role proceeds straight to installation.
    EXPECT_EQ(
        ResolveCoreModuleReloadAction(/*moduleMaskClaimsInstalled=*/false,
                                      /*anyCoreHookTargetWithinModule=*/false,
                                      /*anyCoreHookTargetStale=*/false,
                                      /*anyLiveCoreHookForSameModuleRole=*/false,
                                      /*arrivingModuleAlreadyInspected=*/false),
        CoreModuleReloadAction::kInspectCoResidentOnce);
}

}  // namespace

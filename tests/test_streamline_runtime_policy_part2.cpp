#include <gtest/gtest.h>

#include <filesystem>

#include "common/config/config.h"
#include "hook/d3d12/dx12_overlay_policy.h"
#include "hook/streamline/streamline_runtime_policy.h"
#include "source_fragment_reader.h"

namespace {

TEST(StreamlineRuntimePolicyTest, StreamlineModuleUnloadDispatchesHookInvalidation) {
    // Crash 20260612_003407: the game unloads/reloads the whole SL stack when
    // toggling DLSS FG; every sl.* unload must invalidate stale hook slots.
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("sl.interposer.dll"));
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("sl.common.dll"));
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("sl.dlss_g.dll"));
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("SL.COMMON.DLL"));

    EXPECT_FALSE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("slang.dll"));
    EXPECT_FALSE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("common.dll"));
    EXPECT_FALSE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload("dxgi.dll"));
    EXPECT_FALSE(ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload(nullptr));
}

// Regression (session 20260811_230524): late injection into an already-running
// DLSS-FG game never hooks slDLSSGSetOptions because the game resolved the
// feature function before injection and never re-resolves it. The loaded-module
// scan must proactively resolve the DLSS-G/Reflex feature functions through
// the interposer after hooking the loaded modules, so the game's cached
// slDLSSGSetOptions pointer flows through CE (and the FG multiplier / Reflex
// state signals become observable). Without this, Talos's 4x MFG
// (slDLSSGSetOptions numFramesToGenerate=3) stays invisible and the overlay
// reports DLSS 2x.
TEST(StreamlineRuntimePolicyTest, LoadedModuleScanResolvesFeatureHooksAfterHookingModules) {
    namespace fs = std::filesystem;
    const fs::path source = fs::current_path() / "hook" / "streamline" / "streamline_hook_install.cpp";
    const fs::path headerSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_internal.h";
    ASSERT_TRUE(fs::exists(source));
    ASSERT_TRUE(fs::exists(headerSource));

    const std::string text = ce::test_source::ReadLogicalSource(source);
    const std::string headerText = ce::test_source::ReadLogicalSource(headerSource);
    ASSERT_FALSE(text.empty());
    ASSERT_FALSE(headerText.empty());

    const size_t scanStart = text.find("bool ScanLoadedStreamlineModules(bool pinFeatureResolution, bool* snapshotCompleted)");
    ASSERT_NE(scanStart, std::string::npos);
    const size_t snapshotClose = text.find("CloseHandle(snapshot);", scanStart);
    ASSERT_NE(snapshotClose, std::string::npos);
    const size_t scanEnd = text.find("\n}\n", snapshotClose);
    ASSERT_NE(scanEnd, std::string::npos);
    const size_t resolveCall = text.find("ResolveStreamlineFeatureHooks(pinFeatureResolution);", snapshotClose);
    // Resolution must run after the module snapshot is released (runtime
    // stable, no loader lock) and inside the scan so late inject and the
    // runtime retry path both benefit. The HookThread also calls the feature half
    // on its own between module-set changes (StreamlineHook::Init).
    ASSERT_NE(resolveCall, std::string::npos);
    EXPECT_LT(resolveCall, scanEnd);
    const size_t featureStart = text.find("void ResolveStreamlineFeatureHooks(bool pinFeatureResolution) {");
    ASSERT_NE(featureStart, std::string::npos);
    const size_t dlssgResolve = text.find("TryResolveDLSSGFeatureHooks(pinFeatureResolution)", featureStart);
    const size_t reflexResolve = text.find("TryResolveReflexFeatureHooks(pinFeatureResolution)", featureStart);
    const size_t pclResolve = text.find("TryResolvePCLFeatureHook(pinFeatureResolution)", featureStart);
    ASSERT_NE(dlssgResolve, std::string::npos);
    ASSERT_NE(reflexResolve, std::string::npos);
    ASSERT_NE(pclResolve, std::string::npos);
    EXPECT_NE(text.find("Resolved feature hooks after loaded-module scan", featureStart), std::string::npos);
    // Reflex SetConstants can be genuinely absent from a sl.reflex build; the
    // retry loop must bound the failed queries instead of re-scanning forever
    // (session 20260811_231851 logged endless 2.5s rescans).
    EXPECT_NE(headerText.find("kReflexSetConstantsUnavailableQueryLimit"), std::string::npos);
    EXPECT_NE(headerText.find("streamline_hook_g_ReflexSetConstantsUnavailableQueries"), std::string::npos);
}

TEST(StreamlineRuntimePolicyTest, PclMarkerHookFeedsLatencyProviderWithoutSyntheticMarkers) {
    namespace fs = std::filesystem;
    const std::string pcl =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "streamline" / "streamline_hook_pcl.cpp");
    const std::string native =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "metrics" / "system_latency_native_d3d.cpp");
    ASSERT_FALSE(pcl.empty());
    ASSERT_FALSE(native.empty());

    const size_t hookStart = pcl.find("sl::Result Hooked_slPCLSetMarker");
    const size_t hookEnd = pcl.find("\n}\n\n}  // namespace", hookStart);
    ASSERT_NE(hookStart, std::string::npos);
    ASSERT_NE(hookEnd, std::string::npos);
    const std::string hookBody = pcl.substr(hookStart, hookEnd - hookStart);
    EXPECT_NE(hookBody.find("PclMarkerHistory::kSimulationStartMarker"), std::string::npos);
    EXPECT_NE(hookBody.find("PclMarkerHistory::kPresentStartMarker"), std::string::npos);
    EXPECT_NE(hookBody.find("g_pclMarkerHistory.Record"), std::string::npos);
    EXPECT_EQ(hookBody.find("mutex"), std::string::npos)
        << "game PCL marker callbacks must remain lock-free";

    const size_t pclQuery = native.find("supplementalProvider(report)");
    const size_t nvapiQuery = native.find("ResolveGetLatency()", pclQuery);
    ASSERT_NE(pclQuery, std::string::npos);
    ASSERT_NE(nvapiQuery, std::string::npos);
    EXPECT_LT(pclQuery, nvapiQuery);
    EXPECT_EQ(native.find("NVAPI_ID_D3D_SetLatencyMarker"), std::string::npos)
        << "CE consumes game-owned markers; it must not fabricate a competing marker stream";
}

// Session 20260814_014012: Streamline unload notifications cleared the feature-level
// hook slots while CE's identical low-level detours were still live. Every loaded-module
// scan then retried all exports and emitted thousands of paired "already hooked" / "failed"
// lines. Rediscovery must recover the retained trampoline and restore the feature-level
// state; genuine install failures remain visible with an initial burst and sparse heartbeat.
TEST(StreamlineRuntimePolicyTest, RediscoveredLiveInlineHooksReconcileWithoutFailureSpam) {
    namespace fs = std::filesystem;
    // InstallInlineHookOnce lives in the declarations header streamline_hook_internal.h includes.
    const std::string header = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "streamline" / "streamline_hook_declarations.h");
    const std::string inlineHook = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "hooking" / "inline_hook.cpp");
    ASSERT_FALSE(header.empty());
    ASSERT_FALSE(inlineHook.empty());

    const size_t installer = header.find("bool InstallInlineHookOnce(");
    ASSERT_NE(installer, std::string::npos);
    const size_t reconcile = header.find("InlineHook::TryGetInstalledTrampoline", installer);
    const size_t install = header.find("InlineHook::InstallPublished", installer);
    ASSERT_NE(reconcile, std::string::npos);
    ASSERT_NE(install, std::string::npos);
    EXPECT_LT(reconcile, install);
    EXPECT_NE(header.find("original = reinterpret_cast<T>(retainedTrampoline)", reconcile), std::string::npos);
    EXPECT_NE(header.find("installedFlag.store(true", reconcile), std::string::npos);
    EXPECT_NE(header.find("ShouldLogCadence(failureCount, 10, 300)", install), std::string::npos);

    EXPECT_NE(inlineHook.find("ReadProcessMemory(GetCurrentProcess()"), std::string::npos);
    EXPECT_NE(inlineHook.find("h.detour == detour && h.installed && InstalledEntryBytesMatch(h)"),
              std::string::npos);
    EXPECT_NE(inlineHook.find("ShouldLogCadence(duplicateCount, 4, 300)"), std::string::npos);
    EXPECT_EQ(inlineHook.find("FAILED: Target %p already hooked by us"), std::string::npos);
}

// Crash 20260812_042259 (dx12_fg_switch_test via Steam + RTSS): switching DLSS FG -> FSR FG
// unloads sl.dlss_g / sl.reflex BEFORE sl.interposer, and the HookThread's proactive feature
// resolution called sl.interposer!slGetFeatureFunction which dispatched into the already-unmapped
// sl.dlss_g -> DEP execute violation. The proactive scan must pin the queried modules and fail
// closed when a tracked sl.* unload is in flight; runtime-internal callers (which may run under
// the loader lock during SL DllMain) must not load libraries and only skip when the feature
// module is already gone.
TEST(StreamlineRuntimePolicyTest, FeatureResolutionSkipsStreamlineTeardownRace) {
    namespace fs = std::filesystem;
    const fs::path installSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_install.cpp";
    const fs::path hookSource = fs::current_path() / "hook" / "streamline" / "streamline_hook.cpp";
    const fs::path resolveSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_resolve.cpp";
    const fs::path headerSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_internal.h";
    ASSERT_TRUE(fs::exists(installSource));
    ASSERT_TRUE(fs::exists(hookSource));
    ASSERT_TRUE(fs::exists(resolveSource));
    ASSERT_TRUE(fs::exists(headerSource));

    const std::string install = ce::test_source::ReadLogicalSource(installSource);
    const std::string hook = ce::test_source::ReadLogicalSource(hookSource);
    const std::string resolve = ce::test_source::ReadLogicalSource(resolveSource);
    const std::string header = ce::test_source::ReadLogicalSource(headerSource);
    ASSERT_FALSE(install.empty());
    ASSERT_FALSE(hook.empty());
    ASSERT_FALSE(resolve.empty());
    ASSERT_FALSE(header.empty());

    // Every tracked sl.* unload bumps a teardown generation that the resolve path snapshots.
    EXPECT_NE(header.find("streamline_hook_g_StreamlineModuleUnloadGeneration"), std::string::npos);
    EXPECT_NE(hook.find("streamline_hook_g_StreamlineModuleUnloadGeneration.fetch_add(1"), std::string::npos);

    // The HookThread's Init scan pins the queried modules; the runtime-activity retry path must
    // not (it can run under the loader lock where LoadLibrary is forbidden).
    EXPECT_NE(hook.find("ScanLoadedStreamlineModules(/*pinFeatureResolution=*/true, &snapshotCompleted)"),
              std::string::npos);
    EXPECT_NE(hook.find("ResolveStreamlineFeatureHooks(/*pinFeatureResolution=*/true)"), std::string::npos);
    EXPECT_NE(resolve.find("foundModule = ScanLoadedStreamlineModules();"), std::string::npos);

    // The query guard pins EVERY loaded sl.* module (not only the feature plugin and the
    // interposer), fails closed while a teardown is in flight, and rejects the query when the
    // generation changed between the liveness check and the pins.
    EXPECT_NE(resolve.find("class ScopedStreamlineFeatureQueryGuard"), std::string::npos);
    EXPECT_NE(resolve.find("PinLoadedStreamlineModule"), std::string::npos);
    // The pin resolves the module by address; see
    // StreamlineFeatureQueryPinsByAddressNotByPath for why a path-based LoadLibrary is not a pin.
    EXPECT_NE(resolve.find("GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS"), std::string::npos);
    EXPECT_NE(resolve.find("OpenLoadedModuleSnapshotWithRetry"), std::string::npos);
    EXPECT_NE(resolve.find("IsStreamlineModuleNameForFeatureHooking(moduleNameOrPath)"), std::string::npos);
    EXPECT_NE(resolve.find("kMaxPinnedStreamlineFeatureQueryModules"), std::string::npos);
    EXPECT_NE(resolve.find("GetModuleHandleA(\"sl.interposer.dll\")"), std::string::npos);
    EXPECT_NE(resolve.find("GetModuleHandleA(\"sl.dlss_g.dll\")"), std::string::npos);
    EXPECT_NE(resolve.find("GetModuleHandleA(\"sl.reflex.dll\")"), std::string::npos);
    EXPECT_NE(resolve.find("streamline_hook_g_StreamlineModuleUnloadGeneration.load("), std::string::npos);

    // The pins must remain alive across every slGetFeatureFunction call. Crash 20260814_012246
    // exposed a lexical-lifetime bug where a correctly populated guard lived only inside the
    // proactiveScan conditional and released its pins before the first query.
    const size_t dlssgResolver = resolve.find("bool TryResolveDLSSGFeatureHooks(bool proactiveScan)");
    const size_t reflexResolver = resolve.find("bool TryResolveReflexFeatureHooks(bool proactiveScan)");
    ASSERT_NE(dlssgResolver, std::string::npos);
    ASSERT_NE(reflexResolver, std::string::npos);
    EXPECT_NE(resolve.find(
                  "ScopedStreamlineFeatureQueryGuard teardownGuard(proactiveScan ? \"sl.dlss_g.dll\" : nullptr);",
                  dlssgResolver),
              std::string::npos);
    EXPECT_NE(resolve.find(
                  "ScopedStreamlineFeatureQueryGuard teardownGuard(proactiveScan ? \"sl.reflex.dll\" : nullptr);",
                  reflexResolver),
              std::string::npos);
    const size_t dlssgQuery = resolve.find("originalGetFeatureFunction(streamline_hook_kSLFeatureDLSSG", dlssgResolver);
    const size_t reflexQuery = resolve.find("originalGetFeatureFunction(streamline_hook_kSLFeatureReflex", reflexResolver);
    ASSERT_NE(dlssgQuery, std::string::npos);
    ASSERT_NE(reflexQuery, std::string::npos);
    EXPECT_LT(dlssgQuery, reflexResolver);
    EXPECT_LT(reflexQuery, resolve.find("uint32_t QueryCapabilityMax", reflexResolver));

    // Non-proactive callers (runtime-internal, DllMain-safe) only check module presence.
    EXPECT_NE(resolve.find("bool TryResolveDLSSGFeatureHooks(bool proactiveScan)"), std::string::npos);
    EXPECT_NE(resolve.find("bool TryResolveReflexFeatureHooks(bool proactiveScan)"), std::string::npos);
    EXPECT_NE(resolve.find("} else if (!GetModuleHandleA(\"sl.dlss_g.dll\"))"), std::string::npos);
    EXPECT_NE(resolve.find("} else if (!GetModuleHandleA(\"sl.reflex.dll\"))"), std::string::npos);
}

// Crash 20260813_160845 (dx12_fg_switch_test, DLSS FG used between FSR sessions): the HookThread's
// proactive Reflex resolution held pins on sl.reflex + sl.interposer, but the interposer's
// slGetFeatureFunction dispatched into sl.dlss_d.dll, whose earlier unload had been silent (no CE
// hook slots in its range, so nothing logged) and could not be detected by the generation snapshot
// (the bump had already happened). Pin that every sl.* unload latches teardown-in-flight, every
// sl.* load clears it, both resolution paths fail closed while it is set, and returned function
// pointers are only hooked when no teardown was observed during the query and the pointer still
// belongs to a loaded module.
TEST(StreamlineRuntimePolicyTest, FeatureResolutionLatchesTeardownInFlightUntilNextStreamlineLoad) {
    namespace fs = std::filesystem;
    const fs::path hookSource = fs::current_path() / "hook" / "streamline" / "streamline_hook.cpp";
    const fs::path resolveSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_resolve.cpp";
    const fs::path headerSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_internal.h";
    ASSERT_TRUE(fs::exists(hookSource));
    ASSERT_TRUE(fs::exists(resolveSource));
    ASSERT_TRUE(fs::exists(headerSource));

    const std::string hook = ce::test_source::ReadLogicalSource(hookSource);
    const std::string resolve = ce::test_source::ReadLogicalSource(resolveSource);
    const std::string header = ce::test_source::ReadLogicalSource(headerSource);
    ASSERT_FALSE(hook.empty());
    ASSERT_FALSE(resolve.empty());
    ASSERT_FALSE(header.empty());

    // The latch lives next to the unload-generation counter and is set by every tracked unload...
    EXPECT_NE(header.find("streamline_hook_g_StreamlineTeardownInFlight"), std::string::npos);
    EXPECT_NE(hook.find("streamline_hook_g_StreamlineTeardownInFlight.store(true"), std::string::npos);
    // ...and cleared by the next sl.* module load.
    EXPECT_NE(hook.find("streamline_hook_g_StreamlineTeardownInFlight.store(false"), std::string::npos);

    // Both resolution paths and the query guard fail closed while the teardown latch is set.
    const size_t resolveDLSSG = resolve.find("bool TryResolveDLSSGFeatureHooks(bool proactiveScan)");
    const size_t resolveReflex = resolve.find("bool TryResolveReflexFeatureHooks(bool proactiveScan)");
    ASSERT_NE(resolveDLSSG, std::string::npos);
    ASSERT_NE(resolveReflex, std::string::npos);
    EXPECT_NE(resolve.find("streamline_hook_g_StreamlineTeardownInFlight.load(", resolveDLSSG), std::string::npos);
    EXPECT_NE(resolve.find("streamline_hook_g_StreamlineTeardownInFlight.load(", resolveReflex), std::string::npos);
    const size_t guardClass = resolve.find("class ScopedStreamlineFeatureQueryGuard");
    ASSERT_NE(guardClass, std::string::npos);
    EXPECT_LT(guardClass, resolveDLSSG);

    // A returned function pointer is hooked only when no teardown was observed during the query
    // and the pointer still belongs to a loaded module (stale cached pointers must never be patched).
    EXPECT_NE(resolve.find("teardownObservedDuringQuery"), std::string::npos);
    EXPECT_NE(resolve.find("DoesAddressBelongToLoadedModule("), std::string::npos);
}

TEST(StreamlineRuntimePolicyTest, SuccessfulExplicitStreamlineEnableRetiresAbandonedFFXStartup) {
    namespace fs = std::filesystem;
    const std::string dlssg = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "streamline" / "streamline_hook_dlssg.cpp");
    const std::string startup = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_fg_startup.cpp");
    ASSERT_FALSE(dlssg.empty());
    ASSERT_FALSE(startup.empty());

    const size_t successfulResult = dlssg.find("if (result == streamline_hook_kSlResultOk)");
    ASSERT_NE(successfulResult, std::string::npos);
    const size_t successfulEnable = dlssg.find("if (!pureObserverOnly && requestedEnabled)", successfulResult);
    ASSERT_NE(successfulEnable, std::string::npos);
    EXPECT_NE(dlssg.find("DX12_RetireProtectedOfficialFFXStartupForSuccessfulStreamlineEnable();", successfulEnable),
              std::string::npos);

    const size_t retireHelper =
        startup.find("void DX12_RetireProtectedOfficialFFXStartupForSuccessfulStreamlineEnable()");
    ASSERT_NE(retireHelper, std::string::npos);
    EXPECT_NE(startup.find("ShouldRetireProtectedOfficialFFXStartupForSuccessfulStreamlineEnable(", retireHelper),
              std::string::npos);
    EXPECT_NE(startup.find("DX12_ClearNativeFSRStartupConfigureArming(", retireHelper), std::string::npos);
}

// A provisional official FFX startup can be abandoned two ways that the explicit-enable retirement above
// never observes: the app hands presentation back to a Streamline runtime (DLSS-G may then come ON through
// GetState alone), or the FFX frame-generation swapchain context is destroyed before its enabled
// ffxConfigure. Either way the latch must be retired, otherwise it quiesces InitOverlaySync forever and the
// overlay never returns (Talos 20260903_070055, DLSS FG -> FSR FG -> DLSS FG in the 2D menu).
TEST(StreamlineRuntimePolicyTest, AbandonedFFXStartupIsRetiredAtEveryAuthoritativeExit) {
    namespace fs = std::filesystem;
    const std::string startup = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_fg_startup.cpp");
    const std::string tracking = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_tracking.cpp");
    const std::string ffxContext = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "ffx" / "ffx_hook_context_destroy.cpp");
    ASSERT_FALSE(startup.empty());
    ASSERT_FALSE(tracking.empty());
    ASSERT_FALSE(ffxContext.empty());

    const size_t ownershipHelper =
        startup.find("void DX12_RetireProtectedOfficialFFXStartupForAuthoritativeStreamlineOwnership(");
    ASSERT_NE(ownershipHelper, std::string::npos);
    EXPECT_NE(
        startup.find("ShouldRetireProtectedOfficialFFXStartupForAuthoritativeStreamlineOwnership(", ownershipHelper),
        std::string::npos);
    EXPECT_NE(startup.find("DX12_ClearNativeFSRStartupConfigureArming(", ownershipHelper), std::string::npos);

    const size_t destroyHelper =
        startup.find("void DX12_RetireProtectedOfficialFFXStartupForDestroyedFFXSwapchainContext(");
    ASSERT_NE(destroyHelper, std::string::npos);
    EXPECT_NE(
        startup.find("ShouldRetireProtectedOfficialFFXStartupForDestroyedFFXSwapchainContext(", destroyHelper),
        std::string::npos);
    EXPECT_NE(startup.find("DX12_ClearNativeFSRStartupConfigureArming(", destroyHelper), std::string::npos);

    // The handoff retirement must precede the PostSL prewarm in the same block; a quiesced CE cannot
    // build the sync resources that the prewarm and every later PostSL draw need.
    const size_t handoffBlock = tracking.find("if (freshAuthoritativeStreamlineHandoff) {");
    ASSERT_NE(handoffBlock, std::string::npos);
    const size_t handoffRetire =
        tracking.find("DX12_RetireProtectedOfficialFFXStartupForAuthoritativeStreamlineOwnership(", handoffBlock);
    ASSERT_NE(handoffRetire, std::string::npos);
    const size_t prewarm = tracking.find("PrewarmPostSLOverlayForFreshStreamlineHandoff(", handoffBlock);
    ASSERT_NE(prewarm, std::string::npos);
    EXPECT_LT(handoffRetire, prewarm);

    // DLSS-G can be raised through GetState alone, without an explicit enable and without a new
    // authoritative swapchain; the Streamline-FG-ON edge is the last retirement opportunity. It retires only when the
    // signal is no front: another runtime holding the window's chain keeps its startup (GTA 20261110_222057).
    const std::string transition = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_streamline_fg_transition.cpp");
    ASSERT_FALSE(transition.empty());
    EXPECT_NE(transition.find("\"Streamline FG ON\", !ce::fg_presenter::IsStreamlineFGSignalFrontNow())"),
              std::string::npos);

    // The context-destroy retirement is keyed on the frame-generation SWAPCHAIN context, never on the
    // process-wide FG context count reaching zero.
    ASSERT_NE(ffxContext.find("isFGSwapchainContext ="), std::string::npos);
    const size_t destroyRetire =
        ffxContext.find("DX12_RetireProtectedOfficialFFXStartupForDestroyedFFXSwapchainContext(");
    ASSERT_NE(destroyRetire, std::string::npos);
    const size_t swapchainGate = ffxContext.rfind("if (isFGSwapchainContext) {", destroyRetire);
    ASSERT_NE(swapchainGate, std::string::npos);
    const size_t countGate = ffxContext.find("if (allNativeFSRContextsGone) {");
    ASSERT_NE(countGate, std::string::npos);
    EXPECT_LT(destroyRetire, countGate) << "the retirement must not depend on the FG context count";
}

TEST(StreamlineRuntimePolicyTest, HookSlotInvalidationMatchesUnloadedImageRange) {
    alignas(16) static unsigned char image[0x100];
    alignas(16) static unsigned char outsideImage[0x100];
    const void* base = image;
    const size_t size = sizeof(image);
    void* inRange = image + 0x40;
    void* pastEnd = image + sizeof(image);
    void* outside = outsideImage + 0x40;

    // Patched target inside the departing image.
    EXPECT_TRUE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(inRange, nullptr, base, size));
    // Saved original/export inside the departing image (import-fallback slots).
    EXPECT_TRUE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(nullptr, inRange, base, size));

    EXPECT_FALSE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(outside, pastEnd, base, size));
    EXPECT_FALSE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(nullptr, nullptr, base, size));
    EXPECT_FALSE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(inRange, inRange, nullptr, size));
    EXPECT_FALSE(
        ce::streamline_runtime_policy::IsStreamlineHookSlotInvalidatedByModuleUnload(inRange, inRange, base, 0));
}

TEST(StreamlineRuntimePolicyTest, ReloadedCoreModuleMaskIsStaleWhenNoTargetBelongsToArrivingInstance) {
    EXPECT_TRUE(ce::streamline_runtime_policy::IsInstalledStreamlineModuleMaskStaleForReloadedModule(true, false));

    EXPECT_FALSE(ce::streamline_runtime_policy::IsInstalledStreamlineModuleMaskStaleForReloadedModule(true, true));
    EXPECT_FALSE(ce::streamline_runtime_policy::IsInstalledStreamlineModuleMaskStaleForReloadedModule(false, false));
    EXPECT_FALSE(ce::streamline_runtime_policy::IsInstalledStreamlineModuleMaskStaleForReloadedModule(false, true));
}

// Cyberpunk 20260816_045933: three sl.interposer instances existed within three seconds because
// CE's own loader redirect turned the feature-query pin into a load of the override copy. Each
// duplicate re-hooked the core exports and overwrote CE's SINGLE process-global forward pointer
// with a trampoline into that duplicate; when the duplicate was freed the slots were invalidated
// to null, and slSetTag / slSetTagForFrame / slSetD3DDevice / slEvaluateFeature then returned
// kSlResultErrorInvalidState without ever reaching Streamline. Six seconds later sl.dlss_g
// dereferenced null (READ from 0x8) on the state those calls never established.
TEST(StreamlineRuntimePolicyTest, HookSlotIsNotRetargetedWhileTheInstalledTargetIsStillMapped) {
    alignas(16) static unsigned char liveInstance[0x100];
    alignas(16) static unsigned char secondInstance[0x100];
    void* installedTarget = liveInstance + 0x40;
    void* duplicateTarget = secondInstance + 0x40;

    // A second live instance must never take over the slot.
    EXPECT_FALSE(ce::streamline_runtime_policy::ShouldRetargetStreamlineHookSlot(true, installedTarget,
                                                                                duplicateTarget, true));
    // An ordinary unload/reload generation must still re-hook the fresh instance.
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldRetargetStreamlineHookSlot(true, installedTarget,
                                                                               duplicateTarget, false));
    // First install, re-install of the same target, and a cleared slot stay unaffected.
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldRetargetStreamlineHookSlot(false, nullptr, duplicateTarget, false));
    EXPECT_TRUE(ce::streamline_runtime_policy::ShouldRetargetStreamlineHookSlot(true, nullptr, duplicateTarget, true));
    EXPECT_TRUE(
        ce::streamline_runtime_policy::ShouldRetargetStreamlineHookSlot(true, installedTarget, installedTarget, true));
}

TEST(StreamlineRuntimePolicyTest, InlineHookInstallConsultsTheRetargetGuard) {
    namespace fs = std::filesystem;
    const std::string header = ce::test_source::ReadLogicalSource(fs::current_path() / "hook" / "streamline" /
                                                                  "streamline_hook_declarations.h");
    ASSERT_FALSE(header.empty());

    const size_t installer = header.find("bool InstallInlineHookOnce(void* target, void* detour");
    ASSERT_NE(installer, std::string::npos);
    const size_t guard = header.find("ShouldRetargetStreamlineHookSlot(", installer);
    ASSERT_NE(guard, std::string::npos);
    // The guard must run BEFORE the install/reconcile paths that publish a new trampoline.
    const size_t reconcile = header.find("TryGetInstalledTrampoline(", installer);
    const size_t install = header.find("InlineHook::InstallPublished(", installer);
    ASSERT_NE(reconcile, std::string::npos);
    ASSERT_NE(install, std::string::npos);
    EXPECT_LT(guard, reconcile);
    EXPECT_LT(guard, install);
    // Liveness comes from the loaded-module owner lookup, not from a stored flag.
    EXPECT_NE(header.find("DoesAddressBelongToLoadedModule(", installer), std::string::npos);
}

// The feature-query pin must resolve the module by ADDRESS. A path-based LoadLibrary is a fresh
// loader resolution that CE's own runtime-override redirect rewrites, which is how the duplicate
// sl.interposer instances above were created in the first place.
TEST(StreamlineRuntimePolicyTest, StreamlineFeatureQueryPinsByAddressNotByPath) {
    namespace fs = std::filesystem;
    const std::string resolve =
        ce::test_source::ReadLogicalSource(fs::current_path() / "hook" / "streamline" / "streamline_hook_resolve.cpp");
    ASSERT_FALSE(resolve.empty());

    const size_t pin = resolve.find("HMODULE PinLoadedStreamlineModule(HMODULE module)");
    ASSERT_NE(pin, std::string::npos);
    const size_t pinEnd = resolve.find("\n}", pin);
    ASSERT_NE(pinEnd, std::string::npos);
    const std::string body = resolve.substr(pin, pinEnd - pin);

    EXPECT_NE(body.find("GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS"), std::string::npos);
    EXPECT_EQ(body.find("LoadLibrary"), std::string::npos);
    EXPECT_EQ(body.find("GetModuleFileName"), std::string::npos);
}

// ---------------------------------------------------------------------------
// DLSSG activation-health monitor (session 20260702_094955): GTA cold-start DLSS FG reported ON
// (optionsMode=on, updateActive=1) but presents stayed at base rate all session — the health monitor must
// warn deterministically (sample streaks, not wall-clock) and only for ON-request samples so an OFF phase
// never extends or misattributes a streak.
// ---------------------------------------------------------------------------
TEST(StreamlineRuntimePolicyTest, DLSSGHealthTracksOnlySuccessfulOnRequestSamples) {
    using ce::streamline_runtime_policy::ShouldTrackDLSSGActivationHealthSample;
    constexpr uint32_t kModeOn = 1;

    EXPECT_TRUE(ShouldTrackDLSSGActivationHealthSample(true, true, kModeOn, false));
    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(true, false, kModeOn, false));
    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(false, true, kModeOn, false));
    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(false, false, kModeOn, false));
}

// The monitor asks "the game requested frame generation, so why is nothing being generated?". Under
// eAuto/eDynamic that question has a legitimate answer - the runtime chose 1x because the rendered rate
// already meets the target - so the streak must not be tracked at all. Session `20260919_230915` fired
// this warning five times while dynamic MFG was holding ~138 fps by varying between 2x and 4x.
TEST(StreamlineRuntimePolicyTest, DLSSGHealthIgnoresModesWhereTheRuntimeChoosesTheCadence) {
    using ce::streamline_runtime_policy::IsDLSSGCadenceChosenByRuntime;
    using ce::streamline_runtime_policy::ShouldTrackDLSSGActivationHealthSample;

    // sl::DLSSGMode: 0 eOff, 1 eOn, 2 eAuto, 3 eDynamic.
    EXPECT_FALSE(IsDLSSGCadenceChosenByRuntime(0));
    EXPECT_FALSE(IsDLSSGCadenceChosenByRuntime(1));
    EXPECT_TRUE(IsDLSSGCadenceChosenByRuntime(2));
    EXPECT_TRUE(IsDLSSGCadenceChosenByRuntime(3));

    // A fixed request still gets the full GTA-style monitoring it was written for.
    EXPECT_TRUE(ShouldTrackDLSSGActivationHealthSample(true, true, 1, false));
    // Auto and dynamic requested by the game itself do not.
    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(true, true, 2, false));
    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(true, true, 3, false));
}

// The first attempt at this gate looked only at the game's options and therefore did nothing:
// `dlss_fg_mode=dynamic` is delivered over the driver settings and applied inside sl.dlss_g, so the
// options CE sees keep reporting the game's own fixed request. Session `20260919_231939` still warned
// four times with optionsMode=on(1) while the cadence varied 2x..4x.
TEST(StreamlineRuntimePolicyTest, DLSSGHealthIgnoresACadenceCEItselfHandedToTheRuntime) {
    using ce::streamline_runtime_policy::ShouldTrackDLSSGActivationHealthSample;
    constexpr uint32_t kGameRequestedFixedOn = 1;

    EXPECT_FALSE(ShouldTrackDLSSGActivationHealthSample(true, true, kGameRequestedFixedOn,
                                                        /*configuredCadenceChosenByRuntime=*/true));
    EXPECT_TRUE(ShouldTrackDLSSGActivationHealthSample(true, true, kGameRequestedFixedOn,
                                                       /*configuredCadenceChosenByRuntime=*/false));

    // The config-side predicate that feeds it.
    EXPECT_FALSE(IsDlssFGModeCadenceChosenByRuntime(kDlssFGModeDefault));
    EXPECT_FALSE(IsDlssFGModeCadenceChosenByRuntime(kDlssFGModeOff));
    EXPECT_FALSE(IsDlssFGModeCadenceChosenByRuntime(kDlssFGModeFixed));
    EXPECT_TRUE(IsDlssFGModeCadenceChosenByRuntime(kDlssFGModeAuto));
    EXPECT_TRUE(IsDlssFGModeCadenceChosenByRuntime(kDlssFGModeDynamic));
}

TEST(StreamlineRuntimePolicyTest, DLSSGInterpolationEvidenceRequiresGeneratedFramePresented) {
    // ==1: only the real frame reached presentation (the failing GTA session's steady value).
    EXPECT_FALSE(ce::streamline_runtime_policy::IsDLSSGInterpolationPresentEvidence(0));
    EXPECT_FALSE(ce::streamline_runtime_policy::IsDLSSGInterpolationPresentEvidence(1));
    // >=2: real + generated frames presented (2x FG); MFG presents more.
    EXPECT_TRUE(ce::streamline_runtime_policy::IsDLSSGInterpolationPresentEvidence(2));
    EXPECT_TRUE(ce::streamline_runtime_policy::IsDLSSGInterpolationPresentEvidence(4));
}

TEST(StreamlineRuntimePolicyTest, ConfiguredMfgFactorIsPublishedDuringHalfArmedStartup) {
    using ce::streamline_runtime_policy::ResolvePublishedDLSSFGMultiplier;

    EXPECT_EQ(0, ResolvePublishedDLSSFGMultiplier(false, 2, 4, 5));
    EXPECT_EQ(4, ResolvePublishedDLSSFGMultiplier(true, 2, 4, 5));
    EXPECT_EQ(3, ResolvePublishedDLSSFGMultiplier(true, 2, 4, 2))
        << "known runtime capability still clamps the configured factor";
    EXPECT_EQ(3, ResolvePublishedDLSSFGMultiplier(true, 3, 0, 5));
    EXPECT_EQ(4, ResolvePublishedDLSSFGMultiplier(true, 2, 0, 5, 4));
    EXPECT_EQ(3, ResolvePublishedDLSSFGMultiplier(true, 3, 0, 5, 4));
    EXPECT_EQ(3, ResolvePublishedDLSSFGMultiplier(true, 2, 0, 2, 4));
    EXPECT_EQ(2, ResolvePublishedDLSSFGMultiplier(true, 2, 0, 5, 0));
    EXPECT_EQ(6, ResolvePublishedDLSSFGMultiplier(true, 2, 6, 5));
    EXPECT_EQ(4, ResolvePublishedDLSSFGMultiplier(true, 2, 6, 3));
    // 5x and 6x (W3, session 20261215_164927: 4 and 5 generated frames were published as 2x).
    for (const int multiplier : {5, 6}) {
        const auto update = ce::streamline_runtime_policy::BuildViewportRuntimeUpdateFromRequestedOptions(
            true, true, 1, static_cast<uint32_t>(multiplier - 1), 5);
        EXPECT_EQ(multiplier, update.multiplier);
        EXPECT_EQ(multiplier, ResolvePublishedDLSSFGMultiplier(true, update.multiplier, 0, 5));
        EXPECT_EQ(multiplier, ResolvePublishedDLSSFGMultiplier(true, 2, 0, 5, multiplier));
        EXPECT_EQ(4, ResolvePublishedDLSSFGMultiplier(true, update.multiplier, 0, 3)) << "capability still bounds it";
    }
}

TEST(StreamlineRuntimePolicyTest, ReflexWrappersCoalesceNestedNativeSleepPacing) {
    namespace fs = std::filesystem;
    const std::string streamline = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "streamline" / "streamline_hook_api.cpp");
    const std::string reflex = ce::test_source::ReadLogicalSource(
        fs::current_path() / "hook" / "pacing" / "reflex_limiter_detail" / "interception.h");
    ASSERT_FALSE(streamline.empty());
    ASSERT_FALSE(reflex.empty());

    const size_t streamlineStart = streamline.find("slResult Hooked_slReflexSleep");
    const size_t streamlineEnd = streamline.find("slResult Hooked_slReflexSetOptions", streamlineStart);
    ASSERT_NE(streamlineStart, std::string::npos);
    ASSERT_NE(streamlineEnd, std::string::npos);
    const std::string streamlineBody = streamline.substr(streamlineStart, streamlineEnd - streamlineStart);
    EXPECT_NE(streamlineBody.find("BeginGameSleepBoundary(\"Streamline\")"), std::string::npos);
    EXPECT_NE(streamlineBody.find("EndGameSleepBoundary(ownsSleepBoundary"), std::string::npos);
    EXPECT_EQ(streamlineBody.find("ApplyHybridPacingBeforeNativeSleep()"), std::string::npos);

    const size_t nvapiStart = reflex.find("ReflexLimiter::ReflexDetour_Sleep");
    ASSERT_NE(nvapiStart, std::string::npos);
    const std::string nvapiBody = reflex.substr(nvapiStart);
    EXPECT_NE(nvapiBody.find("BeginGameSleepBoundary(\"NvAPI\")"), std::string::npos);
    EXPECT_NE(nvapiBody.find("EndGameSleepBoundary(ownsSleepBoundary"), std::string::npos);
}

TEST(StreamlineRuntimePolicyTest, DLSSGHealthWarnsAtStreakThenRepeatsSparsely) {
    using ce::streamline_runtime_policy::ShouldWarnDLSSGActiveButNotInterpolating;
    // Below the streak threshold: silent.
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(0, 8, 512));
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(7, 8, 512));
    // First warning exactly at the threshold.
    EXPECT_TRUE(ShouldWarnDLSSGActiveButNotInterpolating(8, 8, 512));
    // Then sparse repeats at the repeat cadence, silent in between.
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(9, 8, 512));
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(519, 8, 512));
    EXPECT_TRUE(ShouldWarnDLSSGActiveButNotInterpolating(520, 8, 512));
    EXPECT_TRUE(ShouldWarnDLSSGActiveButNotInterpolating(1032, 8, 512));
    // Degenerate configs never warn / never divide by zero.
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(100, 0, 512));
    EXPECT_FALSE(ShouldWarnDLSSGActiveButNotInterpolating(100, 8, 0));
    EXPECT_TRUE(ShouldWarnDLSSGActiveButNotInterpolating(8, 8, 0));
}

TEST(StreamlineRuntimePolicyTest, ShouldAttemptInlineHookOnTargetBailsAfterFailureLimit) {
    using ce::streamline_runtime_policy::kMaxInlineHookAttemptsPerTarget;
    using ce::streamline_runtime_policy::ShouldAttemptInlineHookOnTarget;

    void* target1 = reinterpret_cast<void*>(0x12340000);
    void* target2 = reinterpret_cast<void*>(0x56780000);

    // Null target is rejected immediately.
    EXPECT_FALSE(ShouldAttemptInlineHookOnTarget(nullptr, nullptr, 0));
    EXPECT_FALSE(ShouldAttemptInlineHookOnTarget(nullptr, target1, 1));

    // Fresh target with no previous failures is allowed.
    EXPECT_TRUE(ShouldAttemptInlineHookOnTarget(target1, nullptr, 0));
    EXPECT_TRUE(ShouldAttemptInlineHookOnTarget(target1, target2, 5));

    // Same target below the failure limit is allowed.
    EXPECT_TRUE(ShouldAttemptInlineHookOnTarget(target1, target1, 0));
    EXPECT_TRUE(ShouldAttemptInlineHookOnTarget(target1, target1, 1));

    // Same target at or above the failure limit is blocked to prevent quiescence thrashing.
    EXPECT_FALSE(ShouldAttemptInlineHookOnTarget(target1, target1, kMaxInlineHookAttemptsPerTarget));
    EXPECT_FALSE(ShouldAttemptInlineHookOnTarget(target1, target1, kMaxInlineHookAttemptsPerTarget + 1));
}

TEST(StreamlineRuntimePolicyTest, ReflexFeatureResolutionCompletionEvaluatesHookAndFailureStates) {
    using ce::streamline_runtime_policy::kMaxInlineHookAttemptsPerTarget;
    using ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit;
    using ce::streamline_runtime_policy::IsReflexFeatureResolutionComplete;

    // Nothing hooked, no failures -> not complete.
    EXPECT_FALSE(IsReflexFeatureResolutionComplete(false, false, false, 0, 0, 0, 0, 0, 0));

    // All hooked -> complete.
    EXPECT_TRUE(IsReflexFeatureResolutionComplete(true, true, true, 0, 0, 0, 0, 0, 0));

    // Sleep and setOptions hooked, setConstants unavailable -> complete.
    EXPECT_TRUE(IsReflexFeatureResolutionComplete(true, true, false, 0, 0, 0, 0, 0,
                                                   kReflexFeatureQueryUnavailableLimit));

    // Sleep failed max attempts, setOptions failed max attempts, setConstants unavailable -> complete.
    EXPECT_TRUE(IsReflexFeatureResolutionComplete(false, false, false,
                                                   kMaxInlineHookAttemptsPerTarget,
                                                   kMaxInlineHookAttemptsPerTarget, 0, 0, 0,
                                                   kReflexFeatureQueryUnavailableLimit));

    // One function still pending (sleep not hooked, below failure limit) -> not complete.
    EXPECT_FALSE(IsReflexFeatureResolutionComplete(false, true, true, 1, 0, 0, 0, 0, 0));
}

TEST(StreamlineRuntimePolicyTest, PclFeatureResolutionCompletionEvaluatesHookAndFailureStates) {
    using ce::streamline_runtime_policy::kMaxInlineHookAttemptsPerTarget;
    using ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit;
    using ce::streamline_runtime_policy::IsPclFeatureResolutionComplete;

    // PCL module not loaded -> considered complete.
    EXPECT_TRUE(IsPclFeatureResolutionComplete(false, false, 0, 0));

    // PCL module loaded, not hooked, no failures -> not complete.
    EXPECT_FALSE(IsPclFeatureResolutionComplete(true, false, 0, 0));

    // Hooked -> complete.
    EXPECT_TRUE(IsPclFeatureResolutionComplete(true, true, 0, 0));

    // Failed inline hook attempts reached limit -> complete.
    EXPECT_TRUE(IsPclFeatureResolutionComplete(true, false, kMaxInlineHookAttemptsPerTarget, 0));

    // Unavailable queries reached limit -> complete.
    EXPECT_TRUE(IsPclFeatureResolutionComplete(true, false, 0, kReflexFeatureQueryUnavailableLimit));

    // Below limit -> not complete.
    EXPECT_FALSE(IsPclFeatureResolutionComplete(true, false, 1, 1));
}

TEST(StreamlineRuntimePolicyTest, ShouldRetryRuntimeReflexResolutionBoundsAttemptsAndCooldown) {
    using ce::streamline_runtime_policy::kMaxRuntimeReflexRetryAttempts;
    using ce::streamline_runtime_policy::ShouldRetryRuntimeReflexResolution;

    constexpr uint64_t kCooldownMs = 2500;
    const uint64_t lastMs = 10000;

    // If both reflex and PCL are complete -> no retry needed.
    EXPECT_FALSE(ShouldRetryRuntimeReflexResolution(true, true, 0, 20000, lastMs, kCooldownMs));

    // If max retry attempts reached -> stop retrying permanently.
    EXPECT_FALSE(ShouldRetryRuntimeReflexResolution(false, false, kMaxRuntimeReflexRetryAttempts, 20000, lastMs,
                                                    kCooldownMs));
    EXPECT_FALSE(ShouldRetryRuntimeReflexResolution(false, true, kMaxRuntimeReflexRetryAttempts + 1, 20000, lastMs,
                                                    kCooldownMs));

    // Cooldown not elapsed -> no retry.
    EXPECT_FALSE(ShouldRetryRuntimeReflexResolution(false, true, 0, lastMs + 500, lastMs, kCooldownMs));
    EXPECT_FALSE(ShouldRetryRuntimeReflexResolution(false, true, 0, lastMs + 2499, lastMs, kCooldownMs));

    // Cooldown elapsed and below attempt limit -> retry allowed.
    EXPECT_TRUE(ShouldRetryRuntimeReflexResolution(false, true, 0, lastMs + 2500, lastMs, kCooldownMs));
    EXPECT_TRUE(ShouldRetryRuntimeReflexResolution(true, false, 2, lastMs + 3000, lastMs, kCooldownMs));
    EXPECT_TRUE(ShouldRetryRuntimeReflexResolution(false, false, kMaxRuntimeReflexRetryAttempts - 1,
                                                   lastMs + 5000, lastMs, kCooldownMs));

    // First attempt (lastMs == 0) -> immediately allowed.
    EXPECT_TRUE(ShouldRetryRuntimeReflexResolution(false, false, 0, 1000, 0, kCooldownMs));
}

TEST(StreamlineRuntimePolicyTest, RuntimeReflexRetryEnforcesBoundedAttemptsAndQuiescenceGuardrails) {
    namespace fs = std::filesystem;
    const fs::path resolveSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_resolve.cpp";
    const fs::path installSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_install.cpp";
    ASSERT_TRUE(fs::exists(resolveSource));
    ASSERT_TRUE(fs::exists(installSource));

    const std::string resolve = ce::test_source::ReadLogicalSource(resolveSource);
    const std::string install = ce::test_source::ReadLogicalSource(installSource);
    ASSERT_FALSE(resolve.empty());
    ASSERT_FALSE(install.empty());

    // RetryResolveReflexFeatureHooksForRuntimeActivity checks ShouldRetryRuntimeReflexResolution.
    EXPECT_NE(resolve.find("ShouldRetryRuntimeReflexResolution"), std::string::npos);

    // If sl.reflex.dll is already loaded, avoids redundant module snapshot scan.
    EXPECT_NE(resolve.find("const bool reflexModuleLoaded = GetModuleHandleA(\"sl.reflex.dll\") != nullptr;"),
              std::string::npos);

    // InstallInlineHookOnce passes failure tracking atomics for all feature hooks.
    EXPECT_NE(resolve.find("&streamline_hook_g_DLSSGSetOptionsFailedTarget"), std::string::npos);
    EXPECT_NE(resolve.find("&streamline_hook_g_DLSSGGetStateFailedTarget"), std::string::npos);
    EXPECT_NE(resolve.find("&streamline_hook_g_ReflexSleepFailedTarget"), std::string::npos);
    EXPECT_NE(resolve.find("&streamline_hook_g_ReflexSetOptionsFailedTarget"), std::string::npos);
    EXPECT_NE(resolve.find("&streamline_hook_g_ReflexSetConstantsFailedTarget"), std::string::npos);

    // InstallHooksForModule records moduleBit unconditionally for inspected modules.
    EXPECT_NE(install.find("streamline_hook_g_InstalledModuleMask.fetch_or(moduleBit"), std::string::npos);
}

// slDLSSGState is allocated by the GAME, so a field above its structVersion is
// memory the game never reserved. Session `20260919_223111` read the version-4
// bIsDynamicMFGSupported byte out of Talos Principle 2's version-3 struct, got
// 0, and reported "dynamic MFG NOT supported" while DLSS-G was demonstrably
// alternating 2x/3x/4x to hold ~139.6 fps.
TEST(StreamlineRuntimePolicyTest, DLSSGStateOptionalFieldsAreGatedOnTheGamesStructVersion) {
    using ce::streamline_runtime_policy::DLSSGStateCarriesDynamicMFGSupport;
    using ce::streamline_runtime_policy::DLSSGStateCarriesVsyncSupport;

    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(1));
    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(2));
    // The exact version that produced the false report.
    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(3));
    EXPECT_TRUE(DLSSGStateCarriesDynamicMFGSupport(4));
    // A newer game struct still carries every older field.
    EXPECT_TRUE(DLSSGStateCarriesDynamicMFGSupport(5));

    EXPECT_FALSE(DLSSGStateCarriesVsyncSupport(1));
    EXPECT_TRUE(DLSSGStateCarriesVsyncSupport(2));
    EXPECT_TRUE(DLSSGStateCarriesVsyncSupport(4));
}

TEST(StreamlineRuntimePolicyTest, DLSSGStateOptionalBoolReportsUnknownRatherThanFalse) {
    using ce::streamline_runtime_policy::kDLSSGStateDynamicMFGMinVersion;
    using ce::streamline_runtime_policy::ResolveDLSSGStateOptionalBool;
    constexpr char kInvalid = 2;

    // Too old to carry the field: unknown, never "false". A zero here is the
    // game's own memory, not the runtime's answer.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(3, kDLSSGStateDynamicMFGMinVersion, 0, kInvalid), -1);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(3, kDLSSGStateDynamicMFGMinVersion, 1, kInvalid), -1);

    // New enough: the runtime's own value, including its "not written" sentinel.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, 0, kInvalid), 0);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, 1, kInvalid), 1);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, kInvalid, kInvalid), -1);
    // Any non-zero that is not the sentinel is still true.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(5, kDLSSGStateDynamicMFGMinVersion, 7, kInvalid), 1);
}

TEST(StreamlineRuntimePolicyTest, DLSSGStateMaxFramesAndCompletionFenceAreGatedOnStructVersion) {
    using ce::streamline_runtime_policy::DLSSGStateCarriesCompletionFence;
    using ce::streamline_runtime_policy::DLSSGStateCarriesMaxFramesToGenerate;
    using ce::streamline_runtime_policy::EvaluateViewportRuntimeUpdateFromGetState;
    using ce::streamline_runtime_policy::HasDLSSGStateRuntimeFenceEvidence;
    using ce::streamline_runtime_policy::ResolveDLSSGStateCompletionFence;
    using ce::streamline_runtime_policy::ResolveDLSSGStateCompletionFenceValue;
    using ce::streamline_runtime_policy::ResolveDLSSGStateMaxFramesToGenerate;

    EXPECT_FALSE(DLSSGStateCarriesMaxFramesToGenerate(1));
    EXPECT_TRUE(DLSSGStateCarriesMaxFramesToGenerate(2));
    EXPECT_EQ(ResolveDLSSGStateMaxFramesToGenerate(1, 190u), 0u);
    EXPECT_EQ(ResolveDLSSGStateMaxFramesToGenerate(2, 3u), 3u);

    EXPECT_FALSE(DLSSGStateCarriesCompletionFence(1));
    EXPECT_FALSE(DLSSGStateCarriesCompletionFence(2));
    EXPECT_TRUE(DLSSGStateCarriesCompletionFence(3));

    const auto* stackFence = reinterpret_cast<const void*>(0x4FC89B3C171B6435ULL);
    constexpr uint64_t stackFenceVal = 11865411779754169497ULL;
    EXPECT_EQ(ResolveDLSSGStateCompletionFence(1, const_cast<void*>(stackFence)), nullptr);
    EXPECT_EQ(ResolveDLSSGStateCompletionFenceValue(1, stackFenceVal), 0ull);
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(1, stackFence, stackFenceVal));
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(2, reinterpret_cast<const void*>(0x1), 99ULL));
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(3, nullptr, 0ULL));
    EXPECT_TRUE(HasDLSSGStateRuntimeFenceEvidence(3, reinterpret_cast<const void*>(0x1), 0ULL));
    EXPECT_TRUE(HasDLSSGStateRuntimeFenceEvidence(3, nullptr, 4545ULL));

    // A stateVer=1 GetState(options={mode=on}) support poll with stack garbage must not trigger OFF->ON.
    const bool fenceEvidence = HasDLSSGStateRuntimeFenceEvidence(1, stackFence, stackFenceVal);
    const auto eval = EvaluateViewportRuntimeUpdateFromGetState(
        /*callSucceeded=*/true, /*hasOptions=*/true, /*viewportWasActive=*/false, fenceEvidence,
        /*suppressNewActivation=*/false, /*mode=*/1u, /*requestedGeneratedFrames=*/1u,
        ResolveDLSSGStateMaxFramesToGenerate(1, 190u));
    EXPECT_FALSE(eval.update.shouldUpdate);
}

}  // namespace

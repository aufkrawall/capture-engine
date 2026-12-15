#include "test_dxgi_shared_shared.h"

TEST(DXGISharedSourceTest, GuardedSteamRuntimeWorkerRejectionPrecedesEverySteamTouchAndInvoke) {
    namespace fs = std::filesystem;
    const fs::path steamSource = fs::current_path() / "hook" / "present" / "dxgi_shared_steam.cpp";
    const fs::path coreSource = fs::current_path() / "hook" / "present" / "dxgi_shared_present_core.cpp";
    ASSERT_TRUE(fs::exists(steamSource));
    ASSERT_TRUE(fs::exists(coreSource));

    const std::string steam = ce::test_source::ReadFile(steamSource);
    const std::string core = ce::test_source::ReadFile(coreSource);
    ASSERT_FALSE(steam.empty());
    ASSERT_FALSE(core.empty());

    const size_t entry = steam.find("bool TryInvokeGuardedExternalSteamOverlayPresent(");
    const size_t provenance = steam.find("ShouldInvokeSynchronousExternalOverlayPresentForThreadState(", entry);
    const size_t reject = steam.find("if (!synchronousPresentThreadAllowed)", provenance);
    const size_t callbackRead = steam.find("TryReadSteamOverlayNullCallbackSlot", reject);
    const size_t recoveryGuard = steam.find("ScopedSteamNullCallbackRecoveryGuard", callbackRead);
    const size_t externalInvoke = steam.find("const HRESULT hr = ForwardPresentThrough(externalPresent", recoveryGuard);
    ASSERT_NE(entry, std::string::npos);
    ASSERT_NE(provenance, std::string::npos);
    ASSERT_NE(reject, std::string::npos);
    ASSERT_NE(callbackRead, std::string::npos);
    ASSERT_NE(recoveryGuard, std::string::npos);
    ASSERT_NE(externalInvoke, std::string::npos);
    EXPECT_LT(provenance, reject);
    EXPECT_LT(reject, callbackRead);
    EXPECT_LT(callbackRead, recoveryGuard);
    EXPECT_LT(recoveryGuard, externalInvoke);
    EXPECT_NE(steam.find("this is not the verified source Present thread", reject), std::string::npos);

    EXPECT_NE(core.find("SL external-overlay vtable transport"), std::string::npos);
    EXPECT_EQ(core.find("\"SL startup bypass\""), std::string::npos);

    const fs::path originalSource = fs::current_path() / "hook" / "present" / "dxgi_shared_original.cpp";
    ASSERT_TRUE(fs::exists(originalSource));
    const std::string original = ce::test_source::ReadFile(originalSource);
    ASSERT_FALSE(original.empty());
    const size_t naturalGuard = original.find("refusing Steam Present transport on runtime worker");
    const size_t inlineTrampoline = original.find("if (presentTrampoline)");
    const size_t forcedBypassRoute = original.find("if (forceSteamDX12Bypass)");
    const size_t slFastPath = original.find("if (slLoaded && presentOriginal && !IsPresentDetourAddress(reinterpret_cast<void*>(presentOriginal)))");
    ASSERT_NE(naturalGuard, std::string::npos);
    ASSERT_NE(inlineTrampoline, std::string::npos);
    ASSERT_NE(forcedBypassRoute, std::string::npos);
    ASSERT_NE(slFastPath, std::string::npos);
    EXPECT_LT(naturalGuard, inlineTrampoline);
    EXPECT_LT(naturalGuard, forcedBypassRoute);
    EXPECT_LT(naturalGuard, slFastPath);

    // CallOriginalPresent1 lives in its own translation unit (source-size split).
    const fs::path present1Source = fs::current_path() / "hook" / "present" / "dxgi_shared_original_present1.cpp";
    ASSERT_TRUE(fs::exists(present1Source));
    const std::string present1 = ce::test_source::ReadFile(present1Source);
    ASSERT_FALSE(present1.empty());
    const size_t present1Entry = present1.find("HRESULT CallOriginalPresent1(");
    const size_t present1WorkerGuard =
        present1.find("refusing Steam Present1 transport on runtime worker", present1Entry);
    const size_t present1InlineTrampoline = present1.find("if (present1Trampoline)", present1Entry);
    const size_t present1ForcedBypass = present1.find("if (forceSteamDX12Bypass)", present1Entry);
    ASSERT_NE(present1Entry, std::string::npos);
    ASSERT_NE(present1WorkerGuard, std::string::npos);
    ASSERT_NE(present1InlineTrampoline, std::string::npos);
    ASSERT_NE(present1ForcedBypass, std::string::npos);
    EXPECT_LT(present1WorkerGuard, present1InlineTrampoline);
    EXPECT_LT(present1WorkerGuard, present1ForcedBypass);
}

TEST(DXGISharedSourceTest, PresentBootstrapPreservesE9AndDetoursFF25ForeignEntries) {
    namespace fs = std::filesystem;
    const fs::path hooksSource = fs::current_path() / "hook" / "present" / "dxgi_shared_hooks_present.cpp";
    ASSERT_TRUE(fs::exists(hooksSource));
    const std::string hooks = ce::test_source::ReadFile(hooksSource);
    ASSERT_FALSE(hooks.empty());

    const size_t e9Detection = hooks.find("const bool entryUsesE9");
    const size_t ff25Detection = hooks.find("const bool entryUsesFF25");
    const size_t ff25Resolve = hooks.find("ResolveFF25JmpTarget(presentAddr)", ff25Detection);
    const size_t bypass = hooks.find("InlineHook::CreateBypassTrampoline(presentAddr)", ff25Resolve);
    const size_t prepend = hooks.find("InlineHook::InstallPublishedBatch", bypass);
    ASSERT_NE(e9Detection, std::string::npos);
    ASSERT_NE(ff25Detection, std::string::npos);
    ASSERT_NE(ff25Resolve, std::string::npos);
    ASSERT_NE(bypass, std::string::npos);
    ASSERT_NE(prepend, std::string::npos);
    EXPECT_LT(e9Detection, ff25Resolve);
    EXPECT_LT(ff25Detection, ff25Resolve);
    EXPECT_LT(ff25Resolve, bypass);
    EXPECT_LT(bypass, prepend);
}

TEST(DXGISharedSourceTest, RuntimeWorkerCannotReplaceTrackedSourcePresentThread) {
    namespace fs = std::filesystem;
    const fs::path phase2Source =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_process_session_stage2b_queue_selection.cpp";
    ASSERT_TRUE(fs::exists(phase2Source));
    const std::string phase2 = ce::test_source::ReadFile(phase2Source);
    ASSERT_FALSE(phase2.empty());

    const size_t tracking = phase2.find("Track the application's source Present thread");
    const size_t sourceGate = phase2.find("if (applicationSourcePresent)", tracking);
    const size_t threadStore = phase2.find("dx12_hook_g_GamePresentThreadId.store", sourceGate);
    ASSERT_NE(tracking, std::string::npos);
    ASSERT_NE(sourceGate, std::string::npos);
    ASSERT_NE(threadStore, std::string::npos);
    EXPECT_LT(tracking, sourceGate);
    EXPECT_LT(sourceGate, threadStore);
    EXPECT_EQ(phase2.find("if (!slFGNow)", tracking), std::string::npos);
}

// Draw recovery/backbuffer protections now execute the production transaction
// in test_dx12_draw_transaction.cpp. Mutation verification demonstrates their
// historical-defect sensitivity; hooking/patching/security protections below remain.

// Talos 20260502_233427 proved a diagnostic COMPUTE queue can crash Streamline
// during startup. Sessions 20260809_030710/035333 correlated later downstream
// hangs with the same live-device mutation; 042528 subsequently proved that was
// not their sole cause, but it does not make invasive discovery safe. Resolution
// must stay observational: use queue methods already captured by the vtable hook
// and never mutate the live D3D12/Streamline device to inspect it.
TEST(DXGISharedSourceTest, RealECLResolutionNeverCreatesALiveRuntimeProbeQueue) {
    namespace fs = std::filesystem;
    const fs::path source =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_queue_method_resolution.cpp";
    ASSERT_TRUE(fs::exists(source));

    const std::string text = ce::test_source::ReadFile(source);
    ASSERT_FALSE(text.empty());
    EXPECT_EQ(text.find("CreateCommandQueue("), std::string::npos);
    EXPECT_NE(text.find("ce::dx12_queue_dispatch::Snapshot()"), std::string::npos);
    EXPECT_NE(text.find("ce::dx12_queue_dispatch::Generation()"), std::string::npos);
    EXPECT_NE(text.find("refusing temporary queue creation during live runtime"), std::string::npos);
}

TEST(DXGISharedSourceTest, DeferredRealECLResolutionRemainsPendingUntilPassiveProofExists) {
    namespace fs = std::filesystem;
    const fs::path source = fs::current_path() / "hook" / "d3d12" / "dx12_hook_process.cpp";
    ASSERT_TRUE(fs::exists(source));

    const std::string text = ce::test_source::ReadFile(source);
    ASSERT_FALSE(text.empty());
    const size_t service = text.find("void DX12_ServiceDeferredECLProbe() {");
    const size_t nextFunction = text.find("DWORD WINAPI UnloadThread", service);
    ASSERT_NE(service, std::string::npos);
    ASSERT_NE(nextFunction, std::string::npos);
    const std::string body = text.substr(service, nextFunction - service);
    const size_t proofGate = body.find("if (srvProbed) {");
    const size_t clear = body.find("dx12_hook_g_ProbeRealD3D12ECLDeferred.store(false", proofGate);
    ASSERT_NE(proofGate, std::string::npos);
    ASSERT_NE(clear, std::string::npos);
    EXPECT_LT(proofGate, clear);
}

// The PostSL semantic-unit split originally left function-local copies of the
// lifecycle/probe counters in Chunk0 while Chunk1-3 consumed file-scope copies.
// Talos consequently logged every submit as epoch=0/call#=0 and later stages
// never saw reactivation resets. These variables must have one shared definition.
TEST(DXGISharedSourceTest, PostSLSemanticUnitsShareLifecycleAndAccountingState) {
    namespace fs = std::filesystem;
    const fs::path stateSource =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_postsl_render.cpp";
    const fs::path entrySource =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_postsl_render_entry.cpp";
    ASSERT_TRUE(fs::exists(stateSource));
    ASSERT_TRUE(fs::exists(entrySource));

    const std::string state = ce::test_source::ReadFile(stateSource);
    const std::string entry = ce::test_source::ReadFile(entrySource);
    ASSERT_FALSE(state.empty());
    ASSERT_FALSE(entry.empty());

    EXPECT_NE(state.find("std::atomic<int> s_postSLRenders{0};"), std::string::npos);
    EXPECT_NE(state.find("std::atomic<int> s_postSLSkipFence{0};"), std::string::npos);
    EXPECT_NE(state.find("int s_reactivationEpoch{0};"), std::string::npos);
    EXPECT_NE(state.find("int s_callsSinceReactivation{0};"), std::string::npos);
    EXPECT_NE(state.find("int s_postSLProbeFrames{0};"), std::string::npos);

    EXPECT_EQ(entry.find("static std::atomic<int> s_postSLRenders"), std::string::npos);
    EXPECT_EQ(entry.find("static std::atomic<int> s_postSLSkipFence"), std::string::npos);
    EXPECT_EQ(entry.find("static int s_reactivationEpoch"), std::string::npos);
    EXPECT_EQ(entry.find("static int s_callsSinceReactivation"), std::string::npos);
    EXPECT_EQ(entry.find("static int s_postSLProbeFrames"), std::string::npos);
}

// Explicit Streamline-off keep-alive renders frames while ProcessFrame is
// dormant. It must decrement dx12_hook_g_SLOffHeuristicGrace so teardown grace
// drains steadily rather than remaining stuck at 600 frames indefinitely.
TEST(DXGISharedSourceTest, PostSLKeepAliveDecrementsSLOffHeuristicGrace) {
    namespace fs = std::filesystem;
    const fs::path entrySource =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_postsl_render_entry.cpp";
    ASSERT_TRUE(fs::exists(entrySource));

    const std::string entry = ce::test_source::ReadFile(entrySource);
    ASSERT_FALSE(entry.empty());

    const size_t keepAlive = entry.find("if (keepAliveRenderAfterExplicitOff) {");
    ASSERT_NE(keepAlive, std::string::npos);
    const size_t decrement = entry.find("dx12_hook_g_SLOffHeuristicGrace.store(slGrace - 1", keepAlive);
    EXPECT_NE(decrement, std::string::npos);
}

// Talos 20260809_042528 proved the pre-proof selectedQueueOrigECL fallback
// executed and then fell through into queue->ExecuteCommandLists, submitting the
// same overlay command list twice. Passive real-ECL publication removed the
// second submit mid-session, exactly at the recurring freeze boundary.
TEST(DXGISharedSourceTest, PureDLSSSelectedQueueFallbackCannotFallThroughToSecondECL) {
    namespace fs = std::filesystem;
    const fs::path source =
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_postsl_render_submit.cpp";
    ASSERT_TRUE(fs::exists(source));

    const std::string text = ce::test_source::ReadFile(source);
    ASSERT_FALSE(text.empty());
    const size_t select = text.find("SelectPostSLBootstrapSubmitPath(");
    const size_t directBranch = text.find("PostSLBootstrapSubmitPath::kSelectedQueueOriginal", select);
    const size_t rejectBranch = text.find("} else if (bootstrapPath ==", directBranch);
    const size_t bootstrapBranch = text.find("} else {", rejectBranch);
    ASSERT_NE(select, std::string::npos);
    ASSERT_NE(directBranch, std::string::npos);
    ASSERT_NE(rejectBranch, std::string::npos);
    ASSERT_NE(bootstrapBranch, std::string::npos);
    EXPECT_LT(select, directBranch);
    EXPECT_LT(directBranch, rejectBranch);
    EXPECT_LT(rejectBranch, bootstrapBranch);

    const std::string directBody = text.substr(directBranch, rejectBranch - directBranch);
    EXPECT_NE(directBody.find("selectedQueueOrigECL(queue, 1, lists);"), std::string::npos);
    EXPECT_EQ(directBody.find("->ExecuteCommandLists(1, lists)"), std::string::npos);
    EXPECT_NE(directBody.find("execute it exactly once"), std::string::npos);
    EXPECT_NE(text.find("PostSL submit invariant violated"), std::string::npos);
}

// RoboCop: Rogue City session 20260809_140551 crashed the RHI thread with
// RIP=0: once DLSS FG turned on, CallOriginalPresent's SL fast-path called
// dxgi!Present through Steam's E9 JMP (gameoverlayrenderer64!OverlayHookD3D3)
// whose internal rendering callback was still NULL. Every other Steam
// transport runs under the NULL-callback VEH recovery and the source-thread
// provenance rule; the SL fast-path must get the same protections.
TEST(DXGISharedSourceTest, SlFastPathSteamTransportIsGuardedLikeEveryOtherSteamTransport) {
    namespace fs = std::filesystem;
    const fs::path originalSource = fs::current_path() / "hook" / "present" / "dxgi_shared_original.cpp";
    ASSERT_TRUE(fs::exists(originalSource));
    const std::string original = ce::test_source::ReadFile(originalSource);
    ASSERT_FALSE(original.empty());

    const size_t fastPath = original.find("if (slLoaded && presentOriginal && !IsPresentDetourAddress(reinterpret_cast<void*>(presentOriginal)))");
    // The Steam classification must be owner-based (thunk-resolved / load-order),
    // not the priority-ordered loaded-module name (RTSS+Steam coexistence).
    const size_t steamOverlayCheck = original.find("IsCurrentExternalPresentHookSteamChain()", fastPath);
    const size_t workerCheck = original.find("CanRuntimePresentFromWorkerForExternalOverlay(", fastPath);
    const size_t threadCheck = original.find("ShouldInvokeSynchronousExternalOverlayPresentForThreadState(", fastPath);
    const size_t nullGuard = original.find("ScopedSteamNullCallbackRecoveryGuard steamNullCallbackGuard(", fastPath);
    const size_t fastPathReturn = original.find("return presentOriginal(pSwapChain, SyncInterval, Flags);", fastPath);
    ASSERT_NE(fastPath, std::string::npos);
    ASSERT_NE(steamOverlayCheck, std::string::npos);
    ASSERT_NE(workerCheck, std::string::npos);
    ASSERT_NE(threadCheck, std::string::npos);
    ASSERT_NE(nullGuard, std::string::npos);
    ASSERT_NE(fastPathReturn, std::string::npos);
    EXPECT_LT(fastPath, steamOverlayCheck);
    EXPECT_LT(steamOverlayCheck, workerCheck);
    EXPECT_LT(workerCheck, threadCheck);
    EXPECT_LT(threadCheck, nullGuard);
    EXPECT_LT(nullGuard, fastPathReturn);

    EXPECT_NE(original.find("SL fast-path E9 transport", nullGuard), std::string::npos);
    EXPECT_NE(original.find("SL fast-path refusing Steam Present transport on runtime worker", workerCheck),
              std::string::npos);
}

// Regression 20260811_195131 (Talos DLSS FG -> FSR FG switch): the inline-hook
// trampoline re-enters Steam's hook chain when CE prepended over Steam's
// entry jump. The bare trampoline call crashed through Steam's lazy NULL
// rendering callback on the fresh FSR swapchain (RIP=0). Every Steam
// transport must run under the NULL-callback VEH recovery (or the clean
// bypass) before any bare trampoline call is reachable.
TEST(DXGISharedSourceTest, SteamExternalChainTrampolineNeverCalledBareBeforeGuardedTransport) {
    namespace fs = std::filesystem;
    const fs::path originalSource = fs::current_path() / "hook" / "present" / "dxgi_shared_original.cpp";
    ASSERT_TRUE(fs::exists(originalSource));
    const std::string original = ce::test_source::ReadFile(originalSource);
    ASSERT_FALSE(original.empty());

    // Present fast path: the Steam external-chain check and the guarded Steam
    // invoke must precede the bare trampoline call.
    const size_t trampolinePath = original.find("if (presentTrampoline) {");
    ASSERT_NE(trampolinePath, std::string::npos);
    const size_t steamChainCheck = original.find("IsSteamExternalChainTrampoline((void*)presentTrampoline", trampolinePath);
    const size_t guardedSteamInvoke = original.find("TryInvokeGuardedExternalSteamOverlayPresent(", trampolinePath);
    const size_t bareTrampolineCall = original.find("return presentTrampoline(pSwapChain, SyncInterval, Flags);", trampolinePath);
    ASSERT_NE(steamChainCheck, std::string::npos);
    ASSERT_NE(guardedSteamInvoke, std::string::npos);
    ASSERT_NE(bareTrampolineCall, std::string::npos);
    EXPECT_LT(steamChainCheck, guardedSteamInvoke);
    EXPECT_LT(guardedSteamInvoke, bareTrampolineCall);

    // Present1 fast path: same hazard; the clean Present1 bypass (or the
    // guarded Present transport) must precede the bare Present1 trampoline call.
    // It lives in its own translation unit (source-size split).
    const fs::path present1Source = fs::current_path() / "hook" / "present" / "dxgi_shared_original_present1.cpp";
    ASSERT_TRUE(fs::exists(present1Source));
    const std::string present1 = ce::test_source::ReadFile(present1Source);
    ASSERT_FALSE(present1.empty());
    const size_t present1Entry = present1.find("HRESULT CallOriginalPresent1(");
    ASSERT_NE(present1Entry, std::string::npos);
    const size_t present1TrampolinePath = present1.find("if (present1Trampoline) {", present1Entry);
    ASSERT_NE(present1TrampolinePath, std::string::npos);
    const size_t present1ChainCheck = present1.find("IsSteamExternalChainTrampoline((void*)present1Trampoline", present1TrampolinePath);
    const size_t present1Bypass = present1.find("return present1Bypass(pSwapChain, SyncInterval, Flags, pParams);", present1TrampolinePath);
    const size_t barePresent1Call = present1.find("return present1Trampoline(pSwapChain, SyncInterval, Flags, pParams);", present1TrampolinePath);
    ASSERT_NE(present1ChainCheck, std::string::npos);
    ASSERT_NE(present1Bypass, std::string::npos);
    ASSERT_NE(barePresent1Call, std::string::npos);
    EXPECT_LT(present1ChainCheck, present1Bypass);
    EXPECT_LT(present1Bypass, barePresent1Call);

    // The helper must resolve both chainable entry-jump forms and gate on the
    // chain owner (not the priority-ordered loaded-module name) and the D3D12
    // API. With Steam AND RTSS both loaded the name cache reports Steam even
    // though RTSS (loaded later) owns the entry jump; classifying by the name
    // alone made CE service RTSS's chain as Steam (session 20260811_233748).
    const fs::path steamSource = fs::current_path() / "hook" / "present" / "dxgi_shared_steam.cpp";
    ASSERT_TRUE(fs::exists(steamSource));
    const std::string steam = ce::test_source::ReadFile(steamSource);
    ASSERT_FALSE(steam.empty());
    const size_t chainHelper = steam.find("bool TrampolineChainsToExternalOverlay(");
    ASSERT_NE(chainHelper, std::string::npos);
    EXPECT_NE(steam.find("code[0] == 0xE9", chainHelper), std::string::npos);
    EXPECT_NE(steam.find("code[1] == 0x25", chainHelper), std::string::npos);
    const size_t steamGate = steam.find("bool IsSteamExternalChainTrampoline(", chainHelper);
    ASSERT_NE(steamGate, std::string::npos);
    EXPECT_NE(steam.find("IsExternalPresentHookSteamChain(externalHook)", steamGate), std::string::npos);
    EXPECT_NE(steam.find("!isD3D12SwapChain", steamGate), std::string::npos);
}

// RTSS + Steam coexistence (sessions 20260811_233748 .. 20260812_013241): the Steam guarded
// machinery must be gated on owner-based chain classification rather than the priority-ordered
// loaded-module name, and — the actual fix — CE must keep its bytes out of a Present entry that
// two or more foreign overlays already share, because whichever of them (re-)hooks while CE's
// prepend is live records CE as its own "next" and drops the other overlay out of the chain.
TEST(DXGISharedSourceTest, RTSSCoexistenceClassifiesChainByOwnerNotNamePriority) {
    namespace fs = std::filesystem;
    const fs::path steamSource = fs::current_path() / "hook" / "present" / "dxgi_shared_steam.cpp";
    ASSERT_TRUE(fs::exists(steamSource));
    const std::string steam = ce::test_source::ReadFile(steamSource);
    ASSERT_FALSE(steam.empty());

    // The authoritative classifier resolves the thunk target into a module and
    // falls back to load-order evidence for unresolvable thunks.
    const size_t classifier = steam.find("bool IsExternalPresentHookSteamChain(");
    ASSERT_NE(classifier, std::string::npos);
    EXPECT_NE(steam.find("ResolveExternalPresentHookOwnerPath(", classifier), std::string::npos);
    EXPECT_NE(steam.find("IsSteamExternalChainOwnerByLoadOrderEvidence(", classifier), std::string::npos);
    const size_t thunkResolver = steam.find("const void* ResolveExternalPresentHookThunkTarget(");
    ASSERT_NE(thunkResolver, std::string::npos);
    EXPECT_NE(steam.find("code[0] != 0xFF || code[1] != 0x25", thunkResolver), std::string::npos);

    // All Steam-specific routing decisions must go through the owner-based
    // classifier instead of the loaded-module name.
    const size_t forcedBypass = steam.find("bool ShouldForceSteamDX12Bypass(");
    ASSERT_NE(forcedBypass, std::string::npos);
    EXPECT_NE(steam.find("IsCurrentExternalPresentHookSteamChain()", forcedBypass), std::string::npos);
    const size_t guardedInvoke = steam.find("bool TryInvokeGuardedExternalSteamOverlayPresent(");
    ASSERT_NE(guardedInvoke, std::string::npos);
    EXPECT_NE(steam.find("IsCurrentExternalPresentHookSteamChain()", guardedInvoke), std::string::npos);

    // The guarded Steam invoke must not fire for RTSS chains: its Steam callback
    // checks stay gated on the owner classification.
    EXPECT_NE(steam.find("const bool isSteamOverlay = IsCurrentExternalPresentHookSteamChain();", guardedInvoke),
              std::string::npos);

    // Install-time diagnostics resolve and log the foreign hook owner.
    const fs::path hooksSource = fs::current_path() / "hook" / "present" / "dxgi_shared_hooks_present.cpp";
    ASSERT_TRUE(fs::exists(hooksSource));
    const std::string hooks = ce::test_source::ReadFile(hooksSource);
    ASSERT_FALSE(hooks.empty());
    const size_t saveHook = hooks.find("saved for guarded overlay routing");
    ASSERT_NE(saveHook, std::string::npos);
    EXPECT_NE(hooks.find("ResolveExternalPresentHookOwnerPath(hookTarget", saveHook), std::string::npos);
    EXPECT_NE(hooks.find("External hook owner:", saveHook), std::string::npos);

    // A multi-overlay foreign chain is left alone entirely: no prepend, and the wrapper is
    // CE's interception. Anything else re-links the other tools' saved chains through CE.
    EXPECT_NE(hooks.find("ShouldLeavePresentEntryToForeignOverlayChain("), std::string::npos);
    const size_t leaveEntry = hooks.find("dxgi_shared_s_presentEntryLeftToForeignChain.store(true");
    ASSERT_NE(leaveEntry, std::string::npos);
    const size_t prependInstall = hooks.find("InlineHook::InstallPublishedBatch");
    ASSERT_NE(prependInstall, std::string::npos);
    EXPECT_LT(leaveEntry, prependInstall);
    EXPECT_NE(hooks.find("return true;", leaveEntry), std::string::npos);
    EXPECT_LT(hooks.find("return true;", leaveEntry), prependInstall);

    // In that mode every forward runs the live entry — never a trampoline, a saved foreign
    // target, or the DXGI bypass, each of which drops one overlay out of the chain.
    const fs::path originalSource = fs::current_path() / "hook" / "present" / "dxgi_shared_original.cpp";
    ASSERT_TRUE(fs::exists(originalSource));
    const std::string original = ce::test_source::ReadFile(originalSource);
    ASSERT_FALSE(original.empty());
    const size_t foreignChainForward = original.find("if (IsPresentEntryLeftToForeignChain()) {");
    ASSERT_NE(foreignChainForward, std::string::npos);
    const size_t trampolinePath = original.find("if (presentTrampoline) {");
    ASSERT_NE(trampolinePath, std::string::npos);
    EXPECT_LT(foreignChainForward, trampolinePath);
    EXPECT_NE(original.find("foreign-chain entry forward", foreignChainForward), std::string::npos);

    // No tool-specific handler resolution may come back: a hardcoded RTSS/Steam handler is a
    // snapshot of one build and structurally excludes whichever overlay it does not name.
    EXPECT_EQ(original.find("GetRTSSPresentHandler()"), std::string::npos);
    EXPECT_EQ(steam.find("ResolveRTSSPresentHandlerBySignature"), std::string::npos);
    EXPECT_EQ(steam.find("RTSSHooks64.dll"), std::string::npos);

    const size_t bareTrampolineForward =
        original.find("return presentTrampoline(pSwapChain, SyncInterval, Flags);", trampolinePath);
    ASSERT_NE(bareTrampolineForward, std::string::npos);

    // Load-order evidence is recorded only from real load notifications.
    const fs::path detectSource = fs::current_path() / "hook" / "runtime" / "main_overlay_detect.cpp";
    ASSERT_TRUE(fs::exists(detectSource));
    const std::string detect = ce::test_source::ReadFile(detectSource);
    ASSERT_FALSE(detect.empty());
    EXPECT_NE(detect.find("NoteModuleLoadedForOverlayCacheFromNotification(base);"), std::string::npos);
    EXPECT_NE(detect.find("NoteModuleLoadedForOverlayCacheFromNotification(moduleNameOrPath);"), std::string::npos);
}

// The FG-interposer exception to the leave-entry rule is closed by wrapping the Streamline
// runtime swapchain with the non-retaining wrapper (non-entry view of runtime presents), then
// removing CE's Present-entry prepend ownership-checked and publishing the leave-entry state.
// The wrapper must add no real-swapchain refs (pinning the old swapchain across Streamline's
// FG recreation breaks the DLSS-G handoff with E_ACCESSDENIED) and must stay a transparent
// passthrough while CE still owns the entry.
TEST(DXGISharedSourceTest, WrappedStreamlineRuntimeSwapchainClosesTheFgInterposerEntryException) {
    namespace fs = std::filesystem;
    const fs::path hooksSource = fs::current_path() / "hook" / "present" / "dxgi_shared_hooks_present.cpp";
    ASSERT_TRUE(fs::exists(hooksSource));
    const std::string hooks = ce::test_source::ReadFile(hooksSource);
    ASSERT_FALSE(hooks.empty());

    // Install records the real function-entry addresses so the leave-entry transition can
    // un-prepend exactly the bytes CE owns.
    EXPECT_NE(hooks.find("dxgi_shared_s_presentEntryAddress = presentAddr"), std::string::npos);

    // The post-wrap transition is gated on CE still owning the entry bytes (never un-prepend a
    // foreign re-hook's entry), restores the runtime swapchain's own pristine vtable slot, and
    // publishes the leave-entry state with live-entry forwarding.
    const size_t transition = hooks.find("void MaybeTransitionPresentEntryToForeignChainForWrappedRuntimeSwapchain(");
    ASSERT_NE(transition, std::string::npos);
    EXPECT_NE(hooks.find("ShouldLeavePresentEntryAfterRuntimeSwapchainWrap", transition), std::string::npos);
    EXPECT_NE(hooks.find("InlineHook::IsInstalledEntryPatchIntact", transition), std::string::npos);
    EXPECT_NE(hooks.find("DetachPresentVTableSlotsForForeignChain", transition), std::string::npos);
    EXPECT_NE(hooks.find("InlineHook::Remove(dxgi_shared_s_presentEntryAddress)", transition), std::string::npos);
    EXPECT_NE(hooks.find("dxgi_shared_s_presentEntryLeftToForeignChain.store(true", transition), std::string::npos);
    EXPECT_NE(hooks.find("dxgi_shared_oPresentTrampoline = nullptr", transition), std::string::npos);

    // Both runtime swapchain creates take CE's Streamline view from one place, which wraps only where
    // ChooseStreamlineRuntimeSwapchainView says the wrapper is CE's only view.
    const fs::path createSource = fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_create.cpp";
    ASSERT_TRUE(fs::exists(createSource));
    const std::string create = ce::test_source::ReadFile(createSource);
    ASSERT_FALSE(create.empty());
    const size_t legacyView = create.find("TakeStreamlineRuntimeSwapchainView(");
    ASSERT_NE(legacyView, std::string::npos);
    EXPECT_NE(create.find("\"DetourCreateSwapChainGlobal\", pDevice, *ppSwapChain", legacyView), std::string::npos);
    EXPECT_NE(create.find("TakeStreamlineRuntimeSwapchainView(\"DetourCreateSwapChainForHwndGlobal\", pDevice, *ppSC",
                          legacyView),
              std::string::npos);
    EXPECT_EQ(create.find("new CWrapDXGISwapChain(*ppSC, pDevice, /*streamlineRuntimeNonRetaining=*/true)"),
              std::string::npos);
    const fs::path wrapPolicySource = fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_wrap_policy.cpp";
    const std::string wrapPolicy = ce::test_source::ReadFile(wrapPolicySource);
    ASSERT_FALSE(wrapPolicy.empty());
    const size_t choose = wrapPolicy.find("ce::overlay_compat::ChooseStreamlineRuntimeSwapchainView(");
    const size_t wrap = wrapPolicy.find("/*streamlineRuntimeNonRetaining=*/true");
    ASSERT_NE(choose, std::string::npos);
    ASSERT_NE(wrap, std::string::npos);
    EXPECT_LT(choose, wrap);
    EXPECT_NE(wrapPolicy.find("IsStreamlineRuntimeSwapchainWrappable(pDevice)", choose), std::string::npos);
    EXPECT_NE(wrapPolicy.find("MaybeTransitionPresentEntryToForeignChainForWrappedRuntimeSwapchain", wrap),
              std::string::npos);

    // The Streamline-runtime wrapper mode: no real-swapchain ref mirroring, no destruction
    // callback (the borrowed CreateSwapChain reference ties wrapper lifetime to the runtime),
    // transparent delegation while the detour hooks exist, and the gated PostSL service so the
    // overlay still draws after SL's FG processing in leave-entry mode.
    const fs::path wrapHeader = fs::current_path() / "hook" / "wrappers" / "dxgi_swapchain_wrap.h";
    ASSERT_TRUE(fs::exists(wrapHeader));
    const std::string wrapH = ce::test_source::ReadFile(wrapHeader);
    ASSERT_FALSE(wrapH.empty());
    EXPECT_NE(wrapH.find("streamlineRuntimeNonRetaining"), std::string::npos);
    EXPECT_NE(wrapH.find("bool IsStreamlineRuntimeNonRetaining()"), std::string::npos);

    const fs::path wrapCom = fs::current_path() / "hook" / "wrappers" / "dxgi_swapchain_wrap_com.cpp";
    ASSERT_TRUE(fs::exists(wrapCom));
    const std::string com = ce::test_source::ReadFile(wrapCom);
    ASSERT_FALSE(com.empty());
    EXPECT_NE(com.find("m_pReal && !m_StreamlineRuntimeNonRetaining"), std::string::npos);

    const fs::path wrapLife = fs::current_path() / "hook" / "wrappers" / "dxgi_swapchain_wrap_lifetime.cpp";
    ASSERT_TRUE(fs::exists(wrapLife));
    const std::string life = ce::test_source::ReadFile(wrapLife);
    ASSERT_FALSE(life.empty());
    EXPECT_NE(life.find("!m_StreamlineRuntimeNonRetaining"), std::string::npos);

    const fs::path wrapPresent = fs::current_path() / "hook" / "wrappers" / "dxgi_swapchain_wrap_present.cpp";
    ASSERT_TRUE(fs::exists(wrapPresent));
    const std::string present = ce::test_source::ReadFile(wrapPresent);
    ASSERT_FALSE(present.empty());
    EXPECT_NE(present.find("ShouldDelegateDX12PresentToDetourHook(&delegationOverlayModule, "
                           "m_StreamlineRuntimeNonRetaining,"),
              std::string::npos);
    // ...and the delegation is also refused when a present interposer owns this object's Present,
    // because the detour is then a view of the interposer's private chain, not of this swapchain.
    EXPECT_NE(present.find("m_PresentInvisibleToDetourHook"), std::string::npos);
    EXPECT_NE(present.find("MaybeInvokePostSLOverlayRenderFromWrappedRuntimePresent"), std::string::npos);
    // The wrapper feeds the Streamline present-stall detector in leave-entry mode (DetourPresent
    // never runs there), otherwise slDLSSGSetOptions falsely dumps "Present STALLED".
    EXPECT_NE(present.find("g_PresentCallCounter.fetch_add(1"), std::string::npos);

    const fs::path wrapInternal = fs::current_path() / "hook" / "wrappers" / "dxgi_swapchain_wrap_internal.h";
    ASSERT_TRUE(fs::exists(wrapInternal));
    const std::string wrapInternalText = ce::test_source::ReadFile(wrapInternal);
    ASSERT_FALSE(wrapInternalText.empty());
    EXPECT_NE(wrapInternalText.find("streamlineRuntimeNonRetainingWrapper"), std::string::npos);

    const fs::path routingSource = fs::current_path() / "hook" / "present" / "dxgi_shared_present_routing.cpp";
    ASSERT_TRUE(fs::exists(routingSource));
    const std::string routing = ce::test_source::ReadFile(routingSource);
    ASSERT_FALSE(routing.empty());
    EXPECT_NE(routing.find("void MaybeInvokePostSLOverlayRenderFromWrappedRuntimePresent"), std::string::npos);
    EXPECT_NE(routing.find("ShouldInvokePostSLCallbackForConfirmedStandaloneStreamlinePresentOnNormalRoute"),
              std::string::npos);
    // The unconfirmed startup family must also fire the callback in wrapper mode: ProcessFrame
    // suppresses its own pre-SL draw while PostSL is pending/active-but-unconfirmed, so without
    // this arm the first healthy submit never happens and PostSL can never confirm (session
    // 20260812_040330: CE overlay vanished for the whole DLSS FG session).
    EXPECT_NE(routing.find("postSLSyntheticStartupActivationPending"), std::string::npos);
    EXPECT_NE(routing.find("HookIsPostSLOverlayActiveButUnconfirmed()"), std::string::npos);
}

TEST(DXGISharedSourceTest, DeepForeignPresentViewPreservesRealDX12SwapchainIdentity) {
    namespace fs = std::filesystem;
    const std::string create = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_create.cpp");
    ASSERT_FALSE(create.empty());
    const size_t policyCall = create.find("ShouldPreserveDX12SwapchainIdentityForForeignChain(pDevice,");
    ASSERT_NE(policyCall, std::string::npos);
    EXPECT_NE(create.find("Preserving real DX12 swapchain identity", policyCall), std::string::npos);
    const size_t legacyCreate = create.find("DetourCreateSwapChainGlobal(");
    const size_t legacyInvisibleBypass =
        create.find("ShouldBypassInvisibleWindowCreateSwapchainSideEffects(", legacyCreate);
    const size_t legacyPresentRefresh = create.find("RefreshPresentHooksForRealSwapchain(", legacyCreate);
    ASSERT_NE(legacyCreate, std::string::npos);
    ASSERT_NE(legacyInvisibleBypass, std::string::npos);
    ASSERT_NE(legacyPresentRefresh, std::string::npos);
    EXPECT_LT(legacyInvisibleBypass, legacyPresentRefresh)
        << "legacy hidden-window creates must skip global wrapping side effects too";

    const std::string factory = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "wrappers" / "dxgi_factory_wrap.cpp");
    ASSERT_FALSE(factory.empty());
    const size_t assign = factory.find("void AssignCreatedSwapchain(");
    ASSERT_NE(assign, std::string::npos);
    const size_t preserve = factory.find(
        "ShouldPreserveDX12SwapchainIdentityBelowForeignPresentChain(", assign);
    const size_t invisiblePreserve = factory.find(
        "ShouldPreserveInvisibleDX12SwapchainIdentityWithForeignOverlay(", assign);
    const size_t retainingWrap = factory.find("new CWrapDXGISwapChain(pReal, pDevice)", assign);
    ASSERT_NE(preserve, std::string::npos);
    ASSERT_NE(invisiblePreserve, std::string::npos);
    ASSERT_NE(retainingWrap, std::string::npos);
    EXPECT_LT(invisiblePreserve, retainingWrap)
        << "an invisible DX12 chain with a foreign overlay must never gain a retaining proxy";
    EXPECT_LT(preserve, retainingWrap)
        << "the factory wrapper must return the real object before any retaining wrapper is constructed";
}

TEST(DXGISharedSourceTest, InternalD3D11ProbeCannotEnterDX12SwapchainWrapping) {
    namespace fs = std::filesystem;
    const std::string dx11 =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d11" / "dx11_hook.cpp");
    ASSERT_FALSE(dx11.empty());
    EXPECT_NE(dx11.find("ScopedInternalDXGISwapchainProbe probeScope"), std::string::npos);

    const std::string create = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_create.cpp");
    ASSERT_FALSE(create.empty());
    const size_t bypass = create.find("if (DX12_IsInternalDXGISwapchainProbe())");
    const size_t wrapper = create.find("new CWrapDXGISwapChain(*ppSwapChain, pDevice)");
    ASSERT_NE(bypass, std::string::npos);
    ASSERT_NE(wrapper, std::string::npos);
    EXPECT_LT(bypass, wrapper);
    EXPECT_NE(create.find("return dx12_hook_oCreateSwapChainGlobal", bypass), std::string::npos);

    const std::string process = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "d3d12" / "dx12_hook_process.cpp");
    ASSERT_FALSE(process.empty());
    EXPECT_NE(process.find("PublishD3D12UseFromPresentedSwapchain(pSwapChain)"), std::string::npos);
    EXPECT_NE(process.find("MarkD3D12DeviceCreated(\"presented swapchain\")"), std::string::npos)
        << "a confirmed D3D12 Present must suppress HookThread's DLL-only D3D11 fallback before RTSS can "
           "trigger a cross-API probe";
}

// A large Present gap makes a startup Present a top-level bootstrap candidate only until PostSL is confirmed. Between
// confirmation and the end of settling the candidate route refuses it (ShouldUseStreamlineStartupTopLevelCandidate)
// and the standalone route does not take it yet, so it must stay synthetic or no route draws on it (20261215_154927).
TEST(DXGISharedTest, EveryConfirmedPostSLStreamlinePresentHasADrawingRouteAfterALargeGap) {
    for (int bits = 0; bits < 64; ++bits) {
        const auto bit = [bits](int index) { return ((bits >> index) & 1) != 0; };
        const bool settling = bit(0), handoff = bit(1), owned = bit(2), gap = bit(3), presentThread = bit(4);
        const bool consumed = bit(5);
        const bool synthetic = DXGIShared::ShouldTreatStreamlinePresentAsSyntheticReentrant(
            true, true, true, true, settling, handoff, owned, gap, presentThread, consumed);
        const bool standalone =
            DXGIShared::ShouldInvokePostSLCallbackForConfirmedStandaloneStreamlinePresentOnNormalRoute(
                false, true, true, true, true, settling, owned, synthetic);
        EXPECT_NE(synthetic, standalone) << "settling=" << settling << " handoff=" << handoff << " owned=" << owned
                                         << " gap=" << gap << " presentThread=" << presentThread
                                         << " consumed=" << consumed;
    }
}

// The D3D12 pre-third-party capture's wiring in the hook sources (split from test_dx12_pre_third_party_capture.cpp
// to stay under the 800-line ceiling): the detour, the gate, the destruction callback and the present site call the
// tracking module the way its own tests assume.
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "source_fragment_reader.h"

namespace {

size_t CountOccurrences(const std::string& haystack, const std::string& needle) {
    if (needle.empty())
        return 0;
    size_t count = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
        ++count;
    return count;
}

std::string ReadHookSource(const char* name) {
    namespace fs = std::filesystem;
    return ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / name);
}

}  // namespace

TEST(PreThirdPartyCaptureWiringTest, TheEclDetourAsksBeforeForwardingTheOverlaySubmission) {
    const std::string ecl = ReadHookSource("dx12_hook_ecl.cpp");
    ASSERT_FALSE(ecl.empty());
    // FSR with a present callback forwards every submission transparently: it asks there first, while the
    // exclusion is configured (FlowThirdPartyCaptureFG.FSRWithAPresentCallback*).
    const size_t transparent = ecl.find("if (ce::dx12_pre_third_party_capture::ExclusionConfigured()) {");
    ASSERT_NE(transparent, std::string::npos);
    const size_t transparentAsk = ecl.find("MaybeCaptureBeforeThirdPartyOverlayECL(", transparent);
    const size_t transparentForward = ecl.find("ce::dx12_ecl_forward::TransparentNativeFSRCallback(pThis", transparent);
    ASSERT_NE(transparentAsk, std::string::npos);
    ASSERT_NE(transparentForward, std::string::npos);
    EXPECT_LT(transparentAsk, transparentForward);
    const size_t ask = ecl.find("MaybeCaptureBeforeThirdPartyOverlayECL(", transparentForward);
    ASSERT_NE(ask, std::string::npos);
    // It must carry the detour's own return address and what the detour already proved about the
    // caller, and it must run before the forward whose submission draws the overlay.
    const size_t forward = ecl.find("original(pThis, NumCommandLists, ppCommandLists);", ask);
    ASSERT_NE(forward, std::string::npos);
    const std::string call = ecl.substr(ask, forward - ask);
    EXPECT_NE(call.find("CE_RETURN_ADDRESS()"), std::string::npos);
    EXPECT_NE(call.find("callerFromThirdPartyOverlay"), std::string::npos);
    EXPECT_NE(call.find("original,"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, AbsentAConfigurationBothVariantsKeepTheirPublishedDefault) {
    const std::string observer = ReadHookSource("dx12_hook_observer.cpp");
    ASSERT_FALSE(observer.empty());
    // A value-initialized OverlayConfig would request the exclusion by accident, so the
    // no-shared-memory default has to be spelled out.
    const size_t begin = observer.find("GetActiveDX12OverlayConfig(SharedMemoryLayout* shm)");
    ASSERT_NE(begin, std::string::npos);
    const size_t end = observer.find("\n}\n", begin);
    ASSERT_NE(end, std::string::npos);
    const std::string body = observer.substr(begin, end - begin);
    EXPECT_NE(body.find("cfg.captureIncludeThirdPartyOverlays = true;"), std::string::npos);
    EXPECT_NE(body.find("cfg.screenshotIncludeThirdPartyOverlays = true;"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheDetourStopsOnOneRelaxedLoadBeforeAnyConfigurationRead) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    const size_t trigger = source.find("void MaybeCaptureBeforeThirdPartyOverlayECL(");
    ASSERT_NE(trigger, std::string::npos);
    const size_t fastPath = source.find("if (!g_ExclusionConfigured.load(std::memory_order_relaxed))", trigger);
    ASSERT_NE(fastPath, std::string::npos);
    // The latch is read before shared memory, the pending screenshot request and the configuration,
    // so a status-quo process (both flags `true`) never touches any of them.
    const size_t sharedMem = source.find("GetSharedMem()", trigger);
    ASSERT_NE(sharedMem, std::string::npos);
    EXPECT_LT(fastPath, sharedMem);
    EXPECT_LT(fastPath, source.find("GetPendingScreenshotRequestId(", trigger));
    EXPECT_LT(fastPath, source.find("GetActiveDX12OverlayConfig(", trigger));
    // Published once per frame from the one place that reads OverlayConfig.
    const std::string session = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    ASSERT_FALSE(session.empty());
    const size_t publish = session.find("NoteExclusionConfigured(");
    ASSERT_NE(publish, std::string::npos);
    EXPECT_LT(session.find("captureOverlayCfg = GetActiveDX12OverlayConfig("), publish);
    EXPECT_NE(session.substr(publish, 220).find("!captureOverlayCfg.captureIncludeThirdPartyOverlays"), std::string::npos);
    EXPECT_NE(session.substr(publish, 220).find("!captureOverlayCfg.screenshotIncludeThirdPartyOverlays"),
              std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, EveryCallerClassificationIsQualified) {
    // IsThirdPartyOverlayCallerForCaptureExclusion lives in ce::overlay_compat, not in this module's
    // namespace: an unqualified call does not compile.
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    const std::string qualified = "ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(";
    const std::string bare = "IsThirdPartyOverlayCallerForCaptureExclusion(";
    EXPECT_EQ(CountOccurrences(source, bare), CountOccurrences(source, qualified));
    EXPECT_GT(CountOccurrences(source, qualified), 0u);
    // The reuse rule lives beside the classification: a non-overlay caller must evict the address.
    EXPECT_NE(source.find("NoteNonOverlayCommandListCreated(created);"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheGateAsksForTheBelowChainPresentWindowAndTheGpuHolds) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // Injection order: CE must be below a foreign chain and outside its own wrapper Present.
    EXPECT_NE(source.find("DXGIShared::IsPresentInterceptedBelowForeignChain()"), std::string::npos);
    EXPECT_NE(source.find("inputs.inWrapperPresent = IsInWrapperPresent();"), std::string::npos);
    // Present-time facts: the game's frame is already submitted and this is the presenting thread.
    EXPECT_NE(source.find("dx12_hook_g_CommandListsExecutedThisFrame.load(std::memory_order_relaxed) > 0"),
              std::string::npos);
    // A frame generation runtime's presenter thread submits and presents its own outputs.
    EXPECT_NE(source.find("t_submissionsSincePresent > 0;"), std::string::npos);
    EXPECT_NE(source.find("inputs.onPresentThread = g_tracking.MatchesPresentingThread(GetCurrentThreadId());"),
              std::string::npos);
    // Present-site GPU safety holds and the runtime-owned final-output routes. The overlay's own
    // separate-work latch decides which route draws CE's overlay, not whether a capture copy may run.
    EXPECT_NE(source.find("inputs.separateGpuWorkBlocked = ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup();"),
              std::string::npos);
    EXPECT_EQ(source.find("ShouldSkipSeparateOverlayGpuWorkForCurrentSwapchain("), std::string::npos);
    EXPECT_NE(source.find("g_FocusLossBackbufferWorkHeld.load(std::memory_order_relaxed)"), std::string::npos);
    EXPECT_NE(source.find("DX12_ShouldUseStreamlineFinalOutputCapture()"), std::string::npos);
    EXPECT_NE(source.find("DX12_IsNativeFSRInternalNoCallbackCompositionActive()"), std::string::npos);
    EXPECT_NE(source.find("DX12_IsFFXComposingFrameOwnedByTopmost()"), std::string::npos);
    // The focus-loss latch is published where the Present site decides the hold.
    const std::string session = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    const size_t hold = session.find("holdFocusLossBackbufferWork = pendingFocusLossBackbufferWorkHold ||");
    ASSERT_NE(hold, std::string::npos);
    EXPECT_NE(session.find("NoteFocusLossBackbufferWorkHeld(holdFocusLossBackbufferWork);", hold), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheActiveChainIsWatchedForDestructionBeforeAnyReference) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // A destruction callback, not a probe: DXGI tells this module when the chain is gone. The handle
    // has to be the real IID_ID3DDestructionNotifier that d3dcommon.h declares
    // ({A06EB39A-50DA-425B-8C31-4EECD6C270F3}) - any other value fails the QueryInterface and the
    // exclusion is silently withheld forever.
    const std::string notifierGuid =
        "0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}";
    const size_t guid = source.find(notifierGuid);
    ASSERT_NE(guid, std::string::npos) << "kDestructionNotifierGuid must be IID_ID3DDestructionNotifier";
    EXPECT_EQ(source.find("0xa05c8c18"), std::string::npos)
        << "the placeholder IID is not ID3DDestructionNotifier: the callback would never register";
    EXPECT_NE(source.find("RegisterDestructionCallback", guid), std::string::npos);
    const size_t watch = source.find("if (g_tracking.NoteActiveSwapChain(swapChain, queue, GetCurrentThreadId())) {");
    ASSERT_NE(watch, std::string::npos);
    // Registered once per chain, from the note that saw it for the first time.
    EXPECT_NE(source.find("WatchActiveSwapChainDestruction(swapChain);", watch), std::string::npos);
    // Only a watched chain may be AddRef'd, and only through the tracking state's helper.
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    EXPECT_NE(tracking.find("if (!watchRegistered_ || !IsActiveOutputQueueLocked(queue))"), std::string::npos);
    EXPECT_NE(tracking.find("swapChain->AddRef();"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheDestructionCallbackIsUnregisteredBeforeTheRecordGoes) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // The registered handle is kept, or it could never be removed again.
    EXPECT_NE(source.find("g_tracking.MarkActiveSwapChainWatched(swapChain, static_cast<uint32_t>(cookie));"),
              std::string::npos);

    // The remover takes the cookie out of the state and only then touches DXGI: the QueryInterface,
    // the unregister and the Release must run with no tracking lock held, or a re-entrant DXGI drop
    // deadlocks the Present thread.
    const size_t remover = source.find("void UnregisterActiveSwapChainWitness() {");
    ASSERT_NE(remover, std::string::npos);
    const size_t removerEnd = source.find("\n}\n", remover);
    ASSERT_NE(removerEnd, std::string::npos);
    const std::string body = source.substr(remover, removerEnd - remover);
    EXPECT_NE(body.find("g_tracking.TakeDestructionCookie(chain, &cookie)"), std::string::npos);
    EXPECT_NE(body.find("notifier->UnregisterDestructionCallback(cookie);"), std::string::npos);
    EXPECT_NE(body.find("notifier->Release();"), std::string::npos);
    EXPECT_EQ(body.find("lock_guard"), std::string::npos);
    EXPECT_EQ(body.find("g_tracking.mutex_"), std::string::npos);

    // A caller-driven clear (a resize) and the hook's own shutdown unregister; the destruction
    // callback itself passes the chain's identity and must only ever clear the record.
    const size_t clear = source.find("void ClearActiveSwapChain(IDXGISwapChain* swapChain) {");
    ASSERT_NE(clear, std::string::npos);
    const size_t unregisterInClear = source.find("UnregisterActiveSwapChainWitness();", clear);
    const size_t clearCall = source.find("g_tracking.ClearActiveSwapChain(swapChain)", clear);
    ASSERT_NE(unregisterInClear, std::string::npos);
    ASSERT_NE(clearCall, std::string::npos);
    EXPECT_LT(unregisterInClear, clearCall);
    const size_t shutdown = source.find("void Shutdown() {");
    ASSERT_NE(shutdown, std::string::npos);
    EXPECT_NE(source.find("UnregisterActiveSwapChainWitness();", shutdown), std::string::npos);
    // Never from the callback: that chain is being destroyed and must not be queried again.
    const size_t callback = source.find("void WINAPI OnActiveSwapChainDestroyed(void* context) {");
    ASSERT_NE(callback, std::string::npos);
    const size_t callbackEnd = source.find("\n}\n", callback);
    ASSERT_NE(callbackEnd, std::string::npos);
    const std::string callbackBody = source.substr(callback, callbackEnd - callback);
    EXPECT_EQ(callbackBody.find("UnregisterActiveSwapChainWitness"), std::string::npos);
    EXPECT_NE(callbackBody.find("ClearActiveSwapChain(static_cast<IDXGISwapChain*>(context));"),
              std::string::npos);
    // A device boundary cannot prove the chain is alive, so it drops the record without unregistering.
    const size_t deviceClear = source.find("void ClearDeviceState() {");
    ASSERT_NE(deviceClear, std::string::npos);
    const size_t deviceClearEnd = source.find("\n}\n", deviceClear);
    ASSERT_NE(deviceClearEnd, std::string::npos);
    EXPECT_EQ(source.substr(deviceClear, deviceClearEnd - deviceClear)
                  .find("UnregisterActiveSwapChainWitness"),
              std::string::npos);

    // The shutdown path the hook actually runs is the one that unregisters.
    const std::string hookMain = ReadHookSource("dx12_hook_main.cpp");
    ASSERT_FALSE(hookMain.empty());
    const size_t hookShutdown = hookMain.find("void DX12Hook::Shutdown() {");
    ASSERT_NE(hookShutdown, std::string::npos);
    EXPECT_NE(hookMain.find("ce::dx12_pre_third_party_capture::Shutdown();", hookShutdown), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheGateFailsClosedOnAnUnknownPresentThread) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // The thread comes from the recorded connection and an unknown one never matches: the
    // `presentThread == 0 ||` form let every thread through whenever the Present thread was unknown.
    EXPECT_NE(source.find("inputs.onPresentThread = g_tracking.MatchesPresentingThread(GetCurrentThreadId());"),
              std::string::npos);
    EXPECT_EQ(source.find("presentThread == 0 ||"), std::string::npos);
    EXPECT_EQ(source.find("DX12_GetGamePresentThreadId()"), std::string::npos)
        << "the recorded connection's Present thread is unconditional; the Present-site provenance only "
           "exists for an application source Present";
    // Recorded on every Present, not only when the identity changed.
    const size_t note = source.find("void NoteActiveSwapChain(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue) {");
    ASSERT_NE(note, std::string::npos);
    EXPECT_NE(source.find("g_tracking.NoteActiveSwapChain(swapChain, queue, GetCurrentThreadId())", note),
              std::string::npos);
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    EXPECT_NE(tracking.find("return currentThreadId != 0 && ((presentThread_ != 0 && currentThreadId == presentThread_) ||"),
              std::string::npos);
    EXPECT_NE(tracking.find("(previousPresentThread_ != 0 && currentThreadId == previousPresentThread_));"),
              std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, BothCleanCopiesWaitForCEsOverlayAndOnlyAFailedScreenshotHoldIsDiagnosed) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // A recorded clean copy waits for CE's overlay pass (FlowThirdPartyCapture.CEsOwnOverlay*): with
    // capture_include_overlay it is taken held, never published bare (20261202_092925).
    const size_t videoHold = source.find("? DX12CaptureHandoff::kHoldForOwnOverlay");
    ASSERT_NE(videoHold, std::string::npos);
    EXPECT_NE(source.rfind("cfg.captureIncludeOverlay)", videoHold), std::string::npos);
    EXPECT_EQ(source.find("capture_include_overlay is not applied"), std::string::npos);
    // So does a screenshot's, in a render-target copy read back after the overlay pass
    // (FlowThirdPartyCapture.AScreenshot*); only a hold that failed takes the bare readback.
    const size_t shotBranch = source.find("if (plan.triggerScreenshot) {");
    ASSERT_NE(shotBranch, std::string::npos);
    const size_t eligible = source.find(
        "SUCCEEDED(swapChain->GetDesc(&desc)) && DXGIShared::ReportPresentedColor(shm, swapChain, desc);", shotBranch);
    ASSERT_NE(eligible, std::string::npos);
    const size_t hold = source.find("ShouldHoldCleanFrameForOwnOverlay(cfg.showOverlay,", eligible);
    ASSERT_NE(hold, std::string::npos);
    EXPECT_NE(source.find("cfg.screenshotIncludeOverlay) &&", hold), std::string::npos);
    EXPECT_NE(source.find("DX12_HoldScreenshotForOwnOverlay(swapChain, shm, pendingScreenshotRequestId, queue,", hold),
              std::string::npos);
    EXPECT_NE(source.find("if (!screenshotHeld)\n                CaptureRequestedDX12Screenshot(", hold),
              std::string::npos);
    // The operator is told once per chain when CE's overlay could not be held for a screenshot.
    const size_t log = source.find("void LogScreenshotOverlaySuperseded(");
    ASSERT_NE(log, std::string::npos);
    const size_t logEnd = source.find("\n}\n", log);
    ASSERT_NE(logEnd, std::string::npos);
    const std::string body = source.substr(log, logEnd - log);
    EXPECT_NE(body.find("if (!cfg.showOverlay)"), std::string::npos)
        << "without the overlay on screen the configuration is exactly what was asked for";
    EXPECT_NE(body.find("cfg.screenshotIncludeOverlay"), std::string::npos);
    EXPECT_EQ(body.find("cfg.captureIncludeOverlay"), std::string::npos);
    EXPECT_EQ(CountOccurrences(body, "static ce::log_meter::ChangeGate gate;"), 1u) << "rate-limited";
    EXPECT_NE(body.find("ce::log_meter::SuppressedNote(verdict.suppressed).c_str()"), std::string::npos);
    // Called where the copy is actually taken, so it never reports a shot that was not captured.
    const size_t call = source.find(
        "LogScreenshotOverlaySuperseded(swapChain, cfg, plan.triggerScreenshot && screenshotEligible && !screenshotHeld);");
    ASSERT_NE(call, std::string::npos);
    const std::string heldShot = ReadHookSource("dx12_held_screenshot.cpp");
    const size_t holdFn = heldShot.find("bool DX12_HoldScreenshotForOwnOverlay(");
    ASSERT_NE(holdFn, std::string::npos);
    const size_t holdGate = heldShot.find("DXGIShared::ReportPresentedColor(shm, swapChain, presented)", holdFn);
    ASSERT_NE(holdGate, std::string::npos);
    EXPECT_LT(holdGate, heldShot.find("CopyIntoHolder(", holdFn));
    const size_t screenshot = source.find("g_tracking.NoteScreenshotCaptured(pendingScreenshotRequestId);");
    ASSERT_NE(screenshot, std::string::npos);
    EXPECT_LT(screenshot, call);
}

TEST(PreThirdPartyCaptureWiringTest, AFrameWithoutAThirdPartyOverlayStillCapturesCEsOwnOverlay) {
    // capture_include_overlay with the third-party exclusion on: CE's own overlay is part of the
    // recording whenever no third-party overlay ran, and drawn onto the held clean copy when one did.
    const std::string drawCapture = ReadHookSource("dx12_hook_process_session_draw_capture.cpp");
    ASSERT_FALSE(drawCapture.empty());
    const size_t thirdParty = drawCapture.find("const bool thirdPartyCapturedThisFrame = "
                                               "thirdPartyFrameState.preThirdPartyVideoCaptured;");
    ASSERT_NE(thirdParty, std::string::npos);
    const size_t run = drawCapture.find("if (captureAfterOverlay || overlayFreeCaptureMissedByDraw) {", thirdParty);
    ASSERT_NE(run, std::string::npos);
    // The overlay-included copy runs only while no pre-third-party copy owns the frame.
    const size_t guard = drawCapture.find("if (!thirdPartyCapturedThisFrame) {", run);
    ASSERT_NE(guard, std::string::npos);
    EXPECT_LT(run, guard);
    EXPECT_NE(drawCapture.find("PublishDX12CapturedFrame(", guard), std::string::npos);
    // The capture decision itself never consults the third-party state: captureBeforeOverlay and
    // captureAfterOverlay stay independent of it, so a frame no overlay drew is never suppressed.
    const std::string stage4 = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    ASSERT_FALSE(stage4.empty());
    const size_t decision = stage4.find("captureAfterOverlay = processCapture && recording && captureWantsOverlay");
    ASSERT_NE(decision, std::string::npos);
    const size_t decisionEnd = stage4.find("delayOverlayRenderAfterSyncInit = false;", decision);
    ASSERT_NE(decisionEnd, std::string::npos);
    EXPECT_EQ(stage4.substr(decision, decisionEnd - decision).find("thirdParty"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheActiveOutputMatchesOnlyTheRecordedQueue) {
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    // Neither the application's original queue nor the current game queue may stand in for the
    // connection ProcessFrame saw presenting.
    EXPECT_NE(tracking.find("return queue && swapChain_ && queue == queue_;"), std::string::npos);
    EXPECT_EQ(tracking.find("originalGameQueue"), std::string::npos);
    EXPECT_EQ(tracking.find("currentGameQueue"), std::string::npos);
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    EXPECT_EQ(source.find("dx12_hook_g_OriginalGameQueue"), std::string::npos);
    EXPECT_NE(source.find("g_tracking.AcquireActiveSwapChainForQueue<IDXGISwapChain>(queue)"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, ThePresentSiteConsumesOnceAndTheExitCoversEarlyReturns) {
    const std::string session = ReadHookSource("dx12_hook_process_session.cpp");
    ASSERT_FALSE(session.empty());
    // Consumed where the presenting output is resolved, and cleared again on every exit path.
    EXPECT_NE(session.find("ConsumeFrameCaptureStateForPresent()"), std::string::npos);
    EXPECT_NE(session.find("ResetFrameCaptureStateForPresent();"), std::string::npos);
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    EXPECT_NE(source.find("return g_tracking.ConsumeFrameState();"), std::string::npos);
}

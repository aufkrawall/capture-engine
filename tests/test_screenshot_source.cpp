#include <gtest/gtest.h>

#include "captureengine/media/screenshot_fallback.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string ReadScreenshotSource(const char* name = "screenshot.cpp") {
    const std::filesystem::path source = std::filesystem::current_path() / "captureengine" / "media" / name;
    std::ifstream file(source, std::ios::binary);
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

}  // namespace

TEST(ScreenshotSourceTest, HandoverPreventsDesktopFallbackBeforeAndDuringReadback) {
    SessionSource session;
    const SourceClaim game = session.Begin(100);
    auto read = [&] { return session.Get(); };
    int captures = 0;
    auto capture = [&] {
        ++captures;
        return true;
    };
    using ce::screenshot::CaptureDesktopFallback;
    EXPECT_TRUE(CaptureDesktopFallback(game, read, capture));
    EXPECT_FALSE(CaptureDesktopFallback(game, read, [&] {
        session.Begin(200);
        return capture();
    }));
    EXPECT_FALSE(CaptureDesktopFallback(game, read, capture));
    session.Begin(100);
    EXPECT_FALSE(CaptureDesktopFallback(game, read, capture)) << "the same PID has a different attachment";
    session.Release(100);
    EXPECT_FALSE(CaptureDesktopFallback(game, read, capture));
    EXPECT_EQ(captures, 2);
    EXPECT_TRUE(CaptureDesktopFallback({}, read, capture)) << "a desktop request needs no hook";
    EXPECT_EQ(captures, 3);
}

TEST(ScreenshotSourceTest, WgcReadbackUsesTheTextureOwningDevice) {
    const std::string source = ReadScreenshotSource("screenshot_wgc.cpp");
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool CaptureD3D11Texture(ID3D11Texture2D* texture");
    const size_t functionEnd = source.find("bool TryWgcScreenshot(", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    const size_t getDevice = body.find("texture->GetDevice(textureDevice.addressof())");
    const size_t getContext = body.find("textureDevice->GetImmediateContext(textureContext.addressof())");
    const size_t createStaging = body.find("textureDevice->CreateTexture2D");
    const size_t queryMutex = body.find("texture->QueryInterface(IID_PPV_ARGS(&keyedMutex.mutex))");
    const size_t acquireMutex = body.find("keyedMutex.mutex->AcquireSync(1, 1000)");
    const size_t copyResource = body.find("textureContext->CopyResource(staging.get(), texture)");
    const size_t mapStaging = body.find("textureContext->Map(staging.get()");
    const size_t releaseMutex = body.find("mutex->ReleaseSync(0)");
    ASSERT_NE(getDevice, std::string::npos);
    ASSERT_NE(getContext, std::string::npos);
    ASSERT_NE(createStaging, std::string::npos);
    ASSERT_NE(queryMutex, std::string::npos);
    ASSERT_NE(acquireMutex, std::string::npos);
    ASSERT_NE(copyResource, std::string::npos);
    ASSERT_NE(mapStaging, std::string::npos);
    ASSERT_NE(releaseMutex, std::string::npos);
    EXPECT_LT(queryMutex, acquireMutex);
    EXPECT_LT(acquireMutex, copyResource);
    EXPECT_LT(getDevice, createStaging);
    EXPECT_LT(getContext, copyResource);
    EXPECT_LT(copyResource, mapStaging);
    EXPECT_EQ(body.find("ID3D11Device* device"), std::string::npos);
    EXPECT_EQ(body.find("ID3D11DeviceContext* context"), std::string::npos);
}

TEST(ScreenshotSourceTest, DesktopScreenshotSkipsAnIdleInjectServiceWithoutWaiting) {
    const std::string source = ReadScreenshotSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool TryHookScreenshot(");
    const size_t functionEnd = source.find("float QuerySdrWhiteNits(", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    const size_t sourcePid = body.find("sharedMemory->ReadSourcePresentation()");
    const size_t idleCheck = body.find("if (sourcePid == 0)", sourcePid);
    const size_t requestPublish = body.find("PostScreenshotRequest(requestId, sourcePid,", idleCheck);
    const size_t wait = body.find("WaitForMultipleObjects", requestPublish);
    ASSERT_NE(sourcePid, std::string::npos);
    ASSERT_NE(idleCheck, std::string::npos);
    ASSERT_NE(requestPublish, std::string::npos);
    ASSERT_NE(wait, std::string::npos);
    EXPECT_LT(idleCheck, requestPublish);
    EXPECT_LT(requestPublish, wait);
}

TEST(ScreenshotSourceTest, DesktopScreenshotSkipsDeadInjectedSourceWithoutWaiting) {
    // After the injected game exits, sourcePid stays stale because the hook
    // dies with its process. The host must detect that before publishing a
    // request; otherwise the desktop fallback blocks for the full hook
    // timeout on an event no one will ever signal.
    const std::string source = ReadScreenshotSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool TryHookScreenshot(");
    const size_t functionEnd = source.find("float QuerySdrWhiteNits(", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    const size_t sourcePid = body.find("sharedMemory->ReadSourcePresentation()");
    const size_t idleCheck = body.find("if (sourcePid == 0)", sourcePid);
    const size_t livenessCheck = body.find("IsSourceProcessAlive(sourcePid)", idleCheck);
    const size_t deadSourceReset = body.find("ResetScreenshotRequestState(sharedMemory)", livenessCheck);
    const size_t requestPublish = body.find("PostScreenshotRequest(requestId, sourcePid,", deadSourceReset);
    const size_t sourceCancel = body.find("CancelPendingScreenshotIfNotFor(", requestPublish);
    const size_t wait = body.find("WaitForMultipleObjects", sourceCancel);
    const size_t completedCheck = body.find("screenshotCompletedRequestId.load(std::memory_order_acquire) == requestId",
                                            wait);
    ASSERT_NE(sourcePid, std::string::npos);
    ASSERT_NE(idleCheck, std::string::npos);
    ASSERT_NE(livenessCheck, std::string::npos);
    ASSERT_NE(deadSourceReset, std::string::npos);
    ASSERT_NE(requestPublish, std::string::npos);
    ASSERT_NE(sourceCancel, std::string::npos);
    ASSERT_NE(wait, std::string::npos);
    ASSERT_NE(completedCheck, std::string::npos);
    EXPECT_LT(idleCheck, livenessCheck);
    EXPECT_LT(livenessCheck, deadSourceReset);
    EXPECT_LT(deadSourceReset, requestPublish);
    EXPECT_LT(requestPublish, sourceCancel);
    EXPECT_LT(sourceCancel, wait);
    EXPECT_LT(wait, completedCheck);
    EXPECT_EQ(body.find("sliceMs"), std::string::npos) << "wait must be event-driven, not 100 ms polled";
    EXPECT_EQ(body.find("waitResult == WAIT_OBJECT_0 &&"), std::string::npos)
        << "must trust authoritative screenshotCompletedRequestId even if the wait ended via exit or deadline";
}

TEST(ScreenshotSourceTest, SourceLivenessHelperOnlyTreatsProvenDeadProcessesAsDead) {
    const std::string source = ReadScreenshotSource();
    ASSERT_FALSE(source.empty());

    const size_t helper = source.find("bool IsSourceProcessAlive(uint32_t processId)");
    const size_t helperEnd = source.find("bool TryHookScreenshot(", helper);
    ASSERT_NE(helper, std::string::npos);
    ASSERT_NE(helperEnd, std::string::npos);
    const std::string body = source.substr(helper, helperEnd - helper);

    EXPECT_NE(body.find("OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION"), std::string::npos);
    EXPECT_NE(body.find("GetExitCodeProcess"), std::string::npos);
    EXPECT_NE(body.find("STILL_ACTIVE"), std::string::npos);
    // Protected sources may deny even the limited query; only a positive dead
    // result may skip the hook request.
    EXPECT_NE(body.find("ERROR_ACCESS_DENIED"), std::string::npos);
}

TEST(ScreenshotSourceTest, FailedHookRequestLeavesCleanProtocolState) {
    // A request that times out or fails must not leave a stale Pending/Writing
    // status behind: it would make the next screenshot of a freshly injected
    // game skip the hook path and capture the desktop instead.
    const std::string source = ReadScreenshotSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool TryHookScreenshot(");
    const size_t functionEnd = source.find("float QuerySdrWhiteNits(", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    const size_t failureLog = body.find("Hook request %llu failed");
    const size_t cleanup = body.find("CleanupHookPayload(partPath)", failureLog);
    const size_t failureReset = body.find("ResetScreenshotRequestState(sharedMemory)", cleanup);
    ASSERT_NE(failureLog, std::string::npos);
    ASSERT_NE(cleanup, std::string::npos);
    ASSERT_NE(failureReset, std::string::npos);
    EXPECT_LT(cleanup, failureReset);
}

TEST(ScreenshotSourceTest, ExplicitWgcCaptureMethodBypassesHookAndSupportsMonitorAndWindow) {
    const std::string source = ReadScreenshotSource();
    ASSERT_FALSE(source.empty());

    const size_t entry = source.find("ScreenshotResult TakeScreenshot(");
    ASSERT_NE(entry, std::string::npos);
    const std::string body = source.substr(entry);

    const size_t wgcBranch = body.find("resolvedMethod != ce::screenshot::ScreenshotCaptureMethod::Auto");
    const size_t hookCall = body.find("if (TryHookScreenshot(");
    ASSERT_NE(wgcBranch, std::string::npos);
    ASSERT_NE(hookCall, std::string::npos);
    EXPECT_LT(wgcBranch, hookCall) << "explicit WGC modes must bypass TryHookScreenshot";
    const std::string capture = ReadScreenshotSource("screenshot_wgc.cpp");
    EXPECT_NE(capture.find("wgc.InitForWindow(device, targetWindow)"), std::string::npos);
    EXPECT_NE(capture.find("wgc.InitForMonitor(device, targetMonitor)"), std::string::npos);
}

// The hook of an HDR game that did not deliver leaves the game on the screen. Its picture used to be judged by how
// bright the frame was, so a dark scene was calibrated as the SDR desktop. Both explicit WGC and automatic fallback now
// resolve HDR calibration from the captured window/monitor owner and validate it across the capture.
TEST(ScreenshotSourceTest, TheDesktopFallbackOfAutoAlsoKnowsTheHdrGame) {
    const std::string source = ReadScreenshotSource();
    const size_t fallback = source.find("Desktop display is %s; using WGC readback");
    ASSERT_NE(fallback, std::string::npos);
    const size_t validated =
        source.rfind("CaptureValidatedWgcScreenshot(screenshot, taken, nullptr, fallbackMonitor, showsHdrGame)", fallback);
    ASSERT_NE(validated, std::string::npos) << "auto fallback validates the captured monitor owner across WGC readback";
    EXPECT_GT(validated, source.rfind("if (fallbackDisplay != ce::display_color::Mode::kSdr)", fallback));
    // The game may be on another display than the primary one, which was judged and captured instead.
    EXPECT_NE(source.find("fallbackMonitor = hookedGame.monitor ? hookedGame.monitor : desktopMonitor;"),
              std::string::npos);
    EXPECT_NE(source.find("TakeGdiScreenshot(screenshot, fallbackMonitor)", fallback), std::string::npos);
    EXPECT_NE(source.substr(validated, 450).find("showsHdrGame)"), std::string::npos);

    const size_t helper = source.find("bool CaptureValidatedWgcScreenshot(");
    ASSERT_NE(helper, std::string::npos);
    const std::string helperBody = source.substr(helper, source.find("\n}\n", helper) - helper);
    const size_t before = helperBody.find("const WgcTargetCalibration before = ObserveWgcTargetCalibration(");
    const size_t capture = helperBody.find("TryWgcScreenshot(screenshot, taken,");
    const size_t after = helperBody.find("const WgcTargetCalibration after =");
    ASSERT_NE(before, std::string::npos);
    ASSERT_NE(capture, std::string::npos);
    ASSERT_NE(after, std::string::npos);
    EXPECT_LT(before, capture);
    EXPECT_LT(capture, after);
    EXPECT_NE(helperBody.find("taken.colorsUnverified = true;"), std::string::npos);
    EXPECT_NE(source.find("ReadTargetWindowPresentation(*sharedMemory, pid, targetWindow);"), std::string::npos);
    EXPECT_NE(source.find("FindWindowFillingMonitor(state.monitor);"), std::string::npos);

    const std::string wgcShot = ReadScreenshotSource("screenshot_wgc.cpp");
    EXPECT_NE(wgcShot.find("const uint64_t deadline = GetTickCount64() + 2000;"), std::string::npos);
    EXPECT_NE(wgcShot.find("WaitForSingleObject(event, static_cast<DWORD>(deadline - now))"), std::string::npos);
    const std::string wgcFrame = ReadScreenshotSource("wgc_capture_frame.cpp");
    const size_t holdBack = wgcFrame.find("ShouldHoldBackWgcFrame(");
    const size_t holdBackReturn = wgcFrame.find("return false;", holdBack);
    ASSERT_NE(holdBack, std::string::npos);
    ASSERT_NE(holdBackReturn, std::string::npos);
    EXPECT_NE(wgcFrame.substr(holdBack, holdBackReturn - holdBack).find("SetEvent(frameArrivedEvent_)"),
              std::string::npos);
    // A display that is only being asked again costs no frame: it is copied and waits for the answer.
    const size_t copied = wgcFrame.find("CopyFrameToPool(");
    const size_t marked = wgcFrame.find("frame.displayUnconfirmed = displayUnconfirmed;");
    ASSERT_NE(copied, std::string::npos);
    ASSERT_NE(marked, std::string::npos);
    EXPECT_LT(copied, marked);
}

// The hook's image takes its time. By then another window can be in front, or another game attached, and a second image
// of the whole display would be one of that. Taking that one takes a moment too, so both are asked again afterwards.
TEST(ScreenshotSourceTest, ARetakeIsOneOfTheSameGame) {
    const std::string source = ReadScreenshotSource();
    const size_t retake = source.find("bool RetakeFromTheScreen(");
    ASSERT_NE(retake, std::string::npos);
    const std::string body = source.substr(retake, source.find("\n}\n", retake) - retake);
    EXPECT_NE(body.find("SourceClaim{now.pid, now.attachment} == game"), std::string::npos);
    const size_t sameGame = body.find("if (!stillTheSessions(now))");
    const size_t fills = body.find("ProcessFillsMonitor(now.pid, monitor)");
    const size_t capture =
        body.find("TryWgcScreenshot(screenshot, taken, fillsMonitor ? monitor : nullptr, fillsMonitor ? nullptr : window)");
    const size_t sameGameAfter = body.find("if (!stillTheSessions(QueryActiveInjectSource()))");
    const size_t fillsAfter = body.find("if (fillsMonitor && !ProcessFillsMonitor(game.pid, monitor))");
    for (const size_t step : {sameGame, fills, capture, sameGameAfter, fillsAfter})
        ASSERT_NE(step, std::string::npos);
    EXPECT_LT(sameGame, fills);
    EXPECT_LT(fills, capture);
    EXPECT_LT(capture, sameGameAfter);
    EXPECT_LT(sameGameAfter, fillsAfter);
    EXPECT_NE(source.find("if (RetakeFromTheScreen(hookedGame.source, hookMonitor, desktopShot, taken))"),
              std::string::npos);
}

// Windows gives no answer about a display while it switches modes. An image taken then was saved as SDR, cut off at
// white, and nothing said so.
TEST(ScreenshotSourceTest, AnImageOfADisplayNobodyKnowsIsMarked) {
    const std::string capture = ReadScreenshotSource("screenshot_wgc.cpp");
    EXPECT_NE(capture.find("source.colorsUnverified = !wgc.KnowsDisplay();"), std::string::npos);
    EXPECT_NE(capture.find("again = stale || ((source.colorsUnverified || !delivered) && attempt + 1 < kAttempts);"),
              std::string::npos);
    const std::string source = ReadScreenshotSource();
    size_t marked = 0;
    for (size_t at = source.find("taken.colorsUnverified}"); at != std::string::npos;
         at = source.find("taken.colorsUnverified}", at + 1)) {
        ++marked;
    }
    EXPECT_EQ(marked, 3u) << "every image taken with WGC says so";
}

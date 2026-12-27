#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>

#include "source_fragment_reader.h"

#include "common/crash/crash_dump_policy.h"
#include "common/crash/cpp_exception_message.h"

namespace policy = ce::crash_dump_policy;

namespace {

bool HasDumpFlag(MINIDUMP_TYPE value, MINIDUMP_TYPE flag) {
    const auto rawValue = static_cast<unsigned int>(value);
    const auto rawFlag = static_cast<unsigned int>(flag);
    return (rawValue & rawFlag) == rawFlag;
}

}  // namespace

TEST(CrashDumpPolicyTest, RichCrashDumpAddsHighValueContextWithoutFullMemory) {
    const auto flags = policy::kRichCrashDumpType;

    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithHandleData));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithThreadInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithUnloadedModules));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithIndirectlyReferencedMemory));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithProcessThreadData));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithFullMemoryInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpScanMemory));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpIgnoreInaccessibleMemory));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithFullMemory));
}

TEST(CrashDumpPolicyTest, RichFreezeDumpKeepsFreezeRelevantMetadata) {
    const auto flags = policy::kRichFreezeDumpType;

    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithHandleData));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithThreadInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithUnloadedModules));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithIndirectlyReferencedMemory));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithProcessThreadData));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithFullMemoryInfo));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithFullMemory));
}

TEST(CrashDumpPolicyTest, ArtifactArchiverKeepsRuntimeImagesAndPdbsOnly) {
    EXPECT_TRUE(policy::ShouldArchiveInstalledCrashArtifactFileName("captureengine.exe"));
    EXPECT_TRUE(policy::ShouldArchiveInstalledCrashArtifactFileName("capture_hook_x64.dll"));
    EXPECT_TRUE(policy::ShouldArchiveInstalledCrashArtifactFileName("captureengine.pdb"));
    EXPECT_TRUE(policy::ShouldArchiveInstalledCrashArtifactFileName("VK_LAYER_CE_overlay_x86.DLL"));

    EXPECT_FALSE(policy::ShouldArchiveInstalledCrashArtifactFileName("config.ini"));
    EXPECT_FALSE(policy::ShouldArchiveInstalledCrashArtifactFileName("manifest.txt"));
    EXPECT_FALSE(policy::ShouldArchiveInstalledCrashArtifactFileName("capture_hook_x64.dll.old.1234"));
    EXPECT_FALSE(policy::ShouldArchiveInstalledCrashArtifactFileName("notes.pdb.txt"));
}

TEST(CrashDumpPolicyTest, ExternalDumpMirrorSkipsSessionLocalTargets) {
    EXPECT_FALSE(policy::ShouldMirrorExternalDumpToSessionDirectory(
        R"(C:\captureengine\logs\20260413_231005\crash_foo.dmp)", R"(C:\captureengine\logs\20260413_231005)"));
    EXPECT_FALSE(policy::ShouldMirrorExternalDumpToSessionDirectory(
        R"(C:/captureengine/logs/20260413_231005/external_bar.dmp)", R"(C:\captureengine\logs\20260413_231005\)"));
    EXPECT_TRUE(policy::ShouldMirrorExternalDumpToSessionDirectory(
        R"(C:\Users\TestUser\AppData\Local\Rockstar Games\GTAV Enhanced\CrashLogs\51e9b489-70bb-4998-a4ec-254bdd858cbd.dmp)",
        R"(C:\captureengine\logs\20260413_231005)"));
    EXPECT_TRUE(
        policy::ShouldMirrorExternalDumpToSessionDirectory(nullptr, R"(C:\captureengine\logs\20260413_231005)"));
}

TEST(CrashDumpPolicyTest, ExternalDumpMirrorBuildsStableDestinationFileNames) {
    const std::string mirrored = policy::BuildMirroredExternalDumpFileName(
        R"(C:\Users\TestUser\AppData\Local\Rockstar Games\GTAV Enhanced\CrashLogs\51e9b489-70bb-4998-a4ec-254bdd858cbd.dmp)");
    EXPECT_NE(mirrored.find("external_51e9b489-70bb-4998-a4ec-254bdd858cbd_"), std::string::npos);
    EXPECT_TRUE(policy::EndsWithAsciiInsensitive(mirrored.c_str(), ".dmp"));

    EXPECT_NE(policy::BuildMirroredExternalDumpFileName(R"(C:\a\sl-sha-da40c631.dmp)"),
              policy::BuildMirroredExternalDumpFileName(R"(C:\b\sl-sha-da40c631.dmp)"));
    EXPECT_NE(policy::BuildMirroredExternalDumpFileName("crashcontext").find("external_crashcontext_"),
              std::string::npos);
    EXPECT_EQ(policy::BuildMirroredExternalDumpFileName(nullptr), "external_dump.dmp");
}

TEST(CrashDumpPolicyTest, SupplementalExternalCrashDumpBuildsStableDestinationFileNames) {
    const std::string supplemental = policy::BuildSupplementalCrashDumpFileNameFromExternalSource(
        R"(C:\Users\TestUser\AppData\Local\Rockstar Games\GTAV Enhanced\CrashLogs\103327d5-227b-4bb7-b529-7c8a38cccdbf.dmp)");
    EXPECT_NE(supplemental.find("crash_external_103327d5-227b-4bb7-b529-7c8a38cccdbf_"), std::string::npos);
    EXPECT_TRUE(policy::EndsWithAsciiInsensitive(supplemental.c_str(), ".dmp"));
    EXPECT_NE(policy::BuildSupplementalCrashDumpFileNameFromExternalSource("sl-sha-11cf43f")
                  .find("crash_external_sl-sha-11cf43f_"),
              std::string::npos);
    EXPECT_EQ(policy::BuildSupplementalCrashDumpFileNameFromExternalSource(nullptr), "crash_external_dump.dmp");
}

TEST(CrashDumpPolicyTest, InProgressDumpFileNamesAreNotFinalDmpArtifacts) {
    const std::string inProgressName = policy::BuildInProgressDumpFileName("crash_20260513_032512.dmp");

    EXPECT_EQ(inProgressName, "crash_20260513_032512.dmp.inprogress");
    EXPECT_FALSE(policy::EndsWithAsciiInsensitive(inProgressName.c_str(), ".dmp"));
    EXPECT_EQ(policy::BuildInProgressDumpFileName(nullptr), "dump.dmp.inprogress");
}

TEST(CrashDumpPolicyTest, EmptyInProgressDumpArtifactsAreStaleCleanupTargets) {
    EXPECT_TRUE(policy::IsStaleEmptyInProgressDumpArtifact("crash_external_fatal_exit.dmp.inprogress", 0));
    EXPECT_TRUE(policy::IsStaleEmptyInProgressDumpArtifact("CRASH.DMP.INPROGRESS", 0));

    EXPECT_FALSE(policy::IsStaleEmptyInProgressDumpArtifact("crash_external_fatal_exit.dmp.inprogress", 1));
    EXPECT_FALSE(policy::IsStaleEmptyInProgressDumpArtifact("crash_external_fatal_exit.dmp", 0));
    EXPECT_FALSE(policy::IsStaleEmptyInProgressDumpArtifact(nullptr, 0));
}

TEST(CrashDumpPolicyTest, ExternalDumpStormUsesStrongSignatureForTermination) {
    policy::ExternalDumpSignature signature;
    signature.processId = 1234;
    signature.dumpBaseName = "sl-sha-da40c631.dmp";
    signature.exceptionCode = 0xE06D7363;
    signature.exceptionAddress = 0x7ff600001234;
    signature.exceptionThreadId = 99;
    signature.hasExceptionInfo = true;

    EXPECT_TRUE(policy::IsStrongExternalDumpSignature(signature));
    EXPECT_NE(policy::BuildExternalDumpSignatureKey(signature).find("sl-sha-da40c631.dmp"), std::string::npos);
    EXPECT_FALSE(policy::ShouldSuppressDuplicateExternalDumpArtifacts(1, false));
    EXPECT_TRUE(policy::ShouldSuppressDuplicateExternalDumpArtifacts(2, true));
    EXPECT_TRUE(policy::ShouldTerminateAfterExternalDumpStorm(true, 3, 1000, 2000, true, false));
    EXPECT_FALSE(policy::ShouldTerminateAfterExternalDumpStorm(false, 3, 1000, 2000, true, false));
    EXPECT_FALSE(policy::ShouldTerminateAfterExternalDumpStorm(true, 3, 1000, 40000, true, false));
    EXPECT_FALSE(policy::ShouldTerminateAfterExternalDumpStorm(true, 3, 1000, 2000, false, false));
    EXPECT_FALSE(policy::ShouldTerminateAfterExternalDumpStorm(true, 3, 1000, 2000, true, true));
}

TEST(CrashDumpPolicyTest, WeakExternalDumpSignatureCanDedupButCannotTerminate) {
    policy::ExternalDumpSignature signature;
    signature.processId = 1234;
    signature.dumpBaseName = "sl-sha-da40c631.dmp";

    EXPECT_FALSE(policy::IsStrongExternalDumpSignature(signature));
    EXPECT_TRUE(policy::ShouldSuppressDuplicateExternalDumpArtifacts(5, true));
    EXPECT_FALSE(policy::ShouldTerminateAfterExternalDumpStorm(policy::IsStrongExternalDumpSignature(signature), 5, 10,
                                                               20, true, false));
}

TEST(CrashDumpPolicyTest, PreTerminationDumpCapturesOnlyCurrentProcessCrashLikeExitCodesOnce) {
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, policy::kFailFastExceptionExitCode, false));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, policy::kBreakpointExceptionExitCode, false));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, EXCEPTION_ACCESS_VIOLATION, false));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 0xC000001D, false));

    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(false, policy::kFailFastExceptionExitCode, false));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kFailFastExceptionExitCode, true));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kExternalDumpStormTerminationExitCode, false));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 0, false));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 1, false));

    // STATUS_PROCESS_IS_TERMINATING (0xC000004B) is NVIDIA's DLSS snippet
    // worker teardown race, not a crash: the game exits cleanly (code 0) and
    // the concurrent NtTerminateProcess loses the race. No dump should be
    // written, with or without an active FG runtime.
    EXPECT_FALSE(policy::IsCrashLikeProcessExitCode(policy::kProcessIsTerminatingExitCode));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kProcessIsTerminatingExitCode, false));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kProcessIsTerminatingExitCode, false, true));
}

// Session 20260924_073945: Strange Brigade quit through exit(-1) from a Steam
// callback and CE held the exit 1.7 s for a 49 MB "fatal exit" dump.
TEST(CrashDumpPolicyTest, SmallNegativeApplicationExitCodesAreNotCrashes) {
    for (const DWORD code : {0xFFFFFFFFu, 0xFFFFFFFEu, 0xFFFFFF00u, 0xFFFF0001u}) {
        EXPECT_TRUE(policy::IsSmallNegativeApplicationExitCode(code)) << std::hex << code;
        EXPECT_FALSE(policy::IsCrashLikeProcessExitCode(code)) << std::hex << code;
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, code, false)) << std::hex << code;
        EXPECT_FALSE(policy::ShouldAdoptWerDumpForTrackedProcessExit(code, false)) << std::hex << code;
        EXPECT_STREQ(policy::DescribeProcessExitCodeClass(code), "normal exit");
    }
    // Real exception/NTSTATUS exits keep their crash classification.
    EXPECT_FALSE(policy::IsSmallNegativeApplicationExitCode(EXCEPTION_ACCESS_VIOLATION));
    EXPECT_FALSE(policy::IsSmallNegativeApplicationExitCode(0xE06D7363u));
    EXPECT_TRUE(policy::IsCrashLikeProcessExitCode(0xE06D7363u));
    EXPECT_TRUE(policy::IsCrashLikeProcessExitCode(policy::kFailFastExceptionExitCode));
    EXPECT_FALSE(policy::IsSmallNegativeApplicationExitCode(0));
    // exit(-1) after an unresolved fault still dumps: the fault decides, not the code.
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 0xFFFFFFFFu, false, false,
                                                        policy::TerminationOrigin::kPrimaryModule, true));
}

TEST(CrashDumpPolicyTest, PreTerminationDumpCapturesActiveFrameGenerationRuntimeExits) {
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 0, false, true));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 1, false, true));

    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(false, 0, false, true));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 0, true, true));
    EXPECT_FALSE(
        policy::ShouldCapturePreTerminationDump(true, policy::kExternalDumpStormTerminationExitCode, false, true));
}

// Portal RTX sessions 20260901_202149 and 20260902_071853: the 64-bit
// NvRemixBridge.exe renderer ends itself with TerminateProcess(1) from its own
// image every time the game quits, and DLSS-G is still nominally active because
// quitting never turns frame generation off first. Both runs therefore produced
// a 191 MB "crash" dump for a clean exit, taking 2.5s at shutdown, while the two
// genuine crashes in the same log set (DOOM STATUS_BREAKPOINT, Witcher 3
// access violation) were caught by the crash-like exit code and never depended
// on this fallback. A live FG runtime is the normal state at exit, so it cannot
// by itself mean the exit was abnormal.
TEST(CrashDumpPolicyTest, PreTerminationDumpSkipsAnApplicationTerminatingItself) {
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 1, false, true,
                                                         policy::TerminationOrigin::kPrimaryModule));

    // Everything the fallback exists for still dumps: a request raised from a
    // loaded module - an FG runtime, a driver, an injected component - and any
    // request whose origin could not be resolved.
    EXPECT_TRUE(
        policy::ShouldCapturePreTerminationDump(true, 1, false, true, policy::TerminationOrigin::kLoadedModule));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 1, false, true, policy::TerminationOrigin::kUnknown));
}

// Portal RTX session 20260914_130052: the same quit produced both decisions.
// NvRemixBridge.exe called TerminateProcess(1) from its own image, CE's
// TerminateProcess hook resolved kPrimaryModule and correctly suppressed the
// dump - and then KERNELBASE's own implementation called NtTerminateProcess,
// where CE's second hook saw KERNELBASE as the caller, called the request a
// loaded-module one, and wrote the 183 MB dump the first hook had just refused.
// A request is attributed to the frame that made it, never to the layer
// carrying it down.
TEST(CrashDumpPolicyTest, LayeredTerminationRequestIsAttributedToItsRequester) {
    using Kind = policy::TerminationFrameKind;
    const Kind portalRtxNtTerminateProcess[] = {
        Kind::kCaptureEngine,        // HookedNtTerminateProcess
        Kind::kCaptureEngine,        // CapturePreTerminationDumpIfNeeded
        Kind::kTerminationPlumbing,  // KERNELBASE!TerminateProcess
        Kind::kPrimaryModule,        // NvRemixBridge.exe - the requester
        Kind::kTerminationPlumbing,  // ntdll thread start
    };
    size_t requesterFrame = 0;
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(portalRtxNtTerminateProcess,
                                                         std::size(portalRtxNtTerminateProcess), &requesterFrame),
              policy::TerminationOrigin::kPrimaryModule);
    EXPECT_EQ(requesterFrame, 3u);

    // The outermost hook of that same request sees the requester directly, and
    // both layers must therefore agree.
    const Kind portalRtxTerminateProcess[] = {Kind::kCaptureEngine, Kind::kPrimaryModule};
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(portalRtxTerminateProcess,
                                                         std::size(portalRtxTerminateProcess)),
              policy::TerminationOrigin::kPrimaryModule);
}

// Everything the FG fallback exists for still reaches the dump: a runtime that
// ends the process while tearing down is found behind the same plumbing.
TEST(CrashDumpPolicyTest, LayeredTerminationRequestFromALoadedModuleStillDumps) {
    using Kind = policy::TerminationFrameKind;
    const Kind frames[] = {Kind::kCaptureEngine, Kind::kTerminationPlumbing, Kind::kOtherModule,
                           Kind::kPrimaryModule};
    size_t requesterFrame = 0;
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(frames, std::size(frames), &requesterFrame),
              policy::TerminationOrigin::kLoadedModule);
    EXPECT_EQ(requesterFrame, 2u);
}

// The classifier fails open in every direction it cannot prove: an
// unattributable frame stops the walk rather than letting the search run past
// it to a module that did not make the request, a stack of nothing but carrying
// layers attributes nothing, and neither can suppress a dump.
TEST(CrashDumpPolicyTest, UnattributableTerminationRequestResolvesToUnknown) {
    using Kind = policy::TerminationFrameKind;
    const Kind opaqueFrame[] = {Kind::kCaptureEngine, Kind::kTerminationPlumbing, Kind::kUnresolved,
                                Kind::kPrimaryModule};
    size_t requesterFrame = 0;
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(opaqueFrame, std::size(opaqueFrame), &requesterFrame),
              policy::TerminationOrigin::kUnknown);
    EXPECT_EQ(requesterFrame, std::size(opaqueFrame));

    const Kind plumbingOnly[] = {Kind::kCaptureEngine, Kind::kTerminationPlumbing, Kind::kTerminationPlumbing};
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(plumbingOnly, std::size(plumbingOnly)),
              policy::TerminationOrigin::kUnknown);
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(plumbingOnly, 0), policy::TerminationOrigin::kUnknown);
    EXPECT_EQ(policy::ResolveTerminationOriginFromFrames(nullptr, 4), policy::TerminationOrigin::kUnknown);

    // kUnknown is the answer that still dumps, so an unattributable request is
    // never quietly dropped.
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 1, false, true, policy::TerminationOrigin::kUnknown));
}

// Only the modules that forward a termination request into one another count as
// plumbing. The list must stay narrow: NVIDIA's FG runtimes are loaded from the
// DriverStore under the Windows directory, and an FG runtime killing the
// process during teardown is exactly what the fallback exists to capture.
TEST(CrashDumpPolicyTest, OnlyTerminationForwardersCountAsPlumbing) {
    EXPECT_TRUE(policy::IsTerminationPlumbingModuleName("ntdll.dll"));
    EXPECT_TRUE(policy::IsTerminationPlumbingModuleName("KERNELBASE.dll"));
    EXPECT_TRUE(policy::IsTerminationPlumbingModuleName("KERNEL32.DLL"));
    EXPECT_TRUE(policy::IsTerminationPlumbingModuleName("ucrtbase.dll"));
    EXPECT_TRUE(policy::IsTerminationPlumbingModuleName("msvcrt.dll"));

    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("nvngx_dlssg.dll"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("sl.interposer.dll"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("amd_fidelityfx_dx12.dll"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("NvRemixBridge.exe"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("ntdll.dll.bak"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName("ntdll"));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName(""));
    EXPECT_FALSE(policy::IsTerminationPlumbingModuleName(nullptr));
}

// The origin only ever gates the frame-generation fallback. A crash-like exit
// code is dump-worthy on its own, wherever the request came from, so a game
// whose statically linked CRT calls abort() from inside the executable still
// produces its dump.
// Talos Reawakened, 20261211_092313: the device was removed and the game ended itself from its own image with exit
// code 3, which is otherwise an application quitting with frame generation on.
TEST(CrashDumpPolicyTest, AnApplicationEndingItselfAfterLosingItsDeviceIsDumped) {
    const auto captures = [](DWORD exitCode, bool deviceRemoved) {
        return policy::ShouldCapturePreTerminationDump(
            /*targetIsCurrentProcess=*/true, exitCode, /*alreadyAttempted=*/false,
            /*frameGenerationRuntimeActiveOrRecent=*/true, policy::TerminationOrigin::kPrimaryModule,
            /*terminationFollowsUnresolvedFault=*/false, /*terminationFollowsApplicationErrorDialog=*/false,
            /*diagnosticArmActive=*/false, deviceRemoved);
    };
    EXPECT_TRUE(captures(3, true));
    EXPECT_FALSE(captures(3, false)) << "quitting with frame generation on stays without a dump";
    EXPECT_FALSE(captures(0, true)) << "a clean exit code is a clean quit";
    EXPECT_FALSE(captures(policy::kProcessIsTerminatingExitCode, true));
    EXPECT_EQ(policy::PreTerminationDumpScope(false, false, false, /*followsDeviceRemoval=*/true),
              policy::ExternalDumpScope::kFatalAssert);
}

TEST(CrashDumpPolicyTest, TerminationOriginNeverSuppressesACrashLikeExit) {
    for (const policy::TerminationOrigin origin : {policy::TerminationOrigin::kUnknown,
                                                   policy::TerminationOrigin::kPrimaryModule,
                                                   policy::TerminationOrigin::kLoadedModule}) {
        EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, policy::kFailFastExceptionExitCode, false, false,
                                                            origin));
        EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, policy::kBreakpointExceptionExitCode, false, false,
                                                            origin));
        EXPECT_TRUE(
            policy::ShouldCapturePreTerminationDump(true, EXCEPTION_ACCESS_VIOLATION, false, false, origin));
        EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, EXCEPTION_STACK_OVERFLOW, false, true, origin));

        // And the origin cannot resurrect an exit the other rules already
        // refused, whichever way it points.
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 0, false, true, origin));
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 1, false, false, origin));
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(false, 1, false, true, origin));
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 1, true, true, origin));
        EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kProcessIsTerminatingExitCode, false, true,
                                                             origin));
    }
}

TEST(CrashDumpPolicyTest, InProcessDumpFallbackRefusedWithForeignOverlayLoaded) {
    // The in-process MiniDumpWriteDump fallback deadlocked the game's render thread inside the Steam
    // overlay's hooked version APIs (session 20260813_222058: dbgcore -> GetFileVersionInfoW ->
    // gameoverlayrenderer64 blocked until the FreezeWatchdog killed the app). The fallback stays legal
    // only while no foreign overlay module is loaded; the external helper process has none.
    EXPECT_TRUE(policy::ShouldUseInProcessMiniDumpFallbackAfterExternalHelperFailure(false));
    EXPECT_FALSE(policy::ShouldUseInProcessMiniDumpFallbackAfterExternalHelperFailure(true));
}

TEST(CrashDumpPolicyTest, FirstChanceExceptionsBelowErrorSeverityAreNotCrashes) {
    using Action = policy::FirstChanceAction;
    // Black Myth: Wukong exit (session 20260817_052857): CEF cancels its session
    // notification wait while shutting down and rpcrt4 raises
    // RPC_S_CALL_CANCELLED (0x0000071A) through RaiseException. RPC handles it
    // itself. CE classified it as a crash twice, froze the exiting game for
    // ~62 s per dump, and then had no dump budget left for the real access
    // violation that followed.
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x0000071AUL, false, false), Action::kIgnore);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x406D1388UL, false, false), Action::kIgnore);  // thread naming
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x40010006UL, false, false), Action::kIgnore);  // OutputDebugString
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x000006BAUL, false, false), Action::kIgnore);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xE06D7363UL, false, false), Action::kIgnore);  // MSVC C++ EH
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x20474343UL, false, false), Action::kIgnore);  // GCC C++ EH

    // The top-level unhandled filter re-enters with forceDump, so an exception
    // that really did reach it is never lost to this gate.
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x0000071AUL, true, false), Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_ACCESS_VIOLATION, true, false), Action::kDumpNow);
}

// Regression: every first-chance error-severity exception was dumped. Mono
// (Unity) and the JVM handle access violations as null checks and safepoints,
// emulators as memory mapping, .NET and LuaJIT raise error-severity codes for
// every managed/script exception - each of them cost an in-process dump stall,
// the process's only dump budget, and three crash.log writes per exception.
TEST(CrashDumpPolicyTest, FirstChanceFaultsAreRecordedNotDumped) {
    using Action = policy::FirstChanceAction;
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_ACCESS_VIOLATION, false, false), Action::kRecordFault);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_ILLEGAL_INSTRUCTION, false, false), Action::kRecordFault);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_PRIV_INSTRUCTION, false, false), Action::kRecordFault);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_INT_DIVIDE_BY_ZERO, false, false), Action::kRecordFault);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_IN_PAGE_ERROR, false, false), Action::kRecordFault);

    // Application-defined codes (customer bit) are software raises a runtime
    // handles itself; an unhandled one reaches the top-level filter.
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xE0434352UL, false, false), Action::kIgnore);  // .NET
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xE24C4A02UL, false, false), Action::kIgnore);  // LuaJIT
    EXPECT_TRUE(policy::IsApplicationDefinedExceptionCode(0xE0434352UL));
    EXPECT_FALSE(policy::IsApplicationDefinedExceptionCode(EXCEPTION_ACCESS_VIOLATION));

    // COM/DXGI HRESULTs raised as exceptions are handled by their raisers; they
    // no longer dump at first chance.
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x80010108UL, false, false), Action::kIgnore);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x887a0007UL, false, false), Action::kIgnore);
}

TEST(CrashDumpPolicyTest, InherentlyFatalCodesStillDumpImmediately) {
    using Action = policy::FirstChanceAction;
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_STACK_OVERFLOW, false, false), Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(policy::kFailFastExceptionExitCode, false, false),
              Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xC0000374UL, false, false), Action::kDumpNow);  // heap corruption
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xC000041DUL, false, false), Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xC0000602UL, false, false), Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(policy::kUe5AssertExceptionCode, false, false),
              Action::kQuickAssertDump);
    // The GPU crash code in the exception stream of the game's own minidump (20261211_092313).
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x00008000UL, false, false), Action::kQuickAssertDump);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_BREAKPOINT, false, true), Action::kIgnore);
}

TEST(CrashDumpPolicyTest, OnlyCaptureEngineHardwareFaultsGainImmediateCapture) {
    using Action = policy::FirstChanceAction;
    for (const DWORD code : {static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION),
                             static_cast<DWORD>(EXCEPTION_IN_PAGE_ERROR),
                             static_cast<DWORD>(EXCEPTION_ILLEGAL_INSTRUCTION),
                             static_cast<DWORD>(EXCEPTION_PRIV_INSTRUCTION),
                             static_cast<DWORD>(EXCEPTION_INT_DIVIDE_BY_ZERO)}) {
        EXPECT_EQ(policy::ClassifyFirstChanceException(code, false, false, true), Action::kDumpNow);
        EXPECT_EQ(policy::ClassifyFirstChanceException(code, false, false, false), Action::kRecordFault);
        EXPECT_EQ(policy::ClassifyFirstChanceException(code, false, true, true), Action::kRecordFault);
    }
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_BREAKPOINT, false, false, true), Action::kRecordFault);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xE06D7363UL, false, false, true), Action::kIgnore);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0x20474343UL, false, false, true), Action::kIgnore);
    EXPECT_EQ(policy::ClassifyFirstChanceException(0xE0434352UL, false, false, true), Action::kIgnore);
}

// A recorded fault becomes a dump when the process dies of it: the terminating
// thread is still inside that exception's dispatch (a game's own unhandled
// filter or crash reporter calling TerminateProcess), or it recorded a fault no
// handler resumed from. A zero exit qualifies only from inside Windows' own
// unhandled filter: Horizon Zero Dawn Remastered's crash reporter ends the game
// with ExitProcess(0) there, and CE's session had no dump (20261227_195808).
TEST(CrashDumpPolicyTest, TerminationFollowingAnUnresolvedFaultIsDumped) {
    EXPECT_TRUE(policy::IsTerminationFollowingUnresolvedFault(3, true, false));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(1, false, true));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(0, true, false));
    EXPECT_TRUE(policy::IsTerminationFollowingUnresolvedFault(0, true, true));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(0, false, false));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 0, false, true,
                                                        policy::TerminationOrigin::kPrimaryModule,
                                                        policy::IsTerminationFollowingUnresolvedFault(0, true, true)));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(3, false, false));

    // Exit code 3 from the game's own image is normally suppressed ...
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 3, false, true,
                                                         policy::TerminationOrigin::kPrimaryModule));
    // ... but not when it follows a fault the process never recovered from.
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, 3, false, false,
                                                        policy::TerminationOrigin::kPrimaryModule, true));
    // The once-per-process budget and the sentinel exit codes still win.
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, 3, true, false,
                                                         policy::TerminationOrigin::kPrimaryModule, true));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(true, policy::kProcessIsTerminatingExitCode, false, false,
                                                         policy::TerminationOrigin::kUnknown, true));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(false, 3, false, false,
                                                         policy::TerminationOrigin::kUnknown, true));
}

TEST(CrashDumpPolicyTest, ExceptionSeverityClassificationFollowsNtstatusBits) {
    EXPECT_TRUE(policy::IsErrorSeverityExceptionCode(0xC0000005UL));
    EXPECT_TRUE(policy::IsErrorSeverityExceptionCode(0xE06D7363UL));  // MSVC C++ EH
    EXPECT_FALSE(policy::IsErrorSeverityExceptionCode(0x0000071AUL));
    EXPECT_FALSE(policy::IsErrorSeverityExceptionCode(0x40010006UL));
    EXPECT_FALSE(policy::IsErrorSeverityExceptionCode(0x80000003UL));
    EXPECT_FALSE(policy::IsErrorSeverityExceptionCode(0UL));
}

TEST(CrashDumpPolicyTest, CrashDumpsPreferTheExternalHelperWithForeignOverlaysLoaded) {
    // Same hazard as the pre-termination fallback, on the vectored-handler path:
    // an in-process dbghelp module walk goes through the foreign overlay's
    // loader/version hooks while every other thread stays suspended.
    EXPECT_TRUE(policy::ShouldPreferExternalCrashDumpHelper(true, true));
    EXPECT_FALSE(policy::ShouldPreferExternalCrashDumpHelper(true, false));
    EXPECT_FALSE(policy::ShouldPreferExternalCrashDumpHelper(false, true));

    // With no overlay loaded the in-process worker stays the direct path, and
    // with one loaded but no helper registered a missing dump beats a frozen
    // game.
    EXPECT_TRUE(policy::ShouldUseInProcessMiniDumpFallbackAfterExternalHelperFailure(false));
    EXPECT_FALSE(policy::ShouldUseInProcessMiniDumpFallbackAfterExternalHelperFailure(true));
}

// Anti-cheat integrity int3s and another hooking engine's patch races are
// handled by their raiser. Dumping a first-chance STATUS_BREAKPOINT immediately
// cost a dump stall and latched the process's one crash dump, so a real crash
// after a handled int3 got none; a "first breakpoint only" budget was spent on
// exactly those handled int3s. Every unowned breakpoint is recorded first; an
// escaped one still dumps through the unhandled filter (forceDump) or the
// termination that follows it.
TEST(CrashDumpPolicyTest, UnownedBreakpointsAreAlwaysRecordedFirst) {
    using Action = policy::FirstChanceAction;
    for (int occurrence = 0; occurrence < 3; ++occurrence) {
        EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_BREAKPOINT, false, false), Action::kRecordFault)
            << "occurrence " << occurrence;
    }
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_BREAKPOINT, true, false), Action::kDumpNow);
    EXPECT_EQ(policy::ClassifyFirstChanceException(EXCEPTION_BREAKPOINT, false, true), Action::kIgnore);

    // The recorded breakpoint becomes a dump when the process dies of it.
    EXPECT_TRUE(policy::IsCrashLikeProcessExitCode(policy::kBreakpointExceptionExitCode));
}

// UE5 `ensure` is continuable and can re-fire every frame; uncapped, each one
// wrote another assert_*.dmp at a full synchronous MiniDumpWriteDump stall.
TEST(CrashDumpPolicyTest, QuickAssertDumpsAreBudgetedPerProcess) {
    for (uint32_t written = 0; written < policy::kQuickAssertDumpPerProcessLimit; ++written) {
        EXPECT_TRUE(policy::ShouldWriteQuickAssertDump(written));
    }
    EXPECT_FALSE(policy::ShouldWriteQuickAssertDump(policy::kQuickAssertDumpPerProcessLimit));
    EXPECT_FALSE(policy::ShouldWriteQuickAssertDump(1000));
}

// 0x4000 is Unreal's fatal assertion, and its dump is the only CE record of the
// failure. The rich type spent 158 MB / 18 s on the executable's data segments
// (logs/20260926_083506); stacks alone (533 KB, logs/20260926_094906) could not
// name the owner of the lock the game then hung on for 50 s, nor any object a
// stack pointed at. Handles, stack-referenced memory and the memory map answer
// both without the data segments.
TEST(CrashDumpPolicyTest, ExternalQuickAssertDumpsCarryHandlesAndReferencedMemoryButNoDataSegments) {
    EXPECT_EQ(policy::kExternalQuickAssertDumpScope, policy::ExternalDumpScope::kFatalAssert);
    const auto flags = policy::ExternalHelperDumpType(policy::kExternalQuickAssertDumpScope);

    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithThreadInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithUnloadedModules));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithHandleData));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithIndirectlyReferencedMemory));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithFullMemoryInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpIgnoreInaccessibleMemory));

    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithDataSegs));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpScanMemory));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithFullMemory));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithPrivateReadWriteMemory));
}

// A pre-termination dump for a crash-like exit is the same "assertion it is
// about to die of" case as the quick-assert dump above; a suspicious but clean
// FG runtime exit keeps the rich dump, where process state can still explain
// the exit.
TEST(CrashDumpPolicyTest, PreTerminationDumpScopeMatchesExitSeverity) {
    EXPECT_EQ(policy::PreTerminationDumpScope(true), policy::ExternalDumpScope::kFatalAssert);
    EXPECT_EQ(policy::PreTerminationDumpScope(false), policy::ExternalDumpScope::kRich);

    const auto crashLike = policy::ExternalHelperDumpType(policy::PreTerminationDumpScope(true));
    EXPECT_FALSE(HasDumpFlag(crashLike, MiniDumpWithDataSegs));
    EXPECT_TRUE(HasDumpFlag(crashLike, MiniDumpWithIndirectlyReferencedMemory));
    EXPECT_TRUE(HasDumpFlag(crashLike, MiniDumpWithHandleData));

    const auto cleanExit = policy::ExternalHelperDumpType(policy::PreTerminationDumpScope(false));
    EXPECT_TRUE(HasDumpFlag(cleanExit, MiniDumpWithDataSegs));
}

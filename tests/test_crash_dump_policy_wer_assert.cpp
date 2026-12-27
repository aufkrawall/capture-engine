// Crash-dump policy, second part (split from test_crash_dump_policy.cpp to stay under the 800-line ceiling): the
// printable-message extraction, the stack-only dump, fail-fast and WER adoption, and the assertion contract.
#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "source_fragment_reader.h"

#include "common/crash/crash_dump_policy.h"
#include "common/crash/cpp_exception_message.h"

namespace policy = ce::crash_dump_policy;

namespace {

// STATUS_ASSERTION_FAILURE, the code `int 2Ch` raises. Not spelled out by the
// headers these tests include, and the assertion contract is what they pin.
constexpr DWORD kStatusAssertionFailure = 0xC0000420;

bool HasDumpFlag(MINIDUMP_TYPE value, MINIDUMP_TYPE flag) {
    const auto rawValue = static_cast<unsigned int>(value);
    const auto rawFlag = static_cast<unsigned int>(flag);
    return (rawValue & rawFlag) == rawFlag;
}

}  // namespace

TEST(CrashDumpPolicyTest, ExtractPrintableMessageFindsTextAmongBinaryNoise) {
    // Mimics a thrown std::out_of_range object: vtable-ish pointers around an
    // inline (small-string) message.
    uint8_t object[128]{};
    const std::string message = "basic_string::substr: __pos (which is 49) > this->size()";
    std::copy(message.begin(), message.end(), object + 16);
    EXPECT_EQ(ce::crash_diagnostics::ExtractPrintableMessage(object, sizeof(object)), message);
}

TEST(CrashDumpPolicyTest, ExtractPrintableMessageReturnsLongestPrintableRun) {
    // Mimics a what()-style payload where the message run also carries a
    // printable prefix/suffix.
    const std::string message = "invalid argument";
    const std::string padded = std::string("XX") + message + std::string("YY");
    EXPECT_EQ(ce::crash_diagnostics::ExtractPrintableMessage(
                  reinterpret_cast<const uint8_t*>(padded.data()), padded.size()),
              "XXinvalid argumentYY");
}

TEST(CrashDumpPolicyTest, ExtractPrintableMessageRejectsShortRunsAndEmptyInput) {
    const uint8_t shortRun[] = {0xAA, 0xBB, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 0xCC};
    EXPECT_TRUE(ce::crash_diagnostics::ExtractPrintableMessage(shortRun, sizeof(shortRun)).empty());
    EXPECT_TRUE(ce::crash_diagnostics::ExtractPrintableMessage(nullptr, 0).empty());

    const uint8_t trailingSpace[] = {'m', 'e', 's', 's', 'a', 'g', 'e', ' ', ' ', 0x00};
    EXPECT_EQ(ce::crash_diagnostics::ExtractPrintableMessage(trailingSpace, sizeof(trailingSpace)), "message");
}

// Gothic II 20260916_014133: the game's own `Error-Message` box came up after
// four DDERR_UNSUPPORTEDMODE primary creations, its render thread parked in the
// dialog's message pump, and the watchdog wrote 30 MB of process memory for it
// once the heartbeat went stale. The freeze is real, so it is still recorded -
// but there is nothing in that process's memory worth thirty megabytes.
TEST(CrashDumpPolicyTest, TheStackOnlyDumpKeepsThreadsAndModulesWithoutProcessMemory) {
    const auto flags = policy::kStackOnlyDumpType;

    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithThreadInfo));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpWithUnloadedModules));
    EXPECT_TRUE(HasDumpFlag(flags, MiniDumpIgnoreInaccessibleMemory));

    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithFullMemory));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithFullMemoryInfo));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithIndirectlyReferencedMemory));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithDataSegs));
    EXPECT_FALSE(HasDumpFlag(flags, MiniDumpWithHandleData));
}

// Witcher 3 + NVIDIA Smooth Motion, session 20260919_154534. The game ended
// with 0xC0000409 and CE's session directory held no dump at all: __fastfail is
// dispatched with FirstChance = FALSE, so the VEH, the SEH chain and the
// unhandled-exception filter CE installs are all skipped. The only record is
// the one WER wrote, and CE has to say so rather than report "no session dump
// exists" and leave the reader to work out why.
TEST(CrashDumpPolicyTest, FailFastIsTheExitClassNoInProcessHandlerCanSee) {
    EXPECT_TRUE(policy::IsInProcessHandlerBypassingExitCode(policy::kFailFastExceptionExitCode));
    EXPECT_FALSE(policy::IsInProcessHandlerBypassingExitCode(EXCEPTION_ACCESS_VIOLATION));
    EXPECT_FALSE(policy::IsInProcessHandlerBypassingExitCode(EXCEPTION_STACK_OVERFLOW));
    EXPECT_FALSE(policy::IsInProcessHandlerBypassingExitCode(0));

    const std::string failFast = policy::DescribeProcessExitCodeClass(policy::kFailFastExceptionExitCode);
    EXPECT_NE(failFast.find("__fastfail"), std::string::npos);
    EXPECT_NE(failFast.find("VEH"), std::string::npos);

    EXPECT_STREQ(policy::DescribeProcessExitCodeClass(EXCEPTION_ACCESS_VIOLATION), "STATUS_ACCESS_VIOLATION");
    EXPECT_STREQ(policy::DescribeProcessExitCodeClass(0), "normal exit");
    EXPECT_STREQ(policy::DescribeProcessExitCodeClass(1), "normal exit");
}

TEST(CrashDumpPolicyTest, WerLocalDumpNamesMatchWhatWerFaultWritesAndWhatCeKeeps) {
    EXPECT_EQ(policy::BuildWerLocalDumpFileName("witcher3.exe", 9512), "witcher3.exe.9512.dmp");
    // WER names the file after the image alone, so a full path must be reduced
    // to its file name before the lookup or the dump is never found.
    EXPECT_EQ(policy::BuildWerLocalDumpFileName(R"(H:\SteamLibrary\common\bin\x64\witcher3.exe)", 9512),
              "witcher3.exe.9512.dmp");
    EXPECT_TRUE(policy::BuildWerLocalDumpFileName("", 9512).empty());
    EXPECT_TRUE(policy::BuildWerLocalDumpFileName(nullptr, 9512).empty());

    EXPECT_EQ(policy::BuildAdoptedWerCrashDumpFileName("witcher3.exe", 9512), "crash_wer_witcher3.exe_pid9512.dmp");
    // The pid token is what SessionDirectoryHasDumpForProcess matches on, so it
    // has to survive a missing image name.
    EXPECT_EQ(policy::BuildAdoptedWerCrashDumpFileName(nullptr, 9512), "crash_wer_process_pid9512.dmp");
}

TEST(CrashDumpPolicyTest, WerDumpIsClaimedOnlyForACrashCeDidNotRecordItself) {
    EXPECT_TRUE(policy::ShouldAdoptWerDumpForTrackedProcessExit(policy::kFailFastExceptionExitCode, false));
    EXPECT_TRUE(policy::ShouldAdoptWerDumpForTrackedProcessExit(EXCEPTION_ACCESS_VIOLATION, false));

    // CE's own dump is the authoritative record when it exists.
    EXPECT_FALSE(policy::ShouldAdoptWerDumpForTrackedProcessExit(policy::kFailFastExceptionExitCode, true));
    // A clean quit leaves the WER store alone.
    EXPECT_FALSE(policy::ShouldAdoptWerDumpForTrackedProcessExit(0, false));
    EXPECT_FALSE(policy::ShouldAdoptWerDumpForTrackedProcessExit(1, false));
    // A live FG runtime at exit is normal, not a crash (fg-exit-dump policy).
    EXPECT_FALSE(policy::ShouldAdoptWerDumpForTrackedProcessExit(policy::kProcessIsTerminatingExitCode, false));
}

TEST(CrashDumpPolicyTest, TheAdoptionWindowExpiresRatherThanWaitingOnWerFault) {
    EXPECT_FALSE(policy::HasWerDumpAdoptionWindowExpired(1000, 1000));
    EXPECT_FALSE(policy::HasWerDumpAdoptionWindowExpired(1000, 1000 + policy::kWerDumpAdoptionWindowMs));
    EXPECT_TRUE(policy::HasWerDumpAdoptionWindowExpired(1000, 1000 + policy::kWerDumpAdoptionWindowMs + 1));
    // A clock that went backwards must not be read as "expired long ago".
    EXPECT_FALSE(policy::HasWerDumpAdoptionWindowExpired(1000, 999));
}

// The HKCU LocalDumps values CE used to write were never read by WER and left
// one subkey per game behind, each naming a CE session directory. Purging them
// must recognise CE's own entries by that path and touch nothing else.
TEST(CrashDumpPolicyTest, OnlyCeWrittenLocalDumpsSubkeysAreRecognised) {
    const char* logsRoot = R"(C:\Users\TestUser\Programme\build\captureproject\installed\captureengine\logs)";

    EXPECT_TRUE(policy::IsCaptureEngineWrittenLocalDumpsSubkey(
        R"(C:\Users\TestUser\Programme\build\captureproject\installed\captureengine\logs\20260919_154534)", logsRoot));
    // The same path with the separators CE wrote in some builds.
    EXPECT_TRUE(policy::IsCaptureEngineWrittenLocalDumpsSubkey(
        R"(C:\Users\TestUser\PROGRAMME\build\captureproject\installed\CAPTUREENGINE\logs\20260916_011148)", logsRoot));

    EXPECT_FALSE(policy::IsCaptureEngineWrittenLocalDumpsSubkey(R"(%APPDATA%\SystemInformer\CrashDumps)", logsRoot));
    EXPECT_FALSE(policy::IsCaptureEngineWrittenLocalDumpsSubkey("", logsRoot));
    EXPECT_FALSE(policy::IsCaptureEngineWrittenLocalDumpsSubkey(nullptr, logsRoot));
    EXPECT_FALSE(policy::IsCaptureEngineWrittenLocalDumpsSubkey(R"(C:\anything)", ""));
}

// WER is the only mechanism that records a __fastfail termination, so this
// process must stay visible to it - SEM_NOGPFAULTERRORBOX makes the default
// unhandled filter terminate without invoking WER at all. Staying visible is
// only acceptable because the fault-report UI is suppressed instead, and that
// suppression is WER_FAULT_REPORTING_NO_UI (0x20).
//
// This regression exists because the call passed 0x3 while its comment claimed
// NO_UI. 0x3 is NOHEAP | QUEUE: QUEUE keeps the report out of the interactive
// submit flow but does not suppress the dialog, so from the moment
// SEM_NOGPFAULTERRORBOX was dropped a crashing game could show a fault dialog CE
// used to suppress. This hook DLL is loaded into the game, so that is the
// player's screen.
TEST(CrashDumpPolicyTest, WerStaysVisibleWithItsFaultReportUiSuppressed) {
    namespace fs = std::filesystem;
    const std::string handler =
        ce::test_source::ReadLogicalSource(fs::current_path() / "common" / "crash" / "crash_handler.cpp");
    ASSERT_FALSE(handler.empty());

    const size_t setErrorMode = handler.find("SetErrorMode(");
    ASSERT_NE(setErrorMode, std::string::npos);
    const std::string errorModeCall = handler.substr(setErrorMode, 120);
    EXPECT_EQ(errorModeCall.find("SEM_NOGPFAULTERRORBOX"), std::string::npos)
        << "it makes UnhandledExceptionFilter terminate without invoking WER, which loses the __fastfail dump";

    const size_t werSetFlags = handler.find("pfnWerSetFlags(");
    ASSERT_NE(werSetFlags, std::string::npos);
    const std::string flagsCall = handler.substr(werSetFlags, 200);
    EXPECT_NE(flagsCall.find("kWerFaultReportingNoUi"), std::string::npos)
        << "dropping SEM_NOGPFAULTERRORBOX is only safe while the WER fault-report UI is suppressed here";
    EXPECT_EQ(flagsCall.find("0x00000003"), std::string::npos)
        << "0x3 is NOHEAP | QUEUE, which does not suppress the dialog";

    // Both are process-wide settings of the HOST process when this is the
    // injected hook: CE adds its bits and keeps what the game already chose.
    EXPECT_NE(errorModeCall.find("GetErrorMode() |"), std::string::npos)
        << "SetErrorMode replaces the whole mode; the game's own flags must survive";
    EXPECT_NE(flagsCall.find("existingWerFlags |"), std::string::npos)
        << "WerSetFlags replaces the whole flag set; the game's own flags must survive";
    EXPECT_NE(handler.find("pfnWerGetFlags(GetCurrentProcess(), &existingWerFlags)"), std::string::npos);

    // The named constants must match werapi.h, since CE mirrors rather than
    // includes them.
    EXPECT_NE(handler.find("kWerFaultReportingFlagNoHeap = 0x00000001"), std::string::npos);
    EXPECT_NE(handler.find("kWerFaultReportingFlagQueue = 0x00000002"), std::string::npos);
    EXPECT_NE(handler.find("kWerFaultReportingNoUi = 0x00000020"), std::string::npos);
}

// RtlUserThreadStart's top-level __except unwinds an unhandled fault and then terminates the process
// with its code: no dispatch frame is left, but the code names the thread's recorded fault. Both GTA V
// Enhanced vkd3d-proton dumps recorded only CE's termination hook that way (20261026_165613/_175321).
TEST(CrashDumpPolicyTest, TopLevelHandlerTerminationCarriesTheRecordedFaultOfThatCode) {
    constexpr DWORD kAccessViolation = 0xC0000005u;
    EXPECT_TRUE(policy::ShouldDumpWithRecordedFault(kAccessViolation, false, true, kAccessViolation));
    // Inside the dispatch, as before: the record is the exception being dispatched.
    EXPECT_TRUE(policy::ShouldDumpWithRecordedFault(3, true, true, kAccessViolation));
    // An earlier, handled fault of another code is not what this exit names.
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(kAccessViolation, false, true, 0x80000003u));
    // Ordinary exit codes after an unwind stay ordinary, and nothing recorded is nothing to attach.
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(3, false, true, 3));
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(0, true, true, kAccessViolation));
    // Exit code 0 from inside Windows' unhandled filter: the fault is the reason for that exit.
    EXPECT_TRUE(policy::ShouldDumpWithRecordedFault(0, true, true, kAccessViolation, true));
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(0, true, false, 0, true));
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(kAccessViolation, false, false, kAccessViolation));
}

TEST(CrashDumpPolicyTest, HandledFaultRecordsDoNotTurnOrdinaryExitIntoAFaultAndActualDispatchIsBounded) {
    // Post-unwind __except body or later quit (insideExceptionDispatch = false):
    // a saved VEH record alone cannot turn an ordinary exit code into a fault.
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(1, false, true));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(3, false, true));
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(0xFFFFFFFFu, false, true));
    EXPECT_FALSE(policy::ShouldCapturePreTerminationDump(
        true, 1, false, true, policy::TerminationOrigin::kPrimaryModule,
        policy::IsTerminationFollowingUnresolvedFault(1, false, true)));
    // A crash reporter calling TerminateProcess(GetExceptionCode()) from an __except body
    // after SEH unwind still dumps via the crash-like exit code gate.
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(
        true, EXCEPTION_ACCESS_VIOLATION, false, false, policy::TerminationOrigin::kPrimaryModule,
        policy::IsTerminationFollowingUnresolvedFault(EXCEPTION_ACCESS_VIOLATION, false, true)));
    // Inside exception dispatch (insideExceptionDispatch = true): an ordinary nonzero exit
    // from an __except filter or unhandled-exception filter counts as fault-associated.
    EXPECT_FALSE(policy::IsTerminationFollowingUnresolvedFault(0, true, false));
    EXPECT_TRUE(policy::IsTerminationFollowingUnresolvedFault(1, true, false));
    EXPECT_TRUE(policy::IsTerminationFollowingUnresolvedFault(1, true, true));
    EXPECT_EQ(policy::PreTerminationDumpScope(false, true), policy::ExternalDumpScope::kFatalAssert);
    EXPECT_EQ(policy::PreTerminationDumpScope(false, false), policy::ExternalDumpScope::kRich);
}

// Heroes of the Storm + DXVK, build 0.1.7550, session 20261130_140011: the game
// raises STATUS_ASSERTION_FAILURE from int 2Ch inside its own assert path on
// its "Play Main Thread" - no CE, DXVK or D3D frame on the faulting stack -
// 339 times, handles every one and exits 0. It was listed as inherently fatal,
// so the first one wrote an 800 KB dump at the cost of 189 ms of full-process
// stall, spent the process's single dump budget and produced 339
// "CRASH DETECTED" lines for an event the game treats as control flow.
TEST(CrashDumpPolicyTest, HandledAssertionsAreRecordedInsteadOfDumped) {
    using Action = policy::FirstChanceAction;
    EXPECT_FALSE(policy::IsInherentlyFatalExceptionCode(kStatusAssertionFailure));
    // Which is why the general rule reaches it: error severity, no customer
    // bit, so an unhandled one is still never lost.
    EXPECT_TRUE(policy::IsErrorSeverityExceptionCode(kStatusAssertionFailure));
    EXPECT_FALSE(policy::IsApplicationDefinedExceptionCode(kStatusAssertionFailure));
    EXPECT_EQ(policy::ClassifyFirstChanceException(kStatusAssertionFailure, false, false), Action::kRecordFault);
}

TEST(CrashDumpPolicyTest, AnAssertionThatEscapesToTheUnhandledFilterStillDumps) {
    using Action = policy::FirstChanceAction;
    EXPECT_EQ(policy::ClassifyFirstChanceException(kStatusAssertionFailure, true, false), Action::kDumpNow);
    // forceDump is the top-level filter's own request and outranks every
    // first-chance rule, a debugger included.
    EXPECT_EQ(policy::ClassifyFirstChanceException(kStatusAssertionFailure, true, true), Action::kDumpNow);
}

TEST(CrashDumpPolicyTest, AnAssertionThatKillsTheProcessIsDumpedWithItsRecordedContext) {
    EXPECT_TRUE(policy::IsCrashLikeProcessExitCode(kStatusAssertionFailure));
    EXPECT_TRUE(policy::IsTerminationFollowingUnresolvedFault(kStatusAssertionFailure, true, true));
    // A crash reporter that unwinds and then calls
    // TerminateProcess(GetExceptionCode()) leaves no dispatch frame behind; the
    // exit code itself names the recorded assertion. Another code is an
    // earlier, handled one.
    EXPECT_TRUE(policy::ShouldDumpWithRecordedFault(kStatusAssertionFailure, false, true, kStatusAssertionFailure));
    EXPECT_FALSE(policy::ShouldDumpWithRecordedFault(kStatusAssertionFailure, false, true, 0x80000003u));
    // And it does not depend on the frame-generation fallback: a game that dies
    // of its own assertion out of its own image still dumps.
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, kStatusAssertionFailure, false));
    EXPECT_TRUE(policy::ShouldCapturePreTerminationDump(true, kStatusAssertionFailure, false, false,
                                                       policy::TerminationOrigin::kPrimaryModule));
}

TEST(CrashDumpPolicyTest, AssertionUnderADebuggerAndTheCaptureEngineFaultBranchAreUnchanged) {
    using Action = policy::FirstChanceAction;
    // A debugger does not change the assertion's answer: it used to dump at
    // first chance under one as well, and recording costs no I/O, so unlike the
    // breakpoint there is nothing to buy by handing the event back untouched.
    EXPECT_EQ(policy::ClassifyFirstChanceException(kStatusAssertionFailure, false, true), Action::kRecordFault);
    // An assertion raised in CE's own module takes the recorded-fault path and
    // not the hardware-fault one that dumps immediately: a decision, since no
    // CE raise site exists, not an omission.
    EXPECT_EQ(policy::ClassifyFirstChanceException(kStatusAssertionFailure, false, false, true), Action::kRecordFault);
}

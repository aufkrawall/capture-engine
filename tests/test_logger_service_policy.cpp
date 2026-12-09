#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <string>

#include "captureengine/diagnostics/logger_service_policy.h"

#include "source_fragment_reader.h"

TEST(LoggerServicePolicyTest, SessionDiscoveryPathOverridesExecutableLogsFallback) {
    char discoveryPath[64] = {};
    std::strcpy(discoveryPath, "C:\\captureengine\\logs\\20260717_133007");

    EXPECT_EQ(logger_service_policy::SelectSessionLogsDirectory(discoveryPath, sizeof(discoveryPath),
                                                                "C:\\captureengine\\logs"),
              "C:\\captureengine\\logs\\20260717_133007");
}

TEST(LoggerServicePolicyTest, MissingOrUnterminatedDiscoveryPathUsesFallback) {
    char emptyPath[8] = {};
    char unterminatedPath[8];
    std::memset(unterminatedPath, 'x', sizeof(unterminatedPath));

    EXPECT_EQ(logger_service_policy::SelectSessionLogsDirectory(emptyPath, sizeof(emptyPath), "fallback"),
              "fallback");
    EXPECT_EQ(logger_service_policy::SelectSessionLogsDirectory(unterminatedPath, sizeof(unterminatedPath),
                                                                "fallback"),
              "fallback");
}

TEST(LoggerServicePolicyTest, LogFilenameCannotEscapeSessionDirectory) {
    EXPECT_TRUE(logger_service_policy::IsSafeLogFilename("hook_debug.log"));
    EXPECT_TRUE(logger_service_policy::IsSafeLogFilename("vulkan-layer.log"));
    EXPECT_FALSE(logger_service_policy::IsSafeLogFilename("..\\outside.log"));
    EXPECT_FALSE(logger_service_policy::IsSafeLogFilename("C:outside.log"));
    EXPECT_FALSE(logger_service_policy::IsSafeLogFilename("../outside.log"));
}

// A full ring means the producer has already begun diverting into a fallback
// that drops on lock contention, so it must be drained again immediately rather
// than after a nap - sleeping there guarantees the next burst overflows too.
// Session `20260921_183446` overflowed 1091 times across two UE5 titles.
TEST(LoggerServicePolicyTest, SaturatedLogRingIsDrainedAgainImmediately) {
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(true, true, true), 0u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(true, false, false), 0u);
}

TEST(LoggerServicePolicyTest, UnsaturatedLogDrainKeepsItsPreviousPacing) {
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, true, true), 100u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, true), 250u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, false), 1000u);
}

TEST(LoggerServicePolicyTest, IdleEventDrivenLoggerSleepsIndefinitelyOnceAttached) {
    // Before a ring is discovered, keep the 1 s discovery fallback even with an event handle.
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, false, true, false), 1000u);
    // Once attached with no active source and no pending logs, wait on the ring-ready event without periodic wakeups.
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, false, true, true),
              logger_service_policy::kEventDrivenIdleWaitMs);
    // Active sources, pending logs, or missing event wakeups keep bounded intervals.
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, true, true, true), 250u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, true, false, true, true), 100u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(true, false, false, true, true), 0u);
    EXPECT_EQ(logger_service_policy::SelectLogDrainWaitMs(false, false, false, false, true), 1000u);
}

// The drop paths must stay accounted for: a gap in the per-process sequence
// numbers has to have a line in the log explaining it.
TEST(LoggerServicePolicySourceTest, EveryDroppedLogLineIsCounted) {
    const std::string hookCommon =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "hook/runtime/hook_common.cpp");
    ASSERT_FALSE(hookCommon.empty());

    // The direct sink announces counted losses itself (DirectLogFileSinkTest); the hook must count
    // every line that reached neither the sink nor its busy-path independent append.
    const size_t tryAppend = hookCommon.find("sink.TryAppend(baseFilename, lineBuffer)");
    ASSERT_NE(tryAppend, std::string::npos);
    const size_t independent = hookCommon.find("AppendLogRecord(independentFile, lineBuffer)", tryAppend);
    ASSERT_NE(independent, std::string::npos);
    const size_t count = hookCommon.find("sink.NoteLost();", independent);
    ASSERT_NE(count, std::string::npos) << "the file-log path must count unsuccessful independent writes";

    const std::string service =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "captureengine/diagnostics/logger_service.cpp");
    ASSERT_FALSE(service.empty());
    EXPECT_NE(service.find("logs.overflowCount.load"), std::string::npos)
        << "overflowCount existed from the start and nothing ever read it";
    EXPECT_NE(service.find("SelectLogDrainWaitMs"), std::string::npos);
}

// A game that exits through TerminateProcess never runs CRT static
// destructors, and PerfLogger::Shutdown is reachable only from one. Talos and
// RoboCop in session `20260921_183446` both left perf_metrics_*.csv cut off
// mid-row for exactly that reason, so the termination hooks finalize it.
TEST(LoggerServicePolicySourceTest, PerfCsvIsFinalizedOnHardProcessExit) {
    const std::string hooks =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "hook/runtime/main_fatal_hooks.cpp");
    ASSERT_FALSE(hooks.empty());

    for (const char* exitPath : {"TerminateProcess", "ExitProcess", "RtlExitUserProcess", "NtTerminateProcess"}) {
        const std::string expected = std::string("FinalizeSessionArtifactsBeforeTermination(\"") + exitPath + "\"";
        EXPECT_NE(hooks.find(expected), std::string::npos) << exitPath << " must finalize CE's session artifacts";
    }

    // The dump path deliberately returns early for an ordinary exit code, so the
    // flush must not be nested inside it.
    const size_t flush = hooks.find("void FinalizeSessionArtifactsBeforeTermination(");
    ASSERT_NE(flush, std::string::npos);
    EXPECT_NE(hooks.find("PerfLogger::Get().FlushForTermination", flush), std::string::npos);

    const std::string perf =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "hook/metrics/perf_logger.cpp");
    ASSERT_FALSE(perf.empty());
    const size_t impl = perf.find("void PerfLogger::FlushForTermination(");
    ASSERT_NE(impl, std::string::npos);
    // Never block an exit path: other threads are still live and may hold it.
    EXPECT_NE(perf.find("std::try_to_lock", impl), std::string::npos);
    EXPECT_NE(perf.find("fflush(file_)", impl), std::string::npos);
}

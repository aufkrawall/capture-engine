#include <gtest/gtest.h>
#include "common/platform/display_timing_etw.h"
#include "tests/source_fragment_reader.h"
#include <filesystem>

TEST(DisplayTimingSessionModeTest, OtherRealtimeCollectorsCannotSuppressOurEvents) {
    // Windows can return success from startup/enablement yet suppress our writes when another
    // session rejects them. The live baseline/independent/baseline probe reproduces this loss.
    auto properties = display_timing_etw::MakeProperties(L"CE_Test_DisplayTiming");
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_INDEPENDENT_SESSION_MODE, 0u);
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_REAL_TIME_MODE, 0u);
}

TEST(DisplayTimingSessionModeTest, RealtimeSessionUsesMillisecondFlushTimer) {
    auto properties = display_timing_etw::MakeProperties(L"CE_Test_DisplayTiming");
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_USE_MS_FLUSH_TIMER, 0u);
    EXPECT_EQ(properties.Get()->FlushTimer, 1u);
}

TEST(DisplayTimingSessionModeTest, NonDefaultFlushTimerPreservesRealtimeProperties) {
    auto properties = display_timing_etw::MakeProperties(L"CE_Test_PresentProgress", 100);
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_USE_MS_FLUSH_TIMER, 0u);
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_REAL_TIME_MODE, 0u);
    EXPECT_NE(properties.Get()->LogFileMode & EVENT_TRACE_INDEPENDENT_SESSION_MODE, 0u);
    EXPECT_EQ(properties.Get()->Wnode.ClientContext, 1u);
    EXPECT_EQ(properties.Get()->FlushTimer, 100u);
}

TEST(DisplayTimingSessionModeTest, ServiceAndLocalSessionCreationUseTheSameProperties) {
    const auto root = std::filesystem::current_path();
    for (const char* path : {"elevationservice/service_trace.cpp",
                              "captureengine/display_timing/display_timing_session_reclaim.cpp"}) {
        const auto source = ce::test_source::ReadFile(root / path);
        ASSERT_FALSE(source.empty()) << path;
        EXPECT_NE(source.find("MakeProperties("), std::string::npos) << path;
        EXPECT_NE(source.find("StartTraceW("), std::string::npos) << path;
        // A second hand-built mode would diverge from the shared session contract.
        EXPECT_EQ(source.find("LogFileMode ="), std::string::npos) << path;
    }
}

// Regression: calling FlushTraceW every 8 ms when Windows already honors EVENT_TRACE_USE_MS_FLUSH_TIMER
// woke both the elevation service (~150 ctx/s) and the kernel ETW logger thread continuously while idle.
TEST(DisplayTimingSessionModeTest, KernelMillisecondFlushDetectionRequiresFlagAndBoundedPeriod) {
    constexpr ULONG kRealtimeMs = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_USE_MS_FLUSH_TIMER;
    EXPECT_TRUE(display_timing_etw::HasKernelMillisecondFlushTimer(kRealtimeMs, 1));
    EXPECT_TRUE(display_timing_etw::HasKernelMillisecondFlushTimer(kRealtimeMs,
                                                                   display_timing_etw::kMaxKernelFlushTimerMs));
    EXPECT_FALSE(display_timing_etw::HasKernelMillisecondFlushTimer(kRealtimeMs, 0));
    EXPECT_FALSE(display_timing_etw::HasKernelMillisecondFlushTimer(kRealtimeMs,
                                                                    display_timing_etw::kMaxKernelFlushTimerMs + 1));
    EXPECT_FALSE(display_timing_etw::HasKernelMillisecondFlushTimer(EVENT_TRACE_REAL_TIME_MODE, 1));
}

TEST(DisplayTimingSessionModeTest, ServiceAndDisplayTimingSkipRedundantFlushWhenKernelTimerActive) {
    const auto root = std::filesystem::current_path();
    const std::string service = ce::test_source::ReadFile(root / "elevationservice" / "service_trace.cpp");
    const std::string display =
        ce::test_source::ReadFile(root / "captureengine" / "display_timing" / "display_timing_service.cpp");
    ASSERT_FALSE(service.empty());
    ASSERT_FALSE(display.empty());

    EXPECT_NE(service.find("SessionUsesKernelMillisecondFlush("), std::string::npos);
    EXPECT_NE(service.find("if (!kernelMsFlush)"), std::string::npos);
    EXPECT_NE(display.find("HasKernelMillisecondFlushTimer("), std::string::npos);
    EXPECT_NE(display.find("if (!brokerTrace_ && !kernelMsFlush_)"), std::string::npos);
}

#include <gtest/gtest.h>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_json.h"
#include "hook/metrics/benchmark_html_report.h"
#include "hook/metrics/benchmark_manager.h"

TEST(BenchmarkManagerTest, IdleFramesNeedNoSensorSnapshotButToggleAndDelayDo) {
    auto& manager = BenchmarkManager::Get();
    BenchmarkConfig config;
    config.startDelaySeconds = 5;
    manager.Init(config, "TestGame");
    ASSERT_EQ(manager.GetState(), BenchmarkState::Idle);
    auto shared = std::make_unique<SharedMemoryLayout>();
    shared->benchmark.startDelaySeconds = config.startDelaySeconds;
    manager.OnFrame(0, 10.0f, 10.0f, SystemMetrics{}, shared.get());  // the process learns where the counter stands
    EXPECT_FALSE(manager.NeedsFrame(0));
    EXPECT_TRUE(manager.NeedsFrame(1));
    manager.Toggle();
    EXPECT_EQ(manager.GetState(), BenchmarkState::Delaying);
    EXPECT_TRUE(manager.NeedsFrame(0));
    manager.Toggle();
    EXPECT_EQ(manager.GetState(), BenchmarkState::Idle);
    EXPECT_FALSE(manager.NeedsFrame(0));
}

TEST(BenchmarkTogglePressesTest, PressesOfAnEarlierGameStartNothing) {
    // The counter is the session's, not the game's: a game started after three benchmarks finds 6 there, and a run that
    // began with its first frame would measure its loading screen.
    BenchmarkTogglePresses presses;
    EXPECT_TRUE(presses.Unread(6)) << "the first frame has to look, or the first real press would be taken for this";
    EXPECT_FALSE(presses.Observe(6));
    EXPECT_FALSE(presses.Unread(6));
    EXPECT_TRUE(presses.Unread(7));
    EXPECT_TRUE(presses.Observe(7)) << "the first press after that is one";
    EXPECT_FALSE(presses.Observe(7));
}

TEST(BenchmarkTogglePressesTest, ANewSessionsCounterStartsNothing) {
    BenchmarkTogglePresses presses;
    EXPECT_FALSE(presses.Observe(4));
    EXPECT_FALSE(presses.Observe(0)) << "Capture Engine restarted under a running game";
    EXPECT_TRUE(presses.Observe(1));
}

TEST(BenchmarkStatsTest, FramesWithoutAMeasuredTimeCountForNothing) {
    const float unmeasured = std::numeric_limits<float>::quiet_NaN();
    const BenchmarkStats stats = BenchmarkManager::CalculateStats({unmeasured, 0.0f, 10.0f, 20.0f});
    EXPECT_NEAR(stats.maxFps, 100.0f, 0.1f);
    EXPECT_NEAR(stats.minFps, 50.0f, 0.1f);
    EXPECT_NEAR(stats.avgFrameTimeMs, 15.0f, 0.01f);
    EXPECT_FLOAT_EQ(BenchmarkManager::CalculateStats({unmeasured}).maxFps, 0.0f);
}

TEST(BenchmarkStatsTest, EmptyVectorReturnsZeroes) {
    std::vector<float> empty;
    BenchmarkStats stats = BenchmarkManager::CalculateStats(empty);

    EXPECT_FLOAT_EQ(stats.avgFps, 0.0f);
    EXPECT_FLOAT_EQ(stats.maxFps, 0.0f);
    EXPECT_FLOAT_EQ(stats.minFps, 0.0f);
    EXPECT_FLOAT_EQ(stats.onePercentLowFps, 0.0f);
    EXPECT_FLOAT_EQ(stats.zeroPointOnePercentLowFps, 0.0f);
}

TEST(BenchmarkStatsTest, UniformFrameTimesComputeExactFps) {
    // 100 frames at 16.666666 ms = 60 FPS
    std::vector<float> frames(100, 16.666666f);
    BenchmarkStats stats = BenchmarkManager::CalculateStats(frames);

    EXPECT_NEAR(stats.avgFps, 60.0f, 0.1f);
    EXPECT_NEAR(stats.maxFps, 60.0f, 0.1f);
    EXPECT_NEAR(stats.minFps, 60.0f, 0.1f);
    EXPECT_NEAR(stats.onePercentLowFps, 60.0f, 0.1f);
    EXPECT_NEAR(stats.zeroPointOnePercentLowFps, 60.0f, 0.1f);
}

TEST(BenchmarkStatsTest, PercentileCalculationsReflectStutters) {
    // 99 frames at 10.0 ms (100 FPS), 1 frame at 100.0 ms (10 FPS)
    std::vector<float> frames(99, 10.0f);
    frames.push_back(100.0f);

    BenchmarkStats stats = BenchmarkManager::CalculateStats(frames);

    // Max FPS is 1000 / 10 = 100
    EXPECT_NEAR(stats.maxFps, 100.0f, 0.1f);
    // Min FPS is 1000 / 100 = 10
    EXPECT_NEAR(stats.minFps, 10.0f, 0.1f);
    // 1% worst of 100 frames is exactly 1 frame (the 100.0 ms frame) -> 10 FPS
    EXPECT_NEAR(stats.onePercentLowFps, 10.0f, 0.1f);
    EXPECT_NEAR(stats.zeroPointOnePercentLowFps, 10.0f, 0.1f);
    // Average FPS: 100 frames in (99 * 10 + 100) = 1090 ms -> 100000 / 1090 = ~91.74 FPS
    EXPECT_NEAR(stats.avgFps, 91.74f, 0.5f);
}

TEST(BenchmarkSensorSummaryTest, ComputesAvgMaxMinProperly) {
    std::vector<BenchmarkFrameRecord> records;
    BenchmarkFrameRecord r1 = {};
    r1.cpuUsage = 20.0f;
    r1.validMask |= kBenchSensorCpuUsage;
    records.push_back(r1);

    BenchmarkFrameRecord r2 = {};
    r2.cpuUsage = 80.0f;
    r2.validMask |= kBenchSensorCpuUsage;
    records.push_back(r2);

    BenchmarkFrameRecord r3 = {};
    r3.cpuUsage = 50.0f;
    r3.validMask |= kBenchSensorCpuUsage;
    records.push_back(r3);

    BenchmarkSensorSummary summary;
    BenchmarkManager::ComputeSensorSummary(records, summary, kBenchSensorCpuUsage, &BenchmarkFrameRecord::cpuUsage);

    EXPECT_TRUE(summary.valid);
    EXPECT_FLOAT_EQ(summary.avg, 50.0f);
    EXPECT_FLOAT_EQ(summary.max, 80.0f);
    EXPECT_FLOAT_EQ(summary.min, 20.0f);
}

TEST(BenchmarkHtmlReportTest, GeneratesSelfContainedInteractiveReport) {
    BenchmarkResults results;
    results.profileName = "TestGame";
    results.executableName = "TestGame.exe";
    results.cpuName = "Test CPU 16-Core";
    results.gpuName = "Test GPU 16GB";
    results.timestampStr = "2026-09-04 12:00:00";
    results.durationSeconds = 10.0f;
    results.totalFrames = 600;
    results.ramTotalGb = 32.0f;
    results.vramTotalGb = 16.0f;

    results.presentationStats.avgFps = 60.0f;
    results.presentationStats.maxFps = 62.0f;
    results.presentationStats.minFps = 45.0f;
    results.presentationStats.onePercentLowFps = 52.0f;
    results.presentationStats.zeroPointOnePercentLowFps = 48.0f;

    results.displayStats.avgFps = 59.8f;
    results.displayStats.maxFps = 61.5f;
    results.displayStats.minFps = 44.0f;
    results.displayStats.onePercentLowFps = 51.0f;
    results.displayStats.zeroPointOnePercentLowFps = 47.0f;

    results.cpuUsage = {42.0f, 65.0f, 25.0f, true};
    results.gpuUsage = {95.0f, 99.0f, 80.0f, true};

    // Add samples
    for (int i = 0; i < 60; ++i) {
        BenchmarkFrameRecord r = {};
        r.timeSeconds = static_cast<float>(i) * 0.16f;
        r.presentationFrameTimeMs = 16.6f;
        r.displayFrameTimeMs = 16.7f;
        r.presentationFps = 60.2f;
        r.displayFps = 59.8f;
        r.cpuUsage = 40.0f + static_cast<float>(i % 10);
        r.gpuUsage = 90.0f + static_cast<float>(i % 10);
        r.validMask = kBenchSensorCpuUsage | kBenchSensorGpuUsage;
        results.records.push_back(r);
    }

    std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "ce_test_benchmarks";
    std::filesystem::create_directories(tempDir);

    std::string htmlPath = SaveBenchmarkHtmlReport(results, tempDir.string());
    ASSERT_FALSE(htmlPath.empty());
    EXPECT_TRUE(std::filesystem::exists(htmlPath));

    // Read and verify HTML content
    std::ifstream file(htmlPath);
    ASSERT_TRUE(file.is_open());
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    // Verify key requirements from user prompt:
    EXPECT_NE(content.find("TestGame Benchmark Report"), std::string::npos);
    EXPECT_NE(content.find("Classic Frame Start (Presentation)"), std::string::npos);
    EXPECT_NE(content.find("msBetweenDisplayChange (Display Cadence)"), std::string::npos);
    EXPECT_NE(content.find("Average FPS"), std::string::npos);
    EXPECT_NE(content.find("1% Low FPS"), std::string::npos);
    EXPECT_NE(content.find("0.1% Low FPS"), std::string::npos);
    EXPECT_NE(content.find("Max FPS"), std::string::npos);
    EXPECT_NE(content.find("chartCanvas"), std::string::npos);
    EXPECT_NE(content.find("hudTooltip"), std::string::npos);
    EXPECT_NE(content.find("CPU Total Load"), std::string::npos);
    EXPECT_NE(content.find("GPU Usage"), std::string::npos);

    file.close();
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
}

TEST(BenchmarkHtmlReportTest, GpuUsageThatWasNeverReadStaysNullInsteadOfZero) {
    BenchmarkResults results;
    results.profileName = "TestGame";
    results.executableName = "TestGame.exe";
    results.timestampStr = "2026-09-04 12:00:00";
    results.durationSeconds = 1.0f;
    results.totalFrames = 2;

    BenchmarkFrameRecord measured = {};
    measured.timeSeconds = 0.0f;
    measured.presentationFrameTimeMs = 16.6f;
    measured.displayFrameTimeMs = 16.7f;
    measured.presentationFps = 60.2f;
    measured.displayFps = 59.8f;
    measured.gpuUsage = 87.5f;
    measured.validMask = kBenchSensorGpuUsage;
    results.records.push_back(measured);

    // The GPU display was hidden for this frame: the manager left the value zero and cleared the validity bit.
    BenchmarkFrameRecord unread = measured;
    unread.timeSeconds = 0.16f;
    unread.gpuUsage = 0.0f;
    unread.validMask = 0;
    results.records.push_back(unread);

    std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "ce_test_benchmarks_null_gpu";
    std::filesystem::create_directories(tempDir);
    const std::string htmlPath = SaveBenchmarkHtmlReport(results, tempDir.string());
    ASSERT_FALSE(htmlPath.empty());
    std::ifstream file(htmlPath);
    ASSERT_TRUE(file.is_open());
    const std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    file.close();
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);

    // The unread frame is null in the data column, not a 0.0% that looks measured...
    EXPECT_NE(content.find("gpu: [87.5,null]"), std::string::npos) << content;
    // ...and the tooltip names the row only where a reading exists.
    EXPECT_NE(content.find("if (typeof DATA.gpu[idx] === 'number')"), std::string::npos) << content;
}

namespace {

using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonParseErrorMessage;
using ce::frontend::webui::JsonParseResult;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::ParseJson;

// The element the report promises to carry the run's identity in.
constexpr std::string_view kMetaOpenTag = "<script type=\"application/json\" id=\"ce-benchmark-meta\">";

// Renders one report into a scratch folder under the temp directory and returns the document. The
// folder is removed again, so a failing assertion leaves no report in the user's benchmark output.
std::string RenderBenchmarkReport(const BenchmarkResults& results) {
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "ce_test_benchmark_meta";
    std::filesystem::create_directories(tempDir);
    const std::string htmlPath = SaveBenchmarkHtmlReport(results, tempDir.string());

    std::string content;
    if (!htmlPath.empty()) {
        std::ifstream file(htmlPath);
        if (file.is_open()) {
            content.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    return content;
}

// The header's own text: everything between the opening tag and the first `</script>` after it. A
// value that ended the element early would shorten this and fail the parse below, which is exactly
// the break-out the escaping exists to prevent.
std::string_view ExtractMetaBlock(const std::string& content) {
    const size_t start = content.find(kMetaOpenTag);
    if (start == std::string::npos) {
        return {};
    }
    const size_t bodyStart = start + kMetaOpenTag.size();
    const size_t bodyEnd = content.find("</script>", bodyStart);
    if (bodyEnd == std::string::npos) {
        return {};
    }
    return std::string_view(content).substr(bodyStart, bodyEnd - bodyStart);
}

size_t CountOccurrences(const std::string& haystack, std::string_view needle) {
    size_t count = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + 1)) {
        ++count;
    }
    return count;
}

}  // namespace

TEST(BenchmarkHtmlReportTest, TheExtraGpuTemperaturesHaveTheirOwnColumnsAndRows) {
    BenchmarkResults results;
    results.profileName = "TestGame";
    BenchmarkFrameRecord record;
    record.gpuHotspotC = 81.5f;
    record.gpuMemTempC = 88.0f;
    results.records.push_back(record);
    results.gpuHotspot = {81.5f, 82.0f, 80.0f, true};
    const std::string content = RenderBenchmarkReport(results);
    EXPECT_NE(content.find("gpuHotspot: [81.5]"), std::string::npos);
    EXPECT_NE(content.find("gpuMemTemp: [88.0]"), std::string::npos);
    EXPECT_NE(content.find("<td>GPU Hotspot Temperature</td>"), std::string::npos);
    EXPECT_EQ(content.find("<td>GPU Memory Temperature</td>"), std::string::npos) << "a sensor never read has no row";
}

TEST(BenchmarkHtmlReportTest, MetaHeaderCarriesTheRunIdentityAsJson) {
    BenchmarkResults results;
    results.profileName = "TestGame";
    results.graphicsApi = "DX12";
    results.frameGenerationKind = "DLSS_FG";
    results.frameGenerationFactor = 3;
    results.frameWidth = 2560;
    results.frameHeight = 1440;
    results.timestampStr = "2026-09-04 12:00:00";
    results.durationSeconds = 10.0f;
    results.totalFrames = 600;
    results.presentationStats.avgFps = 60.0f;
    results.presentationStats.maxFps = 62.0f;
    results.presentationStats.minFps = 45.0f;

    const std::string content = RenderBenchmarkReport(results);
    ASSERT_FALSE(content.empty());

    const std::string_view meta = ExtractMetaBlock(content);
    ASSERT_FALSE(meta.empty()) << "the report has no ce-benchmark-meta block";

    JsonValue parsed;
    const JsonParseResult parsedResult = ParseJson(meta, parsed, JsonLimits{});
    ASSERT_TRUE(parsedResult.ok()) << "meta block is not JSON: " << JsonParseErrorMessage(parsedResult.error)
                                   << " at offset " << parsedResult.offset;
    ASSERT_EQ(parsed.kind, JsonKind::Object);
    EXPECT_EQ(parsed.members.size(), 5u);

    std::string graphicsApi;
    ASSERT_TRUE(parsed.GetString("graphicsApi", graphicsApi));
    EXPECT_EQ(graphicsApi, "DX12");

    const JsonValue* frameGeneration = parsed.Member("frameGeneration");
    ASSERT_NE(frameGeneration, nullptr);
    std::string frameGenerationKind;
    int64_t frameGenerationFactor = 0;
    ASSERT_TRUE(frameGeneration->GetString("kind", frameGenerationKind));
    EXPECT_EQ(frameGenerationKind, "DLSS_FG");
    ASSERT_TRUE(frameGeneration->GetInt("factor", frameGenerationFactor));
    EXPECT_EQ(frameGenerationFactor, 3);

    const JsonValue* resolution = parsed.Member("resolution");
    ASSERT_NE(resolution, nullptr);
    int64_t width = 0;
    int64_t height = 0;
    ASSERT_TRUE(resolution->GetInt("width", width));
    ASSERT_TRUE(resolution->GetInt("height", height));
    EXPECT_EQ(width, 2560);
    EXPECT_EQ(height, 1440);

    std::string productVersion;
    ASSERT_TRUE(parsed.GetString("productVersion", productVersion));
    EXPECT_FALSE(productVersion.empty());

    std::string profile;
    ASSERT_TRUE(parsed.GetString("profile", profile));
    EXPECT_EQ(profile, "TestGame");
}

TEST(BenchmarkHtmlReportTest, MetaHeaderEscapesValuesThatCouldEndItsElement) {
    // A profile name is user text. It may carry markup, an entity start or a quote, and none of them
    // may reach the document as markup or end the JSON string early.
    const std::string hostileProfile = "Evil </script><script>alert(\"x\")&amp;</script>";
    BenchmarkResults results;
    results.profileName = hostileProfile;
    results.graphicsApi = "DX<12>&";
    results.presentationStats.avgFps = 60.0f;

    const std::string content = RenderBenchmarkReport(results);
    ASSERT_FALSE(content.empty());

    // Only the header and the data script may close an element: an escaped value cannot add a third.
    EXPECT_EQ(CountOccurrences(content, "</script>"), 2u);

    const std::string_view meta = ExtractMetaBlock(content);
    ASSERT_FALSE(meta.empty());

    JsonValue parsed;
    const JsonParseResult parsedResult = ParseJson(meta, parsed, JsonLimits{});
    ASSERT_TRUE(parsedResult.ok()) << "meta block is not JSON: " << JsonParseErrorMessage(parsedResult.error)
                                   << " at offset " << parsedResult.offset;

    // Escaped means decodable, not dropped: a reader gets the profile name the run was recorded under.
    std::string profile;
    ASSERT_TRUE(parsed.GetString("profile", profile));
    EXPECT_EQ(profile, hostileProfile);

    std::string graphicsApi;
    ASSERT_TRUE(parsed.GetString("graphicsApi", graphicsApi));
    EXPECT_EQ(graphicsApi, "DX<12>&");
}

TEST(BenchmarkHtmlReportTest, NonFiniteStatsAreWrittenAsNull) {
    const float notANumber = std::numeric_limits<float>::quiet_NaN();
    const float positiveInfinity = std::numeric_limits<float>::infinity();
    const float negativeInfinity = -std::numeric_limits<float>::infinity();

    BenchmarkResults results;
    results.profileName = "TestGame";
    results.presentationStats.avgFps = notANumber;
    results.presentationStats.avgFrameTimeMs = positiveInfinity;
    results.presentationStats.onePercentLowFps = notANumber;
    results.presentationStats.zeroPointOnePercentLowFps = negativeInfinity;
    results.presentationStats.maxFps = positiveInfinity;
    results.presentationStats.minFps = negativeInfinity;
    results.displayStats = results.presentationStats;
    // A sensor summary the sampler marked valid can still hold a NaN sample (ComputeSensorSummary sets `valid` from the
    // mask, not from a finite test), and the table is markup rather than JSON, so the writer has to answer a dash there
    // itself - otherwise the document carries the same bare `nan` token in a cell.
    results.cpuUsage = BenchmarkSensorSummary{notANumber, positiveInfinity, negativeInfinity, true};

    const std::string content = RenderBenchmarkReport(results);
    ASSERT_FALSE(content.empty());

    // Not one bare `nan` or `inf` token anywhere. The report's own script would refuse the document
    // and an extractor would read a token that is not a number, so neither may ever be printed.
    EXPECT_EQ(content.find("nan"), std::string::npos);
    EXPECT_EQ(content.find("inf"), std::string::npos);

    // The values are still there, as the null a consumer already has to handle for a never-sampled
    // metric, in both stats groups.
    EXPECT_EQ(CountOccurrences(content, "avg: null"), 2u);
    EXPECT_EQ(CountOccurrences(content, "max: null"), 2u);
    EXPECT_EQ(CountOccurrences(content, "min: null"), 2u);
    EXPECT_EQ(CountOccurrences(content, "onePct: null"), 2u);

    // Written as null is not the same as readable: the report's own script prints these numbers, and `null.toFixed()`
    // throws on load - which would leave the page blank exactly when a reading was missing. Every number it prints goes
    // through the helper that answers a dash instead, so the document holds exactly one `toFixed` call - the guard's own.
    EXPECT_NE(content.find("function fmt(v, digits)"), std::string::npos) << "the page needs the guard to read its own null";
    EXPECT_EQ(CountOccurrences(content, ".toFixed("), 1u)
        << "one formatted number outside the guard can meet a null and take the whole page down";
    for (const char* stat : {"fmt(st.avg,", "fmt(st.avgMs,", "fmt(st.onePct,", "fmt(st.zeroOnePct,", "fmt(st.max,",
                             "fmt(st.min,"}) {
        EXPECT_NE(content.find(stat), std::string::npos) << stat;
    }
    // The hover readout prints eleven sensor values from the same document, and each goes through the guard too.
    EXPECT_NE(content.find("fmt(DATA.cpu[idx],"), std::string::npos);
    EXPECT_NE(content.find("fmt(fpsVal,"), std::string::npos);
    // And a frame with no value is a gap in the curve, never a point at zero frames per second.
    // isFinite(null) is true in JavaScript, so the test for a gap has to be one for the type.
    EXPECT_NE(content.find("if (typeof fps[i] !== 'number') continue;"), std::string::npos);
    EXPECT_NE(content.find("points.push({ x, y, frame: i })"), std::string::npos)
        << "the crosshair follows the frame it names, not the index of a point with gaps";
}

TEST(BenchmarkHtmlReportTest, NonFiniteFrameColumnsAreWrittenAsNull) {
    // The per-frame columns are part of the same data document as the statistics: one unmeasured sensor reading in one
    // frame makes a browser refuse the whole report, so a frame's NaN and infinity are the null a never-measured value
    // already is - and a measured value beside them keeps its own digits.
    BenchmarkResults results;
    results.profileName = "TestGame";
    BenchmarkFrameRecord record = {};
    record.timeSeconds = 0.016f;
    record.presentationFps = std::numeric_limits<float>::quiet_NaN();
    record.displayFps = std::numeric_limits<float>::infinity();
    record.presentationFrameTimeMs = 16.6f;
    record.cpuUsage = -std::numeric_limits<float>::infinity();
    results.records.push_back(record);

    const std::string content = RenderBenchmarkReport(results);
    ASSERT_FALSE(content.empty());
    EXPECT_EQ(content.find("nan"), std::string::npos);
    EXPECT_EQ(content.find("inf"), std::string::npos);
    EXPECT_NE(content.find("presFps: [null]"), std::string::npos);
    EXPECT_NE(content.find("dispFps: [null]"), std::string::npos);
    EXPECT_NE(content.find("cpu: [null]"), std::string::npos);
    EXPECT_NE(content.find("presMs: [16.60]"), std::string::npos);
}

TEST(BenchmarkManagerTest, StateTransitionsFollowHotkeyCycle) {
    BenchmarkManager& mgr = BenchmarkManager::Get();
    BenchmarkConfig cfg;
    cfg.startDelaySeconds = 0;  // Immediate recording
    cfg.durationSeconds = 0;    // Manual stop
    mgr.Init(cfg, "TestGame");

    // Initial state
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Idle);

    // Press hotkey -> Recording
    mgr.Toggle();
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Recording);
    EXPECT_TRUE(mgr.IsActiveOrShowingResults());

    // Press hotkey again -> Stops recording & shows results (or idle if 0 frames)
    mgr.Toggle();
    // Since 0 frames were recorded in unit test, it returns to Idle cleanly
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Idle);
}

TEST(BenchmarkManagerTest, RunningStatsComputedDuringRecording) {
    BenchmarkManager& mgr = BenchmarkManager::Get();
    BenchmarkConfig cfg;
    cfg.startDelaySeconds = 0;
    cfg.durationSeconds = 0;
    mgr.Init(cfg, "TestGame");

    mgr.Toggle();
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Recording);

    SystemMetrics metrics = {};
    mgr.OnFrame(0, 0.0f, 0.0f, metrics, nullptr);  // a frame nobody could time
    for (int i = 0; i < 20; ++i) {
        mgr.OnFrame(i * 16666, 16.666f, 16.666f, metrics, nullptr);
    }

    BenchmarkStats running = mgr.GetRunningStats(false);
    EXPECT_NEAR(running.avgFps, 60.0f, 1.0f);

    mgr.Toggle();
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Results);

    BenchmarkStats finalStats = mgr.GetRunningStats(false);
    EXPECT_NEAR(finalStats.avgFps, 60.0f, 1.0f);
    EXPECT_NEAR(finalStats.maxFps, 60.0f, 1.0f);
    ASSERT_EQ(mgr.GetResults().records.size(), 21u);
    EXPECT_TRUE(std::isnan(mgr.GetResults().records[0].presentationFps)) << "a gap, not a million frames per second";
    EXPECT_TRUE(std::isnan(mgr.GetResults().records[0].displayFrameTimeMs));

    mgr.Toggle();
    EXPECT_EQ(mgr.GetState(), BenchmarkState::Idle);
}

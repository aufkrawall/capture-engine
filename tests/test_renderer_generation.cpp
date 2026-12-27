// Frame generation in a game's separate renderer process: what the sensor service reports about it
// (captureengine/display_timing/display_timing_generator.h) and what the overlay makes of it
// (hook/metrics/renderer_generation.h).
#include "captureengine/display_timing/display_timing_generator.h"
#include "hook/metrics/performance_metrics.h"
#include "hook/metrics/renderer_generation.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

using ce::renderer_output::Decode;
using ce::renderer_output::Encode;
using ce::renderer_output::Generator;
using ce::renderer_output::NextSequence;
using ce::renderer_output::Report;
using display_timing_presenters::GeneratorOf;
using display_timing_presenters::RendererReports;
using display_timing_presenters::Window;

TEST(RendererOutputTest, AReportSurvivesTheTripAndIsNeverMistakenForNone) {
    const Report sent{84'500, Generator::Fsr, 0x00ABCDEF};
    const Report received = Decode(Encode(sent));
    EXPECT_EQ(received.presentsPer1000s, sent.presentsPer1000s);
    EXPECT_EQ(received.generator, sent.generator);
    EXPECT_EQ(received.sequence, sent.sequence);

    EXPECT_EQ(NextSequence(0x00FF'FFFF), 1u) << "0 is reserved for: no separate renderer";
    EXPECT_NE(Encode({0, Generator::None, NextSequence(0)}), 0u);
}

TEST(RendererGeneratorTest, NamesTheGeneratorByItsModules) {
    EXPECT_EQ(GeneratorOf({}), Generator::None);
    EXPECT_EQ(GeneratorOf({"bridge.exe", "d3d12.dll", "nvngx_dlss.dll", "libxess.dll"}), Generator::None)
        << "upscalers alone generate nothing";
    EXPECT_EQ(GeneratorOf({"AMDXCFFX64.dll"}), Generator::Fsr) << "FSR 4 runs in AMD's driver";
    EXPECT_EQ(GeneratorOf({"amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"}),
              Generator::Fsr);
    EXPECT_EQ(GeneratorOf({"nvngx_dlssg.dll"}), Generator::Dlss);
    EXPECT_EQ(GeneratorOf({"libxess_fg.dll"}), Generator::Xe);
    EXPECT_EQ(GeneratorOf({"sl.dlss_g.dll", "amd_fidelityfx_framegeneration_dx12.dll"}), Generator::Fsr)
        << "a plugin that is only there in case it is needed does not count against a real generator";
    EXPECT_EQ(GeneratorOf({"nvngx_dlssg.dll", "amd_fidelityfx_framegeneration_dx12.dll"}), Generator::Several);
}

TEST(RendererGeneratorTest, ReadsTheModulesOfARealProcess) {
    const auto names = display_timing_presenters::ReadModuleNames(GetCurrentProcessId());
    bool kernel = false;
    for (const std::string& name : names)
        kernel = kernel || _stricmp(name.c_str(), "kernel32.dll") == 0;
    EXPECT_TRUE(kernel);
    EXPECT_TRUE(display_timing_presenters::ReadModuleNames(0).empty());
}

TEST(RendererReportsTest, ReportsTheRateOfTheWindowThatWasMeasured) {
    int reads = 0;
    std::vector<std::string> modules;
    RendererReports reports([&](uint32_t) {
        ++reads;
        return modules;
    });
    Window window;
    window.presenters = {{200, 210}};
    window.durationMs = 2500;  // the service wakes twice a second, so a window is rarely 2 s to the millisecond
    const auto describe = [&](uint32_t renderer) { return Decode(reports.Describe({renderer}, window).at(0)); };
    const Report first = describe(200);
    EXPECT_EQ(first.presentsPer1000s, 84'000u);
    EXPECT_EQ(first.generator, Generator::None);

    // Turned on later: found without a new renderer, and without a module list per window.
    modules = {"amdxcffx64.dll"};
    Report latest = first;
    for (int i = 0; i < 6; ++i) {
        const Report next = describe(200);
        EXPECT_EQ(next.sequence, NextSequence(latest.sequence));
        latest = next;
    }
    EXPECT_EQ(latest.generator, Generator::Fsr);
    EXPECT_EQ(reads, 2);

    describe(201);
    EXPECT_EQ(reads, 3) << "another renderer is asked at once";
}

// With two games at once every report took a number of its own, so each game saw only every second one and never
// compared two neighbouring windows: no frame generation was shown in either.
TEST(RendererReportsTest, GamesFollowedAtTheSameTimeEachSeeEveryWindow) {
    std::vector<uint32_t> asked;
    RendererReports reports([&](uint32_t renderer) {
        asked.push_back(renderer);
        return std::vector<std::string>{renderer == 200 ? "amdxcffx64.dll" : "nvngx_dlssg.dll"};
    });
    Window window;
    window.durationMs = 2000;
    window.presenters = {{200, 168}, {300, 320}};
    // Two overlays follow the first renderer.
    const std::vector<uint32_t> renderers = {200, 300, 200};
    constexpr double kBaseFps[] = {42.0, 40.0, 42.0};
    ce::renderer_generation::Detector detectors[3];
    uint64_t frames[3] = {};
    uint32_t sequence = 0;
    for (int measured = 1; measured <= 5; ++measured) {
        const std::vector<uint64_t> described = reports.Describe(renderers, window);
        ASSERT_EQ(described.size(), renderers.size());
        EXPECT_EQ(described[0], described[2]);
        for (size_t i = 0; i < renderers.size(); ++i) {
            EXPECT_EQ(Decode(described[i]).sequence, NextSequence(sequence)) << "window " << measured;
            frames[i] += static_cast<uint64_t>(kBaseFps[i] * 2.0);
            detectors[i].Observe(described[i], frames[i], measured * 2'000'000ll);
        }
        sequence = Decode(described[0]).sequence;
    }
    EXPECT_EQ(asked, (std::vector<uint32_t>{200, 300})) << "one module list per renderer, not one per change";
    EXPECT_EQ(detectors[0].Current().multiplier, 2);
    EXPECT_EQ(detectors[0].Current().generator, Generator::Fsr);
    EXPECT_EQ(detectors[1].Current().multiplier, 4);
    EXPECT_EQ(detectors[1].Current().generator, Generator::Dlss);
    EXPECT_EQ(detectors[2].Current().multiplier, 2);

    // A window without a report is one the next report does not hide.
    EXPECT_TRUE(reports.Describe({}, window).empty());
    EXPECT_EQ(Decode(reports.Describe({200}, window).at(0)).sequence, NextSequence(NextSequence(sequence)));
}

// A game that presents `fps` frames a second, and the service's report on its renderer every two seconds.
class RendererGenerationTest : public ::testing::Test {
protected:
    RendererGenerationTest() {
        timing_.Reset(42, 77, DisplayTimingStatus::Starting);
        metrics_.SetFrameTimeSource(FrameTimeSource::DisplayChange);
    }

    void Run(int windows, double fps, double rendererFps, Generator generator) {
        for (int i = 0; i < windows; ++i) {
            const int64_t endUs = nowUs_ + 2'000'000;
            const auto stepUs = static_cast<int64_t>(1e6 / fps);
            for (; nowUs_ < endUs; nowUs_ += stepUs) {
                metrics_.Update(nowUs_);
                metrics_.ConsumeDisplayTiming(timing_, nowUs_);
                if (inProcess_ != 0)
                    metrics_.SetFGMetrics(0.0f, 0.0f, inProcess_, inProcess_ >= 2 ? 1 : 0);
            }
            sequence_ = NextSequence(sequence_);
            timing_.rendererOutput.store(
                Encode({static_cast<uint32_t>(rendererFps * 1000.0), generator, sequence_}));
        }
        // The last report is read with the next frame.
        metrics_.Update(nowUs_);
        metrics_.ConsumeDisplayTiming(timing_, nowUs_);
    }

    PerformanceMetrics metrics_;
    SharedDisplayTiming timing_;
    int64_t nowUs_ = 1'000'000;
    uint32_t sequence_ = 0;
    int inProcess_ = 0;  // the factor the game's own process publishes every frame; 0: it publishes nothing
};

TEST_F(RendererGenerationTest, ShowsTheFullRateOfFsrInTheRenderer) {
    // Revert: 42 fps and no frame generation, although the renderer put 84 frames a second on the screen.
    Run(4, 42.0, 84.0, Generator::Fsr);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 2);
    EXPECT_STREQ(metrics_.GetFGTypeLabel(), "FSR FG");
    EXPECT_NEAR(metrics_.GetFGBaseFPS(), 42.0f, 1.0f);
    EXPECT_NEAR(metrics_.GetFGOutputFPS(), 84.0f, 1.0f);
}

TEST_F(RendererGenerationTest, FollowsTheFactorAndTheSwitchOff) {
    Run(4, 40.0, 160.0, Generator::Dlss);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 4);
    EXPECT_STREQ(metrics_.GetFGTypeLabel(), "DLSS FG");
    Run(3, 60.0, 60.0, Generator::Dlss);
    EXPECT_FALSE(metrics_.IsFGActive()) << "a loaded generator that generates nothing";
    Run(3, 40.0, 80.0, Generator::Several);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 2);
    EXPECT_STREQ(metrics_.GetFGTypeLabel(), "FG") << "two are loaded and nothing says which one works";
}

TEST_F(RendererGenerationTest, OneWindowOrAnUnevenRateDecidesNothing) {
    Run(2, 50.0, 50.0, Generator::Fsr);
    Run(1, 50.0, 100.0, Generator::Fsr);
    EXPECT_FALSE(metrics_.IsFGActive()) << "one window is a scene change";
    Run(1, 50.0, 50.0, Generator::Fsr);
    Run(4, 50.0, 78.0, Generator::Fsr);
    EXPECT_FALSE(metrics_.IsFGActive()) << "1.56 is no factor";
    Run(4, 50.0, 100.0, Generator::Fsr);
    ASSERT_TRUE(metrics_.IsFGActive());
    Run(1, 50.0, 78.0, Generator::Fsr);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 2) << "nor does it end one";
}

TEST_F(RendererGenerationTest, RepeatedPicturesWithoutAGeneratorAreNotFrameGeneration) {
    Run(5, 60.0, 120.0, Generator::None);
    EXPECT_FALSE(metrics_.IsFGActive());
}

TEST_F(RendererGenerationTest, EndsWithTheRenderer) {
    Run(4, 42.0, 84.0, Generator::Fsr);
    ASSERT_TRUE(metrics_.IsFGActive());
    timing_.Reset(42, 0, DisplayTimingStatus::Starting);
    metrics_.ConsumeDisplayTiming(timing_, nowUs_ + 1000);
    EXPECT_FALSE(metrics_.IsFGActive());

    Run(4, 42.0, 84.0, Generator::Fsr);
    ASSERT_TRUE(metrics_.IsFGActive());
    metrics_.ConsumeDisplayTiming(timing_, nowUs_ + 11'000'000);
    EXPECT_FALSE(metrics_.IsFGActive()) << "the service stopped reporting";
}

TEST_F(RendererGenerationTest, TheGamesOwnGeneratorHasTheFirstWord) {
    inProcess_ = 1;
    Run(4, 42.0, 84.0, Generator::Fsr);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 2) << "a game that generates nothing itself does not hide the renderer's";
    inProcess_ = 3;
    Run(2, 42.0, 84.0, Generator::Fsr);
    EXPECT_EQ(metrics_.GetFGMultiplier(), 3);
    EXPECT_STREQ(metrics_.GetFGTypeLabel(), "DLSS FG");
}

}  // namespace

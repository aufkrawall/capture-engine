// The DLSS FG factor on the overlay and in the limiter while generation turns on and off, while the base rate changes,
// and while the screen does not show every generated frame. A fixed factor must never read as another one: a game set to
// 4x showed 2x, 5x and 6x in between and changed the factor 512 times in seven seconds (session 20261220_154614); 6x
// showed 2x to 5x (session 20261220_214808).

#include <gtest/gtest.h>

#include "hook/fg/fg_detection.h"
#include "hook/metrics/generator_factor_measurement.h"
#include "hook/metrics/performance_metrics.h"
#include "hook/overlay/overlay_metrics_publisher.h"

#include <array>
#include <cstdint>
#include <set>

namespace {

constexpr int64_t kBaseIntervalUs = 16'668;  // 60 fps

// Drives metrics, publication and the factor's owner the way a running game does, on a clock of its own.
class FactorScenario {
public:
    FactorScenario(int request, bool evaluationsSeen) : request_(request), evaluationsSeen_(evaluationsSeen) {
        timing_.Reset(1, 1, DisplayTimingStatus::Active);
        g_FGCompat.SetDLSSFGActive(false);
        g_FGCompat.SetDLSSGHealthIdle(false);
    }
    ~FactorScenario() {
        g_FGCompat.SetDLSSFGActive(false);
    }
    FactorScenario(const FactorScenario&) = delete;
    FactorScenario& operator=(const FactorScenario&) = delete;

    void Enable() {
        active_ = true;
        g_FGCompat.SetDLSSFGActive(true, request_);
        Publish();
    }
    void Disable() {
        active_ = false;
        g_FGCompat.SetDLSSFGActive(false);
        Publish();
    }

    // `outputs` per source frame, as the runtime generates and evaluates them; `shown` is how many reach the screen.
    void Run(int frames, int outputs, int shown, bool composed = false, int64_t baseIntervalUs = kBaseIntervalUs) {
        for (int frame = 0; frame < frames; ++frame) {
            const void* token = &tokens_[static_cast<size_t>(frame) % tokens_.size()];
            metrics_.ObserveApplicationTagFrame(nowUs_, 0, token, true, false);
            // The game restates its option every frame.
            if (active_)
                g_FGCompat.SetDLSSFGMultiplier(request_);
            if (active_ && evaluationsSeen_ && outputs >= 2)
                g_FGCompat.NoteDLSSFGRuntimeMultiplier(outputs);
            for (int output = 1; output <= shown; ++output) {
                const int64_t screenUs = nowUs_ + baseIntervalUs * output / shown;
                timing_.Publish(screenUs, screenUs, screenUs - 1'000, true, 0, composed);
                metrics_.ConsumeDisplayTiming(timing_, screenUs);
                Publish();
            }
            nowUs_ += baseIntervalUs;
        }
    }

    // Every factor anything could have read while DLSS FG was on.
    const std::set<int>& Factors() const {
        return factors_;
    }

private:
    void Publish() {
        ce::overlay_metrics::PublishOverlayFGMetrics(
            &metrics_, {
                           .effectiveFGActive = active_,
                           .runtimeMode = active_ ? ce::fg_runtime::RuntimeMode::kDLSSFG
                                                  : ce::fg_runtime::RuntimeMode::kOff,
                           .outputFPS = active_ ? 240.0f : 0.0f,
                           .baseFPS = active_ ? 60.0f : 0.0f,
                           .multiplier = active_ ? g_FGCompat.GetDLSSFGMultiplier() : 1,
                           .publicationSource = "test",
                       });
        if (active_) {
            factors_.insert(metrics_.GetFGMultiplier());
            factors_.insert(g_FGCompat.GetDLSSFGMultiplier());
        }
    }

    PerformanceMetrics metrics_;
    SharedDisplayTiming timing_{};
    std::array<uint8_t, 6> tokens_{};
    std::set<int> factors_;
    int request_;
    bool evaluationsSeen_;
    bool active_ = false;
    int64_t nowUs_ = 50'000'000;
};

class DlssFactorTransitionTest : public ::testing::TestWithParam<std::tuple<int, bool>> {};

// Generation starts some frames after the option and stops some frames before it, so both windows mix single and
// generated frames.
TEST_P(DlssFactorTransitionTest, AFixedFactorNeverReadsAsAnother) {
    const auto [factor, evaluationsSeen] = GetParam();
    FactorScenario game(factor, evaluationsSeen);
    game.Run(60, 1, 1);
    for (int toggle = 0; toggle < 3; ++toggle) {
        game.Enable();
        game.Run(24, 1, 1);
        game.Run(200, factor, factor);
        game.Run(40, 1, 1);  // a menu: still on, nothing generated
        game.Run(200, factor, factor);
        game.Run(24, 1, 1);
        game.Disable();
        game.Run(60, 1, 1);
    }
    EXPECT_EQ(game.Factors(), std::set<int>{factor});
}

TEST_P(DlssFactorTransitionTest, AChangedBaseRateIsNoOtherFactor) {
    const auto [factor, evaluationsSeen] = GetParam();
    FactorScenario game(factor, evaluationsSeen);
    game.Enable();
    for (const int64_t baseIntervalUs : {16'668, 11'112, 33'336, 12'000, 24'000}) {
        game.Run(150, factor, factor, false, baseIntervalUs);
    }
    EXPECT_EQ(game.Factors(), std::set<int>{factor});
}

// 4x of 48 fps composed at 144 Hz shows exactly three pictures for each source frame.
TEST_P(DlssFactorTransitionTest, TheCompositorsRateIsNoFactor) {
    const auto [factor, evaluationsSeen] = GetParam();
    FactorScenario game(factor, evaluationsSeen);
    game.Enable();
    game.Run(300, factor, factor - 1, /*composed=*/true, 20'832);
    game.Run(300, factor, factor);
    EXPECT_EQ(game.Factors(), std::set<int>{factor});
}

INSTANTIATE_TEST_SUITE_P(Factors, DlssFactorTransitionTest,
                         ::testing::Combine(::testing::Values(3, 4, 6), ::testing::Bool()),
                         [](const auto& info) {
                             return std::to_string(std::get<0>(info.param)) + "x" +
                                    (std::get<1>(info.param) ? "WithEvaluations" : "WithoutEvaluations");
                         });

TEST(DlssFactorAuthorityTest, EvaluationsStandWhenGeneratedFramesNeverReachTheScreen) {
    FactorScenario game(4, /*evaluationsSeen=*/true);
    game.Enable();
    game.Run(300, 4, 3);
    EXPECT_EQ(game.Factors(), std::set<int>{4});
}

// Dynamic MFG: the runtime's evaluations name each change at once, whatever the game asked for.
TEST(DlssFactorAuthorityTest, EvaluatedChangesShowWithoutWaitingForAProof) {
    FactorScenario game(2, /*evaluationsSeen=*/true);
    game.Enable();
    game.Run(1, 4, 4);
    EXPECT_EQ(g_FGCompat.GetDLSSFGMultiplier(), 4);
    game.Run(1, 3, 3);
    EXPECT_EQ(g_FGCompat.GetDLSSFGMultiplier(), 3);
}

// Five pictures for two source frames fit no factor. Each way into and out of a menu passes 2x on the way to 1x, and
// those readings must not add up to a proof over many menus.
TEST(DlssFactorAuthorityTest, ManyMenusDoNotAddUpToAProof) {
    constexpr int64_t kSourceUs = 16'668;
    constexpr int64_t kOutputUs = kSourceUs * 2 / 5;
    ce::system_latency::GeneratorFactorMeasurement measurement;
    for (int menu = 0; menu < 50; ++menu) {
        for (int frame = 0; frame < 60; ++frame)
            measurement.Observe(kSourceUs, kSourceUs);
        for (int output = 0; output < 100; ++output)
            measurement.Observe(kOutputUs, kSourceUs);
        ASSERT_EQ(measurement.Proven(), 0) << "menu " << menu;
    }
}

// Readings that fit no factor only pause a proof: Horizon's real 3x reads about 2.6x now and then (session dargo8).
TEST(DlssFactorAuthorityTest, ReadingsBetweenFactorsDoNotRestartAProof) {
    constexpr int64_t kSourceUs = 13'000;
    ce::system_latency::GeneratorFactorMeasurement measurement;
    for (int stretch = 0; stretch < 4; ++stretch) {
        for (int output = 0; output < 90; ++output)
            measurement.Observe(kSourceUs / 3, kSourceUs);
        for (int output = 0; output < 40; ++output)
            measurement.Observe(kSourceUs * 10 / 26, kSourceUs);
    }
    EXPECT_EQ(measurement.Proven(), 3);
}

// Horizon with a wrapper that generates 3x for a requested 2x, and no evaluation CE can see.
TEST(DlssFactorAuthorityTest, WithoutEvaluationsASteadyMeasurementCorrectsTheRequest) {
    FactorScenario game(2, /*evaluationsSeen=*/false);
    game.Enable();
    game.Run(24, 1, 1);
    game.Run(200, 3, 3);
    EXPECT_EQ(g_FGCompat.GetDLSSFGMultiplier(), 3);
    EXPECT_EQ(game.Factors(), (std::set<int>{2, 3}));
}

// A brief menu pause (1x output) must not clear a proven factor, while a sustained drop to 1x
// must clear Proven() so diagnostics and divergence logs do not report the old factor forever.
TEST(DlssFactorAuthorityTest, ProvenFactorSurvivesBriefMenuAndClearsAfterSustainedOneX) {
    constexpr int64_t kSourceUs = 16'668;
    ce::system_latency::GeneratorFactorMeasurement measurement;
    for (int output = 0; output < ce::system_latency::GeneratorFactorMeasurement::kProvingSourceFrames * 3 + 32;
         ++output) {
        measurement.Observe(kSourceUs / 3, kSourceUs);
    }
    ASSERT_EQ(measurement.Proven(), 3);

    // Brief 40-frame 1x pause keeps proven_.
    for (int frame = 0; frame < 40; ++frame)
        measurement.Observe(kSourceUs, kSourceUs);
    EXPECT_EQ(measurement.Proven(), 3);

    // Returning to 3x resets the 1x counter.
    for (int output = 0; output < 32; ++output)
        measurement.Observe(kSourceUs / 3, kSourceUs);
    EXPECT_EQ(measurement.Proven(), 3);

    // Sustained 1x output clears proven_ once the cadence window turns over plus kProvingSourceFrames.
    for (int frame = 0; frame < ce::system_latency::GeneratorFactorMeasurement::kProvingSourceFrames + 32; ++frame)
        measurement.Observe(kSourceUs, kSourceUs);
    EXPECT_EQ(measurement.Proven(), 0);
}

}  // namespace

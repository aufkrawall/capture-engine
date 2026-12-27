#include <gtest/gtest.h>

#include <atomic>

#include "mediaengine/video/sdr_white_level.h"

namespace {

const auto kDisplay = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x10));
const auto kOtherDisplay = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x20));

struct Slider {
    std::atomic<float> nits{200.0f};
    std::atomic<bool> silent{false};
    std::atomic<int> asked{0};

    SdrWhiteLevel::Ask Ask() {
        return [this](HMONITOR monitor, float* answer) {
            ++asked;
            *answer = monitor == kOtherDisplay ? 480.0f : nits.load();
            return !silent.load();
        };
    }
};

}  // namespace

// The level was asked for once per display and recording: cursor and desktop kept the brightness of the start.
TEST(SdrWhiteLevelTest, TheSliderIsFollowedWhileTheRecordingRuns) {
    Slider slider;
    SdrWhiteLevel level(slider.Ask());
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 1000), 200.0f);
    slider.nits = 320.0f;
    for (uint64_t ms = 1000; ms < 1000 + SdrWhiteLevel::kAskAgainMs; ms += 7)
        EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, ms), 200.0f);
    level.Finish();
    EXPECT_EQ(slider.asked, 1) << "not with every frame";

    level.NitsOf(kDisplay, 1000 + SdrWhiteLevel::kAskAgainMs);
    level.Finish();
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 1000 + SdrWhiteLevel::kAskAgainMs + 1), 320.0f);
    EXPECT_EQ(slider.asked, 2);
}

TEST(SdrWhiteLevelTest, AnotherDisplayCountsFromItsFirstFrame) {
    Slider slider;
    SdrWhiteLevel level(slider.Ask());
    level.NitsOf(kDisplay, 1000);
    level.NitsOf(kDisplay, 3000);
    level.Finish();  // an answer for the display the game leaves now
    EXPECT_FLOAT_EQ(level.NitsOf(kOtherDisplay, 3001), 480.0f);
    EXPECT_FLOAT_EQ(level.NitsOf(kOtherDisplay, 3002), 480.0f);
}

TEST(SdrWhiteLevelTest, NoAnswerKeepsWhatWasKnown) {
    Slider slider;
    slider.silent = true;
    SdrWhiteLevel level(slider.Ask());
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 1000), SdrWhiteLevel::kUnknownNits);
    slider.silent = false;
    level.NitsOf(kDisplay, 2000);
    level.Finish();
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 2001), 200.0f);

    slider.silent = true;
    level.NitsOf(kDisplay, 3001);
    level.Finish();
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3002), 200.0f);
    level.Forget();
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3003), SdrWhiteLevel::kUnknownNits) << "the next recording asks anew";
}

TEST(SdrWhiteLevelTest, LevelsStayInTheRangeTheSliderHas) {
    Slider slider;
    slider.nits = 5.0f;
    SdrWhiteLevel level(slider.Ask());
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 1000), 80.0f);
}

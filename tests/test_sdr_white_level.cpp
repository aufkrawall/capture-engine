#include <gtest/gtest.h>

#include <atomic>
#include <future>

#include "hang_limit.h"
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

// Back on the first display, an answer from before the change replaced the level that had just been asked for.
TEST(SdrWhiteLevelTest, AnAnswerFromBeforeTheDisplayChangedTwiceDoesNotCount) {
    Slider slider;
    SdrWhiteLevel level(slider.Ask());
    level.NitsOf(kDisplay, 1000);
    level.NitsOf(kDisplay, 3000);
    level.Finish();  // 200 nits, not looked at yet
    slider.nits = 320.0f;
    EXPECT_FLOAT_EQ(level.NitsOf(kOtherDisplay, 3001), 480.0f);
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3002), 320.0f);
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3003), 320.0f);
}

TEST(SdrWhiteLevelTest, NorDoesOneThatIsStillOnItsWay) {
    std::promise<void> asked;
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::atomic<int> questions{0};
    std::atomic<bool> hung{false};
    SdrWhiteLevel level([&](HMONITOR monitor, float* nits) {
        const int question = ++questions;
        *nits = monitor == kOtherDisplay ? 480.0f : question == 1 ? 200.0f : question == 2 ? 240.0f : 320.0f;
        if (question == 2) {  // the one on the pool thread
            asked.set_value();
            hung = released.wait_for(ce::test_support::kHangLimit) != std::future_status::ready;
        }
        return true;
    });
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 1000), 200.0f);
    level.NitsOf(kDisplay, 3000);
    const bool started = asked.get_future().wait_for(ce::test_support::kHangLimit) == std::future_status::ready;
    EXPECT_TRUE(started);
    EXPECT_FLOAT_EQ(level.NitsOf(kOtherDisplay, 3001), 480.0f);
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3002), 320.0f);
    release.set_value();
    level.Finish();
    EXPECT_FALSE(hung);
    EXPECT_FLOAT_EQ(level.NitsOf(kDisplay, 3003), 320.0f);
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

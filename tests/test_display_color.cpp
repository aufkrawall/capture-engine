#include <gtest/gtest.h>

#include "captureengine/media/display_color.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "tests/hang_limit.h"

namespace dc = ce::display_color;

namespace {

const auto kGameMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x10));
const auto kOtherMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x20));

struct Windows {
    std::vector<DXGI_OUTPUT_DESC1> displays;
    bool answers = true;
    HMONITOR silent = nullptr;  // Windows describes all but this one
    bool changed = true;
    int listed = 0;

    void Set(HMONITOR monitor, bool hdr) {
        DXGI_OUTPUT_DESC1 display{};
        display.Monitor = monitor;
        display.ColorSpace = hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        std::erase_if(displays, [monitor](const DXGI_OUTPUT_DESC1& known) { return known.Monitor == monitor; });
        displays.push_back(display);
        changed = true;
    }
};

class FakeOutputs final : public dc::Outputs {
public:
    explicit FakeOutputs(Windows& windows) : windows_(windows) {}
    bool IsCurrent() override { return !windows_.changed; }
    bool List(std::vector<DXGI_OUTPUT_DESC1>& outputs) override {
        ++windows_.listed;
        windows_.changed = false;
        if (windows_.answers)
            outputs = windows_.displays;
        std::erase_if(outputs, [this](const DXGI_OUTPUT_DESC1& output) { return output.Monitor == windows_.silent; });
        return windows_.answers && !windows_.silent;
    }

private:
    Windows& windows_;
};

}  // namespace

// The screen capture used to look every two seconds and recorded with the old colours until then.
TEST(DisplayColorTest, AnHdrSwitchShowsWithTheNextQuestion) {
    Windows windows;
    windows.Set(kGameMonitor, false);
    windows.Set(kOtherMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kSdr);
    EXPECT_EQ(displays.ModeOf(kOtherMonitor, 1000), dc::Mode::kHdr);

    windows.Set(kGameMonitor, true);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kHdr);
    windows.Set(kGameMonitor, false);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kSdr);
}

TEST(DisplayColorTest, WindowsIsAskedOnceWhileNothingChanges) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    for (uint64_t frame = 0; frame < 500; ++frame)
        EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000 + frame * 7), dc::Mode::kHdr);
    EXPECT_EQ(windows.listed, 1);

    displays.AskAgain();
    EXPECT_TRUE(displays.HasPendingChange(kGameMonitor, true));
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 9000), dc::Mode::kHdr);
    EXPECT_FALSE(displays.HasPendingChange(kGameMonitor, true));
    EXPECT_EQ(windows.listed, 2);

    windows.Set(kGameMonitor, false);
    EXPECT_TRUE(displays.HasPendingChange(kGameMonitor, true)) << "callback path detects DXGI change without calling List";
    EXPECT_EQ(windows.listed, 2);
}

TEST(DisplayColorTest, HasPendingChangeReportsTrueWhileListRunsOnAnotherThread) {
    class BlockingOutputs final : public dc::Outputs {
    public:
        bool IsCurrent() override { return true; }
        bool List(std::vector<DXGI_OUTPUT_DESC1>& outputs) override {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                entered_ = true;
            }
            cv_.notify_all();
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, ce::test_support::kHangLimit, [&] { return release_; });
            DXGI_OUTPUT_DESC1 display{};
            display.Monitor = kGameMonitor;
            display.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            outputs.push_back(display);
            return true;
        }
        void WaitEntered() {
            std::unique_lock<std::mutex> lock(mutex_);
            ASSERT_TRUE(cv_.wait_for(lock, ce::test_support::kHangLimit, [&] { return entered_; }));
        }
        void Release() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                release_ = true;
            }
            cv_.notify_all();
        }

    private:
        std::mutex mutex_;
        std::condition_variable cv_;
        bool entered_ = false;
        bool release_ = false;
    };

    auto raw = std::make_unique<BlockingOutputs>();
    BlockingOutputs* outputs = raw.get();
    dc::Displays displays(std::move(raw));
    std::thread refresher([&] { EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kHdr); });
    outputs->WaitEntered();
    EXPECT_TRUE(displays.HasPendingChange(kGameMonitor, true)) << "frame callback must hold back while another thread refreshes";
    outputs->Release();
    refresher.join();
    EXPECT_FALSE(displays.HasPendingChange(kGameMonitor, true));
}

// A failed question used to mean SDR.
TEST(DisplayColorTest, NoAnswerKeepsWhatWasKnownAndIsAskedForAgain) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    ASSERT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kHdr);

    windows.answers = false;
    windows.Set(kGameMonitor, false);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1100), dc::Mode::kHdr);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1101), dc::Mode::kHdr);
    EXPECT_EQ(windows.listed, 2) << "not with every frame";
    windows.answers = true;
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1200), dc::Mode::kSdr) << "Windows reports no further change, but owes the answer";
}

// One adapter that cannot be asked used to end the list, and the displays of the others stayed what they were.
TEST(DisplayColorTest, OneSilentDisplayDoesNotHoldUpTheOthers) {
    Windows windows;
    windows.Set(kGameMonitor, false);
    windows.Set(kOtherMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    ASSERT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kSdr);

    windows.silent = kOtherMonitor;
    windows.Set(kOtherMonitor, false);
    windows.Set(kGameMonitor, true);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1100), dc::Mode::kHdr);
    EXPECT_EQ(displays.ModeOf(kOtherMonitor, 1100), dc::Mode::kHdr) << "what it was last";
}

TEST(DisplayColorTest, APartialRefreshOnlyConfirmsTheDisplaysThatAnswered) {
    Windows windows;
    windows.Set(kGameMonitor, false);
    windows.Set(kOtherMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    DXGI_OUTPUT_DESC1 desc{};
    ASSERT_TRUE(displays.Describe(kGameMonitor, desc, 1000));

    windows.silent = kGameMonitor;
    windows.Set(kGameMonitor, true);
    EXPECT_FALSE(displays.Describe(kGameMonitor, desc, 1100));
    EXPECT_TRUE(displays.HasPendingChange(kGameMonitor, false));
    EXPECT_FALSE(displays.HasPendingChange(kOtherMonitor, true));
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1101), dc::Mode::kSdr) << "last known mode is still available";
    ASSERT_TRUE(displays.Describe(kOtherMonitor, desc, 1101));
    EXPECT_TRUE(dc::IsHdr(desc.ColorSpace));
    EXPECT_EQ(windows.listed, 2);

    // A second switch before the retry must still invalidate the responding display.
    windows.Set(kOtherMonitor, false);
    EXPECT_TRUE(displays.HasPendingChange(kOtherMonitor, true));
    ASSERT_TRUE(displays.Describe(kOtherMonitor, desc, 1102));
    EXPECT_FALSE(dc::IsHdr(desc.ColorSpace));
    EXPECT_TRUE(displays.HasPendingChange(kOtherMonitor, true)) << "the old pool is still HDR";
    EXPECT_FALSE(displays.HasPendingChange(kOtherMonitor, false));
    windows.silent = nullptr;
    ASSERT_TRUE(displays.Describe(kGameMonitor, desc, 1202));
    EXPECT_FALSE(displays.HasPendingChange(kGameMonitor, true));
    EXPECT_TRUE(dc::IsHdr(desc.ColorSpace));
}

// Windows gives the handle of a display that was unplugged to another one later.
TEST(DisplayColorTest, ADisplayThatIsGoneIsNotRemembered) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    windows.Set(kOtherMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    ASSERT_EQ(displays.ModeOf(kOtherMonitor, 1000), dc::Mode::kHdr);
    windows.displays.clear();
    windows.Set(kGameMonitor, true);
    EXPECT_EQ(displays.ModeOf(kOtherMonitor, 1000), dc::Mode::kUnknown);
    EXPECT_EQ(displays.ModeOf(kGameMonitor, 1000), dc::Mode::kHdr);
}

TEST(DisplayColorTest, AnUnknownMonitorHasNoDescription) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    DXGI_OUTPUT_DESC1 description{};
    EXPECT_FALSE(displays.Describe(kOtherMonitor, description, 1000));
    EXPECT_FALSE(displays.Describe(nullptr, description, 1000));
    EXPECT_EQ(displays.ModeOf(kOtherMonitor, 1000), dc::Mode::kUnknown) << "not the same as SDR";
    EXPECT_EQ(displays.ModeOf(nullptr, 1000), dc::Mode::kUnknown);
}

// The real displays of the PC the tests run on; without one there is nothing to describe.
TEST(DisplayColorTest, ThePrimaryDisplayIsDescribedByDxgi) {
    const HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    dc::Displays displays;
    DXGI_OUTPUT_DESC1 description{};
    if (!displays.Describe(primary, description))
        GTEST_SKIP() << "no DXGI output for the primary monitor";
    EXPECT_EQ(description.Monitor, primary);
    EXPECT_GT(description.BitsPerColor, 0u);
}

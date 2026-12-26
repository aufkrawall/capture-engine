#include <gtest/gtest.h>

#include "captureengine/media/display_color.h"

#include <memory>
#include <vector>

namespace dc = ce::display_color;

namespace {

const auto kGameMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x10));
const auto kOtherMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x20));

struct Windows {
    std::vector<DXGI_OUTPUT_DESC1> displays;
    bool answers = true;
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
        return windows_.answers;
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
    EXPECT_FALSE(displays.IsHdr(kGameMonitor, 1000));
    EXPECT_TRUE(displays.IsHdr(kOtherMonitor, 1000));

    windows.Set(kGameMonitor, true);
    EXPECT_TRUE(displays.IsHdr(kGameMonitor, 1000));
    windows.Set(kGameMonitor, false);
    EXPECT_FALSE(displays.IsHdr(kGameMonitor, 1000));
}

TEST(DisplayColorTest, WindowsIsAskedOnceWhileNothingChanges) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    for (uint64_t frame = 0; frame < 500; ++frame)
        EXPECT_TRUE(displays.IsHdr(kGameMonitor, 1000 + frame * 7));
    EXPECT_EQ(windows.listed, 1);

    displays.AskAgain();
    EXPECT_TRUE(displays.IsHdr(kGameMonitor, 9000));
    EXPECT_EQ(windows.listed, 2);
}

// A failed question used to mean SDR.
TEST(DisplayColorTest, NoAnswerKeepsWhatWasKnownAndIsAskedForAgain) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    ASSERT_TRUE(displays.IsHdr(kGameMonitor, 1000));

    windows.answers = false;
    windows.Set(kGameMonitor, false);
    EXPECT_TRUE(displays.IsHdr(kGameMonitor, 1100));
    EXPECT_TRUE(displays.IsHdr(kGameMonitor, 1101));
    EXPECT_EQ(windows.listed, 2) << "not with every frame";
    windows.answers = true;
    EXPECT_FALSE(displays.IsHdr(kGameMonitor, 1200)) << "Windows reports no further change, but owes the answer";
}

TEST(DisplayColorTest, AnUnknownMonitorHasNoDescription) {
    Windows windows;
    windows.Set(kGameMonitor, true);
    dc::Displays displays(std::make_unique<FakeOutputs>(windows));
    DXGI_OUTPUT_DESC1 description{};
    EXPECT_FALSE(displays.Describe(kOtherMonitor, description, 1000));
    EXPECT_FALSE(displays.Describe(nullptr, description, 1000));
    EXPECT_FALSE(displays.IsHdr(kOtherMonitor, 1000));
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

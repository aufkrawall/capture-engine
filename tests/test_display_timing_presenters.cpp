// Whose display times are published when the hooked game presents nothing itself
// (captureengine/display_timing/display_timing_presenters.h).
#include "captureengine/display_timing/display_timing_presenters.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace {

using display_timing_presenters::Census;
using display_timing_presenters::kMaxProcesses;
using display_timing_presenters::kSustainedPresents;
using display_timing_presenters::kWindowMs;
using display_timing_presenters::ProcessTree;
using display_timing_presenters::RendererSearch;
using display_timing_presenters::Window;

constexpr uint32_t kGame = 100;
constexpr uint32_t kRenderer = 200;
constexpr uint32_t kDesktop = 300;

ProcessTree Tree(std::vector<ProcessTree::Entry> entries, std::map<uint32_t, uint64_t> started) {
    return ProcessTree(std::move(entries), [started = std::move(started)](uint32_t processId) {
        const auto found = started.find(processId);
        return found == started.end() ? uint64_t{0} : found->second;
    });
}

ProcessTree GameWithRenderer() {
    return Tree({{1, 0, "explorer.exe"}, {kGame, 1, "game.exe"}, {kRenderer, kGame, "bridge.exe"},
                 {kDesktop, 1, "dwm.exe"}},
                {{1, 10}, {kGame, 20}, {kRenderer, 30}, {kDesktop, 5}});
}

class RendererSearchTest : public ::testing::Test {
protected:
    // The renderer one finished window leads to.
    uint32_t Step(std::vector<display_timing_presenters::Presenter> presenters) {
        Window window;
        window.presenters = std::move(presenters);
        std::vector<DisplayTimingTarget> targets = {{kGame, announced_, nullptr}};
        nowMs_ += kWindowMs;
        search_.Resolve(targets, window, nowMs_);
        return targets[0].rendererPid;
    }
    uint32_t BetweenWindows() {
        std::vector<DisplayTimingTarget> targets = {{kGame, announced_, nullptr}};
        search_.Resolve(targets, std::nullopt, nowMs_);
        return targets[0].rendererPid;
    }

    ProcessTree tree_ = GameWithRenderer();
    int captures_ = 0;
    uint32_t announced_ = 0;
    uint64_t nowMs_ = 1000;
    RendererSearch search_{[this] {
        ++captures_;
        return tree_;
    }};
};

TEST_F(RendererSearchTest, FollowsTheChildThatPresentsForASilentGame) {
    // Revert: the service followed the game's own process ID only, which no display event ever carried.
    EXPECT_EQ(Step({{kRenderer, 85}, {kDesktop, 240}}), kRenderer);
    EXPECT_EQ(BetweenWindows(), kRenderer) << "the answer stands until the next window";
    EXPECT_EQ(Step({{kDesktop, 240}}), kRenderer) << "a renderer that loads a level is still the renderer";
}

TEST_F(RendererSearchTest, AGameThatPresentsIsFollowedItself) {
    EXPECT_EQ(Step({{kGame, 80}, {kRenderer, 85}}), 0u);
    EXPECT_EQ(captures_, 0) << "and costs no process list";
    EXPECT_EQ(Step({{kRenderer, 85}}), kRenderer);
    EXPECT_EQ(Step({{kGame, kSustainedPresents}, {kRenderer, 85}}), 0u) << "it takes over as soon as it presents";
}

TEST_F(RendererSearchTest, OnlyAProcessTheGameStartedIsItsRenderer) {
    EXPECT_EQ(Step({{kDesktop, 240}}), 0u);
    EXPECT_EQ(Step({{kRenderer, kSustainedPresents - 1}}), 0u) << "a few presents are a splash screen";
    // The game's process ID was somebody else's when this program was started.
    tree_ = Tree({{kGame, 1, "game.exe"}, {kRenderer, kGame, "other.exe"}}, {{kGame, 20}, {kRenderer, 10}});
    EXPECT_EQ(Step({{kRenderer, 85}}), 0u);
    tree_ = Tree({{kGame, 1, "game.exe"}, {kRenderer, kGame, "other.exe"}}, {{kGame, 20}});
    EXPECT_EQ(Step({{kRenderer, 85}}), 0u) << "an age that cannot be read proves nothing";
}

TEST_F(RendererSearchTest, FindsARendererStartedThroughAHelperAndItsReplacement) {
    tree_ = Tree({{kGame, 1, "game.exe"}, {150, kGame, "helper.exe"}, {kRenderer, 150, "bridge.exe"}},
                 {{kGame, 20}, {150, 25}, {kRenderer, 30}});
    EXPECT_EQ(Step({{kRenderer, 85}}), kRenderer);
    tree_ = Tree({{kGame, 1, "game.exe"}, {201, kGame, "bridge.exe"}}, {{kGame, 20}, {201, 40}});
    EXPECT_EQ(Step({{201, 85}}), 201u) << "the first one is gone";
}

TEST_F(RendererSearchTest, ARendererTheHookAnnouncedIsKept) {
    announced_ = 777;
    EXPECT_EQ(Step({{kRenderer, 85}}), 777u);
    EXPECT_EQ(captures_, 0);
}

TEST(PresenterCensusTest, CountsAFrameOnceAndStartsEachWindowEmpty) {
    Census census;
    census.ObserveRuntimePresent(kGame, 0);
    EXPECT_FALSE(census.TakeWindow(1000)) << "the first window starts here";
    for (int i = 0; i < 5; ++i) {
        census.ObserveRuntimePresent(kGame, 0);
        census.ObservePresentPacket(kGame);
        census.ObservePresentPacket(kRenderer);  // DirectDraw: no runtime event
    }
    EXPECT_FALSE(census.TakeWindow(1000 + kWindowMs - 1));
    const auto window = census.TakeWindow(1000 + kWindowMs);
    if (!window)
        FAIL() << "missing first complete presentation window";
    EXPECT_EQ(window->PresentsOf(kGame), 5u);
    EXPECT_EQ(window->PresentsOf(kRenderer), 5u);
    EXPECT_EQ(window->PresentsOf(kDesktop), 0u);
    const auto next = census.TakeWindow(1000 + 2 * kWindowMs);
    if (!next)
        FAIL() << "missing next presentation window";
    EXPECT_TRUE(next->presenters.empty());
}

// A Present that only asks whether the window is visible was counted as a frame: a renderer that asks before every frame
// ran at twice its rate, and a game that only asks looked as if it presented itself, so its renderer was not searched.
TEST(PresenterCensusTest, AQuestionAboutTheWindowIsNoFrame) {
    Census census;
    EXPECT_FALSE(census.TakeWindow(1000));
    for (int i = 0; i < 20; ++i) {
        census.ObserveRuntimePresent(kGame, DXGI_PRESENT_TEST);
        census.ObserveRuntimePresent(kRenderer, DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT);
        census.ObserveRuntimePresent(kRenderer, DXGI_PRESENT_DO_NOT_WAIT);
        census.ObservePresentPacket(kRenderer);
    }
    const auto window = census.TakeWindow(1000 + kWindowMs);
    if (!window)
        FAIL() << "missing presentation window";
    EXPECT_EQ(window->PresentsOf(kGame), 0u);
    EXPECT_EQ(window->PresentsOf(kRenderer), 20u);
}

TEST(PresenterCensusTest, IsBounded) {
    Census census;
    EXPECT_FALSE(census.TakeWindow(1000));
    for (uint32_t processId = 1; processId <= kMaxProcesses + 10; ++processId)
        census.ObservePresentPacket(processId);
    const auto window = census.TakeWindow(1000 + kWindowMs);
    if (!window)
        FAIL() << "missing presentation window at the process limit";
    EXPECT_EQ(window->presenters.size(), kMaxProcesses);
}

TEST(PresenterProcessTreeTest, TheRealProcessListKnowsThisProcessAndItsParent) {
    const ProcessTree tree = ProcessTree::Capture();
    const uint32_t self = GetCurrentProcessId();
    EXPECT_TRUE(tree.Running(self));
    EXPECT_FALSE(tree.NameOf(self).empty());
    EXPECT_FALSE(tree.StartedBy(self, self));
}

}  // namespace

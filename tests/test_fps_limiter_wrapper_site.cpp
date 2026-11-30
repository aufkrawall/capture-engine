#include "test_fps_limiter_shared.h"

#include <filesystem>
#include <string>
#include <vector>

#include "source_fragment_reader.h"

// PresentSite::kAcquireBoundary: a swapchain acquire that a translation layer
// sits in front of (DXVK serving the game's D3D11), so it does not observe final
// presentation itself. HotS + DXVK under a 140 fps cap presented 142.84 fps
// (median present interval 7001 us against a 7143 us target, 5425 presents,
// perf_metrics CSV): the acquire boundary had been given kDuplicateProne's 2ms
// duplicate window because the wrapper probe says "not a final output boundary",
// and 17 of every 600 paced callbacks were skipped as duplicates. A skipped
// callback spends no cadence slot, so each skip let one frame reach the
// swapchain unpaced - 140 / (1 - 0.0283) = 143.6 fps, and the limiter's own
// instFps still read 140.0 because only paced applies advance its stats. An
// acquire is one image of one frame and never a repeated callback, so an acquire
// site must take a grid slot for every entry; the DXVK PRESENT boundary keeps
// the window, where Present+PresentEx really is one frame.
namespace {

using ce::fps_limiter_policy::PresentSite;
using ce::fps_limiter_policy::ResolveAcquireBoundarySite;
using ce::fps_limiter_policy::ShouldGateEveryApplyOnCadenceGrid;
using ce::fps_limiter_policy::ShouldUseDuplicatePresentWindow;

inline constexpr PresentSite kAcquireSite = PresentSite::kAcquireBoundary;

// What one call site promises about its own Apply() entries. Both facts are
// structural (owned by the caller), so they are pinned for every site and both
// frame-generation states rather than only for the site this fix changed.
struct SiteContract {
    PresentSite site;
    const char* name;
    bool gatedWithoutFG;
    bool gatedWithFG;
    bool dedupWithoutFG;
    bool dedupWithFG;
};

const std::vector<SiteContract>& SiteContracts() {
    static const std::vector<SiteContract> contracts = {
        // D3D9/D3D11 wrapper presents and the DXGI application present while a
        // frame-generation runtime presents into the same stream.
        {PresentSite::kDuplicateProne, "duplicate-prone present", false, false, true, true},
        // The DXGI application present: unique while CE owns the stream alone.
        {PresentSite::kUniqueApplicationPresent, "unique application present", true, false, false, true},
        // Native-Vulkan present AND acquire: every final output reaches it.
        {PresentSite::kFinalOutputBoundary, "final output boundary", true, true, false, false},
        // A runtime output proven by its callback, on its presenter thread.
        {PresentSite::kRuntimeOutputPresent, "runtime output present", false, false, false, false},
        // The game's Present into a frame-generation runtime's proxy swapchain.
        {PresentSite::kRuntimeInputPresent, "runtime input present", true, true, false, false},
        // A present interposer's private output chain.
        {PresentSite::kInterposerOutputPresent, "interposer output present", true, true, false, false},
        // The acquire boundary this unit fixes: a frame per callback, never a
        // second callback of that frame, so nothing may filter it.
        {PresentSite::kAcquireBoundary, "acquire boundary", true, true, false, false},
    };
    return contracts;
}

}  // namespace

TEST(FpsLimiterWrapperSitePolicyTest, EverySiteDeclaresItsCadenceAndDuplicateContracts) {
    for (const SiteContract& contract : SiteContracts()) {
        EXPECT_EQ(ShouldGateEveryApplyOnCadenceGrid(contract.site, false), contract.gatedWithoutFG) << contract.name;
        EXPECT_EQ(ShouldGateEveryApplyOnCadenceGrid(contract.site, true), contract.gatedWithFG) << contract.name;
        EXPECT_EQ(ShouldUseDuplicatePresentWindow(contract.site, false), contract.dedupWithoutFG) << contract.name;
        EXPECT_EQ(ShouldUseDuplicatePresentWindow(contract.site, true), contract.dedupWithFG) << contract.name;
    }
}

// The invariant the DXVK overshoot broke: a site whose entries are one frame
// each can be skipped by no window at all, because a skip spends no cadence slot
// and the frame then arrives unpaced.
TEST(FpsLimiterWrapperSitePolicyTest, AnAcquireBoundaryIsNeverFilteredAndAlwaysGated) {
    for (const bool frameGenerationActive : {false, true}) {
        EXPECT_TRUE(ShouldGateEveryApplyOnCadenceGrid(kAcquireSite, frameGenerationActive));
        EXPECT_FALSE(ShouldUseDuplicatePresentWindow(kAcquireSite, frameGenerationActive))
            << "an acquire hands out one image of one frame; a second callback is the next frame";
    }
}

// The DXVK PRESENT boundary is the one that may repeat a callback for one frame
// (Present + PresentEx), so it keeps the window this unit removed from the
// acquire: the fix must not disable a real duplicate filter.
TEST(FpsLimiterWrapperSitePolicyTest, TheWrapperPresentBoundaryKeepsItsDuplicateWindow) {
    for (const bool frameGenerationActive : {false, true}) {
        EXPECT_TRUE(ShouldUseDuplicatePresentWindow(PresentSite::kDuplicateProne, frameGenerationActive));
        EXPECT_FALSE(ShouldGateEveryApplyOnCadenceGrid(PresentSite::kDuplicateProne, frameGenerationActive));
    }
}

TEST(FpsLimiterWrapperSitePolicyTest, TheAcquireSiteFollowsTheBoundaryNotTheWrapperAlone) {
    // Native Vulkan: the acquire observes every final output, so it keeps the
    // final-output site it always had.
    EXPECT_EQ(ResolveAcquireBoundarySite(true), PresentSite::kFinalOutputBoundary);
    // A translation layer in front of Vulkan: no output groups, but still an
    // acquire, which is the fact the wrapper probe cannot express.
    EXPECT_EQ(ResolveAcquireBoundarySite(false), kAcquireSite);
    EXPECT_NE(ResolveAcquireBoundarySite(false), PresentSite::kDuplicateProne)
        << "deriving the acquire site from the wrapper probe is what skipped paced slots";
}

// Every other contract the wrapper acquire had stays as it was: base-frame
// cadence, no multiplier-sized output groups, no claim to be inject capture's
// final output - and one evaluation per game frame, because an acquire sees a
// frame exactly once however many outputs its generation presents.
TEST(FpsLimiterWrapperSitePolicyTest, TheAcquireSiteKeepsTheWrapperSitesOtherContracts) {
    using ce::fps_limiter_policy::IsInjectCaptureFinalOutputForSite;
    using ce::fps_limiter_policy::ResolveEvaluationsPerGameFrame;
    using ce::fps_limiter_policy::ResolveLocalCadencePlan;

    for (const bool frameGenerationActive : {false, true}) {
        // Unlike an output-group site, which is credited the whole multiplier
        // because it really does carry each generated output, one game-owned
        // Reflex Sleep covers exactly the one acquire of that game frame.
        EXPECT_EQ(ResolveEvaluationsPerGameFrame(kAcquireSite, frameGenerationActive, 4), 1u);
        EXPECT_FALSE(IsInjectCaptureFinalOutputForSite(false, kAcquireSite));
    }
    // 130 output cap under 3x generation: the acquire paces base frames at 43,
    // it never owns the groups the final-output boundary would.
    const auto plan = ResolveLocalCadencePlan(130, 43, true, 3, true, kAcquireSite);
    EXPECT_EQ(plan.presentCadenceTargetFps, 43);
    EXPECT_EQ(plan.presentCadenceScale, 1);
}

namespace {

class FpsLimiterWrapperSiteApplyTest : public FpsLimiterTest {
protected:
    void CapAt(int fps) {
        UseVirtualClock();
        mockShm->runtimeState.isRecording = false;
        mockShm->runtimeState.captureRequested = false;
        mockShm->fpsLimiter.SetGeneralEnabled(true);
        mockShm->fpsLimiter.SetGeneralFps(fps);
        mockShm->fpsLimiter.SetGeneralLimiterMode(static_cast<uint32_t>(LimiterMode::kBasic));
    }
};

}  // namespace

// The regression: 1ms after an acquire callback - well inside the 2ms window
// that used to be applied here - the next callback is the next frame and must
// wait for its own slot. Before this site existed it returned without waiting,
// took no slot, and let the frame through unpaced.
TEST_F(FpsLimiterWrapperSiteApplyTest, AnAcquireInsideTheDuplicateWindowStillTakesItsSlot) {
    CapAt(140);
    limiter.Apply(false, kAcquireSite);
    clock.Advance(TicksFromUs(1000));

    const int64_t expectedWaitTicks = FirstIntervalTicks(140) - TicksFromUs(1000);
    EXPECT_NEAR(VirtualTicksOf([&] { limiter.Apply(false, kAcquireSite); }), expectedWaitTicks, 1);
    EXPECT_GT(limiter.GetLastWaitUs(), 0) << "a skipped callback would have left the wait at zero";
}

// The same shape at the present boundary: a second callback 1ms after the first
// is Present+PresentEx for one frame, so it passes without a slot. This is the
// behaviour the acquire fix must leave alone.
TEST_F(FpsLimiterWrapperSiteApplyTest, APresentBoundaryDuplicatePairStillPassesUnpaced) {
    CapAt(140);
    limiter.Apply(true, kDuplicateProneSite);
    clock.Advance(TicksFromUs(1000));

    EXPECT_EQ(VirtualTicksOf([&] { limiter.Apply(true, kDuplicateProneSite); }), 0);
    EXPECT_EQ(limiter.GetLastWaitUs(), 0);
}

// Native Vulkan acquires already paced every callback; the wrapper path now
// matches it instead of the present boundary's contract.
TEST_F(FpsLimiterWrapperSiteApplyTest, ANativeVulkanAcquireKeepsPacingEveryCallback) {
    CapAt(140);
    limiter.Apply(false, kFinalOutputSite);
    clock.Advance(TicksFromUs(1000));

    const int64_t expectedWaitTicks = FirstIntervalTicks(140) - TicksFromUs(1000);
    EXPECT_NEAR(VirtualTicksOf([&] { limiter.Apply(false, kFinalOutputSite); }), expectedWaitTicks, 1);
    EXPECT_GT(limiter.GetLastWaitUs(), 0);
}

// The wiring, not only the policy: the acquire boundary hands the limiter a site
// derived from what the callback IS, so a future edit cannot put the preset
// window back by deriving it from the wrapper probe again.
TEST(FpsLimiterWrapperSiteSourceTest, TheAcquireBoundaryNeverHandsOverTheDuplicateProneSite) {
    const std::filesystem::path layerDirectory = std::filesystem::current_path() / "hook" / "vulkan_layer";
    const std::string layer = ce::test_source::ReadLogicalSource(layerDirectory / "vulkan_layer.cpp");
    ASSERT_FALSE(layer.empty());

    const size_t function = layer.find("SwapchainData* BeginAcquireBoundary(");
    ASSERT_NE(function, std::string::npos);
    const size_t functionEnd = layer.find("void EndAcquireBoundary(", function);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string acquireBoundary = layer.substr(function, functionEnd - function);

    EXPECT_NE(acquireBoundary.find("ResolveAcquireBoundarySite(!IsDXVKD3D11WrapperLoaded())"), std::string::npos)
        << "the acquire site must come from the boundary plus the wrapper fact";
    EXPECT_EQ(acquireBoundary.find("PresentSite::kDuplicateProne"), std::string::npos)
        << "an acquire is never a duplicate-capable callback";
    EXPECT_NE(acquireBoundary.find("g_SharedFpsLimiter.Apply(false, acquireSite)"), std::string::npos);
}

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>

#include "common/ipc/shared_defs.h"
#include "hook/present/known_presentation.h"
#include "hook/present/presented_color_report.h"
#include "hook/present/speaking_swapchain.h"
#include "source_fragment_reader.h"

// What each game presents (SharedMemoryLayout::PresentedColors). The layout lives as long as CaptureEngine, so it sees
// one game after the other and sometimes two at once.

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;
constexpr uint64_t kPixels = 2560ull * 1440;  // of a picture both observers see, where no window tells

class SharedHdrSourceTest : public ::testing::Test {
protected:
    void Report(uint32_t pid, PresentedColor color) {
        EXPECT_TRUE(layout_->PresentedColors().Report(pid, {color, 0, kPixels}));
    }

    const std::unique_ptr<SharedMemoryLayout> layout_ = std::make_unique<SharedMemoryLayout>();
};

// Swapchains that present in turn, each of them counting its own Presents as DXGI does.
class PresentingSwapchains {
public:
    // One Present, reported by `sites` places. Whether the swapchain spoke for the process in the end.
    bool Present(uint64_t swapchain, uint64_t pixels, int sites = 1) {
        const uint64_t present = ++presents_[swapchain];
        bool speaks = false;
        for (int site = 0; site < sites; ++site)
            speaks = speaker_.Speaks(swapchain, pixels, [present] { return present; });
        return speaks;
    }

private:
    ce::SpeakingSwapchain speaker_;
    std::map<uint64_t, uint64_t> presents_;
};

}  // namespace

TEST_F(SharedHdrSourceTest, TheSourcesOwnReportIsFollowed) {
    layout_->SetSourcePid(kGame);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    Report(kGame, PresentedColor::Hdr);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kGame));
    Report(kGame, PresentedColor::Sdr);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(kGame));
}

// Nothing in a Direct3D 9, OpenGL or DirectDraw game reports a colour space. It used to be recorded and photographed
// as HDR when the game before it had been.
TEST_F(SharedHdrSourceTest, AGameThatReportsNothingDoesNotInheritHdrFromTheOneBefore) {
    layout_->SetSourcePid(kGame);
    Report(kGame, PresentedColor::Hdr);

    layout_->SetSourcePid(kOther);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(kOther));
    EXPECT_EQ(layout_->SourcePresentedColor(), PresentedColor::NotReported);
    Report(kGame, PresentedColor::Hdr);  // the first one still runs in the background
    EXPECT_FALSE(layout_->SourcePresentsHDR());
}

TEST_F(SharedHdrSourceTest, OfTwoGamesEachKeepsItsOwnAnswer) {
    layout_->SetSourcePid(kGame);
    Report(kGame, PresentedColor::Hdr);
    Report(kOther, PresentedColor::Sdr);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    Report(kOther, PresentedColor::Hdr);
    Report(kGame, PresentedColor::Sdr);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kOther));
}

// A Vulkan game reported HDR once, another HDR game took the one place there was and gave it back empty when it ended:
// the first was recorded as SDR from then on.
TEST_F(SharedHdrSourceTest, AnHdrGameOutlivesAnotherHdrGame) {
    layout_->SetSourcePid(kGame);
    Report(kGame, PresentedColor::Hdr);
    layout_->SetSourcePid(kOther);
    Report(kOther, PresentedColor::Hdr);

    layout_->PresentedColors().RetireEnded([](uint32_t pid) { return pid != kOther; });
    layout_->SetSourcePid(0);
    EXPECT_FALSE(layout_->PresentsHDR(kOther)) << "its process id can come back as another game's";
    EXPECT_TRUE(layout_->PresentsHDR(kGame));
    ASSERT_TRUE(layout_->ClaimVacantSource(kGame));
    EXPECT_TRUE(layout_->SourcePresentsHDR());
}

TEST_F(SharedHdrSourceTest, OnlyAVacantSourceCanBeClaimed) {
    layout_->SetSourcePid(kOther);
    EXPECT_FALSE(layout_->ClaimVacantSource(kGame));
    EXPECT_EQ(layout_->GetSourcePid(), kOther);
    layout_->SetSourcePid(0);
    EXPECT_FALSE(layout_->ClaimVacantSource(0));
    EXPECT_TRUE(layout_->ClaimVacantSource(kGame));
    EXPECT_EQ(layout_->GetSourcePid(), kGame);
}

// A Vulkan game reports with its first present, which can be before its hook has made it the source.
TEST_F(SharedHdrSourceTest, AReportMadeBeforeTheProcessIsTheSourceCounts) {
    Report(kGame, PresentedColor::Hdr);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    layout_->SetSourcePid(kGame);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
}

TEST_F(SharedHdrSourceTest, ASplitRendererSpeaksForTheGameItRendersFor) {
    layout_->SetSourcePid(kGame);
    Report(kOther, PresentedColor::Hdr);
    EXPECT_FALSE(layout_->SourcePresentsHDR());

    layout_->runtimeState.vulkanLayerClaim.store(ce::vulkan_layer_claim::Make(kOther, kGame));
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kOther)) << "its frames carry its own process id";
    Report(300, PresentedColor::Sdr);
    EXPECT_TRUE(layout_->SourcePresentsHDR()) << "another game does not displace it";

    layout_->runtimeState.vulkanLayerClaim.store(ce::vulkan_layer_claim::Make(kOther, 300));
    EXPECT_FALSE(layout_->SourcePresentsHDR()) << "it renders for somebody else now";
}

TEST_F(SharedHdrSourceTest, WithoutASourceNobodyPresentsForIt) {
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(0));
    Report(kGame, PresentedColor::Hdr);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentedColors().Report(0, {PresentedColor::Hdr}));
}

TEST_F(SharedHdrSourceTest, AFullTableRefusesInsteadOfForgettingAnotherGame) {
    for (uint32_t pid = 1; pid <= PresentedColorReports::kProcesses; ++pid)
        Report(pid, PresentedColor::Hdr);
    EXPECT_FALSE(layout_->PresentedColors().Report(kGame, {PresentedColor::Hdr}));
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::NotReported);
    for (uint32_t pid = 1; pid <= PresentedColorReports::kProcesses; ++pid)
        EXPECT_TRUE(layout_->PresentsHDR(pid));

    const std::set<uint32_t> running{2, 3};
    layout_->PresentedColors().RetireEnded([&](uint32_t pid) { return running.count(pid) != 0; });
    EXPECT_TRUE(layout_->PresentedColors().Report(kGame, {PresentedColor::Hdr}));
    EXPECT_FALSE(layout_->PresentsHDR(1));
    EXPECT_TRUE(layout_->PresentsHDR(2));
}

// The game that recorded last left its textures in the layout. The one that runs on must hand over its own before its
// frames are read, or media opens the other's or drops every frame as stale.
TEST_F(SharedHdrSourceTest, TheTransportOfAnEndedGameIsReplacedByTheSourcesOwn) {
    layout_->SetSourcePid(kGame);
    const uint32_t own = layout_->BeginTransportGeneration(kGame);
    EXPECT_FALSE(layout_->TransportReplacedByAnother(kGame, own));

    layout_->SetSourcePid(kOther);
    layout_->BeginTransportGeneration(kOther);
    EXPECT_FALSE(layout_->TransportReplacedByAnother(kGame, own)) << "the other game is the source";
    layout_->SetSourcePid(0);
    layout_->ClaimVacantSource(kGame);
    EXPECT_TRUE(layout_->TransportReplacedByAnother(kGame, own));
    EXPECT_FALSE(layout_->TransportReplacedByAnother(kGame, 0)) << "it has published none";

    layout_->BeginTransportGeneration(kGame);
    EXPECT_FALSE(layout_->TransportReplacedByAnother(kGame, own)) << "another capture of this process did";
}

// The metrics thread of every hooked game names its process as the one the adapter belongs to, several times a second
// and without publishing textures. That used to pass for a transport of its own.
TEST_F(SharedHdrSourceTest, AGameThatPublishesItsAdapterAgainStillHandsOverItsTextures) {
    layout_->SetSourcePid(kGame);
    const uint32_t own = layout_->BeginTransportGeneration(kGame);
    layout_->SetSourcePid(kOther);
    layout_->SetLuidSourcePid(kOther);
    layout_->BeginTransportGeneration(kOther);

    layout_->SetSourcePid(0);
    layout_->SetLuidSourcePid(0);
    layout_->SetLuidSourcePid(kGame);  // before its next capture
    layout_->ClaimVacantSource(kGame);
    EXPECT_TRUE(layout_->TransportReplacedByAnother(kGame, own));
}

// Windows takes undeclared FP16 pixels for scRGB. Whether that is HDR depends on the display alone.
TEST_F(SharedHdrSourceTest, UndeclaredScRgbIsHdrOnAnHdrDisplayOnly) {
    EXPECT_TRUE(PresentsHdrOn(PresentedColor::UndeclaredScRgb, true));
    EXPECT_FALSE(PresentsHdrOn(PresentedColor::UndeclaredScRgb, false));
    EXPECT_TRUE(PresentsHdrOn(PresentedColor::Hdr, false));
    EXPECT_FALSE(PresentsHdrOn(PresentedColor::Undeclared, true));
    EXPECT_FALSE(PresentsHdrOn(PresentedColor::Sdr, true));
}

// The label of a frame is that of the swapchain it was copied from. It used to be the last report of the process, which
// a tool window or the swapchain before could have made.
TEST_F(SharedHdrSourceTest, AFrameIsLabelledByItsOwnSwapchain) {
    const auto flagOf = [&](PresentedColor color, PresentedColorObserver observer) {
        return layout_->FrameColorCaptureFlag(kGame, color, observer, 0, kPixels);
    };
    Report(kGame, PresentedColor::Hdr);
    EXPECT_EQ(flagOf(PresentedColor::Sdr, PresentedColorObserver::kDxgi), SHARED_FRAME_CAPTURE_NONE);
    EXPECT_EQ(flagOf(PresentedColor::UndeclaredScRgb, PresentedColorObserver::kDxgi),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB);
    EXPECT_EQ(flagOf(PresentedColor::Undeclared, PresentedColorObserver::kDxgi),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED);
    EXPECT_EQ(flagOf(PresentedColor::Sdr, PresentedColorObserver::kVulkan), SHARED_FRAME_CAPTURE_NONE);

    Report(kGame, PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(flagOf(PresentedColor::Hdr, PresentedColorObserver::kVulkan),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB)
        << "the translation passes on FP16 pixels the game declared nothing about";
}

// The driver presents a Vulkan game through DXGI: CE attached too late to see HDR10 set there, and the layer knows it.
TEST_F(SharedHdrSourceTest, VulkanAnswersWhatDxgiLeavesOpen) {
    Report(kGame, PresentedColor::Undeclared);
    ASSERT_TRUE(layout_->PresentedColors().Report(kGame, {PresentedColor::Hdr, 0, kPixels},
                                                  PresentedColorObserver::kVulkan));
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::Hdr);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, PresentedColor::Undeclared, PresentedColorObserver::kDxgi, 0,
                                             kPixels),
              SHARED_FRAME_CAPTURE_PRESENTED_HDR);
    // Its last swapchain is gone: a Direct3D swapchain of the process speaks again.
    layout_->PresentedColors().Withdraw(kGame, PresentedColorObserver::kVulkan);
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::Undeclared);
    layout_->PresentedColors().Withdraw(kOther, PresentedColorObserver::kVulkan);
    EXPECT_EQ(layout_->PresentedColors().Of(kOther), PresentedColor::NotReported);
}

// Of the two observers the later report used to win, so what a translated game was recorded as depended on which of them
// spoke last.
TEST_F(SharedHdrSourceTest, TheOrderOfTheTwoReportsDoesNotMatter) {
    constexpr PresentedColor kColors[] = {PresentedColor::NotReported, PresentedColor::Sdr, PresentedColor::Hdr,
                                          PresentedColor::Undeclared, PresentedColor::UndeclaredScRgb};
    for (const PresentedColor dxgi : kColors) {
        for (const PresentedColor vulkan : kColors) {
            auto& reports = layout_->PresentedColors();
            ASSERT_TRUE(reports.Report(kGame, {dxgi, 0, kPixels}, PresentedColorObserver::kDxgi));
            ASSERT_TRUE(reports.Report(kGame, {vulkan, 0, kPixels}, PresentedColorObserver::kVulkan));
            ASSERT_TRUE(reports.Report(kOther, {vulkan, 0, kPixels}, PresentedColorObserver::kVulkan));
            ASSERT_TRUE(reports.Report(kOther, {dxgi, 0, kPixels}, PresentedColorObserver::kDxgi));
            EXPECT_EQ(reports.Of(kGame), reports.Of(kOther));
            EXPECT_EQ(reports.Of(kGame), SettlePresentedColor(dxgi, vulkan));
        }
    }
    EXPECT_EQ(SettlePresentedColor(PresentedColor::Sdr, PresentedColor::Hdr), PresentedColor::Hdr);
    EXPECT_EQ(SettlePresentedColor(PresentedColor::Hdr, PresentedColor::Sdr), PresentedColor::Sdr);
    EXPECT_EQ(SettlePresentedColor(PresentedColor::Hdr, PresentedColor::NotReported), PresentedColor::Hdr);
    EXPECT_EQ(SettlePresentedColor(PresentedColor::Hdr, PresentedColor::Undeclared), PresentedColor::Hdr);
}

// A game can open a window of its own for each API, as one that shows a launcher or video beside its picture. What one of
// them presents used to answer for the other.
TEST_F(SharedHdrSourceTest, TwoWindowsAreTwoPictures) {
    constexpr uint32_t kPicture = 0x10;
    constexpr uint32_t kTool = 0x20;
    constexpr uint64_t kLarge = 3840ull * 2160;
    constexpr uint64_t kSmall = 640ull * 480;
    auto& reports = layout_->PresentedColors();
    const auto dxgi = PresentedColorObserver::kDxgi;
    const auto vulkan = PresentedColorObserver::kVulkan;
    ASSERT_TRUE(reports.Report(kGame, {PresentedColor::Undeclared, kPicture, kLarge}, dxgi));
    ASSERT_TRUE(reports.Report(kGame, {PresentedColor::Sdr, kTool, kSmall}, vulkan));
    EXPECT_EQ(reports.Of(kGame), PresentedColor::Undeclared);
    EXPECT_EQ(reports.WindowOf(kGame), kPicture);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, PresentedColor::Undeclared, dxgi, kPicture),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED)
        << "the tool's colours are not the game's";

    // The other way round: a Vulkan game with a Direct3D tool.
    ASSERT_TRUE(reports.Report(kOther, {PresentedColor::UndeclaredScRgb, kTool, kSmall}, dxgi));
    ASSERT_TRUE(reports.Report(kOther, {PresentedColor::Hdr, kPicture, kLarge}, vulkan));
    EXPECT_EQ(reports.Of(kOther), PresentedColor::Hdr);
    EXPECT_EQ(reports.WindowOf(kOther), kPicture);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kOther, PresentedColor::Hdr, vulkan, kPicture),
              SHARED_FRAME_CAPTURE_PRESENTED_HDR);

    // One window: the same picture, seen twice. The translated game declared nothing about its FP16 pixels.
    ASSERT_TRUE(reports.Report(kOther, {PresentedColor::UndeclaredScRgb, kPicture, kLarge}, dxgi));
    EXPECT_EQ(reports.Of(kOther), PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kOther, PresentedColor::Hdr, vulkan, kPicture),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB);

    reports.Withdraw(kOther);
    EXPECT_EQ(reports.Of(kOther, dxgi).window, 0u);
    EXPECT_EQ(reports.Of(kOther, vulkan).window, 0u);
}

// The captured window told a small SDR video from the HDR game around it, and everybody who asked for the source's picture
// got the video's colours.
TEST_F(SharedHdrSourceTest, InOneWindowSizeAndColoursTellTwoPicturesApart) {
    constexpr uint32_t kWindow = 0x10;
    constexpr uint64_t kLarge = 3840ull * 2160;
    constexpr uint64_t kSmall = 640ull * 360;
    using enum PresentedColor;
    auto& reports = layout_->PresentedColors();
    layout_->SetSourcePid(kGame);
    const auto sourceShows = [&](PresentedColor dxgi, uint64_t dxgiPixels, PresentedColor vulkan, uint64_t vulkanPixels) {
        EXPECT_TRUE(reports.Report(kGame, {dxgi, kWindow, dxgiPixels}, PresentedColorObserver::kDxgi));
        EXPECT_TRUE(reports.Report(kGame, {vulkan, kWindow, vulkanPixels}, PresentedColorObserver::kVulkan));
        return layout_->ReadSourcePresentation().color;
    };
    EXPECT_EQ(sourceShows(Hdr, kLarge, Sdr, kSmall), Hdr);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_EQ(sourceShows(UndeclaredScRgb, kLarge, Sdr, kSmall), UndeclaredScRgb);
    EXPECT_EQ(sourceShows(Sdr, kLarge, Hdr, kSmall), Sdr);
    EXPECT_EQ(sourceShows(Sdr, kSmall, Hdr, kLarge), Hdr);
    EXPECT_EQ(sourceShows(Hdr, kSmall, Sdr, kLarge), Sdr);

    // One picture: a translation scales the game's back buffer to the window.
    EXPECT_EQ(sourceShows(UndeclaredScRgb, kSmall, Hdr, kLarge), UndeclaredScRgb);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, Hdr, PresentedColorObserver::kVulkan, kWindow, kLarge),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB);
    EXPECT_EQ(sourceShows(Undeclared, kLarge, Hdr, kSmall), Hdr);
    // Equal or unknown sizes: the surface is what reaches the display.
    EXPECT_EQ(sourceShows(Hdr, kLarge, Sdr, kLarge), Sdr);
    EXPECT_EQ(sourceShows(Hdr, 0, Sdr, kLarge), Sdr);
}

// Window, size and colour went out one after the other: for a moment the new window had the colours of the old one.
TEST_F(SharedHdrSourceTest, ASwapchainIsReportedAsAWhole) {
    const PresentedSwapchain first{PresentedColor::Hdr, 0x10, 3840ull * 2160};
    const PresentedSwapchain second{PresentedColor::Sdr, 0x20, 1280ull * 720};
    auto& reports = layout_->PresentedColors();
    ASSERT_TRUE(reports.Report(kGame, first));
    std::atomic<bool> done{false};
    std::thread game([&] {
        for (int present = 0; present < 50000; ++present)
            reports.Report(kGame, present % 2 == 0 ? second : first);
        done.store(true);
    });
    int mixed = 0;
    while (!done.load()) {
        const PresentedSwapchain seen = reports.PictureOf(kGame);
        const PresentedSwapchain& whole = seen.window == first.window ? first : second;
        mixed += seen.window != whole.window || seen.color != whole.color || (seen.pixels > 1u << 22) != (&whole == &first);
    }
    game.join();
    EXPECT_EQ(mixed, 0);
}

// An entry is handed on when a process ends. What the one before wrote last must not speak for the next.
TEST_F(SharedHdrSourceTest, AnEntryThatChangesHandsStartsEmpty) {
    auto& reports = layout_->PresentedColors();
    for (uint32_t pid = 1; pid <= 600; ++pid) {  // more often than the owner's mark can count
        ASSERT_TRUE(reports.Report(pid, {PresentedColor::Sdr, pid}, PresentedColorObserver::kDxgi));
        ASSERT_EQ(reports.Of(pid, PresentedColorObserver::kVulkan).color, PresentedColor::NotReported) << pid;
        ASSERT_TRUE(reports.Report(pid, {PresentedColor::Hdr, pid}, PresentedColorObserver::kVulkan));
        ASSERT_EQ(reports.PictureOf(pid).color, PresentedColor::Hdr);
        ASSERT_EQ(reports.WindowOf(pid), pid);
        if (pid % 2 == 0)
            reports.Withdraw(pid);
        else
            reports.RetireEnded([](uint32_t) { return false; });
        ASSERT_EQ(reports.Of(pid), PresentedColor::NotReported);
        ASSERT_EQ(reports.WindowOf(pid), 0u);
    }
}

// Every reader takes the source, its renderer, colour and window from one moment.
TEST_F(SharedHdrSourceTest, OneReadingSaysWhoPresentsWhatAndWhere) {
    EXPECT_FALSE(layout_->ReadSourcePresentation().source);
    const SourceClaim claim = layout_->BeginSource(kGame);
    ASSERT_TRUE(layout_->PresentedColors().Report(kGame, {PresentedColor::Sdr, 0x1234}));
    SourcePresentation now = layout_->ReadSourcePresentation();
    EXPECT_EQ(now.source, claim);
    EXPECT_EQ(now.rendererPid, kGame);
    EXPECT_EQ(now.color, PresentedColor::Sdr);
    EXPECT_EQ(now.window, 0x1234u);

    layout_->runtimeState.vulkanLayerClaim.store(ce::vulkan_layer_claim::Make(kOther, kGame));
    ASSERT_TRUE(layout_->PresentedColors().Report(kOther, {PresentedColor::Hdr, 0x5678}));
    now = layout_->ReadSourcePresentation();
    EXPECT_EQ(now.source, claim);
    EXPECT_EQ(now.rendererPid, kOther);
    EXPECT_EQ(now.color, PresentedColor::Hdr);
    EXPECT_EQ(now.window, 0x5678u);
}

TEST_F(SharedHdrSourceTest, ASplitRendererSurvivesAnotherVulkanGame) {
    constexpr uint32_t kGameA = 100;
    constexpr uint32_t kRendererA = 101;
    constexpr uint32_t kGameB = 200;
    constexpr uint32_t kRendererB = 201;

    const SourceClaim claimA = layout_->BeginSource(kGameA);
    layout_->runtimeState.PublishVulkanLayerClaim(kRendererA, kGameA);
    ASSERT_TRUE(layout_->PresentedColors().Report(kRendererA, {PresentedColor::Hdr, 0x1111, 3840ull * 2160},
                                                  PresentedColorObserver::kVulkan));

    // A second Vulkan game takes the global claim, then becomes the session source.
    layout_->runtimeState.PublishVulkanLayerClaim(kRendererB, kGameB);
    ASSERT_TRUE(layout_->PresentedColors().Report(kRendererB, {PresentedColor::Sdr, 0x2222, 1920ull * 1080},
                                                  PresentedColorObserver::kVulkan));
    layout_->BeginSource(kGameB);

    // Game A's split renderer association stays intact for independent target calibration and frame production.
    const SourcePresentation gameA = layout_->ReadProcessPresentation(kGameA);
    EXPECT_EQ(gameA.rendererPid, kRendererA);
    EXPECT_EQ(gameA.color, PresentedColor::Hdr);
    EXPECT_EQ(gameA.window, 0x1111u);
    EXPECT_TRUE(layout_->SpeaksFor(kRendererA, kGameA));
    EXPECT_TRUE(layout_->IsSplitRenderer(kRendererA));
    EXPECT_EQ(layout_->ReadSourcePresentation().color, PresentedColor::Sdr);

    // Retiring Game A clears its per-app renderer claim without disturbing Game B's.
    layout_->runtimeState.RetireEndedRenderers([](uint32_t pid) { return pid != kGameA; });
    EXPECT_FALSE(layout_->SpeaksFor(kRendererA, kGameA));
    EXPECT_TRUE(layout_->SpeaksFor(kRendererB, kGameB));
    (void)claimA;
}

TEST_F(SharedHdrSourceTest, UnknownWindowReportsMatchOnlyWhenSizesAgree) {
    constexpr uint32_t kPicture = 0x10;
    constexpr uint64_t kLarge = 3840ull * 2160;
    constexpr uint64_t kSmall = 400ull * 300;
    auto& reports = layout_->PresentedColors();
    const auto dxgi = PresentedColorObserver::kDxgi;
    const auto vulkan = PresentedColorObserver::kVulkan;

    // A small windowless composition swapchain must not merge with a 4K Vulkan main window.
    ASSERT_TRUE(reports.Report(kGame, {PresentedColor::Sdr, 0, kSmall}, dxgi));
    ASSERT_TRUE(reports.Report(kGame, {PresentedColor::Hdr, kPicture, kLarge}, vulkan));
    EXPECT_EQ(reports.PictureOf(kGame).color, PresentedColor::Hdr);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, PresentedColor::Hdr, vulkan, kPicture, kLarge),
              SHARED_FRAME_CAPTURE_PRESENTED_HDR);

    // Nor one so small that its size was rounded to "unknown", nor one whose size nobody knows.
    for (const uint64_t pixels : {32ull * 32, 0ull}) {
        SCOPED_TRACE(pixels);
        ASSERT_TRUE(reports.Report(kGame, {PresentedColor::UndeclaredScRgb, 0, pixels}, dxgi));
        EXPECT_EQ(reports.Of(kGame, dxgi).pixels != 0, pixels != 0);
        EXPECT_EQ(reports.PictureOf(kGame).color, PresentedColor::Hdr);
        EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, PresentedColor::Hdr, vulkan, kPicture, kLarge),
                  SHARED_FRAME_CAPTURE_PRESENTED_HDR);
    }

    // A matching-size windowless swapchain can still be the same presentation.
    ASSERT_TRUE(reports.Report(kGame, {PresentedColor::UndeclaredScRgb, 0, kLarge}, dxgi));
    EXPECT_EQ(reports.PictureOf(kGame).color, PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(layout_->FrameColorCaptureFlag(kGame, PresentedColor::Hdr, vulkan, kPicture, kLarge),
              SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB);
}

// A Vulkan game keeps running while another one starts and ends. It never created a swapchain again, so it had lost the
// layer's place for good and with it its overlay, its colour as a split renderer and its recordings.
TEST_F(SharedHdrSourceTest, ALiveVulkanRendererTakesItsPlaceBack) {
    CaptureState& state = layout_->runtimeState;
    layout_->SetSourcePid(kGame);
    state.PublishVulkanLayerClaim(kGame, kGame);
    EXPECT_FALSE(state.ReclaimVulkanLayer(kGame, kGame, kGame)) << "it has it";

    layout_->SetSourcePid(kOther);
    state.PublishVulkanLayerClaim(kOther, kOther);
    EXPECT_FALSE(state.ReclaimVulkanLayer(kGame, kGame, kOther)) << "the other game is the source";
    EXPECT_TRUE(state.ReleaseVulkanLayerClaim(kOther));
    EXPECT_TRUE(state.ReclaimVulkanLayer(kGame, kGame, kOther));
    EXPECT_EQ(state.vulkanLayerClaim.load(), ce::vulkan_layer_claim::Make(kGame, kGame));

    state.PublishVulkanLayerClaim(kOther, kOther);
    EXPECT_TRUE(state.ReclaimVulkanLayer(kGame, kGame, kGame)) << "the source's renderer wins over another game's";
}

// FSR's own swapchain takes the place of the game's in the same window, and Capture Engine sees no colour space set on
// it. It counted as SDR there although the game's was HDR: a dull overlay and dull screenshots.
TEST(KnownPresentationTest, AnUnknownSwapchainGoesOnWithWhatItsWindowShowed) {
    using ce::presentation_color::Encoding;
    using ce::presentation_color::KnownPresentation;
    using ce::presentation_color::PresentationContract;
    constexpr int kPq = 12;
    KnownPresentation known;
    EXPECT_FALSE(known.Get().known);
    KnownPresentation::State before;
    const auto hdr = known.Observe(1, Encoding::Hdr10Pq, kPq, &before);
    EXPECT_FALSE(before.known);
    EXPECT_TRUE(hdr.known);
    EXPECT_TRUE(hdr.hdr);
    EXPECT_EQ(hdr.colorSpace, kPq);

    const PresentationContract unknown(Encoding::Sdr709, true);
    EXPECT_EQ(known.Observe(1, unknown, -1, &before), hdr);
    EXPECT_EQ(before, hdr);
    EXPECT_EQ(known.Observe(0, unknown, -1), hdr) << "made for composition: it names no window";
    EXPECT_EQ(known.Observe(1, Encoding::Unsupported, -1), hdr);
    EXPECT_FALSE(known.Observe(2, unknown, -1).known) << "another window, about which nothing is known";
    EXPECT_FALSE(known.Get().hdr);

    EXPECT_FALSE(known.Observe(1, Encoding::Sdr709, -1).hdr);
    EXPECT_TRUE(known.Get().known);
    EXPECT_EQ(known.Get().colorSpace, -1);
    EXPECT_TRUE(known.Observe(1, PresentationContract(Encoding::LinearScRgb, true), -1).hdr)
        << "FP16 without a colour space is scRGB for certain";
    known.Forget();
    EXPECT_EQ(known.Get(), KnownPresentation::State{});
}

TEST(PresentedColorReportTest, AContractIsReportedAsWhatIsKnownOfIt) {
    using ce::presentation_color::Encoding;
    using ce::presentation_color::PresentationContract;
    using ce::presentation_color::ReportedColor;
    EXPECT_EQ(ReportedColor(Encoding::Sdr709), PresentedColor::Sdr);
    EXPECT_EQ(ReportedColor(Encoding::LinearScRgb), PresentedColor::Hdr);
    EXPECT_EQ(ReportedColor(Encoding::Hdr10Pq), PresentedColor::Hdr);
    EXPECT_EQ(ReportedColor(Encoding::Unsupported), PresentedColor::Undeclared);
    EXPECT_EQ(ReportedColor(PresentationContract(Encoding::Sdr709, true)), PresentedColor::Undeclared);
    EXPECT_EQ(ReportedColor(PresentationContract(Encoding::LinearScRgb, true)), PresentedColor::UndeclaredScRgb);
}

TEST(SpeakingSwapchainTest, AToolWindowBesideTheGameDoesNotSpeak) {
    PresentingSwapchains windows;
    constexpr uint64_t kGamePixels = 3840ull * 2160;
    EXPECT_TRUE(windows.Present(1, 400ull * 300)) << "the only one so far";
    EXPECT_TRUE(windows.Present(2, kGamePixels)) << "the larger one at once";
    for (int frame = 0; frame < 4; ++frame) {
        EXPECT_FALSE(windows.Present(1, 400ull * 300));
        EXPECT_TRUE(windows.Present(2, kGamePixels));
    }
}

// The capture reports a Present, and the overlay drawn in it reports it again. That used to be two Presents, so with
// the overlay on a tool window spoke with its first one.
TEST(SpeakingSwapchainTest, SeveralReportsOfOnePresentAreOnePresent) {
    PresentingSwapchains windows;
    constexpr uint64_t kGamePixels = 3840ull * 2160;
    EXPECT_TRUE(windows.Present(2, kGamePixels, 2));
    for (int frame = 0; frame < 4; ++frame) {
        EXPECT_FALSE(windows.Present(1, 400ull * 300, 3));
        EXPECT_TRUE(windows.Present(2, kGamePixels, 2));
    }
    EXPECT_FALSE(windows.Present(1, 400ull * 300, 3));
    EXPECT_TRUE(windows.Present(1, 400ull * 300, 3)) << "the game presents no more";
}

// A frame generation runtime's proxy and the swapchain below it are both seen in one Present.
TEST(SpeakingSwapchainTest, SmallerOnesThatTakeTurnsDoNotSilenceEachOther) {
    PresentingSwapchains windows;
    EXPECT_TRUE(windows.Present(1, 3840ull * 2160));
    EXPECT_FALSE(windows.Present(2, 1920ull * 1080));
    EXPECT_FALSE(windows.Present(3, 1920ull * 1080));
    EXPECT_TRUE(windows.Present(2, 1920ull * 1080));
}

// Vulkan names a swapchain once, so a second one of the same size is another window: the two were recorded in turn.
TEST(SpeakingSwapchainTest, FasterVulkanToolCannotConsumeTheGamesScreenshotOrChangeItsColour) {
    ce::SpeakingSwapchain speaker(ce::SpeakingSwapchain::SameSize::kWaits);
    uint64_t present = 0;
    const auto show = [&](uint64_t chain, uint64_t pixels, uintptr_t window) {
        return speaker.Speaks(chain, pixels, [&] { return ++present; }, window, [](uintptr_t) { return true; });
    };
    ASSERT_TRUE(show(1, 2000, 10));
    for (int i = 0; i < 10; ++i) {
        EXPECT_FALSE(show(2, 1000, 20));
        EXPECT_FALSE(show(3, 2000, 30));
    }
    EXPECT_TRUE(speaker.MaySpeak(1));
    EXPECT_FALSE(speaker.MaySpeak(2));
    EXPECT_FALSE(show(4, 500, 10));
    EXPECT_TRUE(show(4, 500, 10)) << "same window, lower resolution";
    const auto hidden = [](uintptr_t window) { return window != 10; };
    EXPECT_FALSE(speaker.Speaks(6, 300, [&] { return ++present; }, 60, hidden));
    EXPECT_TRUE(speaker.Speaks(6, 300, [&] { return ++present; }, 60, hidden));
    speaker.Ended(6);
    EXPECT_TRUE(show(5, 400, 50));
}

TEST(SpeakingSwapchainTest, AWindowOfTheSameSizeWaitsWhereASwapchainHasOneName) {
    ce::SpeakingSwapchain speaker(ce::SpeakingSwapchain::SameSize::kWaits);
    uint64_t present = 0;
    const auto presents = [&](uint64_t swapchain, uint64_t pixels) {
        return speaker.Speaks(swapchain, pixels, [&present] { return ++present; });
    };
    EXPECT_TRUE(speaker.MaySpeak(1)) << "nobody has presented";
    EXPECT_TRUE(speaker.MaySpeak(2));
    ASSERT_TRUE(presents(1, 1000));
    for (int frame = 0; frame < 3; ++frame) {
        EXPECT_FALSE(presents(2, 1000));
        EXPECT_FALSE(speaker.MaySpeak(2));
        EXPECT_TRUE(presents(1, 1000));
    }
    EXPECT_FALSE(presents(2, 1000));
    EXPECT_TRUE(presents(2, 1000)) << "the first one does not present any more";
    EXPECT_FALSE(speaker.MaySpeak(1));
}

// A game that makes a new swapchain, even a smaller one, goes on without a gap.
TEST(SpeakingSwapchainTest, NobodyWaitsForOneThatHasEnded) {
    ce::SpeakingSwapchain speaker(ce::SpeakingSwapchain::SameSize::kWaits);
    uint64_t present = 0;
    const auto presents = [&](uint64_t swapchain, uint64_t pixels) {
        return speaker.Speaks(swapchain, pixels, [&present] { return ++present; });
    };
    ASSERT_TRUE(presents(1, 1000));
    speaker.Ended(2);
    speaker.Ended(0);
    EXPECT_FALSE(speaker.MaySpeak(2)) << "another one ended";
    speaker.Ended(1);
    EXPECT_TRUE(speaker.MaySpeak(2));
    EXPECT_TRUE(presents(2, 500));
}

// The replacement presented on another thread right when the old swapchain was destroyed: its report was withdrawn as if it
// were the old one's, and an HDR game counted as one that reports nothing until its next Present.
TEST(SpeakingSwapchainTest, TheEndOfASwapchainLeavesTheReportOfItsReplacement) {
    ce::SpeakingSwapchain speaker;
    uint64_t reported = 0;
    ASSERT_TRUE(speaker.CommitPresent(1, 1000, 1));
    ASSERT_TRUE(speaker.PublishIfSpeaking(1, [&] { reported = 1; }));
    EXPECT_FALSE(speaker.Ended(2, [&] { reported = 0; })) << "another one ended";
    EXPECT_EQ(reported, 1u);

    std::thread replacement;
    EXPECT_TRUE(speaker.Ended(1, [&] {
        // It speaks from here on, and its report waits for this one to be gone.
        EXPECT_TRUE(speaker.CommitPresent(2, 1000, 2));
        replacement = std::thread([&] { EXPECT_TRUE(speaker.PublishIfSpeaking(2, [&] { reported = 2; })); });
        reported = 0;
    }));
    replacement.join();
    EXPECT_EQ(reported, 2u);

    EXPECT_FALSE(speaker.PublishIfSpeaking(1, [&] { reported = 1; })) << "a late report of the old one";
    EXPECT_FALSE(speaker.Ended(1, [&] { reported = 0; }));
    EXPECT_FALSE(speaker.WithdrawIfNobodySpeaks([&] { reported = 0; }));
    EXPECT_EQ(reported, 2u);
    speaker.Ended(2);  // replaced, its report left in place
    EXPECT_TRUE(speaker.WithdrawIfNobodySpeaks([&] { reported = 0; }));
    EXPECT_EQ(reported, 0u);
}

TEST(SpeakingSwapchainTest, AGameThatLowersItsResolutionSpeaksOn) {
    PresentingSwapchains windows;
    EXPECT_TRUE(windows.Present(1, 3840ull * 2160));
    EXPECT_FALSE(windows.Present(2, 1920ull * 1080));
    EXPECT_TRUE(windows.Present(2, 1920ull * 1080)) << "the old one presents no more";
    EXPECT_TRUE(windows.Present(3, 1920ull * 1080)) << "a new swapchain of the same size";
    EXPECT_TRUE(windows.Present(3, 1280ull * 720)) << "the same swapchain resized";
    EXPECT_TRUE(windows.Present(4, 1280ull * 720));
}

TEST(SpeakingSwapchainTest, FailedPresentDoesNotCommitReplacementSwapchain) {
    ce::SpeakingSwapchain speaker(ce::SpeakingSwapchain::SameSize::kWaits);
    uint64_t present = 0;
    const auto visible = [](uintptr_t) { return true; };
    uint64_t order = 0;
    ASSERT_TRUE(speaker.MayPresent(1, 1920ull * 1080, [&] { return ++present; }, order, 10, visible));
    ASSERT_TRUE(speaker.CommitPresent(1, 1920ull * 1080, order, 10, visible));

    // A larger visible swapchain B qualifies before vkQueuePresentKHR, then its Present fails.
    EXPECT_TRUE(speaker.MayPresent(2, 3840ull * 2160, [&] { return ++present; }, order, 20, visible));
    // CommitPresent is intentionally NOT called for the failed Present.
    EXPECT_TRUE(speaker.MaySpeak(1)) << "A must remain owner after B's failed Present";
    EXPECT_FALSE(speaker.MaySpeak(2));
    EXPECT_TRUE(speaker.MayPresent(1, 1920ull * 1080, [&] { return ++present; }, order, 10, visible));

    // Same for a smaller replacement on the same window: a failed second Present must not take over.
    EXPECT_FALSE(speaker.MayPresent(3, 1280ull * 720, [&] { return ++present; }, order, 10, visible));
    EXPECT_FALSE(speaker.CommitPresent(3, 1280ull * 720, order, 10, visible));
    EXPECT_TRUE(speaker.MayPresent(3, 1280ull * 720, [&] { return ++present; }, order, 10, visible));
    // Failed second Present: no CommitPresent.
    EXPECT_TRUE(speaker.MaySpeak(1));
    EXPECT_TRUE(speaker.CommitPresent(1, 1920ull * 1080, ++present, 10, visible));
    EXPECT_FALSE(speaker.MayPresent(3, 1280ull * 720, [&] { return ++present; }, order, 10, visible))
        << "A's successful Present cleared the challenger";

    // Ending the speaking swapchain reports true once; ending a non-speaking one reports false.
    EXPECT_FALSE(speaker.Ended(2));
    EXPECT_TRUE(speaker.Ended(1));
    EXPECT_FALSE(speaker.Ended(1));
    EXPECT_TRUE(speaker.MaySpeak(2));
}

TEST(SpeakingSwapchainTest, DxgiDifferentVisibleWindowCannotStealBySizeOrRate) {
    ce::SpeakingSwapchain speaker(ce::SpeakingSwapchain::SameSize::kSpeaks);
    uint64_t present = 0;
    const auto visible = [](uintptr_t hwnd) { return hwnd == 10 || hwnd == 20; };
    ASSERT_TRUE(speaker.Speaks(1, 1920ull * 1080, [&] { return ++present; }, 10, visible));
    for (int i = 0; i < 10; ++i) {
        EXPECT_FALSE(speaker.Speaks(2, 1280ull * 720, [&] { return ++present; }, 20, visible));
        EXPECT_FALSE(speaker.Speaks(3, 1920ull * 1080, [&] { return ++present; }, 20, visible));
    }
    EXPECT_TRUE(speaker.MaySpeak(1));
    // Same-window alias/proxy of the same size speaks immediately.
    EXPECT_TRUE(speaker.Speaks(4, 1920ull * 1080, [&] { return ++present; }, 10, visible));
    // Once the previous window is hidden, the other visible window may take over (smaller waits for 2 Presents).
    const auto onlyTwenty = [](uintptr_t hwnd) { return hwnd == 20; };
    EXPECT_FALSE(speaker.Speaks(2, 1280ull * 720, [&] { return ++present; }, 20, onlyTwenty));
    EXPECT_TRUE(speaker.Speaks(2, 1280ull * 720, [&] { return ++present; }, 20, onlyTwenty));
}

// The layer's place decides about what follows. What the process presents is said once it is on the screen: a swapchain
// that is out of date fails to present, and had named its colours and window by then. A frame carries its own colours.
TEST(SharedHdrSourceVulkanTest, TheLayerReportsWhatHasBeenPresented) {
    const std::string source = ce::test_source::ReadFile("hook/vulkan_layer/vulkan_layer_present.cpp");
    const size_t claim = source.find("LayerIPC_ClaimPresentation(");
    ASSERT_NE(claim, std::string::npos);
    EXPECT_LT(claim, source.find("RepublishCaptureTransportForHost("));
    EXPECT_LT(claim, source.find("InitializeCapture("));
    EXPECT_LT(claim, source.find("CaptureFrame("));
    const size_t mayShow = source.find("LayerIPC_PresentMayShowGame(");
    ASSERT_NE(mayShow, std::string::npos);
    EXPECT_EQ(source.find("LayerIPC_PresentShowsGame("), std::string::npos);
    const size_t present = source.find("disp->fp_vkQueuePresentKHR(queue,");
    ASSERT_NE(present, std::string::npos);
    const size_t shown = source.find("ce::vulkan_present::Presented(res,", present);
    ASSERT_NE(shown, std::string::npos);
    const size_t commit = source.find("LayerIPC_CommitPresentedSwapchain(", shown);
    ASSERT_NE(commit, std::string::npos);
    const size_t report = source.find("LayerIPC_ReportPresentedColor(", commit);
    EXPECT_GT(report, shown);
    EXPECT_LT(report, shown + 300);

    const std::string ipc = ce::test_source::ReadFile("hook/vulkan_layer/layer_ipc.cpp");
    const size_t endCreate = ipc.find("void LayerIPC_EndSwapchainCreation(");
    ASSERT_NE(endCreate, std::string::npos);
    const std::string endCreateBody = ipc.substr(endCreate, ipc.find("\n}\n", endCreate) - endCreate);
    EXPECT_NE(endCreateBody.find("g_retiredSpeakerPendingWithdraw.store("), std::string::npos);
    const size_t destroyed = ipc.find("void LayerIPC_SwapchainDestroyed(");
    ASSERT_NE(destroyed, std::string::npos);
    const std::string destroyedBody = ipc.substr(destroyed, ipc.find("\n}\n", destroyed) - destroyed);
    EXPECT_NE(destroyedBody.find("g_speaker.Ended(handle, withdraw)"), std::string::npos);
    EXPECT_NE(destroyedBody.find("g_retiredSpeakerPendingWithdraw.compare_exchange_strong("), std::string::npos);
    EXPECT_NE(destroyedBody.find("PresentedColors().Withdraw("), std::string::npos);
    const size_t commitIpc = ipc.find("bool LayerIPC_CommitPresentedSwapchain(");
    ASSERT_NE(commitIpc, std::string::npos);
    const std::string commitIpcBody = ipc.substr(commitIpc, ipc.find("\n}\n", commitIpc) - commitIpc);
    EXPECT_NE(commitIpcBody.find("g_retiredSpeakerPendingWithdraw.store(0"), std::string::npos);
}

// FP16 pixels a game declares nothing about are HDR where the display is, and that is decided when they are recorded.
TEST(PresentedColorTest, AFrameOfUndeclaredScRgbIsHdrOnAnHdrDisplayOnly) {
    EXPECT_TRUE(FramePresentsHdrOn(SHARED_FRAME_CAPTURE_PRESENTED_HDR, false));
    EXPECT_TRUE(FramePresentsHdrOn(SHARED_FRAME_CAPTURE_PRESENTED_HDR, true));
    EXPECT_TRUE(FramePresentsHdrOn(SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB, true));
    EXPECT_FALSE(FramePresentsHdrOn(SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB, false));
    EXPECT_FALSE(FramePresentsHdrOn(SHARED_FRAME_CAPTURE_DISPLAY_TIMING_RESOLVED, true));
}

// Automatic capture records the composed picture then, instead of taking HDR10 pixels for SDR.
TEST(PresentedColorTest, OnlyATenBitChainOnAnHdrDisplayLeavesInjectColoursOpen) {
    EXPECT_TRUE(InjectColorsAreUnknown(PresentedColor::Undeclared, true));
    EXPECT_FALSE(InjectColorsAreUnknown(PresentedColor::Undeclared, false));
    for (const PresentedColor known : {PresentedColor::NotReported, PresentedColor::Sdr, PresentedColor::Hdr,
                                       PresentedColor::UndeclaredScRgb})
        EXPECT_FALSE(InjectColorsAreUnknown(known, true)) << PresentedColorName(known);
}

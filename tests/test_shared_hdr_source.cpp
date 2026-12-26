#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <set>
#include <string>

#include "common/ipc/shared_defs.h"
#include "hook/present/presented_color_report.h"
#include "hook/present/speaking_swapchain.h"
#include "hook/vulkan_layer/vulkan_presented_color.h"
#include "source_fragment_reader.h"

// What each game presents (SharedMemoryLayout::PresentedColors). The layout lives as long as CaptureEngine, so it sees
// one game after the other and sometimes two at once.

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;

class SharedHdrSourceTest : public ::testing::Test {
protected:
    void Report(uint32_t pid, PresentedColor color) {
        EXPECT_TRUE(layout_->PresentedColors().Report(pid, color));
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
    EXPECT_EQ(layout_->PresentedColorCaptureFlag(kGame),
              static_cast<uint32_t>(SHARED_FRAME_CAPTURE_PRESENTED_HDR));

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
    EXPECT_FALSE(layout_->PresentedColors().Report(0, PresentedColor::Hdr));
}

TEST_F(SharedHdrSourceTest, AFullTableRefusesInsteadOfForgettingAnotherGame) {
    for (uint32_t pid = 1; pid <= PresentedColorReports::kProcesses; ++pid)
        Report(pid, PresentedColor::Hdr);
    EXPECT_FALSE(layout_->PresentedColors().Report(kGame, PresentedColor::Hdr));
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::NotReported);
    for (uint32_t pid = 1; pid <= PresentedColorReports::kProcesses; ++pid)
        EXPECT_TRUE(layout_->PresentsHDR(pid));

    const std::set<uint32_t> running{2, 3};
    layout_->PresentedColors().RetireEnded([&](uint32_t pid) { return running.count(pid) != 0; });
    EXPECT_TRUE(layout_->PresentedColors().Report(kGame, PresentedColor::Hdr));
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

    EXPECT_EQ(layout_->PresentedColorCaptureFlag(kGame), static_cast<uint32_t>(SHARED_FRAME_CAPTURE_NONE));
    Report(kGame, PresentedColor::UndeclaredScRgb);
    EXPECT_EQ(layout_->PresentedColorCaptureFlag(kGame),
              static_cast<uint32_t>(SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB));
    Report(kGame, PresentedColor::Undeclared);
    EXPECT_EQ(layout_->PresentedColorCaptureFlag(kGame), static_cast<uint32_t>(SHARED_FRAME_CAPTURE_NONE));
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

TEST(SpeakingSwapchainTest, AGameThatLowersItsResolutionSpeaksOn) {
    PresentingSwapchains windows;
    EXPECT_TRUE(windows.Present(1, 3840ull * 2160));
    EXPECT_FALSE(windows.Present(2, 1920ull * 1080));
    EXPECT_TRUE(windows.Present(2, 1920ull * 1080)) << "the old one presents no more";
    EXPECT_TRUE(windows.Present(3, 1920ull * 1080)) << "a new swapchain of the same size";
    EXPECT_TRUE(windows.Present(3, 1280ull * 720)) << "the same swapchain resized";
    EXPECT_TRUE(windows.Present(4, 1280ull * 720));
}

TEST(VulkanPresentedColorReporterTest, AnEmptyEntryIsFilledAgain) {
    ce::vulkan_presented_color::Reporter reporter;
    EXPECT_TRUE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::NotReported));
    EXPECT_FALSE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::Hdr));
    EXPECT_TRUE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::NotReported)) << "a new host's layout";
}

TEST(VulkanPresentedColorReporterTest, ADxgiHookInTheSameProcessKnowsBetterUntilThePictureChanges) {
    ce::vulkan_presented_color::Reporter reporter;
    EXPECT_TRUE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::NotReported));
    EXPECT_FALSE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::Sdr)) << "the game declared SDR";
    EXPECT_FALSE(reporter.ShouldReport(PresentedColor::Sdr, PresentedColor::Sdr));
    EXPECT_TRUE(reporter.ShouldReport(PresentedColor::Hdr, PresentedColor::Sdr));
}

// A CaptureEngine restarted beside a running game gets a new layout. It learns what the game presents before media can
// open the game's textures, and before a capture that can fail.
TEST(SharedHdrSourceVulkanTest, TheLayerReportsWithEveryPresentBeforeItHandsOverTextures) {
    const std::string source = ce::test_source::ReadFile("hook/vulkan_layer/vulkan_layer_present.cpp");
    const size_t report = source.find("LayerIPC_ReportPresentedColor(");
    ASSERT_NE(report, std::string::npos);
    EXPECT_LT(report, source.find("RepublishCaptureTransportForHost("));
    EXPECT_LT(report, source.find("InitializeCapture("));
    EXPECT_LT(report, source.find("CaptureFrame("));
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

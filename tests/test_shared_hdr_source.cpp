#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "common/ipc/shared_defs.h"
#include "source_fragment_reader.h"

// Which game presents HDR (SharedMemoryLayout::SetPresentsHDR). The layout lives as long as CaptureEngine, so it sees
// one game after the other and sometimes two at once.

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;

class SharedHdrSourceTest : public ::testing::Test {
protected:
    const std::unique_ptr<SharedMemoryLayout> layout_ = std::make_unique<SharedMemoryLayout>();
};

}  // namespace

TEST_F(SharedHdrSourceTest, TheSourcesOwnReportIsFollowed) {
    layout_->SetSourcePid(kGame);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    layout_->SetPresentsHDR(kGame, true);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kGame));
    layout_->SetPresentsHDR(kGame, false);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(kGame));
}

// Nothing in a Direct3D 9, OpenGL or DirectDraw game reports a colour space. It used to be recorded and photographed
// as HDR when the game before it had been.
TEST_F(SharedHdrSourceTest, AGameThatReportsNothingDoesNotInheritHdrFromTheOneBefore) {
    layout_->SetSourcePid(kGame);
    layout_->SetPresentsHDR(kGame, true);

    layout_->SetSourcePid(kOther);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(kOther));
    layout_->SetPresentsHDR(kGame, true);  // the first one still runs in the background
    EXPECT_FALSE(layout_->SourcePresentsHDR());
}

TEST_F(SharedHdrSourceTest, AnSdrGameInTheBackgroundDoesNotTakeBackAnothersReport) {
    layout_->SetSourcePid(kGame);
    layout_->SetPresentsHDR(kGame, true);
    layout_->SetPresentsHDR(kOther, false);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
}

// Both report with every present, in any order.
TEST_F(SharedHdrSourceTest, OfTwoHdrGamesTheSourceKeepsItsPlace) {
    layout_->SetSourcePid(kGame);
    layout_->SetPresentsHDR(kGame, true);
    layout_->SetPresentsHDR(kOther, true);
    EXPECT_TRUE(layout_->SourcePresentsHDR());

    layout_->SetSourcePid(kOther);
    layout_->SetPresentsHDR(kGame, true);
    layout_->SetPresentsHDR(kOther, true);
    layout_->SetPresentsHDR(kGame, true);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kOther));
}

// A Vulkan game reports with its swapchain, which can be before its hook has made it the source.
TEST_F(SharedHdrSourceTest, AReportMadeBeforeTheProcessIsTheSourceCounts) {
    layout_->SetPresentsHDR(kGame, true);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    layout_->SetSourcePid(kGame);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
}

TEST_F(SharedHdrSourceTest, ASplitRendererSpeaksForTheGameItRendersFor) {
    layout_->SetSourcePid(kGame);
    layout_->SetPresentsHDR(kOther, true);
    EXPECT_FALSE(layout_->SourcePresentsHDR());

    layout_->runtimeState.vulkanLayerClaim.store(ce::vulkan_layer_claim::Make(kOther, kGame));
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_TRUE(layout_->PresentsHDR(kOther)) << "its frames carry its own process id";
    layout_->SetPresentsHDR(300, true);
    EXPECT_TRUE(layout_->SourcePresentsHDR()) << "another HDR game does not displace it";

    layout_->runtimeState.vulkanLayerClaim.store(ce::vulkan_layer_claim::Make(kOther, 300));
    EXPECT_FALSE(layout_->SourcePresentsHDR()) << "it renders for somebody else now";
}

TEST_F(SharedHdrSourceTest, WithoutASourceNobodyPresentsForIt) {
    EXPECT_FALSE(layout_->SourcePresentsHDR());
    EXPECT_FALSE(layout_->PresentsHDR(0));
    layout_->SetPresentsHDR(kGame, true);
    EXPECT_FALSE(layout_->SourcePresentsHDR());
}

// The Vulkan layer learns once per swapchain whether it is HDR. A CaptureEngine restarted beside a running game gets a
// new layout, which took that game for SDR when its transport was handed over as it was.
TEST(SharedHdrSourceVulkanTest, TheLayerReportsBeforeCaptureCanFailAndAgainToANewHost) {
    const std::string source = ce::test_source::ReadFile("hook/vulkan_layer/layer_capture_frame.cpp");
    const size_t initialize = source.find("void InitializeCapture(");
    ASSERT_NE(initialize, std::string::npos);
    EXPECT_LT(source.find("LayerIPC_SetPresentsHDR(", initialize), source.find("return;", initialize));

    const size_t handover = source.find("HostRepublish RepublishCaptureTransportForHost(");
    ASSERT_NE(handover, std::string::npos);
    const size_t repeat = source.find("LayerIPC_RepeatPresentsHDR();", handover);
    ASSERT_NE(repeat, std::string::npos);
    EXPECT_LT(repeat, source.find("LayerIPC_SetTextures(", handover)) << "before media can open the textures";
}

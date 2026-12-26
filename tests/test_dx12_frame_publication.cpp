#include <gtest/gtest.h>

#include <memory>

#include "hook/d3d12/dx12_frame_publication.h"

// A copy can wait for CE's overlay or for the Present that shows it. The next capture has reported what the game presents
// by then, and the waiting copy used to be labelled with that: after an HDR switch an HDR picture as SDR, or the reverse.

using ce::dx12_frame_publication::CopiedFrame;
using ce::dx12_frame_publication::WriteRingEntry;

namespace {

class Dx12FramePublicationTest : public ::testing::Test {
protected:
    // What PublishDX12CapturedFrame keeps of a copy made while the game presents `color`.
    CopiedFrame Copy(uint32_t frameNumber, PresentedColor color) {
        EXPECT_TRUE(layout_->PresentedColors().Report(GetCurrentProcessId(), {color}));
        CopiedFrame frame;
        frame.desc.frameNumber = frameNumber;
        frame.desc.textureIndex = 1;
        frame.desc.fenceValue = 40 + frameNumber;
        frame.desc.width = 2560;
        frame.desc.height = 1440;
        frame.desc.format = DXGI_FORMAT_R10G10B10A2_UNORM;
        frame.adapter = LUID{3, 4};
        frame.transportGeneration = generation_;
        frame.presentedColor = PresentedColorCaptureFlagOf(color);
        return frame;
    }

    const std::unique_ptr<SharedMemoryLayout> layout_ = std::make_unique<SharedMemoryLayout>();
    // Begun before the textures exist, as PublishDX12CapturedFrame does.
    const uint32_t generation_ = ce::producer::Turn(*layout_, GetCurrentProcessId()).BeginTransport();
};

}  // namespace

TEST_F(Dx12FramePublicationTest, AWaitingCopyKeepsWhatItWasPresentedAs) {
    const CopiedFrame hdr = Copy(1, PresentedColor::Hdr);
    const CopiedFrame sdr = Copy(2, PresentedColor::Sdr);
    const CopiedFrame undeclared = Copy(3, PresentedColor::UndeclaredScRgb);
    for (const CopiedFrame* frame : {&hdr, &sdr, &undeclared})
        ASSERT_TRUE(WriteRingEntry(*layout_, *frame, 1000, nullptr, {}));

    const FrameSlot* const slots = layout_->frameRing.slots;
    EXPECT_EQ(slots[0].captureFlags, static_cast<uint32_t>(SHARED_FRAME_CAPTURE_PRESENTED_HDR));
    EXPECT_EQ(slots[1].captureFlags, static_cast<uint32_t>(SHARED_FRAME_CAPTURE_NONE));
    EXPECT_EQ(slots[2].captureFlags, static_cast<uint32_t>(SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB));
}

TEST_F(Dx12FramePublicationTest, TheEntryCarriesTheCopyAndItsTiming) {
    FrameCaptureMetadata metadata;
    metadata.captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT;
    metadata.displayTimingSequence = 77;
    metadata.displayTimingGeneration = 3;
    ce::producer::Transport handles;
    handles.textures[1] = 0x1A4;
    handles.fence = 0x1B8;
    const auto entry = WriteRingEntry(*layout_, Copy(9, PresentedColor::Hdr), 1234, &metadata, handles);
    const FrameSlot& slot = layout_->frameRing.slots[0];
    ASSERT_TRUE(entry);
    EXPECT_TRUE(entry.wasEmpty);
    EXPECT_EQ(entry.index, 0u);
    EXPECT_EQ(entry.depth, 0u);
    EXPECT_EQ(slot.captureFlags,
              static_cast<uint32_t>(SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT | SHARED_FRAME_CAPTURE_PRESENTED_HDR));
    EXPECT_EQ(slot.timestamp, 1234);
    EXPECT_EQ(slot.fenceValue, 49u);
    EXPECT_EQ(slot.frameIndex, 9u);
    EXPECT_EQ(slot.textureIndex, 1);
    EXPECT_EQ(slot.transportGeneration, generation_);
    EXPECT_EQ(layout_->GetSharedHandle(1), 0x1A4u);
    EXPECT_EQ(layout_->GetFenceShareHandle(), 0x1B8u);
    EXPECT_EQ(layout_->GetWidth(), 2560u);
    EXPECT_EQ(slot.displayTimingSequence, 77u);
    EXPECT_EQ(slot.displayTimingGeneration, 3u);
    EXPECT_EQ(slot.sourcePid, GetCurrentProcessId());
    EXPECT_EQ(slot.geometry.width, 2560u);
    EXPECT_EQ(slot.geometry.height, 1440u);
    EXPECT_EQ(slot.geometry.format, static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM));
    EXPECT_EQ(slot.geometry.adapterLuidLow, 3);
    EXPECT_EQ(slot.geometry.adapterLuidHigh, 4);
    EXPECT_EQ(slot.valid.load(), 1u);
    EXPECT_EQ(layout_->frameRing.writeIndex.load(), 1u);
}

TEST_F(Dx12FramePublicationTest, AFullRingDropsTheFrameAndCountsIt) {
    const CopiedFrame frame = Copy(1, PresentedColor::Sdr);
    for (int i = 0; i < FRAME_RING_SIZE; ++i)
        ASSERT_TRUE(WriteRingEntry(*layout_, frame, i, nullptr, {}));
    EXPECT_FALSE(WriteRingEntry(*layout_, frame, 99, nullptr, {}));
    EXPECT_EQ(layout_->frameRing.droppedFrames.load(), 1u);
    EXPECT_EQ(layout_->runtimeState.injectProducerMetadataFullDrops.load(), 1u);
    EXPECT_EQ(layout_->frameRing.writeIndex.load(), static_cast<uint32_t>(FRAME_RING_SIZE));
}

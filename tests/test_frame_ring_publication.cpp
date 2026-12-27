#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <thread>

#include "common/capture/capture_base.h"
#include "common/capture/frame_ring_publication.h"

// Every hooked process maps the same frame ring and sees the same recording. Only frames of the session's source belong
// in it, and only one process at a time may write.

using ce::frame_ring::Frame;
using ce::frame_ring::Outcome;
using ce::frame_ring::Publish;

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;

class FrameRingPublicationTest : public ::testing::Test {
protected:
    void WantInjectVideo() {
        layout_->runtimeState.captureRequested.store(true);
        layout_->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested, true);
    }
    const FrameSlot& Slot(uint32_t index) const {
        return layout_->frameRing.slots[index % FRAME_RING_SIZE];
    }

    const std::unique_ptr<SharedMemoryLayout> layout_ = std::make_unique<SharedMemoryLayout>();
};

}  // namespace

// A second game in the background saw the recording and wrote its frames, and its textures' handles, between those of
// the recorded one.
TEST_F(FrameRingPublicationTest, OnlyTheSourcesFramesAreTaken) {
    WantInjectVideo();
    layout_->BeginSource(kGame);
    EXPECT_TRUE(layout_->InjectVideoWantedFrom(kGame));
    EXPECT_FALSE(layout_->InjectVideoWantedFrom(kOther));
    EXPECT_TRUE(Publish(*layout_, kGame, Frame{}));
    const auto refused = Publish(*layout_, kOther, Frame{});
    EXPECT_FALSE(refused);
    EXPECT_EQ(refused.outcome, Outcome::kNotTheSource);
    EXPECT_EQ(layout_->frameRing.writeIndex.load(), 1u);
    EXPECT_EQ(Slot(0).sourcePid, kGame);

    EXPECT_FALSE(layout_->PublishAdapter(kOther, 7, 0));
    EXPECT_TRUE(layout_->PublishAdapter(kGame, 3, 0));
    EXPECT_FALSE(layout_->PublishAdapter(kGame, 3, 0)) << "no news";
    EXPECT_EQ(layout_->GetLuidLowPart(), 3);

    layout_->BeginSource(kOther);
    EXPECT_TRUE(Publish(*layout_, kOther, Frame{}));
    EXPECT_EQ(Slot(1).sourceAttachment, layout_->GetSource().attachment);
    EXPECT_FALSE(Publish(*layout_, kGame, Frame{}));
}

TEST_F(FrameRingPublicationTest, ASplitRendererProducesForItsGame) {
    WantInjectVideo();
    layout_->BeginSource(kGame);
    layout_->runtimeState.PublishVulkanLayerClaim(kOther, kGame);
    EXPECT_TRUE(layout_->InjectVideoWantedFrom(kOther));
    EXPECT_TRUE(Publish(*layout_, kOther, Frame{}));
    EXPECT_EQ(Slot(0).sourceAttachment, layout_->GetSource().attachment);

    layout_->ReleaseSource(kGame);
    EXPECT_FALSE(Publish(*layout_, kOther, Frame{})) << "it is never the source itself";
    EXPECT_EQ(layout_->GetSourcePid(), 0u);
}

TEST_F(FrameRingPublicationTest, WithoutASourceTheFirstProducerBecomesIt) {
    EXPECT_TRUE(Publish(*layout_, kGame, Frame{}));
    EXPECT_EQ(layout_->GetSourcePid(), kGame);
    EXPECT_FALSE(Publish(*layout_, kOther, Frame{}));
}

// Two writers used to take the same place in the ring. The outgoing source can still be at it when the next one begins.
TEST_F(FrameRingPublicationTest, OneProcessWritesAtATime) {
    layout_->BeginSource(kOther);
    ASSERT_TRUE(layout_->frameRing.TryBeginWrite(kGame));
    EXPECT_EQ(Publish(*layout_, kOther, Frame{}).outcome, Outcome::kOtherWriter);
    EXPECT_EQ(layout_->frameRing.writeIndex.load(), 0u);

    layout_->frameRing.RetireEndedWriter([](uint32_t) { return true; });
    EXPECT_FALSE(Publish(*layout_, kOther, Frame{})) << "it is alive and may still write";
    layout_->frameRing.RetireEndedWriter([](uint32_t pid) { return pid != kGame; });
    EXPECT_TRUE(Publish(*layout_, kOther, Frame{}));
    EXPECT_EQ(layout_->frameRing.writerPid.load(), 0u);
}

TEST_F(FrameRingPublicationTest, SourcesThatTakeTurnsLoseNoPlaceInTheRing) {
    constexpr int kTurns = 20000;
    std::atomic<uint32_t> published{0};
    std::atomic<int> producing{2};
    const auto produce = [&](uint32_t pid) {
        for (int turn = 0; turn < kTurns; ++turn) {
            layout_->BeginSource(pid);
            Frame frame;
            frame.textureIndex = static_cast<int32_t>(pid);
            if (Publish(*layout_, pid, frame))
                published.fetch_add(1);
        }
        producing.fetch_sub(1);
    };
    std::thread first([&] { produce(kGame); });
    std::thread second([&] { produce(kOther); });
    // As media does: a slot is the reader's until it gives the slot back.
    FrameRingBuffer& ring = layout_->frameRing;
    uint32_t read = 0;
    uint32_t mixed = 0;
    for (;;) {
        const bool last = producing.load() == 0;
        if (read != ring.writeIndex.load(std::memory_order_acquire)) {
            const FrameSlot& slot = Slot(read);
            mixed += slot.textureIndex != static_cast<int32_t>(slot.sourcePid) ? 1 : 0;
            ring.readIndex.store(++read, std::memory_order_release);
        } else if (last) {
            break;
        } else {
            std::this_thread::yield();
        }
    }
    first.join();
    second.join();
    EXPECT_EQ(mixed, 0u) << "a slot was written by two games";
    EXPECT_EQ(read, published.load());
    EXPECT_EQ(ring.writerPid.load(), 0u);
}

// Size, format and adapter used to be read from fields that are those of the textures published last.
TEST_F(FrameRingPublicationTest, AFrameCarriesWhatItIsMadeOf) {
    Frame frame;
    frame.timestampQpc = 1234;
    frame.fenceValue = 9;
    frame.textureIndex = 2;
    frame.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, {});
    frame.geometry = {2560, 1440, 24, 3, 4};
    frame.color.flag = SHARED_FRAME_CAPTURE_PRESENTED_HDR;
    ASSERT_TRUE(Publish(*layout_, kGame, frame));
    const FrameSlot& slot = Slot(0);
    EXPECT_EQ(slot.timestamp, 1234);
    EXPECT_EQ(slot.fenceValue, 9u);
    EXPECT_EQ(slot.textureIndex, 2);
    EXPECT_EQ(slot.transportGeneration, layout_->GetTransportGeneration());
    EXPECT_EQ(slot.geometry.width, 2560u);
    EXPECT_EQ(slot.geometry.height, 1440u);
    EXPECT_EQ(slot.geometry.format, 24u);
    EXPECT_EQ(slot.geometry.adapterLuidLow, 3);
    EXPECT_EQ(slot.geometry.adapterLuidHigh, 4);
    EXPECT_EQ(slot.captureFlags, SHARED_FRAME_CAPTURE_PRESENTED_HDR);
    EXPECT_EQ(slot.valid.load(), 1u);
}

// The handles went out before the ring was taken. A game that lost the place in between wrote them under the generation of
// the next one, which media cannot tell from that one's own.
TEST_F(FrameRingPublicationTest, AGameThatLostThePlaceLeavesTheNextOnesHandlesAlone) {
    ce::producer::Transport own;
    own.textures[0] = 0x100;
    own.fence = 0x101;
    ce::producer::Transport next;
    next.textures[0] = 0x200;
    next.fence = 0x201;
    Frame late;
    late.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, own);
    layout_->BeginSource(kOther);
    const uint32_t generation = ce::producer::PublishTransport(*layout_, kOther, next);

    EXPECT_EQ(Publish(*layout_, kGame, late, &own).outcome, Outcome::kNotTheSource);
    ce::producer::Refusal refusal{};
    EXPECT_EQ(ce::producer::PublishTransport(*layout_, kGame, own, &refusal), 0u);
    EXPECT_EQ(refusal, ce::producer::Refusal::kNotTheSource);
    EXPECT_EQ(layout_->GetSharedHandle(0), 0x200u);
    EXPECT_EQ(layout_->GetFenceShareHandle(), 0x201u);
    EXPECT_EQ(layout_->GetTransportGeneration(), generation);

    // Back in its place, it has to hand its textures over again before a frame of them can be read.
    layout_->BeginSource(kGame);
    EXPECT_EQ(Publish(*layout_, kGame, late).outcome, Outcome::kTransportReplaced);
    late.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, own);
    EXPECT_TRUE(Publish(*layout_, kGame, late));
}

// The place can change hands while the handles are being written.
TEST_F(FrameRingPublicationTest, TheNextGameWaitsUntilTheHandlesAreComplete) {
    layout_->BeginSource(kGame);
    ce::producer::Refusal refusal{};
    {
        ce::producer::Turn turn(*layout_, kGame);
        ASSERT_TRUE(turn);
        turn.BeginTransport();
        layout_->BeginSource(kOther);
        EXPECT_EQ(ce::producer::PublishTransport(*layout_, kOther, {}, &refusal), 0u);
        EXPECT_EQ(refusal, ce::producer::Refusal::kOtherWriter);
    }
    EXPECT_NE(ce::producer::PublishTransport(*layout_, kOther, {}, &refusal), 0u);
    EXPECT_EQ(refusal, ce::producer::Refusal::kNone);
}

// The Vulkan layer makes its textures with the swapchain. A game in the background that creates one after the recorded
// game has ended is not what the user wants recorded: the desktop is.
TEST_F(FrameRingPublicationTest, PreparingTexturesDoesNotMakeAGameTheSource) {
    const auto leave = ce::producer::VacantPlace::kLeave;
    Frame frame;
    frame.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, {}, nullptr, leave);
    EXPECT_NE(frame.transportGeneration, 0u);
    EXPECT_EQ(layout_->GetSourcePid(), 0u);
    ce::producer::PublishTransport(*layout_, kOther, {}, nullptr, leave);
    EXPECT_EQ(layout_->GetSourcePid(), 0u);

    // A frame does, and its textures have to be handed over again when another game's are there by then.
    EXPECT_EQ(Publish(*layout_, kGame, frame).outcome, Outcome::kTransportReplaced);
    EXPECT_EQ(layout_->GetSourcePid(), kGame);
    EXPECT_TRUE(layout_->TransportReplacedByAnother(kGame, frame.transportGeneration));
    EXPECT_EQ(ce::producer::PublishTransport(*layout_, kOther, {}, nullptr, leave), 0u);
    frame.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, {}, nullptr, leave);
    EXPECT_TRUE(Publish(*layout_, kGame, frame));
}

TEST_F(FrameRingPublicationTest, GamesThatTakeTurnsNeverMixTheirHandles) {
    constexpr int kTurns = 20000;
    const auto handlesAreOf = [&](uint32_t pid) {
        for (int slot = 0; slot < SHARED_TEXTURE_SLOT_COUNT; ++slot) {
            if (layout_->GetSharedHandle(slot) != pid)
                return false;
        }
        return layout_->GetFenceShareHandle() == pid && layout_->GetWidth() == pid;
    };
    const auto produce = [&](uint32_t pid) {
        ce::producer::Transport transport;
        transport.textures.fill(pid);
        transport.fence = pid;
        transport.geometry.width = pid;
        for (int turn = 0; turn < kTurns; ++turn) {
            layout_->BeginSource(pid);
            ce::producer::PublishTransport(*layout_, pid, transport);
            ce::producer::Turn look(*layout_, pid);
            if (look && layout_->TransportIsOf(pid) && !handlesAreOf(pid)) {
                ADD_FAILURE() << "handles of two games under one generation";
                return;
            }
        }
    };
    std::thread first([&] { produce(kGame); });
    std::thread second([&] { produce(kOther); });
    first.join();
    second.join();
    EXPECT_EQ(layout_->frameRing.writerPid.load(), 0u);
}

// Media looks for the fence of a frame where the frame's own textures have it. What was used last stayed set when the next
// game brought textures of its own.
TEST_F(FrameRingPublicationTest, TheNextGamesFenceIsFoundAfterOneThatUsedMediasTextures) {
    ce::producer::Transport imported;
    imported.fence = 0x300;
    imported.encoderTextures = true;
    layout_->BeginSource(kGame);
    ce::producer::PublishTransport(*layout_, kGame, imported);
    EXPECT_TRUE(layout_->encoderTextures.InUse());

    layout_->BeginSource(kOther);
    ce::producer::Transport own;
    own.fence = 0x400;
    ce::producer::PublishTransport(*layout_, kOther, own);
    EXPECT_FALSE(layout_->encoderTextures.InUse());
    EXPECT_EQ(layout_->GetFenceShareHandle(), 0x400u);
}

// A Vulkan game that ended asked whether the textures in place were its own and took back its request and use then. In
// between another game, or another device of its own process, could have published, whose request and use it took.
TEST_F(FrameRingPublicationTest, AProducerThatGoesTakesBackOnlyWhatIsItsOwn) {
    EncoderTextures& textures = layout_->encoderTextures;
    const auto publish = [this](uint32_t pid, uint32_t device) {
        ce::producer::Transport transport;
        transport.fence = pid + device;
        transport.encoderTextures = true;
        transport.wantsEncoderTextures = EncoderTextures::Producer(pid, device);
        return ce::producer::PublishTransport(*layout_, pid, transport);
    };
    layout_->BeginSource(kGame);
    const uint32_t first = publish(kGame, 1);
    const uint32_t second = publish(kGame, 2);  // the same process
    textures.GiveUp(EncoderTextures::Producer(kGame, 1));
    EXPECT_FALSE(textures.EndUse(first));
    EXPECT_TRUE(textures.Wanted());
    EXPECT_TRUE(textures.IsUsedBy(second));

    layout_->BeginSource(kOther);
    const uint32_t others = publish(kOther, 2);
    textures.GiveUp(EncoderTextures::Producer(kGame, 2));
    EXPECT_FALSE(textures.EndUse(second));
    EXPECT_TRUE(textures.Wanted());
    EXPECT_TRUE(textures.IsUsedBy(others));

    textures.GiveUp(EncoderTextures::Producer(kOther, 2));
    EXPECT_TRUE(textures.EndUse(others));
    EXPECT_FALSE(textures.Wanted());
    EXPECT_FALSE(textures.InUse());
    EXPECT_FALSE(textures.EndUse(0));
}

TEST(EncoderTexturesTest, AGameThatEndsNeverSilencesTheOneThatPublishes) {
    constexpr size_t kGames = 20000;
    constexpr uint32_t kEnding = 1;
    constexpr uint32_t kPublished = 2;
    const auto places = std::make_unique<EncoderTextures[]>(kGames);
    for (size_t i = 0; i < kGames; ++i) {
        places[i].Use(kEnding);
        places[i].Want(EncoderTextures::Producer(kGame, 1));
    }
    std::thread ending([&] {
        for (size_t i = 0; i < kGames; ++i) {
            places[i].GiveUp(EncoderTextures::Producer(kGame, 1));
            places[i].EndUse(kEnding);
        }
    });
    for (size_t i = 0; i < kGames; ++i) {
        places[i].Use(kPublished);
        places[i].Want(EncoderTextures::Producer(kOther, 1));
    }
    ending.join();
    for (size_t i = 0; i < kGames; ++i) {
        ASSERT_TRUE(places[i].IsUsedBy(kPublished)) << i;
        ASSERT_TRUE(places[i].Wanted()) << i;
    }
}

// The window can have moved to another display before media looks at the frame.
TEST_F(FrameRingPublicationTest, AFrameNamesTheDisplayItWasPresentedOn) {
    layout_->BeginSource(kGame);
    Frame frame;
    frame.color = {SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB, 0x10001};
    ASSERT_TRUE(Publish(*layout_, kGame, frame));
    frame.color = {SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB, 0x20002};
    ASSERT_TRUE(Publish(*layout_, kGame, frame));
    EXPECT_EQ(Slot(0).monitor, 0x10001u);
    EXPECT_EQ(Slot(1).monitor, 0x20002u);
    EXPECT_EQ(Slot(1).captureFlags, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB);
}

namespace {

class PlainCapture final : public CaptureBase {
public:
    void Cleanup() override {}
    void CreateSharedResources(uint32_t, uint32_t, uint32_t) override {}
};

}  // namespace

// A game whose capture starts while another one is followed keeps its handles to itself, and hands them over with its
// first frame that counts.
TEST_F(FrameRingPublicationTest, TexturesOfAGameThatIsNotFollowedAreWithheld) {
    PlainCapture capture;
    capture.width = 1920;
    capture.height = 1080;
    capture.sharedTextureHandles[0].store(reinterpret_cast<HANDLE>(uintptr_t{0x1A4}));
    layout_->BeginSource(kOther);
    layout_->SetSharedHandle(0, 0x999);
    layout_->BeginTransportGeneration(kOther);
    const uint64_t generation = layout_->GetTransportGeneration();

    capture.PublishToSharedMemory(layout_.get());
    EXPECT_FALSE(capture.SignalFrameReady(layout_.get(), 0, 1000, 1));
    EXPECT_EQ(layout_->GetSharedHandle(0), 0x999u);
    EXPECT_EQ(layout_->GetTransportGeneration(), generation);
    EXPECT_EQ(layout_->GetSourcePid(), kOther);

    layout_->ReleaseSource(kOther);
    EXPECT_TRUE(capture.SignalFrameReady(layout_.get(), 0, 2000, 2));
    EXPECT_EQ(layout_->GetSharedHandle(0), 0x1A4u);
    EXPECT_EQ(Slot(0).geometry.width, 1920u);
    EXPECT_EQ(Slot(0).transportGeneration, static_cast<uint32_t>(layout_->GetTransportGeneration()));
}

TEST_F(FrameRingPublicationTest, DeferredCopyIsRefusedAfterSamePidReattaches) {
    const SourceClaim first = layout_->BeginSource(kGame);
    Frame held;
    held.textureIndex = 0;
    held.transportGeneration = ce::producer::PublishTransport(*layout_, kGame, {});
    held.expectedAttachment = first.attachment;

    // Same PID loses ownership and reattaches with a new attachment generation without replacing transport.
    layout_->BeginSource(kOther);
    const SourceClaim second = layout_->BeginSource(kGame);
    ASSERT_NE(second.attachment, first.attachment);
    EXPECT_EQ(Publish(*layout_, kGame, held).outcome, Outcome::kNotTheSource);
    EXPECT_EQ(layout_->frameRing.writeIndex.load(), 0u);

    held.expectedAttachment = second.attachment;
    EXPECT_TRUE(Publish(*layout_, kGame, held));
    EXPECT_EQ(Slot(0).sourceAttachment, second.attachment);
}

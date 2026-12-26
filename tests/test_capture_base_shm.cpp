#include <gtest/gtest.h>
#include <dxgiformat.h>
#include <atomic>
#include <cstdint>

#include "common/capture/capture_base.h"
#include "common/ipc/inject_transport_snapshot.h"

namespace {

constexpr uint32_t SHM_MAGIC = 0xCECAB001;
constexpr uint32_t kProducerPid = 100;

class MockCapture : public CaptureBase {
public:
    void CreateSharedResources(uint32_t w, uint32_t h, uint32_t fmt) override {
        width = w;
        height = h;
        format = fmt;
    }
    void Cleanup() override {
        CleanupSharedHandles();
    }
};

static void InitShm(SharedMemoryLayout& shm) {
    shm.SetMagic(SHM_MAGIC);
    shm.SetVersion(SHARED_MEMORY_VERSION);
    shm.structSize.store(sizeof(SharedMemoryLayout), std::memory_order_release);
    shm.abiSignature.store(SHARED_MEMORY_ABI_SIGNATURE, std::memory_order_release);
}

TEST(CaptureBaseShmTest, PublishToSharedMemoryCopiesMetadata) {
    MockCapture capture;
    capture.width = 1920;
    capture.height = 1080;
    capture.format = 87;
    capture.luidLow = 123;
    capture.luidHigh = 456;

    SharedMemoryLayout shm{};
    InitShm(shm);

    capture.PublishToSharedMemory(&shm);

    EXPECT_EQ(shm.GetWidth(), 1920u);
    EXPECT_EQ(shm.GetHeight(), 1080u);
    EXPECT_EQ(shm.GetFormat(), 87u);
    EXPECT_EQ(shm.GetLuidLowPart(), 123);
    EXPECT_EQ(shm.GetLuidHighPart(), 456);
}

TEST(CaptureBaseShmTest, CleanupSharedHandlesClearsOwnedFence) {
    MockCapture capture;

    HANDLE mockHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x12345678));
    capture.sharedFenceHandle.store(mockHandle, std::memory_order_relaxed);
    capture.sharedFenceHandleOwned.store(true, std::memory_order_relaxed);

    capture.CleanupSharedHandles();

    EXPECT_EQ(capture.sharedFenceHandle.load(std::memory_order_relaxed), (HANDLE)NULL);
    EXPECT_EQ(capture.sharedFenceHandleOwned.load(std::memory_order_relaxed), false);
}

TEST(CaptureBaseShmTest, CleanupSharedHandlesClearsUnownedFence) {
    MockCapture capture;

    capture.sharedFenceHandle.store(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x87654321)),
                                    std::memory_order_relaxed);
    capture.sharedFenceHandleOwned.store(false, std::memory_order_relaxed);

    capture.CleanupSharedHandles();

    EXPECT_EQ(capture.sharedFenceHandle.load(std::memory_order_relaxed), (HANDLE)NULL);
}

TEST(CaptureBaseShmTest, SignalFrameReadyWritesRingWithValidFlag) {
    MockCapture capture;

    SharedMemoryLayout shm{};
    InitShm(shm);
    shm.frameRing.slots[0].displayTimingSequence = 77;
    shm.frameRing.slots[0].captureFlags = SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT |
                                          SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK;
    shm.frameRing.slots[0].displayTimingGeneration = 12;

    bool transitioned = false;
    bool result = capture.SignalFrameReady(&shm, 0, 12345, 1, &transitioned);

    EXPECT_TRUE(result);
    EXPECT_TRUE(transitioned);
    EXPECT_EQ(shm.frameRing.slots[0].timestamp, 12345);
    EXPECT_EQ(shm.frameRing.slots[0].fenceValue, 1u);
    EXPECT_EQ(shm.frameRing.slots[0].textureIndex, 0);
    EXPECT_EQ(shm.frameRing.slots[0].displayTimingSequence, 0u);
    EXPECT_EQ(shm.frameRing.slots[0].captureFlags, SHARED_FRAME_CAPTURE_NONE);
    EXPECT_EQ(shm.frameRing.slots[0].displayTimingGeneration, 0u);
    EXPECT_EQ(shm.frameRing.slots[0].valid.load(std::memory_order_acquire), 1);
}

TEST(CaptureBaseShmTest, OutstandingSlotScanDetectsValidSlots) {
    SharedMemoryLayout shm{};
    InitShm(shm);

    shm.frameRing.slots[0].valid.store(1, std::memory_order_release);
    shm.frameRing.slots[0].textureIndex = 0;
    shm.frameRing.writeIndex.store(1, std::memory_order_release);

    bool outstanding = HasOutstandingCaptureFrameLeases(&shm);
    EXPECT_TRUE(outstanding);

    EXPECT_TRUE(IsCaptureTextureSlotOutstanding(&shm, 0));
    EXPECT_FALSE(IsCaptureTextureSlotOutstanding(&shm, 1));
}

// A producer that re-creates its transport (DX12 swapchain recreation closes the
// old shared handles right before creating new ones) can be handed the very same
// numeric handle values. Frames published before the re-creation must not be read
// with the new handles, and the handles alone cannot tell the generations apart.
TEST(CaptureBaseShmTest, RepublishWithReusedHandleValuesStartsANewTransportGeneration) {
    MockCapture capture;
    capture.width = 1920;
    capture.height = 1080;
    capture.sharedTextureHandles[0].store(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1A4)),
                                          std::memory_order_relaxed);
    capture.sharedFenceHandle.store(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1B8)), std::memory_order_relaxed);

    SharedMemoryLayout shm{};
    InitShm(shm);
    capture.PublishToSharedMemory(&shm);
    ASSERT_TRUE(capture.SignalFrameReady(&shm, 0, 1000, 1));
    const uint32_t oldFrameGeneration = shm.frameRing.slots[0].transportGeneration;
    EXPECT_NE(oldFrameGeneration, 0u);

    ce::InjectTransportSnapshot snapshot = ce::ReadInjectTransportSnapshot(shm, 0, oldFrameGeneration);
    EXPECT_TRUE(snapshot.consistent);
    EXPECT_EQ(snapshot.sharedHandle, 0x1A4u);
    EXPECT_EQ(snapshot.fenceHandle, 0x1B8u);

    // Re-created transport, identical handle values.
    capture.PublishToSharedMemory(&shm);
    snapshot = ce::ReadInjectTransportSnapshot(shm, 0, oldFrameGeneration);
    EXPECT_FALSE(snapshot.consistent);
    EXPECT_EQ(snapshot.sharedHandle, 0x1A4u);

    ASSERT_TRUE(capture.SignalFrameReady(&shm, 0, 2000, 1));
    const uint32_t newFrameGeneration = shm.frameRing.slots[1].transportGeneration;
    EXPECT_NE(newFrameGeneration, oldFrameGeneration);
    EXPECT_TRUE(ce::ReadInjectTransportSnapshot(shm, 0, newFrameGeneration).consistent);
}

// Another game recorded in between and ended. Media drops every frame of a generation it does not find in the layout, so
// the first frame of the game that runs on has to bring its handles along, whatever its metrics thread published.
TEST(CaptureBaseShmTest, TheFirstFrameAfterAnotherGameEndedHandsOverTheHandlesAgain) {
    constexpr uint32_t kOtherGame = 0xFFFFFFF0u;  // no process id of Windows: those are multiples of four below it
    MockCapture capture;
    capture.sharedTextureHandles[0].store(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1A4)),
                                          std::memory_order_relaxed);
    SharedMemoryLayout shm{};
    InitShm(shm);
    capture.PublishToSharedMemory(&shm);
    ASSERT_TRUE(capture.SignalFrameReady(&shm, 0, 1000, 1));

    shm.SetSourcePid(kOtherGame);
    shm.BeginTransportGeneration(kOtherGame);
    shm.SetSharedHandle(0, 0x999);
    shm.SetSourcePid(0);
    shm.SetLuidSourcePid(GetCurrentProcessId());
    ASSERT_TRUE(shm.ClaimVacantSource(GetCurrentProcessId()));

    ASSERT_TRUE(capture.SignalFrameReady(&shm, 0, 2000, 2));
    const auto snapshot = ce::ReadInjectTransportSnapshot(shm, 0, shm.frameRing.slots[1].transportGeneration);
    EXPECT_TRUE(snapshot.consistent);
    EXPECT_EQ(snapshot.sharedHandle, 0x1A4u);
}

// A clean Direct3D 11 copy is taken before a third-party overlay draws and published after CE's own overlay did.
TEST(CaptureBaseShmTest, ACopyPublishedLaterKeepsTheColourItWasPresentedWith) {
    MockCapture capture;
    SharedMemoryLayout shm{};
    InitShm(shm);
    ASSERT_TRUE(shm.PresentedColors().Report(GetCurrentProcessId(), {PresentedColor::Sdr}));

    ASSERT_TRUE(capture.SignalFrameReady(&shm, 0, 1000, 1, nullptr,
                                         FrameColorStamp{PresentedColorCaptureFlagOf(PresentedColor::Hdr)}));
    ASSERT_TRUE(capture.SignalFrameReady(&shm, 1, 2000, 2));
    EXPECT_EQ(shm.frameRing.slots[0].captureFlags, static_cast<uint32_t>(SHARED_FRAME_CAPTURE_PRESENTED_HDR));
    EXPECT_EQ(shm.frameRing.slots[1].captureFlags, static_cast<uint32_t>(SHARED_FRAME_CAPTURE_NONE));
}

TEST(CaptureBaseShmTest, TransportSnapshotRejectsAGenerationChangeBetweenItsReads) {
    EXPECT_TRUE(ce::IsInjectTransportSnapshotConsistent(7, 7, 7));
    EXPECT_FALSE(ce::IsInjectTransportSnapshotConsistent(7, 8, 7));
    EXPECT_FALSE(ce::IsInjectTransportSnapshotConsistent(8, 8, 7));
    // The stamp carries the low 32 bits of the generation.
    EXPECT_TRUE(ce::IsInjectTransportSnapshotConsistent(0x100000005ull, 0x100000005ull, 5u));
}

TEST(CaptureBaseShmTest, AnotherDevicePreparingOrRetiringImportsCannotRedirectAnExistingFence) {
    SharedMemoryLayout shm{};
    InitShm(shm);
    ce::producer::Transport transport;
    transport.fence = 0x400;
    ASSERT_NE(ce::producer::PublishTransport(shm, kProducerPid, transport), 0u);
    transport.encoderTextures = true;
    transport.fence = 0x500;
    transport.textures[2] = 0x300;
    const uint32_t generation = ce::producer::PublishTransport(shm, kProducerPid, transport);
    ASSERT_TRUE(shm.encoderTextures.IsUsedBy(generation));
    shm.encoderTextures.Want(EncoderTextures::Producer(kProducerPid, 2));
    EXPECT_EQ(ce::ReadInjectTransportSnapshot(shm, 2, generation).fenceHandle, 0x500u);
    ASSERT_TRUE(shm.encoderTextures.EndUse(generation));
    const auto frame = ce::ReadInjectTransportSnapshot(shm, 2, generation);
    EXPECT_TRUE(frame.consistent);
    EXPECT_EQ(frame.sharedHandle, 0x300u);
    EXPECT_EQ(frame.fenceHandle, 0x500u);
    transport.fence = 0x600;
    ASSERT_NE(ce::producer::PublishTransport(shm, kProducerPid, transport), 0u);
    EXPECT_FALSE(ce::ReadInjectTransportSnapshot(shm, 2, generation).consistent);
}

// Doom Eternal (native Vulkan) resized 4K -> 1440p mid-recording. Media had
// created its encoder textures at recording start (encoderTextures.ready), the
// layer never adopted them, and the resize published the new fence into the
// encoder-texture slot. Media kept reading the retired fence from the shared
// slot, and deferred every frame once new fence values passed its last value.
TEST(CaptureBaseShmTest, FenceRepublishedAfterResizeReachesTheSlotMediaReads) {
    SharedMemoryLayout shm{};
    InitShm(shm);
    shm.SetSourcePid(kProducerPid);
    ce::producer::Transport transport;
    transport.fence = 0x2050;
    ASSERT_NE(ce::producer::PublishTransport(shm, kProducerPid, transport), 0u);

    shm.encoderTextures.SetFenceHandle(0xB0C);
    shm.encoderTextures.ready.store(true, std::memory_order_release);

    transport.fence = 0x2184;
    const uint32_t resizedGeneration = ce::producer::PublishTransport(shm, kProducerPid, transport);

    const ce::InjectTransportSnapshot snapshot =
        ce::ReadInjectTransportSnapshot(shm, 0, resizedGeneration);
    EXPECT_TRUE(snapshot.consistent);
    EXPECT_EQ(snapshot.fenceHandle, 0x2184u);
    EXPECT_EQ(shm.encoderTextures.GetFenceHandle(), 0xB0Cu);
}

// DXVK: the swapchain predates the recording, so the layer starts on its IPC
// relay (fence in the shared slot). After adopting the offered textures, the
// layer publishes its direct timeline in the slot media will read.
TEST(CaptureBaseShmTest, LateEncoderTextureAdoptionPublishesTheProducerFence) {
    SharedMemoryLayout shm{};
    InitShm(shm);
    shm.SetSourcePid(kProducerPid);
    ce::producer::Transport transport;
    transport.fence = 0x2200;
    ASSERT_NE(ce::producer::PublishTransport(shm, kProducerPid, transport), 0u);

    shm.encoderTextures.kmtReady.store(true, std::memory_order_release);
    shm.encoderTextures.ready.store(true, std::memory_order_release);

    transport.fence = 0x2210;
    transport.encoderTextures = true;
    const uint32_t adoptedGeneration = ce::producer::PublishTransport(shm, kProducerPid, transport);

    ASSERT_TRUE(shm.encoderTextures.IsUsedBy(adoptedGeneration));
    const ce::InjectTransportSnapshot snapshot =
        ce::ReadInjectTransportSnapshot(shm, 0, adoptedGeneration);
    EXPECT_TRUE(snapshot.consistent);
    EXPECT_EQ(snapshot.fenceHandle, 0x2210u);
    EXPECT_EQ(shm.GetFenceShareHandle(), 0x2210u);
}

TEST(CaptureBaseShmTest, LateStaleEncoderTextureOfferIsWithdrawnBeforeAdoption) {
    SharedMemoryLayout shm{};
    InitShm(shm);
    constexpr uint32_t format = DXGI_FORMAT_B8G8R8A8_UNORM;
    shm.encoderTextures.SetWidth(1280);
    shm.encoderTextures.SetHeight(720);
    shm.encoderTextures.SetFormat(format);
    shm.encoderTextures.kmtReady.store(true);

    EXPECT_EQ(ce::ValidateEncoderKmtOffer(shm, 1920, 1080, format, 0), ce::EncoderKmtOffer::Withdrawn);
    EXPECT_FALSE(shm.encoderTextures.kmtReady.load());
    EXPECT_FALSE(shm.encoderTextures.InUse());
    EXPECT_EQ(ce::ValidateEncoderKmtOffer(shm, 1920, 1080, format, 0), ce::EncoderKmtOffer::Pending);

    shm.encoderTextures.SetWidth(1920);
    shm.encoderTextures.SetHeight(1080);
    shm.encoderTextures.kmtReady.store(true);
    EXPECT_EQ(ce::ValidateEncoderKmtOffer(shm, 1920, 1080, format, 0), ce::EncoderKmtOffer::Matches);
    EXPECT_TRUE(shm.encoderTextures.kmtReady.load());
    constexpr uint64_t adapterKey = 0x200000001000ull;
    shm.SetLuidLowPart(0x1000);
    shm.SetLuidHighPart(0x2000);
    EXPECT_EQ(ce::ValidateEncoderKmtOffer(shm, 1920, 1080, format, adapterKey), ce::EncoderKmtOffer::Withdrawn);
    EXPECT_FALSE(shm.encoderTextures.kmtReady.load());
    shm.encoderTextures.SetKmtAdapterKey(adapterKey);
    shm.encoderTextures.kmtReady.store(true);
    EXPECT_EQ(ce::ValidateEncoderKmtOffer(shm, 1920, 1080, format, adapterKey), ce::EncoderKmtOffer::Matches);
}

// A failed encoder-texture import must come back (media republishes the withdrawn offer, the producer looks again a
// second later) instead of falling back for the rest of the swapchain, and it must stop after a bounded number of
// failures so a permanent import error cannot republish and log forever.
TEST(CaptureBaseShmTest, EncoderTextureImportRetriesAreSpacedByFramesAndBounded) {
    ce::EncoderKmtImportRetry retry;
    EXPECT_TRUE(retry.Due(0));
    for (uint32_t attempt = 1; attempt < ce::kEncoderKmtImportAttempts; ++attempt) {
        const uint64_t frame = 100u * attempt;
        EXPECT_EQ(retry.NoteFailure(frame), ce::EncoderKmtImportFailure::Retry);
        EXPECT_EQ(retry.failures, attempt);
        EXPECT_FALSE(retry.Due(frame + ce::kEncoderKmtImportRetryFrames - 1));
        EXPECT_TRUE(retry.Due(frame + ce::kEncoderKmtImportRetryFrames));
    }
    EXPECT_EQ(retry.NoteFailure(1000), ce::EncoderKmtImportFailure::GiveUp);
    EXPECT_EQ(retry.failures, ce::kEncoderKmtImportAttempts);
}

TEST(CaptureBaseShmTest, DeferredEncoderTextureImportDoesNotSpendAnAttempt) {
    ce::EncoderKmtImportRetry retry;
    for (uint64_t frame = 0; frame < 200; ++frame)
        retry.Defer(frame);
    EXPECT_EQ(retry.failures, 0u);
    EXPECT_FALSE(retry.Due(199 + ce::kEncoderKmtImportRetryFrames - 1));
    EXPECT_TRUE(retry.Due(199 + ce::kEncoderKmtImportRetryFrames));
    EXPECT_EQ(retry.NoteFailure(300), ce::EncoderKmtImportFailure::Retry);
}

TEST(CaptureBaseShmTest, NewHostRecordingGetsAFreshEncoderTextureImportBudget) {
    ce::EncoderKmtImportRetry retry;
    for (uint32_t i = 0; i < ce::kEncoderKmtImportAttempts; ++i)
        retry.NoteFailure(i);
    ASSERT_EQ(retry.failures, ce::kEncoderKmtImportAttempts);
    retry = {};
    EXPECT_TRUE(retry.Due(0));
    EXPECT_EQ(retry.NoteFailure(0), ce::EncoderKmtImportFailure::Retry);
}

TEST(CaptureBaseShmTest, SharedPixelGeometryBelongsToTheLeasedSlot) {
    ShmemBuffer pixels;
    pixels.max_width = 64;
    pixels.max_height = 32;
    pixels.slot_size = 64 * 32 * 4;
    const size_t mappedBytes = ShmemBuffer::CalculateSize(64, 32);
    pixels.geometry[0] = {64, 32, 256};
    pixels.geometry[1] = {32, 16, 128};
    pixels.mark_ready(0);
    pixels.mark_ready(1);

    EXPECT_EQ(pixels.ReadGeometry(0, mappedBytes).pitch, 256u);
    EXPECT_EQ(pixels.ReadGeometry(1, mappedBytes).pitch, 128u);
    EXPECT_EQ(pixels.ReadGeometry(0, mappedBytes - 1).width, 0u);
    EXPECT_EQ(pixels.ReadGeometry(2, mappedBytes).width, 0u);
    pixels.geometry[1].pitch = 512;
    pixels.geometry[1].height = 32;
    EXPECT_EQ(pixels.ReadGeometry(1, mappedBytes).height, 0u);
    EXPECT_EQ(pixels.ReadGeometry(0, mappedBytes).height, 32u);
}

TEST(CaptureBaseShmTest, FencePublishFollowsEncoderTextureAdoption) {
    SharedMemoryLayout shm{};
    InitShm(shm);
    shm.SetSourcePid(kProducerPid);
    ce::producer::Transport transport;
    transport.fence = 0x400;
    ce::producer::PublishTransport(shm, kProducerPid, transport);
    transport.fence = 0x600;
    transport.encoderTextures = true;
    const uint32_t generation = ce::producer::PublishTransport(shm, kProducerPid, transport);
    ASSERT_NE(generation, 0u);

    const ce::InjectTransportSnapshot snapshot =
        ce::ReadInjectTransportSnapshot(shm, 0, generation);
    EXPECT_EQ(snapshot.fenceHandle, 0x600u);
    EXPECT_EQ(shm.GetFenceShareHandle(), 0x600u);
}

// The generation must begin before a capture re-initialization closes the old
// handles, and again whenever the mapping being stamped is not the one (or not at
// the generation) the producer last published.
TEST(CaptureBaseShmTest, ProducerBeginsATransportGenerationBeforeReinitializingItsCapture) {
    EXPECT_TRUE(ce::ShouldBeginInjectTransportGeneration(false, true, 5, 5));
    EXPECT_TRUE(ce::ShouldBeginInjectTransportGeneration(false, false, 0, 5));
    EXPECT_FALSE(ce::ShouldBeginInjectTransportGeneration(true, true, 5, 5));
}

TEST(CaptureBaseShmTest, ProducerBeginsATransportGenerationForAReplacementHostMapping) {
    // Another mapping, possibly at the same address, starting at generation 0.
    EXPECT_TRUE(ce::ShouldBeginInjectTransportGeneration(true, false, 5, 5));
    EXPECT_TRUE(ce::ShouldBeginInjectTransportGeneration(true, true, 0, 5));
    // Only the low 32 bits are stamped on frames.
    EXPECT_FALSE(ce::ShouldBeginInjectTransportGeneration(true, true, 0x100000005ull, 5));
}

TEST(CaptureBaseShmTest, VulkanProducerPoolsCoverTheFullSharedTextureLeaseSpace) {
    EXPECT_EQ(ENCODER_TEXTURE_SLOT_COUNT, SHARED_TEXTURE_SLOT_COUNT);
    EXPECT_EQ(SHARED_TEXTURE_SLOT_COUNT, 16);
}

}  // namespace

#include <gtest/gtest.h>

#include <windows.h>

#include <memory>
#include <thread>

#include "captureengine/app/mediaengine_loader.h"
#include "captureengine/media/media_main_internal.h"
#include "captureengine/media/media_session_state.h"
#include "common/capture/frame_ring_publication.h"
#include "common/capture/inject_frame_ring_lease.h"
#include "common/config/config.h"
#include "tests/hang_limit.h"

// A stopping session detaches its view from the inject session's shared memory (common/capture/detached_live_state.h),
// but the frame ring is the hook's channel to its consumer, not state the private copy can carry. The ingest thread
// kept running across the retarget: it read the copy's empty ring, walked 2^32 cursor positions in a catch-up that
// stored its ingest cursor into the copy, while the drain's leases completed on the live ring. The live ring was left
// with readIndex one past ingestIndex, and every later recording of that game was rejected as a corrupt shared frame
// ring (HotS session 20261027_235200: write=14343 ingest=14342 read=14343).

namespace {

int64_t NoEngineTiming(MediaEngineHandle) {
    return 0;
}

void Publish(FrameRingBuffer& ring, uint32_t index) {
    auto& slot = ring.slots[index % FRAME_RING_SIZE];
    slot.textureIndex = static_cast<int32_t>(index % SHARED_TEXTURE_SLOT_COUNT);
    slot.valid.store(1, std::memory_order_release);
    ring.writeIndex.store(index + 1, std::memory_order_release);
}

std::unique_ptr<SourceDisplay> HdrDisplay() {
    return std::make_unique<SourceDisplay>(
        SourceDisplay::Desktop{[](const SourcePresentation&) { return HMONITOR{}; },
                               [](HMONITOR, uint64_t) { return ce::display_color::Mode::kHdr; },
                               {}});
}

bool PassesRecordingStartRingCheck(const FrameRingBuffer& ring) {
    const uint32_t write = ring.writeIndex.load(std::memory_order_acquire);
    const uint32_t ingest = ring.ingestIndex.load(std::memory_order_acquire);
    const uint32_t read = ring.readIndex.load(std::memory_order_acquire);
    return IsFrameRingWindowValid(write, read) &&
           static_cast<uint32_t>(ingest - read) <= static_cast<uint32_t>(write - read);
}

class DetachFrameRingHandoffTest : public testing::Test {
protected:
    void SetUp() override {
        savedEncodeTime_ = ce::mediaengine_api::MediaEngine_GetLastFrameEncodeTimeUs;
        savedFenceWait_ = ce::mediaengine_api::MediaEngine_GetLastFrameFenceWaitUs;
        // The ingest thread's once-per-second statistics line reads these.
        ce::mediaengine_api::MediaEngine_GetLastFrameEncodeTimeUs = NoEngineTiming;
        ce::mediaengine_api::MediaEngine_GetLastFrameFenceWaitUs = NoEngineTiming;
        session_.liveSharedMem = live_.get();
        session_.pSharedMem = live_.get();
    }

    void TearDown() override {
        // Without the hand-off the ingest thread outlives the detach; stop it before the session goes away.
        StopInjectCapturePipeline();
        session_.recording = false;
        if (session_.injectCaptureShutdownEvent) {
            CloseHandle(session_.injectCaptureShutdownEvent);
            session_.injectCaptureShutdownEvent = NULL;
        }
        ce::mediaengine_api::MediaEngine_GetLastFrameEncodeTimeUs = savedEncodeTime_;
        ce::mediaengine_api::MediaEngine_GetLastFrameFenceWaitUs = savedFenceWait_;
    }

    // What StartRecording does for an inject recording.
    void StartIngest() {
        session_.recording = true;
        session_.injectCaptureShutdown = false;
        ASSERT_TRUE(EnsureInjectCaptureEvents() || session_.injectCaptureShutdownEvent);
        MediaSessionState* session = &session_;
        const AppConfig* config = &config_;
        session_.injectCaptureThread = std::thread([session, config]() {
            MediaSessionBinding binding(*session);
            InjectCaptureThreadFunc(*config);
        });
    }

    std::unique_ptr<SharedMemoryLayout> live_ = std::make_unique<SharedMemoryLayout>();
    MediaSessionState session_;
    MediaSessionBinding binding_{session_};
    AppConfig config_;
    MediaEngine_GetLastFrameEncodeTimeUs_t savedEncodeTime_ = nullptr;
    MediaEngine_GetLastFrameFenceWaitUs_t savedFenceWait_ = nullptr;
};

}  // namespace

TEST_F(DetachFrameRingHandoffTest, AStoppingSessionHandsTheLiveRingOverBeforeItsViewMoves) {
    FrameRingBuffer& ring = live_->frameRing;
    // Frame 0 was ingested and its encoder read is still in flight: the drain owns that lease.
    Publish(ring, 0);
    ring.ingestIndex.store(1, std::memory_order_release);
    auto drainLeases = std::make_shared<ce::InjectFrameRingLeaseState>(&ring);
    ce::InjectFrameRingLease drainRead = drainLeases->Acquire(0);
    // Frames 1 and 2 are published; the ingest thread may or may not have observed them when the stop arrives.
    Publish(ring, 1);
    Publish(ring, 2);
    StartIngest();

    DetachFromSharedLiveState("test stop");

    EXPECT_FALSE(session_.injectCaptureThread.joinable()) << "the ingest thread kept consuming across the retarget";
    ASSERT_EQ(session_.pSharedMem.get(), session_.detachedSharedMem.get());
    const FrameRingBuffer& copy = session_.detachedSharedMem->frameRing;
    EXPECT_EQ(copy.ingestIndex.load(std::memory_order_acquire), 0u) << "an ingest cursor reached the private copy";
    EXPECT_EQ(copy.writeIndex.load(std::memory_order_acquire), 0u);

    // Handed over with nothing unread; only the drain's lease is still outstanding.
    EXPECT_EQ(ring.writeIndex.load(std::memory_order_acquire), 3u);
    EXPECT_EQ(ring.ingestIndex.load(std::memory_order_acquire), 3u);
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 0u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(ring));

    // The drain's read finishes after the detach: it acknowledges on the live ring.
    drainRead.Reset();
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 3u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(ring)) << "the next recording start would reject this ring";

    // The stop path's own ring reset runs on the detached view and leaves the live ring to the next recording.
    Publish(ring, 3);
    ResetInjectFrameRingToLatest("test recording stop");
    EXPECT_EQ(ring.ingestIndex.load(std::memory_order_acquire), 3u);
    EXPECT_EQ(ring.slots[3].valid.load(std::memory_order_acquire), 1u);
}

TEST_F(DetachFrameRingHandoffTest, ScreenHandoverKeepsTheGameUntilLiveDetach) {
    const auto game = live_->BeginSource(101);
    session_.injectHandover.Begin(true);
    ASSERT_TRUE(live_->HoldSource(game));
    ASSERT_TRUE(session_.injectHandover.ClaimForScreen());
    StopInjectCapturePipeline();
    EXPECT_FALSE(live_->AttachSource(202));
    EXPECT_EQ(live_->GetSource(), game);
    DetachFromSharedLiveState("screen recording ended");
    EXPECT_TRUE(live_->AttachSource(202));
}

TEST_F(DetachFrameRingHandoffTest, OldAttachmentAndRejectedTextureCannotDecideColours) {
    session_.sourceDisplay = HdrDisplay();
    const uint32_t pid = GetCurrentProcessId();
    live_->BeginSource(pid);
    ce::frame_ring::Frame frame;
    frame.geometry.width = frame.geometry.height = 64;
    frame.transportGeneration = live_->BeginTransportGeneration(pid);
    LARGE_INTEGER frequency{};
    ASSERT_TRUE(QueryPerformanceFrequency(&frequency));
    const auto publish = [&](int index, uint32_t flag) {
        live_->SetSharedHandle(index, 0x1A4);
        frame.textureIndex = index;
        frame.timestampQpc = 1 + index * frequency.QuadPart;  // outside the ingest pacing window
        frame.color.flag = flag;
        return ce::frame_ring::Publish(*live_, pid, frame);
    };
    ASSERT_TRUE(publish(0, SHARED_FRAME_CAPTURE_PRESENTED_HDR));
    live_->BeginSource(pid + 1);
    live_->BeginSource(pid);  // same textures, another attachment
    ASSERT_TRUE(publish(1, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED));
    ASSERT_TRUE(publish(2, SHARED_FRAME_CAPTURE_PRESENTED_HDR));
    live_->frameRing.slots[2].transportGeneration += 1;  // obsolete texture
    ASSERT_TRUE(publish(3, SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED));
    StartIngest();
    for (const uint32_t expected : {1u, 3u}) {
        QueuedFrame received;
        ASSERT_TRUE(session_.frameQueue.Pop(received, static_cast<int>(ce::test_support::kHangLimitMs)));
        EXPECT_EQ(received.frameIndex, expected);
        EXPECT_FALSE(received.isHDR);
    }
    StopInjectCapturePipeline();
    EXPECT_EQ(session_.staleTransportDrops, 1u);
}

// The loop looks at the game's display ten times a second, and not at all before the game reports what it presents. Here
// it never did, as when a recording starts just before the game's first frame, whose colours decide about the file.
TEST_F(DetachFrameRingHandoffTest, TheFirstUndeclaredFp16FrameIsJudgedByTheGamesDisplay) {
    session_.sourceDisplay = HdrDisplay();
    const uint32_t pid = GetCurrentProcessId();
    live_->SetSourcePid(pid);
    const uint32_t generation = live_->BeginTransportGeneration(pid);
    live_->SetSharedHandle(0, 0x1A4);
    auto& slot = live_->frameRing.slots[0];
    slot.sourcePid = pid;
    slot.sourceAttachment = live_->GetSource().attachment;
    slot.transportGeneration = generation;
    slot.timestamp = 1;
    slot.captureFlags = SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB;
    slot.geometry.width = 64;
    slot.geometry.height = 64;
    Publish(live_->frameRing, 0);
    StartIngest();

    QueuedFrame frame;
    ASSERT_TRUE(session_.frameQueue.Pop(frame, static_cast<int>(ce::test_support::kHangLimitMs)));
    EXPECT_TRUE(frame.isInjectMode);
    EXPECT_TRUE(frame.isHDR);
}

// A game that had presented nothing when the recording began turns out to have set its colours before the hook saw it. Its
// first frame would open the file as SDR, so it waits for the screen capture; without one it is recorded after all.
TEST_F(DetachFrameRingHandoffTest, FramesOfUnknownColoursAreHeldBackForTheScreenCapture) {
    session_.sourceDisplay = HdrDisplay();
    session_.injectHandover.Begin(true);
    const uint32_t pid = GetCurrentProcessId();
    live_->SetSourcePid(pid);
    const uint32_t generation = live_->BeginTransportGeneration(pid);
    for (int texture = 0; texture < 2; ++texture) {
        live_->SetSharedHandle(texture, 0x1A4);
        auto& slot = live_->frameRing.slots[texture];
        slot.sourcePid = pid;
        slot.sourceAttachment = live_->GetSource().attachment;
        slot.transportGeneration = generation;
        slot.timestamp = 1 + texture;
        slot.frameIndex = static_cast<uint32_t>(texture);
        slot.captureFlags = SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED;
        slot.geometry.width = 64;
        slot.geometry.height = 64;
    }
    Publish(live_->frameRing, 0);
    StartIngest();
    const ULONGLONG deadline = GetTickCount64() + ce::test_support::kHangLimitMs;
    while (live_->frameRing.readIndex.load(std::memory_order_acquire) != 1u && GetTickCount64() < deadline)
        std::this_thread::yield();
    ASSERT_EQ(live_->frameRing.readIndex.load(std::memory_order_acquire), 1u) << "the held frame is given back";
    EXPECT_TRUE(session_.injectHandover.Holds());
    EXPECT_FALSE(session_.injectHandover.GameDelivers());
    EXPECT_EQ(session_.frameQueue.Size(), 0u);

    // The media loop found that the screen capture cannot take over.
    session_.injectHandover.StopWaiting();
    Publish(live_->frameRing, 1);
    SetEvent(session_.injectFrameReadyEvent);
    QueuedFrame frame;
    ASSERT_TRUE(session_.frameQueue.Pop(frame, static_cast<int>(ce::test_support::kHangLimitMs)));
    EXPECT_EQ(frame.frameIndex, 1u);
    EXPECT_FALSE(frame.isHDR);
}

// The game says what it presents after all, as with a new swapchain. Its frames went on being thrown away then, until the
// screen capture had taken over or failed to.
TEST_F(DetachFrameRingHandoffTest, AFrameOfKnownColoursEndsTheWaitAndIsRecorded) {
    session_.sourceDisplay = HdrDisplay();
    session_.injectHandover.Begin(true);
    const uint32_t pid = GetCurrentProcessId();
    live_->SetSourcePid(pid);
    const uint32_t generation = live_->BeginTransportGeneration(pid);
    for (int texture = 0; texture < 2; ++texture) {
        live_->SetSharedHandle(texture, 0x1A4);
        auto& slot = live_->frameRing.slots[texture];
        slot.sourcePid = pid;
        slot.sourceAttachment = live_->GetSource().attachment;
        slot.transportGeneration = generation;
        slot.timestamp = 1 + texture;
        slot.frameIndex = static_cast<uint32_t>(texture);
        slot.captureFlags = texture == 0 ? SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED : SHARED_FRAME_CAPTURE_PRESENTED_HDR;
        slot.geometry.width = 64;
        slot.geometry.height = 64;
        Publish(live_->frameRing, static_cast<uint32_t>(texture));
    }
    StartIngest();

    QueuedFrame frame;
    ASSERT_TRUE(session_.frameQueue.Pop(frame, static_cast<int>(ce::test_support::kHangLimitMs)));
    EXPECT_EQ(frame.frameIndex, 1u) << "the one before was held back";
    EXPECT_TRUE(session_.injectHandover.GameDelivers());
    EXPECT_FALSE(session_.injectHandover.ClaimForScreen()) << "the screen capture comes too late now";
}

// The same stop once the ingest thread has observed every publication: it dropped frames 1 and 2 (no capture size
// is published), so it acknowledged them itself, behind the drain's lease on frame 0.
TEST_F(DetachFrameRingHandoffTest, AStopAfterTheIngestThreadDrainedTheRingKeepsItAcceptable) {
    FrameRingBuffer& ring = live_->frameRing;
    Publish(ring, 0);
    ring.ingestIndex.store(1, std::memory_order_release);
    auto drainLeases = std::make_shared<ce::InjectFrameRingLeaseState>(&ring);
    ce::InjectFrameRingLease drainRead = drainLeases->Acquire(0);
    Publish(ring, 1);
    Publish(ring, 2);
    StartIngest();
    // A condition, not a delay: the bound only turns a hung thread into a failure.
    const ULONGLONG deadline = GetTickCount64() + ce::test_support::kHangLimitMs;
    while (ring.ingestIndex.load(std::memory_order_acquire) != 3u && GetTickCount64() < deadline)
        std::this_thread::yield();
    ASSERT_EQ(ring.ingestIndex.load(std::memory_order_acquire), 3u) << "the ingest thread never observed frames 1-2";
    // Ingestion passes a slot before the slot's drop acknowledges it, so the ring is acceptable at every instant.
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 0u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(ring));

    DetachFromSharedLiveState("test stop");

    EXPECT_FALSE(session_.injectCaptureThread.joinable());
    EXPECT_EQ(ring.ingestIndex.load(std::memory_order_acquire), 3u);
    EXPECT_EQ(ring.slots[1].valid.load(std::memory_order_acquire), 0u) << "the dropped frames were acknowledged";
    EXPECT_EQ(ring.slots[2].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 0u);
    drainRead.Reset();
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 3u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(ring));
}

TEST_F(DetachFrameRingHandoffTest, ASessionThatNeverConsumedTheRingLeavesItAlone) {
    FrameRingBuffer& ring = live_->frameRing;
    Publish(ring, 0);

    DetachFromSharedLiveState("test stop");

    ASSERT_EQ(session_.pSharedMem.get(), session_.detachedSharedMem.get());
    EXPECT_EQ(ring.ingestIndex.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring.slots[0].valid.load(std::memory_order_acquire), 1u);
}

TEST_F(DetachFrameRingHandoffTest, DetachResetsLiveCapturePhaseToIdleAndPreservesContentionCounters) {
    live_->runtimeState.isRecording.store(true, std::memory_order_release);
    live_->runtimeState.capturePhase.store(static_cast<uint32_t>(CapturePipelinePhase::kLive),
                                           std::memory_order_release);
    live_->runtimeState.injectProducerCaptureLockDrops.store(2, std::memory_order_relaxed);
    live_->runtimeState.injectProducerCpuLeaseBusyDrops.store(40, std::memory_order_relaxed);
    live_->runtimeState.injectProducerGpuBusyDrops.store(1, std::memory_order_relaxed);
    live_->runtimeState.injectProducerMetadataFullDrops.store(3, std::memory_order_relaxed);
    live_->runtimeState.injectFrameReadySignals.store(9558, std::memory_order_relaxed);

    DetachFromSharedLiveState("test stop");

    ASSERT_EQ(session_.pSharedMem.get(), session_.detachedSharedMem.get());
    EXPECT_FALSE(live_->runtimeState.isRecording.load(std::memory_order_acquire));
    EXPECT_EQ(live_->runtimeState.capturePhase.load(std::memory_order_acquire),
              static_cast<uint32_t>(CapturePipelinePhase::kIdle));
    EXPECT_EQ(session_.detachedSharedMem->runtimeState.capturePhase.load(std::memory_order_acquire),
              static_cast<uint32_t>(CapturePipelinePhase::kLive));
    EXPECT_EQ(session_.detachedSharedMem->runtimeState.injectProducerCaptureLockDrops.load(std::memory_order_relaxed),
              2u);
    EXPECT_EQ(session_.detachedSharedMem->runtimeState.injectProducerCpuLeaseBusyDrops.load(std::memory_order_relaxed),
              40u);
    EXPECT_EQ(session_.detachedSharedMem->runtimeState.injectProducerGpuBusyDrops.load(std::memory_order_relaxed),
              1u);
    EXPECT_EQ(
        session_.detachedSharedMem->runtimeState.injectProducerMetadataFullDrops.load(std::memory_order_relaxed), 3u);
    EXPECT_EQ(session_.detachedSharedMem->runtimeState.injectFrameReadySignals.load(std::memory_order_relaxed),
              9558u);
}

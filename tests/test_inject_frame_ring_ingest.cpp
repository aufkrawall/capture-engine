#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "common/capture/capture_base.h"
#include "common/capture/inject_frame_ring_ingest.h"
#include "source_fragment_reader.h"

// The media ingest thread's cursor over the inject frame ring (common/capture/inject_frame_ring_ingest.h). A
// recording start rejects a ring whose readIndex passed its ingestIndex as corrupt; HotS session 20261027_235200 left
// one behind (write=14343 ingest=14342 read=14343) and every later recording of that game failed.

namespace {

void Publish(FrameRingBuffer& ring, uint32_t index) {
    auto& slot = ring.slots[index % FRAME_RING_SIZE];
    slot.textureIndex = static_cast<int32_t>(index % SHARED_TEXTURE_SLOT_COUNT);
    slot.valid.store(1, std::memory_order_release);
    ring.writeIndex.store(index + 1, std::memory_order_release);
}

// The check StartRecording applies before it accepts the ring (captureengine/media/media_main_start.cpp).
bool PassesRecordingStartRingCheck(const FrameRingBuffer& ring) {
    const uint32_t write = ring.writeIndex.load(std::memory_order_acquire);
    const uint32_t ingest = ring.ingestIndex.load(std::memory_order_acquire);
    const uint32_t read = ring.readIndex.load(std::memory_order_acquire);
    return IsFrameRingWindowValid(write, read) &&
           static_cast<uint32_t>(ingest - read) <= static_cast<uint32_t>(write - read);
}

constexpr uint32_t kMedia = 19072;
constexpr uint32_t kNextMedia = 29452;

struct Consumer {
    explicit Consumer(FrameRingBuffer& ring, uint32_t pid = kMedia)
        : leases(std::make_shared<ce::InjectFrameRingLeaseState>(&ring)),
          cursor(ring, leases, pid) {}

    std::shared_ptr<ce::InjectFrameRingLeaseState> leases;
    ce::InjectFrameRingIngestCursor cursor;
};

}  // namespace

TEST(InjectFrameRingIngestTest, ResumesAtIngestionNotAtTheAcknowledgement) {
    auto ring = std::make_unique<FrameRingBuffer>();
    for (uint32_t index = 0; index < 4; ++index)
        Publish(*ring, index);
    ring->ingestIndex.store(3, std::memory_order_release);  // 0..2 ingested, their reads still in flight

    Consumer consumer(*ring);
    EXPECT_EQ(consumer.cursor.Next(), 3u);
    EXPECT_EQ(&consumer.cursor.NextSlot(), &ring->slots[3]);
}

// A frame the consumer takes can be released by the encoder before the ingest thread runs again. The old thread
// pushed the frame first and stored the advanced ingestIndex afterwards; a consumer that died between the two left
// readIndex past ingestIndex for good.
TEST(InjectFrameRingIngestTest, ATakenFrameReleasedAtOnceStillLeavesAnAcceptableRing) {
    for (const uint32_t start : {0u, UINT32_MAX - 1}) {
        SCOPED_TRACE(start);
        auto ring = std::make_unique<FrameRingBuffer>();
        ring->readIndex.store(start, std::memory_order_release);
        ring->ingestIndex.store(start, std::memory_order_release);
        Publish(*ring, start);
        Publish(*ring, start + 1);
        Consumer consumer(*ring);

        ce::InjectFrameRingLease frame = consumer.cursor.Take();
        EXPECT_EQ(ring->ingestIndex.load(std::memory_order_acquire), start + 1)
            << "ingestion moves past the slot before its lease can be released";
        EXPECT_EQ(ring->slots[start % FRAME_RING_SIZE].valid.load(std::memory_order_acquire), 1u)
            << "the slot stays leased until the frame's owner releases it";
        frame.Reset();
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 1);
        EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));

        consumer.cursor.Skip();
        EXPECT_EQ(ring->ingestIndex.load(std::memory_order_acquire), start + 2);
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 2);
        EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    }
}

TEST(InjectFrameRingIngestTest, ASkipBehindAnOutstandingLeaseKeepsTheAcknowledgementBehind) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    Consumer consumer(*ring);
    ce::InjectFrameRingLease encoding = consumer.cursor.Take();
    consumer.cursor.Skip();
    EXPECT_EQ(ring->ingestIndex.load(std::memory_order_acquire), 2u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u) << "slot 0 is still read by the encoder";
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    encoding.Reset();
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 2u);
}

TEST(InjectFrameRingIngestTest, AnOrdinaryBacklogIsNoCursorFault) {
    auto ring = std::make_unique<FrameRingBuffer>();
    for (uint32_t index = 0; index < static_cast<uint32_t>(FRAME_RING_SIZE); ++index)
        Publish(*ring, index);
    Consumer consumer(*ring);
    const ce::InjectFrameRingResync resync =
        consumer.cursor.ResyncIfOverrun(ring->writeIndex.load(std::memory_order_acquire));
    EXPECT_FALSE(resync.faulted);
    EXPECT_EQ(consumer.cursor.Next(), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u);
}

// The HotS cursor: 14343 against a ring whose writeIndex reads 0. The old catch-up walked every position up to
// 0xFFFFFFFF; the resync touches the ring window only.
TEST(InjectFrameRingIngestTest, ACursorFaultResyncsWithoutWalkingTheCursorDistance) {
    auto ring = std::make_unique<FrameRingBuffer>();
    ring->ingestIndex.store(14343, std::memory_order_release);
    Consumer consumer(*ring);

    const ce::InjectFrameRingResync resync = consumer.cursor.ResyncIfOverrun(0);
    ASSERT_TRUE(resync.faulted);
    EXPECT_EQ(resync.cursor, 14343u);
    EXPECT_EQ(resync.skipped, static_cast<uint32_t>(FRAME_RING_SIZE) - 1);
    EXPECT_EQ(consumer.cursor.Next(), UINT32_MAX);
    EXPECT_EQ(ring->ingestIndex.load(std::memory_order_acquire), UINT32_MAX);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u) << "nothing of the empty ring was acknowledged";
}

TEST(InjectFrameRingIngestTest, ACursorFaultReleasesTheInWindowSlotsButTheNewest) {
    auto ring = std::make_unique<FrameRingBuffer>();
    const uint32_t write = 100;
    const uint32_t read = write - static_cast<uint32_t>(FRAME_RING_SIZE);
    ring->readIndex.store(read, std::memory_order_release);
    for (uint32_t index = read; index != write; ++index)
        Publish(*ring, index);
    ring->ingestIndex.store(10, std::memory_order_release);  // far behind the producer's window
    Consumer consumer(*ring);

    const ce::InjectFrameRingResync resync = consumer.cursor.ResyncIfOverrun(write);
    ASSERT_TRUE(resync.faulted);
    EXPECT_EQ(consumer.cursor.Next(), write - 1);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), write - 1);
    EXPECT_EQ(consumer.cursor.NextSlot().valid.load(std::memory_order_acquire), 1u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));

    ce::InjectFrameRingLease newest = consumer.cursor.Take();
    newest.Reset();
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), write);
}

// Session itsab2 (2027-01-01): the media process crashed in the graphics driver with all 16 textures of the game taken.
// The game waited 18 minutes for them (read=1644141 write=1644157), and the next recording never got a frame.
TEST(InjectFrameRingIngestTest, AnEndedConsumersFramesGoBackToTheGameAndTheNextRecordingGetsItsOwn) {
    constexpr uint32_t kRead = 1644141;
    constexpr uint32_t kWrite = 1644157;
    auto layout = std::make_unique<SharedMemoryLayout>();
    FrameRingBuffer& ring = layout->frameRing;
    ring.readIndex.store(kRead, std::memory_order_release);
    ring.ingestIndex.store(kRead, std::memory_order_release);
    for (uint32_t index = kRead; index != kWrite; ++index)
        Publish(ring, index);
    Consumer crashed(ring);
    std::vector<ce::InjectFrameRingLease> held;
    while (crashed.cursor.Next() != kWrite)
        held.push_back(crashed.cursor.Take());
    for (ce::InjectFrameRingLease& lease : held)
        lease.Abandon();  // its process is gone: nothing returns them

    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(ring, [](uint32_t) { return true; }).released, 0u);
    EXPECT_TRUE(HasOutstandingCaptureFrameLeases(layout.get())) << "a running consumer keeps its frames";

    const auto ended = ce::ReleaseSlotsOfEndedConsumers(ring, [](uint32_t pid) { return pid != kMedia; });
    EXPECT_EQ(ended.pid, kMedia);
    EXPECT_EQ(ended.released, kWrite - kRead);
    EXPECT_FALSE(HasOutstandingCaptureFrameLeases(layout.get()));
    EXPECT_EQ(ring.readIndex.load(std::memory_order_acquire), kWrite);
    EXPECT_TRUE(PassesRecordingStartRingCheck(ring));

    Consumer next(ring, kNextMedia);
    Publish(ring, kWrite);
    ce::InjectFrameRingLease frame = next.cursor.Take();
    EXPECT_EQ(frame.RingIndex(), kWrite);
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(ring, [](uint32_t pid) { return pid != kMedia; }).released, 0u);
    EXPECT_TRUE(HasOutstandingCaptureFrameLeases(layout.get()));
    frame.Reset();
    EXPECT_FALSE(HasOutstandingCaptureFrameLeases(layout.get()));
}

// A recording that started while the one before still finished: only the ended process's frames go back.
TEST(InjectFrameRingIngestTest, AnEndedConsumersFramesAreReturnedBesideARunningOnes) {
    for (const uint32_t start : {0u, UINT32_MAX - 1}) {
        SCOPED_TRACE(start);
        auto ring = std::make_unique<FrameRingBuffer>();
        ring->readIndex.store(start, std::memory_order_release);
        ring->ingestIndex.store(start, std::memory_order_release);
        for (uint32_t offset = 0; offset < 4; ++offset)
            Publish(*ring, start + offset);
        Consumer running(*ring, kNextMedia);
        ce::InjectFrameRingLease kept = running.cursor.Take();
        Consumer crashed(*ring, kMedia);
        crashed.cursor.Take().Abandon();
        crashed.cursor.Take().Abandon();

        const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; });
        EXPECT_EQ(ended.released, 2u);
        EXPECT_EQ(ring->slots[start % FRAME_RING_SIZE].valid.load(), 1u);
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start);
        kept.Reset();
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 3);
        EXPECT_EQ(ring->slots[(start + 3) % FRAME_RING_SIZE].valid.load(), 1u) << "nobody has taken it yet";
        EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    }
}

// It died after it had put its name on a slot and before ingestion moved past it. Returning that one would push
// readIndex past ingestIndex, which every later recording start rejects.
TEST(InjectFrameRingIngestTest, ASlotTheEndedConsumerHadNotIngestedIsLeftToTheNextStart) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    ring->slots[0].consumerPid.store(kMedia, std::memory_order_release);
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return false; }).released, 0u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    uint32_t discarded = 0;
    ASSERT_TRUE(ce::DiscardUnreadInjectFrameRingSlots(*ring, discarded, kNextMedia));
    EXPECT_EQ(discarded, 1u);
    EXPECT_EQ(ring->slots[0].consumerPid.load(), kNextMedia)
        << "the discard stamps the next start's PID over the ended consumer's stale name";
}

// It ended after it had acquired the slot and before it put its name on it: ingestion never moved past, so the scan
// rightly leaves it, and the next start's discard returns it.
TEST(InjectFrameRingIngestTest, ASlotTheEndedConsumerHadNotNamedIsLeftToTheNextStart) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    // Valid and unnamed, still at ingestIndex: the acquire happened, the name store did not.
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return false; }).released, 0u);
    uint32_t discarded = 0;
    ASSERT_TRUE(ce::DiscardUnreadInjectFrameRingSlots(*ring, discarded, kNextMedia));
    EXPECT_EQ(discarded, 1u);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// A skip that ended after ingestion moved past its slot but before it acknowledged it would leave a valid slot no scan
// can attribute; the name Skip stores before advancing ingestion is what the ended-consumer scan returns it by.
TEST(InjectFrameRingIngestTest, ASkipNamesItsSlotBeforeIngestionMovesPastIt) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Consumer consumer(*ring);
    consumer.cursor.Skip();
    EXPECT_EQ(ring->slots[0].consumerPid.load(std::memory_order_acquire), kMedia);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// The skip above, ended between advancing ingestion and acknowledging the slot: valid, named, behind ingestIndex. The
// scan returns it and the acknowledgement prefix can advance.
TEST(InjectFrameRingIngestTest, ASkipThatEndedAfterIngestionMovedPastIsReturnedByTheScan) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    ring->slots[0].consumerPid.store(kMedia, std::memory_order_release);
    ring->ingestIndex.store(1, std::memory_order_release);
    const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; });
    EXPECT_EQ(ended.pid, kMedia);
    EXPECT_EQ(ended.released, 1u);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[0].consumerPid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// It ended inside the completion, after the slot was returned (valid cleared) and before the acknowledgement prefix
// was published: the slot still names it and holds nothing. The scan must neither count nor complete it again, and
// it publishes the completed prefix itself - no later completion is needed to advance readIndex.
TEST(InjectFrameRingIngestTest, AConsumerThatEndedAfterReturningASlotHoldsNothing) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    Consumer crashed(*ring);
    ce::InjectFrameRingLease held = crashed.cursor.Take();
    held.Abandon();  // its process is gone: nothing returns the lease
    // The completion's own store landed before the process ended; the publication loop never ran.
    ring->slots[0].valid.store(0, std::memory_order_release);
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; }).released, 0u)
        << "a returned slot holds nothing, whatever name it still carries";
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u)
        << "the scan publishes the completed prefix itself";
    Consumer next(*ring, kNextMedia);
    ce::InjectFrameRingLease frame = next.cursor.Take();
    frame.Reset();
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 2u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// The last published frame, whose consumer ended inside its completion: the slot is returned but the prefix was
// never published, and no later completion comes - the layer waits for readIndex == writeIndex before it produces
// further frames, and with ingestIndex == writeIndex the next start has nothing to discard. The scan must publish
// the completed prefix on its own.
TEST(InjectFrameRingIngestTest, AnEndedCompletionOfTheLastFrameIsPublishedByTheScanAlone) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Consumer crashed(*ring);
    ce::InjectFrameRingLease held = crashed.cursor.Take();  // ingestIndex == writeIndex == 1 from here on
    held.Abandon();  // its process is gone: nothing returns the lease
    // The completion's own store landed before the process ended; the publication loop never ran.
    ring->slots[0].valid.store(0, std::memory_order_release);
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u);
    const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; });
    EXPECT_EQ(ended.released, 0u) << "the returned slot holds nothing, whatever name it still carries";
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), ring->writeIndex.load(std::memory_order_acquire));
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    uint32_t discarded = 0;
    EXPECT_TRUE(ce::DiscardUnreadInjectFrameRingSlots(*ring, discarded, kNextMedia));
    EXPECT_EQ(discarded, 0u) << "ingestIndex == writeIndex: the next start has nothing to discard";
}

// A recording start that ended inside its discard: every slot it returns was named with its PID before ingestion
// moved, and the run ended after the ingestion store but before its completions. The scan reclaims them only now
// that the process is confirmed dead, so readIndex reaches writeIndex and the layer's generation wait ends.
TEST(InjectFrameRingIngestTest, AScanReturnsWhatARunThatEndedInsideItsDiscardLeftBehindIngestion) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    Publish(*ring, 2);
    for (uint32_t index = 0; index != 3; ++index)
        ring->slots[index].consumerPid.store(kMedia, std::memory_order_release);  // the discard's naming phase landed
    ring->ingestIndex.store(3, std::memory_order_release);  // its ingestion store landed; its completions did not
    const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; });
    EXPECT_EQ(ended.pid, kMedia);
    EXPECT_EQ(ended.released, 3u) << "every slot the interrupted discard named is attributed to it";
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[1].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[2].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[0].consumerPid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 3u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// A recovery run that ended after taking a name off and before returning the slot leaves it valid and unnamed behind
// ingestion; the next scan returns it with no owner left to attribute.
TEST(InjectFrameRingIngestTest, AScanReturnsASlotWhosePreviousReclaimEndedBeforeTheReturn) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    Consumer crashed(*ring);
    crashed.cursor.Take().Abandon();  // slot 0: valid, named, behind ingestion
    crashed.cursor.Take().Abandon();  // slot 1: same
    ring->slots[0].consumerPid.store(0, std::memory_order_release);  // a previous scan took the name off and ended
    const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; });
    EXPECT_EQ(ended.pid, kMedia);
    EXPECT_EQ(ended.released, 1u) << "only the still-named slot has an owner to attribute";
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[1].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 2u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// Round-3 review, finding 2: the discard names every slot it returns with its own PID before ingestion moves past
// them, and the name stays on through completion, replacing any stale one.
TEST(InjectFrameRingIngestTest, ADiscardNamesItsSlotsWithItsOwnPid) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    ring->slots[0].consumerPid.store(kNextMedia, std::memory_order_release);  // a stale name from an ended run
    uint32_t discarded = 0;
    ASSERT_TRUE(ce::DiscardUnreadInjectFrameRingSlots(*ring, discarded, kMedia));
    EXPECT_EQ(discarded, 2u);
    EXPECT_EQ(ring->ingestIndex.load(std::memory_order_acquire), 2u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 2u);
    for (uint32_t index = 0; index != 2; ++index) {
        EXPECT_EQ(ring->slots[index].valid.load(std::memory_order_acquire), 0u);
        EXPECT_EQ(ring->slots[index].consumerPid.load(std::memory_order_acquire), kMedia)
            << "the discarder's name stays on through completion";
    }
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t pid) { return pid != kMedia; }).released, 0u)
        << "the completed discard left nothing behind ingestion";
}

// The scan that runs while the discard is between its ingestion store and its completions must leave the slots to
// their named, living owner: only the discard completes them, so no second completion can land on a slot the
// producer has already reused.
TEST(InjectFrameRingIngestTest, AScanLeavesALiveDiscardsSlotsToTheDiscarder) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    Publish(*ring, 1);
    Publish(*ring, 2);
    for (uint32_t index = 0; index != 3; ++index)
        ring->slots[index].consumerPid.store(kMedia, std::memory_order_release);  // the discard's naming phase landed
    ring->ingestIndex.store(3, std::memory_order_release);  // its ingestion store landed; its completions did not

    const auto ended = ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return true; });
    EXPECT_EQ(ended.pid, 0u);
    EXPECT_EQ(ended.released, 0u) << "a living discarder owns its slots; the scan leaves them to it";
    for (uint32_t index = 0; index != 3; ++index) {
        EXPECT_EQ(ring->slots[index].valid.load(std::memory_order_acquire), 1u);
        EXPECT_EQ(ring->slots[index].consumerPid.load(std::memory_order_acquire), kMedia);
    }
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u);

    // The discard resumes and completes its slots; the acknowledgement prefix follows.
    for (uint32_t index = 0; index != 3; ++index)
        ce::CompleteInjectFrameRingSlot(*ring, index);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 3u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// The reuse half of the finding-2 interleaving: the scan ran beside the discard and left the slot alone, the
// discard completed it, and the producer reused the physical slot for a new generation whose consumer holds a live
// lease. A later scan must not invalidate the replacement frame.
TEST(InjectFrameRingIngestTest, AReusedSlotSurvivesAScanThatRanBesideTheDiscard) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Publish(*ring, 0);
    ring->slots[0].consumerPid.store(kMedia, std::memory_order_release);  // the discard's naming phase landed
    ring->ingestIndex.store(1, std::memory_order_release);  // its ingestion store landed; its completion did not
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return true; }).released, 0u);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 1u);

    ce::CompleteInjectFrameRingSlot(*ring, 0);  // the discard resumes and completes its slot
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);
    Consumer next(*ring, kNextMedia);
    ce::InjectFrameRingLease reused;
    for (uint32_t index = 1; index != static_cast<uint32_t>(FRAME_RING_SIZE) + 1; ++index) {
        Publish(*ring, index);
        reused = next.cursor.Take();
    }
    ASSERT_EQ(reused.RingIndex(), static_cast<uint32_t>(FRAME_RING_SIZE));
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 1u) << "physical slot 0 now holds the new frame";

    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return true; }).released, 0u);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 1u) << "the replacement frame keeps its lease";
    reused.Reset();
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE) + 1);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// Round-3 review, finding 1: the prefix advancement's limit is a snapshot. The scan saved limit 0 while every
// cursor stood at 0; a frame has since been published, ingested and completed, so readIndex is 1 - past the saved
// limit. The old stop condition (current == limit) did not hold and walked readIndex through the unused slots
// beyond it, up to 32 positions into unpublished territory. The unsigned remaining distance stops the advancement
// at the live cursor instead.
TEST(InjectFrameRingIngestTest, AStalePrefixLimitNeverAdvancesPastTheLiveCursor) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Consumer consumer(*ring);
    Publish(*ring, 0);
    ce::InjectFrameRingLease frame = consumer.cursor.Take();
    frame.Reset();
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);

    ce::AdvanceCompletedInjectFrameRingPrefix(*ring, 0);  // the scan's saved limit from before the frame completed
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u)
        << "a stale limit must not advance readIndex into unpublished territory";
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));

    // A fresh limit still publishes the completed prefix.
    Publish(*ring, 1);
    ce::InjectFrameRingLease next = consumer.cursor.Take();
    next.Reset();
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), 2u);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// The same stale limit at the ring's wrap point: the cursors wrapped past UINT32_MAX while the caller still held
// the pre-wrap value, and the unused slots beyond the live cursor must not be walked either.
TEST(InjectFrameRingIngestTest, AStalePrefixLimitAtTheWrapNeverAdvancesPastTheLiveCursor) {
    for (const uint32_t start : {UINT32_MAX - 1, UINT32_MAX}) {
        SCOPED_TRACE(start);
        auto ring = std::make_unique<FrameRingBuffer>();
        ring->readIndex.store(start, std::memory_order_release);
        ring->ingestIndex.store(start, std::memory_order_release);
        Consumer consumer(*ring);
        Publish(*ring, start);
        ce::InjectFrameRingLease frame = consumer.cursor.Take();
        frame.Reset();
        ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 1);

        ce::AdvanceCompletedInjectFrameRingPrefix(*ring, start);  // the pre-wrap snapshot
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 1)
            << "a stale pre-wrap limit must not advance readIndex past the live cursor";
        EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));

        // A fresh limit still publishes the completed prefix across the wrap.
        Publish(*ring, start + 1);
        ce::InjectFrameRingLease next = consumer.cursor.Take();
        next.Reset();
        EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), start + 2);
        EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
    }
}

// Round-4 review, finding 1: the discard completes its unread slot while the previous recording's last lease
// completes and the producer publishes beside it. The completion must clear its slot against the live window;
// returning without clearing it would leave the slot valid behind the living discarder's retained name, where the
// ended-consumer scan skips it and readIndex can never pass it, so the ring fills behind it.
TEST(InjectFrameRingIngestTest, ADiscardCompletionBesideALeaseCompletionAndAPublicationClearsItsSlot) {
    auto ring = std::make_unique<FrameRingBuffer>();
    for (uint32_t index = 0; index != static_cast<uint32_t>(FRAME_RING_SIZE); ++index)
        Publish(*ring, index);
    // The old recording's lease on slot 0 is still outstanding; slots 1-30 completed behind it, slot 31 is unread.
    ring->slots[0].consumerPid.store(kMedia, std::memory_order_release);
    for (uint32_t index = 1; index + 1 != static_cast<uint32_t>(FRAME_RING_SIZE); ++index)
        ring->slots[index].valid.store(0, std::memory_order_release);
    ring->ingestIndex.store(static_cast<uint32_t>(FRAME_RING_SIZE) - 1, std::memory_order_release);
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), 0u);

    // The discard names its slot and publishes ingestion, then ends before its completion.
    ring->slots[FRAME_RING_SIZE - 1].consumerPid.store(kNextMedia, std::memory_order_release);
    ring->ingestIndex.store(static_cast<uint32_t>(FRAME_RING_SIZE), std::memory_order_release);

    // The old lease completes - readIndex advances to the still-valid slot 31 - and the producer publishes slot 32.
    ce::CompleteInjectFrameRingSlot(*ring, 0);
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE) - 1);
    Publish(*ring, static_cast<uint32_t>(FRAME_RING_SIZE));

    // The discard resumes and completes its slot against the live window.
    ce::CompleteInjectFrameRingSlot(*ring, static_cast<uint32_t>(FRAME_RING_SIZE) - 1);
    EXPECT_EQ(ring->slots[FRAME_RING_SIZE - 1].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->slots[FRAME_RING_SIZE - 1].consumerPid.load(std::memory_order_acquire), kNextMedia)
        << "a returned slot keeps its owner's name until the slot is reused";
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE));
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));

    // Nothing stays pinned behind the living discarder's name.
    EXPECT_EQ(ce::ReleaseSlotsOfEndedConsumers(*ring, [](uint32_t) { return true; }).released, 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE));
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// Round-4 review, finding 1: the offset guard is what rejects a stale ringIndex. A completion that arrives after
// its slot was acknowledged and physically reused must not clear the replacement generation's lease.
TEST(InjectFrameRingIngestTest, AStaleCompletionCannotClearTheReusedGenerationOfItsSlot) {
    auto ring = std::make_unique<FrameRingBuffer>();
    Consumer consumer(*ring);
    Publish(*ring, 0);
    ce::InjectFrameRingLease frame = consumer.cursor.Take();
    frame.Reset();
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), 1u);

    // The producer laps the ring; every generation up to 31 is taken and acknowledged.
    for (uint32_t index = 1; index != static_cast<uint32_t>(FRAME_RING_SIZE); ++index) {
        Publish(*ring, index);
        consumer.cursor.Take().Reset();
    }
    ASSERT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE));

    // Physical slot 0 is reused for generation 32 and leased again.
    Publish(*ring, static_cast<uint32_t>(FRAME_RING_SIZE));
    ce::InjectFrameRingLease reused = consumer.cursor.Take();
    ASSERT_EQ(reused.RingIndex(), static_cast<uint32_t>(FRAME_RING_SIZE));

    // The stale completion of generation 0 must not touch the replacement.
    ce::CompleteInjectFrameRingSlot(*ring, 0);
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE));

    reused.Reset();
    EXPECT_EQ(ring->slots[0].valid.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(ring->readIndex.load(std::memory_order_acquire), static_cast<uint32_t>(FRAME_RING_SIZE) + 1);
    EXPECT_TRUE(PassesRecordingStartRingCheck(*ring));
}

// Round-4 review, finding 1: the completion window must be loaded publication-first. Loaded acknowledgement-first,
// a prefix advancement and a publication landing between the two loads pair a stale readIndex with a fresh
// writeIndex - a depth above FRAME_RING_SIZE - and the completion returns without clearing its slot, which then
// stays valid behind the living owner's retained name (ADiscardCompletionBesideALeaseCompletionAndAPublicationClearsItsSlot).
// Nothing observable changes between the two loads, so no interleaving drives their order apart; this pin checks
// the order directly and fails while the acknowledgement cursor is loaded first.
TEST(InjectFrameRingIngestTest, TheCompletionLoadsThePublicationCursorBeforeTheAcknowledgementCursor) {
    const std::string lease =
        ce::test_source::ReadLogicalSource(ce::test_source::FindSource("common", "inject_frame_ring_lease.h"));
    ASSERT_FALSE(lease.empty());
    const size_t function =
        lease.find("inline void CompleteInjectFrameRingSlot(FrameRingBuffer& ring, uint32_t ringIndex) noexcept {");
    ASSERT_NE(function, std::string::npos);
    const size_t end = lease.find("\n}\n", function);
    ASSERT_NE(end, std::string::npos);
    const std::string body = lease.substr(function, end - function);
    const size_t publication = body.find("ring.writeIndex.load");
    const size_t acknowledgement = body.find("ring.readIndex.load");
    ASSERT_NE(publication, std::string::npos);
    ASSERT_NE(acknowledgement, std::string::npos);
    EXPECT_LT(publication, acknowledgement)
        << "the publication cursor is loaded first, so the pair can only describe a window that has already shrunk";
    EXPECT_NE(body.find("offset >= depth"), std::string::npos)
        << "the offset guard still rejects a stale ringIndex";
}

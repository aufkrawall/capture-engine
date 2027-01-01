#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "common/ipc/shared_defs.h"

namespace ce {

// Publishes the longest contiguous completed prefix of the ring, up to `limit`: writeIndex for a completion,
// ingestIndex for recovery, which must never let readIndex pass ingestion. `limit` is a snapshot, and another
// completion can already have moved readIndex past it, so the stop condition is the unsigned remaining distance,
// re-validated on every iteration: zero at the limit, and huge once readIndex stands past it. Comparing the cursor
// against the snapshot itself would instead advance into territory the snapshot never covered. Bounded and safe
// beside every other cursor movement: the compare_exchange re-reads the cursor, a slot is cleared only before it is
// published past, and the producer reuses no slot below readIndex. A valid slot stops the scan, so no live lease is
// ever passed.
inline void AdvanceCompletedInjectFrameRingPrefix(FrameRingBuffer& ring, uint32_t limit) noexcept {
    for (uint32_t attempts = 0; attempts < static_cast<uint32_t>(FRAME_RING_SIZE); ++attempts) {
        uint32_t current = ring.readIndex.load(std::memory_order_acquire);
        const uint32_t remaining = limit - current;
        if (remaining == 0 || remaining > static_cast<uint32_t>(FRAME_RING_SIZE) ||
            ring.slots[current % FRAME_RING_SIZE].valid.load(std::memory_order_acquire) != 0) {
            break;
        }
        ring.readIndex.compare_exchange_weak(current, current + 1, std::memory_order_release,
                                             std::memory_order_acquire);
    }
}

// Marks one metadata slot complete, then publishes only the longest contiguous
// completed prefix. Frames are selected asynchronously by the encoder, so a
// later frame may finish before an earlier one; publishing readIndex directly
// for that later frame would let the producer reuse both metadata and textures
// that the encoder still owns.
//
// Completion is a single store to `valid`. A consumer that ends anywhere inside it leaves either a slot that still
// names it (ReleaseSlotsOfEndedConsumers returns that), a returned slot whose stale name the scan ignores because it
// reclaims only slots that are still valid, or - ending between the store and the prefix publication - an invalid
// slot at the head, which the scan's own prefix advancement publishes. The name comes off when the scan returns the
// slot or when the next Take or Skip reuses it; a discard stamps the discarding process's name on the slots it
// returns instead of taking the old one off.
inline void CompleteInjectFrameRingSlot(FrameRingBuffer& ring, uint32_t ringIndex) noexcept {
    // Publication first, acknowledgement second. The write snapshot is then the older load and the read snapshot
    // the newer one, so the pair can only describe a window that has already shrunk, never one that never existed:
    // an oversized depth now means readIndex advanced past the write snapshot, so the slot was already
    // acknowledged. Loading readIndex first instead can pair a stale read with a fresh write when a prefix
    // advancement and a publication land between the two loads - a depth above FRAME_RING_SIZE over a live slot -
    // and return without clearing the slot, which then stays valid behind its owner's retained name: no scan
    // reclaims a living owner's slot and readIndex can never pass it. A ringIndex the read snapshot already
    // passed still wraps the offset above the depth, so a stale generation is still rejected.
    const uint32_t writeIndex = ring.writeIndex.load(std::memory_order_acquire);
    const uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    const uint32_t depth = writeIndex - readIndex;
    const uint32_t offset = ringIndex - readIndex;
    if (depth == 0 || depth > static_cast<uint32_t>(FRAME_RING_SIZE) || offset >= depth) {
        return;
    }

    ring.slots[ringIndex % FRAME_RING_SIZE].valid.store(0, std::memory_order_release);
    AdvanceCompletedInjectFrameRingPrefix(ring, writeIndex);
}

struct EndedConsumerSlots {
    uint32_t pid = 0;  // the ended process, 0: none was found
    uint32_t released = 0;
};

// Returns the slots of a consumer that ended while it held them: a media process that crashed, or one that abandoned a
// GPU read it could not finish. Nobody else can, and the producer neither reuses nor replaces its textures before. The
// reads themselves ended with the process. Slots behind ingestIndex only: the next consumer's start discards the rest,
// and readIndex must not pass ingestion. Safe beside a running consumer and producer: the producer writes no slot
// behind ingestIndex, and a live consumer's slot always names it (below), so returning a valid unnamed slot here
// touches no live lease.
//
// Take and Skip stamp consumerPid before they advance ingestIndex, and a discard stamps the slots it returns before
// it moves ingestion past them, so a slot in this window that is still valid and held names the owner to ask about.
// A valid slot without a name can only be left over from a run that ended between taking a name off and returning
// the slot (this scan or a completion); the scan returns those too, with no owner left to attribute. A returned slot
// keeps its owner's name until the slot is reused or discarded; it holds nothing, so the scan leaves it alone.
template <typename IsAlive>
EndedConsumerSlots ReleaseSlotsOfEndedConsumers(FrameRingBuffer& ring, IsAlive&& isAlive) {
    EndedConsumerSlots ended;
    const uint32_t ingestIndex = ring.ingestIndex.load(std::memory_order_acquire);
    uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    if (static_cast<uint32_t>(ingestIndex - readIndex) > static_cast<uint32_t>(FRAME_RING_SIZE))
        return ended;
    // A completion that ended between clearing its slot and publishing the prefix leaves an invalid slot at the head
    // that the scan below skips; publish the completed prefix first, bounded by ingestion. Only already-invalid slots
    // advance and a valid one stops the scan, so no live lease is passed.
    AdvanceCompletedInjectFrameRingPrefix(ring, ingestIndex);
    readIndex = ring.readIndex.load(std::memory_order_acquire);
    // A completion that ran beside the advancement above can already have moved readIndex past the ingestion
    // snapshot; the unsigned distance then wraps to nearly 2^32 and would walk the whole address space as the loop
    // bound below. Re-validate it against the live cursor first; a later pass re-reads both cursors.
    const uint32_t ingested = ingestIndex - readIndex;
    if (ingested > static_cast<uint32_t>(FRAME_RING_SIZE))
        return ended;
    uint32_t alivePid = 0;  // one consumer holds most slots: ask the system about it once
    for (uint32_t offset = 0; offset < ingested; ++offset) {
        const uint32_t index = readIndex + offset;
        FrameSlot& slot = ring.slots[index % FRAME_RING_SIZE];
        if (slot.valid.load(std::memory_order_acquire) == 0)
            continue;  // returned already; the name it still carries holds nothing
        std::atomic<uint32_t>& holder = slot.consumerPid;
        uint32_t pid = holder.load(std::memory_order_acquire);
        if (pid == 0) {
            // Valid and unnamed behind ingestion: no live consumer holds it, so a run ended between taking the name
            // off and returning the slot. Return it; no owner is left to attribute.
            CompleteInjectFrameRingSlot(ring, index);
            continue;
        }
        if (pid == alivePid)
            continue;
        if (pid != ended.pid && isAlive(pid)) {
            alivePid = pid;
            continue;
        }
        ended.pid = pid;
        if (!holder.compare_exchange_strong(pid, 0, std::memory_order_acq_rel))
            continue;
        // The owner ended between the look above and its name taken off: count only what is still held.
        const bool held = slot.valid.load(std::memory_order_acquire) != 0;
        CompleteInjectFrameRingSlot(ring, index);
        if (held)
            ++ended.released;
    }
    return ended;
}

// Called with ingest and encode stopped. Discard only metadata no consumer has
// acquired; the ingested prefix may still be leased by an earlier recording's
// GPU reads. Its acknowledgement must continue through the normal lease path.
// `discarderPid` is this process: every slot the run returns is named with it
// before ingestion moves past them, so the ended-consumer scan attributes the
// slots to this run and leaves them to it while it lives.
inline bool DiscardUnreadInjectFrameRingSlots(FrameRingBuffer& ring, uint32_t& discarded,
                                              uint32_t discarderPid) noexcept {
    discarded = 0;
    const uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    const uint32_t ingestIndex = ring.ingestIndex.load(std::memory_order_acquire);
    const uint32_t writeIndex = ring.writeIndex.load(std::memory_order_acquire);
    if (!IsFrameRingWindowValid(writeIndex, readIndex) ||
        static_cast<uint32_t>(ingestIndex - readIndex) > static_cast<uint32_t>(writeIndex - readIndex)) {
        return false;
    }

    // Name every slot this run is about to return before ingestion moves past them. A valid slot behind ingestion
    // that a live run holds always names its owner, so the scan beside this run leaves these slots to their named
    // owner - this run, exclusively - and reclaims them only once this process is confirmed dead. Left unnamed they
    // would look like a dead run's leftover, and a scan completing one here could store into a slot the producer has
    // already reused for a live lease.
    for (uint32_t index = ingestIndex; index != writeIndex; ++index) {
        ring.slots[index % FRAME_RING_SIZE].consumerPid.store(discarderPid, std::memory_order_release);
    }
    // Ingestion moves first: a completion publishes readIndex towards writeIndex, and a run that ended between the
    // slot completions and this store would leave readIndex past ingestIndex, which every later recording start
    // rejects. With ingestion already at writeIndex readIndex can never pass it; a run that ends mid-way leaves
    // valid slots behind ingestion, named with this process's PID, which the ended-consumer scan returns
    // (ReleaseSlotsOfEndedConsumers) once this process is confirmed dead.
    ring.ingestIndex.store(writeIndex, std::memory_order_release);
    for (uint32_t index = ingestIndex; index != writeIndex; ++index) {
        // Never acquired here. The name stamped above stays on through completion: a returned slot keeps its
        // owner's name until the slot is reused, and only a valid slot holds anything.
        CompleteInjectFrameRingSlot(ring, index);
        ++discarded;
    }
    return true;
}

class InjectFrameRingLeaseState;

class InjectFrameRingLease final {
public:
    InjectFrameRingLease() = default;
    InjectFrameRingLease(const InjectFrameRingLease&) = delete;
    InjectFrameRingLease& operator=(const InjectFrameRingLease&) = delete;

    InjectFrameRingLease(InjectFrameRingLease&& other) noexcept
        : state_(std::move(other.state_)),
          sharedLease_(std::move(other.sharedLease_)),
          ringIndex_(other.ringIndex_) {
        other.ringIndex_ = 0;
    }

    InjectFrameRingLease& operator=(InjectFrameRingLease&& other) noexcept {
        if (this != &other) {
            Reset();
            state_ = std::move(other.state_);
            sharedLease_ = std::move(other.sharedLease_);
            ringIndex_ = other.ringIndex_;
            other.ringIndex_ = 0;
        }
        return *this;
    }

    ~InjectFrameRingLease() {
        Reset();
    }

    explicit operator bool() const noexcept {
        return static_cast<bool>(state_) || static_cast<bool>(sharedLease_);
    }

    uint32_t RingIndex() const noexcept {
        return ringIndex_;
    }

    void Reset() noexcept;

    // Exceptional retry path: a queued retry and an outstanding GPU read can
    // own the same slot. Allocate shared ownership only when it is needed.
    InjectFrameRingLease Share() {
        if (!*this)
            return {};
        if (!sharedLease_) {
            const uint32_t index = ringIndex_;
            sharedLease_ = std::make_shared<InjectFrameRingLease>(std::move(*this));
            ringIndex_ = index;
        }
        InjectFrameRingLease lease;
        lease.sharedLease_ = sharedLease_;
        lease.ringIndex_ = ringIndex_;
        return lease;
    }

    // Teardown after an unrecoverable GPU timeout must leave the slot reserved;
    // dropping a token never proves that its outstanding GPU read completed.
    void Abandon() noexcept {
        if (sharedLease_)
            sharedLease_->Abandon();
        state_.reset();
        sharedLease_.reset();
        ringIndex_ = 0;
    }

private:
    friend class InjectFrameRingLeaseState;

    InjectFrameRingLease(std::shared_ptr<InjectFrameRingLeaseState> state, uint32_t ringIndex) noexcept
        : state_(std::move(state)),
          ringIndex_(ringIndex) {}

    std::shared_ptr<InjectFrameRingLeaseState> state_;
    std::shared_ptr<InjectFrameRingLease> sharedLease_;
    uint32_t ringIndex_ = 0;
};

// The state can safely outlive the ingest thread. Detach is available for final
// shared-memory teardown; late frame destruction then becomes a no-op instead
// of dereferencing an unmapped cross-process ring.
class InjectFrameRingLeaseState final : public std::enable_shared_from_this<InjectFrameRingLeaseState> {
public:
    explicit InjectFrameRingLeaseState(FrameRingBuffer* ring) noexcept : ring_(ring) {}

    InjectFrameRingLease Acquire(uint32_t ringIndex) {
        return InjectFrameRingLease(shared_from_this(), ringIndex);
    }

    void Complete(uint32_t ringIndex) noexcept {
        FrameRingBuffer* ring = ring_.load(std::memory_order_acquire);
        if (ring) {
            CompleteInjectFrameRingSlot(*ring, ringIndex);
        }
    }

    void Detach() noexcept {
        ring_.store(nullptr, std::memory_order_release);
    }

private:
    std::atomic<FrameRingBuffer*> ring_{nullptr};
};

inline void InjectFrameRingLease::Reset() noexcept {
    sharedLease_.reset();
    if (state_) {
        state_->Complete(ringIndex_);
        state_.reset();
    }
    ringIndex_ = 0;
}

}  // namespace ce

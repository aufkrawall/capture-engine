#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

#include "common/ipc/shared_defs.h"

namespace ce {

// Marks one metadata slot complete, then publishes only the longest contiguous
// completed prefix. Frames are selected asynchronously by the encoder, so a
// later frame may finish before an earlier one; publishing readIndex directly
// for that later frame would let the producer reuse both metadata and textures
// that the encoder still owns.
inline void CompleteInjectFrameRingSlot(FrameRingBuffer& ring, uint32_t ringIndex) noexcept {
    const uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    const uint32_t writeIndex = ring.writeIndex.load(std::memory_order_acquire);
    const uint32_t depth = writeIndex - readIndex;
    const uint32_t offset = ringIndex - readIndex;
    if (depth == 0 || depth > static_cast<uint32_t>(FRAME_RING_SIZE) || offset >= depth) {
        return;
    }

    FrameSlot& slot = ring.slots[ringIndex % FRAME_RING_SIZE];
    slot.consumerPid.store(0, std::memory_order_relaxed);
    slot.valid.store(0, std::memory_order_release);

    for (uint32_t attempts = 0; attempts < static_cast<uint32_t>(FRAME_RING_SIZE); ++attempts) {
        uint32_t current = ring.readIndex.load(std::memory_order_acquire);
        const uint32_t published = ring.writeIndex.load(std::memory_order_acquire);
        if (current == published || ring.slots[current % FRAME_RING_SIZE].valid.load(std::memory_order_acquire) != 0) {
            break;
        }
        ring.readIndex.compare_exchange_weak(current, current + 1, std::memory_order_release,
                                             std::memory_order_acquire);
    }
}

struct EndedConsumerSlots {
    uint32_t pid = 0;  // the ended process, 0: none was found
    uint32_t released = 0;
};

// Returns the slots of a consumer that ended while it held them: a media process that crashed, or one that abandoned a
// GPU read it could not finish. Nobody else can, and the producer neither reuses nor replaces its textures before. The
// reads themselves ended with the process. Slots behind ingestIndex only: the next consumer's start discards the rest,
// and readIndex must not pass ingestion. Safe beside a running consumer and producer: whoever takes the dead process's
// name off a slot is the only one to complete it, and the slot cannot be published again before that.
template <typename IsAlive>
EndedConsumerSlots ReleaseSlotsOfEndedConsumers(FrameRingBuffer& ring, IsAlive&& isAlive) {
    EndedConsumerSlots ended;
    const uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    const uint32_t ingested = ring.ingestIndex.load(std::memory_order_acquire) - readIndex;
    if (ingested > static_cast<uint32_t>(FRAME_RING_SIZE))
        return ended;
    uint32_t alivePid = 0;  // one consumer holds most slots: ask the system about it once
    for (uint32_t offset = 0; offset < ingested; ++offset) {
        const uint32_t index = readIndex + offset;
        std::atomic<uint32_t>& holder = ring.slots[index % FRAME_RING_SIZE].consumerPid;
        uint32_t pid = holder.load(std::memory_order_acquire);
        if (pid == 0 || pid == alivePid)
            continue;
        if (pid != ended.pid && isAlive(pid)) {
            alivePid = pid;
            continue;
        }
        ended.pid = pid;
        if (!holder.compare_exchange_strong(pid, 0, std::memory_order_acq_rel))
            continue;
        CompleteInjectFrameRingSlot(ring, index);
        ++ended.released;
    }
    return ended;
}

// Called with ingest and encode stopped. Discard only metadata no consumer has
// acquired; the ingested prefix may still be leased by an earlier recording's
// GPU reads. Its acknowledgement must continue through the normal lease path.
inline bool DiscardUnreadInjectFrameRingSlots(FrameRingBuffer& ring, uint32_t& discarded) noexcept {
    discarded = 0;
    const uint32_t readIndex = ring.readIndex.load(std::memory_order_acquire);
    const uint32_t ingestIndex = ring.ingestIndex.load(std::memory_order_acquire);
    const uint32_t writeIndex = ring.writeIndex.load(std::memory_order_acquire);
    if (!IsFrameRingWindowValid(writeIndex, readIndex) ||
        static_cast<uint32_t>(ingestIndex - readIndex) > static_cast<uint32_t>(writeIndex - readIndex)) {
        return false;
    }

    for (uint32_t index = ingestIndex; index != writeIndex; ++index) {
        CompleteInjectFrameRingSlot(ring, index);
        ++discarded;
    }
    ring.ingestIndex.store(writeIndex, std::memory_order_release);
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

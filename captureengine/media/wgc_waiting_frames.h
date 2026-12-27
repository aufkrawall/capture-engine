#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>

#include "common/capture/capture_pipeline_policy.h"
#include "common/capture/wgc_pool_lease.h"

namespace ce::wgc {

enum class FrameTake : uint8_t {
    Taken,
    Empty,
    AwaitsDisplay,  // nobody can say yet whether the display still shows what the frame was captured for
    BeingReplaced,  // a newer frame is being written over it; whoever does that says when it is over
    Discarded,      // the display changed: all of them had the colours of before
};

// The copied frames of a screen capture between the thread that delivers them and whoever takes them, oldest first.
//
// Frames marked `displayUnconfirmed` arrived while the display was being asked about its colours, which is so for a
// moment every two seconds. They wait for the answer: a picture that stands still is delivered only once and would never
// come again. For the same reason a full pool gives the slot of the oldest of them to a newer frame, see PlaceInPool.
//
// `Display` answers for the display: Changed() is true once it shows something else than what was captured, Confirmed()
// while it is known to show the same. `Release` gives back what a frame holds beside its lease. Frames are produced by
// one thread at a time; everything here may be called from several.
//
// A frame that makes room leaves its `sourceFrameSpan` to the one after it, or the source would look slower to whoever
// estimates its rate. The sum is exact while it waits; a frame is taken with 1 when it exceeds kWgcMaxSourceFrameSpan,
// which stands for a gap that says nothing about the rate.
template <typename Frame, typename Release>
class WaitingFrames {
    struct Entry {
        Frame frame;
        bool beingReplaced = false;  // its frame is with the Replacement
    };

public:
    static constexpr size_t kMaxFrames = 48;

    WaitingFrames() = default;
    WaitingFrames(const WaitingFrames&) = delete;
    WaitingFrames& operator=(const WaitingFrames&) = delete;
    ~WaitingFrames() {
        Clear();
    }

    // The oldest waiting frame while a newer one is written over it. Nothing overtakes it meanwhile. Unless it is
    // overwritten, it returns to its place.
    class Replacement {
    public:
        Replacement() = default;
        Replacement(const Replacement&) = delete;
        Replacement& operator=(const Replacement&) = delete;
        Replacement(Replacement&& other) noexcept
            : queue_(std::exchange(other.queue_, nullptr)), frame_(std::move(other.frame_)) {}
        Replacement& operator=(Replacement&& other) noexcept {
            if (this != &other) {
                Restore();
                queue_ = std::exchange(other.queue_, nullptr);
                frame_ = std::move(other.frame_);
            }
            return *this;
        }
        ~Replacement() {
            Restore();
        }

        bool Active() const {
            return queue_ != nullptr;
        }
        uint32_t Slot() const {
            return frame_.poolLease.Slot();
        }
        // It is gone, and its slot belongs to the caller.
        WgcPoolSlotLease Overwritten() {
            WgcPoolSlotLease lease = std::move(frame_.poolLease);
            std::exchange(queue_, nullptr)->FinishReplacement(frame_);
            return lease;
        }

    private:
        friend class WaitingFrames;
        Replacement(WaitingFrames* queue, Frame&& frame) : queue_(queue), frame_(std::move(frame)) {}
        void Restore() {
            if (queue_)
                std::exchange(queue_, nullptr)->ReturnReplacement(std::move(frame_));
        }

        WaitingFrames* queue_ = nullptr;
        Frame frame_{};
    };

    void Push(Frame&& frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        frame.sourceFrameSpan += std::exchange(spanOfOverwritten_, 0u);
        const int64_t key = KeyOf(frame);
        if (!entries_.empty() && !entries_.back().beingReplaced && key > 0 && key == KeyOf(entries_.back().frame) &&
            !frame.duplicateSourceTimestamp) {
            frame.sourceFrameSpan += entries_.back().frame.sourceFrameSpan;
            Drop(entries_.back().frame);
            entries_.back().frame = std::move(frame);
            return;
        }
        entries_.push_back({std::move(frame), false});
        while (entries_.size() > kMaxFrames) {
            const uint32_t span = entries_.front().beingReplaced ? 0u : entries_.front().frame.sourceFrameSpan;
            DropFront();
            entries_.front().frame.sourceFrameSpan += span;
        }
    }

    template <typename Display>
    FrameTake TakeNext(const Display& display, Frame& next) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.empty())
            return FrameTake::Empty;
        if (display.Changed()) {
            ClearLocked();
            return FrameTake::Discarded;
        }
        Entry& front = entries_.front();
        if (front.beingReplaced)
            return FrameTake::BeingReplaced;
        if (front.frame.displayUnconfirmed) {
            // Asked after all of them were queued, so the answer covers all of them.
            if (!display.Confirmed())
                return FrameTake::AwaitsDisplay;
            for (Entry& entry : entries_)
                entry.frame.displayUnconfirmed = false;
        }
        next = std::move(front.frame);
        entries_.pop_front();
        if (next.sourceFrameSpan > capture_policy::kWgcMaxSourceFrameSpan)
            next.sourceFrameSpan = 1;
        return FrameTake::Taken;
    }

    // Hands over what can be taken. Two threads that do this at once neither swap nor repeat frames.
    template <typename Display, typename Deliver>
    FrameTake DeliverAll(const Display& display, Deliver&& deliver) {
        std::lock_guard<std::mutex> oneAtATime(deliveryMutex_);
        for (;;) {
            Frame frame{};
            const FrameTake take = TakeNext(display, frame);
            if (take != FrameTake::Taken)
                return take;
            deliver(std::move(frame));
        }
    }

    // Inactive when no frame that waits for the display has a slot of this generation of the pool.
    Replacement ReplaceOldestWaiting(uint64_t poolGeneration) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Entry& entry : entries_) {
            if (entry.beingReplaced || !entry.frame.displayUnconfirmed || !entry.frame.poolLease.IsValid() ||
                entry.frame.poolLease.Generation() != poolGeneration)
                continue;
            entry.beingReplaced = true;
            return Replacement(this, std::exchange(entry.frame, Frame{}));
        }
        return {};
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        ClearLocked();
    }

    size_t Size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    static int64_t KeyOf(const Frame& frame) {
        return frame.rawTimestamp > 0 ? frame.rawTimestamp : frame.timestamp;
    }
    static void Drop(Frame& frame) {
        Release{}(frame);
        frame.poolLease.Reset();
    }
    void DropFront() {
        if (!entries_.front().beingReplaced)
            Drop(entries_.front().frame);
        entries_.pop_front();
    }
    void ClearLocked() {
        while (!entries_.empty())
            DropFront();
        spanOfOverwritten_ = 0;
    }
    // The place of the frame that is being replaced; none if the queue was cleared meanwhile.
    typename std::deque<Entry>::iterator ReplacedPlace() {
        auto place = entries_.begin();
        while (place != entries_.end() && !place->beingReplaced)
            ++place;
        return place;
    }
    void FinishReplacement(Frame& overwritten) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto place = ReplacedPlace();
        if (place != entries_.end()) {
            const auto next = entries_.erase(place);
            if (next != entries_.end())
                next->frame.sourceFrameSpan += overwritten.sourceFrameSpan;
            else
                spanOfOverwritten_ += overwritten.sourceFrameSpan;
        }
        Drop(overwritten);
    }
    void ReturnReplacement(Frame&& frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto place = ReplacedPlace();
        if (place == entries_.end()) {
            Drop(frame);
            return;
        }
        place->frame = std::move(frame);
        place->beingReplaced = false;
    }

    mutable std::mutex mutex_;
    std::mutex deliveryMutex_;  // taken before mutex_
    std::deque<Entry> entries_;
    uint32_t spanOfOverwritten_ = 0;  // for the next frame that is queued
};

enum class SlotWrite : uint8_t {
    Written,
    Busy,     // the slot cannot be written now
    Failed,   // the frame cannot be copied, and the slot still holds what it held
    Spoiled,  // the slot holds neither the old frame nor a usable new one
};

enum class Placement : uint8_t {
    Placed,
    Refused,    // by admission
    Saturated,  // no slot could be had
    Failed,     // the frame cannot be copied
};

struct PlacedFrame {
    Placement outcome = Placement::Refused;
    WgcPoolSlotLease lease;          // of the slot it was written to
    bool replacedWaiting = false;    // a waiting frame gave its slot
    bool returnedWaiting = false;    // a waiting frame was to give its slot, but still waits
    uint32_t slotsInUse = 0;         // how many were passed over because somebody reads them
};

// Finds a slot of the pool for one source frame and writes it.
//
// `admit(giveUpWaiting)` judges the frame, once. If only the lack of slots speaks against it, it may call
// `giveUpWaiting()`: true when a waiting frame's slot can be had instead, which takes no slot from the pool.
// `write(slot, holdsWaitingFrame)` copies it. It is written over the waiting frame in place, so that one is lost only
// once the newer frame is there.
template <typename Frame, typename Release, typename Admit, typename Write>
PlacedFrame PlaceInPool(WaitingFrames<Frame, Release>& waiting, const std::shared_ptr<WgcPoolLeaseState>& pool,
                        uint32_t firstSlot, Admit&& admit, Write&& write) {
    PlacedFrame placed;
    if (!pool || pool->slotCount == 0)
        return placed;
    typename WaitingFrames<Frame, Release>::Replacement replacement;
    const auto giveUpWaiting = [&] {
        replacement = waiting.ReplaceOldestWaiting(pool->generation);
        return replacement.Active();
    };
    if (!admit(giveUpWaiting)) {
        placed.returnedWaiting = replacement.Active();
        return placed;
    }
    if (!replacement.Active()) {
        for (uint32_t attempt = 0; attempt < pool->slotCount; ++attempt) {
            const uint32_t slot = (firstSlot + attempt) % pool->slotCount;
            if (!pool->TryAcquire(slot)) {
                ++placed.slotsInUse;
                continue;
            }
            WgcPoolSlotLease lease(pool, slot, pool->generation);
            const SlotWrite result = write(slot, false);
            if (result == SlotWrite::Written) {
                placed.outcome = Placement::Placed;
                placed.lease = std::move(lease);
                return placed;
            }
            if (result == SlotWrite::Failed) {
                placed.outcome = Placement::Failed;
                return placed;
            }
        }
        placed.outcome = Placement::Saturated;
        if (!giveUpWaiting())
            return placed;
    }
    const SlotWrite result = write(replacement.Slot(), true);
    if (result == SlotWrite::Written || result == SlotWrite::Spoiled) {
        WgcPoolSlotLease lease = replacement.Overwritten();
        placed.replacedWaiting = true;
        placed.outcome = result == SlotWrite::Written ? Placement::Placed : Placement::Failed;
        if (result == SlotWrite::Written)
            placed.lease = std::move(lease);
        return placed;
    }
    placed.outcome = result == SlotWrite::Failed ? Placement::Failed : Placement::Saturated;
    placed.returnedWaiting = true;
    return placed;
}

}  // namespace ce::wgc

#pragma once

#include <cstdint>

#include "common/ipc/shared_defs.h"

// How a hooked process hands a captured frame to media: the one way into SharedMemoryLayout::frameRing, for every
// graphics API. Several hooked processes see a recording, and the ring has room for one writer at a time, so a frame of
// a game the session does not follow is refused here instead of being written over the session's own.

namespace ce::frame_ring {

struct Frame {
    int64_t timestampQpc = 0;
    uint64_t fenceValue = 0;
    int32_t textureIndex = 0;  // 100 and more: a slot of the shared pixel buffer (ShmemBuffer)
    uint32_t transportGeneration = 0;
    FrameGeometry geometry;
    // What it was presented as (PresentedColorCaptureFlagOf). It is part of the frame because a copy can wait before it
    // is published while the game goes on and switches HDR.
    uint32_t presentedColor = SHARED_FRAME_CAPTURE_NONE;
    const FrameCaptureMetadata* metadata = nullptr;  // borrowed; its time stamp is not read
    // The producer's own number for the frame. 0: its place in the ring.
    uint32_t frameNumber = 0;
};

enum class Outcome : uint8_t {
    kPublished,
    kRingFull,
    kNotTheSource,    // SharedMemoryLayout::TakeProduction
    kOtherWriter,     // the previous source is writing its last frame
};

inline const char* OutcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::kPublished:
            return "published";
        case Outcome::kRingFull:
            return "ring-full";
        case Outcome::kNotTheSource:
            return "not-the-source";
        case Outcome::kOtherWriter:
            return "other-writer";
    }
    return "unknown";
}

struct Publication {
    Outcome outcome = Outcome::kPublished;
    uint32_t index = 0;       // the ring's running number of the frame
    uint32_t depth = 0;       // frames media had not released before it
    bool wasEmpty = false;    // media waits for the signal

    explicit operator bool() const {
        return outcome == Outcome::kPublished;
    }
};

// One thread of `pid` calls it at a time.
inline Publication Publish(SharedMemoryLayout& shm, uint32_t pid, const Frame& frame) {
    Publication result;
    FrameRingBuffer& ring = shm.frameRing;
    if (!ring.TryBeginWrite(pid)) {
        result.outcome = Outcome::kOtherWriter;
        shm.runtimeState.injectProducerCaptureLockDrops.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    // Asked with the ring held: a new source finds no frame of the old one behind its own.
    if (!shm.TakeProduction(pid)) {
        ring.EndWrite();
        result.outcome = Outcome::kNotTheSource;
        return result;
    }
    result.index = ring.writeIndex.load(std::memory_order_acquire);
    result.depth = result.index - ring.readIndex.load(std::memory_order_acquire);
    if (result.depth >= static_cast<uint32_t>(FRAME_RING_SIZE)) {
        ring.EndWrite();
        ring.droppedFrames.fetch_add(1, std::memory_order_relaxed);
        shm.runtimeState.injectProducerMetadataFullDrops.fetch_add(1, std::memory_order_relaxed);
        result.outcome = Outcome::kRingFull;
        return result;
    }
    // readIndex acknowledges textures and may stay behind after media has read all metadata, so whether media waits is
    // told by the ingest index.
    result.wasEmpty = result.index == ring.ingestIndex.load(std::memory_order_acquire);

    FrameSlot& slot = ring.slots[result.index % FRAME_RING_SIZE];
    slot.fenceValue = frame.fenceValue;
    slot.timestamp = frame.timestampQpc;
    slot.displayTimingSequence = frame.metadata ? frame.metadata->displayTimingSequence : 0;
    slot.frameIndex = frame.frameNumber != 0 ? frame.frameNumber : result.index;
    slot.textureIndex = frame.textureIndex;
    slot.sourcePid = pid;
    slot.captureFlags = (frame.metadata ? frame.metadata->captureFlags : 0u) | frame.presentedColor;
    slot.displayTimingGeneration = frame.metadata ? frame.metadata->displayTimingGeneration : 0;
    slot.transportGeneration = frame.transportGeneration;
    slot.geometry = frame.geometry;
    std::atomic_thread_fence(std::memory_order_release);
    slot.valid.store(1, std::memory_order_release);
    ring.writeIndex.store(result.index + 1, std::memory_order_release);
    ring.EndWrite();
    return result;
}

}  // namespace ce::frame_ring

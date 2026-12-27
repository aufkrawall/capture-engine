#pragma once

#include <cstdint>

#include "common/capture/producer_turn.h"
#include "common/ipc/shared_defs.h"

// How a hooked process hands a captured frame to media: the one way into SharedMemoryLayout::frameRing, for every
// graphics API. A frame of a game the session does not follow is refused here instead of being written over the
// session's own (producer_turn.h).

namespace ce::frame_ring {

struct Frame {
    int64_t timestampQpc = 0;
    uint64_t fenceValue = 0;
    int32_t textureIndex = 0;  // 100 and more: a slot of the shared pixel buffer (ShmemBuffer)
    uint32_t transportGeneration = 0;
    FrameGeometry geometry;
    // What it was presented as (PresentedColorCaptureFlagOf). It is part of the frame because a copy can wait before it
    // is published while the game goes on and switches HDR.
    FrameColorStamp color;
    const FrameCaptureMetadata* metadata = nullptr;  // borrowed; its time stamp is not read
    // The producer's own number for the frame. 0: its place in the ring.
    uint32_t frameNumber = 0;
    // When non-zero, refuse publication if the source's attachment generation changed between copy and publish.
    uint32_t expectedAttachment = 0;
};

enum class Outcome : uint8_t {
    kPublished,
    kRingFull,
    kNotTheSource,       // producer::Refusal
    kOtherWriter,        // producer::Refusal
    kTransportReplaced,  // media could not read it: other textures than the frame's are in shared memory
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
        case Outcome::kTransportReplaced:
            return "transport-replaced";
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

// One thread of `pid` calls it at a time. `transport`: the textures of the frame's generation, for a producer that began
// the generation before it had them (Direct3D 12) and writes them along with each frame.
inline Publication Publish(SharedMemoryLayout& shm, uint32_t pid, const Frame& frame,
                           const producer::Transport* transport = nullptr) {
    Publication result;
    FrameRingBuffer& ring = shm.frameRing;
    producer::Turn turn(shm, pid);
    if (!turn) {
        const bool otherWriter = turn.WhyNot() == producer::Refusal::kOtherWriter;
        if (otherWriter)
            shm.runtimeState.injectProducerCaptureLockDrops.fetch_add(1, std::memory_order_relaxed);
        result.outcome = otherWriter ? Outcome::kOtherWriter : Outcome::kNotTheSource;
        return result;
    }
    if (frame.expectedAttachment != 0 && turn.Attachment() != frame.expectedAttachment) {
        result.outcome = Outcome::kNotTheSource;
        return result;
    }
    const bool pixelsInSharedMemory = frame.textureIndex >= 100;
    if (!pixelsInSharedMemory && !shm.TransportInPlace(pid, frame.transportGeneration)) {
        result.outcome = Outcome::kTransportReplaced;
        return result;
    }
    if (transport)
        turn.WriteTransport(*transport);
    result.index = ring.writeIndex.load(std::memory_order_acquire);
    result.depth = result.index - ring.readIndex.load(std::memory_order_acquire);
    if (result.depth >= static_cast<uint32_t>(FRAME_RING_SIZE)) {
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
    slot.sourceAttachment = turn.Attachment();
    slot.captureFlags = (frame.metadata ? frame.metadata->captureFlags : 0u) | frame.color.flag;
    slot.monitor = frame.color.monitor;
    slot.displayTimingGeneration = frame.metadata ? frame.metadata->displayTimingGeneration : 0;
    slot.transportGeneration = frame.transportGeneration;
    slot.geometry = frame.geometry;
    std::atomic_thread_fence(std::memory_order_release);
    slot.valid.store(1, std::memory_order_release);
    ring.writeIndex.store(result.index + 1, std::memory_order_release);
    return result;
}

}  // namespace ce::frame_ring

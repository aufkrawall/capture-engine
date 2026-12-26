#pragma once

#include "common/ipc/shared_defs.h"
#include "hook/capture/shared_capture.h"

#include <optional>

namespace ce::dx12_frame_publication {

// A finished copy with everything that belongs to it. Some copies wait before media learns of them - for CE's overlay to
// be drawn onto them, or for the Present that shows them - while the game goes on and may switch HDR meanwhile.
struct CopiedFrame {
    SharedFrameDescriptor desc{};
    uint32_t transportGeneration = 0;
    uint32_t presentedColor = SHARED_FRAME_CAPTURE_NONE;  // PresentedColorCaptureFlag() when it was copied
    UINT bbIdx = 0;                                       // for the log only
};

struct RingEntry {
    const FrameSlot* slot = nullptr;
    uint32_t index = 0;
    uint32_t depth = 0;     // entries media had not released before this one
    bool wasEmpty = false;  // media waits for the signal
};

// Writes `frame` as the ring's next entry; the ring has one producer. Nothing when the ring is full.
inline std::optional<RingEntry> WriteRingEntry(SharedMemoryLayout& shm, const CopiedFrame& frame, int64_t timestampQpc,
                                               const FrameCaptureMetadata* metadata) {
    FrameRingBuffer& ring = shm.frameRing;
    const uint32_t write = ring.writeIndex.load(std::memory_order_acquire);
    const uint32_t depth = write - ring.readIndex.load(std::memory_order_acquire);
    if (depth >= static_cast<uint32_t>(FRAME_RING_SIZE)) {
        ring.droppedFrames.fetch_add(1, std::memory_order_relaxed);
        shm.runtimeState.injectProducerMetadataFullDrops.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    const bool wasEmpty = write == ring.ingestIndex.load(std::memory_order_acquire);
    FrameSlot& slot = ring.slots[write % FRAME_RING_SIZE];
    slot.fenceValue = frame.desc.fenceValue;
    slot.timestamp = timestampQpc;
    slot.displayTimingSequence = metadata ? metadata->displayTimingSequence : 0;
    slot.frameIndex = frame.desc.frameNumber;
    slot.textureIndex = frame.desc.textureIndex;
    slot.sourcePid = GetCurrentProcessId();
    slot.captureFlags = (metadata ? metadata->captureFlags : 0u) | frame.presentedColor;
    slot.displayTimingGeneration = metadata ? metadata->displayTimingGeneration : 0;
    slot.transportGeneration = frame.transportGeneration;
    std::atomic_thread_fence(std::memory_order_release);
    slot.valid.store(1, std::memory_order_release);
    ring.writeIndex.store(write + 1, std::memory_order_release);
    return RingEntry{&slot, write, depth, wasEmpty};
}

}  // namespace ce::dx12_frame_publication

#pragma once

#include "common/capture/frame_ring_publication.h"
#include "common/ipc/shared_defs.h"
#include "hook/capture/shared_capture.h"

namespace ce::dx12_frame_publication {

// A finished copy with everything that belongs to it. Some copies wait before media learns of them - for CE's overlay to
// be drawn onto them, or for the Present that shows them - while the game goes on and may switch HDR meanwhile.
struct CopiedFrame {
    SharedFrameDescriptor desc{};
    uint32_t transportGeneration = 0;
    FrameColorStamp color;  // when it was copied
    UINT bbIdx = 0;         // for the log only
    LUID adapter{};         // of the device that made the textures
    uint32_t sourceAttachment = 0;  // attachment generation when copied, enforced on deferred publish
};

// Writes `frame` as the ring's next entry, along with the handles of the textures it is one of: a replacement host starts
// with none.
inline ce::frame_ring::Publication WriteRingEntry(SharedMemoryLayout& shm, const CopiedFrame& frame,
                                                  int64_t timestampQpc, const FrameCaptureMetadata* metadata,
                                                  ce::producer::Transport transport) {
    ce::frame_ring::Frame entry;
    entry.timestampQpc = timestampQpc;
    entry.fenceValue = frame.desc.fenceValue;
    entry.textureIndex = frame.desc.textureIndex;
    entry.transportGeneration = frame.transportGeneration;
    entry.geometry = {frame.desc.width, frame.desc.height, static_cast<uint32_t>(frame.desc.format),
                      static_cast<int32_t>(frame.adapter.LowPart), static_cast<int32_t>(frame.adapter.HighPart)};
    entry.color = frame.color;
    entry.metadata = metadata;
    entry.frameNumber = frame.desc.frameNumber;
    entry.expectedAttachment = frame.sourceAttachment;
    transport.geometry = entry.geometry;
    return ce::frame_ring::Publish(shm, GetCurrentProcessId(), entry, &transport);
}

}  // namespace ce::dx12_frame_publication

#pragma once

#include <cstdint>
#include "common/capture/cursor_capture_state.h"

namespace ce::media {

// How far an inject recording is prepared before its first frame (MediaEngine_PrepareInjectVideo).
enum class InjectVideoPreparation : uint32_t {
    Failed = 0,
    // Encoder and shaders are ready. The output waits for a frame that can be read: it takes over size and colours of the
    // frame that opens it, for good.
    AwaitingFrame = 1,
    Prepared = 2,
};

}  // namespace ce::media

// Structured descriptor for submitting a video frame to MediaEngine (inject mode).
struct VideoFrameSubmissionDesc {
    uint64_t textureHandle = 0;
    uint64_t fenceHandle = 0;
    uint64_t fenceValue = 0;
    int64_t timestamp = 0;  // source timestamp in QPC ticks
    int32_t luidLow = 0;
    int32_t luidHigh = 0;
    uint32_t sourcePid = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    bool isHDR = false;
    bool isShmem = false;
    int shmemSlot = 0;
    const ce::cursor::CaptureState* cursorState = nullptr;  // borrowed for this submission only
    // CFR frame zero: the instant it was selected for (the live grid's anchor, cfr_startup.h). 0 for every other frame.
    int64_t startSelectionQpc = 0;
    // Where the game shows the picture on the desktop.
    int32_t captureLeft = 0;
    int32_t captureTop = 0;
};

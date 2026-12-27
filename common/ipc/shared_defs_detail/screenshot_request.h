#pragma once

#include <cstring>

#include "capture_state.h"

// How a screenshot request ends without its picture. Three can end one at any time: the controller that made it (its wait
// is over), the hook that finds the game replaced (cancel), and the one that finds the game gone (withdraw).
//
// Whoever exchanges screenshotRequestId from the request to 0 has ended it and alone writes what follows. The status leaves
// Pending, Writing or Cancelling last, and nobody posts another request before that. An id read earlier proves nothing: the
// controller can have reset the request and posted the next one since.

inline bool CaptureState::ScreenshotRequestInProgress() const {
    switch (static_cast<ScreenshotRequestStatus>(screenshotStatus.load(std::memory_order_acquire))) {
        case ScreenshotRequestStatus::Pending:
        case ScreenshotRequestStatus::Writing:
        case ScreenshotRequestStatus::Cancelling:
            return true;
        default:
            return false;
    }
}

inline bool CaptureState::TakeBackScreenshotRequest(uint64_t requestId) {
    return requestId != 0 && screenshotRequestId.compare_exchange_strong(requestId, 0, std::memory_order_acq_rel);
}

inline void CaptureState::ClearTakenScreenshotRequest() {
    screenshotCompletedRequestId.store(0, std::memory_order_release);
    screenshotError.store(0, std::memory_order_relaxed);
    screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None), std::memory_order_relaxed);
    std::memset(screenshotPath, 0, sizeof(screenshotPath));
    std::memset(screenshotCompletionEventName, 0, sizeof(screenshotCompletionEventName));
    screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Idle), std::memory_order_release);
}

inline uint64_t CaptureState::BeginScreenshotCancellation(uint32_t activePid, uint32_t activeAttachment) {
    uint64_t request = screenshotRequestId.load(std::memory_order_acquire);
    if (request == 0)
        return 0;
    const uint32_t target = screenshotTargetPid.load(std::memory_order_acquire);
    const uint32_t targetAttachment = screenshotTargetAttachment.load(std::memory_order_acquire);
    if (target != 0 && target == activePid && (targetAttachment == 0 || targetAttachment == activeAttachment))
        return 0;
    // The status settles it with the hook, which may be about to answer; the id with the controller.
    uint32_t pending = static_cast<uint32_t>(ScreenshotRequestStatus::Pending);
    uint32_t cancelling = static_cast<uint32_t>(ScreenshotRequestStatus::Cancelling);
    if (!screenshotStatus.compare_exchange_strong(pending, cancelling, std::memory_order_acq_rel))
        return 0;
    if (TakeBackScreenshotRequest(request))
        return request;
    // It ended meanwhile. The status is either about to be overwritten by the one who ended it, or a newer request's.
    screenshotStatus.compare_exchange_strong(cancelling, static_cast<uint32_t>(ScreenshotRequestStatus::Pending),
                                             std::memory_order_acq_rel);
    return 0;
}

inline void CaptureState::FinishScreenshotCancellation(uint64_t requestId, char* eventNameOut, size_t eventNameCap) {
    if (requestId == 0)
        return;
    if (eventNameOut && eventNameCap > 0) {
        std::strncpy(eventNameOut, screenshotCompletionEventName, eventNameCap - 1);
        eventNameOut[eventNameCap - 1] = '\0';
    }
    screenshotError.store(1223u, std::memory_order_relaxed);  // ERROR_CANCELLED
    screenshotPayloadKind.store(static_cast<uint32_t>(ScreenshotPayloadKind::None), std::memory_order_relaxed);
    screenshotCompletedRequestId.store(requestId, std::memory_order_release);
    screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Failed), std::memory_order_release);
}

inline bool CaptureState::CancelPendingScreenshotIfNotFor(uint32_t activePid, uint32_t activeAttachment,
                                                          char* eventNameOut, size_t eventNameCap) {
    const uint64_t request = BeginScreenshotCancellation(activePid, activeAttachment);
    FinishScreenshotCancellation(request, eventNameOut, eventNameCap);
    return request != 0;
}

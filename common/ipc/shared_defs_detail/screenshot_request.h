#pragma once

#include <cstring>

#include "capture_state.h"

// The screenshot request between the controller, the hooks that answer it, and those that cancel or withdraw it.
//
// Its number, status and result are one 64-bit value, and every step is one exchange of the value it expects for the next.
// So exactly one of several that end a request does, there is no moment in which it has half ended, and one that was held up
// cannot touch a request posted since. As separate fields, each of them checked the number and then wrote the others.
//
// Several capture paths of a game can see one request. The claim makes it one path's: only that one finishes it, and the
// others can refuse it only while nobody has claimed it.
//
// Path, event name and target are written while no request is in place. Read them before the exchange that depends on them:
// if it succeeds, they were this request's.
namespace ce::screenshot_request {

// number << 40 | payload << 36 | status << 32 | error
inline constexpr uint64_t kMaxId = 0xFFFFFF;  // of one controller; it counts from 1

// A larger one would be packed as another request's.
inline constexpr bool IsId(uint64_t id) {
    return id != 0 && id <= kMaxId;
}

static_assert(static_cast<uint32_t>(ScreenshotRequestStatus::Failed) <= 0xF &&
              static_cast<uint32_t>(ScreenshotPayloadKind::RawV2) <= 0xF);

inline constexpr uint64_t Pack(const ScreenshotRequestState& state) {
    return (state.id << 40) | (static_cast<uint64_t>(state.payload) << 36) |
           (static_cast<uint64_t>(state.status) << 32) | state.error;
}

inline constexpr uint64_t Unfinished(uint64_t id, ScreenshotRequestStatus status) {
    return Pack({id, status, ScreenshotPayloadKind::None, 0});
}

inline constexpr ScreenshotRequestState Unpack(uint64_t value) {
    ScreenshotRequestState state;
    state.id = value >> 40;
    state.payload = static_cast<ScreenshotPayloadKind>((value >> 36) & 0xF);
    state.status = static_cast<ScreenshotRequestStatus>((value >> 32) & 0xF);
    state.error = static_cast<uint32_t>(value);
    return state;
}

inline void CopyText(char* out, size_t capacity, const char* text) {
    if (!out || capacity == 0)
        return;
    std::strncpy(out, text, capacity - 1);
    out[capacity - 1] = '\0';
}

}  // namespace ce::screenshot_request

inline ScreenshotRequestState CaptureState::ScreenshotRequest() const {
    return ce::screenshot_request::Unpack(screenshotRequest.load(std::memory_order_acquire));
}

inline bool CaptureState::PostScreenshotRequest(uint64_t requestId, uint32_t targetPid, std::string_view path,
                                                std::string_view completionEvent, uint32_t targetAttachment) {
    if (!ce::screenshot_request::IsId(requestId) || targetPid == 0 ||
        path.size() >= sizeof(screenshotPath) || completionEvent.size() >= sizeof(screenshotCompletionEventName)) {
        return false;
    }
    screenshotRequest.exchange(0, std::memory_order_seq_cst);
    std::memset(screenshotPath, 0, sizeof(screenshotPath));
    std::memcpy(screenshotPath, path.data(), path.size());
    std::memset(screenshotCompletionEventName, 0, sizeof(screenshotCompletionEventName));
    std::memcpy(screenshotCompletionEventName, completionEvent.data(), completionEvent.size());
    screenshotTargetPid.store(targetPid, std::memory_order_relaxed);
    screenshotTargetAttachment.store(targetAttachment, std::memory_order_relaxed);
    screenshotRequest.store(ce::screenshot_request::Unfinished(requestId, ScreenshotRequestStatus::Pending),
                            std::memory_order_release);
    return true;
}

inline uint64_t CaptureState::ScreenshotRequestFor(uint32_t pid, uint32_t currentSourceAttachment) const {
    const ScreenshotRequestState request = ScreenshotRequest();
    const uint32_t target = screenshotTargetPid.load(std::memory_order_acquire);
    const uint32_t targetAttachment = screenshotTargetAttachment.load(std::memory_order_acquire);
    if (request.status != ScreenshotRequestStatus::Pending || pid == 0 || target == 0)
        return 0;
    if (targetAttachment != 0 && currentSourceAttachment != 0 && targetAttachment != currentSourceAttachment)
        return 0;
    return pid == target || IsVulkanRendererForClient(pid, target) ? request.id : 0;
}

inline bool CaptureState::ClaimScreenshotRequest(uint32_t pid, uint64_t requestId, uint32_t currentSourceAttachment) {
    if (requestId == 0 || ScreenshotRequestFor(pid, currentSourceAttachment) != requestId)
        return false;
    uint64_t pending = ce::screenshot_request::Unfinished(requestId, ScreenshotRequestStatus::Pending);
    return screenshotRequest.compare_exchange_strong(
        pending, ce::screenshot_request::Unfinished(requestId, ScreenshotRequestStatus::Writing),
        std::memory_order_acq_rel);
}

inline bool CaptureState::FinishScreenshotRequest(uint64_t requestId, ScreenshotRequestStatus status, uint32_t error,
                                                  ScreenshotPayloadKind payload) {
    uint64_t claimed = ce::screenshot_request::Unfinished(requestId, ScreenshotRequestStatus::Writing);
    return ce::screenshot_request::IsId(requestId) &&
           screenshotRequest.compare_exchange_strong(
               claimed, ce::screenshot_request::Pack({requestId, status, payload, error}), std::memory_order_acq_rel);
}

inline bool CaptureState::RefuseScreenshotRequest(uint64_t requestId, ScreenshotRequestStatus status, uint32_t error) {
    uint64_t pending = ce::screenshot_request::Unfinished(requestId, ScreenshotRequestStatus::Pending);
    return ce::screenshot_request::IsId(requestId) &&
           screenshotRequest.compare_exchange_strong(
               pending, ce::screenshot_request::Pack({requestId, status, ScreenshotPayloadKind::None, error}),
               std::memory_order_acq_rel);
}

inline ScreenshotRequestState CaptureState::TakeScreenshotResult(uint64_t requestId) {
    uint64_t before = screenshotRequest.load(std::memory_order_acquire);
    for (;;) {
        const ScreenshotRequestState state = ce::screenshot_request::Unpack(before);
        if (requestId == 0 || state.id != requestId)
            return {};
        if (screenshotRequest.compare_exchange_weak(before, 0, std::memory_order_acq_rel))
            return state;
    }
}

inline void CaptureState::DropScreenshotRequest() {
    screenshotRequest.store(0, std::memory_order_release);
}

inline bool CaptureState::CancelPendingScreenshotIfNotFor(uint32_t activePid, uint32_t activeAttachment,
                                                          char* eventNameOut, size_t eventNameCap) {
    uint64_t pending = screenshotRequest.load(std::memory_order_acquire);
    ScreenshotRequestState state = ce::screenshot_request::Unpack(pending);
    if (state.status != ScreenshotRequestStatus::Pending)
        return false;
    const uint32_t target = screenshotTargetPid.load(std::memory_order_acquire);
    const uint32_t targetAttachment = screenshotTargetAttachment.load(std::memory_order_acquire);
    if (target != 0 && target == activePid && (targetAttachment == 0 || targetAttachment == activeAttachment))
        return false;
    char event[sizeof(screenshotCompletionEventName)]{};
    std::memcpy(event, screenshotCompletionEventName, sizeof(event) - 1);
    state.status = ScreenshotRequestStatus::Failed;
    state.error = 1223u;  // ERROR_CANCELLED
    if (!screenshotRequest.compare_exchange_strong(pending, ce::screenshot_request::Pack(state),
                                                   std::memory_order_acq_rel))
        return false;
    ce::screenshot_request::CopyText(eventNameOut, eventNameCap, event);
    return true;
}

inline void CaptureState::WithdrawScreenshotRequestOf(uint32_t pid, char* eventNameOut, size_t eventNameCap) {
    uint64_t before = screenshotRequest.load(std::memory_order_acquire);
    for (;;) {
        const ScreenshotRequestState state = ce::screenshot_request::Unpack(before);
        if (pid == 0 || state.id == 0 || screenshotTargetPid.load(std::memory_order_acquire) != pid)
            return;
        char event[sizeof(screenshotCompletionEventName)]{};
        std::memcpy(event, screenshotCompletionEventName, sizeof(event) - 1);
        // A finished one is exchanged for itself: that shows that the name belongs to it.
        if (screenshotRequest.compare_exchange_weak(before, state.InProgress() ? 0 : before,
                                                    std::memory_order_acq_rel)) {
            ce::screenshot_request::CopyText(eventNameOut, eventNameCap, event);
            return;
        }
    }
}

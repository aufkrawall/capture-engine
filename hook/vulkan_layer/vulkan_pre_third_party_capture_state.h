#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

// The two fixed-capacity tables the pre-third-party capture keeps: what each
// (swapchain, image) pair has already accumulated for this frame, and which
// swapchain image a given submit is drawing into.
//
// Both are pure bookkeeping - no driver call, no allocation, no shared memory -
// so they live here and `tests/test_vulkan_pre_third_party_capture.cpp` drives
// them directly. `vulkan_pre_third_party_capture.h` re-exports them to the layer.

namespace ce::vulkan_pre_third_party {

// Every table below is fixed-capacity: the interception points run on the
// submit and command-recording paths of every Vulkan application, so nothing
// here allocates and nothing grows without bound.
inline constexpr uint32_t kMaxTrackedSwapchains = 8;
inline constexpr uint32_t kMaxSwapchainImages = 16;
inline constexpr uint32_t kMaxTrackedImageViews = 128;
inline constexpr uint32_t kMaxTrackedFramebuffers = 64;
inline constexpr uint32_t kMaxTrackedCommandBuffers = 64;
inline constexpr uint32_t kMaxPendingAcquires = 8;
inline constexpr uint32_t kMaxFrameStates = 24;

struct SwapchainImageTarget {
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    uint32_t imageIndex = 0;
    bool resolved = false;
};

// What a tracker notification costs while nothing can be captured.
enum class TrackerNotification : uint8_t {
    // Swapchain, image view and framebuffer creation. These run at swapchain init
    // and on every resize, never per frame, and the objects a recording resolves
    // against are created long before that recording starts - so waiting for
    // demand to be active would lose the whole object graph the first frame of a
    // recording needs. Always recorded.
    kObjectCreated = 0,
    // Acquire, render-target binding and command-buffer lifetime. These sit on
    // per-frame paths, so they are skipped while no exclusion is configured.
    kPerFrame = 1,
};

constexpr bool RecordsTrackerNotification(TrackerNotification kind, bool exclusionConfigured) {
    return kind == TrackerNotification::kObjectCreated || exclusionConfigured;
}

// ---------------------------------------------------------------------------
// Per-(swapchain, image) frame state
// ---------------------------------------------------------------------------

class FrameStateRegistry {
public:
    // The state for `(swapchain, imageIndex)`, created empty on first use. Null
    // only when the table is saturated with other swapchains.
    ce::third_party_capture::FrameCaptureState* ForImage(VkSwapchainKHR swapchain, uint32_t imageIndex);

    // The accumulated state without creating or consuming anything, or null
    // when that image has no entry.
    const ce::third_party_capture::FrameCaptureState* Peek(VkSwapchainKHR swapchain, uint32_t imageIndex) const;

    // Hands the accumulated state to the present site and drops the entry, so
    // the next frame of that image starts from a clean slate.
    ce::third_party_capture::FrameCaptureState TakeForPresent(VkSwapchainKHR swapchain, uint32_t imageIndex);

    void ForgetSwapchain(VkSwapchainKHR swapchain);
    void Clear();

    uint32_t TrackedCount() const;

private:
    struct Entry {
        bool used = false;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        uint32_t imageIndex = 0;
        ce::third_party_capture::FrameCaptureState state = {};
    };

    Entry* Find(VkSwapchainKHR swapchain, uint32_t imageIndex);
    Entry* Insert(VkSwapchainKHR swapchain, uint32_t imageIndex);

    Entry entries_[kMaxFrameStates] = {};
};

// ---------------------------------------------------------------------------
// Swapchain image targets
// ---------------------------------------------------------------------------

// Resolution has two sources. A submitted command buffer whose render pass or
// dynamic rendering was bound to a view of a tracked swapchain image names the
// image exactly. Without that, the FIFO of acquired-but-not-yet-presented
// images names it too: the application acquires images in order and presents
// them in the same order, so the HEAD of that FIFO - the oldest acquired image
// still in flight - is the one the present this submit precedes hands to the
// WSI, and therefore the one the third-party overlay is about to draw into. The
// fallback is only trusted while exactly ONE swapchain of that device holds an
// acquisition: a second tracked swapchain with nothing in flight is a window the
// overlay cannot be drawing into, and refusing on it would hide the answer on
// every process that owns more than one swapchain.
class TargetTracker {
public:
    void NoteSwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkImage* images, uint32_t imageCount);
    void ForgetSwapchain(VkSwapchainKHR swapchain);
    void ForgetDevice(VkDevice device);
    void Clear();

    void NoteAcquired(VkSwapchainKHR swapchain, uint32_t imageIndex);
    void NotePresented(VkSwapchainKHR swapchain, uint32_t imageIndex);

    void NoteImageViewCreated(VkImageView view, VkImage image);
    void NoteImageViewDestroyed(VkImageView view);
    void NoteFramebufferCreated(VkFramebuffer framebuffer, const VkImageView* views, uint32_t viewCount);
    void NoteFramebufferDestroyed(VkFramebuffer framebuffer);

    void NoteRenderTargetBound(VkCommandBuffer commandBuffer, VkFramebuffer framebuffer);
    void NoteRenderTargetBoundToViews(VkCommandBuffer commandBuffer, const VkImageView* views, uint32_t viewCount);
    void NoteCommandBufferReset(VkCommandBuffer commandBuffer);
    void NoteCommandBuffersFreed(const VkCommandBuffer* commandBuffers, uint32_t count);

    // From the submitted command buffers, then the acquire FIFO.
    SwapchainImageTarget ResolveSubmitTarget(VkDevice device, const VkCommandBuffer* commandBuffers,
                                             uint32_t commandBufferCount) const;
    bool ResolveFromCommandBuffers(const VkCommandBuffer* commandBuffers, uint32_t count,
                                   SwapchainImageTarget* out) const;
    bool ResolveFromAcquireFifo(VkDevice device, SwapchainImageTarget* out) const;

    uint32_t SwapchainCountForDevice(VkDevice device) const;
    // The swapchains `device` still tracks, so a teardown drops the frame states
    // derived from them and leaves another live device's alone.
    uint32_t CollectSwapchainsForDevice(VkDevice device, VkSwapchainKHR* out, uint32_t capacity) const;
    bool FindImageTarget(VkImage image, SwapchainImageTarget* out) const;
    uint32_t PendingAcquireCount(VkSwapchainKHR swapchain) const;
    // Sum over every tracked swapchain. The present site reads it as one relaxed
    // atomic load to decide whether it has to take the state lock at all.
    uint32_t TotalPendingAcquires() const;

private:
    struct SwapchainRecord {
        bool used = false;
        VkDevice device = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        uint32_t imageCount = 0;
        uint32_t imageSlots = 0;
        VkImage images[kMaxSwapchainImages] = {};
        // Acquired-but-not-yet-presented images, oldest at the head.
        uint32_t pending[kMaxPendingAcquires] = {};
        uint32_t pendingCount = 0;
    };

    struct ImageViewRecord {
        bool used = false;
        VkImageView view = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
    };

    struct FramebufferRecord {
        bool used = false;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
    };

    struct CommandBufferRecord {
        bool used = false;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        bool bound = false;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        uint32_t imageIndex = 0;
    };

    SwapchainRecord* FindSwapchain(VkSwapchainKHR swapchain);
    const SwapchainRecord* FindSwapchain(VkSwapchainKHR swapchain) const;
    SwapchainRecord* FindOrInsertSwapchain(VkDevice device, VkSwapchainKHR swapchain);
    void RemovePending(SwapchainRecord& record, uint32_t imageIndex);

    ImageViewRecord* FindImageView(VkImageView view);
    FramebufferRecord* FindFramebuffer(VkFramebuffer framebuffer);
    CommandBufferRecord* FindCommandBuffer(VkCommandBuffer commandBuffer);
    CommandBufferRecord* FindOrInsertCommandBuffer(VkCommandBuffer commandBuffer);
    void BindCommandBufferToImage(VkCommandBuffer commandBuffer, VkImage image);

    SwapchainRecord swapchains_[kMaxTrackedSwapchains] = {};
    ImageViewRecord imageViews_[kMaxTrackedImageViews] = {};
    FramebufferRecord framebuffers_[kMaxTrackedFramebuffers] = {};
    CommandBufferRecord commandBuffers_[kMaxTrackedCommandBuffers] = {};
};

// ---------------------------------------------------------------------------
// FrameStateRegistry
// ---------------------------------------------------------------------------

inline FrameStateRegistry::Entry* FrameStateRegistry::Find(VkSwapchainKHR swapchain, uint32_t imageIndex) {
    for (auto& entry : entries_) {
        if (entry.used && entry.swapchain == swapchain && entry.imageIndex == imageIndex)
            return &entry;
    }
    return nullptr;
}

inline FrameStateRegistry::Entry* FrameStateRegistry::Insert(VkSwapchainKHR swapchain, uint32_t imageIndex) {
    for (auto& entry : entries_) {
        if (!entry.used) {
            entry.used = true;
            entry.swapchain = swapchain;
            entry.imageIndex = imageIndex;
            entry.state.Reset();
            return &entry;
        }
    }
    // Saturated: replace the first entry of the swapchain that asked. A frame
    // state only lives from the overlay's submit to that frame's present, so
    // the entry being replaced cannot be one a live frame still needs.
    for (auto& entry : entries_) {
        if (entry.swapchain == swapchain) {
            entry.imageIndex = imageIndex;
            entry.state.Reset();
            return &entry;
        }
    }
    return nullptr;
}

inline ce::third_party_capture::FrameCaptureState* FrameStateRegistry::ForImage(VkSwapchainKHR swapchain,
                                                                                uint32_t imageIndex) {
    Entry* entry = Find(swapchain, imageIndex);
    if (!entry)
        entry = Insert(swapchain, imageIndex);
    return entry ? &entry->state : nullptr;
}

inline const ce::third_party_capture::FrameCaptureState* FrameStateRegistry::Peek(VkSwapchainKHR swapchain,
                                                                                 uint32_t imageIndex) const {
    for (const auto& entry : entries_) {
        if (entry.used && entry.swapchain == swapchain && entry.imageIndex == imageIndex)
            return &entry.state;
    }
    return nullptr;
}

inline ce::third_party_capture::FrameCaptureState FrameStateRegistry::TakeForPresent(VkSwapchainKHR swapchain,
                                                                                     uint32_t imageIndex) {
    ce::third_party_capture::FrameCaptureState state{};
    Entry* entry = Find(swapchain, imageIndex);
    if (!entry)
        return state;
    state = entry->state;
    entry->used = false;
    entry->swapchain = VK_NULL_HANDLE;
    entry->imageIndex = 0;
    entry->state.Reset();
    return state;
}

inline void FrameStateRegistry::ForgetSwapchain(VkSwapchainKHR swapchain) {
    for (auto& entry : entries_) {
        if (entry.used && entry.swapchain == swapchain) {
            entry.used = false;
            entry.swapchain = VK_NULL_HANDLE;
            entry.imageIndex = 0;
            entry.state.Reset();
        }
    }
}

inline void FrameStateRegistry::Clear() {
    for (auto& entry : entries_) {
        entry = Entry{};
    }
}

inline uint32_t FrameStateRegistry::TrackedCount() const {
    uint32_t count = 0;
    for (const auto& entry : entries_) {
        if (entry.used)
            ++count;
    }
    return count;
}

// ---------------------------------------------------------------------------
// TargetTracker
// ---------------------------------------------------------------------------

inline TargetTracker::SwapchainRecord* TargetTracker::FindSwapchain(VkSwapchainKHR swapchain) {
    for (auto& record : swapchains_) {
        if (record.used && record.swapchain == swapchain)
            return &record;
    }
    return nullptr;
}

inline const TargetTracker::SwapchainRecord* TargetTracker::FindSwapchain(VkSwapchainKHR swapchain) const {
    for (const auto& record : swapchains_) {
        if (record.used && record.swapchain == swapchain)
            return &record;
    }
    return nullptr;
}

inline TargetTracker::SwapchainRecord* TargetTracker::FindOrInsertSwapchain(VkDevice device,
                                                                            VkSwapchainKHR swapchain) {
    if (SwapchainRecord* existing = FindSwapchain(swapchain))
        return existing;
    for (auto& record : swapchains_) {
        if (!record.used) {
            record = SwapchainRecord{};
            record.used = true;
            record.device = device;
            record.swapchain = swapchain;
            return &record;
        }
    }
    return nullptr;
}

inline TargetTracker::ImageViewRecord* TargetTracker::FindImageView(VkImageView view) {
    for (auto& record : imageViews_) {
        if (record.used && record.view == view)
            return &record;
    }
    return nullptr;
}

inline TargetTracker::FramebufferRecord* TargetTracker::FindFramebuffer(VkFramebuffer framebuffer) {
    for (auto& record : framebuffers_) {
        if (record.used && record.framebuffer == framebuffer)
            return &record;
    }
    return nullptr;
}

inline TargetTracker::CommandBufferRecord* TargetTracker::FindCommandBuffer(VkCommandBuffer commandBuffer) {
    for (auto& record : commandBuffers_) {
        if (record.used && record.commandBuffer == commandBuffer)
            return &record;
    }
    return nullptr;
}

inline TargetTracker::CommandBufferRecord* TargetTracker::FindOrInsertCommandBuffer(VkCommandBuffer commandBuffer) {
    if (CommandBufferRecord* existing = FindCommandBuffer(commandBuffer))
        return existing;
    for (auto& record : commandBuffers_) {
        if (!record.used) {
            record = CommandBufferRecord{};
            record.used = true;
            record.commandBuffer = commandBuffer;
            return &record;
        }
    }
    return nullptr;
}

inline void TargetTracker::NoteSwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkImage* images,
                                         uint32_t imageCount) {
    if (swapchain == VK_NULL_HANDLE)
        return;
    SwapchainRecord* record = FindSwapchain(swapchain);
    if (!record) {
        record = FindOrInsertSwapchain(device, swapchain);
        if (!record)
            return;
    }
    record->device = device;
    record->imageCount = imageCount;
    record->imageSlots = (std::min)(imageCount, kMaxSwapchainImages);
    for (uint32_t i = 0; i < record->imageSlots; ++i)
        record->images[i] = images ? images[i] : VK_NULL_HANDLE;
    for (uint32_t i = record->imageSlots; i < kMaxSwapchainImages; ++i)
        record->images[i] = VK_NULL_HANDLE;
    record->pendingCount = 0;
}

inline void TargetTracker::ForgetSwapchain(VkSwapchainKHR swapchain) {
    for (auto& record : swapchains_) {
        if (!record.used || record.swapchain != swapchain)
            continue;
        // The views and framebuffers built over these images die with them. Left
        // behind they would outlive the handles they name, and the driver recycles
        // a freed handle value into the next swapchain's view.
        VkImage doomed[kMaxSwapchainImages] = {};
        for (uint32_t i = 0; i < kMaxSwapchainImages; ++i)
            doomed[i] = record.images[i];
        for (auto& view : imageViews_) {
            for (uint32_t i = 0; i < kMaxSwapchainImages; ++i) {
                if (view.used && doomed[i] != VK_NULL_HANDLE && view.image == doomed[i])
                    view = ImageViewRecord{};
            }
        }
        for (auto& framebuffer : framebuffers_) {
            for (uint32_t i = 0; i < kMaxSwapchainImages; ++i) {
                if (framebuffer.used && doomed[i] != VK_NULL_HANDLE && framebuffer.image == doomed[i])
                    framebuffer = FramebufferRecord{};
            }
        }
        record = SwapchainRecord{};
    }
    for (auto& record : commandBuffers_) {
        if (record.used && record.swapchain == swapchain)
            record.bound = false;
    }
}

inline void TargetTracker::ForgetDevice(VkDevice device) {
    for (auto& record : swapchains_) {
        if (record.used && record.device == device)
            record = SwapchainRecord{};
    }
    // Views, framebuffers and command buffers carry no device: they are cleared
    // wholesale, which is the safe direction - a cleared view resolves nothing and
    // the submit then falls back to the acquire FIFO instead of naming an image of
    // a device that is gone.
    for (auto& record : commandBuffers_) {
        record.bound = false;
        record.used = false;
        record.commandBuffer = VK_NULL_HANDLE;
    }
    for (auto& record : imageViews_)
        record = ImageViewRecord{};
    for (auto& record : framebuffers_)
        record = FramebufferRecord{};
}

inline void TargetTracker::Clear() {
    for (auto& record : swapchains_)
        record = SwapchainRecord{};
    for (auto& record : imageViews_)
        record = ImageViewRecord{};
    for (auto& record : framebuffers_)
        record = FramebufferRecord{};
    for (auto& record : commandBuffers_)
        record = CommandBufferRecord{};
}

inline void TargetTracker::RemovePending(SwapchainRecord& record, uint32_t imageIndex) {
    for (uint32_t i = 0; i < record.pendingCount; ++i) {
        if (record.pending[i] != imageIndex)
            continue;
        for (uint32_t move = i + 1; move < record.pendingCount; ++move)
            record.pending[move - 1] = record.pending[move];
        --record.pendingCount;
        return;
    }
}

inline void TargetTracker::NoteAcquired(VkSwapchainKHR swapchain, uint32_t imageIndex) {
    SwapchainRecord* record = FindSwapchain(swapchain);
    if (!record || imageIndex >= record->imageCount)
        return;
    for (uint32_t i = 0; i < record->pendingCount; ++i) {
        if (record->pending[i] == imageIndex)
            return;
    }
    if (record->pendingCount >= kMaxPendingAcquires) {
        // Overflow means the application acquired without presenting for longer
        // than the FIFO holds. Drop the oldest acquisition - the head - so the
        // newest one is never lost and the head stays the image that is presented
        // next.
        for (uint32_t move = 1; move < record->pendingCount; ++move)
            record->pending[move - 1] = record->pending[move];
        --record->pendingCount;
    }
    record->pending[record->pendingCount] = imageIndex;
    ++record->pendingCount;
}

inline void TargetTracker::NotePresented(VkSwapchainKHR swapchain, uint32_t imageIndex) {
    if (SwapchainRecord* record = FindSwapchain(swapchain))
        RemovePending(*record, imageIndex);
}

inline void TargetTracker::NoteImageViewCreated(VkImageView view, VkImage image) {
    if (view == VK_NULL_HANDLE || image == VK_NULL_HANDLE)
        return;
    // Only a view of a tracked swapchain image can name a render target, and the
    // table holds one slot per such view at most. An application's other views are
    // dropped here instead of filling the table and evicting a swapchain view.
    SwapchainImageTarget target;
    if (!FindImageTarget(image, &target))
        return;
    if (ImageViewRecord* existing = FindImageView(view)) {
        existing->image = image;
        return;
    }
    for (auto& record : imageViews_) {
        if (!record.used) {
            record.used = true;
            record.view = view;
            record.image = image;
            return;
        }
    }
}

inline void TargetTracker::NoteImageViewDestroyed(VkImageView view) {
    if (ImageViewRecord* record = FindImageView(view))
        *record = ImageViewRecord{};
}

inline void TargetTracker::NoteFramebufferCreated(VkFramebuffer framebuffer, const VkImageView* views,
                                                  uint32_t viewCount) {
    if (framebuffer == VK_NULL_HANDLE || !views)
        return;
    VkImage image = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < viewCount && image == VK_NULL_HANDLE; ++i) {
        if (const ImageViewRecord* record = FindImageView(views[i]))
            image = record->image;
    }
    if (image == VK_NULL_HANDLE) {
        if (FramebufferRecord* existing = FindFramebuffer(framebuffer))
            *existing = FramebufferRecord{};
        return;
    }
    if (FramebufferRecord* existing = FindFramebuffer(framebuffer)) {
        existing->image = image;
        return;
    }
    for (auto& record : framebuffers_) {
        if (!record.used) {
            record.used = true;
            record.framebuffer = framebuffer;
            record.image = image;
            return;
        }
    }
}

inline void TargetTracker::NoteFramebufferDestroyed(VkFramebuffer framebuffer) {
    if (FramebufferRecord* record = FindFramebuffer(framebuffer))
        *record = FramebufferRecord{};
}

inline void TargetTracker::BindCommandBufferToImage(VkCommandBuffer commandBuffer, VkImage image) {
    SwapchainImageTarget target;
    if (!FindImageTarget(image, &target))
        return;
    CommandBufferRecord* record = FindOrInsertCommandBuffer(commandBuffer);
    if (!record)
        return;
    record->bound = true;
    record->swapchain = target.swapchain;
    record->imageIndex = target.imageIndex;
}

inline void TargetTracker::NoteRenderTargetBound(VkCommandBuffer commandBuffer, VkFramebuffer framebuffer) {
    if (!commandBuffer || framebuffer == VK_NULL_HANDLE)
        return;
    const FramebufferRecord* record = FindFramebuffer(framebuffer);
    if (!record)
        return;
    BindCommandBufferToImage(commandBuffer, record->image);
}

inline void TargetTracker::NoteRenderTargetBoundToViews(VkCommandBuffer commandBuffer, const VkImageView* views,
                                                        uint32_t viewCount) {
    if (!commandBuffer || !views)
        return;
    for (uint32_t i = 0; i < viewCount; ++i) {
        const ImageViewRecord* record = FindImageView(views[i]);
        if (!record)
            continue;
        BindCommandBufferToImage(commandBuffer, record->image);
        return;
    }
}

inline void TargetTracker::NoteCommandBufferReset(VkCommandBuffer commandBuffer) {
    if (CommandBufferRecord* record = FindCommandBuffer(commandBuffer)) {
        record->bound = false;
        record->swapchain = VK_NULL_HANDLE;
        record->imageIndex = 0;
    }
}

inline void TargetTracker::NoteCommandBuffersFreed(const VkCommandBuffer* commandBuffers, uint32_t count) {
    if (!commandBuffers)
        return;
    for (uint32_t i = 0; i < count; ++i) {
        if (CommandBufferRecord* record = FindCommandBuffer(commandBuffers[i]))
            *record = CommandBufferRecord{};
    }
}

inline bool TargetTracker::FindImageTarget(VkImage image, SwapchainImageTarget* out) const {
    if (image == VK_NULL_HANDLE || !out)
        return false;
    for (const auto& record : swapchains_) {
        if (!record.used)
            continue;
        for (uint32_t i = 0; i < record.imageSlots; ++i) {
            if (record.images[i] != image)
                continue;
            out->swapchain = record.swapchain;
            out->imageIndex = i;
            out->resolved = true;
            return true;
        }
    }
    return false;
}

inline uint32_t TargetTracker::SwapchainCountForDevice(VkDevice device) const {
    uint32_t count = 0;
    for (const auto& record : swapchains_) {
        if (record.used && record.device == device)
            ++count;
    }
    return count;
}

inline uint32_t TargetTracker::CollectSwapchainsForDevice(VkDevice device, VkSwapchainKHR* out,
                                                          uint32_t capacity) const {
    if (!out)
        return 0;
    uint32_t count = 0;
    for (const auto& record : swapchains_) {
        if (!record.used || record.device != device)
            continue;
        if (count >= capacity)
            break;
        out[count++] = record.swapchain;
    }
    return count;
}

inline uint32_t TargetTracker::PendingAcquireCount(VkSwapchainKHR swapchain) const {
    const SwapchainRecord* record = FindSwapchain(swapchain);
    return record ? record->pendingCount : 0;
}

inline uint32_t TargetTracker::TotalPendingAcquires() const {
    uint32_t total = 0;
    for (const auto& record : swapchains_) {
        if (record.used)
            total += record.pendingCount;
    }
    return total;
}

inline bool TargetTracker::ResolveFromCommandBuffers(const VkCommandBuffer* commandBuffers, uint32_t count,
                                                     SwapchainImageTarget* out) const {
    if (!commandBuffers || !out)
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        for (const auto& record : commandBuffers_) {
            if (!record.used || !record.bound || record.commandBuffer != commandBuffers[i])
                continue;
            out->swapchain = record.swapchain;
            out->imageIndex = record.imageIndex;
            out->resolved = true;
            return true;
        }
    }
    return false;
}

inline bool TargetTracker::ResolveFromAcquireFifo(VkDevice device, SwapchainImageTarget* out) const {
    if (!out)
        return false;
    // Only unambiguous while exactly one swapchain on this device is holding an
    // acquired image. Two swapchains that both hold an acquisition name no
    // particular image, so the FIFO is refused; a swapchain with an empty FIFO
    // cannot be the one the overlay is drawing into, so it must not hide the
    // answer either.
    const SwapchainRecord* candidate = nullptr;
    for (const auto& record : swapchains_) {
        if (!record.used || record.device != device || record.pendingCount == 0)
            continue;
        if (candidate != nullptr)
            return false;
        candidate = &record;
    }
    if (!candidate)
        return false;
    // Images are presented in the order they were acquired, so the HEAD of the
    // FIFO - the oldest acquired image that has not been presented yet - is the
    // one the present this overlay submit precedes hands to the WSI, and the one
    // the overlay is drawing into. The newest acquisition would name a frame that
    // has not started rendering yet.
    out->swapchain = candidate->swapchain;
    out->imageIndex = candidate->pending[0];
    out->resolved = out->imageIndex < candidate->imageCount;
    return out->resolved;
}

inline SwapchainImageTarget TargetTracker::ResolveSubmitTarget(VkDevice device, const VkCommandBuffer* commandBuffers,
                                                               uint32_t commandBufferCount) const {
    SwapchainImageTarget target;
    if (ResolveFromCommandBuffers(commandBuffers, commandBufferCount, &target))
        return target;
    target = SwapchainImageTarget{};
    ResolveFromAcquireFifo(device, &target);
    return target;
}

// A device's teardown drops exactly the per-image states its own swapchains
// accumulated.
//
// A process can hold several devices, and wiping the whole table here took the
// surviving device's in-flight frames with it: their pre-overlay capture then
// looked like it had never run, so the present site copied the already-overlaid
// frame - the exact pollution this feature exists to prevent.
inline void ForgetDeviceFrameStates(TargetTracker& tracker, FrameStateRegistry& frameStates, VkDevice device) {
    VkSwapchainKHR doomed[kMaxTrackedSwapchains] = {};
    const uint32_t doomedCount = tracker.CollectSwapchainsForDevice(device, doomed, kMaxTrackedSwapchains);
    tracker.ForgetDevice(device);
    for (uint32_t i = 0; i < doomedCount; ++i)
        frameStates.ForgetSwapchain(doomed[i]);
}

}  // namespace ce::vulkan_pre_third_party

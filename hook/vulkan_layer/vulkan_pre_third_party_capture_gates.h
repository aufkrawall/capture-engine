#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "vulkan_pre_third_party_capture_state.h"

// The gate semaphores the pre-overlay capture signals: one binary semaphore per
// (device, swapchain, image), waited on by the third-party overlay's own submit
// in place of the waits the capture consumed.
//
// Bookkeeping only - creating and destroying the VkSemaphore objects is the
// submit unit's job - so `tests/test_vulkan_pre_third_party_capture.cpp` drives
// it without a driver.
//
// Every entry carries the device that owns its semaphores. A semaphore may only
// be destroyed on the device that created it, so tearing one device down must
// leave another device's gates alive and reusable.

namespace ce::vulkan_pre_third_party {

class GateSemaphoreTable {
public:
    struct Entry {
        VkDevice device = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        std::vector<VkSemaphore> semaphores;
    };

    // The entry of `(device, swapchain)`, or null. A swapchain handle belongs to
    // exactly one device, but the pair is what decides ownership: the same handle
    // value may be recycled by another device once this one is gone.
    Entry* Find(VkDevice device, VkSwapchainKHR swapchain);
    const Entry* Find(VkDevice device, VkSwapchainKHR swapchain) const;

    // Same, inserted empty when there is room. Null when the table is saturated
    // with other swapchains: the caller then forwards the submit untouched.
    Entry* FindOrInsert(VkDevice device, VkSwapchainKHR swapchain);

    // The gate for `imageIndex`, grown on demand. Null until the caller stores
    // one there.
    VkSemaphore Peek(VkDevice device, VkSwapchainKHR swapchain, uint32_t imageIndex) const;

    // Stores `semaphore` at `imageIndex` (growing the entry) unless a gate is
    // already there, and returns the gate the table now holds.
    VkSemaphore Publish(VkDevice device, VkSwapchainKHR swapchain, uint32_t imageIndex, VkSemaphore semaphore);

    // Hands back every entry of `device` and forgets them, leaving other devices'
    // entries untouched, so the caller can destroy their semaphores without
    // holding the table lock.
    void TakeDevice(VkDevice device, std::vector<Entry>* out);

    // Hands back the entry of `(device, swapchain)` and forgets it. False when
    // there is none.
    bool TakeSwapchain(VkDevice device, VkSwapchainKHR swapchain, Entry* out);

    uint32_t Size() const {
        return static_cast<uint32_t>(entries_.size());
    }
    void Clear() {
        entries_.clear();
    }

private:
    std::vector<Entry> entries_;
};

inline GateSemaphoreTable::Entry* GateSemaphoreTable::Find(VkDevice device, VkSwapchainKHR swapchain) {
    for (auto& entry : entries_) {
        if (entry.device == device && entry.swapchain == swapchain)
            return &entry;
    }
    return nullptr;
}

inline const GateSemaphoreTable::Entry* GateSemaphoreTable::Find(VkDevice device, VkSwapchainKHR swapchain) const {
    for (const auto& entry : entries_) {
        if (entry.device == device && entry.swapchain == swapchain)
            return &entry;
    }
    return nullptr;
}

inline GateSemaphoreTable::Entry* GateSemaphoreTable::FindOrInsert(VkDevice device, VkSwapchainKHR swapchain) {
    if (Entry* existing = Find(device, swapchain))
        return existing;
    if (entries_.size() >= kMaxTrackedSwapchains)
        return nullptr;
    entries_.push_back(Entry{});
    entries_.back().device = device;
    entries_.back().swapchain = swapchain;
    return &entries_.back();
}

inline VkSemaphore GateSemaphoreTable::Peek(VkDevice device, VkSwapchainKHR swapchain, uint32_t imageIndex) const {
    const Entry* entry = Find(device, swapchain);
    if (!entry || imageIndex >= entry->semaphores.size())
        return VK_NULL_HANDLE;
    return entry->semaphores[imageIndex];
}

inline VkSemaphore GateSemaphoreTable::Publish(VkDevice device, VkSwapchainKHR swapchain, uint32_t imageIndex,
                                               VkSemaphore semaphore) {
    Entry* entry = FindOrInsert(device, swapchain);
    if (!entry)
        return VK_NULL_HANDLE;
    if (entry->semaphores.size() <= imageIndex)
        entry->semaphores.resize(imageIndex + 1, VK_NULL_HANDLE);
    if (entry->semaphores[imageIndex] == VK_NULL_HANDLE)
        entry->semaphores[imageIndex] = semaphore;
    return entry->semaphores[imageIndex];
}

inline void GateSemaphoreTable::TakeDevice(VkDevice device, std::vector<Entry>* out) {
    if (!out)
        return;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->device != device) {
            ++it;
            continue;
        }
        out->push_back(Entry{});
        out->back().device = it->device;
        out->back().swapchain = it->swapchain;
        out->back().semaphores = std::move(it->semaphores);
        it = entries_.erase(it);
    }
}

inline bool GateSemaphoreTable::TakeSwapchain(VkDevice device, VkSwapchainKHR swapchain, Entry* out) {
    if (!out)
        return false;
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->device != device || it->swapchain != swapchain)
            continue;
        *out = Entry{};
        out->device = it->device;
        out->swapchain = it->swapchain;
        out->semaphores = std::move(it->semaphores);
        entries_.erase(it);
        return true;
    }
    return false;
}

}  // namespace ce::vulkan_pre_third_party

#pragma once

#include <dxgi.h>

#include "common/ipc/shared_defs.h"

namespace DXGIShared {

// Capture inspects the backbuffer before Present. Publish the observation for the process only once
// the corresponding call succeeds. A nested presenter has its own result, even on the same thread.
class PresentColorScope {
public:
    explicit PresentColorScope(IDXGISwapChain* receiver, IDXGISwapChain* wrapper = nullptr)
        : previous_(current_), receiver_(receiver), wrapper_(wrapper) {
        current_ = this;
    }
    ~PresentColorScope() { current_ = previous_; }
    PresentColorScope(const PresentColorScope&) = delete;
    PresentColorScope& operator=(const PresentColorScope&) = delete;

    static bool Defer(SharedMemoryLayout* memory, IDXGISwapChain* chain, const PresentedSwapchain& picture,
                      DXGI_FORMAT format) {
        if (!current_ || (current_->receiver_ != chain && current_->wrapper_ != chain))
            return false;
        current_->mapping_ = memory;
        current_->chain_ = chain;
        current_->picture_ = picture;
        current_->format_ = format;
        return true;
    }

    static void Finish(HRESULT result, SharedMemoryLayout* live);

private:
    inline static thread_local PresentColorScope* current_ = nullptr;
    PresentColorScope* previous_;
    IDXGISwapChain* receiver_;
    IDXGISwapChain* wrapper_;
    SharedMemoryLayout* mapping_ = nullptr;  // identity only, never dereferenced
    IDXGISwapChain* chain_ = nullptr;
    PresentedSwapchain picture_;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace DXGIShared

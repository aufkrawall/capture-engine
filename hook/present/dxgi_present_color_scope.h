#pragma once

#include <atomic>
#include <dxgi.h>

#include "common/ipc/shared_defs.h"
#include "dxgi_shared_detail/present_pacing_scope.h"

namespace DXGIShared {

// Capture inspects the backbuffer before Present. Publish the observation and commit swapchain ownership for the
// process only once the corresponding call succeeds. A nested presenter has its own result, even on the same thread.
class PresentColorScope final : public detail::PresentPacingScope {
public:
    PresentColorScope(IDXGISwapChain* receiver, bool allowed, IDXGISwapChain* wrapper = nullptr)
        : PresentPacingScope(receiver, allowed, this), output_(receiver), wrapper_(wrapper) {}
    PresentColorScope(const PresentColorScope&) = delete;
    PresentColorScope& operator=(const PresentColorScope&) = delete;

    static bool Defer(SharedMemoryLayout* memory, IDXGISwapChain* chain, const PresentedSwapchain& picture,
                      DXGI_FORMAT format, uint64_t present, bool publishColor) {
        auto* current = CurrentColors();
        if (!current || (current->output_ != chain && current->wrapper_ != chain))
            return false;
        current->mapping_ = memory;
        current->chain_ = chain;
        current->picture_ = picture;
        current->format_ = format;
        current->present_ = present;
        current->publishColor_ = publishColor;
        return true;
    }

    // Fallback Present identity when GetLastPresentCount fails: all observations inside one Present share it.
    static uint64_t CurrentFallbackPresentId(IDXGISwapChain* chain) {
        auto* current = CurrentColors();
        if (!current || (current->output_ != chain && current->wrapper_ != chain))
            return 0;
        if (current->fallbackPresentId_ == 0) {
            static std::atomic<uint64_t> s_nextFallbackId{uint64_t{1} << 48};
            current->fallbackPresentId_ = s_nextFallbackId.fetch_add(1, std::memory_order_relaxed);
        }
        return current->fallbackPresentId_;
    }

    static void Finish(HRESULT result, SharedMemoryLayout* live);

private:
    IDXGISwapChain* output_;
    IDXGISwapChain* wrapper_;
    SharedMemoryLayout* mapping_ = nullptr;  // identity only, never dereferenced
    IDXGISwapChain* chain_ = nullptr;
    PresentedSwapchain picture_;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint64_t present_ = 0;
    bool publishColor_ = false;
    uint64_t fallbackPresentId_ = 0;
};

}  // namespace DXGIShared

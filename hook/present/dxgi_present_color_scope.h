#pragma once

#include <dxgi.h>

#include "common/ipc/shared_defs.h"
#include "dxgi_shared_detail/present_pacing_scope.h"

namespace DXGIShared {

// Capture inspects the backbuffer before Present. Publish the observation for the process only once
// the corresponding call succeeds. A nested presenter has its own result, even on the same thread.
class PresentColorScope final : public detail::PresentPacingScope {
public:
    PresentColorScope(IDXGISwapChain* receiver, bool allowed, IDXGISwapChain* wrapper = nullptr)
        : PresentPacingScope(receiver, allowed, this), output_(receiver), wrapper_(wrapper) {}
    PresentColorScope(const PresentColorScope&) = delete;
    PresentColorScope& operator=(const PresentColorScope&) = delete;

    static bool Defer(SharedMemoryLayout* memory, IDXGISwapChain* chain, const PresentedSwapchain& picture,
                      DXGI_FORMAT format) {
        auto* current = CurrentColors();
        if (!current || (current->output_ != chain && current->wrapper_ != chain))
            return false;
        current->mapping_ = memory;
        current->chain_ = chain;
        current->picture_ = picture;
        current->format_ = format;
        return true;
    }

    static void Finish(HRESULT result, SharedMemoryLayout* live);

private:
    IDXGISwapChain* output_;
    IDXGISwapChain* wrapper_;
    SharedMemoryLayout* mapping_ = nullptr;  // identity only, never dereferenced
    IDXGISwapChain* chain_ = nullptr;
    PresentedSwapchain picture_;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace DXGIShared

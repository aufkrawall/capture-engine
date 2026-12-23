#pragma once

// GPU thread priority of the D3D11 devices CE captures and converts on
// ([Performance] gpu_priority). NVENC's devices keep relative ones.
//
// The highest relative priority, 7, does not keep Windows' hardware GPU
// scheduler from leaving a device's work alone for 2.0 s while a game fills
// the GPU: neither more work nor a priority change ends that. An absolute
// priority of 15, the highest below the real-time range, never showed it, and
// needs no rights (llm-wiki/performance-priority.md "Two-second pauses").

#include <dxgi.h>

#include <algorithm>

namespace ce::platform {

inline constexpr int kHighestGpuThreadPriority = 7;
// The flag turns the value from an offset into the priority itself. It reads back as 0.
inline constexpr INT kAbsoluteGpuThreadPriority = 0x40000000;
inline constexpr INT kTopGpuThreadPriority = kAbsoluteGpuThreadPriority | 15;

struct GpuThreadPriorityResult {
    HRESULT hr = E_FAIL;
    bool absolute = false;
    int actual = 0;  // read back, only of a relative priority
    bool Applied(int requested) const {
        return SUCCEEDED(hr) && (absolute || actual == std::clamp(requested, -kHighestGpuThreadPriority,
                                                                  kHighestGpuThreadPriority));
    }
};

// `Device` is IDXGIDevice.
template <typename Device>
GpuThreadPriorityResult SetGpuThreadPriority(Device& device, int priority) {
    GpuThreadPriorityResult result;
    priority = std::clamp(priority, -kHighestGpuThreadPriority, kHighestGpuThreadPriority);
    if (priority == kHighestGpuThreadPriority) {
        result.hr = device.SetGPUThreadPriority(kTopGpuThreadPriority);
        result.absolute = SUCCEEDED(result.hr);
        if (result.absolute)
            return result;
    }
    result.hr = device.SetGPUThreadPriority(priority);
    INT actual = 0;
    if (SUCCEEDED(result.hr))
        result.hr = device.GetGPUThreadPriority(&actual);
    result.actual = actual;
    return result;
}

}  // namespace ce::platform

#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <atomic>
#include <mutex>

#include "common/capture/capture_policy/final_output_timing.h"
#include "common/ipc/shared_defs.h"

struct VulkanFinalOutputCaptureState {
    std::mutex planningMutex;
    ce::capture_policy::FinalOutputTimelineState timeline;
    ce::capture_policy::FinalOutputCadenceState cadenceGate;
    std::atomic<uint32_t> skippedOutputs{0};
    std::atomic<uint64_t> planningContentionTotal{0};
};

struct VulkanFinalOutputCapturePlan {
    FrameCaptureMetadata metadata;
    int64_t virtualLeadUs = 0;
    uint32_t skippedOutputs = 0;
    bool shouldCapture = false;
    // This call advanced the recording clock - i.e. it consumed the output's
    // virtual ordinal. False only when another thread held the planning mutex, so
    // a caller that plans at the submit site can tell the present it owns nothing
    // and let it plan the output itself.
    bool consumedOrdinal = false;
};

VulkanFinalOutputCapturePlan PlanVulkanFinalOutputCapture(VulkanFinalOutputCaptureState& state,
                                                          SharedMemoryLayout* sharedMemory,
                                                          float observedOutputFps,
                                                          bool startsMeteredBatch,
                                                          bool meteredBatchOutput);

// The DLSS/Streamline final-output publication this process may act on, or an
// empty snapshot. The claim is read twice on purpose: a host that republishes it
// mid-read must not leave us reading a stale publisher's state as this session's.
ce::dlss_fg_publication::Snapshot ReadSharedFinalOutputPublication(SharedMemoryLayout* sharedMemory);

// The presentation rate the final-output clock calibrates against, falling back to
// the detector's own rate and then to the refresh rate the generation factor
// implies. Shared by the present site and the pre-third-party capture: both record
// generated outputs and must time them identically.
float ObservedFinalOutputFps(VkDevice queueDevice, int finalOutputMultiplier);

// One sparse line per captured generated output, with the virtual lead it was
// given and the timeline corrections behind it. Emitted from whichever site
// captured the output, so a recording's cadence can be audited afterwards.
void LogCapturedFinalOutput(const VulkanFinalOutputCaptureState& state, const FrameCaptureMetadata& metadata,
                            const VulkanFinalOutputCapturePlan& plan, float outputFps, int multiplier);

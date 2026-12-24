#pragma once

// Whether Windows' hardware-accelerated GPU scheduling is on for an adapter. Without DXGI, so every module can use it.

#include <windows.h>

#include "common/capture/gpu_scheduling_policy.h"

namespace ce::gpu_scheduling {

struct HagsQuery {
    HagsStatus status;
    // NTSTATUS of each step, for the log.
    LONG openStatus = 0;
    LONG caps27Status = 0;
    LONG caps29Status = 0;
    LONG closeStatus = 0;
};

HagsQuery QueryHags(const LUID& adapter);

}  // namespace ce::gpu_scheduling

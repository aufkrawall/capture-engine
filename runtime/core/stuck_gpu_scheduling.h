// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Whether a recording has found Windows' GPU scheduling stuck since the PC was started (mediaengine/video/
// gpu_turn_monitor.h). Only a restart ends that state, and a light scene looks healthy in it, so nothing takes the finding
// back: it is kept where Windows itself forgets it at the restart, and another start of CaptureEngine still knows it.

#include <functional>

namespace ce::engine {

class StuckGpuScheduling {
public:
    // Something that is forgotten when the PC restarts.
    struct UntilRestart {
        std::function<bool()> recall;
        std::function<bool()> keep;  // false: it could not be kept
    };

    StuckGpuScheduling();  // a volatile registry key of the user
    explicit StuckGpuScheduling(UntilRestart memory);

    // `found` is what the current recording says, if there is one. Cheap: the memory is asked once and told once.
    bool Since(bool found);

private:
    UntilRestart memory_;
    bool asked_ = false;
    bool stuck_ = false;
};

// The production memory under HKEY_CURRENT_USER\Software\<application>. Exposed for the tests, which use a key of their own.
StuckGpuScheduling::UntilRestart VolatileRegistryMemory(const wchar_t* application);

}  // namespace ce::engine

#pragma once

#include <atomic>
#include <cstdint>

#include "common/ipc/shared_defs_detail/dlss_frame_generation_policy.h"

// How many frames per application frame the GPU and the loaded DLSS-G runtime can generate.
//
// A forced `dlss_fg_factor` above that must become the highest factor they do support. Streamline's options already
// stop there, so writing the configured count into NGX's parameters anyway would tell each evaluation it belongs to a
// longer group than the one being presented, and CE would show and pace a factor nothing produces.
namespace ce::dlssg_capability {

class GeneratedFrameLimit {
public:
    // The runtime's own answer (`DLSSG.MultiFrameCountMax`, `slDLSSGState::numFramesToGenerateMax`). 0 says nothing.
    void Note(uint32_t maxGeneratedFrames) noexcept {
        if (maxGeneratedFrames > 0)
            max_.store(maxGeneratedFrames, std::memory_order_relaxed);
    }

    // 0 (no factor configured) stays 0. An unknown limit leaves the factor alone.
    int ClampMultiplier(int multiplier) const noexcept {
        const uint32_t max = max_.load(std::memory_order_relaxed);
        if (multiplier <= 0 || max == 0 || max >= static_cast<uint32_t>(multiplier))
            return multiplier;
        return static_cast<int>(max) + 1;
    }

private:
    std::atomic<uint32_t> max_{0};
};

// One GPU and one DLSS-G runtime per process, whoever reports them.
inline GeneratedFrameLimit g_generatedFrameLimit;

}  // namespace ce::dlssg_capability

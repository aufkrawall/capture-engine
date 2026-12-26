#pragma once

#include <atomic>

#include "common/ipc/shared_defs_detail/presented_color_reports.h"

namespace ce::vulkan_presented_color {

// Whether the layer's answer to what this process presents goes out, asked with every present. A DXGI hook in the same
// process, whose game is translated to Vulkan, sees what the game itself declared and knows better: an entry that
// differs from the layer's last report stays, until the swapchain changes what it presents. An empty entry is filled
// again, whoever emptied it (a new host, or one that withdrew it).
class Reporter {
public:
    bool ShouldReport(PresentedColor presents, PresentedColor entry) {
        if (entry != PresentedColor::NotReported && last_.load(std::memory_order_acquire) == presents)
            return false;
        last_.store(presents, std::memory_order_release);
        return entry != presents;
    }

private:
    std::atomic<PresentedColor> last_{PresentedColor::NotReported};
};

}  // namespace ce::vulkan_presented_color

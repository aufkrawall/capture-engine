#pragma once

#include <cstdint>

#include "vulkan_layer.h"

namespace ce::vulkan_present {

// One present can show several swapchains: a game's picture and the panels of its tools. Which of them the overlay, the
// capture and the reported colour belong to: the largest, and the first of equal ones. `pixelsOf(i)` is 0 for one the
// layer does not know.
template <typename PixelsOf>
uint32_t MainSwapchain(uint32_t count, PixelsOf&& pixelsOf) {
    uint32_t main = 0;
    uint64_t largest = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t pixels = pixelsOf(i);
        if (pixels > largest) {
            largest = pixels;
            main = i;
        }
    }
    return main;
}

// Whether a swapchain's image was shown. `own` is its result where the game asked for one per swapchain; `whole` is that
// of the present, which is the worst of them.
inline bool Presented(VkResult whole, const VkResult* own) {
    const VkResult result = own ? *own : whole;
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

}  // namespace ce::vulkan_present

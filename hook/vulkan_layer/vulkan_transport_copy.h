#pragma once

// The copy of a presented image into a shared texture. Shared textures have the formats DXGI knows, and it has no 10-bit
// one with red and blue in the order of A2R10G10B10: such images are converted on the way, which a copy cannot do.

#include "vulkan_layer.h"

namespace ce::vulkan_transport {

constexpr bool NeedsConversion(VkFormat presented) {
    return presented == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
}

inline bool CanConvert(InstanceDispatch* instance, VkPhysicalDevice physicalDevice, VkFormat presented) {
    if (!instance || !instance->fp_vkGetPhysicalDeviceFormatProperties2)
        return false;
    VkFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    instance->fp_vkGetPhysicalDeviceFormatProperties2(physicalDevice, presented, &properties);
    return (properties.formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;
}

// `source` in TRANSFER_SRC_OPTIMAL, `target` in TRANSFER_DST_OPTIMAL, both `width` x `height`. Converting needs a
// graphics queue.
inline void Record(DeviceDispatch* dispatch, VkCommandBuffer commands, VkImage source, VkImage target, uint32_t width,
                   uint32_t height, bool convert) {
    constexpr VkImageSubresourceLayers kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (convert) {
        const VkOffset3D end{static_cast<int32_t>(width), static_cast<int32_t>(height), 1};
        const VkImageBlit region{kColor, {{0, 0, 0}, end}, kColor, {{0, 0, 0}, end}};
        dispatch->fp_vkCmdBlitImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
        return;
    }
    const VkImageCopy region{kColor, {0, 0, 0}, kColor, {0, 0, 0}, {width, height, 1}};
    dispatch->fp_vkCmdCopyImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

}  // namespace ce::vulkan_transport

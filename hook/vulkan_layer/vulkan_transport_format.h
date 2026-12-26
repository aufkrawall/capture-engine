#pragma once

// The formats of the shared textures that presented Vulkan images are copied into.

#include <dxgiformat.h>
#include <vulkan/vulkan.h>

#include <cstdint>

namespace ce::vulkan_transport {

// The Vulkan format of the shared texture for images of `presented`. sRGB formats become their UNORM equivalents, which a
// copy leaves byte for byte as they are. DXGI has no 10-bit format with red and blue in the order of A2R10G10B10: those
// images are converted on the way (vulkan_transport_copy.h).
constexpr VkFormat TextureFormat(VkFormat presented) {
    switch (presented) {
        case VK_FORMAT_B8G8R8A8_SRGB:
            return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default:
            return presented;
    }
}

// The same as DXGI names it, which is what media opens the texture as. DXGI_FORMAT_UNKNOWN: images of `presented` cannot
// be captured. An unknown layout is never passed off as BGRA, which would give valid handles with garbled colours.
constexpr DXGI_FORMAT DxgiFormat(VkFormat presented) {
    switch (TextureFormat(presented)) {
        case VK_FORMAT_B8G8R8A8_UNORM:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

}  // namespace ce::vulkan_transport

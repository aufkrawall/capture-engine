#include <gtest/gtest.h>

#include <array>

#include "hook/vulkan_layer/vulkan_presented_swapchain.h"
#include "hook/vulkan_layer/vulkan_transport_copy.h"
#include "hook/vulkan_layer/vulkan_transport_format.h"

namespace {

template <size_t N>
uint32_t MainOf(const std::array<uint64_t, N>& pixels) {
    return ce::vulkan_present::MainSwapchain(static_cast<uint32_t>(N), [&](uint32_t i) { return pixels[i]; });
}

VkFormatFeatureFlags g_features = 0;
void VKAPI_CALL DescribeFormat(VkPhysicalDevice, VkFormat, VkFormatProperties2* properties) {
    properties->formatProperties.optimalTilingFeatures = g_features;
}

int g_copies = 0;
VkImageBlit g_blit{};
void VKAPI_CALL CountCopy(VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t,
                          const VkImageCopy*) {
    ++g_copies;
}
void VKAPI_CALL KeepBlit(VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t,
                         const VkImageBlit* region, VkFilter) {
    g_blit = *region;
}

}  // namespace

// A present of several swapchains was always taken for one of the first, which may be a tool window of the engine.
TEST(VulkanPresentedSwapchainTest, TheLargestOneIsTheGame) {
    EXPECT_EQ(MainOf(std::array<uint64_t, 1>{100}), 0u);
    EXPECT_EQ(MainOf(std::array<uint64_t, 3>{100, 8294400, 200}), 1u);
    EXPECT_EQ(MainOf(std::array<uint64_t, 2>{100, 100}), 0u) << "the first of equal ones";
    EXPECT_EQ(MainOf(std::array<uint64_t, 2>{0, 100}), 1u) << "one the layer does not know";
    EXPECT_EQ(MainOf(std::array<uint64_t, 2>{0, 0}), 0u);
}

// A game with A2R10G10B10 images, HDR10 or not, could not be recorded by the layer at all.
TEST(VulkanTransportCopyTest, OnlyTheReversedTenBitFormatIsConverted) {
    using ce::vulkan_transport::NeedsConversion;
    EXPECT_TRUE(NeedsConversion(VK_FORMAT_A2R10G10B10_UNORM_PACK32));
    EXPECT_FALSE(NeedsConversion(VK_FORMAT_A2B10G10R10_UNORM_PACK32));
    EXPECT_FALSE(NeedsConversion(VK_FORMAT_B8G8R8A8_SRGB)) << "converting would change its values";

    InstanceDispatch instance;
    EXPECT_FALSE(ce::vulkan_transport::CanConvert(&instance, VK_NULL_HANDLE, VK_FORMAT_A2R10G10B10_UNORM_PACK32));
    instance.fp_vkGetPhysicalDeviceFormatProperties2 = DescribeFormat;
    g_features = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    EXPECT_FALSE(ce::vulkan_transport::CanConvert(&instance, VK_NULL_HANDLE, VK_FORMAT_A2R10G10B10_UNORM_PACK32));
    g_features = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    EXPECT_TRUE(ce::vulkan_transport::CanConvert(&instance, VK_NULL_HANDLE, VK_FORMAT_A2R10G10B10_UNORM_PACK32));
}

TEST(VulkanPresentedSwapchainTest, APresentThatFailedShowedNothing) {
    using ce::vulkan_present::Presented;
    EXPECT_TRUE(Presented(VK_SUCCESS, nullptr));
    EXPECT_TRUE(Presented(VK_SUBOPTIMAL_KHR, nullptr));
    EXPECT_FALSE(Presented(VK_ERROR_OUT_OF_DATE_KHR, nullptr));
    const VkResult shown = VK_SUCCESS;
    const VkResult lost = VK_ERROR_SURFACE_LOST_KHR;
    EXPECT_TRUE(Presented(VK_ERROR_OUT_OF_DATE_KHR, &shown)) << "it was another swapchain of the present that failed";
    EXPECT_FALSE(Presented(VK_ERROR_SURFACE_LOST_KHR, &lost));
}

// Media opens the texture with the format it is told. The converted images went out as "unknown".
TEST(VulkanTransportFormatTest, EveryFormatThatIsCopiedHasADxgiName) {
    using ce::vulkan_transport::DxgiFormat;
    using ce::vulkan_transport::TextureFormat;
    EXPECT_EQ(DxgiFormat(VK_FORMAT_A2R10G10B10_UNORM_PACK32), DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(DxgiFormat(VK_FORMAT_A2B10G10R10_UNORM_PACK32), DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(DxgiFormat(VK_FORMAT_R16G16B16A16_SFLOAT), DXGI_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_EQ(DxgiFormat(VK_FORMAT_B8G8R8A8_SRGB), DXGI_FORMAT_B8G8R8A8_UNORM);
    EXPECT_EQ(DxgiFormat(VK_FORMAT_R8G8B8A8_SRGB), DXGI_FORMAT_R8G8B8A8_UNORM);
    EXPECT_EQ(DxgiFormat(VK_FORMAT_R5G6B5_UNORM_PACK16), DXGI_FORMAT_UNKNOWN);
    for (int format = 0; format <= VK_FORMAT_BC7_SRGB_BLOCK; ++format) {
        const VkFormat presented = static_cast<VkFormat>(format);
        EXPECT_EQ(DxgiFormat(TextureFormat(presented)), DxgiFormat(presented)) << format;
        if (ce::vulkan_transport::NeedsConversion(presented)) {
            EXPECT_NE(TextureFormat(presented), presented) << format;
            EXPECT_NE(DxgiFormat(presented), DXGI_FORMAT_UNKNOWN) << format;
        }
    }
}

TEST(VulkanTransportCopyTest, ConvertingKeepsTheSize) {
    DeviceDispatch dispatch;
    dispatch.fp_vkCmdCopyImage = CountCopy;
    dispatch.fp_vkCmdBlitImage = KeepBlit;
    g_copies = 0;
    g_blit = {};
    ce::vulkan_transport::Record(&dispatch, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, 3840, 2160, false);
    EXPECT_EQ(g_copies, 1);
    ce::vulkan_transport::Record(&dispatch, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, 3840, 2160, true);
    EXPECT_EQ(g_copies, 1);
    for (const VkOffset3D* corners : {g_blit.srcOffsets, g_blit.dstOffsets}) {
        EXPECT_EQ(corners[0].x, 0);
        EXPECT_EQ(corners[1].x, 3840);
        EXPECT_EQ(corners[1].y, 2160);
        EXPECT_EQ(corners[1].z, 1);
    }
}

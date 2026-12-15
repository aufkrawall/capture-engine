#include "custom_overlay_vk_internal.h"

#include <utility>

namespace CustomOverlay {

// Uploads the alpha channel of an RGBA atlas into a new image. The caller destroys `atlas` on failure.
bool VulkanBackend::UploadFontImage(int width, int height, const uint8_t* data, FontAtlasResources& atlas) {
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    InstanceDispatch* instDisp = static_cast<InstanceDispatch*>(instanceDispatch);
    if (!disp || !instDisp || width <= 0 || height <= 0 || !data)
        return false;

    // Create image
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.extent.width = width;
    imageInfo.extent.height = height;
    imageInfo.extent.depth = 1;
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.format = VK_FORMAT_R8_UNORM;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;

    VkResult result = disp->fp_vkCreateImage(device, &imageInfo, nullptr, &atlas.image);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create font image: %d", result);
        return false;
    }

    // Allocate memory
    VkMemoryRequirements memReqs;
    disp->fp_vkGetImageMemoryRequirements(device, atlas.image, &memReqs);

    uint32_t memType = FindMemoryType(memReqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType == UINT32_MAX) {
        HookLog("VulkanBackend: Failed to find memory type for font image");
        return false;
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memType;

    result = disp->fp_vkAllocateMemory(device, &allocInfo, nullptr, &atlas.memory);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to allocate font image memory: %d", result);
        return false;
    }

    disp->fp_vkBindImageMemory(device, atlas.image, atlas.memory, 0);

    // Create staging buffer
    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    VkDeviceSize imageSize = static_cast<VkDeviceSize>(width) * height;

    VkBufferCreateInfo stagingInfo{};
    stagingInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    stagingInfo.size = imageSize;
    stagingInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    result = disp->fp_vkCreateBuffer(device, &stagingInfo, nullptr, &stagingBuffer);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create staging buffer: %d", result);
        return false;
    }

    VkMemoryRequirements stagingMemReqs;
    disp->fp_vkGetBufferMemoryRequirements(device, stagingBuffer, &stagingMemReqs);

    uint32_t stagingMemType = FindMemoryType(
        stagingMemReqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo stagingAllocInfo{};
    stagingAllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    stagingAllocInfo.allocationSize = stagingMemReqs.size;
    stagingAllocInfo.memoryTypeIndex = stagingMemType;

    result = disp->fp_vkAllocateMemory(device, &stagingAllocInfo, nullptr, &stagingMemory);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to allocate staging memory: %d", result);
        disp->fp_vkDestroyBuffer(device, stagingBuffer, nullptr);
        return false;
    }

    disp->fp_vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);

    // Copy data to staging buffer (extract alpha channel from RGBA)
    void* stagingPtr = nullptr;
    disp->fp_vkMapMemory(device, stagingMemory, 0, imageSize, 0, &stagingPtr);
    if (stagingPtr) {
        const uint8_t* src = data;
        uint8_t* dst = (uint8_t*)stagingPtr;
        for (uint32_t y = 0; y < (uint32_t)height; y++) {
            for (uint32_t x = 0; x < (uint32_t)width; x++) {
                dst[y * width + x] = src[(y * width + x) * 4 + 3];  // Alpha channel
            }
        }
    }
    disp->fp_vkUnmapMemory(device, stagingMemory);

    // Create command buffer for upload
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = queueFamilyIndex;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;

    result = disp->fp_vkCreateCommandPool(device, &poolInfo, nullptr, &cmdPool);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create command pool: %d", result);
        disp->fp_vkDestroyBuffer(device, stagingBuffer, nullptr);
        disp->fp_vkFreeMemory(device, stagingMemory, nullptr);
        return false;
    }

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cmdAllocInfo{};
    cmdAllocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAllocInfo.commandPool = cmdPool;
    cmdAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAllocInfo.commandBufferCount = 1;

    disp->fp_vkAllocateCommandBuffers(device, &cmdAllocInfo, &cmd);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    disp->fp_vkBeginCommandBuffer(cmd, &beginInfo);

    // Transition image to transfer dst
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = atlas.image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    disp->fp_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                  0, nullptr, 1, &barrier);

    // Copy buffer to image
    VkBufferImageCopy region = {};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {(uint32_t)width, (uint32_t)height, 1};

    disp->fp_vkCmdCopyBufferToImage(cmd, stagingBuffer, atlas.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // Transition image to shader read only
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    disp->fp_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 1, &barrier);

    disp->fp_vkEndCommandBuffer(cmd);

    // Submit, and wait for this submission alone: `queue` may be the game's when no queue could be reserved.
    VkFence uploadFence = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    result = disp->fp_vkCreateFence(device, &fenceInfo, nullptr, &uploadFence);
    if (result == VK_SUCCESS) {
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &cmd;
        ScopedBorrowedQueueSubmission submissionGuard(queue);
        result = disp->fp_vkQueueSubmit(queue, 1, &submitInfo, uploadFence);
    }
    if (result == VK_SUCCESS)
        result = disp->fp_vkWaitForFences(device, 1, &uploadFence, VK_TRUE, UINT64_MAX);
    if (uploadFence != VK_NULL_HANDLE)
        disp->fp_vkDestroyFence(device, uploadFence, nullptr);

    // Cleanup staging resources
    disp->fp_vkFreeCommandBuffers(device, cmdPool, 1, &cmd);
    disp->fp_vkDestroyCommandPool(device, cmdPool, nullptr);
    disp->fp_vkDestroyBuffer(device, stagingBuffer, nullptr);
    disp->fp_vkFreeMemory(device, stagingMemory, nullptr);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Font upload failed: %d", result);
        return false;
    }

    // Create image view
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = atlas.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;

    result = disp->fp_vkCreateImageView(device, &viewInfo, nullptr, &atlas.view);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create font image view: %d", result);
        return false;
    }
    return true;
}

// An atlas brings its own descriptor set: a set may not be updated while a submitted command buffer uses it.
bool VulkanBackend::CreateFontAtlasDescriptorSet(FontAtlasResources& atlas) {
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    VkDescriptorPoolSize descPoolSize = {};
    descPoolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    descPoolSize.descriptorCount = 1;

    VkDescriptorPoolCreateInfo descPoolInfo{};
    descPoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    descPoolInfo.poolSizeCount = 1;
    descPoolInfo.pPoolSizes = &descPoolSize;
    descPoolInfo.maxSets = 1;

    VkResult result = disp->fp_vkCreateDescriptorPool(device, &descPoolInfo, nullptr, &atlas.descriptorPool);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create descriptor pool: %d", result);
        return false;
    }

    VkDescriptorSetAllocateInfo setAllocInfo{};
    setAllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    setAllocInfo.descriptorPool = atlas.descriptorPool;
    setAllocInfo.descriptorSetCount = 1;
    setAllocInfo.pSetLayouts = &descriptorSetLayout;

    result = disp->fp_vkAllocateDescriptorSets(device, &setAllocInfo, &atlas.descriptorSet);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to allocate descriptor set: %d", result);
        return false;
    }

    VkDescriptorImageInfo descImageInfo = {};
    descImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    descImageInfo.imageView = atlas.view;
    descImageInfo.sampler = sampler;

    VkWriteDescriptorSet descriptorWrite{};
    descriptorWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    descriptorWrite.dstSet = atlas.descriptorSet;
    descriptorWrite.dstBinding = 1;  // Matches layout binding=1
    descriptorWrite.dstArrayElement = 0;
    descriptorWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    descriptorWrite.descriptorCount = 1;
    descriptorWrite.pImageInfo = &descImageInfo;
    disp->fp_vkUpdateDescriptorSets(device, 1, &descriptorWrite, 0, nullptr);
    return true;
}

bool VulkanBackend::CreateFontAtlas(int width, int height, const uint8_t* data, FontAtlasResources& atlas) {
    if (UploadFontImage(width, height, data, atlas) && CreateFontAtlasDescriptorSet(atlas))
        return true;
    DestroyFontAtlas(atlas);
    return false;
}

// Only once no submitted command buffer uses the atlas. Destroying the pool frees its set.
void VulkanBackend::DestroyFontAtlas(FontAtlasResources& atlas) {
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    if (!disp)
        return;
    if (atlas.descriptorPool != VK_NULL_HANDLE && disp->fp_vkDestroyDescriptorPool)
        disp->fp_vkDestroyDescriptorPool(device, atlas.descriptorPool, nullptr);
    if (atlas.view != VK_NULL_HANDLE && disp->fp_vkDestroyImageView)
        disp->fp_vkDestroyImageView(device, atlas.view, nullptr);
    if (atlas.image != VK_NULL_HANDLE && disp->fp_vkDestroyImage)
        disp->fp_vkDestroyImage(device, atlas.image, nullptr);
    if (atlas.memory != VK_NULL_HANDLE && disp->fp_vkFreeMemory)
        disp->fp_vkFreeMemory(device, atlas.memory, nullptr);
    atlas = {};
}

// Frames in flight sample the atlas this replaces, on whichever queue the layer submitted them (the game's present
// queue in most titles, not `queue`). It stays alive until their slots come around again; nothing waits for them.
bool VulkanBackend::UpdateFontTexture(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) {
    if (!initialized || !deviceDispatch || !device || !queue || sampler == VK_NULL_HANDLE)
        return false;
    FontAtlasResources next;
    if (!CreateFontAtlas(fontTextureWidth, fontTextureHeight, fontTextureData, next))
        return false;
    retiredFontAtlases.Retire(std::move(fontAtlas));
    fontAtlas = next;
    return true;
}

bool VulkanBackend::CreateFontTexture(int width, int height, const uint8_t* data) {
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    if (!disp)
        return false;

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.anisotropyEnable = VK_FALSE;
    samplerInfo.maxAnisotropy = 1.0f;
    samplerInfo.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    samplerInfo.unnormalizedCoordinates = VK_FALSE;
    samplerInfo.compareEnable = VK_FALSE;
    samplerInfo.compareOp = VK_COMPARE_OP_ALWAYS;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.mipLodBias = 0.0f;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;

    VkResult result = disp->fp_vkCreateSampler(device, &samplerInfo, nullptr, &sampler);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create sampler: %d", result);
        return false;
    }

    if (!CreateFontAtlas(width, height, data, fontAtlas))
        return false;
    HookLog("VulkanBackend: Font texture created (%dx%d)", width, height);
    return true;
}

}  // namespace CustomOverlay

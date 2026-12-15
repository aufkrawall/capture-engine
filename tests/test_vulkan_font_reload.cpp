#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <set>
#include <vector>

#include "hook/overlay/custom_overlay_vk.h"
#include "hook/vulkan_layer/vulkan_layer.h"

// A font reload while the game runs. The layer submits the overlay on the game's present queue, which the backend does
// not know, so nothing the backend could wait on proves the frames in flight finished: the atlas they sample has to
// stay as it is. The real backend runs here against a device that only counts.
namespace {

struct FakeDevice {
    uintptr_t nextHandle = 0x1000;
    std::set<void*> images;
    std::set<void*> views;
    std::set<void*> memory;
    std::set<void*> pools;
    std::set<void*> fences;
    std::set<void*> boundSets;  // every set a recorded draw uses
    void* lastBoundSet = nullptr;
    int updatesOfBoundSets = 0;
    int queueWaits = 0;
    VkResult submitResult = VK_SUCCESS;
    std::vector<uint8_t> mapped = std::vector<uint8_t>(1024 * 1024);
};

FakeDevice* g_fake = nullptr;

template <typename Handle>
Handle NewHandle() {
    g_fake->nextHandle += 0x10;
    return reinterpret_cast<Handle>(g_fake->nextHandle);
}

template <typename Handle, typename CreateInfo>
VkResult VKAPI_CALL Create(VkDevice, const CreateInfo*, const VkAllocationCallbacks*, Handle* out) {
    *out = NewHandle<Handle>();
    return VK_SUCCESS;
}

template <typename Handle>
void VKAPI_CALL Destroy(VkDevice, Handle, const VkAllocationCallbacks*) {}

template <typename Handle, typename CreateInfo, std::set<void*> FakeDevice::* Live>
VkResult VKAPI_CALL CreateTracked(VkDevice, const CreateInfo*, const VkAllocationCallbacks*, Handle* out) {
    *out = NewHandle<Handle>();
    (g_fake->*Live).insert(*out);
    return VK_SUCCESS;
}

template <typename Handle, std::set<void*> FakeDevice::* Live>
void VKAPI_CALL DestroyTracked(VkDevice, Handle handle, const VkAllocationCallbacks*) {
    EXPECT_EQ((g_fake->*Live).erase(handle), 1u) << "destroyed twice or never created";
}

class VulkanFontReloadTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_fake = &fake;
        instance.fp_vkGetPhysicalDeviceMemoryProperties = [](VkPhysicalDevice,
                                                             VkPhysicalDeviceMemoryProperties* properties) {
            *properties = {};
            properties->memoryTypeCount = 1;
            properties->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        };
        table.fp_vkCreateImage = CreateTracked<VkImage, VkImageCreateInfo, &FakeDevice::images>;
        table.fp_vkDestroyImage = DestroyTracked<VkImage, &FakeDevice::images>;
        table.fp_vkCreateImageView = CreateTracked<VkImageView, VkImageViewCreateInfo, &FakeDevice::views>;
        table.fp_vkDestroyImageView = DestroyTracked<VkImageView, &FakeDevice::views>;
        table.fp_vkAllocateMemory = CreateTracked<VkDeviceMemory, VkMemoryAllocateInfo, &FakeDevice::memory>;
        table.fp_vkFreeMemory = DestroyTracked<VkDeviceMemory, &FakeDevice::memory>;
        table.fp_vkCreateDescriptorPool =
            CreateTracked<VkDescriptorPool, VkDescriptorPoolCreateInfo, &FakeDevice::pools>;
        table.fp_vkDestroyDescriptorPool = DestroyTracked<VkDescriptorPool, &FakeDevice::pools>;
        table.fp_vkCreateFence = CreateTracked<VkFence, VkFenceCreateInfo, &FakeDevice::fences>;
        table.fp_vkDestroyFence = DestroyTracked<VkFence, &FakeDevice::fences>;
        table.fp_vkCreateBuffer = Create<VkBuffer, VkBufferCreateInfo>;
        table.fp_vkDestroyBuffer = Destroy<VkBuffer>;
        table.fp_vkCreateSampler = Create<VkSampler, VkSamplerCreateInfo>;
        table.fp_vkDestroySampler = Destroy<VkSampler>;
        table.fp_vkCreateCommandPool = Create<VkCommandPool, VkCommandPoolCreateInfo>;
        table.fp_vkDestroyCommandPool = Destroy<VkCommandPool>;
        table.fp_vkCreateDescriptorSetLayout = Create<VkDescriptorSetLayout, VkDescriptorSetLayoutCreateInfo>;
        table.fp_vkDestroyDescriptorSetLayout = Destroy<VkDescriptorSetLayout>;
        table.fp_vkCreatePipelineLayout = Create<VkPipelineLayout, VkPipelineLayoutCreateInfo>;
        table.fp_vkDestroyPipelineLayout = Destroy<VkPipelineLayout>;
        table.fp_vkCreateShaderModule = Create<VkShaderModule, VkShaderModuleCreateInfo>;
        table.fp_vkDestroyShaderModule = Destroy<VkShaderModule>;
        table.fp_vkDestroyPipeline = Destroy<VkPipeline>;
        table.fp_vkCreateGraphicsPipelines = [](VkDevice, VkPipelineCache, uint32_t count,
                                                const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*,
                                                VkPipeline* pipelines) -> VkResult {
            for (uint32_t i = 0; i < count; ++i)
                pipelines[i] = NewHandle<VkPipeline>();
            return VK_SUCCESS;
        };
        table.fp_vkGetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements* out) {
            *out = {1024 * 1024, 16, 1};
        };
        table.fp_vkGetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements* out) {
            *out = {1024 * 1024, 16, 1};
        };
        table.fp_vkBindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult {
            return VK_SUCCESS;
        };
        table.fp_vkBindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) -> VkResult {
            return VK_SUCCESS;
        };
        table.fp_vkMapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags,
                                  void** data) -> VkResult {
            *data = g_fake->mapped.data();
            return VK_SUCCESS;
        };
        table.fp_vkUnmapMemory = [](VkDevice, VkDeviceMemory) {};
        table.fp_vkAllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*,
                                               VkCommandBuffer* buffers) -> VkResult {
            *buffers = NewHandle<VkCommandBuffer>();
            return VK_SUCCESS;
        };
        table.fp_vkFreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer*) {};
        table.fp_vkBeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) -> VkResult {
            return VK_SUCCESS;
        };
        table.fp_vkEndCommandBuffer = [](VkCommandBuffer) -> VkResult { return VK_SUCCESS; };
        table.fp_vkCmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                           VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                           const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {};
        table.fp_vkCmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, uint32_t,
                                             const VkBufferImageCopy*) {};
        table.submitSerialized = [](const DeviceDispatch&, VkQueue, const VkSubmitInfo&, VkFence) -> VkResult {
            return g_fake->submitResult;
        };
        table.fp_vkWaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) -> VkResult {
            return VK_SUCCESS;
        };
        table.fp_vkQueueWaitIdle = [](VkQueue) -> VkResult {
            ++g_fake->queueWaits;
            return VK_SUCCESS;
        };
        table.fp_vkDeviceWaitIdle = [](VkDevice) -> VkResult { return VK_SUCCESS; };
        table.fp_vkAllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo*,
                                               VkDescriptorSet* sets) -> VkResult {
            *sets = NewHandle<VkDescriptorSet>();
            return VK_SUCCESS;
        };
        table.fp_vkUpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet* writes, uint32_t,
                                             const VkCopyDescriptorSet*) {
            for (uint32_t i = 0; i < count; ++i)
                g_fake->updatesOfBoundSets += static_cast<int>(g_fake->boundSets.count(writes[i].dstSet));
        };
        table.fp_vkCmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t,
                                              uint32_t, const VkDescriptorSet* sets, uint32_t, const uint32_t*) {
            g_fake->lastBoundSet = *sets;
            g_fake->boundSets.insert(*sets);
        };
        table.fp_vkCmdSetViewport = [](VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) {};
        table.fp_vkCmdSetScissor = [](VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*) {};
        table.fp_vkCmdBindVertexBuffers = [](VkCommandBuffer, uint32_t, uint32_t, const VkBuffer*,
                                             const VkDeviceSize*) {};
        table.fp_vkCmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) {};
        table.fp_vkCmdPushConstants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t,
                                         const void*) {};
        table.fp_vkCmdBindPipeline = [](VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {};
        table.fp_vkCmdDrawIndexed = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {};

        backend = std::make_unique<CustomOverlay::VulkanBackend>(NewHandle<VkDevice>(), NewHandle<VkPhysicalDevice>(),
                                                                 NewHandle<VkQueue>(), 0u);
        backend->SetDispatchTable(&table, &instance);
        ASSERT_TRUE(backend->Initialize(kAtlasSide, kAtlasSide, pixels.data()));
        ASSERT_EQ(fake.images.size(), 1u);
    }

    void TearDown() override {
        backend.reset();
        g_fake = nullptr;
    }

    void Draw() {
        backend->SetRenderContext(NewHandle<VkCommandBuffer>(), renderPass, NewHandle<VkFramebuffer>(), {64, 64});
        fake.lastBoundSet = nullptr;
        backend->Render(std::vector<CustomOverlay::DrawVertex>(4), {0, 1, 2}, commands, 64, 64);
        ASSERT_NE(fake.lastBoundSet, nullptr) << "nothing was drawn";
    }

    bool Reload() {
        return backend->UpdateFontTexture(kAtlasSide, kAtlasSide, pixels.data());
    }

    static constexpr int kAtlasSide = 8;
    static constexpr int kPool = CustomOverlay::VulkanBackend::kFramePoolSize;

    FakeDevice fake;
    InstanceDispatch instance;
    DeviceDispatch table;
    std::vector<uint8_t> pixels = std::vector<uint8_t>(kAtlasSide * kAtlasSide * 4, 255);
    VkRenderPass renderPass = reinterpret_cast<VkRenderPass>(static_cast<uintptr_t>(0x77));
    std::vector<CustomOverlay::DrawCommand> commands = std::vector<CustomOverlay::DrawCommand>(1);
    std::unique_ptr<CustomOverlay::VulkanBackend> backend;
};

TEST_F(VulkanFontReloadTest, TheAtlasOfFramesInFlightIsNeitherChangedNorDestroyed) {
    for (int i = 0; i < 3; ++i)
        Draw();
    const void* const oldSet = fake.lastBoundSet;
    const std::set<void*> oldImages = fake.images;

    ASSERT_TRUE(Reload());
    EXPECT_EQ(fake.updatesOfBoundSets, 0) << "a set may not be updated while a submitted command buffer uses it";
    EXPECT_EQ(fake.queueWaits, 0) << "the backend's queue is not the one the overlay was submitted on";
    EXPECT_EQ(fake.images.size(), 2u);
    EXPECT_TRUE(fake.images.count(*oldImages.begin()));

    Draw();
    EXPECT_NE(fake.lastBoundSet, oldSet) << "the next frame draws with the new atlas";

    // Up to the slot of the first draw that sampled it nothing may go; its last draw's slot releases it.
    for (int i = 4; i < kPool + 2; ++i)
        Draw();
    EXPECT_EQ(fake.images.size(), 2u);
    Draw();
    EXPECT_EQ(fake.images.size(), 1u);
    EXPECT_FALSE(fake.images.count(*oldImages.begin()));
    EXPECT_EQ(fake.views.size(), 1u);
    EXPECT_EQ(fake.pools.size(), 1u);
}

TEST_F(VulkanFontReloadTest, RepeatedReloadsDoNotAccumulateAtlases) {
    for (int reload = 0; reload < 20; ++reload) {
        ASSERT_TRUE(Reload());
        for (int i = 0; i < kPool + 1; ++i)
            Draw();
    }
    EXPECT_LE(fake.images.size(), 2u);
}

TEST_F(VulkanFontReloadTest, AFailedUploadKeepsTheCurrentAtlas) {
    Draw();
    const void* const set = fake.lastBoundSet;
    const size_t memory = fake.memory.size();
    fake.submitResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    EXPECT_FALSE(Reload());
    EXPECT_EQ(fake.images.size(), 1u);
    EXPECT_EQ(fake.memory.size(), memory);
    Draw();
    EXPECT_EQ(fake.lastBoundSet, set);
}

TEST_F(VulkanFontReloadTest, ShutdownDestroysCurrentAndReplacedAtlases) {
    Draw();
    ASSERT_TRUE(Reload());
    Draw();
    backend->Shutdown();
    EXPECT_TRUE(fake.images.empty());
    EXPECT_TRUE(fake.views.empty());
    EXPECT_TRUE(fake.pools.empty());
    EXPECT_TRUE(fake.memory.empty());
    EXPECT_TRUE(fake.fences.empty());
}

}  // namespace

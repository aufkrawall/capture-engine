/**
 * Custom Overlay - Vulkan Backend
 *
 * Renders overlay using Vulkan.
 * Note: The project uses a Vulkan layer for
 * hooking, so this backend
 * requires dispatch table access because VK_NO_PROTOTYPES is defined.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include "common/overlay/custom_overlay.h"
#include "retired_font_atlases.h"
#include "upload_slot_geometry.h"

// Vulkan headers - use dynamic loading with Win32 platform support
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

// Fallback forward declarations if vulkan.h wasn't found (LSP environments
// without Vulkan SDK). VULKAN_H_ is defined by the official vulkan.h header.
#ifndef VULKAN_H_
struct VkDevice_T;
struct VkPhysicalDevice_T;
struct VkQueue_T;
struct VkInstance_T;
struct VkImage_T;
struct VkImageView_T;
struct VkDeviceMemory_T;
struct VkBuffer_T;
struct VkSampler_T;
struct VkRenderPass_T;
struct VkFramebuffer_T;
struct VkCommandBuffer_T;
struct VkPipeline_T;
struct VkPipelineLayout_T;
struct VkDescriptorSetLayout_T;
struct VkDescriptorPool_T;
struct VkDescriptorSet_T;
using VkDevice = VkDevice_T*;
using VkPhysicalDevice = VkPhysicalDevice_T*;
using VkQueue = VkQueue_T*;
using VkInstance = VkInstance_T*;
using VkImage = VkImage_T*;
using VkImageView = VkImageView_T*;
using VkDeviceMemory = VkDeviceMemory_T*;
using VkBuffer = VkBuffer_T*;
using VkSampler = VkSampler_T*;
using VkRenderPass = VkRenderPass_T*;
using VkFramebuffer = VkFramebuffer_T*;
using VkCommandBuffer = VkCommandBuffer_T*;
using VkPipeline = VkPipeline_T*;
using VkPipelineLayout = VkPipelineLayout_T*;
using VkDescriptorSetLayout = VkDescriptorSetLayout_T*;
using VkDescriptorPool = VkDescriptorPool_T*;
using VkDescriptorSet = VkDescriptorSet_T*;
using VkMemoryPropertyFlags = uint32_t;
using VkExtent2D = struct {
    uint32_t width;
    uint32_t height;
};
#define VK_NULL_HANDLE nullptr
#endif

namespace CustomOverlay {

class VulkanBackend : public RendererBackend {
public:
    VulkanBackend(VkDevice device, VkPhysicalDevice physDevice, VkQueue queue, uint32_t queueFamily);
    virtual ~VulkanBackend();

    // Set dispatch tables for Vulkan function calls (required before Initialize)
    // Uses void* to avoid circular dependency with vulkan_layer.h
    void SetDispatchTable(void* deviceDispatch, void* instanceDispatch);

    bool Initialize(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    bool UpdateFontTexture(int fontTextureWidth, int fontTextureHeight, const uint8_t* fontTextureData) override;
    void Shutdown() override;
    void OnDrawDataChanged() override {
        uploadedGeometry.NoteWholeFrame();
    }
    void OnDrawDataTailChanged(uint32_t unchangedVertices, uint32_t unchangedIndices) override {
        uploadedGeometry.NoteTailFrame(unchangedVertices, unchangedIndices);
    }

    // Called with render pass when it becomes available (swapchain created)
    bool CreatePipelineForRenderPass(VkRenderPass renderPass);

    void Render(const std::vector<DrawVertex>& vertices, const std::vector<uint16_t>& indices,
                const std::vector<DrawCommand>& commands, int viewportWidth, int viewportHeight) override;

    // Vulkan-specific: Set command buffer and render pass info before rendering
    void SetRenderContext(VkCommandBuffer cmdBuffer, VkRenderPass renderPass, VkFramebuffer framebuffer,
                          VkExtent2D extent, bool clearTransparent = false);
    VkRect2D GetLastRenderBounds() const {
        return lastRenderBounds;
    }
    // The clean copies that carry the overlay too (RendererBackend::SetMirrorRenderTargets): framebuffers of
    // `mirrorRenderPass`, which has to be compatible with the render pass of SetRenderContext (same attachment
    // format and samples) so the same pipelines draw into it. Render ends the caller's render pass, draws the same
    // commands into each mirror in a render pass of its own and leaves the last one open: the caller's
    // vkCmdEndRenderPass closes it.
    void SetMirrorRenderTargets(const MirrorTargets& targets) override {
        mirrorTargets = targets;
    }
    void SetMirrorRenderPass(VkRenderPass renderPass) {
        mirrorRenderPass = renderPass;
    }
    // Mirrors the last Render drew into.
    uint32_t LastMirrorsDrawn() const {
        return lastMirrorsDrawn;
    }

private:
    bool CreateDescriptorSetLayout();
    bool CreatePipelineLayout();
    bool CreatePipeline(VkRenderPass renderPass);
    bool CreateFontTexture(int width, int height, const uint8_t* data);
    // Everything a draw needs of one font atlas.
    struct FontAtlasResources {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
        VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    };
    bool CreateFontAtlas(int width, int height, const uint8_t* data, FontAtlasResources& atlas);
    bool UploadFontImage(int width, int height, const uint8_t* data, FontAtlasResources& atlas);
    bool CreateFontAtlasDescriptorSet(FontAtlasResources& atlas);
    void DestroyFontAtlas(FontAtlasResources& atlas);
    bool CreateBuffers();
    uint32_t FindMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties);

    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex = 0;

    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipeline pipelineSolid = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;

    FontAtlasResources fontAtlas;

    // Per-frame buffer pool — prevents CPU/GPU data race on host-visible buffers.
    // The index is free-running, so the pool is only safe while fewer overlay
    // submissions are in flight than it has entries. Public because it is the
    // hard ceiling on the Vulkan layer's submission ring: the layer asserts
    // ce::overlay_submit_queue_policy::kMaxSubmissionSlots against it. Each
    // entry is a small host-visible vertex/index pair, so depth here is cheap.
public:
    static constexpr int kFramePoolSize = 32;
    UploadSlotGeometry uploadedGeometry{kFramePoolSize};

private:
    RetiredFontAtlases<FontAtlasResources, kFramePoolSize> retiredFontAtlases;
    VkBuffer vertexBuffer[kFramePoolSize] = {};
    VkDeviceMemory vertexMemory[kFramePoolSize] = {};
    VkBuffer indexBuffer[kFramePoolSize] = {};
    VkDeviceMemory indexMemory[kFramePoolSize] = {};

    void* vertexBufferPtr[kFramePoolSize] = {};
    void* indexBufferPtr[kFramePoolSize] = {};
    size_t vertexBufferSize[kFramePoolSize] = {};
    size_t indexBufferSize[kFramePoolSize] = {};
    std::atomic<int> frameIdx{0};

    // Current render context
    VkCommandBuffer currentCmdBuffer = VK_NULL_HANDLE;
    VkRenderPass currentRenderPass = VK_NULL_HANDLE;
    VkFramebuffer currentFramebuffer = VK_NULL_HANDLE;
    VkExtent2D currentExtent = {};
    VkRect2D lastRenderBounds = {};
    bool clearTransparentTarget = false;
    MirrorTargets mirrorTargets;
    VkRenderPass mirrorRenderPass = VK_NULL_HANDLE;
    uint32_t lastMirrorsDrawn = 0;

    // Dispatch tables (casted from void* in .cpp to avoid circular dependency)
    void* deviceDispatch = nullptr;    // DeviceDispatch*
    void* instanceDispatch = nullptr;  // InstanceDispatch*

    bool initialized = false;
    bool pipelineCreated = false;
};

}  // namespace CustomOverlay

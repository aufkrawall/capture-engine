#include <algorithm>

#include "vulkan_layer_internal.h"

// The object hooks that name the swapchain image a submit is drawing into.
//
// `ce::vulkan_pre_third_party::TargetTracker` resolves that image two ways, and
// this file feeds the exact one: a command buffer whose render pass or dynamic
// rendering was bound to a view of a tracked swapchain image. Without it the
// tracker falls back to the acquire FIFO, which is only unambiguous on a device
// with a single swapchain.
//
// Every hook forwards first and records after, except the destroy hooks, which
// drop the handle before the driver may recycle it.
//
// A command buffer carries no device, but it does not usually need one: a
// VkCommandBuffer is a dispatchable handle whose loader dispatch key is its
// device's, so `VulkanLayerState::GetDispatchForCommandBuffer` resolves the entry
// point the same way a VkQueue resolves its own. No per-buffer table, no lock, and
// nothing that can saturate and start dropping render passes.
//
// That identity is not guaranteed - a layer above CE that wraps VkCommandBuffer, or
// an ICD that stamps its own dispatch table, hides the key - so the allocation hook
// below records which device produced each buffer and the resolution falls back to
// it, then to the sole registered device. A recording call is never dropped while
// an answer exists: dropping vkCmdBeginRenderPass would leave a render target this
// feature resolves nothing against.
//
// Recording entry points are skipped entirely while no exclusion is configured,
// which is one relaxed load away from forwarding.

namespace {

constexpr uint32_t kMaxRenderingColorViews = 8;

DeviceDispatch* CommandBufferDispatch(VkCommandBuffer commandBuffer) {
    if (commandBuffer == VK_NULL_HANDLE)
        return nullptr;
    return VulkanLayerState::Get().GetDispatchForCommandBuffer(commandBuffer);
}

// True when a recording hook has to record anything at all.
bool RecordsTargets() {
    return ce::vulkan_pre_third_party::ExclusionConfigured();
}

}  // namespace

// ---------------------------------------------------------------------------
// Swapchain image views and the framebuffers built over them
// ---------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
                                                        const VkAllocationCallbacks* pAllocator,
                                                        VkImageView* pView) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateImageView)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = disp->fp_vkCreateImageView(device, pCreateInfo, pAllocator, pView);
    if (result == VK_SUCCESS && pView && pCreateInfo)
        ce::vulkan_pre_third_party::NoteImageViewCreated(*pView, pCreateInfo->image);
    return result;
}

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyImageView(VkDevice device, VkImageView view,
                                                      const VkAllocationCallbacks* pAllocator) {
    // Before the down-call: the driver may hand this handle value to the next
    // create, and a stale view would then name the wrong image.
    ce::vulkan_pre_third_party::NoteImageViewDestroyed(view);
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (disp && disp->fp_vkDestroyImageView)
        disp->fp_vkDestroyImageView(device, view, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateFramebuffer(VkDevice device,
                                                          const VkFramebufferCreateInfo* pCreateInfo,
                                                          const VkAllocationCallbacks* pAllocator,
                                                          VkFramebuffer* pFramebuffer) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateFramebuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = disp->fp_vkCreateFramebuffer(device, pCreateInfo, pAllocator, pFramebuffer);
    if (result == VK_SUCCESS && pFramebuffer && pCreateInfo)
        ce::vulkan_pre_third_party::NoteFramebufferCreated(*pFramebuffer, pCreateInfo->pAttachments,
                                                           pCreateInfo->attachmentCount);
    return result;
}

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                        const VkAllocationCallbacks* pAllocator) {
    ce::vulkan_pre_third_party::NoteFramebufferDestroyed(framebuffer);
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (disp && disp->fp_vkDestroyFramebuffer)
        disp->fp_vkDestroyFramebuffer(device, framebuffer, pAllocator);
}

// ---------------------------------------------------------------------------
// Command buffers: the binding a fresh, reset or freed buffer does not have
// ---------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAllocateCommandBuffers(VkDevice device,
                                                               const VkCommandBufferAllocateInfo* pAllocateInfo,
                                                               VkCommandBuffer* pCommandBuffers) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkAllocateCommandBuffers)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = disp->fp_vkAllocateCommandBuffers(device, pAllocateInfo, pCommandBuffers);
    if (result != VK_SUCCESS || !pCommandBuffers || !pAllocateInfo || pAllocateInfo->commandBufferCount == 0)
        return result;
    // The device each buffer belongs to, recorded unconditionally: a layer above CE
    // that wraps VkCommandBuffer hides the loader dispatch key the recording entry
    // points resolve through, and this is the only exact answer left.
    for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i)
        VulkanLayerState::Get().RegisterCommandBufferOwner(pCommandBuffers[i], device);
    if (RecordsTargets()) {
        // An allocation hands back a buffer with nothing recorded in it, so
        // whatever the handle value meant before cannot survive.
        for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i)
            ce::vulkan_pre_third_party::NoteCommandBufferReset(pCommandBuffers[i]);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL Capture_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
                                                        uint32_t commandBufferCount,
                                                        const VkCommandBuffer* pCommandBuffers) {
    if (pCommandBuffers) {
        for (uint32_t i = 0; i < commandBufferCount; ++i)
            VulkanLayerState::Get().UnregisterCommandBufferOwner(pCommandBuffers[i]);
        if (RecordsTargets())
            ce::vulkan_pre_third_party::NoteCommandBuffersFreed(pCommandBuffers, commandBufferCount);
    }
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (disp && disp->fp_vkFreeCommandBuffers)
        disp->fp_vkFreeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkBeginCommandBuffer(VkCommandBuffer commandBuffer,
                                                            const VkCommandBufferBeginInfo* pBeginInfo) {
    DeviceDispatch* disp = CommandBufferDispatch(commandBuffer);
    if (!disp || !disp->fp_vkBeginCommandBuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    // The application may only begin on a fresh or reset buffer, so the render
    // target recorded by the previous recording no longer applies.
    if (RecordsTargets())
        ce::vulkan_pre_third_party::NoteCommandBufferReset(commandBuffer);
    return disp->fp_vkBeginCommandBuffer(commandBuffer, pBeginInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkResetCommandBuffer(VkCommandBuffer commandBuffer,
                                                            VkCommandBufferResetFlags flags) {
    DeviceDispatch* disp = CommandBufferDispatch(commandBuffer);
    if (!disp || !disp->fp_vkResetCommandBuffer)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (RecordsTargets())
        ce::vulkan_pre_third_party::NoteCommandBufferReset(commandBuffer);
    return disp->fp_vkResetCommandBuffer(commandBuffer, flags);
}

// ---------------------------------------------------------------------------
// The two render-target bindings a submit can carry
// ---------------------------------------------------------------------------

VKAPI_ATTR void VKAPI_CALL Capture_vkCmdBeginRenderPass(VkCommandBuffer commandBuffer,
                                                        const VkRenderPassBeginInfo* pRenderPassBegin,
                                                        VkSubpassContents contents) {
    DeviceDispatch* disp = CommandBufferDispatch(commandBuffer);
    if (!disp || !disp->fp_vkCmdBeginRenderPass)
        return;
    if (pRenderPassBegin && RecordsTargets())
        ce::vulkan_pre_third_party::NoteRenderPassBegin(commandBuffer, pRenderPassBegin->framebuffer);
    disp->fp_vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
}

VKAPI_ATTR void VKAPI_CALL Capture_vkCmdBeginRendering(VkCommandBuffer commandBuffer,
                                                       const VkRenderingInfo* pRenderingInfo) {
    DeviceDispatch* disp = CommandBufferDispatch(commandBuffer);
    if (!disp || !disp->fp_vkCmdBeginRendering)
        return;
    if (pRenderingInfo && pRenderingInfo->pColorAttachments && pRenderingInfo->colorAttachmentCount > 0 &&
        RecordsTargets()) {
        VkImageView views[kMaxRenderingColorViews] = {};
        const uint32_t viewCount = (std::min)(pRenderingInfo->colorAttachmentCount, kMaxRenderingColorViews);
        for (uint32_t i = 0; i < viewCount; ++i)
            views[i] = pRenderingInfo->pColorAttachments[i].imageView;
        ce::vulkan_pre_third_party::NoteRenderTargetBoundToViews(commandBuffer, views, viewCount);
    }
    disp->fp_vkCmdBeginRendering(commandBuffer, pRenderingInfo);
}

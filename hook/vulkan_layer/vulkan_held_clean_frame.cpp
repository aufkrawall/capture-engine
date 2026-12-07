#include "vulkan_held_clean_frame.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "common/logging/log_meter.h"
#include "hook/capture/screenshot_hook.h"
#include "vulkan_layer_internal.h"

namespace ce::vulkan_held_clean_frame {

namespace {

// The holder between the copy and the reads: TRANSFER_SRC_OPTIMAL at every submission boundary. The overlay's mirror
// render pass loads and leaves it there, so CaptureFrame and the screenshot read it in that layout.
constexpr VkImageLayout kHeldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
// Command buffers for the copy, reused once their release fence signalled. Grows instead of waiting.
constexpr uint32_t kInitialSlots = 3;
constexpr uint32_t kMaxSlots = 16;

struct Slot {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    // Signalled by a fence-only submit after the frame's last read (or its discard): it covers the copy in this
    // command buffer, CE's overlay on the holder and the reads, all earlier on the same queue.
    VkFence fence = VK_NULL_HANDLE;
    bool fenceSubmitted = false;
    // Its fence submit failed: nothing proves the command buffer idle any more, so the slot is never used again.
    bool retired = false;
};

struct Holder {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {0, 0};
    uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    // Creation failed: not retried for this swapchain.
    bool failed = false;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    std::vector<Slot> slots;
    uint32_t nextSlot = 0;
    // One per swapchain image: signalled by that image's copy, waited on by the stage after it. Reused when the
    // image is acquired again - the present that consumed the previous wait chain has executed by then.
    std::vector<VkSemaphore> imageSemaphores;

    // The held frame.
    bool held = false;
    uint32_t heldImageIndex = 0;
    uint32_t heldSlot = 0;
    VkQueue heldQueue = VK_NULL_HANDLE;
    HoldPlan plan;
    uint64_t screenshotRequestId = 0;
    bool hasMetadata = false;
    FrameCaptureMetadata metadata{};
};

struct DeferredSemaphores {
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkSemaphore> semaphores;
};

std::mutex g_mutex;
// Heap entries: Release works on its holder outside the lock while another swapchain's Hold may add one.
std::vector<std::unique_ptr<Holder>> g_holders;
std::vector<DeferredSemaphores> g_deferred;
std::atomic<uint32_t> g_heldCount{0};

Holder* FindLocked(VkDevice device, VkSwapchainKHR swapchain) {
    for (const std::unique_ptr<Holder>& holder : g_holders) {
        if (holder->device == device && holder->swapchain == swapchain)
            return holder.get();
    }
    return nullptr;
}

uint32_t FindDeviceLocalMemoryType(DeviceDispatch* disp, uint32_t typeBits) {
    VulkanLayerState& layer = VulkanLayerState::Get();
    InstanceDispatch* inst = layer.GetInstanceDispatch(layer.GetInstanceFromPhysicalDevice(disp->physicalDevice));
    if (!inst || !inst->fp_vkGetPhysicalDeviceMemoryProperties)
        return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties properties = {};
    inst->fp_vkGetPhysicalDeviceMemoryProperties(disp->physicalDevice, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0 &&
            (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

// Waits for every slot whose fence was submitted (bounded: a lost device must not hang the destroy), then destroys
// everything but the image semaphores, which go to the deferred store.
void DestroyHolder(Holder& holder, DeviceDispatch* disp) {
    if (!disp) {
        holder = Holder();
        return;
    }
    const VkDevice device = holder.device;
    for (Slot& slot : holder.slots) {
        if (slot.fence != VK_NULL_HANDLE && slot.fenceSubmitted && !slot.retired)
            disp->fp_vkWaitForFences(device, 1, &slot.fence, VK_TRUE, 1000ull * 1000ull * 1000ull);
    }
    if (holder.framebuffer != VK_NULL_HANDLE)
        disp->fp_vkDestroyFramebuffer(device, holder.framebuffer, nullptr);
    if (holder.renderPass != VK_NULL_HANDLE)
        disp->fp_vkDestroyRenderPass(device, holder.renderPass, nullptr);
    if (holder.view != VK_NULL_HANDLE)
        disp->fp_vkDestroyImageView(device, holder.view, nullptr);
    if (holder.image != VK_NULL_HANDLE)
        disp->fp_vkDestroyImage(device, holder.image, nullptr);
    if (holder.memory != VK_NULL_HANDLE)
        disp->fp_vkFreeMemory(device, holder.memory, nullptr);
    for (Slot& slot : holder.slots) {
        if (slot.fence != VK_NULL_HANDLE)
            disp->fp_vkDestroyFence(device, slot.fence, nullptr);
    }
    if (holder.commandPool != VK_NULL_HANDLE)
        disp->fp_vkDestroyCommandPool(device, holder.commandPool, nullptr);
    std::vector<VkSemaphore> semaphores;
    for (VkSemaphore semaphore : holder.imageSemaphores) {
        if (semaphore != VK_NULL_HANDLE)
            semaphores.push_back(semaphore);
    }
    if (!semaphores.empty())
        g_deferred.push_back({device, holder.swapchain, std::move(semaphores)});
    if (holder.held)
        g_heldCount.fetch_sub(1, std::memory_order_relaxed);
    holder = Holder();
}

bool AddSlot(Holder& holder, DeviceDispatch* disp) {
    VkCommandBufferAllocateInfo allocateInfo = {};
    allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocateInfo.commandPool = holder.commandPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    Slot slot;
    if (disp->fp_vkAllocateCommandBuffers(holder.device, &allocateInfo, &slot.commandBuffer) != VK_SUCCESS)
        return false;
    VkFenceCreateInfo fenceInfo = {};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (disp->fp_vkCreateFence(holder.device, &fenceInfo, nullptr, &slot.fence) != VK_SUCCESS) {
        disp->fp_vkFreeCommandBuffers(holder.device, holder.commandPool, 1, &slot.commandBuffer);
        return false;
    }
    holder.slots.push_back(slot);
    return true;
}

bool CreateHolder(Holder& holder, DeviceDispatch* disp, uint32_t imageCount) {
    const VkDevice device = holder.device;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - Vulkan structs require zero initialization before their enum fields are assigned
    VkImageCreateInfo imageInfo = {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = holder.format;
    imageInfo.extent = {holder.extent.width, holder.extent.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage =
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (disp->fp_vkCreateImage(device, &imageInfo, nullptr, &holder.image) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements = {};
    disp->fp_vkGetImageMemoryRequirements(device, holder.image, &requirements);
    const uint32_t memoryType = FindDeviceLocalMemoryType(disp, requirements.memoryTypeBits);
    if (memoryType == UINT32_MAX)
        return false;
    VkMemoryAllocateInfo allocation = {};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    if (disp->fp_vkAllocateMemory(device, &allocation, nullptr, &holder.memory) != VK_SUCCESS)
        return false;
    if (disp->fp_vkBindImageMemory(device, holder.image, holder.memory, 0) != VK_SUCCESS)
        return false;

    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = holder.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = holder.format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (disp->fp_vkCreateImageView(device, &viewInfo, nullptr, &holder.view) != VK_SUCCESS)
        return false;

    // Compatible with the overlay's render pass (one attachment of the swapchain's format, one sample), so the
    // overlay's pipelines draw in it; only the layouts differ: the holder comes from the copy and goes to the reads.
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - Vulkan structs require zero initialization before their enum fields are assigned
    VkAttachmentDescription attachment = {};
    attachment.format = holder.format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = kHeldLayout;
    attachment.finalLayout = kHeldLayout;
    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    VkSubpassDependency dependencies[2] = {};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo renderPassInfo = {};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassInfo.attachmentCount = 1;
    renderPassInfo.pAttachments = &attachment;
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 2;
    renderPassInfo.pDependencies = dependencies;
    if (disp->fp_vkCreateRenderPass(device, &renderPassInfo, nullptr, &holder.renderPass) != VK_SUCCESS)
        return false;

    VkFramebufferCreateInfo framebufferInfo = {};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = holder.renderPass;
    framebufferInfo.attachmentCount = 1;
    framebufferInfo.pAttachments = &holder.view;
    framebufferInfo.width = holder.extent.width;
    framebufferInfo.height = holder.extent.height;
    framebufferInfo.layers = 1;
    if (disp->fp_vkCreateFramebuffer(device, &framebufferInfo, nullptr, &holder.framebuffer) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = holder.queueFamilyIndex;
    if (disp->fp_vkCreateCommandPool(device, &poolInfo, nullptr, &holder.commandPool) != VK_SUCCESS)
        return false;
    for (uint32_t i = 0; i < kInitialSlots; ++i) {
        if (!AddSlot(holder, disp))
            return false;
    }
    holder.imageSemaphores.assign(imageCount, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semaphoreInfo = {};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (VkSemaphore& semaphore : holder.imageSemaphores) {
        if (disp->fp_vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS)
            return false;
    }
    return true;
}

// The holder of `sd` on `queueFamilyIndex`, built on first use. A swapchain handle is only ever reused after its
// destroy took the old holder (ReleaseForSwapchain), so a live holder always matches its swapchain's geometry.
Holder* EnsureHolderLocked(SwapchainData& sd, DeviceDispatch* disp, uint32_t queueFamilyIndex, const char** reason) {
    if (Holder* existing = FindLocked(sd.device, sd.swapchain)) {
        if (existing->failed) {
            *reason = "the holder image could not be created";
            return nullptr;
        }
        if (existing->queueFamilyIndex == queueFamilyIndex && existing->format == sd.format &&
            existing->extent.width == sd.extent.width && existing->extent.height == sd.extent.height &&
            existing->imageSemaphores.size() == sd.imageCount) {
            return existing;
        }
        *reason = "the holder was built for another queue family or geometry";
        return nullptr;
    }
    g_holders.push_back(std::make_unique<Holder>());
    Holder& holder = *g_holders.back();
    holder.device = sd.device;
    holder.swapchain = sd.swapchain;
    holder.format = sd.format;
    holder.extent = sd.extent;
    holder.queueFamilyIndex = queueFamilyIndex;
    if (!CreateHolder(holder, disp, sd.imageCount)) {
        LayerLog("Vulkan Layer: [Warn] Could not create the held clean frame of swapchain 0x%llx (%ux%u format=%d); "
                 "its clean copies stay without CE's overlay",
                 LayerLogHandle(sd.swapchain), sd.extent.width, sd.extent.height, static_cast<int>(sd.format));
        DestroyHolder(holder, disp);
        // Kept as an empty entry with no image: a failed creation is not retried every frame.
        holder.device = sd.device;
        holder.swapchain = sd.swapchain;
        holder.failed = true;
        *reason = "the holder image could not be created";
        return nullptr;
    }
    LayerLog("Vulkan Layer: Held clean frame created for swapchain 0x%llx (%ux%u format=%d family=%u images=%u)",
             LayerLogHandle(sd.swapchain), sd.extent.width, sd.extent.height, static_cast<int>(sd.format), queueFamilyIndex,
             sd.imageCount);
    return &holder;
}

// A slot whose previous frame's GPU use is over, or -1. Never waits: the caller is inside the game's present.
int AcquireSlotLocked(Holder& holder, DeviceDispatch* disp) {
    const uint32_t count = static_cast<uint32_t>(holder.slots.size());
    for (uint32_t attempt = 0; attempt < count; ++attempt) {
        const uint32_t index = (holder.nextSlot + attempt) % count;
        Slot& slot = holder.slots[index];
        if (slot.retired)
            continue;
        if (slot.fenceSubmitted &&
            disp->fp_vkWaitForFences(holder.device, 1, &slot.fence, VK_TRUE, 0) != VK_SUCCESS) {
            continue;
        }
        holder.nextSlot = (index + 1) % count;
        return static_cast<int>(index);
    }
    if (count >= kMaxSlots || !AddSlot(holder, disp))
        return -1;
    LayerLog("Vulkan Layer: Held clean frame command ring grew to %zu slots for a GPU backlog", holder.slots.size());
    return static_cast<int>(count);
}

bool RecordCopy(DeviceDispatch* disp, VkCommandBuffer cmd, VkImage source, const Holder& holder) {
    if (disp->fp_vkResetCommandBuffer(cmd, 0) != VK_SUCCESS)
        return false;
    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (disp->fp_vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS)
        return false;
    VkImageMemoryBarrier before[2] = {};
    before[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    before[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    before[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    before[0].oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    before[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    before[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[0].image = source;
    before[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // The previous frame's contents are overwritten whole. ALL_COMMANDS orders the copy behind that frame's reads,
    // which were submitted earlier to this same queue.
    before[1] = before[0];
    before[1].srcAccessMask = 0;
    before[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    before[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    before[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    before[1].image = holder.image;
    disp->fp_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                  nullptr, 0, nullptr, 2, before);
    VkImageCopy region = {};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {holder.extent.width, holder.extent.height, 1};
    disp->fp_vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, holder.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier after[2] = {before[0], before[1]};
    after[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    after[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    after[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    after[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    after[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    after[1].newLayout = kHeldLayout;
    disp->fp_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                                  nullptr, 0, nullptr, 2, after);
    return disp->fp_vkEndCommandBuffer(cmd) == VK_SUCCESS;
}

// The fence-only submit that closes a held frame: signalled once everything submitted to `queue` before it - the
// copy, CE's overlay on the holder, the reads - has completed.
void SubmitSlotFence(DeviceDispatch* disp, VkQueue queue, Holder& holder, uint32_t slotIndex) {
    if (slotIndex >= holder.slots.size())
        return;
    Slot& slot = holder.slots[slotIndex];
    VkResult result = VK_ERROR_UNKNOWN;
    {
        ScopedBorrowedQueueSubmission guard(queue);
        result = disp->fp_vkQueueSubmit(queue, 0, nullptr, slot.fence);
    }
    slot.fenceSubmitted = result == VK_SUCCESS;
    if (result != VK_SUCCESS) {
        slot.retired = true;
        LayerLog("Vulkan Layer: [Warn] Held clean frame fence submit failed (result=%d slot=%u); slot retired",
                 static_cast<int>(result), slotIndex);
    }
}

}  // namespace

bool AnyHeld() {
    return g_heldCount.load(std::memory_order_relaxed) != 0;
}

void NotePresentQueue(SwapchainData& sd, VkQueue queue) {
    sd.lastPresentQueue.store(queue, std::memory_order_relaxed);
}

bool IsPresentQueue(const SwapchainData& sd, VkQueue queue) {
    return queue != VK_NULL_HANDLE && sd.lastPresentQueue.load(std::memory_order_relaxed) == queue;
}

bool Hold(SwapchainData& sd, VkQueue queue, uint32_t imageIndex, const VkSemaphore* waits, uint32_t waitCount,
          const HeldConsumers& consumers, VkSemaphore* signaled, const char** reason) {
    *signaled = VK_NULL_HANDLE;
    *reason = nullptr;
    VulkanLayerState& layer = VulkanLayerState::Get();
    DeviceDispatch* disp = layer.GetDeviceDispatch(sd.device);
    const uint32_t queueFamilyIndex = layer.GetQueueFamilyIndex(queue);
    if (!disp || queueFamilyIndex == VK_QUEUE_FAMILY_IGNORED || imageIndex >= sd.images.size() ||
        imageIndex >= sd.imageCount) {
        *reason = "the swapchain image or its queue is unknown";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    Holder* holder = EnsureHolderLocked(sd, disp, queueFamilyIndex, reason);
    if (!holder)
        return false;
    if (holder->held) {
        *reason = "an earlier frame is still held";
        return false;
    }
    const int slotIndex = AcquireSlotLocked(*holder, disp);
    if (slotIndex < 0) {
        *reason = "every copy slot is still in flight";
        return false;
    }
    Slot& slot = holder->slots[static_cast<uint32_t>(slotIndex)];
    if (!RecordCopy(disp, slot.commandBuffer, sd.images[imageIndex], *holder)) {
        *reason = "recording the copy failed";
        return false;
    }
    if (slot.fenceSubmitted && disp->fp_vkResetFences(holder->device, 1, &slot.fence) != VK_SUCCESS) {
        *reason = "resetting the slot fence failed";
        return false;
    }
    slot.fenceSubmitted = false;

    VkPipelineStageFlags waitStages[8];
    const uint32_t stageCount = waitCount < 8 ? waitCount : 8;
    for (uint32_t i = 0; i < stageCount; ++i)
        waitStages[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSemaphore signal = holder->imageSemaphores[imageIndex];
    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = stageCount;
    submit.pWaitSemaphores = stageCount ? waits : nullptr;
    submit.pWaitDstStageMask = stageCount ? waitStages : nullptr;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot.commandBuffer;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &signal;
    VkResult result = VK_ERROR_UNKNOWN;
    {
        ScopedBorrowedQueueSubmission guard(queue);
        result = disp->fp_vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    }
    if (result != VK_SUCCESS) {
        // The command buffer was never queued, so the slot stays free; its fence is unsignalled and unsubmitted.
        *reason = "the copy submit failed";
        return false;
    }
    holder->held = true;
    holder->heldImageIndex = imageIndex;
    holder->heldSlot = static_cast<uint32_t>(slotIndex);
    holder->heldQueue = queue;
    holder->plan = consumers.plan;
    holder->screenshotRequestId = consumers.screenshotRequestId;
    holder->hasMetadata = consumers.metadata != nullptr;
    holder->metadata = consumers.metadata ? *consumers.metadata : FrameCaptureMetadata{};
    g_heldCount.fetch_add(1, std::memory_order_relaxed);
    *signaled = signal;
    return true;
}

bool MirrorFor(const SwapchainData& sd, uint32_t imageIndex, VulkanOverlayMirror* mirror) {
    if (!AnyHeld())
        return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    const Holder* holder = FindLocked(sd.device, sd.swapchain);
    if (!holder || !holder->held || holder->heldImageIndex != imageIndex)
        return false;
    mirror->framebuffer = holder->framebuffer;
    mirror->renderPass = holder->renderPass;
    mirror->format = holder->format;
    mirror->extent = holder->extent;
    mirror->queueFamilyIndex = holder->queueFamilyIndex;
    return true;
}

bool Release(SwapchainData& sd, VkQueue queue, uint32_t imageIndex, SharedMemoryLayout* sharedMemory,
             bool overlayShown, bool overlayRendered, bool mirrorDrawn, const VkSemaphore** waits,
             uint32_t* waitCount, VkSemaphore* chainStorage) {
    if (!AnyHeld())
        return false;
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(sd.device);
    if (!disp)
        return false;
    // Taken out of the table under the lock; the GPU work below runs without it. Only this swapchain's present
    // touches a held frame, and the application does not destroy a swapchain while presenting it.
    Holder* holder = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        holder = FindLocked(sd.device, sd.swapchain);
        if (!holder || !holder->held)
            return false;
        holder->held = false;
        g_heldCount.fetch_sub(1, std::memory_order_relaxed);
    }
    const ReleaseAction action =
        PlanRelease(true, holder->heldImageIndex, imageIndex, holder->heldQueue == queue);
    bool modified = false;
    bool videoRead = false;
    bool screenshotRead = false;
    if (action == ReleaseAction::kRead) {
        if (holder->plan.video && sharedMemory) {
            const FrameCaptureMetadata* metadata = holder->hasMetadata ? &holder->metadata : nullptr;
            VkSemaphore captureDone = VK_NULL_HANDLE;
            bool captureStateMissing = false;
            videoRead = CaptureFrame(sd.device, sd.swapchain, queue, holder->image, imageIndex, *waits, *waitCount,
                                     &captureDone, &captureStateMissing, metadata, kHeldLayout);
            if (!videoRead && captureStateMissing) {
                InitializeCapture(sd.device, sd.swapchain, sd.format, sd.colorSpace, sd.extent, sd.imageCount);
                captureStateMissing = false;
                videoRead = CaptureFrame(sd.device, sd.swapchain, queue, holder->image, imageIndex, *waits,
                                         *waitCount, &captureDone, &captureStateMissing, metadata, kHeldLayout);
            }
            if (videoRead && captureDone != VK_NULL_HANDLE) {
                *chainStorage = captureDone;
                *waits = chainStorage;
                *waitCount = 1;
                modified = true;
            }
        }
        if (holder->plan.screenshot && sharedMemory && holder->screenshotRequestId != 0) {
            screenshotRead = TakeVulkanScreenshot(disp, sd.device, queue, holder->image, holder->extent.width,
                                                  holder->extent.height, holder->format, sd.colorSpace, *waits,
                                                  *waitCount, sharedMemory, holder->screenshotRequestId,
                                                  VK_NULL_HANDLE, kHeldLayout);
            if (screenshotRead) {
                *waits = nullptr;
                *waitCount = 0;
                modified = true;
            } else {
                CompleteScreenshotRequest(sharedMemory, holder->screenshotRequestId, ScreenshotRequestStatus::Failed,
                                          ERROR_READ_FAULT);
            }
        }
    } else if (holder->plan.screenshot && sharedMemory && holder->screenshotRequestId != 0) {
        CompleteScreenshotRequest(sharedMemory, holder->screenshotRequestId, ScreenshotRequestStatus::Failed,
                                  ERROR_READ_FAULT);
    }
    // Closes the frame on the queue that copied it: in the read case that is this present's queue.
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        SubmitSlotFence(disp, holder->heldQueue, *holder, holder->heldSlot);
    }

    const char* withoutOverlay = WithoutOverlayReason(overlayShown, overlayRendered, mirrorDrawn);
    static ce::log_meter::ChangeGate s_releaseGate;
    const uint32_t flags = (action == ReleaseAction::kRead ? 1u : 0u) | (mirrorDrawn ? 2u : 0u) |
                           (videoRead ? 4u : 0u) | (screenshotRead ? 8u : 0u);
    const ce::log_meter::ChangeGate::Verdict verdict =
        s_releaseGate.Observe(ce::log_meter::FieldKey(sd.swapchain, flags, holder->plan.video, holder->plan.screenshot));
    if (verdict) {
        const ce::log_meter::SuppressedNote note(verdict.suppressed);
        if (action != ReleaseAction::kRead) {
            LayerLog("Vulkan Layer: [Warn] Held clean frame of swapchain 0x%llx image %u discarded at the present of "
                     "image %u (queue %s) - this frame is not recorded%s",
                     LayerLogHandle(sd.swapchain), holder->heldImageIndex, imageIndex,
                     holder->heldQueue == queue ? "same" : "changed", note.c_str());
        } else if (withoutOverlay) {
            LayerLog("Vulkan Layer: Held clean frame of swapchain 0x%llx image %u recorded without CE's overlay: %s "
                     "(video=%d screenshot=%d)%s",
                     LayerLogHandle(sd.swapchain), imageIndex, withoutOverlay, videoRead ? 1 : 0, screenshotRead ? 1 : 0,
                     note.c_str());
        } else {
            LayerLog("Vulkan Layer: CE's overlay drawn onto the clean pre-third-party copy of swapchain 0x%llx image %u "
                     "(video=%d screenshot=%d)%s",
                     LayerLogHandle(sd.swapchain), imageIndex, videoRead ? 1 : 0, screenshotRead ? 1 : 0, note.c_str());
        }
    }
    return modified;
}

void ReleaseForSwapchain(VkDevice device, VkSwapchainKHR swapchain) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_holders.begin(); it != g_holders.end();) {
        Holder& holder = **it;
        if (holder.device != device || holder.swapchain != swapchain) {
            ++it;
            continue;
        }
        // A frame copied but never presented: nothing fenced it yet.
        if (holder.held && disp && holder.heldQueue != VK_NULL_HANDLE)
            SubmitSlotFence(disp, holder.heldQueue, holder, holder.heldSlot);
        if (holder.image != VK_NULL_HANDLE)
            LayerLog("Vulkan Layer: Releasing the held clean frame of swapchain 0x%llx before the driver destroys it",
                     LayerLogHandle(swapchain));
        DestroyHolder(holder, disp);
        it = g_holders.erase(it);
    }
}

void DestroyDeferredSemaphores(VkDevice device, VkSwapchainKHR swapchain) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto it = g_deferred.begin(); it != g_deferred.end();) {
        if (it->device != device || (swapchain != VK_NULL_HANDLE && it->swapchain != swapchain)) {
            ++it;
            continue;
        }
        if (disp) {
            for (VkSemaphore semaphore : it->semaphores)
                disp->fp_vkDestroySemaphore(device, semaphore, nullptr);
        }
        it = g_deferred.erase(it);
    }
}

void CleanupDevice(VkDevice device) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto it = g_holders.begin(); it != g_holders.end();) {
            if ((*it)->device != device) {
                ++it;
                continue;
            }
            DestroyHolder(**it, disp);
            it = g_holders.erase(it);
        }
    }
    DestroyDeferredSemaphores(device, VK_NULL_HANDLE);
}

}  // namespace ce::vulkan_held_clean_frame

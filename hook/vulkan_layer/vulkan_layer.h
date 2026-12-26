/**
 * Vulkan Layer - Global State and Dispatch Management
 */

#pragma once

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>
#include <atomic>
#include <memory>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/graphics/mip_bias_limits.h"
#include "common/graphics/sharpen_policy.h"
#include "vulkan_capture_transport_policy.h"
#include "vulkan_post_process_settings.h"
#include "vulkan_final_output_capture.h"
#include "vulkan_instance_registry.h"
#include "vulkan_queue_depth_pacing_policy.h"

struct SharedMemoryLayout;
struct FrameCaptureMetadata;

// Reentrancy guard shared with other hooks
extern thread_local bool g_InPresentHook;

// Dispatch table for instance-level functions
struct InstanceDispatch {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr fp_vkGetInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance fp_vkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices fp_vkEnumeratePhysicalDevices = nullptr;
    // A Vulkan 1.1 application may take its physical devices from the device
    // group enumeration only, so both entry points have to feed the ownership
    // map that vkCreateDevice depends on.
    PFN_vkEnumeratePhysicalDeviceGroups fp_vkEnumeratePhysicalDeviceGroups = nullptr;
    PFN_vkEnumeratePhysicalDeviceGroups fp_vkEnumeratePhysicalDeviceGroupsKHR = nullptr;
    PFN_vkGetPhysicalDeviceProperties fp_vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 fp_vkGetPhysicalDeviceProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures fp_vkGetPhysicalDeviceFeatures = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 fp_vkGetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 fp_vkGetPhysicalDeviceFormatProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties fp_vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties fp_vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateDevice fp_vkCreateDevice = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties fp_vkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkDestroySurfaceKHR fp_vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fp_vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR fp_vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fp_vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fp_vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
#ifdef VK_USE_PLATFORM_WIN32_KHR
    PFN_vkCreateWin32SurfaceKHR fp_vkCreateWin32SurfaceKHR = nullptr;
#endif
    // The instance belongs to a D3D12-on-Vulkan runtime (VkApplicationInfo::pEngineName "vkd3d"), whose
    // D3D12 consumers can only reach flip metering through CE (vulkan_flip_metering_bridge_policy.h).
    bool d3d12TranslationEngine = false;
};

// Dispatch table for device-level functions
struct DeviceDispatch {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    // Graphics queue CE asked for on top of the game's own at device creation,
    // so the overlay has somewhere to submit when the game presents from a
    // non-graphics queue. VK_NULL_HANDLE when no spare queue existed.
    VkQueue overlayQueue = VK_NULL_HANDLE;
    uint32_t overlayQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bool captureInteropEnabled = false;
    bool samplerAnisotropyEnabled = false;
    bool formatFeatureFlags2Available = false;
    bool storageImageReadWithoutFormatAvailable = false;
    bool storageImageWriteWithoutFormatAvailable = false;
    // The application enabled VK_NV_present_metering on this device, so a frame
    // generator running on it places its generated images itself. Diagnostic
    // only: CE never schedules presents on such a device - see
    // vulkan_present_metering_policy.h for the measurement that retired the
    // VK_EXT_present_timing attempt.
    bool applicationEnabledPresentMetering = false;
    // CE enabled VK_NV_present_metering on this D3D12 translation device to carry the D3D12 runtime's
    // flip metering (vulkan_flip_metering_bridge.h).
    bool flipMeteringBridgeEnabled = false;
    PFN_vkSetLatencyMarkerNV fp_vkSetLatencyMarkerNV = nullptr;
    // CE enabled VK_KHR_present_id + VK_KHR_present_wait on this device for `backbuffer_count`
    // queue-depth pacing (vulkan_queue_depth_pacing_policy.h).
    bool queueDepthPacingEnabled = false;
    PFN_vkWaitForPresentKHR fp_vkWaitForPresentKHR = nullptr;
    float maxSamplerAnisotropy = 1.0f;
    float maxSamplerLodBias = 0.0f;
    PFN_vkGetDeviceProcAddr fp_vkGetDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice fp_vkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue fp_vkGetDeviceQueue = nullptr;
    PFN_vkGetDeviceQueue2 fp_vkGetDeviceQueue2 = nullptr;
    PFN_vkQueueSubmit fp_vkQueueSubmit = nullptr;
    // fp_vkQueueSubmit under the lock of a queue borrowed from the game. For the overlay backend, which submits on the
    // layer's behalf but is also compiled into the hook DLL, where the layer's functions do not exist.
    VkResult (*submitSerialized)(const DeviceDispatch& dispatch, VkQueue queue, const VkSubmitInfo& submit,
                                 VkFence fence) = nullptr;
    PFN_vkQueueSubmit2 fp_vkQueueSubmit2 = nullptr;
    PFN_vkQueueSubmit2KHR fp_vkQueueSubmit2KHR = nullptr;
    PFN_vkQueueWaitIdle fp_vkQueueWaitIdle = nullptr;
    PFN_vkDeviceWaitIdle fp_vkDeviceWaitIdle = nullptr;
    PFN_vkAllocateMemory fp_vkAllocateMemory = nullptr;
    PFN_vkFreeMemory fp_vkFreeMemory = nullptr;
    PFN_vkMapMemory fp_vkMapMemory = nullptr;
    PFN_vkUnmapMemory fp_vkUnmapMemory = nullptr;
    PFN_vkBindBufferMemory fp_vkBindBufferMemory = nullptr;
    PFN_vkBindImageMemory fp_vkBindImageMemory = nullptr;
    PFN_vkCreateBuffer fp_vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer fp_vkDestroyBuffer = nullptr;
    PFN_vkCreateImage fp_vkCreateImage = nullptr;
    PFN_vkDestroyImage fp_vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements fp_vkGetImageMemoryRequirements = nullptr;
    PFN_vkGetBufferMemoryRequirements fp_vkGetBufferMemoryRequirements = nullptr;
    PFN_vkCreateImageView fp_vkCreateImageView = nullptr;
    PFN_vkDestroyImageView fp_vkDestroyImageView = nullptr;
    PFN_vkCreateSampler fp_vkCreateSampler = nullptr;
    PFN_vkDestroySampler fp_vkDestroySampler = nullptr;
    PFN_vkCreateFramebuffer fp_vkCreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer fp_vkDestroyFramebuffer = nullptr;
    PFN_vkCreateRenderPass fp_vkCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass fp_vkDestroyRenderPass = nullptr;
    PFN_vkCreateCommandPool fp_vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool fp_vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers fp_vkAllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers fp_vkFreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer fp_vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer fp_vkEndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer fp_vkResetCommandBuffer = nullptr;
    PFN_vkCmdBeginRenderPass fp_vkCmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRendering fp_vkCmdBeginRendering = nullptr;
    PFN_vkCmdEndRenderPass fp_vkCmdEndRenderPass = nullptr;
    PFN_vkCmdBindPipeline fp_vkCmdBindPipeline = nullptr;
    PFN_vkCmdDraw fp_vkCmdDraw = nullptr;
    PFN_vkCmdDrawIndexed fp_vkCmdDrawIndexed = nullptr;
    PFN_vkCmdPushConstants fp_vkCmdPushConstants = nullptr;
    PFN_vkCmdSetViewport fp_vkCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor fp_vkCmdSetScissor = nullptr;
    PFN_vkCmdBindVertexBuffers fp_vkCmdBindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer fp_vkCmdBindIndexBuffer = nullptr;
    PFN_vkCmdCopyImage fp_vkCmdCopyImage = nullptr;
    PFN_vkCmdCopyImageToBuffer fp_vkCmdCopyImageToBuffer = nullptr;
    PFN_vkCmdCopyBufferToImage fp_vkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdBlitImage fp_vkCmdBlitImage = nullptr;
    PFN_vkCmdBindDescriptorSets fp_vkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdPipelineBarrier fp_vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdClearAttachments fp_vkCmdClearAttachments = nullptr;
    PFN_vkCreateFence fp_vkCreateFence = nullptr;
    PFN_vkDestroyFence fp_vkDestroyFence = nullptr;
    PFN_vkWaitForFences fp_vkWaitForFences = nullptr;
    PFN_vkResetFences fp_vkResetFences = nullptr;
    PFN_vkWaitSemaphores fp_vkWaitSemaphores = nullptr;
    PFN_vkCreateQueryPool fp_vkCreateQueryPool = nullptr;
    PFN_vkDestroyQueryPool fp_vkDestroyQueryPool = nullptr;
    PFN_vkCmdResetQueryPool fp_vkCmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp fp_vkCmdWriteTimestamp = nullptr;
    PFN_vkGetQueryPoolResults fp_vkGetQueryPoolResults = nullptr;
    PFN_vkCreateSemaphore fp_vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore fp_vkDestroySemaphore = nullptr;
    PFN_vkCreateSwapchainKHR fp_vkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR fp_vkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR fp_vkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR fp_vkAcquireNextImageKHR = nullptr;
    PFN_vkAcquireNextImage2KHR fp_vkAcquireNextImage2KHR = nullptr;
    PFN_vkQueuePresentKHR fp_vkQueuePresentKHR = nullptr;
    PFN_vkSetLatencySleepModeNV fp_vkSetLatencySleepModeNV = nullptr;
    PFN_vkLatencySleepNV fp_vkLatencySleepNV = nullptr;
    PFN_vkCreateDescriptorSetLayout fp_vkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout fp_vkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool fp_vkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool fp_vkDestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets fp_vkAllocateDescriptorSets = nullptr;
    PFN_vkFreeDescriptorSets fp_vkFreeDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets fp_vkUpdateDescriptorSets = nullptr;
    PFN_vkCreatePipelineLayout fp_vkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout fp_vkDestroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines fp_vkCreateGraphicsPipelines = nullptr;
    PFN_vkCreateComputePipelines fp_vkCreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline fp_vkDestroyPipeline = nullptr;
    PFN_vkCmdDispatch fp_vkCmdDispatch = nullptr;
    PFN_vkCreateShaderModule fp_vkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule fp_vkDestroyShaderModule = nullptr;
#ifdef VK_USE_PLATFORM_WIN32_KHR
    PFN_vkGetMemoryWin32HandleKHR fp_vkGetMemoryWin32HandleKHR = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR fp_vkGetMemoryWin32HandlePropertiesKHR = nullptr;
    PFN_vkGetSemaphoreWin32HandleKHR fp_vkGetSemaphoreWin32HandleKHR = nullptr;
#endif
};

// Prerender limit fence data per device
struct PrerenderFenceData {
    std::vector<VkFence> fences;
    VkDevice device = VK_NULL_HANDLE;
    bool initialized = false;
};

// Swapchain tracking data
struct SwapchainData {
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent = {0, 0};
    VkImageUsageFlags imageUsage = 0;
    // The mode the swapchain was created with, which is CE's overridden one
    // rather than the one the game asked for. The present hook needs it to know
    // whether this swapchain carries a vertical-blank rate contract at all.
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    uint32_t imageCount = 0;
    std::vector<VkImage> images;
    HWND window = nullptr;
    uint32_t currentImageIndex = 0;
    std::atomic<bool> runtimeInitialized{false};
    std::atomic<uint64_t> captureHostGeneration{0};
    ce::vulkan_capture_transport::ReplacedTransport replacedTransport;
    std::atomic<uint32_t> lastAcquireThreadId{0};
    std::atomic<uint64_t> lastAcquireTick{0};
    std::atomic<bool> asyncPresentDetected{false};
    // Graphics queue that produced the image consumed by a non-graphics
    // present queue. Learned from a bounded present-wait sample and relearned
    // if a live swapchain moves to another present queue family.
    std::atomic<VkQueue> prerenderProducerQueue{VK_NULL_HANDLE};
    std::atomic<bool> prerenderOnProducerSubmit{false};
    std::atomic<uint32_t> prerenderTopologySamples{0};
    // Set when the present path re-armed producer-route learning for the
    // current producer/present thread split; cleared once they share a thread.
    std::atomic<bool> prerenderSplitRelearned{false};
    std::atomic<VkQueue> prerenderPresentQueue{VK_NULL_HANDLE};
    std::atomic<uint32_t> prerenderPresentQueueFamily{VK_QUEUE_FAMILY_IGNORED};
    // Last logged frame-generation present-metering state for this swapchain,
    // so activation and multiplier changes are visible without logging a line
    // per present. 0 means nothing has been logged yet.
    std::atomic<uint32_t> presentMeteringLogState{0};
    // One counter per swapchain image, incremented by a successful
    // vkAcquireNextImageKHR. A change proves the presentation engine finished
    // with that image, which is the only evidence available without
    // VK_EXT_swapchain_maintenance1 that a present has executed its semaphore
    // wait - see IsSubmissionSlotReusable in overlay_submit_queue_policy.h.
    std::unique_ptr<std::atomic<uint64_t>[]> imageAcquireGeneration;
    // Set once per swapchain: the sTypes the application chained onto
    // VkPresentInfoKHR. A present-mode selection CE cannot see at creation time
    // would arrive here.
    std::atomic<uint32_t> presentChainLogState{0};
    // Window/monitor facts that decide whether the compositor may let this
    // swapchain flip on its own (presentation_path_policy.h): the
    // signature last logged, and a present counter that re-reads them on a
    // sparse cadence so a window that changes after creation is logged once.
    std::atomic<uint32_t> presentationPathLogState{0};
    std::atomic<uint32_t> presentationPathPresentCount{0};
    // VkSetPresentConfigNV applies to a whole run of subsequent Presents even
    // though only the first call carries the pNext node. Retain that run and
    // multiplier independently of shared Streamline-state publication.
    std::atomic<uint32_t> finalOutputMeteredPresentsRemaining{0};
    std::atomic<uint32_t> finalOutputMeteredBatchSize{0};
    // D3D12 flip-metering bridge: the frame id vkd3d announced for the next present
    // (vkSetLatencyMarkerNV OUT_OF_BAND_PRESENT_START, consumed by that present), and the batch in
    // flight. The last two are touched only on the present path.
    std::atomic<uint64_t> outOfBandPresentFrameId{0};
    uint64_t flipMeteringBatchFrameId = 0;
    bool flipMeteringMetered = false;
    // DLSS/Remix can call vkQueuePresentKHR for every generated image in a CPU
    // burst. Keep a swapchain-local virtual/display-correlated recording clock;
    // the planning mutex is always acquired with try_lock on the Present path.
    VulkanFinalOutputCaptureState finalOutputCapture;
    // A generated output whose pre-third-party capture already consumed the
    // virtual ordinal. The overlay's submit for a frame runs BEFORE that frame's
    // present, so whoever plans the output first owns its timestamp; the present
    // consumes this flag and leaves the clock alone instead of advancing it a
    // second time for the same output.
    std::atomic<bool> preOverlayFinalOutputPlanned{false};
    // The queue of the last present (vulkan_held_clean_frame: a clean frame is held only on it).
    std::atomic<VkQueue> lastPresentQueue{VK_NULL_HANDLE};
    // `backbuffer_count` queue-depth pacing (vulkan_queue_depth_pacing.cpp). Only the present path
    // touches these, and vkQueuePresentKHR is externally synchronized per swapchain.
    ce::vulkan_queue_depth_pacing::SwapchainState queueDepth;
};

// Singleton state manager
class VulkanLayerState {
public:
    static VulkanLayerState& Get();

    void RegisterInstance(VkInstance instance, InstanceDispatch* dispatch);
    void UnregisterInstance(VkInstance instance);
    InstanceDispatch* GetInstanceDispatch(VkInstance instance);

    void RegisterDevice(VkDevice device, DeviceDispatch* dispatch);
    void UnregisterDevice(VkDevice device);
    DeviceDispatch* GetDeviceDispatch(VkDevice device);
    // A VkCommandBuffer is a dispatchable handle the loader stamps with the same
    // dispatch key it stamps onto its device, so the key answers for the buffer
    // with no per-buffer table that could saturate.
    DeviceDispatch* GetDispatchForCommandBuffer(VkCommandBuffer commandBuffer);
    // The device a command buffer was allocated on, recorded by CE's own
    // vkAllocateCommandBuffers hook. A layer above CE that wraps VkCommandBuffer
    // hides the loader's dispatch key, and this is the exact answer that survives
    // it - fixed capacity, because this runs at pool creation and never per frame.
    void RegisterCommandBufferOwner(VkCommandBuffer commandBuffer, VkDevice device);
    void UnregisterCommandBufferOwner(VkCommandBuffer commandBuffer);

    void RegisterQueue(VkQueue queue, VkDevice device, uint32_t familyIndex);
    void UnregisterQueue(VkQueue queue) {
        std::lock_guard<std::recursive_mutex> lock(m_Lock);
        m_Queues.erase(queue);
        m_QueueFamilies.erase(queue);
        m_QueueFlags.erase(queue);
        m_QueueLastSubmitThreadIds.erase(queue);
        m_QueueGraphicsProducerQueues.erase(queue);
        m_QueueGraphicsProducerBoundaries.erase(queue);
        for (auto it = m_PrerenderProducerBoundaryQueues.begin();
             it != m_PrerenderProducerBoundaryQueues.end();) {
            it = (it->second == queue) ? m_PrerenderProducerBoundaryQueues.erase(it) : std::next(it);
        }
    }
    DeviceDispatch* GetDeviceFromQueue(VkQueue queue);
    VkDevice GetVkDeviceFromQueue(VkQueue queue);
    uint32_t GetQueueFamilyIndex(VkQueue queue);
    uint32_t GetQueueFlags(VkQueue queue);
    bool QueueSupportsGraphics(VkQueue queue);
    bool QueueSupportsCompute(VkQueue queue);
    bool QueueSupportsTransfer(VkQueue queue);
    // Any graphics-capable queue the game itself fetched on this device. Only
    // used as the last resort for overlay submission, on hardware that exposes
    // a single graphics queue and therefore leaves CE nothing to reserve.
    VkQueue FindGameGraphicsQueue(VkDevice device);
    // The graphics-capable queue the game itself most recently submitted to on
    // this device - i.e. the queue that produced the image the overlay is about
    // to draw over. Appending the overlay there is in-order; anywhere else is a
    // cross-queue wait. CE's own submissions bypass the layer's wrappers, so
    // they never appear here.
    VkQueue FindLastGameGraphicsSubmitQueue(VkDevice device);
    void NoteQueueSubmit(VkQueue queue);
    uint32_t GetLastSubmitThreadId(VkDevice device);
    // GetTickCount64 of that submission, so a thread mismatch stops counting
    // as async-present evidence once it goes stale
    // (vulkan_present_thread_policy.h).
    uint64_t GetLastSubmitTickMs(VkDevice device);
    uint32_t GetQueueLastSubmitThreadId(VkQueue queue);

    // One-shot present-topology learning. Which queue signals the semaphores a
    // present waits on decides whether CE's overlay - a render pass, so always
    // on a graphics queue - inserts a cross-engine round trip into a path that
    // had none. The map is only written while learning is armed, so the steady
    // state costs one relaxed atomic load per submit; a swapchain recreate
    // re-arms it, which is exactly when a game's present topology can change.
    bool IsLearningPresentTopology() const {
        return m_LearnPresentTopology.load(std::memory_order_relaxed);
    }
    bool IsTrackingPresentDependencies() const {
        return IsLearningPresentTopology() || m_LearnPrerenderBoundaries.load(std::memory_order_relaxed);
    }
    void ArmPresentTopologyLearning();
    void ObservePrerenderPresentQueue(SwapchainData* swapchainData, VkQueue presentQueue);
    // Present-thread fallback when the marker cannot be appended there: learn the
    // producer-submit route again for a render thread that split off late.
    void ObservePrerenderThreadSplit(SwapchainData* swapchainData, VkQueue producerQueue,
                                     uint32_t producerThreadId);
    void NoteSemaphoreDependencies(VkQueue queue, const VkSemaphore* waitSemaphores, uint32_t waitCount,
                                   const VkSemaphore* signalSemaphores, uint32_t signalCount);
    void NoteSemaphoreDependencies2(VkQueue queue, const VkSemaphoreSubmitInfo* waitSemaphores, uint32_t waitCount,
                                    const VkSemaphoreSubmitInfo* signalSemaphores, uint32_t signalCount);
    VkQueue GetSemaphoreSignalQueue(VkSemaphore semaphore);
    VkQueue GetSemaphoreGraphicsProducerQueue(VkSemaphore semaphore);
    VkSemaphore GetSemaphoreGraphicsProducerBoundary(VkSemaphore semaphore);
    void RegisterPrerenderProducerBoundary(VkQueue queue, VkSemaphore semaphore);
    bool IsPrerenderProducerSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits);
    bool IsPrerenderProducerSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits);
    void FinishPresentTopologyLearning();
    // Returns whether boundary learning was still armed.
    bool FinishPrerenderBoundaryLearning();

    void RegisterSwapchain(VkSwapchainKHR swapchain, SwapchainData* data);
    void UnregisterSwapchain(VkSwapchainKHR swapchain);
    SwapchainData* GetSwapchainData(VkSwapchainKHR swapchain);

    void RegisterSurface(VkSurfaceKHR surface, HWND window, VkInstance instance);
    void UnregisterSurface(VkSurfaceKHR surface);
    HWND GetSurfaceWindow(VkSurfaceKHR surface);

    void TrackPhysicalDevice(VkPhysicalDevice pd, VkInstance inst);
    VkInstance GetInstanceFromPhysicalDevice(VkPhysicalDevice pd);

    struct PhysicalDeviceOwner {
        VkInstance instance = VK_NULL_HANDLE;
        ce::vulkan_instance_registry::Resolution resolution = ce::vulkan_instance_registry::Resolution::kNone;
    };
    PhysicalDeviceOwner ResolveInstanceForPhysicalDevice(VkPhysicalDevice pd);

    bool IsOverlayEnabled() const {
        return m_OverlayEnabled;
    }
    bool IsCaptureEnabled() const {
        return m_CaptureEnabled;
    }
    uint32_t GetMaxAnisotropy() const {
        return m_MaxAnisotropy;
    }
    bool IsAnisotropyOverrideActive() const {
        return m_AnisotropyOverrideActive;
    }
    float GetMipLodBias() const {
        return m_MipLodBias;
    }
    bool IsMipBiasOverrideActive() const {
        return m_MipBiasOverrideActive;
    }
    bool IsForceMipBiasClampEnabled() const {
        return m_ForceMipBiasClamp;
    }
    const char* GetMipBiasMode() const {
        return m_MipBiasMode.c_str();
    }
    ce::mip_bias::Limits GetMipBiasLimits() const {
        return m_MipBiasLimits;
    }
    const char* GetMipMapping() const {
        return m_MipMapping.c_str();
    }
    bool IsAggressiveSamplerOverride() const {
        return m_SamplerOverrideMode == "aggressive";
    }
    const char* GetVsyncMode() const {
        return m_VsyncMode.c_str();
    }
    // Snapshot of the same decision for the present hook. GetVsyncMode() hands
    // out a pointer into a std::string that a config republish rewrites, which
    // is fine at swapchain creation and not fine once per present.
    bool WantsVblankPacedPresentation() const {
        return m_VblankPacedPresentation.load(std::memory_order_acquire);
    }
    int32_t GetBackbufferCount() const {
        return m_BackbufferCount;
    }
    // The host publishes the sharpen settings already parsed, so the layer
    // reads enums rather than re-deriving the vocabulary from strings once per
    // present.
    ce::sharpen::Request GetSharpenRequest() const {
        return m_PostProcessSettings.Request();
    }
    // Called at IPC connect and again on every present by the sharpen pass:
    // the host republishes these on a live config reload, and a connect-time
    // snapshot alone meant a sharpen change made while a Vulkan game ran never
    // took effect.
    void StoreSharpenSettings(uint8_t mode, uint8_t colorSpace, float strength, float intensity,
                              uint8_t gammaDestination, uint8_t gammaSource, bool nativeRequested) {
        m_PostProcessSettings.Store(mode, colorSpace, strength, intensity, gammaDestination, gammaSource, nativeRequested);
    }
    float GetPrerenderLimit() const {
        return m_PrerenderLimit;
    }

    void UpdateFromSharedMemory(class IPCClient* ipc);

private:
    VulkanPostProcessSettings m_PostProcessSettings;

    VulkanLayerState();
    DeviceDispatch* ResolveDispatchByKey(const void* dispatchableHandle);
    mutable std::recursive_mutex m_Lock;
    std::unordered_map<VkInstance, InstanceDispatch*> m_Instances;
    std::unordered_map<VkDevice, DeviceDispatch*> m_Devices;
    std::unordered_map<VkQueue, VkDevice> m_Queues;
    std::unordered_map<VkQueue, uint32_t> m_QueueFamilies;
    std::unordered_map<VkQueue, uint32_t> m_QueueFlags;
    std::unordered_map<VkSwapchainKHR, SwapchainData*> m_Swapchains;
    // Every tracked Win32 surface with the window it presents on and the
    // instance that created it. vkDestroySurfaceKHR retires one surface;
    // vkDestroyInstance implicitly destroys every surface the instance still
    // owns, so the ownership is what the teardown sweep matches on.
    struct SurfaceRecord {
        HWND window;
        VkInstance instance;
    };
    std::unordered_map<VkSurfaceKHR, SurfaceRecord> m_Surfaces;
    // Instance/physical-device ownership, including the loader dispatch-key
    // fallback that answers for handles no enumeration hook of ours produced.
    ce::vulkan_instance_registry::Registry m_InstanceRegistry;
    // A VkQueue carries its VkDevice's dispatch table pointer, but only once
    // the loader's trampoline has stamped it - which happens after the layer
    // chain returned from vkGetDeviceQueue. So the key is recorded per device
    // and consulted at lookup time, never captured from a fresh queue handle.
    std::unordered_map<const void*, VkDevice> m_DevicesByDispatchKey;
    // Which device allocated a command buffer, for the buffers whose loader key a
    // layer above CE replaced. Only consulted when the key lookup misses, and only
    // written at allocation, so the recording path keeps its cost.
    struct CommandBufferOwner {
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
    };
    static constexpr uint32_t kMaxCommandBufferOwners = 256;
    CommandBufferOwner m_CommandBufferOwners[kMaxCommandBufferOwners] = {};
    std::unordered_map<VkDevice, uint32_t> m_DeviceLastSubmitThreadIds;
    std::unordered_map<VkDevice, uint64_t> m_DeviceLastSubmitTicks;
    std::unordered_map<VkQueue, uint32_t> m_QueueLastSubmitThreadIds;
    std::unordered_map<VkDevice, VkQueue> m_DeviceLastGraphicsSubmitQueues;
    std::atomic<bool> m_LearnPresentTopology{true};
    std::atomic<bool> m_LearnPrerenderBoundaries{true};
    std::unordered_map<VkSemaphore, VkQueue> m_SignalSemaphoreQueues;
    std::unordered_map<VkSemaphore, VkQueue> m_SemaphoreGraphicsProducerQueues;
    std::unordered_map<VkSemaphore, VkSemaphore> m_SemaphoreGraphicsProducerBoundaries;
    std::unordered_map<VkSemaphore, VkQueue> m_PrerenderProducerBoundaryQueues;
    std::unordered_map<VkQueue, VkQueue> m_QueueGraphicsProducerQueues;
    std::unordered_map<VkQueue, VkSemaphore> m_QueueGraphicsProducerBoundaries;

    // Generation counter to invalidate TLS swapchain caches on unregister
    std::atomic<uint64_t> m_SwapchainGeneration{0};

    bool m_OverlayEnabled;
    bool m_CaptureEnabled;
    uint32_t m_MaxAnisotropy;
    bool m_AnisotropyOverrideActive;
    float m_MipLodBias;
    bool m_MipBiasOverrideActive;
    bool m_ForceMipBiasClamp;
    std::string m_MipBiasMode;
    ce::mip_bias::Limits m_MipBiasLimits;
    std::string m_MipMapping;
    std::string m_SamplerOverrideMode;
    std::string m_VsyncMode;
    std::atomic<bool> m_VblankPacedPresentation{false};
    int32_t m_BackbufferCount;
    float m_PrerenderLimit;
};

class PerformanceMetrics;

// Exported wrapper functions (Capture_ prefixed)
extern "C" {
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                        const VkAllocationCallbacks* pAllocator, VkInstance* pInstance);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount,
                                                                  VkPhysicalDevice* pPhysicalDevices);
VKAPI_ATTR VkResult VKAPI_CALL
Capture_vkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                        VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties);
VKAPI_ATTR VkResult VKAPI_CALL
Capture_vkEnumeratePhysicalDeviceGroupsKHR(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount,
                                           VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateDevice(VkPhysicalDevice physicalDevice,
                                                      const VkDeviceCreateInfo* pCreateInfo,
                                                      const VkAllocationCallbacks* pAllocator, VkDevice* pDevice);
// Capabilities the layer withholds from the application so a configured
// graphics override stays authoritative (vulkan_layer_capabilities.cpp).
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                                                            const char* pLayerName,
                                                                            uint32_t* pPropertyCount,
                                                                            VkExtensionProperties* pProperties);
VKAPI_ATTR void VKAPI_CALL Capture_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice,
                                                                VkPhysicalDeviceFeatures2* pFeatures);
VKAPI_ATTR void VKAPI_CALL Capture_vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice physicalDevice,
                                                                   VkPhysicalDeviceFeatures2* pFeatures);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator);
VKAPI_ATTR void VKAPI_CALL Capture_vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                                                    VkQueue* pQueue);
VKAPI_ATTR void VKAPI_CALL Capture_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo,
                                                     VkQueue* pQueue);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                                     VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueueSubmit2(VkQueue queue, uint32_t submitCount,
                                                      const VkSubmitInfo2* pSubmits, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueueSubmit2KHR(VkQueue queue, uint32_t submitCount,
                                                         const VkSubmitInfo2* pSubmits, VkFence fence);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSwapchainKHR(VkDevice device,
                                                            const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                            const VkAllocationCallbacks* pAllocator,
                                                            VkSwapchainKHR* pSwapchain);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                         const VkAllocationCallbacks* pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                               uint32_t* pSwapchainImageCount,
                                                               VkImage* pSwapchainImages);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                             uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                                             uint32_t* pImageIndex);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImage2KHR(VkDevice device,
                                                              const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                                              uint32_t* pImageIndex);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo,
                                                       const VkAllocationCallbacks* pAllocator, VkSampler* pSampler);

// vulkan_pre_third_party_capture_targets.cpp - names the swapchain image a
// submit is drawing into, so a capture taken below a third-party overlay reads
// the frame that overlay was about to draw over.
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateImageView(VkDevice device,
                                                        const VkImageViewCreateInfo* pCreateInfo,
                                                        const VkAllocationCallbacks* pAllocator,
                                                        VkImageView* pView);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyImageView(VkDevice device, VkImageView view,
                                                      const VkAllocationCallbacks* pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateFramebuffer(VkDevice device,
                                                          const VkFramebufferCreateInfo* pCreateInfo,
                                                          const VkAllocationCallbacks* pAllocator,
                                                          VkFramebuffer* pFramebuffer);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                        const VkAllocationCallbacks* pAllocator);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers);
VKAPI_ATTR void VKAPI_CALL Capture_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
                                                        uint32_t commandBufferCount,
                                                        const VkCommandBuffer* pCommandBuffers);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkBeginCommandBuffer(VkCommandBuffer commandBuffer,
                                                            const VkCommandBufferBeginInfo* pBeginInfo);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkResetCommandBuffer(VkCommandBuffer commandBuffer,
                                                            VkCommandBufferResetFlags flags);
VKAPI_ATTR void VKAPI_CALL Capture_vkCmdBeginRenderPass(VkCommandBuffer commandBuffer,
                                                        const VkRenderPassBeginInfo* pRenderPassBegin,
                                                        VkSubpassContents contents);
VKAPI_ATTR void VKAPI_CALL Capture_vkCmdBeginRendering(VkCommandBuffer commandBuffer,
                                                       const VkRenderingInfo* pRenderingInfo);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkSetLatencySleepModeNV(
    VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* pSleepModeInfo);
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkLatencySleepNV(VkDevice device, VkSwapchainKHR swapchain,
                                                        const VkLatencySleepInfoNV* pSleepInfo);
#ifdef VK_USE_PLATFORM_WIN32_KHR
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateWin32SurfaceKHR(VkInstance instance,
                                                               const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                                               const VkAllocationCallbacks* pAllocator,
                                                               VkSurfaceKHR* pSurface);
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                       const VkAllocationCallbacks* pAllocator);
#endif
}

// Functional entry points defined in other files but needed by hooks
void InitializeOverlay(VkDevice device, VkSwapchainKHR swapchain, VkFormat format, VkColorSpaceKHR colorSpace,
                       VkExtent2D extent, VkImageUsageFlags imageUsage,
                       uint32_t imageCount, VkImage* images, HWND window);
// Destroys every overlay object derived from `swapchain`'s presentable images
// (image views, framebuffers, and the compute route that binds them). The
// destroy hook calls this before the driver frees those images; see
// overlay_swapchain_lifetime_policy.h.
void ReleaseOverlayForSwapchain(VkDevice device, VkSwapchainKHR swapchain);
// Destroys the overlay semaphores composited presents of `swapchain` waited on.
// They outlive the rest of the state deliberately: nothing short of the
// swapchain's own destruction proves a pending present has executed its
// semaphore wait. Call after the driver's vkDestroySwapchainKHR.
void DestroyDeferredOverlayPresentSemaphores(VkDevice device, VkSwapchainKHR swapchain);
// The same store, drained unconditionally for a device that is going away.
void DestroyAllDeferredOverlayPresentSemaphores(VkDevice device);
void CleanupOverlay(VkDevice device);
// A clean copy of the frame CE's overlay is drawn onto as well (vulkan_held_clean_frame.h): a framebuffer of a
// render pass with one `format` attachment, usable on `queueFamilyIndex` only. Drawn onto only when the overlay's
// own render pass has the same format and extent - then the two are compatible and one pipeline serves both.
struct VulkanOverlayMirror {
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {0, 0};
    uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
};
// `mirror`: draws the same overlay onto that copy in the same submission; `*mirrorDrawn` says whether it did.
bool RenderOverlay(VkDevice device, VkQueue queue, uint32_t imageIndex, const VkSemaphore* waitSemaphores,
                   uint32_t waitSemaphoreCount, VkSemaphore* signalSemaphoreOut, bool gameSubmitsConcurrently,
                   int32_t* fenceWaitUs = nullptr, int32_t* overlayGpuUs = nullptr,
                   const std::atomic<uint64_t>* imageAcquireGeneration = nullptr,
                   uint32_t imageAcquireGenerationCount = 0, const VulkanOverlayMirror* mirror = nullptr,
                   bool* mirrorDrawn = nullptr);
PerformanceMetrics* GetOverlayPerformanceMetrics(VkDevice device);
void InitializeCapture(VkDevice device, VkSwapchainKHR swapchain, VkFormat format, VkColorSpaceKHR colorSpace,
                       VkExtent2D extent,
                       uint32_t imageCount);
ce::vulkan_capture_transport::HostRepublish RepublishCaptureTransportForHost(VkDevice device, VkSwapchainKHR swapchain);
void RetireCaptureSwapchain(VkDevice device, VkSwapchainKHR swapchain);
void CleanupCapture(VkDevice device);
bool CaptureFrame(VkDevice device, VkSwapchainKHR swapchain, VkQueue queue, VkImage srcImage,
                  uint32_t swapchainImageIndex, const VkSemaphore* waitSemaphores,
                  uint32_t waitSemaphoreCount, VkSemaphore* signaledSemaphore,
                  bool* captureStateMissing, const FrameCaptureMetadata* metadata = nullptr,
                  VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

// Reads the presentable image back. Waits on `waitSemaphores` and, when
// `signalSemaphore` is not VK_NULL_HANDLE, signals it so a capture that ran
// before a third-party overlay drew can hand the wait chain to that overlay's
// own submit instead of consuming its binary semaphores twice.
bool TakeVulkanScreenshot(struct DeviceDispatch* disp, VkDevice device, VkQueue queue, VkImage srcImage, uint32_t width,
                          uint32_t height, VkFormat format, VkColorSpaceKHR colorSpace,
                          const VkSemaphore* waitSemaphores,
                          uint32_t waitSemaphoreCount, SharedMemoryLayout* sharedMemory, uint64_t requestId,
                          VkSemaphore signalSemaphore = VK_NULL_HANDLE,
                          VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

// Overlay submission queue ownership (layer_overlay_queue.cpp). The overlay is
// a render pass, so it needs a graphics-capable queue even when the game
// presents from a compute-only one; see overlay_submit_queue_policy.h.
struct OverlayQueueReservation {
    bool reserved = false;
    uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    uint32_t queueIndex = 0;
};

bool BuildOverlayQueueReservation(InstanceDispatch* instanceDispatch, VkPhysicalDevice physicalDevice,
                                  const VkDeviceCreateInfo& createInfo,
                                  std::vector<VkDeviceQueueCreateInfo>& queueCreateInfos,
                                  std::vector<float>& widenedPriorities, OverlayQueueReservation& reservation);
PFN_vkSetDeviceLoaderData FindDeviceLoaderDataCallback(const VkDeviceCreateInfo& createInfo);
void InitializeReservedOverlayQueue(VkDevice device, DeviceDispatch* dispatch,
                                    const OverlayQueueReservation& reservation,
                                    PFN_vkSetDeviceLoaderData setDeviceLoaderData);
struct OverlaySubmitTarget {
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bool borrowed = false;
    bool valid = false;
};

OverlaySubmitTarget ResolveOverlaySubmitTarget(VkDevice device, DeviceDispatch* disp, VkQueue presentQueue,
                                               uint32_t presentQueueFamily, bool gameSubmitsConcurrently,
                                               bool independentOffscreenWork = false);
void ForgetBorrowedOverlaySubmitQueue(VkDevice device);
VkQueue GetBorrowedOverlaySubmitQueue();
void SetBorrowedOverlaySubmitQueue(VkQueue queue);
bool ShouldSerializeQueueSubmission(VkQueue queue);
void LockBorrowedQueueSubmission();
void UnlockBorrowedQueueSubmission();
VkResult SubmitSerialized(const DeviceDispatch& dispatch, VkQueue queue, const VkSubmitInfo& submit, VkFence fence);

// VkQueue is externally synchronized. CE submits on a queue the game owns only
// as the last-resort overlay path (hardware with a single graphics queue), and
// only that one queue pays for the lock; every other submission in the process
// keeps the uncontended path.
class ScopedBorrowedQueueSubmission {
public:
    explicit ScopedBorrowedQueueSubmission(VkQueue queue, bool queueAlreadySynchronized = false)
        : locked_(!queueAlreadySynchronized && ShouldSerializeQueueSubmission(queue)) {
        if (locked_) {
            LockBorrowedQueueSubmission();
        }
    }
    ~ScopedBorrowedQueueSubmission() {
        if (locked_) {
            UnlockBorrowedQueueSubmission();
        }
    }
    ScopedBorrowedQueueSubmission(const ScopedBorrowedQueueSubmission&) = delete;
    ScopedBorrowedQueueSubmission& operator=(const ScopedBorrowedQueueSubmission&) = delete;

private:
    bool locked_;
};

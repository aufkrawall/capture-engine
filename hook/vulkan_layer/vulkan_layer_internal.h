#pragma once

struct FrameLimitState;

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include "vulkan_layer.h"

#include "vulkan_sampler_policy.h"

#include "vulkan_present_metering_policy.h"

#include "vulkan_present_chain_policy.h"

#include "vulkan_prerender_policy.h"

#include "layer_sharpen.h"
#include "vulkan_pre_third_party_capture.h"
#include "vulkan_swapchain_image_policy.h"
#include "vulkan_swapchain_usage_policy.h"

#include <algorithm>

#include <atomic>

#include <cmath>

#include <cstring>

#include <deque>

#include <mutex>

#include <vector>

#include "common/graphics/mip_mapping_policy.h"

#include "common/platform/strict_float_parse.h"

#include "hook/pacing/capture_pacing.h"

#include "hook/pacing/fps_limiter.h"

#include "hook/metrics/perf_logger.h"
#include "hook/present/present_stage_cost.h"

#include "hook/metrics/performance_metrics.h"

#include "hook/capture/screenshot_hook.h"

#include "layer_main.h"  // For LayerLog and g_LayerState

void PopulateInstanceDispatch(InstanceDispatch* dispatch, VkInstance instance, PFN_vkGetInstanceProcAddr gipa);

void PopulateDeviceDispatch(DeviceDispatch* dispatch, VkDevice device, PFN_vkGetDeviceProcAddr gdpa);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance);

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pPhysicalDeviceCount, VkPhysicalDevice* pPhysicalDevices);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkEnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkEnumeratePhysicalDeviceGroupsKHR(VkInstance instance, uint32_t* pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkDevice* pDevice);

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator);

// vulkan_layer_capabilities.cpp - one line per distinct pNext shape, never one
// per present. `logState` is the caller's own gate (a swapchain field), so a
// creation site can pass a throwaway and a present site cannot spam.
void LogPresentModeSelectionChain(const char* site, const void* pNext);
void LogRequestedPresentationExtensions(const char* const* names, uint32_t count);
void LogPresentChainIfChanged(const char* site, const void* pNext,
                              const ce::vulkan_present_chain::ChainDescription& description,
                              std::atomic<uint32_t>& logState, const char* note);

// vulkan_layer_swapchain.cpp - the window facts that decide whether the
// compositor can let this swapchain flip on its own, logged once per distinct
// state (sd.presentationPathLogState). The creation site also names the
// presenter modules mapped at that moment; the present site re-reads the
// window every kPresentationPathRecheckPresents presents.
inline constexpr uint32_t kPresentationPathRecheckPresents = 512;
void LogPresentationPathIfChanged(const char* site, SwapchainData& sd, bool includeModules);

VKAPI_ATTR void VKAPI_CALL Capture_vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue);

VKAPI_ATTR void VKAPI_CALL Capture_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo, VkQueue* pQueue);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain);

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);

void LearnPrerenderProducerTopology(SwapchainData* swapchainData, VkQueue presentQueue,
                                    const VkPresentInfoKHR* presentInfo);

// vulkan_layer_swapchain.cpp - names a present/acquire result that makes the
// application recreate its swapchain. Metered, and the result is never changed.
void LogSwapchainInvalidationResult(const char* call, VkResult result, VkSwapchainKHR swapchain);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pAcquireInfo, uint32_t* pImageIndex);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkSampler* pSampler);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkSetLatencySleepModeNV(VkDevice device, VkSwapchainKHR swapchain,
                                                               const VkLatencySleepModeInfoNV* pSleepModeInfo);

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkLatencySleepNV(VkDevice device, VkSwapchainKHR swapchain,
                                                        const VkLatencySleepInfoNV* pSleepInfo);

struct FrameLimitState {
    VkDevice device = VK_NULL_HANDLE;
    std::vector<VkFence> fences;
    std::vector<bool> submitted;
    uint64_t frameIndex = 0;
    uint32_t lookback = UINT32_MAX;
    // Summary window for the `Vulkan Prerender: summary` line.
    uint64_t statWindowStartUs = 0;
    uint32_t statMarkers = 0;
    uint32_t statWaitedMarkers = 0;
    uint64_t statWaitUs = 0;
    uint32_t statMaxWaitUs = 0;
};

inline std::mutex vulkan_layer_g_FrameLimitMutex;

// Producer-submit route waits happen on the render thread; the next present
// drains them into its perf row so `prerender_wait_us` covers both routes.
inline std::atomic<uint32_t> vulkan_layer_g_ProducerPrerenderWaitUs{0};

inline std::unordered_map<VkQueue, FrameLimitState> vulkan_layer_g_FrameLimitStates;

// Both wrapper probes are read on the present path, and the expensive half of
// `IsDllFromProject` is a version-resource read off disk. The answer can only
// change when the module behind the name changes, so cache it against the
// HMODULE: `GetModuleHandleA` is the cheap half and it catches a late load, an
// unload and a reload alike. One atomic word holds both, because an HMODULE is
// page-aligned and therefore has bit 0 free; that keeps the pair impossible to
// tear, which two separate atomics would not.
inline constexpr uintptr_t kWrapperProbeNotEvaluated = ~static_cast<uintptr_t>(0);

inline bool IsDllFromProjectCached(const char* dllName, const char* versionNeedle,
                                   std::atomic<uintptr_t>& cachedState) {
    const HMODULE module = GetModuleHandleA(dllName);
    const uintptr_t moduleBits = reinterpret_cast<uintptr_t>(module);
    const uintptr_t cached = cachedState.load(std::memory_order_acquire);
    if (cached != kWrapperProbeNotEvaluated && (cached & ~static_cast<uintptr_t>(1)) == moduleBits) {
        return (cached & 1u) != 0;
    }
    const bool answer = module != nullptr && IsDllFromProject(dllName, versionNeedle);
    cachedState.store(moduleBits | (answer ? 1u : 0u), std::memory_order_release);
    return answer;
}

inline std::atomic<uintptr_t> vulkan_layer_g_DXVKD3D9ProbeState{kWrapperProbeNotEvaluated};
inline std::atomic<uintptr_t> vulkan_layer_g_DXVKD3D11ProbeState{kWrapperProbeNotEvaluated};

inline bool IsDXVKD3D9WrapperLoaded() {
    return IsDllFromProjectCached("d3d9.dll", "dxvk", vulkan_layer_g_DXVKD3D9ProbeState);
}

// Returns true when d3d11.dll is a DXVK wrapper (outside System32, version info contains "dxvk").
// Used alongside IsDXVKD3D9WrapperLoaded() to distinguish pure DX9-DXVK games
// (only d3d9 from DXVK) from DX10/11-DXVK games where d3d9.dll is also present.
inline bool IsDXVKD3D11WrapperLoaded() {
    return IsDllFromProjectCached("d3d11.dll", "dxvk", vulkan_layer_g_DXVKD3D11ProbeState);
}

// Records one marker's CPU wait; one line per 10 s window per queue
// (IsSummaryWindowDue) proves whether the configured depth ever held a thread
// back, and on which route, without a line per frame at any frame rate.
inline void RecordPrerenderMarkerWait(FrameLimitState& state, VkQueue queue, uint32_t waitUs,
                                      bool producerSubmitRoute) {
    const uint64_t nowUs = PerfLogger::GetQpcUs();
    if (state.statWindowStartUs == 0)
        state.statWindowStartUs = nowUs;
    ++state.statMarkers;
    if (waitUs > 0) {
        ++state.statWaitedMarkers;
        state.statWaitUs += waitUs;
        state.statMaxWaitUs = (std::max)(state.statMaxWaitUs, waitUs);
    }
    if (!ce::vulkan_prerender_policy::IsSummaryWindowDue(state.statWindowStartUs, nowUs))
        return;
    LayerLog("Vulkan Prerender: summary queue=%p route=%s depth=%u window=%llums markers=%u waited=%u "
             "avgWaitUs=%llu maxWaitUs=%u thread=%u",
             queue, producerSubmitRoute ? "producer-submit" : "present", state.lookback,
             static_cast<unsigned long long>((nowUs - state.statWindowStartUs) / 1000ull), state.statMarkers,
             state.statWaitedMarkers,
             static_cast<unsigned long long>(state.statWaitedMarkers ? state.statWaitUs / state.statWaitedMarkers : 0),
             state.statMaxWaitUs, static_cast<unsigned>(GetCurrentThreadId()));
    state.statWindowStartUs = nowUs;
    state.statMarkers = 0;
    state.statWaitedMarkers = 0;
    state.statWaitUs = 0;
    state.statMaxWaitUs = 0;
}

// Returns the microseconds this call blocked waiting for the GPU. A call with
// `queueAlreadySynchronized` runs inside the game's own submit wrapper (the
// producer-submit route); its wait is also published for the next present's
// perf row.
inline uint32_t ApplyPrerenderLimitVulkan(VkDevice device, VkQueue queue, float limit,
                                          bool queueAlreadySynchronized = false) {
    if (limit < 0.0f)
        return 0;
    if (queue == VK_NULL_HANDLE || device == VK_NULL_HANDLE)
        return 0;

    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateFence || !disp->fp_vkDestroyFence || !disp->fp_vkWaitForFences ||
        !disp->fp_vkResetFences || !disp->fp_vkQueueSubmit) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(vulkan_layer_g_FrameLimitMutex);
    FrameLimitState& state = vulkan_layer_g_FrameLimitStates[queue];
    if (state.device != device || state.fences.empty()) {
        DeviceDispatch* oldDisp =
            state.device != VK_NULL_HANDLE ? VulkanLayerState::Get().GetDeviceDispatch(state.device) : nullptr;
        for (VkFence fence : state.fences) {
            if (fence != VK_NULL_HANDLE && oldDisp && oldDisp->fp_vkDestroyFence)
                oldDisp->fp_vkDestroyFence(state.device, fence, nullptr);
        }
        state = {};
        state.device = device;
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        for (int index = 0; index < 7; ++index) {
            VkFence fence = VK_NULL_HANDLE;
            if (disp->fp_vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
                break;
            }
            state.fences.push_back(fence);
        }
        if (state.fences.size() != 7) {
            for (VkFence fence : state.fences)
                disp->fp_vkDestroyFence(device, fence, nullptr);
            vulkan_layer_g_FrameLimitStates.erase(queue);
            LayerLog("Vulkan Prerender: failed to create complete fence ring for queue=%p", queue);
            return 0;
        }
        state.submitted.assign(state.fences.size(), false);
        LayerLog("Vulkan Prerender: fence ring ready device=%p queue=%p", device, queue);
    }

    const uint32_t lookback = static_cast<uint32_t>(std::clamp(static_cast<int>(limit), 0, 6));
    if (state.lookback != lookback) {
        for (size_t index = 0; index < state.fences.size(); ++index) {
            if (!state.submitted[index])
                continue;
            VkFence fence = state.fences[index];
            const VkResult waitResult = disp->fp_vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            if (waitResult != VK_SUCCESS) {
                LayerLog("Vulkan Prerender: mode-change drain failed result=%d queue=%p", static_cast<int>(waitResult),
                         queue);
                return 0;
            }
            disp->fp_vkResetFences(device, 1, &fence);
            state.submitted[index] = false;
        }
        state.frameIndex = 0;
        state.lookback = lookback;
        LayerLog("Vulkan Prerender: queue=%p depth changed to %u", queue, lookback);
    }

    uint64_t waitUs = 0;
    if (lookback > 0 && state.frameIndex >= lookback) {
        const size_t oldIndex = (state.frameIndex - lookback) % state.fences.size();
        VkFence oldFence = state.fences[oldIndex];
        const uint64_t waitStartUs = PerfLogger::GetQpcUs();
        VkResult waitResult = VK_SUCCESS;
        {
            ce::present_stage_cost::StageScope waitStage(ce::present_stage_cost::Stage::kPrerenderWait);
            waitResult = disp->fp_vkWaitForFences(device, 1, &oldFence, VK_TRUE, UINT64_MAX);
        }
        waitUs += PerfLogger::GetQpcUs() - waitStartUs;
        if (waitResult != VK_SUCCESS) {
            LayerLog("Vulkan Prerender: wait failed result=%d queue=%p frame=%llu", static_cast<int>(waitResult), queue,
                     static_cast<unsigned long long>(state.frameIndex));
            return 0;
        }
        ce::present_stage_cost::StageScope resetStage(ce::present_stage_cost::Stage::kPrerenderMarker);
        disp->fp_vkResetFences(device, 1, &oldFence);
        state.submitted[oldIndex] = false;
    }

    const size_t currentIndex = state.frameIndex % state.fences.size();
    VkFence currentFence = state.fences[currentIndex];
    if (state.submitted[currentIndex]) {
        // The seven-slot ring guarantees this is unnecessary at a stable depth,
        // but keep reuse valid across unexpected state transitions.
        const VkResult waitResult = disp->fp_vkWaitForFences(device, 1, &currentFence, VK_TRUE, UINT64_MAX);
        if (waitResult != VK_SUCCESS)
            return 0;
        disp->fp_vkResetFences(device, 1, &currentFence);
        state.submitted[currentIndex] = false;
    }
    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    ScopedBorrowedQueueSubmission prerenderSubmissionGuard(queue, queueAlreadySynchronized);
    VkResult submitResult = VK_SUCCESS;
    {
        ce::present_stage_cost::StageScope markerStage(ce::present_stage_cost::Stage::kPrerenderMarker);
        submitResult = disp->fp_vkQueueSubmit(queue, 1, &submitInfo, currentFence);
    }
    if (submitResult != VK_SUCCESS) {
        LayerLog("Vulkan Prerender: marker submit failed result=%d queue=%p", static_cast<int>(submitResult), queue);
        return 0;
    }
    state.submitted[currentIndex] = true;
    if (lookback == 0) {
        const uint64_t waitStartUs = PerfLogger::GetQpcUs();
        const VkResult waitResult = disp->fp_vkWaitForFences(device, 1, &currentFence, VK_TRUE, UINT64_MAX);
        waitUs += PerfLogger::GetQpcUs() - waitStartUs;
        if (waitResult != VK_SUCCESS) {
            LayerLog("Vulkan Prerender: serial wait failed result=%d queue=%p", static_cast<int>(waitResult), queue);
            return 0;
        }
        disp->fp_vkResetFences(device, 1, &currentFence);
        state.submitted[currentIndex] = false;
    }
    ++state.frameIndex;
    const uint32_t waitedUs = static_cast<uint32_t>((std::min)(waitUs, static_cast<uint64_t>(UINT32_MAX)));
    RecordPrerenderMarkerWait(state, queue, waitedUs, queueAlreadySynchronized);
    if (queueAlreadySynchronized && waitedUs > 0)
        vulkan_layer_g_ProducerPrerenderWaitUs.fetch_add(waitedUs, std::memory_order_relaxed);
    return waitedUs;
}

inline void CleanupPrerenderFences(VkDevice device) {
    std::lock_guard<std::mutex> lock(vulkan_layer_g_FrameLimitMutex);

    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (disp && disp->fp_vkDestroyFence) {
        for (auto it = vulkan_layer_g_FrameLimitStates.begin(); it != vulkan_layer_g_FrameLimitStates.end();) {
            if (it->second.device != device) {
                ++it;
                continue;
            }
            for (VkFence fence : it->second.fences)
                disp->fp_vkDestroyFence(device, fence, nullptr);
            it = vulkan_layer_g_FrameLimitStates.erase(it);
        }
        LayerLog("Vulkan Prerender: cleaned up device fence rings");
    }
}

extern // Reentrancy guard shared with other hooks (defined here for the layer)
thread_local bool g_InPresentHook;

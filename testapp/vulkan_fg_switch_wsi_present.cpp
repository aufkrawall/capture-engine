#include "vulkan_fg_switch_test_internal.h"

namespace testapp::vkfg {
namespace {
// The signed provider resolves its own state from the present arguments and has been observed to
// dereference a null object there while frame generation runs. Contain that fault at the call site so
// the harness reports an attributed failure instead of dying with an access violation and no
// diagnostics; nothing after the fault may call into the provider again.
int ProviderPresentFaultFilter(EXCEPTION_POINTERS* exceptionInfo) {
    const EXCEPTION_RECORD* record = exceptionInfo ? exceptionInfo->ExceptionRecord : nullptr;
    const unsigned long code = record ? record->ExceptionCode : 0ul;
    // Hardware faults raised by provider code are the class this guard exists for. Anything else,
    // C++ exceptions included, must keep unwinding exactly as it would without the guard.
    const bool hardwareFault = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ||
                               code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
                               code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_INT_OVERFLOW ||
                               code == EXCEPTION_FLT_DIVIDE_BY_ZERO;
    if (!hardwareFault) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const void* address = record ? record->ExceptionAddress : nullptr;
    unsigned long long accessedAddress = 0;
    if (record && record->NumberParameters >= 2 &&
        (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR)) {
        accessedAddress = static_cast<unsigned long long>(record->ExceptionInformation[1]);
    }
    ++g_App.ffx.providerPresentFaults;
    g_App.ffx.providerPresentFaulted = true;
    testapp::Log(
        "[FG-DIAG] ERROR FidelityFX replacement Present faulted code=0x%08lx at=%p address=0x%llx "
        "frameID=%llu\n",
        code, address, accessedAddress, static_cast<unsigned long long>(g_App.frameId));
    return EXCEPTION_EXECUTE_HANDLER;
}
}
}

namespace testapp::vkfg {
VkResult PresentSwapchainImage(uint32_t imageIndex) {
    if (imageIndex >= g_App.swapchain.presentReadySemaphores.size()) {
        testapp::Log(
            "[FG-DIAG] ERROR present-ready semaphore index=%u count=%zu\n", imageIndex,
            g_App.swapchain.presentReadySemaphores.size());
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkSemaphore presentReady = g_App.swapchain.presentReadySemaphores[imageIndex];
    VkPresentInfoKHR presentInfo = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &presentReady;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &g_App.swapchain.handle;
    presentInfo.pImageIndices = &imageIndex;
    const VulkanQueueRef& presentQueueRef = ApplicationPresentQueueRef();
    VkResult result = VK_SUCCESS;
    bool providerFaulted = false;
    if (g_App.swapchain.owner == SwapchainOwner::FidelityFX) {
        __try {
            result = g_App.swapchain.wsi.queuePresent(ApplicationPresentQueue(), &presentInfo);
        } __except (ProviderPresentFaultFilter(GetExceptionInformation())) {
            providerFaulted = true;
        }
    } else {
        result = g_App.swapchain.wsi.queuePresent(ApplicationPresentQueue(), &presentInfo);
    }
    if (providerFaulted) {
        testapp::Log(
            "[FG-DIAG] ERROR FidelityFX replacement Present did not complete frameID=%llu image=%u "
            "handle=%p route=%s; no further provider calls are made in this process\n",
            static_cast<unsigned long long>(g_App.frameId), imageIndex,
            reinterpret_cast<void*>(g_App.swapchain.handle), WsiRouteName(g_App.swapchain.wsi.route));
        testapp::LogFlush();
        return VK_ERROR_UNKNOWN;
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        g_App.swapchainRecreatePending = true;
    } else if (result == VK_ERROR_DEVICE_LOST) {
        g_App.vk.deviceLost = true;
        MarkDeviceLost(&g_App.transition);
        LogDeviceFault("vkQueuePresentKHR");
    }
    if (result != VK_SUCCESS || g_App.frameId < 5 || (g_App.frameId % 240) == 0) {
        testapp::Log(
            "[FG-DIAG] queuePresent frameID=%llu image=%u owner=%s route=%s result=%s(%d) "
            "queue=%u:%u separate=%d requestedFG=%s effective(sl=%d,ffx=%d)\n",
            static_cast<unsigned long long>(g_App.frameId), imageIndex, OwnerName(g_App.swapchain.owner),
            WsiRouteName(g_App.swapchain.wsi.route), VkResultName(result), static_cast<int>(result),
            presentQueueRef.familyIndex, presentQueueRef.queueIndex,
            g_App.vk.asyncPresentActive ? 1 : 0, ModeName(g_App.transition.currentMode),
            g_App.sl.dlssFgConfigured ? 1 : 0,
            g_App.ffx.frameGenerationConfigured ? 1 : 0);
    }
    if ((result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) &&
        g_App.swapchain.wsi.getLastPresentCountFfx) {
        const uint64_t count = g_App.swapchain.wsi.getLastPresentCountFfx(g_App.swapchain.handle);
        if (g_App.ffx.lastSwapchainPresentCount != 0 && count > g_App.ffx.lastSwapchainPresentCount + 1) {
            const uint64_t generated = count - g_App.ffx.lastSwapchainPresentCount - 1;
            g_App.generatedFrames += generated;
            g_App.ffx.generatedPresentCount += generated;
        }
        g_App.ffx.lastSwapchainPresentCount = count;
    }
    return result;
}
}

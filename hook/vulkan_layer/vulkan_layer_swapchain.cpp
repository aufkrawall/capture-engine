#include "vulkan_layer_internal.h"
#include "vulkan_held_clean_frame.h"
#include "vulkan_flip_metering_bridge.h"
#include "vulkan_queue_depth_pacing.h"
#include "vulkan_present_boundary.h"
#include "vulkan_reflex_limiter.h"
#include "hook/present/presentation_path_policy.h"
#include "vulkan_swapchain_result_policy.h"

#include "common/logging/log_meter.h"

namespace swapchain_result = ce::vulkan_swapchain_result_policy;
static_assert(swapchain_result::kSuboptimal == VK_SUBOPTIMAL_KHR);
static_assert(swapchain_result::kOutOfDate == VK_ERROR_OUT_OF_DATE_KHR);
static_assert(swapchain_result::kSurfaceLost == VK_ERROR_SURFACE_LOST_KHR);
static_assert(swapchain_result::kFullScreenExclusiveModeLost == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT);
static_assert(swapchain_result::kDeviceLost == VK_ERROR_DEVICE_LOST);

namespace {

// The maximum refresh of the output a window is on, read from the display mode
// itself so it works on any system without a configured value. A variable
// refresh panel varies *below* this; the mode reports the ceiling, which is the
// only part of it a rate bound cares about.
int QueryDisplayRefreshFps(HWND window) {
    if (!window)
        return 0;
    HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (!monitor)
        return 0;
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info))
        return 0;
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        return 0;
    return static_cast<int>(mode.dmDisplayFrequency);
}

// Standing down from the present-mode override leaves a metered generator with
// nothing above the WSI bounding its rate, and a generator whose target does
// not fit inside the refresh stops scheduling its flips altogether rather than
// overshooting gracefully (Portal RTX 20260914_114142 at 4x: announced flip
// lead under 10 us against 6127 us at 3x on the same panel). CE therefore takes
// that bound over, on the rendered rate the metering actually spreads.
void PublishVblankCeiling(const DeviceDispatch* disp, const VkSwapchainCreateInfoKHR& finalCI, HWND window) {
    const char* vsyncMode = VulkanLayerState::Get().GetVsyncMode();
    ce::vulkan_present_metering_policy::DisplayCeilingInput ceilingInput = {};
    ceilingInput.vblankPacedPresentationRequested =
        vsyncMode != nullptr &&
        ce::vulkan_present_metering_policy::RequestsVblankPacedPresentation(vsyncMode);
    ceilingInput.deviceEnabledPresentMetering = disp && disp->applicationEnabledPresentMetering;
    ceilingInput.createdPresentMode = finalCI.presentMode;
    // A create on a device that never enabled metering says nothing about the
    // metered generator's bound, so it must not clear one: the limiter is
    // per-process while swapchains are not, and a title can hold a second
    // device (a launcher, a compositor surface) whose creates interleave with
    // the game's. Only the metered device publishes, in either direction.
    if (!ceilingInput.deviceEnabledPresentMetering)
        return;
    ceilingInput.displayRefreshFps =
        ceilingInput.vblankPacedPresentationRequested ? QueryDisplayRefreshFps(window) : 0;
    const int ceilingFps = ce::vulkan_present_metering_policy::ResolveVblankCeilingOutputFps(ceilingInput);
    const int previous = g_SharedFpsLimiter.GetDisplayVblankCeilingFps();
    g_SharedFpsLimiter.SetDisplayVblankCeilingFps(ceilingFps);
    if (ceilingFps != previous) {
        LayerLog(
            "Vulkan Layer: display vertical-blank ceiling %d -> %d fps (vsync=%s displayRefresh=%d "
            "presentMode=%d window=%p) - the rendered rate CE bounds while its present-mode override "
            "stands down for a metered frame generator",
            previous, ceilingFps, vsyncMode ? vsyncMode : "(null)", ceilingInput.displayRefreshFps,
            static_cast<int>(finalCI.presentMode), (void*)window);
    }
}

namespace path = ce::presentation_path;

// Reads the window in physical pixels whatever the calling thread's DPI
// context is, and restores that context. Only queries that never send a window
// message: the window belongs to the game's thread, and this runs on whichever
// thread creates or presents the swapchain.
path::WindowFacts CollectPresentationPathFacts(HWND window, VkExtent2D extent) {
    path::WindowFacts facts = {};
    facts.swapchainWidth = extent.width;
    facts.swapchainHeight = extent.height;
    if (!window || !IsWindow(window))
        return facts;

    using SetThreadContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    using GetWindowContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(HWND);
    using GetAwarenessFn = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    static const auto setThreadContext =
        user32 ? reinterpret_cast<SetThreadContextFn>(GetProcAddress(user32, "SetThreadDpiAwarenessContext")) : nullptr;
    static const auto getWindowContext =
        user32 ? reinterpret_cast<GetWindowContextFn>(GetProcAddress(user32, "GetWindowDpiAwarenessContext")) : nullptr;
    static const auto getAwareness =
        user32 ? reinterpret_cast<GetAwarenessFn>(GetProcAddress(user32, "GetAwarenessFromDpiAwarenessContext"))
               : nullptr;
    static const auto getDpiForWindow =
        user32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow")) : nullptr;

    if (getWindowContext && getAwareness) {
        const DPI_AWARENESS awareness = getAwareness(getWindowContext(window));
        if (awareness >= DPI_AWARENESS_UNAWARE && awareness <= DPI_AWARENESS_PER_MONITOR_AWARE)
            facts.awareness = static_cast<path::DpiAwareness>(awareness);
    }
    if (getDpiForWindow)
        facts.windowDpi = getDpiForWindow(window);

    HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    MONITORINFO logicalMonitor = {};
    logicalMonitor.cbSize = sizeof(logicalMonitor);
    // The thread's own context is restored before returning, whatever it was.
    DPI_AWARENESS_CONTEXT original = nullptr;
    bool logicalKnown = false;
    if (monitor && setThreadContext) {
        original = setThreadContext(DPI_AWARENESS_CONTEXT_UNAWARE);
        if (original) {
            logicalKnown = GetMonitorInfoW(monitor, &logicalMonitor) != FALSE;
            setThreadContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }

    RECT windowRect = {};
    RECT clientRect = {};
    MONITORINFO physicalMonitor = {};
    physicalMonitor.cbSize = sizeof(physicalMonitor);
    facts.windowKnown = GetWindowRect(window, &windowRect) && GetClientRect(window, &clientRect) && monitor &&
                        GetMonitorInfoW(monitor, &physicalMonitor);
    if (original)
        setThreadContext(original);
    if (!facts.windowKnown)
        return facts;

    facts.window = {windowRect.left, windowRect.top, windowRect.right, windowRect.bottom};
    facts.clientWidth = clientRect.right - clientRect.left;
    facts.clientHeight = clientRect.bottom - clientRect.top;
    const RECT& physical = physicalMonitor.rcMonitor;
    facts.monitor = {physical.left, physical.top, physical.right, physical.bottom};
    // The monitor's DPI is how much larger it is physically than the
    // DPI-unaware view of it; no extra module is loaded into the game for it.
    const LONG logicalWidth = logicalMonitor.rcMonitor.right - logicalMonitor.rcMonitor.left;
    if (logicalKnown && logicalWidth > 0)
        facts.monitorDpi = static_cast<uint32_t>((physical.right - physical.left) * 96 / logicalWidth);
    const LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    facts.layered = (exStyle & WS_EX_LAYERED) != 0;
    facts.topmost = (exStyle & WS_EX_TOPMOST) != 0;
    facts.minimized = IsIconic(window) != FALSE;
    return facts;
}

}  // namespace

void LogPresentationPathIfChanged(const char* site, SwapchainData& sd, bool includeModules) {
    const path::WindowFacts facts = CollectPresentationPathFacts(sd.window, sd.extent);
    const uint32_t signature = path::FactsSignature(facts);
    if (sd.presentationPathLogState.exchange(signature, std::memory_order_acq_rel) == signature)
        return;
    char blockers[128] = {};
    path::DescribeBlockers(path::IndependentFlipBlockers(facts), blockers, sizeof(blockers));
    char modules[160] = "-";
    if (includeModules) {
        // Which presenter NVIDIA's ICD built: native resolves its own present
        // modules, the layered path maps DirectComposition and the D3D UMD
        // (ce-took-nvidia-native-vulkan-present). Read before CE's own capture
        // interop maps a D3D11 device into the process.
        static constexpr const wchar_t* kNames[] = {L"dcomp.dll",       L"d3d12.dll",     L"nvwgf2umx.dll",
                                                    L"nvwgf2um.dll",    L"dispbroker.dll", L"nvppex.dll"};
        size_t written = 0;
        for (const wchar_t* name : kNames) {
            const int printed = snprintf(modules + written, sizeof(modules) - written, "%s%ls=%d",
                                         written ? " " : "", name, GetModuleHandleW(name) ? 1 : 0);
            if (printed < 0 || static_cast<size_t>(printed) >= sizeof(modules) - written)
                break;
            written += static_cast<size_t>(printed);
        }
    }
    LayerLog(
        "Vulkan Layer: presentation path at %s swapchain=%p window=%p blockers=%s (window=%d,%d-%d,%d "
        "client=%dx%d monitor=%d,%d-%d,%d extent=%ux%u dpi(window=%u monitor=%u awareness=%d) layered=%d "
        "topmost=%d minimized=%d presentMode=%d) modules: %s",
        site, (void*)sd.swapchain, (void*)sd.window, blockers, facts.window.left, facts.window.top,
        facts.window.right, facts.window.bottom, facts.clientWidth, facts.clientHeight, facts.monitor.left,
        facts.monitor.top, facts.monitor.right, facts.monitor.bottom, facts.swapchainWidth, facts.swapchainHeight,
        facts.windowDpi, facts.monitorDpi, static_cast<int>(facts.awareness), facts.layered ? 1 : 0,
        facts.topmost ? 1 : 0, facts.minimized ? 1 : 0, static_cast<int>(sd.presentMode), modules);
}

VKAPI_ATTR void VKAPI_CALL Capture_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo,
                                                     VkQueue* pQueue) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkGetDeviceQueue2 || !pQueueInfo) {
        return;
    }

    disp->fp_vkGetDeviceQueue2(device, pQueueInfo, pQueue);
    if (pQueue && *pQueue != VK_NULL_HANDLE) {
        VulkanLayerState::Get().RegisterQueue(*pQueue, device, pQueueInfo->queueFamilyIndex);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateSwapchainKHR(VkDevice device,
                                                            const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                            const VkAllocationCallbacks* pAllocator,
                                                            VkSwapchainKHR* pSwapchain) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkCreateSwapchainKHR)
        return VK_ERROR_INITIALIZATION_FAILED;

    // Apply config overrides
    VkSwapchainCreateInfoKHR modifiedCI = *pCreateInfo;
    bool modified = false;

    if (g_LayerState.whitelisted) {
        // VSync / Present mode override
        const char* vsyncMode = VulkanLayerState::Get().GetVsyncMode();
        if (vsyncMode && strcmp(vsyncMode, "default") != 0) {
            VkPresentModeKHR desiredMode = pCreateInfo->presentMode;
            if (strcmp(vsyncMode, "off") == 0)
                desiredMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (strcmp(vsyncMode, "fifo") == 0)
                desiredMode = VK_PRESENT_MODE_FIFO_KHR;
            else if (strcmp(vsyncMode, "mailbox") == 0)
                desiredMode = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (strcmp(vsyncMode, "adaptive") == 0)
                desiredMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;

            ce::vulkan_present_metering_policy::PresentModeOverrideInput overrideInput = {};
            overrideInput.vblankPacedPresentationRequested =
                ce::vulkan_present_metering_policy::RequestsVblankPacedPresentation(vsyncMode);
            overrideInput.deviceEnabledPresentMetering = disp->applicationEnabledPresentMetering;
            const bool standDown =
                ce::vulkan_present_metering_policy::ShouldSkipPresentModeOverride(overrideInput);
            if (standDown && desiredMode != pCreateInfo->presentMode) {
                static std::atomic<bool> s_standDownLogged{false};
                if (!s_standDownLogged.exchange(true, std::memory_order_relaxed)) {
                    LayerLog(
                        "Vulkan Layer: NOT overriding present mode %d -> %d (%s) - this device enabled %s, and "
                        "forcing a vertical-blank-paced mode onto a metered frame generator removes its flip "
                        "scheduling instead of adding a wait (the driver's announced flip lead collapses from "
                        "~6.8 ms to ~0.14 ms; Portal RTX 20260913_184745). The application's own present mode "
                        "stands",
                        pCreateInfo->presentMode, desiredMode, vsyncMode,
                        ce::vulkan_present_metering_policy::kExtensionName);
                }
            } else if (desiredMode != pCreateInfo->presentMode) {
                // Validate that the desired present mode is supported
                bool modeSupported = false;
                VkPhysicalDevice physDev = disp->physicalDevice;
                VkInstance inst = VulkanLayerState::Get().GetInstanceFromPhysicalDevice(physDev);
                InstanceDispatch* instDisp = VulkanLayerState::Get().GetInstanceDispatch(inst);
                if (instDisp && instDisp->fp_vkGetPhysicalDeviceSurfacePresentModesKHR) {
                    uint32_t modeCount = 0;
                    instDisp->fp_vkGetPhysicalDeviceSurfacePresentModesKHR(physDev, pCreateInfo->surface, &modeCount,
                                                                           nullptr);
                    if (modeCount > 0) {
                        std::vector<VkPresentModeKHR> modes(modeCount);
                        instDisp->fp_vkGetPhysicalDeviceSurfacePresentModesKHR(physDev, pCreateInfo->surface,
                                                                               &modeCount, modes.data());
                        for (uint32_t i = 0; i < modeCount; i++) {
                            if (modes[i] == desiredMode) {
                                modeSupported = true;
                                break;
                            }
                        }
                    }
                } else {
                    // Can't validate, assume FIFO is always supported per Vulkan spec
                    modeSupported = (desiredMode == VK_PRESENT_MODE_FIFO_KHR);
                }

                if (modeSupported) {
                    modifiedCI.presentMode = desiredMode;
                    modified = true;
                    LayerLog("Vulkan Layer: Overriding present mode %d -> %d (%s)", pCreateInfo->presentMode,
                             desiredMode, vsyncMode);
                } else {
                    LayerLog(
                        "Vulkan Layer: Present mode %d (%s) not supported, keeping "
                        "original %d",
                        desiredMode, vsyncMode, pCreateInfo->presentMode);
                }
            }
        }

        // Backbuffer count override. The application's own minImageCount is the
        // floor, never a suggestion: it declares how many images the game keeps
        // acquired, and taking images away below it breaks blocking
        // vkAcquireNextImageKHR (see vulkan_swapchain_image_policy.h).
        ce::vulkan_swapchain_image_policy::Input imagePolicyInput = {};
        imagePolicyInput.configuredBackbufferCount = VulkanLayerState::Get().GetBackbufferCount();
        imagePolicyInput.applicationMinImageCount = pCreateInfo->minImageCount;
        if (imagePolicyInput.configuredBackbufferCount >= 2) {
            VkPhysicalDevice physDev = disp->physicalDevice;
            VkInstance inst = VulkanLayerState::Get().GetInstanceFromPhysicalDevice(physDev);
            InstanceDispatch* instDisp = VulkanLayerState::Get().GetInstanceDispatch(inst);
            if (instDisp && instDisp->fp_vkGetPhysicalDeviceSurfaceCapabilitiesKHR) {
                // Deliberately not value-initialized: VkSurfaceTransformFlagBitsKHR
                // has no zero enumerator, and the driver fills every field CE
                // reads before the success return this is guarded on.
                VkSurfaceCapabilitiesKHR caps;
                if (instDisp->fp_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physDev, pCreateInfo->surface, &caps) ==
                    VK_SUCCESS) {
                    imagePolicyInput.surfaceCapabilitiesKnown = true;
                    imagePolicyInput.surfaceMinImageCount = caps.minImageCount;
                    imagePolicyInput.surfaceMaxImageCount = caps.maxImageCount;
                }
            }
        }
        // CE reads presentable images - the sharpen pass copies the frame it is
        // about to filter, and inject capture copies it to the encoder - which a
        // swapchain only permits when it was created with TRANSFER_SRC. The bit
        // is requested here or never; it is never assumed at use time.
        {
            ce::vulkan_swapchain_usage::Input usageInput = {};
            usageInput.applicationUsage = pCreateInfo->imageUsage;
            VkPhysicalDevice usagePhysDev = disp->physicalDevice;
            VkInstance usageInst = VulkanLayerState::Get().GetInstanceFromPhysicalDevice(usagePhysDev);
            InstanceDispatch* usageInstDisp = VulkanLayerState::Get().GetInstanceDispatch(usageInst);
            if (usageInstDisp && usageInstDisp->fp_vkGetPhysicalDeviceSurfaceCapabilitiesKHR) {
                // Deliberately not value-initialized: VkSurfaceTransformFlagBitsKHR
                // has no zero enumerator and the driver fills every field read
                // below before the success return this is guarded on.
                VkSurfaceCapabilitiesKHR usageCaps;
                if (usageInstDisp->fp_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(usagePhysDev, pCreateInfo->surface,
                                                                                &usageCaps) == VK_SUCCESS) {
                    usageInput.surfaceCapabilitiesKnown = true;
                    usageInput.supportedUsage = usageCaps.supportedUsageFlags;
                }
            }
            const ce::vulkan_swapchain_usage::Decision usagePolicy =
                ce::vulkan_swapchain_usage::Decide(usageInput);
            if (usagePolicy.overrideApplied) {
                modifiedCI.imageUsage = usagePolicy.usage;
                modified = true;
            }
            LayerLog("Vulkan Layer: swapchain imageUsage 0x%x -> 0x%x (%s)", pCreateInfo->imageUsage,
                     usagePolicy.usage, usagePolicy.reason);
        }

        const ce::vulkan_swapchain_image_policy::Decision imagePolicy =
            ce::vulkan_swapchain_image_policy::Decide(imagePolicyInput);
        if (imagePolicy.overrideApplied) {
            modifiedCI.minImageCount = imagePolicy.minImageCount;
            modified = true;
            LayerLog("Vulkan Layer: Overriding minImageCount %u -> %u (configured=%d surfaceMin=%u surfaceMax=%u%s)",
                     pCreateInfo->minImageCount, modifiedCI.minImageCount,
                     imagePolicyInput.configuredBackbufferCount, imagePolicyInput.surfaceMinImageCount,
                     imagePolicyInput.surfaceMaxImageCount,
                     imagePolicy.clampedToSurfaceMaximum ? " clamped-to-surface-maximum" : "");
        } else if (imagePolicy.reductionSkipped) {
            LayerLog(
                "Vulkan Layer: minImageCount override skipped configured=%d game=%u (a reduction would take away the "
                "acquire headroom the game declared; keeping the game's count)",
                imagePolicyInput.configuredBackbufferCount, pCreateInfo->minImageCount);
        } else if (imagePolicy.skippedUnknownCapabilities) {
            LayerLog(
                "Vulkan Layer: minImageCount override skipped configured=%d game=%u - surface capabilities "
                "unavailable, so the request cannot be validated against the surface maximum",
                imagePolicyInput.configuredBackbufferCount, pCreateInfo->minImageCount);
        }
    }

    const VkSwapchainCreateInfoKHR* pFinalCI = modified ? &modifiedCI : pCreateInfo;

    // CRITICAL: Clean up old swapchain resources before creating new one
    // This prevents fence/semaphore conflicts when the game recreates the swapchain
    if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE) {
        LayerLog("Vulkan Layer: Cleaning up old swapchain 0x%llx before recreation",
                 LayerLogHandle(pCreateInfo->oldSwapchain));
        SwapchainData* oldSd = VulkanLayerState::Get().GetSwapchainData(pCreateInfo->oldSwapchain);
        if (oldSd) {
            ReleaseSharpenForSwapchain(oldSd->device, pCreateInfo->oldSwapchain);
            CleanupOverlay(oldSd->device);
        }
        VulkanLayerState::Get().UnregisterSwapchain(pCreateInfo->oldSwapchain);
    }

    // CE overrides VkSwapchainCreateInfoKHR::presentMode, but that is not the
    // only place a present mode can be selected: VK_EXT_swapchain_maintenance1
    // lets an application list compatible modes here and then pick one per
    // present. Portal RTX presents a swapchain CE created as FIFO through DXGI
    // with SyncInterval=0 plus DXGI_PRESENT_ALLOW_TEARING, which is what a
    // per-present Immediate selection would look like from below, so record the
    // chain CE was handed rather than guessing about it again.
    LogPresentModeSelectionChain("vkCreateSwapchainKHR", pCreateInfo->pNext);

    // Native DXGI hooks must stand down before the ICD creates its private WSI swapchain.
    // A failed attempt drops this temporary claim without disturbing another live swapchain.
    LayerIPC_BeginSwapchainCreation();
    VkResult res = disp->fp_vkCreateSwapchainKHR(device, pFinalCI, pAllocator, pSwapchain);
    LayerIPC_EndSwapchainCreation(res == VK_SUCCESS ? *pSwapchain : VK_NULL_HANDLE, pCreateInfo->oldSwapchain);
    // The sharing mode decides whether CE may write the swapchain image from a
    // queue family other than the presenting one without an ownership transfer.
    // EXCLUSIVE is fine as long as CE uses the family the game rendered on,
    // which is what the reserved overlay queue guarantees; record it so a real
    // run can prove which case a title is in.
    LayerLog(
        "Vulkan Layer: vkCreateSwapchainKHR driver returned: %d (presentMode=%d sharingMode=%s familyCount=%u "
        "imageUsage=0x%x flags=0x%x)",
        res, static_cast<int>(pFinalCI->presentMode),
        pCreateInfo->imageSharingMode == VK_SHARING_MODE_CONCURRENT ? "concurrent" : "exclusive",
        pCreateInfo->queueFamilyIndexCount, pCreateInfo->imageUsage, pFinalCI->flags);
    if (res == VK_SUCCESS) {
        auto* sd = new SwapchainData();
        sd->swapchain = *pSwapchain;
        sd->device = device;
        sd->format = pCreateInfo->imageFormat;
        sd->colorSpace = pCreateInfo->imageColorSpace;
        sd->extent = pCreateInfo->imageExtent;
        sd->imageUsage = pCreateInfo->imageUsage;
        sd->presentMode = pFinalCI->presentMode;

        uint32_t count = 0;
        disp->fp_vkGetSwapchainImagesKHR(device, *pSwapchain, &count, nullptr);
        sd->images.resize(count);
        disp->fp_vkGetSwapchainImagesKHR(device, *pSwapchain, &count, sd->images.data());
        sd->imageCount = count;
        if (count > 0) {
            sd->imageAcquireGeneration = std::make_unique<std::atomic<uint64_t>[]>(count);
            for (uint32_t i = 0; i < count; ++i)
                sd->imageAcquireGeneration[i].store(0, std::memory_order_relaxed);
        }
        // Once per swapchain, not per frame: the acquire headroom a game has is
        // `count - surfaceCaps.minImageCount`, so a session that fails inside
        // vkAcquireNextImageKHR has to be able to prove from the log whether CE
        // asked the driver for a different count than the game did.
        LayerLog("Vulkan Layer: Swapchain 0x%llx images=%u (game asked minImageCount=%u, CE requested %u)",
                 LayerLogHandle(*pSwapchain),
                 count, pCreateInfo->minImageCount, pFinalCI->minImageCount);

        sd->window = VulkanLayerState::Get().GetSurfaceWindow(pCreateInfo->surface);
        AdoptVulkanQueueDepthWindow(*sd);
        PublishVblankCeiling(disp, *pFinalCI, sd->window);
        if (g_LayerState.whitelisted.load(std::memory_order_acquire))
            LogPresentationPathIfChanged("vkCreateSwapchainKHR", *sd, true);
        const bool isTinySwapchain = (sd->extent.width < 320 || sd->extent.height < 180);
        const bool activateNow = g_LayerState.whitelisted.load(std::memory_order_acquire);
        // A window beside the game's would take the textures of a running recording away. If it takes the game's place
        // later, its present hands its own over.
        const bool showsGame = LayerIPC_ShowsGame(LayerLogHandle(*pSwapchain));
        if (activateNow && isTinySwapchain) {
            LayerLog(
                "Vulkan Layer: [Info] Skipping overlay/capture init for tiny "
                "swapchain %ux%u",
                sd->extent.width, sd->extent.height);
        } else if (activateNow) {
            LayerLog("Vulkan Layer: Initializing overlay for swapchain 0x%llx, images=%d", LayerLogHandle(*pSwapchain),
                     count);
            InitializeOverlay(device, *pSwapchain, sd->format, sd->colorSpace, sd->extent, sd->imageUsage, count,
                              sd->images.data(), sd->window);
            LayerLog(
                "Vulkan Layer: InitializeOverlay returned, registering "
                "swapchain");
            if (showsGame)
                InitializeCapture(*sd);
        }
        sd->runtimeInitialized.store(activateNow, std::memory_order_release);
        if (activateNow && showsGame) {
            sd->captureHostGeneration.store(g_LayerHostGeneration.load(std::memory_order_acquire),
                                            std::memory_order_release);
        }

        VulkanLayerState::Get().RegisterSwapchain(*pSwapchain, sd);
        // The images are what a third-party overlay's submit is resolved
        // against when it lands below that overlay.
        ce::vulkan_pre_third_party::NoteSwapchainCreated(device, *pSwapchain, sd->images.data(), count);
        // A new swapchain generation is one present-topology boundary. The
        // present hook also catches a live queue-family move on the same
        // generation before re-arming this bounded identification window.
        VulkanLayerState::Get().ArmPresentTopologyLearning();
        LayerLog("Vulkan Layer: Swapchain registration complete");
    }
    LayerLog("Vulkan Layer: vkCreateSwapchainKHR returning: %d", res);
    return res;
}

VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                         const VkAllocationCallbacks* pAllocator) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    // Presentable images die with their swapchain, so every CE object built over
    // them has to be gone before the driver gets the destroy. Releasing at the
    // next create instead leaves CE holding views over freed images and then
    // hands those stale views back to the driver, which is a use-after-free the
    // NVIDIA kernel driver answers with a GPU error and a lost device.
    // The sharpen pass follows the same rule: it holds a view and framebuffer
    // per presentable image too.
    ReleaseSharpenForSwapchain(device, swapchain);
    // The clean frame held for CE's overlay is a copy of these images, read in their presents' wait chains.
    ce::vulkan_held_clean_frame::ReleaseForSwapchain(device, swapchain);
    ReleaseOverlayForSwapchain(device, swapchain);
    RetireCaptureSwapchain(device, swapchain);
    // Same rule for the limiter's record of the application's own VK_NV_low_latency2 mode: Clear()
    // restores that mode through this VkSwapchainKHR, and the limiter may not address a handle the
    // driver is about to free. Retired before the down-call, like everything else here.
    g_VulkanReflexLimiter.ForgetSwapchain(device, swapchain);
    if (disp && disp->fp_vkDestroySwapchainKHR)
        disp->fp_vkDestroySwapchainKHR(device, swapchain, pAllocator);
    // After the driver's destroy: that is the only point proving no present of
    // this swapchain is still waiting on a pre-overlay capture's gate semaphore.
    ce::vulkan_pre_third_party::NoteSwapchainDestroyed(device, swapchain);
    // The other half of the ordering: the semaphores composited presents waited
    // on may only be destroyed once the swapchain those presents were made
    // against is gone. A device-idle wait does not prove a present's semaphore
    // wait has executed - see overlay_present_semaphore_lifetime.
    DestroyDeferredSharpenSemaphores(device, swapchain);
    ce::vulkan_held_clean_frame::DestroyDeferredSemaphores(device, swapchain);
    DestroyDeferredOverlayPresentSemaphores(device, swapchain);
    RetireFlipMeteringSwapchain(swapchain);
    VulkanLayerState::Get().UnregisterSwapchain(swapchain);
    LayerIPC_SwapchainDestroyed(swapchain);
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                               uint32_t* pSwapchainImageCount,
                                                               VkImage* pSwapchainImages) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkGetSwapchainImagesKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    return disp->fp_vkGetSwapchainImagesKHR(device, swapchain, pSwapchainImageCount, pSwapchainImages);
}

namespace {

// Shared by both acquire entry points. `vkAcquireNextImage2KHR` is not a
// convenience wrapper an application may or may not use interchangeably: it is
// the only acquire a device-group-aware renderer calls, and every acquire that
// bypasses CE leaves `imageAcquireGeneration` frozen. Two things then break at
// once - the overlay's submission ring can never prove a slot's binary
// semaphore was consumed (IsSubmissionSlotReusable in
// overlay_submit_queue_policy.h) and grows to its safety bound before blocking
// the game's present thread, and the repeat-present guard in RenderOverlay
// loses its only evidence. The generation must therefore be maintained by
// whichever acquire the application actually calls.
SwapchainData* BeginAcquireBoundary(VkSwapchainKHR swapchain) {
    SwapchainData* sd = VulkanLayerState::Get().GetSwapchainData(swapchain);
    if (!sd)
        return nullptr;
    sd->lastAcquireThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    sd->lastAcquireTick.store(GetTickCount64(), std::memory_order_release);
    if (ce::interposer_output_pacing::PaceVulkanAtAcquire(sd->asyncPresentDetected.load(std::memory_order_acquire),
                                                       g_FGCompat.GetRuntimeMode())) {
        g_SharedFpsLimiter.SetIPCClient(&g_IPCClient);
        // Async-present games acquire from a different thread than they
        // present on, so the present-time wait cannot throttle production;
        // gate every acquire on the cadence grid instead.
        //
        // The site comes from what this callback structurally IS, not from the
        // wrapper probe: a DXVK D3D11 wrapper acquire does not observe the final
        // presentation (so it owns no output groups), but it is still one
        // acquire per frame and never a repeated callback, so it must never take
        // the duplicate window. Deriving the site from the probe gave it exactly
        // that window, and every skipped callback let a frame through unpaced
        // (HotS + DXVK: 142.84 fps against a 140 cap).
        const ce::fps_limiter_policy::PresentSite acquireSite =
            ce::fps_limiter_policy::ResolveAcquireBoundarySite(!IsDXVKD3D11WrapperLoaded());
        ce::vulkan_present_boundary::ReportAcquireTimeLimiterBoundary(sd, acquireSite);
        g_SharedFpsLimiter.Apply(false, acquireSite);
    }
    return sd;
}

// A successful acquire is the proof the overlay's submission ring needs that
// every present of this image - including the one that waited on a slot's
// binary semaphore - has executed its wait, and the proof RenderOverlay needs
// that the image the runtime is presenting is not the one it already
// composited into.
void EndAcquireBoundary(SwapchainData* sd, VkResult acquireResult, const uint32_t* pImageIndex) {
    if (acquireResult != VK_SUCCESS && sd)
        LogSwapchainInvalidationResult("vkAcquireNextImageKHR", acquireResult, sd->swapchain);
    if ((acquireResult == VK_SUCCESS || acquireResult == VK_SUBOPTIMAL_KHR) && sd && pImageIndex &&
        sd->imageAcquireGeneration && *pImageIndex < sd->imageCount) {
        sd->imageAcquireGeneration[*pImageIndex].fetch_add(1, std::memory_order_acq_rel);
        // The acquire FIFO is the fallback answer to "which image is the
        // third-party overlay about to draw into" when no submitted command
        // buffer names one.
        ce::vulkan_pre_third_party::NoteAcquired(sd->swapchain, *pImageIndex);
    }
}

}  // namespace

void LogSwapchainInvalidationResult(const char* call, VkResult result, VkSwapchainKHR swapchain) {
    const char* name = swapchain_result::InvalidationResultName(static_cast<int32_t>(result));
    if (!name)
        return;
    static std::atomic<uint32_t> occurrences{0};
    const uint32_t occurrence = occurrences.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!ce::log_meter::ShouldLogCadence(occurrence, 32, 1024))
        return;
    const SwapchainData* sd = swapchain ? VulkanLayerState::Get().GetSwapchainData(swapchain) : nullptr;
    // The handle goes last: it is a 64-bit integer on 32-bit builds.
    LayerLog("Vulkan Layer: %s returned %s (%d) - the application is told to recreate the swapchain "
             "(%ux%u, occurrence #%u) 0x%llx",
             call, name, static_cast<int>(result), sd ? sd->extent.width : 0u, sd ? sd->extent.height : 0u,
             occurrence, LayerLogHandle(swapchain));
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                             uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                                             uint32_t* pImageIndex) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkAcquireNextImageKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire))
        return disp->fp_vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);

    SwapchainData* sd = BeginAcquireBoundary(swapchain);
    const VkResult acquireResult =
        disp->fp_vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, pImageIndex);
    EndAcquireBoundary(sd, acquireResult, pImageIndex);
    return acquireResult;
}

VKAPI_ATTR VkResult VKAPI_CALL Capture_vkAcquireNextImage2KHR(VkDevice device,
                                                              const VkAcquireNextImageInfoKHR* pAcquireInfo,
                                                              uint32_t* pImageIndex) {
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp || !disp->fp_vkAcquireNextImage2KHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!g_LayerState.whitelisted.load(std::memory_order_acquire) || !pAcquireInfo)
        return disp->fp_vkAcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);

    SwapchainData* sd = BeginAcquireBoundary(pAcquireInfo->swapchain);
    const VkResult acquireResult = disp->fp_vkAcquireNextImage2KHR(device, pAcquireInfo, pImageIndex);
    EndAcquireBoundary(sd, acquireResult, pImageIndex);
    return acquireResult;
}

#ifdef VK_USE_PLATFORM_WIN32_KHR
VKAPI_ATTR VkResult VKAPI_CALL Capture_vkCreateWin32SurfaceKHR(VkInstance instance,
                                                               const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                                               const VkAllocationCallbacks* pAllocator,
                                                               VkSurfaceKHR* pSurface) {
    InstanceDispatch* disp = VulkanLayerState::Get().GetInstanceDispatch(instance);
    if (!disp || !disp->fp_vkCreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = disp->fp_vkCreateWin32SurfaceKHR(instance, pCreateInfo, pAllocator, pSurface);
    if (res == VK_SUCCESS) {
        // The owning instance is recorded with the surface so vkDestroyInstance
        // can retire surfaces the application never destroyed explicitly.
        VulkanLayerState::Get().RegisterSurface(*pSurface, pCreateInfo->hwnd, instance);
    }
    return res;
}

// Forwarding destroy hook so the WSI bridge can retire the surface's window:
// without it, a recycled HWND value would stay authorized after the surface
// that made it a Vulkan target is gone.
VKAPI_ATTR void VKAPI_CALL Capture_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                       const VkAllocationCallbacks* pAllocator) {
    InstanceDispatch* disp = VulkanLayerState::Get().GetInstanceDispatch(instance);
    if (disp && disp->fp_vkDestroySurfaceKHR)
        disp->fp_vkDestroySurfaceKHR(instance, surface, pAllocator);
    VulkanLayerState::Get().UnregisterSurface(surface);
}
#endif

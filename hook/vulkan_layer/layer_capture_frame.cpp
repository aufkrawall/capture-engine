#include "layer_capture_internal.h"

#include "common/ipc/inject_transport_snapshot.h"
#include "common/platform/raii_helpers.h"

void InstallEncoderCaptureTextures(SharedTextureEntry&& entry, DeviceDispatch* disp) {
    for (auto it = layer_capture_g_TextureCache.begin(); it != layer_capture_g_TextureCache.end();) {
        if (it->vkDevice == entry.vkDevice && it->luidKey == entry.luidKey &&
            it->width == entry.width && it->height == entry.height && it->vkFormat == entry.vkFormat) {
            DestroySharedTextureEntryResources(*it, disp);
            it = layer_capture_g_TextureCache.erase(it);
        } else {
            ++it;
        }
    }
    layer_capture_g_TextureCache.push_back(std::move(entry));
}

void InitializeCapture(VkDevice device, VkSwapchainKHR swapchain, VkFormat format, VkColorSpaceKHR colorSpace,
                       VkExtent2D extent,
                       uint32_t imageCount) {
    LayerLog(
        "Vulkan Layer: InitializeCapture(device=%p, images=%d, size=%dx%d, "
        "vkFormat=%d)",
        device, imageCount, extent.width, extent.height, format);
    const auto presentationEncoding = ce::presentation_color::ResolveVulkan(format, colorSpace);

    std::unique_lock<std::mutex> lock(layer_capture_g_CaptureMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        if (auto* mem = g_IPCClient.GetSharedMem())
            mem->runtimeState.injectProducerCaptureLockDrops.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint64_t> s_initializeContentionCount{0};
        const uint64_t count = s_initializeContentionCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 10 || (count % 1000) == 0) {
            LayerLog("Vulkan Layer: non-blocking capture initialization deferred by state contention #%llu",
                     static_cast<unsigned long long>(count));
        }
        return;
    }

    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (!disp) {
        LayerLog("Vulkan Layer: [Error] No dispatch for device %p", device);
        return;
    }
    if (!disp->captureInteropEnabled) {
        static std::atomic<int> s_captureCapabilityLogCount{0};
        if (s_captureCapabilityLogCount.fetch_add(1, std::memory_order_relaxed) < 3) {
            LayerLog(
                "Vulkan Layer: Capture disabled for device %p because required Win32 external-memory/fence "
                "features were unavailable at device creation",
                device);
        }
        return;
    }
    if (g_IPCClient.GetSharedMem() && !LayerIPC_MayPublishTransport())
        return;  // made up for by the present that finds this process followed (RepublishCaptureTransportForHost)
    if (swapchain == VK_NULL_HANDLE || imageCount == 0 || extent.width == 0 || extent.height == 0) {
        LayerLog("Vulkan Layer: [Error] Invalid capture initialization inputs (swapchain=0x%llx images=%u size=%ux%u)",
                 LayerLogHandle(swapchain), imageCount, extent.width, extent.height);
        return;
    }
    const bool convertsFormat = ce::vulkan_transport::NeedsConversion(format);
    if (DxgiFormat(format) == DXGI_FORMAT_UNKNOWN ||
        (convertsFormat && (!disp->fp_vkCmdBlitImage ||
                            !ce::vulkan_transport::CanConvert(
                                VulkanLayerState::Get().GetInstanceDispatch(
                                    VulkanLayerState::Get().GetInstanceFromPhysicalDevice(disp->physicalDevice)),
                                disp->physicalDevice, format)))) {
        LayerLog("Vulkan Layer: [Error] Capture format %d has no DXGI shared format it can be copied to", format);
        return;
    }
    auto* mem = g_IPCClient.GetSharedMem();
    if (presentationEncoding == ce::presentation_color::Encoding::Unsupported) {
        LayerLog("Vulkan Layer: [Error] Unsupported capture presentation contract format=%d colorSpace=%d", format,
                 colorSpace);
        return;
    }
    LayerLog("Vulkan Layer: Capture presentation contract format=%d colorSpace=%d encoding=%s", format, colorSpace,
             ce::presentation_color::Describe(presentationEncoding));

    // Get LUID for GPU identification
    LUID luid = {};
    if (!GetLUIDFromPhysicalDevice(disp->physicalDevice, &luid)) {
        LayerLog("Vulkan Layer: [Error] Failed to get LUID from physical device");
        return;
    }
    uint64_t luidKey = MakeLuidKey(luid);

    SharedMemoryLayout* generationSharedMem = mem;
    const bool retiredLeasesDrained =
        !generationSharedMem || generationSharedMem->frameRing.readIndex.load(std::memory_order_acquire) ==
                                    generationSharedMem->frameRing.writeIndex.load(std::memory_order_acquire);
    for (const auto& retired : layer_capture_g_RetiredCaptureStates) {
        if (retired.device != device)
            continue;
        const bool retiredCopiesComplete = CaptureStateCopiesComplete(retired, disp);
        if (!retiredLeasesDrained || !retiredCopiesComplete) {
            // Every Present retries this; a lease media never returns would otherwise
            // stall capture with no trace in the log.
            static std::atomic<uint64_t> s_retiredDrainDeferrals{0};
            const uint64_t deferrals = s_retiredDrainDeferrals.fetch_add(1, std::memory_order_relaxed) + 1;
            if (deferrals <= 12 || (deferrals % 1000) == 0) {
                LayerLog(
                    "Vulkan Layer: Deferring capture for swapchain 0x%llx until retired generation 0x%llx drains "
                    "(ringRead=%u ringWrite=%u copiesComplete=%d deferral=%llu)",
                    LayerLogHandle(swapchain), LayerLogHandle(retired.swapchain),
                    generationSharedMem ? generationSharedMem->frameRing.readIndex.load(std::memory_order_acquire) : 0u,
                    generationSharedMem ? generationSharedMem->frameRing.writeIndex.load(std::memory_order_acquire) : 0u,
                    retiredCopiesComplete ? 1 : 0, static_cast<unsigned long long>(deferrals));
            }
            return;
        }
    }

    // Check for existing state
    auto it = layer_capture_g_CaptureStates.find(device);
    if (it != layer_capture_g_CaptureStates.end()) {
        const uint32_t normalizedFormat = TextureFormat(format);
        const size_t expectedSubmissionCount = std::max<size_t>(imageCount, SHARED_TEXTURE_SLOT_COUNT);
        if (it->second.initialized && it->second.luidKey == luidKey && it->second.swapchain == swapchain &&
            it->second.captureWidth == extent.width && it->second.captureHeight == extent.height &&
            it->second.captureFormat == normalizedFormat && it->second.convertsFormat == convertsFormat &&
            it->second.colorSpace == colorSpace &&
            it->second.copyFences.size() == expectedSubmissionCount &&
            it->second.signalSemaphores.size() == imageCount) {
            LayerIPC_SetLUID(static_cast<int32_t>(luid.LowPart), luid.HighPart);
            return;
        }

        SharedMemoryLayout* sharedMem = g_IPCClient.GetSharedMem();
        const bool leasesDrained = !sharedMem || sharedMem->frameRing.readIndex.load(std::memory_order_acquire) ==
                                                     sharedMem->frameRing.writeIndex.load(std::memory_order_acquire);
        if (!leasesDrained || !CaptureStateCopiesComplete(it->second, disp)) {
            static std::atomic<int> s_generationDrainLogCount{0};
            if (s_generationDrainLogCount.fetch_add(1, std::memory_order_relaxed) < 12) {
                LayerLog(
                    "Vulkan Layer: Deferring capture generation switch 0x%llx -> 0x%llx until old leases/GPU copies "
                    "drain",
                    LayerLogHandle(it->second.swapchain), LayerLogHandle(swapchain));
            }
            return;
        }
        LayerLog("Vulkan Layer: Retiring capture state for replaced swapchain 0x%llx -> 0x%llx (%ux%u/%u -> %ux%u/%u)",
                 LayerLogHandle(it->second.swapchain), LayerLogHandle(swapchain), it->second.captureWidth, it->second.captureHeight,
                 it->second.captureFormat, extent.width, extent.height, normalizedFormat);
        layer_capture_g_RetiredCaptureStates.emplace_back(std::move(it->second));
        layer_capture_g_CaptureStates.erase(it);
    }

    const auto luidLow = static_cast<int32_t>(luid.LowPart);
    LayerIPC_SetLUID(luidLow, luid.HighPart);

    // Once old leases and GPU copies are complete, no capture state can still
    // reference texture generations for obsolete dimensions/formats. Reclaim
    // them instead of accumulating VRAM across repeated resizes.
    {
        const uint32_t normalizedFormat = TextureFormat(format);
        std::lock_guard<std::mutex> textureLock(layer_capture_g_InteropMutex);
        for (auto textureIt = layer_capture_g_TextureCache.begin(); textureIt != layer_capture_g_TextureCache.end();) {
            if (textureIt->vkDevice == device &&
                (textureIt->encoderTextureImport || textureIt->width != extent.width ||
                 textureIt->height != extent.height ||
                 textureIt->vkFormat != normalizedFormat)) {
                DestroySharedTextureEntryResources(*textureIt, disp);
                textureIt = layer_capture_g_TextureCache.erase(textureIt);
            } else {
                ++textureIt;
            }
        }
    }

    // Get shared textures (creates if needed)
    // For DXVK, we'll try encoder-created KMT textures first (imported into Vulkan)
    SharedTextureEntry* sharedTextures = nullptr;
    SharedTextureEntry encoderEntry;
    ce::EncoderKmtImportRetry encoderImport;
    HANDLE kmtHandles[ENCODER_TEXTURE_SLOT_COUNT] = {};
    auto cleanupCandidate = ce::make_scope_guard([&] {
        if (!encoderEntry.vkImages.empty())
            DestroySharedTextureEntryResources(encoderEntry, disp);
    });
    const VulkanCaptureInteropMode interopMode = DetectVulkanInteropMode();
    const bool allowDxvkEncoderTextures = (interopMode == VulkanCaptureInteropMode::kDxvkD3D11);
    LayerLog("Vulkan Layer: Capture interop mode = %s", VulkanInteropModeToString(interopMode));
    if (interopMode == VulkanCaptureInteropMode::kNative) {
        LayerLog("Vulkan Layer: Native Vulkan detected - encoder KMT adoption disabled");
    }

    if (mem) {
        // Another game's textures, and what it asks media for, are not touched once the session follows that one.
        const ce::producer::Turn turn(*mem, GetCurrentProcessId(), ce::producer::VacantPlace::kLeave);
        if (!turn)
            return;  // the capture path comes back here
        mem->useEncoderTextures.store(false, std::memory_order_release);
        if (allowDxvkEncoderTextures) {
            // Old leases and GPU copies have drained. Publish the new request before
            // withdrawing the old export so media creates textures for this swapchain.
            mem->SetWidth(extent.width);
            mem->SetHeight(extent.height);
            mem->SetFormat(DxgiFormat(format));
        }
        mem->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagEncoderKmtRequested, allowDxvkEncoderTextures);
    }
    if (allowDxvkEncoderTextures && mem) {
        // DXVK D3D11 zero-copy path: import encoder's KMT handles into Vulkan.
        const uint32_t ourDxgiFormat = DxgiFormat(format);
        const auto offer = ce::ValidateEncoderKmtOffer(*mem, extent.width, extent.height, ourDxgiFormat,
                                                       luidKey);
        if (offer == ce::EncoderKmtOffer::Withdrawn) {
            LayerLog("Vulkan Layer: Requesting encoder KMT textures for %ux%u format=%u adapter=%08x:%08x",
                     extent.width, extent.height, ourDxgiFormat, static_cast<unsigned>(luid.HighPart),
                     static_cast<unsigned>(luid.LowPart));
        }

        LayerLog(
            "Vulkan Layer: DXVK InitCapture - VkFmt=%d NormVkFmt=%d DXGIFmt=%d - "
            "published %dx%d, checking encoder KMT textures",
            format, TextureFormat(format), ourDxgiFormat, extent.width, extent.height);

        // Never block swapchain creation waiting for the media process. The
        // capture hot path already retries encoder KMT adoption once media has
        // published the textures, so an immediate interop fallback is lossless.
        if (offer == ce::EncoderKmtOffer::Matches) {
            if (ImportEncoderKmtTextures(device, disp, luidKey, extent.width, extent.height,
                                         TextureFormat(format), mem, &encoderEntry, kmtHandles)) {
                sharedTextures = &encoderEntry;
            } else {
                // The capture hot path retries (bounded) once media republishes the withdrawn offer.
                const bool giveUp = encoderImport.NoteFailure(0) == ce::EncoderKmtImportFailure::GiveUp;
                if (giveUp)
                    mem->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagEncoderKmtRequested, false);
                mem->encoderTextures.kmtReady.store(false, std::memory_order_release);
                LayerLog("Vulkan Layer: [Warn] Failed to import encoder KMT textures; withdrew offer and falling back "
                         "to interop (failure %u/%u, %s)",
                         encoderImport.failures, ce::kEncoderKmtImportAttempts,
                         giveUp ? "giving up" : "retrying");
            }
        }
    }
    const bool usingEncoderTextures = sharedTextures == &encoderEntry;

    // Fallback: D3D11 interop textures (non-DXVK or when encoder textures unavailable)
    if (!sharedTextures) {
        sharedTextures = GetOrCreateSharedTextures(device, disp, disp->physicalDevice, luid, extent.width,
                                                   extent.height, TextureFormat(format));
    }
    if (!sharedTextures || !sharedTextures->valid) {
        LayerLog("Vulkan Layer: [Error] Failed to get shared textures");
        return;
    }

    if (!usingEncoderTextures) {
        if (!allowDxvkEncoderTextures && mem) {
            LayerLog("Vulkan Layer: Native Vulkan mode - keeping IPC relay path (encoder KMT adoption disabled)");
        }

    }

    VulkanCaptureState state = {};
    state.encoderImport = encoderImport;
    state.device = device;
    state.swapchain = swapchain;
    state.luidKey = luidKey;
    state.captureWidth = extent.width;
    state.captureHeight = extent.height;
    state.captureFormat = TextureFormat(format);
    state.convertsFormat = convertsFormat;
    state.colorSpace = colorSpace;
    state.interopMode = interopMode;
    state.initialized = false;

    const uint32_t captureSubmissionCount = std::max<uint32_t>(imageCount, SHARED_TEXTURE_SLOT_COUNT);
    state.copyFences.resize(captureSubmissionCount);
    VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
    for (uint32_t i = 0; i < captureSubmissionCount; i++) {
        const VkResult fenceResult = disp->fp_vkCreateFence(device, &fenceInfo, nullptr, &state.copyFences[i]);
        if (fenceResult != VK_SUCCESS || state.copyFences[i] == VK_NULL_HANDLE) {
            LayerLog("Vulkan Layer: [Error] Failed to create capture fence %u/%u (result=%d)", i,
                     captureSubmissionCount, fenceResult);
            DestroyCaptureStateResources(state, disp);
            return;
        }
    }

    state.signalSemaphores.resize(imageCount);
    state.presentedImages.assign(imageCount, false);
    VkSemaphoreCreateInfo semInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (uint32_t i = 0; i < imageCount; i++) {
        const VkResult signalSemaphoreResult =
            disp->fp_vkCreateSemaphore(device, &semInfo, nullptr, &state.signalSemaphores[i]);
        if (signalSemaphoreResult != VK_SUCCESS || state.signalSemaphores[i] == VK_NULL_HANDLE) {
            LayerLog("Vulkan Layer: [Error] Failed to create capture signal semaphore %u/%u (result=%d)", i, imageCount,
                     signalSemaphoreResult);
            DestroyCaptureStateResources(state, disp);
            return;
        }
    }

    // D3D12_FENCE produces a standard fence handle that D3D11 OpenSharedFence
    // can consume in both the relay and media processes. OPAQUE_WIN32 is not a
    // D3D fence and must never be published as though it were one.
    constexpr VkExternalSemaphoreHandleTypeFlagBits semHandleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;

    VkSemaphoreTypeCreateInfo timelineInfo{};
    timelineInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineInfo.initialValue = 0;

    // Explicit security attributes for cross-process fence access.
    // Without this, the D3D12_FENCE handle may lack sufficient access rights
    // and OpenSharedFence fails in the encoder process.
    SECURITY_ATTRIBUTES secAttr = {};
    secAttr.nLength = sizeof(SECURITY_ATTRIBUTES);
    secAttr.bInheritHandle = FALSE;
    secAttr.lpSecurityDescriptor = nullptr;  // Default security descriptor (full access)

    VkExportSemaphoreWin32HandleInfoKHR exportWin32Info{};
    exportWin32Info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
    exportWin32Info.pAttributes = &secAttr;
    exportWin32Info.dwAccess = GENERIC_ALL;
    exportWin32Info.name = nullptr;
    exportWin32Info.pNext = &timelineInfo;

    VkExportSemaphoreCreateInfo exportInfo{};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    exportInfo.handleTypes = semHandleType;
    exportInfo.pNext = &exportWin32Info;

    VkSemaphoreCreateInfo timelineSemInfo{};
    timelineSemInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    timelineSemInfo.pNext = &exportInfo;

    VkResult semResult = disp->fp_vkCreateSemaphore(device, &timelineSemInfo, nullptr, &state.timelineSemaphore);

    if (semResult == VK_SUCCESS) {
        if (disp->fp_vkGetSemaphoreWin32HandleKHR) {
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
            VkSemaphoreGetWin32HandleInfoKHR getHandleInfo{};
            getHandleInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR;
            getHandleInfo.semaphore = state.timelineSemaphore;
            getHandleInfo.handleType = semHandleType;

            HANDLE hFence = nullptr;
            VkResult fenceRes = disp->fp_vkGetSemaphoreWin32HandleKHR(device, &getHandleInfo, &hFence);

            if (fenceRes == VK_SUCCESS && hFence) {
                state.sharedFenceHandle = hFence;
                LayerLog("Vulkan Layer: Created D3D12 shared fence %p", hFence);
            } else {
                LayerLog("Vulkan Layer: [Error] Failed to get fence handle (vkResult=%d)", fenceRes);
            }
        }
    } else {
        LayerLog("Vulkan Layer: [Error] Failed to create timeline semaphore (vkResult=%d)", semResult);
    }
    if (semResult != VK_SUCCESS || state.timelineSemaphore == VK_NULL_HANDLE || !state.sharedFenceHandle) {
        LayerLog(
            "Vulkan Layer: [Error] Capture initialization requires an exportable timeline fence; disabling "
            "capture for this swapchain");
        DestroyCaptureStateResources(state, disp);
        return;
    }

    // Set up D3D11 relay for IPC if needed (KMT path with relay textures)
    if (sharedTextures->hasIpcRelay && state.sharedFenceHandle) {
        std::lock_guard<std::mutex> interopLock(layer_capture_g_InteropMutex);
        D3D11InteropDevice* interopDev = nullptr;
        for (auto& dev : layer_capture_g_D3D11Devices) {
            if (dev.luidKey == luidKey && dev.valid) {
                interopDev = &dev;
                break;
            }
        }
        if (interopDev) {
            // Get ID3D11Device5 for OpenSharedFence
            ComPtr<ID3D11Device5> device5;
            HRESULT hr = interopDev->device->QueryInterface(IID_PPV_ARGS(&device5));
            if (SUCCEEDED(hr) && device5) {
                hr = device5->OpenSharedFence(state.sharedFenceHandle, IID_PPV_ARGS(&state.d3d11Fence));
                if (SUCCEEDED(hr) && state.d3d11Fence) {
                    LayerLog("Vulkan Layer: Opened D3D11 fence for IPC relay");
                } else {
                    LayerLog("Vulkan Layer: [Error] OpenSharedFence failed (hr=0x%08X)", static_cast<uint32_t>(hr));
                }
            } else {
                LayerLog("Vulkan Layer: [Error] ID3D11Device5 unavailable (hr=0x%08X)", static_cast<uint32_t>(hr));
            }

            // Get ID3D11DeviceContext4 for Wait/Signal
            hr = interopDev->context->QueryInterface(IID_PPV_ARGS(&state.d3d11Context4));
            if (SUCCEEDED(hr) && state.d3d11Context4) {
                LayerLog("Vulkan Layer: IPC relay D3D11 context ready");
            } else {
                LayerLog("Vulkan Layer: [Error] ID3D11DeviceContext4 unavailable (hr=0x%08X)", static_cast<uint32_t>(hr));
                if (state.d3d11Fence) {
                    state.d3d11Fence->Release();
                    state.d3d11Fence = nullptr;
                }
            }

            // Create a D3D11-native shared IPC fence whenever relay is active and D3D11 context is available.
            // Even when Vulkan exports D3D12_FENCE, some driver/runtime combinations can fail OpenSharedFence
            // in the encoder process. A D3D11-created shared fence is generally more interoperable.
            if (state.d3d11Fence && state.d3d11Context4 && device5) {
                hr = device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&state.d3d11IpcFence));
                if (SUCCEEDED(hr) && state.d3d11IpcFence) {
                    SECURITY_ATTRIBUTES ipcFenceSecAttr = {};
                    ipcFenceSecAttr.nLength = sizeof(ipcFenceSecAttr);
                    ipcFenceSecAttr.bInheritHandle = FALSE;
                    ipcFenceSecAttr.lpSecurityDescriptor = nullptr;

                    state.ipcFenceHandle = nullptr;
                    hr = state.d3d11IpcFence->CreateSharedHandle(&ipcFenceSecAttr, GENERIC_ALL, nullptr,
                                                                 &state.ipcFenceHandle);
                    if (SUCCEEDED(hr) && state.ipcFenceHandle) {
                        LayerLog("Vulkan Layer: Created D3D11 IPC fence, handle=%p", state.ipcFenceHandle);
                    } else {
                        LayerLog("Vulkan Layer: [Error] IPC fence CreateSharedHandle failed (hr=0x%08X, handle=%p)",
                                 static_cast<uint32_t>(hr), state.ipcFenceHandle);
                        if (state.ipcFenceHandle) {
                            CloseHandle(state.ipcFenceHandle);
                            state.ipcFenceHandle = nullptr;
                        }
                        state.d3d11IpcFence->Release();
                        state.d3d11IpcFence = nullptr;
                    }
                } else {
                    LayerLog("Vulkan Layer: [Error] CreateFence for IPC failed (hr=0x%08X)", static_cast<uint32_t>(hr));
                }
            }
        }
    }
    if (sharedTextures->hasIpcRelay && (!state.d3d11Fence || !state.d3d11Context4 || sharedTextures->vkImages.empty() ||
                                        sharedTextures->ipcTextures.size() < sharedTextures->vkImages.size() ||
                                        sharedTextures->textures.size() < sharedTextures->vkImages.size())) {
        LayerLog(
            "Vulkan Layer: [Error] IPC relay synchronization/resources are incomplete; capture will not "
            "publish unsynchronized relay textures");
        DestroyCaptureStateResources(state, disp);
        return;
    }

    // Publish the appropriate fence handle for the encoder.
    // When relay uses the shared Vulkan fence as its signal target, publish that
    // handle so the encoder can still wait on the post-relay fence value.
    HANDLE fenceToPublish = nullptr;
    if (state.ipcFenceHandle) {
        fenceToPublish = state.ipcFenceHandle;
    } else if (state.sharedFenceHandle) {
        fenceToPublish = state.sharedFenceHandle;
        if (sharedTextures->hasIpcRelay) {
            LayerLog("Vulkan Layer: [Warn] IPC relay fence export unavailable; falling back to shared Vulkan fence");
        }
    }

    if (usingEncoderTextures &&
        (mem != g_IPCClient.GetSharedMem() || !mem->encoderTextures.kmtReady.load(std::memory_order_acquire) ||
         mem->encoderTextures.GetKmtTextureHandle(0) != reinterpret_cast<uint64_t>(kmtHandles[0]))) {
        DestroyCaptureStateResources(state, disp);
        return;
    }
    mem = g_IPCClient.GetSharedMem();
    if (mem) {
        // Media reads the fence from the slot useEncoderTextures selects. Keying
        // this on encoderTextures.ready instead published a resize's new fence
        // where media never looked (it creates its textures at recording start),
        // so it kept waiting on the retired fence and deferred every frame once
        // the new values passed the old fence's last one.
        if (usingEncoderTextures) {
            {
                std::lock_guard<std::mutex> texLock(layer_capture_g_InteropMutex);
                InstallEncoderCaptureTextures(std::move(encoderEntry), disp);
            }
            cleanupCandidate.dismiss();
            LayerIPC_PublishTransport(kmtHandles, ENCODER_TEXTURE_SLOT_COUNT, extent.width, extent.height,
                                      DxgiFormat(format), fenceToPublish, true);
        } else {
            const auto& handles = sharedTextures->hasIpcRelay ? sharedTextures->ipcHandles : sharedTextures->textureHandles;
            LayerIPC_PublishTransport(handles.data(), static_cast<uint32_t>(handles.size()), extent.width,
                                      extent.height, DxgiFormat(format), fenceToPublish, false);
        }
        LayerLog(
            "Vulkan Layer: Capture fence handle %p (slot=%s usingEncoderTextures=%d "
            "encoderTexturesReady=%d)",
            fenceToPublish, usingEncoderTextures ? "encoderTextures" : "shared", usingEncoderTextures ? 1 : 0,
            mem->encoderTextures.ready.load(std::memory_order_acquire) ? 1 : 0);
    }

    state.initialized = true;
    LayerLog("Vulkan Layer: Zero-Copy Capture Initialized (%dx%d)", extent.width, extent.height);
    layer_capture_g_CaptureStates[device] = std::move(state);
}

ce::vulkan_capture_transport::HostRepublish RepublishCaptureTransportForHost(VkDevice device,
                                                                             VkSwapchainKHR swapchain) {
    using ce::vulkan_capture_transport::HostRepublish;
    if (!g_IPCClient.GetSharedMem())
        return HostRepublish::Rebuild;

    ce::vulkan_capture_transport::HostRepublishInput input;
    std::unique_lock<std::mutex> captureLock(layer_capture_g_CaptureMutex, std::try_to_lock);
    std::unique_lock<std::mutex> textureLock;
    VulkanCaptureState* state = nullptr;
    SharedTextureEntry* entry = nullptr;
    if (captureLock.owns_lock()) {
        auto stateIt = layer_capture_g_CaptureStates.find(device);
        input.stateCurrent = stateIt != layer_capture_g_CaptureStates.end() && stateIt->second.initialized &&
                             stateIt->second.swapchain == swapchain;
        if (input.stateCurrent)
            state = &stateIt->second;
        textureLock = std::unique_lock<std::mutex>(layer_capture_g_InteropMutex, std::try_to_lock);
        input.locksHeld = textureLock.owns_lock();
    }
    if (input.locksHeld && state) {
        for (SharedTextureEntry& candidate : layer_capture_g_TextureCache) {
            if (candidate.valid && candidate.vkDevice == device && candidate.luidKey == state->luidKey &&
                candidate.width == state->captureWidth && candidate.height == state->captureHeight &&
                candidate.vkFormat == state->captureFormat) {
                entry = &candidate;
                break;
            }
        }
    }
    const std::vector<HANDLE>* handles = nullptr;
    if (entry) {
        input.entryFound = true;
        input.entryIsEncoderTextureImport = entry->encoderTextureImport;
        handles = entry->hasIpcRelay ? &entry->ipcHandles : &entry->textureHandles;
        input.entryHandlesComplete =
            !handles->empty() && std::all_of(handles->begin(), handles->end(), [](HANDLE h) { return h != nullptr; });
    }

    const HostRepublish decision = ce::vulkan_capture_transport::DecideHostRepublish(input);
    if (decision == HostRepublish::Retry)
        return decision;
    if (decision == HostRepublish::Rebuild) {
        if (ce::vulkan_capture_transport::RebuildInvalidatesCurrentState(input)) {
            // An adopted import belongs to the previous host's media process.
            // Retire it and let capture initialization build a layer-owned
            // transport once this state's leases and copies have drained.
            if (entry && entry->encoderTextureImport)
                entry->valid = false;
            state->initialized = false;
        }
        static std::atomic<uint64_t> s_hostRebuildCount{0};
        const uint64_t rebuilds = s_hostRebuildCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (rebuilds <= 16 || (rebuilds % 100) == 0) {
            LayerLog(
                "[InjectLifecycle] Rebuilding Vulkan capture transport for host generation (swapchain=0x%llx "
                "stateCurrent=%d entry=%d encoderTextureImport=%d handlesComplete=%d rebuilds=%llu)",
                LayerLogHandle(swapchain), input.stateCurrent ? 1 : 0, input.entryFound ? 1 : 0,
                input.entryIsEncoderTextureImport ? 1 : 0, input.entryHandlesComplete ? 1 : 0,
                static_cast<unsigned long long>(rebuilds));
        }
        return decision;
    }

    // A replacement media process does not own any texture allocation that an
    // earlier host may have supplied. It opens the still-live shared transport
    // just like a game-owned generation.
    const bool relayFence =
        ce::vulkan_capture_transport::PublishesRelayFence(entry->hasIpcRelay, state->ipcFenceHandle != nullptr);
    HANDLE fenceHandle = relayFence ? state->ipcFenceHandle : state->sharedFenceHandle;
    if (!LayerIPC_PublishTransport(handles->data(), static_cast<uint32_t>(handles->size()), state->captureWidth,
                                   state->captureHeight, DxgiFormat(static_cast<VkFormat>(state->captureFormat)),
                                   fenceHandle, false))
        return decision;  // LayerIPC_ReplacingTransport() brings the swapchain back here
    state->encoderImport = {};  // a new host recording gets a fresh import budget
    g_IPCClient.GetSharedMem()->runtimeState.SetRuntimeFlag(
        kCaptureRuntimeFlagEncoderKmtRequested, state->interopMode == VulkanCaptureInteropMode::kDxvkD3D11);
    LayerLog(
        "[InjectLifecycle] Republished Vulkan capture transport for host generation (swapchain=0x%llx fence=%p "
        "relayFence=%d)",
        LayerLogHandle(swapchain), fenceHandle, relayFence ? 1 : 0);
    return decision;
}

void RetireCaptureSwapchain(VkDevice device, VkSwapchainKHR swapchain) {
    if (device == VK_NULL_HANDLE || swapchain == VK_NULL_HANDLE)
        return;
    std::lock_guard<std::mutex> lock(layer_capture_g_CaptureMutex);
    auto it = layer_capture_g_CaptureStates.find(device);
    if (it == layer_capture_g_CaptureStates.end() || it->second.swapchain != swapchain)
        return;
    it->second.initialized = false;
    layer_capture_g_RetiredCaptureStates.emplace_back(std::move(it->second));
    layer_capture_g_CaptureStates.erase(it);
    LayerLog("Vulkan Layer: Retired capture state for destroyed swapchain 0x%llx", LayerLogHandle(swapchain));
}

void CleanupCapture(VkDevice device) {
    std::lock_guard<std::mutex> lock(layer_capture_g_CaptureMutex);
    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    uint64_t luidKey = 0;

    auto it = layer_capture_g_CaptureStates.find(device);
    if (it != layer_capture_g_CaptureStates.end()) {
        luidKey = it->second.luidKey;
        DestroyCaptureStateResources(it->second, disp);
        layer_capture_g_CaptureStates.erase(it);
    }
    for (auto retired = layer_capture_g_RetiredCaptureStates.begin(); retired != layer_capture_g_RetiredCaptureStates.end();) {
        if (retired->device == device) {
            if (luidKey == 0)
                luidKey = retired->luidKey;
            DestroyCaptureStateResources(*retired, disp);
            retired = layer_capture_g_RetiredCaptureStates.erase(retired);
        } else {
            ++retired;
        }
    }

    if (luidKey != 0 && disp) {
        // CRITICAL FIX: Clean up texture cache entries for this device
        // This prevents memory leaks of D3D11 textures and Vulkan images
        std::lock_guard<std::mutex> interopLock(layer_capture_g_InteropMutex);
        for (auto entry = layer_capture_g_TextureCache.begin(); entry != layer_capture_g_TextureCache.end();) {
            if (entry->vkDevice == device) {
                DestroySharedTextureEntryResources(*entry, disp);
                LayerLog("Vulkan Layer: Cleaned up texture cache entry for LUID %llx", luidKey);
                entry = layer_capture_g_TextureCache.erase(entry);
            } else {
                ++entry;
            }
        }

        // Signal media process to release its preserved encoder textures.
        // The VkImages we exported are gone; the D3D11 textures in the media process
        // are now unused and should be freed to reclaim VRAM.
        auto* sharedMem = g_IPCClient.GetSharedMem();
        if (sharedMem && LayerIPC_OwnsTransport()) {  // else another game uses it now
            sharedMem->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagEncoderKmtRequested, false);
            if (sharedMem->useEncoderTextures.load(std::memory_order_acquire)) {
                sharedMem->useEncoderTextures.store(false, std::memory_order_release);
                sharedMem->encoderTextures.kmtReady.store(false, std::memory_order_release);
                LayerLog("Vulkan Layer: Cleared useEncoderTextures on vkDestroyDevice");
            }
        }
    }
}

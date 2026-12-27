#include "dx11_hook_internal.h"
#include "common/logging/log_meter.h"
#include "hook/runtime/hook_clock.h"

namespace {

// Applies the shared copy-query classification and reports the unusable-query
// case, which would otherwise silently look like permanent GPU busy-ness.
bool IsCaptureCopyQuerySlotReady(bool queryPresent, bool queryIssued, HRESULT queryHr, const char* apiTag,
                                 int32_t slot) {
    const CaptureCopyQuerySlotState state = ClassifyCaptureCopyQuerySlot(queryPresent, queryIssued, queryHr);
    if (state == CaptureCopyQuerySlotState::QueryUnusable) {
        static std::atomic<int> s_queryErrorLogCount{0};
        if (s_queryErrorLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
            HookLogImportant("%sCapture: Copy query for slot %d is unusable (hr=0x%08lX); treating the slot as reusable",
                             apiTag, slot, queryHr);
        }
    }
    return state != CaptureCopyQuerySlotState::GpuBusy;
}

std::atomic<uint64_t> g_captureSlotStarvationStreak{0};

// Slot starvation used to fail silently, which made a permanently unavailable
// slot indistinguishable from "no frames yet" in the logs. Report the first
// occurrence and then only rare milestones so a real stall stays visible without
// adding hot-path noise.
void ReportCaptureSlotStarvation(const char* apiTag, uint32_t cpuBusySlots, uint32_t gpuBusySlots) {
    const uint64_t starved = g_captureSlotStarvationStreak.fetch_add(1, std::memory_order_relaxed) + 1;
    if (starved == 1 || starved == 60 || (starved % 600) == 0) {
        HookLogImportant("%sCapture: No capture texture slot available (consecutive=%llu cpuBusy=%u gpuBusy=%u)",
                         apiTag, static_cast<unsigned long long>(starved), cpuBusySlots, gpuBusySlots);
    }
}

void ResetCaptureSlotStarvation() {
    g_captureSlotStarvationStreak.store(0, std::memory_order_relaxed);
}

}  // namespace

bool DX11Capture::CaptureFrame(IDXGISwapChain* swapChain, Handoff handoff) {


        std::unique_lock<std::recursive_mutex> captureLock(captureMutex, std::try_to_lock);
        if (!captureLock.owns_lock()) {
            if (g_IPC && g_IPC->GetSharedMem()) {
                g_IPC->GetSharedMem()->runtimeState.injectProducerCaptureLockDrops.fetch_add(1,
                                                                                             std::memory_order_relaxed);
            }
            static std::atomic<int> s_contentionLogCount{0};
            if (s_contentionLogCount.fetch_add(1, std::memory_order_relaxed) < 8) {
                HookLog("DX11Capture: Skipping concurrent capture while another Present/cleanup owns resources");
            }
            return false;
        }
        if (HookIsShuttingDown())
            return false;
        if (heldFrame.active) {
            // Its slot is not published yet, and nothing may reach the ring ahead of it.
            static std::atomic<uint32_t> s_heldRefusals{0};
            const uint32_t refusals = s_heldRefusals.fetch_add(1, std::memory_order_relaxed) + 1;
            if (ce::log_meter::ShouldLogCadence(refusals, 5, 600)) {
                HookLogImportant("DX11Capture: capture refused while a held copy awaits its release (slot=%d count=%u)",
                                 heldFrame.slot, refusals);
            }
            return false;
        }

        static std::atomic<int> s_captureFrameCount{0};
        int frameNum = s_captureFrameCount.fetch_add(1, std::memory_order_relaxed) + 1;

        if (!swapChain) {
            HookLog("DX11Capture: [%d] swapChain is null", frameNum);
            return false;
        }

        // Check if we should throttle capture (encoder is falling behind)
        if (g_IPC && g_IPC->GetSharedMem()) {
            if (g_IPC->GetSharedMem()->throttleCapture.load(std::memory_order_acquire)) {
                return false;
            }
        }

        DXGI_SWAP_CHAIN_DESC sourceDesc = {};
        SharedMemoryLayout* const hostMemory = GetHookSharedMemory();
        if (!hostMemory || FAILED(swapChain->GetDesc(&sourceDesc)) ||
            !DXGIShared::ReportPresentedColor(hostMemory, swapChain, sourceDesc)) {
            return false;  // a tool window beside the game's picture
        }
        if (initialized && !source.Follow(swapChain, sourceDesc)) {
            HookLogImportant("DX11Capture: [%d] the game presents another swapchain (sc=%p %ux%u format=%d, captured "
                             "%ux%u format=%u); rebuilding the shared textures",
                             frameNum, static_cast<void*>(swapChain), sourceDesc.BufferDesc.Width,
                             sourceDesc.BufferDesc.Height, static_cast<int>(sourceDesc.BufferDesc.Format), width, height,
                             format);
            initialized = false;
            generationResetPending = true;
        }
        const FrameColorStamp frameColor =
            DXGIShared::FrameColorOf(*hostMemory, swapChain, sourceDesc.BufferDesc.Format);
        const SourceClaim sourceAtCopy = hostMemory->GetSource();
        const uint32_t sourceAttachment =
            hostMemory->SpeaksFor(GetCurrentProcessId(), sourceAtCopy.pid) ? sourceAtCopy.attachment : 0u;
        const bool multisampled = sourceDesc.SampleDesc.Count > 1;

        // Initialize capture if needed (GetDevice only called during init to avoid per-frame COM overhead)
        if (!initialized) {
            HookLog("DX11Capture: [%d] Not initialized, initializing...", frameNum);
            if (generationResetPending) {
                SharedMemoryLayout* sharedMem = g_IPC ? g_IPC->GetSharedMem() : nullptr;
                if (HasOutstandingCaptureFrameLeases(sharedMem)) {
                    static std::atomic<int> s_generationLeaseLogCount{0};
                    if (s_generationLeaseLogCount.fetch_add(1, std::memory_order_relaxed) < 12) {
                        HookLog("DX11Capture: [%d] Waiting for old frame leases before rebuilding resources", frameNum);
                    }
                    return false;
                }
                Cleanup();
            }
            const DXGIShared::APIType swapChainApi = DetectSwapChainAPITypeForDX11Hook(swapChain);
            if (swapChainApi == DXGIShared::APIType::D3D10) {
                if (!InitDX10(swapChain)) {
                    HookLog("DX11Capture: [%d] InitDX10 failed", frameNum);
                    return false;
                }
                Init(nullptr, swapChain);
            } else if (swapChainApi == DXGIShared::APIType::D3D11) {
                ID3D11Device* device = nullptr;
                HRESULT initHr = swapChain->GetDevice(IID_PPV_ARGS(&device));
                if (FAILED(initHr) || !device) {
                    HookLog("DX11Capture: [%d] GetDevice failed hr=0x%08lX", frameNum, initHr);
                    return false;
                }
                Init(device, swapChain);
                device->Release();
            } else {
                HookLog("DX11Capture: [%d] Unsupported swapchain API %s during init", frameNum,
                        GetDX11HookBaseAPIName(swapChainApi));
                return false;
            }
        }

        if (!initialized) {
            HookLog("DX11Capture: [%d] Still not initialized after Init", frameNum);
            return false;
        }

        if (isDX10Mode) {
            if (!cachedDevice10) {
                HookLog("DX10Capture: [%d] cachedDevice10 is null", frameNum);
                return false;
            }

            ID3D10Texture2D* backbuffer10 = nullptr;
            const UINT bufferIndex = kDX11ApplicationBackBuffer;
            HRESULT hr = swapChain->GetBuffer(bufferIndex, __uuidof(ID3D10Texture2D), (void**)&backbuffer10);
            if (FAILED(hr) || !backbuffer10) {
                HookLog("DX10Capture: [%d] GetBuffer(%u) failed hr=0x%08lX", frameNum, bufferIndex, hr);
                return false;
            }

            int writeIdx = writeIndex % CAPTURE_TEXTURE_COUNT;
            SharedMemoryLayout* captureSharedMem = g_IPC ? g_IPC->GetSharedMem() : nullptr;
            uint32_t cpuBusySlots = 0;
            uint32_t gpuBusySlots = 0;
            writeIdx = FindAvailableCaptureTextureSlotIf(
                captureSharedMem, writeIdx, CAPTURE_TEXTURE_COUNT,
                [&](int32_t candidate) {
                    ID3D10Query* query = copyQueries10[candidate];
                    const bool issued = query != nullptr && copyQueryIssued[candidate];
                    HRESULT queryHr = S_OK;
                    if (issued) {
                        BOOL complete = FALSE;
                        queryHr = query->GetData(&complete, sizeof(complete), D3D10_ASYNC_GETDATA_DONOTFLUSH);
                    }
                    return IsCaptureCopyQuerySlotReady(query != nullptr, issued, queryHr, "DX10", candidate);
                },
                &cpuBusySlots, &gpuBusySlots);
            if (writeIdx < 0) {
                ReportCaptureSlotStarvation("DX10", cpuBusySlots, gpuBusySlots);
                if (captureSharedMem) {
                    if (cpuBusySlots != 0)
                        captureSharedMem->runtimeState.injectProducerCpuLeaseBusyDrops.fetch_add(
                            1, std::memory_order_relaxed);
                    if (gpuBusySlots != 0)
                        captureSharedMem->runtimeState.injectProducerGpuBusyDrops.fetch_add(1,
                                                                                            std::memory_order_relaxed);
                }
                droppedFrames.fetch_add(1, std::memory_order_relaxed);
                backbuffer10->Release();
                return false;
            }
            ResetCaptureSlotStarvation();
            writeIndex.store(writeIdx, std::memory_order_relaxed);
            if (frameNum <= 20 || frameNum % 60 == 0) {
                HookLog("DX10Capture: [%d] Copying to texture %d (writeIndex=%d)", frameNum, writeIdx,
                        writeIndex.load());
            }

            LARGE_INTEGER qpc;
            ce::hook_clock::QueryCounter(&qpc);
            // The Present this frame reaches after the limiter's wait, not the copy's moment.
            const int64_t timestamp = g_SharedFpsLimiter.StampPreLimiterCapture(qpc.QuadPart);

            if (multisampled)
                cachedDevice10->ResolveSubresource(sharedTextures10[writeIdx], 0, backbuffer10, 0,
                                                   sourceDesc.BufferDesc.Format);
            else
                cachedDevice10->CopyResource(sharedTextures10[writeIdx], backbuffer10);
            backbuffer10->Release();

            if (handoff == Handoff::kHeld) {
                heldFrame = HeldFrame{true, writeIdx, timestamp, frameNum, frameColor, sourceAttachment};
                return true;
            }
            return PublishCopiedSlot(writeIdx, timestamp, frameNum, frameColor, sourceAttachment);
        }

        // Get immediate context for copy
        ID3D11DeviceContext* context = GetCaptureContext();
        if (!context) {
            HookLog("DX11Capture: [%d] GetCaptureContext returned null", frameNum);
            return false;
        }

        ID3D11Texture2D* backbuffer = nullptr;

        // When capture is intentionally ordered after overlay, prefer the RTV
        // resource that overlay rendered to on this frame.
        if (!isDX10Mode && dx11_hook_g_CaptureUsesOverlayRTV && dx11_hook_g_mainRenderTargetView) {
            ID3D11Resource* rtResource = nullptr;
            dx11_hook_g_mainRenderTargetView->GetResource(&rtResource);
            if (rtResource) {
                rtResource->QueryInterface(IID_PPV_ARGS(&backbuffer));
                rtResource->Release();
            }
        }

        // Fallback: the application's back buffer, straight from the swapchain.
        const UINT bufferIndex = kDX11ApplicationBackBuffer;
        if (!backbuffer) {
            HRESULT hr = swapChain->GetBuffer(bufferIndex, IID_PPV_ARGS(&backbuffer));
            if (FAILED(hr) || !backbuffer) {
                HookLog("DX11Capture: [%d] GetBuffer(%u) failed hr=0x%08lX", frameNum, bufferIndex, hr);
                return false;
            }
        }

        // Determine which texture slot to write to
        int writeIdx = writeIndex % CAPTURE_TEXTURE_COUNT;
        SharedMemoryLayout* captureSharedMem = g_IPC ? g_IPC->GetSharedMem() : nullptr;
        const UINT64 completedFenceValue = (useFences && fence) ? fence->GetCompletedValue() : 0;
        if (completedFenceValue == UINT64_MAX) {
            HookLog("DX11Capture: Producer fence reported device removal");
            backbuffer->Release();
            return false;
        }
        uint32_t cpuBusySlots = 0;
        uint32_t gpuBusySlots = 0;
        writeIdx = FindAvailableCaptureTextureSlotIf(
            captureSharedMem, writeIdx, CAPTURE_TEXTURE_COUNT,
            [&](int32_t candidate) {
                if (useFences && fence) {
                    const UINT64 requiredValue = slotFenceValues[candidate];
                    return requiredValue == 0 || completedFenceValue >= requiredValue;
                }
                ID3D11Query* query = copyQueries[candidate];
                const bool issued = query != nullptr && copyQueryIssued[candidate];
                HRESULT queryHr = S_OK;
                if (issued) {
                    BOOL complete = FALSE;
                    queryHr = context->GetData(query, &complete, sizeof(complete), D3D11_ASYNC_GETDATA_DONOTFLUSH);
                }
                return IsCaptureCopyQuerySlotReady(query != nullptr, issued, queryHr, "DX11", candidate);
            },
            &cpuBusySlots, &gpuBusySlots);
        if (writeIdx < 0) {
            ReportCaptureSlotStarvation("DX11", cpuBusySlots, gpuBusySlots);
            if (captureSharedMem) {
                if (cpuBusySlots != 0)
                    captureSharedMem->runtimeState.injectProducerCpuLeaseBusyDrops.fetch_add(1,
                                                                                             std::memory_order_relaxed);
                if (gpuBusySlots != 0)
                    captureSharedMem->runtimeState.injectProducerGpuBusyDrops.fetch_add(1, std::memory_order_relaxed);
            }
            droppedFrames.fetch_add(1, std::memory_order_relaxed);
            backbuffer->Release();
            return false;
        }
        ResetCaptureSlotStarvation();
        writeIndex.store(writeIdx, std::memory_order_relaxed);

        if (frameNum <= 20 || frameNum % 60 == 0) {
            HookLog("DX11Capture: [%d] Copying to texture %d (writeIndex=%d)", frameNum, writeIdx, writeIndex.load());
        }

        LARGE_INTEGER qpc;
        ce::hook_clock::QueryCounter(&qpc);
        // The capture runs before the FPS limiter's pre-present wait: stamp the Present the frame
        // actually reaches (fps_limiter_detail/release_forecast.h), not the copy's moment.
        const int64_t timestamp = g_SharedFpsLimiter.StampPreLimiterCapture(qpc.QuadPart);

        // Perform GPU copy: backbuffer -> shared texture
        // For DXVK: copy into the DXVK-imported texture (system D3D11-owned,
        // imported into DXVK's device). The encoder opens the system D3D11 NT handle.
        ID3D11Texture2D* copyTarget =
            (isDXVKMode && dxvkImportedTextures[writeIdx]) ? dxvkImportedTextures[writeIdx] : sharedTextures[writeIdx];
        if (multisampled)
            context->ResolveSubresource(copyTarget, 0, backbuffer, 0, sourceDesc.BufferDesc.Format);
        else
            context->CopyResource(copyTarget, backbuffer);
        backbuffer->Release();

        if (handoff == Handoff::kHeld) {
            heldFrame = HeldFrame{true, writeIdx, timestamp, frameNum, frameColor, sourceAttachment};
            return true;
        }
        return PublishCopiedSlot(writeIdx, timestamp, frameNum, frameColor, sourceAttachment);

}

bool DX11Capture::PublishCopiedSlot(int writeIdx, int64_t timestamp, int frameNum, const FrameColorStamp& color,
                                    uint32_t sourceAttachment) {
        if (isDX10Mode) {
            if (copyQueries10[writeIdx]) {
                copyQueries10[writeIdx]->End();
                copyQueryIssued[writeIdx] = true;
            }

            // D3D10->D3D11 shared-texture interop requires a producer-side Flush()
            // so the media process sees the latest contents of the shared surface.
            cachedDevice10->Flush();

            if (g_IPC) {
                SignalFrameReady(g_IPC, writeIdx, timestamp, 0, color, sourceAttachment);
                if (frameNum <= 10) {
                    HookLog("DX10Capture: [%d] Signaled frame ready via IPC (texture=%d)", frameNum, writeIdx);
                }
            } else {
                HookLog("DX10Capture: [%d] g_IPC is NULL - cannot signal frame", frameNum);
            }

            AdvanceWriteIndex();
            return true;
        }

        ID3D11DeviceContext* context = GetCaptureContext();
        if (!context)
            return false;

        // Issue query for GPU completion tracking: after everything that writes the slot, a held copy's overlay
        // draws included.
        if (copyQueries[writeIdx]) {
            context->End(copyQueries[writeIdx]);
            copyQueryIssued[writeIdx] = true;
        }

        // Signal fence if using D3D11.3 fences
        uint64_t currentFenceValue = 0;
        if (useFences && fence && context4) {
            currentFenceValue = ++fenceValue;
            const HRESULT signalHr = context4->Signal(fence, currentFenceValue);
            if (FAILED(signalHr)) {
                HookLog(
                    "DX11Capture: Fence Signal failed value=%llu hr=0x%08lX; falling back to implicit shared "
                    "synchronization",
                    static_cast<unsigned long long>(currentFenceValue), signalHr);
                useFences = false;
                currentFenceValue = 0;
                context->Flush();
                if (cachedDevice && FAILED(cachedDevice->GetDeviceRemovedReason())) {
                    return false;
                }
            } else {
                slotFenceValues[writeIdx] = currentFenceValue;
            }
        } else {
            // A legacy shared texture has no explicit cross-process completion
            // primitive. Submit the copy before publishing its ring entry so the
            // media device cannot indefinitely observe an older texture version.
            context->Flush();
        }

        // Signal frame ready to media process via IPC
        // Note: EnqueueFrame to internal pendingRing is skipped for inject mode
        // since SignalFrameReady writes directly to the shared memory ring buffer
        if (g_IPC) {
            SignalFrameReady(g_IPC, writeIdx, timestamp, currentFenceValue, color, sourceAttachment);
            if (frameNum <= 10) {
                HookLog("DX11Capture: [%d] Signaled frame ready via IPC (texture=%d)", frameNum, writeIdx);
            }
        } else {
            HookLog("DX11Capture: [%d] g_IPC is NULL - cannot signal frame", frameNum);
        }

        // Advance write index
        AdvanceWriteIndex();

        return true;

}

bool DX11Capture::HasHeldFrame() {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    return heldFrame.active;
}

uintptr_t DX11Capture::HeldFrameRenderTarget() {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    if (!heldFrame.active || !initialized || heldFrame.slot < 0 || heldFrame.slot >= CAPTURE_TEXTURE_COUNT)
        return 0;
    const int slot = heldFrame.slot;
    HRESULT hr = S_OK;
    if (isDX10Mode) {
        if (!slotRenderTargets10[slot] && cachedDevice10 && sharedTextures10[slot])
            hr = cachedDevice10->CreateRenderTargetView(sharedTextures10[slot], nullptr, &slotRenderTargets10[slot]);
        if (slotRenderTargets10[slot])
            return reinterpret_cast<uintptr_t>(slotRenderTargets10[slot]);
    } else {
        // The texture the copy wrote, on the device the game - and CE's overlay - draws with: under DXVK that is
        // the import of the system device's ring texture.
        ID3D11Texture2D* target =
            (isDXVKMode && dxvkImportedTextures[slot]) ? dxvkImportedTextures[slot] : sharedTextures[slot];
        if (!slotRenderTargets[slot] && cachedDevice && target)
            hr = cachedDevice->CreateRenderTargetView(target, nullptr, &slotRenderTargets[slot]);
        if (slotRenderTargets[slot])
            return reinterpret_cast<uintptr_t>(slotRenderTargets[slot]);
    }
    static ce::log_meter::ChangeGate s_viewGate;
    if (const auto verdict = s_viewGate.Observe(ce::log_meter::FieldKey(slot, isDX10Mode, isDXVKMode, hr))) {
        HookLogImportant("%sCapture: no render-target view of held slot %d (hr=0x%08X dxvk=%d); CE's overlay cannot "
                         "be drawn onto the clean copy%s",
                         isDX10Mode ? "DX10" : "DX11", slot, static_cast<unsigned>(hr), isDXVKMode ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    return 0;
}

bool DX11Capture::ReleaseHeldFrame() {
    std::unique_lock<std::recursive_mutex> captureLock(captureMutex);
    if (!heldFrame.active)
        return false;
    const HeldFrame held = heldFrame;
    heldFrame = HeldFrame{};
    // A teardown since the copy (Cleanup, a resize's generation reset) took the slot with it.
    if (!initialized || HookIsShuttingDown()) {
        droppedFrames.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return PublishCopiedSlot(held.slot, held.timestamp, held.frameNum, held.color, held.sourceAttachment);
}

void DX11Capture::ReleaseSlotRenderTargets() {
    for (int i = 0; i < CAPTURE_TEXTURE_COUNT; ++i) {
        g_DeferredRelease.Queue(slotRenderTargets[i]);
        slotRenderTargets[i] = nullptr;
        g_DeferredRelease.Queue(slotRenderTargets10[i]);
        slotRenderTargets10[i] = nullptr;
    }
}

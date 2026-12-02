#include "dx12_hook_internal.h"
#include "hook/d3d12/dx12_api_label.h"
#include "hook/fg/fg_presenter.h"
#include "hook/runtime/hook_clock.h"
#include "dx12_hook_process_session.h"

ProcessFrameFlow FrameProcessSession::RecordOverlayDraw() {
    ID3D12Resource* bb = backBuffer.Borrow();
    const GraphOutputContext graphOutput = runtimeOwnedOutputChain ? NextGraphOutput() : GraphOutputContext{};
    cmdRecordOk = false;
    heldCaptureOverlayRecorded = false;
    // A callback can finish a queued FSR output before an OFF configure
    // arrives, while the output's physical Present enters afterward.
    if (DX12PresentAlreadyCoveredByFFXCallback(bb, pSwapChain)) {
        NoteDX12OverlayCoverageGate("ffx-callback-output-already-drawn");
        return ProcessFrameFlow::kSkipOverlayDraw;
    }
    static std::atomic<int> s_firstBackBufferLogCount{0};
    if (s_firstBackBufferLogCount.fetch_add(1, std::memory_order_relaxed) < 10) {
        HookLogImportant(
            "DX12: Preparing overlay draw for backbuffer idx=%u resource=%p via %s "
            "queue (queue=%p)",
            bufferIdx, bb,
            dx12_hook_g_State.overlayQueue
                ? "dedicated overlay"
                : (gameQueue == dx12_hook_g_SwapchainQueue ? "swapchain" : "game"),
            gameQueue);
    }

    // SL FG diagnostic: log every overlay draw during FG
    if (slFGActive) {
        static std::atomic<int> s_slFGDrawCount{0};
        int fgDraw = s_slFGDrawCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (fgDraw <= 20 || (fgDraw % 10) == 0) {
            auto* diagDev = g_Device.load(std::memory_order_acquire);
            HRESULT devHr = diagDev ? diagDev->GetDeviceRemovedReason() : E_FAIL;
            bool dedicated = dx12_hook_g_State.overlayQueue && ShouldUseDedicatedOverlayQueue();
            HookLogImportant(
                "DX12: SL-FG overlay ENTER #%d (bufIdx=%u bb=%p queue=%p dedQ=%d "
                "tid=0x%04X devRemoved=0x%08X)",
                fgDraw, bufferIdx, bb, gameQueue, dedicated ? 1 : 0,
                GetCurrentThreadId(), (unsigned)devHr);
        }
    }

    // GPU drain: flush all in-flight GPU work before first
    // overlay render after FSR→DLSS transition.  This ensures
    // SL's FG pipeline has fully completed before we touch
    // the backbuffer, preventing GPU-side deadlock/TDR.
    if (dx12_hook_g_NeedGPUDrainBeforeRender && gameQueue) {
        auto* drainDev = g_Device.load(std::memory_order_acquire);
        if (drainDev) {
            if (!dx12_hook_g_DrainFence) {
                HRESULT hr = drainDev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                   IID_PPV_ARGS(&dx12_hook_g_DrainFence));
                if (SUCCEEDED(hr)) {
                    dx12_hook_g_DrainEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
                    dx12_hook_g_DrainFenceValue = 0;
                    HookLogImportant("DX12: GPU drain fence created");
                } else {
                    HookLogImportant("DX12: GPU drain fence creation failed hr=0x%08X",
                                     (unsigned)hr);
                }
            }
            if (dx12_hook_g_DrainFence && dx12_hook_g_DrainEvent) {
                UINT64 drainVal = ++dx12_hook_g_DrainFenceValue;
                HRESULT sigHr = gameQueue->Signal(dx12_hook_g_DrainFence, drainVal);
                if (SUCCEEDED(sigHr)) {
                    if (dx12_hook_g_DrainFence->GetCompletedValue() < drainVal) {
                        dx12_hook_g_DrainFence->SetEventOnCompletion(drainVal, dx12_hook_g_DrainEvent);
                        DWORD waitResult = WaitForSingleObject(dx12_hook_g_DrainEvent, 5000);
                        HookLogImportant(
                            "DX12: GPU drain completed (wait=%s val=%llu queue=%p)",
                            waitResult == WAIT_OBJECT_0
                                ? "OK"
                                : (waitResult == WAIT_TIMEOUT ? "TIMEOUT" : "FAIL"),
                            drainVal, gameQueue);
                    } else {
                        HookLogImportant(
                            "DX12: GPU drain — already complete (val=%llu)", drainVal);
                    }
                } else {
                    HookLogImportant("DX12: GPU drain Signal failed hr=0x%08X",
                                     (unsigned)sigHr);
                }
            }
        }
        dx12_hook_g_NeedGPUDrainBeforeRender = false;
    }

    // ================================================================
    // PRIMARY PATH: Barrier-free offscreen compositing.
    // Renders overlay to offscreen RT (no swapchain stall),
    // then copies to backbuffer with implicit state promotion.
    // DComp disabled — Direct Flip prevents reliable display.
    // ================================================================

    // ============================================================
    // PRIMARY: native DX12 overlay.
    // x64 keeps the descriptor-free root-SRV font path that avoids
    // SetDescriptorHeaps + OMSetRenderTargets(swapchain).  x86 uses
    // the Texture2D/SRV backend because DRED isolated the 32-bit
    // hang to the descriptor-free text sampling path.
    // ============================================================
    usedPrimaryOverlayBackend = false;
    usedDescFree = false;
    offscreenCompositeRequired = false;
    {
        auto* dev = g_Device.load();
    #if defined(_WIN64)
        constexpr bool kIs32BitProcess = false;
    #else
        constexpr bool kIs32BitProcess = true;
    #endif
        const bool useTextureDx12Backend =
            ce::dx12_overlay_policy::ShouldUseTextureDx12OverlayBackendForProcess(
                kIs32BitProcess);
        // The overlay's pipelines, the offscreen target and the HDR contract all follow the format of the back
        // buffer written NOW. The format tracked at init goes stale when the game changes it without a resize CE
        // can see (a foreign overlay owns the ResizeBuffers entry): drawing through pipelines of the old format
        // into the new one garbled the overlay colors for the frames in between (Witcher 3 flips its swapchain
        // R8G8B8A8 -> R10G10B10A2 + HDR10 -> R8G8B8A8 while starting).
        if (bb) {
            const DXGI_FORMAT trackedFormat = dx12_hook_g_State.format;
            const DXGI_FORMAT liveFormat = static_cast<DXGI_FORMAT>(ce::dx12_overlay_policy::ResolveOverlayTargetFormat(
                static_cast<int>(trackedFormat), static_cast<int>(bb->GetDesc().Format)));
            if (liveFormat != trackedFormat) {
                static std::atomic<int> s_targetFormatLog{0};
                const int logN = s_targetFormatLog.fetch_add(1, std::memory_order_relaxed);
                if (logN < 32 || (logN % 600) == 0) {
                    HookLogImportant("DX12: Back buffer format changed without a resize CE saw (%d->%d, bufIdx=%u, "
                                     "change #%d) — overlay retargets",
                                     static_cast<int>(trackedFormat), static_cast<int>(liveFormat), bufferIdx,
                                     logN + 1);
                }
                dx12_hook_g_State.format = liveFormat;
                if (useTextureDx12Backend && dx12_hook_g_NativeOverlayAdapter.IsInitialized()) {
                    WaitForOverlayGpuIdle("DX12: x86 Texture2D overlay format retarget");
                    dx12_hook_g_NativeOverlayAdapter.Shutdown();
                }
                if (g_OverlayAdapter.IsInitialized() &&
                    dx12_hook_g_OverlayAdapterBackendFormat.load(std::memory_order_acquire) !=
                        static_cast<int>(liveFormat)) {
                    WaitForOverlayGpuIdle("DX12: fallback overlay adapter format retarget");
                    ID3D12CommandQueue* backendQueue =
                        gameQueue ? gameQueue : g_CommandQueue.load(std::memory_order_acquire);
                    g_OverlayAdapter.Shutdown();
                    if (dev && backendQueue && g_OverlayAdapter.InitDX12(dev, backendQueue, liveFormat)) {
                        dx12_hook_g_OverlayAdapterBackendDevice.store(dev, std::memory_order_release);
                        dx12_hook_g_OverlayAdapterBackendQueue.store(backendQueue, std::memory_order_release);
                        dx12_hook_g_OverlayAdapterBackendFormat.store(static_cast<int>(liveFormat),
                                                                      std::memory_order_release);
                    } else {
                        dx12_hook_g_OverlayAdapterBackendDevice.store(nullptr, std::memory_order_release);
                        dx12_hook_g_OverlayAdapterBackendQueue.store(nullptr, std::memory_order_release);
                        dx12_hook_g_OverlayAdapterBackendFormat.store(static_cast<int>(DXGI_FORMAT_UNKNOWN),
                                                                      std::memory_order_release);
                    }
                }
            }
        }
        // Pre-DescFree device health check
        if (dev) {
            HRESULT preDescFreeDevHr = dev->GetDeviceRemovedReason();
            if (FAILED(preDescFreeDevHr)) {
                HookLogImportant(
                    "DX12: DEVICE ALREADY REMOVED before DescFree init "
                    "(devRemoved=0x%08X tid=0x%04X)",
                    (unsigned)preDescFreeDevHr, GetCurrentThreadId());
            }
        }
        if (useTextureDx12Backend && dx12_hook_g_DescFreeBackend) {
            ShutdownDescFreeBackend("x86 Texture2D backend selected");
        }
        if (dev && useTextureDx12Backend && !dx12_hook_g_NativeOverlayAdapter.IsInitialized()) {
            ID3D12CommandQueue* backendQueue =
                gameQueue ? gameQueue : g_CommandQueue.load(std::memory_order_acquire);
            if (backendQueue &&
                dx12_hook_g_NativeOverlayAdapter.InitDX12(dev, backendQueue, dx12_hook_g_State.format)) {
                HookLogImportant(
                    "DX12: x86 native Texture2D overlay backend ready "
                    "(device=%p queue=%p fmt=%d)",
                    dev, backendQueue, (int)dx12_hook_g_State.format);
            } else {
                HookLogImportant(
                    "DX12: x86 native Texture2D overlay backend init failed "
                    "(device=%p queue=%p fmt=%d)",
                    dev, backendQueue, (int)dx12_hook_g_State.format);
            }
        } else if (dev && !useTextureDx12Backend) {
            // Reuses the warm device-scoped backend when device and
            // format still match; rebuilds it otherwise.
            EnsureDescFreeBackendForDeviceAndFormat(dev, dx12_hook_g_State.format,
                                                    "normal route");
        }
        const bool primaryOverlayReady =
            useTextureDx12Backend
                ? dx12_hook_g_NativeOverlayAdapter.IsInitialized()
                : (dx12_hook_g_DescFreeBackend && dx12_hook_g_NativeOverlayAdapter.IsInitialized());
        if (primaryOverlayReady) {
            bool isRealFrame = g_FGCompat.IsCurrentFrameReal();

            // After FSR→DLSS: ANY direct backbuffer access (barriers,
            // RT, ClearRTV) causes DEVICE_HUNG because SL's FG pipeline
            // has in-flight work on the backbuffer from another queue.
            // Instead, render to offscreen RT, then CopyTextureRegion
            // to the backbuffer.  CopyTextureRegion uses COPY_DEST state
            // which IS implicitly promotable from COMMON/PRESENT — no
            // explicit barrier needed on the backbuffer.
            // Two-copy offscreen compositing was designed for PostSL
            // rendering where the backbuffer's state is unknown.
            // For pre-SL rendering on the game thread, the backbuffer
            // is in PRESENT state (game transitioned it before Present).
            // Use normal direct rendering with PRESENT→RT→PRESENT barriers.
            //
            // EXCEPTION: After FSR→DLSS→OFF, the backbuffer state is
            // indeterminate (FG pipeline may have left it in any state).
            // Use offscreen compositing to avoid explicit barriers on
            // the backbuffer entirely.  Cleared on clean swapchain
            // transition.
            // A final native FFX Present can arrive while this recovery flag is armed.
            // Its backbuffer is in PRESENT on the recorded output queue, so draw directly.
            const bool usePostFSROffscreenCopy =
                dx12_hook_g_NeedOffscreenOverlayAfterPostFSRNonFG &&
                !(ce::fg_presenter::PresenterFor(pSwapChain) == ce::fg_presenter::Presenter::kFFXSwapchain &&
                  ce::fg_presenter::OutputQueue(pSwapChain) == gameQueue);

            if (usePostFSROffscreenCopy) {
                offscreenCompositeRequired = true;
                const char* offscreenReason = "post-FSR DLSS";
                if (!bb) {
                    HookLogImportant(
                        "DX12: Cannot use offscreen compositing for %s overlay because "
                        "backbuffer is null; direct backbuffer fallback suppressed",
                        offscreenReason);
                } else {
                    static int s_postFSROffscreenLog = 0;
                    if (s_postFSROffscreenLog++ < 10) {
                        HookLogImportant(
                            "DX12: Using offscreen compositing for post-FSR non-FG "
                            "overlay "
                            "(bb=%p queue=%p bufIdx=%u #%d)",
                            bb, gameQueue, bufferIdx, s_postFSROffscreenLog);
                    }
                    // Two-copy compositing: avoids ALL explicit barriers on backbuffer.
                    // 1. Copy bb→offscreen (bb implicitly promotes COMMON→COPY_SOURCE)
                    // 2. Barrier offscreen COPY_DEST→RT
                    // 3. Render overlay on top of game frame in offscreen
                    // 4. Barrier offscreen RT→COPY_SOURCE
                    // 5. Copy offscreen→bb (bb implicitly promotes COMMON→COPY_DEST)
                    // After ECL, both resources decay back to COMMON.
                    if (EnsureOffscreenRT(dev, dx12_hook_g_State.cachedWidth,
                                          dx12_hook_g_State.cachedHeight, dx12_hook_g_State.format)) {
                        // Step 1: Copy backbuffer → offscreen RT
                        // bb: implicit promotion COMMON→COPY_SOURCE (no explicit
                        // barrier!) offscreen: explicit COMMON→COPY_DEST
                        {
                            D3D12_RESOURCE_BARRIER b = {};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition.pResource = dx12_hook_g_State.offscreenRT;
                            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                            b.Transition.Subresource =
                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            list->ResourceBarrier(1, &b);
                        }
                        {
                            D3D12_TEXTURE_COPY_LOCATION src = {};
                            src.pResource = bb;
                            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            src.SubresourceIndex = 0;
                            D3D12_TEXTURE_COPY_LOCATION dst = {};
                            dst.pResource = dx12_hook_g_State.offscreenRT;
                            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst.SubresourceIndex = 0;
                            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                        }

                        // Step 2: Barrier offscreen COPY_DEST → RENDER_TARGET
                        {
                            D3D12_RESOURCE_BARRIER b = {};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition.pResource = dx12_hook_g_State.offscreenRT;
                            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                            b.Transition.StateAfter =
                                D3D12_RESOURCE_STATE_RENDER_TARGET;
                            b.Transition.Subresource =
                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            list->ResourceBarrier(1, &b);
                        }

                        // Step 3: Render overlay to offscreen RT (on top of game frame)
                        D3D12_CPU_DESCRIPTOR_HANDLE offRtv =
                            dx12_hook_g_State.offscreenRtvHeap
                                ->GetCPUDescriptorHandleForHeapStart();
                        if (useTextureDx12Backend) {
                            dx12_hook_g_NativeOverlayAdapter.SetDX12RenderTarget(list,
                                                                   (void*)offRtv.ptr);
                            dx12_hook_g_NativeOverlayAdapter.SetDX12UploadSlotFence(
                                dx12_hook_g_State.fence,
                                ce::dx12_overlay_policy::
                                    DecideOverlayUploadSlotGuardValue(
                                        slFGActive || g_FGCompat.IsFGActive(),
                                        dx12_hook_g_State.fence != nullptr,
                                        dx12_hook_g_State.currentFenceValue));
                        } else {
                            dx12_hook_s_descFreeCmdList = list;
                            dx12_hook_s_descFreeRtv = offRtv;
                            // Publish the per-slot UPLOAD-ring guard.  Non-FG path:
                            // this frame's overlay work is signaled on g_State.fence at
                            // currentFenceValue+1, so the backend can pace slot reuse
                            // to the GPU.  FG paths use a separate completion fence
                            // (g_State.fence does not advance to this value) and
                            // already synchronize per frame, so disable the guard there
                            // to avoid a stale-value wait.
                            dx12_hook_s_descFreeSlotFence = dx12_hook_g_State.fence;
                            dx12_hook_s_descFreeSlotGuardValue = ce::dx12_overlay_policy::
                                DecideOverlayUploadSlotGuardValue(
                                    slFGActive || g_FGCompat.IsFGActive(),
                                    dx12_hook_g_State.fence != nullptr,
                                    dx12_hook_g_State.currentFenceValue);
                        }
                        dx12_hook_g_NativeOverlayAdapter.SetDX12NextUploadSlot(idx);

                        dx12_hook_g_NativeOverlayAdapter.SetIPCClient(g_IPC);
                        const auto metricsBinding =
                            ce::dx12_overlay_policy::DecideOverlayMetricsBinding(
                                isRealFrame);
                        if (metricsBinding.bindMetrics) {
                            dx12_hook_g_NativeOverlayAdapter.SetMetrics(
                                DXGIShared::GetPerformanceMetrics());
                        }
                        if (metricsBinding.refreshFrameMetadata) {
                            const std::string api = Dx12OverlayApiLabel();
                            dx12_hook_g_NativeOverlayAdapter.SetGraphicsAPI(api.c_str());
                        }
                        SyncSecondaryDx12OverlayColorState(dx12_hook_g_State.format);
                        dx12_hook_g_NativeOverlayAdapter.RenderOverlay(dx12_hook_g_State.cachedWidth,
                                                         dx12_hook_g_State.cachedHeight, graphOutput);
                        if (!useTextureDx12Backend) {
                            dx12_hook_s_descFreeCmdList = nullptr;
                        }

                        // Step 4: Barrier offscreen RT → COPY_SOURCE
                        {
                            D3D12_RESOURCE_BARRIER b = {};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition.pResource = dx12_hook_g_State.offscreenRT;
                            b.Transition.StateBefore =
                                D3D12_RESOURCE_STATE_RENDER_TARGET;
                            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            b.Transition.Subresource =
                                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            list->ResourceBarrier(1, &b);
                        }

                        // Step 5: Copy offscreen → backbuffer
                        // bb: implicit promotion COMMON→COPY_DEST (no explicit
                        // barrier!)
                        {
                            D3D12_TEXTURE_COPY_LOCATION src = {};
                            src.pResource = dx12_hook_g_State.offscreenRT;
                            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            src.SubresourceIndex = 0;
                            D3D12_TEXTURE_COPY_LOCATION dst = {};
                            dst.pResource = bb;
                            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst.SubresourceIndex = 0;
                            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                        }

                        // After ECL: bb decays COPY_DEST→COMMON, offscreen decays
                        // COPY_SOURCE→COMMON

                        static int s_offscreenLog = 0;
                        if (s_offscreenLog++ < 5) {
                            HookLogImportant(
                                "DX12: %s overlay via 2-copy compositing (bb=%p "
                                "offRT=%p queue=%p)",
                                offscreenReason, bb, dx12_hook_g_State.offscreenRT, gameQueue);
                        }
                        usedPrimaryOverlayBackend = true;
                        usedDescFree = !useTextureDx12Backend;
                    } else {
                        HookLogImportant(
                            "DX12: Failed to create offscreen RT for %s overlay; "
                            "direct backbuffer fallback suppressed",
                            offscreenReason);
                    }
                }
            } else {
                // Normal path: render directly to backbuffer
                D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle =
                    dx12_hook_g_State.rtvDescHeap->GetCPUDescriptorHandleForHeapStart();
                UINT rtvSize = dev->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                rtvHandle.ptr += (SIZE_T)bufferIdx * rtvSize;

                // ALWAYS add barriers in the primary native DX12 path.
                // At startup, extOverlay may be false
                // (socialclub.dll not loaded yet); after
                // FG teardown, Social Club may not render
                // in the menu screen.  The backbuffer is
                // in PRESENT state in both cases, so the
                // PRESENT→RT transition is correct.
                bool fgBarriersNeeded = true;
                if (fgBarriersNeeded && bb) {
                    D3D12_RESOURCE_BARRIER barrier = {};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition.pResource = bb;
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.Subresource =
                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    list->ResourceBarrier(1, &barrier);
                }

                if (useTextureDx12Backend) {
                    dx12_hook_g_NativeOverlayAdapter.SetDX12RenderTarget(list, (void*)rtvHandle.ptr);
                    dx12_hook_g_NativeOverlayAdapter.SetDX12UploadSlotFence(
                        dx12_hook_g_State.fence,
                        ce::dx12_overlay_policy::DecideOverlayUploadSlotGuardValue(
                            slFGActive || g_FGCompat.IsFGActive(),
                            dx12_hook_g_State.fence != nullptr, dx12_hook_g_State.currentFenceValue));
                } else {
                    dx12_hook_s_descFreeCmdList = list;
                    dx12_hook_s_descFreeRtv = rtvHandle;
                    // Publish the per-slot UPLOAD-ring guard (see offscreen path
                    // above).
                    dx12_hook_s_descFreeSlotFence = dx12_hook_g_State.fence;
                    dx12_hook_s_descFreeSlotGuardValue =
                        ce::dx12_overlay_policy::DecideOverlayUploadSlotGuardValue(
                            slFGActive || g_FGCompat.IsFGActive(),
                            dx12_hook_g_State.fence != nullptr, dx12_hook_g_State.currentFenceValue);
                }
                dx12_hook_g_NativeOverlayAdapter.SetDX12NextUploadSlot(idx);

                dx12_hook_g_NativeOverlayAdapter.SetIPCClient(g_IPC);
                const auto metricsBinding =
                    ce::dx12_overlay_policy::DecideOverlayMetricsBinding(isRealFrame);
                if (metricsBinding.bindMetrics) {
                    dx12_hook_g_NativeOverlayAdapter.SetMetrics(DXGIShared::GetPerformanceMetrics());
                }
                if (metricsBinding.refreshFrameMetadata) {
                    const std::string api = Dx12OverlayApiLabel();
                    dx12_hook_g_NativeOverlayAdapter.SetGraphicsAPI(api.c_str());
                }

                SyncSecondaryDx12OverlayColorState(dx12_hook_g_State.format);
                // Clean copies taken before a third-party overlay drew (capture_ / screenshot_include_third_party_
                // overlays=false) wait for CE's overlay: the same draws go onto them, in this list on their own queue.
                DX12HeldCaptureTarget heldCopies[CustomOverlay::MirrorTargets::kMax];
                const uint32_t heldCount =
                    bb ? DX12_HeldCaptureOverlayTargets(gameQueue, pSwapChain, heldCopies, std::size(heldCopies)) : 0;
                heldCaptureOverlayRecorded = heldCount != 0;
                D3D12_RESOURCE_BARRIER heldBarriers[CustomOverlay::MirrorTargets::kMax] = {};
                CustomOverlay::MirrorTargets mirrors;
                for (uint32_t i = 0; i < heldCount; ++i) {
                    heldBarriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    heldBarriers[i].Transition.pResource = heldCopies[i].texture;
                    heldBarriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    heldBarriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    heldBarriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    mirrors.Add(static_cast<uintptr_t>(heldCopies[i].rtv.ptr));
                }
                if (heldCount != 0) {
                    list->ResourceBarrier(heldCount, heldBarriers);
                    dx12_hook_g_NativeOverlayAdapter.SetMirrorRenderTargets(mirrors);
                }
                dx12_hook_g_NativeOverlayAdapter.RenderOverlay(dx12_hook_g_State.cachedWidth,
                                                 dx12_hook_g_State.cachedHeight, graphOutput);
                if (heldCount != 0) {
                    dx12_hook_g_NativeOverlayAdapter.SetMirrorRenderTargets({});
                    for (uint32_t i = 0; i < heldCount; ++i)
                        std::swap(heldBarriers[i].Transition.StateBefore, heldBarriers[i].Transition.StateAfter);
                    list->ResourceBarrier(heldCount, heldBarriers);
                }

                // Transition back to PRESENT after overlay draw
                if (fgBarriersNeeded && bb) {
                    D3D12_RESOURCE_BARRIER barrier = {};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition.pResource = bb;
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                    barrier.Transition.Subresource =
                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    list->ResourceBarrier(1, &barrier);
                }

                if (!useTextureDx12Backend) {
                    dx12_hook_s_descFreeCmdList = nullptr;
                }
                usedPrimaryOverlayBackend = true;
                usedDescFree = !useTextureDx12Backend;
            }  // end normal path

        }
    }

    // Fallback: standard DX12 rendering (uses SetDescriptorHeaps —
    // may cause 60% GPU on some NVIDIA configs)
    if (!usedPrimaryOverlayBackend) {
        if (offscreenCompositeRequired) {
            static std::atomic<int> s_offscreenRequiredNoFallbackLogCount{0};
            const int logCount = s_offscreenRequiredNoFallbackLogCount.fetch_add(
                1, std::memory_order_relaxed);
            if (logCount < 20 || (logCount % 300) == 0) {
                HookLogImportant(
                    "DX12: Skipping direct backbuffer fallback because offscreen "
                    "composite is required for this frame "
                    "(postFSR=%d queue=%p bufIdx=%u log=%d)",
                    dx12_hook_g_NeedOffscreenOverlayAfterPostFSRNonFG ? 1 : 0, gameQueue,
                    bufferIdx, logCount + 1);
            }
        } else {
            if (!startupOverlayPresent) {
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = bb;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.Subresource =
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                list->ResourceBarrier(1, &barrier);
            }
            WriteOverlayGpuBreadcrumb(list, kOverlayBcAfterRTBarrier);

            D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle =
                dx12_hook_g_State.rtvDescHeap->GetCPUDescriptorHandleForHeapStart();
            UINT rtvSize = g_Device.load()->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            rtvHandle.ptr += (SIZE_T)bufferIdx * rtvSize;
            list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);

            bool isRealFrame = g_FGCompat.IsCurrentFrameReal();
            DrawOverlay(list, isRealFrame, bufferIdx);
            WriteOverlayGpuBreadcrumb(list, kOverlayBcAfterDraw);

            if (!startupOverlayPresent) {
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = bb;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                barrier.Transition.Subresource =
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                list->ResourceBarrier(1, &barrier);
            }
        }
    }

    overlayDrawRecorded =
        usedPrimaryOverlayBackend || !offscreenCompositeRequired;
    ce::hook_clock::QueryCounter(&perfRecord);

    // GPU-breadcrumb: stamp the END of CE's overlay command list. If the GPU reaches
    // this marker but ffxQuery still wedges, CE's GPU work is NOT the stall (look to a
    // fence/CPU deadlock or AMD's own work); if it stops earlier, CE's list is the
    // stall.
    WriteOverlayGpuBreadcrumb(list, kOverlayBcBeforeClose);

    return ProcessFrameFlow::kContinue;
}

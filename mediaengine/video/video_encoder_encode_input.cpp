#include "video_encoder_internal.h"

AVFrame* VideoEncoder::PrepareEncoderInputFrame(AVFrame* d3d11Frame) {
    if (!d3d11Frame) {
        return nullptr;
    }
    if (!UsesQsvHardwareFrames(savedConfig.encoder)) {
        return d3d11Frame;
    }
    if (!hwFramesCtx || d3d11Frame->format != AV_PIX_FMT_D3D11) {
        DLL_Log("[VideoEncoder] Cannot map QSV input: missing derived frames context or non-D3D11 source");
        return nullptr;
    }

    AVFrame* qsvFrame = av_frame_alloc();
    if (!qsvFrame) {
        return nullptr;
    }
    qsvFrame->format = AV_PIX_FMT_QSV;
    qsvFrame->width = d3d11Frame->width;
    qsvFrame->height = d3d11Frame->height;
    qsvFrame->hw_frames_ctx = av_buffer_ref(hwFramesCtx);
    if (!qsvFrame->hw_frames_ctx) {
        av_frame_free(&qsvFrame);
        return nullptr;
    }

    const int mapResult =
        av_hwframe_map(qsvFrame, d3d11Frame, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT);
    if (mapResult < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(mapResult, errbuf, sizeof(errbuf));
        qsvSurfaceMappingFailures++;
        if (qsvSurfaceMappingFailures <= 3 || qsvSurfaceMappingFailures % 300 == 0) {
            DLL_Log("[VideoEncoder] Direct D3D11-to-QSV surface mapping failed: %d (%s), failures=%u", mapResult,
                    errbuf, qsvSurfaceMappingFailures);
        }
        av_frame_free(&qsvFrame);
        return nullptr;
    }

    const int copyResult = av_frame_copy_props(qsvFrame, d3d11Frame);
    if (copyResult < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(copyResult, errbuf, sizeof(errbuf));
        qsvSurfaceMappingFailures++;
        if (qsvSurfaceMappingFailures <= 3 || qsvSurfaceMappingFailures % 300 == 0) {
            DLL_Log("[VideoEncoder] Failed to copy frame properties to QSV surface: %d (%s), failures=%u",
                    copyResult, errbuf, qsvSurfaceMappingFailures);
        }
        av_frame_free(&qsvFrame);
        return nullptr;
    }

    if (!qsvSurfaceMappingLogged) {
        DLL_Log("[VideoEncoder] First D3D11 frame mapped directly to a oneVPL/QSV surface (no CPU transfer)");
        qsvSurfaceMappingLogged = true;
    }
    return qsvFrame;
}

bool VideoEncoder::ResolveFrameInput(HANDLE sharedHandle, HANDLE fenceHandle, uint64_t fenceValue,
                                     uint32_t sourcePid, int format, bool isShmem, int shmemSlot,
                                     ID3D11Texture2D** outBgraTex, ID3D11Fence** outD3d11Fence) {
    ID3D11Texture2D* bgraTex = nullptr;
    ID3D11Fence* d3d11Fence = nullptr;
    int cacheSlot = -1;

    ShmemBuffer* const pShmem = pSharedMem.PixelBuffer();
    if (isShmem) {
        if (pShmem && pSharedMem && pSharedMem->GetShmemMappingCreated()) {
            const auto geometry = pShmem->ReadGeometry(shmemSlot, pSharedMem->GetShmemMappingSize());
            const uint32_t uploadWidth = geometry.width;
            const uint32_t uploadHeight = geometry.height;

            if (uploadWidth > 0 && uploadHeight > 0) {
                // Own texture on the encoder device for CPU shmem uploads
                if (shmemUploadTexture) {
                    D3D11_TEXTURE2D_DESC desc{};
                    shmemUploadTexture->GetDesc(&desc);
                    if (desc.Width != uploadWidth || desc.Height != uploadHeight) {
                        shmemUploadTexture->Release();
                        shmemUploadTexture = nullptr;
                    }
                }
                if (!shmemUploadTexture && d3d11Device) {
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width = uploadWidth;
                    desc.Height = uploadHeight;
                    desc.MipLevels = 1;
                    desc.ArraySize = 1;
                    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    desc.SampleDesc.Count = 1;
                    desc.Usage = D3D11_USAGE_DEFAULT;
                    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    d3d11Device->CreateTexture2D(&desc, nullptr, &shmemUploadTexture);
                }
                if (shmemUploadTexture) {
                    uint8_t* pSrc = pShmem->GetData(shmemSlot);
                    if (pSrc) {
                        D3D11_BOX box;
                        box.left = 0;
                        box.right = uploadWidth;
                        box.top = 0;
                        box.bottom = uploadHeight;
                        box.front = 0;
                        box.back = 1;
                        d3d11Context->UpdateSubresource(shmemUploadTexture, 0, &box, pSrc, geometry.pitch, 0);
                    }
                    bgraTex = shmemUploadTexture;
                    bgraTex->AddRef();
                    d3d11Fence = nullptr;  // No fence for shmem
                }
            }
        }
    } else {
        AdoptSourceProcess(sourcePid);
        // Check if layer told us to use our own encoder textures directly
        // (DXVK zero-copy path: layer imported our KMT handles into Vulkan)
        if (pSharedMem && pSharedMem->encoderTextures.InUse()) {
            // The exported slot whose KMT handle the producer sent, opened on this device.
            int matchIdx = -1;
            bgraTex = exportedTextureViews.Acquire(instance.encoderTextures, d3d11Device, sharedHandle, &matchIdx);
            if (bgraTex) {
                HANDLE directFenceHandle = fenceHandle;
                if ((!directFenceHandle || directFenceHandle == INVALID_HANDLE_VALUE) && pSharedMem) {
                    directFenceHandle = reinterpret_cast<HANDLE>(pSharedMem->encoderTextures.GetFenceHandle());
                }

                if (!AcquireFrameFence(directFenceHandle, fenceValue, sourcePid, &d3d11Fence)) {
                    bgraTex->Release();
                    return false;
                }
            }
            if (matchIdx >= 0 && encodeFrameCounter < 10) {
                DLL_Log(
                    "[VideoEncoder] Frame %d: Using encoder-owned texture[%d] directly (encoder fence=%p value=%llu)",
                    encodeFrameCounter, matchIdx, fenceHandle, static_cast<unsigned long long>(fenceValue));
            }
        }

        if (!bgraTex) {
            // Standard shared handle path
            HANDLE sharedHandleAlt = NormalizeSourceHandleForWow64(sharedHandle, sourcePid);
            const bool hasSharedAlt = (sharedHandleAlt != sharedHandle);

            // The fence comes first, on a texture that is opened already too: a slot can be reused with another fence.
            if (!AcquireFrameFence(fenceHandle, fenceValue, sourcePid, &d3d11Fence))
                return false;

            // An already opened texture of this process, by its handle.
            cacheSlot = -1;
            if (sourcePid > 0) {
                for (int i = 0; i < SHARED_TEXTURE_SLOT_COUNT; i++) {
                    if (cachedTextureHandles[i] == sharedHandle && cachedSharedTextures[i]) {
                        cacheSlot = i;
                        break;
                    }
                }
            }

            if (cacheSlot >= 0) {
                bgraTex = cachedSharedTextures[cacheSlot];
                bgraTex->AddRef();

                if (encodeFrameCounter % kCacheLogIntervalFrames == 1) {
                    DLL_Log("[VideoEncoder] Using cached handles (pid=%u, slot=%d, frame=%d)", sourcePid, cacheSlot,
                            encodeFrameCounter);
                }
            } else {
                // Use RAII to ensure handle is closed if we return early
                ce::HandleGuard hProcess(OpenProcess(PROCESS_DUP_HANDLE, FALSE, sourcePid));

                if (!hProcess) {
                    DLL_Log("[VideoEncoder] Frame %d: Failed to Open Process %u", encodeFrameCounter, sourcePid);
                    if (d3d11Fence)
                        d3d11Fence->Release();
                    return false;
                }

                ce::HandleGuard dupTex;
                HRESULT hr = E_FAIL;
                HRESULT hrNtDirect = E_FAIL;
                HRESULT hrNtDup = E_FAIL;
                HRESULT hrKmtDup = E_FAIL;
                HRESULT hrNtAltDirect = E_FAIL;
                HRESULT hrNtAltDup = E_FAIL;
                HRESULT hrKmtAltDup = E_FAIL;
                HRESULT hrKmtDirect = E_FAIL;
                HRESULT hrKmtAltDirect = E_FAIL;

                if (encodeFrameCounter < 10) {
                    DLL_Log(
                        "[VideoEncoder] Frame %d: Opening shared texture: handle=%p, "
                        "sourcePid=%u (cached=%u, match=%s), format=%d",
                        encodeFrameCounter, sharedHandle, sourcePid, cachedSourcePid,
                        (sourcePid == cachedSourcePid) ? "yes" : "no", format);
                }

                if (sharedHandle == NULL) {
                    DLL_Log("[VideoEncoder] Frame %d: Error: sharedHandle is NULL", encodeFrameCounter);
                } else {
                    // D3D11 OpenSharedResource can throw SEH exceptions for invalid handles or
                    // incompatible formats. DuplicateHandle first to validate handle accessibility.
                    // Even duplicated handles can fail if D3D12/D3D11 devices are incompatible.
                    ce::HandleGuard dupTexDirect;
                    bool handleValid = DuplicateHandle(hProcess.get(), sharedHandle, GetCurrentProcess(),
                                                       dupTexDirect.addressof(), 0, FALSE, DUPLICATE_SAME_ACCESS);
                    if (handleValid) {
                        // Handle duplicated - try OpenSharedResource1 with the valid handle
                        hr = CallOpenSharedResource1(diagnostics.handleFailures, d3d11Device, dupTexDirect.get(), IID_PPV_ARGS(&bgraTex));
                        hrNtDup = hr;
                    } else {
                        hrNtDup = HRESULT_FROM_WIN32(GetLastError());
                        if (encodeFrameCounter < 10)
                            DLL_Log("[VideoEncoder] Frame %d: DuplicateHandle for texture failed: %p",
                                    encodeFrameCounter, sharedHandle);
                    }

                    if (FAILED(hr) && encodeFrameCounter < 10) {
                        DLL_Log(
                            "[VideoEncoder] Frame %d: OpenSharedResource1(direct=%p) "
                            "failed HR=%x. Trying KMT path...",
                            encodeFrameCounter, sharedHandle, hr);
                    }

                    // Fallback to KMT path with duplicated handle
                    if (FAILED(hr) && handleValid) {
                        hr = CallOpenSharedResource(diagnostics.handleFailures, d3d11Device, dupTexDirect.get(), IID_PPV_ARGS(&bgraTex));
                        hrKmtDup = hr;
                        if (SUCCEEDED(hr) && encodeFrameCounter < 10) {
                            DLL_Log("[VideoEncoder] Frame %d: Opened duplicated handle %p via KMT path",
                                    encodeFrameCounter, dupTexDirect.get());
                        }
                    }

                    // Try original handle as last resort (may work for same-process)
                    if (FAILED(hr) && !diagnostics.handleFailures.ShouldSkipTexture(sharedHandle)) {
                        hr = CallOpenSharedResource(diagnostics.handleFailures, d3d11Device, sharedHandle, IID_PPV_ARGS(&bgraTex));
                        hrKmtDirect = hr;
                        if (SUCCEEDED(hr) && encodeFrameCounter < 10) {
                            DLL_Log("[VideoEncoder] Frame %d: Opened handle %p via KMT direct path", encodeFrameCounter,
                                    sharedHandle);
                        }
                    }

                    // WOW64 producers publish a 32-bit handle value in the
                    // shared ABI. Try its normalized representation once, but
                    // do not retry either representation after a sleep: ring
                    // publication already supplies the required ordering.
                    if (FAILED(hr) && hasSharedAlt) {
                        ce::HandleGuard dupTexAlt;
                        if (DuplicateHandle(hProcess.get(), sharedHandleAlt, GetCurrentProcess(), dupTexAlt.addressof(),
                                            0, FALSE, DUPLICATE_SAME_ACCESS)) {
                            hr = CallOpenSharedResource1(diagnostics.handleFailures, d3d11Device, dupTexAlt.get(), IID_PPV_ARGS(&bgraTex));
                            hrNtAltDup = hr;
                            if (FAILED(hr)) {
                                hr = CallOpenSharedResource(diagnostics.handleFailures, d3d11Device, dupTexAlt.get(), IID_PPV_ARGS(&bgraTex));
                                hrKmtAltDup = hr;
                            }
                        } else {
                            hrNtAltDup = HRESULT_FROM_WIN32(GetLastError());
                        }
                        if (FAILED(hr) && !diagnostics.handleFailures.ShouldSkipTexture(sharedHandleAlt)) {
                            hr = CallOpenSharedResource(diagnostics.handleFailures, d3d11Device, sharedHandleAlt, IID_PPV_ARGS(&bgraTex));
                            hrKmtAltDirect = hr;
                        }
                    }

                    // Frame-ring publication uses release/acquire ordering, so
                    // a published handle cannot become more valid after an
                    // arbitrary sleep. Immediate retries only stalled the CFR
                    // encoder by up to 6 ms and repeated the same failing driver
                    // calls. Defer the frame to the existing bounded lineage
                    // retry path instead; a later publication/device state can
                    // then be observed without blocking the real-time thread.
                    if (FAILED(hr)) {
                        lastFrameDeferred.store(true, std::memory_order_relaxed);
                    }
                }  // end of else (sharedHandle != NULL)

                if (FAILED(hr)) {
                    static std::atomic<int> s_openDetailLogCount{0};
                    if (s_openDetailLogCount.fetch_add(1, std::memory_order_relaxed) < 16) {
                        DLL_Log(
                            "[VideoEncoder] Frame %d: Open detail h=%p alt=%p ntDir=%x ntDup=%x ntAltDir=%x "
                            "ntAltDup=%x "
                            "kmtDup=%x kmtAltDup=%x kmtDir=%x kmtAltDir=%x",
                            encodeFrameCounter, sharedHandle, sharedHandleAlt, hrNtDirect, hrNtDup, hrNtAltDirect,
                            hrNtAltDup, hrKmtDup, hrKmtAltDup, hrKmtDirect, hrKmtAltDirect);
                    }
                    DLL_Log(
                        "[VideoEncoder] Frame %d: Failed to OpenSharedResource (NT/KMT) "
                        "HR=%x, handle=%p, sourcePid=%u, format=%d",
                        encodeFrameCounter, hr, sharedHandle, sourcePid, format);
                    // Clean up fence if we opened it but failed texture
                    if (d3d11Fence) {
                        d3d11Fence->Release();
                    }
                    return false;
                }

                // Cache Texture
                // Find empty cache slot.
                int targetSlot = 0;
                for (int i = 0; i < SHARED_TEXTURE_SLOT_COUNT; i++) {
                    if (cachedTextureHandles[i] == nullptr) {
                        targetSlot = i;
                        break;
                    }
                    if (i == SHARED_TEXTURE_SLOT_COUNT - 1)
                        targetSlot = 0;  // Fallback to 0 if all full
                }

                if (cachedSharedTextures[targetSlot]) {
                    cachedSharedTextures[targetSlot]->Release();
                }

                cachedSharedTextures[targetSlot] = bgraTex;
                cachedSharedTextures[targetSlot]->AddRef();
                cachedTextureHandles[targetSlot] = sharedHandle;

                // hProcess and dupTex are auto-closed by RAII here
                cacheSlot = targetSlot;
            }
        }  // End of if (!bgraTex) - standard shared handle path
    }
    *outBgraTex = bgraTex;
    *outD3d11Fence = d3d11Fence;
    return bgraTex != nullptr;  // shared memory without a picture in it: nothing may open the output for that
}

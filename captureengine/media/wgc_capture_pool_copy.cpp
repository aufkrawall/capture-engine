// How a source frame gets into the pool: which slot it takes is PlaceInPool's (wgc_waiting_frames.h), whether it may is
// ShouldAdmitFrameToPool's, and here are the copy itself and its statistics.
#include "wgc_capture_internal.h"

#if HAS_WGC

ce::wgc::SlotWrite WGCCapture::Impl::WriteFrameToSlot(ID3D11Texture2D* sourceTexture,
                                                      const D3D11_TEXTURE2D_DESC& sourceDesc, uint32_t slot,
                                                      bool holdsWaitingFrame, SlotCopyTiming& timing) {
    using ce::wgc::SlotWrite;
    ID3D11Texture2D* copyTarget = captureTexturePool_[slot] ? captureTexturePool_[slot] : texturePool_[slot];
    IDXGIKeyedMutex* writeMutex = captureTextureMutexPool_[slot];
    if (writeMutex) {
        HRESULT hr = writeMutex->AcquireSync(holdsWaitingFrame ? 1 : 0, 0);
        if (hr != S_OK && !holdsWaitingFrame) {
            // A free lease proves that no queued/reservoir/encoder
            // consumer can still use this slot. Key 1 therefore means
            // the previously published frame was discarded before
            // consumption; reclaim it instead of permanently
            // poisoning the slot for all future producer writes.
            hr = writeMutex->AcquireSync(1, 0);
            if (hr == S_OK) {
                const uint32_t reclaimed = keyedMutexAbandonedReclaimCount_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (reclaimed <= 4) {
                    LogInfo("[WGC] Reclaimed abandoned published pool slot %u at key 1 (generation=%llu reclaim=%u)",
                            slot, static_cast<unsigned long long>(poolGeneration_), reclaimed);
                }
            }
        }
        if (hr != S_OK) {
            keyedMutexAcquireFailCount_.fetch_add(1, std::memory_order_relaxed);
            return SlotWrite::Busy;
        }
    }

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    timing.startQpc = now.QuadPart;
    // Same-device capture shares the encoder's immediate context: keep
    // this slot's draw sequence apart from the encoder thread's.
    const bool lockEncoderContext = SharesEncoderContext() && mediaPipeline &&
                                    ce::mediaengine_api::MediaEngine_LockD3D11 &&
                                    ce::mediaengine_api::MediaEngine_UnlockD3D11;
    if (lockEncoderContext) {
        ce::mediaengine_api::MediaEngine_LockD3D11(mediaPipeline);
    }
    BeginGpuTimingSample();

    // Whatever fails here does so before the first draw into the slot, so a waiting frame in it is still whole.
    const bool canonicalRetainedCopy =
        IsCompactRetainedCopy(sourceDesc.Format, poolFormat_) || useDuplicationBackend_;
    timing.usedStaging = false;
    bool copied = true;
    if (canonicalRetainedCopy && IsRetainedYuvRoute(sourceDesc.Format)) {
        copied = ConvertFrameToRetainedYuvSlot(sourceTexture, sourceDesc, slot, &timing.usedStaging);
    } else if (canonicalRetainedCopy) {
        const bool linearToSrgb =
            ce::video_format::ShouldApplySdrLinearToSrgbBeforeRgb10(sourceDesc.Format, captureIsHDR_);
        ID3D11RenderTargetView* targetRtv =
            slot < poolRenderTargetViews_.size() ? poolRenderTargetViews_[slot] : nullptr;
        copied = RenderFrameToPoolSlot(sourceTexture, sourceDesc, targetRtv, linearToSrgb, &timing.usedStaging);
    } else {
        d3dContext_->CopyResource(copyTarget, sourceTexture);
    }
    EndGpuTimingSample();
    if (lockEncoderContext) {
        ce::mediaengine_api::MediaEngine_UnlockD3D11(mediaPipeline);
    }
    if (writeMutex) {
        if (skipSplitDeviceFlush_) {
            splitDeviceFlushSkippedCount_.fetch_add(1, std::memory_order_relaxed);
        } else {
            d3dContext_->Flush();
            splitDeviceFlushCount_.fetch_add(1, std::memory_order_relaxed);
        }
        // A successful frame is published at key 1. Conversion
        // failures return key 0 to the producer so an
        // uninitialized surface can never enter the consumer state;
        // a waiting frame was published before and stays so.
        const HRESULT hr = writeMutex->ReleaseSync((copied || holdsWaitingFrame) ? 1 : 0);
        if (hr != S_OK) {
            keyedMutexReleaseFailCount_.fetch_add(1, std::memory_order_relaxed);
            LogWarn("[WGC] Shared texture ReleaseSync failed for slot %u: 0x%08lX", slot, (unsigned long)hr);
            return SlotWrite::Spoiled;
        }
    }
    QueryPerformanceCounter(&now);
    timing.endQpc = now.QuadPart;
    return copied ? SlotWrite::Written : SlotWrite::Failed;
}

bool WGCCapture::Impl::CopyFrameToPool(ID3D11Texture2D* sourceTexture, const D3D11_TEXTURE2D_DESC& sourceDesc,
                                       int64_t sourceFrameQpc, int64_t rawSourceFrameQpc, PoolCopy& out) {
    if (!sourceTexture || !EnsureTexturePool(sourceDesc.Width, sourceDesc.Height, sourceDesc.Format)) {
        return false;
    }
    const uint32_t poolSize = static_cast<uint32_t>(texturePool_.size());
    const auto leaseState = poolLeaseState_;
    if (poolSize == 0 || !leaseState) {
        return false;
    }

    SlotCopyTiming timing;
    ce::wgc::PlacedFrame placed = ce::wgc::PlaceInPool(
        waitingFrames_, leaseState, poolWriteIndex_.fetch_add(1, std::memory_order_relaxed) % poolSize,
        [&](const auto& giveUpWaiting) {
            return ShouldAdmitFrameToPool(sourceFrameQpc, rawSourceFrameQpc, poolSize, leaseState,
                                          std::cref(giveUpWaiting));
        },
        [&](uint32_t slot, bool holdsWaitingFrame) {
            return WriteFrameToSlot(sourceTexture, sourceDesc, slot, holdsWaitingFrame, timing);
        });
    poolSlotOverwritePreventedCount_.fetch_add(placed.slotsInUse, std::memory_order_relaxed);
    if (placed.returnedWaiting && frameArrivedEvent_) {
        SetEvent(frameArrivedEvent_);  // whoever came for that frame meanwhile was sent away
    }
    if (placed.replacedWaiting) {
        static std::atomic<uint32_t> replacedLogCount{0};
        const uint32_t replaced = replacedLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (replaced <= 8 || (replaced % 1000u) == 0u) {
            LogInfo("[WGC] Pool full while the display is asked: a newer frame took the slot of the oldest waiting one "
                    "(count=%u waiting=%zu copyPoolSlots=%u frameQpc=%lld)",
                    replaced, waitingFrames_.Size(), poolSize, static_cast<long long>(sourceFrameQpc));
        }
    }

    switch (placed.outcome) {
        case ce::wgc::Placement::Placed:
            break;
        case ce::wgc::Placement::Refused:  // counted by ShouldAdmitFrameToPool
            return false;
        case ce::wgc::Placement::Failed: {
            skippedFrameCount_.fetch_add(1, std::memory_order_relaxed);
            poolDropCount_.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<uint32_t> conversionFailLogCount{0};
            if (conversionFailLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
                LogWarn(
                    "[WGC] Retained-copy conversion failed; dropped WGC frame "
                    "(sourceFmt=%s retainedFmt=%s waitingFrameKept=%d generation=%llu frameQpc=%lld)",
                    DxgiFormatName(sourceDesc.Format), DxgiFormatName(poolFormat_), placed.returnedWaiting ? 1 : 0,
                    static_cast<unsigned long long>(poolGeneration_), static_cast<long long>(sourceFrameQpc));
            }
            return false;
        }
        case ce::wgc::Placement::Saturated: {
            skippedFrameCount_.fetch_add(1, std::memory_order_relaxed);
            poolDropCount_.fetch_add(1, std::memory_order_relaxed);
            poolSaturatedDropCount_.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<int> contentionLogCount{0};
            if (contentionLogCount.fetch_add(1, std::memory_order_relaxed) < 5) {
                LogWarn(
                    "[WGC] Texture pool saturated: safely dropped WGC frame instead of overwriting a live slot "
                    "(copyPoolSlots=%u generation=%llu leasedMax=%u freeMin=%u overwritePrevented=%u frameQpc=%lld)",
                    poolSize, static_cast<unsigned long long>(poolGeneration_),
                    leaseState->leasedMax.load(std::memory_order_relaxed),
                    leaseState->freeMin.load(std::memory_order_relaxed),
                    poolSlotOverwritePreventedCount_.load(std::memory_order_relaxed), (long long)sourceFrameQpc);
            }
            return false;
        }
    }

    const uint32_t slot = placed.lease.Slot();
    const bool compactRetainedCopy = IsCompactRetainedCopy(sourceDesc.Format, poolFormat_);
    const int64_t copyUs = qpcFreq_ > 0 ? ((timing.endQpc - timing.startQpc) * 1000000) / qpcFreq_ : 0;
    lastPoolConvertUs_.store(compactRetainedCopy || useDuplicationBackend_ ? copyUs : 0, std::memory_order_relaxed);
    const int64_t previousSlotWriteQpc = std::exchange(poolSlotLastWriteQpc_[slot], timing.endQpc);
    // A replaced waiting frame was never read, so rewriting its slot soon is no sign of a pool that is too small.
    if (!placed.replacedWaiting && previousSlotWriteQpc > 0 && timing.endQpc > previousSlotWriteQpc && qpcFreq_ > 0) {
        const int64_t slotRewriteUs = ((timing.endQpc - previousSlotWriteQpc) * 1000000) / qpcFreq_;
        lastPoolSlotRewriteUs_.store(slotRewriteUs, std::memory_order_relaxed);
        if (slotRewriteUs < 5000) {
            const uint32_t fastRewrite = poolSlotFastRewriteCount_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (fastRewrite <= 5) {
                LogWarn("[WGC] Texture pool slot %u rewritten after %lldus", slot, (long long)slotRewriteUs);
            }
        }
    }
    lastCopyUs_.store(copyUs, std::memory_order_relaxed);
    const int64_t timingSourceQpc = rawSourceFrameQpc > 0 ? rawSourceFrameQpc : sourceFrameQpc;
    RecordSourceTimingSample(timingSourceQpc);
    RecordSourceToCopyLatency(timingSourceQpc, timing.endQpc);

    lastCapturedQPC_ = sourceFrameQpc;
    if (targetIntervalQPC_ <= 0) {
        nextCaptureQPC_ = 0;
    } else if (nextCaptureQPC_ <= 0) {
        nextCaptureQPC_ = sourceFrameQpc + targetIntervalQPC_;
    } else {
        do {
            nextCaptureQPC_ += targetIntervalQPC_;
        } while (nextCaptureQPC_ <= sourceFrameQpc);
    }

    texturePool_[slot]->AddRef();
    out.texture = texturePool_[slot];
    out.completeQpc = timing.endQpc;
    out.lease = std::move(placed.lease);
    static std::atomic<uint32_t> copiedLogCount{0};
    const uint32_t copiedLog = copiedLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (copiedLog <= 8 || (copiedLog % 1000u) == 0u) {
        LogInfo(
            "[WGC] Pool frame copied: slot=%u generation=%llu copyUs=%lld sourceQpc=%lld rawQpc=%lld "
            "sourceFmt=%s retainedFmt=%s compactRetained=%d dupCanonical=%d staging=%d "
            "copyCpuSubmitUs=%lld convertCpuSubmitUs=%lld timingBasis=cpu_wall "
            "leasedMax=%u freeMin=%u",
            slot, static_cast<unsigned long long>(poolGeneration_), static_cast<long long>(copyUs),
            static_cast<long long>(sourceFrameQpc), static_cast<long long>(rawSourceFrameQpc),
            DxgiFormatName(sourceDesc.Format), DxgiFormatName(poolFormat_), compactRetainedCopy ? 1 : 0,
            useDuplicationBackend_ ? 1 : 0, timing.usedStaging ? 1 : 0, static_cast<long long>(copyUs),
            static_cast<long long>(lastPoolConvertUs_.load(std::memory_order_relaxed)),
            leaseState->leasedMax.load(std::memory_order_relaxed), leaseState->freeMin.load(std::memory_order_relaxed));
    }
    return true;
}

#endif

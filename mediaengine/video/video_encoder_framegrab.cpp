#include "video_encoder_internal.h"
#include "encoder_pool_frame.h"
#include "common/logging/log_meter.h"


// EncodeFrameD3D11: Direct D3D11 texture encoding for framegrab
// mode Zero-copy path - texture is converted RGB/BGRA -> NV12/P010 directly on GPU
bool VideoEncoder::PrepareFrameD3D11(ID3D11Texture2D* bgraTexture, uint32_t frameWidth, uint32_t frameHeight,
                                     bool isHDR) {
    if (!recordingRequested)
        return false;

    ReleaseInjectDeviceStateForScreenGrab();


    // Use captured frame dimensions if not yet set
    if (width == 0 || height == 0) {
        width = (int)frameWidth;
        height = (int)frameHeight;
        DLL_Log("[VideoEncoder] Framegrab using dimensions: %dx%d", width, height);
    }

    // Ensure D3D11 device is available (we need it for Video
    // Processor)
    if (!d3d11Device || !d3d11Context) {
        if (!AdoptTextureDevice(bgraTexture)) {
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC texDesc = {};
    bgraTexture->GetDesc(&texDesc);
    // A retained-YUV reservoir frame is (packed) P010 exactly when the RGB it
    // was converted from would have selected 10-bit output (retained_frame_route.h).
    const bool wants10BitInput = ce::video_format::IsHighPrecisionRgbInputFormat(texDesc.Format) ||
                                 ce::video_format::RetainedYuvEncoderFormat(texDesc.Format) == DXGI_FORMAT_P010;
    // A resize can switch retained P010/NV12 back to RGB without changing the
    // configured output depth. Compare the output contract, not its storage.
    // Once the output is open it keeps its contract (AdoptSourceColor below).
    const bool contractChanged =
        initDone && !fileOpened &&
        (isHDR != currentIsHDR ||
         ShouldUse10BitOutput(wants10BitInput, ShouldEncodeHdrOutput()) != ShouldUse10BitOutput());
    if (!initDone || contractChanged) {
        const bool wasRecordingRequested = recordingRequested.load(std::memory_order_acquire);
        const bool reinitializingActiveRecording = initDone;
        const std::string preservedOutputFilename = outputFilename;
        auto preservedOutputReservation = std::move(outputReservation);
        if (reinitializingActiveRecording) {
            DLL_Log("[VideoEncoder] WGC mode changed (fmt=%d hdr=%d->%d use10bit=%d->%d). Re-initializing...",
                    texDesc.Format, currentIsHDR, isHDR, currentUse10BitInput, wants10BitInput);
            Stop();
            initDone = false;
            codecOpenFailed = false;
        }

        currentIsHDR = isHDR;
        currentUse10BitInput = wants10BitInput;
        use10BitPipeline = ShouldUse10BitOutput();
        if (!ReinitWithSavedConfig(width ? width : (int)frameWidth, height ? height : (int)frameHeight)) {
            DLL_Log("[VideoEncoder] Failed to Re-Init for WGC format mode change");
            return false;
        }
        if (!AdoptTextureDevice(bgraTexture)) {
            DLL_Log("[VideoEncoder] Failed to adopt WGC texture device after format mode change");
            return false;
        }
        if (!preservedOutputFilename.empty()) {
            outputReservation = std::move(preservedOutputReservation);
            outputFilename = preservedOutputFilename;
            DLL_Log("[VideoEncoder] %s: %s",
                    reinitializingActiveRecording ? "Preserving output filename across WGC mode re-init"
                                                  : "Restored deferred output target for first WGC frame",
                    OutputTargetForLog().c_str());
        }
        if (reinitializingActiveRecording || wasRecordingRequested) {
            BeginDeferredRecording();
        }
    } else {
        AdoptSourceColor("screen-grab source", isHDR, wants10BitInput);
    }

    // Ensure encoder is initialized with hardware context
    if (!EnsureDevice())
        return false;

    const bool outputWasOpen = fileOpened;
    if (!OpenOutputAndWriteHeader())
        return false;
    // Every frame passes here; the prewarm that opens the output also compiles the conversion shaders,
    // ~52 ms the first frame would otherwise pay. A failure is reported by the conversion that needs them.
    if (!outputWasOpen) {
        EnsureSwapRBShader();
        if (captureCursor && cursorRenderer && !cursorRenderer->Init(d3d11Device, d3d11Context))
            return false;
        if (ce::video_format::IsRetainedYuvFormat(texDesc.Format) &&
            (captureCursor || (savedConfig.faceCamera.enabled && savedConfig.faceCamera.opacity > 0.0f)) &&
            !retainedYuv.patcher.Init(d3d11Device, d3d11Context))
            return false;
        // The route query prepared the bytecode before the first packed slot existed.
        if (ce::packed_p010::IsSlotFormat(texDesc.Format) && !retainedYuv.unpacker.Init(d3d11Device))
            return false;
        DLL_Log("[VideoPrewarm] Screen-grab conversion and overlay resources prepared before timeline commit");
    }
    return true;
}

ce::media::InjectVideoPreparation VideoEncoder::PrepareInjectVideo(const VideoFrameSubmissionDesc& frame) {
    using ce::media::InjectVideoPreparation;
    if (!recordingRequested)
        return InjectVideoPreparation::Failed;
    if (fileOpened)
        return InjectVideoPreparation::Prepared;
    // The first inject EncodeFrame's own preparation, minus the frame. At 4K it cost ~120 ms (header write, conversion
    // shader compile), and the inject live timeline starts where that encode ends.
    const int frameWidth = static_cast<int>(frame.width);
    const int frameHeight = static_cast<int>(frame.height);
    const int format = static_cast<int>(frame.format);
    const bool wants10BitInput =
        frame.isHDR || ce::video_format::IsHighPrecisionRgbInputFormat(static_cast<DXGI_FORMAT>(format));
    if (!ReinitForFormatModeChange(frame.isHDR, wants10BitInput, frameWidth, frameHeight) ||
        !HandleResolutionChange(frameWidth, frameHeight) || !EnsureDevice())
        return InjectVideoPreparation::Failed;
    if (!IsDirectRgbD3D11SwFormat(GetActiveD3D11SwFormat()) && !videoProcessorInit && !InitVideoProcessor())
        return InjectVideoPreparation::Failed;
    if (captureCursor && cursorRenderer && !cursorRenderer->Init(d3d11Device, d3d11Context))
        return InjectVideoPreparation::Failed;
    if (!EnsureSwapRBShader())
        return InjectVideoPreparation::Failed;

    // The file takes over size and colours of the frame that opens it, for good. A warm-up frame that cannot be read
    // decides nothing: everything above is made again when the next one differs.
    const HANDLE fenceHandle = reinterpret_cast<HANDLE>(frame.fenceHandle);
    ID3D11Texture2D* texture = nullptr;
    ID3D11Fence* fence = nullptr;
    FrameStats stats;
    std::chrono::high_resolution_clock::time_point afterFence;
    const bool readable =
        !removedFrameTransport.Matches(static_cast<uintptr_t>(frame.fenceHandle), frame.sourcePid,
                                       cachedTransportGeneration) &&
        ResolveFrameInput(reinterpret_cast<HANDLE>(frame.textureHandle), fenceHandle, frame.fenceValue,
                          frame.sourcePid, format, frame.isShmem, frame.shmemSlot, &texture, &fence) &&
        WaitForFrameFence(fence, frame.fenceValue, texture, stats, afterFence, fenceHandle, frame.sourcePid);
    lastFrameDeferred.store(false, std::memory_order_relaxed);  // no submission, so none was deferred
    if (!readable)
        return InjectVideoPreparation::AwaitingFrame;
    texture->Release();
    return OpenOutputAndWriteHeader() ? InjectVideoPreparation::Prepared : InjectVideoPreparation::Failed;
}

bool VideoEncoder::EncodeFrameD3D11(ID3D11Texture2D* bgraTexture, int64_t pts, uint32_t frameWidth,
                                    uint32_t frameHeight, bool isHDR, int32_t captureLeft, int32_t captureTop,
                                    bool useExplicitCfrTimeline) {
    if (!recordingRequested)
        return false;

    inputFrameCount++;

    if (!PrepareFrameD3D11(bgraTexture, frameWidth, frameHeight, isHDR)) {
        return false;
    }
    // A source resized after the output opened is fitted into the locked
    // geometry; everything below then sees the recording's own frame size.
    ce::ComGuard<ID3D11Texture2D> fittedSource;
    {
        ID3D11Texture2D* fitted = nullptr;
        if (!FitSourceToLockedGeometry(bgraTexture, &fitted)) {
            return false;
        }
        fittedSource.reset(fitted);
    }
    if (fittedSource) {
        bgraTexture = fittedSource.get();
        frameWidth = lockedGeometryWidth;
        frameHeight = lockedGeometryHeight;
    }

    // Detect new recording start and reset counters (using class members)
    if (startPts < 0) {
        needsCounterReset = true;
    }

    // Reset counters on new recording
    if (needsCounterReset) {
        encodeFrameCounter = 0;
        lastLogFrameCount = 0;
        needsCounterReset = false;
        DLL_Log(
            "[VideoEncoder] ScreenGrab: Reset encodeFrameCounter for new "
            "recording");
    }

    encodeFrameCounter++;

    FrameStats stats;
    stats.frameNumber = encodeFrameCounter;
    stats.ptsMs = RoundUsToMs(pts);

    double expectedFrameMs = 1000.0 / codecCtx->framerate.num;
    if (diagnostics.frameAnalysis.lastFramePts >= 0) {
        stats.actualPtsDiff = RoundUsToMs(pts - diagnostics.frameAnalysis.lastFramePts);
        stats.expectedPtsDiff = RoundUsToMs(static_cast<int64_t>(expectedFrameMs * 1000.0));
    }

    const int fpsLogIntervalFrames = (savedConfig.fps > 0) ? savedConfig.fps : 60;

    // Log frame stats periodically (about once per second at the configured FPS)
    if (encodeFrameCounter - lastLogFrameCount >= fpsLogIntervalFrames) {
        if (startPts >= 0 && pts > startPts) {
            double elapsedSec = static_cast<double>(pts - startPts) / 1000000.0;
            double outputFps = (elapsedSec > 0.001) ? ((double)encodeFrameCounter / elapsedSec) : 0.0;
            DLL_Log("[FPS] Framegrab: %.1f frames, %.1f fps over %.1fs", (double)encodeFrameCounter, outputFps,
                    elapsedSec);
        }
        lastLogFrameCount = encodeFrameCounter;
    }

    // Performance timing
    auto frameStart = PerfTimer::now();
    const AVPixelFormat activeSwFormat = GetActiveD3D11SwFormat();
    const bool useDirectRgbPath = IsDirectRgbD3D11SwFormat(activeSwFormat);

    if (!useDirectRgbPath && captureCursor && !videoProcessorInit) {
        if (!InitVideoProcessor()) {
            DLL_Log("[VideoEncoder] Frame %d: VP init failed", encodeFrameCounter);
            return false;
        }
    }

    const bool recomposeOverlaysForRepeats = DynamicOverlayRecompositionActive();
    if (!recomposeOverlaysForRepeats && repeatSourceNeedsOverlayRecompose) {
        InvalidateRepeatSourceFrameTexture();
    }

    auto beforeConvert = PerfTimer::now();
    AVFrame* d3d11Frame = av_frame_alloc();
    if (!d3d11Frame) {
        return false;
    }
    d3d11Frame->format = AV_PIX_FMT_D3D11;
    d3d11Frame->width = codecCtx->width;
    d3d11Frame->height = codecCtx->height;
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        gpuStageMonitor.BeginStage(ce::media::gpu_stage::Path::ScreenGrab, d3d11Device, d3d11Context);
    }

    if (useDirectRgbPath) {
        const int frameRet = ce::media::GetEncoderPoolFrame(d3d11FramesCtx, d3d11Frame);
        if (frameRet < 0 || !d3d11Frame->data[0]) {
            DLL_Log("[VideoEncoder] Frame %d: Failed to allocate D3D11 HW frame for direct RGB path: %d",
                    encodeFrameCounter, frameRet);
            av_frame_free(&d3d11Frame);
            return false;
        }

        // Same-device WGC/DXGI capture draws on this immediate context from
        // its own thread; the D3D11 lock keeps the two draw sequences apart.
        D3D11ScopedLock contextLock(instance.d3d11Mutex);
        if (!PrepareD3D11TextureForEncode(bgraTexture, EncoderFrameTexture(d3d11Frame), CursorCompositionActive(),
                                          captureLeft, captureTop, true, 1)) {
            DLL_Log("[VideoEncoder] Frame %d: Direct D3D11 RGB preparation failed", encodeFrameCounter);
            av_frame_free(&d3d11Frame);
            return false;
        }
    } else {
        // WGC/DXGI/inject keep a hardware cursor separate whenever Windows
        // permits it. Point-composite that cursor into RGB before the single
        // VP conversion so its filtering matches a Windows-embedded cursor.
        // Scoped Lock for D3D11 Immediate Context (protects Blt/CopyResource)
        bool convertSuccess = false;
        {
            // Same-device WGC/DXGI capture draws on this immediate context from
            // its own thread; the D3D11 lock keeps the two draw sequences apart.
            D3D11ScopedLock contextLock(instance.d3d11Mutex);
            convertSuccess = ConvertBGRAtoNV12(bgraTexture, d3d11Frame, CursorCompositionActive(), true, captureLeft,
                                               captureTop, 1);
        }

        if (!convertSuccess) {
            DLL_Log("[VideoEncoder] Frame %d: GPU color conversion failed", encodeFrameCounter);
            av_frame_free(&d3d11Frame);
            return false;
        }

        d3d11Frame->width = scalingEnabled ? outputWidth : width;
        d3d11Frame->height = scalingEnabled ? outputHeight : height;
    }
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        gpuStageMonitor.EndStage(ce::media::gpu_stage::Path::ScreenGrab, d3d11Context);
    }

    auto afterConvert = PerfTimer::now();
    double convertMs = PerfTimer::elapsed_ms(beforeConvert, afterConvert);
    if (!ApplyFrameColorMetadata(d3d11Frame, codecCtx, savedConfig.hdrNominalPeakNits)) {
        av_frame_free(&d3d11Frame);
        return false;
    }

    // Calculate PTS — pts is in microseconds
    const bool commitsStartPts = startPts.load(std::memory_order_relaxed) < 0;
    const int64_t effectiveStartPts = commitsStartPts ? pts : startPts.load(std::memory_order_relaxed);
    const int64_t targetPts = ComputeTargetVideoPts(pts, savedConfig.useVFR, savedConfig.fps, effectiveStartPts,
                                                    lastAssignedVideoPts, useExplicitCfrTimeline);

    // Encode
    AVPacket* pkt = av_packet_alloc();
    int packetCount = 0;

    bool success = true;

    d3d11Frame->pts = targetPts;
    AVFrame* encoderInputFrame = PrepareEncoderInputFrame(d3d11Frame);
    // Copy the repeat cache before NVENC takes the frame (StageRepeatFrameTexture).
    RepeatFrameStageScope repeatFrameStage{this};
    if (!recomposeOverlaysForRepeats || !repeatFrameTexture)
        StageRepeatFrameTexture(EncoderFrameTexture(d3d11Frame));

    // Debug: Log input frame PTS
    if (encodeFrameCounter < 20 || encodeFrameCounter % 1000 == 0) {
        DLL_Log("[Framegrab DEBUG] Sending frame %d with input PTS=%lld", encodeFrameCounter, d3d11Frame->pts);
    }

    if (encoderInputFrame) {
        success = SendFrameToEncoder(encoderInputFrame, ce::media::gpu_stage::Path::ScreenGrab, "ScreenGrab", pkt,
                                     &packetCount, encodeFrameCounter < 30 || encodeFrameCounter % 1000 == 0);
        if (encoderInputFrame != d3d11Frame) {
            av_frame_free(&encoderInputFrame);
        }
        if (success) {
            lastAssignedVideoPts = d3d11Frame->pts;
            outputFrameCount++;
            lastSubmittedRepeatOverlayState = CurrentRepeatOverlayState();
            const bool cachedDynamicOverlaySource =
                recomposeOverlaysForRepeats && CacheRepeatSourceFrameTexture(
                                                   bgraTexture, frameWidth, frameHeight, isHDR, captureLeft, captureTop);
            if (recomposeOverlaysForRepeats && !cachedDynamicOverlaySource) {
                repeatSourceNeedsOverlayRecompose = false;
            }
            // The retained source plus an unchanged overlay reproduces this frame exactly; the slot's own overlay
            // decides that per repeat (RepeatSlotChangesOverlayPixels).
            if (cachedDynamicOverlaySource)
                av1Repeats.NoteRepeatCacheHoldsLastSubmit();
            // Keep one full-frame cache copy per accepted frame. Dynamic
            // overlays retain the uncomposited RGB source so camera/cursor
            // state can advance on CFR repeats; the ordinary path retains the
            // already converted frame.
            // Dynamic composition keeps the larger RGB source. Seed one
            // converted fallback, then normally refresh it only when a repeat
            // is rendered. Overload degradation refreshes it from each fresh
            // accepted frame so a held slot can never jump to old content.
            if (!cachedDynamicOverlaySource || !repeatFrameTexture)
                CacheRepeatFrameTexture(EncoderFrameTexture(d3d11Frame));
        }
    } else {
        success = false;
    }

    if (!success) {
        av_packet_free(&pkt);
        av_frame_free(&d3d11Frame);
        return false;
    }

    if (commitsStartPts) {
        startPts.store(effectiveStartPts, std::memory_order_relaxed);
        DLL_Log("[VideoEncoder] Framegrab recording started at PTS %lld us", static_cast<long long>(effectiveStartPts));
    }
    diagnostics.frameAnalysis.lastFramePts = pts;
    auto afterEncode = PerfTimer::now();
    double encodeMs = PerfTimer::elapsed_ms(afterConvert, afterEncode);
    double totalMs = PerfTimer::elapsed_ms(frameStart, afterEncode);

    lastEncodeTimeUs = static_cast<int64_t>(PerfTimer::elapsed_ms(beforeConvert, afterEncode) * 1000.0);
    lastFenceWaitUs = 0;

    av_packet_free(&pkt);

    // Log only severe slow frames individually. The per-second summary below captures
    // steady-state encode timing without flooding the log with routine single-frame spikes.
    if (totalMs > expectedFrameMs * 2.0) {
        std::string features = "";
        if (IsConfiguredNvencLookaheadActive(savedConfig.lookahead))
            features += "Lookahead ";
        if (savedConfig.spatialAq || savedConfig.temporalAq)
            features += "AQ ";
        if (savedConfig.bFrames > 0)
            features += "B-Frames ";
        if (IsConfiguredNvencMultipassActive(savedConfig))
            features += "Multipass ";

        DLL_Log(
            "[Framegrab PERF] Frame %d: total=%.2fms (%s) convert=%.2f "
            "encode=%.2f packets=%d [Features: %s] timing=cpu-wall-or-submit",
            encodeFrameCounter, totalMs, "SLOW!", convertMs, encodeMs, packetCount, features.c_str());
    }

    // Log periodic stats (about once per second at the configured FPS)
    if (encodeFrameCounter % fpsLogIntervalFrames == 0) {
        DLL_Log(
            "[Framegrab PERF] Frame %d: total=%.2fms convert=%.2f "
            "encode=%.2f packets=%d skipped=%lld duplicated=%lld timing=cpu-wall-or-submit",
            encodeFrameCounter, totalMs, convertMs, encodeMs, packetCount, skippedFrameCount, duplicatedFrameCount);
        if (stats.actualPtsDiff > 0) {
            const double jitter = static_cast<double>(stats.actualPtsDiff - stats.expectedPtsDiff);
            DLL_Log("[Framegrab SMOOTHNESS] Expected=%0.2fms Actual=%0.2fms Jitter=%0.2fms",
                    static_cast<double>(stats.expectedPtsDiff), static_cast<double>(stats.actualPtsDiff), jitter);
        }
    }

    ObserveFreshFrameDynamicOverlayPressure(EncoderFrameTexture(d3d11Frame));
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        gpuStageMonitor.MarkFrameDone(ce::media::gpu_stage::Path::ScreenGrab, d3d11Context);
    }
    av_frame_free(&d3d11Frame);
    return true;
}

void VideoEncoder::ObserveFreshFrameDynamicOverlayPressure(ID3D11Texture2D* acceptedConvertedFrame) {
    const double freshServiceMs = static_cast<double>(std::max<int64_t>(lastEncodeTimeUs, 0)) / 1000.0;
    const double intervalMs = 1000.0 / static_cast<double>(std::max(savedConfig.fps, 1));
    const auto decision = ce::capture_policy::UpdateCfrDynamicOverlayRepeatState(
        dynamicOverlayRepeatState, DynamicOverlayRecompositionActive(), freshServiceMs, intervalMs);
    if (decision.frozen &&
        (!acceptedConvertedFrame || !CacheRepeatFrameTexture(acceptedConvertedFrame))) {
        // An old fallback is not a safe degradation surface: replaying it after
        // this accepted fresh frame would itself create a temporal regression.
        if (decision.entered && dynamicOverlayRepeatState.episodes > 0) {
            --dynamicOverlayRepeatState.episodes;
        }
        dynamicOverlayRepeatState.frozen = false;
        dynamicOverlayRepeatState.overloadConfirmFrames = 0;
        dynamicOverlayRepeatState.recoveryConfirmFrames = 0;
        return;
    }
    if (decision.entered) {
        DLL_Log(
            "[VideoEncoder] Dynamic-overlay repeat degradation entered: fresh=%.2fms interval=%.2fms "
            "episodes=%llu (held CFR slots reuse fully composited pixels)",
            freshServiceMs, intervalMs,
            static_cast<unsigned long long>(dynamicOverlayRepeatState.episodes));
    } else if (decision.exited) {
        DLL_Log(
            "[VideoEncoder] Dynamic-overlay repeat degradation exited: fresh=%.2fms interval=%.2fms "
            "frozenRepeats=%llu",
            freshServiceMs, intervalMs,
            static_cast<unsigned long long>(dynamicOverlayRepeatState.frozenRepeats));
    }
}

bool VideoEncoder::RepeatLastFrame(int64_t timestamp, bool useExplicitCfrTimeline) {
    lastFrameDeferred.store(false, std::memory_order_relaxed);
    if (!recordingRequested) {
        return false;
    }

    const bool dynamicRepeatSourceAvailable = repeatSourceNeedsOverlayRecompose && repeatSourceFrameTexture;
    const bool freezeDynamicOverlaysForRepeat =
        dynamicOverlayRepeatState.frozen && dynamicRepeatSourceAvailable && repeatFrameTexture;
    const bool recomposeOverlaysForRepeat = dynamicRepeatSourceAvailable && !freezeDynamicOverlaysForRepeat;
    if (!repeatFrameTexture && !recomposeOverlaysForRepeat) {
        DLL_Log("[VideoEncoder] RepeatLastFrame requested without cached frame");
        return false;
    }

    if (!d3d11Device || !d3d11Context || !EnsureDevice()) {
        return false;
    }

    if (!fileOpened) {
        DLL_Log("[VideoEncoder] RepeatLastFrame requested before output file was opened");
        return false;
    }

    inputFrameCount++;

    const int fpsLogIntervalFrames = (savedConfig.fps > 0) ? savedConfig.fps : 60;
    if (startPts < 0) {
        startPts = timestamp;
        needsCounterReset = true;
    }
    if (outputFrameCount - lastLogFrameCount >= fpsLogIntervalFrames) {
        if (startPts >= 0 && timestamp > startPts) {
            double elapsedSec = static_cast<double>(timestamp - startPts) / 1000000.0;
            double outputFps = (elapsedSec > 0.001) ? (static_cast<double>(outputFrameCount) / elapsedSec) : 0.0;
            DLL_Log("[FPS] Output: %.1f frames, %.1f fps over %.1fs", static_cast<double>(outputFrameCount), outputFps,
                    elapsedSec);
        }
        lastLogFrameCount = outputFrameCount;
    }
    if (needsCounterReset) {
        encodeFrameCounter = 0;
        lastLogFrameCount = 0;
        needsCounterReset = false;
        DLL_Log("[VideoEncoder] Reset frameCounter for repeated-frame path");
    }

    encodeFrameCounter++;
    duplicatedFrameCount++;

    FrameStats stats;
    stats.frameNumber = encodeFrameCounter;
    stats.ptsMs = RoundUsToMs(timestamp);
    double expectedFrameMs = 1000.0 / codecCtx->framerate.num;
    if (diagnostics.frameAnalysis.lastFramePts >= 0) {
        stats.actualPtsDiff = RoundUsToMs(timestamp - diagnostics.frameAnalysis.lastFramePts);
        stats.expectedPtsDiff = RoundUsToMs(static_cast<int64_t>(expectedFrameMs * 1000.0));
    }

    auto frameStart = PerfTimer::now();
    // AV1: re-show the frame NVENC got last with a header-only unit instead of
    // encoding the same pixels again (av1_show_existing_session.h).
    const int64_t showExistingPts = ComputeTargetVideoPts(timestamp, savedConfig.useVFR, savedConfig.fps, startPts,
                                                          lastAssignedVideoPts, useExplicitCfrTimeline);
    const bool repeatChangesOverlayPixels =
        ce::media::RepeatSlotChangesOverlayPixels(recomposeOverlaysForRepeat, FaceCameraCompositionActive(),
                                                  lastSubmittedRepeatOverlayState, CurrentRepeatOverlayState());
    if (av1Repeats.TryRepeat(showExistingPts, repeatChangesOverlayPixels,
                             [this](AVPacket* out) { EmitVideoPacket(out); })) {
        lastEncodeTimeUs = static_cast<int64_t>(PerfTimer::elapsed_ms(frameStart, PerfTimer::now()) * 1000.0);
        lastFenceWaitUs = 0;
        diagnostics.frameAnalysis.lastFramePts = timestamp;
        lastAssignedVideoPts = showExistingPts;
        diagnostics.frameAnalysis.framesEncoded++;
        outputFrameCount++;
        if (freezeDynamicOverlaysForRepeat)
            ++dynamicOverlayRepeatState.frozenRepeats;
        if (!DynamicOverlayRecompositionActive()) {
            InvalidateRepeatSourceFrameTexture();
            dynamicOverlayRepeatState.frozen = false;
            dynamicOverlayRepeatState.overloadConfirmFrames = 0;
            dynamicOverlayRepeatState.recoveryConfirmFrames = 0;
        }
        // A show-existing repeat submits nothing, so SendFrameToEncoder's poll
        // never runs while the source stalls: the last fresh frame's slot stayed
        // leased until the next real encode, and the producer could not replace
        // its generation for a new swapchain (Talos FSR FG enable, session
        // 20261019_182822: 0.96 s without capture while the game presented).
        // Same thread, no submit in flight from it (source_read_markers.h).
        PollSourceReadCompletion();
        return true;
    }

    // Re-encode the cached texture. Encoded packets are reference-dependent
    // bitstream units and cannot be replayed safely with rewritten timestamps.
    auto allocateD3D11RepeatFrame = [&]() -> AVFrame* {
        AVFrame* frame = av_frame_alloc();
        if (!frame) {
            return nullptr;
        }
        frame->format = AV_PIX_FMT_D3D11;
        frame->width = codecCtx->width;
        frame->height = codecCtx->height;
        return frame;
    };

    AVFrame* d3d11Frame = allocateD3D11RepeatFrame();
    if (!d3d11Frame) {
        return false;
    }

    auto beforeConvert = PerfTimer::now();
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        gpuStageMonitor.BeginStage(ce::media::gpu_stage::Path::Repeat, d3d11Device, d3d11Context);
    }
    bool populatedFromRepeatSource = false;
    if (recomposeOverlaysForRepeat) {
        D3D11ScopedLock contextLock(instance.d3d11Mutex);  // see EncodeFrameD3D11
        populatedFromRepeatSource = PopulateD3D11FrameFromRepeatSource(d3d11Frame);
        if (!populatedFromRepeatSource) {
            if (!repeatOverlayRecomposeFallbackLogged) {
                DLL_Log("[VideoEncoder] Dynamic-overlay repeat recompose failed; falling back to cached frame");
                repeatOverlayRecomposeFallbackLogged = true;
            }
            av_frame_free(&d3d11Frame);
            if (!repeatFrameTexture) {
                return false;
            }
            d3d11Frame = allocateD3D11RepeatFrame();
            if (!d3d11Frame) {
                return false;
            }
        }
    }

    if (!populatedFromRepeatSource) {
        const int frameRet = ce::media::GetEncoderPoolFrame(d3d11FramesCtx, d3d11Frame);
        if (frameRet < 0 || !d3d11Frame->data[0]) {
            const HRESULT deviceReason = d3d11Device->GetDeviceRemovedReason();
            const auto log = diagnostics.allocationFailureLog.Observe(
                ce::log_meter::FieldKey(frameRet, deviceReason, cachedTransportGeneration), GetTickCount64());
            if (log) {
                DLL_Log("[VideoEncoder] RepeatLastFrame failed to allocate D3D11 HW frame: %d "
                        "deviceReason=0x%08X generation=%u%s", frameRet, static_cast<unsigned>(deviceReason),
                        cachedTransportGeneration, ce::log_meter::SuppressedNote(log.suppressed).c_str());
            }
            av_frame_free(&d3d11Frame);
            return false;
        }

        ID3D11Texture2D* repeatTarget = EncoderFrameTexture(d3d11Frame);
        if (!repeatTarget) {
            av_frame_free(&d3d11Frame);
            return false;
        }
        {
            D3D11ScopedLock lock(instance.d3d11Mutex);
            d3d11Context->CopyResource(repeatTarget, repeatFrameTexture);
        }
    }
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        gpuStageMonitor.EndStage(ce::media::gpu_stage::Path::Repeat, d3d11Context);
    }

    auto afterConvert = PerfTimer::now();
    if (!ApplyFrameColorMetadata(d3d11Frame, codecCtx, savedConfig.hdrNominalPeakNits)) {
        av_frame_free(&d3d11Frame);
        return false;
    }

    const int64_t targetPts = ComputeTargetVideoPts(timestamp, savedConfig.useVFR, savedConfig.fps, startPts,
                                                    lastAssignedVideoPts, useExplicitCfrTimeline);

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        av_frame_free(&d3d11Frame);
        return false;
    }

    int packetCount = 0;
    d3d11Frame->pts = targetPts;
    AVFrame* encoderInputFrame = PrepareEncoderInputFrame(d3d11Frame);
    // A recomposed repeat becomes the cache; copy it before NVENC takes it.
    RepeatFrameStageScope repeatFrameStage{this};
    if (populatedFromRepeatSource)
        StageRepeatFrameTexture(EncoderFrameTexture(d3d11Frame));
    else
        EndRepeatFrameStage();

    auto encodeStart = PerfTimer::now();
    const bool success = encoderInputFrame && SendFrameToEncoder(encoderInputFrame, ce::media::gpu_stage::Path::Repeat,
                                                                 "RepeatLastFrame", pkt, &packetCount);
    auto afterEncode = PerfTimer::now();
    if (encoderInputFrame != d3d11Frame) {
        av_frame_free(&encoderInputFrame);
    }

    if (!success) {
        av_packet_free(&pkt);
        av_frame_free(&d3d11Frame);
        return false;
    }

    stats.textureOpenMs = 0.0;
    stats.colorConvertMs = PerfTimer::elapsed_ms(beforeConvert, afterConvert);
    stats.encodeMs = PerfTimer::elapsed_ms(encodeStart, afterEncode);
    stats.totalMs = PerfTimer::elapsed_ms(frameStart, afterEncode);
    stats.packetsProduced = packetCount;

    lastEncodeTimeUs = static_cast<int64_t>(PerfTimer::elapsed_ms(beforeConvert, afterEncode) * 1000.0);
    lastFenceWaitUs = 0;

    diagnostics.frameAnalysis.lastFramePts = timestamp;
    lastAssignedVideoPts = d3d11Frame->pts;

    diagnostics.frameAnalysis.framesEncoded++;
    outputFrameCount++;
    // A frame copied from the composited cache carries that cache's older overlay.
    lastSubmittedRepeatOverlayState =
        populatedFromRepeatSource ? CurrentRepeatOverlayState() : ce::media::Av1RepeatOverlayState{};
    if (populatedFromRepeatSource) {
        overlayAwareRepeatRenderCount++;
        CacheRepeatFrameTexture(EncoderFrameTexture(d3d11Frame));
    } else {
        av1Repeats.NoteRepeatCacheHoldsLastSubmit();  // the encoder got exactly the cache
        if (freezeDynamicOverlaysForRepeat)
            ++dynamicOverlayRepeatState.frozenRepeats;
    }
    if (!DynamicOverlayRecompositionActive()) {
        InvalidateRepeatSourceFrameTexture();
        dynamicOverlayRepeatState.frozen = false;
        dynamicOverlayRepeatState.overloadConfirmFrames = 0;
        dynamicOverlayRepeatState.recoveryConfirmFrames = 0;
    }
    diagnostics.frameAnalysis.totalFenceWait += stats.fenceWaitMs;
    diagnostics.frameAnalysis.totalColorConvert += stats.colorConvertMs;
    diagnostics.frameAnalysis.totalEncode += stats.encodeMs;
    if (stats.totalMs > diagnostics.frameAnalysis.maxFrameTime) {
        diagnostics.frameAnalysis.maxFrameTime = stats.totalMs;
    }
    if (stats.totalMs > expectedFrameMs * 2.0) {
        diagnostics.frameAnalysis.slowFrameCount++;
    }

    av_packet_free(&pkt);
    av_frame_free(&d3d11Frame);
    return true;
}

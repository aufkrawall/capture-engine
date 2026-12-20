#include "media_main_encoder_session.h"

void MediaEncoderSession::RefreshCaptureContentDelay(bool screenGrab) {
    // A/V content delay: align video content with inherently-late loopback audio by biasing
    // WGC source-frame selection back by the loopback capture latency (= the slowest audio
    // source's latency, so faster sources can be equalized up to it). Audio samples and the
    // CFR PTS grid are untouched, so track length/start/end and zero-drift are preserved.
    // Video buffer self-builds/holds via the bounded "too new for slot" path. QPC ticks.
    maxAudioCaptureLatencyMs = 0.0f;
    for (const auto& audioSrc : config.audioSources) {
        if (audioSrc.captureLatencyMs > maxAudioCaptureLatencyMs) {
            maxAudioCaptureLatencyMs = audioSrc.captureLatencyMs;
        }
    }
    screenGrabLatencyReductionQpc = 0;
    if (screenGrab && maxAudioCaptureLatencyMs > 0.0f && config.screenGrabQueueCompensation) {
        // A screen-grab video timestamp is a composition/screen time: it already trails the application's
        // Present by the flip-queue latency, which the render->loopback probe knows nothing about. Moving
        // audio and video apart by the full probe latency then over-corrects (audio early by the queue
        // depth, measured 0-30 ms). Take the measured present-to-screen latency off the delay on BOTH sides:
        // here for the video delay, and through the media engine for the audio anchor it computes from the
        // per-source latency. Held for the session; without a hooked game's display timing the probe
        // latency stands.
        const double probeLatencyMs = static_cast<double>(maxAudioCaptureLatencyMs);
        ce::capture_policy::PresentToScreenLatency presentToScreen;
        DWORD captureTargetPid = 0;
        if (auto capture = MediaState().wgcCap.Read()) {
            HWND captureWindow = nullptr;
            capture->GetTargetIdentity(&captureWindow, nullptr);
            if (captureWindow)
                GetWindowThreadProcessId(captureWindow, &captureTargetPid);
        }
        if (MediaState().pSharedMem) {
            presentToScreen = ce::capture_policy::EstimatePresentToScreenLatency(
                MediaState().pSharedMem->displayTiming, captureTargetPid);
        }
        const double reductionMs =
            ce::capture_policy::ComputeScreenGrabLatencyReductionMs(probeLatencyMs, presentToScreen);
        if (reductionMs > 0.0 && qpcFreq.QuadPart > 0) {
            screenGrabLatencyReductionQpc = static_cast<int64_t>(
                std::llround(reductionMs / 1000.0 * static_cast<double>(qpcFreq.QuadPart)));
        }
        maxAudioCaptureLatencyMs = static_cast<float>(probeLatencyMs - reductionMs);
        LogInfo(
            "[AVSyncApply] screen_grab_queue_compensation: source=%s targetPid=%lu probeMs=%.3f presentToScreenMedianMs=%.3f "
            "min=%.3f max=%.3f samples=%u reductionMs=%.3f effectiveMs=%.3f",
            presentToScreen.valid ? "display_timing"
                                  : (MediaState().pSharedMem ? "display_timing_unavailable" : "no_hook"),
            captureTargetPid, probeLatencyMs, static_cast<double>(presentToScreen.medianUs) / 1000.0,
            static_cast<double>(presentToScreen.minUs) / 1000.0,
            static_cast<double>(presentToScreen.maxUs) / 1000.0, presentToScreen.samples, reductionMs,
            probeLatencyMs - reductionMs);
    }
    avContentDelayQpc =
        (maxAudioCaptureLatencyMs > 0.0f && qpcFreq.QuadPart > 0)
            ? static_cast<int64_t>(std::llround(static_cast<double>(maxAudioCaptureLatencyMs) / 1000.0 *
                                                static_cast<double>(qpcFreq.QuadPart)))
            : 0;
    avContentDelayActive = avContentDelayQpc > 0;
    injectCopyPipelineDelayQpc = 0;
    injectCopyPipelineDelayReason = "none";
    injectCopyLagTracker.ResetAll();
    // Smoothness FLOOR (WGC only): engage the active-delay jitter-absorbing playout even when there
    // is no audio-latency content delay. Configured = auto or explicit > 0; only meaningful for the
    // Screen-grab smoothness can arm without an A/V delay; the floor magnitude is resolved once
    // at the startup barrier from measured delivery jitter.
    wgcSmoothnessFloorConfigured = screenGrab && config.wgcSmoothnessBufferEnabled &&
                                              !config.video.useVFR &&
                                              (config.wgcSmoothnessFloorAuto || config.wgcSmoothnessFloorMs > 0);
    wgcSmoothnessDelayDesired =
        ce::capture_policy::WgcSmoothnessDelayDesired(avContentDelayActive, wgcSmoothnessFloorConfigured);
    // Inject delays content by retaining whole extra frames above its oldest-first reserve.
    injectContentDelayFrames =
        (avContentDelayActive && frameIntervalMs > 0.0)
            ? static_cast<size_t>(std::ceil(static_cast<double>(maxAudioCaptureLatencyMs) / frameIntervalMs))
            : 0;
    injectResidualEstimateMs = (injectContentDelayFrames > 0 && frameIntervalMs > 0.0)
                                                ? static_cast<double>(injectContentDelayFrames) * frameIntervalMs -
                                                      static_cast<double>(maxAudioCaptureLatencyMs)
                                                : 0.0;
    avContentDelayFrames =
        (avContentDelayActive && frameIntervalMs > 0.0) ? maxAudioCaptureLatencyMs / frameIntervalMs : 0.0;
    if (avContentDelayActive) {
        LogInfo(
            "[AVSyncApply] armed: maxAudioCaptureLatencyMs=%.3f delayUs=%lld method=%s injectDelayFrames=%zu "
            "videoDelayFrames=%.2f residualEstimateMs=%.3f confidence=%s reason=%s "
            "(delays video content to match late loopback audio; audio/PTS unchanged)",
            static_cast<double>(maxAudioCaptureLatencyMs),
            (long long)((avContentDelayQpc * 1000000) / qpcFreq.QuadPart),
            screenGrab ? "wgc-selection-bias" : "inject-buffer-reserve", injectContentDelayFrames,
            avContentDelayFrames, screenGrab ? 0.0 : injectResidualEstimateMs,
            config.avSyncConfidence.c_str(), config.avSyncReason.c_str());
        if (screenGrab) {
            LogInfo(
                "[AVSyncApply] wgc_cadence_policy: uniformCadence=%d (when active, WGC paces the content "
                "delay like the inject path: a delay-deep frame floor with unique frames advanced at the "
                "source input rate, so a VRR/under-delivering source keeps the realized delay stable and "
                "the source-limited repeats uniform instead of clustering into delay-slot holds)",
                config.wgcActiveDelayUniformCadence ? 1 : 0);
        }
    } else {
        LogWarn(
            "[AVSyncApply] inactive: maxAudioCaptureLatencyMs=%.3f delayUs=0 method=%s injectDelayFrames=0 "
            "residualEstimateMs=0.000 confidence=%s reason=%s",
            static_cast<double>(maxAudioCaptureLatencyMs),

            screenGrab ? "wgc-selection-bias" : "inject-buffer-reserve", config.avSyncConfidence.c_str(),
            config.avSyncReason.c_str());
    }

}

int64_t MediaEncoderSession::getInjectEffectiveContentDelayQpc() const {
    return std::max<int64_t>(0, avContentDelayQpc) + std::max<int64_t>(0, injectCopyPipelineDelayQpc);
}

void MediaEncoderSession::refreshInjectCopyPipelineDelayForStart(bool logLock) {
    if (useScreenGrab || config.video.useVFR || qpcFreq.QuadPart <= 0 || targetIntervalTicks <= 0) {
        injectCopyPipelineDelayQpc = 0;
        injectCopyPipelineDelayReason = "none";
        return;
    }

    bool finalOutputPath = injectDisplayTimingEngine.IsFinalOutputPathActive();
    if (!finalOutputPath) {
        for (const auto& queued : bufferedInjectFrames) {
            if ((queued.captureFlags & SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT) != 0) {
                finalOutputPath = true;
                break;
            }
        }
    }

    const size_t requiredReserve =
        ce::capture_policy::GetInjectReserveFrames(false, smoothedInjectFenceMs, frameIntervalMs);
    const size_t minimumRequired = requiredReserve + injectContentDelayFrames + 2;
    const size_t retentionCeiling = ce::capture_policy::GetInjectRetentionCeiling(
        minimumRequired, static_cast<size_t>(FRAME_RING_SIZE), static_cast<size_t>(SHARED_TEXTURE_SLOT_COUNT));
    const uint32_t headroomPermille = finalOutputPath
                                          ? ce::capture_policy::kFinalOutputCfrPublicationHeadroomPermille
                                          : ce::capture_policy::kInjectCfrPublicationHeadroomPermille;
    const int64_t publicationIntervalQpc = ce::capture_policy::GetInjectCfrSourcePublicationIntervalQpc(
        static_cast<uint32_t>(std::max(1, config.video.fps)), qpcFreq.QuadPart, headroomPermille);
    const int64_t sourceIntervalQpc =
        injectInputPredictor.IsCalibrated()
            ? std::max<int64_t>(1, static_cast<int64_t>(std::llround(injectInputPredictor.SmoothedIntervalQpc())))
            : targetIntervalTicks;

    ce::capture_policy::InjectCopyPipelineDelayInputs inputs;
    inputs.avContentDelayQpc = avContentDelayQpc;
    inputs.observedCopyWallLagQpc = injectCopyLagTracker.warmupMaxCopyWallQpc;
    inputs.observedVirtualLeadQpc = injectCopyLagTracker.warmupMaxVirtualLeadQpc;
    inputs.sourceIntervalQpc = sourceIntervalQpc;
    inputs.outputIntervalQpc = targetIntervalTicks;
    inputs.publicationIntervalQpc = publicationIntervalQpc;
    inputs.qpcFrequency = qpcFreq.QuadPart;
    inputs.retentionCeilingFrames = retentionCeiling;
    inputs.finalOutputPath = finalOutputPath;

    const auto decision = ce::capture_policy::ComputeInjectCopyPipelineDelay(inputs);
    injectCopyPipelineDelayQpc = decision.extraDelayQpc;
    injectCopyPipelineDelayReason = decision.reason;

    if (logLock) {
        LogInfo(
            "[AVSyncApply] inject_copy_pipeline_delay: avDelayUs=%lld pipelineDelayUs=%lld effectiveDelayUs=%lld "
            "maxSafeDelayUs=%lld observedCopyWallMaxUs=%lld observedCopyTsLagMaxUs=%lld "
            "observedVirtualLeadUs=%lld finalOutput=%d retentionCeiling=%zu reason=%s",
            static_cast<long long>(qpcToUs(std::max<int64_t>(0, avContentDelayQpc))),
            static_cast<long long>(qpcToUs(injectCopyPipelineDelayQpc)),
            static_cast<long long>(qpcToUs(decision.effectiveDelayQpc)),
            static_cast<long long>(qpcToUs(decision.maxSafeTotalDelayQpc)),
            static_cast<long long>(qpcToUs(injectCopyLagTracker.warmupMaxCopyWallQpc)),
            static_cast<long long>(qpcToUs(injectCopyLagTracker.warmupMaxCopyTimestampLagQpc)),
            static_cast<long long>(qpcToUs(injectCopyLagTracker.warmupMaxVirtualLeadQpc)),
            finalOutputPath ? 1 : 0, retentionCeiling, injectCopyPipelineDelayReason);
    }
}

void MediaEncoderSession::logInjectRepeatPressureWindow(uint32_t dupNoSource, uint32_t dupDeferred, uint32_t dupTimer,
                                                        uint32_t overloadFlags, uint32_t srcFpsX100Val,
                                                        double sustainableOutputFps) {
    static uint64_t s_lastInjectRepeatPressureInfoTick = 0;
    const uint32_t duplicateTicksThisWindow = cadenceCounters.liveTickDuplicateCount;
    const uint32_t deferredRepeatsThisWindow = dupDeferred - lastDuplicateReasonDeferred;
    const uint32_t sourceRepeatsThisWindow = dupNoSource - lastDuplicateReasonNoSource;
    const bool hardEncoderPressure =
        (overloadFlags & ce::capture_policy::kEncoderOverloadFlagEncoder) != 0 ||
        (overloadFlags & ce::capture_policy::kEncoderOverloadFlagMux) != 0 ||
        MediaState().isEncoderBottlenecked.load(std::memory_order_relaxed);
    const uint64_t nowTick = GetTickCount64();
    if ((duplicateTicksThisWindow > 0 || injectDeferredRequeuedThisWindow > 0 ||
         injectFreshCatchupThisWindow > 0 || injectLiveStaleTrimThisWindow > 0 ||
         injectTargetSupersededThisWindow > 0 || injectTargetHoldWithCandidateThisWindow > 0 ||
         injectCopyLagTracker.livePendingTailStarvedWindow > 0) &&
        (nowTick - s_lastInjectRepeatPressureInfoTick) >= 5000) {
        LogInfo(
            "[Inject CFR] Repeat pressure: hardEncoderOverload=%d dup=%u srcLimited=%u fenceDeferred=%u "
            "timer=%u freshCatchup=%u repeatCatchup=%u staleTrim=%u recovery=%d/%u requeued=%u "
            "droppedDeferred=%u targetSelect=%u targetSuperseded=%u targetHold=%u holdWithCandidate=%u "
            "targetResidualMax=%uus pendingCopyTail=%u/%zu pendingStarved=%u copyWallMax=%lldus "
            "copyTsLagMax=%lldus tickEmit=%u unique=%u sourceFps=%.2f enc=%.2fms service=%.2fms "
            "cycle=%.2fms sustain=%.1ffps overload=0x%X",
            hardEncoderPressure ? 1 : 0, duplicateTicksThisWindow, sourceRepeatsThisWindow,
            deferredRepeatsThisWindow, dupTimer - lastDuplicateReasonTimerRebase,
            injectFreshCatchupThisWindow, injectRepeatCatchupThisWindow, injectLiveStaleTrimThisWindow,
            injectCfrRecoveryActive ? 1 : 0, injectCfrRecoveryEpisodesThisWindow,
            injectDeferredRequeuedThisWindow, injectDeferredDroppedThisWindow, injectTargetSelectThisWindow,
            injectTargetSupersededThisWindow, injectTargetHoldThisWindow,
            injectTargetHoldWithCandidateThisWindow, injectTargetResidualMaxUs,
            injectPendingCopyTailTicksThisWindow, injectPendingCopyTailPeakThisWindow,
            injectCopyLagTracker.livePendingTailStarvedWindow,
            static_cast<long long>(qpcToUs(injectCopyLagTracker.liveWindowMaxCopyWallQpc)),
            static_cast<long long>(qpcToUs(injectCopyLagTracker.liveWindowMaxCopyTimestampLagQpc)),
            cadenceCounters.liveTickEmitCount, cadenceCounters.liveTickUniqueCount, srcFpsX100Val / 100.0,
            smoothedEncodeMs, smoothedInjectServiceMs, smoothedEncCycleMs, sustainableOutputFps,
            overloadFlags);
        s_lastInjectRepeatPressureInfoTick = nowTick;
    }
}

void MediaEncoderSession::ReleaseQueuedFrameTexture(QueuedFrame& queuedFrame) {

if (!queuedFrame.isInjectMode && queuedFrame.texture) {
    queuedFrame.texture->Release();
    queuedFrame.texture = nullptr;
}
if (!queuedFrame.isInjectMode) {
    queuedFrame.wgcPoolLease.Reset();
    queuedFrame.wgcPoolSlot = std::numeric_limits<uint32_t>::max();
    queuedFrame.wgcPoolGeneration = 0;
}

}

void MediaEncoderSession::DiscardQueuedFrame(QueuedFrame& queuedFrame) {

if (!queuedFrame.isInjectMode) {
    ReleaseQueuedFrameTexture(queuedFrame);
}
queuedFrame = QueuedFrame{};

}

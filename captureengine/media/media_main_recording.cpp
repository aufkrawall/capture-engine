#include "media_main_internal.h"

#include "common/capture/detached_live_state.h"
#include "common/capture/output_completion_notification.h"
#include "common/config/live_stream_config.h"

void StampAvSyncStatus(AppConfig& config, const char* confidence, const char* reason, float resolvedMs,
                              bool usedAudioProbe) {
    config.avSyncConfidence = confidence ? confidence : "low";
    config.avSyncReason = reason ? reason : "unknown";
    config.avSyncResolvedRenderLatencyMs = resolvedMs;
    config.avSyncUsedAudioProbe = usedAudioProbe;
}

// Apply the auto-detected render-endpoint latency to render-domain sources (system loopback + app
// process loopback only). No-op when autodetect is off, a manual override is configured, or no
// value has been measured. Microphones (Domain 2) are never touched here. Cheap and idempotent.
void ApplyAutoDetectedRenderLatencyToConfig(AppConfig& config) {
    int renderDomainSources = 0;
    int micDomainSources = 0;
    for (const auto& s : config.audioSources) {
        const bool renderDomain = s.sourceType == AudioConfig::SystemAudio || s.sourceType == AudioConfig::AppAudio;
        if (renderDomain) {
            ++renderDomainSources;
        } else if (s.sourceType == AudioConfig::Microphone) {
            ++micDomainSources;
        }
    }

    if (config.audioCaptureLatencyMs > 0.0f) {
        StampAvSyncStatus(config, "medium", "manual_config_override", config.audioCaptureLatencyMs, false);
        LogInfo(
            "[AVSyncAuto] passiveInputs renderSources=%d micSources=%d generalRenderLatencyMs=%.3f "
            "autodetect=%d probe=skipped chosenDelayMs=%.3f confidence=medium reason=manual_config_override",
            renderDomainSources, micDomainSources, static_cast<double>(config.audioCaptureLatencyMs),
            config.audioLatencyAutodetect ? 1 : 0, static_cast<double>(config.audioCaptureLatencyMs));
        return;
    }

    if (!config.audioLatencyAutodetect) {
        StampAvSyncStatus(config, "low", "autodetect_disabled", 0.0f, false);
        LogWarn(
            "[AVSyncAuto] passiveInputs renderSources=%d micSources=%d generalRenderLatencyMs=0.000 "
            "autodetect=0 probe=disabled chosenDelayMs=0.000 confidence=low reason=autodetect_disabled",
            renderDomainSources, micDomainSources);
        return;
    }

    if (MediaState().autoDetectedRenderLatencyMs <= 0.0) {
        StampAvSyncStatus(config, MediaState().avSyncConfidence.c_str(), MediaState().avSyncReason.c_str(), 0.0f, MediaState().avSyncUsedAudioProbe);
        LogWarn(
            "[AVSyncAuto] passiveInputs renderSources=%d micSources=%d generalRenderLatencyMs=0.000 "
            "autodetect=1 probe=%s chosenDelayMs=0.000 confidence=%s reason=%s",
            renderDomainSources, micDomainSources, MediaState().renderLatencyMeasureAttempted ? "unavailable" : "not_attempted",
            config.avSyncConfidence.c_str(), config.avSyncReason.c_str());
        return;
    }
    const float ms = static_cast<float>(MediaState().autoDetectedRenderLatencyMs);
    config.audioCaptureLatencyMs = ms;
    int applied = 0;
    for (auto& s : config.audioSources) {
        const bool renderDomain = s.sourceType == AudioConfig::SystemAudio || s.sourceType == AudioConfig::AppAudio;
        if (renderDomain && s.captureLatencyMs == 0.0f) {  // inherited auto default, no per-source override
            s.captureLatencyMs = ms;
            ++applied;
        }
    }
    StampAvSyncStatus(config, MediaState().avSyncConfidence.c_str(), MediaState().avSyncReason.c_str(), ms, MediaState().avSyncUsedAudioProbe);
    LogInfo(
        "[AVSyncAuto] passiveInputs renderSources=%d micSources=%d generalRenderLatencyMs=0.000 autodetect=1 "
        "probe=%s chosenDelayMs=%.3f appliedSources=%d confidence=%s reason=%s domain=render_endpoint",
        renderDomainSources, micDomainSources,
        config.avSyncUsedAudioProbe ? "audio_render_loopback" : "memory_cache_or_manual", static_cast<double>(ms),
        applied, config.avSyncConfidence.c_str(), config.avSyncReason.c_str());
}

void DeleteLegacyAudioLatencyCacheFileOnce(const std::string& cacheDir) {
    if (cacheDir.empty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(MediaState().legacyAudioLatencyCacheCleanupMutex);
        if (MediaState().legacyAudioLatencyCacheCleanupAttempted) {
            return;
        }
        MediaState().legacyAudioLatencyCacheCleanupAttempted = true;
    }

    std::string path = cacheDir;
    if (!path.empty() && path.back() != '\\' && path.back() != '/') {
        path += '\\';
    }
    path += "audio_latency_cache.ini";

    const DWORD attrs = GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return;
    }

    if (DeleteFileA(path.c_str())) {
        LogInfo("[AVSyncProbe] legacyDiskCache=deleted cacheMode=memory file=audio_latency_cache.ini");
    } else {
        LogInfo("[AVSyncProbe] legacyDiskCache=delete_failed cacheMode=memory file=audio_latency_cache.ini error=%lu",
                static_cast<unsigned long>(GetLastError()));
    }
}

// Perform the one-time product-safe audio-only render->loopback measurement. Call only when NOT
// recording. On a cache miss it may render a near-inaudible marker; it never opens a calibration
// window or emits a video stimulus. Safe to call repeatedly; it runs at most once per process and
// is a cheap memory cache hit otherwise.
void MeasureRenderLatencyOnce(const AppConfig& config, const std::string& cacheDir,
                              ce::av_sync::LatencyChannelBlock* latencyChannel) {
    DeleteLegacyAudioLatencyCacheFileOnce(cacheDir);
    if (MediaState().renderLatencyMeasureAttempted) {
        return;
    }
    if (config.audioCaptureLatencyMs > 0.0f) {
        MediaState().renderLatencyMeasureAttempted = true;  // disabled or manual override: never measure
        MediaState().autoDetectedRenderLatencyMs = -1.0;
        MediaState().avSyncConfidence = "medium";
        MediaState().avSyncReason = "manual_config_override";
        MediaState().avSyncUsedAudioProbe = false;
        LogInfo("[AVSyncAuto] probe=skipped confidence=medium reason=manual_config_override configuredDelayMs=%.3f",
                static_cast<double>(config.audioCaptureLatencyMs));
        return;
    }
    if (!config.audioLatencyAutodetect) {
        MediaState().renderLatencyMeasureAttempted = true;
        MediaState().autoDetectedRenderLatencyMs = -1.0;
        MediaState().avSyncConfidence = "low";
        MediaState().avSyncReason = "autodetect_disabled";
        MediaState().avSyncUsedAudioProbe = false;
        LogWarn("[AVSyncAuto] probe=disabled confidence=low reason=autodetect_disabled chosenDelayMs=0.000");
        return;
    }
    MediaState().renderLatencyMeasureAttempted = true;

    // Audio-only render->loopback probe (Start-anchor) - the default active auto-detect.
    double ms = 0.0;
    if (ce::mediaengine_api::MediaEngine_MeasureRenderEndpointLatency &&
        ce::mediaengine_api::MediaEngine_MeasureRenderEndpointLatency(cacheDir.c_str(), false, latencyChannel, &ms) &&
            ms > 0.0) {
        MediaState().autoDetectedRenderLatencyMs = ms;
        MediaState().avSyncConfidence = "high";
        MediaState().avSyncReason = "audio_probe_render_loopback";
        MediaState().avSyncUsedAudioProbe = true;
        LogInfo("[AVSyncAuto] probe=audio_render_loopback chosenDelayMs=%.3f confidence=high domain=render_endpoint",
                ms);
    } else {
        MediaState().autoDetectedRenderLatencyMs = -1.0;
        MediaState().avSyncConfidence = "low";
        MediaState().avSyncReason = "probe_unavailable_passive_insufficient";
        MediaState().avSyncUsedAudioProbe = false;
        LogWarn(
            "[AVSyncAuto] probe=unavailable chosenDelayMs=0.000 confidence=low "
            "reason=probe_unavailable_passive_insufficient");
    }
}

bool MediaAudioConfigEquals(const AudioConfig& lhs, const AudioConfig& rhs) {
    return lhs.enabled == rhs.enabled && lhs.device == rhs.device && lhs.processName == rhs.processName &&
           lhs.processId == rhs.processId && lhs.sourceType == rhs.sourceType && lhs.tracks == rhs.tracks &&
           lhs.codec == rhs.codec && lhs.bitrate == rhs.bitrate && lhs.sampleRate == rhs.sampleRate &&
           lhs.bitDepth == rhs.bitDepth && lhs.downmix == rhs.downmix && lhs.captureLatencyMs == rhs.captureLatencyMs &&
           lhs.processExclusions == rhs.processExclusions;
}

bool MediaScalingConfigEquals(const ScalingConfig& lhs, const ScalingConfig& rhs) {
    return lhs.enabled == rhs.enabled && lhs.outputResolution == rhs.outputResolution && lhs.quality == rhs.quality &&
           lhs.sharpness == rhs.sharpness && lhs.outputWidth == rhs.outputWidth && lhs.outputHeight == rhs.outputHeight;
}

bool MediaVideoConfigEquals(const VideoConfig& lhs, const VideoConfig& rhs) {
    return lhs.encoder == rhs.encoder && lhs.fps == rhs.fps && lhs.container == rhs.container &&
           lhs.outputDir == rhs.outputDir && lhs.activeProfile == rhs.activeProfile &&
           lhs.rateControl == rhs.rateControl && lhs.bitrate == rhs.bitrate &&
           lhs.maxBitrate == rhs.maxBitrate && lhs.bufferSize == rhs.bufferSize &&
           lhs.keyframeInterval == rhs.keyframeInterval &&
           lhs.preset == rhs.preset && lhs.tuning == rhs.tuning && lhs.multipass == rhs.multipass &&
           lhs.splitEncode == rhs.splitEncode && lhs.profile == rhs.profile && lhs.lookahead == rhs.lookahead &&
           lhs.spatialAq == rhs.spatialAq && lhs.temporalAq == rhs.temporalAq &&
           lhs.aqStrength == rhs.aqStrength && lhs.bFrames == rhs.bFrames && lhs.bRefMode == rhs.bRefMode &&
           lhs.customOptions == rhs.customOptions && lhs.captureCursor == rhs.captureCursor &&
           lhs.faceCamera == rhs.faceCamera && lhs.qp == rhs.qp && lhs.amfUsage == rhs.amfUsage &&
           lhs.amfPreset == rhs.amfPreset && lhs.amfQp == rhs.amfQp && lhs.amfAsyncDepth == rhs.amfAsyncDepth &&
           lhs.amfPreencode == rhs.amfPreencode && lhs.amfPreanalysis == rhs.amfPreanalysis &&
           lhs.amfLookahead == rhs.amfLookahead && lhs.amfSpatialAq == rhs.amfSpatialAq &&
           lhs.amfTemporalAq == rhs.amfTemporalAq && lhs.amfAqStrength == rhs.amfAqStrength &&
           lhs.amfHighMotionQualityBoost == rhs.amfHighMotionQualityBoost &&
           lhs.amfBRefMode == rhs.amfBRefMode && lhs.amfEnforceHrd == rhs.amfEnforceHrd &&
           lhs.amfFillerData == rhs.amfFillerData && lhs.qsvPreset == rhs.qsvPreset && lhs.qsvQp == rhs.qsvQp &&
           lhs.qsvAsyncDepth == rhs.qsvAsyncDepth && lhs.qsvLowPower == rhs.qsvLowPower &&
           lhs.qsvLookahead == rhs.qsvLookahead && lhs.qsvMbbRc == rhs.qsvMbbRc && lhs.qsvExtBrc == rhs.qsvExtBrc &&
           lhs.qsvAdaptiveI == rhs.qsvAdaptiveI && lhs.qsvAdaptiveB == rhs.qsvAdaptiveB &&
           lhs.qsvLowDelayBrc == rhs.qsvLowDelayBrc && lhs.qsvScenario == rhs.qsvScenario &&
           lhs.mfRateControl == rhs.mfRateControl && lhs.mfQuality == rhs.mfQuality &&
           lhs.mfScenario == rhs.mfScenario && lhs.mfHwEncoding == rhs.mfHwEncoding &&
           lhs.mfQualityVsSpeed == rhs.mfQualityVsSpeed && lhs.mfLowLatency == rhs.mfLowLatency &&
           lhs.gpuPriority == rhs.gpuPriority && lhs.bitDepth == rhs.bitDepth && lhs.colorSpace == rhs.colorSpace &&
           lhs.colorRange == rhs.colorRange && lhs.chromaSubsampling == rhs.chromaSubsampling &&
           lhs.hdrNominalPeakNits == rhs.hdrNominalPeakNits &&
           lhs.useVFR == rhs.useVFR && lhs.useVFR_AudioSync == rhs.useVFR_AudioSync &&
           lhs.replayBuffer == rhs.replayBuffer &&
           MediaScalingConfigEquals(lhs.scaling, rhs.scaling);

}

bool MediaEngineConfigEquals(const AppConfig& lhs, const AppConfig& rhs) {
    if (lhs.logLevel != rhs.logLevel || lhs.captureMethod != rhs.captureMethod ||
        lhs.captureMonitor != rhs.captureMonitor ||
        lhs.autoFullscreenPrefersDxgiDup != rhs.autoFullscreenPrefersDxgiDup ||
        lhs.wgcSkipSplitDeviceFlush != rhs.wgcSkipSplitDeviceFlush ||
        lhs.wgcSameDeviceCapture != rhs.wgcSameDeviceCapture ||
        lhs.wgcSmoothnessBufferEnabled != rhs.wgcSmoothnessBufferEnabled ||
        lhs.wgcSmoothnessBufferMaxMs != rhs.wgcSmoothnessBufferMaxMs ||
        lhs.wgcSmoothnessBufferVramBudgetMb != rhs.wgcSmoothnessBufferVramBudgetMb ||
        lhs.wgcRetainedYuv != rhs.wgcRetainedYuv || lhs.wgcRetainedPackedP010 != rhs.wgcRetainedPackedP010 ||
        lhs.wgcVideoMemoryReservation != rhs.wgcVideoMemoryReservation ||
        lhs.wgcAllowLossyBgra8Pool != rhs.wgcAllowLossyBgra8Pool || !MediaVideoConfigEquals(lhs.video, rhs.video) ||
        lhs.audioSources.size() != rhs.audioSources.size()) {
        return false;
    }

    for (size_t i = 0; i < lhs.audioSources.size(); ++i) {
        if (!MediaAudioConfigEquals(lhs.audioSources[i], rhs.audioSources[i])) {
            return false;
        }
    }

    return true;
}

bool IsExplicitTenBitVideo(const VideoConfig& video) {
    return _stricmp(video.bitDepth.c_str(), "10") == 0;
}

uint32_t GetInitialWgcCfrTargetFps(const VideoConfig& video) {
    if (video.useVFR || video.fps <= 0) {
        return 0;
    }

    return ce::capture_policy::GetWgcCfrProducerTargetFps(static_cast<uint32_t>(video.fps));
}

uint32_t SaturatingToUint32(uint64_t value) {
    return value > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(value);
}

void SetCapturePipelinePhase(CapturePipelinePhase phase) {
    if (auto publication = MediaState().pSharedMem.Publish(); publication) {
        publication->runtimeState.capturePhase.store(static_cast<uint32_t>(phase), std::memory_order_release);
    }
}

bool TryArmCapturePipelineWarmup() {
    auto publication = MediaState().pSharedMem.Publish();
    return !publication ||
           ce::recording_lifecycle::TryArmWarmup(publication->runtimeState.capturePhase, MediaState().recording);
}

bool TryCommitCapturePipelineLive() {
    auto publication = MediaState().pSharedMem.Publish();
    return !publication ||
           ce::recording_lifecycle::TryCommitLive(publication->runtimeState.capturePhase, MediaState().recording);
}

CapturePipelinePhase BeginCapturePipelineStop() {
    auto publication = MediaState().pSharedMem.Publish();
    if (!publication) {
        return CapturePipelinePhase::kCancelling;
    }
    const uint32_t liveFrames = publication->runtimeState.liveFramesEncoded.load(std::memory_order_acquire);
    return ce::recording_lifecycle::BeginStop(publication->runtimeState.capturePhase, liveFrames);
}

void ResetRuntimeDiagnostics(SharedMemoryLayout* sharedMem) {
    if (!sharedMem) {
        return;
    }

    auto& state = sharedMem->runtimeState;
    state.currentFPS.store(0.0, std::memory_order_relaxed);
    state.gameFPS.store(0.0, std::memory_order_relaxed);
    state.hostDroppedFrames.store(0, std::memory_order_relaxed);
    state.duplicateFrames.store(0, std::memory_order_relaxed);
    state.sessionBytes.store(0, std::memory_order_relaxed);
    state.lateFrames.store(0, std::memory_order_relaxed);
    state.encoderOverloadFlags.store(0, std::memory_order_relaxed);
    state.encoderSustainFpsX100.store(0, std::memory_order_relaxed);
    state.muxQueueBytes.store(0, std::memory_order_relaxed);
    state.muxQueuePackets.store(0, std::memory_order_relaxed);
    state.muxQueuePeakBytes.store(0, std::memory_order_relaxed);
    state.muxQueuePeakPackets.store(0, std::memory_order_relaxed);
    state.muxBackpressureCount.store(0, std::memory_order_relaxed);
    state.muxBackpressureWaitUs.store(0, std::memory_order_relaxed);
    state.muxBackpressureMaxWaitUs.store(0, std::memory_order_relaxed);
    state.capturePhase.store(static_cast<uint32_t>(CapturePipelinePhase::kIdle), std::memory_order_release);
    state.sourceFramesReceived.store(0, std::memory_order_relaxed);
    state.framesQueued.store(0, std::memory_order_relaxed);
    state.framesEncoded.store(0, std::memory_order_relaxed);
    state.liveFramesEncoded.store(0, std::memory_order_relaxed);
    state.drainFramesEncoded.store(0, std::memory_order_relaxed);
    state.invalidFrameMetadata.store(0, std::memory_order_relaxed);
    state.invalidSharedHandles.store(0, std::memory_order_relaxed);
    state.injectPacingDrops.store(0, std::memory_order_relaxed);
    state.injectCadenceDrops.store(0, std::memory_order_relaxed);
    state.injectTrimmedFrames.store(0, std::memory_order_relaxed);
    state.injectProducerCaptureLockDrops.store(0, std::memory_order_relaxed);
    state.injectProducerCpuLeaseBusyDrops.store(0, std::memory_order_relaxed);
    state.injectProducerGpuBusyDrops.store(0, std::memory_order_relaxed);
    state.injectProducerMetadataFullDrops.store(0, std::memory_order_relaxed);
    state.injectFrameReadySignals.store(0, std::memory_order_relaxed);
    state.injectPublicationToIngestAvgUs.store(0, std::memory_order_relaxed);
    state.injectPublicationToIngestMaxUs.store(0, std::memory_order_relaxed);
    state.encoderTimerWakeLateAvgUs.store(0, std::memory_order_relaxed);
    state.encoderTimerWakeLateMaxUs.store(0, std::memory_order_relaxed);
    state.deferredFrames.store(0, std::memory_order_relaxed);
    state.repeatedDeferredFrames.store(0, std::memory_order_relaxed);
    state.consecutiveDeferredFrames.store(0, std::memory_order_relaxed);
    state.maxConsecutiveDeferredFrames.store(0, std::memory_order_relaxed);
    state.duplicateFramesNoSource.store(0, std::memory_order_relaxed);
    state.duplicateFramesDeferred.store(0, std::memory_order_relaxed);
    state.duplicateFramesTimerRebase.store(0, std::memory_order_relaxed);
    state.duplicateFramesDrain.store(0, std::memory_order_relaxed);
    state.consecutiveDuplicateFrames.store(0, std::memory_order_relaxed);
    state.maxConsecutiveDuplicateFrames.store(0, std::memory_order_relaxed);
    state.frameIndexRegressions.store(0, std::memory_order_relaxed);
    state.textureReuseAnomalies.store(0, std::memory_order_relaxed);
    state.sourceTimestampRegressions.store(0, std::memory_order_relaxed);
    state.sourceTimestampStalls.store(0, std::memory_order_relaxed);
    state.timerRebases.store(0, std::memory_order_relaxed);
    state.bufferedInjectDepthPeak.store(0, std::memory_order_relaxed);
    state.encoderQueuePeakDepth.store(0, std::memory_order_relaxed);
    state.packetDurationClamps.store(0, std::memory_order_relaxed);
    state.negativePtsCount.store(0, std::memory_order_relaxed);
    state.nonMonotonicPtsCount.store(0, std::memory_order_relaxed);
    state.frameAgeAvgUs.store(0, std::memory_order_relaxed);
    state.frameAgeMaxUs.store(0, std::memory_order_relaxed);
    state.selectionErrorAvgUs.store(0, std::memory_order_relaxed);
    state.selectionErrorMaxUs.store(0, std::memory_order_relaxed);
    state.selectionErrorSignedAvgUs.store(0, std::memory_order_relaxed);
    state.selectionEarlyMaxUs.store(0, std::memory_order_relaxed);
    state.selectionLateMaxUs.store(0, std::memory_order_relaxed);
    state.wgcSelectionErrorAvgUs.store(0, std::memory_order_relaxed);
    state.wgcSelectionErrorMaxUs.store(0, std::memory_order_relaxed);
    state.wgcSelectionErrorSignedAvgUs.store(0, std::memory_order_relaxed);
    state.wgcSelectionEarlyMaxUs.store(0, std::memory_order_relaxed);
    state.wgcSelectionLateMaxUs.store(0, std::memory_order_relaxed);
    state.oldestBufferedFrameAgeUs.store(0, std::memory_order_relaxed);
    state.wgcSourceFrameIntervalAvgUs.store(0, std::memory_order_relaxed);
    state.wgcSourceFrameJitterAvgUs.store(0, std::memory_order_relaxed);
    state.wgcSourceFrameJitterMaxUs.store(0, std::memory_order_relaxed);
    state.wgcSourceToCopyLatencyAvgUs.store(0, std::memory_order_relaxed);
    state.wgcSourceToCopyLatencyMaxUs.store(0, std::memory_order_relaxed);
    state.wgcTargetFps.store(0, std::memory_order_relaxed);
    state.wgcDeliveredFramesPerSec.store(0, std::memory_order_relaxed);
    state.wgcDeliveredMin250Fps.store(0, std::memory_order_relaxed);
    state.wgcDeliveredMin500Fps.store(0, std::memory_order_relaxed);
    state.wgcInputMin250Fps.store(0, std::memory_order_relaxed);
    state.wgcInputMin500Fps.store(0, std::memory_order_relaxed);
    state.wgcQueueEmptyTickPermille.store(0, std::memory_order_relaxed);
    state.wgcBufferedAtTickAvgPermille.store(0, std::memory_order_relaxed);
    state.wgcBufferedAtTickMin.store(0, std::memory_order_relaxed);
    state.wgcStarvedTickCount.store(0, std::memory_order_relaxed);
    state.wgcSingleFrameTickCount.store(0, std::memory_order_relaxed);
    state.wgcCaptureHealthFlags.store(0, std::memory_order_relaxed);
    state.wgcCaptureHealthFps.store(0, std::memory_order_relaxed);
    state.encoderBottlenecked.store(0, std::memory_order_relaxed);
    state.recordingTimelineDebtMs.store(0, std::memory_order_relaxed);
    state.recordingPeakTimelineDebtMs.store(0, std::memory_order_relaxed);
    state.recordingHealthFlags.store(0, std::memory_order_release);
}

void ResetRecordingHealthPublication() {
    MediaState().recordingTimelineDebtMs.store(0, std::memory_order_relaxed);
    MediaState().recordingPeakTimelineDebtMs.store(0, std::memory_order_relaxed);
    MediaState().recordingCapacityAttributedDebtMs.store(0, std::memory_order_relaxed);
    MediaState().recordingHealthFlags.store(0, std::memory_order_release);
    if (MediaState().pSharedMem) {
        MediaState().pSharedMem->runtimeState.recordingTimelineDebtMs.store(0, std::memory_order_relaxed);
        MediaState().pSharedMem->runtimeState.recordingPeakTimelineDebtMs.store(0, std::memory_order_relaxed);
        MediaState().pSharedMem->runtimeState.recordingHealthFlags.store(0, std::memory_order_release);
    }
}

void PublishRecordingHealth(const ce::capture_policy::RecordingHealthState& health) {
    MediaState().recordingTimelineDebtMs.store(health.currentDebtMs, std::memory_order_relaxed);
    MediaState().recordingPeakTimelineDebtMs.store(health.peakDebtMs, std::memory_order_relaxed);
    MediaState().recordingCapacityAttributedDebtMs.store(health.capacityAttributedDebtMs, std::memory_order_relaxed);
    MediaState().recordingHealthFlags.store(health.flags, std::memory_order_release);
    if (auto publication = MediaState().pSharedMem.Publish(); publication) {
        publication->runtimeState.recordingTimelineDebtMs.store(health.currentDebtMs, std::memory_order_relaxed);
        publication->runtimeState.recordingPeakTimelineDebtMs.store(health.peakDebtMs, std::memory_order_relaxed);
        publication->runtimeState.recordingHealthFlags.store(health.flags, std::memory_order_release);
    }
}

namespace {

// UTF-8 path of the output the media engine published at the last stop; empty when it published none.
std::string QueryPublishedOutputPath() {
    if (!ce::mediaengine_api::MediaEngine_GetLastOutputPath)
        return {};
    const uint32_t length = ce::mediaengine_api::MediaEngine_GetLastOutputPath(MediaState().engine, nullptr, 0);
    if (length == 0)
        return {};
    std::string path(length, '\0');
    if (ce::mediaengine_api::MediaEngine_GetLastOutputPath(MediaState().engine, path.data(), length + 1) != length)
        return {};
    return path;
}

// Builds this finalization's result, keeps it for the exit code and stores it in the spawner's slot.
// Nothing here depends on the log level: with logging off there is no manifest, and the spawner still
// learns the outcome and the output path.
ce::media_result::Result PublishFinalizationResult(const ce::media_result::FinalizationInputs& inputs) {
    ce::media_result::Result result =
        ce::media_result::BuildResult(inputs, MediaState().lastFinalization.finalizationCount);
    const char* slotState = "absent";
    if (MediaState().resultSlot) {
        slotState = ce::media_result::PublishResult(*MediaState().resultSlot, result) ? "published" : "path_omitted";
    }
    MediaState().lastFinalization = result;
    LogInfo("[MediaResult] finalization=%u result=%s flags=0x%X files=%zu slot=%s exitCode=0x%08X",
            result.finalizationCount, ce::media_result::StatusName(result.status), result.flags, result.paths.size(),
            slotState, ce::media_result::EncodeExitCode(result.status, result.flags));
    return result;
}

}  // namespace

void CompleteRecordingFinalization(bool canceled, bool outputSaved) {
    const bool liveStream = MediaState().liveStreamRecording.exchange(false, std::memory_order_acq_rel);
    // A replay buffer session publishes no full recording by design, so its stop is a clean end: nothing was
    // supposed to be saved, which is neither a failure nor a canceled recording. Publishing no finalization at
    // all is what says so - the result slot keeps its "never published" count and the child exits with 0
    // (EncodeExitCode(Status::kNone)), exactly like a loop that ended without a recording. The clips the user
    // asked for are published asynchronously by the replay saver and carry their own notifications.
    if (MediaState().replayBuffer.exchange(false, std::memory_order_acq_rel)) {
        MediaState().lastFinalization = ce::media_result::Result{};
        // A replay buffer stop publishes no completion of its own, but a stop caller may already have announced
        // "Finalizing recording..." (60 s expiry, runtime/core/recording_owner.cpp). Clear exactly that notice so
        // neither overlay can sit on it; a clip-save result or a live indicator is left untouched. Both stop paths
        // detach this session first, so the controller's notice lives in the live layout (as the completion notice
        // further down does) and this session's route is only the fallback.
        auto clearFinalizing = [](CaptureState& overlay) {
            if (overlay.notificationType.load(std::memory_order_acquire) !=
                static_cast<uint32_t>(OverlayNotificationType::RecordingFinalizing))
                return;
            overlay.notificationType.store(static_cast<uint32_t>(OverlayNotificationType::None),
                                           std::memory_order_release);
            overlay.notificationExpiry.store(0, std::memory_order_release);
        };
        if (SharedMemoryLayout* live = MediaState().liveSharedMem) {
            clearFinalizing(live->runtimeState);
        } else if (auto publication = MediaState().pSharedMem.Publish(); publication) {
            clearFinalizing(publication->runtimeState);
        }
        LogInfo(
            "[RECORDING FINALIZATION] mode=replay status=%s result=none finalizationComplete=1 outputSaved=0 "
            "settingsChanged=0 (no recording file is published by a replay buffer stop)",
            ce::media_result::StatusName(ce::media_result::Status::kNone));
        return;
    }
    uint32_t healthFlags = MediaState().recordingHealthFlags.load(std::memory_order_acquire);
    // Output loss found at finalization never passes through the capacity-health
    // classifier: mux-level video loss (write failures, dropped packets or
    // metadata, incomplete CFR coverage) and audio that never reached the file.
    // Fold each into its own degraded bit so the manifest and the completion
    // notification cannot claim a clean save over a file with holes in it, and
    // name the track that actually lost content.
    if (ce::mediaengine_api::MediaEngine_GetLastOutputDegradedFlags) {
        healthFlags |=
            ce::mediaengine_api::MediaEngine_GetLastOutputDegradedFlags(MediaState().engine) &
            ce::capture_policy::kRecordingHealthDegradedMask;
    }
    const uint32_t currentDebtMs = MediaState().recordingTimelineDebtMs.load(std::memory_order_relaxed);
    const uint32_t peakDebtMs = MediaState().recordingPeakTimelineDebtMs.load(std::memory_order_relaxed);
    const uint32_t capacityAttributedDebtMs =
        MediaState().recordingCapacityAttributedDebtMs.load(std::memory_order_relaxed);
    const char* healthStatus = ce::capture_policy::GetRecordingHealthStatus(healthFlags);
    const char* healthCause = ce::capture_policy::GetRecordingHealthCause(healthFlags);
    const char* degradedScope = ce::capture_policy::GetRecordingDegradedScope(healthFlags);
    const bool videoDegraded = ce::capture_policy::HasRecordingHealthFlag(
        healthFlags, ce::capture_policy::kRecordingHealthFlagVideoDegraded);
    const bool audioDegraded = ce::capture_policy::HasRecordingHealthFlag(
        healthFlags, ce::capture_policy::kRecordingHealthFlagAudioDegraded);
    ce::media_result::FinalizationInputs finalizationInputs;
    finalizationInputs.canceled = canceled;
    finalizationInputs.outputSaved = outputSaved;
    finalizationInputs.liveStream = liveStream;
    finalizationInputs.videoDegraded = videoDegraded;
    finalizationInputs.audioDegraded = audioDegraded;
    if (outputSaved && !liveStream)
        finalizationInputs.outputPath = QueryPublishedOutputPath();
    const ce::media_result::Result finalization = PublishFinalizationResult(finalizationInputs);
    LogInfo(
        "[RECORDING FINALIZATION] mode=%s status=%s health=%s cause=%s degraded=%s flags=0x%X currentDebtMs=%u "
        "peakDebtMs=%u capacityDebtMs=%u outputSaved=%d finalizationComplete=1 settingsChanged=0",
        liveStream ? "stream" : "recording",
        canceled ? "canceled" : (outputSaved ? "media_finalized" : "failed"), healthStatus, healthCause,
        degradedScope, healthFlags, currentDebtMs, peakDebtMs, capacityAttributedDebtMs, outputSaved ? 1 : 0);
    FinalizeRecordingManifest(MediaState().recordingManifestLogPath, MediaState().recordingId, canceled, outputSaved,
                              healthStatus, healthCause, degradedScope, healthFlags, currentDebtMs, peakDebtMs,
                              capacityAttributedDebtMs, finalization);

    // The completion notification is an event for whoever shows the overlay, also after this session detached: it
    // goes to the live layout, and only while no newer recording is active there.
    if (!MediaState().liveSharedMem) {
        return;
    }
    auto& state = MediaState().liveSharedMem->runtimeState;
    const bool newerRecordingActive = state.captureRequested.load(std::memory_order_acquire) ||
                                      state.isRecording.load(std::memory_order_acquire) ||
                                      state.GetRecordingStartIntent() != RecordingStartIntent::Idle;
    if (newerRecordingActive) {
        LogInfo("[RECORDING FINALIZATION] Completion notification suppressed because a newer recording is active");
        return;
    }

    const bool degraded = videoDegraded || audioDegraded;
    const auto startFailure = static_cast<RecordingFailureCode>(
        MediaState().recordingStartFailureCode.load(std::memory_order_acquire));
    const OverlayNotificationType notification =
        (!canceled && !outputSaved && startFailure != RecordingFailureCode::None)
            ? ce::output_completion::SelectStartFailureNotification(startFailure, liveStream)
            : ce::live_stream::SelectOutputCompletionNotification(liveStream, canceled, outputSaved, videoDegraded,
                                                                  audioDegraded);
    state.notificationType.store(static_cast<uint32_t>(notification), std::memory_order_release);
    state.notificationExpiry.store(GetTickCount64() + ((degraded || !outputSaved) ? 7000ULL : 3000ULL),
                                   std::memory_order_release);
}

// A stop that arrives before StartRecording ever ran (for example during AVSyncProbe/init, or the
// controller's cleanup stop after PublishRecordingStartFailure). Both overlays and the manifest
// still receive a terminal result instead of sitting on "Finalizing recording...".
void CompleteAbortedRecordingStart(const char* reason) {
    if (MediaState().recordingEverStarted.load(std::memory_order_acquire))
        return;
    if (MediaState().recordingStartFailureCode.load(std::memory_order_acquire) != 0) {
        LogWarn("[RecordingLifecycle] Stop finalized after start failure (%s); preserving failure result",
                reason ? reason : "unspecified");
        CompleteRecordingFinalization(false /*canceled*/, false /*outputSaved*/);
        return;
    }
    LogWarn("[RecordingLifecycle] Stop accepted before the recording ever started (%s); nothing was captured",
            reason ? reason : "unspecified");
    CompleteRecordingFinalization(true /*canceled*/, false /*outputSaved*/);
}

namespace {

// Replay buffer live state is media-owned and per session: it never survives a detach or a stop, so the
// overlay never shows a stale clip length or a ring that no session feeds any more.
void ClearReplayBufferLiveState(SharedMemoryLayout* sharedMem, const char* reason) {
    if (!sharedMem)
        return;
    auto& state = sharedMem->runtimeState;
    const bool wasActive = state.HasRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive);
    state.SetRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive, false);
    state.replayBufferedMs.store(0, std::memory_order_release);
    state.sessionBytes.store(0, std::memory_order_release);
    state.replayBufferTrimmedByCap.store(false, std::memory_order_release);
    if (wasActive)
        LogInfo("[ReplayBuffer] Cleared live replay state (%s)", reason ? reason : "unspecified");
}

}  // namespace

void DetachFromSharedLiveState(const char* reason) {
    SharedMemoryLayout* const live = MediaState().liveSharedMem;
    if (!live || MediaState().detachedSharedMem) {
        return;
    }
    // The frame ring is the hook's channel to whichever session consumes it, not state a copy can carry: the ingest
    // thread advances its cursor there, so a retarget under a running ingest split one consumer across two rings. Its
    // catch-up then walked 2^32 cursor positions against the copy's empty ring, and the live ring kept an ingest cursor
    // behind its read cursor, which every later recording start rejected as corrupt (HotS 20261027_235200). A session
    // that consumed the ring stops and hands it over with nothing unread before it detaches; the slots its drain still
    // reads keep completing there through InjectFrameRingLeaseState.
    if (MediaState().injectCaptureThread.joinable()) {
        StopInjectCapturePipeline();
        ResetInjectFrameRingToLatest("detach from the shared live state");
    }
    const FrameRingBuffer& ring = live->frameRing;
    auto detached = std::make_unique<SharedMemoryLayout>();
    SharedMemoryLayout* const view = detached.get();
    // Snapshot and route commit share the publication barriers across both layers.
    // The stopped session retains both mappings until all of its workers join.
    MediaState().pSharedMem.Detach(*live, *view, [](const SharedMemoryLayout& source, SharedMemoryLayout& target) {
        const auto engine = MediaState().engine;
        if (ce::mediaengine_api::MediaEngine_DetachSharedMem && engine &&
            ce::mediaengine_api::MediaEngine_DetachSharedMem(engine, &source, &target)) {
            return;
        }
        ce::detached_live_state::CopyForDetachedSession(source, target);
        if (ce::mediaengine_api::MediaEngine_SetSharedMem && engine)
            ce::mediaengine_api::MediaEngine_SetSharedMem(engine, &target, MediaState().pShmem);
    });
    MediaState().detachedSharedMem = std::move(detached);

    // A worker may have reached live while the owner was handing over ingest.
    // Both publication routes are now private, so this is the final visible state.
    live->runtimeState.isRecording.store(false, std::memory_order_release);
    live->runtimeState.recordingStartTime.store(0, std::memory_order_release);
    live->runtimeState.audioOnly.store(false, std::memory_order_release);
    ClearReplayBufferLiveState(live, reason);
    SignalStatusOverlaySync();
    // The hook drops its imports of this session's encoder textures now, not after the drain: a newer recording
    // publishes its own. The drain keeps encoding from them through the copied handshake.
    live->useEncoderTextures.store(false, std::memory_order_release);
    live->encoderTextures.ready.store(false, std::memory_order_release);
    live->encoderTextures.kmtReady.store(false, std::memory_order_release);
    LogInfo("[RecordingLifecycle] Detached from the shared live state (%s): phase=%s liveFrames=%u textures=%d "
            "ring(ingest=%u read=%u write=%u); later writes of this session stay private",
            reason ? reason : "unspecified",
            CapturePipelinePhaseToString(view->runtimeState.capturePhase.load(std::memory_order_acquire)),
            view->runtimeState.liveFramesEncoded.load(std::memory_order_acquire),
            view->encoderTextures.ready.load(std::memory_order_acquire) ? 1 : 0,
            ring.ingestIndex.load(std::memory_order_acquire), ring.readIndex.load(std::memory_order_acquire),
            ring.writeIndex.load(std::memory_order_acquire));
}

void ReleaseSharedLiveRecordingState(const char* reason) {
    SetInjectVideoCaptureRequestedState(false, reason);
    SetCaptureRequestedState(false);
    SetRecordingVisibleState(false);
    ClearReplayBufferLiveState(MediaState().pSharedMem.get(), reason);
    PublishMediaScreenGrabTarget(0, nullptr, false, reason);
}

bool IsActiveScreenGrab() {
    return MediaState().useScreenGrab.load(std::memory_order_acquire);
}

void SetActiveScreenGrab(bool enabled) {
    MediaState().useScreenGrab.store(enabled, std::memory_order_release);
    if (ce::mediaengine_api::MediaEngine_SetActiveScreenGrab) {
        ce::mediaengine_api::MediaEngine_SetActiveScreenGrab(MediaState().engine, enabled);
    }
}

bool IsPreferredScreenGrab() {
    return MediaState().preferScreenGrab.load(std::memory_order_acquire);
}

void SetPreferredScreenGrab(bool enabled) {
    MediaState().preferScreenGrab.store(enabled, std::memory_order_release);
}

void SetCaptureRequestedState(bool enabled) {
    if (!MediaState().pSharedMem) {
        return;
    }

    MediaState().pSharedMem->runtimeState.captureRequested.store(enabled, std::memory_order_release);
}

void SetInjectVideoCaptureRequestedState(bool enabled, const char* reason) {
    if (!MediaState().pSharedMem) {
        return;
    }

    const bool previous = MediaState().pSharedMem->runtimeState.HasRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested);
    MediaState().pSharedMem->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested, enabled);
    if (previous != enabled) {
        LogInfo("[Media] Inject video publication %s (%s)", enabled ? "enabled" : "disabled",
                reason ? reason : "unspecified");
    }
}

// The media half of the recording-status overlay protocol lives in
// captureengine/media/status_overlay_sync.h; these thin wrappers keep the shared-memory
// null-check with the rest of the publication helpers.
void SignalStatusOverlaySync() {
    ce::status_overlay::SignalSync();
}

void RequestStatusOverlayDarkForCapture(const char* reason) {
    if (!MediaState().pSharedMem) {
        return;
    }
    ce::status_overlay::RequestDarkForCapture(MediaState().pSharedMem->runtimeState, reason);
}

void ReleaseStatusOverlayDarkForCapture(const char* reason) {
    if (!MediaState().pSharedMem) {
        return;
    }
    ce::status_overlay::ReleaseDarkForCapture(MediaState().pSharedMem->runtimeState, reason);
}

void SetRecordingVisibleState(bool enabled) {
    if (enabled) {
        if (auto publication = MediaState().pSharedMem.Publish(); publication) {
            const bool wasVisible = publication->runtimeState.isRecording.exchange(true, std::memory_order_acq_rel);
            if (!wasVisible) {
                // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
                publication->runtimeState.recordingStartTime.store(GetTickCount64(), std::memory_order_release);
            }
            // Propagate audio-only flag so overlay can show AUDIO vs REC
            publication->runtimeState.audioOnly.store(MediaState().audioOnly, std::memory_order_release);
            // Replay buffering is a distinct live mode: the overlay shows the buffered window instead of REC.
            publication->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive,
                                                     MediaState().replayBuffer.load(std::memory_order_acquire));
            publication->runtimeState.SetRecordingStartIntent(RecordingStartIntent::Idle);
        }
        ReleaseStatusOverlayDarkForCapture("recording live");
    } else {
        if (auto publication = MediaState().pSharedMem.Publish(); publication) {
            publication->runtimeState.isRecording.store(false, std::memory_order_release);
            publication->runtimeState.recordingStartTime.store(0, std::memory_order_release);
            publication->runtimeState.audioOnly.store(false, std::memory_order_release);
            publication->runtimeState.SetRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive, false);
            publication->runtimeState.replayBufferedMs.store(0, std::memory_order_release);
            publication->runtimeState.sessionBytes.store(0, std::memory_order_release);
            publication->runtimeState.replayBufferTrimmedByCap.store(false, std::memory_order_release);
        }
        ReleaseStatusOverlayDarkForCapture("recording not live");
    }
    // Publish the resolved status before waking the overlay so it renders the final state.
    SignalStatusOverlaySync();
}

void PublishRecordingStartFailure(RecordingFailureCode failureCode, const char* reason) {
    const bool liveStream = MediaState().liveStreamRecording.load(std::memory_order_acquire);
    MediaState().recordingStartFailureCode.store(static_cast<uint32_t>(failureCode), std::memory_order_release);
    if (MediaState().pSharedMem) {
        ReleaseStatusOverlayDarkForCapture("recording start failure");
        MediaState().pSharedMem->runtimeState.SetRecordingStartIntent(RecordingStartIntent::Idle);
        MediaState().pSharedMem->runtimeState.isRecording.store(false, std::memory_order_release);
        MediaState().pSharedMem->runtimeState.recordingStartTime.store(0, std::memory_order_release);
        StoreRelease(MediaState().pSharedMem->runtimeState.recordingFailureCode, static_cast<uint32_t>(failureCode));
        const OverlayNotificationType notification =
            ce::output_completion::SelectStartFailureNotification(failureCode, liveStream);
        MediaState().pSharedMem->runtimeState.notificationType.store(static_cast<uint32_t>(notification),
                                                                     std::memory_order_release);
        MediaState().pSharedMem->runtimeState.notificationExpiry.store(GetTickCount64() + 7000ULL, std::memory_order_release);
        SignalStatusOverlaySync();
    }
    LogError("[Media] %s start failed: %s (code=%u)", liveStream ? "Stream" : "Recording",
             reason ? reason : "unspecified",
             static_cast<uint32_t>(failureCode));
}

bool JoinThreadWithTimeout(std::thread& thread, DWORD timeoutMs, const char* threadName) {
    if (!thread.joinable()) {
        return true;
    }

    HANDLE threadHandle = ce::Win32ThreadHandle(thread);
    DWORD waitResult = WaitForSingleObject(threadHandle, timeoutMs);
    if (waitResult == WAIT_OBJECT_0) {
        thread.join();
        return true;
    }

    if (waitResult == WAIT_TIMEOUT) {
        LogWarn(
            "[Media] Timeout waiting for %s thread (%lu ms); preserving ownership and continuing to wait because "
            "cleanup while the worker is live would race released capture/encoder resources",
            threadName, static_cast<unsigned long>(timeoutMs));
    } else {
        LogWarn(
            "[Media] WaitForSingleObject failed for %s thread (error=%lu); preserving ownership and joining "
            "synchronously",
            threadName, GetLastError());
    }

    thread.join();
    LogInfo("[Media] %s thread eventually joined after the bounded wait", threadName);
    return true;
}

void MediaLogCallback(const char* msg) {
    LogInfo("[Media] %s", msg);
}

// Gates the DLL's log lines of this session's pipeline. The process-wide callback (MediaEngine_SetLogCallback) catches
// the lines no pipeline owns, so only a process that owns itself sets it (DR-40, DR-42).
void ApplyMediaEngineLogging(bool enabled) {
    MediaState().engineLogEnabled.store(enabled, std::memory_order_release);
    if (MediaState().ownsProcess)
        ce::mediaengine_api::MediaEngine_SetLogCallback(enabled ? MediaLogCallback : nullptr);
}

// The log route of a media pipeline (MediaEngineCreateDesc): its lines go to the session's sink, gated as above.
void MediaEngineSessionLog(void* context, const char* msg) {
    auto* session = static_cast<MediaSessionState*>(context);
    if (!session->engineLogEnabled.load(std::memory_order_acquire))
        return;
    ce::log::SinkScope sink(session->logSink);
    LogInfo("[Media] %s", msg);
}

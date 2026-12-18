#include "mediaengine_audio_state.h"

// Brings every source of a track up to the pull's length and mixes it in.
//
// A sample's place on the timeline is fixed when it enters the ring: the audio loop puts every packet where it was
// captured and bends the device clock's drift out there (audio_sync/placement_drift_policy.h). How much waits in the ring
// only says how far the picture trails the capture. So nothing here may change a source's speed or drop what waits: that
// moved sound ahead of the picture, for good, by exactly the amount "drained".

bool MediaEngine::PullTrackEncodeSources(AudioPullState& s, int track, const std::vector<size_t>& srcIndices) {
    for (const size_t srcIdx : srcIndices) {
        auto& src = audioSources[srcIdx];
        src.fadeInAppliedThisPull = false;
        s.isAppAudioSource = src.sourceType == AudioConfig::AppAudio;
        s.optionalUnstarted = ce::audio::IsOptionalUnstartedAppAudioSource(
            s.isAppAudioSource, src.timelineValid, src.sawSyncPendingPackets, src.bootstrapComplete);
        s.appCaptureRouteEnded = s.isAppAudioSource && src.appCaptureRouteEnded &&
                                 src.appCaptureRouteEnded->load(std::memory_order_acquire);
        const bool epochResetPending = src.epochResetRequested && src.epochResetAcknowledged &&
                                       ce::audio::IsAudioSourceEpochResetPending(
                                           src.epochResetRequested->load(std::memory_order_acquire),
                                           src.epochResetAcknowledged->load(std::memory_order_acquire));
        const bool sourceHasStarted = src.timelineValid || src.sawSyncPendingPackets;
        s.inactiveStartedAppSourceMaySilence =
            ce::audio::ShouldTreatInactiveStartedAppCaptureAsSilence(
                AudioPullState::kContinuous, s.isAppAudioSource, sourceHasStarted, !s.appCaptureRouteEnded) ||
            ce::audio::ShouldTreatClosedEpochSourceAsSilence(AudioPullState::kContinuous, epochResetPending,
                                                             sourceHasStarted);
        s.sparseStartedSourceCanSilence = ce::audio::ShouldTreatSparseStartedSourceAsSilence(
            AudioPullState::kContinuous, src.timelineValid, src.bootstrapComplete, s.optionalUnstarted,
            s.finalStopDrain);
        s.sparseStartedSourceMaySilence =
            ce::audio::ShouldTreatStartedTimelineSourceShortfallAsSilence(
                s.sparseStartedSourceCanSilence, GetBufferedTimelineSamples(src), s.samplesToEncode,
                AudioPullState::kSparseStartedPartialSilenceThresholdSamples) ||
            s.inactiveStartedAppSourceMaySilence;
        s.expectedTimelineSilence =
            s.sparseStartedSourceMaySilence ||
            ce::audio::IsExpectedSourceTimelineSilence(s.isAppAudioSource, s.appCaptureRouteEnded,
                                                       src.sourceType == AudioConfig::SystemAudio,
                                                       src.hasAlignedStart);
        if (s.optionalUnstarted)
            continue;
        ++s.eligibleSources;

        AccountRingLosses(s, srcIdx);
        ReportRingPressure(s, srcIdx);
        FillPostResampleBuffer(s, srcIdx);
        if (!CopySourcePostResampleSamples(s, track, srcIdx))
            continue;
        if (!ReportAppAudioConsume(s, track, srcIdx))
            continue;
        if (!MixSourceIntoTrack(s, track, srcIdx))
            continue;
    }
    return true;
}

// A ring that overflowed lost samples at its read end. They stay on the timeline as silence, so what survived keeps its
// place (TakeOwedTimelineSilence).
void MediaEngine::AccountRingLosses(AudioPullState& s, size_t srcIdx) {
    auto& src = audioSources[srcIdx];
    if (const size_t dropped = src.ringBuffer->GetAndClearDroppedSamples() / static_cast<size_t>(s.CHANNELS)) {
        src.overflowDropSamples += dropped;
        src.syncSamplesOutput += static_cast<int64_t>(dropped);
        DLL_Log("[PullAudio] WARNING: Ring buffer overflow - %zu samples dropped for src=%zu", dropped, srcIdx);
    }
    const size_t retained = src.ringBuffer->GetAndClearRetainedSamples() / static_cast<size_t>(s.CHANNELS);
    if (retained == 0)
        return;
    ce::audio::ConsumeSyntheticBufferedSamples(src.startupSyntheticRingSamples, retained);
    ce::audio::ConsumeSyntheticBufferedSamples(src.startupGapProtectionSamples, retained);
    src.retainedNewestTrimSamples += retained;
    src.pendingRetainedTrimSamples += retained;
    src.pendingRetainedTrimEvents++;
    if (src.bootstrapComplete)
        src.retainedTrimOwedSilenceSamples += retained;
    const uint64_t nowTick = AudioNowMs();
    if (nowTick - src.lastRetainedTrimWarnTick >= 1000) {
        DLL_Log(
            "[PullAudio] WARNING: CFR audio headroom exhausted - trimmed %zu oldest samples for src=%zu to retain newest "
            "audio (buffered=%zu cap=%zu pipelineLag=%lldms owedSilence=%llu). The dropped span becomes silence at its "
            "own timeline position; encoder/capture throughput is behind real time.",
            retained, srcIdx, src.ringBuffer->GetAvailable() / s.CHANNELS, src.ringBuffer->GetCapacity() / s.CHANNELS,
            static_cast<long long>(s.videoPipelineLagMs),
            static_cast<unsigned long long>(src.retainedTrimOwedSilenceSamples));
        src.lastRetainedTrimWarnTick = nowTick;
    }
}

// What waits in the ring beyond the scheduled lookahead: telemetry for the WGC scheduler, and a warning before the ring
// is full.
void MediaEngine::ReportRingPressure(AudioPullState& s, size_t srcIdx) {
    constexpr int SAMPLE_RATE = AudioPullState::SAMPLE_RATE;
    auto& src = audioSources[srcIdx];
    if (!src.bootstrapComplete)
        return;
    const int64_t buffered = static_cast<int64_t>(src.ringBuffer->GetAvailable() / s.CHANNELS);
    const int64_t expectedLead =
        std::max<int64_t>(s.targetBufferedSamples,
                          s.baseTargetLatencySamples + (s.effectiveSourceClockDriftLagMs * SAMPLE_RATE / 1000));
    if (s.isWgcCfrRecording) {
        s.maxWgcAudioLeadExcessSamples = std::max<uint32_t>(
            s.maxWgcAudioLeadExcessSamples,
            static_cast<uint32_t>(std::clamp<int64_t>(buffered - expectedLead, 0, INT32_MAX)));
    }
    const int64_t capacity = static_cast<int64_t>(src.ringBuffer->GetCapacity() / s.CHANNELS);
    if (!s.forceDrain && buffered > capacity - SAMPLE_RATE && dropLogCounter++ % 500 == 0) {
        DLL_Log(
            "[PullAudio] WARNING: CFR audio ring near capacity - src %zu buffered=%lld expected=%lld capacity=%lld. "
            "Preserving audio; any overflow/drop is a validation failure.",
            srcIdx, static_cast<long long>(buffered), static_cast<long long>(expectedLead),
            static_cast<long long>(capacity));
    }
}

void MediaEngine::FillPostResampleBuffer(AudioPullState& s, size_t srcIdx) {
    constexpr int SAMPLE_RATE = AudioPullState::SAMPLE_RATE;
    const size_t channels = static_cast<size_t>(s.CHANNELS);
    const size_t maxChunkFloats = static_cast<size_t>(SAMPLE_RATE) * channels / 10;
    auto& src = audioSources[srcIdx];
    if (!src.syncResampler || !src.syncResampler->IsReady())
        return;
    while (src.postResampleBuffer.size() < s.totalFloats) {
        if (src.retainedTrimOwedSilenceSamples > 0) {
            const size_t owed = ce::audio::TakeOwedTimelineSilence(
                src.retainedTrimOwedSilenceSamples, (s.totalFloats - src.postResampleBuffer.size()) / channels);
            if (owed == 0)
                return;
            ce::audio::AppendTimelineSilence(src.postResampleBuffer, owed, s.CHANNELS,
                                             static_cast<size_t>(AudioPullState::kSilenceFadeSamples));
            src.syncSamplesOutput += static_cast<int64_t>(owed);
            src.retainedTrimSilenceSamples += owed;
            if (src.retainedTrimOwedSilenceSamples == 0) {
                // Real audio resumes at its own position: fade it in.
                src.outputBoundaryFade.Arm(std::max(1, SAMPLE_RATE / 750));
                const uint64_t resumeTick = AudioNowMs();
                if (resumeTick - src.lastRetainedTrimWarnTick >= 1000) {
                    src.lastRetainedTrimWarnTick = resumeTick;
                    DLL_Log(
                        "[PullAudio] Ring overflow span kept on the timeline: src=%zu silenceTotal=%llu samples; "
                        "surviving audio resumes at its own position (A/V sync preserved)",
                        srcIdx, static_cast<unsigned long long>(src.retainedTrimSilenceSamples));
                }
            }
            continue;
        }
        const size_t buffered = src.ringBuffer->GetAvailable();
        if (buffered == 0) {
            if (!s.expectedTimelineSilence)
                src.ringBufferUnderrunCount++;
            return;
        }
        if (!PumpSourceRingThroughSyncResampler(
                src, srcIdx, s.CHANNELS, std::min(s.totalFloats - src.postResampleBuffer.size(), maxChunkFloats)))
            return;
    }
}

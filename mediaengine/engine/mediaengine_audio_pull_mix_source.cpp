#include "mediaengine_audio_state.h"

// Per-program buffer diagnostics: how long its audio waits for the picture, and whether it contributes while data waits.
bool MediaEngine::ReportAppAudioConsume(AudioPullState& s, int track, size_t srcIdx) {
    auto& src = audioSources[srcIdx];
    if (src.sourceType != AudioConfig::AppAudio)
        return true;
    const size_t waiting = src.ringBuffer ? src.ringBuffer->GetAvailable() / s.CHANNELS : 0;
    const uint32_t delayMs =
        static_cast<uint32_t>(static_cast<uint64_t>(waiting) * 1000ull / AudioPullState::SAMPLE_RATE);
    if (s.forceDrain) {
        // The stop empties the ring in large pulls: visible, but no part of the live distribution.
        ++src.appLatencyStopDrainSampleCount;
        src.appLatencyStopDrainSumMs += delayMs;
        src.appLatencyStopDrainMaxMs = std::max(src.appLatencyStopDrainMaxMs, delayMs);
        return true;
    }
    const int bucket = delayMs < 50 ? 0 : delayMs < 150 ? 1 : delayMs < 300 ? 2 : delayMs < 600 ? 3 : 4;
    src.appLatencyBuckets[bucket]++;
    src.appLatencySampleCount++;
    src.appLatencySumMs += delayMs;
    src.appLatencyMaxMs = std::max(src.appLatencyMaxMs, delayMs);

    const uint64_t nowTick = AudioNowMs();
    if (nowTick - src.lastAppConsumeDiagTick < 1000)
        return true;
    src.lastAppConsumeDiagTick = nowTick;
    ce::audio::ProgramCapture* capture = GetAppCaptureForRoute(srcIdx);
    DLL_Log(
        "[AppDiag] consume src=%zu track=%d delayMs=%u realCopied=%zu postResampleBuf=%zu rbAvail=%zu syncReady=%d "
        "underruns=%u queuePending=%zu queueOverrun=%llu/%llu%s",
        srcIdx, track, delayMs, s.realCopiedSamples, src.postResampleBuffer.size() / s.CHANNELS, waiting,
        src.syncResampler && src.syncResampler->IsReady() ? 1 : 0, src.ringBufferUnderrunCount,
        capture ? capture->PendingPacketCount() : 0,
        static_cast<unsigned long long>(capture ? capture->GetQueueOverrunPacketCount() : 0),
        static_cast<unsigned long long>(capture ? capture->GetQueueOverrunFrameCount() : 0),
        s.realCopiedSamples == 0 && waiting > 0 ? " STARVED_WITH_RING_DATA" : "");
    return true;
}

bool MediaEngine::MixSourceIntoTrack(AudioPullState& s, int /*track*/, size_t srcIdx) {
    auto& CHANNELS = s.CHANNELS;
    auto& totalFloats = s.totalFloats;
    auto& mixBuffer = s.mixBuffer;
    auto& expectedTimelineSilence = s.expectedTimelineSilence;
    auto& srcData = s.srcData;
    auto& available = s.available;
    auto& toCopy = s.toCopy;
    auto& realCopiedSamples = s.realCopiedSamples;
    auto& forceDrain = s.forceDrain;
    constexpr int SAMPLE_RATE = AudioPullState::SAMPLE_RATE;
        auto& src = audioSources[srcIdx];
                if (toCopy < totalFloats) {
                    // Underrun: apply a short fade-out on the last real samples
                    // before the silence boundary to prevent audible clicks.
                    if (toCopy > 0) {
                        constexpr int kFadeSamples = 8;  // ~0.17ms at 48kHz
                        int realSamples = static_cast<int>(toCopy / CHANNELS);
                        int fadeStart = std::max(0, realSamples - kFadeSamples);
                        for (int sample = fadeStart; sample < realSamples; ++sample) {
                            float alpha =
                                static_cast<float>(realSamples - sample) / static_cast<float>(kFadeSamples + 1);
                            const size_t base = static_cast<size_t>(sample) * CHANNELS;
                            for (int ch = 0; ch < CHANNELS; ++ch) {
                                srcData[base + ch] *= alpha;
                            }
                        }
                    }
                    size_t padSamples = (totalFloats - toCopy) / CHANNELS;
                    const bool startupPadding = !src.bootstrapComplete;
                    if (!startupPadding && !expectedTimelineSilence) {
                        src.underrunPadSamples += padSamples;
                        constexpr size_t kMaxSinglePadSamples = SAMPLE_RATE / 50;  // 20ms
                        if (padSamples > kMaxSinglePadSamples && dropLogCounter++ % 20 == 0) {
                            DLL_Log(
                                "[PullAudio] WARNING: Large single padding event - src %d padding %zu samples "
                                "(cap=%zu) - indicates timing problem, not transient underrun",
                                (int)srcIdx, padSamples, kMaxSinglePadSamples);
                        }
                        constexpr size_t kTotalPadWarningSamples = SAMPLE_RATE / 10;  // 100ms
                        if (src.underrunPadSamples > kTotalPadWarningSamples &&
                            (src.underrunPadSamples - padSamples) <= kTotalPadWarningSamples) {
                            DLL_Log(
                                "[PullAudio] WARNING: Total silence padding exceeded %zu samples (%.1fms) for src %d - "
                                "ring buffer is being drained too fast",
                                kTotalPadWarningSamples, (double)src.underrunPadSamples * 1000.0 / SAMPLE_RATE,
                                (int)srcIdx);
                        }
                    }
                    // Expected timeline silence (for example a focused game's process loopback muting on
                    // alt-tab) is not an underrun, but the first real samples after it still need a short
                    // route-local fade-in so an arbitrary waveform phase cannot click at the silence seam.
                    src.pendingUnderrunRecoveryFade = !startupPadding;
                    if (startupPadding && realCopiedSamples == 0) {
                        src.pendingStartupJoinFade = true;
                    }
                    if (!startupPadding && !expectedTimelineSilence && src.alignedStartMs >= 0 &&
                        padSamples >= (size_t)(SAMPLE_RATE / 200) && dropLogCounter++ % 100 == 0) {
                        DLL_Log(
                            "[PullAudio] WARNING: Source underrun - src %d padding %zu samples with silence "
                            "(available=%zu needed=%zu forceDrain=%d)",
                            (int)srcIdx, padSamples, available / CHANNELS, totalFloats / CHANNELS, forceDrain ? 1 : 0);
                    } else if (startupPadding && padSamples >= (size_t)(SAMPLE_RATE / 50) &&
                               dropLogCounter++ % 200 == 0) {
                        DLL_Log(
                            "[PullAudio] Startup padding - src %d aligned=%d primed=%d boot=%d pad=%zu available=%zu "
                            "need=%zu",
                            (int)srcIdx, (int)src.hasAlignedStart, (int)src.isPrimed, (int)src.bootstrapComplete,
                            padSamples, available / CHANNELS, totalFloats / CHANNELS);
                    }
                }

                for (size_t i = 0; i < totalFloats; i++) {
                    mixBuffer[i] += srcData[i];
                }
    return true;
}

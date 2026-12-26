#pragma once

// The locals of the two audio paths, held for the length of one call (pull) or one recording (loop) so each phase is a
// function of its own.

#include "mediaengine_internal.h"
#include "mediaengine/audio/live_audio_health.h"

// Per-call state for PullAndEncodeAudio phases (locals moved out of the
// 1934-line function so every unit stays <= 800 lines).
struct AudioPullState {
    static constexpr int SAMPLE_RATE = 48000;
    // Every recording mode keeps the sound whole: a late source is waited for, a lost span stays on the timeline as
    // silence, nothing is sped up or cut. The policies of audio_sync/ take it as their first argument.
    static constexpr bool kContinuous = true;
    static constexpr int64_t kSteadyAudioPullLatencyMs = ce::audio::kDefaultSteadyAudioPullLatencyMs;
    static constexpr int64_t kPrimedSourceCushionSamples = SAMPLE_RATE / 40;  // 25ms;
    static constexpr int64_t kBaseTargetLatencySamples = (kSteadyAudioPullLatencyMs * SAMPLE_RATE) / 1000;
    static constexpr int64_t kMaxPipelineLagContributionMs = 10000;
    static constexpr int64_t kWgcCoverageLossMaxBufferedLagMs = 300;
    static constexpr int64_t kSilenceFadeSamples = SAMPLE_RATE / 100;              // 10ms, into a lost span;
    static constexpr int64_t kOverloadAudioPullQuantumSamples = SAMPLE_RATE / 50;  // 20ms;
    static constexpr bool kWgcPreferVideoRepeatsOverAudioCuts = true;
    static constexpr int64_t kWgcEncoderShortfallBufferedLagMaxMs = 4000;
    static constexpr uint32_t kWgcEncoderHealthyDeliveryMarginFps = 4;
    static constexpr int64_t kWgcVisualSyncMaxBufferedLagMs = 4000;
    static constexpr size_t kMinBootstrapRealSamples = static_cast<size_t>(SAMPLE_RATE / 40);  // 25ms;
    static constexpr int64_t kSparseStartedPartialSilenceThresholdSamples = ce::audio::kDefaultAudioPullQuantumSamples * 4;

    bool isCfrRecording{};
    bool isWgcCfrRecording{};
    uint64_t pullTick{};
    int64_t effectiveAudioPullLatencyMs{};
    int64_t baseTargetLatencySamples{};
    int64_t reservoirPassBaseMs{};
    int64_t wallVideoMs{};
    int64_t encodedVideoMs{};
    int64_t audioTargetUs{};
    int64_t audioTargetMs{};
    std::chrono::steady_clock::time_point now{};
    int64_t steadyElapsedUs{};
    int64_t timelineShortfallMs{};
    int64_t videoPipelineLagMs{};
    uint32_t configuredWgcOutputFps{};
    uint32_t wgcTargetFps{};
    uint32_t wgcDeliveredFps{};
    uint32_t wgcDeliveredMin250Fps{};
    uint32_t wgcDeliveredMin500Fps{};
    int64_t wgcBufferedVideoContentLagMs{};
    bool wgcCoverageLossActive{};
    uint32_t wgcOverloadFlags{};
    bool wgcEncoderBottlenecked{};
    uint32_t wgcQueueEmptyTickPermille{};
    uint32_t wgcBufferedAtTickMin{};
    uint32_t wgcSingleFrameTickCount{};
    int64_t wgcSelectionBiasUs{};
    uint32_t wgcRecordingCadenceFps{};
    ce::audio::WgcAudioLagTargets wgcAudioLagTargets{};
    int64_t wgcSteadyStateBufferedAudioLagMs{};
    uint32_t effectiveDeliveredFpsForAudioContinuity{};
    bool wgcEncoderOnlyOverload{};
    int64_t wgcEncoderShortfallBufferedLagMs{};
    int64_t screenGrabDriftLagMs{};
    int64_t effectiveSourceClockDriftLagMs{};
    int64_t wgcSelectedContentLeadMs{};
    int64_t wgcSelectedContentLagMs{};
    int64_t wgcVisualContentLagMs{};
    int64_t screenGrabTargetBufferLagMs{};
    int64_t effectiveAudioTargetBufferLagMs{};
    int64_t targetBufferedLagCapMs{};
    uint32_t maxWgcAudioLeadExcessSamples{};
    int64_t wallVideoLagMs{};
    uint64_t reservoirTick{};
    bool reservoirActive{};
    int64_t elapsedSinceEvalMs{};
    int64_t observedHeadroomSamples{};
    bool headroomObserved{};
    int64_t observedHeadroomMs{};
    ce::audio::AudioIngestReservoirDecision reservoirDecision{};
    bool reservoirChanged{};
    int64_t encodedVideoUs{};
    uint32_t telemetryTargetFps{};
    int64_t steadyElapsedMs{};
    MediaEngine::TrackAudioFormat trackFormat{};
    int CHANNELS{};
    uint32_t CHANNEL_MASK{};
    bool trackAllPrimed{};
    int64_t trackMaxObservedLateStartMs{};
    bool trackStartupSettled{};
    int64_t trackAudioPullLatencyMs{};
    int64_t trackAudioTargetUs{};
    int64_t trackAudioTargetMs{};
    int64_t targetSamples{};
    int64_t targetBufferedSamples{};
    bool trackReadyForBootstrap{};
    size_t requiredBootstrapSamples{};
    size_t firstSrcIdx{};
    int64_t pendingSamples{};
    bool initialTrackCatchup{};
    bool overloadPullQuantum{};
    int64_t samplesToEncode{};
    int64_t MAX_GAP_SAMPLES{};
    int64_t MAX_SILENCE_CHUNK{};
    bool trackLargeBacklogDrain{};
    bool deferForSourceBuffer{};
    bool finalStopDrain{};
    size_t totalFloats{};
    std::vector<float> mixBuffer{};
    int activeSources{};
    int eligibleSources{};
    bool applyTransitionFade{};
    bool isAppAudioSource{};
    size_t primedSampleCount{};
    size_t bufferedRealSamples{};
    bool srcReady{};
    bool optionalUnstarted{};
    bool packetlessSilenceReady{};
    size_t bufferedTimelineSamples{};
    bool srcTimelineReady{};
    bool forcedBootstrap{};
    uint64_t bootstrapTrimmed{};
    uint64_t bootstrapProtected{};
    bool appCaptureRouteEnded{};
    bool inactiveStartedAppSourceMaySilence{};
    bool sparseStartedSourceCanSilence{};
    bool sparseStartedSourceMaySilence{};
    int64_t sourceIngestIdleMs{};
    bool sourceRecentlyDeliveredRealPackets{};
    bool expectedTimelineSilence{};
    std::vector<float> srcData{};
    size_t available{};
    size_t toCopy{};
    size_t syntheticCopiedSamples{};
    size_t realCopiedSamples{};
    bool wasSilent{};
    uint64_t nowTick{};
    uint64_t lastLogTick{};
    std::map<int, bool>::iterator it{};
    int64_t trackPos{};
    bool applyStartupTrackFade{};
    int64_t fadeSamples{};
    int64_t fadeStart{};
    std::vector<uint8_t> encodeData{};
    int64_t audioChunkTimestampMs{};
    int64_t videoMs{};
    int64_t encodedVideoUsForSummary{};
    int64_t scheduledVideoUsForSummary{};
    int64_t audioSamples{};
    int64_t audioUs{};
    int64_t audioMs{};
    int64_t avDrift{};
    int64_t latencyAdjustedAvDrift{};
    int64_t pipelineLagMs{};
    int64_t residualSamples{};
    int64_t residualUs{};
    int64_t audioVsEncodedUs{};
    int64_t audioVsTargetUs{};
    int64_t audioVsScheduledUs{};
    uint64_t overflowDropped{};
    uint64_t retainedTrimmed{};
    uint64_t underrunPadded{};
    uint64_t packetGapAdjusted{};
    uint64_t packetOverlapTrimmed{};
    int64_t reservoirLeadAllowanceSamples{};
    AudioEncoder::EncodeResult encodeResult{};
    int64_t videoTimelineUs{};
    bool forceDrain{};
};


// Per-call state for AudioLoop phases (locals moved out of the
// 1076-line function so every unit stays <= 800 lines).
struct AudioLoopState {
    static constexpr int64_t kAudioWorkerSchedulingGapThresholdUs = 25000;

    int packetCount{};
    int mixCount{};
    std::vector<int64_t> sourceTimestamps{};
    std::vector<bool> sourceLoggedPreStartDrop{};
    std::vector<AudioPacket> sourceLastPackets{};
    std::vector<std::chrono::steady_clock::time_point> lastPacketTime{};
    std::vector<uint64_t> sourceCaptureEpochs{};
    std::vector<uint64_t> captureFanoutPacketCounts{};
    std::vector<uint64_t> batchedPreStartDiscardCounts{};
    std::chrono::steady_clock::time_point lastAudioWorkerIteration{};
    std::chrono::steady_clock::time_point audioWorkerSchedulingDiagnosticsArmTime{};
    uint64_t audioWorkerSchedulingGapEvents{};
    int64_t audioWorkerSchedulingGapMaxUs{};
    int64_t lastAudioWorkerSchedulingGapLogMs{};
    uint64_t appliedAudioResetGeneration{};
    bool audioOnlyStopTailFinalized{};
    bool stopDrain{};  // this pass began after a stop asked for the captures to be emptied; nobody pulls meanwhile
    std::vector<int64_t> audioEqualizationDelaySamples{};
    bool gotAnyPacket{};
    std::chrono::steady_clock::time_point now{};
    std::vector<std::deque<AudioPacket>> pendingEpochPackets{};
    std::vector<std::deque<AudioPacket>> captureFanoutQueues{};
    std::map<int, int64_t> trackNextTimestamp{};
    ce::audio::LiveAudioHealth health{};
    uint32_t audioWarnings{};           // as last found
    uint32_t publishedAudioWarnings{};  // as last told; behind while nobody is there to tell
    // Who records an endpoint on a track, and until when it was heard (100-ns QPC).
    struct EndpointRecorder {
        size_t source = 0;
        uint64_t heardUntil = 0;
    };
    std::map<std::pair<int, uint64_t>, EndpointRecorder> endpointRecorders{};
    AudioPacket packet{};
};

#pragma once

#include "frame_submission_result.h"
#include "submission_timing.h"
#include "mediaengine/audio/audio_sync/packet_boundary_fade.h"

class MediaEngine;

#include "mediaengine.h"

#include "common/capture/capture_pipeline_policy.h"

#include "common/capture/capture_policy/recording_health.h"

#include "common/capture/recording_memory.h"
#include "common/logging/logging.h"
#include "common/logging/log_meter.h"

#include "common/logging/log_privacy.h"

#include "common/platform/path_utils.h"
#include "common/platform/cross_thread_value.h"
#include "common/platform/wake_signal.h"

#include "common/capture/reserved_capture_output.h"

#include "common/ipc/media_finalization.h"
#include "common/ipc/shared_defs.h"

#include "mediaengine/audio/audio_capture.h"
#include "mediaengine/audio/audio_encoder.h"

#include "mediaengine/audio/audio_latency_probe.h"

#include "mediaengine/audio/gap_concealment.h"

#include "mediaengine/mux/matroska_timing.h"

#include "mediaengine/mux/mux_invariants.h"

#include <dxgi1_5.h>

#include <algorithm>

#include <atomic>

#include <cctype>

#include <chrono>

#include <cmath>

#include <condition_variable>

#include <cstdio>

#include <deque>

#include <exception>

#include <filesystem>

#include <functional>

#include <limits>

#include <map>

#include <memory>

#include <mutex>

#include <set>

#include <string>

#include <thread>

#include <tuple>

#include <utility>

#include "common/capture/frame_timing_utils.h"

#include "mediaengine/audio/aligned_program_capture.h"
#include "mediaengine/audio/output_watch.h"

#include "mediaengine/audio/audio_resampler.h"

#include "mediaengine/audio/audio_ring_buffer.h"  // Pull Model Buffer

#include "mediaengine/audio/audio_sync_utils.h"

#include "mediaengine/audio/audio_time_utils.h"

#include "mediaengine/video/video_encoder.h"

#include "mediaengine_instance.h"

struct AudioPullState;
struct AudioLoopState;

class MediaEngine {
public:
    // `owner` is the pipeline this engine runs in; it outlives the engine (MediaEngineInstance::engine).
    explicit MediaEngine(MediaEngineInstance& owner)
        : instance(owner),
          sharedMemLayout(owner.recordingMemory),
          recording(false),
          audioRunning(false),
          recordingStartTime(),
          lastVideoFrameMs(0),
          videoElapsedMs(0) {}
    ~MediaEngine();

    // Multi-source audio support
    struct AudioSource {
        std::unique_ptr<ce::audio::EndpointCapture> capture;  // For system/mic audio
        std::unique_ptr<ce::audio::ProgramCapture> appCapture;  // For per-app audio
        std::unique_ptr<AudioEncoder> encoder;               // Owned encoder (if first source for this track)
        AudioEncoder* sharedEncoderPtr = nullptr;            // Always points to the encoder to use
        std::unique_ptr<AudioRingBuffer> ringBuffer;         // Pull Model Buffer (Writer=Capture, Reader=Encoder)
        size_t fullRingBufferCapacityFloats = 0;  // Target capacity; app sources start small and grow on first capture
        std::unique_ptr<AudioResampler> resampler;  // Resampler for this source (to standard format)
        int mixChannels = 2;
        uint32_t mixChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

        // Per-source drift compensation (Phase 2 of AV Sync overhaul)
        std::unique_ptr<AudioResampler> syncResampler;  // 48kHz->48kHz resampler with drift compensation
        std::deque<float> postResampleBuffer;           // Buffer after sync resampling for exact framing
        int64_t syncSamplesOutput = 0;                  // Total samples output by syncResampler (for drift calculation)
        int underrunFadeSamplesRemaining = 0;           // Remaining samples for post-underrun fade-in
        ce::audio::PacketBoundaryFade ingestBoundaryFade;  // AudioLoop owns capture placement corrections
        ce::audio::PacketBoundaryFade outputBoundaryFade;  // Pull owner owns silence-to-output recovery
        ce::audio::GapConcealer gapConcealer;  // AudioLoop covers holes in the captured sound
        uint64_t overflowDropSamples = 0;               // Newest samples dropped before entering the ring buffer
        uint64_t retainedNewestTrimSamples = 0;         // Oldest samples discarded by ring headroom retention
        uint64_t retainedTrimOwedSilenceSamples = 0;    // CFR: dropped span still owed as silence at its position
        uint64_t retainedTrimSilenceSamples = 0;        // CFR: owed silence emitted so far
        uint64_t underrunPadSamples = 0;                // Silence-padded samples due to source underrun
        // Startup silence on its way (48k samples/ch): the ring counts its own, these two belong to the pull owner.
        uint64_t startupSyntheticResamplerSamples = 0;  // already read from ringBuffer into syncResampler
        uint64_t startupSyntheticPostSamples = 0;       // staged in postResampleBuffer
        // A ce::CrossThreadValue below is written by AudioLoop and read by the pull owner, or the other way round.
        ce::CrossThreadValue<uint64_t> startupGapProtectionSamples;  // Initial silence to be emitted before trims
        uint64_t qpcAlignedWrittenSamples = 0;     // Timeline samples represented in the ring from packet QPC stitching
        ce::CrossThreadValue<uint64_t> packetTimelineGapSamples;  // Silence inserted for packet-QPC continuity
        ce::CrossThreadValue<uint64_t> packetTimelineOverlapSamples;  // Packet heads trimmed to avoid time overlap
        ce::audio::SteadyPlacementCorrectionStats steadyPlacement;  // Post-startup seam corrections
        ce::audio::PlacementDriftLane placementDrift;  // Device-clock drift absorbed by the intake resampler, not cuts
        uint64_t heardEndpoint = 0;  // the endpoint it hears, as AudioPacket::endpointKey; of a program: plays on
        ce::audio::StampCorrection outputCorrection;  // for an output that is another one than when the recording began
        uint64_t lateAppJoinSuppressedGapSamples = 0;  // First app packet gap suppressed to join live timeline
        uint64_t lateAppJoinPreservedGapSamples = 0;   // Small live-join cushion retained for click-free fade-in
        ce::CrossThreadValue<int64_t> alignedStartMs = -1;  // First source packet offset relative to recording start
        ce::CrossThreadValue<int64_t> observedLateStartMs;  // Latest startup delay used for startup pull slack
        ce::CrossThreadValue<bool> hasAlignedStart;         // True after first packet aligned to recording start
        bool sawCaptureEpoch = false;                  // Activation succeeded even if WASAPI delivered no data
        ce::CrossThreadValue<bool> timelineValid;  // Epoch-local: source can contribute on the current timeline
        ce::CrossThreadValue<bool> isPrimed;       // Epoch-local: source has buffered the post-activation cushion
        ce::CrossThreadValue<bool> bootstrapComplete;  // Recording-sticky once startup settles; the pull owner sets it
        bool pendingUnderrunRecoveryFade = false;  // Arm fade-in when real audio resumes after padded silence
        ce::CrossThreadValue<bool> sawSyncPendingPackets;   // App audio arrived before its timeline opened
        ce::CrossThreadValue<bool> pendingStartupJoinFade;  // Fade in a source that joins after startup silence
        bool fadeInAppliedThisPull = false;        // A source-level fade-in shaped this pull's samples
        uint64_t pendingRetainedTrimSamples = 0;   // Aggregated ring-headroom trims since the last periodic log
        uint32_t pendingRetainedTrimEvents = 0;    // Aggregated ring-headroom trim events since the last periodic log
        uint64_t lastRetainedTrimWarnTick = 0;        // Rate-limit explicit retained-audio warnings
        uint64_t lastPacketTimelineAdjustWarnTick = 0;
        // Ingest starvation attribution. A packet whose whole timeline range falls behind the
        // already-exported cursor is real audio destroyed by consumer overrun, not a source gap.
        // One that only overlaps this source's own unexported samples is a driver re-delivery.
        ce::CrossThreadValue<uint64_t> lastRealPacketIngestTick;  // Last tick a packet was placed on the timeline
        uint64_t timelineStarvationDropSamples = 0;  // Real samples destroyed because the consumer ran ahead
        uint64_t timelineDuplicateDropSamples = 0;   // Re-delivered samples de-duplicated (not loss)
        uint32_t timelineDuplicateDropEvents = 0;
        uint64_t timelineStarvationBeganTick = 0;    // Start of the current fully-starved episode (0 = healthy)
        uint64_t lastTimelineStarvationWarnTick = 0;
        int64_t timelineResyncOffsetSamples = 0;       // Last-resort placement re-anchor after unrecoverable starvation
        uint64_t timelineResyncSuppressedSamples = 0;  // Content skipped by that re-anchor
        uint32_t timelineResyncEvents = 0;
        uint64_t lastAppPlaceDiagTick = 0;    // Throttle app-source placement-divergence diagnostics
        uint64_t lastAppConsumeDiagTick = 0;  // Throttle app-source consume/drain diagnostics
        // How long this program's audio waited in the ring for the picture, per pull. Waiting is not being late: the
        // sample's place is fixed when it enters the ring.
        uint32_t appLatencyBuckets[5] = {0, 0, 0, 0, 0};  // <50, 50-150, 150-300, 300-600, >600 ms
        uint64_t appLatencySampleCount = 0;
        uint64_t appLatencySumMs = 0;
        uint32_t appLatencyMaxMs = 0;
        uint64_t appLatencyStopDrainSampleCount = 0;  // stop-time forced-drain observations (context only)
        uint64_t appLatencyStopDrainSumMs = 0;
        uint32_t appLatencyStopDrainMaxMs = 0;
        uint64_t timelineResetGeneration = 0;         // Last atomic startup reset acknowledged by this route
        // Epoch transitions are a two-owner hand-off. AudioLoop owns format conversion and the ring writer;
        // PullAndEncodeAudio owns syncResampler/postResampleBuffer. Shared atomics let the writer stop at the
        // epoch boundary until the pull side has encoded the old tail and reset only its own state.
        std::shared_ptr<std::atomic<uint64_t>> epochResetRequested = std::make_shared<std::atomic<uint64_t>>(0);
        std::shared_ptr<std::atomic<uint64_t>> epochResetAcknowledged = std::make_shared<std::atomic<uint64_t>>(0);
        uint64_t epochSyncTailFlushedGeneration = 0;  // Pull-thread-owned generation
        uint64_t lastEpochTransitionWaitLogTick = 0;

        AudioConfig config;
        int track = 0;  // Target track number
        // One configured source may target several tracks. Those routes must consume
        // the same physical WASAPI packet stream; starting one endpoint/process
        // capture per route creates independent startup queues and clock phases.
        size_t configuredSourceIndex = std::numeric_limits<size_t>::max();
        size_t captureFanoutOwnerIndex = std::numeric_limits<size_t>::max();
        std::shared_ptr<std::atomic<bool>> appCaptureRouteEnded = std::make_shared<std::atomic<bool>>(false);

        size_t ringBufferPeakSamples = 0;
        uint32_t ringBufferUnderrunCount = 0;
        AudioConfig::SourceType sourceType = AudioConfig::SystemAudio;
    };

    struct TrackAudioFormat {
        int channels = 2;
        uint32_t channelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        int sampleRate = 48000;
        int priority = 10;
    };
    float ComputeRaisedCosineFade(size_t index, size_t totalSamples);
    void ApplyPacketBoundaryFadeIn(float* interleavedSamples, size_t sampleCount, size_t channels, size_t fadeSamples);
    uint32_t DefaultChannelMaskForChannels(int channels);
    int ParseAudioSampleRate(const AudioConfig& audioConfig);
    int AudioSourceLayoutPriority(AudioConfig::SourceType sourceType);
    TrackAudioFormat ProbeSourceTrackFormat(const AudioConfig& audioConfig);
    std::map<int, TrackAudioFormat> ResolveTrackAudioFormats(const AppConfig& appConfig);
    TrackAudioFormat GetTrackAudioFormat(int track) const;
    void ApplyResampledChunkFades(AudioSource& src, float* outFloats, int outSamples, int channels);

    // Per-track encoder with optional mixing (when multiple sources target same
    // track)

    // Member variables
    // The pipeline this engine belongs to: the encoder takes its device, D3D11 lock and sequencer from it.
    MediaEngineInstance& instance;
    std::unique_ptr<VideoEncoder> videoEnc;
    // What the outputs play and how late they deliver it. The programs' captures in audioSources use it.
    ce::audio::OutputWatch outputWatch{*instance.audioBackend, instance.runAudioAside};
    std::vector<AudioSource> audioSources;
    // Retargeted by MediaEngine_SetSharedMem while the writer and audio threads run (a session detaching).
    ce::RecordingMemory& sharedMemLayout;

    // Audio-only recording mode (no video capture/encoding)
    bool audioOnly = false;
    // Replay Buffer mode: the video encoder feeds a rolling ring instead of a recording file. Mutually
    // exclusive with audioOnly (SetReplayBuffer clears it).
    bool replayBuffer = false;
    AVFormatContext* audioOnlyFmtCtx = nullptr;
    std::string audioOnlyFilename;           // the staging file while recording
    std::filesystem::path audioOnlyOutputDirectory;  // where the finished file is published
    std::string audioOnlyPublishedPath;      // the published file once CleanupAudioOnlyMuxer kept it
    ce::capture_output::ReservedCaptureOutput audioOnlyOutputReservation;
    bool audioOnlyTrailerSucceeded = false;
    uint64_t audioOnlyWrittenPackets = 0;  // guarded by muxMutex
    uint64_t audioOnlyWrittenBytes = 0;    // guarded by muxMutex
    uint64_t audioOnlyWriteErrorCount = 0;  // guarded by muxMutex
    // Latched at output finalize as recording-health bits (kRecordingHealthFlagVideoDegraded /
    // kRecordingHealthFlagAudioDegraded); queried by MediaEngine_GetLastOutputDegradedFlags.
    uint32_t lastOutputDegradedFlags = 0;
    uint32_t GetLastOutputDegradedFlags() const {
        return lastOutputDegradedFlags;
    }
    // Path of the output the last StopRecording published; cleared at the start of every stop so a
    // stop that publishes nothing never reports the previous recording's file.
    std::string lastOutputPath;
    uint32_t CopyLastOutputPath(char* buffer, uint32_t capacity) const {
        return ce::media_result::CopyOutputPath(lastOutputPath, buffer, capacity);
    }

    AppConfig config;
    std::unique_ptr<AppConfig> deferredConfig;  // guarded by muxMutex
    std::recursive_mutex muxMutex;  // recursive: engine calls nest
    // Leaf lock for the two cross-thread audio timeline cursors (encodedSamplesPerSource /
    // trackTimelineSamples): the pull thread advances them while the audio worker reads them
    // for write-cursor pinning and gap suppression. Deliberately NOT muxMutex: the audio
    // worker must never block on a muxMutex-holder that is itself waiting on the audio worker
    // (e.g. SyncAudioToFirstVideoFrame). It is a true leaf - nothing else is acquired or
    // awaited while it is held (a wait on audioDrainSignal may take it in its condition, e.g. the
    // stop-time catch-up wait, but never the other way around) - so no lock-order cycle can
    // form and it cannot deadlock.
    mutable std::mutex audioCursorSyncMutex;  // const readers (GetFinalCfrSourceCatchupStatus) take it too
    bool recording;
    bool processLoopbackIntegrityFailureSignaled = false;
    bool timingModeFrozenForSession = false;
    bool sessionUseVfr = false;
    bool activeScreenGrab = false;

    // Audio thread
    std::thread audioThread;
    std::atomic<bool> audioRunning;
    std::atomic<bool> audioSyncPending{false};  // Pause AudioLoop writes during buffer clear
    std::atomic<uint64_t> audioResetRequestedGeneration{0};
    std::atomic<uint64_t> audioResetAcknowledgedGeneration{0};
    std::atomic<uint64_t> audioResetCommittedGeneration{0};
    std::mutex audioSourceStopMutex;
    // The audio worker, the thread that pulls audio and start/stop wait for each other's atomics through this.
    ce::WakeSignal audioDrainSignal;
    std::atomic<bool> audioStopDrainRequested{false};
    std::atomic<bool> audioStopDrainComplete{false};
    std::atomic<bool> audioFinalizingCfrStop{false};
    std::chrono::steady_clock::time_point recordingStartTime;  // CaptureEngine clock start time
    ce::media::timing::SubmissionTiming submissionTiming;
    int64_t lastVideoFrameMs;                                  // Timestamp of last video frame for audio trimming
    std::atomic<int64_t> videoElapsedMs;                       // Elapsed video time in ms for audio clock sync
    std::atomic<int64_t> recordingStartSystemQPCMs{0};         // Start time in System QPC MS (for Audio Alignment)
    std::atomic<int64_t> recordingStartSystemQpc100ns{0};      // Start time in 100-ns QPC units for packet stitching
    // Present-to-screen latency the screen-grab path takes off the render-loopback latency when it anchors
    // the audio timeline: the video timestamp already trails the application's Present by that much.
    std::atomic<int64_t> screenGrabLatencyReductionQpc{0};
    std::atomic<int64_t> wgcStartupExtraDelayQpc{0};           // WGC smoothness delay used for startup preservation

    // Get current video elapsed time for audio clock compensation
    int64_t GetVideoElapsedMs() const;
    bool SessionUsesVfr() const;
    bool SessionUsesScreenGrab() const;
    int64_t GetCommittedVideoElapsedUs(int64_t fallbackElapsedUs) const;
    void CommitVideoElapsedUs(ce::media::timing::SourceClock source, ce::time::Microseconds elapsed);
    size_t GetBufferedTimelineSamples(const AudioSource& src) const;
    // Logs and reports sources that ran without their endpoint in this recording.
    bool AudioSourcesLostTheirDevice() const;
    // Logs and reports tracks whose encoder recorded content holes (samples it
    // consumed but could not encode; they are silence in the file).
    bool AudioTracksHaveContentHoles() const;
    // Recording-level audio loss no track length reveals (audio_fault_accounting.h,
    // RecordingAudioLossEvidence). Reset at StartRecording; the overrun total is latched
    // from the per-source counters before the stop path clears them.
    std::atomic<bool> audioWorkerFailedThisRecording{false};
    uint32_t audioCapturesFailedThisRecording = 0;  // configured sources whose capture did not start
    uint64_t audioOverrunLostSamplesThisRecording = 0;
    void LatchAudioOverrunLossForStop();
    // Logs and reports latched overrun loss, a dead audio worker or a capture that never started.
    bool AudioContentWasLost() const;

    // AudioLoop -> PullAndEncodeAudio hand-off for the adaptive ingestion reservoir.
    // Publishes the worst (minimum) headroom seen since the pull side last consumed it,
    // normalized to the shared 48 kHz mixing rate. `kNoAudioIngestHeadroom` doubles as the
    // "nothing observed this window" sentinel so one atomic carries both facts and no
    // observation can be lost between the reader's two accesses.
    static constexpr int64_t kNoAudioIngestHeadroom = std::numeric_limits<int64_t>::max();
    void PublishAudioIngestHeadroom(int64_t headroomSamples, int sampleRate);

    // Tracks fully-destroyed packets for one source and applies the bounded last-resort
    // re-anchor when the adaptive reservoir has already saturated. Re-anchoring costs a
    // one-time content skip on this source only; the alternative is permanent silence.
    void ServiceSourceIngestStarvation(AudioSource& src, size_t srcIdx, int64_t packetStartSamples,
                                       int64_t exportedCursorSamples, int64_t overlapSamples,
                                       size_t retainedWriteSamples, int resampledSamples, int sampleRate,
                                       uint64_t nowTick);
    size_t StopAudioCaptureSources(bool discardPendingPackets);

    struct FinalSourceCatchupStatus {
        bool ready = true;
        size_t sourceIndex = 0;
        int track = 0;
        int64_t requestedSamples = 0;
        size_t bufferedSamples = 0;
        int64_t missingSamples = 0;
    };
    FinalSourceCatchupStatus GetFinalCfrSourceCatchupStatus(int64_t targetUs) const;
    bool WaitForFinalCfrAudioSourceCatchup(int64_t targetUs);
    size_t StopCaptureSourcesAndDrainAudioLoop();
    void AudioThreadEntry() noexcept;
    bool StartAudioThread();
    void DrainStoppedCaptureQueuesBeforeFinalPull(int64_t targetUs);
    void ApplyAudioTimelineReset(uint64_t generation, int64_t startQpcMs);
    void SyncAudioToFirstVideoFrame(int64_t startQpcMs, int64_t startQpc100ns);

    // Pull Model: source counters are diagnostic/source-local; each exported
    // track advances from trackTimelineSamples so source order cannot change
    // the muxed timeline.
    std::vector<int64_t> encodedSamplesPerSource;
    std::map<int, int64_t> trackTimelineSamples;
    std::map<int, uint64_t> trackRealMixedSamples;
    std::map<int, uint64_t> trackFullSilenceSamples;
    std::map<int, uint64_t> trackPartialSilenceSamples;

    std::map<int, bool> trackWasSilent;
    std::map<int, int64_t> trackFadeInSamplesRemaining;  // Track fade-in ramp carried across pulls
    std::map<int, int64_t> trackFadeInLengthSamples;     // Length of the active track fade-in ramp
    std::map<int, uint64_t> trackSilentSamples;
    std::map<int, uint64_t> trackSilentChunks;
    std::map<int, uint64_t> trackSilenceTransitions;
    std::map<int, uint64_t> trackLastSilenceLogTick;
    std::map<int, bool> trackBootstrapComplete;
    std::map<int, bool> trackFirstPullAfterBootstrap;
    std::map<int, int> trackBootstrapWaitLogCounters;

    // Cached track→source index map, built once in StartRecording to avoid
    // per-frame reconstruction (~120 rebuilds/sec at 120fps).
    std::map<int, std::vector<size_t>> cachedTrackToSources;

    // Adaptive CFR audio ingestion reservoir. The AudioLoop thread publishes the worst
    // observed distance between a freshly placed packet and the already-exported cursor;
    // PullAndEncodeAudio consumes it and deepens the pull lookahead so the producer can
    // overtake the consumer again. Deepening is sync-neutral: it moves only the pull
    // target, never a sample's timeline position. See audio_sync_utils.h for the policy.
    std::atomic<int64_t> audioIngestWorstHeadroomSamples{std::numeric_limits<int64_t>::max()};
    ce::audio::AudioIngestReservoirState audioIngestReservoir;
    int64_t audioIngestReservoirExtraMs = 0;
    uint64_t audioIngestReservoirEvalTick = 0;
    uint64_t audioIngestReservoirLogTick = 0;
    int64_t audioIngestReservoirLoggedMs = 0;
    int64_t audioIngestReservoirPeakMs = 0;

    // PullAndEncodeAudio counters — reset per recording to avoid stale state
    int warpCount = 0;
    int dropLogCounter = 0;
    int driftLogCounter = 0;
    std::map<int, int> trackSyncCheckCounters;
    std::map<int, TrackAudioFormat> trackAudioFormats;

    // Per-recording frame log counters (avoid statics that leak across recordings)
    int injectFrameLogCount = 0;
    int screengrabFrameLogCount = 0;
    int silenceLogCounter = 0;
    int32_t QueryInjectFrameCopyCompletion(HANDLE fenceHandle, uint64_t fenceValue, uint32_t sourcePid,
                                           uint32_t transportGeneration) const;
    void SetInjectTransportGeneration(uint32_t transportGeneration);
    bool TakeInjectSourceReadToken(uint64_t* sequence);
    bool FinishInjectSourceReads(uint32_t timeoutMs);
    int mixLogCounter = 0;
    ce::media::MuxFlowSnapshotV1 GetMuxFlowSnapshot() const;
    bool CanRepeatLastFrame();
    void ResetRepeatFrameCache();
    void SetSourcePrefers10BitHint(bool prefer10Bit);
    bool QueryRetainedFrameRoute(const MediaEngineRetainedFrameQuery& query, MediaEngineRetainedFrameRoute* route);
    void SetCursorCompositionSuppressedHint(bool suppressed);
    void SetActiveScreenGrab(bool enabled);
    void SetAudioOnly(bool enabled);
    void SetReplayBuffer(bool enabled);
    bool SaveReplay();
    bool GetReplaySaveResult(uint32_t* outSeq, int32_t* outStatus, uint32_t* outDegradedFlags, char* pathBuf,
                             uint32_t pathCapacity) const;
    void InitAudioOnlyMuxer(const AppConfig* config);
    bool CleanupAudioOnlyMuxer();
    void FinishAudioOnlyTracks();
    // Ends an audio-only recording that could not begin; nothing of it stays on the disk. Returns false.
    bool AbandonAudioOnlyStart(const char* reason);

    // Trusted System QPC Frequency
    int64_t qpcFreq = 0;
    bool Init(const AppConfig* appConfig);
    int64_t GetLastVideoFenceWaitUs() const;
    void ResetAudioPullStateForRecording();
    bool StartRecording();
    void CancelUncommittedVideoRecording();
    bool StopRecording(bool cancelUncommittedVideo = false);
    ce::media::FrameSubmissionResultV1 SubmitInjectFrame(const VideoFrameSubmissionDesc& desc);
    int64_t InjectStartContentJumpQpc(const VideoFrameSubmissionDesc& desc) const;
    bool RepeatLastFrame(int64_t timestampQPC, int64_t timelineElapsedUs,
                         const ce::cursor::CaptureState* cursorState = nullptr);
    ce::media::FrameSubmissionResultV1 SubmitRepeat(int64_t timestampQPC, int64_t timelineElapsedUs,
                                                   const ce::cursor::CaptureState* cursorState);
    void ExtendCfrToCommonAudioLattice();
    bool IsWgcCfrRecording() const;
    bool IsCfrRecording() const;
    double GetMaxAudioCaptureLatencyMs() const;
    int64_t GetMaxAudioCaptureLatencyQpc() const;
    void SetWgcStartupExtraDelayQpc(int64_t delayQpc);
    void SetScreenGrabLatencyReductionQpc(int64_t reductionQpc);
    bool PrepareFrameD3D11(void* texture, uint32_t width, uint32_t height, bool isHDR);
    bool PrepareInjectVideo(int32_t luidLow, int32_t luidHigh, uint32_t width, uint32_t height, uint32_t format,
                            bool isHDR);

    // Direct D3D11 texture processing for screengrab mode (zero-copy)
    ce::media::FrameSubmissionResultV1 SubmitD3D11Frame(const D3D11FrameSubmissionDesc& desc);
    void AppendSyncResamplerOutput(AudioSource& src, size_t srcIdx, int channels, uint8_t** resampledData,
                                   int outSamples);
    bool PumpSourceRingThroughSyncResampler(AudioSource& src, size_t srcIdx, int channels, size_t maxFloats);
    bool FlushCaptureResamplerForEpoch(AudioSource& src, size_t srcIdx, uint64_t oldEpoch, uint64_t newEpoch);
    bool ServiceAudioEpochResetOnPull(AudioSource& src, size_t srcIdx);
    void CompleteEpochResetForStop(AudioSource& src, size_t srcIdx);
    size_t CountUndeliveredRecords(const AudioLoopState& s) const;
    void FlushAudioOnlyResamplerTails();

    // PULL MODEL: Pull audio from RingBuffers and encode against the relative
    // recording timeline that also drives CFR video emission.
void PullAndEncodeAudio(int64_t videoTimelineUs, bool forceDrain = false);

void WritePacket(AVPacket* pkt);
// The video encoder's own packets. They come from its encoder thread and must
// not take muxMutex: a frame submission holds it while it waits for that thread.
std::function<void(AVPacket*)> VideoPacketSink();
void ReloadConfig(const AppConfig* newConfig);
// Applies a ReloadConfig that arrived while a recording was live. Caller holds muxMutex.
void ApplyConfigDeferredDuringRecording();

private:
    friend struct MediaEngineAudioTestAccess;  // tests/audio_device_simulation.h

    // Rebuilds audioSources and the track encoders for `appConfig` (audio_route_plan.h owns which source feeds which
    // track). Returns each track's encoder; `onPacket` takes the encoded audio.
    using PacketSink = std::function<void(AVPacket*)>;
    std::map<int, AudioEncoder*> BuildAudioSources(const AppConfig& appConfig, const PacketSink& onPacket);
    int StartAudioCaptures();
    bool StartAudioCapture(size_t srcIdx);
    void ObserveOutputs();
    bool ReadCapture(size_t srcIdx, AudioPacket& packet);

    // The audio path's clock in ms (AudioBackend::NowQpc100ns), for intervals.
    uint64_t AudioNowMs() const {
        return static_cast<uint64_t>(instance.audioBackend->NowQpc100ns()) / 10000u;
    }

    // Collapse the route objects created for a multi-track source onto one physical
    // capture object. Route-local resamplers/rings remain independent because each
    // track owns a timeline and mix format, but their input packets are fanned out
    // by AudioLoop from this single owner. Process loopback requests the widest
    // routed layout once, then each route's resampler converts that common packet
    // stream to its track layout. Endpoint capture remains native.
    void CoalesceCaptureRoutes();
    ce::audio::ProgramCapture* GetAppCaptureForRoute(size_t srcIdx);

    // Shared initialization for ring buffer and sync resampler on an AudioSource.
    // Parses sample rate from config (defaults to 48000) and sets up both.
    void InitAudioSourceBuffers(AudioSource& source, size_t sourceIdx);
    void AudioLoop();
    // PullAndEncodeAudio phase helpers (keep the function a semantic unit).
    bool ComputeAudioPullTargets(AudioPullState& s, int64_t videoTimelineUs, bool forceDrain);
    bool PullTrackBootstrap(AudioPullState& s, int track, const std::vector<size_t>& srcIndices);
    bool PullTrackGapAndBuffer(AudioPullState& s, int track, const std::vector<size_t>& srcIndices);
    bool PullTrackEncodeSources(AudioPullState& s, int track, const std::vector<size_t>& srcIndices);
    void AccountRingLosses(AudioPullState& s, size_t srcIdx);
    void ReportRingPressure(AudioPullState& s, size_t srcIdx);
    void FillPostResampleBuffer(AudioPullState& s, size_t srcIdx);
    bool CopySourcePostResampleSamples(AudioPullState& s, int track, size_t srcIdx);
    bool ReportAppAudioConsume(AudioPullState& s, int track, size_t srcIdx);
    bool MixSourceIntoTrack(AudioPullState& s, int track, size_t srcIdx);
    bool PullTrackSyncMonitoring(AudioPullState& s, int track, const std::vector<size_t>& srcIndices);
    // AudioLoop phase helpers (keep the function a semantic unit).
    bool AudioLoopInit(AudioLoopState& s);
    bool AudioLoopIteration(AudioLoopState& s);
    bool AudioLoopPollSource(AudioLoopState& s, size_t srcIdx);
    void AudioLoopWatchDevices(AudioLoopState& s);
    bool AudioLoopCommitSource(AudioLoopState& s, size_t srcIdx);
    bool IsHeardThroughAnotherSource(AudioLoopState& s, const AudioPacket& packet, size_t srcIdx);
    bool AudioLoopTail(AudioLoopState& s);
};

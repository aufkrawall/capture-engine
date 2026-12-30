#pragma once

#include <d3d11_4.h>
#include "av1_show_existing_session.h"
#include "frame_fence_policy.h"
#include "encoder_auto_probe.h"
#include "encoder_block_activity.h"
#include "encoder_first_pass.h"
#include "encoder_device_bridge.h"
#include "encoder_gpu_stage_probe.h"
#include "encoder_input_retention.h"
#include "encoder_packet_stats.h"
#include "encoder_submit_queue.h"
#include "encoder_submit_telemetry.h"
#include "encoder_texture_export.h"
#include "frame_scaler.h"
#include "gpu_memory_breakdown.h"
#include "gpu_turn_monitor.h"
#include "video_encoder_options.h"
#include "video_encoder_diagnostics.h"
#include "common/capture/recording_memory.h"
#include "mediaengine/engine/retained_frame_desc.h"
#include "mediaengine/engine/video_frame_submission_desc.h"
#include "output_color_contract.h"
#include "overlay_source_restore.h"
#include "retained_yuv_overlays.h"
#include "rgb_yuv_draw.h"
#include "sampleable_source_copy.h"
#include "sdr_white_level.h"
#include "source_read_markers.h"
#include <d3d12.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>
#include "common/config/config.h"
#include "common/capture/capture_policy/cfr_overload_recovery.h"
#include "common/capture/reserved_capture_output.h"
#include "common/graphics/hdr_tonemap_policy.h"
#include "common/ipc/shared_defs.h"
#include "common/logging/log_meter.h"
#include "mediaengine/engine/mux_flow_snapshot.h"
#include "mediaengine/mux/crash_safe_muxing.h"
#include "mediaengine/mux/mux_invariants.h"
#include "mediaengine/mux/mux_queue_pressure.h"
#include "mediaengine/mux/resilient_output_sink.h"
#include "mediaengine/mux/written_bitrate.h"
#include "video_format_policy.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
}

class CursorRenderer;  // Forward declaration
class FaceCameraRenderer;
class MediaEngineInstance;  // mediaengine_instance.h
enum class FaceCameraColorMode : uint32_t;
struct FrameStats;     // Forward declaration (defined in video_encoder_internal.h)
struct ResolvedVideoFormat;
namespace ce::media {
struct VideoEncoderReplayState;  // video_encoder_replay.h
}  // namespace ce::media

// Logging interval constants (in frames)
constexpr int kCacheLogIntervalFrames = 500;  // Log cache hits periodically

class VideoEncoder {
public:
    explicit VideoEncoder(MediaEngineInstance& instance);  // the instance outlives the encoder
    ~VideoEncoder();

    bool Init(const VideoConfig& config, int width, int height, int fps, std::function<void(AVPacket*)> packetCallback);

    // Start (Write Header)
    bool Start();

    // Encode a shared handle (width/height from captured frame, origin on the desktop) - inject mode
    bool EncodeFrame(HANDLE sharedHandle, HANDLE fenceHandle, uint64_t fenceValue, int64_t timestamp,
                     uint32_t sourcePid, int width, int height, int format, bool isHDR, bool isShmem = false,
                     int shmemSlot = 0, int captureOriginX = 0, int captureOriginY = 0);

    // Re-emit the previously encoded video frame content as a true duplicate: a live CFR
    // tick without a fresh source frame, or a deferred inject frame.
    bool RepeatLastFrame(int64_t timestamp, bool useExplicitCfrTimeline = false);

    // Prepare the deferred encoder, mux and conversion path from a screen-grab texture or an inject frame without
    // assigning a CFR slot or committing the first video/audio timeline anchor. Only a readable frame opens the mux.
    bool PrepareFrameD3D11(ID3D11Texture2D* texture, uint32_t frameWidth, uint32_t frameHeight, bool isHDR);
    ce::media::InjectVideoPreparation PrepareInjectVideo(const VideoFrameSubmissionDesc& frame);
    // Encode a D3D11 texture directly (framegrab mode - zero copy)
    bool EncodeFrameD3D11(ID3D11Texture2D* texture, int64_t pts, uint32_t frameWidth, uint32_t frameHeight, bool isHDR,
                          int32_t captureLeft, int32_t captureTop, bool useExplicitCfrTimeline = false);

    // Whether the HDR frames from now on are a game's own picture in absolute nits or the desktop as DWM composed it. An
    // SDR recording is calibrated for it.
    void SetSourceIsAbsoluteHdr(bool absolute) { sourceIsAbsoluteHdr = absolute; }

    // Write a packet (already encoded)
    void WriteFrame(AVPacket* pkt);

    void Stop();
    void Cancel();
    bool WasLastOutputPublished() const;
    // The published recording file; empty when nothing was published and always empty for a live
    // stream, whose output target is the endpoint (it carries the stream key). Call after Stop().
    std::string PublishedOutputPath() const;
    // True when the finalized output lost content or metadata: mux write
    // failures, dropped encoded packets, dropped HDR metadata packets, an
    // incomplete CFR packet grid, or a finalize Stop() stopped waiting for (its
    // outcome is unknown). Drives the honest "saved (degraded)" completion
    // instead of a clean-save claim over a holey file.
    bool WasLastOutputDegraded() const;

    // Replay Buffer: encode into a rolling RAM/disk ring instead of a recording file.
    void SetReplayBufferMode(bool enabled);
    bool IsReplayBufferMode() const;
    bool SaveReplay();
    bool GetReplaySaveResult(uint32_t* outSeq, int32_t* outStatus, uint32_t* outDegradedFlags, char* pathBuf,
                             uint32_t pathCapacity) const;

    // Set Adapter LUID (call before Start or EncodeFrame)
    void SetAdapterLUID(int32_t low, int32_t high);

    bool EnsureDevice();  // EnsureDeviceOnce, retrying an encoder=auto choice whose real open failed

    int64_t GetExpectedFinalDurationUs() const;
    int64_t GetAssignedCfrFrameCount() const;
    int GetConfiguredFps() const;
    int64_t GetEncodedDurationUs() const;      // Get exact duration of encoded video in microseconds
    // Frames submitted to the encoder whose packets have not come back yet: the
    // encoder's own pipeline depth plus any backlog inside it. Thread-safe.
    uint64_t GetEncoderInFlightFrames() const;
    int64_t GetLastFrameEncodeTimeUs() const;  // Get duration of last frame encoding (excluding wait)
    int64_t GetLastFrameFenceWaitUs() const;   // Get duration of last fence wait (GPU wait)
    ce::media::MuxFlowSnapshotV1 GetMuxFlowSnapshot() const;  // Lock-free mux writer counters
    void SetOutputByteShare(double share);                    // Av1ShowExistingSession::SetByteShare
    bool CanRepeatLastFrame() const;
    // Drop all cached visual content used by RepeatLastFrame. Capture-source
    // transitions must call this before accepting frames from the new source,
    // otherwise a transient encode failure can repeat pixels from the retired
    // window/monitor while advancing the new source's CFR timeline.
    void ResetRepeatFrameCache();
    bool WasLastFrameDeferred() const;
    // Non-blocking completion test for an inject frame's shared fence. Answers
    // only from the fence the encode path already opened for the same transport
    // generation; it never duplicates or opens a handle. Returns 1 complete (or
    // no fence), 0 pending, -1 unknown.
    int32_t QueryInjectFrameCopyCompletion(HANDLE fenceHandle, uint64_t fenceValue, uint32_t sourcePid,
                                           uint32_t transportGeneration) const;
    // Declares the producer transport generation of the next inject frame. On a
    // change the opened shared textures and fence are dropped: a re-created
    // transport can reuse the numeric handle values the cache is keyed on.
    void SetInjectTransportGeneration(uint32_t transportGeneration);
    // Hands over the completion sequence of the GPU reads the last EncodeFrame
    // issued against the producer's shared texture. Encode accepts on CPU
    // submission, so the producer may only reuse the slot once
    // the pipeline's inject source-read sequencer reports the sequence complete. Returns false
    // when no read is outstanding.
    bool TakeSourceReadToken(uint64_t* sequence);
    // Teardown, with no encoder submit running: waits for outstanding reads.
    bool FinishSourceReads(DWORD timeoutMs);

    // Stores the source's cursor state; while a resized source is being fitted
    // into the locked geometry, the composited state is mapped onto the fitted
    // rectangle (fresh frames and CFR repeats alike).
    void SetCursorCaptureState(const ce::cursor::CaptureState& state);

    int AddAudioStream(const AudioConfig& config, AVCodecContext* audioCtx = nullptr, int track = -1);

    // Store audio config/context for deferred audio stream creation
    // For single audio source (backward compatible)
    void SetAudioContext(const AudioConfig& config, AVCodecContext* audioCtx);

    // For multiple audio sources - returns the track index
    int AddAudioContext(const AudioConfig& config, AVCodecContext* audioCtx, int track);

    // Get stream index for a specific audio track (-1, 0, 1, ...)
    // track -1 returns the first/default stream index (backward compatible)
    int GetAudioStreamIndex(int track = -1) const;

    // Get number of configured audio tracks
    int GetAudioTrackCount() const;

    // Clear audio contexts (needed if AudioEncoder recreates its context)
    void ClearAudioContexts();


    // Hint that the capture source prefers 10-bit encoding even if the
    // captured texture format is 8-bit (e.g. display runs at 10 bpc but
    // the WGC frame pool could not allocate an R10G10B10A2 pool).
    void SetSourcePrefers10Bit(bool prefer);

    // Which format a WGC/DXGI reservoir should retain for this source
    // (retained_frame_route.h); remembers the overlay blend precision.
    void ResolveRetainedFrameRoute(const MediaEngineRetainedFrameQuery& query, MediaEngineRetainedFrameRoute* route);

    // Suppress encoder-side cursor composition while the capture source's
    // frames already contain the cursor (DXGI duplication with a
    // software/composed cursor). Lock-free; toggled by the capture layer on
    // cursor-plane transitions to avoid a double cursor.
    void SetCursorCompositionSuppressed(bool suppressed);

private:
    friend struct VideoEncoderTestAccess;
    friend struct VideoEncoderScreenGrabTestAccess;
    MediaEngineInstance& instance;  // first member: the constructor initializes it first
    // Per-encoder state that used to be process-wide statics (video_encoder_diagnostics.h).
    VideoEncoderDiagnostics diagnostics;
    // Per-frame cursor draw decision: configured cursor inclusion minus the
    // runtime embedded-cursor suppression. Capability/init paths must keep
    // using captureCursor directly (suppression can flip mid-session).
    bool CursorCompositionActive() const;

    bool FaceCameraCompositionActive() const;

    bool DynamicOverlayRecompositionActive() const;
    ce::media::Av1RepeatOverlayState CurrentRepeatOverlayState() const;
    void ObserveFreshFrameDynamicOverlayPressure(ID3D11Texture2D* acceptedConvertedFrame);

    void BeginDeferredRecording();
    bool AdoptTextureDevice(ID3D11Texture2D* texture);
    void ReleaseInjectDeviceStateForScreenGrab();
    void ApplyGpuThreadPriority(int priority, const char* reason);
    void UpdateAdaptiveGpuThreadPriority(uint64_t nowMs, double encodeMs, bool encoderPressureActive);
    void ResetPacketTimelineDiagnostics();
    void RecordWrittenPacketTimeline(int streamIndex, int64_t pts, int64_t dts, int64_t duration, AVRational timeBase,
                                     uint32_t terminalDiscardSamples, int sampleRate, size_t packetBytes);
    void LogPacketTimelineSummary(int64_t finalDurationUs);
    uint64_t GetWrittenVideoPacketCount() const;
    bool FinalizeOutputPublication(int trailerResult, int closeResult, int64_t finalDurationUs);
    bool NormalizePacketColorMetadataIfNeeded(AVPacket* packet);
    bool IsLiveOutput() const;
    std::string OutputTargetForLog() const;
    void ArmOutputIoDeadline();
    void ClearOutputIoDeadline();
    void SetWriterFinalizePhase(uint32_t phase);
    // The writer thread registers a handle to itself so another thread can
    // break a blocking output write whose deadline passed (CancelSynchronousIo).
    void RegisterOutputIoThread();
    void UnregisterOutputIoThread();
    // Cancels the writer thread's blocked synchronous output I/O once its
    // deadline passed. Safe from any thread; a no-op while no deadline expired.
    bool CancelExpiredOutputIo(const char* context);
    void ConfigureLiveMuxTimestampOffset();
    int WriteInterleavedPacket(AVPacket* packet);
    int OpenOutputIo(AVDictionary** ioOptions);
    int CloseOutputIo();
    void CheckLocalOutputSpoolHealth();
    void ReportFirstFragment();
    void RequestOutputFailure(const char* operation, int errorCode);
    void RequestLiveOutputFailure(const char* operation, int errorCode);
    void RequestLocalOutputFailure(const char* operation, int errorCode);
    size_t ActiveQueueLimitBytes() const;
    static int InterruptOutputIo(void* opaque);
    // EncodeFrame phase helpers (keep EncodeFrame itself a semantic unit).
    bool ReinitForFormatModeChange(bool isHDR, bool wants10BitInput, int width, int height);
    bool HandleResolutionChange(int width, int height);
    bool OpenOutputAndWriteHeader();
    void LogFrameRateStats(int64_t timestamp, int fpsLogIntervalFrames);
    bool ResolveFrameInput(HANDLE sharedHandle, HANDLE fenceHandle, uint64_t fenceValue, uint32_t sourcePid,
                           int format, bool isShmem, int shmemSlot, ID3D11Texture2D** outBgraTex,
                           ID3D11Fence** outD3d11Fence);
    void AdoptSourceProcess(uint32_t sourcePid);
    // Null for a frame that names no fence; false (frame deferred) when it names one that cannot be opened.
    bool AcquireFrameFence(HANDLE fenceHandle, uint64_t fenceValue, uint32_t sourcePid, ID3D11Fence** outFence);
    ID3D11Fence* OpenFrameFence(HANDLE fenceHandle, uint32_t sourcePid, HRESULT* result);
    bool WaitForFrameFence(ID3D11Fence*& d3d11Fence, uint64_t fenceValue, ID3D11Texture2D* bgraTex,
                           FrameStats& stats, std::chrono::high_resolution_clock::time_point& afterFence, HANDLE inputFenceHandle, uint32_t sourcePid);
    bool ConvertFrameToYuv(ID3D11Texture2D* bgraTex, bool useDirectRgbPath, AVFrame** outFrame, FrameStats& stats,
                           std::chrono::high_resolution_clock::time_point& afterConvert, POINT origin);
    bool SubmitFrameForEncode(AVFrame* d3d11Frame, int64_t timestamp, int64_t effectiveStartPts,
                              std::chrono::high_resolution_clock::time_point frameStart,
                              std::chrono::high_resolution_clock::time_point afterOpen,
                              std::chrono::high_resolution_clock::time_point afterConvert,
                              std::chrono::high_resolution_clock::time_point afterFence, FrameStats& stats);
    // The one encoder submit/drain used by inject, screen-grab and repeat frames:
    // per-second send/receive/packet-latency timing, in-flight accounting and the
    // GPU-stage send bracket of `path`. `label` prefixes failure logs.
    bool SendFrameToEncoder(AVFrame* frame, ce::media::gpu_stage::Path path, const char* label, AVPacket* pkt,
                            int* packetCount, bool logPacketDebug = false);
    int DrainEncoderPackets(AVPacket* pkt, const char* label, bool logPacketDebug);
    void EmitVideoPacket(AVPacket* packet);
    // The actual submit. With the encoder device bridge (encoder_device_bridge.h)
    // the encoder thread runs it (encoder_submit_queue.h): it owns codecCtx's
    // send/receive between a recording's first frame and Stop().
    bool SendFrameNow(AVFrame* frame, const ce::media::Av1SubmitRates& rates,
                      const ce::media::gpu_stage::Path* probePath, const char* label, AVPacket* pkt, int* packetCount,
                      bool logPacketDebug);
    bool HandOffFrameToEncoder(AVFrame* frame, const ce::media::Av1SubmitRates& rates, ce::media::gpu_stage::Path path,
                               const char* label, bool logPacketDebug);
    void StartEncoderThread();
    bool EncoderPoolMayGrow();
    void StartOwnRateWork(const ce::video::OwnRateWork& wanted, ID3D11Texture2D* frameTexture, int framesWidth,
                          int framesHeight);
    void AttachQpMap(ce::media::QueuedEncoderFrame& entry);  // encoder thread
    void LogOwnRateWork();
    // Both end the encoder thread; the first sends what waits for it.
    void FlushPendingEncoderSubmits(const char* reason);
    void DropPendingEncoderSubmits(const char* reason);
    void FreeVideoCodecContext();
    void RetainEncoderInputFrame(const AVFrame* frame);  // encoder_input_retention.h
    bool CreateEncoderFramesContext(const ResolvedVideoFormat& format, int framesWidth, int framesHeight);
    // Releases hwFramesCtx/hwDeviceCtx/d3d11FramesCtx with the bridge they use.
    void ReleaseEncoderFramesContexts();
    // CE's view of an encoder pool frame: its work-device alias under the bridge.
    ID3D11Texture2D* EncoderFrameTexture(const AVFrame* frame);
    void LogEncoderPipelineDepth(int requestedSurfaces);
    void LogEncoderTimingWindow();
    void LogGpuStageTiming(ce::media::gpu_stage::Path path, bool flush = false);
    // Logs every path's partial GPU-stage window; call before the monitor resets.
    void FlushGpuStageTiming();
    void LogFramePerformance(const FrameStats& stats, double expectedFrameMs, int fpsLogIntervalFrames);

    std::function<void(AVPacket*)> onPacket;  // also called on the encoder thread
    AVFormatContext* fmtCtx;
    AVCodecContext* codecCtx;
    AVStream* stream;
    AVBufferRef* hwDeviceCtx;
    AVBufferRef* hwFramesCtx;
    AVBufferRef* d3d11DeviceCtx;
    AVBufferRef* d3d11FramesCtx;
    AVBufferRef* encoderDeviceCtx = nullptr;  // the bridge's encoder device; frames ctx parent when in use
    ce::media::EncoderDeviceBridge encoderBridge;
    bool encoderBridgeInUse = false;
    ce::video::OwnRateWork ownRateWork;             // what CE computes in NVENC's place, by the two below
    ce::media::EncoderBlockActivity blockActivity;  // adaptive quantization
    ce::media::EncoderFirstPass firstPass;          // multipass=qres
    ce::gpu_memory::EncoderGpuMemoryState gpuMemory;  // video_encoder_gpu_memory.cpp
    void LogGpuMemory(const char* stage, bool force);
    uint64_t EncoderPoolTextureBytes();
    ce::media::EncoderSubmitTelemetry submitTelemetry;
    ce::media::GpuTurnMonitor gpuTurns;  // the encoder thread's
    void ObserveGpuTurn(const ce::media::QueuedEncoderFrame& entry);
    void LogGpuTurns() const;
    ce::media::EncoderInputRetention encoderInputRetention;  // Media Foundation inputs until their packet
    ce::media::Av1ShowExistingSession av1Repeats;  // AV1 repeats without an encode (av1_show_existing_session.h)
    ce::media::AutoEncoderBinding autoEncoder;  // encoder=auto (video_encoder_auto.cpp)
    bool ResolveAutoEncoder(const char* site, bool retireCurrent = false);
    void ResolveEncoderTenBit(const char* site, bool input10Bit, bool hdrOutput);  // for bit_depth=auto
    bool ReinitWithSavedConfig(int frameWidth, int frameHeight);  // internal Init keeping autoEncoder
    bool EnsureDeviceOnce();
    bool ReplaceVideoCodecContext(const AVCodec* codec, const char* site);
    bool GiveUpMotionSearchForOpen();
    bool motionSearchGivenUp = false;  // the encoder did not open beside firstPass

    // Raw pointers for D3D11 Interop
    ID3D11Device5* d3d11Device;
    ID3D11DeviceContext4* d3d11Context;

    int32_t luidLow = 0;
    int32_t luidHigh = 0;

    std::atomic<bool> initDone{false};
    bool currentIsHDR = false;  // Track HDR state (thread-local to EncodeFrame mostly)
    bool currentUse10BitInput = false;
    std::atomic<bool> sourcePrefers10Bit_{false};  // Set by WGC when source display is >8 bpc
    std::atomic<bool> fileOpened{false};
    std::atomic<bool> recordingRequested{false};
    std::atomic<bool> isStopping = false;      // signaled by Stop()
    std::atomic<bool> flushRequested = false;  // signaled by Stop()
    std::atomic<bool> codecOpenFailed{false};  // Prevent infinite retry loop if codec fails to open
    bool qsvSurfaceMappingLogged = false;
    uint32_t qsvSurfaceMappingFailures = 0;
    bool packetColorMetadataLogged = false;
    std::atomic<bool> discardOutputRequested{false};
    std::atomic<bool> outputPublished{false};
    std::atomic<uint32_t> muxOutputErrorCount{0};
    std::atomic<uint32_t> colorMetadataDropCount{0};
    ce::log_meter::ChangeGate colorHeaderKeptLog;
    std::atomic<bool> cfrCoverageIncomplete{false};
    std::atomic<bool> lastStopFinalizeTimedOut{false};
    ce::video::OutputColorContract outputColor;  // committed while fileOpened
    std::atomic<bool> outputSpoolDegraded{false};
    bool liveOutput = false;
    std::atomic<bool> liveOutputFailed{false};
    std::atomic<bool> outputIoAbort{false};
    std::atomic<uint64_t> outputIoDeadlineMs{0};
    // Guards outputIoThread and orders deadline arm/clear against cancellation.
    std::mutex outputIoCancelMutex;
    HANDLE outputIoThread = nullptr;
    size_t liveQueueLimitBytes = 1024 * 1024;

    std::string colorConversion = "d3d11";  // "d3d11" or "auto"
    std::atomic<int64_t> startPts{-1};      // First frame PTS for relative timestamps
    VideoConfig savedConfig;                // Stored config for encoder options
    int width, height;                      // Currently configured encoder dimensions (may be scaled)
    int inputWidth = 0;                     // Captured frame dimensions (before scaling)
    int inputHeight = 0;
    int outputWidth = 0;  // Encoded output dimensions (after scaling)
    int outputHeight = 0;
    bool scalingEnabled = false;  // True if input != output dimensions
    bool captureCursor = true;    // Include mouse cursor in recording
    // Runtime cursor-composition suppression while source frames already contain the cursor.
    std::atomic<bool> cursorCompositionSuppressed{false};
    int gpuPriority = 0;  // GPU priority for encoder (-7 to 7)
    int currentGpuThreadPriority = 0;
    uint64_t gpuPriorityPressureSinceMs = 0;
    uint64_t gpuPriorityHealthySinceMs = 0;
    std::unique_ptr<CursorRenderer> cursorRenderer;  // GPU cursor compositing
    std::unique_ptr<FaceCameraRenderer> faceCameraRenderer;
    std::string outputFilename;
    ce::capture_output::ReservedCaptureOutput outputReservation;
    ce::media::FirstFragmentWatch firstFragmentWatch;  // writer thread, armed before the file counts as open
    ce::mux::ResilientOutputSink outputSink;
    std::unique_ptr<ce::media::VideoEncoderReplayState> replayState;  // video_encoder_replay.h

    // Audio stream support (deferred creation after video stream)
    // Single source backward compatibility
    AudioConfig savedAudioConfig;
    AVCodecContext* savedAudioCodecCtx = nullptr;
    int audioStreamIndex = -1;

    // Multi-audio stream support
    struct AudioStreamContext {
        AudioConfig config;
        AVCodecContext* codecCtx = nullptr;
        int streamIndex = -1;
        int track = 0;  // Target track number
    };
    std::vector<AudioStreamContext> audioContexts;

    // Frame counters for recording diagnostics. In CFR mode the capture thread now
    // owns drop/repeat decisions, so encoder-side skip/dup counts should normally
    // stay at zero.
    int64_t nextOutputTime_ms = -1;    // Next time we should output a frame (ms)
    int64_t outputFrameCount = 0;      // Number of frames output to encoder
    int64_t inputFrameCount = 0;       // Number of frames received from hook
    int64_t skippedFrameCount = 0;     // Encoder-side skips
    int64_t duplicatedFrameCount = 0;  // Encoder-side duplicates
    int64_t overlayAwareRepeatRenderCount = 0;  // Re-rendered from uncomposited RGB source
    ce::capture_policy::CfrDynamicOverlayRepeatState dynamicOverlayRepeatState{};
    ce::media::Av1RepeatOverlayState lastSubmittedRepeatOverlayState{};  // the overlay of the frame NVENC got last

    // Cached shared textures (avoid reopening every frame)
    // Octo-buffered support (8 textures to prevent overwrite race)
    ID3D11Texture2D* cachedSharedTextures[SHARED_TEXTURE_SLOT_COUNT] = {};
    HANDLE cachedTextureHandles[SHARED_TEXTURE_SLOT_COUNT] = {};
    // Producer transport generation the cached textures/fence were opened for.
    uint32_t cachedTransportGeneration = 0;
    HANDLE cachedFenceHandle = nullptr;
    ID3D11Fence* cachedD3D11Fence = nullptr;
    // Event query ended after the last GPU read of an inject source texture,
    // reserved before the reads and recreated per device; outstanding markers
    // are polled on the encoder thread only (source_read_markers.h).
    static constexpr DWORD kSourceReadTeardownTimeoutMs = 2000;
    ID3D11Query* sourceReadQuery = nullptr;
    ID3D11Device* sourceReadQueryDevice = nullptr;
    std::deque<ce::media::SourceReadMarker> outstandingSourceReads;
    uint64_t pendingSourceReadSequence = 0;
    bool sourceReadMarkerLogged = false;
    bool PrepareSourceReadCompletion();
    void SignalSourceReadCompletion();
    void PollSourceReadCompletion();
    void ReleaseSourceReadQueries();
    ce::frame_fence::RemovedTransport removedFrameTransport;
    uint32_t cachedSourcePid = 0;

    // This device's views of the pipeline's exported input textures (MediaEngineInstance::encoderTextures),
    // which a Vulkan producer renders into directly. Reset wherever d3d11Device is released.
    ce::media::ExportedTextureViews exportedTextureViews;

    // The session's view of the shared memory layout (SHMEM capture fallback, encoder textures, publications);
    // The instance retargets one route shared by the engine and encoder; publications are fenced.
    ce::RecordingMemory& pSharedMem;

    std::atomic<uint64_t> lastEncoderOverloadTickMs{0};
    std::atomic<uint64_t> lastMuxOverloadTickMs{0};
    std::atomic<int64_t> encodedDurationUs{0};  // Authoritative encoded video end
    std::atomic<uint32_t> currentQueuePackets{0};
    std::atomic<uint32_t> peakQueueBytes{0};
    std::atomic<uint32_t> peakQueuePackets{0};
    std::atomic<uint32_t> muxBackpressureCount{0};
    std::atomic<uint32_t> muxBackpressureWaitUs{0};
    std::atomic<uint32_t> muxBackpressureMaxWaitUs{0};
    // Queue-pressure early warning. Tracker and window baseline: queueMutex.
    struct MuxPressureWindow {
        ce::mux::MuxWriterWindowRates rates;
        uint64_t windowMs = 0;
        uint32_t maxWriteUs = 0;
    };
    ce::mux::MuxQueuePressureTracker muxQueuePressure;
    uint64_t muxEnqueuedBytesTotal = 0;
    uint64_t muxPressureWindowStartMs = 0;
    uint64_t muxPressureWindowEnqueuedBytes = 0;
    uint64_t muxPressureWindowWrittenBytes = 0;
    uint64_t muxPressureWindowBusyUs = 0;
    std::atomic<uint64_t> muxEnqueuedPayloadBytes{0};  // GetMuxFlowSnapshot's lock-free view
    ce::mux::MuxWriterActivityTracker muxWriterActivity;
    ce::mux::SlowMuxWriteLog slowMuxWrites;  // writer thread; reset before it starts
    std::atomic<uint32_t> packetDurationClampCount{0};
    std::atomic<uint32_t> negativePtsCount{0};
    std::atomic<uint32_t> nonMonotonicPtsCount{0};
    std::vector<ce::mux::PacketTimelineStats> writtenPacketTimelines;
    ce::mux::WrittenBitrateMeter videoBitrate;
    ce::mux::PacketOrderCheck videoPacketOrder;
    int audioWriteLogCount = 0;
    std::atomic<int64_t> lastMuxerVideoPtsUs{0};

    // Frame counting and logging state (was static, now members for proper reset)
    int encodeFrameCounter = 0;         // Frames encoded in current recording
    int64_t lastAssignedVideoPts = -1;  // Last input frame PTS assigned to encoder
    // Instance-owned so capture threads read them without the codec lock.
    std::atomic<int64_t>& lastEncodeTimeUs;  // Duration of last frame encoding (pure encode time)
    std::atomic<int64_t>& lastFenceWaitUs;   // Duration of last fence wait
    int64_t encoderPipelineInFlight = 0;  // effective in-flight depth after open (0: unknown)
    // When the GPU ran the copy/convert each encoder submit consumes; see encoder_gpu_stage_probe.h.
    ce::media::gpu_stage::Monitor gpuStageMonitor;
    std::atomic<bool> lastFrameDeferred{false};

    // Cached copy of the most recently encoded video frame *after* all
    // conversion/compositing. Repeating this texture produces a true duplicate
    // even when source shared-handle slots have already been reused.
    ID3D11Texture2D* repeatFrameTexture = nullptr;
    // Spare cache texture filled before the encoder submit and swapped in after
    // it (StageRepeatFrameTexture); the source pointers are valid for the
    // current frame only (EndRepeatFrameStage).
    ID3D11Texture2D* stagedRepeatFrameTexture = nullptr;
    ID3D11Texture2D* stagedRepeatFrameSource = nullptr;
    ID3D11Texture2D* repeatFrameCachedFromStage = nullptr;
    ID3D11Texture2D* repeatSourceFrameTexture = nullptr;
    ID3D11Texture2D* pendingRepeatSourceFrameTexture = nullptr;
    bool pendingRepeatSourceFrameValid = false;
    bool repeatSourceNeedsOverlayRecompose = false;
    uint32_t repeatSourceFrameWidth = 0;
    uint32_t repeatSourceFrameHeight = 0;
    bool repeatSourceFrameIsHDR = false;
    int repeatSourceCaptureOriginX = 0;
    int repeatSourceCaptureOriginY = 0;
    bool repeatSourceCacheFailureLogged = false;
    bool repeatSourceRenderTargetFallbackLogged = false;
    bool repeatOverlayRecomposeFallbackLogged = false;
    bool repeatSourceCacheKeyedMutexLogged = false;
    uint64_t repeatSourceCacheKeyedAcquireFailCount = 0;

    bool CacheRepeatSourceFrameTexture(ID3D11Texture2D* sourceTexture, uint32_t frameWidth, uint32_t frameHeight,
                                       bool isHDR, int captureOriginX, int captureOriginY);
    bool StageRepeatSourceFrameTexture(ID3D11Texture2D* sourceTexture);
    void CommitStagedRepeatSourceFrameTexture(uint32_t frameWidth, uint32_t frameHeight, bool isHDR,
                                              int captureOriginX, int captureOriginY);
    void DiscardStagedRepeatSourceFrameTexture();
    void InvalidateRepeatSourceFrameTexture();
    bool PopulateD3D11FrameFromRepeatSource(AVFrame* d3d11Frame);

    int64_t lastLogFrameCount = 0;  // Last frame count when we logged FPS
    bool needsCounterReset = true;  // Signals start of new recording
    int64_t qpcFrequency = 0;       // Cached QPC frequency

    // Debug counters for WriteFrame (member vars to support multi-recording)
    int audioPacketCount = 0;
    int videoPacketCount = 0;
    int vidDebugCount = 0;
    int asyncWriteErrorCount = 0;  // replaces static writeErrorCount in AsyncWriteLoop

    EncoderPacketStats packetStats;

    // D3D11 Video Processor for GPU-accelerated BGRA → NV12 conversion
    ID3D11VideoDevice* videoDevice = nullptr;
    ID3D11VideoContext* videoContext = nullptr;
    ID3D11VideoContext1* videoContext1 = nullptr;
    ID3D11VideoProcessor* videoProcessor = nullptr;
    ID3D11VideoProcessorEnumerator* videoProcessorEnum = nullptr;

    // Output views are cached per AVHWFrame texture/subresource. The AVFrame
    // owns the texture for the complete NVENC in-flight lifetime; the view only
    // avoids recreating the VideoProcessor binding whenever the pool recycles it.
    struct CachedVideoProcessorOutputView {
        ID3D11Texture2D* texture = nullptr;
        UINT arraySlice = 0;
        ID3D11VideoProcessorOutputView* view = nullptr;
    };
    std::vector<CachedVideoProcessorOutputView> outputViewCache;

    // HDR bypasses driver-owned RGB/PQ color conversion. Plane-specific RTVs
    // write the AVHWFrame P010 texture directly and remain cached with the
    // encoder-owned texture pool just like VideoProcessor output views.
    struct CachedHdrP010OutputViews {
        ID3D11Texture2D* texture = nullptr;
        UINT arraySlice = 0;
        ID3D11RenderTargetView1* lumaView = nullptr;
        ID3D11RenderTargetView1* chromaView = nullptr;
    };
    std::vector<CachedHdrP010OutputViews> hdrP010OutputViewCache;

    // BGRA staging texture for VideoProcessor input compatibility
    ID3D11Texture2D* bgraStagingTexture = nullptr;
    ID3D11Texture2D* shmemUploadTexture = nullptr;

    ID3D11VideoProcessorInputView* inputView = nullptr;
    bool videoProcessorInit = false;          // conversion geometry ready
    bool videoProcessorObjectsReady = false;  // VP objects exist (fallback path only)

    // Fullscreen copy shader reused for RGBA→BGRA and FP16→RGB10A2
    ID3D11VertexShader* swapRBShaderVS = nullptr;
    ID3D11PixelShader* swapRBShaderPS = nullptr;
    ID3D11PixelShader* hdrP010LumaPS = nullptr;
    ID3D11PixelShader* hdrP010ChromaPS = nullptr;
    ID3D11PixelShader* sdrYuvLumaPS = nullptr;    // SDR NV12/P010 (video_encoder_convert_yuv.cpp)
    ID3D11PixelShader* sdrYuvChromaPS = nullptr;
    bool sdrYuvShaderLogged = false;
    bool sdrYuvFallbackLogged = false;
    bool sdrYuvShaderFailed = false;
    ce::video_scale::FrameScaler frameScaler;  // output scaling (scale_kernel.h)
    SampleableSourceCopy sampleableSourceCopy;
    ce::log_meter::ChangeGate shaderRouteRefusalLog{30000};
    ID3D11SamplerState* swapRBSampler = nullptr;
    ID3D11SamplerState* hdrP010Sampler = nullptr;
    ID3D11Buffer* swapRBShaderCB = nullptr;
    ID3D11Texture2D* swapRBTexture = nullptr;
    ID3D11RenderTargetView* swapRBTextureRTV = nullptr;
    uint32_t swapRBTexWidth = 0;
    uint32_t swapRBTexHeight = 0;
    // Mid-recording source size changes (ce::encode_geometry): the frame
    // geometry is locked when the output opens, and a resized source is fitted
    // into it here.
    uint32_t lockedGeometryWidth = 0;
    uint32_t lockedGeometryHeight = 0;
    ID3D11Texture2D* geometryFitTexture = nullptr;
    ID3D11RenderTargetView* geometryFitRTV = nullptr;
    DXGI_FORMAT geometryFitFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t lastFittedSourceWidth = 0;
    uint32_t lastFittedSourceHeight = 0;
    ID3D11Texture2D* rgb10IntermediateTexture = nullptr;
    ID3D11RenderTargetView* rgb10IntermediateRTV = nullptr;
    uint32_t rgb10IntermediateWidth = 0;
    uint32_t rgb10IntermediateHeight = 0;
    ID3D11Texture2D* vpInputFp16Staging = nullptr;
    ID3D11RenderTargetView* vpInputFp16StagingRTV = nullptr;
    uint32_t vpInputFp16StagingW = 0;
    uint32_t vpInputFp16StagingH = 0;
    bool swapRBShaderCreated = false;

    // Per-recording log flags (reset each recording via CleanupVideoProcessor)
    bool vpFirstCallLogged = false;
    bool vpDeviceCompareLogged = false;
    bool vpInputViewLogged = false;
    bool vpFp16CompatLogged = false;
    bool vpColorContractLogged = false;
    bool hdrP010DirectLogged = false;
    ce::log_meter::ChangeGate hdrToSdrLog;
    SdrWhiteLevel sdrWhiteLevel;
    float sdrWhiteNits = SdrWhiteLevel::kUnknownNits;  // for the frame being converted
    bool sourceIsAbsoluteHdr = false;  // SetSourceIsAbsoluteHdr
    ce::hdr_tonemap::ToneMapParams ToneMapFor(ce::video_format::RgbColorTransform transform) const;
    enum class Fp16VpInputStrategy {
        kUnknown,
        kUseStaging,
        kUseRgb10Compat,
    };
    Fp16VpInputStrategy fp16VpInputStrategy = Fp16VpInputStrategy::kUnknown;

    bool use10BitPipeline = false;  // Set when input is 10-bit/HDR

    // Transactional RGB overlay regions (overlay_source_restore.h).
    using CursorSourceRestore = OverlaySourceRestore;
    using FaceCameraSourceRestore = OverlaySourceRestore;
    ID3D11Texture2D* cursorRestoreTexture = nullptr;
    ID3D11Texture2D* cursorCompositeTexture = nullptr;
    bool cursorPrecompositionLogged = false;
    bool cursorFullCopyFallbackLogged = false;
    uint32_t cursorPrecompositionFailureLogs = 0;
    ce::cursor::CaptureState cursorCaptureState;
    ce::cursor::CaptureState rawCursorCaptureState;
    // Active letterbox of the most recent fresh frame (ce::encode_geometry).
    bool geometryFitActive = false;
    int32_t geometryFitX = 0;
    int32_t geometryFitY = 0;
    int32_t geometryFitW = 0;
    int32_t geometryFitH = 0;
    uint32_t geometryFitSourceWidth = 0;
    uint32_t geometryFitSourceHeight = 0;
    void ApplyGeometryFitToCursorState();
    ID3D11Texture2D* faceCameraRestoreTexture = nullptr;
    ID3D11Texture2D* faceCameraCompositeTexture = nullptr;
    bool faceCameraPrecompositionLogged = false;
    bool faceCameraFullCopyFallbackLogged = false;
    uint32_t faceCameraPrecompositionFailureLogs = 0;
    // Retained NV12/P010 WGC/DXGI input (video_encoder_retained_yuv.cpp).
    RetainedYuvOverlays retainedYuv;
    bool UnpackRetainedP010(ID3D11Texture2D* input, ID3D11Texture2D* output, UINT outputSlice, UINT slotWidth,
                            UINT slotHeight);
    bool ConvertRetainedYuvFrame(ID3D11Texture2D* input, AVFrame* outputFrame, bool overlayCursor, int captureOriginX,
                                 int captureOriginY, uint64_t keyedMutexAcquireKey);
    void LogRetainedYuvLayerFailure(const char* overlay, const RECT& rect);
    void CleanupRetainedYuvResources();

    bool PrepareVideoProcessorCursorInput(ID3D11Texture2D* source, bool overlayCursor, CursorSourceRestore* restore,
                                          ID3D11Texture2D** preparedSource);
    bool PrepareVideoProcessorFaceCameraInput(ID3D11Texture2D* source, FaceCameraSourceRestore* restore,
                                              ID3D11Texture2D** preparedSource);
    bool CompositeFaceCameraOntoRgb(ID3D11Texture2D* target, FaceCameraColorMode colorMode, float paperWhiteNits);
    int64_t FaceCameraContentQpc() const;
    void EnsureFaceCameraStarted();
    void StopFaceCamera();
    void CleanupFaceCameraCompositionResources();
    void CleanupCursorCompositionResources();
    bool ConfigureAndOpenCodec();
    AVFrame* PrepareEncoderInputFrame(AVFrame* d3d11Frame);
    bool ShouldEncodeHdrOutput() const;
    void UpdateSdrWhiteLevelForCaptureArea(int originX, int originY, UINT captureWidth, UINT captureHeight);
    bool ShouldUse10BitOutput(bool input10Bit, bool hdrOutput) const;
    bool ShouldUse10BitOutput() const;

    void CleanupResources();

    bool InitVideoProcessor();
    bool EnsureVideoProcessorObjects();
    void CleanupVideoProcessor();
    AVPixelFormat GetActiveD3D11SwFormat() const;
    bool PrepareD3D11TextureForEncode(ID3D11Texture2D* srcTexture, ID3D11Texture2D* dstTexture, bool overlayCursor,
                                      int captureOriginX = 0, int captureOriginY = 0,
                                      bool allowCursorHandleVisibilityFallback = false,
                                      uint64_t keyedMutexAcquireKey = 0);
    bool ConvertBGRAtoNV12(ID3D11Texture2D* bgraTexture, AVFrame* outputFrame, bool overlayCursor = false,
                           bool allowDirectInputView = true, int captureOriginX = 0, int captureOriginY = 0,
                           uint64_t keyedMutexAcquireKey = 0);
    bool CacheRepeatFrameTexture(ID3D11Texture2D* sourceTexture);
    bool EnsureRepeatCacheTexture(ID3D11Texture2D*& texture, ID3D11Texture2D* sourceTexture);
    bool StageRepeatFrameTexture(ID3D11Texture2D* convertedFrame);
    void EndRepeatFrameStage();
    void ReleaseStagedRepeatFrameTexture();
    // Ends the frame's repeat-cache stage on every exit of a submit path.
    struct RepeatFrameStageScope {
        VideoEncoder* encoder;
        ~RepeatFrameStageScope() { encoder->EndRepeatFrameStage(); }
    };
    bool EnsureSwapRBShader();
    // The encoder's conversion shaders as the shared rgb_yuv_draw kernels.
    ce::video_color::RgbYuvDrawKernels ConversionDrawKernels() const;
    // A source that changes after the output opened (encode_geometry_policy.h). FitSourceToLockedGeometry returns true
    // with *fitted == nullptr when the source already matches; *fitted is an owned reference otherwise.
    bool FitSourceToLockedGeometry(ID3D11Texture2D* source, ID3D11Texture2D** fitted);
    void ReleaseGeometryFitResources();
    void CommitOutputContract();  // the output is open
    void ReleaseOutputContract();
    void AdoptSourceColor(const char* route, bool sourceIsHdr, bool sourceIs10Bit);
    CachedHdrP010OutputViews* GetYuvPlaneOutputViews(ID3D11Texture2D* output, UINT outputArraySlice,
                                                     const char* logPrefix);
    // Every RGB source to NV12/P010 with CE's shaders (shader_conversion_route.h).
    bool ConvertRgbWithShaders(ID3D11Texture2D* source, ID3D11Texture2D* output, UINT outputArraySlice,
                               bool outputIsHDR);
    ID3D11Texture2D* RenderFullscreenCopy(ID3D11Texture2D* input, uint32_t w, uint32_t h, DXGI_FORMAT inputSrvFormat,
                                          DXGI_FORMAT outputFormat, ID3D11Texture2D*& cachedTexture,
                                          ID3D11RenderTargetView*& cachedRTV, uint32_t& cachedWidth,
                                          uint32_t& cachedHeight, const char* logPrefix,
                                          ce::video_format::RgbColorTransform colorTransform =
                                              ce::video_format::RgbColorTransform::kNone);
    ID3D11Texture2D* SwapRBChannels(ID3D11Texture2D* input, uint32_t w, uint32_t h);

    // ASYNC PACKET WRITER
    // Decouples file I/O from the capture thread to prevent stalls on network
    // drives or slow disks.
    std::thread writerThread;
    // Bounded "has the writer finished?" checks go through this future rather
    // than a Win32 handle from std::thread::native_handle(). native_handle_type
    // is only HANDLE under the Win32 threading model; MinGW toolchains built
    // against winpthreads hand back a pthread_t, which is not a thread handle
    // and cannot be waited on with WaitForSingleObject.
    std::future<void> writerFinished;
    std::mutex packetWriteMutex;  // WriteFrame's own state; taken before queueMutex
    std::queue<AVPacket*> packetQueue;
    std::mutex queueMutex;
    std::condition_variable queueCV;
    std::atomic<bool> writerRunning = false;
    std::atomic<bool> writerFinalizeTimedOut = false;
    std::atomic<uint32_t> writerFinalizePhase = 0;
    // Advanced whenever the writer completes a bounded output operation or
    // enters a new finalize phase; Stop() waits while it keeps moving.
    std::atomic<uint64_t> writerProgressCount = 0;
    std::atomic<bool> writerFinalizeSlowWarningLogged = false;
    std::atomic<size_t> currentQueueBytes = 0;

    // A full queue holds the encoder back; packets are never dropped.
    const size_t MAX_QUEUE_BYTES = 512 * 1024 * 1024;

    void AsyncWriteLoop();
    void PublishRuntimeState();
    void ResetMuxQueuePressure();
    MuxPressureWindow TakeMuxPressureWindowLocked(uint64_t nowMs);
    void LogMuxQueuePressure(const ce::mux::MuxQueuePressureUpdate& update, const MuxPressureWindow& window,
                             size_t queuedBytes, uint32_t queuedPackets, size_t limitBytes);
    void ObserveMuxWrite(size_t packetBytes, uint64_t fileBytes, uint64_t writeUs);
    void LogSlowMuxWrites(const ce::mux::SlowMuxWriteReport& report) const;

    // Last, so that its thread ends before anything it uses is destroyed.
    ce::media::EncoderSubmitQueue submitQueue;
};

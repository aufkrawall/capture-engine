#pragma once

// Replay Buffer support for VideoEncoder (video_encoder_replay.cpp): the rolling ce::mux::ReplayBuffer
// ring, the asynchronous clip save and the live telemetry publication. It lives here rather than in
// video_encoder.h so that header stays under the source-file line ceiling.

#include "common/capture/recording_memory.h"
#include "common/config/config.h"
#include "mediaengine/mux/replay_buffer.h"

#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace ce::media {

// One encoder's replay state. `mutex` guards the ring pointer and the completed-save record so the
// async save worker, the writer thread and the querying controller never observe a half-replaced ring.
struct VideoEncoderReplayState {
    struct SaveResult {
        uint32_t sequence = 0;       // 0 until the first save completed
        int32_t status = 0;          // 0 = saved, -12 = failed
        uint32_t degradedFlags = 0;  // ce::capture_policy::kRecordingHealthFlag* bits
        std::string outputPath;      // UTF-8
    };

    std::atomic<bool> enabled{false};
    std::unique_ptr<ce::mux::ReplayBuffer> buffer;  // guarded by mutex
    std::mutex mutex;
    // Guards the save worker alone (thread, future, in-flight flag). The worker itself never takes it, and
    // no path takes it while holding `mutex`, so a save can never race a snapshot or a teardown.
    std::mutex saveMutex;
    std::thread saveThread;
    std::future<void> saveFinished;
    std::atomic<bool> saveInFlight{false};
    SaveResult lastResult;                     // guarded by mutex
    std::atomic<uint64_t> lastTelemetryMs{0};  // the writer thread publishes, the teardown clears
    std::atomic<bool> storageWriteErrorLogged{false};
    bool staleDiskBuffersCleaned = false;
    // What replay mode takes over from the session and gives back when the mode ends
    // (video_encoder_configure.cpp, SetReplayBufferMode): a later live-stream or file session of the same
    // encoder must not inherit the ring's output route or its forced keyframe interval.
    int preReplayKeyframeInterval = 0;
    bool preReplayLiveOutput = false;
    bool keyframeIntervalOverridden = false;

    // Joins a still-running save worker so no ring outlives its reader.
    ~VideoEncoderReplayState();
};

// The state a VideoEncoder keeps for replay mode, created on first use.
VideoEncoderReplayState& EnsureReplayState(std::unique_ptr<VideoEncoderReplayState>& slot);
bool IsReplayModeActive(const VideoEncoderReplayState* state);

// Canonical high-precision stream timebases for a ring (video 1/1e6, audio 1/sample_rate), where a
// written file header would otherwise have rewritten them.
bool PrepareReplayStreams(AVFormatContext* fmtCtx, int videoStreamIndex);

// Builds the ring for this session's streams and logs the resolved budgets. Only disk mode touches the
// filesystem: it creates the buffer directory and removes chunks left by dead processes.
bool ConfigureReplayRing(VideoEncoderReplayState& state, const VideoConfig& config, AVFormatContext* fmtCtx,
                         int videoStreamIndex, uint32_t width, uint32_t height, uint32_t audioTrackCount);

bool PushReplayPacket(VideoEncoderReplayState& state, const AVPacket* packet);

// Republishes buffered duration/bytes/trim flag to the runtime state, at most every 250 ms unless `force`.
void PublishReplayTelemetry(VideoEncoderReplayState& state, ce::RecordingMemory& sharedMem, bool force);

// Takes the snapshot, publishes "saving", and remuxes it on a background thread. False when replay mode is
// inactive, a save is already in flight, or no complete keyframe GOP is buffered yet.
bool StartReplaySave(VideoEncoderReplayState& state, const VideoConfig& config, ce::RecordingMemory& sharedMem);
bool ReadReplaySaveResult(VideoEncoderReplayState& state, uint32_t* outSeq, int32_t* outStatus,
                          uint32_t* outDegradedFlags, char* pathBuf, uint32_t pathCapacity);

// Joins the save worker in bounded time; false when it is still running after `timeoutMs`.
bool JoinReplaySaveWorker(VideoEncoderReplayState& state, uint64_t timeoutMs);

// Frees every buffered packet and temporary disk chunk and clears the live telemetry.
void ResetReplayRing(VideoEncoderReplayState& state, ce::RecordingMemory& sharedMem);

}  // namespace ce::media

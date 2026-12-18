#include "mediaengine_internal.h"

#include "mediaengine/mux/track_title.h"


void MediaEngine::SyncAudioToFirstVideoFrame(int64_t startQpcMs, int64_t startQpc100ns) {
        audioSyncPending.store(true, std::memory_order_release);
        recordingStartSystemQPCMs.store(startQpcMs, std::memory_order_release);
        recordingStartSystemQpc100ns.store(startQpc100ns, std::memory_order_release);
        const uint64_t generation = audioResetRequestedGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        DLL_Log(
            "[A/V START] Shared startup reset issued: generation=%llu startMs=%lld startQpc100ns=%lld "
            "sources=%zu worker=%d",
            static_cast<unsigned long long>(generation), startQpcMs, startQpc100ns, audioSources.size(),
            audioRunning.load(std::memory_order_acquire) ? 1 : 0);
        audioDrainCv.notify_all();

        bool resetAppliedByWorker = false;
        if (audioRunning.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(audioDrainMutex);
            audioDrainCv.wait(lock, [this, generation]() {
                return audioResetAcknowledgedGeneration.load(std::memory_order_acquire) >= generation ||
                       !audioRunning.load(std::memory_order_acquire);
            });
            resetAppliedByWorker = audioResetAcknowledgedGeneration.load(std::memory_order_acquire) >= generation;
        }
        if (!resetAppliedByWorker) {
            ApplyAudioTimelineReset(generation, startQpcMs);
            audioResetAcknowledgedGeneration.store(generation, std::memory_order_release);
        }

        ResetAudioPullStateForRecording();
        audioResetCommittedGeneration.store(generation, std::memory_order_release);
        audioSyncPending.store(false, std::memory_order_release);
        audioDrainCv.notify_all();
        DLL_Log("[A/V START] Shared startup reset committed: generation=%llu routeAcks=%zu encoderAndPullState=ready",
                static_cast<unsigned long long>(generation), audioSources.size());

}


bool MediaEngine::Init(const AppConfig* config) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        DLL_Log("MediaEngine::Init starting");

        // Initialize QPC Frequency
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpcFreq = f.QuadPart;
        DLL_Log("MediaEngine: Trusted QPC Frequency: %lld", qpcFreq);

        this->config = *config;
        trackAudioFormats = ResolveTrackAudioFormats(*config);
        DLL_Log("[AVSyncAuto] engine_config: resolvedRenderLatencyMs=%.3f confidence=%s reason=%s usedAudioProbe=%d",
                static_cast<double>(this->config.avSyncResolvedRenderLatencyMs), this->config.avSyncConfidence.c_str(),
                this->config.avSyncReason.c_str(), this->config.avSyncUsedAudioProbe ? 1 : 0);

        // Setup Video (Alloc Only) - skip for audio-only
        if (audioOnly) {
            DLL_Log("MediaEngine::Init audio-only mode - skipping VideoEncoder");
            videoEnc = nullptr;
            if (replayBuffer) {
                // No video encoder exists to buffer into: drop the mutually exclusive replay request here so a
                // later autostart cannot believe it is buffering.
                replayBuffer = false;
                DLL_Log("[ReplayBuffer] Audio-only mode excludes replay buffering; replay request dropped");
            }
            InitAudioOnlyMuxer(config);
        } else {
            DLL_Log("MediaEngine::Init creating VideoEncoder");
            videoEnc = std::make_unique<VideoEncoder>(instance);
            // The replay latch is applied before VideoEncoder::Init so the session configures its replay
            // keyframe interval and never opens a file. MediaEngine_SetReplayBuffer can latch it before this
            // engine (or its encoder) exists, which is exactly why it is re-applied here.
            if (replayBuffer)
                videoEnc->SetReplayBufferMode(true);
            DLL_Log("MediaEngine::Init calling VideoEncoder::Init");
            bool vRes = videoEnc->Init(config->video, 0, 0, config->video.fps,
                                       [this](AVPacket* pkt) { this->WritePacket(pkt); });
            if (!vRes) {
                DLL_Log("MediaEngine::Init VideoEncoder init failed");
                return false;
            }
            DLL_Log("MediaEngine::Init VideoEncoder initialized OK");
        }

        // Setup Audio Sources (supports multiple: system audio, microphone, etc.)
        DLL_Log("MediaEngine::Init audio sources count=%d", (int)config->audioSources.size());
        const auto trackToEncoder = BuildAudioSources(*config, [this](AVPacket* pkt) { this->WritePacket(pkt); });

        DLL_Log("MediaEngine::Init complete. Audio sources: %zu, unique tracks: %zu", audioSources.size(),
                trackToEncoder.size());

        // Audio-only: create muxer streams for each audio track
        if (audioOnly && audioOnlyFmtCtx) {
            std::map<int, std::string> titles;
            for (const AudioSource& source : audioSources)
                titles[source.track] = source.config.trackTitle;
            for (auto& kv : trackToEncoder) {
                int track = kv.first;
                AudioEncoder* enc = kv.second;
                AVStream* stream = avformat_new_stream(audioOnlyFmtCtx, enc->GetCodecContext()->codec);

                if (stream) {
                    stream->id = track;
                    stream->time_base = enc->GetCodecContext()->time_base;
                    stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
                    avcodec_parameters_from_context(stream->codecpar, enc->GetCodecContext());
                    ce::mux::SetTrackTitle(audioOnlyFmtCtx, stream, titles[track]);
                    DLL_Log("MediaEngine: Created audio-only muxer stream for track %d (stream idx %d, '%s')", track,
                            stream->index, titles[track].c_str());
                }
            }
        }

        return true;

}

// Replay Buffer mode is a video-encoder output mode: the ring replaces the recording file. Audio-only
// recording has no video encoder to buffer, so the two modes are mutually exclusive.
void MediaEngine::SetReplayBuffer(bool enabled) {
    std::lock_guard<std::recursive_mutex> lock(muxMutex);
    if (replayBuffer == enabled)
        return;
    // The mode only changes between sessions. Accepting a change mid-session would leave this latch and the
    // encoder's own mode disagreeing, and a stop would then take the replay branch on a live recording and
    // drop its published output path.
    if (recording) {
        DLL_Log(
            "[ReplayBuffer] WARNING: refused to change replay buffer mode to %s while a recording is active; it "
            "applies to the next session",
            enabled ? "enabled" : "disabled");
        return;
    }
    if (videoEnc) {
        videoEnc->SetReplayBufferMode(enabled);
        if (videoEnc->IsReplayBufferMode() != enabled) {
            // The encoder still owns a session and refused the switch: the latch follows the encoder, never
            // the request, so a stop can never take the replay branch on a live recording.
            replayBuffer = videoEnc->IsReplayBufferMode();
            DLL_Log("[ReplayBuffer] Encoder refused the mode change mid-session; pipeline latch stays %s",
                    replayBuffer ? "enabled" : "disabled");
            return;
        }
    }
    replayBuffer = enabled;
    if (enabled && audioOnly) {
        audioOnly = false;
        DLL_Log("[ReplayBuffer] Replay buffer mode clears audio-only recording");
    }
    DLL_Log("[ReplayBuffer] Pipeline replay buffer mode %s", enabled ? "enabled" : "disabled");
}

bool MediaEngine::SaveReplay() {
    if (!videoEnc) {
        DLL_Log("[ReplayBuffer] Clip save refused: the pipeline has no video encoder");
        return false;
    }
    if (audioOnly) {
        DLL_Log("[ReplayBuffer] Clip save refused: this recording is audio-only");
        return false;
    }
    return videoEnc->SaveReplay();
}

bool MediaEngine::GetReplaySaveResult(uint32_t* outSeq, int32_t* outStatus, uint32_t* outDegradedFlags, char* pathBuf,
                                      uint32_t pathCapacity) const {
    if (!videoEnc) {
        if (outSeq)
            *outSeq = 0;
        if (outStatus)
            *outStatus = 0;
        if (outDegradedFlags)
            *outDegradedFlags = 0;
        if (pathBuf && pathCapacity > 0)
            pathBuf[0] = '\0';
        return false;
    }
    return videoEnc->GetReplaySaveResult(outSeq, outStatus, outDegradedFlags, pathBuf, pathCapacity);
}

#include "mediaengine_internal.h"

#include "common/config/live_stream_config.h"


void MediaEngine::SetSourcePrefers10BitHint(bool prefer10Bit) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        if (videoEnc) {
            DLL_Log("[VideoEncoder] SetSourcePrefers10Bit(%s)", prefer10Bit ? "true" : "false");
            videoEnc->SetSourcePrefers10Bit(prefer10Bit);
        }

}


void MediaEngine::SetCursorCompositionSuppressedHint(bool suppressed) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        if (videoEnc) {
            DLL_Log("[VideoEncoder] Cursor composition %s (capture frames %s the cursor)",
                    suppressed ? "suppressed" : "active", suppressed ? "already contain" : "do not contain");
            videoEnc->SetCursorCompositionSuppressed(suppressed);
        }

}


void MediaEngine::SetActiveScreenGrab(bool enabled) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        activeScreenGrab = enabled;

}


void MediaEngine::SetAudioOnly(bool enabled) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        audioOnly = enabled;

}


void MediaEngine::InitAudioOnlyMuxer(const AppConfig* audioConfig) {


        const std::filesystem::path exeDir = ce::capture_output::GetPackageDirectory();
        const std::string audioOnlyOutputDir =
            ce::live_stream::IsLiveStreamTarget(audioConfig->video.outputDir) ? std::string() : audioConfig->video.outputDir;
        const std::filesystem::path outDir =
            ce::capture_output::ResolveCaptureDirectory(audioOnlyOutputDir, exeDir);
        // Written under a staging name and renamed at the end like a video recording, so an unfinished file is
        // recognizable and the recording recovery repairs it (libcengine 11, part 3).
        audioOnlyOutputDirectory = outDir;
        audioOnlyPublishedPath.clear();
        audioOnlyOutputReservation =
            ce::capture_output::ReservedCaptureOutput::Reserve(outDir, ce::capture_output::kRecordingStagingPrefix,
                                                               L"mka");
        if (audioOnlyOutputReservation)
            audioOnlyOutputReservation.TrackInFlight(ce::capture_output::InFlightJournal::ForThisUser());
        if (!audioOnlyOutputReservation) {
            DLL_Log("MediaEngine: Failed to reserve collision-safe audio-only output in %s",
                    ce::privacy::CollapsePathForLog(outDir.string()).c_str());
            audioOnlyFmtCtx = nullptr;
            return;
        }
        audioOnlyFilename = audioOnlyOutputReservation.Utf8Path();
        audioOnlyTrailerSucceeded = false;
        audioOnlyWrittenPackets = 0;
        audioOnlyWrittenBytes = 0;
        if (avformat_alloc_output_context2(&audioOnlyFmtCtx, nullptr, "matroska", audioOnlyFilename.c_str()) < 0) {
            DLL_Log("MediaEngine: Failed to create audio-only muxer");
            audioOnlyFmtCtx = nullptr;
            audioOnlyOutputReservation.CleanupOwnedFile();
            audioOnlyFilename.clear();
        }

}


bool MediaEngine::CleanupAudioOnlyMuxer() {


        int closeResult = 0;
        if (audioOnlyFmtCtx) {
            if (audioOnlyFmtCtx->pb) {
                closeResult = avio_closep(&audioOnlyFmtCtx->pb);
                if (closeResult < 0) {
                    DLL_Log("MediaEngine: Failed to close audio-only output: %d", closeResult);
                }
            }
            avformat_free_context(audioOnlyFmtCtx);
            audioOnlyFmtCtx = nullptr;
        }
        const bool outputPublished = ce::mux::ShouldPublishAudioOnlyOutput(audioOnlyTrailerSucceeded, closeResult >= 0,
                                                                          audioOnlyWrittenPackets);
        if (outputPublished) {
            if (!audioOnlyTrailerSucceeded || closeResult < 0) {
                DLL_Log(
                    "MediaEngine: ERROR audio-only finalize failed (trailerOk=%d close=%d) after %llu committed "
                    "packets; keeping the recording",
                    audioOnlyTrailerSucceeded ? 1 : 0, closeResult,
                    static_cast<unsigned long long>(audioOnlyWrittenPackets));
            }
            const std::wstring audioPrefix =
                ce::capture_output::RecordingOutputPrefix(this->config.activeProfile, L"capture_audio");
            if (audioOnlyOutputReservation.PublishToNewPath(audioOnlyOutputDirectory, audioPrefix, L"mka")) {
                DLL_Log("MediaEngine: audio-only output published: %s",
                        ce::privacy::CollapsePathForLog(audioOnlyOutputReservation.Utf8Path()).c_str());
            } else {
                const DWORD publishError = GetLastError();
                if (!audioOnlyTrailerSucceeded || closeResult < 0) {
                    audioOnlyOutputReservation.KeepStagingForRecovery();
                } else {
                    audioOnlyOutputReservation.Publish();
                }
                DLL_Log("MediaEngine: audio-only output kept under its staging name (rename error=%lu): %s",
                        publishError, ce::privacy::CollapsePathForLog(audioOnlyOutputReservation.Utf8Path()).c_str());
            }
            audioOnlyPublishedPath = audioOnlyOutputReservation.Utf8Path();
        } else {
            audioOnlyOutputReservation.CleanupOwnedFile();
        }
        const bool audioDeviceLost = AudioSourcesLostTheirDevice();
        const bool audioContentHoles = AudioTracksHaveContentHoles();
        const bool audioContentLost = AudioContentWasLost();
        // An audio-only file holds nothing but audio: its container failures degrade the audio.
        const bool audioOnlyContainerLoss = audioOnlyWriteErrorCount > 0 || !audioOnlyTrailerSucceeded || closeResult < 0;
        lastOutputDegradedFlags = ce::capture_policy::ComposeOutputDegradedFlags(
            false, audioOnlyContainerLoss || audioDeviceLost || audioContentHoles || audioContentLost);
        if (lastOutputDegradedFlags != 0) {
            DLL_Log("[OutputHealth] audio-only output degraded scope=%s (container=%d audioDeviceLost=%d "
                    "audioHoles=%d audioLost=%d)",
                    ce::capture_policy::GetRecordingDegradedScope(lastOutputDegradedFlags),
                    audioOnlyContainerLoss ? 1 : 0, audioDeviceLost ? 1 : 0, audioContentHoles ? 1 : 0,
                    audioContentLost ? 1 : 0);
        }
        audioOnlyWriteErrorCount = 0;
        audioOnlyTrailerSucceeded = false;
        audioOnlyWrittenPackets = 0;
        audioOnlyWrittenBytes = 0;
        audioOnlyFilename.clear();
        return outputPublished;

}


void MediaEngine::ReloadConfig(const AppConfig* newConfig) {


        std::lock_guard<std::recursive_mutex> lock(muxMutex);
        DLL_Log("MediaEngine::ReloadConfig called");

        // A live recording's audio, frame and stop paths read `config` (strings
        // and vectors included) without muxMutex, so replacing it mid-recording
        // was a data race. It was never applied to the running recording anyway;
        // keep it aside until the next start.
        if (recording) {
            deferredConfig = std::make_unique<AppConfig>(*newConfig);
            DLL_Log(
                "MediaEngine: Config reload deferred while recording is active; it applies when the next "
                "recording starts");
            return;
        }
        deferredConfig.reset();

        // Update config
        this->config = *newConfig;
        trackAudioFormats = ResolveTrackAudioFormats(*newConfig);
        DLL_Log("[AVSyncAuto] engine_reload: resolvedRenderLatencyMs=%.3f confidence=%s reason=%s usedAudioProbe=%d",
                static_cast<double>(this->config.avSyncResolvedRenderLatencyMs), this->config.avSyncConfidence.c_str(),
                this->config.avSyncReason.c_str(), this->config.avSyncUsedAudioProbe ? 1 : 0);

        DLL_Log("MediaEngine: Re-initializing encoders with new config...");

        // Clear audio sources (and their encoders)
        audioSources.clear();
        DLL_Log("MediaEngine: Cleared existing audio sources");

        // Re-create VideoEncoder to apply all new settings
        videoEnc.reset();
        videoEnc = std::make_unique<VideoEncoder>(instance);
        // A reload builds a fresh encoder, so the session's replay mode has to be re-applied before Init for the
        // replay keyframe interval and the no-output-file route to be configured again.
        if (replayBuffer)
            videoEnc->SetReplayBufferMode(true);

        bool vRes =
            videoEnc->Init(config.video, 0, 0, config.video.fps, [this](AVPacket* pkt) { this->WritePacket(pkt); });


        if (!vRes) {
            DLL_Log("MediaEngine: Failed to re-init VideoEncoder!");
            return;
        }
        DLL_Log("MediaEngine: VideoEncoder re-initialized successfully.");

        // Re-create audio sources with new config (including new codec)
        const auto trackToEncoder = BuildAudioSources(config, [this](AVPacket* pkt) { this->WritePacket(pkt); });

        DLL_Log(
            "MediaEngine: ReloadConfig complete. Audio sources: %zu, unique "
            "tracks: %zu",
            audioSources.size(), trackToEncoder.size());

}


void MediaEngine::ApplyConfigDeferredDuringRecording() {
    if (!deferredConfig)
        return;
    // Exactly what a reload during recording used to do, only no longer while
    // recording threads read `config`: replace the settings, keep the encoders
    // (and the per-recording hints already applied to them) as they are.
    const std::unique_ptr<AppConfig> pending = std::move(deferredConfig);
    config = *pending;
    trackAudioFormats = ResolveTrackAudioFormats(config);
    DLL_Log("MediaEngine: Applied the config reload deferred during the previous recording");
}

#include "video_encoder_internal.h"
#include "common/capture/time_grid.h"
#include "mediaengine/mux/post_mux_probe.h"

const char* WriterFinalizePhaseName(uint32_t phase) {
    switch (phase) {
        case kWriterPhaseRunning:
            return "running";
        case kWriterPhaseFinalizeStarting:
            return "finalize_starting";
        case kWriterPhaseFlushingEncoder:
            return "flushing_encoder";
        case kWriterPhaseWritingTrailer:
            return "writing_trailer";
        case kWriterPhasePostMuxProbe:
            return "post_mux_probe";
        case kWriterPhaseCleanup:
            return "cleanup";
        case kWriterPhaseComplete:
            return "complete";
        default:
            return "unknown";
    }
}

// Bounded completion check for the async writer, independent of the MinGW
// threading model. std::thread::native_handle() only yields a waitable Win32
// HANDLE under the Win32 threading model; a winpthreads build returns a
// pthread_t instead, so WaitForSingleObject cannot be used here.
bool WriterFinishedWithin(std::future<void>& finished, uint64_t timeoutMs) {
    // A joinable writer is always paired with a valid future. Should that ever
    // not hold, report "still running" so muxer ownership is never assumed free.
    if (!finished.valid()) {
        return false;
    }
    return finished.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready;
}

bool HasValidStreamTimeBase(const AVStream* stream) {
    return stream && stream->time_base.num > 0 && stream->time_base.den > 0;
}

// The tracks of the published file against the length the recording meant to write. Analyzers read these lines.
static bool LogPostMuxDurationProbe(const std::string& filename, int64_t finalDurationUs,
                                    const ce::mux::PostMuxProbeControl& control) {
    // Log privacy: probe diagnostics correlate by timestamped leaf name only.
    const std::string logFilename = ce::privacy::CollapsePathForLog(filename);
    ce::mux::RecordingEnds ends;
    if (!ce::mux::ReadRecordingEnds(filename, &control, &ends, finalDurationUs)) {
        if (control.ShouldCancel())
            DLL_Log("[VideoEncoder] post_mux_probe_cancelled file='%s'", logFilename.c_str());
        else
            DLL_Log("[VideoEncoder] WARNING: Post-mux duration probe failed for '%s': %s", logFilename.c_str(),
                    ends.note.c_str());
        return false;
    }
    if (!ends.tailRead)
        DLL_Log("[VideoEncoder] post_mux_probe_tail_incomplete file='%s' %s; audio track ends are not checked",
                logFilename.c_str(), ends.note.c_str());

    int64_t videoEndUs = 0;
    int64_t audioMinEndUs = 0;
    int64_t audioMaxEndUs = 0;
    int64_t statedMinEndUs = 0;
    int64_t statedMaxEndUs = 0;
    int64_t maxDeltaUs = 0;
    int64_t toleranceUs = 1;
    uint64_t initialSamples = 0;
    uint64_t terminalSamples = 0;
    uint32_t videoTracks = 0;
    uint32_t audioTracks = 0;
    for (const ce::mux::ProbedTrack& track : ends.tracks) {
        if (track.video) {
            ++videoTracks;
            videoEndUs = std::max(videoEndUs, track.endUs);
            continue;
        }
        audioMinEndUs = audioTracks == 0 ? track.endUs : std::min(audioMinEndUs, track.endUs);
        audioMaxEndUs = std::max(audioMaxEndUs, track.endUs);
        statedMinEndUs = audioTracks == 0 ? track.statedEndUs : std::min(statedMinEndUs, track.statedEndUs);
        statedMaxEndUs = std::max(statedMaxEndUs, track.statedEndUs);
        maxDeltaUs = std::max(maxDeltaUs, ce::mux::ComputeDurationDeltaUs(track.endUs, finalDurationUs));
        toleranceUs = std::max(toleranceUs, track.toleranceUs);
        initialSamples += track.initialPaddingSamples;
        terminalSamples += track.terminalPaddingSamples;
        ++audioTracks;
    }
    DLL_Log(
        "[VideoEncoder] Post-mux duration probe: target=%lld us videoEnd=%lld us audioMinEnd=%lld us "
        "audioMaxEnd=%lld us maxAudioDelta=%lld us streams(v=%u a=%u) containerAudioMinEnd=%lld us "
        "containerAudioMaxEnd=%lld us paddingSamples(initial=%llu terminal=%llu) tailComplete=%d",
        static_cast<long long>(finalDurationUs), static_cast<long long>(videoEndUs),
        static_cast<long long>(audioMinEndUs), static_cast<long long>(audioMaxEndUs),
        static_cast<long long>(maxDeltaUs), videoTracks, audioTracks, static_cast<long long>(statedMinEndUs),
        static_cast<long long>(statedMaxEndUs), static_cast<unsigned long long>(initialSamples),
        static_cast<unsigned long long>(terminalSamples), ends.tailRead ? 1 : 0);
    if (audioTracks > 0 && ends.tailRead && maxDeltaUs > 0) {
        const bool rounding = maxDeltaUs <= toleranceUs;
        DLL_Log("[VideoEncoder] %s (target=%lld audioMinEnd=%lld audioMaxEnd=%lld maxDelta=%lld tolerance=%lld)",
                rounding ? "Post-mux audio duration rounding evidence"
                         : "WARNING: Post-mux audio duration mismatch",
                static_cast<long long>(finalDurationUs), static_cast<long long>(audioMinEndUs),
                static_cast<long long>(audioMaxEndUs), static_cast<long long>(maxDeltaUs),
                static_cast<long long>(toleranceUs));
    }
    return true;
}

void RunPostMuxDurationProbeBounded(const std::string& filename, int64_t finalDurationUs,
                                    uint64_t timeoutMs) {
    if (filename.empty() || finalDurationUs <= 0) {
        return;
    }

    ce::mux::PostMuxProbeControl control;
    control.deadlineTickMs = GetTickCount64() + std::max<uint64_t>(1, timeoutMs);
    const uint64_t startMs = GetTickCount64();
    DLL_Log("[VideoEncoder] post_mux_probe_start file='%s' target=%lld timeout=%llums",
            ce::privacy::CollapsePathForLog(filename).c_str(), (long long)finalDurationUs,
            (unsigned long long)timeoutMs);
    // Run on the already-owned writer/finalizer thread. Every potentially
    // blocking demux operation sees the deadline through interrupt_callback,
    // and packet inspection has a hard count bound. A nested worker cannot be
    // abandoned safely because it could continue executing mediaengine/FFmpeg
    // code after the DLL is unloaded.
    const bool ok = LogPostMuxDurationProbe(filename, finalDurationUs, control);
    const uint64_t elapsedMs = GetTickCount64() - startMs;
    DLL_Log("[VideoEncoder] post_mux_probe_complete ok=%d timedOut=%d elapsed=%llums", ok ? 1 : 0,
            control.ShouldCancel() ? 1 : 0, (unsigned long long)elapsedMs);
}

bool ValidateFormatContextForHeader(const AVFormatContext* fmtCtx) {
    if (!fmtCtx) {
        DLL_Log("[VideoEncoder] ERROR: Refusing to write header with null format context");
        return false;
    }

    if (fmtCtx->nb_streams == 0) {
        DLL_Log("[VideoEncoder] ERROR: Refusing to write header with no streams");
        return false;
    }

    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        const AVStream* stream = fmtCtx->streams[i];
        const ce::mux::HeaderValidationIssue issue =
            ce::mux::ValidateStreamForHeader(stream != nullptr, stream && stream->codecpar != nullptr,
                                             stream ? stream->time_base.num : 0, stream ? stream->time_base.den : 0);
        if (issue != ce::mux::HeaderValidationIssue::kNone) {
            DLL_Log("[VideoEncoder] ERROR: Refusing to write header: stream %u invalid (%s)", i,
                    ce::mux::HeaderValidationIssueToString(issue));
            return false;
        }
    }

    return true;
}

int64_t ComputeTargetVideoPts(int64_t timestampUs, bool useVfr, int fps, int64_t startPts, int64_t lastAssignedVideoPts,
                              bool useExplicitCfrTimeline) {
    if (useVfr && startPts >= 0) {
        int64_t elapsedUs = timestampUs - startPts;
        if (elapsedUs < 0) {
            elapsedUs = 0;
        }
        return elapsedUs;
    }

    if (useExplicitCfrTimeline) {
        // The explicit screen-grab timestamp selects content on the immutable
        // wall grid; it must never punch a hole in the encoded CFR PTS prefix.
        // Late ticks are represented by fresh/held-frame choice and bounded
        // catch-up submissions, each of which still owns exactly one next PTS.
        return ce::time::NextOutputFrame(ce::time::FrameIndex{lastAssignedVideoPts}).count();
    }

    // Generic CFR/inject mode also owns one explicit encoder call per output
    // slot here.
    return ce::time::NextOutputFrame(ce::time::FrameIndex{lastAssignedVideoPts}).count();
}

bool IsConfiguredNvencLookaheadActive(const std::string& value) {
    return !value.empty() && _stricmp(value.c_str(), "off") != 0 && _stricmp(value.c_str(), "false") != 0 &&
           _stricmp(value.c_str(), "disabled") != 0 && value != "0";
}

bool IsConfiguredNvencMultipassActive(const VideoConfig& config) {
    if (_stricmp(config.multipass.c_str(), "qres") == 0 || _stricmp(config.multipass.c_str(), "fullres") == 0) {
        return true;
    }
    if (!config.multipass.empty() && _stricmp(config.multipass.c_str(), "auto") != 0) {
        return false;
    }
    return config.bFrames > 0 || _stricmp(config.rateControl.c_str(), "cbr") == 0;
}

void LogFinalDurationSummary(AVFormatContext* fmtCtx, int64_t finalDurationUs, uint32_t muxBackpressureEvents,
                             uint32_t peakQueueBytes, uint32_t peakQueuePackets, bool encoderOverloaded,
                             bool muxOverloaded) {
    if (!fmtCtx || finalDurationUs <= 0) {
        return;
    }

    int64_t maxStreamDeltaUs = 0;
    int64_t maxVideoDurationUs = 0;
    int64_t minAudioDurationUs = 0;
    int64_t maxAudioDurationUs = 0;
    uint32_t videoStreamCount = 0;
    uint32_t audioStreamCount = 0;
    uint32_t declaredVideoStreamCount = 0;
    uint32_t declaredAudioStreamCount = 0;
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        AVStream* stream = fmtCtx->streams[i];
        if (!stream || !stream->codecpar) {
            continue;
        }
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++declaredVideoStreamCount;
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++declaredAudioStreamCount;
        }
        if (!HasValidStreamTimeBase(stream) || stream->duration <= 0) {
            continue;
        }

        const int64_t streamDurationUs = av_rescale_q(stream->duration, stream->time_base, AVRational{1, 1000000});
        const int64_t durationDeltaUs = ce::mux::ComputeDurationDeltaUs(streamDurationUs, finalDurationUs);
        maxStreamDeltaUs = std::max(maxStreamDeltaUs, durationDeltaUs);

        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++videoStreamCount;
            maxVideoDurationUs = std::max(maxVideoDurationUs, streamDurationUs);
        } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++audioStreamCount;
            if (minAudioDurationUs == 0 || streamDurationUs < minAudioDurationUs) {
                minAudioDurationUs = streamDurationUs;
            }
            maxAudioDurationUs = std::max(maxAudioDurationUs, streamDurationUs);
        }
    }

    DLL_Log(
        "[VideoEncoder] Final metadata durations: target=%lld us video=%lld us audioMin=%lld us audioMax=%lld us "
        "maxDelta=%lld us available(v=%u/%u a=%u/%u) overload(encoder=%d mux=%d) backpressure=%u "
        "peakMux=%uKB peakPkts=%u",
        finalDurationUs, maxVideoDurationUs, minAudioDurationUs, maxAudioDurationUs, maxStreamDeltaUs, videoStreamCount,
        declaredVideoStreamCount, audioStreamCount, declaredAudioStreamCount, encoderOverloaded ? 1 : 0,
        muxOverloaded ? 1 : 0, muxBackpressureEvents, peakQueueBytes / 1024u, peakQueuePackets);

    const bool metadataComplete = videoStreamCount == declaredVideoStreamCount &&
                                  audioStreamCount == declaredAudioStreamCount && videoStreamCount > 0;
    if (!metadataComplete) {
        DLL_Log(
            "[VideoEncoder] Final in-memory AVStream durations are incomplete; packet timelines and the bounded "
            "post-mux probe remain authoritative (available v=%u/%u a=%u/%u).",
            videoStreamCount, declaredVideoStreamCount, audioStreamCount, declaredAudioStreamCount);
        return;
    }

    constexpr int64_t kDurationWarningToleranceUs = 1000;
    if (!ce::mux::IsDurationWithinToleranceUs(maxVideoDurationUs, finalDurationUs, kDurationWarningToleranceUs) ||
        (declaredAudioStreamCount > 0 &&
         !ce::mux::IsDurationWithinToleranceUs(minAudioDurationUs, maxAudioDurationUs, kDurationWarningToleranceUs)) ||
        maxStreamDeltaUs > kDurationWarningToleranceUs) {
        DLL_Log(
            "[VideoEncoder] WARNING: Final metadata stream durations exceeded %lld us tolerance (target=%lld "
            "video=%lld "
            "audioMin=%lld audioMax=%lld maxDelta=%lld)",
            kDurationWarningToleranceUs, finalDurationUs, maxVideoDurationUs, minAudioDurationUs, maxAudioDurationUs,
            maxStreamDeltaUs);
    }
}

void VideoEncoder::ResetPacketTimelineDiagnostics() {
    writtenPacketTimelines.clear();
    videoBitrate.ResetWritten();
    firstFragmentWatch = {};
    lastMuxerVideoPtsUs.store(0, std::memory_order_relaxed);
}

void VideoEncoder::RecordWrittenPacketTimeline(int streamIndex, int64_t pts, int64_t dts, int64_t duration,
                                               AVRational timeBase, uint32_t terminalDiscardSamples, int sampleRate,
                                               size_t packetBytes) {
    if (streamIndex < 0 || !fmtCtx || static_cast<unsigned int>(streamIndex) >= fmtCtx->nb_streams ||
        !HasValidStreamTimeBase(fmtCtx->streams[streamIndex])) {
        return;
    }

    const int64_t packetPts = pts != AV_NOPTS_VALUE ? pts : dts;
    if (packetPts == AV_NOPTS_VALUE) {
        return;
    }

    if (writtenPacketTimelines.size() < fmtCtx->nb_streams) {
        writtenPacketTimelines.resize(fmtCtx->nb_streams);
    }
    if (static_cast<size_t>(streamIndex) >= writtenPacketTimelines.size()) {
        return;
    }

    const int64_t packetStartUs = av_rescale_q(packetPts, timeBase, AVRational{1, 1000000});
    const int64_t packetDurationUs = duration > 0 ? av_rescale_q(duration, timeBase, AVRational{1, 1000000}) : 0;
    auto& stats = writtenPacketTimelines[streamIndex];
    const int64_t durationSamples = duration > 0 && sampleRate > 0
        ? av_rescale_q(duration, timeBase, AVRational{1, sampleRate}) : 0;
    const auto* parameters = fmtCtx->streams[streamIndex]->codecpar;
    stats.maxPacketDurationSamples = std::max(stats.maxPacketDurationSamples,
        std::max<int64_t>(durationSamples, parameters ? parameters->frame_size : 0));
    const auto residualDiscard = ce::mux::ComputeResidualTerminalDiscardSamples(
        terminalDiscardSamples, durationSamples, stats.maxPacketDurationSamples);
    const int64_t terminalDiscardUs = ce::mux::ComputeAudioPaddingDurationUs(residualDiscard, sampleRate);
    ce::mux::ObservePacketTimeline(writtenPacketTimelines[streamIndex], packetStartUs, packetDurationUs,
                                   terminalDiscardUs);
    if (stream && streamIndex == stream->index)
        videoBitrate.Observe(packetStartUs, packetBytes);
}

void VideoEncoder::LogPacketTimelineSummary(int64_t finalDurationUs) {
    if (!fmtCtx || finalDurationUs <= 0 || writtenPacketTimelines.empty()) {
        return;
    }

    int64_t maxVideoEndUs = 0;
    int64_t minAudioEndUs = 0;
    int64_t maxAudioEndUs = 0;
    int64_t maxRawAudioEndUs = 0;
    int64_t maxPacketDeltaUs = 0;
    uint32_t videoStreamCount = 0;
    uint64_t validatedVideoPackets = 0;
    int64_t maxVideoPtsGapUs = 0;
    uint32_t audioStreamCount = 0;
    uint32_t audioPastTargetCount = 0;

    for (unsigned int i = 0; i < fmtCtx->nb_streams && i < writtenPacketTimelines.size(); ++i) {
        const AVStream* st = fmtCtx->streams[i];
        if (!st || !st->codecpar) {
            continue;
        }
        const auto& timeline = writtenPacketTimelines[i];
        if (!timeline.seen) {
            continue;
        }

        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++videoStreamCount;
            validatedVideoPackets += timeline.packetCount;
            maxVideoEndUs = std::max(maxVideoEndUs, timeline.lastEndUs);
            maxVideoPtsGapUs = std::max(maxVideoPtsGapUs, timeline.maxForwardStartGapUs);
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++audioStreamCount;
            if (minAudioEndUs == 0 || timeline.lastDecodedEndUs < minAudioEndUs) {
                minAudioEndUs = timeline.lastDecodedEndUs;
            }
            maxAudioEndUs = std::max(maxAudioEndUs, timeline.lastDecodedEndUs);
            maxRawAudioEndUs = std::max(maxRawAudioEndUs, timeline.lastEndUs);
            if (timeline.lastDecodedEndUs > finalDurationUs + 1000) {
                ++audioPastTargetCount;
            }
        }
    }

    const int64_t referenceVideoEndUs = maxVideoEndUs > 0 ? maxVideoEndUs : finalDurationUs;
    if (audioStreamCount > 0) {
        maxPacketDeltaUs = std::max(ce::mux::ComputeDurationDeltaUs(referenceVideoEndUs, minAudioEndUs),
                                    ce::mux::ComputeDurationDeltaUs(referenceVideoEndUs, maxAudioEndUs));
    }

    DLL_Log(
        "[VideoEncoder] Final packet timeline: target=%lld us videoEnd=%lld us audioMinEnd=%lld us "
        "audioMaxEnd=%lld us maxPacketDelta=%lld us streams(v=%u a=%u) audioPastTarget=%u rawAudioMaxEnd=%lld us",
        finalDurationUs, maxVideoEndUs, minAudioEndUs, maxAudioEndUs, maxPacketDeltaUs, videoStreamCount,
        audioStreamCount, audioPastTargetCount, maxRawAudioEndUs);
    if (videoStreamCount > 0) {
        DLL_Log("[VideoEncoder] Video bitrate: %s encoder=%s rc=%s buffer=%s",
                videoBitrate.Describe(finalDurationUs).c_str(), savedConfig.encoder.c_str(),
                savedConfig.rateControl.c_str(), savedConfig.bufferSize.empty() ? "auto" : savedConfig.bufferSize.c_str());
    }
    if (!savedConfig.useVFR && savedConfig.fps > 0 && videoStreamCount > 0) {
        const int64_t expectedPackets = av_rescale_rnd(finalDurationUs, savedConfig.fps, 1000000, AV_ROUND_NEAR_INF);
        const int64_t emittedPackets = static_cast<int64_t>(validatedVideoPackets);
        const int64_t missingPackets = std::max<int64_t>(0, expectedPackets - emittedPackets);
        const double maxPtsGapTicks = static_cast<double>(maxVideoPtsGapUs) * savedConfig.fps / 1000000.0;
        const bool coverageComplete = missingPackets == 0 && maxPtsGapTicks <= 1.01;
        DLL_Log(
            "[VideoEncoder] CFR packet coverage: expected=%lld emitted=%lld missing=%lld maxPtsGapUs=%lld "
            "maxPtsGapTicks=%.3f complete=%d fps=%d",
            expectedPackets, emittedPackets, missingPackets, maxVideoPtsGapUs, maxPtsGapTicks, coverageComplete ? 1 : 0,
            savedConfig.fps);
        if (!coverageComplete) {
            cfrCoverageIncomplete.store(true, std::memory_order_relaxed);
            DLL_Log(
                "[VideoEncoder] ERROR: CFR artifact failed packet-continuity validation: expected=%lld emitted=%lld "
                "missing=%lld maxPtsGapTicks=%.3f (required <=1.01)",
                expectedPackets, emittedPackets, missingPackets, maxPtsGapTicks);
        }
    }

    constexpr int64_t kPacketDurationWarningToleranceUs = 1000;
    if (audioPastTargetCount > 0 || (audioStreamCount > 0 && maxPacketDeltaUs > kPacketDurationWarningToleranceUs)) {
        DLL_Log(
            "[VideoEncoder] WARNING: Packet-level A/V duration mismatch exceeded %lld us tolerance "
            "(target=%lld videoEnd=%lld audioMinEnd=%lld audioMaxEnd=%lld maxPacketDelta=%lld)",
            kPacketDurationWarningToleranceUs, finalDurationUs, maxVideoEndUs, minAudioEndUs, maxAudioEndUs,
            maxPacketDeltaUs);
    }
}

uint64_t VideoEncoder::GetWrittenVideoPacketCount() const {
    if (!fmtCtx || !stream || stream->index < 0 ||
        static_cast<size_t>(stream->index) >= writtenPacketTimelines.size()) {
        return 0;
    }
    return writtenPacketTimelines[static_cast<size_t>(stream->index)].packetCount;
}

bool VideoEncoder::FinalizeOutputPublication(int trailerResult, int closeResult, int64_t finalDurationUs) {
    outputPublished.store(false, std::memory_order_relaxed);
    const uint64_t writtenVideoPackets = GetWrittenVideoPacketCount();
    if (liveOutput) {
        const bool succeeded = ce::live_stream::IsSuccessfulSession(
            discardOutputRequested.load(std::memory_order_acquire),
            liveOutputFailed.load(std::memory_order_acquire), trailerResult, closeResult, finalDurationUs,
            writtenVideoPackets);
        DLL_Log(
            "[LiveStream] session_closed success=%d endpoint=<redacted> durationUs=%lld videoPackets=%llu "
            "trailer=%d close=%d",
            succeeded ? 1 : 0, static_cast<long long>(finalDurationUs),
            static_cast<unsigned long long>(writtenVideoPackets), trailerResult, closeResult);
        outputPublished.store(succeeded, std::memory_order_release);
        return succeeded;
    }

    const auto disposition = ce::mux::SelectVideoOutputDisposition(
        discardOutputRequested.load(std::memory_order_acquire), trailerResult, closeResult, finalDurationUs,
        writtenVideoPackets);
    if (!ce::mux::ShouldPublishVideoOutput(disposition)) {
        outputSink.Discard(fmtCtx ? &fmtCtx->pb : nullptr);
        const bool removed = outputReservation.CleanupOwnedFile();
        DLL_Log(
            "[VideoEncoder] output_discarded reason=%s durationUs=%lld videoPackets=%llu trailer=%d close=%d "
            "removed=%d staging='%s'",
            ce::mux::VideoOutputDispositionToString(disposition), static_cast<long long>(finalDurationUs),
            static_cast<unsigned long long>(writtenVideoPackets), trailerResult, closeResult, removed ? 1 : 0,
            OutputTargetForLog().c_str());
        return false;
    }
    if (disposition == ce::mux::VideoOutputDisposition::kPublishAfterFinalizeFailure) {
        DLL_Log(
            "[VideoEncoder] ERROR: output finalize reported an error (trailer=%d close=%d durationUs=%lld) after %llu "
            "committed video packets; keeping the recording - its index may be incomplete, so seeking can be "
            "slower until it is remuxed",
            trailerResult, closeResult, static_cast<long long>(finalDurationUs),
            static_cast<unsigned long long>(writtenVideoPackets));
    } else if (disposition == ce::mux::VideoOutputDisposition::kPublishAfterCancel) {
        DLL_Log(
            "[VideoEncoder] ERROR: cancellation arrived after %llu committed video packets (durationUs=%lld); "
            "keeping the recording instead of deleting it",
            static_cast<unsigned long long>(writtenVideoPackets), static_cast<long long>(finalDurationUs));
    }

    if (outputSink.HasPendingSpool()) {
        outputSpoolDegraded.store(true, std::memory_order_release);
        outputReservation.KeepStagingForRecovery();
        DLL_Log(
            "[VideoEncoder] output_spooled_for_recovery durationUs=%lld videoPackets=%llu spooledBytes=%llu "
            "staging='%s' (local spool will be replayed and published when target storage is reachable)",
            static_cast<long long>(finalDurationUs), static_cast<unsigned long long>(writtenVideoPackets),
            static_cast<unsigned long long>(outputSink.SpooledPayloadBytes()), OutputTargetForLog().c_str());
        outputPublished.store(true, std::memory_order_release);
        return true;
    }

    const fs::path outputDirectory = ce::capture_output::ResolveCaptureDirectory(
        savedConfig.outputDir, ce::capture_output::GetPackageDirectory());
    const std::wstring extension(savedConfig.container.begin(), savedConfig.container.end());
    const std::wstring prefix = ce::capture_output::RecordingOutputPrefix(savedConfig.activeProfile, L"capture");
    if (!outputReservation.PublishToNewPath(outputDirectory, prefix, extension)) {
        const DWORD publishError = GetLastError();
        if (disposition == ce::mux::VideoOutputDisposition::kPublishAfterFinalizeFailure) {
            outputReservation.KeepStagingForRecovery();
        } else {
            outputReservation.Publish();
        }
        DLL_Log(
            "[VideoEncoder] output_renamed_to_staging error=%lu durationUs=%lld videoPackets=%llu "
            "staging='%s' (file is playable but was not renamed to final name)",
            publishError, static_cast<long long>(finalDurationUs),
            static_cast<unsigned long long>(writtenVideoPackets), OutputTargetForLog().c_str());
        outputPublished.store(true, std::memory_order_release);
        return true;
    }

    outputFilename = outputReservation.Utf8Path();
    DLL_Log("[VideoEncoder] output_published file='%s' durationUs=%lld videoPackets=%llu",
            ce::privacy::CollapsePathForLog(outputFilename).c_str(),
            static_cast<long long>(finalDurationUs), static_cast<unsigned long long>(writtenVideoPackets));
    outputPublished.store(true, std::memory_order_release);
    return true;
}

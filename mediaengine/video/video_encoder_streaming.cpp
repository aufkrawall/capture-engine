#include "video_encoder_internal.h"

#include "common/capture/media_ended_recording.h"

std::string VideoEncoder::OutputTargetForLog() const {
    return liveOutput ? "<live-stream-endpoint>" : ce::privacy::CollapsePathForLog(outputFilename);
}

// The deadlines (ce::mux::kLiveOutputIoTimeoutMs / kLocalOutputIoTimeoutMs)
// keep a hung write from wedging the writer thread forever: Stop() would give
// up waiting for finalize and the unpublished staging file would never reach
// the user. FFmpeg's interrupt callback only refuses the next transfer; a write
// already blocked in the kernel is broken by CancelExpiredOutputIo.
void VideoEncoder::ArmOutputIoDeadline() {
    std::lock_guard<std::mutex> lock(outputIoCancelMutex);
    outputIoDeadlineMs.store(GetTickCount64() + (liveOutput ? ce::mux::kLiveOutputIoTimeoutMs
                                                            : ce::mux::kLocalOutputIoTimeoutMs),
                             std::memory_order_release);
}

void VideoEncoder::ClearOutputIoDeadline() {
    std::lock_guard<std::mutex> lock(outputIoCancelMutex);
    outputIoDeadlineMs.store(0, std::memory_order_release);
    // A bounded output operation finished (successfully or not): the finalize
    // wait in Stop() counts this as writer progress.
    writerProgressCount.fetch_add(1, std::memory_order_release);
}

void VideoEncoder::SetWriterFinalizePhase(uint32_t phase) {
    writerFinalizePhase.store(phase, std::memory_order_release);
    writerProgressCount.fetch_add(1, std::memory_order_release);
}

void VideoEncoder::RegisterOutputIoThread() {
    HANDLE self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, THREAD_TERMINATE, FALSE,
                         0)) {
        DLL_Log("[VideoEncoder] WARNING: writer thread handle unavailable (error=%lu); a hung output write cannot be "
                "cancelled",
                GetLastError());
        return;
    }
    std::lock_guard<std::mutex> lock(outputIoCancelMutex);
    if (outputIoThread) {
        CloseHandle(outputIoThread);
    }
    outputIoThread = self;
}

void VideoEncoder::UnregisterOutputIoThread() {
    std::lock_guard<std::mutex> lock(outputIoCancelMutex);
    if (outputIoThread) {
        CloseHandle(outputIoThread);
        outputIoThread = nullptr;
    }
}

bool VideoEncoder::CancelExpiredOutputIo(const char* context) {
    // Lock-free pre-check: the common case (no write in flight, or one within
    // its deadline) must not touch the mutex on the encoder's per-packet path.
    if (!ce::mux::IsOutputIoDeadlineExpired(outputIoDeadlineMs.load(std::memory_order_acquire), GetTickCount64())) {
        return false;
    }
    // Arm/Clear take the same lock, so the operation seen expired here is still
    // the one in flight: the writer cannot finish it and start another in between.
    std::lock_guard<std::mutex> lock(outputIoCancelMutex);
    const uint64_t deadline = outputIoDeadlineMs.load(std::memory_order_acquire);
    if (!outputIoThread || !ce::mux::IsOutputIoDeadlineExpired(deadline, GetTickCount64())) {
        return false;
    }
    const BOOL cancelled = CancelSynchronousIo(outputIoThread);
    const DWORD error = cancelled ? ERROR_SUCCESS : GetLastError();
    static std::atomic<uint32_t> s_cancelLogCount{0};
    const uint32_t logCount = s_cancelLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 8 || (logCount & (logCount + 1)) == 0) {
        DLL_Log("[VideoEncoder] ERROR: output I/O exceeded its deadline by %llums (%s); CancelSynchronousIo=%d "
                "error=%lu (#%u)",
                static_cast<unsigned long long>(GetTickCount64() - deadline), context ? context : "unknown",
                cancelled ? 1 : 0, error, logCount + 1);
    }
    return cancelled != FALSE;
}

void VideoEncoder::ConfigureLiveMuxTimestampOffset() {
    if (!liveOutput || !fmtCtx)
        return;

    int64_t offsetUs = 0;
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        const AVStream* currentStream = fmtCtx->streams[i];
        if (!currentStream || !currentStream->codecpar ||
            currentStream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO ||
            currentStream->codecpar->initial_padding <= 0 || currentStream->codecpar->sample_rate <= 0) {
            continue;
        }
        const int64_t audioOffsetUs = av_rescale_q_rnd(
            currentStream->codecpar->initial_padding, AVRational{1, currentStream->codecpar->sample_rate},
            AV_TIME_BASE_Q, static_cast<AVRounding>(AV_ROUND_UP | AV_ROUND_PASS_MINMAX));
        offsetUs = std::max(offsetUs, audioOffsetUs);
    }

    if (codecCtx && codecCtx->has_b_frames > 0 && codecCtx->time_base.num > 0 && codecCtx->time_base.den > 0) {
        const int64_t videoOffsetUs =
            av_rescale_q_rnd(codecCtx->has_b_frames, codecCtx->time_base, AV_TIME_BASE_Q,
                             static_cast<AVRounding>(AV_ROUND_UP | AV_ROUND_PASS_MINMAX));
        offsetUs = std::max(offsetUs, videoOffsetUs);
    }

    // FLV cannot represent negative timestamps. Reserving the known codec priming/reorder interval
    // up front keeps all streams on one origin even if the low-latency interleaver has to emit video
    // before the first AAC packet arrives. This is the deterministic equivalent of FFmpeg's normal
    // "avoid negative timestamps" shift when every stream is already present in its packet queue.
    fmtCtx->output_ts_offset = offsetUs;
    fmtCtx->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_NON_NEGATIVE;
    DLL_Log("[LiveStream] mux timestamp origin shift=%lldus", static_cast<long long>(offsetUs));
}

int VideoEncoder::InterruptOutputIo(void* opaque) {
    auto* encoder = static_cast<VideoEncoder*>(opaque);
    if (!encoder)
        return 0;
    if (encoder->outputIoAbort.load(std::memory_order_acquire))
        return 1;
    return ce::mux::IsOutputIoDeadlineExpired(encoder->outputIoDeadlineMs.load(std::memory_order_acquire),
                                              GetTickCount64())
               ? 1
               : 0;
}

int VideoEncoder::OpenOutputIo(AVDictionary** ioOptions) {
    if (liveOutput) {
        return avio_open2(&fmtCtx->pb, outputFilename.c_str(), AVIO_FLAG_WRITE, &fmtCtx->interrupt_callback,
                          ioOptions);
    }
    ce::mux::ResilientOutputSink::Options options;
    options.spoolForSlowTarget = savedConfig.localCache;
    if (!savedConfig.localCacheDir.empty()) {
        // As for the output folders: %VAR% is expanded and a relative path starts at the installation folder.
        options.chosenSpoolFolder =
            ce::capture_output::GetPackageDirectory() /
            ce::capture_output::ExpandConfiguredPathReferences(std::filesystem::path(savedConfig.localCacheDir).wstring());
    }
    options.onRefreshDeadline = [this] { ArmOutputIoDeadline(); };
    // Stop() waits as long as the destination keeps taking what is left.
    options.onDrainProgress = [this] { writerProgressCount.fetch_add(1, std::memory_order_release); };
    options.isAbortRequested = [this] { return outputIoAbort.load(std::memory_order_acquire); };
    return outputSink.Open(outputReservation.Path(), &fmtCtx->pb, std::move(options));
}

int VideoEncoder::CloseOutputIo() {
    if (!fmtCtx || (fmtCtx->oformat && (fmtCtx->oformat->flags & AVFMT_NOFILE))) {
        return 0;
    }
    if (liveOutput) {
        return fmtCtx->pb ? avio_closep(&fmtCtx->pb) : 0;
    }
    if (outputSink.IsOpen()) {
        const int closeResult = outputSink.Close(&fmtCtx->pb);
        if (outputSink.HasPendingSpool() || outputSink.SpoolExhausted()) {
            outputSpoolDegraded.store(true, std::memory_order_release);
        }
        return closeResult;
    }
    return fmtCtx->pb ? avio_closep(&fmtCtx->pb) : 0;
}

void VideoEncoder::CheckLocalOutputSpoolHealth() {
    if (liveOutput || !outputSink.SpoolExhausted()) {
        return;
    }
    if (outputSpoolDegraded.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    outputSink.EnterFinalizePhase();
    DLL_Log(
        "[VideoEncoder] ERROR: local output spool exhausted (%llu bytes) while target '%s' remained unreachable; "
        "stopping recording cleanly so trailer and index can finalize into the spool reserve",
        static_cast<unsigned long long>(outputSink.SpooledPayloadBytes()), OutputTargetForLog().c_str());
    if (auto publication = pSharedMem.Publish(); !isStopping.load(std::memory_order_acquire) && publication) {
        ce::media_end::RequestStop(publication->runtimeState, ce::media_end::Reason::OutputSpoolExhausted,
                                   GetTickCount64());
    }
    queueCV.notify_all();
}

int VideoEncoder::WriteInterleavedPacket(AVPacket* packet) {
    ArmOutputIoDeadline();
    const int result = av_interleaved_write_frame(fmtCtx, packet);
    ClearOutputIoDeadline();
    if (liveOutput && result < 0)
        outputIoAbort.store(true, std::memory_order_release);
    if (!liveOutput) {
        CheckLocalOutputSpoolHealth();
        ReportFirstFragment();
    }
    return result;
}

void VideoEncoder::ReportFirstFragment() {
    if (!firstFragmentWatch.Waiting() || !fmtCtx || !fmtCtx->pb)
        return;
    const uint64_t nowMs = GetTickCount64();
    const int64_t position = avio_tell(fmtCtx->pb);
    switch (firstFragmentWatch.Observe(position, nowMs)) {
        case ce::media::FirstFragmentWatch::Event::kWritten:
            DLL_Log("[VideoEncoder] crash-safe muxing: first fragment written after %llu ms (%lld bytes); an "
                    "interrupted recording can be repaired from here on",
                    static_cast<unsigned long long>(firstFragmentWatch.ElapsedMs(nowMs)),
                    static_cast<long long>(position));
            break;
        case ce::media::FirstFragmentWatch::Event::kLate:
            DLL_Log("[VideoEncoder] WARN: no fragment written after %llu ms: a track has no packet yet, so the muxer "
                    "keeps the recording in memory and an interruption would lose it",
                    static_cast<unsigned long long>(firstFragmentWatch.ElapsedMs(nowMs)));
            break;
        case ce::media::FirstFragmentWatch::Event::kNone:
            break;
    }
}

void VideoEncoder::RequestOutputFailure(const char* operation, int errorCode) {
    if (liveOutput) {
        RequestLiveOutputFailure(operation, errorCode);
    } else {
        RequestLocalOutputFailure(operation, errorCode);
    }
}

void VideoEncoder::RequestLocalOutputFailure(const char* operation, int errorCode) {
    const uint32_t errors = muxOutputErrorCount.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (errors != 1) {
        return;  // the stop was already requested; keep counting losses only
    }
    char errbuf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errorCode, errbuf, sizeof(errbuf));
    DLL_Log(
        "[VideoEncoder] ERROR: recording output operation=%s failed: %d (%s); the committed part of the file is "
        "kept and the completion is reported as degraded%s",
        operation ? operation : "unknown", errorCode, errbuf,
        isStopping.load(std::memory_order_acquire) ? "" : " - stopping the recording now");
    // FFmpeg's AVIO error is sticky (see ce::mux::SelectVideoOutputDisposition),
    // so every later packet would be lost as well. End the recording at the
    // first loss - the orderly stop finalizes and publishes what is committed -
    // instead of silently dropping the rest of the session. The controller is
    // told the media ended it, so the saved output is not reported as a crash.
    if (auto publication = pSharedMem.Publish(); !isStopping.load(std::memory_order_acquire) && publication) {
        ce::media_end::RequestStop(publication->runtimeState, ce::media_end::Reason::OutputFailed, GetTickCount64());
    }
    queueCV.notify_all();
}

void VideoEncoder::RequestLiveOutputFailure(const char* operation, int errorCode) {
    if (!liveOutput || liveOutputFailed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    discardOutputRequested.store(true, std::memory_order_release);
    outputIoAbort.store(true, std::memory_order_release);
    DLL_Log(
        "[LiveStream] ERROR: operation=%s error=%d endpoint=<redacted>; requesting an orderly recording stop",
        operation ? operation : "unknown", errorCode);
    // During a user-requested Stop, still record that the final queue drain failed, but do not
    // re-issue the stop command. While running, the controller command is what terminates all
    // audio/video producers on the same timeline after a terminal transport failure.
    if (auto publication = pSharedMem.Publish(); !isStopping.load(std::memory_order_acquire) && publication) {
        publication->runtimeState.recordingFailureCode.store(
            static_cast<uint32_t>(RecordingFailureCode::LiveStreamOutputFailed), std::memory_order_release);
        publication->runtimeState.cmdStopRecording.store(true, std::memory_order_release);
    }
    queueCV.notify_all();
}

size_t VideoEncoder::ActiveQueueLimitBytes() const {
    return liveOutput ? liveQueueLimitBytes : MAX_QUEUE_BYTES;
}

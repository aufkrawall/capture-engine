#include "test_video_encoder_source_shared.h"

// Regression pins for the output-truth contract: mux write failures, dropped
// encoded packets and dropped HDR metadata packets must surface as a degraded
// completion instead of a clean-save claim, and committed packets must survive
// every exit path (the behavioral matrix lives in test_mux_invariants.cpp).

TEST(VideoEncoderOutputTruthTest, HdrMetadataFailureDropsOnlyThePacket) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool VideoEncoder::NormalizePacketColorMetadataIfNeeded");
    const size_t functionEnd = source.find("void VideoEncoder::WriteFrame", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    // The session-level discard flag used to be set here, deleting recordings
    // with committed frames over one unnormalizable metadata packet.
    EXPECT_EQ(body.find("discardOutputRequested.store"), std::string::npos);
    EXPECT_NE(body.find("colorMetadataDropCount.fetch_add"), std::string::npos);

    // SDR needs no colour signalling to be watchable: its packet is written as the encoder made it.
    const size_t sdr = body.find("if (!ShouldEncodeHdrOutput())");
    const size_t kept = body.find("return true;", sdr);
    ASSERT_NE(sdr, std::string::npos);
    EXPECT_LT(kept, body.find("colorMetadataDropCount.fetch_add"));
    const size_t open = source.find("NormalizeCodecColorExtradata(stream->codecpar");
    const size_t refuse = source.find("codecOpenFailed = true", open);
    ASSERT_NE(open, std::string::npos);
    EXPECT_LT(source.find("if (outputIsHDR) {", open), refuse) << "only HDR refuses to record over its headers";
    const size_t unchanged = source.find("headerState = \"kept-from-encoder\"", open);
    EXPECT_LT(unchanged, source.find("[SDR Metadata] encoder/container/header contract:", open))
        << "the log must not call a header normalized that is not";
}

TEST(VideoEncoderOutputTruthTest, RecordingPacketsAreNeverDroppedSilently) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("void VideoEncoder::WriteFrame");
    const size_t functionEnd = source.find("void VideoEncoder::PublishRuntimeState", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    // A failed av_packet_clone used to lose the packet with no log and no
    // counter in recording mode ("else if (liveOutput)" swallowed it).
    EXPECT_EQ(body.find("else if (liveOutput)"), std::string::npos);
    EXPECT_NE(body.find("RequestOutputFailure(\"clone_packet\", AVERROR(ENOMEM))"), std::string::npos);
}

TEST(VideoEncoderOutputTruthTest, MuxWriteFailuresRouteThroughTheOutputRouter) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("RequestOutputFailure(\"write_packet\", ret)"), std::string::npos);
    EXPECT_NE(source.find("RequestOutputFailure(\"flush_packet\", flushWriteResult)"), std::string::npos);
    EXPECT_EQ(source.find("RequestLiveOutputFailure(\"write_packet\""), std::string::npos);
    EXPECT_NE(source.find("void VideoEncoder::RequestLocalOutputFailure"), std::string::npos);
    EXPECT_NE(source.find("cmdStopRecording.store(true"), std::string::npos);
}

TEST(VideoEncoderOutputTruthTest, LocalOutputsUseTheBoundedIoDeadline) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    // The interrupt callback used to be wired for live outputs only, so a hung
    // local write wedged the writer thread and the recording was never
    // published. It is now registered and armed for both output kinds, and local
    // outputs route through ResilientOutputSink with deadline refresh hooks.
    EXPECT_EQ(source.find("liveOutput ? &fmtCtx->interrupt_callback : nullptr"), std::string::npos);
    EXPECT_NE(source.find("fmtCtx->interrupt_callback.callback = InterruptOutputIo"), std::string::npos);
    EXPECT_NE(source.find("kLocalOutputIoTimeoutMs"), std::string::npos);
    EXPECT_NE(source.find("outputSink.Open(outputReservation.Path()"), std::string::npos);
    EXPECT_NE(source.find("CheckLocalOutputSpoolHealth()"), std::string::npos);
}

TEST(VideoEncoderOutputTruthTest, CfrCoverageGapsMarkTheOutputDegraded) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    // The coverage verdict is recorded before the report line is written; the
    // consumer of the flag (MediaEngine::GetLastOutputDegradedFlags, pinned below)
    // turns it into the "saved - video degraded" completion.
    const size_t coverage = source.find("CFR artifact failed packet-continuity validation");
    ASSERT_NE(coverage, std::string::npos);
    EXPECT_LT(source.find("cfrCoverageIncomplete.store(true"), coverage);

    const std::filesystem::path engineSource = std::filesystem::current_path() / "mediaengine" / "engine" / "mediaengine.cpp";
    const std::string engine = ce::test_source::ReadLogicalSource(engineSource);
    ASSERT_FALSE(engine.empty());
    // Video loss and audio loss stay separate bits so the user is told which track lost content.
    EXPECT_NE(engine.find("videoEnc->WasLastOutputDegraded(), audioDeviceLost || audioContentHoles || audioContentLost"),
              std::string::npos);
    EXPECT_NE(engine.find("MEDIAENGINE_API uint32_t MediaEngine_GetLastOutputDegradedFlags(MediaEngineHandle "
                          "engine)"),
              std::string::npos);
}

// Regression: FFmpeg's interrupt callback only refuses the NEXT transfer, so a
// local write already blocked in the kernel (dead network share, dying disk)
// still wedged the writer thread despite the "bounded" deadline. The writer
// registers itself and an expired deadline is broken with CancelSynchronousIo
// from the producer path and from Stop's finalize wait.
TEST(VideoEncoderOutputTruthTest, ExpiredOutputIoIsCancelledNotOnlyRefusedNextTime) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t cancel = source.find("bool VideoEncoder::CancelExpiredOutputIo(");
    ASSERT_NE(cancel, std::string::npos);
    const size_t cancelEnd = source.find("\n}\n", cancel);
    const std::string cancelBody = source.substr(cancel, cancelEnd - cancel);
    EXPECT_NE(cancelBody.find("CancelSynchronousIo(outputIoThread)"), std::string::npos);
    EXPECT_NE(cancelBody.find("std::lock_guard<std::mutex> lock(outputIoCancelMutex);"), std::string::npos)
        << "the cancel must be ordered against deadline arm/clear so it only hits the expired operation";

    // Arm and clear take the same lock as the cancel.
    for (const char* fn : {"void VideoEncoder::ArmOutputIoDeadline()", "void VideoEncoder::ClearOutputIoDeadline()"}) {
        const size_t begin = source.find(fn);
        ASSERT_NE(begin, std::string::npos) << fn;
        const std::string body = source.substr(begin, source.find("\n}\n", begin) - begin);
        EXPECT_NE(body.find("outputIoCancelMutex"), std::string::npos) << fn;
    }

    const size_t writer = source.find("void VideoEncoder::AsyncWriteLoop()");
    ASSERT_NE(writer, std::string::npos);
    EXPECT_NE(source.find("RegisterOutputIoThread();", writer), std::string::npos);
    EXPECT_NE(source.find("CancelExpiredOutputIo(\"write_frame\")"), std::string::npos);
    EXPECT_NE(source.find("CancelExpiredOutputIo(\"stop\")"), std::string::npos);
}

TEST(VideoEncoderOutputTruthTest, FullQueueStillServicesExpiredOutputIoBeforeTakingTheQueueLock) {
    const std::string source = ReadVideoEncoderSource();
    const size_t begin = source.find("while (!liveOutput) {");
    ASSERT_NE(begin, std::string::npos);
    const size_t end = source.find("if (backpressureWaitUs > 0)", begin);
    ASSERT_NE(end, std::string::npos);
    const std::string wait = source.substr(begin, end - begin);
    const size_t cancel = wait.find("CancelExpiredOutputIo(\"backpressure\")");
    const size_t lock = wait.find("std::unique_lock<std::mutex> lock(queueMutex)");
    ASSERT_NE(cancel, std::string::npos)
        << "a full queue must not stop servicing the writer's deadline while shutdown waits for the encoder";
    ASSERT_NE(lock, std::string::npos);
    EXPECT_LT(cancel, lock) << "cancellation must not run while the writer's queue mutex is held";
}

// Regression: when Stop() gave up waiting for the writer, the degraded flag was
// read before the trailer, close and CFR coverage check had run, so a later
// failure could never reach the completion and a clean save was claimed.
TEST(VideoEncoderOutputTruthTest, FinalizeTimeoutReportsTheOutputDegraded) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t timeout = source.find("writerFinalizeTimedOut.store(true, std::memory_order_release);");
    ASSERT_NE(timeout, std::string::npos);
    const size_t latch = source.find("lastStopFinalizeTimedOut.store(true", timeout);
    ASSERT_NE(latch, std::string::npos);
    EXPECT_LT(latch - timeout, 400u) << "the latch belongs to the timeout branch";
    EXPECT_NE(source.find("lastStopFinalizeTimedOut.store(false"), std::string::npos)
        << "each recording starts without the previous stop's verdict";
}

// Regression (session 20261002_092450): Stop() abandoned a writer that was still
// draining a slow network share after a fixed 30 s, so the recording was
// reported failed and the file it published moments later was never claimed.
// The wait is now judged by writer progress; every bounded output operation
// and every finalize phase change advances it.
TEST(VideoEncoderOutputTruthTest, FinalizeWaitIsJudgedByWriterProgressNotTotalTime) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t stop = source.find("void VideoEncoder::Stop()");
    ASSERT_NE(stop, std::string::npos);
    const size_t stopEnd = source.find("void VideoEncoder::Cancel()", stop);
    ASSERT_NE(stopEnd, std::string::npos);
    const std::string stopBody = source.substr(stop, stopEnd - stop);
    EXPECT_EQ(stopBody.find("kWriterFinalizeTimeoutMs"), std::string::npos) << "no fixed total finalize budget";
    EXPECT_NE(stopBody.find("progressWatch.Observe(writerProgressCount.load("), std::string::npos);
    EXPECT_NE(stopBody.find("if (ce::mux::IsWriterFinalizeStalled(idleMs))"), std::string::npos);

    const size_t clear = source.find("void VideoEncoder::ClearOutputIoDeadline()");
    ASSERT_NE(clear, std::string::npos);
    const std::string clearBody = source.substr(clear, source.find("\n}\n", clear) - clear);
    EXPECT_NE(clearBody.find("writerProgressCount.fetch_add(1"), std::string::npos);

    const size_t phase = source.find("void VideoEncoder::SetWriterFinalizePhase(");
    ASSERT_NE(phase, std::string::npos);
    const std::string phaseBody = source.substr(phase, source.find("\n}\n", phase) - phase);
    EXPECT_NE(phaseBody.find("writerProgressCount.fetch_add(1"), std::string::npos);

    const size_t writer = source.find("void VideoEncoder::AsyncWriteLoop()");
    ASSERT_NE(writer, std::string::npos);
    const std::string writerBody = source.substr(writer, source.find("\n}\n", writer) - writer);
    EXPECT_EQ(writerBody.find("writerFinalizePhase.store("), std::string::npos)
        << "writer phase changes must go through SetWriterFinalizePhase so they count as progress";
    EXPECT_NE(writerBody.find("SetWriterFinalizePhase(kWriterPhaseWritingTrailer)"), std::string::npos);
}

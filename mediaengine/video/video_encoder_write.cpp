#include "video_encoder_internal.h"

bool VideoEncoder::NormalizePacketColorMetadataIfNeeded(AVPacket* packet) {
    if (!packet || !stream || packet->stream_index != stream->index ||
        !ce::video_metadata::SupportsCodecColorHeaderNormalization(stream->codecpar->codec_id)) {
        return true;
    }

    const int result =
        ce::video_metadata::NormalizePacketColorMetadata(packet, stream->codecpar, codecCtx->time_base);
    if (result < 0) {
        char error[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(result, error, sizeof(error));
        if (!ShouldEncodeHdrOutput()) {
            // As at the open (video_encoder_codec.cpp): the picture matters more than how its header describes SDR.
            if (const auto log = colorHeaderKeptLog.Observe(ce::log_meter::FieldKey(result))) {
                DLL_Log("[SDR Metadata] WARNING: Failed to normalize packet-carried sequence header: %d (%s); the packet "
                        "is written with the encoder's own%s",
                        result, error, ce::log_meter::SuppressedNote(log.suppressed).c_str());
            }
            return true;
        }
        // Drop only this packet and record the loss. The session-level discard
        // flag is never set here: one unnormalizable metadata packet must not
        // delete a recording's committed frames (see ce::mux disposition).
        DLL_Log(
            "[HDR Metadata] ERROR: Failed to normalize packet-carried sequence header: %d (%s); dropping this "
            "packet, output will report as degraded",
            result, error);
        colorMetadataDropCount.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (result > 0 && !packetColorMetadataLogged) {
        DLL_Log(
            "[%s Metadata] Normalized packet-carried sequence header; matching and ordinary packets bypass "
            "the metadata filter",
            ShouldEncodeHdrOutput() ? "HDR" : "SDR");
        packetColorMetadataLogged = true;
    }
    return true;
}

void VideoEncoder::WriteFrame(AVPacket* pkt) {
    // Audio threads and the encoder thread write here at the same time. The
    // encoder thread never holds the engine's muxMutex: the capture thread may
    // hold it while it waits for room in the encoder queue.
    std::lock_guard<std::mutex> writeLock(packetWriteMutex);
    if (!fileOpened || !fmtCtx)
        return;
    if (liveOutput && liveOutputFailed.load(std::memory_order_acquire))
        return;
    // The writer may be blocked in a kernel write whose deadline passed; only
    // another thread can break it, and this is the one producing every packet.
    CancelExpiredOutputIo("write_frame");

    if (!NormalizePacketColorMetadataIfNeeded(pkt)) {
        return;
    }

    // Rescale timestamps from codec time_base to stream time_base
    AVStream* st = fmtCtx->streams[pkt->stream_index];
    AVRational codec_tb;

    if (pkt->stream_index == stream->index) {
        // Video packet - use video codec time_base
        codec_tb = codecCtx->time_base;
    } else {
        // Audio packet - audio time_base is typically 1/sample_rate
        // The audio encoder uses PTS = sample_count, so time_base is {1,
        // sample_rate}
        codec_tb = {1, st->codecpar->sample_rate};

        // Verify audio packet flow on a bounded cadence (~5-10 s at typical
        // 47-94 pkt/s); per-packet lines are unnecessary at trace level.
        if (audioPacketCount++ % 500 == 0) {
            DLL_Log(
                "[VideoEncoder] Queuing audio pkt #%d size=%d pts=%lld "
                "dur=%lld stream_idx=%d",
                audioPacketCount, pkt->size, (long long)pkt->pts, (long long)pkt->duration, pkt->stream_index);
        }
    }

    // Debug: log first 20 video packets with DTS to verify B-frame ordering
    if (pkt->stream_index == stream->index && videoPacketCount++ < 20) {
        bool isKeyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        bool isTiny = (pkt->size <= 5 && codecCtx->max_b_frames > 0);
        bool isTemporalDelimiter = false;
        if (isTiny && pkt->size >= 3 && pkt->data) {
            uint8_t obuType = (pkt->data[0] >> 3) & 0x0F;
            if (obuType == 2)
                isTemporalDelimiter = true;
        }
        const char* type = isKeyframe ? "KEY" : (isTemporalDelimiter ? "TD" : (isTiny ? "SEF" : "DATA"));
        DLL_Log(
            "[VideoEncoder] Queuing video pkt #%d: pts=%lld dts=%lld dur=%lld "
            "size=%d %s codec_tb=%d/%d st_tb=%d/%d",
            videoPacketCount, (long long)pkt->pts, (long long)pkt->dts, (long long)pkt->duration, pkt->size, type,
            codec_tb.num, codec_tb.den, st->time_base.num, st->time_base.den);
    }

    // Track packet types for B-frame quality diagnostics
    if (pkt->stream_index == stream->index) {
        packetStats.totalPackets++;
        if (pkt->flags & AV_PKT_FLAG_KEY) {
            packetStats.keyframeBytes += pkt->size;
            packetStats.keyframeCount++;
        } else if (pkt->size <= 5 && codecCtx->max_b_frames > 0) {
            // Check for AV1 temporal delimiter OBUs.
            // Temporal delimiters (OBU type 2) have header byte 0x12 at pkt->data[0].
            // They are normal AV1 frame-boundary markers that players ignore.
            bool isTemporalDelimiter = false;
            if (pkt->size >= 3 && pkt->data) {
                // OBU header byte: bits 3-6 = obu_type, type 2 = temporal delimiter
                uint8_t obuType = (pkt->data[0] >> 3) & 0x0F;
                if (obuType == 2) {
                    isTemporalDelimiter = true;
                }
            }
            if (!isTemporalDelimiter) {
                packetStats.sefBytes += pkt->size;
                packetStats.sefCount++;
            }
        } else if (pkt->size < 2000 && codecCtx->max_b_frames > 0) {
            // Likely a leaf B-frame with near-zero bit allocation.
            // Only classify when B-frames are active — small P-frames are
            // normal in non-B-frame mode and shouldn't be flagged.
            packetStats.bframeBytes += pkt->size;
            packetStats.bframeCount++;
        } else {
            packetStats.refBytes += pkt->size;

            packetStats.refCount++;
        }

        // Log packet type distribution every 600 packets (~5 seconds at 120fps)
        if (packetStats.totalPackets > 0 && packetStats.totalPackets % 600 == 0) {
            int total = packetStats.totalPackets;
            int64_t avgKey = packetStats.keyframeCount > 0 ? packetStats.keyframeBytes / packetStats.keyframeCount : 0;
            int64_t avgRef = packetStats.refCount > 0 ? packetStats.refBytes / packetStats.refCount : 0;
            int64_t avgB = packetStats.bframeCount > 0 ? packetStats.bframeBytes / packetStats.bframeCount : 0;
            DLL_Log(
                "[VideoEncoder] PACKET STATS (%d pkts): "
                "Key=%d(avg %lldKB) Ref=%d(avg %lldKB) "
                "SEF=%d(%d%%) B-small=%d(avg %lldB)",
                total, packetStats.keyframeCount, avgKey / 1024, packetStats.refCount, avgRef / 1024,
                packetStats.sefCount, total > 0 ? packetStats.sefCount * 100 / total : 0, packetStats.bframeCount,
                avgB);

            // Warn about B-frame quality oscillation
            if (packetStats.sefCount + packetStats.bframeCount > total / 3 && avgRef > 0 && avgB > 0 &&
                avgB < avgRef / 50) {
                DLL_Log(
                    "[VideoEncoder] WARNING: B-frame quality oscillation detected! "
                    "B-frames average %lldB vs reference frames %lldKB (ratio 1:%lld). "
                    "Consider b_frames=0 for smoothest capture.",
                    avgB, avgRef / 1024, avgRef / (avgB > 0 ? avgB : 1));
            }
        }
    }

    // Rescale timestamps properly using FFmpeg's exact rational math
    av_packet_rescale_ts(pkt, codec_tb, st->time_base);
    if (pkt->stream_index == stream->index && pkt->dts == AV_NOPTS_VALUE) {
        pkt->dts = pkt->pts;
    }

    // DEBUG: Log PTS after rescaling and detect corruption
    if (pkt->stream_index == stream->index) {
        if (vidDebugCount++ < 20 || pkt->pts < 0) {
            DLL_Log("[VideoEncoder] PTS PRECISE: frame=%lld pts_us=%lld st_tb=%d/%d", pkt->pts, pkt->pts,
                    st->time_base.num, st->time_base.den);
        }

        // DEBUG LEAK: Log queue stats every 600 video frames (~5 s at 120 fps).
        // The CRITICAL overflow line below fires on the first cadence hit after
        // the condition appears; the condition is persistent, so a ≤5 s delay
        // does not lose it. The trend line needs only enough samples to show a
        // queue that grows over time.
        if (vidDebugCount % 600 == 0) {
            size_t qBytes = currentQueueBytes.load();
            size_t qSize = 0;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                qSize = packetQueue.size();
            }
            const size_t queueLimit = ActiveQueueLimitBytes();
            DLL_Log("[VideoEncoder] QUEUE STATS: Count=%zu Bytes=%zu (Max=%zu)", qSize, qBytes, queueLimit);

            // Memory safety check
            if (qBytes > queueLimit) {
                DLL_Log("[VideoEncoder] CRITICAL: Queue exceeds limit! Dropping disabled?");
            }
        }
    }

    // CRITICAL: For video packets, explicitly set duration after rescaling.
    // In CFR mode, the Bresenham PTS distribution (e.g. 120fps at 1/1000 time_base
    // produces gaps of 8,8,9,8,8,9...) means a fixed duration of 8 leaves a 1ms
    // gap for every 9ms step.  Compute each frame's exact duration from the
    // sequential PTS difference so it always matches the actual PTS spacing.
    if (pkt->stream_index == stream->index) {
        int64_t preClampDuration = pkt->duration;
        int fps = codecCtx->framerate.num;
        if (fps <= 0)
            fps = 60;
        if (!savedConfig.useVFR) {
            // CFR: derive per-frame duration from the Bresenham PTS sequence.
            // Round-trip the already-rescaled PTS back to the codec frame number
            // so the calculation is independent of packet arrival order (critical
            // for B-frame codecs that output packets in decode order).
            //
            // Try codec-provided duration first (NVENC sets this correctly including
            // for AV1 B-frames and SEF packets), fall back to round-trip rescaling.
            if (pkt->duration > 0) {
                // Codec provided a valid duration — use it directly
            } else {
                int64_t frameNum = av_rescale_q_rnd(pkt->pts, st->time_base, codecCtx->time_base, AV_ROUND_NEAR_INF);
                int64_t nextPts = av_rescale_q(frameNum + 1, codecCtx->time_base, st->time_base);
                pkt->duration = nextPts - pkt->pts;
            }
            // Clamp duration to sane range for CFR: [1, fps] to prevent
            // 0-duration or extreme-duration packets from corrupting the
            // MKV container timeline.  AV1 SEF packets can produce duration=0
            // from the codec, and round-trip rescaling can produce 0 or 2
            // due to integer rounding at non-power-of-2 FPS.
            // An AV1 packet holding committed show-existing slots spans them.
            if (pkt->duration <= 0)
                pkt->duration = 1;
            pkt->duration = ce::mux::ClampCfrVideoPacketDuration(pkt->duration, av1Repeats.HeldSlotsInSink(),
                                                                 codecCtx->time_base, st->time_base);
        } else {
            pkt->duration = av_rescale(1, st->time_base.den, fps);
        }
        if (pkt->duration <= 0)
            pkt->duration = 1;
        if (pkt->duration != preClampDuration) {
            packetDurationClampCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Track authoritative encoded video duration from packet timeline.
    if (pkt->stream_index == stream->index) {
        int64_t packetPts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
        if (packetPts == AV_NOPTS_VALUE) {
            negativePtsCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            const bool reordered = codecCtx->max_b_frames > 0 || codecCtx->has_b_frames > 0;
            const ce::mux::PacketOrderCheck::Verdict order = videoPacketOrder.Observe(packetPts, pkt->dts, reordered);
            if (order.negative) {
                negativePtsCount.fetch_add(1, std::memory_order_relaxed);
            }
            if (order.backwards) {
                nonMonotonicPtsCount.fetch_add(1, std::memory_order_relaxed);
                const auto log =
                    diagnostics.packetOrderLog.Observe(ce::log_meter::FieldKey(reordered ? 1 : 0), GetTickCount64());
                if (log) {
                    DLL_Log("[VideoEncoder] WARNING: non-monotonic packet %s prev=%lld cur=%lld dur=%lld%s",
                            reordered ? "dts" : "pts", static_cast<long long>(order.previous),
                            static_cast<long long>(order.current), static_cast<long long>(pkt->duration),
                            ce::log_meter::SuppressedNote(log.suppressed).c_str());
                }
            }
            int64_t packetDuration = pkt->duration;
            if (packetDuration <= 0) {
                packetDuration = av_rescale_q(1, codec_tb, st->time_base);
                if (packetDuration <= 0) {
                    packetDuration = 1;
                }
            }
            int64_t packetEnd = packetPts + packetDuration;
            int64_t packetEndUs = av_rescale_q(packetEnd, st->time_base, AVRational{1, 1000000});
            int64_t prevEndUs = encodedDurationUs.load(std::memory_order_relaxed);
            if (packetEndUs > prevEndUs) {
                encodedDurationUs.store(packetEndUs, std::memory_order_relaxed);
            }
        }
    }

    // ASYNC WRITE: Push to queue instead of writing directly

    // A recording preserves bitstream validity with backpressure. A live stream
    // cannot do that: blocking capture would move video away from the existing
    // audio/CFR clocks. If two seconds of encoded output cannot drain, fail the
    // session as a unit rather than dropping packets into a corrupt stream.
    const size_t queueLimit = ActiveQueueLimitBytes();
    const size_t packetBytes = static_cast<size_t>(std::max(pkt->size, 0)) + sizeof(AVPacket);
    if (liveOutput) {
        const size_t queueBytes = currentQueueBytes.load(std::memory_order_relaxed);
        if (ce::live_stream::ExceedsQueueBudget(queueBytes, packetBytes, queueLimit)) {
            lastMuxOverloadTickMs.store(GetTickCount64(), std::memory_order_relaxed);
            muxBackpressureCount.fetch_add(1, std::memory_order_relaxed);
            PublishRuntimeState();
            DLL_Log("[LiveStream] Encoded output queue exceeded its bounded latency budget (%zu/%zu bytes)",
                    queueBytes, queueLimit);
            RequestLiveOutputFailure("queue_budget", AVERROR_BUFFER_TOO_SMALL);
            return;
        }
    }

    // IMPORTANT: Never drop encoded packets from a recording, because that
    // causes visible corruption. Apply backpressure to the encode thread.
    // If storage is extremely slow, this will manifest as stutter/dropped input
    // frames (FrameQueue will drop/duplicate), but the bitstream stays valid.
    uint64_t backpressureWaitUs = 0;
    while (!liveOutput) {
        size_t qBytes = currentQueueBytes.load(std::memory_order_relaxed);
        if (qBytes <= queueLimit) {
            break;
        }

        lastMuxOverloadTickMs.store(GetTickCount64(), std::memory_order_relaxed);
        muxBackpressureCount.fetch_add(1, std::memory_order_relaxed);
        PublishRuntimeState();

        if (diagnostics.overloadLogCount++ % 60 == 0) {
            DLL_Log(
                "[VideoEncoder] WARNING: Packet queue overloaded (%zu bytes) - "
                "applying backpressure",
                qBytes);
        }

        // A full queue can stop all further WriteFrame calls before the I/O
        // deadline. Keep cancelling the stuck write here too, outside the queue
        // mutex, so the encoder can leave this wait and shutdown can join it.
        CancelExpiredOutputIo("backpressure");

        // Wait briefly for writer to drain.
        const auto waitStart = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(queueMutex);
        queueCV.wait_for(lock, std::chrono::milliseconds(2), [this] {
            return currentQueueBytes.load(std::memory_order_relaxed) <= ActiveQueueLimitBytes() || isStopping ||
                   !writerRunning;
        });
        backpressureWaitUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart)
                .count());
        if (isStopping || !writerRunning) {
            break;
        }
    }
    if (backpressureWaitUs > 0) {
        const uint32_t waitUs32 = SaturatingToUint32(backpressureWaitUs);
        muxBackpressureWaitUs.store(waitUs32, std::memory_order_relaxed);
        UpdateAtomicPeak(muxBackpressureMaxWaitUs, waitUs32);
    }

    AVPacket* clonePkt = av_packet_clone(pkt);
    if (clonePkt) {
        bool rejectedByLiveBudget = false;
        ce::mux::MuxQueuePressureUpdate pressure;
        MuxPressureWindow pressureWindow;
        size_t pressureQueuedBytes = 0;
        uint32_t pressureQueuedPackets = 0;
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            const size_t queuedBytes = currentQueueBytes.load(std::memory_order_relaxed);
            const size_t clonedBytes = static_cast<size_t>(std::max(clonePkt->size, 0)) + sizeof(AVPacket);
            rejectedByLiveBudget =
                liveOutput && (liveOutputFailed.load(std::memory_order_acquire) ||
                               ce::live_stream::ExceedsQueueBudget(queuedBytes, clonedBytes, queueLimit));
            if (!rejectedByLiveBudget) {
                packetQueue.push(clonePkt);
                currentQueueBytes += clonedBytes;
                currentQueuePackets.store(SaturatingToUint32(packetQueue.size()), std::memory_order_relaxed);

                muxEnqueuedBytesTotal += clonedBytes;
                muxEnqueuedPayloadBytes.fetch_add(static_cast<uint64_t>(std::max(clonePkt->size, 0)),
                                                  std::memory_order_relaxed);
                const uint64_t nowMs = GetTickCount64();
                pressureQueuedBytes = currentQueueBytes.load(std::memory_order_relaxed);
                pressureQueuedPackets = SaturatingToUint32(packetQueue.size());
                pressure = muxQueuePressure.Observe(pressureQueuedBytes, queueLimit, nowMs);
                if (pressure.event != ce::mux::MuxQueuePressureEvent::kNone) {
                    pressureWindow = TakeMuxPressureWindowLocked(nowMs);
                } else if (!muxQueuePressure.EpisodeActive() &&
                           (nowMs < muxPressureWindowStartMs ||
                            nowMs - muxPressureWindowStartMs >= ce::mux::kMuxPressureBaselineRefreshMs)) {
                    // Keep the baseline recent so a raised report describes
                    // the seconds that led up to it, not the whole recording.
                    TakeMuxPressureWindowLocked(nowMs);
                }
            }
        }
        if (pressure.event != ce::mux::MuxQueuePressureEvent::kNone) {
            LogMuxQueuePressure(pressure, pressureWindow, pressureQueuedBytes, pressureQueuedPackets, queueLimit);
        }
        if (rejectedByLiveBudget) {
            av_packet_free(&clonePkt);
            RequestLiveOutputFailure("queue_budget", AVERROR_BUFFER_TOO_SMALL);
            return;
        }
        UpdateAtomicPeak(peakQueueBytes, static_cast<size_t>(currentQueueBytes.load(std::memory_order_relaxed)));
        UpdateAtomicPeak(peakQueuePackets, currentQueuePackets.load(std::memory_order_relaxed));
        PublishRuntimeState();
        queueCV.notify_one();
    } else {
        // Never drop an encoded packet silently: the PTS grid already advanced
        // past it, so the loss would surface as an unattributed hole. Record it
        // and end the session cleanly instead of corrupting the rest.
        RequestOutputFailure("clone_packet", AVERROR(ENOMEM));
    }
}

void VideoEncoder::ResetMuxQueuePressure() {
    std::lock_guard<std::mutex> lock(queueMutex);
    muxQueuePressure.Reset();
    muxEnqueuedBytesTotal = 0;
    muxEnqueuedPayloadBytes.store(0, std::memory_order_relaxed);
    muxPressureWindowStartMs = GetTickCount64();
    muxPressureWindowEnqueuedBytes = 0;
    muxPressureWindowWrittenBytes = 0;
    muxPressureWindowBusyUs = 0;
    muxWriterActivity.Reset();
    slowMuxWrites = {};
}

void VideoEncoder::SetOutputByteShare(double share) {
    av1Repeats.SetByteShare(share);
}

ce::media::MuxFlowSnapshotV1 VideoEncoder::GetMuxFlowSnapshot() const {
    ce::media::MuxFlowSnapshotV1 snapshot;
    snapshot.valid = 1;
    snapshot.enqueuedBytes = muxEnqueuedPayloadBytes.load(std::memory_order_relaxed);
    snapshot.writtenBytes = muxWriterActivity.WrittenBytes();
    snapshot.writerBusyUs = muxWriterActivity.CompletedBusyUs();
    snapshot.queuedBytes = currentQueueBytes.load(std::memory_order_relaxed);
    snapshot.queueLimitBytes = ActiveQueueLimitBytes();
    snapshot.bitrateFollows = av1Repeats.FollowsByteShare() ? 1 : 0;
    snapshot.bitrateReduced = av1Repeats.ByteShareReduced() ? 1 : 0;
    return snapshot;
}

VideoEncoder::MuxPressureWindow VideoEncoder::TakeMuxPressureWindowLocked(uint64_t nowMs) {
    const ce::mux::MuxWriterActivitySnapshot activity =
        muxWriterActivity.TakeWindowSnapshot(ce::mux::MuxSteadyNowUs());
    const uint64_t written = activity.writtenBytes;
    const uint64_t busyUs = activity.effectiveBusyUs;
    MuxPressureWindow window;
    window.windowMs = nowMs >= muxPressureWindowStartMs ? nowMs - muxPressureWindowStartMs : 0;
    window.maxWriteUs = activity.maxWriteUs;
    window.rates = ce::mux::ComputeMuxWriterWindowRates(
        written >= muxPressureWindowWrittenBytes ? written - muxPressureWindowWrittenBytes : 0,
        muxEnqueuedBytesTotal >= muxPressureWindowEnqueuedBytes
            ? muxEnqueuedBytesTotal - muxPressureWindowEnqueuedBytes
            : 0,
        busyUs >= muxPressureWindowBusyUs ? busyUs - muxPressureWindowBusyUs : 0, window.windowMs * 1000u);
    muxPressureWindowStartMs = nowMs;
    muxPressureWindowEnqueuedBytes = muxEnqueuedBytesTotal;
    muxPressureWindowWrittenBytes = written;
    muxPressureWindowBusyUs = busyUs;
    return window;
}

void VideoEncoder::LogMuxQueuePressure(const ce::mux::MuxQueuePressureUpdate& update, const MuxPressureWindow& window,
                                       size_t queuedBytes, uint32_t queuedPackets, size_t limitBytes) {
    constexpr double kMiB = 1024.0 * 1024.0;
    const ce::mux::MuxWriterWindowRates& rates = window.rates;
    if (update.event == ce::mux::MuxQueuePressureEvent::kRaised) {
        // A writer busy in its write calls nearly the whole window is waiting
        // on the output target; an idle one was not being serviced.
        const bool writerBlockedOnOutput = rates.busyPermille >= 900;
        DLL_Log(
            "[VideoEncoder] WARNING: Mux write queue reached %u%% of its limit (%.1f/%.1f MB, %u packets, "
            "episode %llums). Last %llums: writer %.2f MB/s vs encoder %.2f MB/s, writer busy in writes %u.%u%%, "
            "slowest write %.1fms. %s Packets are never dropped; at 100%% the encoder is held back (capture "
            "stutter).",
            update.fillPermille / 10u, static_cast<double>(queuedBytes) / kMiB, static_cast<double>(limitBytes) / kMiB,
            queuedPackets, static_cast<unsigned long long>(update.episodeDurationMs),
            static_cast<unsigned long long>(window.windowMs), static_cast<double>(rates.writerBytesPerSecond) / kMiB,
            static_cast<double>(rates.encoderBytesPerSecond) / kMiB, rates.busyPermille / 10u, rates.busyPermille % 10u,
            static_cast<double>(window.maxWriteUs) / 1000.0,
            writerBlockedOnOutput ? "The output target (disk or network share) is not keeping up."
                                  : "The writer was mostly idle; its thread is not being serviced.");
        return;
    }
    DLL_Log(
        "[VideoEncoder] Mux write queue recovered: %u%% (%.1f MB) after a %llums episode that peaked at %.1f MB "
        "(band %u%%). Last %llums: writer %.2f MB/s vs encoder %.2f MB/s, writer busy in writes %u.%u%%, slowest "
        "write %.1fms",
        update.fillPermille / 10u, static_cast<double>(queuedBytes) / kMiB,
        static_cast<unsigned long long>(update.episodeDurationMs), static_cast<double>(update.episodePeakBytes) / kMiB,
        update.bandPermille / 10u, static_cast<unsigned long long>(window.windowMs),
        static_cast<double>(rates.writerBytesPerSecond) / kMiB, static_cast<double>(rates.encoderBytesPerSecond) / kMiB,
        rates.busyPermille / 10u, rates.busyPermille % 10u, static_cast<double>(window.maxWriteUs) / 1000.0);
}

void VideoEncoder::ObserveMuxWrite(size_t packetBytes, uint64_t fileBytes, uint64_t writeUs) {
    muxWriterActivity.EndWrite(packetBytes, writeUs);
    ce::mux::SlowMuxWriteReport report;
    if (slowMuxWrites.Observe(writeUs, fileBytes, GetTickCount64(), &report)) {
        LogSlowMuxWrites(report);
    }
}

void VideoEncoder::LogSlowMuxWrites(const ce::mux::SlowMuxWriteReport& report) const {
    constexpr double kMiB = 1024.0 * 1024.0;
    DLL_Log(
        "[VideoEncoder] Output target paused: %u write(s) took %.0f ms or more%s, %.1f ms in "
        "total, longest %.1f ms for %.1f MB. Nothing is lost, packets wait in the queue (now %.1f MB, peak %.1f MB "
        "of %.1f MB); a WARNING follows if it fills to %u%%",
        report.writes, static_cast<double>(ce::mux::kSlowMuxWriteThresholdUs) / 1000.0,
        report.firstReport ? "" : " since the last report",
        static_cast<double>(report.blockedUs) / 1000.0, static_cast<double>(report.longestUs) / 1000.0,
        static_cast<double>(report.longestFileBytes) / kMiB,
        static_cast<double>(currentQueueBytes.load(std::memory_order_relaxed)) / kMiB,
        static_cast<double>(peakQueueBytes.load(std::memory_order_relaxed)) / kMiB,
        static_cast<double>(ActiveQueueLimitBytes()) / kMiB, ce::mux::kMuxQueuePressureBandsPermille[0] / 10u);
}

void VideoEncoder::PublishRuntimeState() {
    if (!pSharedMem) {
        return;
    }

    // Keep reads and potentially slow GPU-priority work outside publication.
    uint32_t flags = 0;
    uint64_t nowMs = GetTickCount64();

    constexpr uint64_t kOverloadHoldMs = 1000;
    uint64_t encTick = lastEncoderOverloadTickMs.load(std::memory_order_relaxed);
    uint64_t muxTick = lastMuxOverloadTickMs.load(std::memory_order_relaxed);

    if (encTick != 0 && (nowMs - encTick) <= kOverloadHoldMs) {
        flags |= ce::capture_policy::kEncoderOverloadFlagEncoder;
    }
    if (pSharedMem->runtimeState.encoderBottlenecked.load(std::memory_order_relaxed) != 0) {
        flags |= ce::capture_policy::kEncoderOverloadFlagEncoder;
    }
    if (muxTick != 0 && (nowMs - muxTick) <= kOverloadHoldMs) {
        flags |= ce::capture_policy::kEncoderOverloadFlagMux;
    }

    const double encodeMs = static_cast<double>(std::max<int64_t>(lastEncodeTimeUs, 0)) / 1000.0;
    // The encoder queue hides a slow encoder from the hand-over time until it is full.
    UpdateAdaptiveGpuThreadPriority(
        nowMs, encodeMs,
        (flags & ce::capture_policy::kEncoderOverloadFlagEncoder) != 0 || submitQueue.Backlogged());
    const double sustainFps = ce::capture_policy::GetEncoderSustainableOutputFps(encodeMs);
    const uint32_t sustainFpsX100 =
        sustainFps > 0.0 ? static_cast<uint32_t>(std::clamp(sustainFps * 100.0, 0.0, 4294967295.0)) : 0u;
    auto publication = pSharedMem.Publish();
    if (!publication)
        return;
    publication->runtimeState.encoderOverloadFlags.store(flags, std::memory_order_relaxed);
    publication->runtimeState.encoderSustainFpsX100.store(sustainFpsX100, std::memory_order_relaxed);

    size_t qBytes = currentQueueBytes.load(std::memory_order_relaxed);
    uint32_t qBytes32 = (qBytes > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)qBytes;
    publication->runtimeState.muxQueueBytes.store(qBytes32, std::memory_order_relaxed);
    // A replay session's bytes are what its buffer holds, published with the buffer's own telemetry.
    if (!replayState || !replayState->enabled.load(std::memory_order_acquire))
        publication->runtimeState.sessionBytes.store(muxWriterActivity.WrittenBytes(), std::memory_order_relaxed);
    publication->runtimeState.muxQueuePackets.store(currentQueuePackets.load(std::memory_order_relaxed),
                                                   std::memory_order_relaxed);
    publication->runtimeState.muxQueuePeakBytes.store(peakQueueBytes.load(std::memory_order_relaxed),
                                                     std::memory_order_relaxed);
    publication->runtimeState.muxQueuePeakPackets.store(peakQueuePackets.load(std::memory_order_relaxed),
                                                       std::memory_order_relaxed);
    publication->runtimeState.muxBackpressureCount.store(muxBackpressureCount.load(std::memory_order_relaxed),
                                                        std::memory_order_relaxed);
    publication->runtimeState.muxBackpressureWaitUs.store(muxBackpressureWaitUs.load(std::memory_order_relaxed),
                                                         std::memory_order_relaxed);
    publication->runtimeState.muxBackpressureMaxWaitUs.store(muxBackpressureMaxWaitUs.load(std::memory_order_relaxed),
                                                            std::memory_order_relaxed);
    publication->runtimeState.packetDurationClamps.store(packetDurationClampCount.load(std::memory_order_relaxed),
                                                        std::memory_order_relaxed);
    publication->runtimeState.negativePtsCount.store(negativePtsCount.load(std::memory_order_relaxed),
                                                    std::memory_order_relaxed);
    publication->runtimeState.nonMonotonicPtsCount.store(nonMonotonicPtsCount.load(std::memory_order_relaxed),
                                                        std::memory_order_relaxed);
}

#include "video_encoder_internal.h"
#include "common/logging/log_meter.h"

#include <utility>

// The single encoder submit/drain of every capture method. Inject, screen-grab
// (WGC / DXGI duplication) and repeat frames used to carry three copies of this
// loop, and only the inject copy measured send/receive time and packet latency,
// so screen-grab overload could not be told apart from inject overload.

namespace {

uint64_t ElapsedUs(PerfTimer::TimePoint start) {
    return static_cast<uint64_t>(std::max(0.0, PerfTimer::elapsed_ms(start, PerfTimer::now()) * 1000.0));
}

}  // namespace

uint64_t VideoEncoder::GetEncoderInFlightFrames() const {
    // Frames in the encoder queue count from their hand-over (encoder_submit_queue.h).
    // AV1 show-existing slots wait behind the packet of the frame they re-show.
    return submitTelemetry.InFlight() + av1Repeats.PendingSlots();
}

void VideoEncoder::EmitVideoPacket(AVPacket* packet) {
    packet->stream_index = stream->index;
    if (onPacket)
        onPacket(packet);
}

int VideoEncoder::DrainEncoderPackets(AVPacket* pkt, const char* label, bool logPacketDebug) {
    int drained = 0;
    while (true) {
        const auto receiveStart = PerfTimer::now();
        const int ret = avcodec_receive_packet(codecCtx, pkt);
        submitTelemetry.OnReceiveCall(ElapsedUs(receiveStart));
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            break;
        if (ret < 0) {
            const auto log = diagnostics.receiveFailureLog.Observe(ce::log_meter::FieldKey(ret), GetTickCount64());
            if (log) {
                char errbuf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
                DLL_Log("[VideoEncoder] %s receive_packet failed: %d (%s)%s", label, ret, errbuf,
                        ce::log_meter::SuppressedNote(log.suppressed).c_str());
            }
            break;
        }

        ++drained;
        const int64_t packetKey = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        // The encoder has read this frame: its pool texture may be reused now.
        if (encoderInputRetention.Size() > 0)
            encoderInputRetention.ReleaseForPacket(packetKey);
        submitTelemetry.OnPacket(packetKey);
        if (logPacketDebug) {
            DLL_Log("[VideoEncoder] %s received pkt: pts=%lld dts=%lld size=%d flags=%d", label, pkt->pts,
                    pkt->dts, pkt->size, pkt->flags);
        }
        // CFR: time_base is 1/fps, so one unit. VFR: time_base is 1 us.
        pkt->duration = savedConfig.useVFR ? 1000000 / (savedConfig.fps > 0 ? savedConfig.fps : 60) : 1;

        av1Repeats.WritePacket(pkt, [this](AVPacket* out) { EmitVideoPacket(out); });
        av_packet_unref(pkt);
    }
    // A receive pushes a submission that was still pending inside the encoder (encode.c), so its reconfiguration can
    // complete here rather than in a send. Observe the counters while the context still holds the rates that caused
    // any advance, before a later send replaces them.
    av1Repeats.ObserveOutstandingChange(codecCtx);
    return drained;
}

bool VideoEncoder::SendFrameToEncoder(AVFrame* frame, ce::media::gpu_stage::Path path, const char* label,
                                      AVPacket* pkt, int* packetCount, bool logPacketDebug) {
    const ce::media::Av1SubmitRates rates = av1Repeats.PrepareSubmit(frame);
    bool success = false;
    if (encoderBridgeInUse) {
        success = HandOffFrameToEncoder(frame, rates, path, label, logPacketDebug);
    } else {
        success = SendFrameNow(frame, rates, &path, label, pkt, packetCount, logPacketDebug);
        if (success)
            submitTelemetry.OnAccepted();
    }
    if (!success)
        av1Repeats.OnSubmitDropped(frame->pts);
    LogEncoderTimingWindow();
    LogGpuStageTiming(path);
    // Inject source-read markers are polled here and after AV1 show-existing
    // repeats (RepeatLastFrame), both on the capture thread, which owns CE's
    // immediate context (source_read_markers.h).
    PollSourceReadCompletion();
    return success;
}

// Runs on the thread that drives the encoder: the encoder thread under the
// encoder device bridge, else the capture thread. `probePath` brackets the
// submit with GPU timestamps on CE's device, which only makes sense where the
// encoder shares it.
bool VideoEncoder::SendFrameNow(AVFrame* frame, const ce::media::Av1SubmitRates& rates,
                                const ce::media::gpu_stage::Path* probePath, const char* label, AVPacket* pkt,
                                int* packetCount, bool logPacketDebug) {
    int drained = DrainEncoderPackets(pkt, label, logPacketDebug);
    av1Repeats.BeforeSend(codecCtx, rates);
    av1Repeats.BoundSavings(codecCtx, frame);
    const auto timedSend = [&]() {
        const ce::media::gpu_stage::Path* path = std::exchange(probePath, nullptr);
        if (path) {
            D3D11ScopedLock lock(instance.d3d11Mutex);
            gpuStageMonitor.BeforeSend(*path, d3d11Context);
        }
        const auto sendStart = PerfTimer::now();
        const int result = avcodec_send_frame(codecCtx, frame);
        const uint64_t sendUs = ElapsedUs(sendStart);
        submitTelemetry.OnSendCall(sendUs);
        if (path) {
            D3D11ScopedLock lock(instance.d3d11Mutex);
            gpuStageMonitor.AfterSend(*path, d3d11Context, sendUs);
        }
        return result;
    };

    int ret = timedSend();
    int retries = 0;
    if (ret == AVERROR(EAGAIN)) {
        submitTelemetry.OnPipelineFull();
        // The writer thread publishes it with its next packet.
        lastEncoderOverloadTickMs.store(GetTickCount64(), std::memory_order_relaxed);
    }
    while (ret == AVERROR(EAGAIN) && retries < 10) {
        drained += DrainEncoderPackets(pkt, label, logPacketDebug);
        ret = timedSend();
        retries++;
    }
    const bool success = ret >= 0;
    av1Repeats.AfterSend(codecCtx, success);
    if (ret == AVERROR(EAGAIN)) {
        DLL_Log("[VideoEncoder] %s send_frame remained EAGAIN after %d drain attempts", label, retries);
    } else if (ret < 0) {
        const auto log = diagnostics.sendFailureLog.Observe(ce::log_meter::FieldKey(ret), GetTickCount64());
        if (log) {
            char errbuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errbuf, AV_ERROR_MAX_STRING_SIZE);
            DLL_Log("[VideoEncoder] %s send_frame failed: %d (%s)%s", label, ret, errbuf,
                    ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    } else {
        submitTelemetry.OnSubmitted(frame->pts);
        if (ce::media::EncoderReleasesInputOnSubmit(savedConfig.encoder.c_str()))
            RetainEncoderInputFrame(frame);
        drained += DrainEncoderPackets(pkt, label, logPacketDebug);
    }
    if (packetCount)
        *packetCount += drained;
    return success;
}

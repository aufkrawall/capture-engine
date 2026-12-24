#include "video_encoder_internal.h"
#include "encoder_pool_frame.h"
#include "common/logging/log_meter.h"

// The encoder device bridge (encoder_device_bridge.h) on the VideoEncoder side:
// pool frames on the encoder's own device, CE's work-device aliases of them,
// and the hand-over at a frame's fence to the encoder thread
// (encoder_submit_queue.h), which submits it once the CPU observes that fence
// complete.

namespace {

uint64_t ElapsedUs(PerfTimer::TimePoint start) {
    return static_cast<uint64_t>(std::max(0.0, PerfTimer::elapsed_ms(start, PerfTimer::now()) * 1000.0));
}

const char* WaitResultName(ce::media::EncoderDeviceBridge::WaitResult result) {
    using WaitResult = ce::media::EncoderDeviceBridge::WaitResult;
    switch (result) {
        case WaitResult::Complete:
            return "complete";
        case WaitResult::Timeout:
            return "timeout";
        case WaitResult::DeviceLost:
            return "device-lost";
        case WaitResult::Failed:
            return "failed";
    }
    return "unknown";
}

}  // namespace

ID3D11Texture2D* VideoEncoder::EncoderFrameTexture(const AVFrame* frame) {
    if (!frame || !frame->data[0])
        return nullptr;
    auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    if (!encoderBridgeInUse) {
        gpuMemory.TrackPoolTexture(texture);
        return texture;
    }
    ID3D11Texture2D* workTexture = encoderBridge.WorkTexture(texture);
    if (!workTexture) {
        const auto log = diagnostics.aliasFailureLog.Observe(ce::log_meter::FieldKey(0), GetTickCount64());
        if (log) {
            DLL_Log("[EncoderBridge] Opening a pool texture on CE's device failed (cached=%zu)%s",
                    encoderBridge.CachedTextureCount(), ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    }
    return workTexture;
}

void VideoEncoder::ReleaseEncoderFramesContexts() {
    DropPendingEncoderSubmits("frames-context-release");
    ownRateWork = {};
    blockActivity.Release();
    firstPass.Release();
    if (const size_t retained = encoderInputRetention.ReleaseAll())
        DLL_Log("[VideoEncoder] Released %zu retained encoder input frame(s) with the frames context", retained);
    if (hwFramesCtx)
        av_buffer_unref(&hwFramesCtx);
    if (hwDeviceCtx)
        av_buffer_unref(&hwDeviceCtx);
    if (d3d11FramesCtx)
        av_buffer_unref(&d3d11FramesCtx);
    if (encoderDeviceCtx)
        av_buffer_unref(&encoderDeviceCtx);
    const bool bridgeDevice = encoderBridge.Active();
    encoderBridge.Reset();
    if (bridgeDevice)
        DLL_Log("[EncoderBridge] Encoder D3D11 device released (references left=%lu)",
                encoderBridge.DeviceReferencesLeftAtRelease());
    gpuMemory.ResetPool();
    encoderBridgeInUse = false;
}

bool VideoEncoder::CreateEncoderFramesContext(const ResolvedVideoFormat& format, int framesWidth, int framesHeight) {
    ReleaseEncoderFramesContexts();
    const AVPixelFormat swFormat = format.d3d11SwFormat;
    const bool wantsBridge =
        format.codecPixFmt != AV_PIX_FMT_QSV && ce::media::EncoderUsesSeparateDevice(savedConfig.encoder.c_str());
    ce::video::OwnRateWork wantedOwn =
        wantsBridge ? ce::video::WantedOwnRateWork(savedConfig) : ce::video::OwnRateWork{};
    if (motionSearchGivenUp) {
        wantedOwn.firstPass = false;
        wantedOwn.lookahead = 0;
    }
    auto createBridged = [&](std::string* reason) -> bool {
        if (!encoderBridge.Create(d3d11Device, reason))
            return false;
        encoderDeviceCtx = ce::media::WrapEncoderDevice(encoderBridge.EncoderDevice());
        if (!encoderDeviceCtx) {
            *reason = "hwdevice init";
            return false;
        }
        if (!DeviceSupportsHwFrameSwFormat(encoderDeviceCtx, swFormat)) {
            *reason = "sw_format unsupported on the encoder device";
            return false;
        }
        d3d11FramesCtx = ce::media::AllocateD3D11FramesContext(encoderDeviceCtx, swFormat, framesWidth, framesHeight,
                                                               ce::media::kEncoderBridgePoolMiscFlags,
                                                               wantedOwn.Any() ? D3D11_BIND_SHADER_RESOURCE : 0);
        if (!d3d11FramesCtx) {
            *reason = "shared frames context init";
            return false;
        }
        // One real pool frame proves the format can be shared and opened on
        // CE's device before the codec opens; its alias stays cached.
        encoderBridgeInUse = true;
        AVFrame* probe = av_frame_alloc();
        ID3D11Texture2D* probeTexture =
            probe && ce::media::GetEncoderPoolFrame(d3d11FramesCtx, probe) >= 0 ? EncoderFrameTexture(probe) : nullptr;
        const bool shared = probeTexture != nullptr;
        if (shared && wantedOwn.Any())
            StartOwnRateWork(wantedOwn, probeTexture, framesWidth, framesHeight);
        av_frame_free(&probe);
        if (!shared) {
            *reason = "pool texture cannot be opened on CE's device";
            return false;
        }
        hwDeviceCtx = av_buffer_ref(encoderDeviceCtx);
        hwFramesCtx = av_buffer_ref(d3d11FramesCtx);
        if (!hwDeviceCtx || !hwFramesCtx) {
            *reason = "hw context reference";
            return false;
        }
        return true;
    };
    if (wantsBridge) {
        std::string reason;
        if (createBridged(&reason)) {
            ApplyGpuThreadPriority(currentGpuThreadPriority, "initial");
            DLL_Log("[EncoderBridge] %s runs on its own D3D11 device: pool=%s %dx%d shared-nt; CE's device carries "
                    "no encoder submit",
                    savedConfig.encoder.c_str(), GetPixFmtNameSafe(swFormat), framesWidth, framesHeight);
            return true;
        }
        DLL_Log("[EncoderBridge] Separate %s device unavailable (%s); the encoder shares CE's D3D11 device%s",
                savedConfig.encoder.c_str(), reason.c_str(),
                wantedOwn.Any() ? " and NVENC computes adaptive quantization, first pass and lookahead itself" : "");
        ReleaseEncoderFramesContexts();
    }

    if (!DeviceSupportsHwFrameSwFormat(d3d11DeviceCtx, swFormat)) {
        DLL_Log("[VideoEncoder] D3D11 HW frames do not support sw_format=%s on this device",
                GetPixFmtNameSafe(swFormat));
        return false;
    }
    d3d11FramesCtx = ce::media::AllocateD3D11FramesContext(d3d11DeviceCtx, swFormat, framesWidth, framesHeight, 0);
    if (!d3d11FramesCtx) {
        DLL_Log("[VideoEncoder] Failed to init D3D11 frames context");
        return false;
    }
    return true;
}

// Adaptive quantization, the first pass and the lookahead without NVENC's own
// work on the 3D engine. What cannot run here, the option plan leaves to NVENC.
void VideoEncoder::StartOwnRateWork(const ce::video::OwnRateWork& wanted, ID3D11Texture2D* frameTexture,
                                    int framesWidth, int framesHeight) {
    D3D11_TEXTURE2D_DESC desc = {};
    frameTexture->GetDesc(&desc);
    const char* encoder = savedConfig.encoder.c_str();
    const auto unavailable = [](const char* what, const std::string& reason) {
        DLL_Log("[OwnRateWork] Own %s unavailable (%s); NVENC computes it, which needs GPU time for every frame", what,
                reason.c_str());
    };
    std::string reason;
    if (wanted.firstPass || wanted.lookahead > 0) {
        ce::media::EncoderFirstPass::Settings settings;
        settings.fps = savedConfig.fps;
        settings.frameOffsets = wanted.firstPass;
        settings.framesAhead = static_cast<size_t>(wanted.lookahead);
        // The longest queue, the frame being converted and the one being encoded.
        settings.framesAtOnce =
            ce::media::ResolveSubmitQueueLimits(savedConfig.fps, 0, settings.framesAhead).max + 2;
        const bool started =
            firstPass.Init(d3d11Device, encoder, desc.Format, framesWidth, framesHeight, settings, &reason);
        ownRateWork.firstPass = started && wanted.firstPass;
        ownRateWork.lookahead = started ? wanted.lookahead : 0;
        if (!started)
            unavailable("first pass or lookahead", reason);
    }
    if (wanted.spatialAq || wanted.temporalAq || ownRateWork.lookahead > 0) {
        const ce::media::AqWeights weights = ce::media::AqWeightsFor(
            encoder, wanted.spatialAq, savedConfig.aqStrength, wanted.temporalAq, ownRateWork.lookahead > 0);
        if (blockActivity.Init(d3d11Device, encoder, desc.Format, framesWidth, framesHeight, weights, &reason)) {
            ownRateWork.spatialAq = wanted.spatialAq;
            ownRateWork.temporalAq = wanted.temporalAq;
            const ce::media::QpMapGrid grid = ce::media::QpMapGridFor(encoder, framesWidth, framesHeight);
            DLL_Log("[OwnRateWork] CE computes the block QPs: spatial=%d (strength=%d) temporal=%d lookahead=%d, %dx%d "
                    "blocks of %d, %.2f QP per doubling of a block's variance, %.2f of its change, %.2f of its uses",
                    wanted.spatialAq ? 1 : 0, savedConfig.aqStrength, wanted.temporalAq ? 1 : 0, ownRateWork.lookahead,
                    grid.columns, grid.rows, grid.block, weights.perActivity, weights.perChange, weights.perUse);
        } else {
            unavailable("adaptive quantization or lookahead", reason);
            ownRateWork.lookahead = 0;
        }
    }
    if (!ownRateWork.firstPass && ownRateWork.lookahead == 0)
        firstPass.Release();
    if (firstPass.Active())
        DLL_Log("[OwnRateWork] CE compares frames at %dx%d with NVENC's motion search: %.1f QP per doubling of "
                "what is left of a frame, %d frames ahead",
                firstPass.Width(), firstPass.Height(),
                ownRateWork.firstPass ? ce::media::FirstPassQpPerOctave(encoder) : 0.0, ownRateWork.lookahead);
}

// The motion search is an NVENC session of its own, and drivers limit how many
// a PC may have open. An encoder that does not open beside it is tried once more
// without it, so that a recording is not lost to an extra.
bool VideoEncoder::GiveUpMotionSearchForOpen() {
    if (!firstPass.Active() || motionSearchGivenUp)
        return false;
    motionSearchGivenUp = true;
    DLL_Log("[OwnRateWork] %s did not open beside CE's motion search; trying once more without it, NVENC does the "
            "first pass and lookahead itself",
            savedConfig.encoder.c_str());
    return ReplaceVideoCodecContext(avcodec_find_encoder_by_name(savedConfig.encoder.c_str()), "motion-search");
}

void VideoEncoder::AttachQpMap(ce::media::QueuedEncoderFrame& entry) {
    const ce::media::EncoderFirstPass::Forecast forecast =
        firstPass.Active() ? firstPass.Take() : ce::media::EncoderFirstPass::Forecast{};
    const int frameOffset = forecast.frameOffset;
    if (blockActivity.Active()) {
        const int measurement = std::exchange(entry.blockActivity, ce::media::EncoderBlockActivity::kNoMeasurement);
        {
            D3D11ScopedLock lock(instance.d3d11Mutex);
            entry.frame->opaque_ref =
                blockActivity.TakeQpMap(d3d11Context, measurement, frameOffset, forecast.following);
        }
        if (entry.frame->opaque_ref)
            return;
        const auto log = diagnostics.blockActivityLog.Observe(ce::log_meter::FieldKey(0), GetTickCount64());
        if (log) {
            DLL_Log("[OwnRateWork] No measurement for the frame at pts=%lld; it is encoded without adaptive "
                    "quantization%s",
                    static_cast<long long>(entry.frame->pts), ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    }
    if (frameOffset != 0) {
        entry.frame->opaque_ref = ce::media::UniformQpMap(
            ce::media::QpMapGridFor(savedConfig.encoder.c_str(), codecCtx->width, codecCtx->height), frameOffset);
    }
}

bool VideoEncoder::HandOffFrameToEncoder(AVFrame* frame, const ce::media::Av1SubmitRates& rates,
                                         ce::media::gpu_stage::Path path, const char* label, bool logPacketDebug) {
    AVFrame* held = av_frame_clone(frame);
    if (!held) {
        DLL_Log("[EncoderBridge] %s: could not reference the frame for the encoder thread", label);
        return false;
    }
    uint64_t fenceValue = 0;
    int activity = ce::media::EncoderBlockActivity::kNoMeasurement;
    AVFrame* smallFrame = nullptr;
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        // A repeat shows the picture of the frame before it and goes by what was found there.
        const bool repeat = path == ce::media::gpu_stage::Path::Repeat;
        if (repeat)
            activity = blockActivity.MeasureRepeat(d3d11Context);
        if (blockActivity.Active() && activity == ce::media::EncoderBlockActivity::kNoMeasurement)
            activity = blockActivity.Measure(d3d11Context, EncoderFrameTexture(frame), held);
        if (firstPass.Active() && !repeat)
            smallFrame = firstPass.Draw(d3d11Context, EncoderFrameTexture(frame));
        const auto start = PerfTimer::now();
        gpuStageMonitor.BeforeSend(path, d3d11Context);
        fenceValue = encoderBridge.SignalWorkDone(d3d11Context);
        gpuStageMonitor.AfterSend(path, d3d11Context, ElapsedUs(start));
    }
    if (fenceValue == 0) {
        blockActivity.Discard(activity);
        av_frame_free(&smallFrame);
        av_frame_free(&held);
        DLL_Log("[EncoderBridge] %s: fence signal on CE's device failed", label);
        return false;
    }
    if (!submitQueue.Running())
        StartEncoderThread();
    // Push() may wait for the encoder thread, which takes the D3D11 lock for the
    // QP map: no caller may hold that lock here.
    // The frame is accepted once handed over; if the encoder thread cannot send
    // it, that is logged there and leaves its hole to the CFR coverage check.
    submitTelemetry.OnAccepted();
    submitQueue.Push({held, fenceValue, rates, label, logPacketDebug, activity, smallFrame,
                      path != ce::media::gpu_stage::Path::Repeat},
                     [this] { return EncoderPoolMayGrow(); });
    return true;
}

void VideoEncoder::StartEncoderThread() {
    ce::media::EncoderSubmitQueue::Callbacks callbacks;
    callbacks.wait = [this](uint64_t fenceValue, DWORD timeoutMs) { return encoderBridge.Wait(fenceValue, timeoutMs); };
    const std::shared_ptr<AVPacket> packet(av_packet_alloc(), [](AVPacket* owned) { av_packet_free(&owned); });
    callbacks.send = [this, packet](ce::media::QueuedEncoderFrame& entry) {
        ObserveGpuTurn(entry);
        if (ownRateWork.Any())
            AttachQpMap(entry);
        return packet && SendFrameNow(entry.frame, entry.rates, nullptr, entry.label, packet.get(), nullptr,
                                      entry.logPacketDebug);
    };
    if (firstPass.Active()) {
        callbacks.prepare = [this](ce::media::QueuedEncoderFrame& entry) { firstPass.Submit(entry.firstPass); };
    }
    callbacks.dropped = [this](const ce::media::QueuedEncoderFrame& entry,
                               ce::media::EncoderDeviceBridge::WaitResult wait, uint64_t waitedUs) {
        blockActivity.Discard(entry.blockActivity);
        submitTelemetry.OnDropped();
        av1Repeats.OnSubmitDropped(entry.frame->pts);
        if (wait == ce::media::EncoderDeviceBridge::WaitResult::Complete)
            return;  // refused by the encoder (logged there) or discarded at a stop
        const auto log =
            diagnostics.gateFailureLog.Observe(ce::log_meter::FieldKey(static_cast<int>(wait)), GetTickCount64());
        if (log) {
            DLL_Log("[EncoderBridge] %s: conversion fence %llu not reached (%s after %lluus); frame pts=%lld "
                    "dropped%s",
                    entry.label, static_cast<unsigned long long>(entry.fenceValue), WaitResultName(wait),
                    static_cast<unsigned long long>(waitedUs), static_cast<long long>(entry.frame->pts),
                    ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    };
    submitQueue.Start(ce::media::ResolveSubmitQueueLimits(savedConfig.fps, encoderPipelineInFlight,
                                                          static_cast<size_t>(ownRateWork.lookahead)),
                      std::move(callbacks));
}

// Whether the next frame may take the queue past its usual depth: a pool
// texture is free, or another one still fits this process's video memory. The
// process counter includes a shared texture once per device (gpu_memory_breakdown.h).
bool VideoEncoder::EncoderPoolMayGrow() {
    if (encoderBridge.CachedTextureCount() > submitTelemetry.InFlight() + 1 + blockActivity.HeldFrames())
        return true;
    uint64_t usage = 0;
    uint64_t nonLocal = 0;
    uint64_t budget = 0;
    const uint64_t growth = 2 * EncoderPoolTextureBytes();
    const bool fits = ce::gpu_memory::QueryProcessVideoMemory(d3d11Device, &usage, &nonLocal, &budget) &&
                      ce::media::VideoMemoryAllowsGrowth(usage, budget, growth);
    if (!fits) {
        const auto log = diagnostics.queueMemoryLog.Observe(ce::log_meter::FieldKey(0), GetTickCount64());
        if (log) {
            DLL_Log("[EncoderQueue] No video memory for a longer queue: usage=%lluMB budget=%lluMB frames=%zu; the "
                    "capture waits for the encoder instead%s",
                    static_cast<unsigned long long>(usage >> 20), static_cast<unsigned long long>(budget >> 20),
                    encoderBridge.CachedTextureCount(), ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    }
    return fits;
}

void VideoEncoder::RetainEncoderInputFrame(const AVFrame* frame) {
    const bool first = encoderInputRetention.Size() == 0 && submitTelemetry.Submitted() <= 1;
    const size_t forced = encoderInputRetention.Retain(frame);
    if (first) {
        DLL_Log("[VideoEncoder] %s releases its input on submit; CE keeps each input frame until its packet returns",
                savedConfig.encoder.c_str());
    }
    if (forced > 0) {
        const auto log = diagnostics.overflowLog.Observe(ce::log_meter::FieldKey(0), GetTickCount64());
        if (log) {
            DLL_Log("[VideoEncoder] Retained encoder inputs exceeded %zu without matching packets; released the "
                    "oldest (pts=%lld)%s",
                    ce::media::EncoderInputRetention::kMaxRetainedFrames, static_cast<long long>(frame->pts),
                    ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    }
}

void VideoEncoder::FlushPendingEncoderSubmits(const char* reason) {
    if (!submitQueue.Running())
        return;
    const size_t pending = submitQueue.Pending();
    const auto start = PerfTimer::now();
    const size_t dropped = submitQueue.DrainAndStop();
    DLL_Log("[EncoderQueue] Encoder thread ended at %s: %zu waiting frame(s) sent in %llums, %zu dropped", reason,
            pending - std::min(pending, dropped), static_cast<unsigned long long>(ElapsedUs(start) / 1000), dropped);
    LogOwnRateWork();
    LogGpuTurns();
}

void VideoEncoder::LogOwnRateWork() {
    int64_t mapped = 0;
    if (!ownRateWork.Any() || !codecCtx ||
        av_opt_get_int(codecCtx->priv_data, "qp_delta_map_frames", 0, &mapped) < 0)
        return;
    DLL_Log("[OwnRateWork] %lld of %llu frames carried CE's QP map (longest readback %lluus, lookahead: %.2f uses per "
            "block)",
            static_cast<long long>(mapped), static_cast<unsigned long long>(submitTelemetry.Submitted()),
            static_cast<unsigned long long>(blockActivity.ReadbackMaxUs()), blockActivity.MeanUses());
    if (!firstPass.Active())
        return;
    const ce::media::EncoderFirstPass::Summary& pass = firstPass.Totals();
    const double frames = static_cast<double>(std::max<uint64_t>(pass.frames, 1));
    DLL_Log("[OwnRateWork] Motion search: %llu frames, %llu failed (last NVENC status %d), %.2f left per pixel on "
            "average, QP offsets %d..%d, waited %.0fus on average and %lluus at most, %zu textures opened late",
            static_cast<unsigned long long>(pass.frames), static_cast<unsigned long long>(pass.failed), pass.lastError,
            pass.left / frames, pass.lowestOffset, pass.highestOffset,
            static_cast<double>(pass.waitedUs) / frames, static_cast<unsigned long long>(pass.waitedMaxUs),
            pass.openedLate);
}

void VideoEncoder::DropPendingEncoderSubmits(const char* reason) {
    if (!submitQueue.Running())
        return;
    const size_t dropped = submitQueue.DropAndStop();
    DLL_Log("[EncoderQueue] Encoder thread ended at %s: %zu waiting frame(s) dropped", reason, dropped);
}

void VideoEncoder::FreeVideoCodecContext() {
    DropPendingEncoderSubmits("codec-release");
    avcodec_free_context(&codecCtx);
}

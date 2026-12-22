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

AVBufferRef* AllocateD3D11FramesContext(AVBufferRef* deviceCtx, AVPixelFormat swFormat, int width, int height,
                                        UINT miscFlags) {
    AVBufferRef* framesRef = av_hwframe_ctx_alloc(deviceCtx);
    if (!framesRef)
        return nullptr;
    auto* frames = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
    auto* framesHw = reinterpret_cast<AVD3D11VAFramesContext*>(frames->hwctx);
    frames->format = AV_PIX_FMT_D3D11;
    // RGB->YUV output is written directly into AVHWFrame-owned textures. NVENC
    // retains the AVFrame until that input is no longer in flight, so
    // lookahead/B-frame depth cannot recycle a surface the encoder still reads.
    framesHw->BindFlags |= D3D11_BIND_RENDER_TARGET;
    framesHw->MiscFlags |= miscFlags;
    frames->sw_format = swFormat;
    frames->width = width;
    frames->height = height;
    // Dynamic pool: one texture per frame (array slice 0), allocated on demand.
    frames->initial_pool_size = 0;
    if (av_hwframe_ctx_init(framesRef) < 0)
        av_buffer_unref(&framesRef);
    return framesRef;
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
    auto createBridged = [&](std::string* reason) -> bool {
        if (!encoderBridge.Create(d3d11Device, reason))
            return false;
        encoderDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!encoderDeviceCtx) {
            *reason = "hwdevice alloc";
            return false;
        }
        auto* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(encoderDeviceCtx->data);
        auto* d3d11Ctx = reinterpret_cast<AVD3D11VADeviceContext*>(deviceCtx->hwctx);
        d3d11Ctx->device = encoderBridge.EncoderDevice();
        d3d11Ctx->device->AddRef();  // FFmpeg owns one reference
        if (av_hwdevice_ctx_init(encoderDeviceCtx) < 0) {
            *reason = "hwdevice init";
            return false;
        }
        if (!DeviceSupportsHwFrameSwFormat(encoderDeviceCtx, swFormat)) {
            *reason = "sw_format unsupported on the encoder device";
            return false;
        }
        d3d11FramesCtx = AllocateD3D11FramesContext(encoderDeviceCtx, swFormat, framesWidth, framesHeight,
                                                    ce::media::kEncoderBridgePoolMiscFlags);
        if (!d3d11FramesCtx) {
            *reason = "shared frames context init";
            return false;
        }
        // One real pool frame proves the format can be shared and opened on
        // CE's device before the codec opens; its alias stays cached.
        encoderBridgeInUse = true;
        AVFrame* probe = av_frame_alloc();
        const bool shared =
            probe && ce::media::GetEncoderPoolFrame(d3d11FramesCtx, probe) >= 0 && EncoderFrameTexture(probe) != nullptr;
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
        DLL_Log("[EncoderBridge] Separate %s device unavailable (%s); the encoder shares CE's D3D11 device",
                savedConfig.encoder.c_str(), reason.c_str());
        ReleaseEncoderFramesContexts();
    }

    if (!DeviceSupportsHwFrameSwFormat(d3d11DeviceCtx, swFormat)) {
        DLL_Log("[VideoEncoder] D3D11 HW frames do not support sw_format=%s on this device",
                GetPixFmtNameSafe(swFormat));
        return false;
    }
    d3d11FramesCtx = AllocateD3D11FramesContext(d3d11DeviceCtx, swFormat, framesWidth, framesHeight, 0);
    if (!d3d11FramesCtx) {
        DLL_Log("[VideoEncoder] Failed to init D3D11 frames context");
        return false;
    }
    return true;
}

bool VideoEncoder::HandOffFrameToEncoder(AVFrame* frame, const ce::media::Av1SubmitRates& rates,
                                         ce::media::gpu_stage::Path path, const char* label, bool logPacketDebug) {
    AVFrame* held = av_frame_clone(frame);
    if (!held) {
        DLL_Log("[EncoderBridge] %s: could not reference the frame for the encoder thread", label);
        return false;
    }
    uint64_t fenceValue = 0;
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        const auto start = PerfTimer::now();
        gpuStageMonitor.BeforeSend(path, d3d11Context);
        fenceValue = encoderBridge.SignalWorkDone(d3d11Context);
        gpuStageMonitor.AfterSend(path, d3d11Context, ElapsedUs(start));
    }
    if (fenceValue == 0) {
        av_frame_free(&held);
        DLL_Log("[EncoderBridge] %s: fence signal on CE's device failed", label);
        return false;
    }
    if (!submitQueue.Running())
        StartEncoderThread();
    // The frame is accepted once handed over; if the encoder thread cannot send
    // it, that is logged there and leaves its hole to the CFR coverage check.
    submitTelemetry.OnAccepted();
    submitQueue.Push({held, fenceValue, rates, label, logPacketDebug}, [this] { return EncoderPoolMayGrow(); });
    return true;
}

void VideoEncoder::StartEncoderThread() {
    ce::media::EncoderSubmitQueue::Callbacks callbacks;
    callbacks.wait = [this](uint64_t fenceValue, DWORD timeoutMs) { return encoderBridge.Wait(fenceValue, timeoutMs); };
    const std::shared_ptr<AVPacket> packet(av_packet_alloc(), [](AVPacket* owned) { av_packet_free(&owned); });
    callbacks.send = [this, packet](ce::media::QueuedEncoderFrame& entry) {
        return packet && SendFrameNow(entry.frame, entry.rates, nullptr, entry.label, packet.get(), nullptr,
                                      entry.logPacketDebug);
    };
    callbacks.dropped = [this](const ce::media::QueuedEncoderFrame& entry,
                               ce::media::EncoderDeviceBridge::WaitResult wait, uint64_t waitedUs) {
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
    submitQueue.Start(ce::media::ResolveSubmitQueueLimits(savedConfig.fps, encoderPipelineInFlight),
                      std::move(callbacks));
}

// Whether the next frame may take the queue past its usual depth: a pool
// texture is free, or another one still fits this process's video memory. The
// process counter includes a shared texture once per device (gpu_memory_breakdown.h).
bool VideoEncoder::EncoderPoolMayGrow() {
    if (encoderBridge.CachedTextureCount() > submitTelemetry.InFlight() + 1)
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

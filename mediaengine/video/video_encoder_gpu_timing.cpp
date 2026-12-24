#include "video_encoder_internal.h"
#include "video_encoder_options.h"

#include <dxgi.h>
#include <wrl/client.h>

#include "common/platform/hags_query.h"

namespace {

constexpr uint64_t kGpuSchedulingNoticeMs = 10000;

DXGI_ADAPTER_DESC AdapterOf(ID3D11Device* device) {
    DXGI_ADAPTER_DESC description = {};
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
        adapter->GetDesc(&description);
    return description;
}

}  // namespace

// Once-per-second submit/receive timing of every encoder submit (inject,
// screen-grab and repeat frames). inFlight=current/peak counts every frame CE
// handed over against pipeline (the encoder's own depth): a peak at the depth
// with a large sendAvg means each submit waited for the oldest frame's packet.
// With the encoder thread (encoder_submit_queue.h), `queue` is the frames
// waiting for it (current/peak/base..max), `blocked` the hand-overs that had
// to wait because it was full, and `convWait` how long the encoder thread
// waited for a frame's conversion.
void VideoEncoder::LogEncoderTimingWindow() {
    ce::media::EncoderSubmitTelemetry::Window window;
    if (!submitTelemetry.TakeWindow(GetTickCount64(), &window))
        return;
    char queueText[192] = "";
    if (submitQueue.Running()) {
        const ce::media::EncoderSubmitQueue::Window queue = submitQueue.TakeWindow();
        std::snprintf(queueText, sizeof(queueText),
                      " queue=%zu/%zu/%zu..%zu blocked=%llu(%llu/%lluus) convWait=%llu/%lluus", queue.pending,
                      queue.pendingPeak, queue.limits.base, queue.limits.max,
                      static_cast<unsigned long long>(queue.blocked),
                      static_cast<unsigned long long>(queue.blocked > 0 ? queue.blockedUs / queue.blocked : 0),
                      static_cast<unsigned long long>(queue.blockedMaxUs),
                      static_cast<unsigned long long>(
                          queue.conversions > 0 ? queue.conversionWaitUs / queue.conversions : 0),
                      static_cast<unsigned long long>(queue.conversionWaitMaxUs));
    }
    DLL_Log(
        "[VideoEncoder Timing] sendAvg=%lluus sends=%llu receiveAvg=%lluus submitToPacket=%llu/%lluus "
        "inFlight=%llu/%llu pipeline=%lld eagainDrain=%llu pendingPts=%zu%s",
        static_cast<unsigned long long>(window.sendAvgUs), static_cast<unsigned long long>(window.sends),
        static_cast<unsigned long long>(window.receiveAvgUs),
        static_cast<unsigned long long>(window.packetLatencyAvgUs),
        static_cast<unsigned long long>(window.packetLatencyMaxUs),
        static_cast<unsigned long long>(window.inFlight), static_cast<unsigned long long>(window.inFlightPeak),
        static_cast<long long>(encoderPipelineInFlight), static_cast<unsigned long long>(window.pipelineFull),
        window.awaitingPacket, queueText);
    LogGpuMemory("periodic", false);
}

// On the encoder thread, for every frame whose conversion is done (gpu_turn_monitor.h). CE changes nothing by it: it
// says what is wrong with the PC, and that a restart ends it, where that is known to be so.
void VideoEncoder::ObserveGpuTurn(const ce::media::QueuedEncoderFrame& entry) {
    const bool before = gpuTurns.OneTurnPerFrame();
    const auto window =
        gpuTurns.Observe({entry.handedOverUs, entry.conversionFinishedUs, entry.conversionWaitUs, entry.newFrame});
    const bool now = gpuTurns.OneTurnPerFrame();
    if (!window || now == before)
        return;
    const DXGI_ADAPTER_DESC adapter = AdapterOf(d3d11Device);
    const ce::gpu_scheduling::HagsStatus hags = ce::gpu_scheduling::QueryHags(adapter.AdapterLuid).status;
    const bool stuck = now && ce::gpu_scheduling::RestartRestoresGpuTurns(hags, adapter.VendorId);
    DLL_Log(
        "[GpuTurns] %s: a conversion typically waits %.1f ms of a %.1f ms game frame, %.2f GPU turns per game frame "
        "(HAGS %s, vendor 0x%04X)%s",
        now ? "WARNING: CE gets one GPU turn per game frame" : "CE gets several GPU turns per game frame again",
        window->waitMs, window->frameMs, window->turnsPerFrame,
        !hags.querySucceeded ? "unknown" : hags.enabled ? "on" : "off", adapter.VendorId,
        stuck ? ". Windows' GPU scheduling is stuck, as after a game that crashed or was ended by force; restarting the "
                "PC ends it"
              : "");
    if (!stuck)
        return;
    // The overlay says it once per recording; a light scene in between ends the state in the log only.
    if (auto publication = pSharedMem.Publish()) {
        CaptureState& state = publication->runtimeState;
        if (state.gpuSchedulingStuck.exchange(1, std::memory_order_acq_rel) != 0)
            return;
        state.notificationType.store(static_cast<uint32_t>(OverlayNotificationType::GpuSchedulingStuck),
                                     std::memory_order_release);
        state.notificationExpiry.store(GetTickCount64() + kGpuSchedulingNoticeMs, std::memory_order_release);
    }
}

void VideoEncoder::LogGpuTurns() const {
    const ce::media::GpuTurnMonitor::Totals& totals = gpuTurns.Total();
    if (totals.windows == 0)
        return;
    DLL_Log("[GpuTurns] %zu of %zu windows judged, %zu with one GPU turn per game frame; a conversion typically waited "
            "%.2f to %.2f of a game frame",
            totals.judged, totals.windows, totals.oneTurn, totals.lowestWaitFrames, totals.highestWaitFrames);
}

// Reads the depth the encoder actually opened with: FFmpeg's NVENC wrapper
// writes its final surface count and in-flight depth back into the "surfaces"
// and "delay" options (raised for lookahead/B-frames); AMF and Quick Sync use
// "async_depth".
void VideoEncoder::LogEncoderPipelineDepth(int requestedSurfaces) {
    encoderPipelineInFlight = 0;
    if (!codecCtx || !codecCtx->priv_data)
        return;
    int64_t surfaces = 0;
    int64_t delay = 0;
    if (av_opt_get_int(codecCtx->priv_data, "surfaces", 0, &surfaces) >= 0 &&
        av_opt_get_int(codecCtx->priv_data, "delay", 0, &delay) >= 0) {
        encoderPipelineInFlight = delay;
        DLL_Log("[VideoEncoder]   pipeline: surfaces=%lld inFlight=%lld (requested surfaces=%d = %dms at %dfps; "
                "FFmpeg default 4/3)",
                static_cast<long long>(surfaces), static_cast<long long>(delay), requestedSurfaces,
                ce::video::kNvencPipelineLatencyBudgetMs, savedConfig.fps);
        return;
    }
    int64_t asyncDepth = 0;
    if (av_opt_get_int(codecCtx->priv_data, "async_depth", 0, &asyncDepth) >= 0) {
        encoderPipelineInFlight = asyncDepth;
        DLL_Log("[VideoEncoder]   pipeline: async_depth=%lld", static_cast<long long>(asyncDepth));
    }
}

// Collects a resolved GPU-stage sample of `path` and logs its window when due
// (at most one line per five samples, i.e. every ~5 s while recording), or with
// `flush` whenever it holds a sample.
void VideoEncoder::LogGpuStageTiming(ce::media::gpu_stage::Path path, bool flush) {
    std::string stageLine;
    std::string timelineLine;
    bool stageDue = false;
    bool timelineDue = false;
    {
        D3D11ScopedLock lock(instance.d3d11Mutex);
        stageDue = gpuStageMonitor.TakeLogLine(path, d3d11Context, &stageLine, flush);
        timelineDue = gpuStageMonitor.TakeTimelineLine(path, d3d11Context, &timelineLine, flush);
    }
    if (stageDue)
        DLL_Log("%s", stageLine.c_str());
    if (timelineDue)
        DLL_Log("%s", timelineLine.c_str());
}

void VideoEncoder::FlushGpuStageTiming() {
    if (!d3d11Context)
        return;
    for (size_t index = 0; index < ce::media::gpu_stage::kPathCount; ++index)
        LogGpuStageTiming(static_cast<ce::media::gpu_stage::Path>(index), true);
}

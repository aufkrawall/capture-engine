#pragma once

// CE's own work in a DX11 frame, split for the perf CSV (overlay_us, capture_us, overlay_gpu_us).
// The frame's present hook - CE's swapchain wrapper or the DXGI Present detour - takes them after
// the frame processing and adds its own present-call timing. Zero while the perf CSV is off: the
// clocks are read only then.

#include <cstdint>

#include "hook/metrics/perf_logger.h"

struct DX11FramePhases {
    int32_t overlayUs = 0;     // CPU: CE's overlay draw
    int32_t captureUs = 0;     // CPU: the recording's frame copy and any screenshot
    int32_t overlayGpuUs = 0;  // GPU: the overlay's draw, from a few frames back
};

// The phases of the last DX11 frame this thread processed; reading resets them.
DX11FramePhases TakeDX11FramePhases();

// Drops the phases a frame left behind that no row took. A capture this present already took
// ahead of its row survives it (DX11FramePhasesAddCaptureUs).
void DiscardStaleDX11FramePhases();

// Adds the CPU time a pre-overlay capture spent before the present site opened the frame's
// phases: the third-party overlay exclusion snapshots the frame at the overlay's first submit,
// which runs ahead of that site. Held until the frame's row takes its phases, so it carries it.
void DX11FramePhasesAddCaptureUs(int64_t elapsedUs);

// Times one such snapshot for the perf CSV; no clock is read while the CSV is off.
class DX11PreOverlayCaptureTimer {
public:
    DX11PreOverlayCaptureTimer() : startUs_(PerfLogger::Get().IsEnabled() ? PerfLogger::GetQpcUs() : 0) {}
    ~DX11PreOverlayCaptureTimer() {
        if (startUs_ != 0) {
            DX11FramePhasesAddCaptureUs(PerfLogger::GetQpcUs() - startUs_);
        }
    }
    DX11PreOverlayCaptureTimer(const DX11PreOverlayCaptureTimer&) = delete;
    DX11PreOverlayCaptureTimer& operator=(const DX11PreOverlayCaptureTimer&) = delete;

private:
    int64_t startUs_ = 0;
};

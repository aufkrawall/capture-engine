// Which series the overlay reports from: the display's own times while there are any, else the game's Presents.
#include "performance_metrics.h"

#include "hook/runtime/hook_common.h"

#include <algorithm>

namespace {
constexpr int64_t kDisplayTimingStaleThresholdUs = 2'000'000;
// The most one gap between two draws adds to the wait for display data: a game that stands still while it loads has
// not presented anything the display could have reported.
constexpr int64_t kDisplayWaitStepUs = 250'000;
}  // namespace

void PerformanceMetrics::RefreshRendererGeneration(const SharedDisplayTiming& timing, int64_t currentQpcUs) {
    if (!m_rendererGeneration.Observe(timing.rendererOutput.load(std::memory_order_acquire),
                                      m_presentation.sampleCount.load(std::memory_order_acquire), currentQpcUs))
        return;
    using ce::renderer_output::Generator;
    const auto& found = m_rendererGeneration.Current();
    m_rendererGenerates.store(found.multiplier >= 2, std::memory_order_release);
    if (m_processGenerates.load(std::memory_order_acquire))
        return;
    int type = 0;  // SetFGMetrics' fgType; 0 with a multiplier reads "FG"
    if (found.generator == Generator::Dlss)
        type = 1;
    else if (found.generator == Generator::Fsr)
        type = 2;
    else if (found.generator == Generator::Xe)
        type = 4;
    StoreFGMetrics(found.outputFps, found.baseFps, found.multiplier, type, found.multiplier);
}

bool PerformanceMetrics::KeepWaitingForDisplay(int64_t currentQpcUs) {
    if (m_displayGivenUp)
        return false;
    if (m_displayWaitLastUs > 0 && currentQpcUs > m_displayWaitLastUs)
        m_displayWaitUs += (std::min)(currentQpcUs - m_displayWaitLastUs, kDisplayWaitStepUs);
    m_displayWaitLastUs = currentQpcUs;
    if (m_displayWaitUs < kDisplayTimingStaleThresholdUs)
        return true;
    m_displayGivenUp = true;
    HookLogImportant("[Overlay] No display times after %lld ms of presenting: the frame-time graph shows Present times "
                     "until the display reports", static_cast<long long>(m_displayWaitUs / 1000));
    return false;
}

void PerformanceMetrics::RefreshEffectiveSource(const SharedDisplayTiming& timing, int64_t currentQpcUs) {
    // Provenance is a producer claim, not something inferred from flatness.
    // A jagged display can be correct and a flat unlabelled stream can still
    // be wrong. This diagnostic never participates in source selection.
    m_displayStreamIsScreenTime.store(m_displayScreenTimeCadence.IsScreenTime(),
                                      std::memory_order_release);

    const int64_t lastPublishUs = timing.lastPublishQpcUs.load(std::memory_order_acquire);
    // currentQpcUs was captured before taking the consumer lock. The sensor
    // can publish while we acquire it or drain the ring, so a newer publication
    // is fresh, not a clock failure. Reject only genuinely old publications.
    const bool recent = lastPublishUs > 0 && currentQpcUs > 0 &&
                        (lastPublishUs >= currentQpcUs ||
                         currentQpcUs - lastPublishUs <= kDisplayTimingStaleThresholdUs);
    const auto status = timing.GetStatus();
    FrameTimingState state = FrameTimingState::DisplayStarting;
    if (status == DisplayTimingStatus::Unavailable || status == DisplayTimingStatus::AccessDenied ||
        status == DisplayTimingStatus::Failed)
        state = FrameTimingState::Unavailable;
    else if (lastPublishUs > 0 && !recent)
        state = FrameTimingState::Stale;
    else if (recent && m_displayStreamComposed.load(std::memory_order_acquire))
        state = FrameTimingState::Composed;
    else if (status == DisplayTimingStatus::Active && recent &&
             m_display.sampleCount.load(std::memory_order_acquire) > 0)
        state = FrameTimingState::DisplayActive;
    // "Starting" promises a graph that is about to appear. A producer that runs and never sees this process on the
    // screen - it presents from another process, or Windows' tracing is broken on that PC - kept that promise open for
    // the whole session, and the overlay had no graph at all.
    if (state != FrameTimingState::DisplayStarting) {
        if (m_displayGivenUp && state != FrameTimingState::Unavailable)
            HookLogImportant("[Overlay] The display reports this process now");
        m_displayWaitUs = 0;
        m_displayWaitLastUs = 0;
        m_displayGivenUp = m_displayGivenUp && state == FrameTimingState::Unavailable;
    } else if (m_preferredSource.load(std::memory_order_acquire) == FrameTimeSource::DisplayChange &&
               !KeepWaitingForDisplay(currentQpcUs)) {
        state = FrameTimingState::Unavailable;
    }
    m_displayTimingState.store(state, std::memory_order_release);
    const bool healthy = state == FrameTimingState::DisplayActive &&
                         m_preferredSource.load(std::memory_order_acquire) == FrameTimeSource::DisplayChange;
    // When DisplayChange is preferred, display the active screen timing stream directly so
    // the frame-time graph faithfully reflects real on-screen frame pacing (msBetweenDisplayChange)
    // with VRR, GPU maxed out, VSync capping, and uncapped FPS, without sugarcoating.
    // A composed process has no screen changes of its own; the compositor's
    // are its refresh, so its own presents are the frame times.
    m_effectiveSource.store(healthy ? FrameTimeSource::DisplayChange : FrameTimeSource::Presentation,
                            std::memory_order_release);
}

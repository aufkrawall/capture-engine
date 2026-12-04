#pragma once

// The FPS limiter's cadence placement and wait policy: the front-loaded work budget and its headroom, GPU-completion
// evidence, output-group admission, rational interval ticks, the capture-sync late advance and the SmartWait timer
// rules. Pure functions in ce::fps_limiter_policy; fps_limiter_policy.h includes this header, so its users see them
// as before (split out of it on 2026-12-04 to stay under the 800-line ceiling; moved unchanged).

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>

namespace ce::fps_limiter_policy {

// Where a fully-owned cadence period spends its idle time.
//
// The deadline decides when a frame is PRESENTED. It does not have to decide
// when the game is allowed to BUILD that frame, and spending the whole wait
// after the game already finished rendering is what ages the frame: Strange
// Brigade DX12 under a 90 fps cap rendered a frame in a median 1.8ms (stddev
// 0.15ms) and then sat in CE's present hook for a median 9.3ms of every 11.1ms
// period. The overlay's PC-latency chain measured exactly that shape -
// anchorToPresent 20.5ms against a 0.4ms present-to-display, where a
// front-edge limiter in the same scene read 11.2ms/7.5ms.
//
// Releasing the game `budget` before the deadline moves that idle to the FRONT
// of the period: the frame is built last and presented immediately. The
// present still lands on the same absolute grid slot, because whatever the
// budget over-reserved is simply waited out before Present as before. The
// budget is therefore a latency control only, never a rate or correctness one:
// a budget of a whole interval, a skipped post-present release, or an
// unmeasurable work time all degrade to the original back-edge behaviour with
// the cap and the grid phase intact.
//
// The ceiling is the observed high-water of recent frames rather than a
// percentile: overrunning the budget makes the present late, and a late
// present re-phases the general cadence. One hitch saturates the ceiling and
// parks the placement back at the back edge until it ages out, which is the
// safe direction.
inline int64_t ResolveFrameWorkBudgetUs(int64_t observedWorkCeilingUs, int64_t fineMarginUs, int64_t intervalUs,
                                        size_t sampleCount, size_t minimumSamples) {
    if (intervalUs <= 0) {
        return 0;
    }
    if (sampleCount < minimumSamples || observedWorkCeilingUs < 0) {
        // Not measurable yet: reserve the whole period, which is the original
        // back-edge placement expressed as a budget. Sample count is the only
        // measurability signal - a ceiling that rounds to zero is a real
        // measurement of a frame that costs less than the timer margin, and the
        // margin alone is the right reservation for it.
        return intervalUs;
    }
    const int64_t margin = fineMarginUs > 0 ? fineMarginUs : 0;
    if (observedWorkCeilingUs > intervalUs - margin) {
        return intervalUs;
    }
    return observedWorkCeilingUs + margin;
}

// A cadence wait may only be front-loaded where CE owns the whole period.
//
// - The call site must gate every entry on the grid (PresentSite contract), so
//   exactly one release belongs to one present.
// - The call site must run the post-present half; the flag that promises an
//   explicit post-present cadence is that same promise.
// - Frame generation disqualifies it for the same reason it disqualifies the
//   strict grid on a kUniqueApplicationPresent site: the present stream is not
//   CE's to re-phase, and blocking after a runtime-owned present is the FFX
//   freeze class.
// - An explicit Reflex/native post-present cadence already owns the slot.
// - Capture sync is excluded. Removing the game's slack before the deadline
//   raises the rate of presents that miss it (Strange Brigade DX12 went from
//   0.24% to 0.63% late frames), and under capture sync a missed deadline
//   skips whole CFR grid slots rather than costing a fraction of a millisecond
//   of frame time. While a recording is the product, the capture grid outranks
//   input latency.
inline bool ShouldFrontLoadCadenceWait(bool gatedOnCadenceGrid, bool callSiteRunsPostPresentCadence,
                                       bool frameGenerationActive, bool explicitPostPresentCadencePending,
                                       bool usingCaptureSync) {
    return gatedOnCadenceGrid && callSiteRunsPostPresentCadence && !frameGenerationActive &&
           !explicitPostPresentCadencePending && !usingCaptureSync;
}

// Extra reservation above the observed work ceiling, learned from the presents
// that actually missed their deadline.
//
// A ceiling taken over a sliding window of N samples is, by construction,
// exceeded by roughly one in N+1 later frames: at 90 fps with a 64-sample ring
// that is over one missed deadline per second, which is exactly where a 1% low
// is measured. Strange Brigade DX12 showed it - front-loading moved the
// published 1% low from 86.9 to 84.9 fps, the 0.1% low from 86.5 to 83.2, and
// the overlay's frame-time stddev from 148us to 225us, with the limiter
// reporting late frames of 24-455us where the back edge reported none.
//
// Widening the reservation for everyone would pay latency the game never
// needed. Growing it by what a real overrun actually cost, and decaying it
// while none occur, pays only what this game demonstrates it needs - and while
// the presentation queue still holds the frame (6.8ms on that session) those
// microseconds do not reach the screen at all.
inline int64_t GrowFrontLoadHeadroomUs(int64_t headroomUs, int64_t lateUs, int64_t intervalUs) {
    // Lateness of a whole interval or more is a hitch, not a budget overrun:
    // the frame could not have been started early enough to make that deadline
    // and reserving for it would park the placement at the back edge forever.
    if (lateUs <= 0 || intervalUs <= 0 || lateUs >= intervalUs) {
        return headroomUs;
    }
    return lateUs > headroomUs ? lateUs : headroomUs;
}

// Decay applied once per clean observation window so a one-off overrun cannot
// hold the reservation for the rest of the session. Integer division reaches
// zero on its own, so the placement fully recovers rather than asymptoting.
inline int64_t DecayFrontLoadHeadroomUs(int64_t headroomUs) {
    if (headroomUs <= 0) {
        return 0;
    }
    const int64_t step = headroomUs / 8;
    return headroomUs - (step > 0 ? step : 1);
}

// Whether the frame's own GPU work still has to finish after the deadline, and
// by how much.
//
// Front-loading budgets the CPU half of a frame, but the flip cannot happen
// until the GPU half finishes too. Strange Brigade DX12 is GPU-bound - a
// 1.8ms CPU frame in front of roughly 8.5ms of GPU work - so a CPU-sized
// budget released the game far too late and the GPU ran past the deadline.
// Session `20260913_132320` measured the consequence exactly: present-to-
// display rose 0.4 -> 6.8ms, and because the screen time was then set by GPU
// completion instead of by CE's grid, the game's own frame-to-frame variance
// reached the display timeline. The overlay publishes its percentiles from
// screen times, which is why its 1% low fell 86.9 -> 85.0 fps and its
// frame-time stddev rose 148 -> 202us while the PRESENT timeline actually
// improved (stddev 194 -> 169us).
//
// The placement is worth nothing below that threshold. Writing L for
// input-to-photon, B for the budget, W for the frame's whole CPU+GPU work and
// F for the irreducible flip latency:
//
//   B >= W  ->  L = B + F        and every screen time is pinned to the grid
//   B <  W  ->  L = W + F        and screen times follow GPU completion
//
// so shrinking the budget below W buys exactly zero latency and pays for it in
// jitter. The optimum is B = W: the lowest latency the frame can have, with the
// grid still deciding when it is shown. That is what this looks for, and the
// excess of present-to-display over its own floor is how far away it is.
inline int64_t ResolveFrontLoadGpuExcessUs(int64_t recentPresentToDisplayUs, int64_t floorPresentToDisplayUs,
                                           int64_t marginUs) {
    if (recentPresentToDisplayUs <= 0 || floorPresentToDisplayUs < 0) {
        return 0;
    }
    const int64_t excess = recentPresentToDisplayUs - floorPresentToDisplayUs;
    // Below the timer margin the frame is finishing early enough that the grid,
    // not the GPU, is still deciding the screen time.
    return excess > marginUs ? excess : 0;
}

// The reservation walks back in by one timer margin per clean window rather
// than by a fraction of itself. A proportional decay would periodically put the
// GPU a large step past the deadline just to discover it no longer fits there;
// a bounded probe costs at most one margin of straddle for one window, and
// still finds a lighter scene's lower optimum over time.
inline int64_t DecayFrontLoadGpuHeadroomUs(int64_t headroomUs, int64_t marginUs) {
    if (headroomUs <= 0) {
        return 0;
    }
    const int64_t step = marginUs > 0 ? marginUs : 1;
    return headroomUs > step ? headroomUs - step : 0;
}

// Front-loading is only allowed where the GPU half can be observed. Without
// present-to-display evidence there is no way to tell whether releasing the
// game later pushes its GPU work past the deadline, and the relation above
// says a budget that lands below W buys no latency at all - so guessing can
// only lose. The back edge stays the proven default.
inline bool HasUsableGpuCompletionEvidence(size_t presentToDisplaySamples, size_t minimumSamples,
                                           bool floorSeeded) {
    return floorSeeded && presentToDisplaySamples >= minimumSamples;
}

// Deterministic multiplier-sized output-group admission for real final
// presentation boundaries (native-Vulkan vkQueuePresentKHR /
// vkAcquireNextImageKHR). Exactly one callback per group of `multiplier`
// consecutive real-boundary callbacks owns a cadence slot; the remaining
// multiplier-1 callbacks are the generated outputs of that already admitted
// group. Classification is a pure ordinal and never reads a clock, so a next
// real group arriving inside a time window cannot be confused with generated
// spillover - the escape that let Portal RTX run ~146 fps against a 130 cap.
class OutputGroupAdmission {
public:
    enum class Decision {
        kPaceGroup,          // This callback owns the next base-group cadence slot.
        kPassGeneratedSlot,  // One of the remaining multiplier-1 generated output slots.
    };

    Decision Classify(int multiplier) {
        if (multiplier < 2) {
            // Every real-boundary callback is its own paced group owner.
            ordinal_ = 0;
            return Decision::kPaceGroup;
        }
        const Decision decision = (ordinal_ == 0) ? Decision::kPaceGroup : Decision::kPassGeneratedSlot;
        if (++ordinal_ >= static_cast<uint32_t>(multiplier)) {
            ordinal_ = 0;
        }
        return decision;
    }

    // Discards any partial group. Returns true when generated slots had
    // already been handed out, so the caller can surface a group reset in the
    // limiter diagnostics instead of silently re-basing the admission.
    bool Reset() {
        const bool hadPartialGroup = ordinal_ != 0;
        ordinal_ = 0;
        return hadPartialGroup;
    }

    uint32_t PendingGeneratedSlots() const {
        return ordinal_;
    }

private:
    uint32_t ordinal_ = 0;
};

inline int64_t NextRationalIntervalTicks(int64_t frequency, int fps, int64_t& remainder) {
    if (frequency <= 0 || fps <= 0) {
        remainder = 0;
        return 1;
    }
    int64_t ticks = frequency / fps;
    remainder += frequency % fps;
    if (remainder >= fps) {
        remainder -= fps;
        ++ticks;
    }
    return ticks > 0 ? ticks : 1;
}

// Exact rational group-cadence variant of NextRationalIntervalTicks: the
// interval is frequency * cadenceScale / fps, so e.g. a 130 fps output cap
// with a 3x multiplier paces 130/3 = 43.333... groups/s with zero long-term
// drift instead of flooring to 43 groups/s (129 output fps). The Bresenham
// remainder distributes the sub-tick fraction across intervals.
inline int64_t NextRationalGroupIntervalTicks(int64_t frequency, int fps, int cadenceScale, int64_t& remainder) {
    if (frequency <= 0 || fps <= 0 || cadenceScale <= 0) {
        remainder = 0;
        return 1;
    }
    const int64_t scale = static_cast<int64_t>(cadenceScale);
    if (frequency > INT64_MAX / scale) {
        // Guard the multiplication even though real QPC frequencies are small;
        // degrade to the unscaled interval rather than overflow.
        remainder = 0;
        return std::max<int64_t>(1, frequency / fps);
    }
    const int64_t scaledFrequency = frequency * scale;
    int64_t ticks = scaledFrequency / fps;
    remainder += scaledFrequency % fps;
    if (remainder >= fps) {
        remainder -= fps;
        ++ticks;
    }
    return ticks > 0 ? ticks : 1;
}

struct PhasePreservingLateAdvance {
    int64_t nextTargetQpc = 0;
    uint32_t skippedGridSlots = 0;
};

inline PhasePreservingLateAdvance AdvanceCaptureSyncDeadlineAfterLateFrame(int64_t currentTargetQpc,
                                                                           int64_t nowQpc, int64_t frequency,
                                                                           int fps, int cadenceScale,
                                                                           int64_t& remainder) {
    PhasePreservingLateAdvance result{currentTargetQpc, 0};
    if (currentTargetQpc <= 0 || nowQpc <= 0 || frequency <= 0 || fps <= 0) {
        result.nextTargetQpc = nowQpc + NextRationalGroupIntervalTicks(frequency, fps, cadenceScale, remainder);
        result.skippedGridSlots = 1;
        return result;
    }

    // Keep the original rational-grid phase after a hitch. A half-interval guard prevents an
    // immediate short catch-up Present, while advancing by whole grid slots avoids the permanent
    // phase rebase that otherwise makes a matched capture/output cadence straddle the CFR
    // selector's half-frame boundary for the rest of the recording. With frame generation the
    // grid is the scaled output-group grid, so whole GROUP slots are skipped.
    const int64_t halfInterval = std::max<int64_t>(1, (frequency / fps) * std::max<int64_t>(1, cadenceScale) / 2);
    const int64_t minimumNextQpc = nowQpc <= INT64_MAX - halfInterval ? nowQpc + halfInterval : INT64_MAX;
    do {
        const int64_t step = NextRationalGroupIntervalTicks(frequency, fps, cadenceScale, remainder);
        if (result.nextTargetQpc > INT64_MAX - step) {
            result.nextTargetQpc = minimumNextQpc;
            ++result.skippedGridSlots;
            break;
        }
        result.nextTargetQpc += step;
        ++result.skippedGridSlots;
    } while (result.nextTargetQpc < minimumNextQpc);
    return result;
}

// Whether SmartWait arms the kernel's high-resolution waitable timer for the
// coarse part of a wait. EnsureTimerResolution() puts the scheduler on a 1 ms
// tick, and a timer armed for less than that cannot land inside it - it sleeps
// to the next tick, past the deadline - so a wait must leave a whole tick after
// the fine margin, or it yields and spins instead. A pure function of the
// remaining time, so the choice is testable without measuring a real wait.
inline constexpr int64_t kSmartWaitSchedulerTickUs = 1000;
// The last stretch of a wait SmartWait spins instead of yielding; a wait that returns later than
// this past its deadline counts as a late wake in the cadence stats.
inline constexpr int64_t kSmartWaitFinalSpinUs = 50;

inline bool SmartWaitArmsKernelTimer(int64_t remainingUs, int64_t fineMarginUs, bool timerUnavailable) {
    return !timerUnavailable && remainingUs > fineMarginUs + kSmartWaitSchedulerTickUs;
}

// How long before the deadline SmartWait's kernel timer is due: the timer's measured p99 wake
// overshoot plus a guard, so 99% of timer wakes still leave the deadline to the exact fine phase.
// Bounded below by the final spin and above by one scheduler tick - beyond a tick a wake is not the
// timer's latency but a preemption, which a longer margin cannot buy back. Until 2026-10-18 the bound
// was 250 us: BioShock Infinite (20261018_025335, a game holding the 1 ms tick) woke past the deadline
// on 30-45% of waits by up to 680 us, every one of them a timer wake (`timerLate`).
inline constexpr int64_t kSmartWaitMarginGuardUs = 25;
inline int64_t ResolveSmartWaitFineMarginUs(int64_t p99TimerOvershootUs) {
    return std::clamp<int64_t>(p99TimerOvershootUs + kSmartWaitMarginGuardUs, kSmartWaitFinalSpinUs,
                               kSmartWaitSchedulerTickUs);
}

// Index of the 99th percentile in `count` ascending samples (nearest rank); the maximum below 100.
inline size_t SmartWaitP99Index(size_t count) {
    return count > 1 ? ((count * 99 + 99) / 100) - 1 : 0;
}

}  // namespace ce::fps_limiter_policy

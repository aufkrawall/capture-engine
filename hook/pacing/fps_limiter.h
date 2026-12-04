#pragma once

// clang-format off
#include <windows.h>
#include "hook/runtime/hook_clock.h"
#include <timeapi.h>  // For timeBeginPeriod/timeEndPeriod
// clang-format on
#include <intrin.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include "hook/fg/fg_detection.h"
#include "fps_limiter_policy.h"
#include "interposer_output_pacing.h"
#include "hook/runtime/hook_common.h"
#include "hook/runtime/hook_context.h"
#include "hook/runtime/ipc_client.h"
#include "front_load_spike_policy.h"
#include "limiter_mode_policy.h"
#include "present_release_forecast.h"
#include "reflex_limiter.h"
#include "runtime_input_site_policy.h"
#include "hook/pacing/fps_limiter_detail/apply_phases.h"

// Optional API-native pacing supplied by a presentation backend that cannot
// use the D3D NvAPI device contract (currently Vulkan). The callback owns its
// API objects; FpsLimiter owns only mode/target selection and post-Present
// placement.
struct NativeFpsPacingBackend {
    void* context = nullptr;
    bool (*isAvailable)(void* context) = nullptr;
    bool (*isGameActive)(void* context) = nullptr;
    bool (*setTargetFps)(void* context, int fps) = nullptr;
    bool (*sleep)(void* context, int64_t* waitUs) = nullptr;
    void (*clear)(void* context) = nullptr;
    const char* name = nullptr;
};

// Work a present site has recorded but not yet handed to the GPU. A D3D10/11 immediate context
// holds the game's frame until Present or a Flush, so while the cadence blocked in the present hook
// the GPU idled and rendered the frame only after the wait: its screen time followed the frame's own
// GPU time instead of the grid, and the render-ahead limit waited on it one frame later (BioShock
// Infinite at 140 fps, 20261018_020443: display-change stddev 350 us over a 138 us present
// timeline, the prerender wait on every other frame). A site arms it for its Apply() call
// (ScopedFpsPreWaitSubmission); the local cadence runs it once, just before it blocks.
struct FpsPreWaitSubmission {
    void* context = nullptr;
    void (*submit)(void* context) = nullptr;
};

namespace fps_limiter_detail {
// This thread's armed submission, set only by ScopedFpsPreWaitSubmission and consumed by FpsLimiter.
inline thread_local FpsPreWaitSubmission t_preWaitSubmission{};
}  // namespace fps_limiter_detail

class ScopedFpsPreWaitSubmission {
public:
    explicit ScopedFpsPreWaitSubmission(const FpsPreWaitSubmission& submission)
        : previous_(fps_limiter_detail::t_preWaitSubmission) {
        fps_limiter_detail::t_preWaitSubmission = submission;
    }
    ~ScopedFpsPreWaitSubmission() {
        fps_limiter_detail::t_preWaitSubmission = previous_;
    }
    ScopedFpsPreWaitSubmission(const ScopedFpsPreWaitSubmission&) = delete;
    ScopedFpsPreWaitSubmission& operator=(const ScopedFpsPreWaitSubmission&) = delete;

private:
    FpsPreWaitSubmission previous_;
};

// Shared FPS limiter - event-based synchronization with limiter process
// Call Apply() each frame before present
//
// Improvements:
// - Hybrid sleep/spin strategy for lower CPU usage
// - Frame drop tracking
// - Better timeout calculation
// - High-resolution waitable timer for sub-ms precision (Windows 10 1803+)
// - 1ms timer resolution via timeBeginPeriod, only for the Sleep(1) fallback
class FpsLimiter {
public:
    // SmartWait's returns in one cadence stats window (NoteSmartWaitWake).
    struct SmartWaitWindow {
        uint32_t waits = 0;
        uint32_t timerLate = 0;  // the kernel timer itself woke past the deadline
        uint32_t fineLate = 0;   // the yield/spin phase returned late
        int64_t lateUsSum = 0;
        int64_t lateUsMax = 0;
        int64_t fineUsSum = 0;  // time spent yielding/spinning after the timer
    };

private:
    struct LocalCadenceResult {
        int64_t scheduledWaitUs = 0;
        int64_t actualWaitUs = 0;
        int64_t lateUs = 0;
        uint32_t frameCount = 0;
        uint32_t statsWaitedFrames = 0;
        uint32_t statsLateFrames = 0;
        uint32_t statsResetFrames = 0;
        uint32_t statsSkippedGridSlots = 0;
        int64_t statsAvgLateUs = 0;
        int64_t statsMaxLateUs = 0;
        // Real-boundary output-group admission deltas since the previous
        // emission of the 120-frame stats window.
        uint32_t statsBoundaryCallbacks = 0;
        uint32_t statsPacedGroups = 0;
        uint32_t statsGeneratedPasses = 0;
        uint32_t statsGroupResets = 0;
        uint32_t statsConcurrentSkips = 0;
        uint32_t statsPreWaitSubmits = 0;
        int64_t statsPreWaitSubmitUsMax = 0;
        SmartWaitWindow statsSmartWait;
        int64_t releaseQpc = 0;  // clock right after the wait (or the late return): the Present's release
        int64_t deadlineQpc = 0;      // the slot this call waited for
        int64_t nextDeadlineQpc = 0;  // the slot after it
        bool emitStats = false;
        bool waited = false;
        bool resetCadence = false;
        double avgFps = 0;
        double instantFps = 0;
    };

    LocalCadenceResult RunLocalCadence(int targetFps, int cadenceScale, bool preserveCaptureSyncPhase);

public:
    void SetIPCClient(IPCClient* ipcClient) {
        ipc = ipcClient;
    }

    // For testing: inject mock shared memory
    void SetSharedMemory(SharedMemoryLayout* shm) {
        this->dbgShm = shm;
    }

    // Get count of frames where limiter couldn't keep up
    uint32_t GetMissedFrames() const {
        return missedFrames;
    }
    void ResetMissedFrames() {
        missedFrames = 0;
    }
    // Get last actual wait time in microseconds (for perf logging)
    int64_t GetLastWaitUs() const {
        return lastActualWaitUs_;
    }

    // The cadence Apply() last resolved: the effective target rate, the group
    // scale, and one group interval at that pair. This is the limiter's
    // DECISION - a pure function of the configured mode, the frame generation
    // state and capture sync - as opposed to GetLastWaitUs(), which reports
    // what the scheduler actually delivered.
    //
    // The distinction is the whole point. A test that means to pin mode
    // resolution ("auto with 2x FG paces the displayed rate, so 60 becomes
    // 30") must assert on this, never on measured elapsed time: the wait
    // RunLocalCadence performs is `localTargetTime_ - now`, so any wall-clock
    // the host spends between arming the deadline and reaching it is
    // subtracted from it. Under load that residual shrinks toward zero and a
    // measured-duration assertion fails for a reason that has nothing to do
    // with the behaviour under test.
    //
    // `generation` counts RunLocalCadence entries, so a test can prove a second
    // Apply() really re-resolved rather than returning early.
    struct ResolvedCadence {
        int targetFps = 0;
        int cadenceScale = 0;
        int64_t intervalUs = 0;
        uint32_t generation = 0;
    };
    // Field-wise relaxed loads: a diagnostic snapshot, in the same spirit as the
    // admission counters below, not a consistent multi-field transaction.
    ResolvedCadence GetResolvedCadence() const {
        ResolvedCadence resolved;
        resolved.targetFps = resolvedCadenceTargetFps_.load(std::memory_order_relaxed);
        resolved.cadenceScale = resolvedCadenceScale_.load(std::memory_order_relaxed);
        resolved.intervalUs = resolvedCadenceIntervalUs_.load(std::memory_order_relaxed);
        resolved.generation = resolvedCadenceGeneration_.load(std::memory_order_relaxed);
        return resolved;
    }

    // The mode the last active Apply() resolved (LimiterModeValues): auto
    // already decided and an unavailable native API already demoted. Pinning
    // mode resolution on this is exact; see ce::limiter_mode_policy.
    uint32_t GetResolvedLimiterMode() const {
        return resolvedLimiterMode_.load(std::memory_order_relaxed);
    }

    // How SmartWait served its waits: how many it performed at all, and how
    // many of those armed the kernel's waitable timer. A wait shorter than the
    // scheduler tick must not arm it - the timer cannot land inside a tick, so
    // it sleeps past the deadline - and takes the yield/spin path instead.
    //
    // That is a structural property of the wait, not a temporal one, so it is
    // the honest thing for a test to assert: how LONG a wait actually took is
    // the host scheduler's answer and moves with system load, while which path
    // SmartWait chose is entirely SmartWait's own.
    uint32_t GetSmartWaitCount() const {
        return smartWaitCount_.load(std::memory_order_relaxed);
    }
    uint32_t GetKernelTimerWaitCount() const {
        return kernelTimerWaitCount_.load(std::memory_order_relaxed);
    }
    void ResetSmartWaitCounters() {
        smartWaitCount_.store(0, std::memory_order_relaxed);
        kernelTimerWaitCount_.store(0, std::memory_order_relaxed);
    }

    // Output-group admission diagnostics for tests and rate-limited stats.
    uint32_t GetBoundaryCallbackCount() const {
        return boundaryCallbackCount_.load(std::memory_order_relaxed);
    }
    uint32_t GetPacedGroupCount() const {
        return pacedGroupCount_.load(std::memory_order_relaxed);
    }
    uint32_t GetGeneratedSlotPassCount() const {
        return generatedSlotPassCount_.load(std::memory_order_relaxed);
    }
    uint32_t GetGroupAdmissionResetCount() const {
        return groupAdmissionResetCount_.load(std::memory_order_relaxed);
    }
    uint32_t GetConcurrentApplySkipCount() const {
        return concurrentApplySkips_.load(std::memory_order_relaxed);
    }
    // Discards the pending output-group ordinal so the next real-boundary
    // callback owns a fresh cadence slot. Used when the pacing boundary itself
    // moves (Vulkan moves limiter work between vkQueuePresentKHR and
    // vkAcquireNextImageKHR when async present is detected) and on IPC/session
    // resets; configuration-driven transitions reset inside Apply(). Defined in
    // fps_limiter_detail/apply_admission.h, which owns the same state.
    void ResetOutputGroupAdmission();
    // Returns true when the limiter is actively pacing frames (capture_sync or general).
    // Used by Present hooks to disable vsync (SyncInterval=0) so that the limiter
    // has full control over frame pacing — vsync's vblank wait absorbs our delay otherwise.
    bool IsActivelyLimiting() const {
        return isActivelyLimiting_.load(std::memory_order_relaxed);
    }

    // Check whether the general FPS limiter is configured (enabled + fps > 0)
    // using shared-memory values, without requiring the limiter to be actively
    // pacing yet.  Used during device creation where shared memory is available
    // but the limiter Apply() hasn't run.
    static bool IsGeneralConfigured(SharedMemoryLayout* shm) {
        if (!shm)
            return false;
        return shm->fpsLimiter.GetGeneralEnabled() && shm->fpsLimiter.GetGeneralFps() > 0;
    }

    // Ensure waits can be timed: the high-resolution timer, or 1ms timer resolution when it is missing
    void EnsureTimerResolution();
    // Whether this limiter holds a timeBeginPeriod(1) request, for tests.
    bool HoldsTimerResolutionRequest() const {
        std::lock_guard<std::mutex> lock(timerStateMutex_);
        return timerResolutionSet;
    }

    // Smart wait until target QPC time
    // Returns true if we waited, false if we were already past target
    bool SmartWait(int64_t targetTick);

    // Direct trace log for debugging — bypasses all log infrastructure
    // Writes one line to fps_limiter_trace.log; false when nothing was written (debug logging off,
    // the per-limiter 200-line cap reached, or the file busy).
    bool TraceLog(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    // Close and forget the cached fps_limiter_trace.log path so the next
    // TraceLog call re-resolves it against the current host session.
    void ResetTraceLogPath();

    void ApplyPostPresent();
    void CancelPostPresentPacing() {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        reflexPostPresentCadencePending_ = false;
        externalNativePostPresentPending_ = false;
        // A present that never completed releases nothing: the next frame's
        // pre-present wait still owns the deadline, so dropping the armed
        // release only costs this frame its front-loaded placement.
        timerPostPresentPending_ = false;
    }

    void SetNativePacingBackend(const NativeFpsPacingBackend& backend) {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        nativePacingBackend_ = backend;
    }

    using PreWaitSubmission = FpsPreWaitSubmission;
    using ScopedPreWaitSubmission = ScopedFpsPreWaitSubmission;
    // A capture's timestamp: inside a ScopedPreLimiterCapture the pending present release when one
    // is forecast for this thread, otherwise `captureQpc`. See fps_limiter_detail/release_forecast.h.
    int64_t StampPreLimiterCapture(int64_t captureQpc);
    ce::present_release_forecast::Forecast PeekReleaseForecast() const {
        return releaseForecast_.Read(GetCurrentThreadId());
    }
    // Takes the window the cadence stats line would report, for tests.
    ce::present_release_forecast::Window TakeReleaseForecastWindowForTesting() {
        return releaseForecast_.TakeWindow();
    }
    // Submissions run, for tests and diagnostics.
    uint32_t GetPreWaitSubmissionCount() const {
        return preWaitSubmissionCount_.load(std::memory_order_relaxed);
    }
    // The current stats window of real-clock SmartWait returns, for tests.
    SmartWaitWindow GetSmartWaitWakeWindow() const {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        return smartWaitWindow_;
    }

    // API hooks publish whether their active inject route contains final
    // presented outputs (including generated frames) rather than only base
    // application frames. This is process-local state, so it does not extend
    // the shared-memory ABI and cannot be delayed by media startup handshakes.
    // Displayed-transition feedback: how long a present waited before it was
    // scanned out. Published by whichever thread consumes display timing, so it
    // must never touch the cadence state. While the placement is at the back
    // edge the frame's GPU work is known to have finished before the present,
    // which is the only state in which this measures the irreducible flip
    // latency rather than a frame CE released too late.
    void ObservePresentToDisplay(int64_t presentToDisplayUs);

    // State the CPU half of the frame directly, the way ObservePresentToDisplay
    // states the GPU half.
    //
    // NoteFrameWorkForFrontLoadedRelease normally derives frame work from the
    // wall-clock span since the limiter last released the game, which is
    // correct in a real game and useless in a test: there the span is whatever
    // the host scheduler did between two Apply() calls, so a loaded machine
    // reports the game "working" for a whole interval and the learned budget
    // saturates at the back edge before the test has begun. Overriding it makes
    // the budget a function of the frame work the test states.
    //
    // Zero, the default, keeps the measured path, so nothing in a shipping run
    // reaches the override at all.
    void SetObservedFrameWorkOverrideUs(int64_t workUs);

    // The time base every pacing decision reads, and the wait that reaches a
    // deadline on it. Unset - always, outside the tests - it is
    // QueryPerformanceCounter plus SmartWait.
    //
    // A test that asserts WHEN the limiter releases a caller cannot do so on
    // the real clock: whatever the host scheduler spends between two Apply()
    // calls is subtracted from the next wait (RunLocalCadence waits
    // `deadline - now`), and past the deadline the cadence re-bases instead of
    // waiting at all. Wider margins only made those tests slower to fail. On a
    // virtual clock time moves only when the limiter waits or the test says the
    // game worked, so a release time is exactly the scheduled deadline.
    //
    // Both callbacks are required; the clock counts in QPC ticks at the real
    // QueryPerformanceFrequency. Install before the first Apply().
    struct ClockSource {
        void* context = nullptr;
        int64_t (*now)(void* context) = nullptr;
        void (*waitUntil)(void* context, int64_t targetTick) = nullptr;
    };
    void SetClockSourceForTesting(const ClockSource& clock) {
        clock_ = (clock.now && clock.waitUntil) ? clock : ClockSource{};
    }

    void SetInjectFinalOutputCaptureAvailable(bool available) {
        injectFinalOutputCaptureAvailable_.store(available, std::memory_order_release);
    }

    // The display's maximum refresh, in the OUTPUT domain, while CE owes the
    // rendered-rate ceiling it took over by standing down from its Vulkan
    // present-mode override on a metered frame generator; 0 when it owes none.
    // Published from the swapchain-creation path, which is the one place that
    // knows both facts; see
    // ce::vulkan_present_metering_policy::ResolveVblankCeilingOutputFps.
    void SetDisplayVblankCeilingFps(int fps) {
        displayVblankCeilingFps_.store(fps > 0 ? fps : 0, std::memory_order_release);
    }

    int GetDisplayVblankCeilingFps() const {
        return displayVblankCeilingFps_.load(std::memory_order_acquire);
    }

    // Called each frame before present. DXGI/DX12 call sites can allow explicit
    // CE-owned Reflex pacing to defer its wait until after Present returns, so
    // the blocked time sits before the next frame's simulation/render work.
    //
    // `site` is the call site's structural contract about its own entries; see
    // ce::fps_limiter_policy::PresentSite. It decides two things:
    //
    // kFinalOutputBoundary (native-Vulkan vkQueuePresentKHR /
    // vkAcquireNextImageKHR) uses deterministic multiplier-sized output-group
    // admission while frame generation is active: exactly one callback per
    // group owns a cadence slot and waits on the exact rational group grid
    // (interval = QPC_frequency * multiplier / configured output target),
    // while the remaining multiplier-1 callbacks are the generated outputs of
    // that already admitted group and pass through a lock-free fast path. The
    // classification is an ordinal, never a time window, so bursts of rapid
    // callbacks cannot be confused with generated spillover the way the legacy
    // 2ms dedup allowed (that escape let Portal RTX run ~146 fps against a 130
    // cap).
    //
    // Every site that cannot deliver a second entry for one logical frame
    // (kFinalOutputBoundary, kAcquireBoundary, and kUniqueApplicationPresent
    // with FG off) is gated on the grid: the duplicate-present window is
    // skipped entirely and blocking cadence-lock serialization preserves the
    // Strange Brigade multi-present grid: exactly one present per target
    // interval, evenly spaced. kDuplicateProne sites (DXVK Present+PresentEx and
    // the D3D/OpenGL wrappers) and unclassified FG application-present sites
    // keep the dedup fast paths. A callback-proven runtime output also skips
    // duplicate filtering, but uses a non-blocking cadence
    // lock so CE cannot stall the FG runtime's presenter on another owner.
    // A swapchain acquire (kAcquireBoundary on vkAcquireNextImageKHR /
    // vkAcquireNextImage2KHR) can never repeat a frame, so it takes a slot for
    // every entry and no duplicate window.
    void Apply(bool allowPostPresentReflexCadence = false,
               ce::fps_limiter_policy::PresentSite site =
                   ce::fps_limiter_policy::PresentSite::kDuplicateProne);

    // Runtime outputs that passed because the game's proxy Present owned
    // pacing (PresentSite::kRuntimeInputPresent); see fps_limiter_detail/runtime_input.h.
    uint64_t GetRuntimeInputPassCount() const {
        return runtimeInputPassCount_.load(std::memory_order_relaxed);
    }
    // Of those, the ones whose call site makes no ApplyPostPresent() call.
    uint64_t GetRuntimeInputUnpairedPassCount() const {
        return runtimeInputUnpairedPassCount_.load(std::memory_order_relaxed);
    }
    // Runtime outputs presented since the proxy site last handed a frame over,
    // and whether the game thread's release waits for them (generated_output_release.h).
    uint32_t GetRuntimeOutputsPresentedSinceHandoff() const {
        return runtimeOutputsPresented_.load(std::memory_order_acquire);
    }
    uint32_t GetGatedReleaseOutputsNeeded() const {
        std::lock_guard<std::mutex> lock(cadenceMutex_);
        return gatedReleaseOutputsNeeded_;
    }

    ~FpsLimiter() {
        if (HANDLE event = runtimeOutputEvent_.exchange(nullptr)) {
            CloseHandle(event);
        }
    }

    void Shutdown();

    // Front-loaded cadence placement state, for diagnostics and regression
    // coverage. See fps_limiter_detail/front_load.h.
    struct FrontLoadedPacingState {
        bool armed = false;
        int64_t budgetUs = 0;
        int64_t workCeilingUs = 0;
        int64_t intervalUs = 0;
        int64_t lastReleaseWaitUs = 0;
        int64_t headroomUs = 0;
        int64_t gpuHeadroomUs = 0;
        int64_t presentToDisplayUs = 0;
        int64_t presentToDisplayFloorUs = -1;
        uint32_t releases = 0;
        uint32_t overruns = 0;
        size_t workSamples = 0;
    };

    FrontLoadedPacingState GetFrontLoadedPacingState() const;

private:
    // The phases of Apply() are ordered in fps_limiter_detail/apply.h and each
    // phase's state lives in its own apply_*.h (apply_prepare.h,
    // apply_admission.h, apply_mode.h, apply_reflex.h, apply_timer_cadence.h);
    // the values they hand over are apply_phases.h.
    bool PrepareApplyFrame(ce::fps_limiter_policy::PresentSite site, bool allowPostPresentReflexCadence,
                           ce::fps_limiter_detail::ApplyFrame& frame);
    ce::fps_limiter_detail::ApplyPhaseOutcome ApplyInactivePhase(const ce::fps_limiter_detail::ApplyFrame& frame);
    ce::fps_limiter_detail::ApplyPacingPlan ResolveApplyPacingPlan(const ce::fps_limiter_detail::ApplyFrame& frame);
    ce::fps_limiter_detail::ApplyPhaseOutcome AdmitApplyOutputGroup(
        const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
        uint32_t& interposerOutputIndex);
    bool AcquireApplyCadenceGate(const ce::fps_limiter_detail::ApplyFrame& frame,
                                 std::unique_lock<std::mutex>& lock, bool& strictGrid, bool& useDuplicateWindow);
    ce::fps_limiter_detail::ApplyPhaseOutcome ApplyDuplicatePresentSkip(
        const ce::fps_limiter_detail::ApplyFrame& frame, bool useDuplicateWindow);
    void RecheckNativePacingApis();
    ce::fps_limiter_detail::ApplyModePlan ResolveApplyLimiterMode(const ce::fps_limiter_detail::ApplyFrame& frame);
    void NoteApplyModeTransition(const ce::fps_limiter_detail::ApplyFrame& frame,
                                 const ce::fps_limiter_detail::ApplyPacingPlan& plan,
                                 const ce::fps_limiter_detail::ApplyModePlan& mode);
    ce::fps_limiter_detail::ApplyPhaseOutcome TryHandOffToExternalNativePacing(
        const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
        const ce::fps_limiter_detail::ApplyModePlan& mode);
    ce::fps_limiter_detail::ApplyPhaseOutcome RunApplyReflexPhase(
        const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
        const ce::fps_limiter_detail::ApplyModePlan& mode);
    // The timer phase, which settles the forecast scope Apply() opened on entry.
    class ReleaseForecastScope;
    ce::fps_limiter_detail::ApplyPhaseOutcome RunApplyTimerCadence(
        const ce::fps_limiter_detail::ApplyFrame& frame, const ce::fps_limiter_detail::ApplyPacingPlan& plan,
        uint32_t effectiveMode, bool explicitReflexMode, bool strictGrid, bool useDuplicateWindow,
        class ReleaseForecastScope& releaseForecastScope);
    void RecordTimerOvershoot(int64_t overshootUs);
    // Runs and disarms this thread's armed submission; its CPU time in microseconds, or -1 if none.
    int64_t RunPreWaitSubmission();
    void NoteSmartWaitWake(int64_t lateTicks, bool timerWokePastDeadline, int64_t fineTicks);
    // Creates the high-resolution waitable timer once; false when the system has none. timerStateMutex_ held.
    bool EnsureHighResTimerLocked();

    // Time the game needed to build and submit a frame after the limiter last
    // released it, used to size the front-loaded release. Samples outside the
    // cadence interval are a hitch or a placement change, not frame work.
    void RecordFrameWork(int64_t workUs, int64_t intervalUs);

    // Rational cadence interval of the currently configured grid, in QPC ticks.
    int64_t CadenceIntervalTicks(int targetFps, int cadenceScale) const;

    // Front-loaded cadence placement; see fps_limiter_detail/front_load.h.
    void NoteFrameWorkForFrontLoadedRelease(int64_t nowQpcTicks, int targetFps, int cadenceScale,
                                            bool cadenceFirstFrame);
    void ArmFrontLoadedRelease(bool eligible, int effectiveTargetFps);
    // Learns the extra reservation from presents that actually missed their
    // deadline while the placement was front-loaded.
    void NoteFrontLoadedLateness(int64_t lateUs);
    // Walks the reservation to the point where the frame's GPU work finishes by
    // the deadline; see fps_limiter_detail/front_load.h.
    void UpdateFrontLoadGpuHeadroom();
    // Snapshot of the present-to-display ring, taken without holding its lock
    // across anything.
    struct PresentToDisplaySnapshot {
        int64_t recentUs = 0;
        int64_t floorUs = -1;
        size_t samples = 0;
        bool floorSeeded = false;
    };
    PresentToDisplaySnapshot SnapshotPresentToDisplay() const;
    bool RunFrontLoadedRelease();
    void ResetFrontLoadedPacingState();

    // 120-frame cadence report; see fps_limiter_detail/cadence_diagnostics.h.
    void EmitLocalCadenceStats(const LocalCadenceResult& cadence, int effectiveTargetFps);

    void ResetReflexNativePacingState();

    // Game-owned Reflex Sleep progress and the driver-owned warmup; see fps_limiter_detail/reflex_warmup.h.
    void ResetReflexSleepProgress();
    ce::fps_limiter_policy::ReflexSleepProgress ObserveReflexSleepProgress(bool gameSleepObserved,
                                                                           uint32_t evaluationsPerGameFrame);
    bool TryHandleReflexNativeWarmup(bool requested, bool driverTargetAccepted,
                                     const ce::fps_limiter_policy::ReflexSleepProgress& progress);
    void PauseReflexNativeSleep(const ce::fps_limiter_policy::ReflexSleepProgress& progress, uint32_t graceMs,
                                bool gameSleepRecent);
    void NoteReflexDriverHandoff(const ce::fps_limiter_policy::ReflexSleepProgress& progress,
                                 ce::fps_limiter_policy::PresentSite site);

    IPCClient* ipc = nullptr;
    SharedMemoryLayout* dbgShm = nullptr;  // Direct injection for testing
    HANDLE highResTimer = NULL;  // High-resolution waitable timer (Win10 1803+)
    bool timerResolutionSet = false;  // Whether timeBeginPeriod(1) was called
    bool highResTimerFailed = false;  // Fall back to polling if timer creation fails
    bool loggedInactive_ = false;     // Tracks whether the inactive log was already emitted
    bool loggedNoEvent_ = false;      // Tracks whether the no-event warning was already emitted
    bool loggedActive_ = false;       // Tracks whether the active-state log was already emitted
    int64_t qpcFrequency = 0;
    ClockSource clock_{};  // see SetClockSourceForTesting
    int64_t ReadClock() const {
        if (clock_.now) {
            return clock_.now(clock_.context);
        }
        LARGE_INTEGER now;
        ce::hook_clock::QueryCounter(&now);
        return now.QuadPart;
    }
    uint32_t missedFrames = 0;  // Track frames where limiter couldn't keep up
    // CRITICAL FIX: Per-instance log counters (was static, never reset)
    int timeoutLogCount_ = 0;
    int targetLogCount_ = 0;
    int targetHitLogCount_ = 0;
    int lastTargetFps_ = 0;
    bool lastUsedCaptureSync_ = false;
    uint32_t lastEffectiveMode_ = LimiterModeValues::kAuto;  // Track mode changes for logging
    uint32_t lastLoggedAutoDecision_ = UINT32_MAX;            // Auto choice + constraint last logged
    std::atomic<uint32_t> resolvedLimiterMode_{LimiterModeValues::kAuto};  // see GetResolvedLimiterMode()
    bool lastFGActive_ = false;                              // Include FG activation in cadence transitions
    int lastFGMultiplier_ = 1;                              // Re-arm immediately when MFG factor changes
    bool lastFGRuntimeSignaledActive_ = false;               // Nominal API state can precede actual generation
    int lastFGRuntimeSignaledMultiplier_ = 1;                // Requested/published factor while production is pending
    int lastNativeDriverTargetFps_ = 0;                      // Interval handed to a driver-owned low-latency cap
    int lastCaptureOutputEquivalentFps_ = 0;                 // Capture constraint expressed as displayed FPS
    int lastGeneralConstraintFps_ = 0;                       // Concurrent configured displayed-rate constraint
    bool lastCaptureSourceFinalOutput_ = false;              // Route-domain transition diagnostic
    int nativeApiRecheckCounter_ = 0;                        // Frame counter for periodic native API re-check
    bool reflexLimiterActive_ = false;                       // True when Reflex is handling pacing
    bool reflexDeviceProvided_ = false;                      // True once we've given device to ReflexLimiter
    bool reflexNativeSleepActive_ = false;                   // True while recent game Sleep calls are pacing natively
    bool reflexLoggedSuccess_ = false;                       // True once we've logged successful Reflex activation
    bool loggedNativeFallback_ = false;                      // Avoid spam when native mode falls back to timer
    bool reflexPostPresentCadencePending_ = false;           // True when explicit Reflex waits after Present returns
    int reflexPostPresentTargetFps_ = 0;                     // Target for pending post-present Reflex cadence
    bool reflexPostPresentCaptureSync_ = false;              // Pending cadence owns the capture grid phase
    bool reflexPostPresentPushOk_ = false;                   // Pre-present push state captured for diagnostics
    bool reflexPostPresentDeviceReady_ = false;              // Device state captured for diagnostics
    bool reflexPostPresentRecentGap_ = false;                // Present-gap state captured for diagnostics
    bool reflexPostPresentSkipSleep_ = false;    // Skip CE-owned Sleep in ApplyPostPresent (game owns Reflex)
    bool reflexPostPresentArmedLogged_ = false;  // Avoid spam when arming post-present cadence
    NativeFpsPacingBackend nativePacingBackend_{};
    bool externalNativePostPresentPending_ = false;
    int externalNativeTargetFps_ = 0;
    bool externalNativeLoggedSuccess_ = false;
    uint32_t reflexSleepBaselineCount_ =
        0;  // Sleep count at the last disruption; native handoff needs a fresh streak after it
    uint32_t reflexLastEvaluatedGameSleepCount_ =
        0;  // Progress detector prevents fallback from overlapping newly resumed game Sleep
    uint32_t reflexEvaluationsWithoutSleep_ = 0;   // Evaluations since the latest new game Sleep
    bool reflexWarmupActive_ = false;              // A driver-owned warmup runs since the last handoff
    uint32_t reflexWarmupSameFrameHolds_ = 0;      // Warmup evaluations covered by an earlier Sleep's frame
    uint32_t reflexWarmupStalls_ = 0;              // Sleep stalls since the last driver handoff (log meter)
    bool reflexRecentPresentGap_ = false;          // Edge detector for recent large Present gaps
    int64_t lastApplyReturnQpc = 0;                // QPC tick when Apply() last returned from wait (dedup guard)
    int64_t localTargetTime_ = 0;                  // QPC target for local capture sync cadence
    int localIntervalFps_ = 0;                     // Configured output target of the rational QPC cadence
    int localIntervalScale_ = 1;                   // Cadence scale (FG multiplier) of the rational QPC cadence
    int64_t localIntervalRemainder_ = 0;           // Bresenham remainder; prevents integer-FPS drift
    uint32_t localFrameCount_ = 0;                 // Frame count for local capture sync stats
    int64_t localStatsIntervalStart_ = 0;          // QPC start of current stats interval
    uint32_t localStatsFrameCount_ = 0;            // Frame count within current stats interval
    uint32_t localStatsWaitedFrames_ = 0;          // Frames in current interval where local cadence waited
    uint32_t localStatsLateFrames_ = 0;            // Frames in current interval that arrived after the target
    uint32_t localStatsResetFrames_ = 0;           // Cadence resets caused by long gaps or slow frames
    uint32_t localStatsSkippedGridSlots_ = 0;      // Whole capture-grid slots skipped without changing phase
    int64_t localStatsLateUsSum_ = 0;              // Sum of late frame time in current interval
    int64_t localStatsMaxLateUs_ = 0;              // Worst late frame time in current interval
    int64_t lastActualWaitUs_ = 0;                 // Last Apply() actual wait time in μs
    // The cadence RunLocalCadence last resolved - see GetResolvedCadence().
    std::atomic<int> resolvedCadenceTargetFps_{0};
    std::atomic<int> resolvedCadenceScale_{0};
    std::atomic<int64_t> resolvedCadenceIntervalUs_{0};
    std::atomic<uint32_t> resolvedCadenceGeneration_{0};
    // See SetObservedFrameWorkOverrideUs; 0 means "measure", which is always
    // the case outside the tests.
    std::atomic<int64_t> frameWorkOverrideUs_{0};
    // See GetSmartWaitCount / GetKernelTimerWaitCount.
    std::atomic<uint32_t> smartWaitCount_{0};
    std::atomic<uint32_t> kernelTimerWaitCount_{0};
    std::atomic<uint32_t> preWaitSubmissionCount_{0};
    uint32_t localStatsPreWaitSubmits_ = 0;      // Cadence waits preceded by a GPU submission (stats window)
    int64_t localStatsPreWaitSubmitUsMax_ = 0;   // Slowest of those submissions (stats window)
    SmartWaitWindow smartWaitWindow_;            // Wait returns (stats window)
    std::atomic<bool> isActivelyLimiting_{false};  // True when limiter is actively pacing frames
    std::atomic<bool> injectFinalOutputCaptureAvailable_{false};
    std::atomic<int> displayVblankCeilingFps_{0};
    // Game-thread proxy Present ownership (fps_limiter_detail/runtime_input.h).
    std::atomic<uint32_t> outputsSinceRuntimeInput_{ce::runtime_input_site_policy::kNoRuntimeInputSeen};
    std::atomic<bool> runtimeOutputStreamIsFinal_{false};
    std::atomic<uint64_t> runtimeInputPassCount_{0};
    std::atomic<uint64_t> runtimeInputUnpairedPassCount_{0};
    std::atomic<uint32_t> runtimeInputOwnershipStarts_{0};
    std::atomic<uint32_t> runtimeInputOwnershipLapses_{0};
    // The thread whose Apply() may have armed post-present work; only it runs
    // ApplyPostPresent()'s half (0: none yet).
    std::atomic<DWORD> postPresentOwnerThreadId_{0};
    bool PassBecauseRuntimeInputOwnsPacing(ce::fps_limiter_policy::PresentSite site, bool callerPairsPostPresent);
    bool ResolveInjectFinalOutputForSite(ce::fps_limiter_policy::PresentSite site) const;
    // Frame-generation release at the proxy site (fps_limiter_detail/generated_output_release.h).
    std::atomic<uint32_t> runtimeOutputsPresented_{0};
    std::atomic<HANDLE> runtimeOutputEvent_{nullptr};
    uint32_t gatedReleaseOutputsNeeded_ = 0;  // cadence lock
    int64_t gatedReleaseBudgetUs_ = 0;
    bool gatedReleaseLogged_ = false;
    struct GatedReleaseWindow {
        uint32_t releases = 0;
        uint32_t byOutputs = 0;
        int64_t waitUsSum = 0;
        int64_t waitUsMax = 0;
    } gatedReleaseWindow_;
    void NoteRuntimeOutputPresented();
    void ArmGeneratedOutputGatedRelease(ce::fps_limiter_policy::PresentSite site, bool eligible,
                                        bool frameGenerationActive, int multiplier, int effectiveTargetFps);
    bool WaitForGeneratedOutputs(uint32_t needed, int64_t boundTick);
    void NoteGatedRelease(bool byOutputs, int64_t waitUs);
    // A present interposer's outputs (fps_limiter_detail/interposer_output.h). The tracker is admissionMutex_-guarded,
    // the rest cadenceMutex_-guarded.
    ce::interposer_output_pacing::OutputGroupTracker interposerGroups_;
    ce::interposer_output_pacing::GroupScheduleTracker interposerSchedule_;
    bool interposerSpacingLogged_ = false;
    static constexpr uint32_t kInterposerOutputWindowOutputs = 600;
    struct InterposerOutputWindow {
        uint32_t outputs = 0;
        uint32_t spaced = 0;
        uint32_t late = 0;
        uint32_t unscheduled = 0;
        int64_t waitUsSum = 0;
        int64_t lateUsSum = 0;
        int64_t lateUsMax = 0;
    } interposerOutputWindow_;
    void NoteInterposerGroupCadence(const LocalCadenceResult& cadence, int multiplier);
    void SpaceInterposerOutput(uint32_t outputIndex);
    uint32_t applyActiveDedupCount_ = 0;
    int64_t lastApplyEntryQpc_ = 0;
    int64_t applyInterFrameSum_ = 0;
    uint32_t applyInterFrameCount_ = 0;
    int applyTraceCount_ = 0;
    uint32_t applyDedupCount_ = 0;
    uint32_t strictGridContendedWaits_ = 0;  // Strict-grid presents that had to block on the cadence lock
    // Output-group admission state and diagnostics. The ordinal is only
    // mutated under admissionMutex_, which is never held across a wait, so a
    // generated-slot pass can always classify while a group owner is waiting.
    mutable std::mutex admissionMutex_;
    ce::fps_limiter_policy::OutputGroupAdmission groupAdmission_;
    uint32_t lastAdmissionKey_ = 0;                      // Admission epoch (admissionMutex_-guarded)
    std::atomic<uint32_t> boundaryCallbackCount_{0};     // Total real-boundary Apply() entries
    std::atomic<uint32_t> pacedGroupCount_{0};           // Total pace_group admissions
    std::atomic<uint32_t> generatedSlotPassCount_{0};    // Total generated-slot fast-path passes
    std::atomic<uint32_t> groupAdmissionResetCount_{0};  // Resets that discarded a partial group
    uint32_t statsSnapshotBoundaryCallbacks_ = 0;        // 120-frame stats windows (cadence-mutex-only writes)
    uint32_t statsSnapshotPacedGroups_ = 0;
    uint32_t statsSnapshotGeneratedPasses_ = 0;
    uint32_t statsSnapshotGroupResets_ = 0;
    uint32_t statsSnapshotConcurrentSkips_ = 0;
    // Dedup escapes at the previous cadence-stats emission. Only a delta is correct: applyActiveDedupCount_
    // is process-cumulative and survives the restarts that zero localFrameCount_. Not zeroed in Shutdown()
    // like the snapshots above, because the total it is paired with is never reset either
    // (fps_limiter_detail/cadence_diagnostics.h).
    uint32_t statsSnapshotActiveDedup_ = 0;
    int lastCadenceTargetFps_ = 0;                       // Transition key: configured output cadence target
    int lastCadenceScale_ = 1;                           // Transition key: cadence scale (FG multiplier)
    int traceLogCount_ = 0;
    mutable std::mutex timerStateMutex_;
    mutable std::mutex cadenceMutex_;
    std::array<int64_t, 256> timerOvershootUs_{};  // ~2 s of coarse wakes at 140 fps, so p99 is not the max
    size_t timerOvershootCursor_ = 0;
    size_t timerOvershootSampleCount_ = 0;
    int64_t adaptiveFineMarginUs_ = 100;
    // Front-loaded cadence placement. The grid deadline and the pre-present
    // wait are untouched by all of this: the release only decides how late in
    // the period the game starts building the frame that deadline presents.
    static constexpr size_t kFrameWorkMinimumSamples = 16;
    std::array<int64_t, 64> frameWorkUs_{};
    size_t frameWorkCursor_ = 0;
    size_t frameWorkSampleCount_ = 0;
    int64_t observedFrameWorkCeilingUs_ = 0;
    int64_t frameWorkBudgetUs_ = 0;
    int64_t cadenceIntervalUs_ = 0;
    int64_t frontLoadHeadroomUs_ = 0;
    int64_t frontLoadGpuHeadroomUs_ = 0;
    uint32_t frontLoadWindowFrames_ = 0;
    static constexpr size_t kPresentToDisplayMinimumSamples = 16;
    static constexpr uint32_t kFrontLoadGpuWindowFrames = 64;
    // Written by whichever thread consumes display timing, read once per window
    // by the present thread. The lock is only ever held for O(1) ring work and
    // never across a wait.
    mutable std::mutex presentToDisplayMutex_;
    std::array<int64_t, 64> presentToDisplayUs_{};
    size_t presentToDisplayCursor_ = 0;
    size_t presentToDisplaySampleCount_ = 0;
    int64_t presentToDisplayFloorUs_ = -1;
    bool presentToDisplayFloorSeeded_ = false;
    std::atomic<bool> frontLoadedPlacementActive_{false};
    uint32_t frontLoadCleanFrames_ = 0;
    uint32_t frontLoadOverrunCount_ = 0;
    ce::fps_limiter_policy::OverrunRecurrence overrunRecurrence_;  // see front_load_spike_policy.h
    uint32_t frontLoadIsolatedOverrunCount_ = 0;
    int64_t frontLoadCadenceKey_ = 0;  // the cadence the budget state was learned under
    int64_t lastFrameWorkUs_ = -1;     // this frame's release-to-Apply work, -1 unmeasured
    bool frontLoadedReleaseRan_ = false;
    bool timerPostPresentPending_ = false;
    int64_t timerPostPresentTargetTime_ = 0;
    int64_t lastFrontLoadedReleaseWaitUs_ = 0;
    uint32_t frontLoadedReleaseCount_ = 0;
    bool frontLoadedPacingLogged_ = false;
    bool loggedMissingGpuEvidence_ = false;
    std::atomic<uint32_t> concurrentApplySkips_{0};
    // Pre-limiter capture stamping (fps_limiter_detail/release_forecast.h).
    ce::present_release_forecast::Forecaster releaseForecast_;
    std::atomic<uint32_t> releaseForecastSourceChanges_{0};
    static inline std::atomic<int> s_TimerResolutionRefCount{0};
};

// The thread whose Apply() just passed because the proxy Present owns pacing:
// its matching ApplyPostPresent() is that output's, never the game thread's
// release. Without it, a runtime presenting on the game thread inside the proxy
// Present (FSR FG off: 1:1 passthrough) consumed the release armed for after the
// proxy Present and blocked inside the runtime's Present. Every Apply() clears
// it, and only a caller that makes the matching ApplyPostPresent() call sets it.
inline thread_local bool t_FpsLimiterPassedApplyPending = false;

// Member definitions live out of line to keep this header near the AGENTS.md
// size ceiling. They stay inline, so the per-frame path is unchanged. These
// must come after the class body above.

#include "hook/pacing/fps_limiter_detail/release_forecast.h"
#include "hook/pacing/fps_limiter_detail/cadence_diagnostics.h"
#include "hook/pacing/fps_limiter_detail/front_load.h"
#include "hook/pacing/fps_limiter_detail/frame_pacing.h"
#include "hook/pacing/fps_limiter_detail/generated_output_release.h"
#include "hook/pacing/fps_limiter_detail/interposer_output.h"
#include "hook/pacing/fps_limiter_detail/runtime_input.h"
#include "hook/pacing/fps_limiter_detail/reflex_warmup.h"
#include "hook/pacing/fps_limiter_detail/apply_prepare.h"
#include "hook/pacing/fps_limiter_detail/apply_admission.h"
#include "hook/pacing/fps_limiter_detail/apply_mode.h"
#include "hook/pacing/fps_limiter_detail/apply_reflex.h"
#include "hook/pacing/fps_limiter_detail/apply_timer_cadence.h"
#include "hook/pacing/fps_limiter_detail/apply.h"
#include "hook/pacing/fps_limiter_detail/lifecycle.h"

// Global FPS limiter instance
inline FpsLimiter g_SharedFpsLimiter;

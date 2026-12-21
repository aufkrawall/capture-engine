#pragma once
#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include "fg_runtime_state.h"
#include "output_ratio_window.h"
#include "hook/present/present_interposer_evidence.h"

// Forward declaration for HookLog
void HookLog(const char* fmt, ...);

class FGCompatibility {
public:
    enum class FGType { None, DLSS_FG, FSR_FG, DLSS_MSFG, NVIDIA_SM, XeFG, Unknown };

    // =========================================================================
    // DORMANT MODE: FG detection is disabled by default to prevent false
    // positives and interference. Enable via SetDormantMode(false) if needed.
    // =========================================================================
    static constexpr bool kDefaultDormantMode = true;

    void SetDormantMode(bool dormant) {
        dormantMode.store(dormant);
    }
    bool IsDormant() const {
        return dormantMode.load();
    }

    // Per-frame tracking - call from DetourPresent with command list count
    // NOTE: In dormant mode, this only tracks basic stats, no pattern detection
    void RecordFrame(int commandListsExecuted);
    // One present on a present interposer's output stream, before any routing decision: its private chain in DXGI,
    // and whatever reaches CE's layer in Vulkan, which sits below VK_LAYER_NV_present. Says whether it carries an
    // application frame and, from those, keeps the Smooth Motion status and rates (present_interposer_evidence.h).
    ce::present_interposer::OutputPresentClass NoteInterposerOutputPresent(uint32_t threadId, int64_t nowUs);
    // One application-facing present, where CE has that view: the exact second stream.
    void NoteInterposerApplicationPresent(int64_t nowUs);
    // A retired chain leaves measurements that no longer describe anything. The status stands.
    void ResetInterposerEvidence();
    // This present's entry in the frame history, for the paths without command-list counts.
    void RecordPresentForNvidiaSmoothMotion(ce::present_interposer::OutputPresentClass source = {});

    // Application submission accounting: the evidence left when one thread presents
    // everything. Counting stays off until an interposer's private output chain
    // is registered, so the ordinary draw path pays one relaxed atomic load.
    void SetApplicationSubmissionCountingEnabled(bool enabled) {
        applicationSubmissionCounting.store(enabled, std::memory_order_release);
    }
    bool IsApplicationSubmissionCountingEnabled() const {
        return applicationSubmissionCounting.load(std::memory_order_relaxed);
    }
    // Called from the game's wrapped immediate context on every draw/dispatch.
    void NoteApplicationSubmission() {
        if (!applicationSubmissionCounting.load(std::memory_order_relaxed)) {
            return;
        }
        applicationSubmissions.fetch_add(1, std::memory_order_relaxed);
    }

    // State queries
    bool IsFGActive() const;
    FGType GetActiveFGType() const;
    ce::fg_runtime::RuntimeMode GetRuntimeMode() const;
    bool HasStreamlineSupport() const {
        return streamlineSupportPresent.load(std::memory_order_acquire) ||
               streamlineFGSignal.load(std::memory_order_acquire);
    }
    bool HasFSRFGSupport() const {
        return fsrSupportPresent.load(std::memory_order_acquire) || fsrFGApiActive.load(std::memory_order_acquire) ||
               heuristicFSRFGActive.load(std::memory_order_acquire);
    }
    void SetStreamlineSupportPresent(bool present) {
        streamlineSupportPresent.store(present, std::memory_order_release);
    }
    void SetFSRFGSupportPresent(bool present) {
        fsrSupportPresent.store(present, std::memory_order_release);
    }
    int GetFGMultiplier() const {
        const auto runtimeMode = GetRuntimeMode();
        if (runtimeMode == ce::fg_runtime::RuntimeMode::kXeFG) {
            return ResolveXeFGMultiplier();
        }
        if (runtimeMode == ce::fg_runtime::RuntimeMode::kNvidiaSmoothMotion) {
            const int measured = nvidiaSMMeasuredMultiplier.load(std::memory_order_acquire);
            return measured >= 2 ? measured : 2;
        }
        if (runtimeMode == ce::fg_runtime::RuntimeMode::kFSRFG) {
            const int fsrMultiplier = fsrFGMultiplier.load(std::memory_order_acquire);
            if (fsrMultiplier >= 2) {
                return fsrMultiplier;
            }
            if (fsrFGApiActive.load(std::memory_order_acquire)) {
                return 2;
            }
        }

        const int apiMultiplier = GetDLSSFGMultiplier();
        return apiMultiplier >= 2 ? apiMultiplier : cachedMultiplier.load(std::memory_order_acquire);
    }

    // FPS metrics
    float GetOutputFPS() const {
        // Prefer the measured two-stream cadence whenever it exists. In DX12 it is the only
        // evidence there is; in DX11 the frame history now carries a per-present source verdict
        // too, so cachedOutputFPS is already the output rate and the two agree.
        const float interposerOutput = nvidiaSMMeasuredOutputFps.load(std::memory_order_acquire);
        if (interposerOutput > 1.0f && GetRuntimeMode() == ce::fg_runtime::RuntimeMode::kNvidiaSmoothMotion) {
            return interposerOutput;
        }
        // XeFG: the presenter's output presents against the application's present IDs.
        const float xefgOutput = xefgMeasuredOutputFps.load(std::memory_order_acquire);
        if (xefgOutput > 1.0f && GetRuntimeMode() == ce::fg_runtime::RuntimeMode::kXeFG) {
            return xefgOutput;
        }
        return cachedOutputFPS.load();
    }
    float GetBaseFPS() const {
        // The application rate measured against the interposer's output stream wins when it
        // exists. Otherwise: when the FG multiplier is known (from Streamline API or pattern
        // analysis), derive base FPS directly from output FPS.  This is more reliable than
        // ECL-count-based cachedBaseFPS for DLSS FG (where our ECL hook counts
        // ALL queues including Streamline's internal FG queue).  For heuristic
        // FSR FG, cachedMultiplier from pattern analysis provides the multiplier.
        const float interposerApplication = nvidiaSMMeasuredApplicationFps.load(std::memory_order_acquire);
        if (interposerApplication > 1.0f && GetRuntimeMode() == ce::fg_runtime::RuntimeMode::kNvidiaSmoothMotion) {
            return interposerApplication;
        }
        const float xefgApplication = xefgMeasuredApplicationFps.load(std::memory_order_acquire);
        if (xefgApplication > 1.0f && GetRuntimeMode() == ce::fg_runtime::RuntimeMode::kXeFG) {
            return xefgApplication;
        }
        const int mult = GetFGMultiplier();
        if (mult >= 2) {
            float output = cachedOutputFPS.load();
            if (output > 1.0f)
                return output / static_cast<float>(mult);
        }
        return cachedBaseFPS.load();
    }

    // Get last recorded command list count (for real vs interpolated frame
    // detection)
    int GetLastCmdListCount() const {
        return lastCmdListCount.load();
    }

    // Query if the current frame is a real frame (has command list work) or
    // interpolated
    bool IsCurrentFrameReal() const {
        return lastCmdListCount.load(std::memory_order_acquire) > 0;
    }

    // Get consecutive real/interpolated frame counts for pattern detection
    int GetConsecutiveRealFrames() const {
        return consecutiveRealFrames.load(std::memory_order_acquire);
    }
    int GetConsecutiveInterpolatedFrames() const {
        return consecutiveInterpolatedFrames.load(std::memory_order_acquire);
    }

    // Events
    void OnSwapchainRecreation();
    void OnDeviceChange();

    // Returns true if FSR FG is active (based on API detection)
    bool IsFSRActive() const {
        return fsrFGApiActive.load(std::memory_order_acquire);
    }

    // NVIDIA Smooth Motion specific
    bool IsNvidiaSmoothMotionActive() const {
        return nvidiaSmoothMotionDetected.load(std::memory_order_acquire);
    }
    void DetectNvidiaSmoothMotion();

    // Intel XeSS frame generation (hook/xefg): an XeFG swapchain presents the displayed frames
    // (`presenterActive`), generation is on (xefgSwapChainSetEnabled) and the configured number of
    // generated frames per application frame (xefgSwapChainSetNumInterpolatedFrames, 1 by default).
    void SetXeFGState(bool presenterActive, bool enabled, int interpolatedFrames);
    // One window of XeFG's output presents against the application's present IDs. The measured
    // factor wins over the configured one; a disagreement is logged once per change.
    void NoteXeFGCadence(const ce::present_interposer::CadenceVerdict& verdict);
    bool IsXeFGPresenterActive() const {
        return xefgPresenterActive.load(std::memory_order_acquire);
    }

    // NvPresent64.dll module detection (driver-level Smooth Motion)
    bool IsNvPresentLoaded() {
        if (!nvPresentDetected.load(std::memory_order_acquire)) {
            CheckForNvPresent();
        }
        return nvPresentDetected.load(std::memory_order_acquire);
    }
    void MarkNvPresentLoaded();
    void CheckForNvPresent();

    // Debug
    const char* GetFGTypeName(FGType type) const;
    void LogStatus() const;

    // =========================================================================
    // API-based FG activation (called by nvngx_hook and ffx_hook)
    // These are called when FG is actually created/destroyed via the APIs
    // NOTE: These still work in dormant mode - they just report API state
    // =========================================================================
    // What a DLSS FG factor comes from, weakest first. Creation only seeds the factor when nothing else is known yet
    // (late injection or unhooked Streamline), because Streamline reuses NGX parameter blocks across activations. A
    // request is what the game asks for. An evaluation is what the runtime generates, so neither a creation nor a
    // measurement replaces it until DLSS FG turns off.
    enum class DLSSFactorSource : uint8_t { kCreation, kRequest, kEvaluation };
    void SetDLSSFGActive(bool active, int multiplier = 0, DLSSFactorSource source = DLSSFactorSource::kRequest);
    // The factor the game asks for through Streamline's options. It stands until the runtime's own evaluation is seen.
    void SetDLSSFGMultiplier(int multiplier);
    // The factor the runtime's evaluation consumed: what it generates, whatever the game keeps asking for (dynamic MFG
    // and driver overrides answer differently). It stands until a changed request or the next evaluation.
    void NoteDLSSFGRuntimeMultiplier(int multiplier);
    // A factor proven from cadences only (Tracker::ProvenGeneratorFactor). It corrects a request that something between
    // the game and the generator changed, and is refused (false) while the runtime's own evaluations are known: those
    // are right even when the screen does not show every generated frame.
    bool NoteDLSSFGMeasuredMultiplier(int multiplier);
    int GetDLSSFGMultiplier() const {
        return static_cast<int>((dlssFGMultiplierState.load(std::memory_order_acquire) >> 8) & 0xffu);
    }
    int GetDLSSFGRequestedMultiplier() const {
        return static_cast<int>(dlssFGMultiplierState.load(std::memory_order_acquire) & 0xffu);
    }
    void SetFSRFGActive(bool active);
    void SetFSRFGMultiplier(int multiplier);
    void SetHeuristicFSRFGActive(bool active);
    void MarkDirectFFXApiConfirmation();
    bool IsDLSSFGApiActive() const {
        return dlssFGApiActive.load(std::memory_order_acquire);
    }
    // DLSS-G proven idle: enabled with a fixed request, yet presenting no generated frame (menus, loading
    // screens). Two independent proofs must agree, because neither suffices alone: the Streamline GetState
    // health streak (hardware flip-metered MFG reports numFramesActuallyPresented == 1 while generating, see
    // dlssg_health_policy.h) and CE's own final-output callbacks showing about one output per application
    // frame over a window (output_ratio_window.h; also what FG-off presentation looks like). Talos
    // 20261019_182822 sat at half its 120 fps cap for 7 s in the menu because the pacing proof still counted
    // DLSS-G as producing.
    void SetDLSSGHealthIdle(bool idle) {
        dlssgHealthIdle.store(idle, std::memory_order_release);
    }
    bool IsDLSSGHealthIdle() const {
        return dlssgHealthIdle.load(std::memory_order_acquire);
    }
    // One final output the DLSS-G runtime presented (PostSL final-output callbacks).
    void NoteRuntimeOutput() {
        std::lock_guard<std::mutex> lock(outputRatioLock);
        outputRatio.NoteOutput();
    }
    // One application frame boundary; logs each verdict change (fg_detection.cpp).
    void NoteApplicationFrame(ce::fg_runtime::ApplicationFrameSource source);
    bool IsDLSSGGenerationIdle() const {
        return dlssgHealthIdle.load(std::memory_order_acquire) && outputRatioSingle.load(std::memory_order_acquire);
    }
    bool IsFSRFGApiActive() const {
        return fsrFGApiActive.load(std::memory_order_acquire);
    }
    bool IsHeuristicFSRFGActive() const {
        return heuristicFSRFGActive.load(std::memory_order_acquire);
    }
    bool HasDirectFFXApiConfirmation() const {
        return directFFXApiConfirmed.load(std::memory_order_acquire);
    }

    // Records an FFX-API frame-generation enable/disable that the game itself
    // performed (an ffxConfigure whose enabled state actually changed). This is
    // deliberately NOT inferred from SetFSRFGActive, because several callers
    // clear that flag heuristically - stale-latch recovery after a real-frame
    // streak, for instance - and a heuristic clear must not be mistaken for the
    // game saying "frame generation is off".
    void NotifyAuthoritativeFSRFGApiTransition(bool enabled) {
        fsrFGAuthoritativeApiOff.store(!enabled, std::memory_order_release);
    }

    // True while the most recent authoritative FFX-API transition was a
    // disable. The heuristic FSR detector must not contradict that.
    bool HasAuthoritativeFSRFGApiOff() const {
        return fsrFGAuthoritativeApiOff.load(std::memory_order_acquire);
    }

    // Clear NVIDIA Smooth Motion detection state.  Called when SL FG turns OFF
    // to prevent the cached 2× multiplier from falsely triggering NVIDIA_SM.
    void ClearNvidiaSMState() {
        nvidiaSMConfirmCount.store(0, std::memory_order_release);
        // Reset cached multiplier — after SL FG teardown the real multiplier
        // is 1×.  Without this reset, the stale 2× causes NVIDIA_SM to be
        // re-detected within 3 frames, triggering a phantom FG transition
        // and a second unnecessary cooldown.
        cachedMultiplier.store(1, std::memory_order_release);
        bool resetCadenceAuthority = false;
        {
            // The status starts over, so a window half measured under the old state must not bring it back.
            std::lock_guard<std::mutex> lock(interposerEvidenceLock);
            interposerEvidence.Reset();
            interposerLatch.Reset();
            applicationSubmissions.exchange(0, std::memory_order_acq_rel);
            interposerSubmissionObserved_ = false;
            nvidiaSMMeasuredOutputFps.store(0.0f, std::memory_order_release);
            nvidiaSMMeasuredApplicationFps.store(0.0f, std::memory_order_release);
            nvidiaSMMeasuredMultiplier.store(0, std::memory_order_release);
            resetCadenceAuthority = interposerCadenceDecided.exchange(false, std::memory_order_acq_rel);
        }
        const bool wasDetected = nvidiaSmoothMotionDetected.exchange(false, std::memory_order_acq_rel);
        if (wasDetected || resetCadenceAuthority) {
            HookLog("FG: Cleared NVIDIA_SM state + multiplier (SL FG transition cleanup, cadenceAuthorityReset=%d)",
                    resetCadenceAuthority ? 1 : 0);
        }
    }

    // Direct signal from Streamline hook — faster than heuristic detection.
    void SetStreamlineFGSignal(bool active) {
        streamlineFGSignal.store(active, std::memory_order_release);
    }
    bool IsStreamlineFGSignaled() const {
        return streamlineFGSignal.load(std::memory_order_acquire);
    }

private:
    // Metering for the DLSS FG multiplier transition log. The burst keeps the
    // activation and any early instability fully visible; the stride is what
    // stops dynamic multi-frame generation from turning a per-change line into
    // a quarter of the session log.
    static constexpr uint32_t kDLSSFGMultiplierLogBurst = 8;
    static constexpr uint32_t kDLSSFGMultiplierLogStride = 512;

    // Dormant mode flag - when true, skip all pattern-based detection
    std::atomic<bool> dormantMode{kDefaultDormantMode};

    // Frame history for pattern detection
    static constexpr int WINDOW_SIZE = 120;  // ~2 seconds at 60fps
    struct FrameRecord {
        std::atomic<int64_t> timestampUs{0};
        std::atomic<int> commandLists{0};
    };
    // NOTE: FrameRecord uses atomics so concurrent RecordFrame calls writing to
    // different slots and UpdateMetrics reading all slots do not race.
    std::array<FrameRecord, WINDOW_SIZE> frameHistory;
    std::atomic<int> historyIndex{0};
    std::atomic<int> totalFramesRecorded{0};

    // DX11/DX10 and Vulkan present-interposer classification. `commandLists` then carries a
    // 1/0 verdict the caller already resolved rather than a work population, so
    // UpdateMetrics must compare against zero instead of deriving a threshold
    // from the busiest frame in the window.
    std::atomic<bool> explicitSourceClassification{false};
    std::atomic<bool> applicationSubmissionCounting{false};
    std::atomic<uint64_t> applicationSubmissions{0};

    // The interposer's streams and the status decided from them (fg_interposer_status.cpp).
    void NotePresentInterposerCadence(const ce::present_interposer::WindowReport& report);
    std::mutex interposerEvidenceLock;
    ce::present_interposer::InterposerEvidence interposerEvidence;  // guarded by interposerEvidenceLock
    ce::present_interposer::GenerationLatch interposerLatch;        // guarded by interposerEvidenceLock
    bool interposerSubmissionObserved_ = false;                      // guarded by interposerEvidenceLock
    // A window decided the status: from here the heuristics below have no say in it.
    std::atomic<bool> interposerCadenceDecided{false};

    // Cached metrics (updated periodically)
    std::atomic<float> cachedOutputFPS{0.0f};
    std::atomic<float> cachedBaseFPS{0.0f};
    std::atomic<int> cachedMultiplier{1};

    // Stability tracking
    std::atomic<int> swapchainRecreationCount{0};
    std::atomic<int64_t> lastSwapchainRecreationTime{0};

    // Debug counters
    std::atomic<int> debugLogCounter{0};
    std::atomic<int> consecutiveRealFrames{0};
    std::atomic<int> consecutiveInterpolatedFrames{0};
    std::atomic<int> lastCmdListCount{0};

    // NVIDIA SM detection persistence
    std::atomic<int> nvidiaSMConfirmCount{0};
    static constexpr int NVIDIA_SM_CONFIRM_THRESHOLD = 3;

    // NvPresent64.dll module detected in process
    std::atomic<bool> nvPresentDetected{false};
    std::atomic<bool> nvPresentChecked{false};

    // Usage-based FG activation flags (set by API hooks)
    std::atomic<bool> dlssFGApiActive{false};
    std::atomic<bool> dlssgHealthIdle{false};
    std::mutex outputRatioLock;
    ce::fg_runtime::OutputRatioWindow outputRatio;  // guarded by outputRatioLock
    std::atomic<bool> outputRatioSingle{false};     // outputRatio.Single(), readable without the lock
    std::atomic<bool> fsrFGApiActive{false};
    std::atomic<bool> heuristicFSRFGActive{false};
    std::atomic<bool> directFFXApiConfirmed{false};
    std::atomic<bool> fsrFGAuthoritativeApiOff{false};
    void UpdateDLSSFGActive(bool active, int multiplier, DLSSFactorSource source);
    void UpdateDLSSFGMultiplier(int multiplier, DLSSFactorSource source);
    void StoreDLSSFGMultiplier(uint32_t request, uint32_t effective, bool evaluated, const char* origin);
    void PublishDLSSFGSharedState();
    std::mutex fgApiTransitionLock;
    // Bits 0-7: last request. Bits 8-15: effective factor. Bit 16: an evaluation was seen since DLSS FG turned on.
    // Readers need no lock.
    std::atomic<uint32_t> dlssFGMultiplierState{0};
    // Dynamic multi-frame generation can vary the factor per frame, so the
    // transition log is metered rather than per-change; these carry the
    // heartbeat's counter and the range it reports. See UpdateDLSSFGMultiplier.
    std::atomic<uint32_t> dlssFGMultiplierChanges{0};
    std::atomic<int> dlssFGMultiplierObservedLow{0};
    std::atomic<int> dlssFGMultiplierObservedHigh{0};
    std::atomic<int> fsrFGMultiplier{0};
    std::atomic<bool> streamlineSupportPresent{false};
    std::atomic<bool> fsrSupportPresent{false};
    std::atomic<bool> nvidiaSmoothMotionDetected{false};
    // Measured from the interposer's two present streams; 0 until a window closes.
    std::atomic<int> nvidiaSMMeasuredMultiplier{0};
    std::atomic<float> nvidiaSMMeasuredOutputFps{0.0f};
    std::atomic<float> nvidiaSMMeasuredApplicationFps{0.0f};

    // Direct signal from Streamline hook — set IMMEDIATELY when
    // slDLSSGSetOptions transitions FG on/off.  Faster than heuristic.
    std::atomic<bool> streamlineFGSignal{false};

    // XeFG (SetXeFGState / NoteXeFGCadence).
    std::atomic<bool> xefgPresenterActive{false};
    std::atomic<bool> xefgEnabled{false};
    std::atomic<int> xefgInterpolatedFrames{1};
    std::atomic<int> xefgMeasuredMultiplier{0};
    std::atomic<bool> xefgMeasuredNotGenerating{false};
    std::atomic<float> xefgMeasuredOutputFps{0.0f};
    std::atomic<float> xefgMeasuredApplicationFps{0.0f};
    int ResolveXeFGMultiplier() const;

    // Internal methods
    ce::fg_runtime::DetectionSnapshot CaptureDetectionSnapshot() const;
    void UpdateMetrics();
    void DetectPattern();
    int64_t GetCurrentTimeUs() const;
};

// Global instance
extern FGCompatibility g_FGCompat;

// C-linkage exports for cross-module hooks
extern "C" {
void FG_SetDLSSActive(bool active);
void FG_SetFSRActive(bool active);
}

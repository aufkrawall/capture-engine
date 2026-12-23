#include "screen_grab_privacy_runtime.h"
#include "media_session_state.h"

#include "common/capture/cursor_capture_state.h"
#include "common/logging/logging.h"
#include "captureengine/app/mediaengine_loader.h"

namespace ce::screen_grab_privacy {

void ScreenGrabPrivacyRuntime::Reset(bool enabled) {
    gate_.Reset(enabled);
    desktopWatch_ = enabled ? std::make_unique<VirtualDesktopWatch>() : nullptr;
    blackTexture_.Reset();
    repeatCacheIsBlack_ = false;
    capturedMonitorWindow_ = nullptr;
    capturedMonitorPid_ = 0;
}

void ScreenGrabPrivacyRuntime::ResetSource() {
    gate_.ResetTarget();
    blackTexture_.Reset();
    repeatCacheIsBlack_ = false;
    capturedMonitorWindow_ = nullptr;
    capturedMonitorPid_ = 0;
    ResetMediaRepeatCache();
}

bool ScreenGrabPrivacyRuntime::PrepareTexture(ID3D11Texture2D* referenceTexture) {
    return !gate_.IsEnabled() || blackTexture_.Prepare(referenceTexture);
}

FullscreenFocusSnapshot ScreenGrabPrivacyRuntime::CaptureFocus() {
    return desktopWatch_ ? CaptureStableFullscreenFocus(*desktopWatch_) : FullscreenFocusSnapshot{};
}

ScreenGrabPrivacyRuntime::FocusObservation ScreenGrabPrivacyRuntime::SampleFocusObservation(
    HWND targetWindow, HMONITOR targetMonitor, bool stableCaptureTarget, const FullscreenFocusSnapshot& focus) {
    LARGE_INTEGER observationQpc = {};
    QueryPerformanceCounter(&observationQpc);
    FocusObservation observation;
    observation.observationQpc = observationQpc.QuadPart;
    observation.desktopPending = focus.desktopPending;
    observation.reliable = stableCaptureTarget && focus.stable && focus.classificationReliable &&
                           IsCaptureTargetValid(targetWindow, targetMonitor);
    if (!observation.reliable) {
        return observation;
    }

    if (targetWindow) {
        observation.matchingFullscreen = SnapshotMatchesCaptureTarget(focus, targetWindow, targetMonitor);
        return observation;
    }

    // Monitor-scope capture (dxgi_dup / WGC monitor):
    // Once a target application establishes verified fullscreen focus on the captured monitor,
    // only windows of that same application/process may reveal frames while that target window
    // remains alive. Switching to another virtual desktop or secondary workspace containing an
    // unrelated fullscreen application must not reveal pixels.
    if (capturedMonitorWindow_) {
        if (!IsWindow(capturedMonitorWindow_)) {
            LogInfo("[PrivacyBlackout] Established monitor target window 0x%p closed; clearing lock",
                    capturedMonitorWindow_);
            capturedMonitorWindow_ = nullptr;
            capturedMonitorPid_ = 0;
        } else {
            DWORD foregroundPid = 0;
            if (focus.foregroundRoot) {
                GetWindowThreadProcessId(focus.foregroundRoot, &foregroundPid);
            }
            const bool sameApplication =
                (focus.foregroundRoot == capturedMonitorWindow_) ||
                (capturedMonitorPid_ != 0 && foregroundPid == capturedMonitorPid_);
            if (!sameApplication) {
                observation.matchingFullscreen = false;
                return observation;
            }
        }
    }

    observation.matchingFullscreen = SnapshotMatchesCaptureTarget(focus, targetWindow, targetMonitor);
    if (observation.matchingFullscreen && focus.foregroundRoot) {
        if (capturedMonitorWindow_ != focus.foregroundRoot) {
            DWORD newPid = 0;
            GetWindowThreadProcessId(focus.foregroundRoot, &newPid);
            LogInfo("[PrivacyBlackout] Locked monitor capture target: root=0x%p pid=%lu",
                    focus.foregroundRoot, static_cast<unsigned long>(newPid));
            capturedMonitorWindow_ = focus.foregroundRoot;
            capturedMonitorPid_ = newPid;
        }
    }
    return observation;
}

void ScreenGrabPrivacyRuntime::LogGateTransitions(const GateDecision& decision, const FocusObservation& observation,
                                                  HWND targetWindow, HMONITOR targetMonitor, const char* phase,
                                                  bool hasFreshFrame, int64_t freshFrameQpc) const {
    // Transition-only logging: each branch fires once per gate state change, so this
    // stays quiet even at full output rate.
    if (decision.enteredBlackout) {
        const char* reason = decision.focusReacquired     ? "awaiting-first-focus-verified-frame"
                             : observation.reliable       ? "no-matching-fullscreen-focus"
                             : observation.desktopPending ? "waiting-for-virtual-desktop-answer"
                                                          : "ambiguous-focus-or-target";
        LogInfo(
            "[PrivacyBlackout] Entered: phase=%s reason=%s target=%s; output remains opaque black and audio/PTS "
            "continue unchanged",
            phase, reason, targetWindow ? "window" : (targetMonitor ? "monitor" : "unresolved"));
    }
    if (decision.focusReacquired) {
        LogInfo(
            "[PrivacyBlackout] Matching fullscreen focus acquired during %s; frames with sourceQpc >= %lld may "
            "reveal pixels",
            phase, static_cast<long long>(gate_.SafeFrameThresholdQpc()));
    }
    if (decision.exitedBlackout) {
        LogInfo(
            "[PrivacyBlackout] Exited on a post-focus source frame: phase=%s hasFreshFrame=%d sourceQpc=%lld "
            "thresholdQpc=%lld (audio/PTS unchanged)",
            phase, hasFreshFrame ? 1 : 0, static_cast<long long>(freshFrameQpc),
            static_cast<long long>(gate_.SafeFrameThresholdQpc()));
    }
}

GateDecision ScreenGrabPrivacyRuntime::ObserveWarmup(bool activeScreenGrab, HWND targetWindow, HMONITOR targetMonitor,
                                                     bool stableCaptureTarget, const FullscreenFocusSnapshot& focus) {
    if (!gate_.IsEnabled()) {
        return {};
    }

    const FocusObservation observation =
        SampleFocusObservation(targetWindow, targetMonitor, stableCaptureTarget, focus);
    const GateDecision decision = gate_.Observe(activeScreenGrab, observation.reliable, observation.matchingFullscreen,
                                                observation.observationQpc);
    LogGateTransitions(decision, observation, targetWindow, targetMonitor, "warmup", false, 0);
    return decision;
}

GateDecision ScreenGrabPrivacyRuntime::Evaluate(bool activeScreenGrab, HWND targetWindow, HMONITOR targetMonitor,
                                                bool stableCaptureTarget, const FullscreenFocusSnapshot& focus,
                                                bool hasFreshFrame, int64_t freshFrameQpc) {
    if (!gate_.IsEnabled()) {
        return {};
    }

    const FocusObservation observation =
        SampleFocusObservation(targetWindow, targetMonitor, stableCaptureTarget, focus);
    const GateDecision decision =
        gate_.Evaluate(activeScreenGrab, observation.reliable, observation.matchingFullscreen,
                       observation.observationQpc, hasFreshFrame, freshFrameQpc);
    LogGateTransitions(decision, observation, targetWindow, targetMonitor, "live", hasFreshFrame, freshFrameQpc);
    return decision;
}

ce::media::FrameSubmissionResultV1 ScreenGrabPrivacyRuntime::SubmitBlack(ID3D11Texture2D* referenceTexture, bool isHdr, int64_t mediaTimestampQpc,
                                           int64_t scheduledQpc, int64_t timelineElapsedUs,
                                           bool useExplicitCfrTimeline) {
    const uint64_t previousBlackGeneration = blackTexture_.Generation();
    if (!blackTexture_.Prepare(referenceTexture)) {
        LogError("[PrivacyBlackout] GPU opaque-black texture preparation failed");
        ResetMediaRepeatCache();
        return ce::media::UnacceptedSubmission(false);
    }
    if (previousBlackGeneration != 0 && previousBlackGeneration != blackTexture_.Generation()) {
        gate_.ResetTarget();
        repeatCacheIsBlack_ = false;
        ResetMediaRepeatCache();
    }

    const ce::cursor::CaptureState hiddenCursor;
    auto result = ce::media::submission::Black(
        {blackTexture_.Get(), blackTexture_.Width(), blackTexture_.Height(), isHdr},
        mediaTimestampQpc, timelineElapsedUs, &hiddenCursor);
    if (!result.Accepted() && repeatCacheIsBlack_ && gate_.LastOutputWasBlack() &&
        ce::mediaengine_api::MediaEngine_CanRepeatLastFrame &&
        ce::mediaengine_api::MediaEngine_CanRepeatLastFrame(MediaState().engine)) {
        result = ce::media::submission::Repeat(scheduledQpc, useExplicitCfrTimeline ? timelineElapsedUs : -1,
                                               &hiddenCursor);
    }
    if (!result.Accepted()) {
        LogError("[PrivacyBlackout] GPU opaque-black frame encode failed");
        ResetMediaRepeatCache();
        return ce::media::UnacceptedSubmission(false);
    }

    gate_.CommitOutput(true);
    repeatCacheIsBlack_ = true;
    return result;
}

void ScreenGrabPrivacyRuntime::CommitRealOutput() {
    gate_.CommitOutput(false);
    repeatCacheIsBlack_ = false;
}

void ScreenGrabPrivacyRuntime::CommitRepeatOutput() {
    gate_.CommitOutput(repeatCacheIsBlack_);
}

void ScreenGrabPrivacyRuntime::LogSummary(int64_t qpcFrequency) const {
    if (!gate_.IsEnabled()) {
        return;
    }
    const int64_t resumeWaitMaxUs =
        qpcFrequency > 0 ? static_cast<int64_t>(gate_.ResumeWaitMaxQpc() * 1000000ull /
                                               static_cast<uint64_t>(qpcFrequency))
                         : 0;
    // A slow answer costs the recording no frame any more, but shows how starved the PC was.
    const VirtualDesktopWatch::Stats desktop =
        desktopWatch_ ? desktopWatch_->Snapshot() : VirtualDesktopWatch::Stats{};
    LogInfo(
        "[PrivacyBlackout SUMMARY] entries=%llu blackFrames=%llu ambiguousObservations=%llu resumeWaitMaxUs=%lld "
        "finalOutputBlack=%d waitingForSafeFrame=%d desktopAnswers=%llu slowDesktopAnswers=%llu "
        "longestDesktopAnswerUs=%u",
        static_cast<unsigned long long>(gate_.BlackoutEntries()),
        static_cast<unsigned long long>(gate_.BlackFrames()),
        static_cast<unsigned long long>(gate_.AmbiguousObservations()), static_cast<long long>(resumeWaitMaxUs),
        gate_.LastOutputWasBlack() ? 1 : 0, gate_.IsWaitingForSafeFrame() ? 1 : 0,
        static_cast<unsigned long long>(desktop.answers), static_cast<unsigned long long>(desktop.slowAnswers),
        desktop.longestUs);
}

void ScreenGrabPrivacyRuntime::ResetMediaRepeatCache() {
    if (ce::mediaengine_api::MediaEngine_ResetRepeatFrameCache) {
        ce::mediaengine_api::MediaEngine_ResetRepeatFrameCache(MediaState().engine);
    }
    repeatCacheIsBlack_ = false;
}

}  // namespace ce::screen_grab_privacy

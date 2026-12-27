#include "media_main_internal.h"

#include "source_window.h"

HandoverTarget::Desktop HandoverTarget::Desktop::Windows() {
    return {ScreenCaptureWindowOfSource, [](HWND window) { return MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST); },
            [](HWND window) { return IsWindow(window) != FALSE; }};
}

// The screen capture that stands by for a game while nothing of the recording is written yet (inject_handover.h): it
// takes over from a hook that delivers nothing, and from one whose first frames have colours nobody knows.

// Auto mode prefers inject for known-compatible games, but a hook connection is not proof that frames will arrive. Keep
// a fully initialized screen-grab target for the SAME game/window/monitor as a startup fallback. The generic
// primary-monitor standby is not sufficient on multi-monitor systems.
MediaProcessSession::InjectFallback MediaProcessSession::armInjectFallback(const SourcePresentation& source,
                                                                           bool recordingStarts) {
    const uint32_t sourcePid = source.source.pid;
    HWND fallbackWindow = ScreenCaptureWindowOfSource(source);
    if (!fallbackWindow && recordingStarts) {
        const ForegroundWgcWindowCandidate candidate = GetForegroundWgcWindowCandidate();
        // A foreground window is a valid fallback only when it belongs
        // to the requested source process (or no source PID is known).
        // Otherwise a transiently missing game window could silently
        // redirect an auto recording to an unrelated foreground app.
        if (candidate.usable && (sourcePid == 0 || candidate.pid == sourcePid)) {
            fallbackWindow = candidate.hwnd;
        }
    }
    if (!fallbackWindow) {
        if (recordingStarts) {
            LogWarn(
                "[Media] Auto inject fallback could not resolve a window/monitor for source PID %lu; "
                "leaving fallback unarmed instead of capturing an unrelated primary monitor",
                static_cast<unsigned long>(sourcePid));
        }
        return InjectFallback::kNoWindowYet;
    }

    const HMONITOR fallbackMonitor = MonitorFromWindow(fallbackWindow, MONITOR_DEFAULTTONEAREST);
    injectFallbackTarget = {source.source, fallbackWindow, fallbackMonitor};
    const bool prefersMonitor = IsWindowFullscreenLike(fallbackWindow) && config.autoFullscreenPrefersDxgiDup;
    bool fallbackReady =
        prefersMonitor && primeDxgiDupForWindowMonitor(fallbackWindow, config.captureMonitor, "inject startup fallback");
    if (!fallbackReady && prefersMonitor && monitorSelectorIsExplicit(config.captureMonitor)) {
        LogError(
            "[CaptureTarget] explicit monitor startup fallback is unavailable; leaving inject fallback "
            "unarmed instead of selecting another display or window");
        return InjectFallback::kUnavailable;
    }
    if (!fallbackReady) {
        fallbackReady = primeWgcWindowTarget(fallbackWindow, false, false);
    }
    if (!fallbackReady && fallbackMonitor && WGCCapture::IsSupported()) {
        fallbackReady = primeConfiguredMonitorTarget(fallbackWindow, fallbackMonitor, config.captureMonitor,
                                                       "inject startup monitor fallback");
    }
    LogInfo("[Media] Inject startup fallback %s (pid=%lu hwnd=0x%p hmon=0x%p)", fallbackReady ? "ready" : "unavailable",
            static_cast<unsigned long>(sourcePid), fallbackWindow, fallbackMonitor);
    return fallbackReady ? InjectFallback::kReady : InjectFallback::kUnavailable;
}

// The loop's turn while an inject recording runs.
void MediaProcessSession::followInjectHandover() {
    using ce::capture_handoff::Phase;
    MediaSessionState& media = MediaState();
    InjectHandover& handover = media.injectHandover;
    const uint64_t now = GetTickCount64();
    const auto keepInject = [&handover] {
        if (handover.Holds()) {
            LogWarn("[Media] The screen capture cannot take over; the game's frames are recorded with the colours "
                    "their format suggests");
        }
        handover.StopWaiting();
    };

    if (handover.Holds() && injectHeldSinceTick == 0)
        injectHeldSinceTick = now;
    const uint64_t heldMs = injectHeldSinceTick != 0 ? now - injectHeldSinceTick : 0;
    const bool looks = now - injectFallbackLookTick >= 100;
    // The capture that stands by, or has started to, would show something else than the game: it is prepared anew.
    const auto fallbackIsOfTheGame = [&] {
        const SourcePresentation source = media.pSharedMem->ReadSourcePresentation();
        if (injectFallbackTarget.IsCurrent(source, HandoverTarget::Desktop::Windows()))
            return true;
        LogInfo("[Media] The screen capture that stands by is not of the game any more (was pid=%u hwnd=0x%p, now pid=%u "
                "hwnd=0x%X)",
                injectFallbackTarget.source.pid, injectFallbackTarget.window, source.source.pid, source.window);
        media.autoWgcFallbackArmed.store(false, std::memory_order_release);
        injectFallbackLookTick = 0;
        return false;
    };

    if (autoWgcHandoff.GetPhase() == Phase::kIdle && handover.Waits() && looks) {
        injectFallbackLookTick = now;
        // Another game has taken the place, or this one had no window when the recording began.
        if (!media.autoWgcFallbackArmed.load(std::memory_order_acquire) || !fallbackIsOfTheGame()) {
            const InjectFallback fallback = armInjectFallback(media.pSharedMem->ReadSourcePresentation(), false);
            SetPreferredScreenGrab(false);
            if (fallback == InjectFallback::kReady) {
                media.autoWgcFallbackArmed.store(true, std::memory_order_release);
                media.injectModeStartTime = GetTickCount();  // a game that has just opened its window gets its time
            } else if (fallback == InjectFallback::kUnavailable || heldMs >= kAutoWgcHandoffReadyTimeoutMs) {
                keepInject();
            }
        }
    }

    if (autoWgcHandoff.GetPhase() == Phase::kStarting) {
        const auto stopStandby = [&] {
            StopWgcCapturePipeline();
            keepInject();
        };
        bool wgcReady = false;
        bool wgcFailed = true;
        bool needsReset = false;
        uint32_t observedFrames = 0;
        if (auto capture = media.wgcCap.Read()) {
            observedFrames = capture->GetCallbackFrameCount();
            needsReset = capture->NeedsReset();
            wgcFailed = !capture->IsCapturing() || needsReset;
            wgcReady = !wgcFailed && (config.video.useVFR ? HasStandbyWgcHandoffFrame()
                                                          : observedFrames > autoWgcHandoffBaselineFrames);
        }

        if (!handover.GameDelivers() && (looks || wgcReady || wgcFailed || now >= autoWgcHandoffDeadlineTick) &&
            !fallbackIsOfTheGame()) {
            StopWgcCapturePipeline();
            media.retainStandbyWgcFrameForHandoff.store(false, std::memory_order_release);
            ClearStandbyWgcHandoffFrame();
            autoWgcHandoff.Reset();
            if (heldMs >= kHoldInjectFramesAtMostMs)
                keepInject();
            return;
        }
        if (looks)
            injectFallbackLookTick = now;

        // No other game may attach between the look and the claim. The claim fails when the game's first frame was
        // earlier.
        const SourceClaim& game = injectFallbackTarget.source;
        const auto keepTarget = [&] {
            if (!game || media.replayBuffer.load(std::memory_order_acquire))
                return media.pSharedMem->GetSource() == game;
            return media.pSharedMem->HoldSource(game);
        };
        if (wgcReady && keepTarget() && handover.ClaimForScreen()) {
            const auto transition = autoWgcHandoff.OnWgcFirstFrame();
            if (transition.action == ce::capture_handoff::Action::kCommitWgcStopInject) {
                // Every cached/queued frame of the game is invalid from the claim on,
                // before the encoder observes the new active path. The CFR/audio clock
                // itself is not restarted.
                // Keep the standby capture's publication epoch. Its
                // proven first frame already carries that identity;
                // advancing here would discard the proof, clear the
                // inject repeat cache, and create a handoff hole
                // before any replacement-epoch frame exists.
                media.retainStandbyWgcFrameForHandoff.store(false, std::memory_order_release);
                QueuedFrame retainedVfrFrame;
                const bool hasRetainedVfrFrame = config.video.useVFR && TakeStandbyWgcHandoffFrame(retainedVfrFrame);
                SetActiveScreenGrab(true);
                SetInjectVideoCaptureRequestedState(false, "auto inject-to-WGC handoff committed");
                if (hasRetainedVfrFrame) {
                    SubmitWgcQueuedFrame(std::move(retainedVfrFrame));
                }
                StopInjectCapturePipeline();
                LogInfo(
                    "[Media] Active recording path switched to WGC after first-frame proof "
                    "(inputFrames=%u); inject stopped only after the replacement was delivering",
                    observedFrames);
            }
        } else if (handover.GameDelivers()) {
            const auto transition = autoWgcHandoff.OnInjectFrame();
            if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                StopWgcCapturePipeline();
                LogInfo(
                    "[Media] Inject delivered while WGC fallback was warming; WGC standby stopped and "
                    "inject remains authoritative");
            }
        } else if (wgcFailed) {
            // A corrected display mode needs a new frame pool. A still desktop also needs a fresh first
            // frame after a held one. Keep the same target, display wait and handover deadline.
            if (needsReset && now < autoWgcHandoffDeadlineTick) {
                StopWgcCapturePipeline();
                media.retainStandbyWgcFrameForHandoff.store(config.video.useVFR, std::memory_order_release);
                if (StartWgcRecordingCapture(config, WgcStart::Restart)) {
                    LogInfo("[Media] Recreated standby screen capture before its first usable frame");
                    return;
                }
            }
            const auto transition = autoWgcHandoff.OnWgcFailure();
            if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                stopStandby();
                LogWarn("[Media] WGC fallback stopped before first-frame proof; inject capture remains active");
            }
        } else if (now >= autoWgcHandoffDeadlineTick) {
            const auto transition = autoWgcHandoff.OnWgcReadinessTimeout();
            if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                stopStandby();
                LogWarn("[Media] WGC fallback produced no frame within %llums; inject capture remains active",
                        static_cast<unsigned long long>(kAutoWgcHandoffReadyTimeoutMs));
            }
        }
    }

    if (autoWgcHandoff.GetPhase() != Phase::kIdle || !handover.Waits() ||
        !media.autoWgcFallbackArmed.load(std::memory_order_acquire)) {
        return;
    }
    if (!isAutoCaptureConfig() || !media.wgcCap) {
        keepInject();
        return;
    }
    const DWORD elapsed = GetTickCount() - media.injectModeStartTime;
    const bool heldForColors = handover.Holds();
    if (!heldForColors && !ce::capture_policy::ShouldTriggerAutoWgcFallback(false, true, true, true, elapsed,
                                                                            media.pSharedMem->GetSourcePid())) {
        return;
    }
    if (!fallbackIsOfTheGame())
        return;
    LogInfo("[Media] %s after %lums - starting WGC standby handoff",
            heldForColors ? "Colours of the inject frames unknown" : "No frames from inject mode", elapsed);

    const auto transition = autoWgcHandoff.Begin();
    media.autoWgcFallbackArmed.store(false, std::memory_order_release);
    ClearStandbyWgcHandoffFrame();
    media.retainStandbyWgcFrameForHandoff.store(config.video.useVFR, std::memory_order_release);
    if (transition.action == ce::capture_handoff::Action::kStartWgcKeepInject && StartWgcRecordingCapture(config)) {
        autoWgcHandoffBaselineFrames = 0;
        autoWgcHandoffDeadlineTick = GetTickCount64() + kAutoWgcHandoffReadyTimeoutMs;
        LogInfo(
            "[Media] WGC fallback session started; inject remains active pending first-frame "
            "proof (timeout=%llums)",
            static_cast<unsigned long long>(kAutoWgcHandoffReadyTimeoutMs));
    } else {
        media.retainStandbyWgcFrameForHandoff.store(false, std::memory_order_release);
        ClearStandbyWgcHandoffFrame();
        autoWgcHandoff.OnWgcFailure();
        keepInject();
        LogWarn("[Media] WGC fallback failed to start; inject capture remains active");
    }
    media.injectModeStartTime = 0;
}

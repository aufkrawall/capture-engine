#include "media_main_internal.h"

#include "common/logging/log_meter.h"

void MediaProcessSession::Loop() {
    while (MediaState().running) {
        // WGC window detection must run BEFORE resolution polling/texture creation.
        // By scanning first, the preferred capture mode is set correctly and WGC games,
        // which never import encoder textures, get no texture set or export device.
        if (mediaEngineReady && MediaState().pSharedMem && isAutoCaptureConfig() && !config.wgcWindowTitles.empty() &&
            !IsPreferredScreenGrab() && !MediaState().recording) {
            DWORD now = GetTickCount();
            if (now - lastEarlyWgcScan > 500) {
                lastEarlyWgcScan = now;
                HWND matchedWindow = FindMatchingWgcWindow(config.wgcWindowTitles);
                if (matchedWindow) {
                    uint32_t sourcePid = MediaState().pSharedMem->GetSourcePid();
                    if (!markInjectPreferredTarget(matchedWindow, sourcePid, "Early WGC scan")) {
                        if (!primeWgcWindowTarget(matchedWindow, false, false)) {
                            LogWarn("[Media] Early WGC window scan matched 0x%p but window init failed", matchedWindow);
                        }
                    }
                }
            }
        }

        // Poll for resolution availability and create encoder textures early when requested by producer.
        // The Vulkan layer sets resolution and requests encoder KMT textures when DXVK is detected.
        // Skip when using screengrab (WGC) - the encoder should use the shared device.
        if (MediaState().recording && MediaState().pSharedMem && !IsPreferredScreenGrab() &&
            MediaState().pSharedMem->runtimeState.HasRuntimeFlag(kCaptureRuntimeFlagEncoderKmtRequested) &&
            !MediaState().pSharedMem->encoderTextures.kmtReady.load(std::memory_order_acquire)) {
            uint32_t w = MediaState().pSharedMem->GetWidth();
            uint32_t h = MediaState().pSharedMem->GetHeight();
            uint32_t f = MediaState().pSharedMem->GetFormat();
            if (w > 0 && h > 0) {
                // Device work only (no codec lock), retried every pass until the textures exist:
                // one line per distinct request and outcome.
                const bool created = ce::mediaengine_api::MediaEngine_CreateSharedCaptureTextures(
                    MediaState().engine, w, h, f, MediaState().pSharedMem);
                static ce::log_meter::ChangeGate textureRequestGate;
                if (const auto verdict = textureRequestGate.Observe(ce::log_meter::FieldKey(w, h, f, created)))
                    LogInfo("[Media] Encoder KMT textures %ux%u fmt=%u %s (main loop, repeats suppressed=%llu)", w, h,
                            f, created ? "created" : "not created",
                            static_cast<unsigned long long>(verdict.suppressed));
            }
        }

        ProcessCommand cmd;
        char cmdPayload[256] = {};
        if (channel->PollCommand(cmd, cmdPayload, sizeof(cmdPayload))) {
            switch (cmd) {
                case ProcessCommand::Shutdown:
                    LogInfo("[Media] Shutdown command received");
                    MediaState().running = false;
                    channel->SendResponse(ProcessResponse::Ack);
                    break;
                case ProcessCommand::StartRecording: {
                    MediaState().audioOnly = (strcmp(cmdPayload, "audio_only") == 0);
                    MediaState().replayBuffer.store(strcmp(cmdPayload, "replay_buffer") == 0,
                                                    std::memory_order_release);
                    if (MediaState().replayBuffer.load(std::memory_order_acquire))
                        MediaState().audioOnly = false;  // replay buffering needs the video pipeline
                    selectSessionOutput(false);  // a stream start arrives only with the shared-memory intent
                    if (!ensureMediaEngineReady()) {
                        LogError("[Media] Failed to reinitialize MediaEngine for recording start");
                        PublishRecordingStartFailure(RecordingFailureCode::RecordingStartFailed,
                                                     "MediaEngine reinitialization");
                        MediaState().audioOnly = false;
                        channel->SendResponse(ProcessResponse::Error, "recording_start_failed");
                        break;
                    }
                    prepareCaptureForRecordingStart();
                    PublishMediaScreenGrabTarget(activeConfigSourcePid, d3dDevice,
                                                 !MediaState().audioOnly && IsPreferredScreenGrab(), "recording start");
                    if (ce::mediaengine_api::MediaEngine_SetReplayBuffer) {
                        ce::mediaengine_api::MediaEngine_SetReplayBuffer(
                            MediaState().engine, MediaState().replayBuffer.load(std::memory_order_acquire));
                    }
                    const bool started = StartRecording(config);
                    if (!started)
                        PublishMediaScreenGrabTarget(0, nullptr, false, "recording start failure");
                    MediaState().audioOnly = false;  // Reset after StartRecording consumed it
                    channel->SendResponse(started ? ProcessResponse::RecordingStarted : ProcessResponse::Error,
                                     started ? nullptr : "recording_start_failed");
                    break;
                }
                case ProcessCommand::StopRecording:
                    // A direct stop owns all hook-facing state. Do this even if
                    // startup had not yet reached g_Recording, and consume any
                    // older shared-memory command before this process exits.
                    if (MediaState().pSharedMem) {
                        StoreRelease(MediaState().pSharedMem->runtimeState.cmdStartRecording, false);
                        StoreRelease(MediaState().pSharedMem->runtimeState.cmdStopRecording, false);
                    }
                    ReleaseSharedLiveRecordingState("authenticated stop request");
                    // Once the ack is out the controller may start the next recording on the same shared
                    // memory, so this session's finalization must not touch it any more.
                    DetachFromSharedLiveState("authenticated stop request");
                    // Accept the authenticated request before potentially lengthy
                    // encoder/mux finalization. The controller may then release its
                    // endpoint while this disposable media process finishes and exits.
                    if (!channel->SendResponse(ProcessResponse::Ack))
                        LogWarn("[Media] Failed to acknowledge graceful recording stop; finalizing anyway");
                    StopRecording();
                    // StopRecording() returns immediately when startup never reached a live
                    // recording. That case still owes both overlays a terminal state, otherwise
                    // "Finalizing recording..." sits there until its 60 s expiry.
                    CompleteAbortedRecordingStart("authenticated stop request");
                    releaseIdleWgcResources();
                    // Exit after recording stops to free GPU VRAM.
                    // Controller respawns on next recording via EnsureMediaProcessReady.
                    LogInfo("[Media] Recording finished, exiting to release GPU resources");
                    MediaState().running = false;
                    break;
                case ProcessCommand::Ping:
                    channel->SendResponse(ProcessResponse::Pong);
                    break;
                case ProcessCommand::SaveReplay:
                    // The clip is remuxed asynchronously by the media engine; the ack only reports that the
                    // snapshot was accepted, and the result arrives through the runtime state.
                    if (!MediaState().recording || !MediaState().replayBuffer.load(std::memory_order_acquire)) {
                        LogWarn("[ReplayBuffer] Clip save refused: no replay buffer session is active");
                        // The IPC error alone is invisible to the player, so tell the overlay why nothing was
                        // saved - unless a recording notice is live or pending (a "Finalizing recording..." or a
                        // completion still waiting to be shown), which this advisory must never overwrite.
                        if (auto publication = MediaState().pSharedMem.Publish(); publication) {
                            auto& state = publication->runtimeState;
                            const uint32_t activeType = state.notificationType.load(std::memory_order_acquire);
                            const bool notificationPending =
                                activeType != static_cast<uint32_t>(OverlayNotificationType::None) &&
                                state.notificationExpiry.load(std::memory_order_acquire) > GetTickCount64();
                            const bool recordingActive =
                                MediaState().recording || state.isRecording.load(std::memory_order_acquire) ||
                                state.captureRequested.load(std::memory_order_acquire) ||
                                state.GetRecordingStartIntent() != RecordingStartIntent::Idle;
                            if (notificationPending || recordingActive) {
                                LogInfo("[ReplayBuffer] Inactive-save notice suppressed: a recording notice is active");
                            } else {
                                state.notificationType.store(
                                    static_cast<uint32_t>(OverlayNotificationType::ReplayBufferInactive),
                                    std::memory_order_release);
                                state.notificationExpiry.store(GetTickCount64() + 4000ULL, std::memory_order_release);
                            }
                        }
                        channel->SendResponse(ProcessResponse::Error, "replay_not_active");
                        break;
                    }
                    if (!ce::mediaengine_api::MediaEngine_SaveReplay ||
                        !ce::mediaengine_api::MediaEngine_SaveReplay(MediaState().engine)) {
                        LogWarn("[ReplayBuffer] Clip save rejected (buffer empty or a clip is still being saved)");
                        channel->SendResponse(ProcessResponse::Error, "replay_save_rejected");
                        break;
                    }
                    LogInfo("[ReplayBuffer] Clip save accepted");
                    channel->SendResponse(ProcessResponse::Ack);
                    break;
                case ProcessCommand::ReloadConfig: {
                    // Acknowledge before the work. Nothing in the controller
                    // depends on the media process having finished the reload,
                    // while an idle reload re-creates encoders (seconds for some
                    // hardware encoders) - far beyond the 1 s ack window.
                    channel->SendResponse(ProcessResponse::Ack);
                    refreshActiveConfig(true);
                    break;
                }
                default:
                    channel->SendResponse(ProcessResponse::Ack);
                    break;
            }
        }
        // A stop or shutdown ends the role here. Its host may drop the channel as soon as it has the ack (a thread host
        // does at once), which is no disconnect to report.
        if (!MediaState().running)
            break;
        if (channel->HasFatalDisconnect()) {
            LogWarn("[Media] Controller IPC disconnected; stopping for a clean respawn");
            // The respawned session owns the shared memory from now on. Release the hook-facing state first, as the
            // authenticated stop does: a detached session's resets stay private and would leave them set.
            if (MediaState().recording)
                ReleaseSharedLiveRecordingState("controller disconnected");
            DetachFromSharedLiveState("controller disconnected");
            if (MediaState().recording)
                StopRecording();
            MediaState().running = false;
            break;
        }

        if (MediaState().privacyFailClosedStopRequested.exchange(false, std::memory_order_acq_rel) && MediaState().recording) {
            LogError("[PrivacyBlackout] Owner thread is stopping the recording after a fail-closed video error");
            StopRecording();
        }

        if (MediaState().pSharedMem) {
            if (MediaState().wgcCap && MediaState().recording && IsActiveScreenGrab() && MediaState().wgcCap->NeedsReset()) {
                HWND currentWindow = NULL;
                HMONITOR currentMonitor = NULL;
                MediaState().wgcCap->GetTargetIdentity(&currentWindow, &currentMonitor);
                const std::string resetReason = MediaState().wgcCap->ConsumeResetReason();
                queueWgcRetarget(currentWindow, currentMonitor, currentWindow == NULL,
                                 resetReason.empty() ? "runtime reset requested" : resetReason.c_str());
            }

            if (MediaState().wgcCap && MediaState().recording && IsActiveScreenGrab() && MediaState().wgcCap->IsWindowTarget() &&
                !MediaState().wgcCap->IsTargetWindowValid()) {
                HWND currentWindow = NULL;
                HMONITOR currentMonitor = NULL;
                MediaState().wgcCap->GetTargetIdentity(&currentWindow, &currentMonitor);
                queueWgcRetarget(NULL, currentMonitor, true, "target window invalid during recording");
            }

            if (pendingWgcRetarget.active && MediaState().recording && IsActiveScreenGrab()) {
                applyPendingWgcRetarget();
            }

            if (LoadAcquire(MediaState().pSharedMem->runtimeState.cmdStartRecording)) {
                StoreRelease(MediaState().pSharedMem->runtimeState.cmdStartRecording, false);
                if (!MediaState().recording) {
                    // Check audioOnly flag from shared memory (set by controller for audio-only via inject)
                    MediaState().audioOnly = LoadAcquire(MediaState().pSharedMem->runtimeState.audioOnly);
                    // Always clear after consuming to prevent stale carry-over
                    StoreRelease(MediaState().pSharedMem->runtimeState.audioOnly, false);
                    // The controller publishes the replay-buffer and the stream intent next to the start command.
                    const RecordingStartIntent startIntent =
                        MediaState().pSharedMem->runtimeState.GetRecordingStartIntent();
                    MediaState().replayBuffer.store(startIntent == RecordingStartIntent::ReplayBuffer,
                                                    std::memory_order_release);
                    if (startIntent == RecordingStartIntent::ReplayBuffer ||
                        startIntent == RecordingStartIntent::Streaming)
                        MediaState().audioOnly = false;  // both need the video pipeline
                    selectSessionOutput(startIntent == RecordingStartIntent::Streaming);
                    if (!ensureMediaEngineReady()) {
                        LogError("[Media] Failed to reinitialize MediaEngine for shared-memory recording start");
                        PublishRecordingStartFailure(RecordingFailureCode::RecordingStartFailed,
                                                     "shared-memory MediaEngine reinitialization");
                    } else {
                        prepareCaptureForRecordingStart();
                        PublishMediaScreenGrabTarget(activeConfigSourcePid, d3dDevice,
                                                     !MediaState().audioOnly && IsPreferredScreenGrab(),
                                                     "shared-memory recording start");
                        if (ce::mediaengine_api::MediaEngine_SetReplayBuffer) {
                            ce::mediaengine_api::MediaEngine_SetReplayBuffer(
                                MediaState().engine, MediaState().replayBuffer.load(std::memory_order_acquire));
                        }
                        const bool started = StartRecording(config);
                        if (!started)
                            PublishMediaScreenGrabTarget(0, nullptr, false, "shared-memory start failure");
                        MediaState().audioOnly = false;
                        if (started) {
                            MediaState().pSharedMem->runtimeState.ackRecordingStarted.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            if (LoadAcquire(MediaState().pSharedMem->runtimeState.cmdStopRecording)) {
                StoreRelease(MediaState().pSharedMem->runtimeState.cmdStopRecording, false);
                if (MediaState().recording) {
                    // The controller may start the next recording while this one finalizes: once it has given up
                    // this request (an inject-forwarded stop) or will on the media's notice (a stop the media
                    // requested itself, ce::media_end), the finalization must not write the shared layout any more.
                    ReleaseSharedLiveRecordingState("shared-memory stop request");
                    DetachFromSharedLiveState("shared-memory stop request");
                    StopRecording();
                    releaseIdleWgcResources();
                    MediaState().pSharedMem->runtimeState.ackRecordingStopped.store(true, std::memory_order_release);
                } else {
                    // Same ownership the authenticated stop takes: clear the hook-facing state
                    // this process never got to own, then finalize the aborted start so the
                    // overlays leave "Finalizing recording...".
                    MediaState().pSharedMem->runtimeState.SetRecordingStartIntent(RecordingStartIntent::Idle);
                    SetInjectVideoCaptureRequestedState(false, "shared-memory stop request");
                    SetCaptureRequestedState(false);
                    SetRecordingVisibleState(false);
                    PublishMediaScreenGrabTarget(0, nullptr, false, "shared-memory stop request");
                    CompleteAbortedRecordingStart("shared-memory stop request");
                }
                // Exit after recording stops to free GPU VRAM.
                LogInfo("[Media] Recording finished (shmem), exiting to release GPU resources");
                MediaState().running = false;
            }

            DWORD now = GetTickCount();
            if (!MediaState().recording && !isExplicitInjectConfig() && !isExplicitDxgiDupConfig() &&
                !config.wgcWindowTitles.empty() && (now - lastWindowScanTime > 1000)) {
                lastWindowScanTime = now;
                HWND foundWindow = FindMatchingWgcWindow(config.wgcWindowTitles);

                if (foundWindow) {
                    if (foundWindow != currentCapturedWindow) {
                        LogInfo(
                            "[Media] WGC Trigger: Found window (0x%p) matching config. "
                            "Switching capture...",
                            foundWindow);
                    }
                    if (markInjectPreferredTarget(foundWindow, MediaState().pSharedMem->GetSourcePid(), "WGC trigger")) {
                        continue;
                    }
                    if (!primeWgcWindowTarget(foundWindow, foundWindow != currentCapturedWindow, false)) {
                        LogWarn("[Media] WGC trigger window 0x%p failed to initialize; falling back to monitor target",
                                foundWindow);
                        if (!primeConfiguredMonitorTarget(foundWindow, NULL, config.captureMonitor,
                                                          "configured WGC trigger fallback")) {
                            LogWarn("[Media] WGC trigger ignored: D3D11 device unavailable");
                        }
                    }
                } else if (!foundWindow && currentCapturedWindow != NULL) {
                    if (!IsWindow(currentCapturedWindow)) {
                        LogInfo(
                            "[Media] Captured window 0x%p no longer valid. Reverting "
                            "to monitor/inject.",
                            currentCapturedWindow);
                        clearCurrentWgcTarget();
                        if (!primeConfiguredMonitorTarget(NULL, NULL, config.captureMonitor,
                                                          "invalid WGC window fallback")) {
                            setWgcPreferenceAfterFailure();
                        }
                    }
                }
            }

            uint32_t currentSourcePid = MediaState().pSharedMem->GetSourcePid();

            if (currentSourcePid != 0 && currentSourcePid != lastSourcePid) {
                lastSourcePid = currentSourcePid;
                std::string procName = refreshActiveConfig(false);
                if (procName.empty()) {
                    procName = GetProcessNameFromPID(currentSourcePid);
                }
                LogInfo("[Media] Hook connected: %s (PID: %u)", procName.c_str(), currentSourcePid);

                const bool injectWhitelisted = isInjectCaptureTarget(procName, activeConfigProcessPath);
                const bool forceWGC = !isExplicitInjectConfig() && !injectWhitelisted &&
                                      MatchesProcessEntries(config.overlayWhitelist, procName, activeConfigProcessPath);
                if (forceWGC) {
                    LogInfo("[Media] Overlay-only hook target %s connected; WGC capture remains selected",
                            procName.c_str());
                    if (MediaState().recording && !IsActiveScreenGrab()) {
                        LogInfo(
                            "[Media] Current recording stays on inject; WGC remains armed "
                            "only as a startup fallback");
                    }
                }

                if (MediaState().recording && !IsActiveScreenGrab() && injectWhitelisted &&
                    MediaState().injectDeliveredFirstFrame.load(std::memory_order_acquire) &&
                    MediaState().autoWgcFallbackArmed.exchange(false, std::memory_order_acq_rel)) {
                    LogInfo("[Media] Inject delivery confirmed for %s; disarming WGC startup fallback",
                            procName.c_str());
                }

                if (!MediaState().recording && forceWGC) {
                    HWND matchedWindow = (config.wgcWindowTitles.empty() || isExplicitDxgiDupConfig())
                                             ? NULL
                                             : FindMatchingWgcWindow(config.wgcWindowTitles);
                    if (matchedWindow) {
                        if (primeWgcWindowTarget(matchedWindow, false, false)) {
                            continue;
                        }
                        LogWarn(
                            "[Media] WGC configured window target 0x%p failed during pre-record scan; "
                            "continuing fallback selection",
                            matchedWindow);
                    }

                    if (!ensureWgcDevice()) {
                        LogWarn("[Media] Overlay whitelist requested WGC but D3D11 device unavailable");
                        setWgcPreferenceAfterFailure();
                        discardCurrentWgcTarget("connected overlay capture device unavailable");

                    } else {
                        SetPreferredScreenGrab(true);

                        HWND hGameWindow = GetMainWindowForProcess(currentSourcePid);
                        if (isExplicitDxgiDupConfig()) {
                            if (!primeConfiguredMonitorTarget(hGameWindow, NULL, config.captureMonitor,
                                                              "connected overlay DXGI target")) {
                                LogError("[Media] Failed to initialize selected DXGI monitor target");
                                setWgcPreferenceAfterFailure();
                                discardCurrentWgcTarget("connected overlay DXGI monitor unavailable");
                            }
                            continue;
                        }
                        if (hGameWindow) {
                            LogInfo(
                                "[Media] Overlay-only target: found main window 0x%p. "
                                "Switching WGC to window mode.",
                                hGameWindow);

                            if (primeWgcWindowTarget(hGameWindow, false, false)) {
                                LogInfo("[Media] WGC window target primed for PID %u", currentSourcePid);
                            } else if (primeConfiguredMonitorTarget(hGameWindow, NULL, config.captureMonitor,
                                                                    "connected overlay monitor fallback")) {
                                LogWarn("[Media] Failed to init WGC for window - falling back to monitor capture");
                            } else {
                                LogError("[Media] Failed to init WGC for window or monitor");
                                setWgcPreferenceAfterFailure();
                            }
                        } else {
                            LogInfo(
                                "[Media] Whitelist: No main window found for PID %u. Using "
                                "Monitor Capture.",
                                currentSourcePid);
                            if (!primeConfiguredMonitorTarget(NULL, NULL, config.captureMonitor,
                                                              "connected overlay target without window")) {
                                setWgcPreferenceAfterFailure();
                            }
                        }
                    }

                } else if (!MediaState().recording && injectWhitelisted) {
                    SetPreferredScreenGrab(false);
                    clearCurrentWgcTarget();
                    LogInfo("[Media] Injection whitelist matched %s; using inject capture", procName.c_str());
                } else if (!MediaState().recording && isAutoCaptureConfig()) {
                    HWND hGameWindow = GetMainWindowForProcess(currentSourcePid);
                    const bool monitorRouteRequested =
                        hGameWindow && ce::capture_policy::ShouldPreferDxgiDuplicationForFullscreenAutoTarget(
                                           isAutoCaptureConfig(), isExplicitInjectConfig(), injectWhitelisted,
                                           IsWindowFullscreenLike(hGameWindow), config.autoFullscreenPrefersDxgiDup);
                    bool monitorRouteSelected = false;
                    if (monitorRouteRequested) {
                        monitorRouteSelected = primeDxgiDupForWindowMonitor(
                            hGameWindow, config.captureMonitor, "unhooked connected source window");
                        if (!monitorRouteSelected && monitorSelectorIsExplicit(config.captureMonitor)) {
                            LogError(
                                "[CaptureTarget] explicit connected-source monitor target failed; refusing window "
                                "fallback");
                            SetPreferredScreenGrab(true);
                            discardCurrentWgcTarget("explicit connected monitor unavailable");
                            continue;
                        }
                    }
                    if (monitorRouteSelected) {
                        // Selected monitor-scope capture for the game's display.
                    } else if (hGameWindow && primeWgcWindowTarget(hGameWindow, false, false)) {
                        LogInfo("[Media] Auto mode: %s is not on the inject whitelist; WGC window capture selected",
                                procName.c_str());
                    } else if (primeConfiguredMonitorTarget(hGameWindow, NULL, config.captureMonitor,
                                                            "connected auto monitor fallback")) {
                        LogInfo("[Media] Auto mode: %s is not on the inject whitelist; WGC monitor capture selected",
                                procName.c_str());
                    } else {
                        setWgcPreferenceAfterFailure();
                        discardCurrentWgcTarget("connected auto monitor unavailable");
                        LogWarn("[Media] Auto mode: WGC target unavailable for %s; no inject capture fallback",
                                procName.c_str());
                    }
                } else if (!MediaState().recording && !isExplicitScreenGrabConfig()) {
                    SetPreferredScreenGrab(false);
                    LogInfo("[Media] Using Inject Mode (explicit/default)");
                }
            }
        }

        // Release preserved encoder textures once the hook signals it no longer uses them.
        // The Vulkan layer clears useEncoderTextures in CleanupCapture (vkDestroyDevice).
        if (!MediaState().recording && MediaState().pSharedMem &&
            ce::mediaengine_api::MediaEngine_ReleaseEncoderTextures) {
            bool curUseEncoderTextures = MediaState().pSharedMem->useEncoderTextures.load(std::memory_order_acquire);
            if (MediaState().lastUseEncoderTextures && !curUseEncoderTextures) {
                LogInfo("[Media] Game released encoder textures - freeing preserved D3D11/VRAM resources");
                ce::mediaengine_api::MediaEngine_ReleaseEncoderTextures(MediaState().engine);
            }
            MediaState().lastUseEncoderTextures = curUseEncoderTextures;
        }

        bool hasPendingInputs = false;

        if (MediaState().recording)
            WatchSourceDisplay(false);
        if (IsActiveScreenGrab() && MediaState().recording) {
            WatchCapturedHdrGame(false);
            if (recordingStartTime == 0) {
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                recordingStartTime = now.QuadPart;
            }

            if (MediaState().pSharedMem) {
                MediaState().pSharedMem->runtimeState.hostDroppedFrames.store(
                    static_cast<uint32_t>(MediaState().frameQueue.GetDroppedCount()), std::memory_order_relaxed);
            }
        } else if (!IsActiveScreenGrab() && MediaState().recording && MediaState().pSharedMem) {
            FrameRingBuffer& ring = MediaState().pSharedMem->frameRing;
            uint32_t wIdx = ring.writeIndex.load(std::memory_order_acquire);


            // Reset session state when a new recording starts
            if (MediaState().injectSessionReset.exchange(false, std::memory_order_acq_rel)) {
                MediaState().sessionInitialized = false;
                MediaState().localReadIdx = 0;
                MediaState().receivedFirstFrame = false;
                MediaState().injectModeStartTime = 0;
                MediaState().sharedTexturesCreated = false;
            }

            if (!MediaState().sessionInitialized) {
                MediaState().localReadIdx = wIdx;
                MediaState().receivedFirstFrame = false;
                MediaState().injectModeStartTime = 0;
                MediaState().sessionInitialized = true;
                LogInfo("[Media] Inject mode session initialized, MediaState().localReadIdx=%u, wIdx=%u", MediaState().localReadIdx, wIdx);
            }

            static DWORD lastPollLog = 0;
            if (GetTickCount() - lastPollLog > 1000) {
                LogInfo("[Media] Polling: MediaState().localReadIdx=%u, wIdx=%u", MediaState().localReadIdx, wIdx);
                lastPollLog = GetTickCount();
            }

            if (MediaState().injectModeStartTime == 0) {
                MediaState().injectModeStartTime = GetTickCount();
                MediaState().receivedFirstFrame = false;
            }

            if (!MediaState().receivedFirstFrame && MediaState().injectDeliveredFirstFrame.load(std::memory_order_acquire)) {
                MediaState().receivedFirstFrame = true;
                LogInfo("[Media] Inject delivery confirmed before monitor observed ring activity");
            }

            if (MediaState().injectHeldForColors.load(std::memory_order_acquire)) {
                if (autoWgcHandoff.IsTerminal() || !MediaState().wgcCap) {
                    MediaState().autoWgcFallbackArmed.store(false, std::memory_order_release);
                    MediaState().injectHeldForColors.store(false, std::memory_order_release);
                    LogWarn("[Media] The screen capture cannot take over; the game's frames are recorded with the "
                            "colours their format suggests");
                } else {
                    MediaState().receivedFirstFrame = false;  // frames arrive, but none is recorded
                }
            }

            if (autoWgcHandoff.GetPhase() == ce::capture_handoff::Phase::kStarting) {
                if (MediaState().receivedFirstFrame) {
                    const auto transition = autoWgcHandoff.OnInjectFrame();
                    if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                        StopWgcCapturePipeline();
                        MediaState().rejectInjectFrames.store(false, std::memory_order_release);
                        LogInfo(
                            "[Media] Inject delivered while WGC fallback was warming; WGC standby stopped and "
                            "inject remains authoritative");
                    }
                } else {
                    bool wgcReady = false;
                    bool wgcFailed = false;
                    uint32_t observedFrames = 0;
                    if (auto capture = MediaState().wgcCap.Read()) {
                        observedFrames = capture->GetCallbackFrameCount();
                        wgcFailed = !capture->IsCapturing() || capture->NeedsReset();
                        wgcReady = !wgcFailed && (config.video.useVFR ? HasStandbyWgcHandoffFrame()
                                                                      : observedFrames > autoWgcHandoffBaselineFrames);
                    } else {
                        wgcFailed = true;
                    }

                    if (wgcReady) {
                        const auto transition = autoWgcHandoff.OnWgcFirstFrame();
                        if (transition.action == ce::capture_handoff::Action::kCommitWgcStopInject) {
                            // Invalidate every cached/queued frame from the old
                            // inject/WGC lineage before the encoder observes the
                            // new active path. The CFR/audio clock itself is not
                            // restarted.
                            // Keep the standby capture's publication epoch. Its
                            // proven first frame already carries that identity;
                            // advancing here would discard the proof, clear the
                            // inject repeat cache, and create a handoff hole
                            // before any replacement-epoch frame exists.
                            MediaState().rejectInjectFrames.store(true, std::memory_order_release);
                            MediaState().retainStandbyWgcFrameForHandoff.store(false, std::memory_order_release);
                            QueuedFrame retainedVfrFrame;
                            const bool hasRetainedVfrFrame =
                                config.video.useVFR && TakeStandbyWgcHandoffFrame(retainedVfrFrame);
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
                    } else if (wgcFailed) {
                        const auto transition = autoWgcHandoff.OnWgcFailure();
                        if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                            StopWgcCapturePipeline();
                            MediaState().rejectInjectFrames.store(false, std::memory_order_release);
                            LogWarn(
                                "[Media] WGC fallback stopped before first-frame proof; inject capture remains "
                                "active");
                        }
                    } else if (GetTickCount64() >= autoWgcHandoffDeadlineTick) {
                        const auto transition = autoWgcHandoff.OnWgcReadinessTimeout();
                        if (transition.action == ce::capture_handoff::Action::kStopWgcKeepInject) {
                            StopWgcCapturePipeline();
                            MediaState().rejectInjectFrames.store(false, std::memory_order_release);
                            LogWarn(
                                "[Media] WGC fallback produced no frame within %llums; inject capture remains "
                                "active",
                                static_cast<unsigned long long>(kAutoWgcHandoffReadyTimeoutMs));
                        }
                    }
                }
            }

            if (!MediaState().receivedFirstFrame && autoWgcHandoff.GetPhase() == ce::capture_handoff::Phase::kIdle &&
                isAutoCaptureConfig() && MediaState().autoWgcFallbackArmed.load(std::memory_order_acquire) && MediaState().wgcCap) {
                DWORD elapsed = GetTickCount() - MediaState().injectModeStartTime;
                const uint32_t activeSourcePid = MediaState().pSharedMem ? MediaState().pSharedMem->GetSourcePid() : 0;
                const bool heldForColors = MediaState().injectHeldForColors.load(std::memory_order_acquire);
                if (heldForColors ||
                    ce::capture_policy::ShouldTriggerAutoWgcFallback(
                        MediaState().receivedFirstFrame, isAutoCaptureConfig(),
                        MediaState().autoWgcFallbackArmed.load(std::memory_order_acquire), MediaState().wgcCap != nullptr, elapsed,
                        activeSourcePid)) {
                    LogInfo("[Media] %s after %lums - starting WGC standby handoff",
                            heldForColors ? "Colours of the inject frames unknown" : "No frames from inject mode",
                            elapsed);

                    const auto transition = autoWgcHandoff.Begin();
                    MediaState().autoWgcFallbackArmed.store(false, std::memory_order_release);
                    ClearStandbyWgcHandoffFrame();
                    MediaState().retainStandbyWgcFrameForHandoff.store(config.video.useVFR, std::memory_order_release);
                    if (transition.action == ce::capture_handoff::Action::kStartWgcKeepInject &&
                        StartWgcRecordingCapture(config)) {
                        autoWgcHandoffBaselineFrames = 0;
                        autoWgcHandoffDeadlineTick = GetTickCount64() + kAutoWgcHandoffReadyTimeoutMs;
                        LogInfo(
                            "[Media] WGC fallback session started; inject remains active pending first-frame "
                            "proof (timeout=%llums)",
                            static_cast<unsigned long long>(kAutoWgcHandoffReadyTimeoutMs));
                    } else {
                        MediaState().retainStandbyWgcFrameForHandoff.store(false, std::memory_order_release);
                        ClearStandbyWgcHandoffFrame();
                        autoWgcHandoff.OnWgcFailure();
                        MediaState().rejectInjectFrames.store(false, std::memory_order_release);
                        LogWarn("[Media] WGC fallback failed to start; inject capture remains active");
                    }

                    MediaState().injectModeStartTime = 0;
                }
            }

            if (!MediaState().sharedTexturesCreated && MediaState().pSharedMem->GetWidth() > 0 && MediaState().pSharedMem->GetHeight() > 0) {
                if (MediaState().pSharedMem->encoderTextures.ready.load(std::memory_order_acquire)) {
                    MediaState().sharedTexturesCreated = true;
                }
            }

            if (wIdx > MediaState().localReadIdx + FRAME_RING_SIZE) {
                uint32_t newReadIdx = wIdx - FRAME_RING_SIZE;
                MediaState().localReadIdx = newReadIdx;
            }

            if (MediaState().localReadIdx < wIdx) {
                if (!MediaState().receivedFirstFrame) {
                    MediaState().receivedFirstFrame = true;
                    LogInfo("[Media] First frame detected (monitoring)");
                }
                MediaState().localReadIdx = wIdx;
            }

            hasPendingInputs = false;
        } else {
            recordingStartTime = 0;
        }

        // The poll cadence is also the stop wait: a host that signals the stop event ends the loop at once.
        // While idle (warm-started before recording begins), wait on the IPC doorbell so StartRecording/Shutdown
        // arrive immediately instead of polling every 5 ms.
        const bool recording = MediaState().recording;
        const bool fastPoll = recording && (MediaState().frameQueue.Size() > 0 || hasPendingInputs);
        const DWORD pollMs = ce::media_role::SelectLoopPollMs(recording, fastPoll);
        bool stopSignaled = false;
        if (!recording && channel) {
            channel->WaitForCommand(pollMs);
            stopSignaled = roleContext.stopEvent && WaitForSingleObject(roleContext.stopEvent, 0) == WAIT_OBJECT_0;
        } else {
            stopSignaled = ce::media_role::WaitForPollOrStop(roleContext.stopEvent, pollMs);
        }
        if (stopSignaled) {
            LogInfo("[Media] Stop requested by the host");
            MediaState().running = false;
        }
    }

    PublishMediaScreenGrabTarget(0, nullptr, false, "media process exit");
    StopRecording();

}

bool MediaProcessSession::ensureWgcDevice() {
    if (!ensureMediaEngineReady()) {
        return false;
    }
    if (d3dDevice) {
        return true;
    }
    d3dDevice = ce::mediaengine_api::MediaEngine_GetD3D11Device(MediaState().engine);
    if (!d3dDevice) {
        return false;
    }
    ApplyMediaGpuSchedulingPriorityForDevice(config, d3dDevice);
    if (!d3dContext) {
        d3dDevice->GetImmediateContext(&d3dContext);
    }
    return true;
}


void MediaProcessSession::releaseIdleWgcResources() {
    StopWgcCapturePipeline();
    PublishWgcCapture(nullptr, "idle WGC resource release");
    if (d3dContext) {
        d3dContext->ClearState();
        d3dContext->Flush();
        d3dContext->Release();
        d3dContext = nullptr;
    }
    d3dDevice = nullptr;
    if (ce::mediaengine_api::MediaEngine_ReleaseSharedD3D11Device) {
        ce::mediaengine_api::MediaEngine_ReleaseSharedD3D11Device(MediaState().engine);
    }
    if (roleContext.ownsProcess)
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    LogInfo("[Media] Released idle WGC D3D11 resources");
}



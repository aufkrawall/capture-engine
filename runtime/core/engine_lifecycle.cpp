// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/core/engine_internal.h"

#include "common/ipc/av_sync_latency_channel.h"
#include "common/logging/logging.h"
#include "common/overlay/inject_overlay_policy.h"
#include "runtime/core/block_timer.h"
#include "runtime/core/service_policy.h"
#include "runtime/desktop/hotkey_input_hook.h"

#include <cstdio>

namespace ce::engine {
namespace {
constexpr UINT kHookHotkeyMessage = WM_APP + 2;  // matches engine.cpp

double UsToMs(int64_t us) {
    return static_cast<double>(us) / 1000.0;
}
}  // namespace

// Port of the controller's deferred startup, in today's order. Inject is required; media only for the
// warm start; logger and sensors failing is not fatal. Hotkeys and the desktop overlay come last.
bool Engine::Startup() {
    using ce::runtime::HostChild;
    const int64_t engineStartUs = clock_.nowUs();
    const AppConfig& config = parts_.settings->Current();
    LogInfo("[Controller] Completing deferred startup...");
    LogInfo("[Controller] Spawning child processes...");

    const int64_t injectStartUs = clock_.nowUs();
    const bool injectReady = children_->Ensure(HostChild::Inject);
    const int64_t injectUs = clock_.nowUs() - injectStartUs;
    if (!injectReady) {
        LogError("[Controller] Failed to spawn inject process");
        SetRuntimeState(CE_RUNTIME_FAILED, "inject helper failed to start");
        return false;
    }

    int64_t mediaUs = 0;
    if (options_.startMediaWithRuntime) {
        recording_->PrepareDiagnosticIdentity();
        const int64_t mediaStartUs = clock_.nowUs();
        const bool mediaReady = children_->Ensure(HostChild::Media);
        mediaUs = clock_.nowUs() - mediaStartUs;
        if (!mediaReady) {
            LogError("[Controller] Failed to spawn media process");
            SetRuntimeState(CE_RUNTIME_FAILED, "media helper failed to start");
            return false;
        }
    } else {
        LogInfo("[Controller] Deferring media process startup until recording begins");
    }

    const int64_t auxStartUs = clock_.nowUs();
    if (ShouldStartLoggerProcess(config) && !children_->Ensure(HostChild::Logger)) {
        LogError("[Controller] Failed to spawn logger process");
        ReportHelperLost(HostChild::Logger);
    }
    if (ShouldStartSensorProcess(config, false) && !children_->Ensure(HostChild::Sensors)) {
        LogError("[Controller] Failed to spawn sensor process");
        ReportHelperLost(HostChild::Sensors);
    }
    const int64_t auxUs = clock_.nowUs() - auxStartUs;
    PumpThreadMessages(true);

    LogInfo("[Controller] Waiting for child processes to connect...");
    const int64_t connectStartUs = clock_.nowUs();
    // Spawn authenticates IPC synchronously: a present helper is a connected one.
    const bool connected = (!children_->Present(HostChild::Inject) || children_->Ready(HostChild::Inject)) &&
                           (!children_->Present(HostChild::Media) || children_->Ready(HostChild::Media));
    if (!connected) {
        LogError("[Controller] Failed to connect to all child processes");
        SetRuntimeState(CE_RUNTIME_FAILED, "helpers did not connect");
        return false;
    }
    const int64_t connectUs = clock_.nowUs() - connectStartUs;
    LogInfo("[Controller] All child processes connected");
    PumpThreadMessages(true);

    int64_t hotkeyUs = 0;
    if (hotkeys_) {
        LogInfo("[Controller] Registering hotkeys...");
        const int64_t hotkeyStartUs = clock_.nowUs();
        // RegisterHotKey stops being delivered to anyone while a foreground application registers its
        // raw-input keyboard with RIDEV_NOHOTKEYS, so the same hotkeys are also recognized on a low-level
        // keyboard hook. Both deliver to this thread's queue.
        hotkeys_->Start(config, {threadId_, kHookHotkeyMessage});
        hotkeyUs = clock_.nowUs() - hotkeyStartUs;
    }
    if (desktop_)
        desktop_->Apply(config, "startup");
    PumpThreadMessages(true);

    LogInfo("[Controller] Ready. Press hotkey to start recording.");
    const int64_t originUs = options_.clientStartUs ? options_.clientStartUs : engineStartUs;
    LogInfo(
        "[StartupPerf] Controller startup: VulkanRegistration=%.3f ms, SpawnInject=%.3f ms, "
        "SpawnMedia=%.3f ms, SpawnAux=%.3f ms, IPCConnect=%.3f ms, TrayCreate=%.3f ms, "
        "RegisterHotkeys=%.3f ms, TotalToReady=%.3f ms",
        UsToMs(vulkanRegUs_), UsToMs(injectUs), UsToMs(mediaUs), UsToMs(auxUs), UsToMs(connectUs),
        UsToMs(options_.clientUiUs), UsToMs(hotkeyUs), UsToMs(clock_.nowUs() - originUs));
    PublishRecordingState();
    PublishStatus();
    SetRuntimeState(CE_RUNTIME_READY);
    // [Replay Buffer] auto_start: the buffer runs from READY, so the first frames of the session are already in it.
    if (config.replayBuffer.autoStart && !recording_->Snapshot().requested)
        StartReplayBuffer("replay auto-start");
    // Recordings a crashed runtime (this client's process, or a media helper of a dead controller) left unfinished.
    StartRecovery("startup");
    return true;
}

// Replay Buffer lifecycle. The media publishes every finished clip on its seqlock slot, so a new nonzero publication
// sequence is exactly one save to announce (status, degraded flags and path were written under that sequence).
// The deferred restart belongs to the smart mode: the regular recording that replaced the buffer ended, and the
// buffer comes back on its own.
void Engine::ServiceReplayBuffer() {
    // Only a running buffer publishes clips. A finished session is not polled, so an idle engine opens no shared
    // memory for the slot it no longer reads.
    const ce::controller::RecordingSnapshot snapshot = recording_->Snapshot();
    const bool replayRunning = snapshot.requested && activeRecordingMode_ == CE_MODE_REPLAY_BUFFER;
    if (replayRunning) {
        // A session that just started adopts whatever the slot already held: that clip belongs to the previous one.
        const bool newSession = snapshot.request != replaySessionRequest_;
        replaySessionRequest_ = snapshot.request;
        PollReplaySave(newSession);
    } else if (!snapshot.requested) {
        // The session ended outside a command (the media ended it, a helper was lost, it failed): a replacement
        // recording that never finished must not leave the smart mode armed for a later, unrelated recording.
        resumeReplayAfterRecording_ = false;
    }
    if (pendingResumeReplay_ && !snapshot.requested) {
        pendingResumeReplay_ = false;
        StartReplayBuffer("resume replay after recording");
    }
}

// Reads the media's clip slot once. The media publishes status, degraded flags and path under one sequence, so a new
// nonzero sequence is exactly one clip. `resync` adopts the published sequence without announcing it.
void Engine::PollReplaySave(bool resync) {
    ce::ipc::RecordingHealthObservation health;
    children_->ReadRecordingHealth(health);
    if (resync) {
        lastReplaySaveSeq_ = health.replaySaveSeq;
        return;
    }
    if (health.replaySaveSeq == 0 || health.replaySaveSeq == lastReplaySaveSeq_)
        return;
    lastReplaySaveSeq_ = health.replaySaveSeq;
    std::string text;
    if (health.replaySaveStatus != CE_OK) {
        text = "replay save failed";
    } else if (health.replaySaveDegradedFlags != 0) {
        // Saved with a degraded path (dropped frames or a trimmed tail): the clip exists, its quality is not what the
        // buffer promised. The C ABI has no field for the flags, so they travel in the message and in the log.
        char degraded[64]{};
        snprintf(degraded, sizeof(degraded), "replay save degraded (flags=0x%08x)", health.replaySaveDegradedFlags);
        text = degraded;
        LogWarn("[Replay] clip saved with degraded flags=0x%08x seq=%u path=%s", health.replaySaveDegradedFlags,
                health.replaySaveSeq, health.replaySavedPath.c_str());
    }
    // The session's request is still current after a stop, so a clip the media finished while that stop waited for it
    // is announced under the recording that buffered it.
    shared_.events->PushState(ReplaySavedEvent(recording_->Snapshot().request, health.replaySaveStatus,
                                               health.replaySavedPath, text));
}

// The buffer starts through the same command path a client uses, so admission and the published state agree.
void Engine::StartReplayBuffer(const char* reason) {
    Command command;
    command.kind = CommandKind::StartRecording;
    command.mode = CE_MODE_REPLAY_BUFFER;
    command.text = reason ? reason : "replay buffer";
    std::string message;
    if (RunRecordingCommand(command, message) != CE_OK)
        LogWarn("[Controller] Replay buffer start refused (%s): %s", command.text.c_str(), message.c_str());
}

// The settings fan-out, a fixed list in today's order (DR-16). The revision is the source's, so the status and every
// client's settings_revision agree with the store.
void Engine::ApplySettings(const AppConfig& previous, int32_t source) {
    const AppConfig& current = parts_.settings->Current();
    PublishSensorSettings();
    LogInfo("[Controller] Applying published configuration to frontend/services");
    Log_SetLevel(current.logLevel);
    if (heartbeat_)
        heartbeat_->UpdateProfiles(current.applicationProfiles);
    if (residency_)
        residency_->Sync(HasInjectableTargets(current), "config reload");
    if (hotkeys_)
        hotkeys_->Apply(previous, current);
    {
        BlockTimer block("config-reload service sync");
        children_->ReconfigureServices({ShouldStartLoggerProcess(current),
                                        ShouldStartSensorProcess(current, recording_->Snapshot().requested),
                                        !HardwareSensorServiceConfigEquals(previous, current)});
        children_->SendToAll(ProcessCommand::ReloadConfig);
    }
    if (desktop_)
        desktop_->Apply(current, "config reload");
    settingsRevision_ = parts_.settings->Revision();
    // State first, then the event: a client that sees SETTINGS_CHANGED already reads the new revision in the status.
    PublishStatus();
    shared_.events->PushState(SettingsChangedEvent(settingsRevision_, source));
}

namespace {
// The first error of a diagnostics list (warnings of a valid candidate are not reasons to refuse), else `fallback`.
std::string FirstErrorText(const ConfigDiagnostics& diagnostics, const char* fallback) {
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        if (entry.severity != ConfigDiagnosticSeverity::kError)
            continue;
        std::string text = entry.section.empty() ? std::string() : "[" + entry.section + "] ";
        if (!entry.key.empty())
            text += entry.key + ": ";
        return text + entry.message;
    }
    return fallback;
}
}  // namespace

// A settings commit the client admitted (SettingsReader::Check passed on the client thread). The store validates it
// again and writes it here, on the engine thread. The fan-out runs after the completion (ExecutePendingCommands), so a
// client sees COMMAND_COMPLETED before SETTINGS_CHANGED.
ce_status_t Engine::CommitSettings(const Command& command, std::string& message, std::optional<AppConfig>& replaced) {
    const ce::runtime::CommitResult result = parts_.settings->Commit(command.edits, command.baseRevision, replaced);
    switch (result.status) {
        case ce::runtime::CommitStatus::Committed:
            return CE_OK;
        case ce::runtime::CommitStatus::Invalid:
            message = FirstErrorText(result.diagnostics, "the settings are invalid");
            return CE_E_SETTINGS;
        case ce::runtime::CommitStatus::Conflict:
            message = FirstErrorText(result.diagnostics, "the settings changed since the edit began");
            return CE_E_CONFLICT;
        case ce::runtime::CommitStatus::IoError:
            message = FirstErrorText(result.diagnostics, "config.ini could not be read or written");
            return CE_E_IO;
    }
    return CE_E_INTERNAL;
}

// Port of the controller's teardown: heartbeat, hotkeys, desktop overlay, recording ownership, then the
// helpers. Helpers are never terminated (DR-17): the engine waits for each one's own bounded exit, so a
// recording still finalizing completes; a client that stops waiting (CE_E_TIMEOUT) keeps the runtime.
void Engine::Shutdown() {
    stopping_ = true;
    StopRecovery();
    const bool failed = [&] {
        std::lock_guard<std::mutex> lock(shared_.mutex);
        return shared_.status.runtimeState == CE_RUNTIME_FAILED;
    }();
    if (!failed)
        SetRuntimeState(CE_RUNTIME_STOPPING);
    FailPendingCommands(CE_E_INVALID_STATE, "the runtime is shutting down");
    ShutdownSetup();
    if (heartbeat_)
        heartbeat_->Stop();
    if (hotkeys_)
        hotkeys_->Stop();
    // A capture ends with the hook that recorded it: its begin was accepted, so both of its events are still owed. The
    // hook's stop above keeps an end it already published, so a chord recorded a moment ago is still reported as that
    // chord and only a capture that was still running turns into a cancel. This runs after the hook thread is joined,
    // so no key can publish an end while it is being taken.
    StopHotkeyCapture();
    SetHotkeyCaptureWake(nullptr);
    if (desktop_)
        desktop_->Stop();
    if (children_) {
        LogInfo("[Controller] Shutting down child processes...");
        recording_->Shutdown("controller shutdown");
        if (children_->Shutdown()) {
            // Includes old media children still finalizing after an immediate restart.
            ce::av_sync::ReleaseSessionLatencyChannel();
        } else {
            LogError("[Controller] Child shutdown incomplete; retaining session latency ownership");
        }
        // Media that exited during the drain still reports its finalization; what has no slot left is dropped.
        ReportFinalizations();
        if (!finalizations_.empty())
            LogWarn("[Runtime] %zu finalization(s) not reported at shutdown", finalizations_.size());
        finalizations_.clear();
        finalizationSlots_.clear();
    }
    PublishRecordingState();
    // The launcher's injector waits for its injection threads here, on the engine thread, never at static
    // destruction (which in a DLL would run under the loader lock).
    launcher_.reset();
    LogInfo("[Controller] Engine stopped");
}

void Engine::SetRuntimeState(int32_t state, const char* message) {
    {
        std::lock_guard<std::mutex> lock(shared_.mutex);
        if (shared_.status.runtimeState == state)
            return;
        shared_.status.runtimeState = state;
        ++shared_.status.publication;
    }
    shared_.events->PushState(RuntimeStateEvent(state, message ? std::string_view(message) : std::string_view()));
}

// Exactly one completion for every admitted command, also when the engine stops before running it.
void Engine::FailPendingCommands(ce_status_t status, const char* message) {
    std::deque<PendingCommand> pending;
    {
        std::lock_guard<std::mutex> lock(shared_.mutex);
        pending.swap(shared_.commands);
    }
    for (PendingCommand& command : pending) {
        if (command.screenshot)
            shared_.events->PushReserved(std::move(command.screenshot),
                                         ScreenshotEvent(command.request, status, {}, message));
        shared_.events->PushReserved(std::move(command.completion),
                                     CommandCompletedEvent(command.request, status, message));
        // A capture that never ran recorded nothing, and its chord is reported like a canceled one: empty.
        if (command.chord)
            shared_.events->PushReserved(std::move(command.chord), HotkeyCapturedEvent(command.request, status, {}));
    }
}

}  // namespace ce::engine

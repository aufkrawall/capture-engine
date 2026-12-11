// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/core/engine_internal.h"

#include "common/ipc/media_finalization.h"
#include "common/ipc/shared_defs.h"
#include "common/logging/logging.h"
#include "common/overlay/inject_overlay_policy.h"
#include "runtime/core/service_policy.h"
#include "runtime/desktop/hotkey_input_hook.h"

#include <objbase.h>

#include <algorithm>
#include <string_view>

namespace ce::engine {
namespace {
thread_local Engine* t_engine = nullptr;

// One loop-health summary per minute, plus a line for an iteration whose own work took 100 ms or more.
constexpr int64_t kLoopSummaryWindowUs = 60'000'000;
constexpr int64_t kSlowIterationUs = 100'000;

int32_t ModeOf(RecordingStartIntent intent) {
    if (intent == RecordingStartIntent::ReplayBuffer)
        return CE_MODE_REPLAY_BUFFER;
    return intent == RecordingStartIntent::AudioOnly ? CE_MODE_AUDIO_ONLY : CE_MODE_VIDEO;
}

RecordingStartIntent IntentOf(int32_t mode) {
    if (mode == CE_MODE_REPLAY_BUFFER)
        return RecordingStartIntent::ReplayBuffer;
    return mode == CE_MODE_AUDIO_ONLY ? RecordingStartIntent::AudioOnly : RecordingStartIntent::Video;
}

int32_t HotkeyEventAction(HotkeyAction action) {
    switch (action) {
        case HotkeyAction::Record:
            return CE_HOTKEY_RECORD;
        case HotkeyAction::AudioOnly:
            return CE_HOTKEY_AUDIO_ONLY;
        case HotkeyAction::Screenshot:
            return CE_HOTKEY_SCREENSHOT;
        case HotkeyAction::Overlay:
            return CE_HOTKEY_OVERLAY;
        case HotkeyAction::Benchmark:
            return CE_HOTKEY_BENCHMARK;
        case HotkeyAction::SaveReplay:
            return CE_HOTKEY_SAVE_REPLAY;
        case HotkeyAction::ToggleReplay:
            return CE_HOTKEY_TOGGLE_REPLAY;
    }
    return 0;
}

const char* ReasonOr(const std::string& text, const char* fallback) {
    return text.empty() ? fallback : text.c_str();
}

// Event text room for one RECORDING_FINALIZED: the output path (eight MAX_PATH names, UTF-8) plus the message.
constexpr size_t kFinalizedTextBytes = 512 + 8 * MAX_PATH * 3;

// What one finalization says in its event. The views point into the finalization, which outlives the push.
struct FinalizationText {
    ce_status_t status = CE_OK;
    std::string_view path;
    std::string_view message;
};

FinalizationText FinalizationOutcome(const ce::media_result::Resolution& resolution) {
    using ce::media_result::Status;
    const ce::media_result::Result& result = resolution.result;
    switch (result.status) {
        case Status::kSaved:
            if (result.flags & ce::media_result::kFlagLiveStream)
                return {CE_OK, {}, "live stream: no file"};
            if (result.paths.empty())
                return {CE_OK, {}, "output path not reported"};
            return {CE_OK, result.paths.front(), {}};
        case Status::kCanceled:
            return {CE_OK, {}, "canceled"};
        case Status::kFailed:
            return {CE_E_IO, {}, "finalization failed"};
        case Status::kLost:
            return {CE_E_PROCESS, {}, "media helper ended without a result"};
        case Status::kNone:
            return {CE_OK, {}, "nothing recorded"};
    }
    return {CE_E_INTERNAL, {}, "unknown finalization result"};
}

// The four helpers in CE_HELPER_* bit order; the index is ce::runtime::HostChild.
uint32_t HelperBit(ce::runtime::HostChild child) {
    switch (child) {
        case ce::runtime::HostChild::Inject:
            return CE_HELPER_INJECT;
        case ce::runtime::HostChild::Media:
            return CE_HELPER_MEDIA;
        case ce::runtime::HostChild::Logger:
            return CE_HELPER_LOGGER;
        case ce::runtime::HostChild::Sensors:
            return CE_HELPER_SENSORS;
    }
    return 0;
}

const char* HelperName(ce::runtime::HostChild child) {
    switch (child) {
        case ce::runtime::HostChild::Inject:
            return "inject";
        case ce::runtime::HostChild::Media:
            return "media";
        case ce::runtime::HostChild::Logger:
            return "logger";
        case ce::runtime::HostChild::Sensors:
            return "sensors";
    }
    return "unknown";
}

const char* HelperStateName(int32_t state) {
    switch (state) {
        case CE_HELPER_STATE_READY:
            return "ready";
        case CE_HELPER_STATE_LOST:
            return "lost";
        case CE_HELPER_STATE_RECOVERED:
            return "recovered";
        default:
            break;
    }
    return "unknown";
}
}  // namespace

Engine::Engine(RuntimeParts& parts, EngineShared& shared)
    : parts_(parts), shared_(shared), options_(parts.options), clock_(parts.clock) {
    if (parts_.setup)
        setupActions_ = std::make_unique<ce::runtime::SetupActions>(*parts_.setup);
}

Engine::~Engine() {
    StopRecovery();  // a startup that failed never reaches Shutdown; the worker must not outlive the engine
}

void Engine::PumpDuringWait() {
    if (t_engine)
        t_engine->PumpThreadMessages(true);
}

bool Engine::AcceptingWork() {
    return t_engine && !t_engine->stopping_ && !t_engine->ShutdownRequested();
}

bool Engine::ShutdownRequested() const {
    std::lock_guard<std::mutex> lock(shared_.mutex);
    return shared_.shutdownRequested;
}

void Engine::Run() {
    t_engine = this;
    threadId_ = GetCurrentThreadId();
    // Shell, UAC and tray-adjacent work expect a single-threaded apartment; every COM user on this thread
    // also scopes its own apartment and tolerates RPC_E_CHANGED_MODE (llm-wiki/library/08 Q2).
    comInitialized_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);  // the queue hotkeys and the hook post to
    // A capture the keyboard hook ends signals this loop, so its chord is reported in the next iteration instead of
    // at the loop's own wake-up.
    SetHotkeyCaptureWake(shared_.wake);

    const AppConfig& config = parts_.settings->Current();
    settingsRevision_ = parts_.settings->Revision();
    PublishSensorSettings();
    if (parts_.vulkanResidency) {
        // Resident registration when at least one injectable target is configured:
        // intentionally outlives this process so a whitelisted Vulkan title started before
        // CaptureEngine still carries the layer and can be injected late. With no injectable
        // targets configured, CE leaves ImplicitLayers unregistered so non-whitelisted Vulkan
        // applications never map the gate DLL.
        const int64_t startUs = clock_.nowUs();
        const bool hasInjectableTargets = HasInjectableTargets(config);
        residency_ = std::make_unique<VulkanLayerResidency>(hasInjectableTargets);
        vulkanRegUs_ = clock_.nowUs() - startUs;
        if (hasInjectableTargets && !residency_->IsActive()) {
            LogWarn("[Controller] Vulkan layer registration is inactive; Vulkan capture may be unavailable for this "
                    "session");
        }
    }
    if (parts_.heartbeat) {
        heartbeat_ = std::make_unique<ce::window_heartbeat::Service>(parts_.makePresentFeed ? parts_.makePresentFeed()
                                                                                            : nullptr);
        heartbeat_->UpdateProfiles(config.applicationProfiles);
    }
    children_ = parts_.makeChildren ? parts_.makeChildren(&Engine::PumpDuringWait, &Engine::AcceptingWork) : nullptr;
    if (children_) {
        RecordingObserver& observer = *this;  // private base: converted here, inside the class
        recording_ = std::make_unique<RecordingOwner>(*children_, observer, *parts_.settings, clock_);
        injectLink_ = std::make_unique<ChildrenInjectLink>(*children_);
        inject_ = std::make_unique<ce::runtime::InjectControl>(*injectLink_);
        // The API 2.3 telemetry and the hooked target: production maps the inject helper's published capture state,
        // a test injects a scripted source, and no source leaves the readings at their "not measured" values.
        if (parts_.makeTelemetry)
            telemetry_ = parts_.makeTelemetry();
        if ((options_.features & CE_FEATURE_DESKTOP_OVERLAY) && parts_.makeDesktop)
            desktop_ = parts_.makeDesktop();
        if (desktop_)
            screenshotOverlay_ = std::make_unique<DesktopScreenshotOverlay>(*desktop_);
        ce::runtime::ScreenshotHooks hooks;
        hooks.capture = parts_.capture;
        hooks.overlay = screenshotOverlay_.get();
        hooks.notify = [this](OverlayNotificationType type, uint64_t expiry) { inject_->Notify(type, expiry); };
        hooks.nowMs = [this]() { return clock_.nowMs(); };
        screenshotter_ = std::make_unique<ce::runtime::Screenshotter>(std::move(hooks));
        if ((options_.features & CE_FEATURE_GLOBAL_HOTKEYS) && parts_.hotkeys)
            hotkeys_ = std::make_unique<GlobalHotkeys>(*parts_.hotkeys);
        if (Startup())
            Loop();
    } else {
        LogError("[Controller] Failed to acquire runtime child ownership");
        SetRuntimeState(CE_RUNTIME_FAILED, "helper ownership unavailable");
    }
    Shutdown();
    t_engine = nullptr;
    if (comInitialized_)
        CoUninitialize();
    // Destroy accepts a runtime whose state is STOPPED (or FAILED) and whose engine has finished, and a client may
    // destroy as soon as it sees either signal: ce_runtime_shutdown returning (the stopped handle) or the STOPPED
    // event. So both facts hold before either is announced: the status, then the handle, then the event. FAILED was
    // published before the shutdown.
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(shared_.mutex);
        failed = shared_.status.runtimeState == CE_RUNTIME_FAILED;
        if (!failed) {
            shared_.status.runtimeState = CE_RUNTIME_STOPPED;
            ++shared_.status.publication;
        }
    }
    SetEvent(shared_.stopped);
    if (!failed)
        shared_.events->PushState(RuntimeStateEvent(CE_RUNTIME_STOPPED, std::string_view()));
}

void Engine::Loop() {
    struct LoopWindow {
        int64_t startUs = 0;
        uint64_t iterations = 0;
        uint64_t messages = 0;
        uint64_t zeroWaits = 0;
        int64_t maxMsgUs = 0;
        int64_t maxHealthUs = 0;
        int64_t maxConfigUs = 0;
    } window{clock_.nowUs()};
    uint64_t iteration = 0;
    while (!ShutdownRequested()) {
        // Without CE_FEATURE_WATCH_SETTINGS the file is not polled, so its check schedule does not wake the loop.
        DWORD waitMs = LoopWaitMs((options_.features & CE_FEATURE_WATCH_SETTINGS) != 0 ? parts_.settings->WaitMs()
                                                                                       : kIdleLoopWaitMs,
                                  publishedRecordingState_ == CE_RECORDING_LIVE);
        if (IsHotkeyCaptureArmed()) {
            // A capture ends at its deadline even when no key arrives, so the loop never sleeps past it. A capture
            // that ends on a keystroke signals its own wake event, which the wait below returns on.
            waitMs = (std::min)(waitMs, static_cast<DWORD>(HotkeyCaptureRemainingMs(GetTickCount64())));
        }
        if (waitMs > 0)
            MsgWaitForMultipleObjectsEx(1, &shared_.wake, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (ShutdownRequested())
            break;
        ++iteration;
        const int64_t startUs = clock_.nowUs();
        const uint32_t messages = PumpThreadMessages(false);
        while (!deferredHotkeys_.empty()) {
            const HotkeyAction action = deferredHotkeys_.front();
            deferredHotkeys_.erase(deferredHotkeys_.begin());
            RunHotkey(action);
        }
        ExecutePendingCommands();
        const int64_t afterMsgUs = clock_.nowUs();
        int64_t healthUs = 0;
        int64_t configUs = 0;
        ServiceOnce(healthUs, configUs);
        PublishRecordingState();
        PublishStatus();

        const int64_t msgUs = afterMsgUs - startUs;
        if (msgUs + healthUs + configUs >= kSlowIterationUs) {
            LogDebug("[ControllerDiag] slow iteration %llu: msg=%lldus health=%lldus config=%lldus messages=%u",
                     static_cast<unsigned long long>(iteration), static_cast<long long>(msgUs),
                     static_cast<long long>(healthUs), static_cast<long long>(configUs), messages);
        }
        window.iterations++;
        window.messages += messages;
        window.zeroWaits += waitMs == 0 ? 1 : 0;
        window.maxMsgUs = (std::max)(window.maxMsgUs, msgUs);
        window.maxHealthUs = (std::max)(window.maxHealthUs, healthUs);
        window.maxConfigUs = (std::max)(window.maxConfigUs, configUs);
        const int64_t nowUs = clock_.nowUs();
        if (nowUs - window.startUs >= kLoopSummaryWindowUs) {
            LogDebug("[ControllerDiag] %llds: iterations=%llu messages=%llu zeroWaits=%llu "
                     "max(msg=%lldus health=%lldus config=%lldus) hotkeyHook=%d",
                     static_cast<long long>((nowUs - window.startUs) / 1000000),
                     static_cast<unsigned long long>(window.iterations),
                     static_cast<unsigned long long>(window.messages),
                     static_cast<unsigned long long>(window.zeroWaits), static_cast<long long>(window.maxMsgUs),
                     static_cast<long long>(window.maxHealthUs), static_cast<long long>(window.maxConfigUs),
                     hotkeys_ && hotkeys_->HookActive() ? 1 : 0);
            window = LoopWindow{nowUs};
        }
    }
}

// Drains this thread's queue. Hotkey presses that arrive while a spawn wait pumps (deferHotkeys) are only
// collected: running a recording command inside another command's wait would re-enter it. Everything else
// is dispatched (the engine thread owns no windows, but a component may create message-only work).
uint32_t Engine::PumpThreadMessages(bool deferHotkeys) {
    uint32_t count = 0;
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ++count;
        if (msg.hwnd == nullptr && hotkeys_) {
            if (const std::optional<HotkeyAction> action = hotkeys_->Dispatch(msg)) {
                if (deferHotkeys)
                    deferredHotkeys_.push_back(*action);
                else
                    RunHotkey(*action);
                continue;
            }
        }
        if (msg.message == WM_QUIT)
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return count;
}

void Engine::RunHotkey(HotkeyAction action) {
    shared_.events->PushState(HotkeyEvent(HotkeyEventAction(action)));
    std::string message;
    switch (action) {
        case HotkeyAction::Record:
        case HotkeyAction::AudioOnly:
        case HotkeyAction::ToggleReplay:
        case HotkeyAction::SaveReplay: {
            Command command;
            command.kind = CommandKind::ToggleRecording;
            command.mode = CE_MODE_VIDEO;
            command.text = "record hotkey";
            if (action == HotkeyAction::AudioOnly) {
                command.mode = CE_MODE_AUDIO_ONLY;
                command.text = "audio-only hotkey";
            } else if (action == HotkeyAction::ToggleReplay) {
                command.mode = CE_MODE_REPLAY_BUFFER;
                command.text = "toggle replay hotkey";
            } else if (action == HotkeyAction::SaveReplay) {
                command.kind = CommandKind::SaveReplay;
                command.text = "save replay hotkey";
            }
            RunRecordingCommand(command, message);
            break;
        }
        case HotkeyAction::Overlay:
            inject_->ToggleOverlay();
            break;
        case HotkeyAction::Benchmark:
            inject_->ToggleBenchmark();
            break;
        case HotkeyAction::Screenshot: {
            const ce::runtime::ScreenshotOutcome shot = screenshotter_->Take(parts_.settings->Current());
            std::vector<std::string_view> paths(shot.paths.begin(), shot.paths.end());
            shared_.events->PushState(ScreenshotEvent(
                0, shot.status == ce::runtime::ScreenshotStatus::Saved ? CE_OK : CE_E_IO, paths));
            break;
        }
    }
    PublishRecordingState();
}

void Engine::ExecutePendingCommands() {
    for (;;) {
        PendingCommand pending;
        {
            std::lock_guard<std::mutex> lock(shared_.mutex);
            // Once shutdown is requested nothing new starts; Shutdown() completes what is still queued.
            if (shared_.commands.empty() || shared_.shutdownRequested)
                return;
            pending = std::move(shared_.commands.front());
            shared_.commands.pop_front();
        }
        if (pending.command.kind == CommandKind::Setup) {
            StartSetup(pending);
            continue;
        }
        if (pending.command.kind == CommandKind::HotkeyCaptureBegin) {
            // The capture runs on the keyboard hook; its two events are published when it ends.
            StartHotkeyCapture(pending);
            continue;
        }
        std::string message;
        ce::runtime::ScreenshotOutcome shot;
        std::optional<AppConfig> replaced;  // a settings commit's previous snapshot: fanned out after its completion
        const ce_status_t status = Execute(pending.command, message, &shot, replaced);
        // State first, then the outcome: a client that sees the completion already has the new state.
        PublishRecordingState();
        if (pending.screenshot) {
            std::vector<std::string_view> paths(shot.paths.begin(), shot.paths.end());
            shared_.events->PushReserved(std::move(pending.screenshot),
                                         ScreenshotEvent(pending.request, status, paths, message));
        }
        shared_.events->PushReserved(std::move(pending.completion),
                                     CommandCompletedEvent(pending.request, status, message));
        if (replaced)
            ApplySettings(*replaced, CE_SETTINGS_SOURCE_API);
    }
}

ce_status_t Engine::Execute(const Command& command, std::string& message, ce::runtime::ScreenshotOutcome* shot,
                            std::optional<AppConfig>& replaced) {
    switch (command.kind) {
        case CommandKind::CommitSettings:
            return CommitSettings(command, message, replaced);
        case CommandKind::StartRecording:
        case CommandKind::StopRecording:
        case CommandKind::ToggleRecording:
        case CommandKind::SaveReplay:
            return RunRecordingCommand(command, message);
        case CommandKind::ToggleOverlay:
        case CommandKind::ToggleBenchmark: {
            const auto outcome = command.kind == CommandKind::ToggleOverlay ? inject_->ToggleOverlay()
                                                                            : inject_->ToggleBenchmark();
            if (outcome == ce::runtime::ToggleOutcome::Accepted)
                return CE_OK;
            message = outcome == ce::runtime::ToggleOutcome::NotConnected ? "inject helper is not connected"
                                                                          : "inject helper rejected the toggle";
            return CE_E_IPC;
        }
        case CommandKind::TakeScreenshot: {
            *shot = screenshotter_->Take(parts_.settings->Current());
            if (shot->status == ce::runtime::ScreenshotStatus::Saved)
                return CE_OK;
            message = "screenshot was not saved";
            return CE_E_IO;
        }
        case CommandKind::LaunchTarget: {
            if (residency_)
                residency_->EnsureRegisteredForLaunch();
            if (!launcher_ && parts_.makeLauncher)
                launcher_ = parts_.makeLauncher(parts_.settings->Current());
            if (!launcher_) {
                message = "launcher unavailable";
                return CE_E_INTERNAL;
            }
            const ce::runtime::LaunchResult result = launcher_->Launch(command.text);
            if (result.started) {
                message = "pid=" + std::to_string(result.processId);
                return CE_OK;
            }
            message = "launch failed (error " + std::to_string(result.error) + ")";
            return result.error == ERROR_INVALID_PARAMETER ? CE_E_INVALID_ARGUMENT : CE_E_PROCESS;
        }
        case CommandKind::Setup:
            // Setup completes in StartSetup / CollectSetup, never through this path.
            message = "setup command reached the immediate path";
            return CE_E_INTERNAL;
        case CommandKind::HotkeyCaptureBegin:
            // A capture completes when its chord arrives, never through this path.
            message = "hotkey capture reached the immediate path";
            return CE_E_INTERNAL;
    }
    return CE_E_INVALID_ARGUMENT;
}

// Recording commands share one admission policy with the hotkeys; RecordingSession owns the toggle semantics.
ce_status_t Engine::RunRecordingCommand(const Command& command, std::string& message) {
    const ce::controller::RecordingSnapshot before = recording_->Snapshot();
    const bool replayActive = before.requested && activeRecordingMode_ == CE_MODE_REPLAY_BUFFER;
    const bool toReplay = command.mode == CE_MODE_REPLAY_BUFFER;
    // An accidental replay hotkey must never interrupt a live recording: refused before anything changes.
    if (command.kind == CommandKind::ToggleRecording && toReplay && before.requested && !replayActive) {
        message = "cannot toggle replay buffer while a regular recording is active";
        return CE_E_BUSY;
    }
    // A start or a toggle of a regular mode replaces a running replay buffer: the buffer stops and the recording
    // starts on the freed endpoints, and the smart mode brings the buffer back when that recording ends.
    const bool handoff = replayActive && !toReplay &&
                         (command.kind == CommandKind::StartRecording ||
                          command.kind == CommandKind::ToggleRecording);
    const bool stopping = handoff || command.kind == CommandKind::StopRecording ||
                          (command.kind == CommandKind::ToggleRecording && before.requested);
    if (stopping && before.requested) {
        // State first, then the event: a client that sees STOPPING already reads it in the status.
        publishedRecordingState_ = CE_RECORDING_STOPPING;
        PublishStatus();
        shared_.events->PushState(RecordingStateEvent(0, before.request, CE_RECORDING_STOPPING,
                                                      activeRecordingMode_, 0));
    }
    const char* reason = ReasonOr(command.text, command.kind == CommandKind::StopRecording ? "client stop"
                                                                                          : "client toggle");
    switch (command.kind) {
        case CommandKind::StartRecording:
        case CommandKind::StopRecording:
        case CommandKind::ToggleRecording:
            break;  // the shared policy below: stop a running recording, then start the requested mode
        case CommandKind::SaveReplay: {
            if (!replayActive) {
                children_->PublishNotification(OverlayNotificationType::ReplayBufferInactive, clock_.nowMs() + 3000ULL);
                message = "replay buffer is not active";
                return CE_E_INVALID_STATE;
            }
            if (!children_->Ready(ce::runtime::HostChild::Media)) {
                message = "replay buffer is not ready yet";  // the media helper is gone or still starting
                return CE_E_INVALID_STATE;
            }
            const auto outcome = recording_->SaveReplay(ReasonOr(command.text, "client save replay"));
            if (outcome == ce::controller::CommandOutcome::Accepted)
                return CE_OK;
            if (outcome == ce::controller::CommandOutcome::Rejected) {
                message = "replay buffer is empty or a save is already in progress";
                return CE_E_BUSY;
            }
            message = "the media helper did not answer the replay save";
            return CE_E_IPC;
        }
        default:
            message = "unknown recording command";
            return CE_E_INVALID_ARGUMENT;
    }
    if (command.kind == CommandKind::StopRecording && !before.requested) {
        message = "no recording is requested";
        return CE_E_INVALID_STATE;
    }
    if (command.kind == CommandKind::StartRecording && before.requested && !handoff) {
        message = "a recording is already requested";
        return CE_E_INVALID_STATE;
    }
    if (replayActive) {
        // The buffer stops first: a stop or a toggle to replay ends there, a handoff starts the recording below.
        if (!recording_->Stop(reason)) {
            message = "a helper did not acknowledge the stop";
            return CE_E_IPC;
        }
        // The stop may have waited for a clip the media was already writing: one last read announces it instead of
        // dropping it, under the session that is ending (its request is still the current one).
        PollReplaySave(false);
        resumeReplayAfterRecording_ = handoff && parts_.settings->Current().replayBuffer.resumeAfterRecording;
        if (!handoff)
            return CE_OK;
    }
    // Nothing requested starts a recording; a regular recording is stopped, and the handoff start happens here too.
    const bool stopsRegular = before.requested && !replayActive;
    const auto outcome = recording_->Toggle(IntentOf(command.mode), reason);
    if (outcome != ce::controller::CommandOutcome::Accepted) {
        // A handoff whose recording did not start must not bring the buffer back after a later, unrelated recording.
        if (handoff)
            resumeReplayAfterRecording_ = false;
        message = stopsRegular ? "a helper did not acknowledge the stop" : "recording did not start";
        return stopsRegular ? CE_E_IPC : CE_E_PROCESS;
    }
    if (stopsRegular) {
        // Smart mode: the recording that replaced the replay buffer ended, so the buffer comes back on its own.
        pendingResumeReplay_ = resumeReplayAfterRecording_;
        resumeReplayAfterRecording_ = false;
    }
    return CE_OK;
}

void Engine::ServiceOnce(int64_t& healthUs, int64_t& configUs) {
    const int64_t startUs = clock_.nowUs();
    // A fatal media transport failure, or a recording the media ended on its own, must clear recording ownership
    // before the HELPER step and health recovery can mistake the intentional stop for a crash: a media child that
    // finished such a recording and exited between two ticks is retired here and announced as finalized, not lost.
    recording_->Reconcile(std::nullopt);
    ServiceReplayBuffer();
    ReportHelpers();
    if (hotkeys_)
        hotkeys_->ReportDiagnostics();
    CollectHotkeyCapture();
    const AppConfig& config = parts_.settings->Current();
    // The recording judges child health on the sample the HELPER step just announced, never on a later read: a
    // child that dies after the tick's first sample and is failed and retired here (no longer wanted by the next
    // step) is still announced lost, before its failed recording.
    children_->Service({ShouldStartLoggerProcess(config),
                        ShouldStartSensorProcess(config, recording_->Snapshot().requested)},
                       [this]() {
                           const uint32_t ready = ReportHelpers();
                           recording_->Reconcile(
                               ChildReadiness{(ready & CE_HELPER_MEDIA) != 0, (ready & CE_HELPER_INJECT) != 0});
                       });
    ReportFinalizations();
    CollectSetup();
    CollectRecovery();
    const int64_t afterHealthUs = clock_.nowUs();
    healthUs = afterHealthUs - startUs;
    // External edits are applied only when the runtime watches its file. A refused edit is announced once, and
    // the published settings stay (the source settles the refused file, so it is not reloaded until it changes).
    if ((options_.features & CE_FEATURE_WATCH_SETTINGS) != 0) {
        if (std::optional<AppConfig> previous = parts_.settings->Poll())
            ApplySettings(*previous, CE_SETTINGS_SOURCE_FILE);
        if (std::optional<std::string> refused = parts_.settings->TakeRejection())
            shared_.events->PushState(SettingsRejectedEvent(*refused));
    }
    configUs = clock_.nowUs() - afterHealthUs;
}

void Engine::PublishRecordingState() {
    if (!recording_)
        return;
    const ce::controller::RecordingSnapshot snapshot = recording_->Snapshot();
    // A newly requested recording takes its finalization slot as soon as the engine sees its request.
    if (snapshot.requested)
        ReserveFinalization(snapshot.request);
    const int32_t state = !snapshot.requested      ? CE_RECORDING_IDLE
                          : snapshot.observedLive  ? CE_RECORDING_LIVE
                                                   : CE_RECORDING_STARTING;
    const int32_t mode = snapshot.requested ? activeRecordingMode_ : publishedRecordingMode_;
    const uint32_t failure = state == CE_RECORDING_IDLE ? pendingFailure_ : 0;
    if (state == publishedRecordingState_ && snapshot.request == publishedRecordingId_ && failure == 0)
        return;
    publishedRecordingState_ = state;
    publishedRecordingMode_ = mode;
    publishedRecordingId_ = snapshot.request;
    if (state == CE_RECORDING_IDLE)
        pendingFailure_ = 0;
    // State first, then the event: a client that sees the transition already reads it in the status.
    PublishStatus();
    shared_.events->PushState(RecordingStateEvent(0, snapshot.request, state, mode, failure));
}

uint32_t Engine::HelpersReady() const {
    using ce::runtime::HostChild;
    uint32_t bits = 0;
    if (children_->Ready(HostChild::Inject))
        bits |= CE_HELPER_INJECT;
    if (children_->Ready(HostChild::Media))
        bits |= CE_HELPER_MEDIA;
    if (children_->Running(HostChild::Logger))
        bits |= CE_HELPER_LOGGER;
    if (children_->Running(HostChild::Sensors))
        bits |= CE_HELPER_SENSORS;
    return bits;
}

// One slot per requested recording, taken at the request: a finalization that arrives later already has its event
// memory, so it is never refused. False when the queue has no room; the caller retries on a later tick.
bool Engine::ReserveFinalization(uint64_t recordingRequest) {
    if (finalizationSlots_.count(recordingRequest))
        return true;
    EventQueue::Reservation slot = shared_.events->Reserve(kFinalizedTextBytes, 0);
    if (!slot)
        return false;
    finalizationSlots_.emplace(recordingRequest, std::move(slot));
    return true;
}

// Each retired media child reports once, when it exits, under the request it was retired for. A finalization whose
// slot cannot be taken waits, in order, until one can. A slot whose recording is no longer requested is released once
// no media child is still finalizing, so a recording that never produced media holds no memory.
void Engine::ReportFinalizations() {
    for (ce::runtime::FinalizedMedia& media : children_->CollectFinalizedMedia())
        finalizations_.push_back(std::move(media));
    bool triggerRecovery = false;
    while (!finalizations_.empty()) {
        const uint64_t request = finalizations_.front().recordingRequest;
        if (!ReserveFinalization(request)) {
            if (!finalizationHeld_)
                LogWarn("[Runtime] recording request=%llu finalization waits for an event slot",
                        static_cast<unsigned long long>(request));
            finalizationHeld_ = true;
            break;
        }
        finalizationHeld_ = false;
        const FinalizationText text = FinalizationOutcome(finalizations_.front().resolution);
        if (text.status != CE_OK)
            triggerRecovery = true;
        const auto slot = finalizationSlots_.find(request);
        shared_.events->PushReserved(std::move(slot->second),
                                     RecordingFinalizedEvent(request, text.status, text.path, text.message));
        finalizationSlots_.erase(slot);
        finalizations_.pop_front();
    }
    if (triggerRecovery)
        StartRecovery("degraded or failed finalization");
    if (finalizations_.empty() && children_->FinalizingCount() == 0) {
        const ce::controller::RecordingSnapshot snapshot = recording_->Snapshot();
        for (auto it = finalizationSlots_.begin(); it != finalizationSlots_.end();) {
            if (snapshot.requested && it->first == snapshot.request)
                ++it;
            else
                it = finalizationSlots_.erase(it);
        }
    }
}

// The HELPER transitions (helper_health.h), every tick and again right before the recovery. The readiness is the one
// HelpersReady() publishes, so an event and the status bit always agree; it is returned for the caller that acts on
// the same observation. "Wanted" is what the configuration and the current recording ask for.
uint32_t Engine::ReportHelpers() {
    using ce::runtime::HostChild;
    const uint32_t ready = HelpersReady();
    const AppConfig& config = parts_.settings->Current();
    const bool recording = recording_->Snapshot().requested;
    const std::array<bool, 4> wanted{
        true,  // inject: required while the runtime runs
        children_->Present(HostChild::Media),
        ShouldStartLoggerProcess(config),
        ShouldStartSensorProcess(config, recording),
    };
    for (size_t i = 0; i < helperHealth_.size(); ++i) {
        const HostChild child = static_cast<HostChild>(i);
        const HelperStep step = StepHelper(helperHealth_[i], (ready & HelperBit(child)) != 0, wanted[i]);
        helperHealth_[i] = step.health;
        if (step.event)
            PublishHelper(child, step.event);
    }
    return ready;
}

// A wanted auxiliary helper that did not start at all is lost from the start (docs: a logger or sensor failure is
// not fatal but produces a HELPER event); it is recovered when it comes up.
void Engine::ReportHelperLost(ce::runtime::HostChild child) {
    HelperHealth& health = helperHealth_[static_cast<size_t>(child)];
    if (health == HelperHealth::kLost)
        return;
    health = HelperHealth::kLost;
    PublishHelper(child, CE_HELPER_STATE_LOST);
}

void Engine::PublishHelper(ce::runtime::HostChild child, int32_t state) {
    if (state == CE_HELPER_STATE_LOST) {
        LogWarn("[Runtime] helper %s %s", HelperName(child), HelperStateName(state));
        shared_.events->PushState(HelperEvent(HelperBit(child), state, "helper is not ready"));
        return;
    }
    LogInfo("[Runtime] helper %s %s", HelperName(child), HelperStateName(state));
    shared_.events->PushState(HelperEvent(HelperBit(child), state));
}

void Engine::OnStartIntent(RecordingStartIntent intent) {
    if (intent != RecordingStartIntent::Idle)
        activeRecordingMode_ = ModeOf(intent);
    if (desktop_)
        desktop_->OnStartIntent(intent);
}

void Engine::OnRequestedChanged(bool) {}

void Engine::OnFinalizing() {
    if (desktop_)
        desktop_->OnFinalizing();
}

void Engine::OnFailed(bool integrity) {
    // A recording that failed never hands back to the replay buffer it replaced: an armed resume would come back
    // after a later, unrelated recording.
    resumeReplayAfterRecording_ = false;
    pendingFailure_ = (std::max)(pendingFailure_, integrity ? kRecordingFailureIntegrity : kRecordingFailureGeneric);
    // A media helper that died while recording left its staging file behind; the controller survived, so it repairs
    // it now instead of at the next start.
    StartRecovery("recording failed");
}

void RunEngine(RuntimeParts parts, EngineShared& shared) {
    Engine engine(parts, shared);
    engine.Run();
}

}  // namespace ce::engine

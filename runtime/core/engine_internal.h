// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The engine thread's object (internal to runtime/core). It owns every runtime component, runs today's
// controller loop body, executes commands and publishes status and events. All members run on the engine
// thread; the only shared state is EngineShared (runtime_internal.h).

#include "runtime/core/helper_health.h"
#include "runtime/core/recording_owner.h"
#include "runtime/core/runtime_internal.h"
#include "runtime/core/runtime_telemetry.h"
#include "runtime/desktop/global_hotkeys.h"
#include "runtime/desktop/hotkey_input_hook.h"
#include "runtime/inject/inject_control.h"
#include "runtime/platform/main_vulkan_residency.h"
#include "runtime/platform/setup_actions.h"
#include "runtime/recording/crash_restart_policy.h"
#include "common/platform/window_heartbeat.h"

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <optional>
#include <thread>

namespace ce::engine {

// InjectControl's view of the helper children (DR-21: runtime/inject knows no ChildSupervisor).
class ChildrenInjectLink final : public ce::runtime::InjectLink {
public:
    explicit ChildrenInjectLink(ce::runtime::HostChildren& children) : children_(children) {}
    bool Present() const override { return children_.Present(ce::runtime::HostChild::Inject); }
    bool Ready() const override { return children_.Ready(ce::runtime::HostChild::Inject); }
    ce::ipc::InjectControlChannel Channel() const override { return children_.InjectChannel(); }
    bool Send(ProcessCommand command, ProcessResponse& response, uint32_t timeoutMs) override {
        return children_.Send(ce::runtime::HostChild::Inject, command, nullptr, &response, timeoutMs);
    }

private:
    ce::runtime::HostChildren& children_;
};

// The screenshot bracket over the desktop overlay (no overlay = no bracket).
class DesktopScreenshotOverlay final : public ce::runtime::ScreenshotOverlay {
public:
    explicit DesktopScreenshotOverlay(DesktopPresence& desktop) : desktop_(desktop) {}
    void BeginCapture() override { desktop_.BeginCapture(); }
    void EndCapture(bool saved) override { desktop_.EndCapture(saved); }

private:
    DesktopPresence& desktop_;
};

class Engine final : private RecordingObserver {
public:
    Engine(RuntimeParts& parts, EngineShared& shared);
    ~Engine() override;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void Run();

    // Spawn waits pump the engine's own queue through these (thread_local engine pointer).
    static void PumpDuringWait();
    static bool AcceptingWork();

private:
    // RecordingObserver
    void OnStartIntent(RecordingStartIntent intent) override;
    void OnRequestedChanged(bool requested) override;
    void OnFinalizing() override;
    void OnFailed(ce::controller::RecordingFailure failure) override;

    // Lifecycle (engine_lifecycle.cpp)
    bool Startup();
    void ApplySettings(const AppConfig& previous, int32_t source);  // source: CE_SETTINGS_SOURCE_*
    // A settings commit: `replaced` receives the snapshot it replaced, for the fan-out after the completion.
    ce_status_t CommitSettings(const Command& command, std::string& message, std::optional<AppConfig>& replaced);
    void Shutdown();
    void SetRuntimeState(int32_t state, const char* message = nullptr);
    void FailPendingCommands(ce_status_t status, const char* message);

    // Loop (engine.cpp)
    void Loop();
    uint32_t PumpThreadMessages(bool deferHotkeys);
    void RunHotkey(HotkeyAction action);
    void ExecutePendingCommands();
    ce_status_t Execute(const Command& command, std::string& message, ce::runtime::ScreenshotOutcome* shot,
                        std::optional<AppConfig>& replaced);
    ce_status_t RunRecordingCommand(const Command& command, std::string& message);  // engine_recording.cpp
    void ServiceOnce(int64_t& healthUs, int64_t& configUs);
    // The restart after a media crash (engine_recording.cpp): planned when the recording fails, run on the next tick,
    // when its IDLE event is out and the child recovery that noticed the crash has returned.
    bool PlanCrashRestart();
    void RunCrashRestart();
    // Replay Buffer lifecycle (engine_lifecycle.cpp): the media's clip publications, the smart-mode restart, and the
    // start of the buffer itself (startup auto_start, resume, handoff).
    void ServiceReplayBuffer();
    void StartReplayBuffer(const char* reason);
    // One read of the media's clip slot. A new publication is announced under the current session; `resync` adopts
    // the sequence instead, so a clip the slot already held is never attributed to the session starting now.
    void PollReplaySave(bool resync);
    // Platform setup (engine_setup.cpp): the admitted command starts its action; its completion waits here.
    void StartSetup(PendingCommand& pending);
    // Hotkey capture (engine_capture.cpp): the admitted begin waits for its chord, which the keyboard hook publishes.
    void StartHotkeyCapture(PendingCommand& pending);
    void CollectHotkeyCapture();
    void ReportHotkeyCapture(const HotkeyCaptureEvent& captured);
    // The runtime is going away: a capture whose begin was accepted still gets its two events.
    void StopHotkeyCapture();
    void PublishSensorSettings();
    void CollectSetup();
    void ShutdownSetup();
    void FinishSetup(unsigned long win32Result);
    void PublishRecordingState();
    // The one status publication, including the API 2.3 readings and the hooked target (engine_telemetry.cpp).
    void PublishStatus();
    uint32_t HelpersReady() const;
    // Finished recordings and helper transitions (engine.cpp).
    bool ReserveFinalization(uint64_t recordingRequest);
    void ReportFinalizations();
    uint32_t ReportHelpers();
    void ReportHelperLost(ce::runtime::HostChild child);
    void PublishHelper(ce::runtime::HostChild child, int32_t state);
    bool ShutdownRequested() const;
    // The recording recovery (engine_recovery.cpp): one worker at a time, results published on this thread.
    void StartRecovery(const char* reason);
    void CollectRecovery();
    void RunDeferredRecovery();
    bool RecordingToFile() const;
    RecordingRepair RepairState() const;
    void PublishRepairNotice();  // the overlays' line, extended while the repair runs
    void StopRecovery();

    RuntimeParts& parts_;
    EngineShared& shared_;
    const RuntimeOptions options_;
    Clock clock_;
    DWORD threadId_ = 0;
    bool comInitialized_ = false;
    bool stopping_ = false;

    std::unique_ptr<ce::runtime::HostChildren> children_;
    std::unique_ptr<RecordingOwner> recording_;
    std::unique_ptr<TelemetrySource> telemetry_;  // the API 2.3 readings and the hooked target; null reports none
    std::unique_ptr<ChildrenInjectLink> injectLink_;
    std::unique_ptr<ce::runtime::InjectControl> inject_;
    std::unique_ptr<GlobalHotkeys> hotkeys_;
    std::unique_ptr<DesktopPresence> desktop_;
    std::unique_ptr<DesktopScreenshotOverlay> screenshotOverlay_;
    std::unique_ptr<ce::runtime::Screenshotter> screenshotter_;
    std::unique_ptr<ce::runtime::TargetLauncher> launcher_;
    std::unique_ptr<VulkanLayerResidency> residency_;
    std::unique_ptr<ce::window_heartbeat::Service> heartbeat_;
    int64_t vulkanRegUs_ = 0;

    std::vector<HotkeyAction> deferredHotkeys_;  // presses that arrived while a spawn wait pumped
    uint64_t settingsRevision_ = 0;

    // Last published recording state and the failure seen since then.
    int32_t publishedRecordingState_ = CE_RECORDING_IDLE;
    int32_t publishedRecordingMode_ = 0;
    int32_t activeRecordingMode_ = CE_MODE_VIDEO;  // the last start intent (pendingIntent clears once live)
    uint64_t publishedRecordingId_ = 0;
    uint32_t pendingFailure_ = 0;
    bool republishRecordingState_ = false;  // a canceled restart owes clients an IDLE event without the restart failure

    // Replay Buffer: the last clip save announced (media publication counter), the session that counter belongs to, the
    // smart-mode resume armed by a Replay -> regular handoff, and the deferred restart once that recording has ended.
    uint32_t lastReplaySaveSeq_ = 0;
    uint64_t replaySessionRequest_ = 0;
    bool resumeReplayAfterRecording_ = false;
    bool pendingResumeReplay_ = false;

    // The recording to start again after its media process crashed, and how often that may happen.
    struct CrashRestart {
        int32_t mode = CE_MODE_VIDEO;
        bool resumeReplayAfterwards = false;  // the crashed recording had replaced a replay buffer
    };
    std::optional<CrashRestart> crashRestart_;
    ce::controller::CrashRestartPolicy crashRestartPolicy_;
    // The request of a restart the engine started itself, held until that recording reports live: one that fails
    // before it is live is a failed restart, which automation must not retry (it would bypass the restart limit).
    uint64_t crashRestartRequest_ = 0;

    // One RECORDING_FINALIZED slot per requested recording (taken at request time). Finalizations collected from
    // the children wait in order until their recording's slot can be taken.
    std::map<uint64_t, EventQueue::Reservation> finalizationSlots_;
    std::deque<ce::runtime::FinalizedMedia> finalizations_;
    bool finalizationHeld_ = false;
    std::array<HelperHealth, 4> helperHealth_{};  // indexed by ce::runtime::HostChild

    // Platform setup: at most one action in flight (SetupActions enforces it); its request and completion slot.
    struct SetupPending {
        uint64_t request = 0;
        EventQueue::Reservation completion;
    };
    std::unique_ptr<ce::runtime::SetupActions> setupActions_;  // null without a setup backend
    std::optional<SetupPending> setupPending_;

    // The hotkey capture that runs: the request to complete and the two events it owes, both with their memory
    // already reserved. Present from the tick that runs the begin until the hook publishes the capture's end; the
    // capture is armed at admission, so its end can already be waiting when this appears.
    struct CapturePending {
        uint64_t request = 0;
        EventQueue::Reservation completion;
        EventQueue::Reservation chord;
    };
    std::optional<CapturePending> capturePending_;

    // The recording recovery's worker (11, part 3). `results` is written by the worker before it sets `done`.
    struct RecoveryRun {
        std::thread worker;
        std::atomic<bool> done{false};
        volatile long cancel = 0;
        std::vector<RecoveredRecordingInfo> results;
        bool rerun = false;  // another trigger arrived while the worker ran
        bool deferred = false;  // a trigger arrived while a recording was being written to a file
        bool interrupted = false;  // a recording to a file crashed and no pass has started since
        std::atomic<bool> repairing{false};  // set by the worker once it found a file to repair
        uint64_t noticeMs = 0;  // when the overlays were last told; 0 = they show nothing
    };
    RecoveryRun recovery_;
};

}  // namespace ce::engine

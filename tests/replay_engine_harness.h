// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The engine over scripted helper children that record every call: shared by the replay buffer and the stream command
// tests. Nothing spawns, registers a hotkey or opens a window.
#pragma once

#include <gtest/gtest.h>

#include "common/ipc/shared_defs.h"
#include "engine_runtime_harness.h"
#include "include/cengine/cengine.h"
#include "runtime/core/runtime_internal.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace replay_engine_test {
using namespace ce::engine;
using namespace engine_runtime_test;
using ce::runtime::HostChild;

constexpr const char* kClipPath = "D:\\Captures\\replay_1.mp4";

// What the fake children did and what the fake media published. The harness's own fake is final and records no
// notification, so the replay tests bring the little they need beyond it: the clip slot and the notification type.
struct ReplayScript {
    std::mutex mutex;
    std::vector<std::string> calls;
    std::map<HostChild, bool> present;
    std::atomic<bool> live{false};
    std::atomic<bool> injectStartFails{false};  // the inject endpoint refuses the recording start
    std::atomic<bool> saveOnStop{false};        // the media finishes a clip while its stop waits for it
    // Run on the engine thread at the end of every Service, after the tick's recovery sample ran: a test uses it to
    // act inside the window between a crash being processed and the next tick's commands.
    std::function<void()> afterService;
    std::vector<uint64_t> retired;
    uint32_t finalizing = 0;
    uint32_t saveSeq = 0;
    int32_t saveStatus = CE_OK;
    uint32_t saveDegraded = 0;
    std::string savePath;

    void Record(std::string call) {
        std::lock_guard<std::mutex> lock(mutex);
        calls.push_back(std::move(call));
    }
    bool Called(const std::string& call) {
        std::lock_guard<std::mutex> lock(mutex);
        return std::find(calls.begin(), calls.end(), call) != calls.end();
    }
    // A finished clip: the media writes status, degraded flags and path, then publishes the sequence.
    void PublishSave(uint32_t publishedSeq, int32_t publishedStatus, const std::string& publishedPath) {
        std::lock_guard<std::mutex> lock(mutex);
        saveSeq = publishedSeq;
        saveStatus = publishedStatus;
        savePath = publishedPath;
    }
    // The clip the media was already writing when the stop arrived: it is published as the stop is answered.
    void PublishSaveOnStop() {
        std::lock_guard<std::mutex> lock(mutex);
        saveSeq += 2;
        savePath = kClipPath;
    }
};

class ReplayChildren final : public ce::runtime::HostChildren {
public:
    explicit ReplayChildren(std::shared_ptr<ReplayScript> script) : script_(std::move(script)) {}

    bool Ensure(HostChild child, uint32_t) override {
        Record("ensure-" + Name(child));
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->present[child] = true;
        return true;
    }
    bool Ready(HostChild child) const override { return Present(child); }
    bool Present(HostChild child) const override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        const auto it = script_->present.find(child);
        return it != script_->present.end() && it->second;
    }
    bool Running(HostChild child) const override { return Present(child); }
    bool Send(HostChild child, ProcessCommand command, const char*, ProcessResponse* response, uint32_t) override {
        Record("send-" + Name(child) + "-" + std::to_string(static_cast<int>(command)));
        if (!Present(child))
            return false;
        const bool refuseStart =
            child == HostChild::Inject && command == ProcessCommand::StartRecording && script_->injectStartFails.load();
        if (response)
            *response = refuseStart ? ProcessResponse::Error : ProcessResponse::Ack;
        return true;
    }
    void SendToAll(ProcessCommand command) override {
        Record("send-all-" + std::to_string(static_cast<int>(command)));
    }
    void RetireMedia(uint64_t recordingRequest) override {
        Record("retire-media");
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->retired.push_back(recordingRequest);
        if (script_->present[HostChild::Media])
            ++script_->finalizing;
        script_->present[HostChild::Media] = false;
    }
    std::vector<ce::runtime::FinalizedMedia> CollectFinalizedMedia() override { return {}; }
    uint32_t FinalizingCount() const override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        return script_->finalizing;
    }
    ce::ipc::CommandOutcome StopRecording(HostChild child, uint32_t) override {
        Record("stop-" + Name(child));
        if (child == HostChild::Media && script_->saveOnStop.exchange(false))
            script_->PublishSaveOnStop();
        return ce::ipc::CommandOutcome::Accepted;
    }
    void Service(ce::runtime::AuxiliaryServices, const std::function<void()>& beforeRecovery) override {
        if (beforeRecovery)
            beforeRecovery();
        std::function<void()> after;
        {
            std::lock_guard<std::mutex> lock(script_->mutex);
            after = script_->afterService;
        }
        if (after)
            after();
    }
    void ReconfigureServices(ce::runtime::AuxiliaryServices) override { Record("reconfigure"); }
    bool StopSensorsForSetup() override { return true; }
    void ResumeSensorsAfterSetup() override {}
    bool Shutdown() override {
        Record("shutdown");
        return true;
    }
    ce::ipc::ControlResult PublishRecordingIntent(RecordingStartIntent intent) override {
        Record("intent-" + std::to_string(static_cast<int>(intent)));
        return {ce::ipc::ControlStatus::Ok, 0};
    }
    ce::ipc::ControlResult PublishRepairNotice(uint64_t expiry) override {
        Record(expiry != 0 ? "repair-notice" : "repair-notice-over");
        return {};
    }
    ce::ipc::ControlResult PublishNotification(OverlayNotificationType type, uint64_t) override {
        Record("notify-" + std::to_string(static_cast<int>(type)));
        return {};
    }
    ce::ipc::ControlResult ReadRecordingHealth(ce::ipc::RecordingHealthObservation& observation) override {
        observation = {};
        observation.live = script_->live.load();  // no live stamp: never stale against the start
        std::lock_guard<std::mutex> lock(script_->mutex);
        observation.replaySaveSeq = script_->saveSeq;
        observation.replaySaveStatus = script_->saveStatus;
        observation.replaySaveDegradedFlags = script_->saveDegraded;
        observation.replaySavedPath = script_->savePath;
        return {};
    }
    void ClearMediaFailure(uint32_t, bool) override {}
    ce::ipc::InjectControlChannel InjectChannel() const override { return ce::ipc::InjectControlChannel(); }

private:
    void Record(std::string call) { script_->Record(std::move(call)); }
    static std::string Name(HostChild child) {
        switch (child) {
            case HostChild::Inject:
                return "inject";
            case HostChild::Media:
                return "media";
            case HostChild::Logger:
                return "logger";
            case HostChild::Sensors:
                return "sensors";
        }
        return "?";
    }
    std::shared_ptr<ReplayScript> script_;
};

// An engine over the fake settings and the children above, assembled through the runtime's own test seam.
struct ReplayEngine {
    std::shared_ptr<SettingsScript> settings = std::make_shared<SettingsScript>();
    std::shared_ptr<ReplayScript> children = std::make_shared<ReplayScript>();
    std::function<std::vector<RecoveredRecordingInfo>(const volatile long* cancel, const std::function<void()>& repairing)>
        recover;  // null: no recovery

    // The runtime over these fakes, once it reached READY (nullptr when it did not start).
    std::unique_ptr<Runtime> Start() {
        RuntimeParts parts;
        parts.options.features = CE_FEATURE_WATCH_SETTINGS;
        auto script = children;
        parts.makeChildren = [script](void (*)(), bool (*)()) {
            return std::unique_ptr<ce::runtime::HostChildren>(std::make_unique<ReplayChildren>(script));
        };
        parts.settings = std::make_unique<FakeSettings>(settings);
        parts.recoverRecordings = recover;
        ce_status_t status = CE_E_INTERNAL;
        std::unique_ptr<Runtime> runtime = RuntimeFactory::Assemble(std::move(parts), &status);
        EXPECT_EQ(status, CE_OK);
        if (runtime)
            EXPECT_TRUE(WaitFor(*runtime, [](const ce_event_t& e) { return IsRuntimeState(e, CE_RUNTIME_READY); }));
        return runtime;
    }
};

inline std::string SaveSendCall() {
    return "send-media-" + std::to_string(static_cast<int>(ProcessCommand::SaveReplay));
}

inline std::string InactiveNoticeCall() {
    return "notify-" + std::to_string(static_cast<int>(OverlayNotificationType::ReplayBufferInactive));
}

inline std::string FinalizingNoticeCall() {
    return "notify-" + std::to_string(static_cast<int>(OverlayNotificationType::RecordingFinalizing));
}

// A RECORDING_STATE matcher: the state and the mode it names.
inline std::function<bool(const ce_event_t&)> RecordingState(int32_t state, int32_t mode) {
    return [state, mode](const ce_event_t& e) {
        return e.type == CE_EVENT_RECORDING_STATE && e.data.recording.state == state &&
               e.data.recording.mode == mode;
    };
}

inline std::function<bool(const ce_event_t&)> Completion(uint64_t request) {
    return [request](const ce_event_t& e) { return e.type == CE_EVENT_COMMAND_COMPLETED && e.request == request; };
}

// Starts the replay buffer and waits until the engine publishes it live.
inline bool StartAndWaitReplayLive(ReplayEngine& engine, Runtime& runtime) {
    engine.children->live = true;
    if (runtime.Submit(Make(CommandKind::StartRecording, CE_MODE_REPLAY_BUFFER)).status != CE_OK)
        return false;
    return WaitFor(runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)).has_value();
}

}  // namespace replay_engine_test

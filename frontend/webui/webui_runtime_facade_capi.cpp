// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The production RuntimeFacade: translates the public C API into plain data for the routes (llm-wiki/webui.md,
// invariant 2). Every call is a C API call on the server's worker thread, never on a capture or encode thread.
#include "frontend/webui/webui_runtime_facade_capi.h"

#include "frontend/app/desktop_user_open.h"

#include <memory>

namespace ce::frontend::webui {
namespace {

RecordingState MapRecordingState(int32_t state) {
    switch (state) {
        case CE_RECORDING_STARTING:
            return RecordingState::Starting;
        case CE_RECORDING_LIVE:
            return RecordingState::Live;
        case CE_RECORDING_STOPPING:
            return RecordingState::Stopping;
        default:
            return RecordingState::Idle;
    }
}

RecordingMode MapRecordingMode(int32_t mode) {
    switch (mode) {
        case CE_MODE_VIDEO:
            return RecordingMode::Video;
        case CE_MODE_AUDIO_ONLY:
            return RecordingMode::Audio;
        case CE_MODE_REPLAY_BUFFER:
            return RecordingMode::ReplayBuffer;
        default:
            return RecordingMode::None;
    }
}

CommandResult FromAdmission(ce_status_t status, ce_request_t request) {
    CommandResult result;
    if (status == CE_OK) {
        result.outcome = CommandOutcome::Accepted;
        result.request = request;
        return result;
    }
    if (status == CE_E_UNSUPPORTED) {
        result.outcome = CommandOutcome::Unavailable;
        result.message = "This action is not available in this build.";
        return result;
    }
    result.outcome = CommandOutcome::Rejected;
    const char* text = ce_status_string(status);
    result.message = text ? text : "CaptureEngine cannot do that right now.";
    return result;
}

}  // namespace

// The adapter keeps the raw handle, not a wrapper: the server may outlive the runtime by one frame, and the C
// ABI answers a stale handle with CE_E_INVALID_ARGUMENT instead of touching freed memory.
class CapiRuntimeFacade final : public RuntimeFacade {
public:
    explicit CapiRuntimeFacade(ce_runtime_t* runtime) : runtime_(runtime) {}

    bool GetStatus(StatusSnapshot& out) override {
        if (!runtime_)
            return false;
        ce_status_info_t info{};
        info.struct_size = sizeof(info);
        if (ce_runtime_get_status(runtime_, &info) != CE_OK)
            return false;
        out.runtime_state = info.runtime_state;
        out.recording_state = info.recording_state;
        out.recording_mode = info.recording_mode;
        out.recording_id = info.recording_id;
        out.helpers_ready = info.helpers_ready;
        out.finalizing_count = info.finalizing_count;
        out.settings_revision = info.settings_revision;
        out.recording.state = MapRecordingState(info.recording_state);
        out.recording.mode = MapRecordingMode(info.recording_mode);
        // The per-recording telemetry of the API 2.3 plan (elapsed, bytes, bitrate, dropped frames, replay fill,
        // output free space) is not part of the shipped status struct yet; the page shows an em dash for it
        // rather than a fabricated zero, so the fields stay at 0 and the JSON marks the source as unknown.
        return true;
    }

    bool GetTarget(TargetSnapshot& out) override {
        // ce_runtime_get_target is part of the API 2.3 plan and not exported yet: nothing is hooked, which is
        // exactly what a false result means.
        (void)out;
        return false;
    }

    std::vector<HealthEntry> GetHealth() override {
        std::vector<HealthEntry> health;
        if (!runtime_)
            return health;
        ce_status_info_t info{};
        info.struct_size = sizeof(info);
        if (ce_runtime_get_status(runtime_, &info) != CE_OK)
            return health;
        const bool media = (info.helpers_ready & CE_HELPER_MEDIA) != 0;
        health.push_back(HealthEntry{"media", media, media ? "Capture services ready" : "Capture services starting"});
        return health;
    }

    CommandResult StartRecording(RecordingMode mode) override {
        ce_request_t request = 0;
        const ce_status_t status = ce_recording_start(runtime_, ToApiMode(mode), "web ui", &request);
        return FromAdmission(status, request);
    }

    CommandResult StopRecording() override {
        ce_request_t request = 0;
        const ce_status_t status = ce_recording_stop(runtime_, "web ui", &request);
        return FromAdmission(status, request);
    }

    CommandResult ToggleRecording(RecordingMode mode) override {
        ce_request_t request = 0;
        const ce_status_t status = ce_recording_toggle(runtime_, ToApiMode(mode), "web ui", &request);
        return FromAdmission(status, request);
    }

    CommandResult SaveReplay() override {
        ce_request_t request = 0;
        const ce_status_t status = ce_replay_save(runtime_, "web ui", &request);
        return FromAdmission(status, request);
    }

    CommandResult TakeScreenshot() override {
        ce_request_t request = 0;
        const ce_status_t status = ce_screenshot_take(runtime_, &request);
        return FromAdmission(status, request);
    }

    CommandResult ToggleOverlay() override {
        ce_request_t request = 0;
        const ce_status_t status = ce_overlay_toggle(runtime_, &request);
        return FromAdmission(status, request);
    }

    CommandResult ToggleBenchmark() override {
        ce_request_t request = 0;
        const ce_status_t status = ce_benchmark_toggle(runtime_, &request);
        return FromAdmission(status, request);
    }

    CommandResult LaunchTarget(std::string_view command) override {
        // A launch takes a command the user chose, and this process may run with the administrator token: starting a
        // user-writable program here would be a privilege escalation (llm-wiki/webui.md, invariant 4). Until the
        // desktop-user agent exists, an elevated tray refuses the action and says so; an ordinary one is the user,
        // so ce_target_launch starts it at the same integrity level the game would get.
        if (ce::frontend::IsProcessElevated()) {
            CommandResult refused;
            refused.outcome = CommandOutcome::Unavailable;
            refused.message = "Launching from an elevated CaptureEngine is not available yet.";
            return refused;
        }
        ce_request_t request = 0;
        const std::string text(command);
        const ce_status_t status = ce_target_launch(runtime_, text.c_str(), &request);
        return FromAdmission(status, request);
    }

private:
    static int32_t ToApiMode(RecordingMode mode) {
        switch (mode) {
            case RecordingMode::Video:
                return CE_MODE_VIDEO;
            case RecordingMode::Audio:
                return CE_MODE_AUDIO_ONLY;
            case RecordingMode::ReplayBuffer:
                return CE_MODE_REPLAY_BUFFER;
            case RecordingMode::None:
                break;
        }
        return CE_MODE_VIDEO;
    }

    ce_runtime_t* runtime_ = nullptr;
};

std::unique_ptr<RuntimeFacade> MakeCapiRuntimeFacade(ce_runtime_t* runtime) {
    return std::make_unique<CapiRuntimeFacade>(runtime);
}

}  // namespace ce::frontend::webui

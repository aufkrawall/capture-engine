// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The production RuntimeFacade: translates the public C API into plain data for the routes (llm-wiki/webui.md,
// invariant 2). Every call is a C API call on the server's worker thread, never on a capture or encode thread.
#include "frontend/webui/webui_runtime_facade_capi.h"

#include "frontend/app/desktop_user_open.h"
#include "frontend/webui/webui_health.h"

#include <chrono>
#include <memory>
#include <string>
#include <utility>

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
    CapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file)
        : runtime_(runtime), settings_file_(std::move(settings_file)) {}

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
        HealthFacts facts;
        facts.helpers_ready = info.helpers_ready;
        facts.runtime_ready = info.runtime_state == CE_RUNTIME_READY;
        ReadSetup(facts);
        out.health = DescribeHealth(facts);
        return true;
    }

    bool GetTarget(TargetSnapshot& out) override {
        // ce_runtime_get_target is part of the API 2.3 plan and not exported yet: nothing is hooked, which is
        // exactly what a false result means.
        (void)out;
        return false;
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

    CommandResult OpenSettingsFile() override {
        // The tray's "Open config": a path this instance owns, opened through the desktop shell as the person at the
        // desktop (OpenForDesktopUser), so an elevated tray never starts the editor with its own token.
        CommandResult result;
        if (settings_file_.empty()) {
            result.message = "The settings file is not known to this window.";
            return result;
        }
        const OpenResult opened = OpenForDesktopUser(settings_file_);
        if (!opened.opened) {
            result.outcome = CommandOutcome::Rejected;
            result.message = "The settings file could not be opened.";
            return result;
        }
        result.outcome = CommandOutcome::Accepted;
        return result;
    }

private:
    // The platform setup asks Windows (service manager, driver store, Run key and task scheduler), which is too slow
    // for a 4 Hz status sample: it is read at most every five seconds and the last answer is reused in between.
    void ReadSetup(HealthFacts& facts) {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        if (setup_read_ms_ < 0 || now_ms - setup_read_ms_ >= kSetupRefreshMs) {
            setup_read_ms_ = now_ms;
            ce_setup_status_t setup{};
            setup.struct_size = sizeof(setup);
            setup_known_ = ce_setup_get_status(runtime_, &setup) == CE_OK;
            if (setup_known_)
                setup_ = setup;
        }
        facts.setup_known = setup_known_;
        if (!setup_known_)
            return;
        facts.sensor_driver_installed = setup_.sensor_driver_installed != 0;
        facts.sensor_driver_offer = setup_.sensor_driver_offer != 0;
        facts.elevation_service_state = setup_.elevation_service_state;
        facts.elevation_service_preferred = setup_.elevation_service_preferred != 0;
        facts.client_autostart = setup_.client_autostart != 0;
    }

    static constexpr int64_t kSetupRefreshMs = 5000;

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
    std::wstring settings_file_;
    ce_setup_status_t setup_{};
    bool setup_known_ = false;
    int64_t setup_read_ms_ = -1;
};

std::unique_ptr<RuntimeFacade> MakeCapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file) {
    return std::make_unique<CapiRuntimeFacade>(runtime, std::move(settings_file));
}

}  // namespace ce::frontend::webui

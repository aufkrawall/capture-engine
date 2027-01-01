// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The production RuntimeFacade: translates the public C API into plain data for the routes (llm-wiki/webui.md,
// invariant 2). Every call is a C API call on the server's worker thread, never on a capture or encode thread.
#include "frontend/webui/webui_runtime_facade_capi.h"

#include "frontend/agent/agent_link.h"
#include "frontend/app/desktop_user_open.h"
#include "frontend/webui/webui_health.h"
#include "frontend/webui/webui_hotkey_api.h"
#include "frontend/webui/webui_launch.h"
#include "frontend/webui/webui_runtime_facade_internal.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace ce::frontend::webui {
namespace {

// The route's bound and the ABI's are one number: webui_hotkey_routes.cpp refuses a wait over hotkey_api::kMaxTimeoutMs
// before the C API is asked, so a drift between the two would publish a limit that neither of them enforces.
static_assert(hotkey_api::kMaxTimeoutMs == CE_HOTKEY_CAPTURE_TIMEOUT_MAX_MS,
              "the hotkey capture route and the ABI share one longest wait");

// The tray's own integrity, asked per launch (webui_launch.h): elevation does not change while the process runs, but
// the answer is this process's current token rather than a value captured at construction.
TrayIntegrity CurrentTrayIntegrity() {
    return ::ce::frontend::IsProcessElevated() ? TrayIntegrity::Elevated : TrayIntegrity::DesktopUser;
}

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
        case CE_MODE_STREAM:
            return RecordingMode::Stream;
        default:
            return RecordingMode::None;
    }
}

int32_t ToApiSetupAction(SetupAction action) {
    switch (action) {
        case SetupAction::AutostartOn:
            return CE_SETUP_CLIENT_AUTOSTART_ON;
        case SetupAction::AutostartOff:
            return CE_SETUP_CLIENT_AUTOSTART_OFF;
        case SetupAction::LaunchElevatedOn:
            return CE_SETUP_LAUNCH_ELEVATED_ON;
        case SetupAction::LaunchElevatedOff:
            return CE_SETUP_LAUNCH_ELEVATED_OFF;
        case SetupAction::ElevationServiceInstall:
            return CE_SETUP_ELEVATION_SERVICE_INSTALL;
        case SetupAction::ElevationServiceRemove:
            return CE_SETUP_ELEVATION_SERVICE_REMOVE;
        case SetupAction::SensorDriverInstall:
            return CE_SETUP_SENSOR_DRIVER_INSTALL;
        case SetupAction::SensorDriverUninstall:
            return CE_SETUP_SENSOR_DRIVER_UNINSTALL;
    }
    return 0;  // no action code: the runtime refuses it
}

ElevationServiceState MapElevationServiceState(int32_t state) {
    switch (state) {
        case 0:
            return ElevationServiceState::Absent;
        case 1:
            return ElevationServiceState::Installed;
        case 2:
            return ElevationServiceState::Running;
        default:
            return ElevationServiceState::Unknown;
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
    result.message = text ? text : "Capture Engine cannot do that right now.";
    return result;
}

}  // namespace

// The adapter keeps the raw handle, not a wrapper: the server may outlive the runtime by one frame, and the C
// ABI answers a stale handle with CE_E_INVALID_ARGUMENT instead of touching freed memory.
class CapiRuntimeFacade final : public RuntimeFacade {
public:
    CapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file, agent::AgentLink* agent)
        : runtime_(runtime), settings_file_(std::move(settings_file)), launch_(CurrentTrayIntegrity) {
        launch_.as_this_user = [this](std::string_view command) { return LaunchAsThisUser(command); };
        launch_.agent = agent;
    }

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
        // A reading of 0 is "not measured" in the ABI, and the page shows an em dash for it instead of a zero that
        // would claim a recording which is not running.
        if (info.recording_elapsed_us > 0)
            out.recording.elapsed_ms = info.recording_elapsed_us / 1000;
        if (info.recording_bytes != 0)
            out.recording.bytes = info.recording_bytes;
        if (info.recording_bitrate_kbps != 0)
            out.recording.bitrate_kbps = info.recording_bitrate_kbps;
        // The two frame counters are the exception: a healthy live recording drops and repeats nothing, so its zero is
        // a measurement and must reach the page as one. Outside a live session the ABI's zero means "not measured".
        if (out.recording.state == RecordingState::Live) {
            out.recording.dropped_frames = info.video_frames_dropped;
            out.recording.repeated_frames = info.video_frames_repeated;
            out.recording.audio_warnings = info.recording_audio_warnings;
        }
        if (info.replay_fill_permille != 0)
            out.recording.replay_fill_permille = info.replay_fill_permille;
        if (info.output_free_bytes != 0)
            out.output_free_bytes = info.output_free_bytes;
        out.streaming_available = info.streaming_available != 0;
        out.gpu_scheduling_stuck = info.gpu_scheduling_stuck != 0;
        out.recording_repair = info.recording_repair;
        HealthFacts facts;
        facts.helpers_ready = info.helpers_ready;
        facts.runtime_ready = info.runtime_state == CE_RUNTIME_READY;
        ReadSetup(facts);
        out.health = DescribeHealth(facts);
        return true;
    }

    bool GetTarget(TargetSnapshot& out) override {
        if (!runtime_)
            return false;
        ce_target_info_t info{};
        info.struct_size = sizeof(info);
        // CE_E_NOT_FOUND means nothing is hooked, which is what a false result tells the routes.
        if (ce_runtime_get_target(runtime_, &info) != CE_OK)
            return false;
        out.pid = info.pid;
        out.process_name = info.process_name;
        out.profile_name = info.profile_name;
        out.graphics_api = info.graphics_api;
        out.fg_kind = info.fg_kind;
        out.fg_factor = info.fg_factor;
        out.fps_milli = info.fps_milli;
        out.injected = info.injected != 0;
        out.overlay_visible = info.overlay_visible != 0;
        out.benchmark_active = info.benchmark_active != 0;
        return true;
    }

    std::vector<TargetSnapshot> RecentTargets() override {
        std::vector<TargetSnapshot> out;
        if (!runtime_)
            return out;
        constexpr uint32_t kCapacity = 32;
        std::vector<ce_target_info_t> items(kCapacity);
        for (ce_target_info_t& item : items)
            item.struct_size = sizeof(item);
        uint32_t count = 0;
        if (ce_runtime_get_recent_targets(runtime_, items.data(), sizeof(ce_target_info_t), kCapacity, &count) != CE_OK)
            return out;
        for (uint32_t index = 0; index < count && index < kCapacity; ++index) {
            const ce_target_info_t& info = items[index];
            TargetSnapshot target;
            target.pid = info.pid;
            target.process_name = info.process_name;
            target.profile_name = info.profile_name;
            target.graphics_api = info.graphics_api;
            target.fg_kind = info.fg_kind;
            target.fg_factor = info.fg_factor;
            target.fps_milli = info.fps_milli;
            target.injected = info.injected != 0;
            target.overlay_visible = info.overlay_visible != 0;
            target.benchmark_active = info.benchmark_active != 0;
            out.push_back(std::move(target));
        }
        return out;
    }

    // The two event members of the seam: the app's loop queues what the runtime told it, the server's own thread
    // drains. The queue is bounded so a page that is gone cannot make this grow; the oldest event goes first, because
    // the newest is the one a page acts on and the status frame restores everything a dropped notice carried.
    void QueueRuntimeEvent(RuntimeEvent event) override {
        std::lock_guard<std::mutex> lock(event_mutex_);
        if (events_.size() >= kMaxQueuedEvents)
            events_.pop_front();
        events_.push_back(std::move(event));
    }

    void DrainRuntimeEvents(std::vector<RuntimeEvent>& out) override {
        std::lock_guard<std::mutex> lock(event_mutex_);
        for (RuntimeEvent& event : events_)
            out.push_back(std::move(event));
        events_.clear();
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

    // The one launch route: who performs it depends on this process's integrity, and webui_launch.h owns that
    // decision. ce_target_launch stays the ordinary path because it starts the game suspended and hooks it before it
    // runs; an elevated tray hands the command to the desktop-user agent instead (invariant 3).
    CommandResult LaunchTarget(std::string_view command) override {
        return ::ce::frontend::webui::LaunchTarget(launch_, command);
    }
    void SetAgentLink(agent::AgentLink* link) override { launch_.agent = link; }
    // The one place the link is kept, so the routes that ask the agent themselves read the same pointer a launch does.
    agent::AgentLink* Agent() override { return launch_.agent; }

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

    bool ReadPlatformSetup(SetupSnapshot& out) override {
        ce_setup_status_t setup{};
        setup.struct_size = sizeof(setup);
        if (!runtime_ || ce_setup_get_status(runtime_, &setup) != CE_OK)
            return false;
        out.autostart = setup.client_autostart != 0;
        out.launch_elevated = setup.launch_elevated != 0;
        out.process_elevated = ::ce::frontend::IsProcessElevated();
        out.elevation_service = MapElevationServiceState(setup.elevation_service_state);
        out.elevation_service_preferred = setup.elevation_service_preferred != 0;
        out.sensor_driver_installed = setup.sensor_driver_installed != 0;
        // A page reads this after an action finished: Home's setup list must not keep its older answer beside it.
        setup_stale_.store(true, std::memory_order_relaxed);
        return true;
    }

    CommandResult RequestPlatformSetup(SetupAction action) override {
        const int32_t code = ToApiSetupAction(action);
        ce_request_t request = 0;
        const ce_status_t status = ce_setup_request(runtime_, code, &request);
        if (runtime_) {
            const std::string line = "[WebUi] Setup action " + std::to_string(code) +
                                     (status == CE_OK ? " requested (request=" + std::to_string(request) + ")"
                                                      : std::string(" not admitted: ") + ce_status_string(status));
            ce_runtime_log(runtime_, status == CE_OK ? CE_LOG_INFO : CE_LOG_WARN, line.c_str());
        }
        return FromAdmission(status, request);
    }

    SettingsDocument DescribeSettings() override { return detail::DescribeSettingsCapi(runtime_); }
    SettingsDocument SnapshotSettings() override { return detail::SnapshotSettingsCapi(runtime_); }
    SettingsDocument ParseSettingsImport(std::string_view ini) override {
        return detail::ParseSettingsImportCapi(runtime_, ini);
    }
    bool ResolveSettingsPaths(SettingsPaths& out) override { return detail::ResolveSettingsPathsCapi(runtime_, out); }
    SettingsApplyResult ApplySettings(const SettingsChange& change) override {
        return detail::ApplySettingsCapi(runtime_, change.base_revision, {change});
    }
    SettingsApplyResult ApplySettingsTogether(uint64_t base_revision,
                                              const std::vector<SettingsChange>& changes) override {
        return detail::ApplySettingsCapi(runtime_, base_revision, changes);
    }
    SettingsApplyResult RemoveProfile(std::string_view name, uint64_t base_revision) override {
        return detail::RemoveProfileCapi(runtime_, name, base_revision);
    }
    SettingsApplyResult ReplaceProfile(std::string_view old_name, const SettingsChange& replacement,
                                       uint64_t base_revision) override {
        return detail::ReplaceProfileCapi(runtime_, old_name, replacement, base_revision);
    }
    PreviewImage RenderOverlayPreview(uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft) override {
        return detail::RenderOverlayPreviewCapi(runtime_, sample, width, height, draft);
    }
    std::vector<CameraEntry> EnumerateCameras() override { return detail::EnumerateCamerasCapi(); }
    DeviceInventory EnumerateDevices() override { return detail::EnumerateDevicesCapi(); }
    std::string ReadSensorTimes() override { return detail::ReadSensorTimesCapi(runtime_); }
    AudioLevels ReadAudioLevels() override { return audio_levels_.Read(); }
    ListenOutcome ListenToMicrophone(std::string_view id) override {
        const ListenOutcome outcome = audio_levels_.Listen(id);
        if (runtime_ && outcome != ListenOutcome::Stopped) {
            ce_runtime_log(runtime_, outcome == ListenOutcome::Listening ? CE_LOG_INFO : CE_LOG_WARN,
                           outcome == ListenOutcome::Listening ? "[WebUi] Microphone test started"
                           : outcome == ListenOutcome::Denied  ? "[WebUi] Microphone test refused by Windows privacy settings"
                                                               : "[WebUi] Microphone test could not open the microphone");
        }
        return outcome;
    }
    PreviewImage RenderCameraPreview(std::string_view device, uint32_t width, uint32_t height) override {
        return detail::RenderCameraPreviewCapi(runtime_, device, width, height);
    }

    HotkeyCaptureResult BeginHotkeyCapture(uint32_t timeout_ms) override {
        HotkeyCaptureResult result;
        if (!runtime_)
            return result;
        ce_request_t request = 0;
        const ce_status_t status = ce_hotkey_capture_begin(runtime_, timeout_ms, &request);
        if (status == CE_OK) {
            result.outcome = HotkeyCaptureOutcome::Started;
            result.request = request;
            // What the runtime will wait, not what was asked: 0 selected CE_HOTKEY_CAPTURE_TIMEOUT_DEFAULT_MS, and the
            // page's countdown has to be that number rather than the zero it sent.
            result.timeout_ms = timeout_ms == 0 ? CE_HOTKEY_CAPTURE_TIMEOUT_DEFAULT_MS : timeout_ms;
            return result;
        }
        result.message = ce_status_string(status);
        switch (status) {
            case CE_E_BUSY:
                // The ABI's own busy answer, kept apart from every other refusal so the page can show these words
                // instead of one the route made up.
                result.outcome = HotkeyCaptureOutcome::Busy;
                break;
            case CE_E_UNSUPPORTED:
                result.outcome = HotkeyCaptureOutcome::Unsupported;
                break;
            default:
                result.outcome = HotkeyCaptureOutcome::Unavailable;
                break;
        }
        return result;
    }

    HotkeyCaptureResult CancelHotkeyCapture() override {
        HotkeyCaptureResult result;
        if (!runtime_)
            return result;
        const ce_status_t status = ce_hotkey_capture_cancel(runtime_);
        if (status == CE_OK) {
            result.outcome = HotkeyCaptureOutcome::Canceled;
            return result;
        }
        // "Nothing was armed" is the answer a cancel gives rather than a failure of it: the ABI spells it
        // CE_E_INVALID_STATE, and a page that asks about a capture it did not see end needs that answer to be a 200.
        result.message = ce_status_string(status);
        switch (status) {
            case CE_E_INVALID_STATE:
                result.outcome = HotkeyCaptureOutcome::NotRunning;
                break;
            case CE_E_UNSUPPORTED:
                result.outcome = HotkeyCaptureOutcome::Unsupported;
                break;
            default:
                result.outcome = HotkeyCaptureOutcome::Unavailable;
                break;
        }
        return result;
    }

private:
    // The platform setup asks Windows (service manager, driver store, Run key and task scheduler), which is too slow
    // for a 4 Hz status sample: it is read at most every five seconds and the last answer is reused in between.
    void ReadSetup(HealthFacts& facts) {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        const bool stale = setup_stale_.exchange(false, std::memory_order_relaxed);
        if (stale || setup_read_ms_ < 0 || now_ms - setup_read_ms_ >= kSetupRefreshMs) {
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
    // What an unread queue may hold before the oldest event goes. The server drains it on every tick and the loop it
    // comes from runs at most a few events per second, so this only bounds a burst, never a session.
    static constexpr size_t kMaxQueuedEvents = 128;

    static int32_t ToApiMode(RecordingMode mode) {
        switch (mode) {
            case RecordingMode::Video:
                return CE_MODE_VIDEO;
            case RecordingMode::Audio:
                return CE_MODE_AUDIO_ONLY;
            case RecordingMode::ReplayBuffer:
                return CE_MODE_REPLAY_BUFFER;
            case RecordingMode::Stream:
                return CE_MODE_STREAM;
            case RecordingMode::None:
                break;
        }
        return CE_MODE_VIDEO;
    }

    // The runtime's own launch, reached only when this process is the user (webui_launch.h).
    CommandResult LaunchAsThisUser(std::string_view command) {
        ce_request_t request = 0;
        const std::string text(command);
        const ce_status_t status = ce_target_launch(runtime_, text.c_str(), &request);
        return FromAdmission(status, request);
    }

    ce_runtime_t* runtime_ = nullptr;
    std::wstring settings_file_;
    AudioLevelMeter audio_levels_;
    // Who performs a launch in this process (webui_launch.h), built once because it captures this facade.
    LaunchOptions launch_;
    ce_setup_status_t setup_{};
    bool setup_known_ = false;
    int64_t setup_read_ms_ = -1;
    std::atomic<bool> setup_stale_{false};  // a worker thread's setup read asks the loop thread to read again
    // The app's loop writes, the server's loop thread reads: one lock, nothing else shared.
    std::mutex event_mutex_;
    std::deque<RuntimeEvent> events_;
};

std::unique_ptr<RuntimeFacade> MakeCapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file,
                                                    agent::AgentLink* agent) {
    return std::make_unique<CapiRuntimeFacade>(runtime, std::move(settings_file), agent);
}

namespace {

// An ABI string, or nothing when the runtime carried none.
std::string Text(const char* text) {
    return text ? std::string(text) : std::string();
}

// The leaf name of an ABI path: the folder is the user's own business and does not belong in a page's sentence
// (frontend/app/runtime_notice.cpp words the tray's balloon on the same rule).
std::string LeafName(const char* path) {
    if (!path || path[0] == '\0')
        return {};
    const std::u8string leaf =
        std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path))).filename().u8string();
    return std::string(reinterpret_cast<const char*>(leaf.data()), leaf.size());
}

}  // namespace

bool FromRuntimeEvent(const ce_event_t& event, RuntimeEvent& out) {
    RuntimeEvent translated;
    switch (event.type) {
        case CE_EVENT_RECORDING_STATE:
            translated.kind = RuntimeEventKind::RecordingState;
            // The failure code is the recording-integrity outcome the app's own loop reads; a page shows the state the
            // runtime reports and keeps the recording's name out of it.
            translated.ok = event.data.recording.failure == 0;
            translated.state = RecordingStateName(MapRecordingState(event.data.recording.state));
            translated.mode = RecordingModeName(MapRecordingMode(event.data.recording.mode));
            translated.recording_id = event.data.recording.recording_id;
            translated.message = Text(event.message);
            break;
        case CE_EVENT_RECORDING_FINALIZED:
            translated.kind = RuntimeEventKind::RecordingFinalized;
            translated.ok = event.status == CE_OK;
            translated.recording_id = event.data.finalized.recording_id;
            translated.file = LeafName(event.data.finalized.output_path);
            translated.message = Text(event.message);
            break;
        case CE_EVENT_RECORDING_RECOVERED:
            translated.kind = RuntimeEventKind::RecordingRecovered;
            translated.ok = event.status == CE_OK;
            translated.recording_id = event.data.finalized.recording_id;
            translated.file = LeafName(event.data.finalized.output_path);
            translated.message = Text(event.message);
            break;
        case CE_EVENT_REPLAY_SAVED:
            translated.kind = RuntimeEventKind::ReplaySaved;
            translated.ok = event.status == CE_OK;
            translated.recording_id = event.data.finalized.recording_id;
            translated.file = LeafName(event.data.finalized.output_path);
            translated.message = Text(event.message);
            break;
        case CE_EVENT_SCREENSHOT:
            translated.kind = RuntimeEventKind::Screenshot;
            translated.ok = event.status == CE_OK;
            translated.file_count = event.data.screenshot.path_count;
            // One capture can write several files; the page shows the first and the count.
            if (event.data.screenshot.paths && event.data.screenshot.path_count > 0)
                translated.file = LeafName(event.data.screenshot.paths[0]);
            translated.message = Text(event.message);
            break;
        case CE_EVENT_HOTKEY_CAPTURED:
            translated.kind = RuntimeEventKind::HotkeyCaptured;
            translated.combo = Text(event.data.hotkey_captured.combo);
            break;
        case CE_EVENT_COMMAND_COMPLETED:
            // The answer to a request a page may be waiting for: a settings commit's write happens on the engine thread
            // after the apply route answered, so this is where a refused write reaches the page.
            translated.kind = RuntimeEventKind::CommandCompleted;
            translated.ok = event.status == CE_OK;
            translated.canceled = event.status == CE_E_CANCELED;
            translated.request = event.request;
            translated.message = Text(event.message);
            break;
        default:
            // Everything else is the tray's own business: a helper state, a runtime transition. The
            // page reads those from the status document.
            return false;
    }
    out = std::move(translated);
    return true;
}

}  // namespace ce::frontend::webui

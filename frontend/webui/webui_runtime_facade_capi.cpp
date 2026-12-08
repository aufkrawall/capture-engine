// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The production RuntimeFacade: translates the public C API into plain data for the routes (llm-wiki/webui.md,
// invariant 2). Every call is a C API call on the server's worker thread, never on a capture or encode thread.
#include "frontend/webui/webui_runtime_facade_capi.h"

#include "frontend/agent/agent_link.h"
#include "frontend/app/desktop_user_open.h"
#include "frontend/webui/webui_health.h"
#include "frontend/webui/webui_hotkey_api.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_launch.h"
#include "frontend/webui/webui_settings_api.h"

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
    result.message = text ? text : "Capture Engine cannot do that right now.";
    return result;
}

// ---- Settings (webui_settings_api.h) -----------------------------------------------------

// The revision the runtime's settings are at, read from the status snapshot (a client-thread call, no lock the engine
// thread takes).
bool ReadSettingsRevision(ce_runtime_t* runtime, uint64_t& out) {
    if (!runtime)
        return false;
    ce_status_info_t info{};
    info.struct_size = sizeof(info);
    if (ce_runtime_get_status(runtime, &info) != CE_OK)
        return false;
    out = info.settings_revision;
    return true;
}

// Reads one of the API's JSON documents: the size is queried first and the exact buffer then receives the document
// with its terminator, which is the one buffer contract those writers share.
template <class Writer>
bool ReadJsonDocument(Writer&& writer, std::string& out) {
    size_t needed = 0;
    if (writer(nullptr, 0, &needed) != CE_OK || needed < 2)
        return false;
    out.assign(needed, '\0');
    if (writer(out.data(), out.size(), &needed) != CE_OK)
        return false;
    out.resize(needed - 1);  // the terminator is not part of the document
    return true;
}

// The diagnostics an import preview document carries, read out of the runtime's own bytes: the draft route decides
// between an accepted preview and a refused change on them, and the shape is webui_settings_api.h's.
std::vector<SettingsDiagnostic> ReadDocumentDiagnostics(const std::string& json) {
    std::vector<SettingsDiagnostic> diagnostics;
    JsonLimits limits;
    limits.max_bytes = json.size() + 1;
    limits.max_depth = 8;
    limits.max_values = 1u << 20;  // one per diagnostic; the byte cap bounds it
    JsonValue document;
    if (!ParseJson(json, document, limits).ok())
        return diagnostics;
    const JsonValue* entries = document.Member("diagnostics");
    if (!entries || entries->kind != JsonKind::Array)
        return diagnostics;
    for (const JsonValue& item : entries->items) {
        SettingsDiagnostic diagnostic;
        std::string severity;
        if (item.GetString("severity", severity))
            diagnostic.error = severity != "warning";
        item.GetString("key", diagnostic.key);
        item.GetString("message", diagnostic.message);
        diagnostics.push_back(std::move(diagnostic));
    }
    return diagnostics;
}

// "Section.key" split into the two names a settings edit takes. False when the address names no section.
bool SplitSettingAddress(std::string_view address, std::string& section, std::string& key) {
    const size_t dot = address.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= address.size())
        return false;
    section.assign(address.substr(0, dot));
    key.assign(address.substr(dot + 1));
    return true;
}

bool IsGlobalProfile(std::string_view profile) {
    return profile.empty() || profile == settings_api::kGlobalProfile;
}

// One diagnostic of the API as the route's wire contract names it: "Section.key" identifies the row, an empty key is
// shown in the apply bar. The store reports section and key separately, and its own narrative entries carry neither.
SettingsDiagnostic ToSettingsDiagnostic(const ce_settings_diagnostic_t& diagnostic) {
    SettingsDiagnostic entry;
    entry.error = diagnostic.severity != CE_DIAG_WARNING;
    const std::string section = diagnostic.section ? diagnostic.section : "";
    const std::string key = diagnostic.key ? diagnostic.key : "";
    if (section.empty()) {
        entry.key = key;
    } else if (key.empty() || key == section) {
        entry.key = section;
    } else {
        entry.key = section + "." + key;
    }
    entry.message = diagnostic.message ? diagnostic.message : "";
    return entry;
}

// The diagnostics of a refused commit, read before the edit is discarded.
std::vector<SettingsDiagnostic> ReadDiagnostics(ce_settings_edit_t* edit) {
    std::vector<SettingsDiagnostic> diagnostics;
    uint32_t count = 0;
    if (ce_settings_diagnostic_count(edit, &count) != CE_OK)
        return diagnostics;
    for (uint32_t index = 0; index < count; ++index) {
        ce_settings_diagnostic_t diagnostic{};
        if (ce_settings_get_diagnostic(edit, index, &diagnostic) != CE_OK)
            continue;
        diagnostics.push_back(ToSettingsDiagnostic(diagnostic));
    }
    return diagnostics;
}

// Queues one entry of a change set on the open edit. The global profile addresses the file's own sections, so an
// address is split into section and key; a profile's entries are qualified overrides inside its [Profile.<name>]
// section, which is the form the loader reads.
bool QueueSetting(ce_settings_edit_t* edit, std::string_view profile, const SettingEdit& item, bool remove) {
    std::string section;
    std::string key;
    if (IsGlobalProfile(profile)) {
        if (!SplitSettingAddress(item.key, section, key))
            return false;
    } else {
        section = "Profile.";
        section.append(profile);
        key = item.key;
    }
    return ce_settings_set(edit, section.c_str(), key.c_str(), remove ? nullptr : item.value.c_str()) == CE_OK;
}

// The [Overlay] entries of a pending change set as one open edit, which is the draft ce_overlay_render_preview takes
// as its `draft` argument, or nullptr when the page sent none. Only the Overlay section is queued: the renderer draws
// nothing else, and queueing another section's key would make a preview depend on a page it does not show. The caller
// discards the edit; a value the store refuses is skipped, because the preview would then show the saved value, which
// is the honest picture of a change that could never be applied.
ce_settings_edit_t* OpenOverlayDraft(ce_runtime_t* runtime, const std::vector<SettingEdit>& draft) {
    if (!runtime || draft.empty())
        return nullptr;
    ce_settings_edit_t* edit = nullptr;
    if (ce_settings_begin(runtime, &edit) != CE_OK || !edit)
        return nullptr;
    for (const SettingEdit& item : draft) {
        std::string section;
        std::string key;
        if (!SplitSettingAddress(item.key, section, key) || section != "Overlay")
            continue;
        ce_settings_set(edit, section.c_str(), key.c_str(), item.value.c_str());
    }
    return edit;
}

// The rows the runtime's answer claims have to fit the buffer it was handed, and fit it as whole rows: a route repacks
// `stride * height` bytes out of `pixels`, so an answer that claims more than the capacity it was given would turn the
// repack into a read past the end. `needed` is written on the fill as well, and the two cannot disagree either.
bool ImageFitsBuffer(const ce_image_t& image, size_t capacity) {
    if (image.width == 0 || image.height == 0)
        return false;
    if (image.stride < static_cast<size_t>(image.width) * 4)
        return false;
    const size_t rows = static_cast<size_t>(image.stride) * image.height;
    return rows <= capacity && image.needed <= capacity;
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
        }
        if (info.replay_fill_permille != 0)
            out.recording.replay_fill_permille = info.replay_fill_permille;
        if (info.output_free_bytes != 0)
            out.output_free_bytes = info.output_free_bytes;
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

    SettingsDocument DescribeSettings() override {
        SettingsDocument document;
        if (!runtime_)
            return document;
        // The revision belongs beside the schema array: the page compares it against the snapshot it already has.
        uint64_t revision = 0;
        if (!ReadSettingsRevision(runtime_, revision))
            return document;
        const auto describe = [](char* json, size_t capacity, size_t* needed) {
            return ce_settings_describe(json, capacity, needed);
        };
        if (!ReadJsonDocument(describe, document.json))
            return document;
        document.available = true;
        document.revision = revision;
        return document;
    }

    SettingsDocument SnapshotSettings() override {
        SettingsDocument document;
        if (!runtime_)
            return document;
        // The document carries its own revision, so this answer needs none beside it.
        if (!ReadJsonDocument(
                [this](char* json, size_t capacity, size_t* needed) {
                    return ce_settings_snapshot(runtime_, json, capacity, needed);
                },
                document.json))
            return document;
        document.available = true;
        return document;
    }

    SettingsDocument ParseSettingsImport(std::string_view ini) override {
        SettingsDocument document;
        if (!runtime_)
            return document;
        const std::string text(ini);
        if (!ReadJsonDocument(
                [this, &text](char* json, size_t capacity, size_t* needed) {
                    return ce_settings_parse_import(runtime_, text.data(), text.size(), json, capacity, needed);
                },
                document.json))
            return document;
        document.available = true;
        document.diagnostics = ReadDocumentDiagnostics(document.json);
        return document;
    }

    bool ResolveSettingsPaths(SettingsPaths& out) override {
        if (!runtime_)
            return false;
        ce_resolved_paths_t paths{};
        paths.struct_size = sizeof(paths);
        if (ce_settings_get_resolved_paths(runtime_, &paths) != CE_OK)
            return false;
        out.config_path = paths.config_path;
        out.output_dir = paths.output_dir;
        out.replay_dir = paths.replay_dir;
        out.screenshot_dir = paths.screenshot_dir;
        out.benchmark_dir = paths.benchmark_dir;
        out.session_log_dir = paths.session_log_dir;
        return true;
    }

    SettingsApplyResult ApplySettings(const SettingsChange& change) override {
        SettingsApplyResult result;
        uint64_t revision = 0;
        if (!ReadSettingsRevision(runtime_, revision)) {
            result.message = "The settings are not available right now.";
            return result;
        }
        if (change.base_revision != revision) {
            result.outcome = SettingsApplyOutcome::Conflict;
            result.revision = revision;
            return result;
        }
        ce_settings_edit_t* edit = nullptr;
        if (ce_settings_begin(runtime_, &edit) != CE_OK || !edit) {
            result.message = "The settings are not available right now.";
            return result;
        }
        bool queued = true;
        for (const SettingEdit& item : change.values)
            queued = queued && QueueSetting(edit, change.profile, item, /*remove=*/false);
        for (const std::string& address : change.removed)
            queued = queued && QueueSetting(edit, change.profile, SettingEdit{address, std::string()},
                                            /*remove=*/true);
        if (!queued) {
            // Nothing reaches a commit here, so the runtime's own reason becomes a refusal on the row it names, and
            // without one entry for the apply bar. 503 stays what the contract means by it: a runtime with no store.
            result.diagnostics = ReadDiagnostics(edit);
            ce_settings_discard(edit);
            if (result.diagnostics.empty()) {
                SettingsDiagnostic diagnostic;
                diagnostic.message = "The change could not be prepared.";
                result.diagnostics.push_back(std::move(diagnostic));
            }
            result.outcome = SettingsApplyOutcome::Refused;
            return result;
        }
        ce_request_t request = 0;
        const ce_status_t status = ce_settings_commit(edit, &request);
        if (status == CE_OK) {
            result.outcome = SettingsApplyOutcome::Applied;
            result.request = request;
            // A commit publishes a revision only when the file's text changes: removing a key the file does not store
            // is admitted and writes nothing, so base_revision + 1 would put the page's base one revision ahead of the
            // store and its next apply would answer a conflict nobody caused. The answer carries the revision the
            // store holds now; a commit that did write announces its own revision with the `settings` event, and a
            // read that fails keeps the base, which is behind the store and asks for a reload instead of skipping one.
            result.revision = change.base_revision;
            uint64_t published = 0;
            if (ReadSettingsRevision(runtime_, published))
                result.revision = published;
            return result;
        }
        result.diagnostics = ReadDiagnostics(edit);
        ce_settings_discard(edit);
        switch (status) {
            case CE_E_SETTINGS:
                result.outcome = SettingsApplyOutcome::Refused;
                break;
            case CE_E_CONFLICT:
                result.outcome = SettingsApplyOutcome::Conflict;
                if (ReadSettingsRevision(runtime_, revision))
                    result.revision = revision;
                break;
            default:
                result.outcome = SettingsApplyOutcome::Unavailable;
                result.message = "The settings file could not be written.";
                break;
        }
        return result;
    }

    PreviewImage RenderOverlayPreview(uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft) override {
        PreviewImage image;
        if (!runtime_)
            return image;
        // The sample codes are the ABI's, and a page cannot name one the renderer does not have.
        if (sample > static_cast<uint32_t>(CE_OVERLAY_SAMPLE_ENCODER_OVERLOAD)) {
            image.message = "That preview sample does not exist.";
            return image;
        }
        const int32_t code = static_cast<int32_t>(sample);
        // The draft edit has to live across both calls, because the renderer resolves the pending values itself. A
        // draft the store refuses to open would otherwise preview the saved values and claim they are the page's edit.
        ce_settings_edit_t* draft_edit = OpenOverlayDraft(runtime_, draft);
        if (!draft.empty() && !draft_edit) {
            image.message = "The settings are not available right now.";
            return image;
        }
        // Two calls, the buffer contract ce_image_t states: a NULL pixel buffer answers `needed` and renders nothing,
        // and the second call fills the buffer the first one sized.
        ce_image_t query{};
        query.struct_size = sizeof(query);
        ce_status_t status = ce_overlay_render_preview(runtime_, draft_edit, code, width, height, &query);
        if (status == CE_OK && query.needed != 0) {
            std::vector<uint8_t> pixels(query.needed, 0);
            ce_image_t filled{};
            filled.struct_size = sizeof(filled);
            filled.pixels = pixels.data();
            filled.capacity = pixels.size();
            status = ce_overlay_render_preview(runtime_, draft_edit, code, width, height, &filled);
            if (status == CE_OK) {
                image.available = true;
                image.width = filled.width;
                image.height = filled.height;
                image.stride = filled.stride;
                image.pixels = std::move(pixels);
            }
        }
        if (draft_edit)
            ce_settings_discard(draft_edit);
        if (!image.available && image.message.empty()) {
            const char* text = ce_status_string(status);
            image.message = text ? text : "This runtime has no overlay to preview.";
        }
        return image;
    }

    std::vector<CameraEntry> EnumerateCameras() override {
        std::vector<CameraEntry> cameras;
        // Two calls, the contract ce_enumerate_cameras states: a NULL item list with no capacity answers the count,
        // which includes a machine with no camera at all (count 0, CE_OK).
        uint32_t count = 0;
        const uint32_t item_size = static_cast<uint32_t>(sizeof(ce_camera_info_t));
        if (ce_enumerate_cameras(nullptr, item_size, 0, &count) != CE_OK || count == 0)
            return cameras;
        std::vector<ce_camera_info_t> rows(count);
        if (ce_enumerate_cameras(rows.data(), item_size, count, &count) != CE_OK)
            return cameras;
        // The second answer's count is the total the list holds now, and a camera plugged in between the two calls can
        // make it larger than the buffer that was filled: only the rows that fit are read.
        const size_t filled = count < rows.size() ? count : rows.size();
        cameras.reserve(filled);
        for (size_t index = 0; index < filled; ++index) {
            // The ABI terminates both fields (capi_text.cpp's CopyWholeField and CopyCutField), and a source without a
            // symbolic link is dropped by the enumeration, so every row here is a value the frame call takes.
            cameras.push_back(CameraEntry{std::string(rows[index].id), std::string(rows[index].name)});
        }
        return cameras;
    }

    PreviewImage RenderCameraPreview(std::string_view device, uint32_t width, uint32_t height) override {
        PreviewImage image;
        // The ABI's camera call takes no size: ce_camera_preview_frame answers the frame the device produces, and the
        // width, height and stride it writes are what the route publishes. The page's requested canvas is kept in this
        // seam because it is part of the wire contract, and it is deliberately not a scaling request: scaling here
        // would make the adapter a renderer.
        (void)width;
        (void)height;
        if (!runtime_)
            return image;
        // "" is the ABI's own word for the camera the settings name, and it is what the route sends for the
        // FaceCamera.device row's absent, empty or "default" value; every other text reaching this seam is the id the
        // route resolved the row's Windows name or id to (EnumerateCameras above).
        const std::string name(device);
        // Two calls, the buffer contract ce_image_t states: a NULL pixel buffer answers `needed` and fills nothing, and
        // the second call fills the buffer the first one sized. No edit is opened and no setting is read: a frame is a
        // read of a device.
        ce_image_t query{};
        query.struct_size = sizeof(query);
        ce_status_t status = ce_camera_preview_frame(runtime_, name.c_str(), &query);
        if (status == CE_OK) {
            if (query.needed == 0) {
                image.message = "The camera answered no picture.";
                return image;
            }
            // A device may report more than a preview carries (an 8K capture device, a virtual camera at 7680x4320):
            // the answer's geometry is the device's, so it is refused before the adapter allocates it, because the route
            // would then copy the same frame again. The published ceiling is this edge, and nothing larger is published.
            if (query.width > kMaxCameraPreviewEdge || query.height > kMaxCameraPreviewEdge) {
                image.message = "The camera answered a frame larger than a preview can carry.";
                return image;
            }
            std::vector<uint8_t> pixels(query.needed, 0);
            ce_image_t filled{};
            filled.struct_size = sizeof(filled);
            filled.pixels = pixels.data();
            filled.capacity = pixels.size();
            status = ce_camera_preview_frame(runtime_, name.c_str(), &filled);
            if (status == CE_OK) {
                if (!ImageFitsBuffer(filled, pixels.size())) {
                    // The answer claims a picture larger than the buffer it filled; publishing it would make the route
                    // read past the end, so it is this adapter's own refusal instead of a frame.
                    image.message = "The camera answered a frame that does not fit its own buffer.";
                    return image;
                }
                image.available = true;
                image.width = filled.width;
                image.height = filled.height;
                image.stride = filled.stride;
                image.pixels = std::move(pixels);
                return image;
            }
        }
        // The ABI's three answers, each named for the route, so the page can say what to do rather than "it failed": a
        // device that is not connected, a device a recording or the replay buffer owns, and a runtime with no camera
        // preview at all (which is every runtime today - the device unit behind the call has not landed).
        switch (status) {
            case CE_E_NOT_FOUND:
                image.refusal = PreviewRefusal::UnknownDevice;
                break;
            case CE_E_BUSY:
                image.refusal = PreviewRefusal::Busy;
                break;
            case CE_E_UNSUPPORTED:
                image.refusal = PreviewRefusal::Unsupported;
                break;
            default:
                break;
        }
        if (image.message.empty()) {
            const char* text = ce_status_string(status);
            image.message = text ? text : "";
        }
        return image;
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
    // Who performs a launch in this process (webui_launch.h), built once because it captures this facade.
    LaunchOptions launch_;
    ce_setup_status_t setup_{};
    bool setup_known_ = false;
    int64_t setup_read_ms_ = -1;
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
        default:
            // Everything else is the tray's own business: a helper state, a command answer, a runtime transition. The
            // page reads those from the status document.
            return false;
    }
    out = std::move(translated);
    return true;
}

}  // namespace ce::frontend::webui

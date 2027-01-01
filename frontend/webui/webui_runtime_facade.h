// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one narrow seam between the web server and the runtime (llm-wiki/webui.md, invariant 2).
//
// Routes never call the C API directly: they read a snapshot or issue a command through this interface, so
// every route has a test over an in-memory fake (tests/test_webui_routes.cpp) and the production adapter
// (webui_runtime_facade_capi.cpp) stays a thin translation of ABI types into plain data. The adapter runs
// on the server's worker threads, never on a capture, encode or hook thread.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_audio_levels.h"
#include "frontend/webui/webui_events.h"

namespace ce::frontend::agent {
// The desktop-user agent's session link, named by SetAgentLink below. Forward-declared so the facade header does not pull
// the agent's protocol in for a pointer it never dereferences.
class AgentLink;
}  // namespace ce::frontend::agent

namespace ce::frontend::webui {

// Mirrors CE_RECORDING_* / CE_MODE_* as a small closed set so the JSON keeps stable string names.
enum class RecordingState { Idle, Starting, Live, Stopping };
enum class RecordingMode { None, Video, ReplayBuffer, Audio, Stream };

// Every reading is optional: an absent one is a value the runtime did not measure (no recording, or a runtime that
// does not report it), and the status document sends it as null so the page shows an em dash instead of a zero.
struct RecordingSnapshot {
    RecordingState state = RecordingState::Idle;
    RecordingMode mode = RecordingMode::None;
    std::optional<int64_t> elapsed_ms;
    std::optional<uint64_t> bytes;
    std::optional<uint32_t> bitrate_kbps;
    std::optional<uint32_t> dropped_frames;
    std::optional<uint32_t> repeated_frames;
    std::optional<uint32_t> replay_fill_permille;  // 0..1000
    uint32_t audio_warnings = 0;                   // CE_AUDIO_WARNING_*; 0 outside a live recording
    std::string path;                              // last or current output file, leaf name used by the UI
};

struct TargetSnapshot {
    uint32_t pid = 0;
    std::string process_name;
    std::string profile_name;  // empty = global
    int32_t graphics_api = 0;  // CE_GRAPHICS_API_*
    int32_t fg_kind = 0;       // CE_FG_*
    uint32_t fg_factor = 1;
    uint32_t fps_milli = 0;
    bool injected = false;
    bool overlay_visible = false;
    bool benchmark_active = false;
};

// One health entry for the Home page's setup list. `ok` false is shown with the amber dot.
struct HealthEntry {
    std::string id;
    bool ok = true;
    std::string label;
};

struct StatusSnapshot {
    int32_t runtime_state = 0;
    int32_t recording_state = 0;
    int32_t recording_mode = 0;
    uint64_t recording_id = 0;
    uint32_t helpers_ready = 0;
    uint32_t finalizing_count = 0;
    // The revision the settings store holds. It rides this reading on purpose: the server announces a change as the
    // `settings` event from the same snapshot the status document carries, so the two cannot disagree and the event
    // costs no runtime call of its own.
    uint64_t settings_revision = 0;
    RecordingSnapshot recording;
    bool has_target = false;
    TargetSnapshot target;
    std::optional<uint64_t> output_free_bytes;  // the output folder's volume; absent = not known
    std::string output_folder;
    bool streaming_available = false;  // streaming is set up, so a stream can start
    bool gpu_scheduling_stuck = false;  // until the PC restarts (ce_status_info_t)
    uint32_t recording_repair = 0;  // CE_RECORDING_REPAIR_* (ce_status_info_t)
    // The Home page's setup list, read from the same status call as everything above so the two cannot disagree.
    std::vector<HealthEntry> health;
};

enum class CommandOutcome {
    Accepted,     // `request` is a valid ce_request_t
    Rejected,     // the runtime refused now (busy, invalid state); the message explains it
    Unavailable,  // this runtime does not offer the command at all
};

struct CommandResult {
    CommandOutcome outcome = CommandOutcome::Unavailable;
    uint64_t request = 0;
    std::string message;
    // A launch this process performed itself completes through `request`; one the desktop-user agent performed
    // completes here, because another process's identifier is not a ce_request_t. `path` is the canonical program the
    // agent started, and both are 0/empty for every other command.
    uint32_t process_id = 0;
    std::string path;
};

// ---- Settings (webui_settings_api.h) -----------------------------------------------------
// One entry of a settings change set: the "Section.key" address the page edits and the text it wants stored.
struct SettingEdit {
    std::string key;
    std::string value;
};

// One diagnostic of a refused change, shown on the row `key` names or in the apply bar when it names none.
struct SettingsDiagnostic {
    bool error = true;
    std::string key;
    std::string message;
};

// What the runtime answered for one settings document: `json` holds the document the C API wrote (the schema array,
// or the snapshot/import object) and `revision` the settings revision the answer belongs to. `available` false means
// the runtime has no settings store at all, which the routes report as 503.
struct SettingsDocument {
    bool available = false;
    uint64_t revision = 0;  // filled where the answer needs it beside `json` (the schema); a snapshot carries its own
    std::string json;
    // The diagnostics the document itself carries (the import preview's), read out of it so a caller can decide
    // between an accepted preview and a refused change without parsing JSON of its own.
    std::vector<SettingsDiagnostic> diagnostics;
};

// The settings file plus the folders the settings resolve to (ce_resolved_paths_t). A folder the settings leave
// empty stays empty; the runtime then uses its own default.
struct SettingsPaths {
    std::string config_path;
    std::string output_dir;
    std::string replay_dir;
    std::string screenshot_dir;
    std::string benchmark_dir;
    std::string session_log_dir;
};

// One change set the page posts: the profile it addresses ("global" for the file's own sections), the keys to set and
// the keys to remove. A draft carries no base revision, an apply does.
struct SettingsChange {
    uint64_t base_revision = 0;
    std::string profile;  // empty or "global" = the global sections
    std::vector<SettingEdit> values;
    std::vector<std::string> removed;
};

enum class SettingsApplyOutcome {
    Applied,      // queued; `request` completes with the runtime's answer and `revision` is what the store holds now
    Conflict,     // the settings moved away from base_revision; `revision` is where they are now
    Refused,      // the runtime refused the change; `diagnostics` say why and nothing was written
    Unavailable,  // this runtime has no settings store (or no room for the edit)
};

struct SettingsApplyResult {
    SettingsApplyOutcome outcome = SettingsApplyOutcome::Unavailable;
    uint64_t revision = 0;
    uint64_t request = 0;
    std::vector<SettingsDiagnostic> diagnostics;
    std::string message;
};

// Why a preview answered no picture. The overlay pane reports one state - nothing rendered - while a camera frame has
// three the page must tell apart, because the sentence and the thing to do differ: name another camera, wait for the
// recording to give the device back, or accept that this runtime has no preview at all.
enum class PreviewRefusal {
    None,           // nothing rendered for another reason; `message` says what
    UnknownDevice,  // no camera by that name (CE_E_NOT_FOUND)
    Busy,           // the capture path owns the camera (CE_E_BUSY)
    Unsupported,    // this runtime has no camera preview at all (CE_E_UNSUPPORTED)
};

// One camera the runtime can see, as ce_enumerate_cameras reports it: `id` is the value ce_camera_preview_frame takes
// (the camera's symbolic link) and `name` the Windows friendly name the FaceCamera.device row's help invites.
struct CameraEntry {
    std::string id;
    std::string name;
    bool is_default = false;
};

struct MonitorEntry {
    std::string id;
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    bool primary = false;
};

struct AudioEndpointEntry {
    std::string id;
    std::string name;
    bool capture = false;  // false = render (SystemAudio), true = capture (Microphone)
    bool is_default = false;
};

struct EncoderEntry {
    std::string id;
    std::string name;
    std::string codec;  // "h264", "hevc", "av1"
    bool hardware = false;
    bool available = false;
};

struct DeviceInventory {
    std::vector<MonitorEntry> monitors;
    std::vector<AudioEndpointEntry> audio;
    std::vector<CameraEntry> cameras;
    std::vector<EncoderEntry> encoders;
};

// One rendered preview (ce_overlay_render_preview or ce_camera_preview_frame) as pixels. `pixels` holds `stride *
// height` bytes of straight-alpha BGRA with rows top down, which is the ABI's own buffer: the route repacks the aligned
// rows on its way out, so the page never sees a stride.
struct PreviewImage {
    bool available = false;  // false: this runtime rendered nothing, and `message` says why
    PreviewRefusal refusal = PreviewRefusal::None;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> pixels;
    std::string message;
};

// What the runtime answered for one hotkey capture request (ce_hotkey_capture_begin / ce_hotkey_capture_cancel, API
// 2.3). The ABI's own answers are kept apart instead of folding into one refusal, because the page says a different
// thing for each: "a capture already runs" is someone else's, "nothing was running" is nothing at all, and "this
// runtime cannot watch the keyboard" is a fact about the build.
enum class HotkeyCaptureOutcome {
    Started,      // the capture is armed; `request` completes when it ends and the chord arrives as a `hotkey` event
    Canceled,     // a capture was armed and is disarmed now; it records nothing
    Busy,         // a capture already runs (CE_E_BUSY); `message` is the runtime's own sentence
    NotRunning,   // nothing was armed to cancel (CE_E_INVALID_STATE)
    Unsupported,  // this runtime's keyboard hook is not installed, so it can never see a chord (CE_E_UNSUPPORTED)
    Unavailable,  // the runtime answered nothing for another reason; `message` says why
};

struct HotkeyCaptureResult {
    HotkeyCaptureOutcome outcome = HotkeyCaptureOutcome::Unavailable;
    uint64_t request = 0;   // Started only: the ce_request_t the begin was given
    uint32_t timeout_ms = 0;  // Started only: how long the runtime waits before it ends the capture itself
    std::string message;      // the runtime's own sentence where it has one (Busy, Unsupported, Unavailable)
};

// ---- Platform setup (webui_setup_api.h) --------------------------------------------------
enum class ElevationServiceState { Unknown, Absent, Installed, Running };

// How this instance is set up in Windows (ce_setup_get_status), and whether it runs as administrator right now.
struct SetupSnapshot {
    bool autostart = false;
    bool launch_elevated = false;   // the preference; it applies to the next start
    bool process_elevated = false;  // this process
    ElevationServiceState elevation_service = ElevationServiceState::Unknown;
    bool elevation_service_preferred = false;
    bool sensor_driver_installed = false;
};

enum class SetupAction {
    AutostartOn,
    AutostartOff,
    LaunchElevatedOn,
    LaunchElevatedOff,
    ElevationServiceInstall,
    ElevationServiceRemove,
    SensorDriverInstall,
    SensorDriverUninstall,
};

class RuntimeFacade {
public:
    virtual ~RuntimeFacade() = default;

    // Reads the current state, health entries included, in one runtime call. A false result means the runtime handle
    // is gone: the server then reports "stopped".
    virtual bool GetStatus(StatusSnapshot& out) = 0;
    // The hooked target, or false when nothing is hooked (CE_E_NOT_FOUND).
    virtual bool GetTarget(TargetSnapshot& out) = 0;
    // The processes the runtime hooked recently, newest first, at most 32 (ce_runtime_get_recent_targets): the Games
    // page's "Recently detected". Empty when the runtime answers nothing.
    virtual std::vector<TargetSnapshot> RecentTargets() { return {}; }

    // ---- Runtime events (webui_events.h) -----------------------------------------------------
    // The events a page acts on, as plain data. The C API's event queue has one consumer - the app's event loop
    // (frontend/app/frontend_main.cpp) - and a second thread taking from it would split the events between the two, so
    // the loop hands each event it already consumed to QueueRuntimeEvent and the server drains the queue on its own
    // loop thread instead. Neither side ever waits: QueueRuntimeEvent only appends (the oldest event goes when the
    // queue is full, which costs a page one notice, never its state - the 4 Hz status frame carries that) and
    // DrainRuntimeEvents takes what is queued and returns.
    virtual void QueueRuntimeEvent(RuntimeEvent event) = 0;
    virtual void DrainRuntimeEvents(std::vector<RuntimeEvent>& out) = 0;

    virtual CommandResult StartRecording(RecordingMode mode) = 0;
    virtual CommandResult StopRecording() = 0;
    virtual CommandResult ToggleRecording(RecordingMode mode) = 0;
    virtual CommandResult SaveReplay() = 0;
    virtual CommandResult TakeScreenshot() = 0;
    virtual CommandResult ToggleOverlay() = 0;
    virtual CommandResult ToggleBenchmark() = 0;
    virtual CommandResult LaunchTarget(std::string_view command) = 0;
    // Drops or replaces the link \`LaunchTarget\` hands an elevated launch to. The controller calls it with null from the
    // server's session-end hook, before it stops the agent, so no facade holds a pointer to a link that no longer exists:
    // the same order \`WebUiController::Stop\` takes, and the reason it takes it. A null link makes every elevated launch
    // answer unavailable rather than dereference nothing.
    virtual void SetAgentLink(agent::AgentLink* link) = 0;
    // The same link, read by the routes that ask the agent for a user-path answer of their own (the installed-game scan
    // and the folder picker behind the Games page, webui_games_routes.h). Read per call and never kept, for the reason
    // above: a route that cached it would hold a link the session has already dropped. Null means no agent is running,
    // which is the answer the page shows rather than a second piece of state to keep in step.
    virtual agent::AgentLink* Agent() = 0;
    // Opens the settings file in the user's editor, the tray's "Open config" (the pages whose editor is not built yet
    // offer it). A fixed path the app already owns, opened as the desktop user, never a path the page names.
    virtual CommandResult OpenSettingsFile() = 0;
    // The platform setup, read from Windows for this call; false when the runtime cannot say.
    virtual bool ReadPlatformSetup(SetupSnapshot& out) {
        (void)out;
        return false;
    }
    // Starts one setup action (ce_setup_request). `request` completes when the action finished, which can wait for a
    // permission window; the runtime runs one action at a time and completes a second one as busy.
    virtual CommandResult RequestPlatformSetup(SetupAction action) {
        (void)action;
        return {};
    }

    // The schema the runtime publishes (ce_settings_describe) with the revision it belongs to. The schema needs no
    // settings store, so this answers even for a runtime without one (revision 0).
    virtual SettingsDocument DescribeSettings() = 0;
    // The stored settings and what they resolve to (ce_settings_snapshot).
    virtual SettingsDocument SnapshotSettings() = 0;
    // What importing `ini` would change (ce_settings_parse_import); the settings are untouched either way.
    virtual SettingsDocument ParseSettingsImport(std::string_view ini) = 0;
    // The settings file and the folders the settings resolve to (ce_settings_get_resolved_paths); false when this
    // runtime has no settings store.
    virtual bool ResolveSettingsPaths(SettingsPaths& out) = 0;
    // Applies one change set through the runtime's own edit path (ce_settings_begin/set/commit), so the commit is
    // validated exactly as an API client's is. `base_revision` is compared first: a page that edited a stale document
    // is told to reload instead of silently overwriting a change it never saw.
    virtual SettingsApplyResult ApplySettings(const SettingsChange& change) = 0;
    // Applies several change sets - one per profile, typically - as one commit: every one is written, or none is.
    // `base_revision` is compared once, as ApplySettings compares its own; each change's own `base_revision` is ignored.
    virtual SettingsApplyResult ApplySettingsTogether(uint64_t base_revision,
                                                      const std::vector<SettingsChange>& changes) = 0;
    // Removes one [Profile.<name>] section through ce_settings_remove_section + ce_settings_commit.
    virtual SettingsApplyResult RemoveProfile(std::string_view name, uint64_t base_revision) {
        (void)name;
        (void)base_revision;
        return {};
    }
    // Atomically removes [Profile.<old_name>] and writes `replacement` ([Profile.<replacement.profile>]) in one
    // ce_settings_edit_t commit.
    virtual SettingsApplyResult ReplaceProfile(std::string_view old_name, const SettingsChange& replacement,
                                               uint64_t base_revision) {
        (void)old_name;
        (void)replacement;
        (void)base_revision;
        return {};
    }

    // Renders one overlay preview sample over a `width` x `height` game canvas (ce_overlay_render_preview, the Overlay
    // page's pane). `draft` holds the open edit's pending values as "Section.key" addresses, which stand in for the
    // saved ones so the pane can show a change before it is applied; only the [Overlay] section is read, because that
    // is what the renderer draws. Nothing here is a capture, an encoder or a hook: the preview is the overlay's CPU
    // raster path on the caller's thread, and a runtime without a settings store answers `available` false.
    virtual PreviewImage RenderOverlayPreview(uint32_t sample, uint32_t width, uint32_t height,
                                              const std::vector<SettingEdit>& draft) = 0;

    // The cameras the runtime can see (ce_enumerate_cameras), so the route can resolve the FaceCamera.device row's
    // text - the friendly name Windows lists or the id - to the id the ABI takes. An empty answer means there is no
    // list to resolve against: no camera is connected, or this runtime cannot enumerate them. The route then passes the
    // row's text on as an id, so the frame call is still the one that decides and a runtime whose enumeration is
    // missing cannot make a connected camera unreachable.
    virtual std::vector<CameraEntry> EnumerateCameras() = 0;
    // Enumerates monitors, audio endpoints, cameras, and video encoders for settings device pickers.
    virtual DeviceInventory EnumerateDevices() { return {}; }

    // How loud every connected sound device is right now, and the microphone test that lets one be heard
    // (frontend/webui/webui_audio_levels.h).
    virtual AudioLevels ReadAudioLevels() { return {}; }
    virtual ListenOutcome ListenToMicrophone(std::string_view) { return ListenOutcome::Failed; }

    // How long each sensor takes to answer, as ce_sensors_read_times writes it; empty when the runtime does not answer.
    virtual std::string ReadSensorTimes() { return {}; }

    // One frame from a capture device (ce_camera_preview_frame, the Recording page's Face camera tab). `device` is the
    // id from ce_enumerate_cameras the route resolved the row's text to: "" is the camera the settings name, which is
    // what the route sends for the row's absent, empty or "default" value, and anything else is the id of the row the
    // row's text matched - the row's Windows name and its id both arrive here as that one id. `width` and `height` are
    // the canvas the page would like, which the ABI has no argument for - the runtime answers the frame the device
    // produces, and the answer's own geometry is what the route publishes. Nothing is written, no edit is opened and no
    // setting is read: a frame is a read of a device.
    // A device that a recording or the replay buffer owns answers `refusal` Busy instead of a picture, because two
    // clients on one device is what the capture path forbids; a runtime without the capability answers Unsupported.
    // The largest frame this build carries for a camera preview, on the request and on the answer alike: the runtime
    // decides the answer's geometry (the ABI has no size argument), so a device that reports a bigger picture is refused
    // by the implementation rather than allocated twice - once as the adapter's buffer and once as the route's repacked
    // body - which is what makes the published ceiling of 64 MiB a fact instead of an assumption about the hardware.
    virtual PreviewImage RenderCameraPreview(std::string_view device, uint32_t width, uint32_t height) = 0;

    // Records the next chord a person presses for a hotkey row (ce_hotkey_capture_begin, webui_hotkey_api.h). While the
    // capture runs the runtime's own keyboard hook consumes every key press, so the chord cannot reach the page, the
    // browser or a configured hotkey; the answer carries the runtime's request and the wait it chose, and the chord
    // arrives afterwards as the runtime's `hotkey` event. `timeout_ms` 0 asks for the runtime's default. This inherits
    // the ABI's own rule: a capture the runtime already runs answers Busy and this one never arms, so two pages cannot
    // both record a chord by asking twice.
    virtual HotkeyCaptureResult BeginHotkeyCapture(uint32_t timeout_ms) = 0;
    // Disarms the running capture (ce_hotkey_capture_cancel). A capture that is not running answers NotRunning rather
    // than an error: an idle row asks, and "there was nothing to stop" is the answer it needs.
    virtual HotkeyCaptureResult CancelHotkeyCapture() = 0;
};

// The edge both the request and the answer are held to (camera_api::kMaxEdge names the request's own bound and asserts
// this value, so the two cannot drift).
inline constexpr uint32_t kMaxCameraPreviewEdge = 4096;

// The string names the JSON uses, in one place so routes and tests cannot drift.
const char* RecordingStateName(RecordingState state);
const char* RecordingModeName(RecordingMode mode);
const char* RuntimeStateName(int32_t runtime_state);
const char* GraphicsApiName(int32_t graphics_api);
const char* FrameGenerationName(int32_t fg_kind);

}  // namespace ce::frontend::webui

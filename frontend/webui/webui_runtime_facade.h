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

namespace ce::frontend::webui {

// Mirrors CE_RECORDING_* / CE_MODE_* as a small closed set so the JSON keeps stable string names.
enum class RecordingState { Idle, Starting, Live, Stopping };
enum class RecordingMode { None, Video, ReplayBuffer, Audio };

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
    uint64_t settings_revision = 0;
    RecordingSnapshot recording;
    bool has_target = false;
    TargetSnapshot target;
    std::optional<uint64_t> output_free_bytes;  // the output folder's volume; absent = not known
    std::string output_folder;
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
};

class RuntimeFacade {
public:
    virtual ~RuntimeFacade() = default;

    // Reads the current state, health entries included, in one runtime call. A false result means the runtime handle
    // is gone: the server then reports "stopped".
    virtual bool GetStatus(StatusSnapshot& out) = 0;
    // The hooked target, or false when nothing is hooked (CE_E_NOT_FOUND).
    virtual bool GetTarget(TargetSnapshot& out) = 0;

    virtual CommandResult StartRecording(RecordingMode mode) = 0;
    virtual CommandResult StopRecording() = 0;
    virtual CommandResult ToggleRecording(RecordingMode mode) = 0;
    virtual CommandResult SaveReplay() = 0;
    virtual CommandResult TakeScreenshot() = 0;
    virtual CommandResult ToggleOverlay() = 0;
    virtual CommandResult ToggleBenchmark() = 0;
    virtual CommandResult LaunchTarget(std::string_view command) = 0;
    // Opens the settings file in the user's editor, the tray's "Open config" (the pages whose editor is not built yet
    // offer it). A fixed path the app already owns, opened as the desktop user, never a path the page names.
    virtual CommandResult OpenSettingsFile() = 0;
};

// The string names the JSON uses, in one place so routes and tests cannot drift.
const char* RecordingStateName(RecordingState state);
const char* RecordingModeName(RecordingMode mode);
const char* RuntimeStateName(int32_t runtime_state);
const char* GraphicsApiName(int32_t graphics_api);
const char* FrameGenerationName(int32_t fg_kind);

}  // namespace ce::frontend::webui

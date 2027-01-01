// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Public header of runtime/core: the engine. `Runtime` owns an engine thread that runs everything the
// controller loop used to run (helper children, recording, hotkeys, desktop overlay, screenshots, launches,
// settings fan-out). Clients never call into components: they submit commands, read a status snapshot and
// pull events (llm-wiki/library/03, 04 "runtime/core"). Every member is safe to call from any thread.

#include "include/cengine/cengine_draft.h"
#include "runtime/core/overlay_preview.h"
#include "runtime/core/settings_reader.h"
#include "runtime/settings/settings_store.h"

#include <windows.h>

#include "runtime/platform/setup_actions.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

enum class RecordingStartIntent : uint8_t;

namespace ce::engine {

class EventQueue;

struct RuntimeOptions {
    std::string configPath;           // active-code-page path every helper loads (--config=)
    std::wstring configPathWide;      // the same file in UTF-16: the settings store opens it (empty = convert configPath)
    std::wstring roleHost;            // executable spawned for the helper roles; empty = this process's image
    std::wstring packageDir;          // the package folder; empty = the role host's folder
    std::string logsRoot;             // <package>\logs (active code page): the diagnostics session's root
    HINSTANCE windowModule = nullptr;  // registers the desktop overlay's window classes
    uint32_t features = 0;            // CE_FEATURE_*
    bool startMediaWithRuntime = false;  // spawn media during startup (the auto-record warm start)
    // Diagnostics only: when the client started and how long its own UI took, for the [StartupPerf] line.
    int64_t clientStartUs = 0;
    int64_t clientUiUs = 0;
};

enum class CommandKind : uint8_t {
    StartRecording,
    StopRecording,
    ToggleRecording,
    SaveReplay,
    ToggleOverlay,
    ToggleBenchmark,
    TakeScreenshot,
    LaunchTarget,
    CommitSettings,       // applies `edits` made against `baseRevision` (validated by the store, then fanned out)
    Setup,  // platform setup action (ce_setup_request); completes when the action finished, not when it started
    // Records the next chord the user presses (ce_hotkey_capture_begin). The capture is armed at admission, so a
    // second begin is refused there; this command completes when the capture ends, and its COMBO follows.
    HotkeyCaptureBegin,
};

struct Command {
    CommandKind kind = CommandKind::ToggleRecording;
    int32_t mode = CE_MODE_VIDEO;  // recording commands: CE_MODE_*
    std::string text;              // recording: reason; LaunchTarget: UTF-8 command line
    std::vector<ce::runtime::SettingsEdit> edits;  // CommitSettings only
    uint64_t baseRevision = 0;                     // CommitSettings only: the revision the edits were made against
    int32_t setupAction = 0;       // Setup: CE_SETUP_* action code
    uint32_t timeoutMs = 0;        // HotkeyCaptureBegin only: ce_hotkey_capture_begin's timeout (0 = default)
};

// Admission of a command: CE_OK with a request id (exactly one COMMAND_COMPLETED follows), or the reason it
// was not admitted (CE_E_INVALID_STATE before READY or after shutdown began, CE_E_NO_MEMORY,
// CE_E_INVALID_ARGUMENT).
struct Admission {
    ce_status_t status = CE_OK;
    uint64_t request = 0;
};

// RECORDING_STATE `failure` values (0 = none).
inline constexpr uint32_t kRecordingFailureGeneric = 1;
// A recording-integrity failure: automation such as an auto-record script must not start again.
inline constexpr uint32_t kRecordingFailureIntegrity = 2;
// The media process crashed and the runtime starts the same recording again by itself: STARTING follows, or another
// IDLE with one of the values above when that start is refused.
inline constexpr uint32_t kRecordingFailureRestarting = 3;

// The API 2.3 recording telemetry as the runtime measures it. 0 means "not measured": no recording is live, or no
// part of the tree publishes that reading yet (llm-wiki/webui.md, item 8).
struct RecordingReadings {
    int64_t elapsedUs = 0;  // since the recording went live
    uint64_t bytes = 0;     // written to the active output, or held by the replay buffer
    uint32_t bitrateKbps = 0;
    uint32_t framesDropped = 0;
    uint32_t framesRepeated = 0;
    uint32_t replayFillPermille = 0;  // 0..1000 of the configured replay length
    uint64_t outputFreeBytes = 0;     // the output folder's volume; 0 = not known
    uint32_t audioWarnings = 0;       // CE_AUDIO_WARNING_* (API 2.4)
};

// An interrupted recording on its way to a playable file (CE_RECORDING_REPAIR_*).
enum class RecordingRepair : uint32_t {
    None = CE_RECORDING_REPAIR_NONE,
    Waiting = CE_RECORDING_REPAIR_WAITING,  // until the running recording has ended
    Running = CE_RECORDING_REPAIR_RUNNING,
};

// One coherent publication of the engine's state.
struct StatusSnapshot {
    int32_t runtimeState = CE_RUNTIME_STARTING;
    int32_t recordingState = CE_RECORDING_IDLE;
    int32_t recordingMode = 0;
    uint64_t recordingId = 0;
    uint32_t helpersReady = 0;
    uint32_t finalizingCount = 0;
    uint64_t settingsRevision = 0;
    RecordingReadings recording;
    bool streamingAvailable = false;  // CE_MODE_STREAM can start from the current settings
    bool gpuSchedulingStuck = false;  // found by a recording since the PC was started (API 2.5)
    RecordingRepair recordingRepair = RecordingRepair::None;  // API 2.7
    uint64_t publication = 0;  // increases with every publication
};

// How many recently hooked targets the runtime keeps for ce_runtime_get_recent_targets.
inline constexpr uint32_t kRecentTargetCapacity = 32;

// The width of a target's name fields. Wider than the 256 bytes ce_target_info_t reserves for them: the snapshot
// keeps the name the process identity reports, and the narrower cut a client's own field needs is applied when the C
// ABI copies into the caller's struct.
inline constexpr size_t kTargetNameLength = 512;

// The API 2.3 target (ce_target_info_t) as plain data. pid 0 means nothing is hooked. A field the runtime cannot
// learn from an existing publication stays at its documented "not reported" value rather than being invented.
// Trivially copyable on purpose: every copy of it is taken under EngineShared::mutex, where a std::string copy could
// allocate while the engine thread waits for that lock to publish the next status.
struct TargetSnapshot {
    uint32_t pid = 0;
    char processName[kTargetNameLength] = {};  // UTF-8 leaf name; empty = unknown
    char profileName[kTargetNameLength] = {};  // UTF-8; empty = the global profile
    int32_t graphicsApi = CE_GRAPHICS_API_NONE;
    int32_t fgKind = CE_FG_NONE;
    uint32_t fgFactor = 1;
    uint32_t fpsMilli = 0;
    bool injected = false;
    bool overlayVisible = false;
    bool benchmarkActive = false;
};

// One entry of the recent-target ring, as the C ABI copies it into the caller's array. `index` counts up from the
// newest entry; `context` is the reader's own pointer, which keeps a read allocation-free.
using RecentTargetVisitor = void (*)(uint32_t index, const TargetSnapshot& target, void* context);

class Runtime {
public:
    // Starts the engine thread and returns at once; READY or FAILED arrives as CE_EVENT_RUNTIME_STATE.
    // Null on failure, with the reason in *status.
    static std::unique_ptr<Runtime> Create(const RuntimeOptions& options, ce_status_t* status = nullptr);
    // Requests shutdown and joins the engine thread (which waits for the helpers as today).
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    Admission Submit(Command command);
    // Ends a running hotkey capture on the calling thread and answers whether one was running: a settings page needs
    // that answer synchronously, which a queued command could not give it. The end is published for the engine thread
    // to report, so the begin's completion still follows rather than this call.
    bool CancelHotkeyCapture();
    StatusSnapshot Status() const;
    // The process currently hooked: false when nothing is hooked, which the C ABI answers with CE_E_NOT_FOUND.
    bool Target(TargetSnapshot& out) const;
    // The recently hooked processes, newest first: `visit` sees at most `capacity` entries (null with capacity 0, a
    // count query) and `total` always receives the ring's size. The entries are handed over under the runtime's lock
    // instead of being copied out, so a read neither allocates nor puts the ring on the reader's stack.
    void VisitRecentTargets(RecentTargetVisitor visit, void* context, uint32_t capacity, uint32_t* total) const;
    // The platform setup status, read from the setup backend on the calling thread. False when there is no backend.
    bool SetupState(ce::runtime::SetupStatus& out) const;
    EventQueue& Events();
    // Non-blocking and idempotent. Completion: RUNTIME_STATE STOPPED.
    void RequestShutdown();
    // True once the engine thread finished its shutdown (STOPPED or FAILED).
    bool WaitStopped(uint32_t timeoutMs);
    // The settings store the engine commits to, for client threads (SettingsReader documents the thread rules).
    const SettingsReader& Settings() const;

    class Impl;

private:
    friend class RuntimeFactory;
    explicit Runtime(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- Settings introspection (the API 2.3 JSON writers) ---------------------------------
// runtime/api may include this header but not common/config, so the documents the ce_settings_* writers publish
// are produced here. Each returns false when the document cannot be built (a runtime without a settings store).
// ce_settings_describe needs no runtime: the schema is static and identical for every process.
bool DescribeSettingsSchemaJson(std::string& out);
bool SnapshotSettingsJson(const SettingsReader& settings, std::string& out);
// Reads `ini` without touching the settings and reports what importing it would change, diagnostics included.
bool ParseSettingsImportJson(const SettingsReader& settings, std::string_view ini, std::string& out);
// The settings file plus the folders the settings resolve to, in the order of ce_resolved_paths_t. A folder the
// settings leave unset stays empty. False when there is no store.
bool SettingsResolvedPaths(const SettingsReader& settings, std::vector<std::string>& out);

// How long the sensors helper of this process takes for each read, as ce_sensors_read_times documents it.
std::string SensorReadTimesJson();

}  // namespace ce::engine

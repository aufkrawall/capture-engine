// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The web UI fixture server (the web UI plan, section 12 "Browser E2E"): the real server, the real winsock
// transport and the committed page bundle over a scripted runtime, so a browser can load the page without
// CaptureEngine. It runs only when CE_WEBUI_FIXTURE=1 is set (tools/tests/test_webui_e2e.py sets it); otherwise it
// is skipped, so the ordinary unit-test run never opens a port.
//
// Protocol: one line "READY url=<bootstrap url>" on stdout, then one command per stdin line, each answered with
// "OK <command>" (or "READY url=..." for `token`):
//   recording idle|live [video|replay|audio]   the runtime's recording state and mode
//   telemetry on|off                           whether elapsed/bytes/bitrate/frames/replay fill/free space are known
//   target on|off                              a hooked game, or none
//   toast <text>                               a toast event, as the tray's notices send it
//   screenshot <file>                          a taken screenshot, as the runtime's own event reports it
//   firstrun on|off                            the [UI] first_run_done marker the first-run wizard writes, and "OK
//                                              firstrun true|false" with what the fixture holds afterwards
//   refuse on|off                              whether every apply is refused with one diagnostic, the way a runtime
//                                              that will not write answers; default off
//   settings on|off                            whether the runtime answers its settings routes at all; off is the
//                                              session a closed page has, which the page can only report as a failed load
//   opens                                      "OK opens <n>": how often the page asked to open the settings file
//   preview                                    "OK preview <renders> <sample> <entries> <draft>": what the Overlay
//                                              page's preview pane asked the route for, the draft as "key=text" pairs
//                                              joined by ',' (or "-" for a request that carried none)
//   camera                                     "OK camera <renders> <width> <height> <device>": what the Recording
//                                              page's Face camera tab asked the camera route for, so a test can count
//                                              the requests a settled pane makes and read what it named
//   change                                     "OK change <profile> <count> <key>=<value>;...": the change set the last
//                                              apply carried, which is how a step pins what Add game wrote
//   library                                    "OK library <reveals> <recycles> <renames> <segments> <audio>
//                                              <opens>": what the Library page's four actions and its player
//                                              carried
//   token                                      a fresh bootstrap link
//   stop                                       closes the server the way CaptureEngine's exit does
// End of input ends the test.
#include "frontend/webui/webui_server.h"

#include "common/config/config_defaults.h"
#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/webui/webui_json.h"
#include "include/cengine/cengine.h"
#include "tests/webui_benchmarks_fixture.h"
#include "tests/webui_library_browser_fixture.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::CameraEntry;
using ce::frontend::webui::CommandOutcome;
using ce::frontend::webui::CommandResult;
using ce::frontend::webui::HealthEntry;
using ce::frontend::webui::HotkeyCaptureOutcome;
using ce::frontend::webui::HotkeyCaptureResult;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::PreviewImage;
using ce::frontend::webui::RecordingMode;
using ce::frontend::webui::RecordingState;
using ce::frontend::webui::RuntimeEvent;
using ce::frontend::webui::RuntimeEventKind;
using ce::frontend::webui::RuntimeFacade;
using ce::frontend::webui::SettingEdit;
using ce::frontend::webui::SettingsApplyOutcome;
using ce::frontend::webui::SettingsApplyResult;
using ce::frontend::webui::SettingsChange;
using ce::frontend::webui::SettingsDiagnostic;
using ce::frontend::webui::SettingsDocument;
using ce::frontend::webui::SettingsPaths;
using ce::frontend::webui::StatusSnapshot;
using ce::frontend::webui::SystemRandomBytes;
using ce::frontend::webui::TargetSnapshot;
using ce::frontend::webui::WebUiNowMs;
using ce::frontend::webui::WebUiServer;

// The runtime the page talks to: the loop thread reads it, the stdin thread scripts it, so every member is behind
// one lock. A start or stop command changes the state the way the runtime would once the command completed.
class ScriptedRuntime final : public RuntimeFacade {
public:
    ScriptedRuntime() {
        ScriptGames();
        ScriptRunningWindows();
        // The Benchmarks page's folder and the agent answers over it: two reports and a note that is not one, in this
        // process's own temp folder (tests/webui_benchmarks_fixture.h).
        paths_.benchmark_dir = ce::test_webui_benchmarks::PrepareFixtureFolder(agent_.scripted);
        // The Library page's three folders, its media and the four actions a tile offers. One agent answers every op of
        // one session, so the folder listing installed here serves the benchmarks folder above as well.
        library_actions_ = std::make_shared<ce::test_webui_library::Actions>();
        const ce::test_webui_library::Folders library =
            ce::test_webui_library::PrepareFixture(agent_.scripted, paths_.benchmark_dir);
        ce::test_webui_library::ScriptActions(agent_.scripted, library_actions_);
        paths_.output_dir = library.videos;
        paths_.replay_dir = library.replays;
        paths_.screenshot_dir = library.pictures;
        status_.runtime_state = CE_RUNTIME_READY;
        status_.output_folder = "Videos";
        // The first-run wizard's platform step reads the elevation service and the CPU sensor driver out of this
        // list: one is reported as running, the other is absent, and the step has to say both.
        status_.health = {HealthEntry{"capture", true, "Capture ready"},
                          HealthEntry{"elevation_service", true, "Elevation service running"}};
    }
    ~ScriptedRuntime() override {
        ce::test_webui_benchmarks::RemoveFixtureFolder();
        ce::test_webui_library::RemoveFixture();
    }

    bool GetStatus(StatusSnapshot& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        out = status_;
        if (out.recording.state == RecordingState::Live && telemetry_)
            out.recording.elapsed_ms = WebUiNowMs() - live_since_ms_;
        return true;
    }
    bool GetTarget(TargetSnapshot& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_target_)
            return false;
        out = target_;
        return true;
    }
    CommandResult StartRecording(RecordingMode mode) override { return SetRecording(RecordingState::Live, mode); }
    CommandResult StopRecording() override { return SetRecording(RecordingState::Idle, RecordingMode::None); }
    CommandResult ToggleRecording(RecordingMode mode) override {
        bool live = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            live = status_.recording.state == RecordingState::Live;
        }
        return live ? StopRecording() : StartRecording(mode);
    }
    CommandResult SaveReplay() override { return Accepted(); }
    CommandResult TakeScreenshot() override { return Accepted(); }
    CommandResult ToggleOverlay() override { return Accepted(); }
    CommandResult ToggleBenchmark() override { return Accepted(); }
    CommandResult LaunchTarget(std::string_view command) override {
        std::lock_guard<std::mutex> lock(mutex_);
        last_launch_.assign(command);
        return CommandResult{CommandOutcome::Accepted, ++request_, "", 0, ""};
    }
    // The launch route records the command; the Games routes read the agent itself below.
    void SetAgentLink(ce::frontend::agent::AgentLink*) override {}
    // The one desktop-user agent the fixture runs: a FakeAgent with the two discovery ops and the folder picker scripted, so
    // a browser step drives the whole Games page without a dialog, a real game or a walked folder.
    ce::frontend::agent::AgentLink* Agent() override { return &agent_; }

    CommandResult OpenSettingsFile() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++settings_file_opens_;
        return CommandResult{CommandOutcome::Accepted, 0, "", 0, ""};
    }

    // The settings the pages edit. The fixture describes one [Overlay] key and stores two, which is the pair the
    // browser test's draft assertions rest on: `Overlay.enabled` has a schema default the pane can send for a reset
    // key, and `Overlay.show_fps` has none, so a reset of that one has nothing to send and must be left out. It also
    // stores the camera the Face camera tab's preview pane names its device from: a pane with no device asks for no
    // picture, which is a state a page must survive rather than the one this fixture is here to paint. The camera's
    // schema default is the real one (`default`, common/config/config_defaults.h), so a row reset sends the word the
    // capture path stores rather than an empty string the schema never publishes.
    //
    // `UI.first_run_done` is the first-run wizard's marker (llm-wiki/webui.md). The fixture seeds it as written, so no
    // other browser step meets the wizard; the `firstrun` command takes the line out again, and a page's apply records
    // it, which is how the wizard's steps tell "Done wrote the key" from "the dialog was only closed".
    SettingsDocument DescribeSettings() override {
        std::lock_guard<std::mutex> lock(mutex_);
        SettingsDocument document;
        // `settings off` is the session a closed page has: no schema either, so a key the page never read has no
        // declared default to fall back to and reads as unknown.
        if (!settings_available_)
            return document;
        document.available = true;
        document.revision = revision_;
        document.json = R"([{"section":"Overlay","key":"enabled","type":"bool","default":"true","values":[],)"
                         R"("flags":[]},{"section":"FaceCamera","key":"device","type":"string","default":"default",)"
                         R"("flags":[]},{"section":"UI","key":"first_run_done","type":"bool","default":"false",)"
                         R"("values":[],"flags":[]}])";
        return document;
    }
    SettingsDocument SnapshotSettings() override {
        std::lock_guard<std::mutex> lock(mutex_);
        SettingsDocument document;
        // `settings off` is the session a closed page has: the runtime answers nothing, so the page cannot tell an
        // absent marker from one it could not read - which is the difference the wizard's gate is made of.
        if (!settings_available_)
            return document;
        document.available = true;
        document.revision = revision_;
        // A first run has no marker line at all, which is what `firstrun off` means: the key is absent from `values` and
        // `effective` carries the schema's default instead, so the page reads "not written" rather than a "false" nobody
        // wrote - and the editor's own reset, not an empty value, is what takes a refused marker back out of the draft.
        const std::string stored_marker = first_run_done_ ? R"(,"UI.first_run_done":"true")" : "";
        const std::string marker_reading =
            first_run_done_ ? R"("UI.first_run_done":{"value":"true","origin":"global"})"
                            : R"("UI.first_run_done":{"value":"false","origin":"default"})";
        // The encoder and two hotkeys are what the wizard's first three steps read: the encoder holds the value the
        // settings resolve to, and one hotkey is the settings file's own way of spelling a chord, so the overview step
        // proves it shows the words a keyboard uses. `FaceCamera.device` is what the preview pane names its picture from:
        // a pane with no device asks for no frame, so the fixture names one rather than testing the empty state.
        document.json = std::string(R"({"revision":)") + std::to_string(revision_) + R"(,)" +
                        R"("values":{"Overlay.enabled":"false","Overlay.show_fps":"false",)" +
                        R"("Video.encoder":"auto","Hotkeys.start_stop":"F9","Hotkeys.save_replay":"CTRL+5",)" +
                        R"("FaceCamera.device":"TestCamera","Profile.Racing Game.audio_enabled":"true",)" +
                        R"("Profile.Racing Game.audio_track":"1")" + stored_marker + R"(},)" +
                        // One profile with one override: what the scope switcher, the search and the preview of a
                        // profile's own overlay have to find.
                        R"("profiles":[{"name":"Racing Game","selectors":["racing.exe"],"process":"racing.exe",)" +
                        R"("launch":"","injection":"safe","overrides":{"Overlay.layout":"list"}}],)" +
                        R"("effective":{"Racing Game":{"Overlay.layout":{"value":"list","origin":"profile"}},)" +
                        R"("global":{)" +
                        R"("Overlay.enabled":{"value":"false","origin":"global"},)" +
                        R"("Overlay.show_fps":{"value":"false","origin":"global"},)" +
                        R"("Video.encoder":{"value":"auto","origin":"default"},)" +
                        R"("Hotkeys.start_stop":{"value":"F9","origin":"default"},)" +
                        R"("Hotkeys.save_replay":{"value":"CTRL+5","origin":"default"},)" +
                        R"("FaceCamera.device":{"value":"TestCamera","origin":"global"},)" + marker_reading + R"(}},)" +
                        // The routing the Audio page's matrix draws: system audio and the racing game's own audio
                        // share track 1, which is the same-track warning the browser step reads.
                        R"("audio":[{"kind":"system","state":"recorded","section":"SystemAudio","process":"","tracks":[1]},)" +
                        R"({"kind":"microphone","state":"disabled","section":"Microphone","process":"","tracks":[2]},)" +
                        R"({"kind":"application","state":"recorded","section":"Profile.Racing Game",)" +
                        R"("process":"racing.exe","tracks":[1]}]})";
        return document;
    }
    SettingsDocument ParseSettingsImport(std::string_view ini) override {
        (void)ini;
        return SettingsDocument{};
    }
    // The folders the settings resolve. The Games page's folder picker starts in the first of them - a start folder has to
    // be one the agent admits against its roots - so a fixture without them could not open the dialog at all.
    bool ResolveSettingsPaths(SettingsPaths& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        out = paths_;
        return true;
    }
    // Only the marker is recorded: it is the one key a browser step proves reached the settings, and a scripted
    // runtime that silently kept a typed path would be answering a question no step asks.
    SettingsApplyResult ApplySettings(const SettingsChange& change) override {
        std::lock_guard<std::mutex> lock(mutex_);
        SettingsApplyResult result;
        // `refuse on` is a runtime that will not write: one diagnostic about the marker, nothing changed, so a browser
        // step can see what a refused Done leaves behind - and what the person is told about it.
        if (refuse_apply_) {
            result.outcome = SettingsApplyOutcome::Refused;
            result.revision = revision_;
            result.diagnostics.push_back(
                SettingsDiagnostic{true, "UI.first_run_done", "The settings file is read-only right now."});
            return result;
        }
        if (change.base_revision != revision_) {
            result.outcome = SettingsApplyOutcome::Conflict;
            result.revision = revision_;
            return result;
        }
        // What the change set carried, before anything is kept: the Games page's add is the one caller a browser step
        // reads this for, and a refused apply still says what it tried to write.
        last_change_profile_ = change.profile;
        last_change_entries_.clear();
        for (const SettingEdit& edit : change.values)
            last_change_entries_.push_back(edit.key + "=" + edit.value);
        for (const SettingEdit& edit : change.values) {
            if (edit.key == "UI.first_run_done")
                first_run_done_ = edit.value == "true" || edit.value == "1";
        }
        ++revision_;
        result.outcome = SettingsApplyOutcome::Applied;
        result.revision = revision_;
        result.request = ++request_;
        // The engine's answer, as the app's loop hands it over: the page waits for it before it calls the apply saved
        // (js/command_wait.js). Queued directly, because this member already holds the lock QueueRuntimeEvent takes.
        RuntimeEvent done;
        done.kind = RuntimeEventKind::CommandCompleted;
        done.ok = true;
        done.request = result.request;
        events_.push_back(std::move(done));
        return result;
    }
    // The pixels the Overlay page paints, as a fixed 64 x 36 canvas whose colour names the sample: the browser test
    // proves the BGRA byte order and that a sample switch re-renders without a screenshot diff. Nothing here reads a
    // clock, so two runs paint the same bytes.
    PreviewImage RenderOverlayPreview(uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft) override {
        (void)width;
        (void)height;
        std::lock_guard<std::mutex> lock(mutex_);
        ++preview_renders_;
        preview_sample_ = sample;
        preview_draft_entries_ = static_cast<int>(draft.size());
        // The draft as the page sent it: the browser test compares these pairs with what a reset key should carry,
        // which is the whole point of the fixture recording them.
        preview_draft_.clear();
        for (const SettingEdit& item : draft) {
            if (!preview_draft_.empty())
                preview_draft_ += ",";
            preview_draft_ += item.key + "=" + item.value;
        }
        if (preview_draft_.empty())
            preview_draft_ = "-";
        PreviewImage image;
        image.available = true;
        image.width = 64;
        image.height = 36;
        image.stride = (image.width * 4u + 15u) & ~15u;
        image.pixels.assign(static_cast<size_t>(image.stride) * image.height, 0);
        // Straight-alpha BGRA, one colour per sample, so a page that forgot to swap red and blue reads a different
        // pixel than the test expects.
        uint8_t blue = 20;
        uint8_t green = 40;
        uint8_t red = 200;
        if (sample == 1) {
            blue = 200;
            green = 40;
            red = 20;
        } else if (sample >= 2) {
            blue = 20;
            green = 200;
            red = 40;
        }
        for (uint32_t y = 0; y < image.height; ++y) {
            uint8_t* row = image.pixels.data() + static_cast<size_t>(image.stride) * y;
            for (uint32_t x = 0; x < image.width; ++x) {
                row[x * 4 + 0] = blue;
                row[x * 4 + 1] = green;
                row[x * 4 + 2] = red;
                row[x * 4 + 3] = 255;
            }
        }
        return image;
    }

    // The fixture names no camera, so the route passes the pane's text on as an id, which is the fallback
    // webui_camera_api.h documents for a runtime whose enumeration answers nothing. That keeps the browser test's
    // assertion about the exact text the pane sent (`TestCamera`, then `cam-two`) as it was, and the frame below
    // answers whichever device is asked for, so a name never has to be resolved for the picture to arrive.
    std::vector<CameraEntry> EnumerateCameras() override { return {}; }

    // The frame the Face camera tab paints, as a fixed 48 x 40 picture: a canvas that is neither the size the pane asks
    // for nor a shape the pane's own request would produce, so the browser test proves the page sizes itself from the
    // answer's headers. One colour names the byte order: read without the BGRA swap it is blue, with it a warm orange.
    PreviewImage RenderCameraPreview(std::string_view device, uint32_t width, uint32_t height) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++camera_previews_;
        camera_device_.assign(device);
        camera_width_ = width;
        camera_height_ = height;
        PreviewImage image;
        image.available = true;
        image.width = 48;
        image.height = 40;
        image.stride = (image.width * 4u + 15u) & ~15u;
        image.pixels.assign(static_cast<size_t>(image.stride) * image.height, 0);
        for (uint32_t y = 0; y < image.height; ++y) {
            uint8_t* row = image.pixels.data() + static_cast<size_t>(image.stride) * y;
            for (uint32_t x = 0; x < image.width; ++x) {
                row[x * 4 + 0] = 10;   // blue
                row[x * 4 + 1] = 90;   // green
                row[x * 4 + 2] = 180;  // red
                row[x * 4 + 3] = 255;
            }
        }
        return image;
    }
    int settings_file_opens() {
        std::lock_guard<std::mutex> lock(mutex_);
        return settings_file_opens_;
    }
    // The first-run marker as the fixture holds it: false is a first run, so the key is not in the file at all and the
    // page reads the schema's default - which is the state the loader's own default describes.
    void SetFirstRunDone(bool done) {
        std::lock_guard<std::mutex> lock(mutex_);
        first_run_done_ = done;
    }
    bool FirstRunDone() {
        std::lock_guard<std::mutex> lock(mutex_);
        return first_run_done_;
    }
    // The two switches a browser step throws to see the states a live install cannot be asked for on demand: a runtime
    // that refuses every apply, and one whose settings routes answer nothing (a session that has closed).
    void SetRefuseApply(bool refuse) {
        std::lock_guard<std::mutex> lock(mutex_);
        refuse_apply_ = refuse;
    }
    void SetSettingsAvailable(bool available) {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_available_ = available;
    }
    // What the page asked the preview route for, as the fixture's stdin `preview` command reports it.
    std::string preview_report() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::to_string(preview_renders_) + " " + std::to_string(preview_sample_) + " " +
               std::to_string(preview_draft_entries_) + " " + preview_draft_;
    }
    // The last change set an apply carried: `<profile> <count> <key>=<value>;...`, the one document a browser step reads
    // to pin exactly what Add game wrote. No `;` ever appears in the scripted values, so the pairs stay unambiguous.
    std::string change_report() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string report = last_change_profile_ + " " + std::to_string(last_change_entries_.size()) + " ";
        for (size_t index = 0; index < last_change_entries_.size(); ++index) {
            if (index != 0)
                report += ";";
            report += last_change_entries_[index];
        }
        return report;
    }

    // What the Library page's four actions carried: `<reveals> <recycles> <renames> <segments> <audio> <opens>`, so a
    // browser step can tell a press that reached the agent from one that did not.
    std::string library_report() { return library_actions_->Report(); }

    // What the page asked the camera route for: `<renders> <width> <height> <device>`. The device is one word in this
    // fixture, which is what keeps the report line's word count stable for the test that reads it.
    std::string camera_report() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::to_string(camera_previews_) + " " + std::to_string(camera_width_) + " " +
               std::to_string(camera_height_) + " " + (camera_device_.empty() ? std::string("-") : camera_device_);
    }

    CommandResult SetRecording(RecordingState state, RecordingMode mode) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.recording.state = state;
        status_.recording.mode = mode;
        status_.recording_state = state == RecordingState::Live ? CE_RECORDING_LIVE : CE_RECORDING_IDLE;
        if (state == RecordingState::Live)
            live_since_ms_ = WebUiNowMs();
        return CommandResult{CommandOutcome::Accepted, ++request_, "", 0, ""};
    }
    void SetTelemetry(bool on) {
        std::lock_guard<std::mutex> lock(mutex_);
        telemetry_ = on;
        auto when = [on](auto value) { return on ? std::optional<decltype(value)>(value) : std::nullopt; };
        status_.output_free_bytes = when(uint64_t{512'000'000'000});
        status_.recording.bytes = when(uint64_t{700'000'000});
        status_.recording.bitrate_kbps = when(uint32_t{48000});
        status_.recording.dropped_frames = when(uint32_t{2});
        status_.recording.repeated_frames = when(uint32_t{1});
        status_.recording.replay_fill_permille = when(uint32_t{375});
    }
    void SetTarget(bool on) {
        std::lock_guard<std::mutex> lock(mutex_);
        has_target_ = on;
        target_ = TargetSnapshot{};
        if (on) {
            target_.pid = 4242;
            target_.process_name = "Game-Win64-Shipping.exe";
            target_.graphics_api = CE_GRAPHICS_API_D3D12;
            target_.fg_kind = CE_FG_DLSS;
            target_.fg_factor = 2;
            target_.fps_milli = 141000;
            target_.injected = true;
            target_.overlay_visible = true;
        }
    }

    // The scripted desktop-user agent: what the installed-game scan answers, the folder the picker returns and the
    // executable the ranking names in it. Two games are what the Games page lists, one of them carrying an anti-cheat
    // marker so the page has a posture to show, and the picked folder is one of them so Add game's preview and its change
    // set describe the same game. Nothing here reads a folder or starts a process: the two bodies' answers are written out,
    // which is what makes the whole Add game flow reachable from a browser.
    void ScriptGames() {
        agent_.Answer(ce::frontend::agent::AgentOp::DiscoverGames, [](const ce::frontend::agent::AgentFrame& request) {
            ce::frontend::agent::AgentFrame reply;
            reply.status = ce::frontend::agent::AgentStatus::Ok;
            const int64_t cursor = request.fields.empty() ? 0 : request.fields[0];
            if (cursor != 0) {
                // One page: the second request ends the list, as the agent's cache answers a cursor past it.
                reply.fields = {0, 0, 0, 0, 2, 1};
                return reply;
            }
            reply.fields = {0, 2, 0, 0, 2, 1};
            reply.strings = {"C:\\Games\\Scripted Game\\game.exe|game.exe|steam|safe|EasyAntiCheat.exe", "Scripted Game",
                             "C:\\Games\\Other Game\\other.exe|other.exe|gog|none|", "Other Game"};
            return reply;
        });
        agent_.Answer(ce::frontend::agent::AgentOp::PickFolder, [](const ce::frontend::agent::AgentFrame& request) {
            (void)request;
            ce::frontend::agent::AgentFrame reply;
            reply.status = ce::frontend::agent::AgentStatus::Ok;
            reply.strings = {"C:\\Games\\Scripted Game"};
            return reply;
        });
        agent_.Answer(ce::frontend::agent::AgentOp::FindGameExecutable,
                      [](const ce::frontend::agent::AgentFrame& request) {
                          (void)request;
                          ce::frontend::agent::AgentFrame reply;
                          reply.status = ce::frontend::agent::AgentStatus::Ok;
                          // Rule 1 = the launcher's manifest named it; safety 1 = the walk met a marker, which is what
                          // makes Add game write the conservative capture route.
                          reply.fields = {1, static_cast<int64_t>(ce::frontend::agent::SafetySuggestion::Safe)};
                          reply.strings = {"C:\\Games\\Scripted Game\\game.exe", "game.exe", "EasyAntiCheat.exe",
                                           "EasyAntiCheat.exe is Easy Anti-Cheat's own file in this game's folder, so a "
                                           "profile that never loads Capture Engine into the game is suggested."};
                          return reply;
                      });
    }

    // The programs on the desktop for "Running now": one carrying an anti-cheat marker, one the scan does not know.
    void ScriptRunningWindows() {
        agent_.Answer(ce::frontend::agent::AgentOp::ListWindows, [](const ce::frontend::agent::AgentFrame& request) {
            (void)request;
            ce::frontend::agent::AgentFrame reply;
            reply.status = ce::frontend::agent::AgentStatus::Ok;
            reply.fields = {2};
            reply.strings = {"77|safe|EasyAntiCheat|C:\\Games\\Running Game\\run.exe|Running Game",
                             "78|none||C:\\Tools\\editor.exe|Notes - Editor"};
            return reply;
        });
    }

    // A screenshot the runtime took: the event the app's own loop would hand over, so the browser test drives the whole
    // path - queue, drain on the server's thread, the `screenshot` event and the page's toast.
    void TakeScreenshotEvent(const std::string& file) {
        RuntimeEvent event;
        event.kind = RuntimeEventKind::Screenshot;
        event.ok = true;
        event.file = file;
        event.file_count = 1;
        QueueRuntimeEvent(std::move(event));
    }

    // "Recently detected": the hooked target when one is reported, and one game hooked before it.
    std::vector<TargetSnapshot> RecentTargets() override {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<TargetSnapshot> recent;
        if (has_target_)
            recent.push_back(target_);
        TargetSnapshot earlier;
        earlier.pid = 4242;
        earlier.process_name = "Recent.exe";
        earlier.graphics_api = CE_GRAPHICS_API_D3D11;
        recent.push_back(earlier);
        return recent;
    }
    // The chord the runtime's capture would report: the armed capture ends and its event carries the combination.
    void CaptureHotkey(const std::string& combo) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            capture_running_ = false;
        }
        RuntimeEvent event;
        event.kind = RuntimeEventKind::HotkeyCaptured;
        event.combo = combo;
        QueueRuntimeEvent(std::move(event));
    }

    // The two event members of the facade: the fixture pushes, the server drains (webui_events.h).
    void QueueRuntimeEvent(RuntimeEvent event) override {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }
    void DrainRuntimeEvents(std::vector<RuntimeEvent>& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        for (RuntimeEvent& event : events_)
            out.push_back(std::move(event));
        events_.clear();
    }

private:
    static CommandResult Accepted() { return CommandResult{CommandOutcome::Accepted, 1, "", 0, ""}; }

    std::mutex mutex_;
    StatusSnapshot status_;
    TargetSnapshot target_;
    bool has_target_ = false;
    bool telemetry_ = false;
    bool first_run_done_ = true;  // seeded as written, so only the `firstrun off` step meets the first-run wizard
    bool refuse_apply_ = false;
    bool settings_available_ = true;
    uint64_t revision_ = 3;
    int settings_file_opens_ = 0;
    int64_t live_since_ms_ = 0;
    uint64_t request_ = 100;
    std::string last_launch_;
    int preview_renders_ = 0;
    uint32_t preview_sample_ = 0;
    int preview_draft_entries_ = 0;
    std::string preview_draft_ = "-";
    int camera_previews_ = 0;
    uint32_t camera_width_ = 0;
    uint32_t camera_height_ = 0;
    std::string camera_device_;
    // The last change set an apply carried, for the `change` command (the browser test's Games step).
    std::string last_change_profile_;
    std::vector<std::string> last_change_entries_;
    // The folders a picker may start in, and the scripted agent: two games, a picked folder and the executable the ranking
    // names in it.
    SettingsPaths paths_ = [] {
        SettingsPaths paths;
        paths.output_dir = "C:\\Users\\Public\\Videos";
        paths.replay_dir = "C:\\Users\\Public\\Videos";
        paths.screenshot_dir = "C:\\Users\\Public\\Pictures";
        return paths;
    }();
    ce::test_webui_benchmarks::FixtureAgent agent_;
    // The Library page's own refusals and confirmations, which its step reads back through the `library` command.
    std::shared_ptr<ce::test_webui_library::Actions> library_actions_;
    // The hotkey capture seam: one capture at a time, the runtime's own busy sentence, and a cancel that says whether
    // one was running. The fixture names no chord - the browser step drives the row with a scripted event elsewhere -
    // so this answers the two routes and nothing more.
    HotkeyCaptureResult BeginHotkeyCapture(uint32_t timeout_ms) override {
        std::lock_guard<std::mutex> lock(mutex_);
        HotkeyCaptureResult result;
        if (capture_running_) {
            result.outcome = HotkeyCaptureOutcome::Busy;
            result.message = ce_status_string(CE_E_BUSY);
            return result;
        }
        capture_running_ = true;
        result.outcome = HotkeyCaptureOutcome::Started;
        result.request = ++request_;
        result.timeout_ms = timeout_ms == 0 ? CE_HOTKEY_CAPTURE_TIMEOUT_DEFAULT_MS : timeout_ms;
        return result;
    }
    HotkeyCaptureResult CancelHotkeyCapture() override {
        std::lock_guard<std::mutex> lock(mutex_);
        HotkeyCaptureResult result;
        if (!capture_running_) {
            result.outcome = HotkeyCaptureOutcome::NotRunning;
            return result;
        }
        capture_running_ = false;
        result.outcome = HotkeyCaptureOutcome::Canceled;
        return result;
    }

    std::vector<RuntimeEvent> events_;
    bool capture_running_ = false;
};

// unit_tests.exe lives in <repository>/tests; the committed bundle is the one the product embeds.
std::filesystem::path CommittedBundlePath() {
    if (const char* overridden = std::getenv("CE_WEBUI_BUNDLE"))
        return std::filesystem::path(overridden);
    wchar_t module[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
    return std::filesystem::path(module).parent_path().parent_path() / "frontend" / "webui" / "generated" /
           "webui_bundle.bin";
}

void Say(const std::string& line) {
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);
}

TEST(WebUiFixtureServer, Serve) {
    const char* enabled = std::getenv("CE_WEBUI_FIXTURE");
    if (!enabled || std::string(enabled) != "1")
        GTEST_SKIP() << "the browser fixture runs only under tools/tests/test_webui_e2e.py (CE_WEBUI_FIXTURE=1)";

    std::ifstream file(CommittedBundlePath(), std::ios::binary);
    ASSERT_TRUE(file.good()) << CommittedBundlePath().string();
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(std::string(std::istreambuf_iterator<char>(file), {}), error)) << error;

    ScriptedRuntime runtime;
    MemoryPreferencesStore preferences;
    std::unique_ptr<ce::frontend::webui::WebUiTransport> transport = ce::frontend::webui::MakeWinSockTransport();
    ce::frontend::webui::WebUiServerConfig server_config;
    server_config.segment_cache_root = ce::test_webui_library::SegmentCacheRoot().wstring();
    WebUiServer server(*transport, runtime, preferences, assets, SystemRandomBytes,
                       [](int32_t, const std::string& line) { std::fputs((line + "\n").c_str(), stderr); },
                       std::move(server_config));
    ASSERT_TRUE(server.Start(error)) << error;
    server.RunLoop();
    Say("READY url=" + server.BootstrapUrl(server.IssueBootstrapToken(WebUiNowMs())));

    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream words(line);
        std::string command;
        std::string first;
        std::string second;
        words >> command >> first >> second;
        if (command == "recording") {
            RecordingMode mode = RecordingMode::Video;
            if (second == "replay")
                mode = RecordingMode::ReplayBuffer;
            else if (second == "audio")
                mode = RecordingMode::Audio;
            if (first == "live")
                runtime.SetRecording(RecordingState::Live, mode);
            else
                runtime.SetRecording(RecordingState::Idle, RecordingMode::None);
        } else if (command == "telemetry") {
            runtime.SetTelemetry(first == "on");
        } else if (command == "hotkey") {
            runtime.CaptureHotkey(first);
        } else if (command == "target") {
            runtime.SetTarget(first == "on");
        } else if (command == "toast") {
            const std::string text = line.size() > 6 ? line.substr(6) : std::string();
            std::string escaped;
            for (char c : text)
                escaped += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
            server.PublishEvent(ce::frontend::webui::SseEvent{"toast", "{\"text\":\"" + escaped + "\",\"kind\":\"info\"}"});
        } else if (command == "screenshot") {
            // The runtime's event, not a ready-made document: the server drains it on its loop thread and publishes
            // the `screenshot` event, which is the path the browser test pins.
            runtime.TakeScreenshotEvent(first.empty() ? std::string("shot-01.png") : first);
        } else if (command == "opens") {
            Say("OK opens " + std::to_string(runtime.settings_file_opens()));
            continue;
        } else if (command == "firstrun") {
            // The wizard's marker: `off` puts it back to absent, and the answer says what the fixture holds now, so a
            // step can tell the page's own apply from a dialog that was only closed.
            if (first == "on")
                runtime.SetFirstRunDone(true);
            else if (first == "off")
                runtime.SetFirstRunDone(false);
            Say(std::string("OK firstrun ") + (runtime.FirstRunDone() ? "true" : "false"));
            continue;
        } else if (command == "refuse") {
            // A runtime that will not write, so a step can watch what a refused Done leaves in the draft.
            runtime.SetRefuseApply(first == "on");
            Say(std::string("OK refuse ") + (first == "on" ? "on" : "off"));
            continue;
        } else if (command == "settings") {
            // Every settings route answering nothing, which is what a session that has closed looks like to the page.
            runtime.SetSettingsAvailable(first == "on");
            Say(std::string("OK settings ") + (first == "on" ? "on" : "off"));
            continue;
        } else if (command == "preview") {
            // "<renders> <last sample> <entries> <draft>": what the Overlay page asked the route for, and the draft it
            // sent, so a test can tell an omitted reset key from the stored text.
            Say("OK preview " + runtime.preview_report());
            continue;
        } else if (command == "camera") {
            // "<renders> <width> <height> <device>": what the Face camera tab asked the camera route for, so a test can
            // count the requests a settled page makes and read the device and the two edges it named.
            Say("OK camera " + runtime.camera_report());
            continue;
        } else if (command == "library") {
            // "<reveals> <recycles> <renames> <segments> <audio> <opens>": what the Library page's actions carried.
            Say("OK library " + runtime.library_report());
            continue;
        } else if (command == "change") {
            // The change set the last apply carried, so a step pins exactly what Add game wrote - and a refused apply says
            // what it tried to write.
            Say("OK change " + runtime.change_report());
            continue;
        } else if (command == "token") {
            Say("READY url=" + server.BootstrapUrl(server.IssueBootstrapToken(WebUiNowMs())));
            continue;
        } else if (command == "stop") {
            server.Stop();
        } else if (!command.empty()) {
            Say("ERROR unknown command " + command);
            continue;
        }
        Say("OK " + command);
    }
    server.Stop();
}

// The fixture's schema is the shape a page reads, so its camera row has to publish the word the product publishes: the
// route treats exactly that word as "the camera the settings name", and a browser step that reset the row would
// otherwise pass against a default no schema has.
TEST(WebUiFixtureServer, TheCameraRowPublishesTheSchemasDefault) {
    ScriptedRuntime runtime;
    const SettingsDocument schema = runtime.DescribeSettings();
    ASSERT_TRUE(schema.available);
    ce::frontend::webui::JsonValue document;
    const ce::frontend::webui::JsonParseResult parsed =
        ce::frontend::webui::ParseJson(schema.json, document, ce::frontend::webui::JsonLimits{});
    ASSERT_TRUE(parsed.ok()) << "the fixture's schema is not JSON: error " << static_cast<int>(parsed.error);
    ASSERT_EQ(document.kind, ce::frontend::webui::JsonKind::Array);
    std::string published;
    bool found = false;
    for (const ce::frontend::webui::JsonValue& entry : document.items) {
        std::string section;
        std::string key;
        if (!entry.GetString("section", section) || !entry.GetString("key", key))
            continue;
        if (section != "FaceCamera" || key != "device")
            continue;
        found = entry.GetString("default", published);
    }
    ASSERT_TRUE(found) << "the fixture describes no FaceCamera.device row";
    EXPECT_EQ(published, ce::config::defaults::kFaceCameraDevice)
        << "the fixture publishes a camera default the schema does not, so a reset would send a word nothing reads";
}

}  // namespace

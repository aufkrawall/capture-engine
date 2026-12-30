// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// In-memory fakes for the web UI's injected seams (llm-wiki/webui.md, invariant 2 and section 12).
//
// `FakeTransport` is a socket-free WebUiTransport: the test decides which peers are readable, hands the server
// raw request bytes and reads back whatever the server wrote, including the bytes of a connection the server has
// already closed (a browser tab sees those too). `FakeRuntime` answers the facade with values a test sets, so a
// route is exercised without a runtime, a helper or a capture.

#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_runtime_facade.h"
#include "frontend/webui/webui_transport.h"

namespace ce::frontend::webui::testing {

class FakeTransport final : public WebUiTransport {
public:
    bool Listen(uint16_t& port, std::string& error) override {
        (void)error;
        listening = true;
        port = bound_port;
        return true;
    }
    void StopListening() override { listening = false; }

    // Never blocks: the test is the clock. What the server asked for is kept so a test can check the wait it chose
    // and whether it was still watching the listener.
    bool Poll(int timeout_ms, const WebUiPollInterest& interest, WebUiPollReady& ready) override {
        last_poll_timeout = timeout_ms;
        last_interest = interest;
        ++polls;
        ready.readable.clear();
        ready.writable.clear();
        ready.woken = pending_wakes.exchange(0) > 0;
        if (listening && interest.accept && !accept_queue.empty())
            ready.readable.push_back(kWebUiListenerSocket);
        for (const auto& entry : peers) {
            if (!entry.second.in.empty())
                ready.readable.push_back(entry.first);
        }
        for (WebUiSocket socket : interest.want_write) {
            if (peers.count(socket) != 0 && blocked_sockets.count(socket) == 0)
                ready.writable.push_back(socket);
        }
        return true;
    }

    // The one member the server's other threads call.
    void Wake() override {
        ++wakes;
        ++pending_wakes;
    }

    WebUiSocket Accept() override {
        if (accept_queue.empty())
            return -1;
        const WebUiSocket socket = accept_queue.front();
        accept_queue.erase(accept_queue.begin());
        // Bytes a test delivered before the accept are already waiting: accepting must not discard them.
        peers.try_emplace(socket);
        return socket;
    }

    int Receive(WebUiSocket socket, char* buffer, size_t capacity) override {
        auto it = peers.find(socket);
        if (it == peers.end())
            return -1;
        Peer& peer = it->second;
        if (peer.in.empty())
            return -2;  // would block
        const size_t take = peer.in.size() < capacity ? peer.in.size() : capacity;
        peer.in.copy(buffer, take);
        peer.in.erase(0, take);
        return static_cast<int>(take);
    }

    int Send(WebUiSocket socket, const char* data, size_t length) override {
        auto it = peers.find(socket);
        if (it == peers.end())
            return -1;
        if (failing_sockets.count(socket) != 0)
            return -1;  // the peer is gone: the server must drop the connection
        if (blocked_sockets.count(socket) != 0)
            return 0;  // the peer stopped reading
        it->second.out.append(data, length);
        return static_cast<int>(length);
    }

    void Close(WebUiSocket socket) override {
        auto it = peers.find(socket);
        if (it == peers.end())
            return;
        // A closed connection's bytes are moved aside: this is what the tab already received.
        finished[socket].append(it->second.out);
        peers.erase(it);
    }

    // ---- test side ------------------------------------------------------------------------------------------
    WebUiSocket Connect() {
        const WebUiSocket socket = next_socket++;
        accept_queue.push_back(socket);
        return socket;
    }
    void Deliver(WebUiSocket socket, std::string_view bytes) { peers[socket].in.append(bytes); }
    // Everything the server wrote for `socket`, open or closed.
    std::string Output(WebUiSocket socket) const {
        std::string text;
        auto finished_it = finished.find(socket);
        if (finished_it != finished.end())
            text.append(finished_it->second);
        auto live = peers.find(socket);
        if (live != peers.end())
            text.append(live->second.out);
        return text;
    }
    bool IsOpen(WebUiSocket socket) const { return peers.find(socket) != peers.end(); }
    size_t open_connections() const { return peers.size(); }

    uint16_t bound_port = 41234;
    bool listening = false;
    std::map<WebUiSocket, std::string> finished;
    std::set<WebUiSocket> failing_sockets;
    std::set<WebUiSocket> blocked_sockets;
    int last_poll_timeout = -1;
    WebUiPollInterest last_interest;
    size_t polls = 0;
    std::atomic<size_t> wakes{0};
    std::atomic<size_t> pending_wakes{0};

private:
    struct Peer {
        std::string in;
        std::string out;
    };
    std::map<WebUiSocket, Peer> peers;
    std::vector<WebUiSocket> accept_queue;
    WebUiSocket next_socket = 1;
};

class FakeRuntime final : public RuntimeFacade {
public:
    bool GetStatus(StatusSnapshot& out) override {
        if (!alive)
            return false;
        out = status;
        return true;
    }
    bool GetTarget(TargetSnapshot& out) override {
        if (!has_target)
            return false;
        out = target;
        return true;
    }

    // The runtime events the app's event loop would hand over (webui_events.h). A test pushes them where the loop
    // would and the server drains them on its own tick, exactly as the production facade does.
    void QueueRuntimeEvent(RuntimeEvent event) override { runtime_events.push_back(std::move(event)); }
    void DrainRuntimeEvents(std::vector<RuntimeEvent>& out) override {
        for (RuntimeEvent& event : runtime_events)
            out.push_back(std::move(event));
        runtime_events.clear();
    }

    CommandResult StartRecording(RecordingMode mode) override { return Record(start_mode_result, mode); }
    CommandResult StopRecording() override { return Record(stop_result, RecordingMode::None); }
    CommandResult ToggleRecording(RecordingMode mode) override { return Record(start_mode_result, mode); }
    CommandResult SaveReplay() override { return Record(save_replay_result, RecordingMode::None); }
    CommandResult TakeScreenshot() override { return Record(screenshot_result, RecordingMode::None); }
    CommandResult ToggleOverlay() override { return Record(overlay_result, RecordingMode::None); }
    CommandResult ToggleBenchmark() override { return Record(benchmark_result, RecordingMode::None); }
    CommandResult LaunchTarget(std::string_view command) override {
        last_launch.assign(command);
        return launch_result;
    }
    // This fake never launches through the agent: it records the call and answers what the test scripts. Setting the link
    // here is what makes `Agent()` answer, which is the seam the Games routes ask for their own two discovery ops.
    void SetAgentLink(ce::frontend::agent::AgentLink* link) override { agent = link; }
    // The session's one agent as a route reads it. A test sets `agent` to a scripted `agent::FakeAgent`; the default null is
    // "no agent is running", which is what a runtime without one says.
    ce::frontend::agent::AgentLink* Agent() override { return agent; }
    CommandResult OpenSettingsFile() override {
        ++settings_file_opens;
        return open_settings_result;
    }

    bool ReadPlatformSetup(SetupSnapshot& out) override {
        out = setup;
        return setup_known;
    }
    CommandResult RequestPlatformSetup(SetupAction action) override {
        setup_actions.push_back(action);
        return setup_result;
    }

    // The settings routes read these answers; a test sets the document it wants the runtime to have written (the
    // shapes belong to webui_settings_api.h) and the facade's translation is not part of what a route test covers.
    SettingsDocument DescribeSettings() override { return describe_settings; }
    SettingsDocument SnapshotSettings() override {
        ++snapshot_reads;
        return snapshot_settings;
    }
    SettingsDocument ParseSettingsImport(std::string_view ini) override {
        last_import_text.assign(ini);
        ++import_reads;
        return import_settings;
    }
    bool ResolveSettingsPaths(SettingsPaths& out) override {
        if (!paths_known)
            return false;
        out = settings_paths;
        return true;
    }
    SettingsApplyResult ApplySettings(const SettingsChange& change) override {
        last_change = change;
        ++applies;
        return apply_result;
    }
    SettingsApplyResult ApplySettingsTogether(uint64_t base_revision,
                                              const std::vector<SettingsChange>& changes) override {
        last_together_revision = base_revision;
        last_changes = changes;
        ++together_applies;
        return apply_result;
    }
    SettingsApplyResult RemoveProfile(std::string_view name, uint64_t base_revision) override {
        last_removed_profile.assign(name);
        last_removed_revision = base_revision;
        ++profile_removals;
        return remove_profile_result;
    }
    SettingsApplyResult ReplaceProfile(std::string_view old_name, const SettingsChange& replacement,
                                       uint64_t base_revision) override {
        last_replaced_old.assign(old_name);
        last_replacement = replacement;
        last_replaced_revision = base_revision;
        ++profile_replacements;
        return replace_profile_result;
    }

    // The preview the route asks for: a test sets the image it wants rendered, and the arguments the route handed
    // over are kept so a test can check the sample, the canvas and the draft it forwarded.
    PreviewImage RenderOverlayPreview(uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft) override {
        ++preview_renders;
        last_preview_sample = sample;
        last_preview_width = width;
        last_preview_height = height;
        last_preview_draft = draft;
        return preview_image;
    }

    // The camera list the route resolves the row's text against: a test sets the rows the runtime would report, and the
    // number of reads is kept so a test can prove the route reads it once per named device and never for the configured
    // camera.
    std::vector<CameraEntry> EnumerateCameras() override {
        ++camera_enumerations;
        return cameras;
    }
    std::vector<TargetSnapshot> RecentTargets() override { return recent_targets; }
    DeviceInventory EnumerateDevices() override {
        ++device_enumerations;
        return devices;
    }
    AudioLevels ReadAudioLevels() override { return audio_levels; }
    std::string ReadSensorTimes() override {
        ++sensor_times_reads;
        return sensor_times;
    }
    ListenOutcome ListenToMicrophone(std::string_view id) override {
        listened_to.emplace_back(id);
        return listen_outcome;
    }

    // The camera frame the route asks for: a test sets the image (or the refusal) it wants answered, and the device and
    // the two requested edges the route forwarded are kept, so a test can check the parse rather than the pixels.
    PreviewImage RenderCameraPreview(std::string_view device, uint32_t width, uint32_t height) override {
        ++camera_previews;
        last_camera_device.assign(device);
        last_camera_width = width;
        last_camera_height = height;
        return camera_image;
    }

    // The hotkey capture the route arms (webui_hotkey_api.h): a test sets the answer the runtime would give - started
    // with its request and wait, busy, unsupported - and the wait the route forwarded is kept, so the parse is what a
    // route test checks rather than a real hook.
    HotkeyCaptureResult BeginHotkeyCapture(uint32_t timeout_ms) override {
        ++capture_begins;
        last_capture_timeout = timeout_ms;
        return begin_capture_result;
    }
    HotkeyCaptureResult CancelHotkeyCapture() override {
        ++capture_cancels;
        return cancel_capture_result;
    }

    // The fake's accepted answer for `request`. Spelled field by field rather than as a braced list, because a list
    // like this one silently omits every member a later CommandResult adds - which is exactly the finding the clang-tidy
    // ratchet counted once per translation unit that includes this header.
    static CommandResult Accepted(uint64_t request) {
        CommandResult result;
        result.outcome = CommandOutcome::Accepted;
        result.request = request;
        return result;
    }

    AudioLevels audio_levels;
    std::string sensor_times;
    int sensor_times_reads = 0;
    ListenOutcome listen_outcome = ListenOutcome::Listening;
    std::vector<std::string> listened_to;
    StatusSnapshot status;
    TargetSnapshot target;
    std::vector<TargetSnapshot> recent_targets;  // newest first, what "Recently detected" lists
    bool has_target = false;
    bool alive = true;
    // The desktop-user agent the Games routes ask, or null for "no agent is running" (tests/webui_fakes.h).
    ce::frontend::agent::AgentLink* agent = nullptr;
    // What the app's event loop queued for the page, in the order it queued it (webui_events.h).
    std::vector<RuntimeEvent> runtime_events;
    CommandResult start_mode_result = Accepted(11);
    CommandResult stop_result = Accepted(12);
    CommandResult save_replay_result = Accepted(13);
    CommandResult screenshot_result = Accepted(14);
    CommandResult overlay_result = Accepted(15);
    CommandResult benchmark_result = Accepted(16);
    CommandResult launch_result = Accepted(17);
    CommandResult open_settings_result = Accepted(0);
    SetupSnapshot setup;
    bool setup_known = true;
    CommandResult setup_result = Accepted(18);
    std::vector<SetupAction> setup_actions;
    std::string last_launch;
    int settings_file_opens = 0;
    SettingsDocument describe_settings;
    SettingsDocument snapshot_settings;
    SettingsDocument import_settings;
    SettingsPaths settings_paths;
    bool paths_known = false;
    SettingsApplyResult apply_result;
    SettingsChange last_change;
    // What the last ApplySettingsTogether carried, and how often it was called.
    std::vector<SettingsChange> last_changes;
    uint64_t last_together_revision = 0;
    int together_applies = 0;
    std::string last_import_text;  // the document a draft preview handed to the runtime
    int snapshot_reads = 0;
    int import_reads = 0;
    int applies = 0;
    SettingsApplyResult remove_profile_result;
    std::string last_removed_profile;
    uint64_t last_removed_revision = 0;
    int profile_removals = 0;
    SettingsApplyResult replace_profile_result;
    std::string last_replaced_old;
    SettingsChange last_replacement;
    uint64_t last_replaced_revision = 0;
    int profile_replacements = 0;
    PreviewImage preview_image;
    uint32_t last_preview_sample = 0;
    uint32_t last_preview_width = 0;
    uint32_t last_preview_height = 0;
    std::vector<SettingEdit> last_preview_draft;
    int preview_renders = 0;
    PreviewImage camera_image;
    std::vector<CameraEntry> cameras;
    int camera_enumerations = 0;
    DeviceInventory devices;
    int device_enumerations = 0;
    std::string last_camera_device;
    uint32_t last_camera_width = 0;
    uint32_t last_camera_height = 0;
    int camera_previews = 0;
    HotkeyCaptureResult begin_capture_result{HotkeyCaptureOutcome::Started, 21, 5000, ""};
    HotkeyCaptureResult cancel_capture_result{HotkeyCaptureOutcome::Canceled, 0, 0, ""};
    uint32_t last_capture_timeout = 0;
    int capture_begins = 0;
    int capture_cancels = 0;

private:
    CommandResult Record(const CommandResult& result, RecordingMode mode) {
        last_mode = mode;
        return result;
    }

public:
    RecordingMode last_mode = RecordingMode::None;
};

// A packed bundle made of exactly the assets a test needs, in the format the packer writes.
inline std::string PackBundleForTest(const std::vector<std::pair<std::string, std::string>>& assets) {
    auto append_u32 = [](std::string& out, uint32_t value) {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
        out.push_back(static_cast<char>((value >> 16) & 0xFF));
        out.push_back(static_cast<char>((value >> 24) & 0xFF));
    };
    std::string blob = "CEWA1\n";
    append_u32(blob, static_cast<uint32_t>(assets.size()));
    for (const auto& asset : assets) {
        const std::string fields[] = {asset.first, "text/html; charset=utf-8", "etag", asset.second};
        for (const std::string& field : fields) {
            append_u32(blob, static_cast<uint32_t>(field.size()));
            blob.append(field);
        }
    }
    return blob;
}

}  // namespace ce::frontend::webui::testing

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The web UI fixture server (llm-wiki/webui-plan.md section 12 "Browser E2E"): the real server, the real winsock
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
//   opens                                      "OK opens <n>": how often the page asked to open the settings file
//   token                                      a fresh bootstrap link
//   stop                                       closes the server the way CaptureEngine's exit does
// End of input ends the test.
#include "frontend/webui/webui_server.h"

#include "include/cengine/cengine.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::CommandOutcome;
using ce::frontend::webui::CommandResult;
using ce::frontend::webui::HealthEntry;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RecordingMode;
using ce::frontend::webui::RecordingState;
using ce::frontend::webui::RuntimeFacade;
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
        status_.runtime_state = CE_RUNTIME_READY;
        status_.output_folder = "Videos";
        status_.health = {HealthEntry{"capture", true, "Capture ready"}};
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
        return CommandResult{CommandOutcome::Accepted, ++request_, ""};
    }

    CommandResult OpenSettingsFile() override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++settings_file_opens_;
        return CommandResult{CommandOutcome::Accepted, 0, ""};
    }
    int settings_file_opens() {
        std::lock_guard<std::mutex> lock(mutex_);
        return settings_file_opens_;
    }

    CommandResult SetRecording(RecordingState state, RecordingMode mode) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.recording.state = state;
        status_.recording.mode = mode;
        status_.recording_state = state == RecordingState::Live ? CE_RECORDING_LIVE : CE_RECORDING_IDLE;
        if (state == RecordingState::Live)
            live_since_ms_ = WebUiNowMs();
        return CommandResult{CommandOutcome::Accepted, ++request_, ""};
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

private:
    static CommandResult Accepted() { return CommandResult{CommandOutcome::Accepted, 1, ""}; }

    std::mutex mutex_;
    StatusSnapshot status_;
    TargetSnapshot target_;
    bool has_target_ = false;
    bool telemetry_ = false;
    int settings_file_opens_ = 0;
    int64_t live_since_ms_ = 0;
    uint64_t request_ = 100;
    std::string last_launch_;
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
    WebUiServer server(*transport, runtime, preferences, assets, SystemRandomBytes,
                       [](int32_t, const std::string& line) { std::fputs((line + "\n").c_str(), stderr); });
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
        } else if (command == "target") {
            runtime.SetTarget(first == "on");
        } else if (command == "toast") {
            const std::string text = line.size() > 6 ? line.substr(6) : std::string();
            std::string escaped;
            for (char c : text)
                escaped += (c == '"' || c == '\\') ? std::string("\\") + c : std::string(1, c);
            server.PublishEvent(ce::frontend::webui::SseEvent{"toast", "{\"text\":\"" + escaped + "\",\"kind\":\"info\"}"});
        } else if (command == "opens") {
            Say("OK opens " + std::to_string(runtime.settings_file_opens()));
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

}  // namespace

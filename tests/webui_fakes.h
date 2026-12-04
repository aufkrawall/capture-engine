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
    CommandResult OpenSettingsFile() override {
        ++settings_file_opens;
        return open_settings_result;
    }

    StatusSnapshot status;
    TargetSnapshot target;
    bool has_target = false;
    bool alive = true;
    CommandResult start_mode_result{CommandOutcome::Accepted, 11, ""};
    CommandResult stop_result{CommandOutcome::Accepted, 12, ""};
    CommandResult save_replay_result{CommandOutcome::Accepted, 13, ""};
    CommandResult screenshot_result{CommandOutcome::Accepted, 14, ""};
    CommandResult overlay_result{CommandOutcome::Accepted, 15, ""};
    CommandResult benchmark_result{CommandOutcome::Accepted, 16, ""};
    CommandResult launch_result{CommandOutcome::Accepted, 17, ""};
    CommandResult open_settings_result{CommandOutcome::Accepted, 0, ""};
    std::string last_launch;
    int settings_file_opens = 0;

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

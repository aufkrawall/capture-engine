// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The server-sent-event hub (llm-wiki/webui.md, invariant 5.6).
//
// One stream per tab; the hub owns the coalescing rules so no route can flood a page:
//   * `status` is coalesced to at most 4 Hz per client, with the latest value winning (a burst of
//     runtime events becomes one frame), and a document equal to the one the client already has is not
//     sent again: the server samples at 4 Hz, but an idle engine costs the page no parse and no repaint;
//   * every other event is forwarded immediately;
//   * a ping keeps a quiet stream alive every 15 s;
//   * a failed send drops the client instead of retrying into a closed socket.
// The clock and the send function are injected, so the coalescing and the ping timing are unit tested
// without a socket or a sleep.

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui {

struct SseEvent {
    std::string name;  // "status", "toast", "settings", "agent", "recording", ...
    std::string data;  // one JSON document, no newlines
};

class SseHub {
public:
    // Returns false when the bytes did not reach the client; the hub then drops it.
    using SendFunction = std::function<bool(uint64_t client, std::string_view bytes)>;

    static constexpr int64_t kStatusIntervalMs = 250;  // 4 Hz
    static constexpr int64_t kPingIntervalMs = 15000;

    void SetSendFunction(SendFunction send) { send_ = std::move(send); }

    // Registers a client at `now_ms`, which starts its ping interval; its first status frame is not held back.
    // False means the client is already gone and must not be counted.
    bool AddClient(uint64_t client, int64_t now_ms);
    void RemoveClient(uint64_t client);
    size_t client_count() const { return coalesced_.size(); }

    // Publishes an event to every client. A `status` event is stored per client and flushed by Tick() when
    // its 250 ms window has passed; everything else is written now.
    void Publish(const SseEvent& event, int64_t now_ms);
    // Flushes due coalesced events and sends the ping when due. Safe to call on every poll tick.
    void Tick(int64_t now_ms);

    // Counters for the `[WebUI.SSE]` log lines and for the tests.
    struct Statistics {
        uint64_t events_published = 0;
        uint64_t events_coalesced = 0;
        uint64_t clients_dropped = 0;
        uint64_t pings = 0;
        uint64_t status_unchanged = 0;  // samples a client already had, so nothing was sent
        uint64_t status_sent = 0;       // status frames written, one per client
        uint64_t events_forwarded = 0;  // other events published (toast, settings, ...), one per Publish
    };
    const Statistics& statistics() const { return statistics_; }

    // The exact wire form of an event, exposed for the fixture server and for golden tests.
    static std::string FormatEvent(std::string_view name, std::string_view data);
    static std::string FormatPing();

private:
    struct Client {
        bool status_sent = false;  // the first frame is never held back by the 250 ms window
        int64_t last_status_ms = 0;
        int64_t last_ping_ms = 0;
        std::string pending_status;  // empty = nothing pending
        std::string sent_status;     // the document the client has
    };

    bool SendTo(uint64_t client, std::string_view bytes);

    SendFunction send_;
    std::map<uint64_t, Client> coalesced_;
    Statistics statistics_;
};

}  // namespace ce::frontend::webui

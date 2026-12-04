// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_sse.h"

#include <algorithm>
#include <utility>

namespace ce::frontend::webui {

std::string SseHub::FormatEvent(std::string_view name, std::string_view data) {
    std::string frame;
    frame.reserve(name.size() + data.size() + 16);
    frame.append("event: ");
    frame.append(name);
    frame.push_back('\n');
    // A data field ends at a newline, so a multi-line document becomes several data fields and the client
    // joins them back with '\n'. A trailing newline does not produce an extra empty field.
    size_t offset = 0;
    for (;;) {
        const size_t newline = data.find('\n', offset);
        const size_t end = newline == std::string_view::npos ? data.size() : newline;
        frame.append("data: ");
        frame.append(data.substr(offset, end - offset));
        frame.push_back('\n');
        if (newline == std::string_view::npos)
            break;
        offset = newline + 1;
        if (offset > data.size())
            break;
    }
    frame.push_back('\n');
    return frame;
}

std::string SseHub::FormatPing() {
    return ": ping\n\n";
}

bool SseHub::AddClient(uint64_t client) {
    Client state;
    coalesced_[client] = std::move(state);
    return true;
}

void SseHub::RemoveClient(uint64_t client) {
    coalesced_.erase(client);
}

bool SseHub::SendTo(uint64_t client, std::string_view bytes) {
    if (!send_)
        return false;
    return send_(client, bytes);
}

void SseHub::Publish(const SseEvent& event, int64_t now_ms) {
    (void)now_ms;
    ++statistics_.events_published;
    if (event.name == "status") {
        // The latest value wins; the frame goes out on the next Tick that is 250 ms after the last one.
        for (auto& entry : coalesced_) {
            entry.second.pending_status = event.data;
            ++statistics_.events_coalesced;
        }
        return;
    }
    const std::string frame = FormatEvent(event.name, event.data);
    std::vector<uint64_t> dropped;
    for (const auto& entry : coalesced_) {
        if (!SendTo(entry.first, frame))
            dropped.push_back(entry.first);
    }
    for (uint64_t client : dropped) {
        coalesced_.erase(client);
        ++statistics_.clients_dropped;
    }
}

void SseHub::Tick(int64_t now_ms) {
    std::vector<uint64_t> dropped;
    for (auto& entry : coalesced_) {
        Client& state = entry.second;
        if (!state.pending_status.empty() && now_ms - state.last_status_ms >= kStatusIntervalMs) {
            if (!SendTo(entry.first, FormatEvent("status", state.pending_status))) {
                dropped.push_back(entry.first);
                continue;
            }
            state.pending_status.clear();
            state.last_status_ms = now_ms;
        }
        // A ping is only needed when nothing else went out for 15 s; the stream's first frames carry the page.
        if (now_ms - state.last_ping_ms >= kPingIntervalMs) {
            if (!SendTo(entry.first, FormatPing())) {
                dropped.push_back(entry.first);
                continue;
            }
            state.last_ping_ms = now_ms;
            ++statistics_.pings;
        }
    }
    for (uint64_t client : dropped) {
        coalesced_.erase(client);
        ++statistics_.clients_dropped;
    }
}

}  // namespace ce::frontend::webui

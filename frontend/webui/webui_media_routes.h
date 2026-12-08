// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Library page's two serve paths of webui_media_api.h (the web UI plan, section 13 slice 2 items 2 and 3): one
// bounded byte range of a native MP4/MOV the desktop-user agent opened, and one fragmented-MP4 segment the agent's
// media_segment op wrote.
//
// The route owns the envelope and nothing else: which status each of the two agents' answers maps to, the router's
// uniform {"error":"<code>","message":"<sentence>"} document, the Range grammar and its bound, and the query a segment
// request is read from. Which file may be opened, how a range is read and how a segment is produced are the agent's:
// this file never opens a path a query named with the tray's own token, so an elevated tray cannot read something the
// person at the desk could not (invariant 3). The one file it does open is the segment the agent wrote, and only after
// webui_agent_cache_file.h proved it is a single-link file inside the segment cache this process computes itself - the
// path in the agent's reply is checked, never trusted.
//
// CSRF is not decided here: the request gate already refused a mutating method without the session's token, and both
// addresses are reads, so the per-session cookie is the whole of what admits them. The server adds CSP, nosniff and
// `Cache-Control: no-store` to every /api/ answer, so a route sets only its content type and its media headers.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

#include "frontend/app/log_change_gate.h"
#include "frontend/webui/webui_agent_cache_file.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiMediaRoutes {
public:
    // The frontend's log sink: one complete line per call, 0 info, 1 warning, 2 error. Empty logs nothing.
    using LogSink = std::function<void(int32_t, const std::string&)>;

    // `segment_cache_root` empty selects agent::DefaultSegmentCacheRoot(), the folder the agent writes segments to; a
    // test points it at its own temporary folder.
    explicit WebUiMediaRoutes(RuntimeFacade& runtime, std::wstring segment_cache_root = {}, LogSink log = {});

    // True when `path` is one of the two serve paths (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void HandleMedia(const HttpRequest& request, HttpResponse& out);
    void HandleSegment(const HttpRequest& request, HttpResponse& out);
    // Every request gets its own id, so the reply this route reads is the answer to the request it sent: the agent
    // echoes the id, and a frame that carries another one is treated as unreadable rather than as this answer.
    uint32_t NextRequestId() {
        return ++request_id_;
    }

    // One gated line per kind of segment that could not be read back: a refused read is either a broken cache folder or
    // an agent answering a file it should not, and both are worth a line, not one per request.
    void LogSegmentRead(AgentCacheRead read);

    RuntimeFacade& runtime_;
    std::wstring segment_cache_root_;
    LogSink log_;
    std::mutex log_mutex_;
    ::ce::frontend::ChangeGate read_gate_{60000};
    std::atomic<uint32_t> request_id_{0};
};

}  // namespace ce::frontend::webui

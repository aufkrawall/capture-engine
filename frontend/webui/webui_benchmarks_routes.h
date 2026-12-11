// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Benchmarks page's two serve paths of webui_benchmarks_api.h (the web UI plan, section 13 slice 3): the report
// files the benchmarks folder holds, and one report's bytes.
//
// The route owns the envelope and nothing else: which status each of the agent's answers maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} document, the paging of one folder listing and its bound, and the name a
// report is asked for by. Which folder is listed is the settings', and how a file is opened and read is the agent's:
// this file never calls CreateFileW on a path a query named, so an elevated tray cannot read something the person at
// the desk could not (invariant 3).
//
// CSRF is not decided here: both addresses are reads, so the per-session cookie is the whole of what admits them, and
// the server adds CSP, nosniff and `Cache-Control: no-store` to every /api/ answer.

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiBenchmarksRoutes {
public:
    explicit WebUiBenchmarksRoutes(RuntimeFacade& runtime);

    // True when `path` is one of the three paths (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void HandleList(HttpResponse& out);
    void HandleReport(const HttpRequest& request, HttpResponse& out);
    void HandleOpen(const HttpRequest& request, HttpResponse& out);
    // The report the request names and the file it stands for; false when the answer is already written.
    bool ReadReportName(const HttpRequest& request, std::string& name, std::string& path, HttpResponse& out);
    // Every request gets its own id, so the reply this route reads is the answer to the request it sent: the agent
    // echoes the id, and a frame that carries another one is a disagreement this route treats as unreadable.
    uint32_t NextRequestId() {
        return ++request_id_;
    }

    RuntimeFacade& runtime_;
    std::atomic<uint32_t> request_id_{0};
};

}  // namespace ce::frontend::webui

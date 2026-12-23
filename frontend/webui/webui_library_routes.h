// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Library page's own routes (webui_library_api.h, the web UI plan section 13 slice 2 item 5): the listing of the
// three folders the settings name, one file's probed facts, one picture's bytes, and the four mutations a tile offers
// - rename, recycle, reveal and open.
//
// The route owns the envelope and nothing else: which status each of the agent's answers maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} document, the folder word a mutation resolves, the name rules of
// webui_library_internal.h, and the paging of the three listings. Which folder is listed and which path is joined are
// the settings' and this file's; how a file is opened, probed, moved or recycled is the agent's, so this file never
// calls CreateFileW on a path a query named and never moves a file itself (invariant 3).
//
// CSRF is not decided here: the reads are admitted by the session cookie, and the four mutations are POSTs, so the
// server's request gate already asked for the session's CSRF header before this code ran.

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_library_api.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiLibraryRoutes {
public:
    using LogSink = std::function<void(int32_t, const std::string&)>;

    explicit WebUiLibraryRoutes(RuntimeFacade& runtime, LogSink log = {});

    // True when `path` is one of the six routes (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    // The listing, the probe and the picture read (webui_library_routes.cpp).
    void HandleList(const HttpRequest& request, HttpResponse& out);
    void HandleInfo(const HttpRequest& request, HttpResponse& out);
    void HandleImage(const HttpRequest& request, HttpResponse& out);
    // The four mutations (webui_library_actions.cpp): the body they read, the path they join and the answer each agent
    // op's status becomes.
    void HandleRename(const HttpRequest& request, HttpResponse& out);
    void HandleRecycle(const HttpRequest& request, HttpResponse& out);
    void HandleReveal(const HttpRequest& request, HttpResponse& out);
    void HandleOpen(const HttpRequest& request, HttpResponse& out);

    // Every request gets its own id, so the reply this route reads is the answer to the request it sent.
    uint32_t NextRequestId() {
        return ++request_id_;
    }

    RuntimeFacade& runtime_;
    LogSink log_;
    std::atomic<uint32_t> request_id_{0};
};

}  // namespace ce::frontend::webui

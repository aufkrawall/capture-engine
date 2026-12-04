// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The route table of the web UI (llm-wiki/webui.md, slice 1A commit 9-10).
//
// The server owns the transport, the bootstrap link, the request gate and the event stream; everything a
// page can ask for lives here, over the RuntimeFacade, so each route is unit tested with a fake runtime and
// without a socket. Paths arrive relative to the session prefix (the server strips "/s/<prefix>"): "/" is
// the page itself, "/api/v1/..." is the API, "/events" is the stream and anything else is an asset.

#include <cstdint>
#include <string>
#include <string_view>

#include "frontend/webui/webui_asset_bundle.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

struct RouteContext {
    std::string_view session_prefix;
    std::string_view csrf_token;
    std::string_view api_version;  // "2.3"
    std::string_view app_version;
    int64_t now_ms = 0;
};

enum class RouteOutcome {
    Handled,     // `out` carries the answer
    NotFound,    // no asset, no route: the server sends its own 404 page
    EventStream, // the server upgrades this connection and keeps it open
};

class WebUiRouter {
public:
    WebUiRouter(RuntimeFacade& runtime, const AssetBundle& assets, PreferencesStore& preferences);

    RouteOutcome Handle(const HttpRequest& request, const RouteContext& context, HttpResponse& out);

    // The status document, shared by GET /api/v1/status and the `status` event so the page cannot see two
    // different shapes. A gone runtime produces the "stopped" document rather than an error.
    std::string BuildStatusJson(int64_t now_ms) const;
    std::string BuildTargetJson(int64_t now_ms) const;

    // Writes the uniform error document {"error":"<code>","message":"<sentence>"}.
    static void WriteError(HttpResponse& out, int status, std::string_view code, std::string_view message);

private:
    RouteOutcome HandleApi(const HttpRequest& request, std::string_view path, const RouteContext& context,
                           HttpResponse& out);
    RouteOutcome HandleCommands(const HttpRequest& request, std::string_view name, HttpResponse& out);
    RouteOutcome HandlePreferences(const HttpRequest& request, HttpResponse& out);
    void ServeAsset(std::string_view path, bool immutable, HttpResponse& out) const;

    RuntimeFacade& runtime_;
    const AssetBundle& assets_;
    PreferencesStore& preferences_;
};

}  // namespace ce::frontend::webui

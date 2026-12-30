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
#include <optional>
#include <string>
#include <string_view>

#include "frontend/webui/webui_asset_bundle.h"
#include "frontend/webui/webui_audio_routes.h"
#include "frontend/webui/webui_benchmarks_routes.h"
#include "frontend/webui/webui_diagnostics_routes.h"
#include "frontend/webui/webui_camera_routes.h"
#include "frontend/webui/webui_games_routes.h"
#include "frontend/webui/webui_hotkey_routes.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_library_routes.h"
#include "frontend/webui/webui_media_routes.h"
#include "frontend/webui/webui_overlay_routes.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_runtime_facade.h"
#include "frontend/webui/webui_settings_routes.h"
#include "frontend/webui/webui_setup_routes.h"
#include "frontend/webui/webui_thumbnail_routes.h"

namespace ce::frontend::webui {

struct RouteContext {
    std::string_view session_prefix;
    std::string_view csrf_token;
    std::string_view api_version;  // "2.5"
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
    // `log` is the frontend's sink for the lines a route writes itself - the Games page's rescan, its add and its folded
    // refusals - so a decision is logged where it is taken; the server passes its own sink and a test that does not read
    // lines passes nothing.
    WebUiRouter(RuntimeFacade& runtime, const AssetBundle& assets, PreferencesStore& preferences,
                const WebUiGamesRoutes::LogSink& log = {}, std::wstring segment_cache_root = {});

    RouteOutcome Handle(const HttpRequest& request, const RouteContext& context, HttpResponse& out);

    // The status document, shared by GET /api/v1/status and the `status` event so the page cannot see two
    // different shapes. A gone runtime produces the "stopped" document rather than an error.
    // `settings_revision` receives the revision the document carries, or nothing when the runtime did not answer: the
    // server announces a change as the `settings` event from this same reading, so the two cannot disagree.
    std::string BuildStatusJson(int64_t now_ms, std::optional<uint64_t>* settings_revision = nullptr) const;
    std::string BuildTargetJson(int64_t now_ms) const;
    std::string BuildDevicesJson() const;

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
    // The /api/v1/settings/* routes (webui_settings_api.h), which own their paths end to end.
    WebUiSettingsRoutes settings_;
    // The /api/v1/overlay/preview route (webui_overlay_api.h): the pixels the Overlay page paints.
    WebUiOverlayRoutes overlay_;
    // The /api/v1/camera/preview route (webui_camera_api.h): the frame the Face camera tab paints.
    WebUiCameraRoutes camera_;
    WebUiAudioRoutes audio_;
    // The two /api/v1/hotkey/capture routes (webui_hotkey_api.h): the runtime's own capture behind a hotkey row.
    WebUiHotkeyRoutes hotkey_;
    // /api/v1/setup (webui_setup_api.h): the tray menu's setup items.
    WebUiSetupRoutes setup_;
    // The four /api/v1/games routes (webui_games_api.h): the installed-game scan, the rescan, the folder choice and the
    // profile an add writes through the settings editor's own path.
    WebUiGamesRoutes games_;
    // The two /api/v1/library serve paths (webui_media_api.h): one byte range of a native MP4/MOV the agent opened, and
    // one fragmented-MP4 segment the agent's media_segment op wrote.
    WebUiMediaRoutes media_;
    // The two /api/v1/benchmarks serve paths (webui_benchmarks_api.h): the reports the settings' benchmarks folder holds,
    // and one report's bytes.
    WebUiBenchmarksRoutes benchmarks_;
    // The /api/v1/diagnostics addresses (webui_diagnostics_api.h): the settings file, the session logs and the redacted
    // summary of the Settings page's Backup and logs tab, and the page's report of a failed load.
    WebUiDiagnosticsRoutes diagnostics_;
    // The one /api/v1/library/thumbnail route (webui_thumbnail_api.h): the picture a Library tile shows, served out of
    // the desktop-user agent's cache after the agent built it.
    WebUiThumbnailRoutes thumbnail_;
    // The Library page's seven routes (webui_library_api.h): the three folders the settings name, one file's probed
    // facts, one picture's bytes, and the four mutations a tile offers.
    WebUiLibraryRoutes library_;
};

}  // namespace ce::frontend::webui

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The two hotkey capture routes of webui_hotkey_api.h (the web UI plan, section 13 slice 1C item 8: "Settings (Hotkeys
// uses capture)"): arming and disarming the runtime's own keyboard capture for a hotkey row.
//
// The route owns the envelope and nothing else: which status each of the C API's answers maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} document, and the bound on the request body. The recording is the
// runtime's (ce_hotkey_capture_begin through the RuntimeFacade): its keyboard hook consumes every key press while the
// capture runs, which is the whole reason the page does not listen for keydown itself.
//
// CSRF is not decided here: the request gate already refused a missing or wrong X-CE-CSRF on a mutating method, and the
// server adds CSP and `Cache-Control: no-store` to every /api/ answer, so a route sets only its content type.

#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiHotkeyRoutes {
public:
    explicit WebUiHotkeyRoutes(RuntimeFacade& runtime);

    // True when `path` is one of the two capture paths (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void HandleCapture(const HttpRequest& request, HttpResponse& out);
    void HandleCancel(HttpResponse& out);

    RuntimeFacade& runtime_;
};

}  // namespace ce::frontend::webui

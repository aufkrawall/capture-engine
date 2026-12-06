// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The overlay preview route of webui_overlay_api.h (the web UI plan, slice 1D item 4): the pixels the Overlay page's
// pane paints.
//
// The route owns the envelope and nothing else: which status an outcome maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} refusal, and the query bounds. The runtime renders the picture
// (ce_overlay_render_preview through the RuntimeFacade), so a page cannot ask for a sample or a canvas the renderer
// does not have, and the route answers the geometry the runtime actually rendered in the two X-CE headers.
//
// CSRF is not decided here: the request gate already refused a missing or wrong X-CE-CSRF on a mutating method, and
// this route answers GET only. The server adds CSP and `Cache-Control: no-store` to every /api/ answer, so a route
// sets only its content type and the geometry headers - a refusal keeps the uniform JSON document, which the
// no-store rule is keyed on.

#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiOverlayRoutes {
public:
    explicit WebUiOverlayRoutes(RuntimeFacade& runtime);

    // True when `path` is the preview path (with or without the leading '/'); the answer is then in `out`, whatever
    // its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    RuntimeFacade& runtime_;
};

}  // namespace ce::frontend::webui

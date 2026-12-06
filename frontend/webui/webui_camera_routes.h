// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The camera preview route of webui_camera_api.h (the web UI plan, slice 1C item 8): the frame the Recording page's
// Face camera tab paints beside its placement rows.
//
// The route owns the envelope and nothing else: which status each of the C API's answers maps to, the router's
// uniform {"error":"<code>","message":"<sentence>"} document, the query bounds and the row repack. The runtime reads
// the device (ce_camera_preview_frame through the RuntimeFacade), so a page cannot ask for a camera the runtime does
// not have, and the route answers the geometry the runtime actually returned in the two X-CE headers.
//
// CSRF is not decided here: the request gate already refused a missing or wrong X-CE-CSRF on a mutating method, and
// this route answers GET (and HEAD) only. The server adds CSP and `Cache-Control: no-store` to every /api/ answer,
// so a route sets only its content type and the geometry headers.

#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiCameraRoutes {
public:
    explicit WebUiCameraRoutes(RuntimeFacade& runtime);

    // True when `path` is the camera preview path (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    RuntimeFacade& runtime_;
};

}  // namespace ce::frontend::webui

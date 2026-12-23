// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one address of webui_setup_api.h: reads the platform setup and starts one of its actions. The runtime owns what
// an action does; this owns the JSON, the closed list of actions and the statuses. The request gate has already refused
// a POST without the session's CSRF token.

#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiSetupRoutes {
public:
    explicit WebUiSetupRoutes(RuntimeFacade& runtime);

    // True when `path` is the setup address (with or without the leading '/'); the answer is then in `out`.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void HandleRead(HttpResponse& out);
    void HandleAction(const HttpRequest& request, HttpResponse& out);

    RuntimeFacade& runtime_;
};

}  // namespace ce::frontend::webui

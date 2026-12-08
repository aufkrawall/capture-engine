// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The five /api/v1/diagnostics addresses of webui_diagnostics_api.h: the settings file, the session logs and the
// redacted summary the Settings page's Backup and logs tab shows.

#include <functional>
#include <string>
#include <string_view>

#include "frontend/webui/webui_diagnostics_summary.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

struct RouteContext;

// The identity and the machine facts the summary reports, injected so a test controls what it redacts and says; the
// defaults read this process's own (webui_diagnostics_summary.h).
struct DiagnosticsEnvironment {
    std::function<DiagnosticIdentity()> identity = CurrentDiagnosticIdentity;
    std::function<std::string()> windows_version = CurrentWindowsVersion;
    std::function<bool()> elevated = CurrentProcessElevated;
};

class WebUiDiagnosticsRoutes {
public:
    using Environment = DiagnosticsEnvironment;

    explicit WebUiDiagnosticsRoutes(RuntimeFacade& runtime);
    WebUiDiagnosticsRoutes(RuntimeFacade& runtime, Environment environment);

    // True when `path` is one of the five addresses (with or without the leading '/'); the answer is then in `out`.
    bool Handle(const HttpRequest& request, std::string_view path, const RouteContext& context, HttpResponse& out);

private:
    void HandleConfig(HttpResponse& out);
    void HandleSessions(HttpResponse& out);
    void HandleFiles(const HttpRequest& request, HttpResponse& out);
    void HandleTail(const HttpRequest& request, HttpResponse& out);
    void HandleSummary(const RouteContext& context, HttpResponse& out);

    RuntimeFacade& runtime_;
    Environment environment_;
};

}  // namespace ce::frontend::webui

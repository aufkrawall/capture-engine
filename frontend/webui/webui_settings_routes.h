// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The six settings routes of webui_settings_api.h (llm-wiki/webui.md, slice 1B): the schema, the snapshot, the draft
// preview, the apply, the INI import preview and the resolved paths.
//
// The routes own the envelope and nothing else: which status an outcome maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} refusal, and the bound on what a request body may be. Every document a
// route answers with is the runtime's own bytes (the schema array, the snapshot, the import preview) or a document
// built here from plain data (the paths object, the draft's diagnostics), so the page cannot see two shapes for one
// thing. The snapshot and the import preview are answered verbatim: cengine.dll wrote them for the page.
//
// CSRF is not decided here. Every mutating request already passed the request gate (webui_request_gate.h), which
// refuses a missing or wrong X-CE-CSRF before a route runs, and the server adds CSP and `Cache-Control: no-store` to
// every /api/ answer, so a route only sets its content type.
//
// The draft is validation, not a write: a draft carries no revision, is layered over the stored document and is
// validated by the runtime's own loader through the import preview, which is the one thing that decides whether a
// settings document is acceptable. A draft never commits anything.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiSettingsRoutes {
public:
    using LogSink = std::function<void(int32_t level, const std::string& line)>;

    explicit WebUiSettingsRoutes(RuntimeFacade& runtime, LogSink log = {}, PreferencesStore* preferences = nullptr);

    // True when `path` is one of the six settings paths (with or without the leading '/'); the answer is then in
    // `out`, whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void HandleSchema(const HttpRequest& request, HttpResponse& out);
    void HandleSnapshot(const HttpRequest& request, HttpResponse& out);
    void HandleDraft(const HttpRequest& request, HttpResponse& out);
    void HandleApply(const HttpRequest& request, HttpResponse& out);
    void HandleImportPreview(const HttpRequest& request, HttpResponse& out);
    void HandlePaths(const HttpRequest& request, HttpResponse& out);
    void HandlePickFolder(const HttpRequest& request, HttpResponse& out);
    void Log(int32_t level, const std::string& line) const;

    RuntimeFacade& runtime_;
    LogSink log_;
    PreferencesStore* preferences_ = nullptr;
};

}  // namespace ce::frontend::webui

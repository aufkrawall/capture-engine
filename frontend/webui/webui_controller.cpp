// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_controller.h"

#include "frontend/webui/webui_prefs_file.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_runtime_facade_capi.h"

#include <utility>

namespace ce::frontend::webui {

WebUiController::WebUiController(WebUiControllerOptions options) : options_(std::move(options)) {}

WebUiController::~WebUiController() {
    Stop();
}

bool WebUiController::EnsureStarted(std::string& error) {
    if (server_ && server_->accepting_links())
        return true;
    if (server_) {
        // The idle timer ended that session (llm-wiki/webui.md 5.5), or is ending it right now: Stop joins its loop.
        // A click must start a fresh session, not mint a token for a listener that is gone; the next Start gets a new
        // port, new secrets and an empty hub.
        Stop();
    }
    if (!options_.runtime) {
        error = "the runtime is not available";
        return false;
    }
    if (assets_.empty()) {
        if (!LoadAssetBundleFromResource(assets_, error))
            return false;
    }
    transport_ = MakeWinSockTransport();
    runtime_ = MakeCapiRuntimeFacade(options_.runtime, options_.settings_file);
    preferences_ = MakeFilePreferencesStore(options_.preferences_directory, options_.log);
    WebUiServerConfig config;
    config.app_version = options_.app_version;
    config.require_csrf = options_.require_csrf;
    server_ = std::make_unique<WebUiServer>(*transport_, *runtime_, *preferences_, assets_, SystemRandomBytes,
                                            options_.log, config);
    if (!server_->Start(error)) {
        server_.reset();
        transport_.reset();
        runtime_.reset();
        preferences_.reset();
        return false;
    }
    server_->RunLoop();
    return true;
}

bool WebUiController::OpenPage(std::string& url, std::string& error) {
    // The idle timer may end the session between EnsureStarted and the token. The server then refuses the link
    // rather than issuing one for a closing listener, and the second round starts a new session.
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!EnsureStarted(error))
            return false;
        const std::string token = server_->IssueBootstrapToken(WebUiNowMs());
        if (!token.empty()) {
            url = server_->BootstrapUrl(token);
            return true;
        }
        if (server_->accepting_links()) {
            error = "a page link could not be created";
            return false;
        }
    }
    error = "the page server closed while the link was being created";
    return false;
}

void WebUiController::Stop() {
    if (!server_)
        return;
    server_->Stop();
    server_.reset();
    preferences_.reset();
    runtime_.reset();
    transport_.reset();
}

void WebUiController::PublishToast(std::string text, bool error) {
    if (!running())
        return;
    JsonWriter writer(256);
    writer.BeginObject();
    writer.Key("text");
    writer.String(text);
    writer.Key("kind");
    writer.String(error ? "error" : "info");
    writer.EndObject();
    server_->PublishEvent(SseEvent{"toast", writer.complete() ? writer.str() : std::string("{}")});
}

}  // namespace ce::frontend::webui

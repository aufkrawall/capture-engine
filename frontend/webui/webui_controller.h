// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The frontend-facing entry point of the web UI: start the server on demand, open the page, publish toasts,
// stop it again (llm-wiki/webui.md, invariant 4.1).
//
// The controller owns everything the server needs and nothing else: the winsock transport, the facade over
// the runtime handle, the preferences file and the packed asset bundle. It is created by the frontend and
// reused for every "Open CaptureEngine" click, so the page URL (and its per-launch secrets) stays stable while
// the tray runs.

#include <cstdint>
#include <memory>
#include <string>

#include "frontend/webui/webui_asset_bundle.h"
#include "frontend/webui/webui_server.h"
#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

struct WebUiControllerOptions {
    ce_runtime_t* runtime = nullptr;
    std::string app_version;
    std::string preferences_directory;  // "" = %LOCALAPPDATA%\CaptureEngine
    std::wstring settings_file;         // the config.ini this instance runs on; the pages' "Open settings file"
    bool require_csrf = true;
    WebUiLogSink log;
};

class WebUiController {
public:
    explicit WebUiController(WebUiControllerOptions options);
    ~WebUiController();
    WebUiController(const WebUiController&) = delete;
    WebUiController& operator=(const WebUiController&) = delete;

    // Starts the server on first use (loading the bundle and generating the per-launch secrets), then issues a
    // single-use bootstrap token and returns the URL to open. A failure leaves the controller stopped and
    // explains why in `error`; the tray reports it instead of opening a dead link.
    bool OpenPage(std::string& url, std::string& error);
    void Stop();
    bool running() const { return server_ != nullptr && server_->running(); }

    // Shows a short message in an open page. A no-op when nothing is connected. Like OpenPage and Stop it belongs to
    // the tray thread, which owns `server_`; the server queues the event for its own loop thread.
    void PublishToast(std::string text, bool error);
    WebUiServer* server() { return server_.get(); }
    const AssetBundle& assets() const { return assets_; }

private:
    bool EnsureStarted(std::string& error);

    WebUiControllerOptions options_;
    AssetBundle assets_;
    std::unique_ptr<WebUiTransport> transport_;
    std::unique_ptr<RuntimeFacade> runtime_;
    std::unique_ptr<PreferencesStore> preferences_;
    std::unique_ptr<WebUiServer> server_;
};

}  // namespace ce::frontend::webui

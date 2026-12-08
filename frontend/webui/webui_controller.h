// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The frontend-facing entry point of the web UI: start the server on demand, open the page, offer the runtime's
// events to it, stop it again (llm-wiki/webui.md, invariant 4.1).
//
// The controller owns everything the server needs and nothing else: the winsock transport, the desktop-user agent the
// session asks for user-path actions, the facade over the runtime handle, the preferences file and the packed asset
// bundle. It is created by the frontend and reused for every "Open CaptureEngine" click, so the page URL (and its
// per-launch secrets) stays stable while the tray runs.

#include <cstdint>
#include <memory>
#include <string>

#include "frontend/webui/webui_agent_session.h"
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
    // How this session starts its desktop-user agent (llm-wiki/webui.md, "Lifetime"; plan section 8). Empty - the
    // shipped case - builds the real AgentHost over this executable, the folders the settings resolve to and this log.
    // It has no row of its own: the controller is not in the test compile set. The rows build an AgentSession over a
    // fake Spawn directly (tests/test_webui_agent_session.cpp), so no test starts a process.
    AgentSession::Spawn agent_factory;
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
    // Ends the session in one order: the server first (so nothing answers a page any more), then the facade, which
    // holds the agent's link, and only then the agent it started.
    void Stop();
    bool running() const { return server_ != nullptr && server_->running(); }

    // Offers one runtime event to the page (webui_events.h). The app's event loop is the C API's one event consumer, so
    // it calls this for every event it takes; an event no page acts on, and a session that is not running, are both
    // no-ops. The event is queued (never waited on) and the server's own thread delivers it.
    void PublishRuntimeEvent(const ce_event_t& event);
    WebUiServer* server() { return server_.get(); }
    const AssetBundle& assets() const { return assets_; }

private:
    bool EnsureStarted(std::string& error);
    // The factory this session starts its agent with: the injected one, or the real AgentHost over the folders
    // ce_settings_get_resolved_paths answers, which are the only paths the agent may act on.
    AgentSession::Spawn MakeAgentSpawn() const;
    // The roots the settings name right now, read through ce_settings_get_resolved_paths on each call.
    AgentSession::RootsProbe MakeRootsProbe() const;

    WebUiControllerOptions options_;
    AssetBundle assets_;
    std::unique_ptr<WebUiTransport> transport_;
    // This session's agent, created with the server. The facade that keeps its link (`runtime_`) never holds it after the
    // agent goes: `Stop` releases the facade first, and the server's session-end hook drops the link (SetAgentLink) before
    // it stops the agent. The pointer the launch route reads must not outlive the link it points at, on either path.
    std::unique_ptr<AgentSession> agent_;
    std::unique_ptr<RuntimeFacade> runtime_;
    std::unique_ptr<PreferencesStore> preferences_;
    std::unique_ptr<WebUiServer> server_;
};

}  // namespace ce::frontend::webui

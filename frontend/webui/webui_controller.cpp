// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_controller.h"

#include "frontend/agent/agent_host.h"
#include "frontend/webui/webui_events.h"
#include "frontend/webui/webui_prefs_file.h"
#include "frontend/webui/webui_runtime_facade_capi.h"

#include <utility>

namespace ce::frontend::webui {
namespace {

// The five folders and the settings file, from the runtime's own answer (ce_settings_get_resolved_paths). False when
// the runtime did not answer, which ResolveAgentRoots turns into no roots at all. The ABI call lives here, next to the
// handle it needs, so webui_agent_session.cpp - the half the tests compile - calls no ce_* function and its rows need
// no runtime. The filter itself is there, where a row can reach it.
bool ReadResolvedPaths(const ce_runtime_t* runtime, AgentResolvedPaths& out) {
    if (!runtime)
        return false;
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    if (ce_settings_get_resolved_paths(runtime, &paths) != CE_OK)
        return false;
    out.output_dir = paths.output_dir;
    out.replay_dir = paths.replay_dir;
    out.screenshot_dir = paths.screenshot_dir;
    out.benchmark_dir = paths.benchmark_dir;
    out.session_log_dir = paths.session_log_dir;
    out.config_path = paths.config_path;
    return true;
}

}  // namespace

WebUiController::WebUiController(WebUiControllerOptions options) : options_(std::move(options)) {}

WebUiController::~WebUiController() {
    Stop();
}

AgentSession::RootsProbe WebUiController::MakeRootsProbe() const {
    const ce_runtime_t* runtime = options_.runtime;
    return [runtime] {
        return ResolveAgentRoots([runtime](AgentResolvedPaths& out) { return ReadResolvedPaths(runtime, out); });
    };
}

AgentSession::Spawn WebUiController::MakeAgentSpawn() const {
    if (options_.agent_factory)
        return options_.agent_factory;
    // The shipped factory: this executable started as the person at the desktop, with the folders the settings resolve
    // to and this tray's log line sink. Everything the process needs beyond that - the pipe name, the nonce, the
    // kill-on-close job, the admission - is AgentHost's own default, so there is no second copy of it here.
    // The roots are resolved per start, not per session: the session replaces its agent when the settings name other
    // folders (AgentSession::RootsProbe), and the replacement must start with the folders named then.
    agent::AgentHostOptions host;
    host.log = options_.log;
    const AgentSession::RootsProbe roots = MakeRootsProbe();
    const ce_runtime_t* runtime = options_.runtime;
    return [host, roots, runtime](std::string& error) -> std::unique_ptr<agent::AgentLink> {
        agent::AgentHostOptions options = host;
        options.roots = roots();
        // The settings file is read-only to the agent; the runtime's path for it does not change within a session.
        options.files =
            ResolveAgentFiles([runtime](AgentResolvedPaths& out) { return ReadResolvedPaths(runtime, out); });
        auto instance = std::make_unique<agent::AgentHost>(options);
        if (!instance->Start(error))
            return nullptr;
        return instance;
    };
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
    // The session's agent starts before the facade because the facade keeps the link its launch route asks
    // (webui_launch.h); Stop() releases the facade ahead of the agent for that same reason, so the pointer the facade
    // holds never outlives the link it points at. This is the first need: a tray that never opens a page never gets
    // here and spawns nothing. A start that refuses is not a failed session - the link becomes the seam's refusal
    // carrying the reason, so a page that needs an agent reads why this tray has none instead of the generic
    // "not running" sentence.
    // A test's injected factory has no roots of its own to compare, so only the shipped factory gets the probe.
    agent_ = std::make_unique<AgentSession>(MakeAgentSpawn(), options_.log,
                                            options_.agent_factory ? AgentSession::RootsProbe() : MakeRootsProbe());
    runtime_ = MakeCapiRuntimeFacade(options_.runtime, options_.settings_file, &agent_->EnsureLink());
    preferences_ = MakeFilePreferencesStore(options_.preferences_directory, options_.log);
    WebUiServerConfig config;
    config.app_version = options_.app_version;
    config.require_csrf = options_.require_csrf;
    // The server ends a session itself when its idle timer fires or its listener fails, and nothing of the session may
    // outlive it: the facade drops the agent link first (SetAgentLink), then the agent ends, on the loop thread that
    // stopped answering. That order is the one Stop() takes below and for the same reason - the facade holds the link
    // pointer, so it must not outlive it. The pointer is safe because the server is stopped and its thread joined before
    // Stop() releases the session.
    AgentSession* session = agent_.get();
    RuntimeFacade* facade = runtime_.get();
    config.on_session_end = [session, facade] {
        if (facade)
            facade->SetAgentLink(nullptr);
        session->Stop();
    };
    server_ = std::make_unique<WebUiServer>(*transport_, *runtime_, *preferences_, assets_, SystemRandomBytes,
                                            options_.log, config);
    if (!server_->Start(error)) {
        server_.reset();
        // The facade before the agent, in Stop()'s order and for its reason: the facade holds the link the next lines
        // release.
        runtime_.reset();
        preferences_.reset();
        // The listener never answered a page, so the agent this session started has nothing to serve: end it here
        // rather than leave a process behind for a session that does not exist.
        agent_->Stop();
        agent_.reset();
        transport_.reset();
        return false;
    }
    server_->RunLoop();
    return true;
}

bool WebUiController::OpenPage(std::string& url, std::string& error) {
    if (!EnsureStarted(error))
        return false;
    // The idle timer may end the session between EnsureStarted and the token: the server then refuses the link rather
    // than issuing one for a closing listener (`accepting_links()`). That click is answered, not retried. A second
    // EnsureStarted would find a server that is no longer accepting, stop the session it just lost and build another
    // one - a second host and a second agent process for one click - and the listener that is closing could not issue
    // the link anyway. The next click starts the new session, which is where the restart belongs.
    const std::string token = server_->IssueBootstrapToken(WebUiNowMs());
    if (token.empty()) {
        error = server_->accepting_links() ? "a page link could not be created"
                                           : "the page server closed while the link was being created";
        return false;
    }
    url = server_->BootstrapUrl(token);
    return true;
}

void WebUiController::Stop() {
    if (!server_ && !agent_)
        return;
    // The order is the invariant; each step is the reason for the next.
    //   1. The server stops answering first, and its loop is joined and its listener closed when this returns: no
    //      thread of it can reach the facade or the agent any more, and a page cannot ask a dying process anything.
    //      The idle close reaches this same teardown from the loop thread (WebUiServerConfig::on_session_end); this is
    //      the tray's own way to it.
    if (server_) {
        server_->Stop();
        server_.reset();
    }
    //   2. The facade before the agent, because it holds the session's AgentLink pointer (LaunchOptions::agent,
    //      webui_runtime_facade_capi.cpp) and nothing makes it ask the session per call: its own teardown must not
    //      outlive the link it was handed. Inert today - nothing dereferences the pointer after Stop - but the order is
    //      what enforces it, and the failed-start path in EnsureStarted already resets the facade first for the same
    //      reason.
    runtime_.reset();
    //   3. The agent, which is the process and the slowest step here: releasing it is AgentHost's destructor - pipe
    //      closed, exit waited for up to AgentHostOptions::exit_wait_ms, a stubborn instance taken with its job.
    if (agent_) {
        agent_->Stop();
        agent_.reset();
    }
    // The preferences file is the session's own and depends on neither of the two above.
    preferences_.reset();
    //   4. The transport last, which the server's listener used.
    transport_.reset();
}

void WebUiController::PublishRuntimeEvent(const ce_event_t& event) {
    if (!running())
        return;
    RuntimeEvent queued;
    if (!FromRuntimeEvent(event, queued))
        return;
    runtime_->QueueRuntimeEvent(std::move(queued));
}

}  // namespace ce::frontend::webui

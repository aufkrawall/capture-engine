// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Games page's four routes (llm-wiki/webui.md, plan section 13 slice 1C item 8): the cached installed-game scan
// with the profiles the settings hold, the rescan that walks, the folder choice that previews an Add game, and the add
// that creates one profile.
//
// The routes own the envelope and nothing else: which status an answer maps to, the router's uniform
// {"error":"<code>","message":"<sentence>"} refusal, and the bound on a request body. What a page reads is
// webui_games_api.h's document. Three things are worth stating here because they are where this module could go wrong:
//
//   - **It never walks on a read.** GET /api/v1/games asks the agent for the scan it already made (`discover_games`
//     with flags 0). Only POST .../rescan carries the walk flag, so a page that redraws cannot set a machine-wide
//     folder walk in motion on the loop thread, and a redraw of a stopped pass answers the stopped result rather than
//     starting it again (discovery_scan.h's cache).
//   - **It reads the agent per call, never caches the link.** `RuntimeFacade::Agent()` is the session's one link, and
//     the session drops it when it ends; a route that kept it would be a second owner of a pointer the docs keep
//     single. A null link is answered with the seam's own `NoAgentLink` sentence, so a session whose agent refused to
//     start shows that reason instead of a second copy of it.
//   - **It writes no settings itself.** The add composes the change set the settings editor posts - the profile's
//     `process` and `launch` lines, and the conservative capture route when the preview carried the scan's suggestion -
//     and hands it to `RuntimeFacade::ApplySettings`, which is the runtime's own `ce_settings_begin/set/commit`. No
//     second way to the settings file appears, the commit validates the change as an API client's does, and the base
//     revision is the page's, so an add over a settings file that moved is the same 409 the editor knows.
//
// The one security decision here is what a page may name: the folder picker's *start* folder is a folder the settings
// already resolve (the agent admits it against its roots), and the program path an add writes is the program the person
// chose or typed - the agent's launch admission, not this route, is what judges it as an executable. Nothing here reads
// a file, starts a process, or logs a path or a name.
//
// A refused request is one renderable sentence in every arm, and each refusal is logged through the frontend's
// ChangeGate at most once per reason and minute; the actions a person presses (a rescan, an add, a folder choice) log
// one line each, because a press is the event.

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

#include "frontend/agent/agent_protocol.h"
#include "frontend/app/log_change_gate.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiGamesRoutes {
public:
    // The frontend's log sink: one complete line per call, 0 info, 1 warning, 2 error. Empty logs nothing, which is
    // what a unit test that does not read the lines passes.
    using LogSink = std::function<void(int32_t, const std::string&)>;

    explicit WebUiGamesRoutes(RuntimeFacade& runtime, LogSink log = {});

    // True when `path` is one of the four Games paths (with or without the leading '/'); the answer is then in `out`,
    // whatever its status. False leaves `out` untouched for the router's own 404.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    // The listing and the rescan are one document: `walk` is the rescan's own flag, and it is the only thing that
    // makes the agent read the machine.
    void HandleScan(bool walk, HttpResponse& out);
    void HandleChoose(HttpResponse& out);
    void HandleAdd(const HttpRequest& request, HttpResponse& out);
    void HandleRemove(const HttpRequest& request, HttpResponse& out);
    // "Recently detected" and "Running windows" (webui_games_sources.cpp): two reads, the runtime's and the agent's.
    void HandleRecent(HttpResponse& out);
    void HandleRunning(HttpResponse& out);

    // One request to the session's agent, or the seam's own "not running" answer when it has none. Never cached: the
    // session drops the link when it ends, and a route that kept it would hold a pointer to a session that is gone.
    agent::AgentFrame CallAgent(const agent::AgentFrame& request) const;

    void LogLine(int32_t level, const std::string& line);
    // One line per reason and minute: a page that retries a refusal is not an event.
    void LogRefusal(std::string_view reason);

    RuntimeFacade& runtime_;
    LogSink log_;
    std::mutex log_mutex_;
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::webui

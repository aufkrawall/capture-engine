// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one desktop-user agent a page session owns (llm-wiki/webui.md, "Lifetime"; plan section 8).
//
// The agent is a process, so who starts it and who stops it is a lifetime rule and not a detail of whichever route
// happens to need it. Three rules, and each is a line here rather than a comment somewhere else:
//   - it starts on the session's first need and never before. A tray that starts silently, or whose icon is clicked at
//     a page that is already open, spawns nothing: no page, no process.
//   - one per session. The first caller starts it and every later call gets the same link, so a page that reloads, or
//     a second route that needs a user-path action, does not add a process.
//   - it ends with the session, whichever way the session ends: the tray's own Stop, or the server ending it (its idle
//     timer or a listener failure). Both reach Stop() below, so there is one teardown and not two.
//
// A start that refuses does not leave the routes without an answer. They get a NoAgentLink carrying the reason, so the
// page reads why this tray has no agent instead of the seam's generic "not running" sentence.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"

namespace ce::frontend::webui {

// The log sink the frontend passes everywhere (WebUiLogSink in webui_server.h), spelled as its plain type so a lifetime
// unit does not include the HTTP server for one declaration.
using AgentLogSink = std::function<void(int32_t level, const std::string& line)>;

// The five folders and the settings file as the runtime resolves them (ce_resolved_paths_t,
// include/cengine/cengine.h). One field per folder, all strings, so the filter below cannot walk a field the runtime
// does not have and the C ABI's fixed-size buffers stay in the one file that calls it. config_path is here because the
// exclusion is a property of this unit: a caller cannot forget to exclude what the filter never reads.
struct AgentResolvedPaths {
    std::string output_dir;
    std::string replay_dir;
    std::string screenshot_dir;
    std::string benchmark_dir;
    std::string session_log_dir;
    std::string config_path;
};

// Asks the runtime for those folders, or answers false when it did not answer at all (no handle, a failed
// ce_settings_get_resolved_paths). Injected so this unit calls no ce_* function and its rows need no runtime, which is
// why it is in the test compile set (FRONTEND_TEST_SOURCES) and webui_controller.cpp is not.
using AgentPathSource = std::function<bool(AgentResolvedPaths& out)>;

// The single files the agent may read (AgentHostOptions::files): the settings file the runtime resolves, so the page's
// read-only settings viewer reads it as the desktop user without its folder becoming a root. Empty when the runtime
// answers nothing or names no file.
std::vector<std::string> ResolveAgentFiles(const AgentPathSource& source);

// The roots the agent may act on (llm-wiki/webui.md, "When the tray starts it"; plan section 8, "Path confinement"),
// which are the whole of what it may touch. Four rules, each with the failure it prevents:
//   - a folder the settings left empty is dropped. The runtime means its own default by "", and a root of "" confines
//     nothing, so the agent would refuse every path over a root nobody named.
//   - an exact duplicate travels once, so the launch line stays short and the agent's own root walk has no copy of a
//     root to compare twice.
//   - config_path is never a root: the agent acts in the folders, and the settings file is not one it opens files in.
//   - no source, or one that refused, yields no roots at all - AgentHost's own "this tray admits no path" state - so a
//     runtime that cannot answer leaves the agent unable to touch anything rather than guessing at a default.
// The order is the runtime's, so a launch line reads in the order the settings are laid out.
std::vector<std::string> ResolveAgentRoots(const AgentPathSource& source);

class AgentSession {
public:
    // Starts an agent and hands it over, or answers null and the reason it did not start. The product's factory builds
    // an AgentHost over this executable and the roots the settings resolve to (webui_controller.cpp); a test's is a
    // fake, so no test starts a process.
    using Spawn = std::function<std::unique_ptr<agent::AgentLink>(std::string& error)>;
    // The roots the settings name right now (ResolveAgentRoots over the runtime's answer). The agent receives its roots
    // once, on its command line, so a folder the person changes in the settings would stay outside what it may touch
    // until the session ends; with a probe, every call first compares the settings' roots with the ones the running
    // agent was started with and replaces the agent when they differ. Empty disables the check (a test's session).
    using RootsProbe = std::function<std::vector<std::string>()>;

    explicit AgentSession(Spawn spawn, AgentLogSink log = {}, RootsProbe roots = {});
    ~AgentSession();
    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;

    // The link every route that needs a user-path action asks. It is the session's own and stays valid as long as the
    // session does: every call reaches the started agent, or the refusal that says why this session has none. Starts an
    // agent on the first call only; afterwards a second one only replaces a running agent whose roots the settings no
    // longer name (RootsProbe), and nothing replaces one that Stop() ended or a start that refused.
    // The lock is held across the start, so a handshake that spends AgentHostOptions::connect_timeout_ms holds this
    // session for that long. It stays held: the lock is the whole of what makes "one spawn however often asked" true,
    // and a release around the handshake would let a second caller find no agent and start another. No Stop can be
    // waiting inside that window either - EnsureLink's one caller is WebUiController::EnsureStarted, on the tray
    // thread, before the server exists; the server's own end (on_session_end) needs a server, and a finished
    // session's was joined by Stop() before this session was built.
    agent::AgentLink& EnsureLink();
    // Ends this session's agent. The link's own destructor performs the stop (AgentHost closes the pipe, waits for the
    // exit and takes a stubborn instance with its job), so this is one release rather than a second protocol.
    // Idempotent, and callable from the loop thread that decided the session ended as well as from the tray thread.
    void Stop();
    // A started agent is still held. False before the first need, false after a refused start, false after Stop().
    bool running() const;
    // How often the factory was asked. 0 is the state of a session nothing needed yet; more than 1 without a change of
    // roots in between is the defect this unit exists to make impossible, and a test pins it.
    int spawn_count() const;

private:
    // The link EnsureLink hands out: forwards each call to the current agent under the session's lock, after the roots
    // check, so a holder never sees an agent being replaced and never keeps a pointer to one that was.
    class Front;
    friend class Front;

    agent::AgentFrame ForwardCall(const agent::AgentFrame& request);
    HANDLE ForwardDuplicate(int64_t value);
    void SpawnLocked();
    void RefreshRootsLocked();
    agent::AgentLink& CurrentLocked();
    void Log(int32_t level, const std::string& line) const;

    mutable std::mutex mutex_;
    Spawn spawn_;
    AgentLogSink log_;
    RootsProbe roots_probe_;
    // The roots the running agent was started with, as the probe answered them just before the spawn.
    std::vector<std::string> roots_;
    std::unique_ptr<agent::AgentLink> front_;
    // The refusal an unanswered session hands out: the seam's own sentence until a start fails with a reason, and the
    // seam's sentence again after Stop(). Never null, so CurrentLocked cannot dereference nothing.
    std::unique_ptr<agent::AgentLink> refusal_;
    std::unique_ptr<agent::AgentLink> agent_;
    int spawn_count_ = 0;
    bool asked_ = false;
    bool stopped_ = false;
};

}  // namespace ce::frontend::webui

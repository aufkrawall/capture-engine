// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_agent_session.h"

namespace ce::frontend::webui {
namespace {

// The sentence a page reads when the start refused: the reason the agent's own Start answered - an elevated tray that
// could not name the desktop user, a pipe name already taken, no randomness - behind the one fact that matters to the
// page, that this tray has no agent for it. A refusal that carries no reason still says that much, because a route owes
// the page a sentence either way.
std::string StartRefusalSentence(const std::string& error) {
    std::string sentence = "The desktop-user agent could not be started.";
    if (!error.empty())
        sentence += " " + error;
    return sentence;
}

}  // namespace

std::vector<std::string> ResolveAgentRoots(const AgentPathSource& source) {
    std::vector<std::string> roots;
    if (!source)
        return roots;
    AgentResolvedPaths paths;
    // A refused read is the same answer as no source: no roots, so the agent admits no path. The folders the caller
    // filled on the way to the refusal are not read - a partly answered struct is a question the runtime did not
    // finish answering.
    if (!source(paths))
        return roots;
    // config_path is deliberately absent from this list; the struct carries it so the exclusion is pinned by a row.
    const std::string* folders[] = {&paths.output_dir, &paths.replay_dir, &paths.screenshot_dir, &paths.benchmark_dir,
                                    &paths.session_log_dir};
    for (const std::string* folder : folders) {
        if (folder->empty())
            continue;
        bool seen = false;
        for (const std::string& root : roots)
            seen = seen || root == *folder;
        if (!seen)
            roots.emplace_back(*folder);
    }
    return roots;
}

AgentSession::AgentSession(Spawn spawn, AgentLogSink log)
    : spawn_(std::move(spawn)), log_(std::move(log)), refusal_(std::make_unique<agent::NoAgentLink>()) {}

AgentSession::~AgentSession() = default;

agent::AgentLink& AgentSession::EnsureLink() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (asked_ || stopped_)
        return CurrentLocked();
    asked_ = true;
    ++spawn_count_;
    std::string error;
    if (spawn_) {
        try {
            agent_ = spawn_(error);
        } catch (...) {
            // A factory is injected code. A throw from it must not become a route that answers nothing, so the session
            // treats it exactly like a refused start and keeps its reason.
            agent_.reset();
            error = error.empty() ? "the start failed unexpectedly" : error;
        }
    }
    if (agent_)
        return *agent_;
    refusal_ = std::make_unique<agent::NoAgentLink>(StartRefusalSentence(error));
    Log(2, "the agent did not start, this session has none: " +
               (error.empty() ? std::string("no reason was given") : error));
    return *refusal_;
}

void AgentSession::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    if (!agent_)
        return;
    // One line that says who asked, because the agent's own exit line (AgentHost::Stop) says only what happened.
    Log(0, "stopping the agent with the session");
    // The release is the stop: AgentHost closes the pipe, waits for the agent to exit 0 and terminates its job when it
    // does not, all in its destructor.
    agent_.reset();
    refusal_ = std::make_unique<agent::NoAgentLink>();
}

bool AgentSession::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return agent_ != nullptr;
}

int AgentSession::spawn_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spawn_count_;
}

agent::AgentLink& AgentSession::CurrentLocked() {
    return agent_ ? *agent_ : *refusal_;
}

void AgentSession::Log(int32_t level, const std::string& line) const {
    if (log_)
        log_(level, "[WebUI.Agent] " + line);
}

}  // namespace ce::frontend::webui

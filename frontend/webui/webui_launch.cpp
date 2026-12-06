// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_launch.h"

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::webui {
namespace {

// The agent's answer as the route's result. Status 0 carries the started process and its canonical path; a refusal and
// an internal failure are both the runtime refusing now, and "not implemented in this build" and "no agent running"
// are both this tray not offering the action - the page shows the sentence in every case, which is why the agent's own
// wording is what travels and not a second set of words invented here.
CommandResult FromAgentReply(const agent::AgentFrame& reply) {
    CommandResult result;
    if (reply.status == agent::AgentStatus::Ok) {
        result.outcome = CommandOutcome::Accepted;
        // A process identifier is never 0; a reply that carries one is copied as the 32-bit value it is, and one that
        // does not leaves the page without a number instead of with a made-up zero.
        if (!reply.fields.empty() && reply.fields[0] > 0 &&
            reply.fields[0] <= static_cast<int64_t>(0xFFFFFFFFu))
            result.process_id = static_cast<uint32_t>(reply.fields[0]);
        if (!reply.strings.empty())
            result.path = reply.strings[0];
        return result;
    }
    result.outcome = reply.status == agent::AgentStatus::Refused || reply.status == agent::AgentStatus::Internal
                         ? CommandOutcome::Rejected
                         : CommandOutcome::Unavailable;
    result.message = reply.strings.empty() ? "The desktop-user agent did not say why it refused." : reply.strings[0];
    return result;
}

}  // namespace

CommandResult LaunchTarget(const LaunchOptions& options, std::string_view command) {
    if (command.empty()) {
        // The route refuses an empty command before it gets here, so this is the facade's own guard against building a
        // frame the agent's Launch row cannot carry (its one string must be at least one byte). Same sentence as the
        // route's, because it is the same situation.
        CommandResult refused;
        refused.outcome = CommandOutcome::Rejected;
        refused.message = "Enter a program or a link to launch.";
        return refused;
    }
    if (!options.integrity) {
        // A probe that is not there cannot be read as "the desktop user": an elevated tray that did so would start the
        // program with its own token, which is the escalation the agent exists to prevent. It is a wiring defect, so
        // the launch is unavailable and nothing is started.
        CommandResult unavailable;
        unavailable.outcome = CommandOutcome::Unavailable;
        unavailable.message = "This build cannot tell whether it may start a program.";
        return unavailable;
    }
    switch (options.integrity()) {
        case TrayIntegrity::DesktopUser:
            if (!options.as_this_user) {
                CommandResult unavailable;
                unavailable.outcome = CommandOutcome::Unavailable;
                unavailable.message = "This build cannot start a program.";
                return unavailable;
            }
            return options.as_this_user(command);
        case TrayIntegrity::Elevated:
            // The agent is the only party allowed to start a user-writable program on behalf of an elevated tray, so
            // there is no fallback to this process's own token: without an agent the launch is not available.
            break;
    }
    agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::Launch, 0);
    request.fields.push_back(agent::kLaunchFlagsProgram);
    request.strings.emplace_back(command);
    // A tray without an agent asks the seam's own "not running" double, so the sentence the page shows comes from the
    // seam rather than from a second copy of it here.
    agent::NoAgentLink no_agent;
    const agent::AgentFrame reply = options.agent ? options.agent->Call(request) : no_agent.Call(request);
    return FromAgentReply(reply);
}

}  // namespace ce::frontend::webui

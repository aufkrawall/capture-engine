// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The seam between the web UI's routes and the process that performs a user-path action (llm-wiki/webui.md,
// slice 1C, invariant 3).
//
// A route asks for one op and gets one frame back, exactly as the pipe does, so a route test drives a FakeAgent
// and the product drives AgentHost without the route knowing which one it holds. The seam exists because the two
// answers differ in a way a page has to render: the agent is not running (Unavailable), or the agent is running
// and this build has no body for that op (NotImplementedInThisBuild).
//
// Nothing here starts, connects or waits: the interface is a call, and the tray decides who answers it.

#include <windows.h>

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::agent {

class AgentLink {
public:
    virtual ~AgentLink() = default;
    AgentLink() = default;
    AgentLink(const AgentLink&) = delete;
    AgentLink& operator=(const AgentLink&) = delete;

    // Answers `request`. The reply carries the same request id and op, a status, and - unless the status is Ok -
    // the sentence the page shows. An implementation that cannot reach the other side answers; it never throws
    // and never returns an empty frame.
    virtual AgentFrame Call(const AgentFrame& request) = 0;

    // The file an open_for_read reply named, duplicated into this process (agent_file_ops.h, "How the opened file
    // crosses the pipe"): the tray created the agent, so it holds PROCESS_DUP_HANDLE, and from then on it reads the
    // file through its own handle with the desktop user's own access. An invalid handle means this link hands no
    // file over - no agent is running, or a double scripts no files - and the caller must refuse rather than open
    // the path itself with the tray's token, which in an elevated session would read something the desk user could
    // not. The value is only meaningful for the reply that carried it and for the agent instance that wrote it.
    virtual HANDLE DuplicateFileHandle(int64_t value) {
        (void)value;
        return nullptr;
    }
};

// The answer when no agent process is running. A page that reads a status of Unavailable knows the feature is
// missing from the running tray, not that the file could not be read.
class NoAgentLink final : public AgentLink {
public:
    explicit NoAgentLink(std::string sentence = "The desktop-user agent is not running.")
        : sentence_(std::move(sentence)) {}
    AgentFrame Call(const AgentFrame& request) override {
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Unavailable, sentence_);
    }

private:
    std::string sentence_;
};

// A scripted agent for the route tests. Answers are matched by op; an op nobody scripted gets the same
// "not implemented in this build" answer the real agent gives, so a route test cannot pass by accident on a
// handler that does not exist. Every request is kept, in order, for the assertion to read.
class FakeAgent final : public AgentLink {
public:
    using Handler = std::function<AgentFrame(const AgentFrame&)>;

    // `handler` builds the reply; the request id and op are overwritten so a script cannot answer the wrong call.
    void Answer(AgentOp op, Handler handler) { answers_[op] = std::move(handler); }
    // A refusal with a fixed status and sentence, for the failure paths a page has to render.
    void Refuse(AgentOp op, AgentStatus status, std::string sentence) {
        answers_[op] = [status, sentence = std::move(sentence)](const AgentFrame& request) {
            return MakeAgentRefusal(HeaderOf(request), status, sentence);
        };
    }
    // The straight answer for an op: status Ok with these fields and strings.
    void Succeed(AgentOp op, std::vector<int64_t> fields, std::vector<std::string> strings) {
        answers_[op] = [fields = std::move(fields), strings = std::move(strings)](const AgentFrame& request) {
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            reply.fields = fields;
            reply.strings = strings;
            return reply;
        };
    }

    AgentFrame Call(const AgentFrame& request) override {
        requests_.push_back(request);
        auto it = answers_.find(request.op);
        AgentFrame reply = it == answers_.end() ? MakeAgentPendingReply(request) : it->second(request);
        reply.request_id = request.request_id;
        reply.op = request.op;
        return reply;
    }

    const std::vector<AgentFrame>& requests() const { return requests_; }
    size_t call_count(AgentOp op) const {
        size_t count = 0;
        for (const AgentFrame& request : requests_)
            count += request.op == op ? 1 : 0;
        return count;
    }
    void Reset() {
        answers_.clear();
        requests_.clear();
    }

private:
    std::map<AgentOp, Handler> answers_;
    std::vector<AgentFrame> requests_;
};

}  // namespace ce::frontend::agent

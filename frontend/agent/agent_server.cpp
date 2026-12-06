// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_server.h"

#include <string>

namespace ce::frontend::agent {

AgentFrame AgentService::Handle(const AgentFrame& request) const {
    auto it = handlers_.find(request.op);
    if (it == handlers_.end() || !it->second)
        return MakeAgentPendingReply(request);
    AgentFrame reply = it->second(request);
    // A handler cannot answer the wrong call: the id and the op are the request's, whatever it built.
    reply.request_id = request.request_id;
    reply.op = request.op;
    return reply;
}

ParentExitProbe MakeParentExitProbe(HANDLE parent_process) {
    if (parent_process == nullptr || parent_process == INVALID_HANDLE_VALUE)
        return {};
    // A process handle becomes signalled when that process ends, so one zero-timeout wait is the whole rule and
    // the loop stays free of polling intervals.
    return [parent_process] { return WaitForSingleObject(parent_process, 0) == WAIT_OBJECT_0; };
}

const char* AgentSessionEndName(AgentSessionEnd end) {
    switch (end) {
        case AgentSessionEnd::TrayClosed:
            return "the tray closed the pipe";
        case AgentSessionEnd::ParentExited:
            return "the --parent process ended";
        case AgentSessionEnd::HandshakeRefused:
            return "the tray refused the handshake";
        case AgentSessionEnd::ProtocolError:
            return "the pipe carried a frame this build cannot read";
    }
    return "unknown";
}

AgentSession::AgentSession(AgentService& service, AgentSessionOptions options)
    : service_(service), options_(std::move(options)) {}

void AgentSession::Log(int32_t level, const std::string& line) const {
    if (options_.log)
        options_.log(level, line);
}

bool AgentSession::SendFrame(AgentChannel& channel, const AgentFrame& frame, AgentDirection direction,
                             AgentSessionEnd& end) {
    std::string bytes;
    AgentCodecError codec_error = AgentCodecError::None;
    if (!EncodeAgentFrame(frame, direction, bytes, codec_error)) {
        last_error_ = std::string("could not encode op ") + AgentOpName(static_cast<uint16_t>(frame.op)) + ": " +
                      AgentCodecErrorName(codec_error);
        end = AgentSessionEnd::ProtocolError;
        Log(2, last_error_);
        return false;
    }
    std::string error;
    if (!channel.Write(bytes, error)) {
        last_error_ = "writing to the tray failed: " + error;
        end = AgentSessionEnd::TrayClosed;
        Log(1, last_error_);
        return false;
    }
    return true;
}

bool AgentSession::AwaitFrame(AgentChannel& channel, AgentFrameReader& reader, AgentDirection direction,
                              AgentFrame& frame, AgentSessionEnd& end) {
    for (;;) {
        if (options_.parent_exited && options_.parent_exited()) {
            last_error_ = AgentSessionEndName(AgentSessionEnd::ParentExited);
            end = AgentSessionEnd::ParentExited;
            return false;
        }
        const AgentDecodeResult result = reader.Next(frame, direction);
        if (result.outcome == AgentDecodeOutcome::Frame)
            return true;
        if (result.outcome == AgentDecodeOutcome::Refused) {
            // A refused frame is answerable, so it never ends the session on its own. The answer names the codec
            // error, which is what the tray logs and what the page renders as its own sentence.
            const AgentFrame refusal = MakeAgentRefusal(result.header, AgentStatus::Refused,
                                                        AgentCodecErrorName(result.error));
            last_error_ = std::string("refused a frame from the tray: ") + AgentCodecErrorName(result.error);
            Log(1, last_error_);
            if (!SendFrame(channel, refusal, AgentDirection::Response, end))
                return false;
            continue;
        }
        if (result.outcome == AgentDecodeOutcome::Fatal) {
            last_error_ = std::string("framing failed: ") + AgentCodecErrorName(result.error);
            end = AgentSessionEnd::ProtocolError;
            Log(2, last_error_);
            return false;
        }
        // MoreNeeded: wait for bytes, and let a timeout fall through to the parent probe above.
        const AgentWait wait = channel.Wait(options_.idle_wait_ms);
        if (wait == AgentWait::Timeout)
            continue;
        if (wait == AgentWait::Closed) {
            last_error_ = AgentSessionEndName(AgentSessionEnd::TrayClosed);
            end = AgentSessionEnd::TrayClosed;
            return false;
        }
        std::string bytes;
        std::string error;
        if (!channel.ReadAvailable(bytes, error)) {
            last_error_ = "reading from the tray failed: " + error;
            end = AgentSessionEnd::TrayClosed;
            Log(1, last_error_);
            return false;
        }
        AgentCodecError append_error = AgentCodecError::None;
        if (!reader.Append(bytes, append_error)) {
            last_error_ = std::string("framing failed: ") + AgentCodecErrorName(append_error);
            end = AgentSessionEnd::ProtocolError;
            Log(2, last_error_);
            return false;
        }
    }
}

AgentSessionEnd AgentSession::Run(AgentChannel& channel) {
    AgentSessionEnd end = AgentSessionEnd::ProtocolError;
    if (options_.parent_exited && options_.parent_exited()) {
        last_error_ = AgentSessionEndName(AgentSessionEnd::ParentExited);
        return AgentSessionEnd::ParentExited;
    }
    AgentFrame hello = MakeAgentRequest(AgentOp::Hello, 0);
    hello.strings.push_back(options_.nonce_hex);
    if (!SendFrame(channel, hello, AgentDirection::Request, end))
        return end;

    AgentFrameReader reader;
    AgentFrame verdict;
    if (!AwaitFrame(channel, reader, AgentDirection::Response, verdict, end))
        return end;
    if (!AgentStatusIsOk(static_cast<uint16_t>(verdict.status))) {
        last_error_ = verdict.strings.empty() ? "the tray refused the handshake" : verdict.strings.front();
        Log(1, last_error_);
        return AgentSessionEnd::HandshakeRefused;
    }
    Log(0, "connected to the tray");

    for (;;) {
        AgentFrame request;
        if (!AwaitFrame(channel, reader, AgentDirection::Request, request, end))
            return end;
        const AgentFrame reply = service_.Handle(request);
        if (!SendFrame(channel, reply, AgentDirection::Response, end))
            return end;
        const std::string op_name = AgentOpName(static_cast<uint16_t>(request.op));
        const char* status_name = AgentStatusName(reply.status);
        const auto verdict_gate = op_gate_.Observe(op_name + "/" + status_name, status_name);
        if (verdict_gate)
            Log(reply.status == AgentStatus::Ok ? 0 : 1,
                "op " + op_name + ": " + status_name + ::ce::frontend::SuppressedNote(verdict_gate.suppressed));
    }
}

}  // namespace ce::frontend::agent

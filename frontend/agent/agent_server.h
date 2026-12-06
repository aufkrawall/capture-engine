// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The agent side of the desktop-user agent: the hello handshake, the serving loop and the op dispatcher
// (llm-wiki/webui.md, slice 1C). It runs inside captureengine.exe --ce-webui-agent, as the person at the desktop.
//
// The transport is injected, so the handshake, the refusal of an unknown op, the "not implemented in this build"
// answer and the parent-exit rule are all unit tested over an in-memory channel with no pipe, no thread and no
// sleep. The production channel is the tray's named pipe (agent_main.cpp).
//
// An op that has no handler is answered NotImplementedInThisBuild with its documented sentence. Nothing here
// invents a plausible success for an op this build cannot perform: a page that cannot read a file must be told
// that, not shown an empty folder.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "frontend/agent/agent_protocol.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

enum class AgentWait {
    Readable,  // the channel has at least one byte ready
    Timeout,   // nothing arrived within the ask; the caller re-checks its own stop conditions
    Closed,    // the other side closed the pipe, so this end is finished too
};

// What the serving loop needs from a transport. Deliberately three methods: a wait, a read that never blocks
// after a Readable, and a write. A pipe, a memory channel and a test double are all this much.
class AgentChannel {
public:
    virtual ~AgentChannel() = default;
    AgentChannel() = default;
    AgentChannel(const AgentChannel&) = delete;
    AgentChannel& operator=(const AgentChannel&) = delete;

    virtual AgentWait Wait(int64_t timeout_ms) = 0;
    // Appends what is ready to `out`. False and `error` when the stream ended or failed; both end the session.
    virtual bool ReadAvailable(std::string& out, std::string& error) = 0;
    // Writes all of `bytes`. False and `error` when the pipe broke.
    virtual bool Write(std::string_view bytes, std::string& error) = 0;
};

// The op table a session serves. A missing or empty handler means "not implemented in this build", which is what
// thumbnail, probe_media and media_segment still answer this build; installing a handler is the only way
// to change that, so an op can never appear implemented by accident.
class AgentService {
public:
    using Handler = std::function<AgentFrame(const AgentFrame&)>;

    void SetHandler(AgentOp op, Handler handler) { handlers_[op] = std::move(handler); }
    bool implemented(AgentOp op) const {
        auto it = handlers_.find(op);
        return it != handlers_.end() && static_cast<bool>(it->second);
    }
    // Answers `request`. Always returns a frame with the request's id and op, whatever the handler did.
    AgentFrame Handle(const AgentFrame& request) const;

private:
    std::map<AgentOp, Handler> handlers_;
};

// True once the process behind `parent_process` has ended. The `--parent` argument names that process, and the
// handle must have been opened with SYNCHRONIZE access (or be an event a test sets to stand in for it). A null
// handle means this launch has no parent to watch, so the rule never fires and the tray's job object is what ends
// the agent.
using ParentExitProbe = std::function<bool()>;
ParentExitProbe MakeParentExitProbe(HANDLE parent_process);

enum class AgentSessionEnd {
    TrayClosed,       // the tray closed the pipe: it is exiting or replaced this agent
    ParentExited,     // the --parent process ended
    HandshakeRefused, // the tray refused the nonce or the image of this process
    ProtocolError,    // the pipe broke, or a frame could not be decoded
};

const char* AgentSessionEndName(AgentSessionEnd end);

struct AgentSessionOptions {
    std::string nonce_hex;  // the --nonce value, lower-case hex, sent in the hello frame
    ParentExitProbe parent_exited;
    int64_t idle_wait_ms = 250;  // how long one wait may last before the parent rule is re-checked
    std::function<void(int32_t, const std::string&)> log;  // 0 info, 1 warning, 2 error
};

class AgentSession {
public:
    AgentSession(AgentService& service, AgentSessionOptions options);
    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;

    // Sends the hello frame, reads the tray's verdict, then answers requests until the session ends. The returned
    // value is the reason, which the caller turns into an exit code; last_error() says what happened in words.
    AgentSessionEnd Run(AgentChannel& channel);

    const std::string& last_error() const { return last_error_; }

private:
    // Waits for one whole frame of `direction`. False when the session must end, with `end` and last_error() set.
    // A frame the codec refuses is answered here and the wait continues, so a refused request cannot end a
    // session that is otherwise healthy.
    bool AwaitFrame(AgentChannel& channel, AgentFrameReader& reader, AgentDirection direction,
                    AgentFrame& frame, AgentSessionEnd& end);
    bool SendFrame(AgentChannel& channel, const AgentFrame& frame, AgentDirection direction, AgentSessionEnd& end);
    void Log(int32_t level, const std::string& line) const;

    AgentService& service_;
    AgentSessionOptions options_;
    std::string last_error_;
    // One line per op and outcome: a page that asks for an unimplemented op in a loop must not turn that into a
    // log flood, and the change gate is what the frontend uses everywhere else for this. No heartbeat here - this
    // process has no clock of its own to spare, and the agent exits long before a quiet hour passes.
    ::ce::frontend::ChangeGate op_gate_;
};

}  // namespace ce::frontend::agent

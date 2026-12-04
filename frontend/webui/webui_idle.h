// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The idle shutdown rule (llm-wiki/webui.md, invariant 5.5): the server exists only while a page can use it.
//
//   PendingAuth   an unexpired bootstrap token exists, so a tab may still arrive -> the timer is disarmed.
//   Active        at least one event-stream client is connected -> the timer is disarmed.
//   IdleCountdown neither is true: the timer runs, and after `idle_timeout_ms` the phase becomes Closed.
//   Closed        sticky; the server closes its listener, joins its threads and stops the agent.
//
// `Observe` is called on every poll tick with an injected clock, so the countdown is unit tested without a
// sleep. A tick that arrives while a token is pending or a client is connected resets the timer, which is
// what makes "the page reconnected" not count as idleness.

#include <cstddef>
#include <cstdint>

namespace ce::frontend::webui {

enum class WebUiPhase { PendingAuth, Active, IdleCountdown, Closed };

class IdleStateMachine {
public:
    static constexpr int64_t kDefaultIdleTimeoutMs = 60000;

    explicit IdleStateMachine(int64_t idle_timeout_ms = kDefaultIdleTimeoutMs);

    struct Observation {
        int64_t now_ms = 0;
        bool has_pending_token = false;
        size_t sse_clients = 0;
    };

    WebUiPhase Observe(const Observation& observation);
    WebUiPhase phase() const { return phase_; }
    // The moment the countdown started, 0 when disarmed. Read by the shutdown log line for the uptime.
    int64_t idle_since_ms() const { return idle_since_ms_; }
    // How long until the page closes, for a page that asks; negative means "not counting down".
    int64_t RemainingMs(int64_t now_ms) const;

private:
    int64_t idle_timeout_ms_;
    WebUiPhase phase_ = WebUiPhase::PendingAuth;
    int64_t idle_since_ms_ = 0;
};

const char* WebUiPhaseName(WebUiPhase phase);

}  // namespace ce::frontend::webui

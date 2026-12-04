// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_idle.h"

namespace ce::frontend::webui {

IdleStateMachine::IdleStateMachine(int64_t idle_timeout_ms)
    : idle_timeout_ms_(idle_timeout_ms > 0 ? idle_timeout_ms : kDefaultIdleTimeoutMs) {}

WebUiPhase IdleStateMachine::Observe(const Observation& observation) {
    if (phase_ == WebUiPhase::Closed)
        return phase_;
    if (observation.has_pending_token) {
        // A link was issued but not clicked yet: a tab can still arrive, so nothing counts as idle.
        phase_ = WebUiPhase::PendingAuth;
        idle_since_ms_ = 0;
        return phase_;
    }
    if (observation.sse_clients > 0) {
        phase_ = WebUiPhase::Active;
        idle_since_ms_ = 0;
        return phase_;
    }
    if (phase_ != WebUiPhase::IdleCountdown) {
        phase_ = WebUiPhase::IdleCountdown;
        idle_since_ms_ = observation.now_ms;
        return phase_;
    }
    if (observation.now_ms - idle_since_ms_ >= idle_timeout_ms_)
        phase_ = WebUiPhase::Closed;
    return phase_;
}

int64_t IdleStateMachine::RemainingMs(int64_t now_ms) const {
    if (phase_ == WebUiPhase::Closed)
        return 0;
    if (phase_ != WebUiPhase::IdleCountdown)
        return -1;
    const int64_t elapsed = now_ms - idle_since_ms_;
    return elapsed >= idle_timeout_ms_ ? 0 : idle_timeout_ms_ - elapsed;
}

const char* WebUiPhaseName(WebUiPhase phase) {
    switch (phase) {
        case WebUiPhase::PendingAuth:
            return "pending-auth";
        case WebUiPhase::Active:
            return "active";
        case WebUiPhase::IdleCountdown:
            return "idle";
        case WebUiPhase::Closed:
            return "closed";
    }
    return "unknown";
}

}  // namespace ce::frontend::webui

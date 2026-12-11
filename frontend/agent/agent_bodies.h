// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Every body the desktop-user agent serves, built and installed in one place (agent_main.cpp runs the session over it).
//
// The op table (agent_protocol.h) promises an answer for each op, and an op without a handler answers "not implemented
// in this build". A body that was written and tested but never installed therefore ships as a missing feature that looks
// deliberate - the media probe did. The set is one object so a test can install it exactly as the product does and ask
// the table which op is left without a handler (tests/test_webui_agent_bodies.cpp).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_server.h"

namespace ce::frontend::agent {

struct AgentBodiesOptions {
    // The folders the settings resolve to: every path the page asks for is admitted against them.
    AgentRoots roots;
    // The process that started this one, left out of the running-window list together with this process.
    uint32_t parent = 0;
    // A scan and a folder walk stop once this says the tray is gone.
    ParentExitProbe parent_exited;
    std::function<void(int32_t, const std::string&)> log;  // 0 info, 1 warning, 2 error
};

class AgentBodies {
public:
    explicit AgentBodies(const AgentBodiesOptions& options);
    ~AgentBodies();
    AgentBodies(const AgentBodies&) = delete;
    AgentBodies& operator=(const AgentBodies&) = delete;

    // The handlers capture this object, so it has to outlive `service`.
    void Install(AgentService& service);

private:
    struct Set;
    std::unique_ptr<Set> set_;
};

}  // namespace ce::frontend::agent

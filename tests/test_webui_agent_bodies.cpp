// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The set of bodies the agent process serves, installed the way the product installs it. The media probe was written,
// tested and never installed, so every recording in the Library answered "not implemented in this build" and no video
// that needs its duration could start: the set is checked against the op table instead of body by body.

#include <gtest/gtest.h>

#include "frontend/agent/agent_bodies.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"

namespace {

using ce::frontend::agent::AgentBodies;
using ce::frontend::agent::AgentBodiesOptions;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentOpSpec;
using ce::frontend::agent::AgentService;
using ce::frontend::agent::FindAgentOpSpec;

TEST(AgentBodies, EveryOpOfTheTableHasAHandler) {
    AgentBodies bodies(AgentBodiesOptions{});
    AgentService service;
    bodies.Install(service);
    size_t checked = 0;
    for (uint16_t code = 0; code < 256; ++code) {
        const AgentOpSpec* spec = FindAgentOpSpec(code);
        // The handshake is the session's own (AgentSession::Run), never a request a body answers.
        if (spec == nullptr || spec->op == AgentOp::Hello)
            continue;
        EXPECT_TRUE(service.implemented(spec->op)) << spec->name << " has no body in the shipped agent";
        ++checked;
    }
    EXPECT_GE(checked, 13u) << "the op table was not walked";
}

}  // namespace

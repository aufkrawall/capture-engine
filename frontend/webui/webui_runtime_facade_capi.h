// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The production RuntimeFacade over the public C API (llm-wiki/webui.md, invariant 2). Kept out of
// webui_runtime_facade.h so the unit tests - which link the fake - never pull in cengine.h.

#include <memory>
#include <string>

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_runtime_facade.h"
#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

// The returned facade keeps the raw handle and answers every call with what the C ABI reports; a destroyed
// runtime makes GetStatus return false, which the server renders as "stopped".
// `settings_file` is the file "Open settings file" opens (empty: the action is unavailable).
// `agent` is the desktop-user agent this session can ask for a user-path action (webui_launch.h). The controller hands
// over the link its session started (webui_agent_session.h) - the agent, or the refusal carrying the reason it did not
// start - and null stays the honest state of a session with none, whose launch then answers that it is not running.
std::unique_ptr<RuntimeFacade> MakeCapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file,
                                                     agent::AgentLink* agent = nullptr);

// The page's view of one runtime event (webui_events.h), for the app's event loop: the ABI's codes, paths and strings
// become plain data here, where they are known, and nothing of cengine.h travels with them. False for an event the
// page does not act on, which the caller then publishes nothing for.
//
// The loop that owns `ce_runtime_next_event` calls this and hands the result to RuntimeFacade::QueueRuntimeEvent: the
// C API's queue has one consumer, so this layer never drains it behind that loop's back.
bool FromRuntimeEvent(const ce_event_t& event, RuntimeEvent& out);

}  // namespace ce::frontend::webui

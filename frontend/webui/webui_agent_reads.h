// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Two reads through the desktop-user agent (frontend/agent/agent_link.h), for a route that shows what a folder or a
// file holds: the entries of one folder, paged out of list_folder, and the end of one file, read from the handle
// open_for_read leased and the tray duplicated - never a CreateFileW on a path a request named, so an elevated tray reads
// only what the person at the desktop could (invariant 4). The Settings page's log and settings-file viewers use them
// (webui_diagnostics_routes.cpp).
//
// Each answers one outcome a route maps to one status, and the agent's own sentence where it has one.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "frontend/agent/agent_link.h"

namespace ce::frontend::webui {

struct AgentFolderEntry {
    std::string name;
    uint64_t size = 0;
    bool file = false;
};

enum class AgentReadOutcome {
    Ok,
    NoAgent,         // no agent is running (or the link said so)
    NotImplemented,  // this build's agent has no body for the op
    Refused,         // the agent answered and refused: `sentence` is its own
    Unreadable,      // a reply this build cannot read, or a handle the tray could not take over or read
};

struct AgentReadResult {
    AgentReadOutcome outcome = AgentReadOutcome::Unreadable;
    std::string sentence;
};

// Up to `max_entries` entries of `folder`, in the agent's order. `truncated` is true when the folder holds more (or the
// page budget ran out). A null link is NoAgent.
AgentReadResult ListAgentFolder(agent::AgentLink* link, const std::string& folder, size_t max_entries,
                                std::vector<AgentFolderEntry>& out, bool& truncated);

// The last `max_bytes` of the file at `path` (all of it when it is smaller). `size` is the file's length and `cut` is
// true when the body starts after its first byte; a cut body starts at the next line, so no line is shown half.
AgentReadResult ReadAgentFileTail(agent::AgentLink* link, const std::string& path, uint64_t max_bytes,
                                  std::string& body, uint64_t& size, bool& cut);

}  // namespace ce::frontend::webui

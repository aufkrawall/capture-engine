// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The one part of AgentHost that hands a file over rather than a frame: the duplicate of a handle an open_for_read
// reply named (agent_link.h). It lives in its own translation unit so the tray-side half of the agent stays under the
// size ceiling, and because it is the only method here that touches a second process's handle table rather than the
// pipe.
#include "frontend/agent/agent_host.h"

namespace ce::frontend::agent {

HANDLE AgentHost::DuplicateFileHandle(int64_t value) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A handle value is a number in the handle table of the agent that wrote it, so it names nothing here once that
    // agent is gone: a restarted instance has its own table, where the same number is a different object or no object
    // at all. The caller refuses in that case instead of opening the path with the tray's own token.
    if (process_ == nullptr || value <= 0)
        return nullptr;
    HANDLE duplicate = nullptr;
    const HANDLE source = reinterpret_cast<HANDLE>(static_cast<intptr_t>(value));
    // The tray created this process, so its handle carries PROCESS_DUP_HANDLE; DUPLICATE_SAME_ACCESS makes the copy the
    // agent's own open (the desktop user's read) rather than an access this process would have had to ask for.
    if (!DuplicateHandle(process_, source, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return nullptr;
    return duplicate;
}

}  // namespace ce::frontend::agent

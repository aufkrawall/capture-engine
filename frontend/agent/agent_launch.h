// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The launch operation of the desktop-user agent (llm-wiki/webui.md, slice 1C item 5; the plan's section 1, "Game
// launch").
//
// The tray may run elevated, so a program started from the page with the tray's own token would be a program started
// as an administrator - the escalation invariant 3 exists to prevent. This body therefore creates the process as this
// process's own user and does nothing else: no token is duplicated, borrowed or adjusted, no elevation prompt is
// raised, and a program that needs administrator rights fails with Windows' own code instead of being started
// elevated. The agent is the desktop user because the tray started it that way (`agent_main.cpp` refuses an elevated
// token wholesale), so the launched program gets the same token the person's own double click would get.
//
// Admission is `ResolveLaunchTarget` in agent_paths.h: an absolute drive path, no UNC or device spelling, no `..`, no
// name Windows would rewrite, no reparse point as the final element, and a file that exists - but deliberately not
// confined to the settings' roots, because a launch starts the program the person configured and games live wherever
// they were installed. What is started is the canonical path admission answered, not the caller's spelling: a short
// name, a differently cased drive or a path reached through a junction above the program all become the one path the
// kernel named. The kernel then resolves that path once more when the process is created, so a file replaced - or a
// junction created at an ancestor name - between those two moments changes what runs. The start step therefore reports
// the image the created process actually has, and the body logs a line when it is not the admitted path: the process
// is already running, so a difference is a note and never a refusal.
//
// The process is created with bInheritHandles FALSE, so the agent's pipe and every other inheritable handle stay out
// of the game, and both of its handles are closed as soon as the identifier is known: the agent does not own the
// program, never waits for it, and its exit does not end the game.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// What one launch starts, in the form CreateProcessW takes. `program` is the canonical path the confinement admitted.
// `command_line` repeats that path in quotes - a path cannot contain a quote, so the quoting needs no escaping - and
// appends the arguments exactly as the page spelled them, because a profile's launch line carries its own switches
// and dropping them would start a different game than the page asked for. `working_directory` is the program's own
// folder, which is what a game expects and what the runtime's own launcher uses. `observed_image` is written by the
// start step after the process exists: the image path the kernel reports for it, empty when the step could not ask.
struct AgentLaunchPlan {
    std::wstring program;
    std::wstring command_line;
    std::wstring working_directory;
    std::wstring observed_image;
};

// The process creation, injected. It answers the started process's identifier, or false with `why` - one sentence the
// page renders, with the Win32 code behind it where there is one - and fills `plan.observed_image` when it can ask the
// created process which image it runs. A test's double never starts anything, which is why the observation is part of
// the plan rather than a query the body makes: the real step asks the handle it still holds, the double says what the
// comparison is given.
struct AgentLaunchOptions {
    std::function<bool(AgentLaunchPlan& plan, uint32_t& process_id, std::string& why)> start;
    // Opens an allowlisted game-launcher URI (steam://, com.epicgames.launcher://, etc.) as the desktop user.
    std::function<bool(const std::wstring& uri, std::string& why)> open_uri;
    std::function<void(int32_t, const std::string&)> log;  // 0 info, 1 warning, 2 error
};

// CreateProcessW + ShellExecuteExW as this process's own user, with no handle inheritance and no wait, and no log.
AgentLaunchOptions AgentLaunchDefaults();

// True when `command_line` is a single well-formed URI whose scheme is in the strict game-launcher allowlist
// (steam, com.epicgames.launcher, uplay, ubisoft-connect, battlenet, origin, origin2, xbox, goggalaxy, riotclient).
// Rejects whitespace, control chars, quotes, shell metacharacters, and dangerous schemes (file, http, https, ms-msdt).
bool IsAllowedGameLaunchUri(std::wstring_view command_line, std::wstring& normalized_uri, std::string& scheme_out);

// A command line split into its program and its arguments. Quotes around the program are what makes a path with a
// space one argument; the arguments are handed on verbatim, so the split is the only parsing this build does and it
// never rewrites them. False for an empty line, for a quote that is never closed, and for a quoted program of no
// characters - the three spellings that name no program at all. Exposed so those cases are a table rather than an
// inference from a refused start, exactly like the path rules in agent_paths.h.
bool SplitLaunchCommandLine(std::wstring_view command_line, std::wstring_view& program,
                            std::wstring_view& arguments);

// The launch body. One object per agent session; it owns the start step and the gate that keeps a page retrying a
// refusal from writing one log line per request.
class AgentLaunch {
public:
    explicit AgentLaunch(AgentLaunchOptions options);
    AgentLaunch(const AgentLaunch&) = delete;
    AgentLaunch& operator=(const AgentLaunch&) = delete;

    // Installs the body into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame Launch(const AgentFrame& request);

private:
    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying the sentence for `answer`, with the Win32 code appended when there is one.
    AgentFrame Refuse(const AgentFrame& request, const AgentPathAnswer& answer);
    // A refusal of `request` carrying `sentence`, for a reason that is not a path rule: an argument this build cannot
    // honour, or a process Windows refused to create. `reason` is the stable token the log line carries.
    AgentFrame Refuse(const AgentFrame& request, const char* reason, const std::string& sentence);
    // The one line a refused op writes, folded to one per op and reason so a page asking in a loop cannot flood the
    // log. `reason` is the stable name, never a path.
    void LogRefusal(const AgentFrame& request, const char* reason, DWORD win32);

    AgentLaunchOptions options_;
    // A refused launch is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::agent

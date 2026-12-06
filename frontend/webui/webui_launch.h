// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Who starts the program a page asks for (llm-wiki/webui.md, slice 1C item 5; the plan's section 1, "Game launch").
//
// There is one launch route and two ways to perform it, and the tray's own integrity decides between them:
//   - an ordinary tray is already the person at the desktop, so it calls the runtime's own launch (ce_target_launch).
//     That path starts the game suspended and hooks it before a single instruction runs, which is the product's
//     documented way of getting API overrides right, and an agent round trip would only lose it;
//   - an elevated tray must not start a user-writable program with its own token - that is the privilege escalation
//     invariant 3 forbids - so it asks the desktop-user agent, which runs as the person at the desktop and starts the
//     program as them. CaptureEngine then finds the process the way it finds any other game.
//
// The command line is whatever the request body carried: the page normally sends the profile's `launch` text from the
// settings snapshot (`profiles[].launch`), but the route neither reads that field nor checks the text against it, so
// the page - not this module and not the server - decides what is launched. Nothing here re-derives the text, validates
// it as a path or logs it, because a launch line can carry a token. A body that carries no command therefore reaches
// the route as an empty one, and the route refuses it with the sentence it already had ("Enter a program or a link to
// launch.") instead of a second, launch-specific wording.
//
// What the page gets back from the agent's answer: an accepted result carries the started process's identifier and the
// canonical path that was started (the agent's reply field 0 and string 0), so the page can name what it launched and
// a bug report has the number. That path is empty when the agent could not write the started name as UTF-8: the
// process is running, so the answer keeps the identifier it knows instead of refusing a launch that happened. A
// refusal keeps the agent's own sentence, and an agent that is not running answers the seam's sentence rather than a
// launch-specific guess.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

// Who this process is at the desktop, which is the one fact that decides who performs a launch. An enum rather than a
// bool because the answer is a security decision: a `false` a caller forgot to set would leave an elevated tray
// starting a user-writable program with its own token, and a third answer added later is then a compiler warning
// instead of a silent default.
enum class TrayIntegrity {
    DesktopUser,  // an ordinary tray: it is already the person at the desktop
    Elevated,     // an elevated tray: it hands the launch to the desktop-user agent
};

struct LaunchOptions {
    // The tray's integrity, asked once per launch. The facade answers this process's current token rather than keeping
    // an enum of its own, so there is no second copy of that fact to go stale.
    using IntegrityProbe = std::function<TrayIntegrity()>;

    // The one answer that has no default: `LaunchOptions` cannot be default-constructed, so a caller that forgets the
    // security decision does not compile. A probe that is present but empty is a wiring defect the launch refuses to
    // read as "not elevated", and answers unavailable instead (webui_launch.cpp): both ways to get it wrong fail shut.
    explicit LaunchOptions(IntegrityProbe tray_integrity) : integrity(std::move(tray_integrity)) {}
    LaunchOptions() = delete;

    // The runtime's own launch (ce_target_launch), used whenever this process is the user. Missing means this build
    // cannot launch at all, which is what a facade without a runtime handle answers.
    std::function<CommandResult(std::string_view command)> as_this_user;
    // The desktop-user agent, when the tray runs one. Missing is a real state - no agent process, or one that has not
    // been started yet - and the seam's own sentence says so.
    agent::AgentLink* agent = nullptr;
    // The tray's own integrity, required by the constructor above.
    IntegrityProbe integrity;
};

// One launch, performed by whoever is allowed to perform it in this process.
CommandResult LaunchTarget(const LaunchOptions& options, std::string_view command);

}  // namespace ce::frontend::webui

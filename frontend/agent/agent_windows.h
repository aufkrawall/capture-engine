// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// list_windows: the programs that have a window on the desktop right now (the web UI plan, section 10, Games: "Add game
// (Installed, Recently detected, Running windows, Manual)").
//
// The agent answers it because it runs as the person at the desktop: the windows it can see are the ones that person
// sees, and the image path it reads for each is read with that person's rights - an elevated tray would see processes
// the person cannot even open. Nothing from the wire becomes a target: the request carries no field and no string.
//
// What counts as a program window is a visible, unowned, uncloaked top-level window with a title and an area, whose
// process image can be read, that is not this process or the tray that started it, and whose image does not live under
// the Windows folder (the shell, the frame host of a packaged app, the settings app). One entry per process, the
// largest window's title, largest first - a game is almost always the largest window on the screen - and at most
// kMaxWindowEntries of them, with the number found beside the list so a page can say it is cut.
//
// Wire (agent_protocol.h's table row): the request has no field and no string. The reply's field 0 is how many program
// windows were found, and each string is one record, "pid|executable|title": the title is last because it is free text
// and may hold the record's own '|', while the two parts before it cannot (a path never does). A title
// is cut to kMaxNameBytes on a character boundary and its control characters become spaces, so every record this
// build writes is one this build reads back.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// One reply carries at most this many programs: one string each, the frame's own string bound.
constexpr size_t kMaxWindowEntries = kMaxStrings;
// One record: the process id, the executable, the title and two separators.
constexpr uint32_t kMaxWindowRecordBytes = kMaxPathBytes + kMaxNameBytes + 64;
static_assert(kFrameHeaderBytes + kFieldBytes + kMaxWindowEntries * (4 + kMaxWindowRecordBytes) <= kMaxPayloadBytes,
              "a maximal list_windows reply must fit one frame");
// One program window as the wire carries it.
struct AgentWindowRecord {
    uint32_t pid = 0;
    std::string executable;  // the program's absolute image path, UTF-8
    std::string title;       // the window's title, UTF-8
};

std::string FormatWindowRecord(const AgentWindowRecord& record);
// Reads what FormatWindowRecord wrote: three parts, the first a decimal pid. False for anything else.
bool ReadWindowRecord(std::string_view text, AgentWindowRecord& out);

// One top-level window as the enumeration saw it.
struct WindowFact {
    uint32_t pid = 0;
    std::wstring image;  // the process's image path, empty when it could not be read
    std::wstring title;
    int64_t area = 0;  // width x height of the window rectangle
};

// The rule above, applied to what an enumeration saw: drops this process, its parent, unreadable images and images
// under `windows_dir`, keeps each process's largest window, orders by area (then pid), and keeps `cap`. `total` is how
// many programs passed the rule before the cap.
std::vector<WindowFact> RankProgramWindows(std::vector<WindowFact> facts, uint32_t self_pid, uint32_t parent_pid,
                                           std::wstring_view windows_dir, size_t cap, size_t& total);

struct AgentWindowOpsOptions {
    std::function<std::vector<WindowFact>()> enumerate;
    uint32_t self_pid = 0;
    uint32_t parent_pid = 0;
    std::wstring windows_dir;
    std::function<void(int32_t, const std::string&)> log;
};

// The Win32 answers: EnumWindows, the image path through PROCESS_QUERY_LIMITED_INFORMATION, this process's id and the
// Windows folder.
AgentWindowOpsOptions AgentWindowDefaults(uint32_t parent_pid);

class AgentWindowOps {
public:
    explicit AgentWindowOps(AgentWindowOpsOptions options);
    AgentWindowOps(const AgentWindowOps&) = delete;
    AgentWindowOps& operator=(const AgentWindowOps&) = delete;

    void Install(AgentService& service);
    AgentFrame ListWindows(const AgentFrame& request);

private:
    AgentWindowOpsOptions options_;
    ::ce::frontend::ChangeGate count_gate_{60000};
};

}  // namespace ce::frontend::agent

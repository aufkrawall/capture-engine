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
// Each entry carries the anti-cheat suggestion of discovery_markers.h for the program's own folder and its parents, so
// "Add" from a running window proposes the same conservative profile the installed-game scan proposes. The walk lists
// only the direct entries of at most kMarkerLevels folders - the program's folder and the ones above it - and stops
// before a folder many programs share (a drive root, Program Files, the Windows folder, a user's profile), because Easy
// Anti-Cheat's own service sits in "Program Files (x86)\EasyAntiCheat_EOS" and would otherwise mark every program there.
//
// Wire (agent_protocol.h's table row): the request has no field and no string. The reply's field 0 is how many program
// windows were found, and each string is one record, "pid|safety|marker|executable|title": the title is last because it
// is free text and may hold the record's own '|', while the four parts before it cannot (a path never does). A title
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
#include "frontend/agent/discovery_markers.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// One reply carries at most this many programs: one string each, the frame's own string bound.
constexpr size_t kMaxWindowEntries = kMaxStrings;
// One record: the process id, the safety code, the marker's name, the executable, the title and four separators.
constexpr uint32_t kMaxWindowRecordBytes = kMaxPathBytes + 2 * kMaxNameBytes + 64;
static_assert(kFrameHeaderBytes + kFieldBytes + kMaxWindowEntries * (4 + kMaxWindowRecordBytes) <= kMaxPayloadBytes,
              "a maximal list_windows reply must fit one frame");
// How many folders the marker walk lists: the program's own and up to three above it (a game's executable sits at
// most that deep below the folder its installer put the anti-cheat client in: Game\Binaries\Win64\game.exe).
constexpr size_t kMarkerLevels = 4;

// One program window as the wire carries it. `safety` is SafetySuggestionName's word ("none" or "safe").
struct AgentWindowRecord {
    uint32_t pid = 0;
    std::string safety = "none";
    std::string marker;      // the marker file or folder the walk met, empty when none
    std::string executable;  // the program's absolute image path, UTF-8
    std::string title;       // the window's title, UTF-8
};

std::string FormatWindowRecord(const AgentWindowRecord& record);
// Reads what FormatWindowRecord wrote: five parts, a decimal pid, a known safety word. False for anything else.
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

// The marker walk above, over injected file-system reads: `list` answers the names of one folder's direct entries
// (false when it cannot be read; `directories` gets which of them are folders), and `shared` says whether a folder is
// one many programs share, which ends the walk before it is listed. Answers the first marker met, nearest folder first.
struct AncestorMarker {
    const AntiCheatMarker* marker = nullptr;
    std::wstring matched;
};
using ListFolderNames =
    std::function<bool(const std::wstring& folder, std::vector<std::wstring>& names, std::vector<bool>& directories)>;
using IsSharedFolder = std::function<bool(const std::wstring& folder)>;
AncestorMarker FindAncestorMarker(std::wstring_view image, const ListFolderNames& list, const IsSharedFolder& shared);

struct AgentWindowOpsOptions {
    std::function<std::vector<WindowFact>()> enumerate;
    ListFolderNames list_names;
    IsSharedFolder shared_folder;
    uint32_t self_pid = 0;
    uint32_t parent_pid = 0;
    std::wstring windows_dir;
    std::function<void(int32_t, const std::string&)> log;
};

// The Win32 answers: EnumWindows, the image path through PROCESS_QUERY_LIMITED_INFORMATION, a FindFirstFileExW listing
// that never follows a reparse point, the known shared folders, this process's id and the Windows folder.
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

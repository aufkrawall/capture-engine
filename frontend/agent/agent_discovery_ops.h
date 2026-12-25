// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The discovery ops the page can ask the desktop-user agent for (llm-wiki/webui.md, slice 1C item 7).
//
// Two bodies, both over the scan of discovery_scan.h rather than over the wire: discover_games hands the cached
// installed-game scan out one page at a time, and find_game_executable answers the ranking of one folder the person
// picked. They are bodies of two rows of the protocol table, and they live here rather than in agent_file_ops.cpp
// because nothing they touch is a file operation: no path from the wire becomes a target, no handle crosses the pipe
// and no shell step runs.
//
// discover_games (request: cursor, page size, flags; reply: six fields and two strings per entry)
//
//   A page is a slice of one list, and the list is derived from the cached scan: one entry per executable, deduped
//   without case and sorted by display name and then by executable. The derivation is memoized with the scan
//   generation it came from, so two pages of one scan are two slices of one array - a cursor means a position in that
//   array and nothing else. A generation the memo was not built from (the first request, the page's own rescan, a
//   settings change that dropped the cache) restarts the page at 0 and says so: the reply carries the cursor to
//   continue from, so a caller that asked for a cursor the list no longer has reads the restart off the reply instead
//   of receiving a middle slice of a list it was never shown the beginning of.
//
//   The record for one entry is four parts joined by '|' - "exe|selector|launcher|launch", the last one empty when
//   starting the executable is the way to start the game - and its display name is the next string, verbatim. The name
//   is not a fifth part because it is free text a store wrote and may hold the record's own '|'; the four parts before
//   it cannot, since a path, a file name, a code and a launcher link never do (Windows forbids '|' in a file name). A
//   reader splits the record on '|' and keeps the first four parts.
//
//   An entry the wire cannot carry is left out instead of failing the page: an executable that is not text, a display
//   name that is not UTF-8, holds a NUL or is longer than the record bound, or a record that is not UTF-8 or over that
//   bound would each make the reply a frame the codec refuses, so that entry is dropped while the cursor still moves
//   past it and the total the reply reports does not count it. One counted log line says how many were left out, and
//   says what could not travel rather than naming one of the causes an entry can be dropped for, because a page that
//   silently shows fewer games than the scan found is worse than one that says it did. A page is never shortened to fit
//   a frame: the string count is what bounds a page, and that arithmetic is the static_assert beside
//   kMaxGamePageEntries.
//
// find_game_executable (request: flags, folder; reply: the rule and two strings)
//
//   The ranking of discovery_exe.h applied to one folder, with the walk bounded by its own budget - a fresh limiter
//   over the one this object was given (DiscoveryLimiter::Fresh), so a page that asks about a hundred folders spends a
//   hundred short budgets rather than the scan's. The folder is not root-confined on purpose: this op exists to
//   describe a folder the person just chose (the same reasoning pick_folder documents), it reads no file bytes, and
//   its walk refuses reparse points, depth beyond three levels and the budget's own counters. A folder no rule can
//   name an executable in is a refusal carrying the ranking's reason, which is the sentence the page shows.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/agent/discovery_scan.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

struct AgentDiscoveryOpsOptions {
    // One complete line per call, the agent's own sink (0 info, 1 warning, 2 error).
    std::function<void(int32_t, const std::string&)> log;
    // The refusal gate's clock. Empty selects GetTickCount64, which is monotonic milliseconds and all the gate needs;
    // a test injects its own so the folded counts can be read without waiting.
    std::function<int64_t()> now_ms;
};

// One object per agent session. The access, the cache and the limiter are the caller's and must outlive it: the agent
// declares them before the service the bodies are installed into.
class AgentDiscoveryOps {
public:
    AgentDiscoveryOps(DiscoveryAccess& access, DiscoveryCache& cache, DiscoveryLimiter& limiter,
                      AgentDiscoveryOpsOptions options);
    AgentDiscoveryOps(const AgentDiscoveryOps&) = delete;
    AgentDiscoveryOps& operator=(const AgentDiscoveryOps&) = delete;

    // Installs both bodies into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame DiscoverGames(const AgentFrame& request);
    AgentFrame FindGameExecutable(const AgentFrame& request);

private:
    // One listable game: the record the wire carries, the display name beside it, and the two keys the page needs -
    // the executable the dedupe compares and the name it sorts by, both wide because that is the form each comparison
    // wants.
    struct PageEntry {
        std::wstring executable;
        std::wstring label;        // the display name as wide text, for the ordering
        std::string record;        // "exe|selector|launcher|launch"
        std::string display_name;  // verbatim, as the launcher wrote it
    };

    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying `sentence`, with the stable `reason` token in the log line.
    AgentFrame Refuse(const AgentFrame& request, const char* reason, const std::string& sentence);
    // The one line a refused op writes, folded to one per op and reason so a page asking in a loop cannot flood the
    // log. `reason` is the stable name, never a path.
    void LogRefusal(const AgentFrame& request, const char* reason);
    int64_t NowMs() const;

    // Rebuilds the deduped, sorted list a cursor indexes from `result`, when the memo does not already hold the list for
    // `generation`. `restarted` is true when this call built it, which is what makes the reply answer from 0.
    void BuildPage(const DiscoveryResult* result, int64_t generation, bool& restarted);

    DiscoveryAccess& access_;
    DiscoveryCache& cache_;
    DiscoveryLimiter& limiter_;
    AgentDiscoveryOpsOptions options_;
    std::vector<PageEntry> page_;
    // The generation `page_` was derived from, or -1 before the first page. Together with `page_valid_` this is what
    // answers a cursor that belongs to a different scan.
    int64_t page_generation_ = -1;
    bool page_valid_ = false;
    // A refused op is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::agent

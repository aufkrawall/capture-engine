// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The installed-game scan and its cache (plan slice 1C, item 7).
//
// This is the unit the Games page's "Find installed games" asks for: one pass over the seven launchers the parsers
// and readers already understand, one candidate per game, and one report line per launcher saying what it found, what
// it skipped and how long it took. It runs in the desktop-user agent and never in the tray, because reading a game
// folder is the desk user's action rather than an elevated tray's (llm-wiki/webui.md, invariant 3), and because a
// folder one of those readers cannot read must not be able to slow a process that owns the overlay.
//
// Failure is per record, never per scan. A manifest that does not parse, a library that has moved and a registry key
// that is not there are all counted skips with a fixed reason; the scan reports the games it did find and says how
// many records it refused. Only the two whole-scan conditions - a cancel and a spent budget - end the pass early, and
// the result says which one happened, so the page can say "the scan was stopped" rather than "there are no games".
//
// The cache is a deliberate part of the interface. A scan walks real folders with a real budget of time, so a page
// that redraws must not re-walk the machine; `Refresh(false)` answers the last result and `Refresh(true)` - the page's
// own rescan button - walks again. The cache also holds the first result across a page reload, which is what makes a
// reload instant instead of a second scan.
//
// The clock, the stop probe and the budget are injected, so a test drives a whole scan over a synthetic machine with
// no real registry, no real game and no sleeping.
//
// The agent's discover_games body (frontend/agent/agent_discovery_ops.cpp) is what a page asks: it walks this cache
// once per rescan flag, and pages the result. The scan itself runs inline on the agent's serving thread, because the
// budget bounds what it can cost and a worker thread would need a second way to be cancelled; the log sink above is
// the agent's own, so the report lines land in the process that did the reading.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/discovery_access.h"
#include "frontend/agent/discovery_budget.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/agent/discovery_sources.h"

namespace ce::frontend::agent {

// One game the scan could name an executable for. `selector` is what a profile's `process=` line takes: the
// executable's own file name, which is the form the matchers in common/config/process_selector.h compare without
// case. The absolute `executable` is kept beside it because the page's launch and reveal actions need it, and because
// two games can share a file name - the selector is a suggestion, the path is the fact.
struct DiscoveredGame {
    Launcher launcher = Launcher::Steam;
    std::string display_name;
    std::wstring executable;
    std::string selector;
    // The anti-cheat suggestion and its reason; NoSuggestion means the walk met no marker, which is not a claim that
    // the game is unprotected. `safety_marker` is the name the walk met - the file or folder as the folder spelled it -
    // and is empty exactly when there is no suggestion: the wire's record carries the name separately from the sentence
    // because a page shows the name in a column and the sentence behind it, and naming the file twice in one field
    // would make a reader parse prose.
    SafetySuggestion safety = SafetySuggestion::NoSuggestion;
    std::string safety_reason;
    std::string safety_marker;
};

// What one launcher contributed, in the shape the log line prints and the page can show a breakdown from.
struct LauncherReport {
    Launcher launcher = Launcher::Steam;
    size_t found = 0;
    size_t skipped = 0;
    std::vector<SkipTally> skips;
    int64_t elapsed_ms = 0;
    // True when the budget or a cancel ended this launcher's part rather than its own records running out.
    bool stopped = false;
};

// Everything one pass produced.
struct DiscoveryResult {
    std::vector<DiscoveredGame> games;
    std::vector<LauncherReport> launchers;  // one per Launcher, in enum order
    LimitReason stop_reason = LimitReason::None;
    size_t files = 0;
    size_t directories = 0;
    size_t entries = 0;
    int64_t elapsed_ms = 0;
};

// The report's two line shapes. One per launcher, and one summary that says what the pass cost and whether it
// finished. Both are already prefixed `[WebUI.Discovery] ` so the sink writes them as they are, and neither ever
// carries a full path: a log line names counts and reasons, not where a person keeps their games.
std::string FormatLauncherLine(const LauncherReport& report);
std::string FormatSummaryLine(const DiscoveryResult& result);

// One injected scan. Everything it touches is a parameter, so a test constructs one over a synthetic machine.
struct DiscoveryScanOptions {
    DiscoveryBudget budget;
    // Cancelled when it returns true: the caller's cancel flag, or its parent-exit probe. Empty means nothing can
    // cancel this scan.
    std::function<bool()> stop_requested;
    // The clock the budget and the report lines read. Empty selects a steady clock.
    std::function<int64_t()> now_ms;
    // One complete line per call, `[WebUI.Discovery] ` included and no trailing newline, with the level the agent's
    // own log sink takes (0 info, 1 warning). A scan that stopped early reports at 1, so a pass cut short is a
    // warning in a log a person greps and not one more informational line.
    std::function<void(int32_t, const std::string&)> log;
};

// Runs one pass. The caller owns the access and keeps it alive for the call.
DiscoveryResult RunDiscoveryScan(DiscoveryAccess& access, const DiscoveryScanOptions& options);

// The cache the page asks through. Not thread-safe: the agent serves one request at a time, and a scan is a long
// enough operation that its caller is the only one that could sensibly start it twice.
class DiscoveryCache {
public:
    // An access and its options are what a scan needs; there is deliberately no default constructor, because a cache
    // without an access would answer a Refresh by dereferencing nothing.
    DiscoveryCache(DiscoveryAccess& access, DiscoveryScanOptions options);

    // The last result, or a fresh pass when none has run or `rescan` is set. A cancelled or stopped pass is still
    // cached: a page that redraws after a cancel must not start the same scan again by itself, and the explicit
    // rescan is what tries again.
    const DiscoveryResult& Refresh(bool rescan);

    // Drops the cached result, so the next Refresh walks again. Used when the settings that a scan reads change.
    void Invalidate();

    bool cached() const { return cached_; }
    size_t scans() const { return scans_; }

private:
    DiscoveryAccess* access_ = nullptr;
    DiscoveryScanOptions options_;
    DiscoveryResult result_;
    bool cached_ = false;
    size_t scans_ = 0;
};

}  // namespace ce::frontend::agent

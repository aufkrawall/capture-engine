// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// What one discovery scan may spend, and why it stopped (plan slice 1C, item 7).
//
// The scan reads directories and files that a store wrote, and a store's folders are ordinary user-writable places.
// So the size of the work is not a property of the machine's health but of whatever those folders contain: a game
// library on a network share, a folder a user pointed at something enormous, or a tree that a hostile program filled
// with a million empty files. Three counters and one deadline are the answer, and they are checked at every file
// read, every directory listing and every directory entry, so no step can be the one that ignores the bound.
//
// The numbers are part of the contract rather than tunables a caller would sensibly raise: 512 files read, 1024
// directories listed, 32768 entries visited, 3 directory levels below a game's install folder and 5000 ms of wall
// clock. A real machine's launcher metadata is a few hundred small files, so a scan that approaches any of these has
// already met a tree no store writes, and giving up is the correct answer - the log line names the bound.
//
// The stop probe is separate from the counters because the two questions differ: a cancel or the parent's exit is a
// decision made outside the scan, while a spent counter is the scan's own budget. Both end the scan at the same
// checked points, and `reason()` says which one happened so the log can tell a user's cancel from a bound.
//
// The clock and the stop probe are injected functions, so a test drives a deadline and a cancel without sleeping and
// without a thread, which is what keeps these suites deterministic.

#include <cstddef>
#include <cstdint>
#include <functional>

namespace ce::frontend::agent {

// Why a scan stopped early. None means the scan finished inside its budget.
enum class LimitReason : uint8_t {
    None = 0,
    StopRequested,     // a cancel, or the agent's --parent process ended
    TimeBudget,        // the deadline passed
    FileBudget,        // max_files files were read
    DirectoryBudget,   // max_directories directories were listed
    EntryBudget,       // max_entries directory entries were visited
};

// A stable name for the log line and for a test's assertion; never NULL.
const char* LimitReasonName(LimitReason reason);

// The budget of one scan. `max_depth` is counted in directory levels below a game's install folder, so a file next to
// the executable is level 0 and a file in `<install>\bin\x64` is level 2.
struct DiscoveryBudget {
    size_t max_files = 512;
    size_t max_directories = 1024;
    size_t max_entries = 32768;
    size_t max_depth = 3;
    int64_t max_ms = 5000;
};

// The counters and the two stop rules of one scan. Every unit that touches the machine takes this by reference and
// asks it before it does, so the bound holds no matter which launcher the scan is reading at the time.
//
// Not thread-safe: one scan runs on the agent's serving thread, and the agent serves one request at a time.
class DiscoveryLimiter {
public:
    // The stated budget, a steady clock and no stop probe. The clock has to start here too: a limiter whose start time
    // stayed at zero would measure its deadline from the epoch and refuse the first step, which is the opposite of the
    // generous default the numbers above promise.
    DiscoveryLimiter() : DiscoveryLimiter(DiscoveryBudget{}, {}, {}) {}
    // `stop_requested` may be empty, which means nobody can cancel this scan. `now_ms` may be empty, which selects a
    // steady clock - a test that wants a deadline passes its own.
    DiscoveryLimiter(DiscoveryBudget budget, std::function<bool()> stop_requested, std::function<int64_t()> now_ms);

    // A limiter over this one's budget and stop rule with none of its spending, and its deadline counted from now. A
    // caller that runs one short pass of its own - the page asking which executable a single folder holds - takes this
    // so that pass spends its own budget, obeys the same cancel and parent-exit rule, and neither exhausts the scan's
    // counters nor inherits a deadline that started before it. Without it, a page that asks about a hundred folders
    // would be told the hundredth cannot be walked because the first one spent the scan's five seconds.
    DiscoveryLimiter Fresh() const;

    // Each returns false once the scan must stop, and does not spend what it was asked for. A caller that ignores the
    // answer still cannot exceed a bound, because the counters only ever move inside these calls.
    bool TakeFile();
    bool TakeDirectory();
    bool TakeEntries(size_t count);

    // The two stop rules alone, for the points a scan checks without spending anything (between two launchers).
    bool Continue();

    LimitReason reason() const { return reason_; }
    const DiscoveryBudget& budget() const { return budget_; }
    // The injected clock, or a steady clock when none was injected. The scan uses this for its own elapsed lines, so
    // the budget and the log agree about time.
    int64_t now_ms();
    int64_t started_ms() const { return started_ms_; }

    size_t files() const { return files_; }
    size_t directories() const { return directories_; }
    size_t entries() const { return entries_; }

private:
    bool Spend(LimitReason kind, size_t& counter, size_t limit, size_t count);

    DiscoveryBudget budget_;
    std::function<bool()> stop_requested_;
    std::function<int64_t()> now_ms_;
    int64_t started_ms_ = 0;
    size_t files_ = 0;
    size_t directories_ = 0;
    size_t entries_ = 0;
    LimitReason reason_ = LimitReason::None;
};

}  // namespace ce::frontend::agent

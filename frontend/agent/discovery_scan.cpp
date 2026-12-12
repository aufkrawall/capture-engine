// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_scan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/discovery_exe.h"

namespace ce::frontend::agent {
namespace {

using Reader = void (*)(DiscoveryAccess&, DiscoveryLimiter&, LauncherTally&, std::vector<DiscoveryInstall>&);

// The reader of each launcher. A table rather than a switch so a launcher cannot be added to the enum without a
// reader: the two arrays below are indexed by the same value and the static_assert pins their length.
constexpr Reader kReaders[] = {
    ReadSteamInstalls, ReadEpicInstalls, ReadUbisoftInstalls, ReadEaInstalls,
    ReadGogInstalls,   ReadXboxInstalls, ReadBattleNetInstalls,
};
static_assert(sizeof(kReaders) / sizeof(kReaders[0]) == kLauncherCount, "every launcher has a reader");

std::string Count(size_t value) {
    return std::to_string(value);
}

// "2 metadata refused, 1 no executable" in the tally's own order, which LauncherTally::Skip keeps in the enum's.
std::string SkipsText(const std::vector<SkipTally>& skips) {
    std::string text;
    for (const SkipTally& entry : skips) {
        if (!text.empty())
            text += ", ";
        text += Count(entry.count);
        text += ' ';
        text += SkipReasonName(entry.reason);
    }
    return text;
}

// The file name of the executable, which is the selector a profile's `process=` line takes. Taken from the path
// rather than rebuilt from the walk so the selector is exactly the name on disk, whatever case the store used.
std::string SelectorOf(std::wstring_view executable) {
    return Utf8FromWide(LastPathComponent(executable));
}

// One launcher's pass. A record that yields no executable is a skip with the ranking's reason rather than a game with
// an empty path, because the page must not offer to launch a game the scan could not find.
void ScanLauncher(Launcher launcher, DiscoveryAccess& access, DiscoveryLimiter& limiter, DiscoveryResult& result) {
    const int64_t started = limiter.now_ms();
    LauncherReport report;
    report.launcher = launcher;
    LauncherTally tally;
    std::vector<DiscoveryInstall> installs;
    kReaders[static_cast<size_t>(launcher)](access, limiter, tally, installs);

    for (DiscoveryInstall& install : installs) {
        // Stores write either separator; the paths a person sees and a profile keeps have Windows' own.
        std::replace(install.folder.begin(), install.folder.end(), L'/', L'\\');
        if (!limiter.Continue()) {
            // A bound is not a refused record, so the report says the launcher was cut short rather than adding a
            // skip the page would read as a game the launcher declined to offer.
            report.stopped = true;
            break;
        }
        const ExeChoice choice = ChooseGameExecutable(install.folder, install.manifest_exe, access, limiter);
        if (choice.rule == ExeRule::None) {
            // A folder that could not be listed at all is a different fact from a folder whose executables are all
            // uninstallers, and the page's breakdown says which.
            tally.Skip(choice.folder_readable ? SkipReason::NoExecutable : SkipReason::InstallFolderMissing);
            continue;
        }
        const std::string name = install.display_name.empty() ? Utf8FromWide(LastPathComponent(install.folder))
                                                             : install.display_name;
        // One game per build: a profile matches one process, so each build of a game that ships several is its own
        // entry, named by what tells it apart. The store's launch command starts the game's own starter, which asks
        // for the build, so it stays with every entry.
        const auto add = [&](const std::wstring& executable, const std::wstring& label) {
            DiscoveredGame game;
            game.launcher = launcher;
            game.display_name = label.empty() ? name : name + " (" + Utf8FromWide(label) + ")";
            game.executable = executable;
            game.selector = SelectorOf(executable);
            game.launch = install.launch;
            result.games.push_back(std::move(game));
            ++report.found;
        };
        add(choice.path, choice.label);
        for (const ExeVariant& variant : choice.variants)
            add(variant.path, variant.label);
        report.builds += choice.variants.size();
    }

    // The count is taken before the list is moved out of the tally, because a moved-from vector reports nothing. A
    // launcher whose own reader spent the last of the budget is marked stopped here as well, so a cut-short launcher
    // never reads like one that simply found nothing.
    report.skipped = tally.skipped();
    report.stopped = report.stopped || limiter.reason() != LimitReason::None;
    report.skips = std::move(tally.skips);
    report.elapsed_ms = limiter.now_ms() - started;
    result.launchers.push_back(std::move(report));
}

}  // namespace

std::string FormatLauncherLine(const LauncherReport& report) {
    std::string line = "[WebUI.Discovery] ";
    line += LauncherName(report.launcher);
    line += ": found ";
    line += Count(report.found);
    if (report.builds != 0) {
        line += " (";
        line += Count(report.builds);
        line += " further builds of a game)";
    }
    line += ", skipped ";
    line += Count(report.skipped);
    if (!report.skips.empty()) {
        line += " (";
        line += SkipsText(report.skips);
        line += ')';
    }
    line += ", ";
    line += Count(static_cast<size_t>(report.elapsed_ms));
    line += " ms";
    if (report.stopped)
        line += ", stopped";
    return line;
}

std::string FormatSummaryLine(const DiscoveryResult& result) {
    std::string line = "[WebUI.Discovery] scan: ";
    line += Count(result.games.size());
    line += " games from ";
    size_t launchers_with_games = 0;
    for (const LauncherReport& report : result.launchers)
        launchers_with_games += report.found > 0 ? 1 : 0;
    line += Count(launchers_with_games);
    line += " launchers in ";
    line += Count(static_cast<size_t>(result.elapsed_ms));
    line += " ms (";
    line += Count(result.files);
    line += " files, ";
    line += Count(result.directories);
    line += " directories, ";
    line += Count(result.entries);
    line += " entries)";
    if (result.stop_reason != LimitReason::None) {
        line += ", stopped: ";
        line += LimitReasonName(result.stop_reason);
    }
    return line;
}

DiscoveryResult RunDiscoveryScan(DiscoveryAccess& access, const DiscoveryScanOptions& options) {
    DiscoveryResult result;
    DiscoveryLimiter limiter(options.budget, options.stop_requested, options.now_ms);
    // The limiter's own clock is the one the report uses, so a scan's launcher lines and its summary cannot disagree
    // about how long the pass took, and an injected clock drives both.
    const int64_t begin = limiter.started_ms();

    for (size_t index = 0; index < kLauncherCount; ++index) {
        const Launcher launcher = static_cast<Launcher>(index);
        if (!limiter.Continue()) {
            // A scan that stopped by its budget or a cancel still reports every launcher, so the page's breakdown is
            // complete: the ones after the stop say so instead of looking like a launcher with nothing installed.
            LauncherReport report;
            report.launcher = launcher;
            report.stopped = true;
            result.launchers.push_back(std::move(report));
        } else {
            ScanLauncher(launcher, access, limiter, result);
        }
        // One line per launcher either way: a line is how a person tells "nothing installed" from "not read". A
        // launcher a bound cut short reports at the warning level.
        if (options.log)
            options.log(result.launchers.back().stopped ? 1 : 0, FormatLauncherLine(result.launchers.back()));
    }

    result.stop_reason = limiter.reason();
    result.files = limiter.files();
    result.directories = limiter.directories();
    result.entries = limiter.entries();
    result.elapsed_ms = limiter.now_ms() - begin;
    if (options.log)
        options.log(result.stop_reason == LimitReason::None ? 0 : 1, FormatSummaryLine(result));
    return result;
}

DiscoveryCache::DiscoveryCache(DiscoveryAccess& access, DiscoveryScanOptions options)
    : access_(&access), options_(std::move(options)) {}

const DiscoveryResult& DiscoveryCache::Refresh(bool rescan) {
    if (!cached_ || rescan) {
        result_ = RunDiscoveryScan(*access_, options_);
        cached_ = true;
        ++scans_;
    }
    return result_;
}

void DiscoveryCache::Invalidate() {
    result_ = DiscoveryResult{};
    cached_ = false;
}

}  // namespace ce::frontend::agent

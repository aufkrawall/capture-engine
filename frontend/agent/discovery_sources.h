// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Where the seven launchers say a game is installed (plan slice 1C, item 7).
//
// Each reader answers the same question in the form its launcher writes it: a display name, the folder the game lives
// in, and - when the launcher's own metadata names one - the executable inside that folder. Nothing here chooses an
// executable, walks a folder or reads a game: that is discovery_exe.h, so a reader stays a translation of one store's
// metadata and can be tested against that store's real shapes alone.
//
// Steam is two documents: the library list a client writes once, and one small app manifest per installed app. Epic
// writes one JSON item per app under ProgramData, or with its launcher of 2026 one journal of all installs under the
// person's LocalAppData. Ubisoft, EA/Origin and GOG write registry keys under their own
// vendor name. Xbox packages are declared to the shell and live under a package root, where a GDK game carries the
// `MicrosoftGame.config` that names it. Battle.net keeps a protobuf of its products under ProgramData.
//
// A file that does not parse, a key that is not there and a folder that has moved are counted as skips with a reason
// and never end the scan, because every one of them is an ordinary state on a real machine: a game uninstalled while
// its manifest stayed, a store that has never been installed, a profile whose documents are being written as the scan
// reads them. The reason is a fixed name rather than a sentence per record, so a log line stays one line however many
// records were refused.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_access.h"
#include "frontend/agent/discovery_budget.h"

namespace ce::frontend::agent {

// The seven launchers, in the order the scan reads them. The order is fixed so a log and a test read the same way
// twice, and so the cheapest readers - the registry keys - come after the ones that list folders.
enum class Launcher : uint8_t {
    Steam = 0,
    Epic,
    Ubisoft,
    Ea,
    Gog,
    Xbox,
    BattleNet,
};

// A stable, lower-case name for the log line, the report and a test's assertion; never NULL.
const char* LauncherName(Launcher launcher);
// The number of values Launcher carries, for a loop over the report.
constexpr size_t kLauncherCount = 7;

// Why one record was skipped. The names are part of the log line's shape, so they are fixed here rather than written
// per reader.
enum class SkipReason : uint8_t {
    None = 0,
    NotInstalled,        // the launcher's own metadata was not where its installer leaves it
    MetadataUnreadable,  // the file or key exists and could not be read
    MetadataRefused,     // the bytes are not the document this launcher writes
    NoInstallFolder,     // the record names no folder, or one that leaves the folder it named
    InstallFolderMissing,  // the record's folder is not on disk any more
    NoExecutable,        // the folder holds no executable the ranking accepts
    NotAGame,            // the package carries no manifest that names a game
};

const char* SkipReasonName(SkipReason reason);

// One record a launcher named, before an executable is chosen for it.
struct DiscoveryInstall {
    std::string display_name;   // UTF-8, as the launcher wrote it
    std::wstring folder;        // absolute
    std::wstring manifest_exe;  // relative to `folder`, empty when the launcher named none
    // The profile `launch=` line that starts the game the way its store does: a launcher link, or a quoted program.
    // Empty where starting the game's own program works.
    std::string launch;
};

// One reason with its count, so a launcher line can say "2 metadata refused" instead of only a total. The list is kept
// in the enum's order, which is also the order the reasons become less specific, so the line does not depend on which
// record the file system happened to return first.
//
// A launcher a budget or a cancel cut short says so through LauncherReport::stopped instead of through a reason here:
// a bound is not a record the launcher refused, and counting it as one would inflate the number the page shows.
struct SkipTally {
    SkipReason reason = SkipReason::None;
    size_t count = 0;
};

// The counters one reader fills. Not thread-safe: one scan runs on the agent's thread.
struct LauncherTally {
    std::vector<SkipTally> skips;

    void Skip(SkipReason reason);
    size_t skipped() const;
};

// The seven readers. Each appends the records it could read and charges the skips it refused to `tally`. A reader that
// finds nothing installed adds one NotInstalled skip and returns, so "this launcher is not on the machine" is a line
// rather than an absence.
void ReadSteamInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                       std::vector<DiscoveryInstall>& installs);
void ReadEpicInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                      std::vector<DiscoveryInstall>& installs);
void ReadUbisoftInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                         std::vector<DiscoveryInstall>& installs);
void ReadEaInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                    std::vector<DiscoveryInstall>& installs);
void ReadGogInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                     std::vector<DiscoveryInstall>& installs);
void ReadXboxInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                      std::vector<DiscoveryInstall>& installs);
void ReadBattleNetInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                           std::vector<DiscoveryInstall>& installs);

// A path a manifest carried as UTF-8, as the wide text a Win32 call takes. Empty when the bytes are not UTF-8, which
// the parsers already refuse, so a caller that gets empty knows the document was not one of theirs.
std::wstring WideFromUtf8(std::string_view utf8);
std::string Utf8FromWide(std::wstring_view wide);

// The last component of a path, which is how a launcher that names no display name still yields one a person can read
// (GOG's `path`, Ubisoft's `InstallDir`, Battle.net's `install_path`). Empty when the path has no component.
std::wstring LastPathComponent(std::wstring_view path);

}  // namespace ce::frontend::agent

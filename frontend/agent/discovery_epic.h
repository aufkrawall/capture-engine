// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Epic Games Store manifest reader (discovery_manifest.h holds the shared caps and the reason these parsers take
// bytes).
//
// The store writes one `*.item` file per installed app below `ProgramData/Epic/EpicGamesLauncher/Data/Manifests`, a
// JSON object whose `DisplayName`, `InstallLocation` and `LaunchExecutable` are the three fields discovery needs: the
// name a user recognises, the directory the app lives in, and the executable to start relative to it.
// `LaunchExecutable` is empty for an app the store installs without a launcher (a plugin or a DLC), which is not an
// error here.
//
// The JSON reader is the web UI's (frontend/webui/webui_json.h): it is the same module, it already enforces a depth,
// value and string budget with validated UTF-8, and a second reader would be a second set of limits to keep honest.
// Its rejections are mapped onto the manifest vocabulary, so a truncated or over-deep document is refused rather than
// half-read. Because that reader refuses a byte-order mark, a manifest that starts with one is refused too: Epic
// writes a bare object, and "refused, not converted" is the rule this unit follows for anything it did not write.

#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_manifest.h"

namespace ce::frontend::agent {

struct EpicDiscovery {
    ManifestOutcome outcome;
    std::string display_name;
    // Absolute, as the store wrote it.
    std::string install_location;
    // Relative to `install_location` in the manifests Epic writes; the field is passed through as written.
    std::string launch_executable;
    // The store's three ids of the app, which together name it in a launcher link.
    std::string store_namespace;
    std::string item;
    std::string artifact;

    bool ok() const { return outcome.ok(); }
};

// Parses one `.item` manifest. The outcome is a refusal when the bytes are not a JSON object carrying at least one
// of the three fields.
EpicDiscovery DiscoverEpicItem(std::string_view bytes);

// One app the rewritten launcher of 2026 has installed. It writes no `.item` files: its installs are the lines of
// `<LocalAppData>/com.epicgames.eglv2/installations.jsonl`, one JSON object each, appended on every change, so the
// newest line of an `installationId` is the one that holds.
struct EpicInstall {
    std::string folder;             // absolute
    std::string launch_executable;  // relative to `folder`
    // The store's ids of the app. Together they name it in a launcher link, and the last one names its entry in
    // Windows' list of installed apps.
    std::string store_namespace;
    std::string item;
    std::string artifact;
};

struct EpicJournal {
    ManifestOutcome outcome;
    std::vector<EpicInstall> installs;

    bool ok() const { return outcome.ok(); }
};

// The lines one journal may hold. The launcher writes a few per update and starts the file over from time to time.
inline constexpr size_t kMaxEpicJournalLines = 4096;

// Parses that file. A line that is no install is left out; the outcome refuses only what no launcher writes, an empty
// file or one over the caps.
EpicJournal DiscoverEpicJournal(std::string_view bytes);

}  // namespace ce::frontend::agent

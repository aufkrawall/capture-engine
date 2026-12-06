// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Valve KeyValues reader for Steam's own metadata (discovery_manifest.h holds the shared caps and the reason
// these parsers take bytes).
//
// Steam keeps its library list in `steamapps/libraryfolders.vdf` and one `steamapps/appmanifest_<id>.acf` per
// installed app, both in the KeyValues text format: a quoted key followed by either a quoted value or a braced body,
// with `//` line comments. The two files have different roots, and the agent has bytes rather than a path, so one
// entry point recognises both and reports which one it saw. A caller that needs the library list reads
// `library_paths`; a caller that needs one app reads `apps`.
//
// This is a reader for the documents Steam writes, not for the whole KeyValues language: quoted keys and values,
// nested bodies and `//` comments. Unquoted tokens (the `[$WIN32]` conditionals and `#base` includes of the wider
// format) are refused rather than guessed at, because a store manifest that carries one has been edited by something
// other than Steam. Byte-level escaping follows Valve: a backslash escapes the next byte, with `\n`, `\r` and `\t`
// spelled out, which is how Steam writes the doubled separators in a library path.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_manifest.h"

namespace ce::frontend::agent {

// Which of the two Steam documents the bytes turned out to be.
enum class SteamManifestKind : uint8_t {
    None = 0,
    LibraryFolders,  // libraryfolders.vdf
    AppManifest,     // appmanifest_<id>.acf
};

// One installed app from an appmanifest. `install_dir` is the directory name below `steamapps/common`, exactly as
// Steam wrote it; the caller joins it with the library path it came from.
struct SteamApp {
    uint32_t app_id = 0;
    std::string name;
    std::string install_dir;
};

struct SteamDiscovery {
    ManifestOutcome outcome;
    SteamManifestKind kind = SteamManifestKind::None;
    // Library paths in document order, from libraryfolders.vdf.
    std::vector<std::string> library_paths;
    // Zero or one entry, from an appmanifest.
    std::vector<SteamApp> apps;

    bool ok() const { return outcome.ok(); }
};

// Parses either Steam document. `kind` is None and the outcome is a refusal when the bytes are neither.
SteamDiscovery DiscoverSteamVdf(std::string_view bytes);

}  // namespace ce::frontend::agent

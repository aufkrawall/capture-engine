// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Which executable inside an installed game's folder is the game (plan slice 1C, item 7).
//
// A launcher knows the folder a game lives in, and inside it there are usually several executables: the game, an
// uninstaller, an anti-cheat installer, a crash reporter, a redistributable setup and, in Unreal titles, more than
// one real binary. Picking one is a guess either way, so the rules here are the narrowest set that a person could
// predict: a bounded walk, a named preference order, and the largest file as the last resort.
//
// The walk is bounded in four separate ways. Depth: a candidate may sit at most three directory levels below the
// install folder, because that is where launchers put a game's binary and a deeper answer costs walking `Content`,
// `Paks` and `Movies`. Names: `unins*`, `*redist*`, `crash*` and `dxsetup*` are refused, and a directory with one of
// those names is not descended into at all, since `_CommonRedist` holds only installers. Reparse points: a junction
// is never followed, which is what keeps a scan inside the folder a launcher named. And the scan budget, which is
// what keeps a hostile tree from turning the walk itself into the cost.
//
// The preference order is the plan's, and each step is a fact rather than a heuristic: a name the launcher's own
// manifest carried is the launcher's answer; `*-Win64-Shipping.exe` is the shape Unreal's packager produces for a
// shipping build; `*_x64.exe` under a `Support64` folder is how Blizzard ships a 64-bit client beside a 32-bit one;
// and the largest PE is the last resort, checked by signature so a 200 MB video file named `.exe` is not chosen.
//
// Ties are broken ordinally by path, so the same tree always yields the same answer - which is what makes the tests
// deterministic and what makes a second scan of an unchanged folder report the same game.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_access.h"
#include "frontend/agent/discovery_budget.h"
#include "frontend/agent/discovery_markers.h"

namespace ce::frontend::agent {

// Why a candidate was or was not chosen, for the log line and for the tests; the order of the enumerators is the
// preference order.
enum class ExeRule : uint8_t {
    None = 0,        // no executable was found
    ManifestName,    // the launcher's manifest named it
    Shipping,        // *-Win64-Shipping.exe
    Support64,       // *_x64.exe below a Support64 folder
    LargestImage,    // the largest file that carries a PE signature
};

// A stable name for the log and a test's assertion; never NULL.
const char* ExeRuleName(ExeRule rule);

struct ExeChoice {
    ExeRule rule = ExeRule::None;
    std::wstring path;  // absolute and inside the install folder; empty when rule is None
    // The first anti-cheat marker the walk met, or NULL. The walk already visits the folder, so this costs nothing
    // extra and never becomes a second reason to read the tree.
    const AntiCheatMarker* marker = nullptr;
    std::wstring marker_name;
    // Why nothing was chosen, in words: an empty install folder, a folder over the budget, or one whose every
    // executable is an uninstaller.
    std::string reason;
    size_t candidates = 0;
    size_t directories = 0;
    // False when the install folder itself could not be listed, which a caller reports as a moved game rather than
    // as a folder without an executable.
    bool folder_readable = true;
};

// Chooses the executable of the game installed in `install_folder`. `manifest_exe` is the executable the launcher's
// own metadata named, relative to the folder (`""` when it named none). Both wire formats are absolute-or-relative
// text a store wrote, so a value that escapes the folder is refused rather than resolved.
//
// The walk and both reads spend from `limiter`, so a caller running seven launchers under one budget cannot be made
// to spend more than that budget by any one folder.
ExeChoice ChooseGameExecutable(const std::wstring& install_folder, std::wstring_view manifest_exe,
                               DiscoveryAccess& access, DiscoveryLimiter& limiter);

// The PE signature test on its own: "MZ" at the start, a plausible e_lfanew, and "PE\0\0" there. Exposed because it
// is the one rule the ranking applies to bytes rather than to names, and a test pins it against the four shapes that
// are not a PE.
bool LooksLikePeImage(std::string_view image_head);

}  // namespace ce::frontend::agent

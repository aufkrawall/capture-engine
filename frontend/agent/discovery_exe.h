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
// The preference order: `*-Win64-Shipping.exe`, the shape Unreal's packager gives the game itself, comes before the
// name a launcher's manifest carries, because a store names the program it has to start, which for such a game is a
// small bootstrapper. The manifest's name is the answer for every other game, again unless it is only a starter beside
// a program many times its size. Then comes the program named after the install folder, because the largest file is
// often an installer, a modding tool or an engine's helper, and the largest is the last resort. Both are checked by PE
// signature, so a 200 MB video file named `.exe` is not chosen. What a person adds here is matched by process name, so a starter would be a profile that never
// meets its game.
//
// Ties are broken ordinally by path, so the same tree always yields the same answer - which is what makes the tests
// deterministic and what makes a second scan of an unchanged folder report the same game.
//
// Some games ship one program per graphics API and let their starter ask which to run (Strange Brigade:
// `StrangeBrigade_DX12.exe` and `StrangeBrigade_Vulkan.exe` beside a small `StrangeBrigade.exe`). A profile matches one
// process name, so a scan that offered only the chosen build left the other one impossible to add. The other builds are
// therefore reported beside the choice as variants: programs in the same folder as the chosen one, named like it (the
// same first letters as the name rule counts them), of comparable size (within kVariantSizeRatio either way, which a
// starter or a tool is not), and with a PE signature. Each carries a label, the part of its file name the builds do not
// share ("DX12", "Vulkan"), cut at a word boundary so `Game_DX11`/`Game_DX12` read "DX11"/"DX12" and not "1"/"2".

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_access.h"
#include "frontend/agent/discovery_budget.h"

namespace ce::frontend::agent {

// Why a candidate was or was not chosen, for the log line and for the tests; the order of the enumerators is the
// preference order.
enum class ExeRule : uint8_t {
    None = 0,        // no executable was found
    Shipping,        // *-Win64-Shipping.exe
    ManifestName,    // the launcher's manifest named it
    GameName,        // named after the install folder
    LargestImage,    // the largest file that carries a PE signature
};

// A stable name for the log and a test's assertion; never NULL.
const char* ExeRuleName(ExeRule rule);

// At most this many variants per game: a folder of near-identical programs is not a list of builds, and every variant
// costs a header read.
constexpr size_t kMaxExeVariants = 4;

// Another build of the chosen game (see above).
struct ExeVariant {
    std::wstring path;   // absolute and inside the install folder
    std::wstring label;  // what tells it from the other builds, never empty
};

struct ExeChoice {
    ExeRule rule = ExeRule::None;
    std::wstring path;  // absolute and inside the install folder; empty when rule is None
    // The other builds of the same game, ordinal by path, and the chosen build's own label among them: empty when
    // there are no variants, and also when its name is what the builds share (`Game.exe` beside `Game_Vulkan.exe`).
    std::vector<ExeVariant> variants;
    std::wstring label;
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

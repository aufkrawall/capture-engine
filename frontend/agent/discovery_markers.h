// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The anti-cheat markers the discovery scan reports (plan slice 1C, item 7).
//
// A game's install folder is what the agent already walks for its executable, so the marker check costs no second
// walk: the names it sees are compared against a fixed table. Each entry is a file or directory the vendor's own
// installer puts there - `EasyAntiCheat.exe` is Easy Anti-Cheat's own loader, `BEService.exe` is BattlEye's service -
// which is the strongest fact a file name can carry. A marker therefore says one thing: this game's folder contains
// that vendor's client. It does not say the game runs it, that it is active, that it protects an online mode, or that
// anything would be detected; the suggestion it produces is the conservative one for that fact and nothing more.
//
// The suggestion is `Safe`, which in this tree means a profile that never loads CaptureEngine's DLL into the game:
// `video_capture=wgc` or `dxgi_dup` with `dll_injection=never` (captureengine/config.ini.template, "ANTI-CHEAT
// SAFETY"). That is a suggestion about a profile, not a promise about a game: the reason says a marker is present and
// names it, so a person can check the file themselves.
//
// Matching is by exact name, compared without case, and never by substring: `EasyAntiCheat.exe` matches, and a game
// file a developer happened to call `my-battleye-thing.exe` does not. A table of names is also the only form that
// cannot overstate: every entry is a name someone can look up in the game's folder.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ce::frontend::agent {

// What the scan suggests for a game. Safe is the only value this unit produces, and it carries a reason naming the
// marker; a game without a marker gets NoSuggestion, which is not a claim that it is risky.
enum class SafetySuggestion : uint8_t {
    NoSuggestion = 0,
    Safe,
};

// A stable name for the log and the page; never NULL.
const char* SafetySuggestionName(SafetySuggestion suggestion);

// One entry of the table: a name the vendor installs and the vendor it belongs to. `directory` marks the names that
// are folders (a game ships Easy Anti-Cheat's whole folder in some installs and a bare executable in others), so a
// directory and a file of the same name are not confused for one another.
struct AntiCheatMarker {
    const wchar_t* name;
    const char* vendor;
    bool directory;
};

// The table, grouped by vendor, and within a vendor the folder entry before its files: a listing that meets several
// markers therefore reports the same one on every machine, and a test can pin which.
const AntiCheatMarker* AntiCheatMarkers(size_t& count);

// The marker whose name is exactly `name` (compared without case and, for a file, only among the file entries), or
// NULL. `directory` selects which half of the table is searched.
const AntiCheatMarker* FindAntiCheatMarker(std::wstring_view name, bool directory);

// The suggestion one marker supports. `matched` is the name as it was found, so a reason never claims a spelling the
// folder did not have; the sentence names the vendor, the file and the suggestion, and stops there.
struct SafetyAdvice {
    SafetySuggestion suggestion = SafetySuggestion::NoSuggestion;
    std::string reason;
};

SafetyAdvice SuggestSafety(const AntiCheatMarker* marker, std::wstring_view matched);

}  // namespace ce::frontend::agent

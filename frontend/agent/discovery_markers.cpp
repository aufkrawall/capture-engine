// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_markers.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace ce::frontend::agent {
namespace {

// The table. Every entry is a name the vendor's own installer writes into the game's folder, so it is a fact about
// the folder rather than a guess about the game: Easy Anti-Cheat installs `EasyAntiCheat.exe` and its driver beside
// the game, BattlEye installs `BEService.exe` and `BEClient_x64.dll`, PunkBuster installs `pnkbstrA.exe`, nProtect
// GameGuard installs `GameGuard.des` and XIGNCODE3 installs `x3.xem`. A name that is a folder is marked as one,
// because `EasyAntiCheat` is a folder in most installs and a file name in none.
//
// There is deliberately no entry for a vendor whose client lives outside the game folder - Valve Anti-Cheat and
// Riot Vanguard run from the system and the store client, so a game folder cannot witness them - and none for a
// store's own reporting. A table that guessed would be exactly the stronger claim this unit avoids.
constexpr AntiCheatMarker kMarkers[] = {
    {L"EasyAntiCheat", "Easy Anti-Cheat", true},
    {L"EasyAntiCheat.exe", "Easy Anti-Cheat", false},
    {L"EasyAntiCheat.sys", "Easy Anti-Cheat", false},
    {L"EasyAntiCheat_EOS", "Easy Anti-Cheat", true},
    {L"EasyAntiCheat_EOS.exe", "Easy Anti-Cheat", false},
    {L"BattlEye", "BattlEye", true},
    {L"BEClient_x64.dll", "BattlEye", false},
    {L"BEService.exe", "BattlEye", false},
    {L"BEService_x64.exe", "BattlEye", false},
    {L"GameGuard", "nProtect GameGuard", true},
    {L"GameGuard.des", "nProtect GameGuard", false},
    {L"npggNT.des", "nProtect GameGuard", false},
    {L"PunkBuster", "PunkBuster", true},
    {L"pbcl.dll", "PunkBuster", false},
    {L"pnkbstrA.exe", "PunkBuster", false},
    {L"pnkbstrB.exe", "PunkBuster", false},
    {L"xigncode", "XIGNCODE3", true},
    {L"x3.xem", "XIGNCODE3", false},
};

// ASCII-only case folding. Every name in the table is ASCII, so a wide character above 0x7f can never be part of a
// match and does not need a locale-sensitive comparison to be rejected.
wchar_t FoldAscii(wchar_t value) {
    if (value >= L'A' && value <= L'Z')
        return static_cast<wchar_t>(value - L'A' + L'a');
    return value;
}

bool EqualsWithoutCase(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (FoldAscii(left[index]) != FoldAscii(right[index]))
            return false;
    }
    return true;
}

// The file name as text the reason can carry. A name that is not ASCII is replaced rather than dropped, so a reason
// never names a file the folder does not contain.
std::string Narrow(std::wstring_view text) {
    std::string out;
    out.reserve(text.size());
    for (const wchar_t character : text)
        out.push_back(character >= 0x20 && character < 0x7f ? static_cast<char>(character) : '?');
    return out;
}

}  // namespace

const char* SafetySuggestionName(SafetySuggestion suggestion) {
    switch (suggestion) {
        case SafetySuggestion::NoSuggestion:
            return "none";
        case SafetySuggestion::Safe:
            return "safe";
    }
    return "unknown";
}

const AntiCheatMarker* AntiCheatMarkers(size_t& count) {
    count = sizeof(kMarkers) / sizeof(kMarkers[0]);
    return kMarkers;
}

const AntiCheatMarker* FindAntiCheatMarker(std::wstring_view name, bool directory) {
    size_t count = 0;
    const AntiCheatMarker* markers = AntiCheatMarkers(count);
    for (size_t index = 0; index < count; ++index) {
        if (markers[index].directory != directory)
            continue;
        if (EqualsWithoutCase(name, markers[index].name))
            return &markers[index];
    }
    return nullptr;
}

SafetyAdvice SuggestSafety(const AntiCheatMarker* marker, std::wstring_view matched) {
    SafetyAdvice advice;
    if (marker == nullptr)
        return advice;
    // The sentence is the whole claim: the file is there, it belongs to that vendor, and the conservative profile is
    // suggested for it. It does not say the game runs the component, that an online mode uses it, or that anything
    // would be detected - a marker is a file name, and the last clause says so.
    advice.suggestion = SafetySuggestion::Safe;
    advice.reason = Narrow(matched) + " is " + marker->vendor +
                    "'s own file in this game's folder, so a profile that never loads Capture Engine into the game "
                    "(video_capture=wgc or dxgi_dup with dll_injection=never) is suggested. The file says the "
                    "component is installed, not that the game uses it.";
    return advice;
}

}  // namespace ce::frontend::agent

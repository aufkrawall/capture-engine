// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the anti-cheat marker table (frontend/agent/discovery_markers.h). The table is the unit's one claim about
// a game's protection, so these pin the claim's shape rather than only its lookup: a marker is the vendor's own file
// name, matched exactly and without case, never as a substring of a name a game invented; the suggestion is the
// conservative profile and never a statement about detection; and the sentence names the file, so a person can check
// it in the folder themselves.

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_markers.h"

namespace agent = ce::frontend::agent;

namespace {

std::vector<const agent::AntiCheatMarker*> AllMarkers() {
    size_t count = 0;
    const agent::AntiCheatMarker* markers = agent::AntiCheatMarkers(count);
    std::vector<const agent::AntiCheatMarker*> out;
    out.reserve(count);
    for (size_t index = 0; index < count; ++index)
        out.push_back(&markers[index]);
    return out;
}

}  // namespace

TEST(DiscoveryMarkers, EveryEntryNamesAVendorAndAName) {
    const std::vector<const agent::AntiCheatMarker*> markers = AllMarkers();
    ASSERT_FALSE(markers.empty());
    for (const agent::AntiCheatMarker* marker : markers) {
        ASSERT_NE(marker->name, nullptr);
        ASSERT_NE(marker->vendor, nullptr);
        EXPECT_FALSE(std::wstring_view(marker->name).empty());
        EXPECT_FALSE(std::string_view(marker->vendor).empty());
    }
}

TEST(DiscoveryMarkers, EachMarkerIsFoundByItsOwnNameWithoutCase) {
    for (const agent::AntiCheatMarker* marker : AllMarkers()) {
        const agent::AntiCheatMarker* found = agent::FindAntiCheatMarker(marker->name, marker->directory);
        ASSERT_EQ(found, marker) << std::string(marker->vendor);
        // A store may write any case and Windows compares names without it, so the lookup must too.
        std::wstring upper(marker->name);
        for (wchar_t& character : upper) {
            if (character >= L'a' && character <= L'z')
                character = static_cast<wchar_t>(character - L'a' + L'A');
        }
        EXPECT_EQ(agent::FindAntiCheatMarker(upper, marker->directory), marker) << std::string(marker->vendor);
    }
}

TEST(DiscoveryMarkers, ANameIsNotMatchedAsASubstringOrAcrossKinds) {
    EXPECT_EQ(agent::FindAntiCheatMarker(L"EasyAntiCheat.dll", false), nullptr);
    EXPECT_EQ(agent::FindAntiCheatMarker(L"my-EasyAntiCheat.exe", false), nullptr);
    EXPECT_EQ(agent::FindAntiCheatMarker(L"", false), nullptr);
    // `EasyAntiCheat` is a folder entry in the table, so the same name is not a file marker.
    EXPECT_NE(agent::FindAntiCheatMarker(L"EasyAntiCheat", true), nullptr);
    EXPECT_EQ(agent::FindAntiCheatMarker(L"EasyAntiCheat", false), nullptr);
}

TEST(DiscoveryMarkers, TheSuggestionIsSafeAndNamesTheMarkerAndTheVendor) {
    const agent::AntiCheatMarker* marker = agent::FindAntiCheatMarker(L"BEService.exe", false);
    ASSERT_NE(marker, nullptr);
    const agent::SafetyAdvice advice = agent::SuggestSafety(marker, L"BEService.exe");
    ASSERT_EQ(advice.suggestion, agent::SafetySuggestion::Safe);
    EXPECT_NE(advice.reason.find("BEService.exe"), std::string::npos);
    EXPECT_NE(advice.reason.find("BattlEye"), std::string::npos);
    EXPECT_NE(advice.reason.find("dll_injection=never"), std::string::npos);
    // The two claims this unit does not make: that the game runs the component, or that anything is detected.
    EXPECT_EQ(advice.reason.find("detect"), std::string::npos);
    EXPECT_NE(advice.reason.find("not that the game uses it"), std::string::npos);
}

TEST(DiscoveryMarkers, TheSuggestionNamesAreStable) {
    // The page and the log read these spellings, so the enum's vocabulary is pinned with the table it belongs to.
    EXPECT_EQ(std::string(agent::SafetySuggestionName(agent::SafetySuggestion::Safe)), "safe");
    EXPECT_EQ(std::string(agent::SafetySuggestionName(agent::SafetySuggestion::NoSuggestion)), "none");
}

TEST(DiscoveryMarkers, AMarkerTheFolderDidNotHaveProducesNothing) {
    const agent::SafetyAdvice advice = agent::SuggestSafety(nullptr, L"");
    EXPECT_EQ(advice.suggestion, agent::SafetySuggestion::NoSuggestion);
    EXPECT_TRUE(advice.reason.empty());
}

TEST(DiscoveryMarkers, TheReasonCarriesTheNameAsItWasFound) {
    const agent::AntiCheatMarker* marker = agent::FindAntiCheatMarker(L"easyanticheat", true);
    ASSERT_NE(marker, nullptr);
    const agent::SafetyAdvice advice = agent::SuggestSafety(marker, L"easyanticheat");
    EXPECT_NE(advice.reason.find("easyanticheat"), std::string::npos);
    // Nothing but the name the folder had reaches the reason, so two installs with different spellings read
    // differently rather than both reading the table's spelling.
    EXPECT_EQ(advice.reason.find("EasyAntiCheat "), std::string::npos);
}

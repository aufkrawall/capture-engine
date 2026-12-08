// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The INI-name rules (frontend/webui/webui_ini_names.cpp) on their own: the comparison a config.ini lookup uses, the
// name and the value one document line can hold, and the profile name a page makes out of typed text. No socket, no
// clock and no runtime: every rule is a pure answer.
#include "frontend/webui/webui_ini_names.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using ce::frontend::webui::ini_names::ContainsName;
using ce::frontend::webui::ini_names::IsWritableName;
using ce::frontend::webui::ini_names::IsWritableValue;
using ce::frontend::webui::ini_names::kFallbackProfileName;
using ce::frontend::webui::ini_names::kMaxProfileNameBytes;
using ce::frontend::webui::ini_names::kProfileSectionPrefix;
using ce::frontend::webui::ini_names::NameStartsWith;
using ce::frontend::webui::ini_names::NamesEqual;
using ce::frontend::webui::ini_names::ProfileNameFromText;
using ce::frontend::webui::ini_names::ProfileSectionName;
using ce::frontend::webui::ini_names::SplitSettingAddress;
using ce::frontend::webui::ini_names::UniqueProfileName;

TEST(WebUiIniNames, TwoNamesMatchLikeALookupIgnoresBlanksAndCase) {
    EXPECT_TRUE(NamesEqual("Video", "Video"));
    EXPECT_TRUE(NamesEqual(" Video ", "video")) << "the blanks around a name are not part of it";
    EXPECT_TRUE(NamesEqual("\tProfile.hots ", "PROFILE.HOTS"));
    EXPECT_FALSE(NamesEqual("Video", "Videos"));
    EXPECT_FALSE(NamesEqual("Video", ""));
    EXPECT_FALSE(NamesEqual("Video", " Video.fps"));

    // Ordinal over the whole UTF-16 range, not an ASCII fold: U+00C4 and U+00E4 are one letter in two cases.
    EXPECT_TRUE(NamesEqual("\xC3\x84", "\xC3\xA4"))
        << "a case fold over ASCII alone would tell these two names apart";
}

TEST(WebUiIniNames, ThePrefixTestDecidesTheProfileFamily) {
    EXPECT_TRUE(NameStartsWith("Profile.hots", kProfileSectionPrefix));
    EXPECT_TRUE(NameStartsWith(" profile.HOTS ", kProfileSectionPrefix))
        << "trimmed and case-insensitive, like a lookup";
    EXPECT_TRUE(NameStartsWith("Profile.", kProfileSectionPrefix)) << "the bare prefix starts with itself";
    EXPECT_FALSE(NameStartsWith("ProfileX.hots", kProfileSectionPrefix));
    EXPECT_FALSE(NameStartsWith("App.hots", kProfileSectionPrefix));
    EXPECT_FALSE(NameStartsWith("Profil", kProfileSectionPrefix))
        << "a name shorter than the prefix cannot start with it";
}

TEST(WebUiIniNames, AKnownNameIsFoundThroughTheSameComparison) {
    const std::vector<std::string> known{"global", "hots", "Fresh"};
    EXPECT_TRUE(ContainsName(known, " HOTS "));
    EXPECT_TRUE(ContainsName(known, "fresh"));
    EXPECT_FALSE(ContainsName(known, "Fresh 2"));
    EXPECT_FALSE(ContainsName({}, "fresh"));
}

TEST(WebUiIniNames, ANameAKeyLineCanHoldHasNoBreakEqualsOrBracket) {
    EXPECT_TRUE(IsWritableName("Profile.Fresh"));
    EXPECT_TRUE(IsWritableName("Video.encoder"));
    EXPECT_TRUE(IsWritableName("Caf\xC3\xA9")) << "a multi-byte name is a name";
    EXPECT_FALSE(IsWritableName(""));
    EXPECT_FALSE(IsWritableName(";a name starting a comment"));
    EXPECT_FALSE(IsWritableName("[a name starting a section"));
    EXPECT_FALSE(IsWritableName("a=b")) << "the first '=' splits a key line";
    EXPECT_FALSE(IsWritableName("a[b"));
    EXPECT_FALSE(IsWritableName("a]b")) << "a ']' ends a section header early";
    EXPECT_FALSE(IsWritableName("a\r\nb"));
    EXPECT_FALSE(IsWritableName(std::string("a\0b", 3)));
}

TEST(WebUiIniNames, AValueIsOneLineOfText) {
    EXPECT_TRUE(IsWritableValue(""));
    EXPECT_TRUE(IsWritableValue("60"));
    EXPECT_TRUE(IsWritableValue("key=value")) << "'=' is only special in a name";
    EXPECT_TRUE(IsWritableValue("C:\\Games\\game.exe -novid"));
    EXPECT_FALSE(IsWritableValue("a\nb"));
    EXPECT_FALSE(IsWritableValue("a\rb"));
    EXPECT_FALSE(IsWritableValue(std::string("a\0b", 3)));
}

TEST(WebUiIniNames, AProfileOwnsTheSectionItsNameSuffixes) {
    EXPECT_EQ(ProfileSectionName("Fresh"), "Profile.Fresh");
    EXPECT_EQ(ProfileSectionName(""), "Profile.");
    EXPECT_EQ(std::string(kProfileSectionPrefix), "Profile.");
    // The bound is the settings API's name bound minus the prefix: the header itself is the name an edit writes.
    EXPECT_EQ(kMaxProfileNameBytes, 248u);
}

TEST(WebUiIniNames, AProfileNameKeepsOnlyTheCharactersASectionCanHold) {
    EXPECT_EQ(ProfileNameFromText("Fresh"), "Fresh");
    EXPECT_EQ(ProfileNameFromText("Tom Clancy's Rainbow Six: Siege"), "Tom Clancy's Rainbow Six: Siege")
        << "punctuation a section header can hold stays";
    EXPECT_EQ(ProfileNameFromText("[60] FPS; demo"), "60 FPS demo")
        << "the brackets and the ';' go, and the blanks they leave collapse";
    EXPECT_EQ(ProfileNameFromText(";hidden"), "hidden") << "a ';' anywhere goes, so where it lands cannot matter";
    EXPECT_EQ(ProfileNameFromText("a=b"), "ab");
    EXPECT_EQ(ProfileNameFromText("Caf\xC3\xA9"), "Caf\xC3\xA9") << "a multi-byte sequence is kept byte for byte";
    EXPECT_EQ(ProfileNameFromText("Tab\there"), "Tab here") << "a tab splits words like a blank does";
}

TEST(WebUiIniNames, AProfileNameCollapsesItsBlanksAndDropsTheOnesTheEndsHave) {
    EXPECT_EQ(ProfileNameFromText("  Half \t\t Life  "), "Half Life");
    EXPECT_EQ(ProfileNameFromText("Half Life"), "Half Life") << "one blank stays one blank";
    EXPECT_EQ(ProfileNameFromText("  Fresh"), "Fresh");
    EXPECT_EQ(ProfileNameFromText("Fresh  "), "Fresh");
}

TEST(WebUiIniNames, AProfileNameIsCutToTheBoundWithoutEndingHalfACharacter) {
    const std::string longAscii(400, 'a');
    EXPECT_EQ(ProfileNameFromText(longAscii), std::string(kMaxProfileNameBytes, 'a'));

    // A two-byte sequence straddling the bound: the cut steps back to the lead byte instead of keeping a lone 0xC3.
    const std::string straddling = std::string(kMaxProfileNameBytes - 1, 'a') + "\xC3\xA4";
    const std::string cutSequence = ProfileNameFromText(straddling);
    EXPECT_EQ(cutSequence.size(), kMaxProfileNameBytes - 1);
    EXPECT_EQ(cutSequence.back(), 'a') << "half a UTF-8 sequence is not a name";

    // A blank at the bound: the cut never leaves it at the end of the name.
    const std::string blankAtCut = std::string(kMaxProfileNameBytes - 1, 'a') + " bb";
    const std::string cutBlank = ProfileNameFromText(blankAtCut);
    EXPECT_EQ(cutBlank.size(), kMaxProfileNameBytes - 1);
    EXPECT_EQ(cutBlank.back(), 'a');
}

TEST(WebUiIniNames, AProfileNameThatKeepsNothingFallsBack) {
    EXPECT_EQ(ProfileNameFromText(""), std::string(kFallbackProfileName));
    EXPECT_EQ(ProfileNameFromText("   \t "), std::string(kFallbackProfileName));
    EXPECT_EQ(ProfileNameFromText("[]="), std::string(kFallbackProfileName)) << "nothing a name can hold was left";
    EXPECT_EQ(std::string(kFallbackProfileName), "Profile");
}

TEST(WebUiIniNames, ANewProfileTakesTheFirstFreeNumber) {
    EXPECT_EQ(UniqueProfileName("Fresh", {}), "Fresh");
    EXPECT_EQ(UniqueProfileName("Fresh", {"hots"}), "Fresh");
    EXPECT_EQ(UniqueProfileName("Fresh", {"Fresh"}), "Fresh 2");
    EXPECT_EQ(UniqueProfileName("Fresh", {"Fresh", "Fresh 2"}), "Fresh 3");
    EXPECT_EQ(UniqueProfileName("Fresh", {" Fresh ", "FRESH 2"}), "Fresh 3")
        << "the numbers already taken are the ones a lookup would find";
    EXPECT_EQ(UniqueProfileName("Fresh", {"Fresh", "Fresh 2", "Fresh 3"}), "Fresh 4");
}

TEST(WebUiIniNames, ANewProfileNameIsMadeOfWhatTheCallerHandedOver) {
    EXPECT_EQ(UniqueProfileName("  New \t\t Game  ", {}), "New Game");
    EXPECT_EQ(UniqueProfileName("[x] New Game", {"new game"}), "x New Game")
        << "the base is the module's own rule, so a candidate is a name a section can hold";
    EXPECT_EQ(UniqueProfileName(" ", {}), std::string(kFallbackProfileName));
}

TEST(WebUiIniNames, ANumberedProfileNameKeepsTheBoundAndTheSearchEnds) {
    // The base is at the bound: the number shortens it, so the candidate still fits the bound a section header has.
    const std::string atBound(kMaxProfileNameBytes, 'a');
    const std::string numbered = UniqueProfileName(atBound, {atBound});
    EXPECT_EQ(numbered.size(), kMaxProfileNameBytes);
    EXPECT_EQ(numbered.substr(numbered.size() - 2), " 2");
    EXPECT_EQ(numbered.find_first_not_of('a'), kMaxProfileNameBytes - 2) << "only the number follows the base";

    // Every number the list could hold is taken: at most `existing.size()` candidates can be, so the next one is free.
    std::vector<std::string> taken{"P"};
    for (size_t number = 2; number <= 10; ++number)
        taken.push_back("P " + std::to_string(number));
    EXPECT_EQ(UniqueProfileName("P", taken), "P 11");
}

// A numbered source's member keeps its number in the section; every other address splits at its first dot, and a
// family name followed by anything but "<digits>." is an ordinary section.
TEST(WebUiIniNames, ANumberedSourceKeepsItsMemberInTheSection) {
    struct Row {
        const char* address;
        const char* section;
        const char* key;
    };
    const Row rows[] = {
        {"SystemAudio.3.track", "SystemAudio.3", "track"},
        {"systemaudio.12.device", "systemaudio.12", "device"},
        {"Microphone.1.enabled", "Microphone.1", "enabled"},
        {"Audio.2.track", "Audio.2", "track"},
        {"AppAudio.7.process", "AppAudio.7", "process"},
        {"SystemAudio.track", "SystemAudio", "track"},
        {"Audio.bitrate", "Audio", "bitrate"},
        {"Video.fps", "Video", "fps"},
        {"SystemAudio.3x.track", "SystemAudio", "3x.track"},
        {"Overlay.2.track", "Overlay", "2.track"},
    };
    for (const Row& row : rows) {
        std::string section;
        std::string key;
        ASSERT_TRUE(SplitSettingAddress(row.address, section, key)) << row.address;
        EXPECT_EQ(section, row.section) << row.address;
        EXPECT_EQ(key, row.key) << row.address;
    }
    for (const char* refused : {"", "Video", ".fps", "Video.", "SystemAudio.3.", "SystemAudio."}) {
        std::string section;
        std::string key;
        EXPECT_FALSE(SplitSettingAddress(refused, section, key)) << refused;
    }
}

}  // namespace

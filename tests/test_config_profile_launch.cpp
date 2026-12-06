// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The `launch=` line of a [Profile.<name>] section: the command a page starts that game with.
//
// The line states a property of the profile itself, like its selector, and not an override of a global setting: the
// loader reads it from that one section, inherits it from nothing, and the schema declares it in the [Profile.*]
// family without the `profile` flag, which is why the snapshot reports it as the profile's own text rather than as an
// override. Nothing in this suite starts a process; these tests hold the loader to the text the file spells.
#include "test_config_shared.h"

#include <cstdint>
#include <string>

#include "common/config/config_schema.h"

namespace {

// config.ini as an editor's "Unicode" encoding saves it: a little-endian UTF-16 BOM, then two bytes per character.
// kernel32's profile API detects that BOM and reads the file as Unicode, which is why the keys the loader reads through
// it keep their values; a reader of the file's own bytes has to detect the same one.
std::string Utf16LeConfig(const std::string& text) {
    std::string bytes = "\xff\xfe";
    bytes.reserve(2 + text.size() * 2);
    for (const char character : text) {
        bytes.push_back(character);
        bytes.push_back('\0');
    }
    return bytes;
}

}  // namespace

// The command the profile names survives as one command line: the executable, its arguments and whatever quoting the
// line needs. The selector it belongs to is untouched by it.
TEST_F(ConfigTest, LaunchReadsTheCommandTheProfileNames) {
    WriteConfig("[Profile.Game]\n"
                "process=game.exe\n"
                "launch=C:\\Games\\Game\\game.exe -novid -dx11\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "C:\\Games\\Game\\game.exe -novid -dx11");
    EXPECT_EQ(config.applicationProfiles[0].target.pattern, "game.exe");
}

// The legacy [App.<name>] spelling is a profile too, and reads the same line, so an existing file keeps working when
// its profile section is renamed.
TEST_F(ConfigTest, LaunchIsReadForTheLegacyAppSectionToo) {
    WriteConfig("[App.Legacy]\n"
                "process=legacy.exe\n"
                "launch=C:\\Legacy\\legacy.exe\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "C:\\Legacy\\legacy.exe");
}

// A profile that names no command starts nothing, and "names none" covers every spelling a file can use: no line at
// all, an empty value, a value of blanks, and a value of one empty quote pair. None of them is an error, because a
// profile without a command is the ordinary case.
TEST_F(ConfigTest, AnAbsentOrEmptyLaunchNamesNoCommand) {
    WriteConfig("[Profile.Game]\nprocess=game.exe\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_TRUE(config.applicationProfiles[0].launchCommand.empty()) << "no line is no command";

    WriteConfig("[Profile.Game]\nprocess=game.exe\nlaunch=\n");
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_TRUE(config.applicationProfiles[0].launchCommand.empty()) << "an empty value is no command";

    WriteConfig("[Profile.Game]\nprocess=game.exe\nlaunch=   \n");
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_TRUE(config.applicationProfiles[0].launchCommand.empty()) << "blanks are no command either";

    // The pair is the spelling a settings writer uses for a string it cleared, and it is the only one the verbatim read
    // would otherwise get wrong: keeping the two characters would hand a launch a command that ParseLaunchCommand
    // refuses with ERROR_INVALID_PARAMETER, where the file says "no command". Reverting the empty-pair step in
    // LookupValueWide (common/config/config_ini_reader.cpp) makes these two assertions read `""` instead of empty.
    WriteConfig("[Profile.Game]\nprocess=game.exe\nlaunch=\"\"\n");
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_TRUE(config.applicationProfiles[0].launchCommand.empty()) << "an empty quote pair is no command";

    WriteConfig("[Profile.Game]\nprocess=game.exe\nlaunch=''\n");
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_TRUE(config.applicationProfiles[0].launchCommand.empty()) << "the single-quote pair is the same spelling";
}

// The line belongs to the profile that writes it: a second profile of the same file never inherits the first one's
// command, because there is no global launch command to inherit from.
TEST_F(ConfigTest, LaunchIsNeverInheritedByAnotherProfile) {
    WriteConfig("[Profile.WithCommand]\n"
                "process=one.exe\n"
                "launch=C:\\Games\\one.exe\n"
                "[Profile.Without]\n"
                "process=two.exe\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 2u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "C:\\Games\\one.exe");
    EXPECT_TRUE(config.applicationProfiles[1].launchCommand.empty());
}

// Quotes are the one place this key's read differs from every other key's, and the difference is what makes a command
// a command. The ordinary value read removes a pair of quotes that encloses the whole value, and it tests only the
// value's first and last character: `"C:\Games\game.exe"` loses its pair, `"C:\Games\game.exe" -novid` keeps one by
// accident of its last character, and stripping the first leaves the path joined to its arguments. A launch line is
// therefore read verbatim: the text the file spells, whichever of the two shapes it has.
TEST_F(ConfigTest, LaunchKeepsItsQuotesWhereEveryOtherKeyLosesThem) {
    WriteConfig("[Profile.Game]\n"
                "process=game.exe\n"
                "window_title=\"My Game\"\n"
                "launch=\"C:\\Program Files\\Game\\game.exe\" --fullscreen --profile=\"Player One\"\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand,
              "\"C:\\Program Files\\Game\\game.exe\" --fullscreen --profile=\"Player One\"");
    EXPECT_EQ(config.applicationProfiles[0].target.windowName, "My Game")
        << "the window title of the same section loses the pair, as every other value does";
}

// The second shape is the one where stripping does damage: a command that is exactly one quoted path. The pair is the
// command's own, so it stays - reading it away would leave the path's spaces with nothing that makes it one argument.
TEST_F(ConfigTest, ALaunchLineOfOneQuotedRunKeepsThePair) {
    WriteConfig("[Profile.Game]\n"
                "process=game.exe\n"
                "launch=\"C:\\Program Files\\Game\\game.exe\"\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "\"C:\\Program Files\\Game\\game.exe\"");
}

// A command that needs no quoting is its own text, with nothing added and nothing taken away.
TEST_F(ConfigTest, ALaunchLineWithoutQuotesIsItsOwnText) {
    WriteConfig("[Profile.Game]\n"
                "process=game.exe\n"
                "launch=C:\\Games\\Game\\game.exe --fullscreen\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u);
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "C:\\Games\\Game\\game.exe --fullscreen");
}

// A config.ini saved as UTF-16 is still one the loader reads: kernel32's profile API detects the BOM, so the keys it
// answers keep their values, and the verbatim read has to detect the same BOM instead of decoding the code units as
// ANSI bytes - a BOM followed by a NUL behind every character hides the header, and the launch line would silently read
// "" while the rest of the section loaded. The selector here is `window_title`, which the ordinary read answers; the
// process selector has its own UTF-8 read (ReadValueUtf8) with a document path of its own.
TEST_F(ConfigTest, AUtf16ConfigKeepsTheLaunchCommandItsSectionHolds) {
    WriteConfig(Utf16LeConfig("[Profile.Game]\r\n"
                              "window_title=My Game\r\n"
                              "launch=\"C:\\Program Files\\Game\\game.exe\" -novid\r\n"));
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    ASSERT_EQ(config.applicationProfiles.size(), 1u) << "the profile API that enumerates sections detects the BOM";
    EXPECT_EQ(config.applicationProfiles[0].target.windowName, "My Game") << "so does the ordinary read";
    EXPECT_EQ(config.applicationProfiles[0].launchCommand, "\"C:\\Program Files\\Game\\game.exe\" -novid")
        << "the verbatim read detects the same BOM instead of reading the code units as active-code-page text";
}

// The key is the profile's own, so it is declared in the [Profile.*] family and carries no `profile` flag: a settings
// page offers it on the profile's row, never as an override of a global setting a profile could inherit.
TEST_F(ConfigTest, LaunchIsDeclaredAsAProfileOnlyKey) {
    EXPECT_TRUE(ce::config::IsSchemaSectionPattern("Profile.Game"));
    const ce::config::SchemaEntry* entry = ce::config::FindSchemaEntry("Profile.*", "launch");
    ASSERT_NE(entry, nullptr) << "a key the loader reads has to be in the schema";
    ASSERT_NE(entry->key, nullptr);
    EXPECT_STREQ(entry->key, "launch");
    const uint32_t flags = entry->flags;
    EXPECT_EQ(flags & ce::config::kProfileOverridable, 0u) << "it overrides no global setting";
    ASSERT_NE(entry->default_text, nullptr);
    EXPECT_STREQ(entry->default_text, "") << "an absent line names no command";
    EXPECT_EQ(ce::config::FindSchemaEntry("General", "launch"), nullptr) << "no global section carries it";
}

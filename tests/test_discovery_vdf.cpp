// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the Steam VDF reader (frontend/agent/discovery_vdf.h). The suite pins what the two documents Steam writes
// turn into, both sides of every cap this unit owns (the byte cap, the decoded-string cap and the nesting depth), the
// escaping rule, and the refusal of a document that does not close. The fixtures are the real files' shapes, so the
// golden assertions are values a library list and an app manifest actually carry.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_vdf.h"
#include "manifest_fixture.h"

namespace agent = ce::frontend::agent;

namespace {

std::string Load(const std::string& name) {
    std::string bytes = ce::test_manifest::LoadFixture(name);
    EXPECT_FALSE(bytes.empty()) << "missing fixture " << ce::test_manifest::FixturePath(name);
    return bytes;
}

// An app manifest whose app fields are correct and whose nesting is `filler_depth` bodies deeper than the root body.
std::string AppStateWithNestedFiller(size_t filler_depth) {
    std::string text = "\"AppState\"\n{\n"
                       "\t\"appid\"\t\t\"730\"\n"
                       "\t\"name\"\t\t\"Counter-Strike\"\n"
                       "\t\"installdir\"\t\t\"Counter-Strike Global Offensive\"\n";
    for (size_t index = 0; index < filler_depth; ++index) {
        text += "\t\"filler\"\n\t{\n";
    }
    for (size_t index = 0; index < filler_depth; ++index) {
        text += "\t}\n";
    }
    text += "}\n";
    return text;
}

// A quoted value of `length` bytes inside an otherwise usable app manifest.
std::string AppStateWithNameOfLength(size_t length) {
    return "\"AppState\"\n{\n\t\"appid\"\t\t\"730\"\n\t\"name\"\t\t\"" + std::string(length, 'a') + "\"\n}\n";
}

TEST(DiscoveryVdf, ReadsEveryLibraryPathInDocumentOrder) {
    const std::string bytes = Load("steam_libraryfolders.vdf");
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(bytes);
    ASSERT_TRUE(steam.ok()) << agent::ManifestStatusName(steam.outcome.status) << " at " << steam.outcome.offset;
    EXPECT_EQ(steam.kind, agent::SteamManifestKind::LibraryFolders);
    const std::vector<std::string> expected{
        "C:\\Program Files (x86)\\Steam",
        "D:\\SteamLibrary",
        "E:\\Steam Library",
    };
    EXPECT_EQ(steam.library_paths, expected);
    EXPECT_TRUE(steam.apps.empty());
}

TEST(DiscoveryVdf, ReadsTheAppFieldsAnAppManifestCarries) {
    const std::string bytes = Load("steam_appmanifest_228980.acf");
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(bytes);
    ASSERT_TRUE(steam.ok()) << agent::ManifestStatusName(steam.outcome.status) << " at " << steam.outcome.offset;
    EXPECT_EQ(steam.kind, agent::SteamManifestKind::AppManifest);
    ASSERT_EQ(steam.apps.size(), 1u);
    EXPECT_EQ(steam.apps[0].app_id, 228980u);
    EXPECT_EQ(steam.apps[0].name, "Steamworks Common Redistributables");
    EXPECT_EQ(steam.apps[0].install_dir, "Steamworks Shared");
    EXPECT_TRUE(steam.library_paths.empty());
}

TEST(DiscoveryVdf, RefusesADocumentWithAnUnbalancedBrace) {
    // The hostile case of this format: two bodies that are opened and never closed. The reader must not treat the
    // truncated tree as a usable library list.
    const std::string bytes = Load("steam_unbalanced_brace.vdf");
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(bytes);
    EXPECT_FALSE(steam.ok());
    EXPECT_EQ(steam.outcome.status, agent::ManifestStatus::Malformed);
    EXPECT_EQ(steam.kind, agent::SteamManifestKind::None);
    EXPECT_LE(steam.outcome.offset, bytes.size());
    EXPECT_TRUE(steam.library_paths.empty());
    EXPECT_TRUE(steam.apps.empty());
}

TEST(DiscoveryVdf, AcceptsSixteenNestedBodiesAndRefusesSeventeen) {
    // The root body is level one, so fifteen fillers are exactly the cap.
    const std::string at_cap = AppStateWithNestedFiller(15);
    const agent::SteamDiscovery accepted = agent::DiscoverSteamVdf(at_cap);
    ASSERT_TRUE(accepted.ok()) << agent::ManifestStatusName(accepted.outcome.status);
    ASSERT_EQ(accepted.apps.size(), 1u);
    EXPECT_EQ(accepted.apps[0].app_id, 730u);

    const std::string over_cap = AppStateWithNestedFiller(16);
    const agent::SteamDiscovery refused = agent::DiscoverSteamVdf(over_cap);
    EXPECT_EQ(refused.outcome.status, agent::ManifestStatus::LimitExceeded);
    EXPECT_LE(refused.outcome.offset, over_cap.size());
}

TEST(DiscoveryVdf, CapsADecodedValueAtTheStringLimit) {
    const std::string at_cap = AppStateWithNameOfLength(agent::kMaxManifestStringBytes);
    EXPECT_TRUE(agent::DiscoverSteamVdf(at_cap).ok());
    const std::string over_cap = AppStateWithNameOfLength(agent::kMaxManifestStringBytes + 1);
    EXPECT_EQ(agent::DiscoverSteamVdf(over_cap).outcome.status, agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryVdf, DecodesTheValveEscapes) {
    // A name with a quote, a newline and a backslash: the three ways a value can need escaping in this format.
    const std::string document = "\"AppState\"\n{\n\t\"appid\"\t\t\"440\"\n"
                                 "\t\"name\"\t\t\"A \\\"quoted\\\" \\\\ name\\nsecond\"\n}\n";
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(document);
    ASSERT_TRUE(steam.ok()) << agent::ManifestStatusName(steam.outcome.status) << " at " << steam.outcome.offset;
    ASSERT_EQ(steam.apps.size(), 1u);
    EXPECT_EQ(steam.apps[0].name, "A \"quoted\" \\ name\nsecond");
}

TEST(DiscoveryVdf, RefusesAnAppManifestWithoutAUsableId) {
    // Without the id the manifest cannot be placed in a library, so it is not an app manifest for this agent.
    const std::string bytes = "\"AppState\"\n{\n\t\"name\"\t\t\"No Id\"\n\t\"installdir\"\t\t\"NoId\"\n}\n";
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(bytes);
    EXPECT_EQ(steam.outcome.status, agent::ManifestStatus::NotThisManifest);
    EXPECT_EQ(steam.kind, agent::SteamManifestKind::None);
}

TEST(DiscoveryVdf, RefusesZeroAndNonNumericAppIds) {
    const std::string zero = "\"AppState\"\n{\n\t\"appid\"\t\t\"0\"\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(zero).outcome.status, agent::ManifestStatus::NotThisManifest);
    const std::string text = "\"AppState\"\n{\n\t\"appid\"\t\t\"730a\"\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(text).outcome.status, agent::ManifestStatus::NotThisManifest);
    const std::string too_large = "\"AppState\"\n{\n\t\"appid\"\t\t\"4294967296\"\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(too_large).outcome.status, agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryVdf, KeepsTheFirstOfARepeatedKey) {
    // KeyValues states no uniqueness rule, so a repeated key is kept and the lookups take the first in document order
    // rather than the reader refusing the document (discovery_vdf.cpp states the reason). Pinned here so that changing
    // the policy has to change a test.
    const std::string document = "\"AppState\"\n{\n"
                                 "\t\"appid\"\t\t\"730\"\n"
                                 "\t\"name\"\t\t\"Counter-Strike\"\n"
                                 "\t\"name\"\t\t\"Something Else\"\n"
                                 "}\n";
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(document);
    ASSERT_TRUE(steam.ok()) << agent::ManifestStatusName(steam.outcome.status) << " at " << steam.outcome.offset;
    ASSERT_EQ(steam.apps.size(), 1u);
    EXPECT_EQ(steam.apps[0].name, "Counter-Strike");

    // A repeated root resolves the same way, and the second body is still parsed: only the lookup prefers the first.
    const std::string roots = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"D:\\\\First\"\n\t}\n}\n"
                              "\"libraryfolders\"\n{\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"E:\\\\Second\"\n\t}\n}\n";
    const agent::SteamDiscovery first_root = agent::DiscoverSteamVdf(roots);
    ASSERT_TRUE(first_root.ok()) << agent::ManifestStatusName(first_root.outcome.status);
    ASSERT_EQ(first_root.library_paths.size(), 1u);
    EXPECT_EQ(first_root.library_paths[0], "D:\\First");
}

TEST(DiscoveryVdf, RefusesAnUnknownRoot) {
    const std::string bytes = "\"SomethingElse\"\n{\n\t\"path\"\t\t\"C:\\\\Games\"\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(bytes).outcome.status, agent::ManifestStatus::NotThisManifest);
    // A recognised root without a body is not a document Steam wrote either.
    const std::string scalar_root = "\"libraryfolders\"\t\t\"C:\\\\Games\"\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(scalar_root).outcome.status, agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryVdf, RefusesTheFormatItDoesNotAccept) {
    // Unquoted tokens (the conditionals and includes of the wider KeyValues language) are refused, not guessed at.
    const std::string unquoted = "\"AppState\"\n{\n\tappid\t\t730\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(unquoted).outcome.status, agent::ManifestStatus::Malformed);
    // A brace with nothing to close it.
    const std::string stray_brace = "\"AppState\"\n{\n\t\"appid\"\t\t\"730\"\n}\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(stray_brace).outcome.status, agent::ManifestStatus::Malformed);
    // A document that is nothing but comments and blank lines parses to no root at all.
    const std::string comment_only = "// nothing but a comment\n\t// and a second, indented one\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(comment_only).outcome.status, agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryVdf, RefusesEmptyOversizedAndNonUtf8Input) {
    EXPECT_EQ(agent::DiscoverSteamVdf(std::string_view{}).outcome.status, agent::ManifestStatus::EmptyInput);
    const std::string oversized(agent::kMaxManifestBytes + 1, ' ');
    EXPECT_EQ(agent::DiscoverSteamVdf(oversized).outcome.status, agent::ManifestStatus::TooLarge);
    // A library path in a legacy code page is refused rather than converted, because the agent passes UTF-8 on.
    const std::string invalid_utf8 = std::string("\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"D:\\") +
                                    std::string(1, static_cast<char>(0xFC)) + "ber\"\n\t}\n}\n";
    EXPECT_EQ(agent::DiscoverSteamVdf(invalid_utf8).outcome.status, agent::ManifestStatus::NotUtf8);
}

TEST(DiscoveryVdf, KeepsANonAsciiLibraryPathAsUtf8) {
    // Steam writes the path in UTF-8, so a library below a non-ASCII directory has to survive as it was written.
    const std::string document = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n"
                                 "\t\t\"path\"\t\t\"F:\\\\Spiele\\\\B\xC3\xBC" "cherei\"\n\t}\n}\n";
    const agent::SteamDiscovery steam = agent::DiscoverSteamVdf(document);
    ASSERT_TRUE(steam.ok()) << agent::ManifestStatusName(steam.outcome.status) << " at " << steam.outcome.offset;
    ASSERT_EQ(steam.library_paths.size(), 1u);
    EXPECT_EQ(steam.library_paths[0], "F:\\Spiele\\B\xC3\xBC" "cherei");
}

}  // namespace

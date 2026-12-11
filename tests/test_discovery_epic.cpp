// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the Epic .item reader (frontend/agent/discovery_epic.h). The suite pins the three fields discovery needs,
// the name fallback, and the mapping of every rejection the shared JSON reader can report, including both bounds this
// unit is responsible for: the byte cap and the document depth.

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

#include "frontend/agent/discovery_epic.h"
#include "manifest_fixture.h"

namespace agent = ce::frontend::agent;

namespace {

std::string Load(const std::string& name) {
    std::string bytes = ce::test_manifest::LoadFixture(name);
    EXPECT_FALSE(bytes.empty()) << "missing fixture " << ce::test_manifest::FixturePath(name);
    return bytes;
}

// `depth` nested arrays inside an object that otherwise carries nothing.
std::string ItemWithNestedArrays(size_t depth) {
    return "{\"Nested\": " + std::string(depth, '[') + std::string(depth, ']') + "}";
}

TEST(DiscoveryEpic, ReadsTheNameLocationAndExecutable) {
    const std::string bytes = Load("epic_fortnite.item");
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    ASSERT_TRUE(epic.ok()) << agent::ManifestStatusName(epic.outcome.status) << " at " << epic.outcome.offset;
    EXPECT_EQ(epic.display_name, "Fortnite");
    EXPECT_EQ(epic.install_location, "C:\\Program Files\\Epic Games\\Fortnite");
    EXPECT_EQ(epic.launch_executable, "FortniteGame\\Binaries\\Win64\\FortniteLauncher.exe");
}

TEST(DiscoveryEpic, FallsBackToTheAppNameWhenThereIsNoDisplayName) {
    const std::string bytes = "{\"AppName\": \"UnrealEngine\", \"InstallLocation\": \"D:\\\\Epic\\\\UE\"}";
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    ASSERT_TRUE(epic.ok()) << agent::ManifestStatusName(epic.outcome.status);
    EXPECT_EQ(epic.display_name, "UnrealEngine");
    EXPECT_EQ(epic.install_location, "D:\\Epic\\UE");
    EXPECT_TRUE(epic.launch_executable.empty());
}

TEST(DiscoveryEpic, RefusesAJsonDocumentOverTheDepthLimit) {
    // The hostile case of this format: a store manifest nested deeper than any launcher writes one. The reader must
    // refuse it instead of building the tree.
    const std::string bytes = Load("epic_too_deep.item");
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    EXPECT_FALSE(epic.ok());
    EXPECT_EQ(epic.outcome.status, agent::ManifestStatus::LimitExceeded);
    EXPECT_LE(epic.outcome.offset, bytes.size());
    EXPECT_TRUE(epic.display_name.empty());
    EXPECT_TRUE(epic.install_location.empty());
}

TEST(DiscoveryEpic, AcceptsTheDepthLimitAndRefusesOneLevelMore) {
    // The document object is level one, so fifteen nested arrays sit exactly at the cap.
    const std::string at_cap = ItemWithNestedArrays(agent::kMaxManifestDepth - 1);
    EXPECT_EQ(agent::DiscoverEpicItem(at_cap).outcome.status, agent::ManifestStatus::NotThisManifest);
    const std::string over_cap = ItemWithNestedArrays(agent::kMaxManifestDepth);
    EXPECT_EQ(agent::DiscoverEpicItem(over_cap).outcome.status, agent::ManifestStatus::LimitExceeded);
}

TEST(DiscoveryEpic, RefusesATruncatedDocument) {
    const std::string bytes = Load("epic_truncated.item");
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    EXPECT_EQ(epic.outcome.status, agent::ManifestStatus::Malformed);
    EXPECT_LE(epic.outcome.offset, bytes.size());
}

TEST(DiscoveryEpic, RefusesADocumentThatIsNotAnObject) {
    EXPECT_EQ(agent::DiscoverEpicItem("[1, 2, 3]").outcome.status, agent::ManifestStatus::NotThisManifest);
    EXPECT_EQ(agent::DiscoverEpicItem("\"Fortnite\"").outcome.status, agent::ManifestStatus::NotThisManifest);
    // A bare object without any of the three fields is not this manifest either.
    EXPECT_EQ(agent::DiscoverEpicItem("{}").outcome.status, agent::ManifestStatus::NotThisManifest);
    EXPECT_EQ(agent::DiscoverEpicItem("{\"FormatVersion\": 0}").outcome.status, agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryEpic, RefusesADocumentWithTrailingGarbage) {
    // Two objects in one file: the reader stops at the first complete value and reports the rest as garbage.
    EXPECT_EQ(agent::DiscoverEpicItem("{\"AppName\": \"A\"} {\"AppName\": \"B\"}").outcome.status,
              agent::ManifestStatus::Malformed);
}

TEST(DiscoveryEpic, RefusesAByteOrderMark) {
    // The shared reader refuses a leading BOM and this unit does not repair it: Epic writes a bare object, and a
    // manifest that differs from what the store writes is refused rather than converted.
    const std::string bytes = "\xEF\xBB\xBF{\"AppName\": \"Bom\"}";
    EXPECT_EQ(agent::DiscoverEpicItem(bytes).outcome.status, agent::ManifestStatus::Malformed);
}

TEST(DiscoveryEpic, RefusesEmptyOversizedAndNonUtf8Input) {
    EXPECT_EQ(agent::DiscoverEpicItem(std::string_view{}).outcome.status, agent::ManifestStatus::EmptyInput);
    const std::string oversized(agent::kMaxManifestBytes + 1, ' ');
    EXPECT_EQ(agent::DiscoverEpicItem(oversized).outcome.status, agent::ManifestStatus::TooLarge);
    // A name in a legacy code page is refused rather than converted, because the agent passes UTF-8 on.
    const std::string invalid_utf8 = std::string("{\"AppName\": \"Gr") +
                                     std::string(1, static_cast<char>(0xFC)) + "n\"}";
    EXPECT_EQ(agent::DiscoverEpicItem(invalid_utf8).outcome.status, agent::ManifestStatus::NotUtf8);
}

TEST(DiscoveryEpic, KeepsAnEscapedNonAsciiNameAsUtf8) {
    // A name written as a JSON escape has to reach the agent as the UTF-8 it denotes.
    const std::string bytes = "{\"AppName\": \"Pok\\u00e9mon\", \"InstallLocation\": \"D:\\\\Epic\\\\Pokemon\"}";
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    ASSERT_TRUE(epic.ok()) << agent::ManifestStatusName(epic.outcome.status) << " at " << epic.outcome.offset;
    EXPECT_EQ(epic.display_name, "Pok\xC3\xA9" "mon");
}

TEST(DiscoveryEpic, IgnoresAFieldThatIsNotAString) {
    // A renamed or retyped field must not turn into a refusal of a manifest whose other fields are usable.
    const std::string bytes = "{\"DisplayName\": 7, \"AppName\": \"Retyped\", "
                              "\"InstallLocation\": \"D:\\\\Epic\\\\R\"}";
    const agent::EpicDiscovery epic = agent::DiscoverEpicItem(bytes);
    ASSERT_TRUE(epic.ok()) << agent::ManifestStatusName(epic.outcome.status);
    EXPECT_EQ(epic.display_name, "Retyped");
    EXPECT_EQ(epic.install_location, "D:\\Epic\\R");
}

TEST(DiscoveryEpicJournal, TheNewestLineOfAnInstallHolds) {
    const std::string bytes = R"({"version":1,"entries":6}
{"installationId":"A","complete":true,"dir":"D:\\Old","artifactId":"aa","launchExecutable":"Start.exe"}
{"installationId":"B","complete":true,"dir":"D:\\Removed","artifactId":"bb"}
{"installationId":"A","complete":false,"dir":"D:\\Game","artifactId":"aa","launchExecutable":"Bin/Start.exe"}
{"installationId":"B","deleted":true}
{"installationId":"C","dir":"D:\\Cut)";
    const agent::EpicJournal journal = agent::DiscoverEpicJournal(bytes);
    ASSERT_TRUE(journal.ok()) << agent::ManifestStatusName(journal.outcome.status);
    ASSERT_EQ(journal.installs.size(), 1u) << "a removed install and a line cut off mid-write are no games";
    EXPECT_EQ(journal.installs[0].folder, "D:\\Game");
    EXPECT_EQ(journal.installs[0].launch_executable, "Bin/Start.exe");
    EXPECT_EQ(journal.installs[0].artifact, "aa");
}

TEST(DiscoveryEpicJournal, RefusesWhatIsOverTheCaps) {
    EXPECT_EQ(agent::DiscoverEpicJournal(std::string_view{}).outcome.status, agent::ManifestStatus::EmptyInput);
    EXPECT_EQ(agent::DiscoverEpicJournal(std::string(agent::kMaxManifestBytes + 1, ' ')).outcome.status,
              agent::ManifestStatus::TooLarge);
    EXPECT_EQ(agent::DiscoverEpicJournal(std::string(agent::kMaxEpicJournalLines + 1, '\n')).outcome.status,
              agent::ManifestStatus::LimitExceeded);
}

}  // namespace

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the Battle.net product.db reader (frontend/agent/discovery_battlenet.h). The suite pins the two fields the
// walk reports from a synthetic database and the wire format's refusals: a declared length larger than the buffer (the
// hostile case), a truncated varint, a group, a field number that does not exist, and the plausibility checks that keep
// a random binary from being reported as an installation. The bytes are built here rather than stored because a
// protobuf's meaning is in its structure, and a reader of this test needs to see it.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

#include "frontend/agent/discovery_battlenet.h"
#include "manifest_fixture.h"

namespace agent = ce::frontend::agent;

namespace {

std::string Load(const std::string& name) {
    std::string bytes = ce::test_manifest::LoadFixture(name);
    EXPECT_FALSE(bytes.empty()) << "missing fixture " << ce::test_manifest::FixturePath(name);
    return bytes;
}

std::string Varint(uint64_t value) {
    std::string out;
    while (true) {
        const unsigned char byte = static_cast<unsigned char>(value & 0x7Fu);
        value >>= 7;
        if (value == 0) {
            out.push_back(static_cast<char>(byte));
            return out;
        }
        out.push_back(static_cast<char>(byte | 0x80u));
    }
}

std::string Tag(uint32_t field, uint32_t wire) {
    return Varint((static_cast<uint64_t>(field) << 3) | wire);
}

std::string VarintField(uint32_t field, uint64_t value) {
    return Tag(field, 0) + Varint(value);
}

std::string LengthDelimited(uint32_t field, std::string_view payload) {
    return Tag(field, 2) + Varint(payload.size()) + std::string(payload);
}

// One record as Battle.net writes it: the uid, the product code, and the user settings whose first field is the install
// directory and whose second is the region.
std::string Record(std::string_view uid, std::string_view install_path) {
    return LengthDelimited(1, uid) + LengthDelimited(2, "code") +
           LengthDelimited(3, LengthDelimited(1, install_path) + LengthDelimited(2, "eu") + VarintField(3, 2));
}

std::string Database(std::initializer_list<std::string> records) {
    std::string bytes;
    for (const std::string& record : records) {
        bytes += LengthDelimited(1, record);
    }
    return bytes;
}

TEST(DiscoveryBattleNet, ReadsEveryProductInDocumentOrder) {
    const std::string bytes = Load("battlenet_product.db");
    const agent::BattleNetDiscovery battle_net = agent::DiscoverBattleNetProducts(bytes);
    ASSERT_TRUE(battle_net.ok()) << agent::ManifestStatusName(battle_net.outcome.status)
                                 << " at " << battle_net.outcome.offset;
    // The fixture has the shape of a real file: the updater and the launcher come first, and paths use "/".
    ASSERT_EQ(battle_net.products.size(), 3u);
    EXPECT_EQ(battle_net.products[0].uid, "agent");
    EXPECT_EQ(battle_net.products[1].uid, "battle.net");
    EXPECT_EQ(battle_net.products[1].install_path, "C:/Program Files (x86)/Battle.net");
    EXPECT_EQ(battle_net.products[2].uid, "heroes");
    EXPECT_EQ(battle_net.products[2].install_path, "D:/Games/Heroes of the Storm");
}

TEST(DiscoveryBattleNet, RefusesADeclaredLengthLargerThanTheBuffer) {
    // The hostile case of this format: five bytes ask for two gigabytes. Nothing may be allocated for the declared
    // length and the document must be refused.
    const std::string bytes = Load("battlenet_length_overflow.db");
    const agent::BattleNetDiscovery battle_net = agent::DiscoverBattleNetProducts(bytes);
    EXPECT_FALSE(battle_net.ok());
    EXPECT_EQ(battle_net.outcome.status, agent::ManifestStatus::Malformed);
    EXPECT_LE(battle_net.outcome.offset, bytes.size());
    EXPECT_TRUE(battle_net.products.empty());

    // The same length declared one byte before the end of the buffer.
    const std::string short_buffer = Tag(1, 2) + Varint(2) + "x";
    EXPECT_EQ(agent::DiscoverBattleNetProducts(short_buffer).outcome.status, agent::ManifestStatus::Malformed);
}

TEST(DiscoveryBattleNet, RefusesATruncatedVarint) {
    const std::string bytes = Load("battlenet_truncated_varint.db");
    EXPECT_EQ(agent::DiscoverBattleNetProducts(bytes).outcome.status, agent::ManifestStatus::Malformed);
    // A varint that never ends is refused at its eleventh byte rather than shifted into a different number.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Tag(1, 0) + std::string(10, static_cast<char>(0x80))).outcome.status,
              agent::ManifestStatus::Malformed);
    // And one whose tenth byte carries more than the single remaining bit does not fit a 64-bit value.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Tag(1, 0) + std::string(9, static_cast<char>(0x80)) +
                                               std::string(1, static_cast<char>(0x02)))
                  .outcome.status,
              agent::ManifestStatus::Malformed);
}

TEST(DiscoveryBattleNet, RefusesGroups) {
    // A group is the deprecated nesting of the format; nothing in product.db uses it, so it is refused instead of
    // being skipped as an unknown field.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(std::string(1, static_cast<char>(0x0B))).outcome.status,
              agent::ManifestStatus::Malformed);
    EXPECT_EQ(agent::DiscoverBattleNetProducts(std::string(1, static_cast<char>(0x0C))).outcome.status,
              agent::ManifestStatus::Malformed);
}

TEST(DiscoveryBattleNet, RefusesFieldZeroAndUnknownWireTypes) {
    EXPECT_EQ(agent::DiscoverBattleNetProducts(std::string(1, static_cast<char>(0x00))).outcome.status,
              agent::ManifestStatus::Malformed);
    // Wire type 6 does not exist.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(std::string(1, static_cast<char>(0x0E))).outcome.status,
              agent::ManifestStatus::Malformed);
}

TEST(DiscoveryBattleNet, RefusesAFixedFieldThatRunsPastTheEnd) {
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Tag(1, 5) + "ab").outcome.status, agent::ManifestStatus::Malformed);
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Tag(1, 1) + "abcdefg").outcome.status, agent::ManifestStatus::Malformed);
    // Both fixed widths parse when they are complete, and the walk ignores them.
    const std::string complete = Database({Record("wow", "D:\\Games\\WoW")}) + Tag(9, 5) + "1234" + Tag(10, 1) +
                                 "12345678";
    const agent::BattleNetDiscovery battle_net = agent::DiscoverBattleNetProducts(complete);
    ASSERT_TRUE(battle_net.ok()) << agent::ManifestStatusName(battle_net.outcome.status);
    ASSERT_EQ(battle_net.products.size(), 1u);
    EXPECT_EQ(battle_net.products[0].uid, "wow");
}

TEST(DiscoveryBattleNet, RefusesADocumentWithoutAUsableRecord) {
    // A well-formed message that carries no record at all.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(VarintField(3, 7)).outcome.status,
              agent::ManifestStatus::NotThisManifest);
    // A record without the install directory.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Database({LengthDelimited(1, "wow")})).outcome.status,
              agent::ManifestStatus::NotThisManifest);
    // A record whose install directory is not a path the store could have written.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Database({Record("wow", "not a path")})).outcome.status,
              agent::ManifestStatus::NotThisManifest);
    // A UNC path is an install directory this walk does not report, because the plausibility check asks for a drive.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Database({Record("wow", "\\\\server\\share\\WoW")})).outcome.status,
              agent::ManifestStatus::NotThisManifest);
    // A product token with a space in it is not a token the store writes.
    EXPECT_EQ(agent::DiscoverBattleNetProducts(Database({Record("two words", "D:\\Games\\X")})).outcome.status,
              agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryBattleNet, SkipsUnusableRecordsAndKeepsTheRest) {
    const std::string bytes = Database({
        LengthDelimited(1, "heroes"),  // no install directory
        Record("d3", "D:\\Games\\Diablo III"),
    });
    const agent::BattleNetDiscovery battle_net = agent::DiscoverBattleNetProducts(bytes);
    ASSERT_TRUE(battle_net.ok()) << agent::ManifestStatusName(battle_net.outcome.status);
    ASSERT_EQ(battle_net.products.size(), 1u);
    EXPECT_EQ(battle_net.products[0].uid, "d3");
}

TEST(DiscoveryBattleNet, KeepsANonAsciiInstallPathAsUtf8) {
    const std::string bytes = Database({Record("wow", "D:\\Spiele\\B\xC3\xBC" "cherei\\WoW")});
    const agent::BattleNetDiscovery battle_net = agent::DiscoverBattleNetProducts(bytes);
    ASSERT_TRUE(battle_net.ok()) << agent::ManifestStatusName(battle_net.outcome.status);
    ASSERT_EQ(battle_net.products.size(), 1u);
    EXPECT_EQ(battle_net.products[0].install_path, "D:\\Spiele\\B\xC3\xBC" "cherei\\WoW");
}

TEST(DiscoveryBattleNet, RefusesAnInstallPathThatIsNotUtf8) {
    // The container is binary, so the UTF-8 rule applies to the strings the walk extracts.
    const std::string path = std::string("D:\\Spiele\\") + std::string(1, static_cast<char>(0xFC)) + "berei";
    const std::string bytes = Database({Record("wow", path)});
    EXPECT_EQ(agent::DiscoverBattleNetProducts(bytes).outcome.status, agent::ManifestStatus::NotThisManifest);
}

TEST(DiscoveryBattleNet, RefusesEmptyAndOversizedInput) {
    EXPECT_EQ(agent::DiscoverBattleNetProducts(std::string_view{}).outcome.status, agent::ManifestStatus::EmptyInput);
    const std::string oversized(agent::kMaxManifestBytes + 1, '\0');
    EXPECT_EQ(agent::DiscoverBattleNetProducts(oversized).outcome.status, agent::ManifestStatus::TooLarge);
}

}  // namespace

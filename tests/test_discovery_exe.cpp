// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the executable ranking (frontend/agent/discovery_exe.h). Every rule the plan states has a test of its own
// and one that proves it does not outrank a rule before it: the manifest's own name first, then Unreal's shipping
// shape, then the largest file that carries a PE signature. The bound tests are the
// other half: three levels below the install folder, no junction followed, no uninstaller or redistributable chosen,
// and a budget that a hostile tree cannot spend more of than it was given.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "discovery_test_access.h"
#include "frontend/agent/discovery_exe.h"

namespace agent = ce::frontend::agent;
using ce::test_discovery::DiscoveryFixture;
using ce::test_discovery::PeImage;

namespace {

bool LooksLikePe(std::string_view bytes) {
    return agent::LooksLikePeImage(bytes);
}

}  // namespace

TEST_F(DiscoveryFixture, ThePeTestAcceptsAnImageAndRefusesEverythingElse) {
    EXPECT_TRUE(LooksLikePe(PeImage(4096)));
    EXPECT_FALSE(LooksLikePe(""));
    EXPECT_FALSE(LooksLikePe("not an executable at all"));
    // A text file that happens to start with the two bytes the DOS header starts with.
    EXPECT_FALSE(LooksLikePe("MZ but no header behind it"));
    // A DOS header whose e_lfanew points past the bytes that were read: refused rather than followed.
    std::string beyond = PeImage(4096);
    const uint32_t far_away = 0x10000;
    std::memcpy(beyond.data() + 0x3c, &far_away, sizeof(far_away));
    EXPECT_FALSE(LooksLikePe(beyond));
}

TEST_F(DiscoveryFixture, TheManifestNameWinsOverALargerProgramBesideIt) {
    // Larger, but not so much larger that the named one could only be a starter.
    access().WritePeImage(L"F:\\Game\\launcher.exe", 4000);
    access().WritePeImage(L"F:\\Game\\tools\\editor.exe", 9000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"launcher.exe", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::ManifestName)
        << choice.reason << " (directories=" << choice.directories << ", candidates=" << choice.candidates
        << ", folder_readable=" << choice.folder_readable << ")";
    EXPECT_EQ(choice.path, L"F:\\Game\\launcher.exe");
}

TEST_F(DiscoveryFixture, AManifestNameThatEscapesTheFolderIsRefused) {
    access().WritePeImage(L"F:\\Game\\launcher.exe", 2000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"..\\..\\Windows\\cmd.exe", access(),
                                                               limiter);
    EXPECT_EQ(choice.rule, agent::ExeRule::LargestImage);
    EXPECT_EQ(choice.path, L"F:\\Game\\launcher.exe");
}

TEST_F(DiscoveryFixture, TheShippingNameBeatsABiggerOrdinaryFile) {
    access().WritePeImage(L"F:\\Game\\Game.exe", 3000);
    access().WritePeImage(L"F:\\Game\\Binaries\\Win64\\Game-Win64-Shipping.exe", 1000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::Shipping);
    EXPECT_EQ(choice.path, L"F:\\Game\\Binaries\\Win64\\Game-Win64-Shipping.exe");
}

TEST_F(DiscoveryFixture, AStarterTheManifestNamesIsNotTheGame) {
    // Epic names what it starts. A profile is matched by process name, so one made for the starter never met the game.
    access().WritePeImage(L"F:\\Crime\\PlayCrime.exe", 1000);
    access().WritePeImage(L"F:\\Crime\\Crime_Enhanced.exe", 60000);
    access().WritePeImage(L"F:\\Royale\\Game\\Binaries\\Win64\\RoyaleBootstrapper.exe", 3000);
    access().WritePeImage(L"F:\\Royale\\Game\\Binaries\\Win64\\RoyaleClient-Win64-Shipping.exe", 9000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice crime = agent::ChooseGameExecutable(L"F:\\Crime", L"PlayCrime.exe", access(), limiter);
    EXPECT_EQ(crime.rule, agent::ExeRule::GameName);
    EXPECT_EQ(crime.path, L"F:\\Crime\\Crime_Enhanced.exe");
    const agent::ExeChoice royale = agent::ChooseGameExecutable(
        L"F:\\Royale", L"Game/Binaries/Win64/RoyaleBootstrapper.exe", access(), limiter);
    EXPECT_EQ(royale.rule, agent::ExeRule::Shipping);
    EXPECT_EQ(royale.path, L"F:\\Royale\\Game\\Binaries\\Win64\\RoyaleClient-Win64-Shipping.exe");
}

TEST_F(DiscoveryFixture, ABlizzardGameIsItsVersionedClientAndNotTheSwitcher) {
    // The files of a real install. Support64 holds the switcher that starts the game, not the game.
    access().WritePeImage(L"F:\\Heroes of the Storm\\Heroes of the Storm.exe", 5000);
    access().WritePeImage(L"F:\\Heroes of the Storm\\Support64\\HeroesSwitcher_x64.exe", 1000);
    access().WritePeImage(L"F:\\Heroes of the Storm\\Versions\\Base98858\\HeroesOfTheStorm_x64.exe", 50000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Heroes of the Storm", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::GameName);
    EXPECT_EQ(choice.path, L"F:\\Heroes of the Storm\\Versions\\Base98858\\HeroesOfTheStorm_x64.exe");
}

TEST_F(DiscoveryFixture, AProgramNamedAfterTheGameBeatsALargerTool) {
    // The files of real installs, where the largest program is an installer, a Unity game's helper, the launcher of the
    // engine or a modding tool.
    struct Row {
        const wchar_t* folder;
        const wchar_t* game;
        const wchar_t* other;
    };
    const Row rows[] = {
        {L"F:\\mirrors edge", L"Binaries\\MirrorsEdge.exe", L"PhysX\\PhysX_SystemSoftware.exe"},
        {L"F:\\Aim Lab", L"AimLab_tb.exe", L"AimLab_tb_Data\\StreamingAssets\\AimLabLinksHandler.exe"},
        {L"F:\\DOOMEternal", L"DOOMEternalx64vk.exe", L"doomSandBox\\DOOMSandBox64vk.exe"},
        {L"F:\\Half-Life 2 RTX", L"hl2.exe", L"bin\\studiomdl.exe"},
        {L"F:\\Gothic II", L"system\\Gothic2.exe", L"system\\editor.exe"},
    };
    for (const Row& row : rows) {
        const std::wstring folder(row.folder);
        access().WritePeImage(folder + L"\\" + row.game, 1000);
        access().WritePeImage(folder + L"\\" + row.other, 60000);
        agent::DiscoveryLimiter limiter;
        const agent::ExeChoice choice = agent::ChooseGameExecutable(folder, L"", access(), limiter);
        EXPECT_EQ(choice.rule, agent::ExeRule::GameName) << agent::ExeRuleName(choice.rule);
        EXPECT_EQ(choice.path, folder + L"\\" + row.game);
    }
}

TEST_F(DiscoveryFixture, TheLargestImageIsTheLastResort) {
    access().WritePeImage(L"F:\\Game\\small.exe", 2000);
    access().WritePeImage(L"F:\\Game\\big.exe", 6000);
    access().WritePeImage(L"F:\\Game\\medium.exe", 4000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::LargestImage);
    EXPECT_EQ(choice.path, L"F:\\Game\\big.exe");
}

TEST_F(DiscoveryFixture, ALargeFileWithoutAPeSignatureIsPassedOver) {
    // A 9000-byte data file named `.exe` (a stub, a crashpad, a redistributable that got past the name rules) must
    // not win over the 2000-byte image that a person could actually run.
    access().Write(L"F:\\Game\\huge.exe", std::string(9000, 'x'));
    access().WritePeImage(L"F:\\Game\\real.exe", 2000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::LargestImage);
    EXPECT_EQ(choice.path, L"F:\\Game\\real.exe");
}

TEST_F(DiscoveryFixture, AnUninstallerAndARedistributableAreNeverChosen) {
    access().WritePeImage(L"F:\\Game\\unins000.exe", 9000);
    access().WritePeImage(L"F:\\Game\\_CommonRedist\\vcredist\\vc_redist.x64.exe", 8000);
    access().WritePeImage(L"F:\\Game\\CrashReporter\\crashhandler.exe", 7000);
    access().WritePeImage(L"F:\\Game\\bin\\dxsetup.exe", 6000);
    access().WritePeImage(L"F:\\Game\\Game.exe", 1000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::GameName);
    EXPECT_EQ(choice.path, L"F:\\Game\\Game.exe");
    // Every refused name is gone before the ranking sees it, including the folders that hold them, so the only
    // candidate left is the game.
    EXPECT_EQ(choice.candidates, 1u);
}

TEST_F(DiscoveryFixture, TheThirdLevelFolderIsStillWalked) {
    access().WritePeImage(L"F:\\Game\\a\\b\\deep.exe", 1000);
    access().WritePeImage(L"F:\\Game\\a\\b\\c\\game.exe", 5000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    // Three levels below the install folder is the deepest a candidate may sit, and a file there is found and wins.
    EXPECT_EQ(choice.candidates, 2u);
    ASSERT_EQ(choice.rule, agent::ExeRule::GameName);
    EXPECT_EQ(choice.path, L"F:\\Game\\a\\b\\c\\game.exe");
}

TEST_F(DiscoveryFixture, AFourthLevelIsNotWalked) {
    access().WritePeImage(L"F:\\Game\\a\\b\\c\\d\\game.exe", 9000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    EXPECT_EQ(choice.rule, agent::ExeRule::None);
    EXPECT_EQ(choice.candidates, 0u);
    EXPECT_FALSE(choice.reason.empty());
}

TEST_F(DiscoveryFixture, AJunctionIsNeverFollowed) {
    // A real junction inside the folder, pointing at a folder that holds a bigger image. The scan must report an
    // empty game rather than the file on the other side, and it must not even walk into the link.
    access().WritePeImage(L"F:\\Elsewhere\\big.exe", 9000);
    access().WritePeImage(L"F:\\Game\\Game.exe", 1000);
    access().MakeDirectory(L"F:\\Game\\linked");
    ASSERT_TRUE(access().MakeJunction(L"F:\\Game\\linked", L"F:\\Elsewhere"));
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_EQ(choice.rule, agent::ExeRule::GameName);
    EXPECT_EQ(choice.path, L"F:\\Game\\Game.exe");
    EXPECT_EQ(choice.candidates, 1u);
}

TEST_F(DiscoveryFixture, AnInstallFolderThatIsItselfAJunctionIsNotWalked) {
    // A launcher's metadata named this folder, so the walk is where the link has to be refused: listing it would
    // follow the junction, and the game's executable would be reported from a folder the store never installed into.
    access().WritePeImage(L"F:\\Elsewhere\\game.exe", 9000);
    access().MakeDirectory(L"F:\\Game");
    ASSERT_TRUE(access().MakeJunction(L"F:\\Linked Game", L"F:\\Elsewhere"));
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Linked Game", L"", access(), limiter);
    EXPECT_EQ(choice.rule, agent::ExeRule::None);
    EXPECT_FALSE(choice.folder_readable);
    EXPECT_EQ(choice.candidates, 0u);
}

TEST_F(DiscoveryFixture, AFileThatIsItselfAJunctionIsNotChosen) {
    // The junction is at the candidate's own name, which a listing reports as a reparse point rather than as a file.
    access().WritePeImage(L"F:\\Elsewhere\\game.exe", 9000);
    access().MakeDirectory(L"F:\\Game");
    ASSERT_TRUE(access().MakeJunction(L"F:\\Game\\game.exe", L"F:\\Elsewhere"));
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    EXPECT_EQ(choice.rule, agent::ExeRule::None);
}

TEST_F(DiscoveryFixture, AMissingInstallFolderIsReportedAsSuch) {
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Not Installed", L"", access(), limiter);
    EXPECT_EQ(choice.rule, agent::ExeRule::None);
    EXPECT_FALSE(choice.folder_readable);
    EXPECT_EQ(choice.reason, "the install folder could not be listed");
}

TEST_F(DiscoveryFixture, TheWalkReportsTheAntiCheatFolderItMet) {
    access().WritePeImage(L"F:\\Game\\Game.exe", 2000);
    access().WritePeImage(L"F:\\Game\\EasyAntiCheat\\EasyAntiCheat.exe", 3000);
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_NE(choice.marker, nullptr);
    // Easy Anti-Cheat ships as a folder in most installs, and the folder name is the marker the walk meets first.
    EXPECT_EQ(choice.marker_name, L"EasyAntiCheat");
    EXPECT_TRUE(choice.marker->directory);
    EXPECT_EQ(std::string(choice.marker->vendor), "Easy Anti-Cheat");
}

TEST_F(DiscoveryFixture, ABareMarkerFileIsReportedAsAFile) {
    access().WritePeImage(L"F:\\Game\\Game.exe", 2000);
    access().Write(L"F:\\Game\\BEService.exe", std::string(64, 'x'));
    agent::DiscoveryLimiter limiter;
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    ASSERT_NE(choice.marker, nullptr);
    EXPECT_EQ(choice.marker_name, L"BEService.exe");
    EXPECT_FALSE(choice.marker->directory);
    EXPECT_EQ(std::string(choice.marker->vendor), "BattlEye");
}

TEST_F(DiscoveryFixture, TheEntryBudgetStopsTheWalkAndIsNamed) {
    for (int index = 0; index < 8; ++index)
        access().WritePeImage(L"F:\\Game\\Games\\Game" + std::to_wstring(index) + L".exe", 1000);
    agent::DiscoveryBudget budget;
    budget.max_entries = 4;
    agent::DiscoveryLimiter limiter(budget, {}, {});
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    EXPECT_EQ(limiter.reason(), agent::LimitReason::EntryBudget);
    // Whatever it chose, it cannot have chosen from entries it never visited.
    EXPECT_LT(choice.candidates, 8u);
}

TEST_F(DiscoveryFixture, AStopProbeEndsTheWalkBeforeItSpendsMore) {
    access().WritePeImage(L"F:\\Game\\Game.exe", 2000);
    int calls = 0;
    agent::DiscoveryLimiter limiter({}, [&calls] { return ++calls > 1; }, {});
    const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
    EXPECT_EQ(limiter.reason(), agent::LimitReason::StopRequested);
    EXPECT_EQ(choice.rule, agent::ExeRule::None);
}

TEST_F(DiscoveryFixture, TheSameTreeAlwaysYieldsTheSameAnswer) {
    access().WritePeImage(L"F:\\Game\\b.exe", 4000);
    access().WritePeImage(L"F:\\Game\\a.exe", 4000);
    for (int round = 0; round < 3; ++round) {
        agent::DiscoveryLimiter limiter;
        const agent::ExeChoice choice = agent::ChooseGameExecutable(L"F:\\Game", L"", access(), limiter);
        ASSERT_EQ(choice.rule, agent::ExeRule::LargestImage);
        EXPECT_EQ(choice.path, L"F:\\Game\\a.exe");
    }
}

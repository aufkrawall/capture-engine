// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the installed-game scan (frontend/agent/discovery_scan.h). One synthetic launcher tree per source, laid
// out the way the store writes it, plus the four properties the unit promises: a record that does not parse is a skip
// and never an end to the scan, the report lines say found/skipped/elapsed for every launcher, the budget and a cancel
// stop the pass and say so, and the cache answers a redraw without walking the machine again.

#include <gtest/gtest.h>

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "discovery_test_access.h"
#include "frontend/agent/discovery_scan.h"

namespace agent = ce::frontend::agent;
using ce::test_discovery::DiscoveryFixture;
using ce::test_discovery::FakeDiscoveryAccess;

namespace {

// A Windows path in the spelling a store's own document uses. VDF and JSON both write a separator as a doubled
// backslash, so a fixture names its paths once and this is the only place that spelling lives - which is also what
// keeps a test from writing a document the real parser refuses.
std::string EscapedPath(std::string_view path) {
    std::string out;
    out.reserve(path.size() * 2);
    for (const char character : path) {
        if (character == '\\')
            out += "\\\\";
        else
            out.push_back(character);
    }
    return out;
}

// A Steam app manifest in the shape the client writes, so the parser under it is the real one.
std::string SteamAppManifest(unsigned app_id, std::string_view name, std::string_view install_dir) {
    return "\"AppState\"\n{\n\t\"appid\"\t\t\"" + std::to_string(app_id) + "\"\n\t\"name\"\t\t\"" + std::string(name) +
           "\"\n\t\"installdir\"\t\t\"" + std::string(install_dir) + "\"\n}\n";
}

std::string SteamLibraries(std::string_view first, std::string_view second) {
    return "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"" + EscapedPath(first) +
           "\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" + EscapedPath(second) + "\"\n\t}\n}\n";
}

std::string EpicItem(std::string_view display_name, std::string_view install_location,
                     std::string_view launch_executable) {
    return "{\n\t\"DisplayName\": \"" + std::string(display_name) + "\",\n\t\"InstallLocation\": \"" +
           EscapedPath(install_location) + "\",\n\t\"LaunchExecutable\": \"" + EscapedPath(launch_executable) +
           "\"\n}";
}

// Battle.net's product.db with one record: the uid, and the user settings whose first field is the install directory.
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

std::string BattleNetDatabase(std::string_view code, std::string_view install_path) {
    const std::string token = std::string("\x0a", 1) + Varint(code.size()) + std::string(code);
    const std::string directory = std::string("\x0a", 1) + Varint(install_path.size()) + std::string(install_path);
    const std::string record = token + std::string("\x1a", 1) + Varint(directory.size()) + directory;
    return std::string("\x0a", 1) + Varint(record.size()) + record;
}

// The one Steam registry value a test needs, so the long key is spelled in one place.
void SetSteamRoot(FakeDiscoveryAccess& access, const std::wstring& root) {
    access.SetRegistryValue(agent::DiscoveryHive::CurrentUser, L"Software\\Valve\\Steam", L"SteamPath", root);
}

// The package repository the shell reads, and one package inside it. The keys are long, they are the shell's own
// spelling, and every Xbox test needs the same two calls.
constexpr std::wstring_view kPackageRepository =
    L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages";

std::wstring PackageKey(std::wstring_view package_full_name) {
    return std::wstring(kPackageRepository) + L"\\" + std::wstring(package_full_name);
}

// One line a scan handed to its log sink, with the level it chose.
struct Logged {
    int32_t level = 0;
    std::string text;
};

void CaptureLog(agent::DiscoveryScanOptions& options, std::vector<Logged>& lines) {
    options.log = [&lines](int32_t level, const std::string& line) { lines.push_back(Logged{level, line}); };
}

void AddPackage(FakeDiscoveryAccess& access, const std::wstring& package_full_name, const std::wstring& folder) {
    access.AddRegistrySubkey(agent::DiscoveryHive::CurrentUser, std::wstring(kPackageRepository),
                             package_full_name);
    access.SetRegistryValue(agent::DiscoveryHive::CurrentUser, PackageKey(package_full_name), L"PackageRootFolder",
                            folder);
}

}  // namespace

TEST_F(DiscoveryFixture, SteamIsReadFromItsLibraryListAndItsAppManifest) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\libraryfolders.vdf", SteamLibraries("F:\\Other Library", "F:\\Steam"));
    access().Write(L"F:\\Other Library\\steamapps\\appmanifest_730.acf",
                   SteamAppManifest(730, "Counter-Strike 2", "Counter-Strike Global Offensive"));
    access().WritePeImage(
        L"F:\\Other Library\\steamapps\\common\\Counter-Strike Global Offensive\\game\\bin\\win64\\cs2.exe", 6000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Steam);
    EXPECT_EQ(result.games[0].display_name, "Counter-Strike 2");
    EXPECT_EQ(result.games[0].selector, "cs2.exe");
    EXPECT_EQ(result.games[0].executable, L"F:\\Other Library\\steamapps\\common\\Counter-Strike Global "
                                          L"Offensive\\game\\bin\\win64\\cs2.exe");
    // The library list put the game on another drive than the client's own; the scan follows it.
    EXPECT_EQ(result.launchers[0].found, 1u);
}

TEST_F(DiscoveryFixture, AGameWithSeveralBuildsIsOneEntryPerBuild) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\libraryfolders.vdf", SteamLibraries("F:\\Steam", "F:\\Empty Library"));
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_312670.acf",
                   SteamAppManifest(312670, "Strange Brigade", "StrangeBrigade"));
    const std::wstring bin = L"F:\\Steam\\steamapps\\common\\StrangeBrigade\\bin\\";
    access().WritePeImage(bin + L"StrangeBrigade.exe", 1955);
    access().WritePeImage(bin + L"StrangeBrigade_DX12.exe", 251478);
    access().WritePeImage(bin + L"StrangeBrigade_Vulkan.exe", 251615);

    std::vector<Logged> lines;
    agent::DiscoveryScanOptions options = Options();
    CaptureLog(options, lines);
    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    ASSERT_EQ(result.games.size(), 2u);
    EXPECT_EQ(result.games[0].display_name, "Strange Brigade (Vulkan)");
    EXPECT_EQ(result.games[0].selector, "StrangeBrigade_Vulkan.exe");
    EXPECT_EQ(result.games[1].display_name, "Strange Brigade (DX12)");
    EXPECT_EQ(result.games[1].selector, "StrangeBrigade_DX12.exe");
    EXPECT_EQ(result.games[1].launch, result.games[0].launch) << "the store starts the game's own starter for both";
    EXPECT_EQ(result.launchers[0].found, 2u);
    EXPECT_EQ(result.launchers[0].builds, 1u);
    ASSERT_FALSE(lines.empty());
    EXPECT_NE(lines[0].text.find("found 2 (1 further builds of a game)"), std::string::npos) << lines[0].text;
}

TEST_F(DiscoveryFixture, AnAppManifestThatDoesNotParseIsASkipAndTheRestStillScan) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", "\"AppState\"\n{\n\t\"appid\"\t\t\"1\"\n");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_2.acf", SteamAppManifest(2, "Good Game", "Good Game"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\Good Game\\Game.exe", 3000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].display_name, "Good Game");
    ASSERT_EQ(result.launchers[0].skipped, 1u);
    ASSERT_EQ(result.launchers[0].skips.size(), 1u);
    EXPECT_EQ(result.launchers[0].skips[0].reason, agent::SkipReason::MetadataRefused);
}

TEST_F(DiscoveryFixture, EpicIsReadFromItsProgramDataItem) {
    access().Write(L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests\\Fortnite.item",
                   EpicItem("Fortnite", "F:\\Games\\Fortnite", "FortniteGame\\Binaries\\Win64\\FortniteLauncher.exe"));
    access().WritePeImage(L"F:\\Games\\Fortnite\\FortniteGame\\Binaries\\Win64\\FortniteLauncher.exe", 4000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Epic);
    EXPECT_EQ(result.games[0].display_name, "Fortnite");
    EXPECT_EQ(result.games[0].selector, "FortniteLauncher.exe");
    EXPECT_EQ(result.launchers[1].found, 1u);
}

TEST_F(DiscoveryFixture, EpicsLauncherOf2026IsReadFromItsJournal) {
    access().Write(L"C:\\LocalAppData\\com.epicgames.eglv2\\installations.jsonl", R"({"version":1}
{"installationId":"A","dir":"F:\\Games\\Crime","artifactId":"8769","namespace":"ns-1","itemId":"item_2","launchExecutable":"PlayCrime.exe"}
{"installationId":"B","dir":"f:\\games\\fortnite","artifactId":"Fortnite","launchExecutable":"Bootstrapper.exe"}
)");
    access().SetRegistryValue(agent::DiscoveryHive::CurrentUser,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\EpicGames-8769",
                              L"DisplayName", L"Grand Crime Enhanced");
    // The item the older launcher left behind for a game both know.
    access().Write(L"C:\\ProgramData\\Epic\\EpicGamesLauncher\\Data\\Manifests\\Fortnite.item",
                   EpicItem("Fortnite", "F:\\Games\\Fortnite", "Bootstrapper.exe"));
    access().WritePeImage(L"F:\\Games\\Crime\\PlayCrime.exe", 1000);
    access().WritePeImage(L"F:\\Games\\Crime\\Crime_Enhanced.exe", 50000);
    access().WritePeImage(L"F:\\Games\\Fortnite\\Bootstrapper.exe", 4000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 2u);
    EXPECT_EQ(result.games[0].display_name, "Fortnite");
    EXPECT_EQ(result.games[1].launcher, agent::Launcher::Epic);
    EXPECT_EQ(result.games[1].display_name, "Grand Crime Enhanced");
    EXPECT_EQ(result.games[1].selector, "Crime_Enhanced.exe");
    // The store starts its own games: started directly, many of them refuse to run or run without an account.
    EXPECT_EQ(result.games[1].launch,
              "com.epicgames.launcher://apps/ns-1%3Aitem_2%3A8769?action=launch&silent=true");
    EXPECT_EQ(result.games[0].launch, "") << "no link without all three ids";
    EXPECT_TRUE(result.launchers[1].skips.empty());
}

TEST(DiscoveryOnThisPc, ListsTheInstalledGamesWhenAsked) {
    // A look at the machine the tests run on, for checking a reader against what a store really writes: it prints what
    // the scan finds. Only with CE_TEST_DISCOVERY set.
    if (GetEnvironmentVariableW(L"CE_TEST_DISCOVERY", nullptr, 0) == 0)
        GTEST_SKIP() << "CE_TEST_DISCOVERY is not set";
    agent::Win32DiscoveryAccess machine;
    agent::DiscoveryScanOptions options;
    options.log = [](int32_t, const std::string& line) { std::printf("%s\n", line.c_str()); };
    for (const agent::DiscoveredGame& game : agent::RunDiscoveryScan(machine, options).games)
        std::printf("  %s: %s -> %s\n", agent::LauncherName(game.launcher), game.display_name.c_str(),
                    agent::Utf8FromWide(game.executable).c_str());
}

TEST_F(DiscoveryFixture, UbisoftIsReadFromItsInstallKey) {
    constexpr std::wstring_view kInstalls = L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs";
    access().AddRegistrySubkey(agent::DiscoveryHive::LocalMachine, std::wstring(kInstalls), L"635");
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kInstalls) + L"\\635", L"InstallDir",
                              L"F:\\Games\\Far Cry 6");
    access().WritePeImage(L"F:\\Games\\Far Cry 6\\bin\\FarCry6.exe", 5000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Ubisoft);
    // The key names the install by a numeric id, so the folder's own name is what the page shows.
    EXPECT_EQ(result.games[0].display_name, "Far Cry 6");
    EXPECT_EQ(result.games[0].selector, "FarCry6.exe");
}

TEST_F(DiscoveryFixture, EaIsReadFromItsRegistryTitle) {
    constexpr std::wstring_view kRoot = L"SOFTWARE\\WOW6432Node\\EA Games";
    constexpr std::wstring_view kTitle = L"Mass Effect Legendary Edition";
    access().AddRegistrySubkey(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot), std::wstring(kTitle));
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + std::wstring(kTitle),
                              L"Install Dir", L"F:\\Games\\Mass Effect");
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + std::wstring(kTitle),
                              L"DisplayName", std::wstring(kTitle));
    access().WritePeImage(L"F:\\Games\\Mass Effect\\MassEffectLauncher.exe", 5000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Ea);
    EXPECT_EQ(result.games[0].display_name, "Mass Effect Legendary Edition");
}

TEST_F(DiscoveryFixture, GogNamesItsExecutableBesideItsFolder) {
    constexpr std::wstring_view kRoot = L"SOFTWARE\\WOW6432Node\\GOG.com\\Games";
    const std::wstring key = std::wstring(kRoot) + L"\\1207658930";
    access().AddRegistrySubkey(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot), L"1207658930");
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, key, L"path", L"F:\\Games\\The Witcher 3");
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, key, L"gameName",
                              L"The Witcher 3: Wild Hunt");
    access().SetRegistryValue(agent::DiscoveryHive::LocalMachine, key, L"exe", L"bin\\x64\\witcher3.exe");
    access().WritePeImage(L"F:\\Games\\The Witcher 3\\bin\\x64\\witcher3.exe", 7000);
    // A bigger file the ranking must not prefer over the name GOG wrote down.
    access().WritePeImage(L"F:\\Games\\The Witcher 3\\redist.exe", 9000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Gog);
    EXPECT_EQ(result.games[0].display_name, "The Witcher 3: Wild Hunt");
    EXPECT_EQ(result.games[0].selector, "witcher3.exe");
}

TEST_F(DiscoveryFixture, XboxIsReadFromThePackageRepositoryAndTheGameManifest) {
    AddPackage(access(), L"Microsoft.ForzaMotorsport_1.0.0.0_x64__8wekyb3d8bbwe", L"F:\\WindowsApps\\Forza");
    access().Write(L"F:\\WindowsApps\\Forza\\MicrosoftGame.config",
                   "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<Game configVersion=\"1\">\n"
                   "  <Identity Name=\"Microsoft.ForzaMotorsport\" Executable=\"ForzaMotorsport.exe\" />\n"
                   "  <ShellVisuals DefaultDisplayName=\"Forza Motorsport\" />\n</Game>\n");
    access().WritePeImage(L"F:\\WindowsApps\\Forza\\ForzaMotorsport.exe", 8000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::Xbox);
    EXPECT_EQ(result.games[0].display_name, "Forza Motorsport");
    EXPECT_EQ(result.games[0].selector, "ForzaMotorsport.exe");
}

TEST_F(DiscoveryFixture, APackagedAppWithoutAGameManifestIsNotAGame) {
    AddPackage(access(), L"Microsoft.SolitairCollection_1.0.0.0_x64__8wekyb3d8bbwe", L"F:\\WindowsApps\\Solitair");
    access().Write(L"F:\\WindowsApps\\Solitair\\AppxManifest.xml", "<Package><Identity Name=\"Solitair\" /></Package>");
    access().WritePeImage(L"F:\\WindowsApps\\Solitair\\Solitair.exe", 4000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    EXPECT_TRUE(result.games.empty());
    const agent::LauncherReport& xbox = result.launchers[static_cast<size_t>(agent::Launcher::Xbox)];
    ASSERT_FALSE(xbox.skips.empty());
    EXPECT_EQ(xbox.skips[0].reason, agent::SkipReason::NotAGame);
}

TEST_F(DiscoveryFixture, HundredsOfStoreAppsDoNotEndTheScanBeforeBattleNet) {
    // Revert: charging a file for every package without a game document spent the whole budget on Windows' own apps.
    for (int index = 0; index < 20; ++index) {
        const std::wstring name = L"Microsoft.App" + std::to_wstring(index);
        AddPackage(access(), name, L"F:\\WindowsApps\\" + name);
    }
    access().Write(L"C:\\ProgramData\\Battle.net\\Agent\\product.db", BattleNetDatabase("wow", "F:/Games/WoW"));
    access().WritePeImage(L"F:\\Games\\WoW\\Wow.exe", 6000);
    agent::DiscoveryScanOptions options;
    options.budget.max_files = 10;
    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    EXPECT_EQ(result.stop_reason, agent::LimitReason::None);
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::BattleNet);
}

TEST_F(DiscoveryFixture, BattleNetIsReadFromItsProductDatabase) {
    access().Write(L"C:\\ProgramData\\Battle.net\\Agent\\product.db",
                   BattleNetDatabase("battle.net", "F:/Battle.net") +
                       BattleNetDatabase("wow", "F:/Games/World of Warcraft"));
    access().WritePeImage(L"F:\\Games\\World of Warcraft\\Wow.exe", 6000);
    access().WritePeImage(L"F:\\Battle.net\\Battle.net.exe", 6000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launcher, agent::Launcher::BattleNet);
    EXPECT_EQ(result.games[0].display_name, "World of Warcraft");
    EXPECT_EQ(result.games[0].selector, "Wow.exe");
    EXPECT_EQ(result.games[0].executable, L"F:\\Games\\World of Warcraft\\Wow.exe");
    EXPECT_EQ(result.games[0].launch, "") << "nothing beside the game's own program starts it";
}

TEST_F(DiscoveryFixture, ABattleNetGameInAVersionFolderStartsThroughItsStarter) {
    // Heroes of the Storm keeps its program in Versions\Base<build>, which the next update replaces: a profile that
    // started that path would break with it.
    access().Write(L"C:\\ProgramData\\Battle.net\\Agent\\product.db", BattleNetDatabase("storm", "F:/Games/Storm"));
    access().WritePeImage(L"F:\\Games\\Storm\\Storm.exe", 1000);
    access().WritePeImage(L"F:\\Games\\Storm\\Versions\\Base1\\Storm_x64.exe", 90000);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    ASSERT_EQ(result.games.size(), 1u);
    EXPECT_EQ(result.games[0].launch, "\"F:\\Games\\Storm\\Storm.exe\"");
}

TEST_F(DiscoveryFixture, ALauncherThatIsNotInstalledIsALineAndNotAFailure) {
    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    EXPECT_TRUE(result.games.empty());
    EXPECT_EQ(result.launchers.size(), agent::kLauncherCount);
    for (const agent::LauncherReport& report : result.launchers) {
        EXPECT_EQ(report.found, 0u);
        ASSERT_EQ(report.skips.size(), 1u);
        EXPECT_EQ(report.skips[0].reason, agent::SkipReason::NotInstalled);
        EXPECT_EQ(report.skips[0].count, 1u);
    }
    EXPECT_EQ(result.stop_reason, agent::LimitReason::None);
}

TEST_F(DiscoveryFixture, EveryLauncherGetsAResultAndALine) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_3.acf", SteamAppManifest(3, "Game", "Game"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\Game\\Game.exe", 3000);
    std::vector<Logged> lines;
    agent::DiscoveryScanOptions options;
    CaptureLog(options, lines);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    ASSERT_EQ(result.launchers.size(), agent::kLauncherCount);
    // One line per launcher plus the summary, all of them already carrying the group the plan names.
    ASSERT_EQ(lines.size(), agent::kLauncherCount + 1);
    for (size_t index = 0; index < agent::kLauncherCount; ++index) {
        const std::string& text = lines[index].text;
        EXPECT_EQ(lines[index].level, 0) << text;
        EXPECT_EQ(text.rfind("[WebUI.Discovery] ", 0), 0u) << text;
        EXPECT_NE(text.find(agent::LauncherName(static_cast<agent::Launcher>(index))), std::string::npos);
        EXPECT_NE(text.find("found "), std::string::npos);
        EXPECT_NE(text.find("skipped "), std::string::npos);
        EXPECT_NE(text.find(" ms"), std::string::npos);
        // A path never reaches a log line, however long the display name was.
        EXPECT_EQ(text.find("F:\\"), std::string::npos) << text;
    }
    EXPECT_EQ(lines.back().level, 0);
    EXPECT_EQ(lines.back().text.rfind("[WebUI.Discovery] scan: ", 0), 0u);
    EXPECT_NE(lines.back().text.find("1 games"), std::string::npos);
}

TEST_F(DiscoveryFixture, TheLauncherLineNamesTheReasonsItSkipped) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", "not vdf at all");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_2.acf", "still not vdf");
    std::vector<Logged> lines;
    agent::DiscoveryScanOptions options;
    options.now_ms = [] { return 0; };
    CaptureLog(options, lines);

    (void)agent::RunDiscoveryScan(access(), options);
    EXPECT_EQ(lines[0].text, "[WebUI.Discovery] steam: found 0, skipped 2 (2 metadata refused), 0 ms");
}

TEST_F(DiscoveryFixture, TheFileBudgetStopsTheScanAndTheSummarySaysSo) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", SteamAppManifest(1, "One", "One"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\One\\One.exe", 3000);
    std::vector<Logged> lines;
    agent::DiscoveryScanOptions options;
    options.budget.max_files = 0;
    CaptureLog(options, lines);

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    EXPECT_EQ(result.stop_reason, agent::LimitReason::FileBudget);
    EXPECT_TRUE(result.games.empty());
    // A pass a bound cut short is a warning line, not one more piece of information in the log.
    EXPECT_EQ(lines.back().level, 1);
    EXPECT_NE(lines.back().text.find("stopped: the file budget"), std::string::npos) << lines.back().text;
    // Every launcher is still reported, so a page's breakdown stays complete after a stop.
    EXPECT_EQ(result.launchers.size(), agent::kLauncherCount);
}

TEST_F(DiscoveryFixture, ACancelStopsTheScanAndSaysSo) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", SteamAppManifest(1, "One", "One"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\One\\One.exe", 3000);
    bool cancelled = true;
    agent::DiscoveryScanOptions options;
    options.stop_requested = [&cancelled] { return cancelled; };

    // The probe is asked before the first launcher, so a cancel that is already set starts nothing at all.
    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    EXPECT_EQ(result.stop_reason, agent::LimitReason::StopRequested);
    EXPECT_TRUE(result.games.empty());
    EXPECT_EQ(result.files, 0u);
}

TEST_F(DiscoveryFixture, TheDeadlineEndsTheScan) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", SteamAppManifest(1, "One", "One"));
    int64_t now = 0;
    agent::DiscoveryScanOptions options;
    options.budget.max_ms = 100;
    // Every read advances the clock, which is a scan that spends its whole budget on the first launcher.
    options.now_ms = [&now] {
        now += 60;
        return now;
    };

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), options);
    EXPECT_EQ(result.stop_reason, agent::LimitReason::TimeBudget);
}

TEST_F(DiscoveryFixture, AManifestOverTheCapIsSkippedAndNotRead) {
    SetSteamRoot(access(), L"F:\\Steam");
    // One byte over the parser's cap: the access refuses it before the parse, and the scan counts a refused record.
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_big.acf", std::string(agent::kMaxManifestBytes + 1, 'a'));

    const agent::DiscoveryResult result = agent::RunDiscoveryScan(access(), Options());
    EXPECT_TRUE(result.games.empty());
    ASSERT_FALSE(result.launchers[0].skips.empty());
    EXPECT_EQ(result.launchers[0].skips[0].reason, agent::SkipReason::MetadataRefused);
}

TEST_F(DiscoveryFixture, TheCacheAnswersARedrawAndRescansOnRequest) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", SteamAppManifest(1, "One", "One"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\One\\One.exe", 3000);
    agent::DiscoveryCache cache(access(), Options());

    const agent::DiscoveryResult& first = cache.Refresh(false);
    EXPECT_TRUE(cache.cached());
    EXPECT_EQ(cache.scans(), 1u);
    ASSERT_EQ(first.games.size(), 1u);
    const agent::DiscoveryResult& second = cache.Refresh(false);
    EXPECT_EQ(cache.scans(), 1u);
    EXPECT_EQ(&first, &second);

    // A game installed after the first pass appears on the explicit rescan and not before it.
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_2.acf", SteamAppManifest(2, "Two", "Two"));
    access().WritePeImage(L"F:\\Steam\\steamapps\\common\\Two\\Two.exe", 4000);
    EXPECT_EQ(cache.Refresh(false).games.size(), 1u);
    EXPECT_EQ(cache.Refresh(true).games.size(), 2u);
    EXPECT_EQ(cache.scans(), 2u);
}

TEST_F(DiscoveryFixture, AStoppedPassIsCachedSoARedrawDoesNotRestartIt) {
    SetSteamRoot(access(), L"F:\\Steam");
    access().Write(L"F:\\Steam\\steamapps\\appmanifest_1.acf", SteamAppManifest(1, "One", "One"));
    bool cancelled = true;
    agent::DiscoveryScanOptions options;
    options.stop_requested = [&cancelled] { return cancelled; };
    agent::DiscoveryCache cache(access(), options);

    EXPECT_EQ(cache.Refresh(false).stop_reason, agent::LimitReason::StopRequested);
    EXPECT_EQ(cache.scans(), 1u);
    EXPECT_EQ(cache.Refresh(false).stop_reason, agent::LimitReason::StopRequested);
    EXPECT_EQ(cache.scans(), 1u);
    // Only the explicit rescan walks again, and by then the cancel has been lifted.
    cancelled = false;
    EXPECT_EQ(cache.Refresh(true).stop_reason, agent::LimitReason::None);
    EXPECT_EQ(cache.scans(), 2u);
}

TEST_F(DiscoveryFixture, InvalidateMakesTheNextRefreshWalkAgain) {
    agent::DiscoveryCache cache(access(), Options());
    (void)cache.Refresh(false);
    EXPECT_EQ(cache.scans(), 1u);
    cache.Invalidate();
    EXPECT_FALSE(cache.cached());
    (void)cache.Refresh(false);
    EXPECT_EQ(cache.scans(), 2u);
}

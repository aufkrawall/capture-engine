#include <gtest/gtest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "common/config/application_profile.h"
#include "common/platform/process_identity.h"

namespace {

std::string ReadSource(const std::filesystem::path& relativePath) {
    std::ifstream stream(std::filesystem::current_path() / relativePath, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST(ProcessIdentityTest, ResolvesCurrentExecutableThroughLimitedQueryInterface) {
    const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(GetCurrentProcessId());
    ASSERT_TRUE(identity) << identity.error;
    EXPECT_NE(identity.imageName.find("unit_tests"), std::string::npos);
    EXPECT_FALSE(identity.imagePath.empty());
    EXPECT_EQ(identity.imageName, std::filesystem::path(identity.imagePath).filename().string());
    EXPECT_EQ(identity.error, ERROR_SUCCESS);

    const ce::process::ProcessIdentityResult fallback =
        ce::process::QueryProcessIdentityBySystemProcessId(GetCurrentProcessId());
    ASSERT_TRUE(fallback) << fallback.error;
    EXPECT_EQ(fallback.imageName, identity.imageName);
    EXPECT_EQ(fallback.imagePath, identity.imagePath);
    EXPECT_EQ(fallback.error, ERROR_SUCCESS);
}

TEST(ProcessIdentityTest, NtDevicePathTranslationRespectsVolumeBoundariesAndMupShares) {
    const std::vector<std::pair<std::wstring, std::wstring>> mappings = {
        {L"C:", LR"(\Device\HarddiskVolume1)"},
        {L"D:", LR"(\Device\HarddiskVolume10)"},
    };
    EXPECT_EQ(ce::process::TranslateNtDevicePathToWin32(LR"(\Device\HarddiskVolume10\Modded\game.exe)", mappings),
              LR"(D:\Modded\game.exe)");
    EXPECT_EQ(ce::process::TranslateNtDevicePathToWin32(LR"(\device\harddiskvolume1\Vanilla\game.exe)", mappings),
              LR"(C:\Vanilla\game.exe)");
    EXPECT_EQ(ce::process::TranslateNtDevicePathToWin32(LR"(\Device\Mup\server\share\Modded\game.exe)", mappings),
              LR"(\\server\share\Modded\game.exe)");
    EXPECT_EQ(ce::process::TranslateNtDevicePathToWin32(LR"(\Device\HarddiskVolume99\game.exe)", mappings),
              LR"(\Device\HarddiskVolume99\game.exe)");
}

TEST(ProcessIdentityTest, FailureCannotReturnAPartiallyOverwrittenSentinel) {
    const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(UINT32_MAX);
    EXPECT_FALSE(identity);
    EXPECT_TRUE(identity.imageName.empty());
    EXPECT_TRUE(identity.imagePath.empty());
    EXPECT_NE(identity.error, ERROR_SUCCESS);

    const ce::process::ProcessIdentityResult fallback = ce::process::QueryProcessIdentityBySystemProcessId(UINT32_MAX);
    EXPECT_FALSE(fallback);
    EXPECT_TRUE(fallback.imageName.empty());
    EXPECT_TRUE(fallback.imagePath.empty());
    EXPECT_NE(fallback.error, ERROR_SUCCESS);
}

TEST(ProcessIdentityTest, ProductionIdentityQueryPrefersHandleLessLookupWithoutMemoryAccess) {
    const std::string source = ReadSource("common/platform/process_identity.cpp");
    const std::string inject = ReadSource("captureengine/injection/inject_main.cpp");
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(inject.empty());
    const size_t queryFn = source.find("ProcessIdentityResult QueryProcessIdentity(uint32_t processId)");
    ASSERT_NE(queryFn, std::string::npos);
    const size_t sysIdCall = source.find("QueryProcessIdentityBySystemProcessId(processId)", queryFn);
    const size_t openProcCall = source.find("OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION", queryFn);
    ASSERT_NE(sysIdCall, std::string::npos);
    ASSERT_NE(openProcCall, std::string::npos);
    EXPECT_LT(sysIdCall, openProcCall);
    EXPECT_NE(source.find("QueryFullProcessImageNameW"), std::string::npos);
    EXPECT_NE(source.find("ce::utf8::FromWide"), std::string::npos);
    EXPECT_EQ(source.find("PROCESS_VM_READ"), std::string::npos);
    EXPECT_EQ(inject.find("GetModuleBaseNameA"), std::string::npos);
    EXPECT_EQ(inject.find("PROCESS_VM_READ"), std::string::npos);
}

TEST(ProcessIdentityTest, PathSelectorPreFilterSkipsUnrelatedProcessNames) {
    ApplicationProfile moddedProfile;
    moddedProfile.section = "Profile.Modded";
    moddedProfile.target.pattern = R"(Modded\game.exe)";

    ApplicationProfile bareProfile;
    bareProfile.section = "Profile.Bare";
    bareProfile.target.pattern = "other.exe";

    WhitelistEntry slashWhitelist;
    slashWhitelist.pattern = "SteamApps/common/Title/launcher.exe";

    WhitelistEntry overlayPath;
    overlayPath.pattern = R"(C:\Tools\overlay_app.exe)";

    const std::vector<ApplicationProfile> profiles = {moddedProfile, bareProfile};
    const std::vector<WhitelistEntry> gameWhitelist = {slashWhitelist};
    const std::vector<WhitelistEntry> overlayWhitelist = {overlayPath};

    EXPECT_FALSE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, "anticheat_game.exe"));
    EXPECT_FALSE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, "other.exe"));
    EXPECT_FALSE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, ""));
    EXPECT_TRUE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, "GAME.EXE"));
    EXPECT_TRUE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, "launcher.exe"));
    EXPECT_TRUE(NeedsProcessPathForProcessName(profiles, gameWhitelist, overlayWhitelist, "Overlay_App.exe"));
}

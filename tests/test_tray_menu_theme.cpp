// The tray's popup menu follows the Windows light/dark app theme (frontend/tray/tray_menu_theme.h). Win32 menus stay
// light unless the process opts in through uxtheme before the menu is created.
#include "frontend/tray/tray_menu_theme.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using ce::frontend::FollowWindowsAppTheme;
using ce::frontend::MenuThemeApi;
using ce::frontend::MenuThemeResult;

std::vector<std::string>& Calls() {
    static std::vector<std::string> calls;
    return calls;
}

int WINAPI FakeSetMode(int mode) {
    Calls().push_back("mode " + std::to_string(mode));
    return 0;
}

void WINAPI FakeRefresh() {
    Calls().push_back("refresh");
}

void WINAPI FakeFlush() {
    Calls().push_back("flush");
}

MenuThemeApi FakeApi() {
    Calls().clear();
    MenuThemeApi api;
    api.windowsBuild = 22631;
    api.setPreferredAppMode = FakeSetMode;
    api.refreshColorPolicy = FakeRefresh;
    api.flushMenuThemes = FakeFlush;
    return api;
}

}  // namespace

TEST(TrayMenuThemeTest, OptsInAndRefreshesBeforeTheMenuThemeIsFlushed) {
    const MenuThemeApi api = FakeApi();
    EXPECT_EQ(FollowWindowsAppTheme(api), MenuThemeResult::Following);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"mode 1", "refresh", "flush"}));
    // Every menu asks again: that is what picks up a theme changed while the tray runs.
    EXPECT_EQ(FollowWindowsAppTheme(api), MenuThemeResult::Following);
    EXPECT_EQ(Calls().size(), 6u);
}

TEST(TrayMenuThemeTest, AContrastThemeKeepsItsOwnMenuColours) {
    MenuThemeApi api = FakeApi();
    api.highContrast = true;
    EXPECT_EQ(FollowWindowsAppTheme(api), MenuThemeResult::HighContrast);
    EXPECT_EQ(Calls(), (std::vector<std::string>{"mode 0", "refresh", "flush"}));
}

TEST(TrayMenuThemeTest, NothingIsCalledWhereTheOrdinalsMeanSomethingElseOrAreGone) {
    MenuThemeApi old = FakeApi();
    old.windowsBuild = 17763;  // ordinal 135 took a bool there
    EXPECT_EQ(FollowWindowsAppTheme(old), MenuThemeResult::UnsupportedWindows);
    EXPECT_TRUE(Calls().empty());

    for (int missing = 0; missing < 3; ++missing) {
        MenuThemeApi api = FakeApi();
        if (missing == 0)
            api.setPreferredAppMode = nullptr;
        else if (missing == 1)
            api.refreshColorPolicy = nullptr;
        else
            api.flushMenuThemes = nullptr;
        EXPECT_EQ(FollowWindowsAppTheme(api), MenuThemeResult::EntryPointsMissing) << missing;
        EXPECT_TRUE(Calls().empty()) << missing;
    }
}

TEST(TrayMenuThemeTest, ThisWindowsTakesTheModeThatWasSet) {
    const MenuThemeApi api = ce::frontend::QueryMenuThemeApi();
    if (api.windowsBuild < 18362)
        GTEST_SKIP() << "Windows build " << api.windowsBuild << " has no app mode";
    ASSERT_NE(api.setPreferredAppMode, nullptr);
    const int before = api.setPreferredAppMode(0);
    const MenuThemeResult result = FollowWindowsAppTheme(api);
    // SetPreferredAppMode answers the mode that was set until now.
    EXPECT_EQ(api.setPreferredAppMode(before), api.highContrast ? 0 : 1);
    EXPECT_EQ(result, api.highContrast ? MenuThemeResult::HighContrast : MenuThemeResult::Following);
}

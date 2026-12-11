#pragma once

// The tray's popup menu in the Windows app theme. User32 draws a Win32 popup menu light unless the process tells
// uxtheme that it takes part in the light/dark setting; there is no documented call for that, only the ordinals
// Explorer and the system tools use since Windows 10 1903. FollowWindowsAppTheme() makes that call and refreshes what
// uxtheme has cached, so a theme changed while the tray is running is right on the next menu. Where the calls do not
// exist the menu keeps the look it always had.

#include <windows.h>
#include <cstdint>

namespace ce::frontend {

enum class MenuThemeResult : uint8_t {
    Following,           // the next popup menu is drawn in the current Windows app theme
    HighContrast,        // a contrast theme is active: its own menu colours apply, and the light/dark choice is off
    UnsupportedWindows,  // older than Windows 10 1903
    EntryPointsMissing,  // this Windows no longer exports the calls
};

// What the decision needs from Windows, so tests/test_tray_menu_theme.cpp can drive it without a theme change.
struct MenuThemeApi {
    uint32_t windowsBuild = 0;
    bool highContrast = false;
    int(WINAPI* setPreferredAppMode)(int mode) = nullptr;
    void(WINAPI* refreshColorPolicy)() = nullptr;
    void(WINAPI* flushMenuThemes)() = nullptr;
};

MenuThemeApi QueryMenuThemeApi();

// Call right before a popup menu is created, on the thread that shows it.
MenuThemeResult FollowWindowsAppTheme(const MenuThemeApi& api);

const char* MenuThemeResultName(MenuThemeResult result);

}  // namespace ce::frontend

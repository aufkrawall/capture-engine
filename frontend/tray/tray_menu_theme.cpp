#include "frontend/tray/tray_menu_theme.h"

namespace ce::frontend {
namespace {

// uxtheme's exports by ordinal; they have no names. Before 18362, ordinal 135 was a different function
// (AllowDarkModeForApp(bool)), so the build decides before anything is called.
constexpr WORD kOrdinalRefreshColorPolicy = 104;    // RefreshImmersiveColorPolicyState
constexpr WORD kOrdinalSetPreferredAppMode = 135;   // SetPreferredAppMode
constexpr WORD kOrdinalFlushMenuThemes = 136;       // FlushMenuThemes
constexpr uint32_t kFirstBuildWithAppMode = 18362;  // Windows 10 1903

constexpr int kAppModeDefault = 0;
constexpr int kAppModeAllowDark = 1;  // dark exactly when the Windows app theme is dark

uint32_t WindowsBuild() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto getVersion =
        ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    return getVersion && getVersion(&version) == 0 ? version.dwBuildNumber : 0;
}

bool HighContrastActive() {
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
           (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

template <typename Function>
Function ByOrdinal(HMODULE module, WORD ordinal) {
    return reinterpret_cast<Function>(GetProcAddress(module, MAKEINTRESOURCEA(ordinal)));
}

}  // namespace

MenuThemeApi QueryMenuThemeApi() {
    // User32 loads uxtheme for every themed process; the reference taken here is held for the process's lifetime.
    static const HMODULE uxtheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    MenuThemeApi api;
    api.windowsBuild = WindowsBuild();
    api.highContrast = HighContrastActive();
    if (uxtheme) {
        api.setPreferredAppMode =
            ByOrdinal<decltype(api.setPreferredAppMode)>(uxtheme, kOrdinalSetPreferredAppMode);
        api.refreshColorPolicy = ByOrdinal<decltype(api.refreshColorPolicy)>(uxtheme, kOrdinalRefreshColorPolicy);
        api.flushMenuThemes = ByOrdinal<decltype(api.flushMenuThemes)>(uxtheme, kOrdinalFlushMenuThemes);
    }
    return api;
}

MenuThemeResult FollowWindowsAppTheme(const MenuThemeApi& api) {
    if (api.windowsBuild < kFirstBuildWithAppMode)
        return MenuThemeResult::UnsupportedWindows;
    if (!api.setPreferredAppMode || !api.refreshColorPolicy || !api.flushMenuThemes)
        return MenuThemeResult::EntryPointsMissing;
    // The order matters: the mode and the light/dark setting are read when the menu theme is opened again, which is
    // what the flush causes.
    api.setPreferredAppMode(api.highContrast ? kAppModeDefault : kAppModeAllowDark);
    api.refreshColorPolicy();
    api.flushMenuThemes();
    return api.highContrast ? MenuThemeResult::HighContrast : MenuThemeResult::Following;
}

const char* MenuThemeResultName(MenuThemeResult result) {
    switch (result) {
        case MenuThemeResult::Following:
            return "following the Windows app theme";
        case MenuThemeResult::HighContrast:
            return "contrast theme";
        case MenuThemeResult::UnsupportedWindows:
            return "unsupported Windows version";
        case MenuThemeResult::EntryPointsMissing:
            return "entry points missing";
    }
    return "?";
}

}  // namespace ce::frontend

// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_sources.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// What one registry-written install looks like: the key an installer wrote, the value holding the folder, and the
// value holding a display name when the vendor writes one beside it.
struct RegistrySource {
    DiscoveryHive hive;
    std::wstring_view root;
    std::wstring_view folder_value;
    std::wstring_view name_value;
};

// Reads one registry-rooted set of installs. Every vendor below writes a root key whose subkeys are games, so the
// three readers differ only in the key and the value names, and the walk lives here once: a subkey without a folder
// value is a record some other program wrote under the vendor's name, which is skipped rather than guessed at.
void ReadRegistryInstalls(const RegistrySource& source, DiscoveryAccess& access, DiscoveryLimiter& limiter,
                          LauncherTally& tally, std::vector<DiscoveryInstall>& installs) {
    std::vector<std::wstring> games;
    if (!access.ListRegistrySubkeys(source.hive, source.root, games)) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (games.empty()) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (!limiter.TakeEntries(games.size()))
        return;
    for (const std::wstring& game : games) {
        const std::wstring key = std::wstring(source.root) + L"\\" + game;
        std::wstring folder;
        if (!access.ReadRegistryString(source.hive, key, source.folder_value, folder) || folder.empty()) {
            tally.Skip(SkipReason::NoInstallFolder);
            continue;
        }
        DiscoveryInstall install;
        std::wstring display;
        // A vendor that writes a name beside the folder is preferred; the key's own name is the fallback almost every
        // install has, and a person recognises it because it is the name the store's library shows.
        if (!source.name_value.empty() &&
            access.ReadRegistryString(source.hive, key, source.name_value, display) && !display.empty()) {
            install.display_name = Utf8FromWide(display);
        }
        if (install.display_name.empty())
            install.display_name = Utf8FromWide(game);
        install.folder = folder;
        installs.push_back(std::move(install));
    }
}

}  // namespace

void ReadUbisoftInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                         std::vector<DiscoveryInstall>& installs) {
    // Ubisoft Connect writes one subkey per installed game below this key, and the folder the game lives in is the
    // `InstallDir` value. The subkey is the install's numeric id rather than a name and the vendor writes no display
    // name beside it, so the folder's own name is used instead: it is what the store's library shows.
    const RegistrySource source{DiscoveryHive::LocalMachine, L"SOFTWARE\\WOW6432Node\\Ubisoft\\Launcher\\Installs",
                                L"InstallDir", L""};
    const size_t first = installs.size();
    ReadRegistryInstalls(source, access, limiter, tally, installs);
    for (size_t index = first; index < installs.size(); ++index) {
        DiscoveryInstall& install = installs[index];
        const std::string_view name(install.display_name);
        const bool numeric = !name.empty() && std::all_of(name.begin(), name.end(), [](char character) {
            return character >= '0' && character <= '9';
        });
        if (!numeric)
            continue;
        // The name is in the entry Ubisoft Connect writes for Windows' list of installed apps.
        std::wstring title;
        const std::wstring entry = L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Uplay Install " +
                                   WideFromUtf8(name);
        if (access.ReadRegistryString(DiscoveryHive::LocalMachine, entry, L"DisplayName", title) && !title.empty())
            install.display_name = Utf8FromWide(title);
        else
            install.display_name = Utf8FromWide(LastPathComponent(install.folder));
    }
}

void ReadEaInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                    std::vector<DiscoveryInstall>& installs) {
    // Origin and the newer EA app both register each title below `EA Games`, keyed by the title's own name, with the
    // folder in `Install Dir`. The 32-bit view is the one a 32-bit installer writes and is on every machine.
    const RegistrySource source{DiscoveryHive::LocalMachine, L"SOFTWARE\\WOW6432Node\\EA Games", L"Install Dir",
                                L"DisplayName"};
    ReadRegistryInstalls(source, access, limiter, tally, installs);
}

void ReadGogInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                     std::vector<DiscoveryInstall>& installs) {
    // GOG Galaxy writes one subkey per installed game below this key: `path` holds the folder, `gameName` the name
    // and `exe` the executable relative to that folder - the one vendor here that names its executable in the same
    // place as its folder.
    constexpr std::wstring_view kRoot = L"SOFTWARE\\WOW6432Node\\GOG.com\\Games";
    constexpr std::wstring_view kName = L"gameName";
    std::vector<std::wstring> games;
    if (!access.ListRegistrySubkeys(DiscoveryHive::LocalMachine, kRoot, games)) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (games.empty()) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (!limiter.TakeEntries(games.size()))
        return;
    for (const std::wstring& game : games) {
        const std::wstring key = std::wstring(kRoot) + L"\\" + game;
        std::wstring folder;
        if (!access.ReadRegistryString(DiscoveryHive::LocalMachine, key, L"path", folder) || folder.empty()) {
            tally.Skip(SkipReason::NoInstallFolder);
            continue;
        }
        DiscoveryInstall install;
        std::wstring display;
        if (access.ReadRegistryString(DiscoveryHive::LocalMachine, key, kName, display) && !display.empty())
            install.display_name = Utf8FromWide(display);
        if (install.display_name.empty())
            install.display_name = Utf8FromWide(game);
        install.folder = folder;
        std::wstring executable;
        if (access.ReadRegistryString(DiscoveryHive::LocalMachine, key, L"exe", executable) && !executable.empty())
            install.manifest_exe = executable;
        installs.push_back(std::move(install));
    }
}

}  // namespace ce::frontend::agent

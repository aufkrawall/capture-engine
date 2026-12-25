// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_sources.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/discovery_battlenet.h"
#include "frontend/agent/discovery_epic.h"
#include "frontend/agent/discovery_vdf.h"
#include "frontend/agent/discovery_xml.h"

namespace ce::frontend::agent {
namespace {

bool EndsWithoutCase(std::wstring_view text, std::wstring_view suffix) {
    if (suffix.size() > text.size())
        return false;
    return CompareStringOrdinal(text.data() + (text.size() - suffix.size()), static_cast<int>(suffix.size()),
                                suffix.data(), static_cast<int>(suffix.size()), TRUE) == CSTR_EQUAL;
}

bool StartsWithoutCase(std::wstring_view text, std::wstring_view prefix) {
    if (prefix.size() > text.size())
        return false;
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage) - both lengths are passed
    return CompareStringOrdinal(text.data(), static_cast<int>(prefix.size()), prefix.data(),
                                static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

// True when `relative` is a name a store could have put below `folder`: no root, no drive and no `..` component. A
// Steam app manifest is a user-writable file that names the folder below `steamapps\common`, so a value that leaves
// it would point the walk at a folder the store never installed anything into.
bool IsPlainRelative(std::wstring_view relative) {
    if (relative.empty())
        return false;
    if (relative.size() >= 2 && relative[1] == L':')
        return false;
    if (relative.front() == L'\\' || relative.front() == L'/')
        return false;
    size_t start = 0;
    while (start <= relative.size()) {
        const size_t end = relative.find_first_of(L"\\/", start);
        const std::wstring_view component =
            relative.substr(start, end == std::wstring_view::npos ? std::wstring_view::npos : end - start);
        if (component == L"..")
            return false;
        if (end == std::wstring_view::npos)
            break;
        start = end + 1;
    }
    return true;
}

std::wstring Join(const std::wstring& folder, std::wstring_view name) {
    std::wstring path = folder;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
        path.push_back(L'\\');
    for (const wchar_t character : name)
        path.push_back(character == L'/' ? L'\\' : character);
    return path;
}

// Reads one metadata file through the access seam. A file over the manifest cap is a refusal of that document, not of
// the scan, so the caller counts it and moves on.
bool ReadMetadata(DiscoveryAccess& access, const std::wstring& path, std::string& bytes, LauncherTally& tally) {
    const DiscoveryRead read = access.ReadFile(path, bytes);
    if (read == DiscoveryRead::Ok)
        return true;
    tally.Skip(read == DiscoveryRead::TooLarge ? SkipReason::MetadataRefused : SkipReason::MetadataUnreadable);
    return false;
}

// Steam's own root, from the value its client writes. Both roots are read because a machine can have the 64-bit
// client, the 32-bit client and a per-user install, and any one of them can be the one with the library list.
bool SteamRoot(DiscoveryAccess& access, std::wstring& root) {
    if (access.ReadRegistryString(DiscoveryHive::CurrentUser, L"Software\\Valve\\Steam", L"SteamPath", root) &&
        !root.empty())
        return true;
    if (access.ReadRegistryString(DiscoveryHive::LocalMachine, L"SOFTWARE\\WOW6432Node\\Valve\\Steam",
                                  L"InstallPath", root) &&
        !root.empty())
        return true;
    return false;
}

}  // namespace

const char* LauncherName(Launcher launcher) {
    switch (launcher) {
        case Launcher::Steam:
            return "steam";
        case Launcher::Epic:
            return "epic";
        case Launcher::Ubisoft:
            return "ubisoft";
        case Launcher::Ea:
            return "ea";
        case Launcher::Gog:
            return "gog";
        case Launcher::Xbox:
            return "xbox";
        case Launcher::BattleNet:
            return "battlenet";
    }
    return "unknown";
}

const char* SkipReasonName(SkipReason reason) {
    switch (reason) {
        case SkipReason::None:
            return "none";
        case SkipReason::NotInstalled:
            return "not installed";
        case SkipReason::MetadataUnreadable:
            return "metadata unreadable";
        case SkipReason::MetadataRefused:
            return "metadata refused";
        case SkipReason::NoInstallFolder:
            return "no install folder";
        case SkipReason::InstallFolderMissing:
            return "install folder missing";
        case SkipReason::NoExecutable:
            return "no executable";
        case SkipReason::NotAGame:
            return "not a game";
    }
    return "unknown";
}

void LauncherTally::Skip(SkipReason reason) {
    for (SkipTally& entry : skips) {
        if (entry.reason == reason) {
            ++entry.count;
            return;
        }
    }
    skips.push_back(SkipTally{reason, 1});
    // The report line reads in the enum's order, which is also the order the reasons become less specific, so the
    // list never depends on which record the filesystem happened to return first.
    std::sort(skips.begin(), skips.end(), [](const SkipTally& left, const SkipTally& right) {
        return static_cast<uint8_t>(left.reason) < static_cast<uint8_t>(right.reason);
    });
}

size_t LauncherTally::skipped() const {
    size_t total = 0;
    for (const SkipTally& entry : skips)
        total += entry.count;
    return total;
}

std::wstring WideFromUtf8(std::string_view utf8) {
    if (utf8.empty())
        return {};
    const int length =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
                            length) != length)
        return {};
    return wide;
}

std::string Utf8FromWide(std::wstring_view wide) {
    if (wide.empty())
        return {};
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string utf8(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()), utf8.data(),
                            length, nullptr, nullptr) != length)
        return {};
    return utf8;
}

std::wstring LastPathComponent(std::wstring_view path) {
    size_t end = path.size();
    while (end > 0 && (path[end - 1] == L'\\' || path[end - 1] == L'/'))
        --end;
    if (end == 0)
        return {};
    size_t start = end;
    while (start > 0 && path[start - 1] != L'\\' && path[start - 1] != L'/')
        --start;
    return std::wstring(path.substr(start, end - start));
}

void ReadSteamInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                       std::vector<DiscoveryInstall>& installs) {
    std::wstring root;
    if (!SteamRoot(access, root)) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    // The client writes its own root as "c:/program files (x86)/steam" and the same folder as "C:\\Program Files..." in
    // its list.
    std::replace(root.begin(), root.end(), L'/', L'\\');
    // The root is a library whether or not the list names it: a client that has never opened its settings page has
    // the folder and no libraryfolders.vdf at all.
    std::vector<std::wstring> libraries{root};
    if (limiter.TakeFile()) {
        std::string bytes;
        std::wstring list_path = Join(root, L"steamapps\\libraryfolders.vdf");
        if (access.ReadFile(list_path, bytes) == DiscoveryRead::Ok) {
            const SteamDiscovery list = DiscoverSteamVdf(bytes);
            if (list.ok() && list.kind == SteamManifestKind::LibraryFolders) {
                for (const std::string& path : list.library_paths) {
                    const std::wstring wide = WideFromUtf8(path);
                    if (wide.empty())
                        continue;
                    const bool known = std::any_of(libraries.begin(), libraries.end(), [&wide](const auto& library) {
                        return library.size() == wide.size() && StartsWithoutCase(library, wide);
                    });
                    if (!known)
                        libraries.push_back(wide);
                }
            } else {
                // The library list is a hint: a root that carries no parseable list is still a library, and the scan
                // says the list was refused so a person knows why a second drive's games are missing.
                tally.Skip(SkipReason::MetadataRefused);
            }
        }
    }

    for (const std::wstring& library : libraries) {
        if (!limiter.TakeDirectory())
            return;
        const std::wstring steamapps = Join(library, L"steamapps");
        std::vector<DiscoveryEntry> entries;
        if (!access.ListDirectory(steamapps, entries))
            continue;
        if (!limiter.TakeEntries(entries.size()))
            return;
        for (const DiscoveryEntry& entry : entries) {
            if (entry.directory || entry.reparse)
                continue;
            if (!StartsWithoutCase(entry.name, L"appmanifest_") || !EndsWithoutCase(entry.name, L".acf"))
                continue;
            // One app per manifest, so a manifest is one record; a scan under its file budget stops here rather than
            // reporting a library it only half read.
            if (!limiter.TakeFile())
                return;
            std::string bytes;
            if (!ReadMetadata(access, Join(steamapps, entry.name), bytes, tally))
                continue;
            const SteamDiscovery app = DiscoverSteamVdf(bytes);
            if (!app.ok() || app.kind != SteamManifestKind::AppManifest || app.apps.empty()) {
                tally.Skip(SkipReason::MetadataRefused);
                continue;
            }
            const SteamApp& record = app.apps.front();
            const std::wstring install_dir = WideFromUtf8(record.install_dir);
            if (install_dir.empty() || !IsPlainRelative(install_dir)) {
                tally.Skip(SkipReason::NoInstallFolder);
                continue;
            }
            DiscoveryInstall install;
            install.display_name = record.name.empty() ? Utf8FromWide(install_dir) : record.name;
            install.folder = Join(steamapps + L"\\common", install_dir);
            installs.push_back(std::move(install));
        }
    }
}

namespace {

// The link Epic's own shortcuts use. Its games refuse to run, or run without an account, when their program is started
// directly. Empty when the metadata lacks one of the three ids.
std::string EpicLaunchLink(const std::string& store_namespace, const std::string& item, const std::string& artifact) {
    for (const std::string* id : {&store_namespace, &item, &artifact}) {
        const bool plain = !id->empty() && std::all_of(id->begin(), id->end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
        });
        if (!plain)
            return {};
    }
    return "com.epicgames.launcher://apps/" + store_namespace + "%3A" + item + "%3A" + artifact +
           "?action=launch&silent=true";
}

// The `.item` files of the older launcher. False when the machine has no folder of them.
bool ReadEpicItems(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                   std::vector<DiscoveryInstall>& installs) {
    const std::wstring program_data = access.KnownFolder(DiscoveryFolder::ProgramData);
    if (program_data.empty() || !limiter.TakeDirectory())
        return false;
    const std::wstring manifests = Join(program_data, L"Epic\\EpicGamesLauncher\\Data\\Manifests");
    std::vector<DiscoveryEntry> entries;
    if (!access.ListDirectory(manifests, entries))
        return false;
    if (!limiter.TakeEntries(entries.size()))
        return true;
    for (const DiscoveryEntry& entry : entries) {
        if (entry.directory || entry.reparse || !EndsWithoutCase(entry.name, L".item"))
            continue;
        if (!limiter.TakeFile())
            return true;
        std::string bytes;
        if (!ReadMetadata(access, Join(manifests, entry.name), bytes, tally))
            continue;
        const EpicDiscovery item = DiscoverEpicItem(bytes);
        if (!item.ok()) {
            tally.Skip(SkipReason::MetadataRefused);
            continue;
        }
        const std::wstring folder = WideFromUtf8(item.install_location);
        if (folder.empty()) {
            tally.Skip(SkipReason::NoInstallFolder);
            continue;
        }
        DiscoveryInstall install;
        install.display_name = item.display_name.empty() ? Utf8FromWide(LastPathComponent(folder)) : item.display_name;
        install.folder = folder;
        install.manifest_exe = WideFromUtf8(item.launch_executable);
        install.launch = EpicLaunchLink(item.store_namespace, item.item, item.artifact);
        installs.push_back(std::move(install));
    }
    return true;
}

// The journal of the launcher that replaced it in 2026. False when the machine has none.
bool ReadEpicJournal(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                     std::vector<DiscoveryInstall>& installs) {
    const std::wstring local = access.KnownFolder(DiscoveryFolder::LocalAppData);
    if (local.empty() || !limiter.TakeFile())
        return false;
    std::string bytes;
    const DiscoveryRead read = access.ReadFile(Join(local, L"com.epicgames.eglv2\\installations.jsonl"), bytes);
    if (read == DiscoveryRead::Missing)
        return false;
    if (read != DiscoveryRead::Ok) {
        tally.Skip(read == DiscoveryRead::TooLarge ? SkipReason::MetadataRefused : SkipReason::MetadataUnreadable);
        return true;
    }
    const EpicJournal journal = DiscoverEpicJournal(bytes);
    if (!journal.ok()) {
        tally.Skip(SkipReason::MetadataRefused);
        return true;
    }
    for (const EpicInstall& entry : journal.installs) {
        DiscoveryInstall install;
        install.folder = WideFromUtf8(entry.folder);
        // A game the old launcher installed keeps its `.item` after the new one took it over.
        const bool known = std::any_of(installs.begin(), installs.end(), [&install](const DiscoveryInstall& other) {
            return other.folder.size() == install.folder.size() && StartsWithoutCase(other.folder, install.folder);
        });
        if (known)
            continue;
        install.manifest_exe = WideFromUtf8(entry.launch_executable);
        install.launch = EpicLaunchLink(entry.store_namespace, entry.item, entry.artifact);
        // The journal knows ids and folders; the name a person reads is in the entry the launcher writes for Windows'
        // list of installed apps.
        std::wstring name;
        const std::wstring key =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\EpicGames-" + WideFromUtf8(entry.artifact);
        if (access.ReadRegistryString(DiscoveryHive::CurrentUser, key, L"DisplayName", name))
            install.display_name = Utf8FromWide(name);
        if (install.display_name.empty())
            install.display_name = Utf8FromWide(LastPathComponent(install.folder));
        installs.push_back(std::move(install));
    }
    return true;
}

}  // namespace

void ReadEpicInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                      std::vector<DiscoveryInstall>& installs) {
    const bool items = ReadEpicItems(access, limiter, tally, installs);
    const bool journal = ReadEpicJournal(access, limiter, tally, installs);
    if (!items && !journal)
        tally.Skip(SkipReason::NotInstalled);
}

void ReadBattleNetInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                           std::vector<DiscoveryInstall>& installs) {
    const std::wstring program_data = access.KnownFolder(DiscoveryFolder::ProgramData);
    if (program_data.empty()) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    const std::wstring database = Join(program_data, L"Battle.net\\Agent\\product.db");
    if (!limiter.TakeFile())
        return;
    std::string bytes;
    const DiscoveryRead read = access.ReadFile(database, bytes);
    if (read == DiscoveryRead::Missing) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (read != DiscoveryRead::Ok) {
        tally.Skip(read == DiscoveryRead::TooLarge ? SkipReason::MetadataRefused : SkipReason::MetadataUnreadable);
        return;
    }
    const BattleNetDiscovery products = DiscoverBattleNetProducts(bytes);
    if (!products.ok()) {
        tally.Skip(SkipReason::MetadataRefused);
        return;
    }
    for (const BattleNetProduct& product : products.products) {
        if (product.uid == "agent" || product.uid == "battle.net")
            continue;  // the store's updater and its launcher
        std::wstring folder = WideFromUtf8(product.install_path);
        std::replace(folder.begin(), folder.end(), L'/', L'\\');
        if (folder.empty()) {
            tally.Skip(SkipReason::NoInstallFolder);
            continue;
        }
        DiscoveryInstall install;
        // The uid is Blizzard's identifier ("wow", "heroes"), not a name a person reads, so the folder's own
        // name is the display name; it is the one the store shows in its installed list too.
        install.display_name = Utf8FromWide(LastPathComponent(folder));
        install.folder = folder;
        // The game's own program sits in a folder named after its version, which the next update replaces. What the
        // store's shortcuts start is the program beside it that carries the folder's name.
        const std::wstring starter = LastPathComponent(folder) + L".exe";
        std::vector<DiscoveryEntry> entries;
        if (limiter.TakeDirectory() && access.ListDirectory(folder, entries) && limiter.TakeEntries(entries.size()) &&
            std::any_of(entries.begin(), entries.end(), [&starter](const DiscoveryEntry& entry) {
                return !entry.directory && !entry.reparse && entry.name.size() == starter.size() &&
                       StartsWithoutCase(entry.name, starter);
            }))
            install.launch = "\"" + Utf8FromWide(Join(folder, starter)) + "\"";
        installs.push_back(std::move(install));
    }
}

void ReadXboxInstalls(DiscoveryAccess& access, DiscoveryLimiter& limiter, LauncherTally& tally,
                      std::vector<DiscoveryInstall>& installs) {
    // The package repository the shell itself reads. Each package is a key whose `PackageRootFolder` names the
    // directory Windows installed it into.
    constexpr std::wstring_view kPackages =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\"
        L"Repository\\Packages";
    std::vector<std::wstring> packages;
    // A registry key is not a directory, so the records it reports are charged as entries and the listing itself costs
    // nothing beyond them: there is no file system work behind it.
    if (!access.ListRegistrySubkeys(DiscoveryHive::CurrentUser, kPackages, packages)) {
        tally.Skip(SkipReason::NotInstalled);
        return;
    }
    if (!limiter.TakeEntries(packages.size()))
        return;
    for (const std::wstring& package : packages) {
        const std::wstring key = std::wstring(kPackages) + L"\\" + package;
        std::wstring folder;
        if (!access.ReadRegistryString(DiscoveryHive::CurrentUser, key, L"PackageRootFolder", folder) ||
            folder.empty()) {
            tally.Skip(SkipReason::MetadataUnreadable);
            continue;
        }
        // A packaged app names its executable in `MicrosoftGame.config`; a game's root element is `Game`, and an
        // `AppxManifest.xml` on its own names an application, which every Store entry has. So the game document is
        // the one required here, and its absence is what "not a game" means in this unit.
        std::string bytes;
        const DiscoveryRead read = access.ReadFile(Join(folder, L"MicrosoftGame.config"), bytes);
        // Windows has hundreds of packages and next to none is a game, so a document that is not there costs no file
        // of the budget: charging it ended the scan before the launchers after this one had their turn.
        if (read != DiscoveryRead::Missing && !limiter.TakeFile())
            return;
        if (read != DiscoveryRead::Ok) {
            tally.Skip(read == DiscoveryRead::Missing ? SkipReason::NotAGame : SkipReason::MetadataUnreadable);
            continue;
        }
        const XmlDiscovery document = DiscoverXml(bytes);
        if (!document.ok() || document.root.name != "Game") {
            tally.Skip(SkipReason::MetadataRefused);
            continue;
        }
        std::wstring executable;
        const std::string* identity_exe = nullptr;
        if (const XmlNode* identity = document.root.Child("Identity"); identity != nullptr)
            identity_exe = identity->Attribute("Executable");
        if (identity_exe != nullptr && !identity_exe->empty())
            executable = WideFromUtf8(*identity_exe);
        if (executable.empty()) {
            if (const XmlNode* list = document.root.Child("ExecutableList"); list != nullptr) {
                for (const XmlNode& entry : list->children) {
                    if (entry.name != "Executable")
                        continue;
                    const std::string* name = entry.Attribute("Name");
                    if (name != nullptr && !name->empty()) {
                        executable = WideFromUtf8(*name);
                        break;
                    }
                }
            }
        }
        if (executable.empty()) {
            // The package names no executable in its game manifest, so it is not a game this unit can offer.
            tally.Skip(SkipReason::NotAGame);
            continue;
        }
        DiscoveryInstall install;
        std::string display;
        if (const XmlNode* visuals = document.root.Child("ShellVisuals"); visuals != nullptr) {
            if (const std::string* name = visuals->Attribute("DefaultDisplayName"); name != nullptr)
                display = *name;
        }
        if (display.empty()) {
            // The repository key's own `DisplayName` is a resource reference for most packages ("@{...}"), so it is
            // only used when it is a literal; the package name is the last resort a person can still recognise.
            std::wstring named;
            if (access.ReadRegistryString(DiscoveryHive::CurrentUser, key, L"DisplayName", named) &&
                (named.empty() || named.front() != L'@'))
                display = Utf8FromWide(named);
        }
        install.display_name = display.empty() ? Utf8FromWide(LastPathComponent(folder)) : std::move(display);
        install.folder = folder;
        install.manifest_exe = executable;
        installs.push_back(std::move(install));
    }
}

}  // namespace ce::frontend::agent

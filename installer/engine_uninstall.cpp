// Removing Capture Engine.
//
// Order: close the program, let the program's own role remove the service and
// startup entries (it knows exactly what it registered), then delete the files
// the installation manifest lists. Recordings, screenshots and benchmark
// reports are never touched; configuration and logs only when asked.

#include "setup.h"

#include "common/graphics/vulkan_layer_identity.h"

#include <filesystem>
#include <set>
#include <vector>

namespace ce::setup {

// Deletes a folder tree without following links: a junction or symlink inside
// is removed as a link, never traversed.
void RemoveTreeNoFollow(const std::wstring& path, int depth) {
    if (depth > 32)
        return;
    // Inspect the root without following it, and pin a real directory while
    // enumerating. Checking only the children would traverse a logs junction.
    Handle folder(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION information{};
    if (!folder.Valid() || !GetFileInformationByHandle(folder.Get(), &information)) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            Log("uninstall: could not safely open the logs folder (error %lu)", error);
        return;
    }
    if (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        folder.Reset();
        RemoveDirectoryW(path.c_str());
        Log("uninstall: removed a logs directory link without traversing its target");
        return;
    }
    if (!(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return;
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(JoinPath(path, L"*").c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..")
                continue;
            const std::wstring child = JoinPath(path, name);
            const bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !link) {
                RemoveTreeNoFollow(child, depth + 1);
            } else {
                if (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                    SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (link && (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    RemoveDirectoryW(child.c_str());
                else
                    DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }
    folder.Reset();
    RemoveDirectoryW(path.c_str());
}

namespace {

void DeleteUserRegistry(const std::wstring& sid) {
    if (sid.empty())
        return;
    const std::wstring key = sid + L"\\Software\\CaptureEngine";
    const LSTATUS status = RegDeleteTreeW(HKEY_USERS, key.c_str());
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND)
        Log("uninstall: could not delete the per-user settings key (error %ld)", status);
}

// Last resort when the installed program is gone: the Run value is all that
// can be removed without its help.
void DeleteRunValue(const std::wstring& sid) {
    if (sid.empty())
        return;
    const std::wstring key = sid + L"\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    HKEY handle = nullptr;
    if (RegOpenKeyExW(HKEY_USERS, key.c_str(), 0, KEY_SET_VALUE, &handle) == ERROR_SUCCESS) {
        RegDeleteValueW(handle, L"CaptureEngine");
        RegCloseKey(handle);
    }
}


// ---------------------------------------------------------------------------
// Vulkan implicit-layer registration.
//
// The layer stays registered machine-wide for as long as the program is
// installed, so an uninstall is the only place that can retire it. Two
// properties matter here:
//   * The installed files may already be gone, and every upgrade leaves its own
//     staged "b<build>" directory behind, so nothing may depend on the current
//     build number or on a manifest still being present.
//   * Foreign implicit layers (Steam, OBS, RTSS, a driver's own layer) share the
//     same registry key. Ownership is decided by the shared identity header and
//     by nothing else, so another overlay's registration is never disturbed.
// ---------------------------------------------------------------------------
unsigned RemoveOwnedImplicitLayerValues(HKEY root, REGSAM view, const char* scope, bool* incomplete) {
    HKEY key = nullptr;
    const LONG openResult = RegOpenKeyExW(root, ce::vulkan_layer_identity::kImplicitLayersKey, 0,
                                          KEY_READ | KEY_SET_VALUE | view, &key);
    if (openResult == ERROR_FILE_NOT_FOUND || openResult == ERROR_PATH_NOT_FOUND)
        return 0;
    if (openResult != ERROR_SUCCESS) {
        Log("uninstall: could not open the Vulkan implicit-layer key (%s, error %ld)", scope, openResult);
        *incomplete = true;
        return 0;
    }

    std::vector<std::wstring> owned;
    for (DWORD index = 0;; ++index) {
        std::vector<wchar_t> name(1024, L'\0');
        DWORD length = static_cast<DWORD>(name.size());
        LONG result = RegEnumValueW(key, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (result == ERROR_MORE_DATA) {
            name.assign(length + 1, L'\0');
            length = static_cast<DWORD>(name.size());
            result = RegEnumValueW(key, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        }
        if (result == ERROR_NO_MORE_ITEMS)
            break;
        if (result != ERROR_SUCCESS)
            break;
        const std::wstring value(name.data(), length);
        // Deleting during enumeration would skip the following value, so collect first.
        if (ce::vulkan_layer_identity::IsOwnedManifestPath(value))
            owned.push_back(value);
    }

    unsigned removed = 0;
    for (const std::wstring& value : owned) {
        if (RegDeleteValueW(key, value.c_str()) == ERROR_SUCCESS) {
            ++removed;
        } else {
            Log("uninstall: could not remove the Vulkan layer entry %s", Narrow(value).c_str());
            *incomplete = true;
        }
    }
    RegCloseKey(key);
    return removed;
}

// Schedules a directory tree for deletion at the next start, files before the directory that holds
// them, which is the order the pending-rename list is applied in. Used for a staged layer that a
// running image keeps locked.
void ScheduleTreeForDeletionAtReboot(const std::wstring& directory) {
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(JoinPath(directory, L"*").c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..")
                continue;
            const std::wstring path = JoinPath(directory, name);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ScheduleTreeForDeletionAtReboot(path);
            } else if (!MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) {
                Log("uninstall: could not schedule %s for deletion (error %lu)", Narrow(path).c_str(), GetLastError());
            }
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }
    if (!MoveFileExW(directory.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        Log("uninstall: could not schedule %s for deletion (error %lu)", Narrow(directory).c_str(), GetLastError());
}

unsigned RemoveStagedLayerDirectoriesUnder(const std::wstring& root, bool removeParent, bool* deferred,
                                           bool* incomplete) {
    unsigned removed = 0;
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(JoinPath(root, L"*").c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..")
                continue;
            if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            if (!ce::vulkan_layer_identity::IsStagingDirectoryName(name))
                continue;
            const std::wstring child = JoinPath(root, name);
            RemoveTreeNoFollow(child);
            if (!PathExists(child)) {
                ++removed;
                continue;
            }
            // The gate library is mapped into every Vulkan-capable process that starts while the
            // layer is registered, so an unrelated application can hold it for as long as it runs
            // (measured: a cloud-sync client holding the gate). A mapped image cannot be deleted,
            // but its directory can be moved aside - which frees the only name the Vulkan loader
            // would resolve - and Windows can delete it at the next start.
            std::wstring aside = child + L".deleted";
            for (int attempt = 0; PathExists(aside) && attempt < 100; ++attempt) {
                aside = child + L"." + std::to_wstring(GetTickCount64() + static_cast<ULONGLONG>(attempt)) +
                        L".deleted";
            }
            if (!MoveFileExW(child.c_str(), aside.c_str(), 0)) {
                Log("uninstall: staged Vulkan layer directory cannot be removed or moved aside: %s (error %lu)",
                    Narrow(child).c_str(), GetLastError());
                *incomplete = true;
                continue;
            }
            ScheduleTreeForDeletionAtReboot(aside);
            Log("uninstall: staged Vulkan layer directory was in use; moved aside and scheduled for deletion at "
                "restart: %s",
                Narrow(aside).c_str());
            *deferred = true;
            ++removed;
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }
    // Only when empty: the staging root is ours; its parent is ours only for CaptureEngine\vulkan_layers.
    RemoveDirectoryW(root.c_str());
    if (removeParent)
        RemoveDirectoryW(std::filesystem::path(root).parent_path().c_str());
    return removed;
}

unsigned RemoveStagedLayerDirectories(const wchar_t* environmentName, const char* scope, bool* deferred,
                                      bool* incomplete) {
    std::vector<wchar_t> buffer(MAX_PATH, L'\0');
    DWORD written = GetEnvironmentVariableW(environmentName, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0 || written >= buffer.size()) {
        Log("uninstall: could not resolve %s for the staged Vulkan layer", scope);
        return 0;
    }
    const std::wstring root = JoinPath(std::wstring(buffer.data(), written),
                                       ce::vulkan_layer_identity::kStagingSubdirectory);
    return RemoveStagedLayerDirectoriesUnder(root, true, deferred, incomplete);
}

// The copies a settings reset kept (config_files.cpp): settings like config.ini itself, stream keys included.
void RemoveConfigBackups(const std::wstring& directory, const std::function<void(const std::wstring&)>& warn) {
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(JoinPath(directory, Widen(kConfigBackupPrefix) + L"*").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE)
        return;
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !IsConfigBackupName(Narrow(data.cFileName)))
            continue;
        if (!RemoveOrRenameAway(JoinPath(directory, data.cFileName), nullptr))
            warn(std::wstring(data.cFileName) + L" could not be removed.");
    } while (FindNextFileW(search, &data));
    FindClose(search);
}

}  // namespace

UninstallResult RunUninstall(const UninstallRequest& request, const ProgressFn& progress) {
    UninstallResult result;
    const auto report = [&](int percent, const std::wstring& status) {
        Log("[%d%%] %s", percent, Narrow(status).c_str());
        if (progress)
            progress(percent, status);
    };
    const auto warn = [&](const std::wstring& message) {
        result.warnings.push_back(message);
        Log("warning: %s", Narrow(message).c_str());
    };
    const std::wstring directory = NormalizeDirectory(request.directory);
    Log("uninstall: %s (remove data: %d)", Narrow(directory).c_str(), request.removeUserData ? 1 : 0);

    const DirectoryIssue issue = ValidateInstallDirectory(directory, WindowsDirectory());
    if (issue != DirectoryIssue::Ok) {
        result.error = Widen(DirectoryIssueText(issue));
        return result;
    }
    Manifest manifest;
    const bool haveManifest = LoadManifest(directory, &manifest);
    if (!haveManifest && !PathExists(JoinPath(directory, kAppExe))) {
        result.error = L"Capture Engine is not installed in " + directory + L".";
        return result;
    }

    report(5, L"Closing Capture Engine...");
    std::wstring closeError;
    if (!CloseRunningInstances(directory, &closeError, progress, !request.filesOnly, request.closeTimeoutSeconds,
                               request.waitingInstallers)) {
        result.error = closeError;
        return result;
    }

    // The program removes its own service and startup registration.
    report(20, L"Removing the elevation service and startup entry...");
    std::wstring interactiveSid;
    bool interactiveAdministrator = false;
    if (!request.filesOnly)
        ResolveOwner(&interactiveSid, &interactiveAdministrator);
    const std::wstring serviceOwner = request.filesOnly ? std::wstring() : RegisteredServiceOwner();
    const bool exeAvailable = PathExists(JoinPath(directory, kAppExe));
    if (request.filesOnly) {
        // Testing mode: nothing outside the folder is read or changed.
    } else if (exeAvailable) {
        const bool serviceExists = ElevationServiceExists();
        if (serviceExists && !serviceOwner.empty()) {
            IntegrationRequest role;
            role.directory = directory;
            role.removeService = true;
            role.applyAutostart = true;
            role.ownerSid = serviceOwner;
            const DWORD code = RunIntegrationRole(role);
            if (code != ERROR_SUCCESS)
                Log("uninstall: service role for the registered owner returned %lu", static_cast<unsigned long>(code));
        }
        if (!interactiveSid.empty() && (!serviceExists || interactiveSid != serviceOwner)) {
            IntegrationRequest role;
            role.directory = directory;
            role.applyAutostart = true;
            role.ownerSid = interactiveSid;
            role.ownerAdministrator = interactiveAdministrator;
            const DWORD code = RunIntegrationRole(role);
            if (code != ERROR_SUCCESS)
                Log("uninstall: startup role for the signed-in user returned %lu", static_cast<unsigned long>(code));
        }
    } else {
        DeleteRunValue(interactiveSid);
        DeleteRunValue(serviceOwner);
    }
    // The role's exit code is advisory; the service manager has the truth.
    if (!request.filesOnly && ElevationServiceExists())
        warn(L"The Capture Engine elevation service could not be removed. Remove it from the tray menu of an "
             L"installed copy, or run 'sc delete CaptureEngineElevation' as administrator.");

    report(40, L"Removing shortcuts...");
    if (!request.filesOnly) {
        if (!RemoveOwnedShortcut(StartMenuShortcutPath(), directory))
            warn(L"The Start menu shortcut could not be removed.");
        if (!RemoveOwnedShortcut(DesktopShortcutPath(), directory))
            warn(L"The desktop shortcut could not be removed.");
    }

    // Retire the Vulkan layer before the files it points at disappear. The layer is
    // registered machine-wide and stays resident while installed, so leaving it behind
    // after an uninstall would keep every Vulkan title loading it - and a stale entry
    // pointing at deleted DLLs also breaks the loader.
    report(45, L"Removing the Vulkan layer registration...");
    {
        bool incomplete = false;
        bool deferred = false;
        unsigned entries = 0;
        unsigned directories = 0;
        // HKCU\\Software is shared between the 32- and 64-bit views; HKLM\\Software is redirected.
        entries += RemoveOwnedImplicitLayerValues(HKEY_CURRENT_USER, 0, "HKCU", &incomplete);
        entries += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, "HKLM 64-bit", &incomplete);
        entries += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, "HKLM 32-bit", &incomplete);
        directories += RemoveStagedLayerDirectories(L"LOCALAPPDATA", "LOCALAPPDATA", &deferred, &incomplete);
        directories += RemoveStagedLayerDirectories(L"ProgramData", "ProgramData", &deferred, &incomplete);
        directories += RemoveStagedLayerDirectoriesUnder(
            JoinPath(directory, ce::vulkan_layer_identity::kInstallStagingSubdirectory), false, &deferred, &incomplete);
        Log("uninstall: Vulkan layer cleanup removed %u registry entr(ies) and %u staged director(ies)", entries,
            directories);
        // A staged gate held by another process is moved out of the loader's reach now and deleted at
        // the next start: the same deferral the program files use, not a failure.
        if (deferred && !result.rebootRecommended) {
            result.rebootRecommended = true;
            Log("uninstall: part of the staged Vulkan layer is in use by another process and will be removed at "
                "restart");
        }
        if (incomplete)
            warn(L"Part of the Vulkan layer registration could not be removed. Vulkan titles may keep loading the "
                 L"layer until the remaining entries under HKCU/HKLM SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers and "
                 L"the staged directories under CaptureEngine\\vulkan_layers are removed.");
    }

    report(50, L"Removing program files...");
    if (haveManifest) {
        RemoveManifestFiles(directory, manifest.files, &result.warnings, &result.rebootRecommended);
        RemoveEmptyDirectories(directory, manifest.files);
        CleanTemporaryFiles(directory, manifest.files);
    } else {
        warn(L"The list of installed files is missing, so the program files were left in place.");
    }
    bool ignored = false;
    RemoveOrRenameAway(JoinPath(directory, L"config.ini.new"), &ignored);

    if (request.removeUserData) {
        report(85, L"Removing settings and logs...");
        bool deferred = false;
        if (!RemoveOrRenameAway(JoinPath(directory, L"config.ini"), &deferred))
            warn(L"config.ini could not be removed.");
        RemoveConfigBackups(directory, warn);
        RemoveTreeNoFollow(JoinPath(directory, L"logs"));
        if (!request.filesOnly) {
            DeleteUserRegistry(interactiveSid);
            if (serviceOwner != interactiveSid)
                DeleteUserRegistry(serviceOwner);
        }
    }
    if (haveManifest)
        RemoveOrRenameAway(JoinPath(directory, kManifestFile), &result.rebootRecommended);

    report(92, L"Removing the Installed Apps entry...");
    if (!request.filesOnly && !RemoveUninstallRecord())
        warn(L"The Installed Apps entry could not be removed.");

    // Empty folders only: recordings and anything else the user kept stay put.
    for (const char* name : kDataDirectories)
        RemoveDirectoryW(JoinPath(directory, Widen(name)).c_str());
    RemoveDirectoryW(directory.c_str());

    report(100, L"Done.");
    result.success = true;
    return result;
}

}  // namespace ce::setup

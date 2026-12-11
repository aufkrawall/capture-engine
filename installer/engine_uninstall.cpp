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
unsigned RemoveOwnedImplicitLayerValuesAt(HKEY root, const wchar_t* subKey, REGSAM view, const char* scope,
                                          bool* incomplete) {
    HKEY key = nullptr;
    const LONG openResult = RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_SET_VALUE | view, &key);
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

unsigned RemoveOwnedImplicitLayerValues(HKEY root, REGSAM view, const char* scope, bool* incomplete) {
    return RemoveOwnedImplicitLayerValuesAt(root, ce::vulkan_layer_identity::kImplicitLayersKey, view, scope,
                                            incomplete);
}

void DeleteVulkanLayerTargetListAt(HKEY root, const wchar_t* subKey) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, L"VulkanLayerTargets");
        RegCloseKey(key);
    }
}

unsigned RemoveOwnedImplicitLayerValuesForUserSid(const std::wstring& sid, bool* incomplete) {
    if (sid.empty())
        return 0;
    const std::wstring implicitKey = sid + L"\\" + ce::vulkan_layer_identity::kImplicitLayersKey;
    const unsigned removed =
        RemoveOwnedImplicitLayerValuesAt(HKEY_USERS, implicitKey.c_str(), 0, "HKEY_USERS", incomplete);
    const std::wstring targetKey = sid + L"\\Software\\CaptureEngine";
    DeleteVulkanLayerTargetListAt(HKEY_USERS, targetKey.c_str());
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
        if (!request.filesOnly) {
            // HKCU\\Software is shared between the 32- and 64-bit views; HKLM\\Software is redirected.
            // Also sweep the interactive/service user's HKEY_USERS hive in case UAC elevated under a
            // separate administrator account, and clear the persisted VulkanLayerTargets value even
            // when the user chose to keep settings and logs.
            entries += RemoveOwnedImplicitLayerValues(HKEY_CURRENT_USER, 0, "HKCU", &incomplete);
            DeleteVulkanLayerTargetListAt(HKEY_CURRENT_USER, L"Software\\CaptureEngine");
            entries += RemoveOwnedImplicitLayerValuesForUserSid(interactiveSid, &incomplete);
            if (!serviceOwner.empty() && serviceOwner != interactiveSid)
                entries += RemoveOwnedImplicitLayerValuesForUserSid(serviceOwner, &incomplete);
            entries += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, "HKLM 64-bit", &incomplete);
            entries += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, "HKLM 32-bit", &incomplete);
            directories += RemoveStagedLayerDirectories(L"LOCALAPPDATA", "LOCALAPPDATA", &deferred, &incomplete);
            directories += RemoveStagedLayerDirectories(L"ProgramData", "ProgramData", &deferred, &incomplete);
        }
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
                 L"the staged directories under vulkan_layers are removed.");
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

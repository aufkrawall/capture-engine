// config.ini during an installation.
//
// Setup creates a missing config.ini and otherwise leaves the user's file byte-for-byte alone, with this version's
// defaults beside it in config.ini.new. Only a reset the user asked for replaces it, and then the old file is renamed
// to a dated backup first: whatever fails, the previous settings are still on disk.

#include "setup.h"

namespace ce::setup {
namespace {

// The file system hands a new file the creation time of a file of the same name that was moved away seconds earlier.
// The program undoes a settings write that a crash interrupted only in the file it belongs to, which it tells by the
// creation time (runtime/settings/settings_file_writer.cpp), so a reset file has to carry its own.
void StampCreatedNow(const std::wstring& path) {
    Handle file(CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    if (!file.Valid() || !SetFileTime(file.Get(), &now, nullptr, nullptr))
        Log("config: the creation time of the reset config.ini could not be set (error %lu)", GetLastError());
}

// Renames config.ini to a free backup name. Returns the name, empty on failure.
std::wstring MoveConfigToBackup(const std::wstring& directory, DWORD* error) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    for (unsigned attempt = 1; attempt <= kMaxConfigBackupsPerSecond; ++attempt) {
        const std::wstring name = Widen(
            ConfigBackupName(now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, attempt));
        // Without MOVEFILE_REPLACE_EXISTING: an earlier backup is never overwritten.
        if (MoveFileExW(JoinPath(directory, L"config.ini").c_str(), JoinPath(directory, name).c_str(),
                        MOVEFILE_WRITE_THROUGH))
            return name;
        *error = GetLastError();
        if (*error != ERROR_ALREADY_EXISTS && *error != ERROR_FILE_EXISTS)
            break;
    }
    return {};
}

// True when config.ini now holds the defaults. Otherwise the user's file is back in place and a warning says why.
bool ResetConfig(const std::wstring& directory, const std::string& defaults, InstallResult* result) {
    const std::wstring configPath = JoinPath(directory, L"config.ini");
    DWORD error = 0;
    const std::wstring backup = MoveConfigToBackup(directory, &error);
    if (backup.empty()) {
        result->warnings.push_back(L"Your settings were not reset, because config.ini could not be backed up: " +
                                   ErrorText(error));
        return false;
    }
    if (WriteFileAtomically(configPath, defaults.data(), defaults.size(), false, &error)) {
        StampCreatedNow(configPath);
        result->configBackup = backup;
        return true;
    }
    if (MoveFileExW(JoinPath(directory, backup).c_str(), configPath.c_str(), MOVEFILE_WRITE_THROUGH)) {
        result->warnings.push_back(L"Your settings were not reset, because the default config.ini could not be written: " +
                                   ErrorText(error));
    } else {
        result->configBackup = backup;
        result->warnings.push_back(L"The default config.ini could not be written: " + ErrorText(error) +
                                   L" Your previous settings are in " + backup + L".");
    }
    return false;
}

}  // namespace

void InstallConfigFiles(const std::wstring& directory, const std::string& defaults, bool reset,
                        InstallResult* result) {
    const std::wstring configPath = JoinPath(directory, L"config.ini");
    const std::wstring templatePath = JoinPath(directory, L"config.ini.new");
    DWORD error = 0;
    const ConfigPlan plan = PlanConfig(PathExists(configPath), reset);
    if (plan.resetConfig) {
        result->configReset = ResetConfig(directory, defaults, result);
        // The defaults of an older version next to a file that holds this version's would only mislead.
        if (result->configReset)
            RemoveOrRenameAway(templatePath, nullptr);
    }
    if (plan.writeConfig) {
        result->configWritten = WriteFileAtomically(configPath, defaults.data(), defaults.size(), false, &error);
        if (!result->configWritten)
            result->warnings.push_back(L"The default config.ini could not be written: " + ErrorText(error));
    }
    if (plan.writeTemplate || (plan.resetConfig && !result->configReset)) {
        result->templateWritten = WriteFileAtomically(templatePath, defaults.data(), defaults.size(), true, &error);
        if (!result->templateWritten)
            result->warnings.push_back(L"config.ini.new could not be written: " + ErrorText(error));
    }
    // On every run, not only the one that created the file: a config.ini from an older setup or an
    // unmanaged copy, or one an elevated editor replaced through a rename, has only the folder's read-only
    // inheritance, and every edit would ask for administrator rights.
    int opened = 0;
    for (const std::wstring& name : {std::wstring(L"config.ini"), std::wstring(L"config.ini.new"), result->configBackup}) {
        const std::wstring path = JoinPath(directory, name);
        if (name.empty() || !PathExists(path))
            continue;
        if (GrantUsersModify(path, false, &error))
            ++opened;
        else
            result->warnings.push_back(name + L" may need administrator rights to edit: " + ErrorText(error));
    }
    Log("config: created=%d template=%d reset=%d backup=%s opened_to_users=%d", result->configWritten ? 1 : 0,
        result->templateWritten ? 1 : 0, result->configReset ? 1 : 0,
        result->configBackup.empty() ? "none" : Narrow(result->configBackup).c_str(), opened);
}

}  // namespace ce::setup

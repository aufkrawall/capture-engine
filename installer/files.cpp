// File operations shared by setup (updates, moves) and the uninstaller.
//
// Nothing here deletes recursively. An installation is removed by walking the
// manifest it wrote, so a file that was never ours - or a folder the user put
// something into - survives every update and uninstall.

#include "setup.h"
#include "filesystem_guard.h"
#include "common/graphics/vulkan_layer_identity.h"

#include <filesystem>
#include <set>
#include <winternl.h>

namespace ce::setup {
namespace {

constexpr uint64_t kManifestLimit = 4u << 20;

using OpenFileFn = decltype(&NtCreateFile);
using SetFileFn = decltype(&NtSetInformationFile);
using StatusErrorFn = decltype(&RtlNtStatusToDosError);

OpenFileFn GetOpenFileFn() noexcept {
    static const auto fn = reinterpret_cast<OpenFileFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
    return fn;
}
SetFileFn GetSetFileFn() noexcept {
    static const auto fn =
        reinterpret_cast<SetFileFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile"));
    return fn;
}
StatusErrorFn GetStatusErrorFn() noexcept {
    static const auto fn =
        reinterpret_cast<StatusErrorFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    return fn;
}

bool NativeResult(NTSTATUS status) {
    if (status >= 0)
        return true;
    SetLastError(GetStatusErrorFn() ? GetStatusErrorFn()(status) : ERROR_GEN_FAILURE);
    return false;
}

Handle OpenDirectoryEntry(HANDLE directory, const std::wstring& leaf, ACCESS_MASK access,
                          ULONG options, ULONG sharing) {
    if (!GetOpenFileFn()) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return {};
    }
    UNICODE_STRING name{};
    name.Buffer = const_cast<PWSTR>(leaf.c_str());
    name.Length = static_cast<USHORT>(leaf.size() * sizeof(wchar_t));
    name.MaximumLength = name.Length;
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = directory;
    attributes.ObjectName = &name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK io{};
    HANDLE raw = nullptr;
    // Synchronous, no-follow, single-leaf access relative to the retained object.
    const NTSTATUS status = GetOpenFileFn()(&raw, access | SYNCHRONIZE, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                                     sharing, FILE_OPEN,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT | options,
                                     nullptr, 0);
    if (!NativeResult(status))
        return {};
    return Handle(raw);
}

Handle OpenDirectoryLeaf(HANDLE directory, const std::wstring& path, ACCESS_MASK access) {
    return OpenDirectoryEntry(directory, LeafOf(path), access, FILE_NON_DIRECTORY_FILE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
}

DWORD DirectoryLeafAttributes(HANDLE directory, const std::wstring& path) {
    if (!directory)
        return GetFileAttributesW(path.c_str());
    Handle file = OpenDirectoryLeaf(directory, path, FILE_READ_ATTRIBUTES);
    BY_HANDLE_FILE_INFORMATION information{};
    if (!file.Valid() || !GetFileInformationByHandle(file.Get(), &information))
        return INVALID_FILE_ATTRIBUTES;
    return information.dwFileAttributes;
}

void NormalizeLeafAttributes(HANDLE directory, const std::wstring& path) {
    if (!directory) {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        return;
    }
    Handle file = OpenDirectoryLeaf(directory, path, FILE_WRITE_ATTRIBUTES);
    FILE_BASIC_INFO information{};
    information.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (file.Valid())
        SetFileInformationByHandle(file.Get(), FileBasicInfo, &information, sizeof(information));
}

bool IsMissingError(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

}  // namespace

bool IsReparsePoint(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool HasReparseAncestor(const std::wstring& directory, const std::string& relative) {
    std::wstring current = directory;
    size_t start = 0;
    while (true) {
        const size_t slash = relative.find('/', start);
        const std::string component = relative.substr(start, slash == std::string::npos ? slash : slash - start);
        current = JoinPath(current, Widen(component));
        // The last component is the file itself: a link there is deleted as a
        // link by DeleteFileW and never followed.
        if (slash == std::string::npos)
            return false;
        if (IsReparsePoint(current))
            return true;
        start = slash + 1;
    }
}

bool LoadManifest(const std::wstring& directory, Manifest* manifest) {
    std::string text;
    if (!ReadWholeFile(JoinPath(directory, kManifestFile), &text, kManifestLimit))
        return false;
    *manifest = ParseManifest(text);
    return manifest->valid;
}

Handle OpenChildDirectoryNoFollow(HANDLE parentDirectory, const std::wstring& name) {
    return OpenDirectoryEntry(parentDirectory, name, GENERIC_READ, FILE_DIRECTORY_FILE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE);
}

bool DeleteFileInDirectory(HANDLE parentDirectory, const std::wstring& path) {
    if (!parentDirectory)
        return DeleteFileW(path.c_str()) != FALSE;
    Handle file = OpenDirectoryLeaf(parentDirectory, path, DELETE);
    if (!file.Valid())
        return false;
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(file.Get(), FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
}

bool RenameFileInDirectory(HANDLE parentDirectory, const std::wstring& path, const std::wstring& destination) {
    if (!parentDirectory)
        return MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!GetSetFileFn() || DirectoryOf(path) != DirectoryOf(destination)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    Handle file = OpenDirectoryLeaf(parentDirectory, path, DELETE);
    if (!file.Valid())
        return false;
    const std::wstring leaf = LeafOf(destination);
    const size_t bytes = offsetof(FILE_RENAME_INFORMATION, FileName) + leaf.size() * sizeof(wchar_t);
    std::vector<uint64_t> storage((bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFORMATION*>(storage.data());
    rename->RootDirectory = parentDirectory;
    rename->FileNameLength = static_cast<ULONG>(leaf.size() * sizeof(wchar_t));
    std::memcpy(rename->FileName, leaf.data(), rename->FileNameLength);
    IO_STATUS_BLOCK io{};
    return NativeResult(GetSetFileFn()(file.Get(), &io, rename, static_cast<ULONG>(bytes), FileRenameInformation));
}

bool RemoveOrRenameAway(const std::wstring& path, bool* deferredToReboot, HANDLE parentDirectory) {
    const DWORD attributes = DirectoryLeafAttributes(parentDirectory, path);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return IsMissingError(GetLastError());
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        return false;
    if (attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM))
        NormalizeLeafAttributes(parentDirectory, path);
    if (DeleteFileInDirectory(parentDirectory, path) || IsMissingError(GetLastError()))
        return true;
    const DWORD deleteError = GetLastError();
    // In use: a running image cannot be deleted but can be renamed. Moving it
    // aside frees the name for the new file immediately.
    std::wstring aside = path + kBackupSuffixWide;
    for (int attempt = 0; PathExists(aside) && attempt < 100; ++attempt) {
        if (DeleteFileInDirectory(parentDirectory, aside))
            break;
        aside = path + L"." + std::to_wstring(GetTickCount64() + static_cast<ULONGLONG>(attempt)) + kBackupSuffixWide;
    }
    if (!RenameFileInDirectory(parentDirectory, path, aside)) {
        Log("files: %s is in use and cannot be moved aside (delete error %lu, rename error %lu)",
            Narrow(path).c_str(), static_cast<unsigned long>(deleteError), GetLastError());
        return false;
    }
    if (!MoveFileExW(aside.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        Log("files: could not schedule %s for deletion (error %lu)", Narrow(aside).c_str(), GetLastError());
    Log("files: %s was in use; moved aside and scheduled for deletion at restart", Narrow(path).c_str());
    if (deferredToReboot)
        *deferredToReboot = true;
    return true;
}

void RemoveManifestFiles(const std::wstring& directory, const std::vector<std::string>& files,
                         std::vector<std::wstring>* warnings, bool* rebootRecommended) {
    for (const std::string& relative : files) {
        // The manifest is data on disk; user data is never removable through it.
        if (!IsSafeRelativePath(relative) || IsUserDataPath(relative))
            continue;
        const InstallationPathGuard guard(directory, relative);
        if (!guard.Valid()) {
            if (IsMissingError(guard.Error()))
                continue;
            Log("files: skipping %s (unsafe or unavailable folder, error %lu)", relative.c_str(), guard.Error());
            if (warnings)
                warnings->push_back(L"Left " + Widen(relative) + L" in place because its folder could not be safely opened.");
            continue;
        }
        const std::wstring path = JoinPath(guard.Directory(), Widen(relative));
        bool deferred = false;
        if (!RemoveOrRenameAway(path, &deferred, guard.ParentHandle())) {
            Log("files: could not remove %s", relative.c_str());
            if (warnings)
                warnings->push_back(L"Could not remove " + Widen(relative) + L" (in use?).");
        } else if (deferred && rebootRecommended) {
            *rebootRecommended = true;
        }
    }
}

void RemoveEmptyDirectories(const std::wstring& directory, const std::vector<std::string>& files) {
    for (const std::string& relative : ParentDirectories(files)) {
        if (IsUserDataPath(relative) || HasReparseAncestor(directory, relative + "/x"))
            continue;
        // RemoveDirectory refuses a folder that still holds anything.
        RemoveDirectoryW(JoinPath(directory, Widen(relative)).c_str());
    }
}

void CleanTemporaryFiles(const std::wstring& directory, const std::vector<std::string>& files) {
    std::vector<std::string> folders = ParentDirectories(files);
    folders.push_back(std::string());
    for (const std::string& relative : folders) {
        const InstallationPathGuard guard(directory, relative.empty() ? "x" : relative + "/x");
        if (!guard.Valid()) {
            if (!IsMissingError(guard.Error()))
                Log("cleanup: skipping %s (unsafe or unavailable folder, error %lu)", relative.c_str(), guard.Error());
            continue;
        }
        const std::wstring folder = relative.empty() ? guard.Directory() : JoinPath(guard.Directory(), Widen(relative));
        WIN32_FIND_DATAW data{};
        HANDLE search = FindFirstFileW(JoinPath(folder, L"*").c_str(), &data);
        if (search == INVALID_HANDLE_VALUE)
            continue;
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            if (IsInstallerTemporaryName(Narrow(data.cFileName))) {
                bool ignored = false;
                RemoveOrRenameAway(JoinPath(folder, data.cFileName), &ignored, guard.ParentHandle());
            }
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }
}

void RemoveTreeNoFollow(const std::wstring& path, int depth) {
    if (depth > 32)
        return;
    // Inspect the root without following it, and pin a real directory while
    // enumerating so a planted junction cannot be traversed.
    Handle folder(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION information{};
    if (!folder.Valid() || !GetFileInformationByHandle(folder.Get(), &information)) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            Log("files: could not safely open folder %s (error %lu)", Narrow(path).c_str(), error);
        return;
    }
    if (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        folder.Reset();
        RemoveDirectoryW(path.c_str());
        Log("files: removed directory link without traversing its target: %s", Narrow(path).c_str());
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

// Schedules a directory tree for deletion at the next start, files before the directory that holds
// them, which is the order the pending-rename list is applied in. Used for a staged layer that a
// running image keeps locked.
void ScheduleTreeForDeletionAtReboot(const std::wstring& directory) {
    if (IsReparsePoint(directory)) {
        if (!MoveFileExW(directory.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
            Log("uninstall: could not schedule %s for deletion (error %lu)", Narrow(directory).c_str(), GetLastError());
        return;
    }
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(JoinPath(directory, L"*").c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..")
                continue;
            const std::wstring path = JoinPath(directory, name);
            const bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !link) {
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

}  // namespace

unsigned RemoveStagedLayerDirectoriesUnder(const std::wstring& root, bool removeParent, bool* deferred,
                                           bool* incomplete) {
    if (!PathExists(root))
        return 0;
    if (IsReparsePoint(root)) {
        RemoveDirectoryW(root.c_str());
        Log("uninstall: removed staged Vulkan layer root link without traversing its target: %s", Narrow(root).c_str());
        return 0;
    }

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
            // layer is registered, so an unrelated application can hold it for as long as it runs.
            // A mapped image cannot be deleted, but its directory can be moved aside - which frees
            // the only name the Vulkan loader would resolve - and Windows can delete it at restart.
            std::wstring aside = child + L".deleted";
            for (int attempt = 0; PathExists(aside) && attempt < 100; ++attempt) {
                aside = child + L"." + std::to_wstring(GetTickCount64() + static_cast<ULONGLONG>(attempt)) +
                        L".deleted";
            }
            if (!MoveFileExW(child.c_str(), aside.c_str(), 0)) {
                Log("uninstall: staged Vulkan layer directory cannot be removed or moved aside: %s (error %lu)",
                    Narrow(child).c_str(), GetLastError());
                if (incomplete)
                    *incomplete = true;
                continue;
            }
            ScheduleTreeForDeletionAtReboot(aside);
            Log("uninstall: staged Vulkan layer directory was in use; moved aside and scheduled for deletion at "
                "restart: %s",
                Narrow(aside).c_str());
            if (deferred)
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

unsigned RemoveOwnedImplicitLayerValuesAt(HKEY root, const wchar_t* subKey, REGSAM view, const char* scope,
                                          const std::vector<std::wstring>& retainedValues, bool* incomplete) {
    HKEY key = nullptr;
    const LONG openResult = RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_SET_VALUE | view, &key);
    if (openResult == ERROR_FILE_NOT_FOUND || openResult == ERROR_PATH_NOT_FOUND)
        return 0;
    if (openResult != ERROR_SUCCESS) {
        Log("vulkan-layer: could not open the Vulkan implicit-layer key (%s, error %ld)", scope, openResult);
        if (incomplete)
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
        if (result != ERROR_SUCCESS) {
            Log("vulkan-layer: failed enumerating %s value %lu (error %ld)", scope, index, result);
            if (incomplete)
                *incomplete = true;
            break;
        }
        const std::wstring value(name.data(), length);
        // Deleting during enumeration would skip the following value, so collect first.
        if (!ce::vulkan_layer_identity::IsOwnedManifestPath(value))
            continue;
        bool retained = false;
        for (const std::wstring& keep : retainedValues) {
            if (!keep.empty() && EqualsNoCase(value, keep)) {
                retained = true;
                break;
            }
        }
        if (!retained)
            owned.push_back(value);
    }

    unsigned removed = 0;
    for (const std::wstring& value : owned) {
        if (RegDeleteValueW(key, value.c_str()) == ERROR_SUCCESS) {
            Log("vulkan-layer: removed owned entry from %s: %s", scope, Narrow(value).c_str());
            ++removed;
        } else {
            Log("vulkan-layer: could not remove entry from %s: %s", scope, Narrow(value).c_str());
            if (incomplete)
                *incomplete = true;
        }
    }
    RegCloseKey(key);
    return removed;
}

unsigned RemoveOwnedImplicitLayerValues(HKEY root, REGSAM view, const char* scope,
                                        const std::vector<std::wstring>& retainedValues, bool* incomplete) {
    return RemoveOwnedImplicitLayerValuesAt(root, ce::vulkan_layer_identity::kImplicitLayersKey, view, scope,
                                            retainedValues, incomplete);
}

unsigned RemoveOwnedHklmImplicitLayerValues(const std::wstring& retain64, const std::wstring& retain32,
                                            bool* incomplete) {
    std::vector<std::wstring> keep64;
    if (!retain64.empty())
        keep64.push_back(retain64);
    std::vector<std::wstring> keep32;
    if (!retain32.empty())
        keep32.push_back(retain32);
    unsigned removed = 0;
    removed += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, "HKLM 64-bit", keep64, incomplete);
    removed += RemoveOwnedImplicitLayerValues(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, "HKLM 32-bit", keep32, incomplete);
    return removed;
}

void RemovePreviousInstallation(const std::wstring& previousDirectory, const std::wstring& directory,
                                std::vector<std::wstring>* warnings, bool* rebootRecommended) {
    InstallationPathGuard previousRoot(previousDirectory, "x");
    const InstallationPathGuard currentRoot(directory, "x");
    const DirectoryComparison comparison = previousRoot.Valid() && currentRoot.Valid()
                                               ? CompareInstallationDirectories(previousRoot.RootHandle(), currentRoot.RootHandle())
                                               : DirectoryComparison::Unknown;
    if (comparison == DirectoryComparison::Same) {
        Log("install: previous and selected paths identify the same folder; keeping the updated files");
        return;
    }
    Manifest old;
    if (comparison == DirectoryComparison::Unknown || !LoadManifest(previousRoot.Directory(), &old)) {
        Log("install: previous folder left in place (identity or manifest could not be verified)");
        if (warnings)
            warnings->push_back(L"The previous installation in " + previousDirectory +
                                L" was left in place because its folder identity or file list could not be verified.");
        return;
    }
    const std::wstring previous = previousRoot.Directory();
    bool vulkanDeferred = false;
    bool vulkanIncomplete = false;
    RemoveStagedLayerDirectoriesUnder(
        JoinPath(previous, ce::vulkan_layer_identity::kInstallStagingSubdirectory), false, &vulkanDeferred,
        &vulkanIncomplete);
    if (vulkanDeferred && rebootRecommended)
        *rebootRecommended = true;
    if (vulkanIncomplete && warnings)
        warnings->push_back(L"Part of the previous installation's staged Vulkan layer in " + previous +
                            L" could not be removed.");
    RemoveManifestFiles(previous, old.files, warnings, rebootRecommended);
    RemoveEmptyDirectories(previous, old.files);
    RemoveOrRenameAway(JoinPath(previous, kManifestFile), nullptr, previousRoot.RootHandle());
    previousRoot.Release();
    RemoveDirectoryW(previous.c_str());
}

}  // namespace ce::setup

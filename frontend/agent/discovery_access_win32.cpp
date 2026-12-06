// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_access.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

HKEY HiveHandle(DiscoveryHive hive) {
    switch (hive) {
        case DiscoveryHive::CurrentUser:
            return HKEY_CURRENT_USER;
        case DiscoveryHive::LocalMachine:
            return HKEY_LOCAL_MACHINE;
        case DiscoveryHive::ClassesRoot:
            return HKEY_CLASSES_ROOT;
    }
    return HKEY_CURRENT_USER;
}

// One opened file, so every path out of ReadFile/ReadFilePrefix closes its handle. The handle is opened with
// FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE because a store rewriting its own manifest is an ordinary
// race, not a reason to refuse the read.
struct FileHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~FileHandle() {
        if (value != INVALID_HANDLE_VALUE)
            CloseHandle(value);
    }
    bool valid() const { return value != INVALID_HANDLE_VALUE; }
};

// A file that is a reparse point is refused by the readers rather than followed: the scan's listings never descend
// into one, and a file that became a link after the listing was read must not turn a manifest read into a read of
// something else. FILE_FLAG_OPEN_REPARSE_POINT makes the handle name the link itself, and the attribute check then
// refuses it without reading a byte.
bool OpenForRead(const std::wstring& path, FileHandle& file, DWORD& error) {
    file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (!file.valid()) {
        error = GetLastError();
        return false;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(file.value, &information)) {
        error = GetLastError();
        return false;
    }
    if ((information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        error = ERROR_ACCESS_DENIED;
        return false;
    }
    return true;
}

// Reads at most `count` bytes. A short read is the file ending, not an error; a zero-byte read of a non-empty file is
// a sharing violation and is reported as one.
DiscoveryRead ReadUpTo(HANDLE file, size_t count, std::string& bytes) {
    bytes.assign(count, '\0');
    size_t done = 0;
    while (done < count) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(count - done);
        if (!ReadFile(file, bytes.data() + done, want, &got, nullptr))
            return DiscoveryRead::Refused;
        if (got == 0)
            break;
        done += got;
    }
    bytes.resize(done);
    return DiscoveryRead::Ok;
}

// One file's size, with `ok` false when the path cannot be asked about at all.
uint64_t FileSize(const std::wstring& path, bool& ok) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        ok = false;
        return 0;
    }
    ok = true;
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

}  // namespace

const char* DiscoveryReadName(DiscoveryRead read) {
    switch (read) {
        case DiscoveryRead::Ok:
            return "ok";
        case DiscoveryRead::Missing:
            return "missing";
        case DiscoveryRead::TooLarge:
            return "too large";
        case DiscoveryRead::Refused:
            return "refused";
    }
    return "unknown";
}

bool Win32DiscoveryAccess::ListDirectory(const std::wstring& path, std::vector<DiscoveryEntry>& entries) {
    entries.clear();
    if (path.empty())
        return false;
    // The folder itself is checked before it is listed, because FindFirstFileW would follow a junction at that name and
    // this unit promises never to leave the folder a launcher named. A listing of a link therefore answers "cannot be
    // listed", which the walk already treats as an ordinary unreadable folder.
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return false;
    // FindFirstFileW on "<dir>\*" is the one call that reports the reparse attribute and the size together with the
    // name, so the scan never has to ask a second question about an entry it just saw.
    std::wstring pattern = path;
    if (pattern.back() != L'\\' && pattern.back() != L'/')
        pattern.push_back(L'\\');
    pattern.push_back(L'*');
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
        return false;
    for (;;) {
        const std::wstring_view name(data.cFileName);
        if (name != L"." && name != L"..") {
            DiscoveryEntry entry;
            entry.name.assign(name.data(), name.size());
            entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            entry.reparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            entry.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            entries.push_back(std::move(entry));
        }
        if (!FindNextFileW(find, &data))
            break;
    }
    const DWORD last = GetLastError();
    FindClose(find);
    // ERROR_NO_MORE_FILES is how a listing ends normally; anything else means the listing was cut short, and a
    // partial listing is worse than none because the scan would report a game as absent.
    if (last != ERROR_NO_MORE_FILES) {
        entries.clear();
        return false;
    }
    return true;
}

DiscoveryRead Win32DiscoveryAccess::ReadFile(const std::wstring& path, std::string& bytes) {
    bytes.clear();
    bool sized = false;
    const uint64_t size = FileSize(path, sized);
    if (!sized)
        return DiscoveryRead::Missing;
    // The size is checked before the file is opened for reading, so a file over the cap costs one attribute query and
    // no allocation at all.
    if (size > kMaxManifestBytes)
        return DiscoveryRead::TooLarge;
    FileHandle file;
    DWORD error = 0;
    if (!OpenForRead(path, file, error))
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? DiscoveryRead::Missing
                                                                              : DiscoveryRead::Refused;
    const DiscoveryRead read = ReadUpTo(file.value, static_cast<size_t>(size), bytes);
    if (read != DiscoveryRead::Ok)
        return read;
    // The file could have grown between the attribute query and the read; the cap is what the caller relies on, so a
    // grown file is refused rather than handed over at a length the parser was not promised.
    if (bytes.size() > kMaxManifestBytes)
        return DiscoveryRead::TooLarge;
    return DiscoveryRead::Ok;
}

DiscoveryRead Win32DiscoveryAccess::ReadFilePrefix(const std::wstring& path, size_t count, std::string& bytes) {
    bytes.clear();
    if (count > kMaxManifestBytes)
        count = kMaxManifestBytes;
    FileHandle file;
    DWORD error = 0;
    if (!OpenForRead(path, file, error))
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? DiscoveryRead::Missing
                                                                              : DiscoveryRead::Refused;
    return ReadUpTo(file.value, count, bytes);
}

bool Win32DiscoveryAccess::ReadRegistryString(DiscoveryHive hive, std::wstring_view key, std::wstring_view name,
                                             std::wstring& value) {
    value.clear();
    HKEY handle = nullptr;
    const std::wstring key_text(key);
    if (RegOpenKeyExW(HiveHandle(hive), key_text.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &handle) != ERROR_SUCCESS)
        return false;
    const std::wstring value_name(name);
    DWORD type = 0;
    DWORD bytes = 0;
    // The size query first, so the value is bounded before it is copied: a store's value is a path, and a value of
    // megabytes is not one.
    LONG status = RegQueryValueExW(handle, value_name.empty() ? nullptr : value_name.c_str(), nullptr, &type, nullptr,
                                   &bytes);
    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes == 0 ||
        bytes > kMaxManifestStringBytes * sizeof(wchar_t)) {
        RegCloseKey(handle);
        return false;
    }
    std::wstring text(bytes / sizeof(wchar_t), L'\0');
    status = RegQueryValueExW(handle, value_name.empty() ? nullptr : value_name.c_str(), nullptr, &type,
                              reinterpret_cast<BYTE*>(text.data()), &bytes);
    RegCloseKey(handle);
    if (status != ERROR_SUCCESS)
        return false;
    text.resize(bytes / sizeof(wchar_t));
    while (!text.empty() && text.back() == L'\0')
        text.pop_back();
    if (type == REG_EXPAND_SZ) {
        // An installer may write %ProgramFiles% into its own path; expanding it here keeps every reader from having to
        // know that, and an expansion that does not fit is refused rather than truncated.
        std::wstring expanded(32768, L'\0');
        const DWORD needed = ExpandEnvironmentStringsW(text.c_str(), expanded.data(),
                                                       static_cast<DWORD>(expanded.size()));
        if (needed == 0 || needed > expanded.size())
            return false;
        expanded.resize(needed - 1);
        text = std::move(expanded);
    }
    value = std::move(text);
    return true;
}

bool Win32DiscoveryAccess::ListRegistrySubkeys(DiscoveryHive hive, std::wstring_view key,
                                               std::vector<std::wstring>& names) {
    names.clear();
    HKEY handle = nullptr;
    const std::wstring key_text(key);
    if (RegOpenKeyExW(HiveHandle(hive), key_text.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &handle) != ERROR_SUCCESS)
        return false;
    for (DWORD index = 0;; ++index) {
        constexpr size_t kSubkeyNameChars = 512;
        wchar_t buffer[kSubkeyNameChars] = {};
        DWORD length = static_cast<DWORD>(kSubkeyNameChars - 1);
        const LONG status = RegEnumKeyExW(handle, index, buffer, &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS)
            break;
        if (status != ERROR_SUCCESS) {
            // A key whose enumeration fails part-way is reported as a failure: a later reader must not believe it saw
            // every install when it saw only the first few.
            names.clear();
            RegCloseKey(handle);
            return false;
        }
        names.emplace_back(buffer, length);
    }
    RegCloseKey(handle);
    return true;
}

std::wstring Win32DiscoveryAccess::KnownFolder(DiscoveryFolder folder) {
    // One folder today, and the switch keeps a second one from being added with a default that silently answers
    // ProgramData for it.
    switch (folder) {
        case DiscoveryFolder::ProgramData:
            break;
    }
    // The environment value rather than SHGetKnownFolderPath: the agent is started by the tray with the desktop user's
    // own environment, so this is the folder that user's installers wrote into, and it avoids a shell32 dependency in
    // a unit that otherwise needs only kernel32 and advapi32. A machine whose ProgramData is relocated advertises the
    // moved folder in this value too, which is why the value is preferred over joining a drive.
    DWORD length = GetEnvironmentVariableW(L"ProgramData", nullptr, 0);
    if (length > 1) {
        std::wstring value(length, L'\0');
        const DWORD copied = GetEnvironmentVariableW(L"ProgramData", value.data(), length);
        if (copied > 0 && copied < length) {
            value.resize(copied);
            return value;
        }
    }
    wchar_t windows[MAX_PATH] = {};
    const UINT written = GetWindowsDirectoryW(windows, MAX_PATH);
    if (written == 0 || written >= MAX_PATH)
        return {};
    std::wstring drive(windows);
    const size_t separator = drive.find(L'\\');
    if (separator == std::wstring::npos)
        return {};
    return drive.substr(0, separator) + L"\\ProgramData";
}

}  // namespace ce::frontend::agent

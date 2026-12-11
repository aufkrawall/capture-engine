// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// A synthetic machine for the discovery suites (plan slice 1C, item 7).
//
// The scan reads two kinds of thing: files below a launcher's folders and strings under a registry key. The registry
// half is scripted here rather than written to the real one, because a test that wrote an `EA Games` key would change
// the machine it runs on and would fail on a build agent that has one. The file half is real: a launcher's tree is
// laid out in a temporary directory, and every read and listing goes through the real Win32DiscoveryAccess. That is
// what makes the depth limit, the reparse points, the file sizes and the 2 MiB cap in these tests the code's own
// behaviour rather than a mock's, and it is why a junction here is a real junction.
//
// Absolute paths keep their Windows shape - a test writes `C:\Games\Foo` and reads it back as that - and only the
// drive root is redirected into the scratch directory. A reader therefore builds exactly the paths it builds in
// production, and a fixture reads like the machine it stands for.

#include <windows.h>
#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cwctype>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/discovery_access.h"
#include "frontend/agent/discovery_scan.h"
#include "scoped_test_directory.h"

namespace ce::test_discovery {

// The real reader, rooted at a scratch directory: `C:\Games\Foo` is answered from `<root>\C\Games\Foo`.
class FakeDiscoveryAccess final : public ce::frontend::agent::DiscoveryAccess {
public:
    explicit FakeDiscoveryAccess(const std::filesystem::path& root) : root_(root) {
        std::error_code ignored;
        std::filesystem::create_directories(root_, ignored);
    }

    // The scratch path an absolute Windows path stands for. Empty when the path is not one this machine can hold,
    // which the readers treat as a missing file rather than as a path of their own invention.
    std::filesystem::path MapPath(std::wstring_view path) const {
        if (path.size() < 3)
            return {};
        const wchar_t drive = path[0];
        const bool letter = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
        if (!letter || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/'))
            return {};
        std::filesystem::path mapped = root_ / std::wstring(1, static_cast<wchar_t>(towupper(drive)));
        // The drive becomes one folder name under the root and the rest keeps its own components, so `C:\Games\A B`
        // is `<root>\C\Games\A B`: the path a reader built, with the spaces and the case it used.
        std::wstring component;
        for (const wchar_t character : std::wstring(path.substr(3)) + L"\\") {
            if (character != L'\\' && character != L'/') {
                component.push_back(character);
                continue;
            }
            if (!component.empty()) {
                mapped /= component;
                component.clear();
            }
        }
        return mapped;
    }

    void MakeDirectory(const std::wstring& path) {
        const std::filesystem::path mapped = MapPath(path);
        std::error_code ignored;
        if (!mapped.empty())
            std::filesystem::create_directories(mapped, ignored);
    }

    // Writes one file, creating its folders. The bytes are exactly what a parser will see.
    void Write(const std::wstring& path, std::string_view bytes) {
        const std::filesystem::path mapped = MapPath(path);
        if (mapped.empty())
            return;
        std::error_code ignored;
        std::filesystem::create_directories(mapped.parent_path(), ignored);
        std::ofstream stream(mapped, std::ios::binary | std::ios::trunc);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    // Writes a file of `size` bytes that begins like a PE image, which is what the last ranking rule proves.
    void WritePeImage(const std::wstring& path, size_t size) {
        std::string bytes(std::max<size_t>(size, 0x100), '\0');
        bytes[0] = 'M';
        bytes[1] = 'Z';
        const uint32_t lfanew = 0x80;
        std::memcpy(bytes.data() + 0x3c, &lfanew, sizeof(lfanew));
        bytes[0x80] = 'P';
        bytes[0x81] = 'E';
        Write(path, bytes);
    }

    // A junction to `target`: a directory on Windows that is a reparse point, so the reader must report it as one
    // without needing a privilege the test user may not have.
    bool MakeJunction(const std::wstring& link, const std::wstring& target) {
        const std::filesystem::path link_path = MapPath(link);
        const std::filesystem::path target_path = MapPath(target);
        if (link_path.empty() || target_path.empty())
            return false;
        std::error_code ignored;
        std::filesystem::create_directories(link_path, ignored);
        struct MountPoint {
            DWORD tag;
            WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
            wchar_t names[1];
        };
        const std::wstring substitute = L"\\??\\" + target_path.wstring();
        const std::wstring print_name = target_path.wstring();
        const size_t bytes =
            offsetof(MountPoint, names) + (substitute.size() + print_name.size() + 2) * sizeof(wchar_t);
        std::vector<uint64_t> storage((bytes + 7) / 8);
        auto* point = reinterpret_cast<MountPoint*>(storage.data());
        point->tag = IO_REPARSE_TAG_MOUNT_POINT;
        point->length = static_cast<WORD>(bytes - 8);
        point->substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
        point->printOffset = static_cast<WORD>(point->substituteLength + sizeof(wchar_t));
        point->printLength = static_cast<WORD>(print_name.size() * sizeof(wchar_t));
        std::memcpy(point->names, substitute.c_str(), point->substituteLength + sizeof(wchar_t));
        std::memcpy(reinterpret_cast<BYTE*>(point->names) + point->printOffset, print_name.c_str(),
                    point->printLength + sizeof(wchar_t));
        const HANDLE directory =
            CreateFileW(link_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (directory == INVALID_HANDLE_VALUE)
            return false;
        DWORD written = 0;
        const BOOL ok = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, point, static_cast<DWORD>(bytes), nullptr,
                                        0, &written, nullptr);
        CloseHandle(directory);
        return ok != FALSE;
    }

    // The registry scripts. A value is a `(hive, key, name)` triple; a subkey marks a key as present even when it has
    // no values, which is how a launcher with an empty install root looks.
    void SetRegistryValue(ce::frontend::agent::DiscoveryHive hive, const std::wstring& key, const std::wstring& name,
                          const std::wstring& value) {
        values_[KeyOf(hive, key)][name] = value;
    }

    void AddRegistrySubkey(ce::frontend::agent::DiscoveryHive hive, const std::wstring& key,
                           const std::wstring& subkey) {
        std::vector<std::wstring>& names = subkeys_[KeyOf(hive, key)];
        if (std::find(names.begin(), names.end(), subkey) == names.end())
            names.push_back(subkey);
    }

    void SetProgramData(const std::wstring& path) { program_data_ = path; }
    void SetLocalAppData(const std::wstring& path) { local_app_data_ = path; }

    bool ListDirectory(const std::wstring& path, std::vector<ce::frontend::agent::DiscoveryEntry>& entries) override {
        const std::filesystem::path mapped = MapPath(path);
        if (mapped.empty())
            return false;
        return access_.ListDirectory(mapped.wstring(), entries);
    }

    ce::frontend::agent::DiscoveryRead ReadFile(const std::wstring& path, std::string& bytes) override {
        const std::filesystem::path mapped = MapPath(path);
        if (mapped.empty())
            return ce::frontend::agent::DiscoveryRead::Missing;
        return access_.ReadFile(mapped.wstring(), bytes);
    }

    ce::frontend::agent::DiscoveryRead ReadFilePrefix(const std::wstring& path, size_t count,
                                                      std::string& bytes) override {
        const std::filesystem::path mapped = MapPath(path);
        if (mapped.empty())
            return ce::frontend::agent::DiscoveryRead::Missing;
        return access_.ReadFilePrefix(mapped.wstring(), count, bytes);
    }

    bool ReadRegistryString(ce::frontend::agent::DiscoveryHive hive, std::wstring_view key, std::wstring_view name,
                            std::wstring& value) override {
        const auto values = values_.find(KeyOf(hive, std::wstring(key)));
        if (values == values_.end())
            return false;
        const auto entry = values->second.find(std::wstring(name));
        if (entry == values->second.end())
            return false;
        value = entry->second;
        return true;
    }

    bool ListRegistrySubkeys(ce::frontend::agent::DiscoveryHive hive, std::wstring_view key,
                             std::vector<std::wstring>& names) override {
        const auto found = subkeys_.find(KeyOf(hive, std::wstring(key)));
        if (found == subkeys_.end())
            return false;
        names = found->second;
        return true;
    }

    std::wstring KnownFolder(ce::frontend::agent::DiscoveryFolder folder) override {
        return folder == ce::frontend::agent::DiscoveryFolder::LocalAppData ? local_app_data_ : program_data_;
    }

private:
    struct RegistryKey {
        ce::frontend::agent::DiscoveryHive hive;
        std::wstring key;

        bool operator<(const RegistryKey& other) const {
            if (hive != other.hive)
                return static_cast<int>(hive) < static_cast<int>(other.hive);
            return key < other.key;
        }
    };

    static RegistryKey KeyOf(ce::frontend::agent::DiscoveryHive hive, const std::wstring& key) {
        return RegistryKey{hive, key};
    }

    std::filesystem::path root_;
    ce::frontend::agent::Win32DiscoveryAccess access_;
    std::map<RegistryKey, std::map<std::wstring, std::wstring>> values_;
    std::map<RegistryKey, std::vector<std::wstring>> subkeys_;
    std::wstring program_data_;
    std::wstring local_app_data_;
};

// A scratch machine with its own directory, removed when the test ends.
class DiscoveryFixture : public ::testing::Test {
protected:
    void SetUp() override {
        directory_ = std::make_unique<ce::test_support::ScopedTestDirectory>("discovery");
        access_ = std::make_unique<FakeDiscoveryAccess>(directory_->path());
        access_->SetProgramData(L"C:\\ProgramData");
        access_->SetLocalAppData(L"C:\\LocalAppData");
    }

    FakeDiscoveryAccess& access() { return *access_; }

    // The default options: a generous budget and no clock, which is what the launcher suites want unless they are
    // testing the budget itself.
    ce::frontend::agent::DiscoveryScanOptions Options() const { return {}; }

private:
    std::unique_ptr<ce::test_support::ScopedTestDirectory> directory_;
    std::unique_ptr<FakeDiscoveryAccess> access_;
};

// A PE image's bytes, for a test that writes one itself. Kept here beside WritePeImage so the two agree.
inline std::string PeImage(size_t size) {
    std::string bytes(std::max<size_t>(size, 0x100), '\0');
    bytes[0] = 'M';
    bytes[1] = 'Z';
    const uint32_t lfanew = 0x80;
    std::memcpy(bytes.data() + 0x3c, &lfanew, sizeof(lfanew));
    bytes[0x80] = 'P';
    bytes[0x81] = 'E';
    return bytes;
}

}  // namespace ce::test_discovery

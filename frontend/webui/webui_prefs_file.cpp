// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_prefs_file.h"

#include <windows.h>

#include <cstdio>

namespace ce::frontend::webui {
namespace {

constexpr size_t kMaxPreferencesBytes = 8192;

std::wstring Widen(const std::string& text) {
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string Narrow(const std::wstring& text) {
    if (text.empty())
        return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                           nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string narrow(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(), length, nullptr,
                        nullptr);
    return narrow;
}

}  // namespace

std::string DefaultPreferencesDirectory() {
    // LOCALAPPDATA is the per-user roaming-free location Windows gives every account, which is where a
    // throwaway view preference belongs. A profile without it falls back to the working directory.
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(std::size(buffer)));
    std::wstring directory;
    if (length > 0 && length < std::size(buffer))
        directory.assign(buffer, length);
    else
        directory = L".";
    directory.append(L"\\CaptureEngine");
    return Narrow(directory);
}

class FilePreferencesStore final : public PreferencesStore {
public:
    explicit FilePreferencesStore(std::string directory) : directory_(std::move(directory)) {}

    bool Load(UiPreferences& out) override {
        const std::wstring path = Widen(Path());
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            out = UiPreferences{};
            return false;
        }
        std::string document;
        char chunk[1024];
        DWORD read = 0;
        while (document.size() < kMaxPreferencesBytes) {
            if (!ReadFile(file, chunk, sizeof(chunk), &read, nullptr) || read == 0)
                break;
            document.append(chunk, read);
        }
        CloseHandle(file);
        bool valid = true;
        if (!ParseUiPreferences(document, out, valid) || !valid) {
            out = UiPreferences{};
            return false;
        }
        return true;
    }

    bool Save(const UiPreferences& prefs) override {
        const std::string document = SerializeUiPreferences(prefs);
        const std::wstring path = Widen(Path());
        const std::wstring temporary = path + L".tmp";
        CreateDirectoryW(Widen(directory_).c_str(), nullptr);
        const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;
        DWORD written = 0;
        const bool ok = WriteFile(file, document.data(), static_cast<DWORD>(document.size()), &written, nullptr) &&
                        written == document.size();
        CloseHandle(file);
        if (!ok) {
            DeleteFileW(temporary.c_str());
            return false;
        }
        // Replace in one step: a reader either sees the old document or the new one, never a prefix.
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(temporary.c_str());
            return false;
        }
        return true;
    }

private:
    std::string Path() const { return directory_ + "\\webui_prefs.json"; }

    std::string directory_;
};

std::unique_ptr<PreferencesStore> MakeFilePreferencesStore(std::string directory) {
    if (directory.empty())
        directory = DefaultPreferencesDirectory();
    CreateDirectoryW(Widen(directory).c_str(), nullptr);
    return std::make_unique<FilePreferencesStore>(std::move(directory));
}

}  // namespace ce::frontend::webui

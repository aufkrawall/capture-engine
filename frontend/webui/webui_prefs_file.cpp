// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_prefs_file.h"

#include <windows.h>

#include <cstdio>

#include "frontend/app/log_change_gate.h"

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
    FilePreferencesStore(std::string directory, PreferencesLog log)
        : directory_(std::move(directory)), log_(std::move(log)) {}

    bool Load(UiPreferences& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return LoadLocked(out);
    }

    bool Save(const UiPreferences& prefs) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return SaveLocked(prefs);
    }

    bool Update(const std::function<bool(UiPreferences&)>& mutator) override {
        std::lock_guard<std::mutex> lock(mutex_);
        UiPreferences prefs;
        if (!LoadLocked(prefs))
            prefs = UiPreferences{};
        if (!mutator(prefs))
            return true;
        return SaveLocked(prefs);
    }

private:
    bool LoadLocked(UiPreferences& out) {
        const std::wstring path = Widen(Path());
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            // No file yet is the first run, not a failure: the defaults are what the page should show.
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                Failed(read_, "open", error);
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
        if (!ParseUiPreferencesFromDisk(document, out, valid) || !valid) {
            // A hand-edited or truncated file: the page shows the defaults, and the next change rewrites it.
            Failed(read_, "not a valid preferences document", 0);
            out = UiPreferences{};
            return false;
        }
        Succeeded(read_);
        return true;
    }

    bool SaveLocked(const UiPreferences& prefs) {
        const std::string document = SerializeUiPreferencesForDisk(prefs);
        const std::wstring path = Widen(Path());
        const std::wstring temporary = path + L".tmp";
        CreateDirectoryW(Widen(directory_).c_str(), nullptr);
        const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            Failed(write_, "create", GetLastError());
            return false;
        }
        DWORD written = 0;
        const bool ok = WriteFile(file, document.data(), static_cast<DWORD>(document.size()), &written, nullptr) &&
                        written == document.size();
        const DWORD write_error = ok ? 0 : GetLastError();
        CloseHandle(file);
        if (!ok) {
            DeleteFileW(temporary.c_str());
            Failed(write_, "write", write_error);
            return false;
        }
        // Replace in one step: a reader either sees the old document or the new one, never a prefix.
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD error = GetLastError();
            DeleteFileW(temporary.c_str());
            Failed(write_, "replace", error);
            return false;
        }
        Succeeded(write_);
        return true;
    }

    // One direction (read or write): its name in the log and the shared gate, and whether its last attempt failed.
    struct Direction {
        const char* name;
        bool failing = false;
    };

    std::string Path() const { return directory_ + "\\webui_prefs.json"; }

    // The page answers a failed save with its own message; the log says which step failed and with which Win32
    // error, once per distinct failure: a theme toggle on a read-only profile must not write a line per click.
    void Failed(Direction& direction, const char* step, DWORD error) {
        direction.failing = true;
        std::string detail = step;
        if (error != 0)
            detail += ", error " + std::to_string(error);
        if (const ::ce::frontend::ChangeGate::Verdict verdict = gate_.Observe(direction.name, detail)) {
            if (log_)
                log_(1, std::string("[WebUI] prefs ") + direction.name + " failed (" + detail + ")" +
                            ::ce::frontend::SuppressedNote(verdict.suppressed));
        }
    }

    void Succeeded(Direction& direction) {
        if (!direction.failing)
            return;
        direction.failing = false;
        const ::ce::frontend::ChangeGate::Verdict verdict = gate_.Observe(direction.name, "ok");
        if (log_)
            log_(0, std::string("[WebUI] prefs ") + direction.name + " works again" +
                        ::ce::frontend::SuppressedNote(verdict.suppressed));
    }

    std::mutex mutex_;
    std::string directory_;
    PreferencesLog log_;
    ::ce::frontend::ChangeGate gate_;
    Direction read_{"read"};
    Direction write_{"write"};
};

std::unique_ptr<PreferencesStore> MakeFilePreferencesStore(std::string directory, PreferencesLog log) {
    if (directory.empty())
        directory = DefaultPreferencesDirectory();
    CreateDirectoryW(Widen(directory).c_str(), nullptr);
    return std::make_unique<FilePreferencesStore>(std::move(directory), std::move(log));
}

}  // namespace ce::frontend::webui

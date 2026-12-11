#include "settings_file_writer.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <utility>

namespace ce::runtime {
namespace {

constexpr size_t kIoChunkBytes = 1024 * 1024;
constexpr size_t kMaxJournalBytes = 16 * 1024 * 1024;  // the loader's own bound on config.ini

// FNV-1a over the case-folded path: one journal per target, the same name for every spelling of one path.
std::wstring JournalName(const std::wstring& target) {
    uint64_t hash = 14695981039346656037ull;
    for (const wchar_t raw : target) {
        const wchar_t folded = static_cast<wchar_t>(std::towlower(raw == L'/' ? L'\\' : raw));
        hash ^= static_cast<uint64_t>(folded);
        hash *= 1099511628211ull;
    }
    wchar_t name[48];
    swprintf(name, sizeof(name) / sizeof(name[0]), L"config-%016llx.undo", static_cast<unsigned long long>(hash));
    return name;
}

// Writes all of `text` through `file` from its current position. False with the error in `error`.
bool WriteAll(HANDLE file, std::string_view text, DWORD& error) {
    size_t done = 0;
    while (done < text.size()) {
        const DWORD want = static_cast<DWORD>(std::min(text.size() - done, kIoChunkBytes));
        DWORD wrote = 0;
        if (!WriteFile(file, text.data() + done, want, &wrote, nullptr) || wrote != want) {
            error = GetLastError();
            return false;
        }
        done += wrote;
    }
    return true;
}

// A whole new file (CREATE_ALWAYS), flushed. False with the error in `error`.
bool WriteNewFile(const std::wstring& path, std::string_view text, DWORD& error) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return false;
    }
    bool ok = WriteAll(file, text, error);
    if (ok && !FlushFileBuffers(file)) {
        error = GetLastError();
        ok = false;
    }
    CloseHandle(file);
    return ok;
}

enum class Rewrite { Done, NotOpened, Torn };

// Overwrites the existing `path` through its own handle: only the file's rights are needed, never the folder's. The
// file is written from its start, cut to the new length and flushed. NotOpened leaves it untouched; Torn means the
// write began and did not finish.
Rewrite RewriteInPlace(const std::wstring& path, std::string_view text, DWORD& error) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return Rewrite::NotOpened;
    }
    bool ok = WriteAll(file, text, error);
    if (ok && !SetEndOfFile(file)) {
        error = GetLastError();
        ok = false;
    }
    if (ok && !FlushFileBuffers(file)) {
        error = GetLastError();
        ok = false;
    }
    CloseHandle(file);
    return ok ? Rewrite::Done : Rewrite::Torn;
}

// True when the target was created after the journal was last written: the file the interrupted rewrite tore is gone
// and another one took its name (setup's settings reset, a copy the user put there), so there is nothing to undo.
bool TargetReplacedSince(const std::wstring& journal, const std::wstring& target) {
    WIN32_FILE_ATTRIBUTE_DATA journalData{};
    WIN32_FILE_ATTRIBUTE_DATA targetData{};
    return GetFileAttributesExW(journal.c_str(), GetFileExInfoStandard, &journalData) &&
           GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &targetData) &&
           CompareFileTime(&targetData.ftCreationTime, &journalData.ftLastWriteTime) > 0;
}

bool ReadJournal(const std::wstring& path, std::string& bytes, DWORD& error) {
    bytes.clear();
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
              static_cast<uint64_t>(size.QuadPart) <= kMaxJournalBytes;
    if (!ok)
        error = ERROR_FILE_TOO_LARGE;
    if (ok) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        size_t done = 0;
        while (ok && done < bytes.size()) {
            const DWORD want = static_cast<DWORD>(std::min(bytes.size() - done, kIoChunkBytes));
            DWORD got = 0;
            ok = ReadFile(file, bytes.data() + done, want, &got, nullptr) != FALSE && got != 0;
            if (!ok)
                error = GetLastError();
            done += got;
        }
    }
    CloseHandle(file);
    return ok;
}

}  // namespace

SettingsFileWriter::SettingsFileWriter(std::wstring target, std::wstring journalDirectory)
    : target_(std::move(target)) {
    if (journalDirectory.empty())
        journalDirectory = DefaultJournalDirectory();
    if (!journalDirectory.empty())
        journal_ = (std::filesystem::path(journalDirectory) / JournalName(target_)).wstring();
}

std::wstring SettingsFileWriter::DefaultJournalDirectory() {
    PWSTR localAppData = nullptr;
    std::wstring directory;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &localAppData)) && localAppData)
        directory = (std::filesystem::path(localAppData) / L"CaptureEngine" / L"settings-journal").wstring();
    if (localAppData)
        CoTaskMemFree(localAppData);
    return directory;
}

SettingsWriteResult SettingsFileWriter::Write(std::string_view text, std::string_view previous) const {
    SettingsWriteResult result;
    const std::wstring temp = target_ + L".tmp-" + std::to_wstring(GetCurrentProcessId());
    DWORD error = ERROR_SUCCESS;
    if (WriteNewFile(temp, text, error)) {
        if (MoveFileExW(temp.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            result.route = SettingsWriteRoute::Replaced;
            return result;
        }
        result.error = GetLastError();
        DeleteFileW(temp.c_str());
        return result;
    }
    DeleteFileW(temp.c_str());
    if (error != ERROR_ACCESS_DENIED) {
        result.error = error;
        return result;
    }

    // The folder takes no new file. The journal is written first, so an interruption can be undone.
    std::error_code ignored;
    if (!journal_.empty()) {
        std::filesystem::create_directories(std::filesystem::path(journal_).parent_path(), ignored);
        DWORD journalError = ERROR_SUCCESS;
        result.journaled = WriteNewFile(journal_, previous, journalError);
    }
    DWORD rewriteError = ERROR_SUCCESS;
    const Rewrite rewrite = RewriteInPlace(target_, text, rewriteError);
    if (rewrite == Rewrite::Done) {
        if (result.journaled)
            DeleteFileW(journal_.c_str());
        result.route = SettingsWriteRoute::RewrittenInPlace;
        result.error = error;
        return result;
    }
    // A torn rewrite is undone at once when the previous text can be written back; otherwise the journal stays and
    // the next start undoes it.
    DWORD undoError = ERROR_SUCCESS;
    const bool undone = rewrite == Rewrite::NotOpened || RewriteInPlace(target_, previous, undoError) == Rewrite::Done;
    if (result.journaled && undone)
        DeleteFileW(journal_.c_str());
    result.journaled = false;
    result.error = rewriteError;
    return result;
}

SettingsRecovery SettingsFileWriter::RecoverInterrupted() const {
    SettingsRecovery recovery;
    if (journal_.empty() || GetFileAttributesW(journal_.c_str()) == INVALID_FILE_ATTRIBUTES)
        return recovery;
    recovery.found = true;
    if (TargetReplacedSince(journal_, target_)) {
        DeleteFileW(journal_.c_str());
        return recovery;
    }
    std::string previous;
    DWORD error = ERROR_SUCCESS;
    if (!ReadJournal(journal_, previous, error)) {
        recovery.error = error;
        return recovery;
    }
    const Rewrite rewrite = RewriteInPlace(target_, previous, error);
    // A target that is gone has nothing to undo: the journal describes a file that no longer exists.
    if (rewrite == Rewrite::Done || (rewrite == Rewrite::NotOpened && error == ERROR_FILE_NOT_FOUND)) {
        DeleteFileW(journal_.c_str());
        recovery.restored = rewrite == Rewrite::Done;
        return recovery;
    }
    recovery.error = error;
    return recovery;
}

}  // namespace ce::runtime

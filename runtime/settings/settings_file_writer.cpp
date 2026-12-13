#include "settings_file_writer.h"

#include "common/ipc/elevation_windows.h"
#include "common/platform/user_editable_access.h"

#include <aclapi.h>
#include <shlobj.h>
#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace ce::runtime {
namespace {

constexpr size_t kIoChunkBytes = 1024 * 1024;
constexpr size_t kMaxJournalBytes = 16 * 1024 * 1024;  // the loader's own bound on config.ini
constexpr unsigned kMaxTempAttempts = 16;

struct LocalGuard {
    void* ptr = nullptr;
    ~LocalGuard() {
        if (ptr)
            LocalFree(ptr);
    }
    LocalGuard() = default;
    explicit LocalGuard(void* p) : ptr(p) {}
    LocalGuard(const LocalGuard&) = delete;
    LocalGuard& operator=(const LocalGuard&) = delete;
};

struct TargetDacl {
    LocalGuard descriptor;
    PACL dacl = nullptr;
    bool exists = false;
    bool valid = false;
    bool protectedDacl = false;
    bool hasExplicitAces = false;
};

bool IsDeniedAceType(BYTE aceType) {
    return aceType == ACCESS_DENIED_ACE_TYPE || aceType == ACCESS_DENIED_OBJECT_ACE_TYPE ||
           aceType == ACCESS_DENIED_CALLBACK_ACE_TYPE || aceType == ACCESS_DENIED_CALLBACK_OBJECT_ACE_TYPE;
}

// Reads the target's DACL through a no-follow handle. Missing files leave `exists == false`; existing files whose DACL
// cannot be read (e.g. an explicit DENY blocking READ_CONTROL, a reparse point, or a volume without ACLs) leave
// `exists == true` and `valid == false`.
void ReadTargetDacl(const std::wstring& target, TargetDacl& out) {
    ce::elevation::Handle handle(CreateFileW(target.c_str(), READ_CONTROL,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle) {
        const DWORD error = GetLastError();
        out.exists = (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND);
        return;
    }
    out.exists = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle.Get(), &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return;
    PSECURITY_DESCRIPTOR rawSd = nullptr;
    PACL dacl = nullptr;
    if (GetSecurityInfo(handle.Get(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
                        &rawSd) != ERROR_SUCCESS)
        return;
    out.descriptor.ptr = rawSd;
    out.dacl = dacl;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (GetSecurityDescriptorControl(rawSd, &control, &revision) != FALSE)
        out.protectedDacl = (control & SE_DACL_PROTECTED) != 0;
    if (dacl) {
        for (DWORD i = 0; i < dacl->AceCount; ++i) {
            ACE_HEADER* header = nullptr;
            if (GetAce(dacl, i, reinterpret_cast<void**>(&header)) && (header->AceFlags & INHERITED_ACE) == 0) {
                out.hasExplicitAces = true;
                break;
            }
        }
    }
    out.valid = true;
}

// Copies the target's explicit ACEs (or protected DACL) onto `tempHandle` while keeping `tempHandle`'s own inherited
// ACEs from the parent directory. Applied purely through open handles so no link can be followed.
DWORD ApplyTargetDacl(HANDLE tempHandle, const TargetDacl& targetDacl) {
    if (!targetDacl.valid)
        return ERROR_SUCCESS;
    if (targetDacl.protectedDacl) {
        return SetSecurityInfo(tempHandle, SE_FILE_OBJECT,
                               DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                               targetDacl.dacl, nullptr);
    }
    if (!targetDacl.hasExplicitAces || !targetDacl.dacl)
        return ERROR_SUCCESS;

    PACL tempDacl = nullptr;
    PSECURITY_DESCRIPTOR rawTempSd = nullptr;
    const DWORD getStatus = GetSecurityInfo(tempHandle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                            &tempDacl, nullptr, &rawTempSd);
    LocalGuard tempSd(rawTempSd);
    if (getStatus != ERROR_SUCCESS)
        return getStatus;

    DWORD aclSize = sizeof(ACL);
    for (DWORD i = 0; i < targetDacl.dacl->AceCount; ++i) {
        ACE_HEADER* header = nullptr;
        if (GetAce(targetDacl.dacl, i, reinterpret_cast<void**>(&header)) && (header->AceFlags & INHERITED_ACE) == 0)
            aclSize += header->AceSize;
    }
    if (tempDacl) {
        for (DWORD i = 0; i < tempDacl->AceCount; ++i) {
            ACE_HEADER* header = nullptr;
            if (GetAce(tempDacl, i, reinterpret_cast<void**>(&header)) && (header->AceFlags & INHERITED_ACE) != 0)
                aclSize += header->AceSize;
        }
    }
    const DWORD revision =
        tempDacl ? std::max<DWORD>(targetDacl.dacl->AclRevision, tempDacl->AclRevision) : targetDacl.dacl->AclRevision;
    std::vector<DWORD> storage((aclSize + sizeof(DWORD) - 1) / sizeof(DWORD), 0);
    auto* merged = reinterpret_cast<PACL>(storage.data());
    if (!InitializeAcl(merged, aclSize, revision))
        return GetLastError();

    // Canonical Windows DACL order: explicit denies, explicit allows/others, then parent-inherited ACEs.
    for (int pass = 0; pass < 2; ++pass) {
        const bool wantDenied = (pass == 0);
        for (DWORD i = 0; i < targetDacl.dacl->AceCount; ++i) {
            ACE_HEADER* header = nullptr;
            if (!GetAce(targetDacl.dacl, i, reinterpret_cast<void**>(&header)) ||
                (header->AceFlags & INHERITED_ACE) != 0 || IsDeniedAceType(header->AceType) != wantDenied)
                continue;
            if (!AddAce(merged, revision, MAXDWORD, header, header->AceSize))
                return GetLastError();
        }
    }
    if (tempDacl) {
        for (DWORD i = 0; i < tempDacl->AceCount; ++i) {
            ACE_HEADER* header = nullptr;
            if (!GetAce(tempDacl, i, reinterpret_cast<void**>(&header)) || (header->AceFlags & INHERITED_ACE) == 0)
                continue;
            if (!AddAce(merged, revision, MAXDWORD, header, header->AceSize))
                return GetLastError();
        }
    }
    return SetSecurityInfo(tempHandle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, merged, nullptr);
}

// In a shared folder that grants BUILTIN\Users read-only access (such as Program Files), an elevated replace restores
// Users Modify when an earlier elevated replace dropped it. Private folders (no Users read ACE), protected DACLs and
// explicit Users/Everyone deny entries are left untouched.
DWORD EnsureSharedFolderUsersEditable(HANDLE tempHandle, bool targetProtected, bool& repaired) {
    if (targetProtected)
        return ERROR_SUCCESS;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR rawSd = nullptr;
    const DWORD status = GetSecurityInfo(tempHandle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                         &dacl, nullptr, &rawSd);
    LocalGuard sd(rawSd);
    if (status != ERROR_SUCCESS || !dacl)
        return ERROR_SUCCESS;

    bool usersCanRead = false;
    bool usersCanWrite = false;
    bool usersDenied = false;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        ACE_HEADER* header = nullptr;
        if (!GetAce(dacl, i, reinterpret_cast<void**>(&header)))
            continue;
        if (header->AceType == ACCESS_DENIED_ACE_TYPE) {
            auto* denied = reinterpret_cast<ACCESS_DENIED_ACE*>(header);
            if (IsWellKnownSid(&denied->SidStart, WinBuiltinUsersSid) ||
                IsWellKnownSid(&denied->SidStart, WinWorldSid))
                usersDenied = true;
        } else if (header->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            auto* allowed = reinterpret_cast<ACCESS_ALLOWED_ACE*>(header);
            if (IsWellKnownSid(&allowed->SidStart, WinBuiltinUsersSid)) {
                const ACCESS_MASK mask = allowed->Mask;
                if ((mask & FILE_GENERIC_READ) == FILE_GENERIC_READ || (mask & (GENERIC_READ | GENERIC_ALL)) != 0)
                    usersCanRead = true;
                if ((mask & FILE_GENERIC_WRITE) == FILE_GENERIC_WRITE || (mask & (GENERIC_WRITE | GENERIC_ALL)) != 0)
                    usersCanWrite = true;
            }
        }
    }
    if (!usersCanWrite && usersCanRead && !usersDenied) {
        const DWORD grantStatus = ce::user_access::GrantUsersModify(tempHandle, false);
        if (grantStatus == ERROR_SUCCESS)
            repaired = true;
        return grantStatus;
    }
    return ERROR_SUCCESS;
}

// Creates a brand-new temporary file beside `target` without following any reparse point. CREATE_NEW ensures the
// caller owns the file (granting READ_CONTROL | WRITE_DAC on NTFS) and never opens a pre-existing link.
ce::elevation::Handle CreateReplacementTemp(const std::wstring& target, bool needWriteDac, std::wstring& tempPath,
                                            DWORD& error) {
    const DWORD access = GENERIC_WRITE | (needWriteDac ? (READ_CONTROL | WRITE_DAC) : 0);
    const std::wstring prefix = target + L".tmp-" + std::to_wstring(GetCurrentProcessId());
    for (unsigned attempt = 0; attempt < kMaxTempAttempts; ++attempt) {
        std::wstring candidate = attempt == 0 ? prefix : (prefix + L"-" + std::to_wstring(attempt));
        ce::elevation::Handle file(CreateFileW(candidate.c_str(), access, 0, nullptr, CREATE_NEW,
                                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (file) {
            tempPath = std::move(candidate);
            error = ERROR_SUCCESS;
            return file;
        }
        error = GetLastError();
        if (error != ERROR_FILE_EXISTS)
            return {};
    }
    return {};
}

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
    : SettingsFileWriter(std::move(target), std::move(journalDirectory), ce::elevation::IsElevated()) {}

SettingsFileWriter::SettingsFileWriter(std::wstring target, std::wstring journalDirectory, bool openToUsers)
    : target_(std::move(target)), openToUsers_(openToUsers) {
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
    TargetDacl targetDacl;
    ReadTargetDacl(target_, targetDacl);
    const bool needWriteDac = openToUsers_ || targetDacl.protectedDacl || targetDacl.hasExplicitAces;

    std::wstring temp;
    DWORD error = ERROR_SUCCESS;
    ce::elevation::Handle tempHandle = CreateReplacementTemp(target_, needWriteDac, temp, error);
    if (tempHandle) {
        bool ok = WriteAll(tempHandle.Get(), text, error);
        if (ok && !FlushFileBuffers(tempHandle.Get())) {
            error = GetLastError();
            ok = false;
        }
        if (ok && needWriteDac) {
            DWORD aclStatus = ApplyTargetDacl(tempHandle.Get(), targetDacl);
            // Only self-heal Users Modify when we know the target's DACL (or no target existed yet): if an existing
            // target refused READ_CONTROL or was a reparse point, never widen the replacement's access blindly.
            if (aclStatus == ERROR_SUCCESS && openToUsers_ && (!targetDacl.exists || targetDacl.valid))
                aclStatus = EnsureSharedFolderUsersEditable(tempHandle.Get(), targetDacl.protectedDacl,
                                                            result.aclRepaired);
            if (aclStatus != ERROR_SUCCESS)
                result.aclError = aclStatus;
        }
        tempHandle.Reset();
        if (ok) {
            if (MoveFileExW(temp.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                result.route = SettingsWriteRoute::Replaced;
                return result;
            }
            result.error = GetLastError();
            DeleteFileW(temp.c_str());
            return result;
        }
        DeleteFileW(temp.c_str());
    }
    if (error != ERROR_ACCESS_DENIED) {
        result.error = error;
        return result;
    }

    // The folder takes no new file. The journal is written first, so an interruption can be undone.
    result.inPlaceAttempted = true;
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

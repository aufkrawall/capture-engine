#include "reserved_capture_output.h"

#include "common/logging/log_privacy.h"
#include "common/logging/logging.h"
#include "common/platform/path_utils.h"

#include <knownfolders.h>
#include <shlobj.h>

#include <atomic>
#include <array>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <limits>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace ce::capture_output {
namespace {

std::atomic<uint64_t> g_outputSequence{1};

OutputNameSeed CurrentSeed() {
    FILETIME fileTime{};
    GetSystemTimePreciseAsFileTime(&fileTime);
    ULARGE_INTEGER ticks{};
    ticks.LowPart = fileTime.dwLowDateTime;
    ticks.HighPart = fileTime.dwHighDateTime;

    OutputNameSeed seed;
    seed.utcMilliseconds = ticks.QuadPart / 10000ull;
    seed.processId = GetCurrentProcessId();
    seed.sequence = g_outputSequence.fetch_add(1, std::memory_order_relaxed);
    return seed;
}

bool IsSafeFilenameComponent(const std::wstring& value, size_t maximumLength, bool allowEmpty) {
    if (value.empty())
        return allowEmpty;
    if (value.size() > maximumLength)
        return false;
    if (value == L"." || value == L"..")
        return false;
    for (wchar_t character : value) {
        if (character < 32 || character == L'<' || character == L'>' || character == L':' ||
            character == L'"' || character == L'/' || character == L'\\' || character == L'|' ||
            character == L'?' || character == L'*') {
            return false;
        }
    }
    return true;
}

std::optional<std::wstring> BuildFilename(const std::wstring& prefix, const std::wstring& extension,
                                          const OutputNameSeed& seed, uint32_t collisionAttempt) {
    std::wstring normalizedExtension = extension;
    if (!normalizedExtension.empty() && normalizedExtension.front() == L'.')
        normalizedExtension.erase(normalizedExtension.begin());
    if (!IsSafeFilenameComponent(prefix, 64, false) || !IsSafeFilenameComponent(normalizedExtension, 16, true) ||
        seed.utcMilliseconds > std::numeric_limits<uint64_t>::max() / 10000ull) {
        return std::nullopt;
    }

    ULARGE_INTEGER ticks{};
    ticks.QuadPart = seed.utcMilliseconds * 10000ull;
    FILETIME fileTime{ticks.LowPart, ticks.HighPart};
    SYSTEMTIME utc{};
    if (!FileTimeToSystemTime(&fileTime, &utc))
        return std::nullopt;
    const unsigned milliseconds = static_cast<unsigned>(seed.utcMilliseconds % 1000ull);

    std::array<wchar_t, 192> buffer{};
    const int written =
        _snwprintf_s(buffer.data(), buffer.size(), _TRUNCATE, L"%ls_%04u%02u%02uT%02u%02u%02u%03uZ_p%lu_s%llu%ls%ls%ls",
                     prefix.c_str(), utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond, milliseconds,
                     static_cast<unsigned long>(seed.processId), static_cast<unsigned long long>(seed.sequence),
                     collisionAttempt == 0 ? L"" : (L"_c" + std::to_wstring(collisionAttempt)).c_str(),
                     normalizedExtension.empty() ? L"" : L".", normalizedExtension.c_str());
    if (written <= 0 || static_cast<size_t>(written) >= buffer.size())
        return std::nullopt;
    return buffer.data();
}

// %VIDEOS% / %DOCUMENTS% are the user's library folders. Unlike
// %USERPROFILE%\Videos they follow a relocated folder (OneDrive, another drive).
// A real environment variable of the same name is not shadowed.
struct KnownFolderToken {
    const wchar_t* token;  // including the percent signs
    const wchar_t* environmentName;
    const KNOWNFOLDERID& folderId;
};

std::wstring ExpandKnownFolderToken(std::wstring value, const KnownFolderToken& spec) {
    const size_t tokenLength = std::wcslen(spec.token);
    const auto isToken = [&](size_t at) {
        return at + tokenLength <= value.size() && _wcsnicmp(value.c_str() + at, spec.token, tokenLength) == 0;
    };

    size_t first = value.find(L'%');
    while (first != std::wstring::npos && !isToken(first))
        first = value.find(L'%', first + 1);
    if (first == std::wstring::npos || GetEnvironmentVariableW(spec.environmentName, nullptr, 0) != 0)
        return value;

    PWSTR known = nullptr;
    const HRESULT result = SHGetKnownFolderPath(spec.folderId, KF_FLAG_DEFAULT, nullptr, &known);
    const std::wstring folder = (SUCCEEDED(result) && known) ? std::wstring(known) : std::wstring();
    CoTaskMemFree(known);
    if (folder.empty())
        return value;

    for (size_t at = first; at != std::wstring::npos; at = value.find(L'%', at)) {
        if (isToken(at)) {
            value.replace(at, tokenLength, folder);
            at += folder.size();
        } else {
            ++at;
        }
    }
    return value;
}

}  // namespace

std::wstring ExpandConfiguredPathReferences(const std::wstring& value) {
    if (value.find(L'%') == std::wstring::npos)
        return value;
    std::wstring expanded = ExpandKnownFolderToken(value, {L"%VIDEOS%", L"VIDEOS", FOLDERID_Videos});
    expanded = ExpandKnownFolderToken(std::move(expanded), {L"%DOCUMENTS%", L"DOCUMENTS", FOLDERID_Documents});
    return ce::path::ExpandEnvironmentReferences(expanded);
}

OutputNameSeed MakeOutputNameSeed() {
    return CurrentSeed();
}

std::wstring RecordingOutputPrefix(const std::string& profileName, const std::wstring& defaultPrefix) {
    if (profileName.empty())
        return defaultPrefix;

    std::wstring wide;
    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, profileName.data(),
                                               static_cast<int>(profileName.size()), nullptr, 0);
    if (wideLength <= 0)
        return defaultPrefix;
    wide.resize(static_cast<size_t>(wideLength));
    MultiByteToWideChar(CP_UTF8, 0, profileName.data(), static_cast<int>(profileName.size()),
                        wide.data(), wideLength);

    size_t start = 0;
    while (start < wide.size() && iswspace(wide[start]))
        ++start;
    if (start >= wide.size())
        return defaultPrefix;

    size_t end = wide.size();
    while (end > start && (iswspace(wide[end - 1]) || wide[end - 1] == L'.'))
        --end;
    if (end <= start)
        return defaultPrefix;

    std::wstring sanitized;
    sanitized.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        const wchar_t ch = wide[i];
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            sanitized.push_back(L'_');
        } else {
            sanitized.push_back(ch);
        }
    }

    constexpr size_t kMaxPrefixLength = 64;
    // A suffix this function appends is part of the final name, so it is reserved out of the same budget:
    // an audio-only or replay prefix must not outgrow the one a recording uses.
    const bool isAudioOnly = (defaultPrefix == L"capture_audio");
    const bool isReplay = (defaultPrefix == L"capture_replay");
    const size_t reservedSuffix = isAudioOnly ? 6 : (isReplay ? 7 : 0);
    const size_t allowedLen = kMaxPrefixLength - reservedSuffix;
    if (sanitized.size() > allowedLen) {
        const bool splitsSurrogatePair = IS_HIGH_SURROGATE(sanitized[allowedLen - 1]);
        sanitized.resize(allowedLen - static_cast<size_t>(splitsSurrogatePair));
        while (!sanitized.empty() && (iswspace(sanitized.back()) || sanitized.back() == L'.'))
            sanitized.pop_back();
    }

    if (sanitized.empty())
        return defaultPrefix;

    if (isAudioOnly)
        return sanitized + L"_audio";
    if (isReplay)
        return sanitized + L"_replay";

    return sanitized;
}

std::filesystem::path GetPackageDirectory() {
    // The binary this code is compiled into (captureengine.exe, cengine.dll or mediaengine.dll) sits in the package;
    // the running executable may be a client's elsewhere (DR-38).
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&GetPackageDirectory), &module)) {
        module = nullptr;
    }
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return std::filesystem::current_path();
    }
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path ResolveCaptureDirectory(const std::string& configuredDirectory,
                                              const std::filesystem::path& executableDirectory) {
    std::filesystem::path directory =
        configuredDirectory.empty() ? executableDirectory / L"captures" : std::filesystem::path(configuredDirectory);
    if (!configuredDirectory.empty()) {
        // %VIDEOS% and %VAR% references (e.g. %VIDEOS%\Capture Engine) are expanded
        // before the relative-path rule so they can name an absolute folder.
        const std::wstring original = directory.wstring();
        const std::wstring expanded = ExpandConfiguredPathReferences(original);
        if (expanded != original) {
            directory = std::filesystem::path(expanded);
        } else if (original.find(L'%') != std::wstring::npos) {
            static std::atomic<uint32_t> s_unresolvedLogCount{0};
            if (s_unresolvedLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
                LogWarn("[Output] Configured capture directory contains an unresolved %%VAR%% reference (configured='%s')",
                        ce::privacy::CollapsePathForLog(configuredDirectory).c_str());
            }
        }
    }
    if (!configuredDirectory.empty() && directory.is_relative()) {
        directory = executableDirectory / directory;
    }
    directory = ce::path::ResolveMappedDrivePath(directory).path;

    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (!error) {
        return directory;
    }

    // A user with an invalid/unwritable [Output] directory must never get
    // recordings in an unexpected location without a diagnostic. Rate-limit
    // the warning so a persistently failing mapped drive cannot spam the log.
    static std::atomic<uint32_t> s_fallbackLogCount{0};
    const uint32_t fallbackIndex = s_fallbackLogCount.fetch_add(1, std::memory_order_relaxed);
    if (fallbackIndex < 4) {
        LogWarn(
            "[Output] Configured capture directory could not be created; using fallback '%ls' "
            "(configured='%s' error=%u). Recordings will be written below the fallback path.",
            (executableDirectory / L"captures").wstring().c_str(),
            ce::privacy::CollapsePathForLog(configuredDirectory).c_str(), static_cast<unsigned>(error.value()));
    } else if (fallbackIndex == 4) {
        LogWarn("[Output] Further capture-directory fallback diagnostics are suppressed for this process");
    }
    const std::filesystem::path fallback = executableDirectory / L"captures";
    error.clear();
    std::filesystem::create_directories(fallback, error);
    return fallback;
}

ReservedCaptureOutput::~ReservedCaptureOutput() {
    Reset();
}

ReservedCaptureOutput::ReservedCaptureOutput(ReservedCaptureOutput&& other) noexcept {
    *this = std::move(other);
}

ReservedCaptureOutput& ReservedCaptureOutput::operator=(ReservedCaptureOutput&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    Reset();
    path_ = std::move(other.path_);
    reservationHandle_ = std::exchange(other.reservationHandle_, INVALID_HANDLE_VALUE);
    identity_ = other.identity_;
    published_ = other.published_;
    inFlightJournal_ = std::move(other.inFlightJournal_);
    other.inFlightJournal_.clear();
    other.identity_ = {};
    other.published_ = true;
    return *this;
}

ReservedCaptureOutput ReservedCaptureOutput::Reserve(const std::filesystem::path& directory, const std::wstring& prefix,
                                                     const std::wstring& extension) {
    return ReserveWithSeed(directory, prefix, extension, CurrentSeed());
}

ReservedCaptureOutput ReservedCaptureOutput::ReserveForTesting(const std::filesystem::path& directory,
                                                               const std::wstring& prefix,
                                                               const std::wstring& extension,
                                                               const OutputNameSeed& seed) {
    return ReserveWithSeed(directory, prefix, extension, seed);
}

ReservedCaptureOutput ReservedCaptureOutput::ReserveWithSeed(const std::filesystem::path& directory,
                                                             const std::wstring& prefix, const std::wstring& extension,
                                                             const OutputNameSeed& seed) {
    ReservedCaptureOutput output;
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        return output;
    }

    constexpr uint32_t kMaximumCollisionAttempts = 1024;
    for (uint32_t attempt = 0; attempt < kMaximumCollisionAttempts; ++attempt) {
        const std::optional<std::wstring> filename = BuildFilename(prefix, extension, seed, attempt);
        if (!filename)
            return output;
        const std::filesystem::path candidate = directory / *filename;
        // A metadata-only (desiredAccess == 0) handle does not participate in
        // Windows delete-share enforcement. Read access plus a share mode without
        // FILE_SHARE_DELETE keeps DeleteFile/ReplaceFile/MoveFile of others out;
        // holding DELETE ourselves admits only opens that share delete (the
        // writer's kWriterShareMode among them), so the final rename and the
        // cleanup through this handle cannot meet a sharing violation.
        HANDLE handle = CreateFileW(candidate.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            output.path_ = candidate;
            output.reservationHandle_ = handle;
            if (!QueryIdentity(handle, output.identity_)) {
                output.Reset();
                return {};
            }
            return output;
        }
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) {
            return output;
        }
    }
    return output;
}

bool ReservedCaptureOutput::QueryIdentity(HANDLE handle, FileIdentity& identity) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        identity = {};
        return false;
    }
    identity.volumeSerial = info.dwVolumeSerialNumber;
    identity.fileIndex = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    identity.valid = true;
    return true;
}

std::string ReservedCaptureOutput::Utf8Path() const {
    const std::wstring wide = path_.wstring();
    if (wide.empty()) {
        return {};
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.c_str(), static_cast<int>(wide.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return path_.string();
    }
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), bytes,
                        nullptr, nullptr);
    return utf8;
}

bool ReservedCaptureOutput::ReleaseToWriter() {
    if (path_.empty() || published_) {
        return false;
    }
    return reservationHandle_ != INVALID_HANDLE_VALUE && CurrentPathMatchesReservation();
}

void ReservedCaptureOutput::Publish() {
    ForgetInFlight();  // a complete file, kept under its current name
    if (reservationHandle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(reservationHandle_);
        reservationHandle_ = INVALID_HANDLE_VALUE;
    }
    published_ = true;
}

void ReservedCaptureOutput::KeepStagingForRecovery() {
    if (reservationHandle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(reservationHandle_);
        reservationHandle_ = INVALID_HANDLE_VALUE;
    }
    inFlightJournal_.clear();
    published_ = true;
}

bool ReservedCaptureOutput::CurrentPathMatchesReservation() const {
    if (path_.empty() || !identity_.valid) {
        return false;
    }
    HANDLE handle =
        CreateFileW(path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    FileIdentity current{};
    const bool queried = QueryIdentity(handle, current);
    CloseHandle(handle);
    return queried && current.valid && current.volumeSerial == identity_.volumeSerial &&
           current.fileIndex == identity_.fileIndex;
}

bool ReservedCaptureOutput::CommitStagingFile(ReservedCaptureOutput& staging) {
    if (&staging == this || published_ || staging.published_ || path_.empty() || staging.path_.empty() ||
        reservationHandle_ == INVALID_HANDLE_VALUE || staging.reservationHandle_ == INVALID_HANDLE_VALUE ||
        !CurrentPathMatchesReservation() || !staging.CurrentPathMatchesReservation()) {
        return false;
    }
    if (!CloseHandle(staging.reservationHandle_)) {
        return false;
    }
    staging.reservationHandle_ = INVALID_HANDLE_VALUE;
    if (!CloseHandle(reservationHandle_)) {
        return false;
    }
    reservationHandle_ = INVALID_HANDLE_VALUE;
    if (!ReplaceFileW(path_.c_str(), staging.path_.c_str(), nullptr, REPLACEFILE_WRITE_THROUGH, nullptr, nullptr)) {
        return false;
    }
    staging.ForgetInFlight();
    ForgetInFlight();
    published_ = true;
    staging.published_ = true;
    return true;
}

bool ReservedCaptureOutput::PublishToNewPath(const std::filesystem::path& directory, const std::wstring& prefix,
                                             const std::wstring& extension) {
    return PublishToNewPathWithSeed(directory, prefix, extension, CurrentSeed());
}

bool ReservedCaptureOutput::PublishToNewPathForTesting(const std::filesystem::path& directory,
                                                       const std::wstring& prefix, const std::wstring& extension,
                                                       const OutputNameSeed& seed) {
    return PublishToNewPathWithSeed(directory, prefix, extension, seed);
}

bool ReservedCaptureOutput::PublishToNewPathWithSeed(const std::filesystem::path& directory,
                                                     const std::wstring& prefix, const std::wstring& extension,
                                                     const OutputNameSeed& seed) {
    if (published_ || path_.empty() || reservationHandle_ == INVALID_HANDLE_VALUE ||
        path_.parent_path() != directory || !CurrentPathMatchesReservation()) {
        SetLastError(ERROR_INVALID_STATE);
        return false;
    }

    constexpr uint32_t kMaximumCollisionAttempts = 1024;
    for (uint32_t attempt = 0; attempt < kMaximumCollisionAttempts; ++attempt) {
        const std::optional<std::wstring> filename = BuildFilename(prefix, extension, seed, attempt);
        if (!filename) {
            SetLastError(ERROR_INVALID_NAME);
            return false;
        }
        const std::filesystem::path candidate = directory / *filename;
        if (RenameThroughReservation(candidate)) {
            ForgetInFlight();
            path_ = candidate;
            CloseHandle(reservationHandle_);
            reservationHandle_ = INVALID_HANDLE_VALUE;
            published_ = true;
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
            SetLastError(error);
            return false;
        }
    }
    SetLastError(ERROR_FILE_EXISTS);
    return false;
}

bool ReservedCaptureOutput::RenameThroughReservation(const std::filesystem::path& target) const {
    // MoveFileEx would open the file again with DELETE access, which any other open that does not share delete
    // refuses; the reservation handle already holds that access, and every open the reservation admitted shares it.
    const std::wstring name = target.wstring();
    const size_t nameBytes = name.size() * sizeof(wchar_t);
    std::vector<unsigned char> buffer(offsetof(FILE_RENAME_INFO, FileName) + nameBytes + sizeof(wchar_t), 0);
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    rename->ReplaceIfExists = FALSE;
    rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(nameBytes);
    std::memcpy(rename->FileName, name.c_str(), nameBytes);
    return SetFileInformationByHandle(reservationHandle_, FileRenameInfo, rename,
                                      static_cast<DWORD>(buffer.size())) != FALSE;
}

bool ReservedCaptureOutput::CleanupOwnedFile() {
    if (published_ || path_.empty() || !identity_.valid) {
        return false;
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    bool removed = false;
    if (reservationHandle_ != INVALID_HANDLE_VALUE) {
        // The reservation handle is the file itself and holds DELETE access: no identity check, no second open that
        // a reader could refuse.
        removed = SetFileInformationByHandle(reservationHandle_, FileDispositionInfo, &disposition,
                                             sizeof(disposition)) != FALSE;
        CloseHandle(reservationHandle_);
        reservationHandle_ = INVALID_HANDLE_VALUE;
    } else {
        HANDLE handle = CreateFileW(path_.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        FileIdentity current{};
        const bool matches = QueryIdentity(handle, current) && current.valid &&
                             current.volumeSerial == identity_.volumeSerial &&
                             current.fileIndex == identity_.fileIndex;
        removed = matches &&
                  SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
        CloseHandle(handle);
    }
    if (removed) {
        // A file that could not be removed keeps its entry: the recovery decides about it once its writer is gone.
        ForgetInFlight();
        path_.clear();
        identity_ = {};
    }
    return removed;
}

bool ReservedCaptureOutput::TrackInFlight(const InFlightJournal& journal) {
    if (published_ || path_.empty() || !journal || !journal.Add(path_))
        return false;
    inFlightJournal_ = journal.Directory();
    return true;
}

void ReservedCaptureOutput::ForgetInFlight() {
    if (inFlightJournal_.empty())
        return;
    InFlightJournal(inFlightJournal_).Remove(path_);
    inFlightJournal_.clear();
}

void ReservedCaptureOutput::Reset() noexcept {
    try {
        if (!published_) {
            CleanupOwnedFile();
        } else if (reservationHandle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(reservationHandle_);
        }
    } catch (...) {
        // Best-effort cleanup must not throw in noexcept Reset.
        (void)0;
    }
    reservationHandle_ = INVALID_HANDLE_VALUE;
    path_.clear();
    identity_ = {};
    published_ = false;
}

}  // namespace ce::capture_output

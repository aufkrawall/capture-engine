// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "output_spool.h"

#include "common/capture/reserved_capture_output.h"
#include "mediaengine/engine/mediaengine.h"
#include "output_file_io.h"

#include <shlobj.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <system_error>

namespace ce::mux {
namespace {

using file_io::ReadExactAt;
using file_io::ReadResult;
using file_io::WriteAllAt;

#if defined(CE_UNIT_TESTS)
constexpr wchar_t kProductFolder[] = L"CaptureEngine_UT";
#else
constexpr wchar_t kProductFolder[] = L"CaptureEngine";
#endif
constexpr wchar_t kSpoolExtension[] = L".spool";
constexpr wchar_t kPlaceNoteExtension[] = L".place";  // UTF-16 text: the whole path of a spool that is elsewhere

constexpr uint32_t kSpoolFileMagic = 0x4C505343u;    // "CPSL"
constexpr uint32_t kSpoolRecordMagic = 0x524C5053u;  // "SPLR"
constexpr size_t kReplayCopyChunkBytes = 256 * 1024;

// Version 1 (up to 0.1.7887) starts its records right behind these 32 bytes; a spool of an earlier version can still
// be waiting for its recovery. Version 2 adds where they start.
struct SpoolFileHeader {
    uint32_t magic = kSpoolFileMagic;
    uint32_t version = 2;
    uint64_t baseFileSize = 0;
    uint64_t logicalFileSize = 0;
    uint32_t finalized = 0;
    uint32_t reserved = 0;
};
constexpr size_t kSpoolHeaderV1Bytes = 32;
static_assert(sizeof(SpoolFileHeader) == kSpoolHeaderV1Bytes, "SpoolFileHeader layout must be 32 bytes");
struct SpoolFileHeaderV2 {
    SpoolFileHeader common;
    uint64_t firstRecord = 0;
};
static_assert(sizeof(SpoolFileHeaderV2) == 40, "SpoolFileHeaderV2 layout must be 40 bytes");
// One whole cluster, so that giving back the space behind it never touches the header.
constexpr uint64_t kFirstRecordOffset = 64 * 1024;

struct SpoolRecordHeader {
    uint32_t magic = kSpoolRecordMagic;
    uint32_t payloadBytes = 0;
    uint64_t targetOffset = 0;
};
static_assert(sizeof(SpoolRecordHeader) == 16, "SpoolRecordHeader layout must be 16 bytes");

ReadResult ReadHeader(HANDLE spool, SpoolFileHeaderV2* header, bool* valid) {
    *valid = false;
    const ReadResult common = ReadExactAt(spool, 0, &header->common, sizeof(header->common));
    if (common != ReadResult::kComplete)
        return common;
    if (header->common.magic != kSpoolFileMagic)
        return common;
    if (header->common.version == 1) {
        header->firstRecord = kSpoolHeaderV1Bytes;
        *valid = true;
        return common;
    }
    if (header->common.version != 2)
        return common;
    const ReadResult first = ReadExactAt(spool, kSpoolHeaderV1Bytes, &header->firstRecord, sizeof(header->firstRecord));
    *valid = first == ReadResult::kComplete && header->firstRecord >= sizeof(SpoolFileHeaderV2);
    return first;
}

uint64_t PathHash(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    std::wstring folded = (ec ? path : absolute).lexically_normal().wstring();
    if (!folded.empty())
        CharLowerBuffW(folded.data(), static_cast<DWORD>(folded.size()));
    uint64_t hash = 1469598103934665603ull;
    for (const wchar_t c : folded) {
        hash ^= static_cast<uint16_t>(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

struct SpoolPlace {
    std::filesystem::path path;  // empty: nobody can say now where the spool is
    bool elsewhere = false;      // a note names it

    // Whether `error` of an open says that there is no spool. A drive that is not connected says so too, but the spool
    // is on it.
    bool IsAbsent(DWORD error) const {
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            return false;
        std::error_code ec;
        return !elsewhere || std::filesystem::is_directory(path.parent_path(), ec);
    }
};

std::filesystem::path PlaceNoteFor(std::filesystem::path spoolPath) {
    return spoolPath.replace_extension(kPlaceNoteExtension);
}

SpoolPlace LocateSpool(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolDirectory) {
    const std::filesystem::path usual = SpoolPathForStaging(stagingPath, spoolDirectory);
    if (usual.empty())
        return {};
    HANDLE note = CreateFileW(PlaceNoteFor(usual).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (note == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return {error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? usual : std::filesystem::path{}};
    }
    LARGE_INTEGER size{};
    std::wstring text;
    bool read = GetFileSizeEx(note, &size) && size.QuadPart > 0 && size.QuadPart <= 0x10000 && size.QuadPart % 2 == 0;
    if (read) {
        text.resize(static_cast<size_t>(size.QuadPart) / sizeof(wchar_t));
        read = ReadExactAt(note, 0, text.data(), text.size() * sizeof(wchar_t)) == ReadResult::kComplete;
    }
    CloseHandle(note);
    // Win32 stops at the first NUL, the path checks below do not: a note with one inside would name one path to them
    // and another, unrelated one to DeleteFileW.
    if (text.find(L'\0') != std::wstring::npos)
        return {};
    const std::filesystem::path path(text);
    // Only ever the spool of this staging file, whatever the note says: it may get deleted.
    if (!read || !path.is_absolute() || path.filename() != usual.filename())
        return {};
    return {path, true};
}

// Why new spools cannot go into `folder`; nullptr when they can.
const char* SpoolFolderProblem(const std::filesystem::path& folder) {
    if (!folder.is_absolute() || folder.native().starts_with(L"\\\\"))
        return "it is not on a drive of this PC";
    const UINT type = GetDriveTypeW(folder.root_path().c_str());
    if (type == DRIVE_REMOTE)
        return "it is on a network drive";
    if (type == DRIVE_NO_ROOT_DIR)
        return "its drive is not connected";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::filesystem::path probe = folder / (L"ce_cache_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                                  std::to_wstring(GetCurrentThreadId()) + L".tmp");
    HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return "it cannot be written";
    CloseHandle(file);
    return nullptr;
}

SpoolReplayResult ReplaySpool(const std::filesystem::path& stagingPath, const SpoolPlace& place,
                              const volatile long* cancel, const std::function<void()>& onProgress,
                              const std::function<void()>& onCommencement) {
    const std::filesystem::path& spoolPath = place.path;
    SpoolReplayResult result;
    const auto end = [&result](SpoolReplayOutcome outcome, std::string detail = {}) {
        result.outcome = outcome;
        result.detail = std::move(detail);
        return result;
    };
    if (stagingPath.empty())
        return end(SpoolReplayOutcome::kNoSpool);
    if (spoolPath.empty())
        return end(SpoolReplayOutcome::kSpoolUnreadable, "nobody can say where the spool is");

    struct HandleGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~HandleGuard() {
            Reset();
        }
        void Reset() {
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    };
    HandleGuard spool{CreateFileW(spoolPath.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (spool.h == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (place.IsAbsent(error))
            return end(SpoolReplayOutcome::kNoSpool);
        return end(SpoolReplayOutcome::kSpoolUnreadable,
                   "spool open error " + std::to_string(error) + " at " + file_io::PathForLog(spoolPath));
    }
    const auto unreadable = [&end](const char* what) {
        const DWORD error = GetLastError();
        return end(SpoolReplayOutcome::kSpoolUnreadable, std::string(what) + " error " + std::to_string(error));
    };
    LARGE_INTEGER spoolFileSizeLi{};
    if (!GetFileSizeEx(spool.h, &spoolFileSizeLi))
        return unreadable("spool size query");
    const uint64_t spoolFileSize = static_cast<uint64_t>(spoolFileSizeLi.QuadPart);
    if (spoolFileSize < sizeof(SpoolFileHeader))
        return end(SpoolReplayOutcome::kCorruptSpool, "truncated spool header");

    SpoolFileHeaderV2 headerV2{};
    bool headerValid = false;
    if (ReadHeader(spool.h, &headerV2, &headerValid) == ReadResult::kFailed)
        return unreadable("spool header read");
    if (!headerValid)
        return end(SpoolReplayOutcome::kCorruptSpool, "invalid spool header");
    const SpoolFileHeader& header = headerV2.common;
    result.finalized = header.finalized != 0;
    constexpr uint64_t kMaxFileOffset = static_cast<uint64_t>(std::numeric_limits<LONGLONG>::max());
    if (header.baseFileSize > kMaxFileOffset || header.logicalFileSize > kMaxFileOffset)
        return end(SpoolReplayOutcome::kCorruptSpool, "header file size out of signed 64-bit range");
    // A damaged header can name its first record at or beyond the end of the file: no record would be replayed, and
    // truncating the target to the base would destroy what it holds. Only a spool that was just created still starts
    // its first record beyond its own end - the header alone, not one record written yet. Version 1 stores no first
    // record; its records start right behind the header, which a header-only spool ends at, so it keeps passing.
    if (header.version == 2 && headerV2.firstRecord >= spoolFileSize &&
        !(headerV2.firstRecord == kFirstRecordOffset && spoolFileSize == sizeof(SpoolFileHeaderV2)))
        return end(SpoolReplayOutcome::kCorruptSpool, "first record at or beyond end of spool");

    HandleGuard target{CreateFileW(stagingPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   header.baseFileSize == 0 ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                   nullptr)};
    if (target.h == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION)
            return end(SpoolReplayOutcome::kTargetBusy, "target busy");
        return end(SpoolReplayOutcome::kTargetUnreachable, "target open error " + std::to_string(error));
    }
    LARGE_INTEGER targetSizeLi{};
    if (!GetFileSizeEx(target.h, &targetSizeLi) || targetSizeLi.QuadPart < 0)
        return end(SpoolReplayOutcome::kTargetUnreachable, "target size query failed");
    const uint64_t currentTargetSize = static_cast<uint64_t>(targetSizeLi.QuadPart);
    if (currentTargetSize < header.baseFileSize)
        return end(SpoolReplayOutcome::kCorruptSpool, "target file shorter than spool base offset");
    // The replay commences here: the writer is gone (the exclusive open succeeded) and the spool is readable, and
    // what follows modifies the target. The copy behind it can take minutes, so the commencement signal precedes it.
    if (onCommencement)
        onCommencement();
    if (currentTargetSize > header.baseFileSize && !file_io::SetFileSize(target.h, header.baseFileSize))
        return end(SpoolReplayOutcome::kTargetUnreachable, "target base truncate failed");

    std::vector<uint8_t> copyBuf(kReplayCopyChunkBytes);
    uint64_t cursor = headerV2.firstRecord;
    uint64_t highestEndOffset = header.baseFileSize;
    while (cursor < spoolFileSize) {
        // Only the last record of an interrupted recording may be incomplete.
        SpoolRecordHeader record{};
        if (spoolFileSize - cursor < sizeof(record)) {
            if (result.finalized)
                return end(SpoolReplayOutcome::kCorruptSpool, "truncated record header");
            break;
        }
        const ReadResult recordRead = ReadExactAt(spool.h, cursor, &record, sizeof(record));
        if (recordRead == ReadResult::kFailed)
            return unreadable("spool record read");
        if (recordRead != ReadResult::kComplete || record.magic != kSpoolRecordMagic)
            return end(SpoolReplayOutcome::kCorruptSpool, "record header read or magic failed");
        cursor += sizeof(record);
        if (record.payloadBytes > spoolFileSize - cursor) {
            if (result.finalized)
                return end(SpoolReplayOutcome::kCorruptSpool, "truncated record payload");
            break;
        }
        if (record.targetOffset > kMaxFileOffset - record.payloadBytes)
            return end(SpoolReplayOutcome::kCorruptSpool, "record offset out of signed 64-bit range");

        for (uint32_t done = 0; done < record.payloadBytes;) {
            if (cancel && *cancel != 0)
                return end(SpoolReplayOutcome::kCanceled, "canceled");
            if (onProgress)
                onProgress();
            const size_t chunk = std::min<size_t>(record.payloadBytes - done, copyBuf.size());
            const ReadResult payloadRead = ReadExactAt(spool.h, cursor + done, copyBuf.data(), chunk);
            if (payloadRead == ReadResult::kFailed)
                return unreadable("spool payload read");
            if (payloadRead != ReadResult::kComplete)
                return end(SpoolReplayOutcome::kCorruptSpool, "spool payload read failed");
            if (!WriteAllAt(target.h, record.targetOffset + done, copyBuf.data(), chunk))
                return end(SpoolReplayOutcome::kTargetUnreachable, "target payload write failed");
            done += static_cast<uint32_t>(chunk);
        }
        cursor += record.payloadBytes;
        highestEndOffset = std::max(highestEndOffset, record.targetOffset + record.payloadBytes);
        ++result.replayedRecords;
        result.replayedBytes += record.payloadBytes;
    }

    result.finalFileSize = std::max(highestEndOffset, header.logicalFileSize);
    if (result.finalFileSize > highestEndOffset && !file_io::SetFileSize(target.h, result.finalFileSize))
        return end(SpoolReplayOutcome::kTargetUnreachable, "target final size extend failed");
    if (onProgress)
        onProgress();
    if (!FlushFileBuffers(target.h))
        return end(SpoolReplayOutcome::kTargetUnreachable, "target flush failed");
    return end(SpoolReplayOutcome::kReplayed);
}

}  // namespace

std::filesystem::path SpoolDirectoryForThisUser() {
    PWSTR localAppData = nullptr;
    std::filesystem::path directory;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &localAppData)) &&
        localAppData) {
        directory = std::filesystem::path(localAppData) / kProductFolder / L"spool";
    }
    if (localAppData)
        CoTaskMemFree(localAppData);
    return directory;
}

std::filesystem::path ChooseSpoolFolder(const std::filesystem::path& chosen,
                                        const std::filesystem::path& spoolDirectory) {
    if (chosen.empty())
        return spoolDirectory;
    if (const char* problem = SpoolFolderProblem(chosen)) {
        const DWORD error = GetLastError();
        DLL_Log("[OutputSpool] WARN: the chosen cache folder '%s' cannot be used: %s (error=%lu). Using '%s' instead",
                file_io::PathForLog(chosen).c_str(), problem, error,
                file_io::PathForLog(spoolDirectory).c_str());
        return spoolDirectory;
    }
    return chosen;
}

bool NoteSpoolPlace(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolPath,
                    const std::filesystem::path& spoolDirectory) {
    const std::filesystem::path usual = SpoolPathForStaging(stagingPath, spoolDirectory);
    if (usual == spoolPath)
        return true;
    if (usual.empty()) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(usual.parent_path(), ec);
    // Renamed into place, so a note is never half written.
    const std::filesystem::path note = PlaceNoteFor(usual);
    const std::filesystem::path draft = std::filesystem::path(note).concat(L".tmp");
    HANDLE file = CreateFileW(draft.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    const std::wstring& text = spoolPath.native();
    const bool written = WriteAllAt(file, 0, text.data(), text.size() * sizeof(wchar_t)) && FlushFileBuffers(file);
    DWORD error = written ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (written && MoveFileExW(draft.c_str(), note.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    if (written)
        error = GetLastError();
    DeleteFileW(draft.c_str());
    SetLastError(error);
    return false;
}

std::filesystem::path SpoolPathForStaging(const std::filesystem::path& stagingPath,
                                          const std::filesystem::path& spoolDirectory) {
    if (stagingPath.empty())
        return {};
    const std::filesystem::path dir = spoolDirectory.empty() ? SpoolDirectoryForThisUser() : spoolDirectory;
    if (dir.empty())
        return {};
    wchar_t name[32];
    swprintf(name, sizeof(name) / sizeof(name[0]), L"%016llx%ls",
             static_cast<unsigned long long>(PathHash(stagingPath)), kSpoolExtension);
    return dir / name;
}

SpoolContent InspectSpool(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolDirectory) {
    const SpoolPlace place = LocateSpool(stagingPath, spoolDirectory);
    if (place.path.empty())
        return stagingPath.empty() ? SpoolContent::kNothing : SpoolContent::kUnreadable;
    HANDLE spool = CreateFileW(place.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (spool == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return place.IsAbsent(error) ? SpoolContent::kNothing : SpoolContent::kUnreadable;
    }
    SpoolFileHeaderV2 header{};
    bool valid = false;
    const ReadResult read = ReadHeader(spool, &header, &valid);
    CloseHandle(spool);
    if (read == ReadResult::kEndOfFile)
        return SpoolContent::kNothing;  // the writer ended before its first record
    if (!valid)
        return SpoolContent::kUnreadable;
    return header.common.baseFileSize == 0 ? SpoolContent::kWholeFile : SpoolContent::kTail;
}

void RemoveSpoolForStaging(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolDirectory) {
    const std::filesystem::path usual = SpoolPathForStaging(stagingPath, spoolDirectory);
    if (usual.empty())
        return;
    if (const SpoolPlace place = LocateSpool(stagingPath, spoolDirectory); place.elsewhere)
        DeleteFileW(place.path.c_str());
    DeleteFileW(usual.c_str());
    DeleteFileW(PlaceNoteFor(usual).c_str());
}

SpoolReplayResult ReplaySpoolForStaging(const std::filesystem::path& stagingPath,
                                        const std::filesystem::path& spoolDirectory, const volatile long* cancel,
                                        const std::function<void()>& onProgress,
                                        const std::function<void()>& onCommencement) {
    SpoolReplayResult result =
        ReplaySpool(stagingPath, LocateSpool(stagingPath, spoolDirectory), cancel, onProgress, onCommencement);
    if (result.outcome == SpoolReplayOutcome::kReplayed)
        RemoveSpoolForStaging(stagingPath, spoolDirectory);
    return result;
}

bool LiveSpool::Create(const std::filesystem::path& path, uint64_t baseFileSize) {
    Close();
    if (path.empty()) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    append_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (append_ == INVALID_HANDLE_VALUE)
        return false;
    read_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD returned = 0;
    sparse_ = DeviceIoControl(append_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) != FALSE;
    baseFileSize_ = baseFileSize;
    logicalFileSize_ = baseFileSize;
    firstRecord_ = kFirstRecordOffset;
    end_ = kFirstRecordOffset;
    finalized_ = false;
    if (read_ == INVALID_HANDLE_VALUE || !WriteHeader()) {
        const DWORD error = GetLastError();
        Close();
        DeleteFileW(path.c_str());
        SetLastError(error);
        return false;
    }
    return true;
}

bool LiveSpool::Append(uint64_t targetOffset, const void* data, size_t size, uint64_t logicalFileSize) {
    const SpoolRecordHeader record{kSpoolRecordMagic, static_cast<uint32_t>(size), targetOffset};
    if (!WriteAllAt(append_, end_, &record, sizeof(record)) || !WriteAllAt(append_, end_ + sizeof(record), data, size))
        return false;
    end_ += sizeof(record) + size;
    logicalFileSize_ = std::max(logicalFileSize_, logicalFileSize);
    return true;
}

bool LiveSpool::Read(uint64_t cursor, uint64_t end, size_t maxBytes, SpoolBatch* batch) const {
    batch->bytes.clear();
    batch->records = 0;
    batch->nextCursor = cursor;
    while (batch->nextCursor < end) {
        SpoolRecordHeader record{};
        if (ReadExactAt(read_, batch->nextCursor, &record, sizeof(record)) != ReadResult::kComplete ||
            record.magic != kSpoolRecordMagic || record.payloadBytes > end - batch->nextCursor - sizeof(record))
            return false;
        const size_t held = batch->bytes.size();
        if (batch->records == 0)
            batch->targetOffset = record.targetOffset;
        else if (record.targetOffset != batch->targetOffset + held || held + record.payloadBytes > maxBytes)
            return true;
        batch->bytes.resize(held + record.payloadBytes);
        if (ReadExactAt(read_, batch->nextCursor + sizeof(record), batch->bytes.data() + held, record.payloadBytes) !=
            ReadResult::kComplete)
            return false;
        batch->nextCursor += sizeof(record) + record.payloadBytes;
        ++batch->records;
    }
    return true;
}

bool LiveSpool::DiscardFront(uint64_t cursor, uint64_t baseFileSize) {
    const uint64_t previousFirst = firstRecord_;
    const uint64_t previousBase = baseFileSize_;
    firstRecord_ = cursor;
    baseFileSize_ = baseFileSize;
    if (!WriteHeader()) {
        firstRecord_ = previousFirst;
        baseFileSize_ = previousBase;
        return false;
    }
    if (sparse_) {
        FILE_ZERO_DATA_INFORMATION range{};
        range.FileOffset.QuadPart = static_cast<LONGLONG>(kFirstRecordOffset);
        range.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(cursor);
        DWORD returned = 0;
        DeviceIoControl(append_, FSCTL_SET_ZERO_DATA, &range, sizeof(range), nullptr, 0, &returned, nullptr);
    }
    return true;
}

bool LiveSpool::Finalize(uint64_t logicalFileSize) {
    logicalFileSize_ = std::max(logicalFileSize_, logicalFileSize);
    finalized_ = true;
    return WriteHeader() && FlushFileBuffers(append_);
}

bool LiveSpool::WriteHeader() {
    const SpoolFileHeaderV2 header{{kSpoolFileMagic, 2, baseFileSize_, logicalFileSize_, finalized_ ? 1u : 0u, 0u},
                                   firstRecord_};
    return WriteAllAt(append_, 0, &header, sizeof(header));
}

void LiveSpool::Close() noexcept {
    for (HANDLE* handle : {&append_, &read_}) {
        if (*handle != INVALID_HANDLE_VALUE)
            CloseHandle(*handle);
        *handle = INVALID_HANDLE_VALUE;
    }
}

}  // namespace ce::mux

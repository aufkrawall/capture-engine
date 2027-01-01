// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The local file that holds what a recording's destination has not taken yet: a header and the writes themselves, in
// order, each with its offset in the destination. ResilientOutputSink fills and empties it during a recording;
// recording recovery applies one that was left behind.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ce::mux {

// %LOCALAPPDATA%\CaptureEngine\spool (unit tests: CaptureEngine_UT\spool).
std::filesystem::path SpoolDirectoryForThisUser();

// The folder new spools go into: `chosen` (the user's, may be empty), or `spoolDirectory` when that one cannot be used,
// which is logged. Makes the chosen folder.
std::filesystem::path ChooseSpoolFolder(const std::filesystem::path& chosen,
                                        const std::filesystem::path& spoolDirectory);

// Written before a spool is created outside `spoolDirectory`: the three functions that take a staging file and look for
// its spool below follow it, so recovery needs no setting, which may have changed since. RemoveSpoolForStaging and a
// complete replay remove it. True without a note when `spoolPath` is in `spoolDirectory`.
bool NoteSpoolPlace(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolPath,
                    const std::filesystem::path& spoolDirectory);

// Deterministic .spool path for a staging file inside `spoolDirectory` (defaults to SpoolDirectoryForThisUser()).
std::filesystem::path SpoolPathForStaging(const std::filesystem::path& stagingPath,
                                          const std::filesystem::path& spoolDirectory = {});

// What a spool can do for a staging file that no longer exists.
enum class SpoolContent {
    kNothing,    // there is none, or its writer ended before the first record
    kWholeFile,  // it holds the file from its first byte
    kTail,       // it holds what follows a beginning that was only in the staging file
    // It cannot be read now, or nobody can say whether there is one. That says nothing about what it holds.
    kUnreadable,
};
SpoolContent InspectSpool(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolDirectory = {});
void RemoveSpoolForStaging(const std::filesystem::path& stagingPath, const std::filesystem::path& spoolDirectory = {});

enum class SpoolReplayOutcome {
    kNoSpool,
    kReplayed,
    kTargetBusy,
    kTargetUnreachable,
    kSpoolUnreadable,  // the spool's own storage failed; a later replay may succeed
    kCorruptSpool,     // damaged; the complete records in front of the damage were applied to the target
    kCanceled,
};

struct SpoolReplayResult {
    SpoolReplayOutcome outcome = SpoolReplayOutcome::kNoSpool;
    bool finalized = false;
    uint64_t replayedRecords = 0;
    uint64_t replayedBytes = 0;
    uint64_t finalFileSize = 0;
    std::string detail;
};

// Applies a local .spool file onto `stagingPath` and removes the .spool file when replay succeeds. `onCommencement`
// (optional) is called once, on the calling thread, when the replay has established that it applies the spool - the
// target is exclusively open and the spool header is valid - and is about to modify the target: before the copy,
// which can take minutes.
SpoolReplayResult ReplaySpoolForStaging(const std::filesystem::path& stagingPath,
                                        const std::filesystem::path& spoolDirectory = {},
                                        const volatile long* cancel = nullptr,
                                        const std::function<void()>& onProgress = {},
                                        const std::function<void()>& onCommencement = {});

// A run of writes that follow each other in the destination.
struct SpoolBatch {
    uint64_t targetOffset = 0;
    std::vector<uint8_t> bytes;
    uint64_t nextCursor = 0;  // where the record behind the batch starts
    uint64_t records = 0;
};

// A spool its writer still fills. Its owner serializes the calls; only Read may run beside the others, because it uses
// a handle of its own and nothing but its arguments.
class LiveSpool {
public:
    LiveSpool() = default;
    ~LiveSpool() {
        Close();
    }
    LiveSpool(const LiveSpool&) = delete;
    LiveSpool& operator=(const LiveSpool&) = delete;

    // `baseFileSize`: what the destination holds in front of the first record. False with GetLastError().
    bool Create(const std::filesystem::path& path, uint64_t baseFileSize);
    bool IsOpen() const noexcept {
        return append_ != INVALID_HANDLE_VALUE;
    }
    bool Append(uint64_t targetOffset, const void* data, size_t size, uint64_t logicalFileSize);

    // The records from `cursor` on, up to `end` or about `maxBytes`. False when the spool cannot be read.
    bool Read(uint64_t cursor, uint64_t end, size_t maxBytes, SpoolBatch* batch) const;

    // The destination durably holds everything in front of `cursor` and is `baseFileSize` long: a replay starts there,
    // and the disk space in front of it is given back.
    bool DiscardFront(uint64_t cursor, uint64_t baseFileSize);
    // Marks the recording as complete, so that recovery takes the file as it is.
    bool Finalize(uint64_t logicalFileSize);

    uint64_t FirstRecord() const noexcept {
        return firstRecord_;
    }
    uint64_t End() const noexcept {
        return end_;
    }
    uint64_t BaseFileSize() const noexcept {
        return baseFileSize_;
    }

    void Close() noexcept;

private:
    bool WriteHeader();

    HANDLE append_ = INVALID_HANDLE_VALUE;
    HANDLE read_ = INVALID_HANDLE_VALUE;
    uint64_t baseFileSize_ = 0;
    uint64_t logicalFileSize_ = 0;
    uint64_t firstRecord_ = 0;
    uint64_t end_ = 0;
    bool finalized_ = false;
    bool sparse_ = false;
};

}  // namespace ce::mux
